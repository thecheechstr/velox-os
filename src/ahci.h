#pragma once
#include "uefi.h"

/*
 * Minimal AHCI driver (v0.7): polling, DMA reads + IDENTIFY.
 *
 * One controller (the first PCI class 0x01/0x06 device), all its
 * implemented ports. Each port that reports a device gets a command
 * list, a command table and a FIS receive buffer; reads go out as
 * READ DMA EXT (0x25) and the device identity as IDENTIFY DEVICE
 * (0xEC) - over AHCI both are DMAed through the PRDT by the HBA -
 * with a single PRDT entry (callers pass buffers from
 * mem_alloc_pages, which are physically contiguous). Completion
 * is polled on PxIS - no interrupts, no NCQ, no writes, no port
 * multipliers. Firmware is never reset wholesale; each port's engine
 * is stopped and re-initialized under us instead.
 */

typedef struct {
    int             port;         /* port number */
    int             alive;        /* engine started and a probe read worked */
    UINT64          sig;          /* PxSIG */
    char            model[41];    /* IDENTIFY words 27-46, NUL-terminated */
    char            firmware[9];  /* words 23-26 */
    char            serial[21];   /* words 10-19 */
    UINT64          sectors;      /* capacity in 512 B sectors; 0 = unknown */
    int             lba48;        /* device reports LBA48 support */
    volatile UINT8 *regs;         /* mapped port register block */
    UINT64          clb_pa, tbl_pa, fis_pa;   /* physical, for the HBA */
    UINT8          *clb_va;       /* command list: 32 slots x 32 B */
    UINT8          *tbl_va;       /* command table: 128 B header + PRDTs */
    UINT8          *fis_va;       /* FIS receive buffer: 256 B */
} ahci_disk_t;

int  ahci_init(void);                 /* -> number of disks with devices */
int  ahci_disk_count(void);
ahci_disk_t *ahci_disk_at(int i);

/* IDENTIFY DEVICE into d->model/firmware/serial/sectors; 0 on success */
int  ahci_identify(ahci_disk_t *d);

/* Read `sectors` 512 B sectors at `lba` into buf. buf must be a
 * physically contiguous mem_alloc_pages buffer (the PRDT describes it
 * as one physical run). 0 on success, <0 on error/timeout. */
int  ahci_read(ahci_disk_t *d, UINT64 lba, UINT32 sectors, void *buf);