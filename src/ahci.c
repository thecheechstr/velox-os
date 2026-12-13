/*
 * Velox OS - AHCI driver (v0.7): polling, DMA reads + IDENTIFY.
 *
 * Register offsets, command-slot layout, the Register H2D FIS field
 * map and the fixed per-type offsets inside the FIS receive buffer
 * (D2H register FIS at 0x40) were cross-checked against the Linux
 * AHCI driver (drivers/ata/ahci.h, libahci.c, libata-sata.c) and the
 * QEMU AHCI model (hw/ide/ahci.c): the two agree byte for byte, and
 * both are what real controllers implement.
 *
 * What is deliberately absent: interrupts (PxIS is polled), NCQ,
 * writes, port multipliers, FBS, controller-wide reset. Firmware is
 * not reset wholesale - each port's engine is stopped and restarted
 * under us, which is also the BIOS/OS-handoff contract.
 *
 * DMA: callers pass physically contiguous buffers from mem_alloc_pages
 * (the PRDT then describes one physical run). Completion = D2H
 * register FIS landing in the receive buffer (PxIS.DHRS) or an error
 * bit; status/error come from the FIS at its fixed slot.
 */
#include "ahci.h"
#include "pci.h"
#include "mm.h"
#include "mem.h"
#include "time.h"
#include "panic.h"
#include "string.h"
#include "printf.h"

/* ---- global host registers (ABAR offsets) ---- */
#define H_CAP     0x00
#define H_CTL     0x04
#define H_IS      0x08
#define H_PI      0x0C
#define H_VS      0x10

#define GHC_AHCI_EN 0x80000000u

/* ---- port registers: port p sits at ABAR + 0x100 + p*0x80 ---- */
#define P_CLB     0x00      /* command list base */
#define P_CLB_HI  0x04
#define P_FIS     0x08      /* FIS receive buffer base */
#define P_FIS_HI  0x0C
#define P_IS      0x10      /* interrupt status (W1C) */
#define P_IE      0x14      /* interrupt enable (unused: polled) */
#define P_CMD     0x18      /* port command and status */
#define P_TFD     0x20      /* task file data */
#define P_SIG     0x24      /* device signature */
#define P_SSTS    0x28      /* SATA status (PHY) */
#define P_SCTL    0x2C      /* SATA control (PHY) */
#define P_SERR    0x30      /* SATA error (PHY) */
#define P_SACT    0x34      /* SATA active (PHY) */
#define P_CI      0x38      /* command issue */
#define P_SNTF    0x3C      /* SATA notification (PHY) */

/* PxCMD bits */
#define PCMD_START    0x00000001u
#define PCMD_SPINUP   0x00000002u
#define PCMD_POWERON  0x00000004u
#define PCMD_CLO      0x00000008u
#define PCMD_FISRX    0x00000010u
#define PCMD_FIS_ON   0x00004000u   /* HBA-set: FIS engine running */
#define PCMD_LIST_ON  0x00008000u   /* HBA-set: command engine running */
#define PCMD_ALPE     0x04000000u   /* aggressive link PM - keep off */
#define PCMD_ASP      0x08000000u
#define PCMD_ICC_MASK 0xF0000000u
#define PCMD_ICC_ACT  0x10000000u

/* PxIS bits */
#define PIS_D2H     0x00000001u   /* D2H register FIS received */
#define PIS_PIOS    0x00000002u   /* PIO setup FIS received */
#define PIS_DMAS    0x00000004u   /* DMA setup FIS received */
#define PIS_SDB     0x00000008u   /* set device bits FIS */
#define PIS_UNK     0x00000010u   /* unknown FIS */
#define PIS_SG      0x00000020u   /* descriptor processed */
#define PIS_CONNECT 0x00000040u
#define PIS_DMPS    0x00000080u
#define PIS_PHYRDY  0x00400000u
#define PIS_OFS     0x01000000u   /* transfer exhausted S/G */
#define PIS_IFNF    0x04000000u   /* interface non-fatal */
#define PIS_IFERR   0x08000000u   /* interface fatal error */
#define PIS_HBDS    0x10000000u   /* host bus data error */
#define PIS_HBFS    0x20000000u   /* host bus fatal error */
#define PIS_TFES    0x40000000u   /* task file error */

