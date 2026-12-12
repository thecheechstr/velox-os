/*
 * Velox OS - FAT12/16/32 read-only volume driver (v0.7).
 *
 * Geometry follows the BIOS Parameter Block of the partition's boot
 * sector; only the fields the reader actually needs are consulted
 * (bps, spc, reserved, nfats, FAT size, root geometry, total sectors),
 * so mformat- and mkfs.vfat-built volumes behave the same. The FAT
 * type follows the cluster count (spec: < 4085 -> FAT12, < 65525 ->
 * FAT16, else FAT32), with the System-ID label trusted only to keep a
 * small-but-forced FAT16 volume on 16-bit entries. Long file names
 * (Windows LFN entries) take precedence over the 8.3 alias; both are
 * matched case-insensitively.
 *
 * The LFN entry layout below was verified byte-for-byte against real
 * mformat/mcopy output: sequence at 0x00 (bits 5:0 = chunk index,
 * chunks stored back-to-front so the index - not the walk order -
 * gives the position), characters 1-5 at 0x01..0x0A, attribute 0F 00
 * at 0x0B, the one-byte name checksum at 0x0D (rol7-and-add over the
 * 11 alias bytes), characters 6-11 at 0x0E..0x19, reserved at 0x1A,
 * characters 12-13 at 0x1C..0x1F. Padding is 0x0000 or 0xFFFF.
 *
 * All disk traffic goes through the three DMA bounce buffers owned by
 * the volume (physically contiguous, identity-mapped - the AHCI PRDT
 * contract). Directory and FAT sector reads are one 512 B sector at a
 * time; file data is read a cluster at a time straight into the
 * caller's buffer.
 */
#include "fat.h"
#include "disk.h"
#include "mem.h"
#include "string.h"

#define ATTR_READ_ONLY 0x01
#define ATTR_HIDDEN    0x02
#define ATTR_SYSTEM    0x04
#define ATTR_VOLUME_ID 0x08
#define ATTR_LFN       0x0F
#define ATTR_DIRECTORY 0x10

#define FAT12_MAX_CLUSTERS 4085
#define FAT16_MAX_CLUSTERS 65525

#define DIR_ENT_SZ 32
#define DIR_ENTS_PER_SEC (512 / DIR_ENT_SZ)
#define LFN_MAX_CHUNKS 20          /* 20 x 13 = 260 chars, the max */

static UINT16 ld16(const UINT8 *p) { return (UINT16)(p[0] | (p[1] << 8)); }
static UINT32 ld32(const UINT8 *p)
{
    return (UINT32)p[0] | ((UINT32)p[1] << 8) | ((UINT32)p[2] << 16) |
           ((UINT32)p[3] << 24);
}

/* ---- FAT chain ---- */

/* Next cluster in the chain; 0xFFFFFFFF means end. The entry may
 * straddle a 512 B sector boundary (on 4 KiB-sector volumes, and for
 * FAT12's 1.5-byte entries at any offset 511), so two sectors are
 * always read around it. */
static UINT32 fat_next_cluster(fat_vol_t *v, UINT32 c)
{
    UINT32 val;

    if (v->bits == 12) {
        /* 12-bit entries: cluster c lives at byte c + c/2 (1.5 bytes
         * each). Odd clusters use the high 12 bits of the pair, even
         * clusters the low 12; both halves are in the two sectors
         * read below, including the straddling case. */
        UINT64 foff = (UINT64)c + ((UINT64)c >> 1);
        UINT64 lba  = v->reserved + (foff >> 9);
        UINT32 off  = (UINT32)(foff & 511);

        if (disk_read_part(v->disk, v->part, lba, 2, v->fat_buf) != 0)
            return 0xFFFFFFFFu;
        val = (c & 1) ? (ld16(v->fat_buf + off) >> 4)
                      : (ld16(v->fat_buf + off) & 0x0FFF);
        if (val >= 0xFF8)
            return 0xFFFFFFFFu;                 /* end of chain (FAT12) */
        return val;
    }

    UINT32 esz  = (v->bits == 32) ? 4 : 2;
    UINT64 foff = (UINT64)c * esz;              /* byte offset in FAT 1 */
    UINT64 lba  = v->reserved + (foff >> 9);
    UINT32 off  = (UINT32)(foff & 511);

    if (disk_read_part(v->disk, v->part, lba, 2, v->fat_buf) != 0)
        return 0xFFFFFFFFu;

    if (v->bits == 32) {
        val = ld32(v->fat_buf + off) & 0x0FFFFFFFu;
    } else {
        val = ld16(v->fat_buf + off);
        if (val >= 0xFFF8)
            return 0xFFFFFFFFu;                 /* end of chain (FAT16) */
    }
    return val;
}

