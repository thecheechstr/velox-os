/*
 * Velox OS - FAT32 ESP formatter (v1.0).
 *
 * `format` writes the filesystem half of the clean-disk flow
 * (wipe -> fdisk -> format -> flashdisk): a standard FAT32 volume over
 * the fixed ESP region, through the firmware's BlockIO protocol (the
 * UEFI-phase policy - see fwio.h), every area write-verified.
 *
 * The layout matches `mkfs.fat -F32` field for field (verified against
 * a host-built 512 MiB reference: same offsets, same media/geometry
 * bytes; the total-sector count carries the true value) so the AMI/
 * OVMF firmware FAT drivers, Velox's own reader (fat.c) and host tool
 * all mount it identically. On top of the bare filesystem it seeds
 * \EFI\BOOT\BOOTX64.EFI as a small placeholder file - that is what
 * lets flashdisk/putk identify the volume and replace it with a real
 * image without any change to their proven write path. The placeholder
 * must be a real (non-zero) file: the firmware's FAT driver rejects a
 * 0-byte, cluster-0 entry and refuses to mount the whole volume (found
 * by the QEMU gate against OVMF's FatPkg).
 *
 * Structure only: the data region is not touched, so a format on an
 * un-wiped disk would leave old bytes in unallocated clusters. The
 * clean-disk flow always wipes first.
 */
#include "format.h"
#include "fwio.h"
#include "gpt.h"          /* ESP_START, ESP_SECTORS, GPT_MIN_SECTORS */
#include "string.h"
#include "console.h"
#include "printf.h"
#include "uefi.h"

/* --- volume geometry (fixed: the ESP region is always 512 MiB) --- */
#define F32_SPC        8                       /* sectors per cluster */
#define F32_RESERVED   32                      /* boot+FSInfo+... area */
#define F32_NFATS      2
#define F32_FATSZ      1024                    /* sectors per FAT */
#define F32_ROOT_CLUS  2                       /* root dir cluster */
#define F32_FSINFO_SEC 1                       /* FSInfo sector */
#define F32_BKBOOT_SEC 6                       /* backup boot sector */
/* partition-relative layout */
#define F32_FAT0_LBA   F32_RESERVED
#define F32_FAT1_LBA   (F32_RESERVED + F32_FATSZ)
#define F32_DATA_LBA   (F32_RESERVED + F32_NFATS * F32_FATSZ)   /* = 2080 */
#define F32_TOTAL      ESP_SECTORS                           /* = 1048576 */
#define F32_NCLUS      ((F32_TOTAL - F32_DATA_LBA) / F32_SPC) /* = 130812 */
/* clusters in use: root(2) + EFI dir(3) + BOOT dir(4) + the seeded
 * placeholder file(5) */
#define F32_C_EFI      3
#define F32_C_BDIR     4
#define F32_C_FILE     5
#define F32_FREE       (F32_NCLUS - 4)
#define F32_NEXT_FREE  6
#define F32_EOC        0x0FFFFFF8u
/* a FAT date of 0x0021 = 1980-01-01 (the epoch); times 0 */
#define F32_DATE_1980  0x0021u
/* the seeded \EFI\BOOT\BOOTX64.EFI placeholder: a real, small file
 * (one cluster) saying what it is - see the file header for why a
 * 0-byte entry will not do */
static const char k_ph_text[] =
    "VELOX ESP placeholder - not a boot image.\r\n"
    "Boot Velox, then run `flashdisk` to install the real one.\r\n";
#define F32_PH_SIZE ((UINT32)(sizeof(k_ph_text) - 1))

#define F32_DIR_CLUSTER(e) ((e) + 26)          /* FstClusLO offset */

static void st16(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)v;
    p[1] = (UINT8)(v >> 8);
}

static void st32(UINT8 *p, UINT32 v)
{
    st16(p, v);
    st16(p + 2, v >> 16);
}

/* one 32-byte FAT32 directory entry: 8.3 `name` (space-padded to the
 * 11-byte field), attribute byte, start cluster, size */
static void f32_ent(UINT8 *e, const char *name, UINT8 attr,
                    UINT32 cluster, UINT32 size)
{
    velox_memset(e, 0, 32);
    /* copy the name up to its NUL, then space-pad to the 11-byte
     * field: a NUL in the name field makes the firmware's FAT driver
     * and fat.c reject the entry (found by the QEMU gate). The copy
     * must stop at the terminator - short literals like "." get
     * tail-merged into adjacent .rodata strings by the compiler, so
     * reading past the NUL copies unrelated bytes into the entry
     * (a "." entry came out as ". - traps: " - found by the QEMU
     * gate against the linked image) */
    int n = 0;
    while (n < 11 && name[n])
        n++;
    for (int i = 0; i < 11; i++)
        e[i] = (i < n) ? (UINT8)name[i] : ' ';
    e[11] = attr;
    st16(e + 14, 0);                 /* create time */
    st16(e + 16, F32_DATE_1980);     /* create date */
    st16(e + 18, F32_DATE_1980);     /* last access date */
    st32(e + 20, 0);                 /* cluster high */
    st16(e + 22, 0);                 /* write time */
    st16(e + 24, F32_DATE_1980);     /* write date */
    st32(F32_DIR_CLUSTER(e), cluster);
    st32(e + 28, size);
}