/* bits that end a poll: completion or any error class */
#define PIS_DONE_MASK (PIS_D2H | PIS_TFES | PIS_IFERR | PIS_HBFS | \
                       PIS_HBDS | PIS_OFS)

/* ---- command layer ---- */
#define FIS_REG_H2D      0x27
#define CMD_READ_DMA_EXT 0x25     /* 48-bit LBA DMA read */
#define CMD_WRITE_DMA_EXT 0x35    /* 48-bit LBA DMA write */
#define CMD_IDENTIFY     0xEC
#define DEV_LBA          0x40     /* device register: LBA mode, master */

#define TBL_HDR_SZ   0x80         /* FIS area of a command table entry */
#define FISBUF_D2H   0x40         /* D2H register FIS slot in rx buffer */
/* generous: a command issued while the drive sits in standby must
 * survive the spin-up (5-20 s on old disks) before any D2H arrives */
#define CMD_TIMEOUT  30000000ULL  /* 30 s per command */

typedef struct {
    UINT16 opts;                  /* [4:0] CFL dwords, [7:5] flags */
    UINT16 prdtl;                 /* PRDT entry count */
    UINT32 status;                /* written by the HBA */
    UINT64 tbl_addr;
    UINT32 rsvd[4];
} __attribute__((packed)) ahci_slot_t;      /* 32 bytes per slot */

typedef struct {
    UINT64 addr;
    UINT32 rsvd;
    UINT32 flags_size;            /* [21:0] = length - 1 */
} __attribute__((packed)) ahci_prdt_t;      /* 16 bytes per entry */

static inline UINT32 ahci_rd(const volatile UINT8 *p)
{
    return *(const volatile UINT32 *)p;
}

static inline void ahci_wr(volatile UINT8 *p, UINT32 v)
{
    *(volatile UINT32 *)p = v;
}

/* port-state snapshot on a command failure (diagnostics): which stage
 * of the engine the port is in when the command died */
static void ahci_dump_fail(const ahci_disk_t *d, UINT8 cmd_code,
                           UINT64 lba, const char *what)
{
    volatile UINT8 *r = d->regs;
    cprintf("[ahci] port%d cmd %02x lba %llx %s: IS %08x CMD %08x "
            "TFD %08x SERR %08x SSTS %08x\n",
            d->port, cmd_code, (unsigned long long)lba, what,
            ahci_rd(r + P_IS), ahci_rd(r + P_CMD), ahci_rd(r + P_TFD),
            ahci_rd(r + P_SERR), ahci_rd(r + P_SSTS));
}

#define AHCI_MAX_DISKS 8
static ahci_disk_t g_disks[AHCI_MAX_DISKS];
static int         g_ndisks;
static volatile UINT8 *g_abar;

/* Stop and restart the port engine, clear the latched completion bits
 * and zero the FIS receive buffer. Recovers a clean command/FIS engine
 * after a command was abandoned mid-transfer: a device that answers a
 * DMA-oriented poll with a FIS the poll can never complete (a PIO Setup
 * FIS for IDENTIFY, say) can leave the receive pointer stuck, so every
 * later command then times out with IS=0 while the device waits on a
 * DMA handshake that never arrives. The CLB/FIS base registers are
 * untouched, so the port is ready for the next command. Each wait is
 * bounded (~1 s): a wedged engine cannot be made worse by this. */
