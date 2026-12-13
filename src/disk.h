#pragma once
#include "uefi.h"

/*
 * Disk registry (v0.7): one entry per usable AHCI disk, each with its
 * partition table scanned (GPT first, else MBR) and every partition
 * probed for FAT (12/16/32). The first FAT partition becomes the
 * default volume for `ls`/`cat`; a "disk:part" selector picks another.
 */

#define DISK_MAX_PARTS 8

typedef struct {
    UINT64 start_lba;
    UINT64 n_sectors;
    UINT8  type;          /* MBR type byte; 0 for GPT entries */
    int    gpt;
    char   label[64];     /* GPT name (ASCII), "" otherwise */
    int    fat;           /* 0 = none/unsupported, 12, 16, 32 */
} disk_part_t;

typedef struct {
    int         ahci_idx;
    char        model[41];
    UINT64      sectors;  /* 0 = unknown */
    int         gpt;
    int         usable;
    int         nparts;
    disk_part_t parts[DISK_MAX_PARTS];
} disk_t;

/* Scan once (PCI + AHCI + partitions + FAT probes); returns the number
 * of usable disks. Repeat calls are free. */
int   disk_init(void);
int   disk_count(void);
int   disk_started(void);   /* 1 once the AHCI engine is Velox's */
disk_t *disk_at(int i);

/* Raw read at absolute LBA; 0 on success */
int   disk_read(int disk_i, UINT64 lba, UINT32 n, void *buf);

/* Raw write at absolute LBA; 0 on success */
int   disk_write(int disk_i, UINT64 lba, UINT32 n, const void *buf);

/* Re-read one disk's on-disk tables and rebuild its cached partition
 * list (and FAT probes); 0 on success. Use after rewriting a layout
 * (fdisk) so `disk` shows the new state without a reboot. */
int   disk_rescan(int disk_i);

/* Read at partition-relative LBA */
int   disk_read_part(int disk_i, int part_i, UINT64 rel_lba,
                     UINT32 n, void *buf);

/* First FAT partition (any of 12/16/32); fills indices, returns 1
 * if there is one */
int   disk_default_fat_part(int *disk_out, int *part_out);