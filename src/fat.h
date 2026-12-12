#pragma once
#include "uefi.h"

/*
 * FAT volume reader (v0.7): FAT12, FAT16 and FAT32, long file names.
 *
 * Read-only, built on the disk layer's partition-relative reads. All
 * DMA goes through the volume's bounce buffers (physically contiguous
 * mem_alloc_pages pages); assembled names are truncated to FAT_NAME_MAX
 * and non-ASCII characters become '?'. The FAT type follows the
 * cluster count (spec rule), with the System-ID label trusted only to
 * keep a small forced FAT16 on 16-bit entries.
 */

#define FAT_NAME_MAX 128
#define FAT_LS_MAX   256

typedef struct {
    int    disk, part;
    int    bits;                 /* 12, 16 or 32 */
    UINT32 bps, spc;
    UINT32 reserved, nfats, fatsz;
    UINT64 total_sectors;        /* partition size in 512 B sectors */
    UINT64 data_start;           /* partition-relative LBA of cluster 2 */
    UINT32 root_cluster;         /* FAT32 */
    UINT64 root_lba, root_nent;  /* FAT16 fixed root directory */
    UINT32 nclusters;
    UINT8 *boot_buf, *fat_buf, *dir_buf;   /* DMA bounce buffers */
} fat_vol_t;

typedef struct {
    char   name[FAT_NAME_MAX];
    UINT32 attr;
    UINT64 size;
    UINT32 cluster;
    int    is_dir;
} fat_ent_t;

typedef struct {
    fat_ent_t ent;
    UINT32  cluster;             /* current cluster; 0 = not started */
    UINT64  pos;                 /* bytes consumed so far */
    UINT32  c_off;               /* byte offset within current cluster */
} fat_file_t;

/* Mount partition (disk_i, part_i) of the disk registry; 0 on success */
int  fat_mount(int disk_i, int part_i, fat_vol_t *v);
void fat_unmount(fat_vol_t *v);

/* List directory `path` ("" or "/" = volume root) into ents[max];
 * returns the entry count, <0 on error; *overflow set when truncated */
int  fat_ls(fat_vol_t *v, const char *path, fat_ent_t *ents, int max,
            int *overflow);

/* Open a file for reading; directories and labels are refused */
int  fat_open(fat_vol_t *v, const char *path, fat_file_t *f);

/* Read up to `max` bytes at the file position into buf. buf must have
 * room for ceil(max / bps) * bps bytes (sector rounding). *got returns
 * the bytes produced; 0 means end of file. */
int  fat_read(fat_vol_t *v, fat_file_t *f, UINT8 *buf, UINT32 max,
              UINT32 *got);