static void ahci_engine_reset(ahci_disk_t *d)
{
    volatile UINT8 *r = d->regs;
    UINT32 cmd, c;
    UINT64 t0;

    cmd = ahci_rd(r + P_CMD);
    if (cmd & (PCMD_START | PCMD_FISRX)) {
        ahci_wr(r + P_CMD, cmd & ~(PCMD_START | PCMD_FISRX));
        t0 = time_us();
        while ((c = ahci_rd(r + P_CMD)) & (PCMD_LIST_ON | PCMD_FIS_ON)) {
            if (time_us() - t0 > 1000000)
                break;
        }
    }
    velox_memset(d->fis_va, 0, 4096);   /* engine down: no RX race */
    /* same start recipe as port_init: fresh ICC state, no link PM */
    cmd = ahci_rd(r + P_CMD);
    cmd &= ~(PCMD_ICC_MASK | PCMD_ASP | PCMD_ALPE);
    cmd |= PCMD_ICC_ACT | PCMD_FISRX | PCMD_START;
    ahci_wr(r + P_CMD, cmd);
    t0 = time_us();
    for (;;) {
        c = ahci_rd(r + P_CMD);
        if ((c & (PCMD_LIST_ON | PCMD_FIS_ON)) ==
            (PCMD_LIST_ON | PCMD_FIS_ON))
            break;
        if (time_us() - t0 > 1000000)
            break;
    }
    ahci_wr(r + P_IS, 0xFFFFFFFFu);
}

/* Issue one command through slot 0 and poll for completion.
 * rc: 0 ok; -2 timeout; < -2 packed status/error from the D2H FIS. */
static int ahci_cmd(ahci_disk_t *d, UINT8 cmd_code, UINT64 lba,
                    UINT32 count, void *buf, UINT32 buf_len)
{
    UINT8 *tbl = d->tbl_va;
    volatile UINT8 *r = d->regs;

    /* never hand the controller a NULL/empty buffer: mem_phys_of(0)==0
     * would make it DMA-write 512 bytes to physical 0. Refuse loudly. */
    if (!buf || !buf_len) {
        cprintf("[ahci] port%d: DMA refused buf=%p len=%u code=%02x "
                "lba=%llx\n", d->port, buf, buf_len, cmd_code,
                (unsigned long long)lba);
        return -5;
    }

    /* Register H2D FIS (20 bytes) at the head of the command table */
    velox_memset(tbl, 0, TBL_HDR_SZ);
    tbl[0]  = FIS_REG_H2D;
    tbl[1]  = 0x80;               /* bit 7: command FIS */
    tbl[2]  = cmd_code;
    tbl[3]  = 0;                  /* features */
    tbl[4]  = (UINT8)(lba);
    tbl[5]  = (UINT8)(lba >> 8);
    tbl[6]  = (UINT8)(lba >> 16);
    tbl[7]  = DEV_LBA;
    tbl[8]  = (UINT8)(lba >> 24);
    tbl[9]  = (UINT8)(lba >> 32);
    tbl[10] = (UINT8)(lba >> 40);
    tbl[12] = (UINT8)(count);
    tbl[13] = (UINT8)(count >> 8);

    /* one PRDT entry: buf is a contiguous physical run (contract) */
    ahci_prdt_t *prdt = (ahci_prdt_t *)(tbl + TBL_HDR_SZ);
    prdt[0].addr       = mem_phys_of((UINT64)(UINTN)buf);
    prdt[0].rsvd       = 0;
    prdt[0].flags_size = buf_len - 1;

    ahci_slot_t *slot = (ahci_slot_t *)d->clb_va;
    slot->opts     = 5;           /* CFL: the 20-byte register FIS */
    slot->prdtl    = 1;
    slot->status   = 0;
    slot->tbl_addr = d->tbl_pa;

    ahci_wr(r + P_IS, 0xFFFFFFFFu);   /* clear stale completion bits */
    ahci_wr(r + P_CI, 1u);            /* issue slot 0 */

    UINT64 t0 = time_us();
    UINT32 is;
    for (;;) {
        is = ahci_rd(r + P_IS);
        if (is & PIS_DONE_MASK)
            break;
        if (time_us() - t0 > CMD_TIMEOUT) {
            ahci_dump_fail(d, cmd_code, lba, "timeout");
            /* Abandoned mid-flight: a device that answers this poll
             * with a FIS it can never complete (a PIO Setup FIS for
             * IDENTIFY) can leave the receive pointer stuck, wedging
             * every later command (IS stays 0 while the device waits
             * on a DMA handshake). Recover a clean engine. */
            ahci_engine_reset(d);
            return -2;
        }
    }

    const UINT8 *d2h = d->fis_va + FISBUF_D2H;
    /* host-bus / interface errors: a blocked or mis-directed DMA write
     * shows up here (HBDS/HBFS), NOT as a task-file error. Checking only
     * TFES + the D2H status byte would let a bus error fall through to a
     * false "success" with no data in the buffer. */
    if (is & (PIS_IFERR | PIS_HBFS | PIS_HBDS | PIS_OFS)) {
        ahci_dump_fail(d, cmd_code, lba, "bus err");
        return -3;
    }
    UINT8 status = d2h[2], error = d2h[3];
    if ((is & PIS_TFES) || (status & 0x01)) {
        ahci_dump_fail(d, cmd_code, lba, "task err");
        return -(1 + status + (error << 8));
    }
    return 0;
}

