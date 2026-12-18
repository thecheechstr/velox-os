#pragma once
#include <stdint.h>

/*
 * Velox v1.0 kernel - AHCI driver (M2.2).
 *
 * Port of the preloader's src/ahci.c (polling, DMA reads/writes +
 * IDENTIFY) onto the kernel's own foundations: register access is a
 * plain identity pointer (kmmu maps every PCI BAR uncached), DMA
 * buffers come from the kernel PMM (physically contiguous, phys ==
 * VA), bounded waits run off the handoff's TSC calibration. The
 * hard-won quirks carry over verbatim: the engine reset that
 * recovers a port wedged by an abandoned command, the HBDS/HBFS bus
 * error checks, and the tolerant IDENTIFY (the real board's drive
 * answers it with a PIO Setup FIS this DMA-oriented poll cannot
 * complete, so identity may stay unknown and the GPT supplies the
 * capacity instead).
 *
 * Writes are included (same command layer as reads); x86 DMA is
 * cache-coherent, so buffers need no flush.
 */
typedef struct {
    int             port;         /* port number */
    int             alive;        /* engine started and a probe read worked */
    uint64_t        sig;          /* PxSIG */
    char            model[41];    /* IDENTIFY words 27-46, NUL-terminated */
    char            firmware[9];  /* words 23-26 */
    char            serial[21];   /* words 10-19 */
    uint64_t        sectors;      /* capacity in 512 B sectors; 0 = unknown */
    int             lba48;        /* device reports LBA48 support */
    volatile uint8_t *regs;       /* mapped port register block */
    uint64_t        clb_pa, tbl_pa, fis_pa;   /* physical, for the HBA */
    uint8_t         *clb_va;      /* command list: 32 slots x 32 B */
    uint8_t         *tbl_va;      /* command table: 128 B header + PRDTs */
    uint8_t         *fis_va;      /* FIS receive buffer: 256 B */
} kakhi_disk_t;

int  kakhi_init(void);                 /* -> number of disks with devices */
int  kakhi_disk_count(void);
kakhi_disk_t *kakhi_disk_at(int i);

/* IDENTIFY DEVICE into d->model/firmware/serial/sectors; 0 on success */
int  kakhi_identify(kakhi_disk_t *d);

/* Read `sectors` 512 B sectors at `lba` into buf. buf must be a
 * physically contiguous kpmm_alloc_page buffer (the PRDT describes it
 * as one physical run). 0 on success, <0 on error/timeout. */
int  kakhi_read(kakhi_disk_t *d, uint64_t lba, uint32_t sectors, void *buf);

/* Write `sectors` 512 B sectors at `lba` from buf (same buffer
 * contract as kakhi_read). 0 on success, <0 on error/timeout. */
int  kakhi_write(kakhi_disk_t *d, uint64_t lba, uint32_t sectors,
                 const void *buf);