/* ---- directory entry handling ---- */

/* LFN checksum over the 11 bytes of the 8.3 alias (MS algorithm:
 * rotate-left-7 and add, per byte). Verified against mcopy output. */
static UINT8 lfn_checksum(const UINT8 *sfn)
{
    UINT8 sum = 0;
    for (int i = 0; i < 11; i++)
        sum = (UINT8)((sum >> 1) | (sum << 7)) + sfn[i];
    return sum;
}

/* LFN fragments accumulate here across calls; the chunk index from
 * the sequence byte places each fragment, so the walk order on disk
 * (back-to-front) does not matter. The checksum byte lives at 0x0D of
 * the LFN entries (the 8.3 entry's 0x0D is CrtTimeTenth, not the
 * checksum - mformat zeroes it). */
typedef struct {
    char  text[LFN_MAX_CHUNKS][16];
    int   have[LFN_MAX_CHUNKS];
    int   any;
    UINT8 csum;
} lfn_state_t;

/* Clear the per-name LFN accumulator. Must run after every completed
 * (or abandoned) name: a stale have[]/text[] chunk left by a previous,
 * longer LFN name would otherwise be concatenated onto a shorter one
 * (e.g. a 32-char name followed by a 25-char one in the same dir). */
static void lfn_reset(lfn_state_t *st)
{
    st->any = 0;
    for (int i = 0; i < LFN_MAX_CHUNKS; i++)
        st->have[i] = 0;
}

static int entry_is_lfn(const UINT8 *e)
{
    return (e[0x0B] & ATTR_LFN) == ATTR_LFN;
}

/* Parse one 32 B directory entry. Returns: 1 = normal entry filled in
 * *out, 0 = LFN fragment absorbed, -1 = skip (end-of-table, deleted,
 * volume label). */
static int fat_parse_ent(const UINT8 *e, fat_ent_t *out, lfn_state_t *st)
{
    if (e[0] == 0x00)
        return -1;                             /* end of directory */
    if (e[0] == (UINT8)0xE5) {
        lfn_reset(st);                         /* orphan any pending LFN */
        return -1;                             /* deleted entry */
    }

    if (entry_is_lfn(e)) {
        UINT8 seq = e[0];
        if (seq & 0x80)
            return -1;                         /* invalid fragment */
        int idx = (seq & 0x3F) - 1;            /* chunk position */
        if (idx < 0 || idx >= LFN_MAX_CHUNKS)
            return -1;

        /* 13 UTF-16 chars at 0x01,0x03,..,0x09 / 0x0E..0x18 / 0x1C,0x1E */
        static const int offs[13] = {
            1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
        };
        char *dst = st->text[idx];
        int n = 0;
        for (int i = 0; i < 13; i++) {
            UINT16 c = ld16(e + offs[i]);
            if (!c || c == 0xFFFF)             /* terminator / padding */
                break;
            if (n < 15)
                dst[n++] = (c >= 32 && c < 127) ? (char)c : '?';
        }
        dst[n] = '\0';
        st->have[idx] = 1;
        st->any = 1;
        st->csum = e[0x0D];
        return 0;
    }

    if (e[0x0B] & ATTR_VOLUME_ID) {
        lfn_reset(st);                         /* a label ends any name */
        return -1;                             /* volume label */
    }

    char sfn[12];
    for (int i = 0; i < 11; i++)
        sfn[i] = (char)e[i];
    sfn[11] = '\0';

    out->attr    = e[0x0B];
    out->is_dir  = (out->attr & ATTR_DIRECTORY) ? 1 : 0;
    out->size    = ld32(e + 0x1C);             /* 32-bit size field */
    out->cluster = (ld16(e + 0x14) << 16) | ld16(e + 0x1A);

    /* name: prefer a checksum-valid LFN, else the 8.3 alias */
    int have_lfn = 0;
    if (st->any && lfn_checksum((const UINT8 *)sfn) == st->csum) {
        UINTN len = 0;
        for (int i = 0; i < LFN_MAX_CHUNKS; i++) {
            if (!st->have[i])
                break;                         /* gaps end the name */
            UINTN cl = velox_strlen(st->text[i]);
            if (len + cl >= FAT_NAME_MAX)
                break;
            velox_memcpy(out->name + len, st->text[i], cl);
            len += cl;
        }
        if (len) {
            out->name[len] = '\0';
            have_lfn = 1;
        }
    }
    lfn_reset(st);                             /* per-name: no chunk leaks */
    if (have_lfn)
        return 1;

    /* 8.3 alias: trim the name and extension parts independently */
    UINTN nn = 8, ne = 3;
    while (nn && sfn[nn - 1] == ' ')
        nn--;
    while (ne && sfn[8 + ne - 1] == ' ')
        ne--;
    if (nn == 0)
        return -1;                             /* blank name: junk */
    if (ne) {
        if (nn + 1 + ne >= FAT_NAME_MAX)
            nn = FAT_NAME_MAX - ne - 2;
        velox_memcpy(out->name, sfn, nn);
        out->name[nn++] = '.';
        velox_memcpy(out->name + nn, sfn + 8, ne);
        out->name[nn + ne] = '\0';
    } else {
        velox_memcpy(out->name, sfn, nn);
        out->name[nn] = '\0';
    }
    return 1;
}