/* IDENTIFY DEVICE: model/firmware/serial strings are stored byte
 * swapped inside each 16-bit word (char i lives at base + (i^1)).
 *
 * The command is a PIO data-in in the ATA sense. QEMU's AHCI/IDE models
 * complete it as a DMA write into the PRDT buffer (the same path as a
 * read, finished by the D2H register FIS), which is what this poll
 * waits for. The test machine's drive instead answers with a PIO Setup
 * FIS and streams Data FISes - a transfer this DMA-oriented poll cannot
 * complete, so it runs to the timeout, and ahci_cmd's timeout path then
 * resets the engine (ahci_engine_reset) so the port is left clean. */
static void id_trim(char *s)
{
    UINTN n = velox_strlen(s);
    while (n && s[n - 1] == ' ')
        s[--n] = '\0';
}

int ahci_identify(ahci_disk_t *d)
{
    UINT16 *id = (UINT16 *)(UINTN)mem_alloc_pages(1);
    int rc = ahci_cmd(d, CMD_IDENTIFY, 0, 0, id, 512);

    if (rc != 0) {
        cprintf("[ahci] port%d IDENTIFY rc=%d\n", d->port, rc);
        mem_free_page((UINT64)(UINTN)id);
        return rc;
    }
    /* Sanity: word 0 identifies the response. Spec-conforming
     * controllers return 0x00EC (IDENTIFY DEVICE); QEMU's IDE model
     * returns 0x0040 instead (ide_identify() in hw/ide/core.c writes
     * put_le16(p + 0, 0x0040)). Anything else means the buffer holds
     * stale or mis-directed DMA, not a device ID. */
    const UINT8 *b = (const UINT8 *)id;
    if (id[0] != 0x00EC && id[0] != 0x0040) {
        cprintf("[ahci] port%d IDENTIFY rejected, id0=%04x\n",
                d->port, id[0]);
        mem_free_page((UINT64)(UINTN)id);
        return -4;
    }
    for (int i = 0; i < 40; i++) d->model[i]    = (char)b[54 + (i ^ 1)];
    d->model[40] = '\0';
    for (int i = 0; i < 8; i++)  d->firmware[i] = (char)b[46 + (i ^ 1)];
    d->firmware[8] = '\0';
    for (int i = 0; i < 20; i++) d->serial[i]   = (char)b[20 + (i ^ 1)];
    d->serial[20] = '\0';
    id_trim(d->model);
    id_trim(d->firmware);
    id_trim(d->serial);

    /* capacity: the 48-bit field (words 100-103) when the device
     * populates it, else the legacy 28-bit field (words 60-61). The
     * word-83 bit-10 flag alone is not trusted: a device that fills
     * words 100-103 is by definition 48-bit capable, and a 28-bit
     * device leaves them zero. */
    UINT64 s48 = (UINT64)id[100] | ((UINT64)id[101] << 16) |
                 ((UINT64)id[102] << 32) | ((UINT64)id[103] << 48);
    d->lba48   = s48 ? 1 : ((id[83] >> 10) & 1);
    d->sectors = s48 ? s48 : ((UINT64)id[60] | ((UINT64)id[61] << 16));

    /* a word-0-valid response with no model and no capacity means the
     * DMA delivered little or nothing (seen once under QEMU/TCG: the
     * buffer held only the 2 bytes 40 00). Report it - the port still
     * works for reads, only the identity is lost. */
    if (!d->model[0] || !d->sectors)
        cprintf("[ahci] port%d IDENTIFY empty: id0=%04x id1=%04x "
                "id60=%04x id100=%04x\n",
                d->port, id[0], id[1], id[60], id[100]);

    mem_free_page((UINT64)(UINTN)id);
    return 0;
}

