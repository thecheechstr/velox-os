/*
 * Velox OS - disk registry and partition scan (v0.7).
 *
 * GPT is preferred (LBA 1, "EFI PART"); otherwise the MBR at LBA 0.
 * Every partition gets a FAT mount probe so `ls`/`cat` can pick the
 * first FAT volume (12/16/32) without the user naming it.
 */
#include "disk.h"
#include "ahci.h"
#include "fat.h"
#include "mem.h"
#include "string.h"
#include "panic.h"
#include "printf.h"
#include "uefi.h"

#define DISK_MAX 8

static disk_t g_disks[DISK_MAX];
static int    g_ndisks;
static int    g_init_done;

static UINT32 ld32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
           ((UINT32)p[3] << 24);
}
static UINT64 ld64(const UINT8 *p)
{
    return (UINT64)ld32(p) | ((UINT64)ld32(p + 4) << 32);
}

/* ESP type GUID (C12A7328-F81F-11D2-BA4B-00A0C93EC93B), little-endian
 * layout as stored in the GPT - the same constant gpt.c writes */
static const UINT8 g_esp_type[16] = {
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B,
};

static void gpt_name_ascii(char *dst, UINTN dsize, const UINT8 *utf16)
{
    UINTN i = 0, o = 0;

    while (i + 1 < 72 && o + 1 < dsize) {
        UINT16 c = (UINT16)(utf16[i] | (utf16[i + 1] << 8));
        if (!c)
            break;
        dst[o++] = (c >= 32 && c < 127) ? (char)c : '?';
        i += 2;
    }
    dst[o] = '\0';
}

static void scan_gpt(int disk_i, disk_t *d, UINT8 *b1)
{
    /* GPT header (92 bytes): signature@0x00, ..., LastUsableLBA@0x30,
     * Disk GUID@0x38 (16 bytes - easy to forget), PartitionEntryLBA@0x48,
     * NumberOfPartitionEntries@0x50, SizeOfPartitionEntry@0x54 */
    UINT64 entry_lba = ld64(b1 + 0x48);
    UINT32 nent      = ld32(b1 + 0x50);
    UINT32 esz       = ld32(b1 + 0x54);
    UINT64 last      = ld64(b1 + 0x30);

    if (esz < 128 || nent == 0 || nent > 512)
        return;                             /* implausible header */
    if (d->sectors == 0 && last)
        d->sectors = last + 1;

    UINT64 table_bytes = (UINT64)nent * esz;
    UINT64 table_secs  = (table_bytes + 511) / 512;
    UINT64 npages      = (table_bytes + 4095) / 4096 + 1;
    UINT8 *tab = (UINT8 *)(UINTN)mem_alloc_pages(npages);

    if (disk_read(disk_i, entry_lba, (UINT32)table_secs, tab) != 0) {
        mem_free_page((UINT64)(UINTN)tab);
        return;
    }
    for (UINT32 e = 0; e < nent && d->nparts < DISK_MAX_PARTS; e++) {
        const UINT8 *en = tab + (UINT64)e * esz;
        int empty = 1;
        for (int i = 0; i < 16; i++)
            if (en[i]) { empty = 0; break; }
        if (empty)
            continue;                       /* unused slot */

        /* entry layout: TypeGUID@0x00, UniqueGUID@0x10, StartLBA@0x20,
         * EndLBA@0x28, Attributes@0x30, Name@0x38 (UTF-16LE, 72 B) */
        UINT64 start = ld64(en + 0x20);
        UINT64 end   = ld64(en + 0x28);
        disk_part_t *p = &d->parts[d->nparts++];

        p->start_lba = start;
        p->n_sectors = (end >= start) ? end - start + 1 : 0;
        p->type      = 0;
        p->gpt       = 1;
        p->fat       = 0;
        gpt_name_ascii(p->label, sizeof(p->label), en + 0x38);
        if (velox_memcmp(en, g_esp_type, 16) == 0 && !p->label[0])
            velox_memcpy(p->label, "EFI System Partition", 21);
    }
    mem_free_page((UINT64)(UINTN)tab);
}

static void scan_mbr(disk_t *d, UINT8 *b0)
{
    if (b0[510] != 0x55 || b0[511] != 0xAA)
        return;
    for (int i = 0; i < 4 && d->nparts < DISK_MAX_PARTS; i++) {
        const UINT8 *e = b0 + 446 + i * 16;
        if (!e[4])
            continue;
        disk_part_t *p = &d->parts[d->nparts++];
        p->start_lba = ld32(e + 8);
        p->n_sectors = ld32(e + 12);
        p->type      = e[4];
        p->gpt       = 0;
        p->fat       = 0;
        p->label[0]  = '\0';
    }
}

static int disk_of(const disk_t *d)
{
    /* partition probes address the registry by disk index; the ahci
     * index is translated inside disk_read_part */
    return (int)(d - g_disks);
}