/* ---- directory iteration ---- */

/* Callback for fat_enum_dir: return non-zero to stop the walk. */
typedef int (*fat_enum_cb)(fat_vol_t *v, fat_ent_t *ent, void *ctx);

/* Walk one directory (dir_cluster == 0 means the volume root) and call
 * cb for each parseable entry. Returns 0 when the directory was walked
 * to its end, <0 on I/O error. */
static int fat_enum_dir(fat_vol_t *v, UINT32 dir_cluster,
                        fat_enum_cb cb, void *ctx)
{
    lfn_state_t st;
    velox_memset(&st, 0, sizeof(st));

    /* root of a FAT12/16 volume is a fixed-area directory */
    if (dir_cluster == 0 && v->bits != 32) {
        UINT64 nent_secs = ((UINT64)v->root_nent * DIR_ENT_SZ + 511) / 512;
        for (UINT64 s = 0; s < nent_secs; s++) {
            if (disk_read_part(v->disk, v->part, v->root_lba + s, 1,
                               v->dir_buf) != 0)
                return -1;
            for (int i = 0; i < DIR_ENTS_PER_SEC; i++) {
                const UINT8 *e = v->dir_buf + i * DIR_ENT_SZ;
                if (e[0] == 0x00)
                    return 0;                  /* end of table */
                fat_ent_t ent;
                velox_memset(&ent, 0, sizeof(ent));
                int r = fat_parse_ent(e, &ent, &st);
                if (r == 1 && cb(v, &ent, ctx))
                    return 0;
            }
        }
        return 0;
    }

    UINT32 cluster = (dir_cluster == 0) ? v->root_cluster : dir_cluster;
    for (UINT32 c = 0; c <= v->nclusters; c++) {
        if (cluster < 2 || cluster >= v->nclusters + 2)
            return 0;                          /* chain ended */
        UINT64 base = v->data_start + (UINT64)(cluster - 2) * v->spc;
        for (UINT32 s = 0; s < v->spc; s++) {
            if (disk_read_part(v->disk, v->part, base + s, 1,
                               v->dir_buf) != 0)
                return -1;
            for (int i = 0; i < DIR_ENTS_PER_SEC; i++) {
                const UINT8 *e = v->dir_buf + i * DIR_ENT_SZ;
                if (e[0] == 0x00)
                    return 0;                  /* end of table */
                fat_ent_t ent;
                velox_memset(&ent, 0, sizeof(ent));
                int r = fat_parse_ent(e, &ent, &st);
                if (r == 1 && cb(v, &ent, ctx))
                    return 0;
            }
        }
        cluster = fat_next_cluster(v, cluster);
    }
    return 0;
}

/* ---- name matching ---- */

static int name_eq(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'a' && ca <= 'z') ca -= 32;
        if (cb >= 'a' && cb <= 'z') cb -= 32;
        if (ca != cb)
            return 0;
        a++; b++;
    }
    return *a == '\0' && *b == '\0';
}

/* ---- mount ---- */