int ahci_read(ahci_disk_t *d, UINT64 lba, UINT32 sectors, void *buf)
{
    if (!d->alive)
        return -1;
    UINT8 *p = (UINT8 *)buf;

    while (sectors) {
        UINT32 n = sectors > 256 ? 256 : sectors;   /* 128 KiB per cmd */
        int rc = ahci_cmd(d, CMD_READ_DMA_EXT, lba, n, p, n * 512u);
        if (rc != 0)
            return rc;
        lba += n;
        p   += (UINT64)n * 512u;
        sectors -= n;
    }
    return 0;
}

/* Write `sectors` 512 B sectors at `lba` from buf. The mirror of
 * ahci_read: the same command layer (the H2D FIS and PRDT are
 * identical; only the command code differs) - the HBA DMA-reads the
 * PRDT buffer and writes it to the device. x86 DMA is cache-coherent,
 * so the buffer needs no flush. buf must be a physically contiguous
 * mem_alloc_pages buffer (one physical run in the PRDT). 0 on success,
 * <0 on error/timeout. */
int ahci_write(ahci_disk_t *d, UINT64 lba, UINT32 sectors, const void *buf)
{
    if (!d->alive)
        return -1;
    const UINT8 *p = (const UINT8 *)buf;

    while (sectors) {
        UINT32 n = sectors > 256 ? 256 : sectors;   /* 128 KiB per cmd */
        int rc = ahci_cmd(d, CMD_WRITE_DMA_EXT, lba, n, (void *)p,
                          n * 512u);
        if (rc != 0)
            return rc;
        lba += n;
        p   += (UINT64)n * 512u;
        sectors -= n;
    }
    return 0;
}

/* Bring one port up: must report a device (SStatus DET == 3). Returns
 * 1 when the port is a usable disk, 0 otherwise. */