/* mount-probe every partition; remember which ones are FAT */
static void probe_fat(disk_t *d)
{
    for (int i = 0; i < d->nparts; i++) {
        fat_vol_t v;
        if (fat_mount(disk_of(d), i, &v) == 0) {
            d->parts[i].fat = v.bits;
            fat_unmount(&v);
        }
    }
}

int disk_init(void)
{
    if (g_init_done)
        return g_ndisks;
    g_init_done = 1;


    int n = ahci_init();
    for (int i = 0; i < n && g_ndisks < DISK_MAX; i++) {
        ahci_disk_t *ad = ahci_disk_at(i);
        /* register the slot before touching it: disk_read/disk_at and
         * the FAT probes address the registry by index */
        int di = g_ndisks++;
        disk_t *d = &g_disks[di];
        UINT8 *b0, *b1;

        velox_memset(d, 0, sizeof(*d));
        d->ahci_idx = i;
        d->usable   = ad->alive;
        velox_memcpy(d->model, ad->model, sizeof(d->model));
        d->sectors  = ad->sectors;

        b0 = (UINT8 *)(UINTN)mem_alloc_pages(1);
        b1 = (UINT8 *)(UINTN)mem_alloc_pages(1);
        int rc1 = disk_read(di, 1, 1, b1);
        int rc0 = disk_read(di, 0, 1, b0);
        if (rc1 == 0 && velox_memcmp(b1, "EFI PART", 8) == 0) {
            d->gpt = 1;
            scan_gpt(di, d, b1);
        } else if (rc0 == 0) {
            scan_mbr(d, b0);
        }
        mem_free_page((UINT64)(UINTN)b0);
        mem_free_page((UINT64)(UINTN)b1);

        probe_fat(d);
    }
    return g_ndisks;
}

int disk_count(void) { return g_ndisks; }

/* Has the disk layer run in this boot instance? Once it has, Velox's
 * AHCI driver has reprogrammed the shared controller and the
 * firmware's block-IO writes can silently vanish (see the gpt.c file
 * header) - fdisk warns instead of pretending the write will land. */
int disk_started(void) { return g_init_done; }

disk_t *disk_at(int i)
{
    return (i >= 0 && i < g_ndisks) ? &g_disks[i] : 0;
}

int disk_read(int disk_i, UINT64 lba, UINT32 n, void *buf)
{
    disk_t *d = disk_at(disk_i);
    ahci_disk_t *ad;

    if (!d || !d->usable)
        return -1;
    ad = ahci_disk_at(d->ahci_idx);
    if (!ad)
        return -1;
    return ahci_read(ad, lba, n, buf);
}

int disk_write(int disk_i, UINT64 lba, UINT32 n, const void *buf)
{
    disk_t *d = disk_at(disk_i);
    ahci_disk_t *ad;

    if (!d || !d->usable)
        return -1;
    ad = ahci_disk_at(d->ahci_idx);
    if (!ad)
        return -1;
    return ahci_write(ad, lba, n, buf);
}

int disk_read_part(int disk_i, int part_i, UINT64 rel_lba,
                   UINT32 n, void *buf)
{
    disk_t *d = disk_at(disk_i);

    if (!d || part_i < 0 || part_i >= d->nparts)
        return -1;
    return disk_read(disk_i, d->parts[part_i].start_lba + rel_lba, n, buf);
}

/* Re-read the on-disk tables for one disk and rebuild its cached
 * partition list (used after fdisk rewrites the layout) */
int disk_rescan(int disk_i)
{
    disk_t *d = disk_at(disk_i);
    UINT8 *b0, *b1;

    if (!d || !d->usable)
        return -1;

    velox_memset(d->parts, 0, sizeof(d->parts));
    d->nparts = 0;
    d->gpt    = 0;

    b0 = (UINT8 *)(UINTN)mem_alloc_pages(1);
    b1 = (UINT8 *)(UINTN)mem_alloc_pages(1);
    int rc1 = disk_read(disk_i, 1, 1, b1);
    int rc0 = disk_read(disk_i, 0, 1, b0);
    if (rc1 == 0 && velox_memcmp(b1, "EFI PART", 8) == 0) {
        d->gpt = 1;
        scan_gpt(disk_i, d, b1);
    } else if (rc0 == 0) {
        scan_mbr(d, b0);
    }
    mem_free_page((UINT64)(UINTN)b0);
    mem_free_page((UINT64)(UINTN)b1);

    probe_fat(d);
    return 0;
}

int disk_default_fat_part(int *disk_out, int *part_out)
{
    for (int i = 0; i < g_ndisks; i++) {
        for (int p = 0; p < g_disks[i].nparts; p++) {
            if (g_disks[i].parts[p].fat) {
                if (disk_out) *disk_out = i;
                if (part_out) *part_out = p;
                return 1;
            }
        }
    }
    return 0;
}