int fat_mount(int disk_i, int part_i, fat_vol_t *v)
{
    velox_memset(v, 0, sizeof(*v));
    v->disk = disk_i;
    v->part = part_i;

    v->boot_buf = (UINT8 *)(UINTN)mem_alloc_pages(1);
    v->fat_buf  = (UINT8 *)(UINTN)mem_alloc_pages(1);
    v->dir_buf  = (UINT8 *)(UINTN)mem_alloc_pages(1);

    if (disk_read_part(disk_i, part_i, 0, 1, v->boot_buf) != 0)
        goto fail;

    const UINT8 *b = v->boot_buf;
    if (b[510] != 0x55 || b[511] != 0xAA)
        goto fail;                             /* no boot sector signature */

    v->bps       = ld16(b + 11);
    v->spc       = b[13];
    v->reserved  = ld16(b + 14);
    v->nfats     = b[16];
    v->root_nent = ld16(b + 17);               /* FAT16 only */
    UINT32 tot16   = ld16(b + 19);
    UINT32 fatsz16 = ld16(b + 22);
    UINT32 tot32   = ld32(b + 32);
    UINT32 fatsz32 = ld32(b + 36);
    v->root_cluster = ld32(b + 44);            /* FAT32 only */

    /* geometry sanity */
    if (v->bps != 512 && v->bps != 1024 && v->bps != 2048 && v->bps != 4096)
        goto fail;
    if (!v->spc || v->reserved < 1 ||
        (v->nfats != 1 && v->nfats != 2))
        goto fail;

    v->total_sectors = tot16 ? tot16 : tot32;
    if (!v->total_sectors)
        goto fail;

    /* FAT type detection: the FAT32 BPB fields (0x24..0x2F) overlap
     * with the serial/label bytes that mformat-style FAT16 boot
     * sectors leave there, so "non-zero" is not enough - the FAT32
     * fields must also be plausible (FAT size inside the volume, root
     * cluster a real cluster number). */
    if (fatsz32 && fatsz32 < v->total_sectors && v->root_cluster >= 2) {
        v->bits  = 32;
        v->fatsz = fatsz32;
    } else if (fatsz16 && fatsz16 < v->total_sectors) {
        v->bits  = 16;
        v->fatsz = fatsz16;
    } else {
        goto fail;
    }

    if (v->bits == 16) {
        UINT64 root_secs = ((UINT64)v->root_nent * DIR_ENT_SZ +
                            v->bps - 1) / v->bps;
        v->root_lba   = v->reserved + (UINT64)v->nfats * v->fatsz;
        v->data_start = v->root_lba + root_secs;
    } else {
        v->data_start = v->reserved + (UINT64)v->nfats * v->fatsz;
    }
    if (v->data_start >= v->total_sectors)
        goto fail;

    v->nclusters = (UINT32)((v->total_sectors - v->data_start) / v->spc);
    if (v->nclusters < 1)
        goto fail;
    if (v->bits == 16 && v->nclusters >= FAT16_MAX_CLUSTERS)
        goto fail;                             /* really FAT32, fields lie */
    if (v->nclusters < FAT12_MAX_CLUSTERS) {
        /* small volume: the spec's cluster-count rule says FAT12,
         * unless the boot sector's System-ID field says "FAT16" -
         * a formatter forced below the count threshold keeps 16-bit
         * entries, and the label is the only way to know. A FAT32
         * BPB with this few clusters is junk. */
        if (v->bits == 32)
            goto fail;
        if (velox_memcmp(b + 0x36, "FAT16", 5) != 0)
            v->bits = 12;
    }
    return 0;

fail:
    fat_unmount(v);
    return -1;
}

void fat_unmount(fat_vol_t *v)
{
    if (v->boot_buf) { mem_free_page((UINT64)(UINTN)v->boot_buf); v->boot_buf = 0; }
    if (v->fat_buf)  { mem_free_page((UINT64)(UINTN)v->fat_buf);  v->fat_buf  = 0; }
    if (v->dir_buf)  { mem_free_page((UINT64)(UINTN)v->dir_buf);  v->dir_buf  = 0; }
}

/* ---- listing / lookup ---- */

typedef struct {
    const char *want;          /* NULL = list everything */
    fat_ent_t *ents;
    int max;
    int count;
    int overflow;
    fat_ent_t found;
    int found_ok;
} ls_ctx_t;

