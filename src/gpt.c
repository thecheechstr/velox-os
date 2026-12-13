/*
 * Velox OS - GPT creation (v1.0).
 *
 * Builds a UEFI-spec GUID Partition Table from scratch:
 *
 *   LBA 0        protective MBR (one 0xEE entry spanning the disk)
 *   LBA 1        primary GPT header
 *   LBA 2..33    128 partition entries x 128 B
 *   LBA 2048     ESP, 512 MiB (1048576 sectors), type C12A7328-...
 *   ...          data partition, raw, up to LastUsableLBA
 *   LBA N-33     backup partition entries
 *   LBA N-1      backup GPT header
 *
 * The disk and partition GUIDs are fixed constants, so re-running
 * fdisk produces a byte-identical table. Every area is verified by
 * reading it back.
 *
 * Write transport: fdisk goes through the firmware's BlockIO protocol
 * when a whole-disk handle exists (gpt_fw_create - the UEFI-phase
 * policy: firmware services, Velox's own drivers later); Velox's AHCI
 * path remains as the fallback. The real machine's drive stalls the
 * AHCI DMA-write path (WRITE DMA EXT dies in BSY+DRQ, PxSERR DIAG_H -
 * a data-FIS transmission error the HBA does not retry) while the
 * firmware driver writes the same media fine (flashdisk persists to
 * the ESP through it). Sharing the controller is fatal in the other
 * direction too: once Velox's disk_init has reprogrammed the AHCI
 * engine, the firmware's writes silently vanish (verified on QEMU:
 * the same writes land when the controller has not been touched), so
 * fdisk never runs disk_init when a firmware handle exists. Table
 * buffers are firmware-owned (gBS->AllocatePool, the same pattern
 * flashdisk uses) so the firmware's block-IO driver can never hand
 * them out to itself mid-write.
 */
#include "gpt.h"
#include "fwio.h"
#include "disk.h"
#include "string.h"
#include "console.h"
#include "printf.h"
#include "uefi.h"

#define GPT_ENT_LBA      2ULL                           /* entry array   */
#define GPT_NENT         128                            /* entry count   */
#define GPT_ESZ          128                            /* entry bytes   */
#define GPT_ENT_SECTORS  ((GPT_NENT * GPT_ESZ + 511) / 512)   /* = 32   */
#define GPT_FIRST        (GPT_ENT_LBA + GPT_ENT_SECTORS)       /* = 34   */
#define DATA_START       (ESP_START + ESP_SECTORS)
/* N-33 backup entries, N-1 backup header: LastUsable = N-34 */
#define GPT_TAIL         (GPT_ENT_SECTORS + 2)

/* ESP type GUID C12A7328-F81F-11D2-BA4B-00A0C93EC93B, as stored */
static const UINT8 g_esp_type[16] = {
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B,
};
/* Microsoft Basic Data EBD0A0A2-B9E5-4433-87C0-68B6B72699C7 - the
 * raw data partition carries no filesystem type of its own */
static const UINT8 g_msd_type[16] = {
    0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
    0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7,
};
/* Fixed disk GUID 5A0E7C34-2B91-4D68-B7F3-9E1A4C8D0562 */
static const UINT8 g_disk_guid[16] = {
    0x34, 0x7C, 0x0E, 0x5A, 0x91, 0x2B, 0x68, 0x4D,
    0xB7, 0xF3, 0x9E, 0x1A, 0x4C, 0x8D, 0x05, 0x62,
};
/* Fixed unique GUIDs for the two partitions */
static const UINT8 g_esp_uniq[16] = {
    0x52, 0xE9, 0xD1, 0xC7, 0x46, 0x8A, 0x0B, 0x4F,
    0x93, 0xD7, 0x6F, 0x2B, 0x8E, 0x0A, 0x1C, 0x49,
};
static const UINT8 g_data_uniq[16] = {
    0x3D, 0x8B, 0x6A, 0x1F, 0x72, 0x5C, 0x19, 0x4E,
    0xA0, 0xE8, 0xD4, 0xB3, 0xC7, 0xF2, 0x69, 0x15,
};

UINT32 gpt_crc32(const UINT8 *p, UINTN len)
{
    UINT32 crc = 0xFFFFFFFFu;

    for (UINTN i = 0; i < len; i++) {
        crc ^= p[i];
        for (int b = 0; b < 8; b++)
            crc = (crc >> 1) ^ ((crc & 1) ? 0xEDB88320u : 0u);
    }
    return crc ^ 0xFFFFFFFFu;
}