static void f32_fill_boot(UINT8 *b)
{
    velox_memset(b, 0, 512);
    b[0] = 0xEB; b[1] = 0xFE;            /* jmp $ - ESP code never runs */
    velox_memcpy(b + 3, "VELOX   ", 8);  /* OEM name */
    st16(b + 11, 512);                   /* bytes per sector */
    b[13] = F32_SPC;                     /* sectors per cluster */
    st16(b + 14, F32_RESERVED);          /* reserved sectors */
    b[16] = F32_NFATS;                   /* number of FATs */
    /* root entries (0x11) and total16 (0x12): 0 - FAT32 */
    b[21] = 0xF8;                        /* media descriptor */
    st16(b + 24, 63);                    /* sectors per track */
    st16(b + 26, 32);                    /* heads */
    /* hidden sectors (0x1C): 0 */
    st32(b + 32, (UINT32)F32_TOTAL);     /* total sectors 32 */
    st32(b + 36, F32_FATSZ);             /* sectors per FAT 32 */
    /* extended flags (0x28) and FS version (0x2A): 0 */
    st32(b + 44, F32_ROOT_CLUS);         /* root cluster */
    st16(b + 48, F32_FSINFO_SEC);        /* FSInfo sector */
    st16(b + 50, F32_BKBOOT_SEC);        /* backup boot sector */
    b[64] = 0x80;                        /* drive number */
    b[66] = 0x29;                        /* boot signature */
    st32(b + 67, 0x56454C58u);           /* volume serial (fixed) */
    velox_memcpy(b + 71, "VELOX ESP  ", 11);  /* label */
    velox_memcpy(b + 82, "FAT32   ", 8);      /* system id */
    b[510] = 0x55; b[511] = 0xAA;
}

static void f32_fill_fsinfo(UINT8 *s)
{
    velox_memset(s, 0, 512);
    st32(s + 0,   0x41615252u);          /* lead signature */
    st32(s + 484, 0x61417272u);          /* structure signature */
    st32(s + 488, F32_FREE);             /* free cluster count */
    st32(s + 492, F32_NEXT_FREE);        /* first free cluster */
    st32(s + 508, 0xAA550000u);          /* trail signature */
}

static void f32_fill_fat(UINT8 *f)
{
    velox_memset(f, 0, (UINTN)F32_FATSZ * 512);
    st32(f + 0,  F32_EOC);               /* [0] reserved */
    st32(f + 4,  0x0FFFFFFFu);           /* [1] media sentinel */
    st32(f + 8,  F32_EOC);               /* [2] root: single cluster */
    st32(f + 12, F32_EOC);               /* [3] EFI dir */
    st32(f + 16, F32_EOC);               /* [4] BOOT dir */
    st32(f + 20, F32_EOC);               /* [5] placeholder file */
}