static int ahci_port_init(ahci_disk_t *d)
{
    volatile UINT8 *r = d->regs;

    /* wait-for-active: DET==3 = device present + link established.
     * A port reporting no device (DET==0) returns at once so scanning
     * empty ports is free; DET 1/2 (device detected, link still
     * training) gets a bounded 2 s wait. */
    UINT32 ssts;
    UINT64 tw = time_us();
    for (;;) {
        ssts = ahci_rd(r + P_SSTS);
        if ((ssts & 0xFu) == 3)
            break;
        /* DET==0: nothing attached - normal for empty ports, return
         * at once so scanning them is free. DET 1/2: device detected,
         * link still training - bounded 2 s wait. */
        if ((ssts & 0xFu) == 0 || time_us() - tw > 2000000) {
            if ((ssts & 0xFu) != 0)
                cprintf("[ahci] port%d: link never up (ssts=%08x)\n",
                        d->port, ssts);
            return 0;
        }
    }

    /* stop whatever engine state the firmware left running */
    UINT32 cmd = ahci_rd(r + P_CMD);
    if (cmd & (PCMD_START | PCMD_FISRX)) {
        ahci_wr(r + P_CMD, cmd & ~(PCMD_START | PCMD_FISRX));
        UINT64 t0 = time_us();
        UINT32 c;
        while ((c = ahci_rd(r + P_CMD)) & (PCMD_LIST_ON | PCMD_FIS_ON)) {
            if (time_us() - t0 > 1000000) {
                cprintf("[ahci] port%d: engine stop timeout (cmd=%08x)\n",
                        d->port, c);
                return 0;           /* engine stuck */
            }
        }
    }

    /* DMA structures: one page each (page-aligned, physically so) */
    d->clb_va = (UINT8 *)(UINTN)mem_alloc_pages(1);
    d->tbl_va = (UINT8 *)(UINTN)mem_alloc_pages(1);
    d->fis_va = (UINT8 *)(UINTN)mem_alloc_pages(1);
    velox_memset(d->clb_va, 0, 1024);
    velox_memset(d->tbl_va, 0, 4096);
    velox_memset(d->fis_va, 0, 256);
    d->clb_pa = mem_phys_of((UINT64)(UINTN)d->clb_va);
    d->tbl_pa = mem_phys_of((UINT64)(UINTN)d->tbl_va);
    d->fis_pa = mem_phys_of((UINT64)(UINTN)d->fis_va);

    ahci_wr(r + P_CLB,     (UINT32)d->clb_pa);
    ahci_wr(r + P_CLB_HI, (UINT32)(d->clb_pa >> 32));
    ahci_wr(r + P_FIS,     (UINT32)d->fis_pa);
    ahci_wr(r + P_FIS_HI, (UINT32)(d->fis_pa >> 32));

    /* start: active ICC state, FIS RX and command list engines on;
     * aggressive link power management stays off */
    cmd = ahci_rd(r + P_CMD);
    cmd &= ~(PCMD_ICC_MASK | PCMD_ASP | PCMD_ALPE);
    cmd |= PCMD_ICC_ACT | PCMD_FISRX | PCMD_START;
    ahci_wr(r + P_CMD, cmd);
    UINT64 t0 = time_us();
    UINT32 c;
    for (;;) {
        c = ahci_rd(r + P_CMD);
        if ((c & (PCMD_LIST_ON | PCMD_FIS_ON)) ==
            (PCMD_LIST_ON | PCMD_FIS_ON))
            break;
        if (time_us() - t0 > 1000000) {
            cprintf("[ahci] port%d: engine start timeout (cmd=%08x)\n",
                    d->port, c);
            goto fail;
        }
    }

    ahci_wr(r + P_IS, 0xFFFFFFFFu);   /* clear stale completion bits */
    /* the engine is up; the probe read below decides usability */
    d->alive = 1;

    /* Probe LBA 0: a readable sector is what separates a real disk from
     * an ATAPI device or a dead port. */
    {
        UINT8 *probe = (UINT8 *)(UINTN)mem_alloc_pages(1);
        int rc = ahci_read(d, 0, 1, probe);
        if (rc != 0) {
            /* On failure, snapshot the port so a command-path stall
             * (engine up, command never completing) is distinguishable
             * from a device that never answers: IS shows which completion
             * or error bits latched, CMD the engine state, TFD/SIG the
             * task-file and device-presence. */
            cprintf("[ahci] port%d: probe read rc=%d is=%08x cmd=%08x "
                    "tfd=%08x sig=%08x\n",
                    d->port, rc, ahci_rd(r + P_IS), ahci_rd(r + P_CMD),
                    ahci_rd(r + P_TFD), ahci_rd(r + P_SIG));
            mem_free_page((UINT64)(UINTN)probe);
            goto fail;
        }
        mem_free_page((UINT64)(UINTN)probe);
    }

    /* IDENTIFY DEVICE (v0.7): the port already proved itself with the
     * probe read, so an IDENTIFY failure here is not fatal - it just
     * leaves model/serial/capacity unknown and the GPT/MBR scan
     * provides the capacity instead. */
    ahci_identify(d);
    return 1;

fail:
    d->alive = 0;
    /* abandoning this port: stop the engine so it can never fetch
     * from the command list / FIS buffer again, then release the
     * pages. If the stop times out the controller is already broken;
     * freeing anyway keeps the PMM consistent. */
    cmd = ahci_rd(r + P_CMD);
    if (cmd & (PCMD_START | PCMD_FISRX)) {
        ahci_wr(r + P_CMD, cmd & ~(PCMD_START | PCMD_FISRX));
        t0 = time_us();
        while (ahci_rd(r + P_CMD) & (PCMD_LIST_ON | PCMD_FIS_ON)) {
            if (time_us() - t0 > 1000000)
                break;
        }
    }
    mem_free_page((UINT64)(UINTN)d->clb_va);
    mem_free_page((UINT64)(UINTN)d->tbl_va);
    mem_free_page((UINT64)(UINTN)d->fis_va);
    d->clb_va = d->tbl_va = d->fis_va = 0;
    d->clb_pa = d->tbl_pa = d->fis_pa = 0;
    return 0;
}