static void st32(UINT8 *p, UINT32 v)
{
    p[0] = (UINT8)v;
    p[1] = (UINT8)(v >> 8);
    p[2] = (UINT8)(v >> 16);
    p[3] = (UINT8)(v >> 24);
}

static void st64(UINT8 *p, UINT64 v)
{
    st32(p, (UINT32)v);
    st32(p + 4, (UINT32)(v >> 32));
}

/* UTF-16LE name; the caller's zero-fill pads the rest of the field */
static void put_name(UINT8 *dst, const char *s)
{
    while (*s) {
        *dst++ = (UINT8)*s++;
        *dst++ = 0;
    }
}

static void gpt_fill_mbr(UINT8 *m, UINT64 n)
{
    UINT8 *pe = m + 446;               /* first partition entry */

    velox_memset(m, 0, 512);
    pe[1] = 0xFE; pe[2] = 0xFF; pe[3] = 0xFF;   /* start CHS */
    pe[4] = 0xEE;                              /* GPT protective */
    pe[5] = 0xFE; pe[6] = 0xFF; pe[7] = 0xFF;   /* end CHS   */
    st32(pe + 8, 1);                           /* start LBA   */
    st32(pe + 12, (UINT32)(n - 1));            /* sector count */
    m[510] = 0x55;
    m[511] = 0xAA;
}

static void gpt_fill_header(UINT8 *h, UINT64 my, UINT64 alt, UINT64 first,
                            UINT64 last, UINT64 entry_lba, UINT32 ent_crc)
{
    velox_memset(h, 0, 512);
    velox_memcpy(h, "EFI PART", 8);
    st32(h + 0x08, 0x00010000u);       /* revision 1.0 */
    st32(h + 0x0C, 92);                /* header size  */
    st64(h + 0x18, my);
    st64(h + 0x20, alt);
    st64(h + 0x28, first);
    st64(h + 0x30, last);
    velox_memcpy(h + 0x38, g_disk_guid, 16);
    st64(h + 0x48, entry_lba);
    st32(h + 0x50, GPT_NENT);
    st32(h + 0x54, GPT_ESZ);
    st32(h + 0x58, ent_crc);
    /* header CRC covers the first 92 bytes with the CRC field itself
     * still zero (it is at 0x10 and stays that way until now) */
    st32(h + 0x10, gpt_crc32(h, 92));
}

static void gpt_fill_entry(UINT8 *e, const UINT8 *type, const UINT8 *uniq,
                           UINT64 start, UINT64 end, const char *name)
{
    velox_memset(e, 0, GPT_ESZ);
    velox_memcpy(e, type, 16);
    velox_memcpy(e + 0x10, uniq, 16);
    st64(e + 0x20, start);
    st64(e + 0x28, end);
    st64(e + 0x30, 0);                 /* attributes */
    put_name(e + 0x38, name);
}

/* ---- firmware BlockIO handle matching (see fwio.h) ---- */
static const EFI_GUID k_bio_guid = EFI_BLOCK_IO_PROTOCOL_GUID;

/* Find the BlockIO handle of the disk Velox calls disk_i. Whole-disk
 * handles only (LogicalPartition == 0), 512-byte blocks, and the
 * firmware's media size within 64 sectors of the Velox-side count
 * (scan_gpt's LastUsable+1 can sit up to 33 sectors short of the true
 * media end). With one disk - the case fdisk targets - the match is
 * unambiguous; with several equal-size disks the first wins. */
static int bio_find(fwio_bio_t *out, UINT64 sectors)
{
    EFI_HANDLE *handles = NULL;
    UINTN n = 0;
    EFI_STATUS st;

    if (!gBS->LocateHandleBuffer)
        return -1;
    st = gBS->LocateHandleBuffer(2 /* ByProtocol */, (EFI_GUID *)&k_bio_guid,
                                 NULL, &n, &handles);
    if (st != EFI_SUCCESS || !n || !handles)
        return -1;
    for (UINTN i = 0; i < n; i++) {
        EFI_BLOCK_IO_PROTOCOL *bio = NULL;
        EFI_BLOCK_IO_MEDIA *m;

        if (gBS->HandleProtocol(handles[i], (EFI_GUID *)&k_bio_guid,
                                (void **)&bio) != EFI_SUCCESS || !bio)
            continue;
        m = bio->Media;
        if (!m || m->LogicalPartition || m->BlockSize != 512)
            continue;
        UINT64 t = m->LastBlock + 1;   /* firmware's true sector count */
        if (t + 64 >= sectors && sectors + 64 >= t) {
            out->bio      = bio;
            out->media_id = m->MediaId;
            gBS->FreePool(handles);
            return 0;
        }
    }
    gBS->FreePool(handles);
    return -1;
}