int format_esp(UINTN idx)
{
    fwio_bio_t bio;
    UINT64 n;
    UINT8 *boot = NULL, *fsinfo = NULL, *fat = NULL;
    UINT8 *root = NULL, *efi = NULL, *bdir = NULL, *data = NULL;
    UINT8 *scratch = NULL;
    int rc = -1;

    if (fwio_find(idx, GPT_MIN_SECTORS, &bio) != 0) {
        cprintf_attr(ATTR_ERR, "format: no firmware block IO handle %llu\n",
                     (unsigned long long)idx);
        return -1;
    }
    n = bio.bio->Media->LastBlock + 1;
    if (n < ESP_START + ESP_SECTORS) {
        cprintf_attr(ATTR_ERR, "format: firmware disk %llu: %llu sectors - "
                     "the ESP region does not fit\n",
                     (unsigned long long)idx, (unsigned long long)n);
        return -1;
    }

    /* firmware-owned buffers, the pattern flashdisk uses (see gpt.c) */
    if (gBS->AllocatePool(MEM_BOOT_SERVICES_DATA, 512, (void **)&boot) ||
        gBS->AllocatePool(MEM_BOOT_SERVICES_DATA, 512, (void **)&fsinfo) ||
        gBS->AllocatePool(MEM_BOOT_SERVICES_DATA,
                          (UINTN)F32_FATSZ * 512, (void **)&fat) ||
        gBS->AllocatePool(MEM_BOOT_SERVICES_DATA,
                          F32_SPC * 512, (void **)&root) ||
        gBS->AllocatePool(MEM_BOOT_SERVICES_DATA,
                          F32_SPC * 512, (void **)&efi) ||
        gBS->AllocatePool(MEM_BOOT_SERVICES_DATA,
                          F32_SPC * 512, (void **)&bdir) ||
        gBS->AllocatePool(MEM_BOOT_SERVICES_DATA,
                          F32_SPC * 512, (void **)&data) ||
        gBS->AllocatePool(MEM_BOOT_SERVICES_DATA,
                          (UINTN)F32_FATSZ * 512, (void **)&scratch)) {
        cprintf_attr(ATTR_ERR, "format: out of firmware pool memory\n");
        goto out;
    }

    /* --- build every area in memory first --- */
    /* the directory clusters must be fully zeroed, not just the entry
     * bytes: firmware pool memory is garbage (a 0xAF fill on QEMU),
     * and leftover non-zero bytes parse as directory entries with a
     * bogus attribute byte - the firmware's FAT driver then rejects the
     * whole volume. 0x00 is the FAT32 end-of-directory marker. */
    velox_memset(root, 0, F32_SPC * 512);
    velox_memset(efi, 0, F32_SPC * 512);
    velox_memset(bdir, 0, F32_SPC * 512);
    velox_memset(data, 0, F32_SPC * 512);
    f32_fill_boot(boot);
    f32_fill_fsinfo(fsinfo);
    f32_fill_fat(fat);
    velox_memcpy(data, k_ph_text, F32_PH_SIZE);
    /* root: the volume-label entry first (what fsck.fat and Windows
     * expect for a named volume; fat.c skips 0x08 entries), then EFI */
    f32_ent(root,      "VELOX ESP  ", 0x08, 0, 0);
    f32_ent(root + 32, "EFI        ", 0x10, F32_C_EFI, 0);
    /* subdirectories carry "." and ".." in slots 0 and 1 (the FAT32
     * root needs neither - mkfs.fat writes none there either). The
     * top-level ".." points at cluster 0, not at the root cluster:
     * the root has no cluster number, and fsck.fat's handle_dot()
     * flags a top-level ".." that points at the root cluster
     * ("Invalid '..' entry" - read out of dosfstools-4.2 check.c);
     * a deeper directory's ".." is its parent's cluster */
    f32_ent(efi, ".", 0x10, F32_C_EFI, 0);
    f32_ent(efi + 32, "..", 0x10, 0, 0);
    f32_ent(efi + 64, "BOOT       ", 0x10, F32_C_BDIR, 0);
    f32_ent(bdir, ".", 0x10, F32_C_BDIR, 0);
    f32_ent(bdir + 32, "..", 0x10, F32_C_EFI, 0);
    f32_ent(bdir + 64, "BOOTX64 EFI", 0x20, F32_C_FILE, F32_PH_SIZE);

    cprintf_attr(ATTR_SYS, "format: writing FAT32 to disk %llu ESP region "
                 "(LBA %llu..%llu) via firmware block IO...\n",
                 (unsigned long long)idx, (unsigned long long)ESP_START,
                 (unsigned long long)(ESP_START + ESP_SECTORS - 1));
    if (fwio_wrv(&bio, "format", ESP_START, 1, boot, scratch) ||
        fwio_wrv(&bio, "format", ESP_START + F32_FSINFO_SEC, 1, fsinfo,
                 scratch) ||
        fwio_wrv(&bio, "format", ESP_START + F32_BKBOOT_SEC, 1, boot,
                 scratch) ||
        fwio_wrv(&bio, "format", ESP_START + F32_FAT0_LBA, F32_FATSZ, fat,
                 scratch) ||
        fwio_wrv(&bio, "format", ESP_START + F32_FAT1_LBA, F32_FATSZ, fat,
                 scratch) ||
        fwio_wrv(&bio, "format", ESP_START + F32_DATA_LBA, F32_SPC, root,
                 scratch) ||
        fwio_wrv(&bio, "format", ESP_START + F32_DATA_LBA + F32_SPC,
                 F32_SPC, efi, scratch) ||
        fwio_wrv(&bio, "format", ESP_START + F32_DATA_LBA + 2 * F32_SPC,
                 F32_SPC, bdir, scratch) ||
         fwio_wrv(&bio, "format", ESP_START + F32_DATA_LBA + 3 * F32_SPC,
                  F32_SPC, data, scratch)) {
        cprintf_attr(ATTR_ERR, "format: write or verify failed - `wipe`, "
                     "then re-run\n");
        goto out;
    }

    cprintf_attr(ATTR_SYS, "format: done - FAT32 written; "
                 "\\EFI\\BOOT\\BOOTX64.EFI placeholder seeded (%u bytes)\n",
                 F32_PH_SIZE);
    cprintf_attr(ATTR_SYS, "format: `reset`, then `flashdisk` to persist "
                 "an image to the fresh ESP\n");
    rc = 0;
out:
    if (boot)    gBS->FreePool(boot);
    if (fsinfo)  gBS->FreePool(fsinfo);
    if (fat)     gBS->FreePool(fat);
    if (root)    gBS->FreePool(root);
    if (efi)     gBS->FreePool(efi);
    if (bdir)    gBS->FreePool(bdir);
    if (data)    gBS->FreePool(data);
    if (scratch) gBS->FreePool(scratch);
    return rc;
}