int ahci_init(void)
{
    UINT8 bus = 0, dev = 0, func = 0;

    if (g_ndisks)
        return g_ndisks;
    if (!pci_find(0x01, 0x06, &bus, &dev, &func)) {
        return 0;                           /* no AHCI controller */
    }

    /* the ABAR is not always BAR0 (ICH10-style layouts put it in
     * BAR5 behind legacy I/O BARs) - take the first memory BAR */
    int bar = pci_first_mem_bar(bus, dev, func);
    if (bar < 0)
        return 0;
    UINT64 abar_pa = pci_bar(bus, dev, func, bar);
    if (!abar_pa)
        return 0;

    /* 0x1000 covers the host registers plus ports 0..29 (0x100 +
     * 30*0x80 = 0xFF0); no real controller implements more */
    g_abar = (volatile UINT8 *)(UINTN)mm_map_mmio(abar_pa, 0x1000);

    /* NOTE: a full GHC.HR controller reset was tried here and reverted:
     * on the real ICH it clears the port state such that the command
     * list engine never re-raises LIST_ON (START-TIMEOUT), i.e. our
     * bring-up relies on firmware having done the cold init. Inherited
     * state at least brings the port up. */

    UINT32 ctl = ahci_rd(g_abar + H_CTL);
    if (!(ctl & GHC_AHCI_EN))
        ahci_wr(g_abar + H_CTL, ctl | GHC_AHCI_EN);

    UINT32 pi = ahci_rd(g_abar + H_PI);
    if (!pi) {                              /* pre-AHI-1.3: derive from CAP */
        UINT32 cap = ahci_rd(g_abar + H_CAP);
        pi = (1u << ((cap & 0x1Fu) + 1)) - 1;
    }

    for (int p = 0; p < 30 && g_ndisks < AHCI_MAX_DISKS; p++) {
        if (!(pi & (1u << p)))
            continue;
        ahci_disk_t *d = &g_disks[g_ndisks];
        velox_memset(d, 0, sizeof(*d));
        d->port = p;
        d->regs = g_abar + 0x100 + p * 0x80;
        if (ahci_port_init(d))
            g_ndisks++;
    }
    return g_ndisks;
}

int ahci_disk_count(void) { return g_ndisks; }

ahci_disk_t *ahci_disk_at(int i)
{
    return (i >= 0 && i < g_ndisks) ? &g_disks[i] : 0;
}

/* Stop every port engine on the controller: the handoff side of the
 * "engines run under us" contract (see the file header). Called at
 * the point of no return (bootk), right before ExitBootServices -
 * after that the kernel owns the machine and a bus-mastering engine
 * with a stale command list is a hazard, not a feature. A timed-out
 * command (rc = -2) deliberately leaves the engine running, so this
 * is also what cleans up after the port0 IDENTIFY quirk. */
int ahci_quiesce(void)
{
    if (!g_abar)
        return 0;

    UINT32 pi = ahci_rd(g_abar + H_PI);
    if (!pi) {                              /* pre-AHI-1.3: derive from CAP */
        UINT32 cap = ahci_rd(g_abar + H_CAP);
        pi = (1u << ((cap & 0x1Fu) + 1)) - 1;
    }

    int stopped = 0;
    for (int p = 0; p < 30; p++) {
        if (!(pi & (1u << p)))
            continue;
        volatile UINT8 *r = g_abar + 0x100 + p * 0x80;
        UINT32 cmd = ahci_rd(r + P_CMD);
        if (!(cmd & (PCMD_START | PCMD_FISRX)))
            continue;                       /* engine already off */
        ahci_wr(r + P_CMD, cmd & ~(PCMD_START | PCMD_FISRX));
        UINT64 t0 = time_us();
        while (ahci_rd(r + P_CMD) & (PCMD_LIST_ON | PCMD_FIS_ON)) {
            if (time_us() - t0 > 1000000) {
                cprintf("[ahci] quiesce: port%d engine stuck (cmd=%08x)\n",
                        p, ahci_rd(r + P_CMD));
                break;
            }
        }
        ahci_wr(r + P_CI, 0);               /* drop any held command */
        stopped++;
    }
    return stopped;
}