/* write one area, read it back and compare; 0 on success.
 * Transport: the firmware's BlockIO when bio != NULL (fwio_wrv - the
 * UEFI-phase policy, see fwio.h), else Velox's AHCI path. Failures
 * name the region and carry the AHCI rc or the EFI status. */
static int wrv(int disk_i, UINT64 lba, UINT32 nsecs, const UINT8 *src,
               UINT8 *scratch, fwio_bio_t *bio)
{
    UINTN len = (UINTN)nsecs * 512;
    int rc;

    if (bio)
        return fwio_wrv(bio, "gpt", lba, nsecs, src, scratch);

    rc = disk_write(disk_i, lba, nsecs, src);
    if (rc) {
        cprintf_attr(ATTR_ERR, "gpt: write LBA %llu (%u sec) failed: %d\n",
                     (unsigned long long)lba, nsecs, rc);
        return -1;
    }
    rc = disk_read(disk_i, lba, nsecs, scratch);
    if (rc) {
        cprintf_attr(ATTR_ERR, "gpt: readback LBA %llu (%u sec) failed: %d\n",
                     (unsigned long long)lba, nsecs, rc);
        return -1;
    }
    if (velox_memcmp(scratch, src, len)) {
        UINTN i = 0;
        while (i < len && scratch[i] == src[i])
            i++;
        cprintf_attr(ATTR_ERR,
                     "gpt: readback mismatch at LBA %llu off %u: "
                     "want %02x%02x%02x%02x got %02x%02x%02x%02x\n",
                     (unsigned long long)lba, (UINT32)i,
                     src[i], src[i + 1], src[i + 2], src[i + 3],
                     scratch[i], scratch[i + 1], scratch[i + 2],
                     scratch[i + 3]);
        return -1;
    }
    return 0;
}

/* build every table area in memory, write it and verify the readback.
 * bio != NULL: the firmware's BlockIO is the only transport (the
 * UEFI-phase policy - see the file header); bio == NULL: Velox's AHCI
 * via disk_i. 0 on success. */
static int gpt_write_tables(int disk_i, UINT64 n, fwio_bio_t *bio)
{
    UINT64 last_usable = n - GPT_TAIL;
    UINT8 *mbr = NULL, *hdr = NULL, *bhdr = NULL, *ents = NULL, *vbuf = NULL;
    UINT32 ent_crc;
    int rc = -1;

    /* firmware-owned buffers, the pattern flashdisk uses: the firmware's
     * block-IO driver can never hand these pages to itself mid-write */
    if (gBS->AllocatePool(MEM_BOOT_SERVICES_DATA, 512, (void **)&mbr) ||
        gBS->AllocatePool(MEM_BOOT_SERVICES_DATA, 512, (void **)&hdr) ||
        gBS->AllocatePool(MEM_BOOT_SERVICES_DATA, 512, (void **)&bhdr) ||
        gBS->AllocatePool(MEM_BOOT_SERVICES_DATA,
                          (UINTN)GPT_ENT_SECTORS * 512, (void **)&ents) ||
        gBS->AllocatePool(MEM_BOOT_SERVICES_DATA,
                          (UINTN)GPT_ENT_SECTORS * 512, (void **)&vbuf)) {
        cprintf_attr(ATTR_ERR, "gpt: out of firmware pool memory\n");
        goto out;
    }

    /* --- build every area in memory first --- */
    velox_memset(ents, 0, (UINTN)GPT_ENT_SECTORS * 512);
    gpt_fill_mbr(mbr, n);
    gpt_fill_entry(ents, g_esp_type, g_esp_uniq, ESP_START,
                   ESP_START + ESP_SECTORS - 1, "EFI System Partition");
    gpt_fill_entry(ents + GPT_ESZ, g_msd_type, g_data_uniq, DATA_START,
                   last_usable, "Velox Data");
    ent_crc = gpt_crc32(ents, (UINTN)GPT_NENT * GPT_ESZ);
    gpt_fill_header(hdr, 1, n - 1, GPT_FIRST, last_usable, GPT_ENT_LBA,
                    ent_crc);
    gpt_fill_header(bhdr, n - 1, 1, GPT_FIRST, last_usable,
                    n - (GPT_ENT_SECTORS + 1), ent_crc);

    cprintf_attr(ATTR_SYS, "gpt: writing tables to disk %d via %s...\n",
                 disk_i, bio ? "firmware block IO" : "Velox AHCI");
    if (wrv(disk_i, 0, 1, mbr, vbuf, bio) ||
        wrv(disk_i, 1, 1, hdr, vbuf, bio) ||
        wrv(disk_i, GPT_ENT_LBA, GPT_ENT_SECTORS, ents, vbuf, bio) ||
        wrv(disk_i, n - (GPT_ENT_SECTORS + 1), GPT_ENT_SECTORS, ents,
            vbuf, bio) ||
        wrv(disk_i, n - 1, 1, bhdr, vbuf, bio)) {
        cprintf_attr(ATTR_ERR, "gpt: write or verify failed - the table "
                     "may be partial; `reset`, then re-run fdisk\n");
        goto out;
    }

    cprintf_attr(ATTR_SYS, "gpt: written and verified\n");
    cprintf_attr(ATTR_SYS, "gpt:   ESP   LBA %llu  %llu sectors (512 MiB)\n",
                 (unsigned long long)ESP_START,
                 (unsigned long long)ESP_SECTORS);
    cprintf_attr(ATTR_SYS, "gpt:   data  LBA %llu  %llu sectors (raw)\n",
                 (unsigned long long)DATA_START,
                 (unsigned long long)(last_usable - DATA_START + 1));
    rc = 0;
out:
    if (mbr)  gBS->FreePool(mbr);
    if (hdr)  gBS->FreePool(hdr);
    if (bhdr) gBS->FreePool(bhdr);
    if (ents) gBS->FreePool(ents);
    if (vbuf) gBS->FreePool(vbuf);
    return rc;
}

