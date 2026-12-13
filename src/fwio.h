#pragma once
#include "uefi.h"

/*
 * Firmware BlockIO transport - the UEFI-phase policy (see the gpt.c
 * file header): Velox's UEFI-phase disk writes go through the
 * firmware's own block-IO driver and never through Velox's AHCI
 * engine. Sharing the controller is fatal: once disk_init has
 * reprogrammed the engine, the firmware's writes silently vanish
 * (verified on QEMU), and the real machine's drive stalls the AHCI
 * DMA-write path outright.
 */

typedef struct {
    EFI_BLOCK_IO_PROTOCOL *bio;
    UINT64                 media_id;
} fwio_bio_t;

/* The nth whole-disk (LogicalPartition == 0) 512-byte BlockIO handle
 * with at least min_sectors sectors; 0 on success, -1 when there is
 * no such handle. Too-small handles are skipped - they are not valid
 * targets (and on QEMU the small virtio ESP enumerates first). The
 * firmware's own media size is the source of truth on this path. */
int fwio_find(UINTN idx, UINT64 min_sectors, fwio_bio_t *out);

/* Write `nsecs` 512 B sectors at `lba`, flush, then read them back and
 * compare: copies src to scratch, writes it, flushes, re-fills scratch
 * with a sentinel, reads it back and compares. `tag` names the caller
 * in the diagnostics ("gpt", "wipe", "format"). scratch must be
 * firmware-allocated (gBS->AllocatePool) and at least nsecs*512 bytes.
 * 0 on success, -1 on any failure (the region and the EFI status are
 * reported).
 *
 * The sentinel matters: a ReadBlocks that reports success without
 * filling the buffer must not pass the compare - that is exactly how
 * the shared-controller write loss showed itself. */
int fwio_wrv(fwio_bio_t *bio, const char *tag, UINT64 lba,
             UINT32 nsecs, const UINT8 *src, UINT8 *scratch);