static int ls_cb(fat_vol_t *v, fat_ent_t *ent, void *ctxp)
{
    ls_ctx_t *c = (ls_ctx_t *)ctxp;
    (void)v;

    if (c->want) {
        if (!name_eq(ent->name, c->want))
            return 0;
        c->found  = *ent;
        c->found_ok = 1;
        return 1;                             /* stop: found it */
    }
    if (c->count < c->max) {
        c->ents[c->count++] = *ent;
    } else {
        c->overflow = 1;
        return 1;                             /* stop: array full */
    }
    return 0;
}

/* Resolve a path ("/" or "" = root). Intermediate components must be
 * directories; the final component may be a file or directory.
 * Fills *out with the entry and returns 0; -1 when not found or the
 * path descends through a file. */
static int fat_resolve(fat_vol_t *v, const char *path, fat_ent_t *out)
{
    char buf[FAT_NAME_MAX * 4];
    UINTN plen = velox_strlen(path);
    if (plen >= sizeof(buf))
        return -1;
    velox_memcpy(buf, path, plen + 1);

    UINT32 dir = 0;                           /* 0 = volume root */
    UINTN i = 0;

    for (;;) {
        char seg[FAT_NAME_MAX];
        UINTN n = 0;
        while (buf[i] && buf[i] != '/') {
            if (n + 1 < sizeof(seg))
                seg[n++] = buf[i];
            i++;
        }
        seg[n] = '\0';
        while (buf[i] == '/')
            i++;
        int last = (buf[i] == '\0');

        if (n == 0) {
            if (last)
                break;                        /* trailing slash / empty */
            continue;                         /* skip duplicate slashes */
        }
        if (n >= FAT_NAME_MAX)
            return -1;

        ls_ctx_t c;
        velox_memset(&c, 0, sizeof(c));
        c.want = seg;
        if (fat_enum_dir(v, dir, ls_cb, &c) != 0)
            return -1;
        if (!c.found_ok)
            return -1;

        if (last) {
            *out = c.found;
            return 0;
        }
        if (!c.found.is_dir)
            return -1;
        dir = c.found.cluster;
    }

    /* empty path: the root itself - synthesize a directory entry */
    velox_memset(out, 0, sizeof(*out));
    out->is_dir  = 1;
    out->cluster = (v->bits == 32) ? v->root_cluster : 0;
    out->attr    = ATTR_DIRECTORY;
    return 0;
}

int fat_ls(fat_vol_t *v, const char *path, fat_ent_t *ents, int max,
           int *overflow)
{
    fat_ent_t target;
    if (fat_resolve(v, path, &target) != 0)
        return -1;
    if (!target.is_dir)
        return -1;

    ls_ctx_t c;
    velox_memset(&c, 0, sizeof(c));
    c.ents = ents;
    c.max  = max;
    if (fat_enum_dir(v, target.cluster, ls_cb, &c) != 0)
        return -1;
    if (overflow)
        *overflow = c.overflow;
    return c.count;
}

/* ---- file access ---- */

int fat_open(fat_vol_t *v, const char *path, fat_file_t *f)
{
    fat_ent_t ent;
    if (fat_resolve(v, path, &ent) != 0)
        return -1;
    if (ent.is_dir || (ent.attr & ATTR_VOLUME_ID))
        return -1;

    velox_memset(f, 0, sizeof(*f));
    f->ent = ent;
    return 0;
}

int fat_read(fat_vol_t *v, fat_file_t *f, UINT8 *buf, UINT32 buf_size,
             UINT32 *got)
{
    UINT32 cbytes = v->spc * v->bps;
    *got = 0;

    if (f->pos >= f->ent.size)
        return 0;                             /* EOF */
    if (buf_size < cbytes)
        return -1;                            /* caller buffer too small */
    if (f->ent.cluster < 2)
        return -1;                            /* empty/odd file */

    if (f->cluster == 0) {
        f->cluster = f->ent.cluster;
        f->c_off   = 0;
    }

    UINT64 lba = v->data_start + (UINT64)(f->cluster - 2) * v->spc;
    if (disk_read_part(v->disk, v->part, lba, v->spc, buf) != 0)
        return -1;

    UINT64 chunk = (UINT64)cbytes - f->c_off;
    UINT64 avail = f->ent.size - f->pos;
    if (chunk > avail)
        chunk = avail;
    *got = (UINT32)chunk;

    f->pos   += chunk;
    f->c_off += (UINT32)chunk;
    if (f->c_off >= cbytes) {
        f->cluster = fat_next_cluster(v, f->cluster);
        f->c_off   = 0;
    }
    return 0;
}