/* Velox AHCI path - the fallback for when no firmware BlockIO handle
 * exists. Never used by the UEFI-phase fdisk when the firmware can
 * do the job (see gpt_fw_create). */
int gpt_create(int disk_i)
{
    disk_t *d = disk_at(disk_i);
    UINT64 n;
    fwio_bio_t bio;

    if (!d || !d->usable)
        return -1;                     /* caller already checked */
    n = d->sectors;
    if (n == 0) {
        cprintf_attr(ATTR_ERR, "gpt: disk %d: size unknown - refusing\n",
                     disk_i);
        return -1;
    }
    if (n > 0xFFFFFFFFULL) {
        cprintf_attr(ATTR_ERR, "gpt: disk %d: too large for a protective "
                     "MBR\n", disk_i);
        return -1;
    }
    if (n < GPT_MIN_SECTORS) {
        cprintf_attr(ATTR_ERR, "gpt: disk %d: %llu sectors - too small for "
                     "a 512 MiB ESP plus data (need >= %llu)\n", disk_i,
                     (unsigned long long)n,
                     (unsigned long long)GPT_MIN_SECTORS);
        return -1;
    }

    /* firmware BlockIO when available (the real machine's drive needs
     * it - see the file header) */
    if (bio_find(&bio, n) == 0)
        return gpt_write_tables(disk_i, n, &bio);
    return gpt_write_tables(disk_i, n, NULL);
}

/* Does the nth whole-disk firmware BlockIO handle large enough for the
 * GPT layout exist? On success *sectors receives the firmware's media
 * size. 0 on success. */
int gpt_fw_probe(UINTN idx, UINT64 *sectors)
{
    fwio_bio_t bio;

    if (fwio_find(idx, GPT_MIN_SECTORS, &bio) != 0)
        return -1;
    *sectors = bio.bio->Media->LastBlock + 1;
    return 0;
}

/* fdisk through firmware services only: the table goes out through the
 * nth whole-disk BlockIO handle and Velox's AHCI driver never runs -
 * sharing the controller with it makes the firmware's writes vanish
 * (verified: the same writes land when the controller is untouched). */
int gpt_fw_create(UINTN idx)
{
    fwio_bio_t bio;
    UINT64 n;

    if (fwio_find(idx, GPT_MIN_SECTORS, &bio) != 0) {
        cprintf_attr(ATTR_ERR, "gpt: no firmware block IO handle %llu\n",
                     (unsigned long long)idx);
        return -1;
    }
    n = bio.bio->Media->LastBlock + 1;
    if (n == 0 || n > 0xFFFFFFFFULL || n < GPT_MIN_SECTORS) {
        cprintf_attr(ATTR_ERR, "gpt: firmware disk %llu: %llu sectors - "
                     "unusable (need >= %llu, <= 0xFFFFFFFF)\n",
                     (unsigned long long)idx, (unsigned long long)n,
                     (unsigned long long)GPT_MIN_SECTORS);
        return -1;
    }
    return gpt_write_tables((int)idx, n, &bio);
}

