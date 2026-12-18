/*
 * Velox v1.0 kernel - AHCI driver (see kakhi.h).
 *
 * Structure, register offsets, the H2D FIS layout and every quirk
 * mirror src/ahci.c byte for byte; only the foundations changed:
 *   mm_map_mmio(abar)   -> identity pointer (kmmu mapped the BAR UC)
 *   mem_alloc_pages(n)  -> kpmm_alloc_page (1 page, phys == VA)
 *   mem_phys_of(va)     -> the VA itself (identity paging)
 *   time_us()           -> ktime_us (handoff TSC calibration)
 *   cprintf             -> kprintf
 */
#include "kakhi.h"
#include "kpci.h"
#include "kpmm.h"
#include "ktime.h"
#include "kprintf.h"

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
    uint16_t opts;                /* [4:0] CFL dwords, [7:5] flags */
    uint16_t prdtl;               /* PRDT entry count */
    uint32_t status;              /* written by the HBA */
    uint64_t tbl_addr;
    uint32_t rsvd[4];
} __attribute__((packed)) kakhi_slot_t;        /* 32 bytes per slot */

typedef struct {
    uint64_t addr;
    uint32_t rsvd;
    uint32_t flags_size;          /* [21:0] = length - 1 */
} __attribute__((packed)) kakhi_prdt_t;        /* 16 bytes per entry */

static inline uint32_t kakhi_rd(const volatile uint8_t *p)
{
    return *(const volatile uint32_t *)p;
}

static inline void kakhi_wr(volatile uint8_t *p, uint32_t v)
{
    *(volatile uint32_t *)p = v;
}

static void kakhi_memset(uint8_t *d, uint8_t v, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++)
        d[i] = v;
}

static uint64_t kakhi_strlen(const char *s)
{
    uint64_t n = 0;

    while (s[n])
        n++;
    return n;
}

/* one zeroed page from the PMM (phys == VA); 0 when exhausted */
static uint64_t kakhi_alloc_page(void)
{
    uint64_t p = kpmm_alloc_page();

    if (p)
        kakhi_memset((uint8_t *)(uintptr_t)p, 0, 4096);
    return p;
}

/* port-state snapshot on a command failure (diagnostics): which stage
 * of the engine the port is in when the command died */
static void kakhi_dump_fail(const kakhi_disk_t *d, uint8_t cmd_code,
                            uint64_t lba, const char *what)
{
    volatile uint8_t *r = d->regs;

    kprintf("[ahci] port%d cmd %02x lba %llx %s: IS %08x CMD %08x "
            "TFD %08x SERR %08x SSTS %08x\n",
            d->port, cmd_code, (unsigned long long)lba, what,
            kakhi_rd(r + P_IS), kakhi_rd(r + P_CMD), kakhi_rd(r + P_TFD),
            kakhi_rd(r + P_SERR), kakhi_rd(r + P_SSTS));
}

#define AHCI_MAX_DISKS 8
static kakhi_disk_t g_disks[AHCI_MAX_DISKS];
static int          g_ndisks;
static volatile uint8_t *g_abar;

/* Stop and restart the port engine, clear the latched completion bits
 * and zero the FIS receive buffer. Recovers a clean command/FIS engine
 * after a command was abandoned mid-transfer: a device that answers a
 * DMA-oriented poll with a FIS the poll can never complete (a PIO Setup
 * FIS for IDENTIFY, say) can leave the receive pointer stuck, so every
 * later command then times out with IS=0 while the device waits on a
 * DMA handshake that never arrives. The CLB/FIS base registers are
 * untouched, so the port is ready for the next command. Each wait is
 * bounded (~1 s): a wedged engine cannot be made worse by this. */
static void kakhi_engine_reset(kakhi_disk_t *d)
{
    volatile uint8_t *r = d->regs;
    uint32_t cmd, c;
    uint64_t t0;

    cmd = kakhi_rd(r + P_CMD);
    if (cmd & (PCMD_START | PCMD_FISRX)) {
        kakhi_wr(r + P_CMD, cmd & ~(PCMD_START | PCMD_FISRX));
        t0 = ktime_us();
        while ((c = kakhi_rd(r + P_CMD)) & (PCMD_LIST_ON | PCMD_FIS_ON)) {
            if (ktime_us() - t0 > 1000000)
                break;
        }
    }
    kakhi_memset(d->fis_va, 0, 4096);  /* engine down: no RX race */
    /* same start recipe as port_init: fresh ICC state, no link PM */
    cmd = kakhi_rd(r + P_CMD);
    cmd &= ~(PCMD_ICC_MASK | PCMD_ASP | PCMD_ALPE);
    cmd |= PCMD_ICC_ACT | PCMD_FISRX | PCMD_START;
    kakhi_wr(r + P_CMD, cmd);
    t0 = ktime_us();
    for (;;) {
        c = kakhi_rd(r + P_CMD);
        if ((c & (PCMD_LIST_ON | PCMD_FIS_ON)) ==
            (PCMD_LIST_ON | PCMD_FIS_ON))
            break;
        if (ktime_us() - t0 > 1000000)
            break;
    }
    kakhi_wr(r + P_IS, 0xFFFFFFFFu);
}

/* Issue one command through slot 0 and poll for completion.
 * rc: 0 ok; -2 timeout; < -2 packed status/error from the D2H FIS. */
static int kakhi_cmd(kakhi_disk_t *d, uint8_t cmd_code, uint64_t lba,
                     uint32_t count, void *buf, uint32_t buf_len)
{
    uint8_t *tbl = d->tbl_va;
    volatile uint8_t *r = d->regs;

    /* never hand the controller a NULL/empty buffer: a zero PRDT
     * address would make it DMA-write 512 bytes to physical 0. Refuse
     * loudly. */
    if (!buf || !buf_len) {
        kprintf("[ahci] port%d: DMA refused buf=%p len=%u code=%02x "
                "lba=%llx\n", d->port, buf, buf_len, cmd_code,
                (unsigned long long)lba);
        return -5;
    }

    /* Register H2D FIS (20 bytes) at the head of the command table */
    kakhi_memset(tbl, 0, TBL_HDR_SZ);
    tbl[0]  = FIS_REG_H2D;
    tbl[1]  = 0x80;               /* bit 7: command FIS */
    tbl[2]  = cmd_code;
    tbl[3]  = 0;                  /* features */
    tbl[4]  = (uint8_t)(lba);
    tbl[5]  = (uint8_t)(lba >> 8);
    tbl[6]  = (uint8_t)(lba >> 16);
    tbl[7]  = DEV_LBA;
    tbl[8]  = (uint8_t)(lba >> 24);
    tbl[9]  = (uint8_t)(lba >> 32);
    tbl[10] = (uint8_t)(lba >> 40);
    tbl[12] = (uint8_t)(count);
    tbl[13] = (uint8_t)(count >> 8);

    /* one PRDT entry: buf is a contiguous physical run (contract) */
    kakhi_prdt_t *prdt = (kakhi_prdt_t *)(tbl + TBL_HDR_SZ);
    prdt[0].addr       = (uint64_t)(uintptr_t)buf;
    prdt[0].rsvd       = 0;
    prdt[0].flags_size = buf_len - 1;

    kakhi_slot_t *slot = (kakhi_slot_t *)d->clb_va;
    slot->opts     = 5;           /* CFL: the 20-byte register FIS */
    slot->prdtl    = 1;
    slot->status   = 0;
    slot->tbl_addr = d->tbl_pa;

    kakhi_wr(r + P_IS, 0xFFFFFFFFu);   /* clear stale completion bits */
    kakhi_wr(r + P_CI, 1u);            /* issue slot 0 */

    uint64_t t0 = ktime_us();
    uint32_t is;
    for (;;) {
        is = kakhi_rd(r + P_IS);
        if (is & PIS_DONE_MASK)
            break;
        if (ktime_us() - t0 > CMD_TIMEOUT) {
            kakhi_dump_fail(d, cmd_code, lba, "timeout");
            /* Abandoned mid-flight: a device that answers this poll
             * with a FIS it can never complete (a PIO Setup FIS for
             * IDENTIFY) can leave the receive pointer stuck, wedging
             * every later command (IS stays 0 while the device waits
             * on a DMA handshake). Recover a clean engine. */
            kakhi_engine_reset(d);
            return -2;
        }
    }

    const uint8_t *d2h = d->fis_va + FISBUF_D2H;
    /* host-bus / interface errors: a blocked or mis-directed DMA write
     * shows up here (HBDS/HBFS), NOT as a task-file error. Checking only
     * TFES + the D2H status byte would let a bus error fall through to a
     * false "success" with no data in the buffer. */
    if (is & (PIS_IFERR | PIS_HBFS | PIS_HBDS | PIS_OFS)) {
        kakhi_dump_fail(d, cmd_code, lba, "bus err");
        return -3;
    }
    uint8_t status = d2h[2], error = d2h[3];
    if ((is & PIS_TFES) || (status & 0x01)) {
        kakhi_dump_fail(d, cmd_code, lba, "task err");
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
 * complete, so it runs to the timeout, and kakhi_cmd's timeout path then
 * resets the engine so the port is left clean. */
static void kakhi_id_trim(char *s)
{
    uint64_t n = kakhi_strlen(s);

    while (n && s[n - 1] == ' ')
        s[--n] = '\0';
}

int kakhi_identify(kakhi_disk_t *d)
{
    uint16_t *id = (uint16_t *)(uintptr_t)kakhi_alloc_page();
    int rc;

    if (!id)
        return -6;
    rc = kakhi_cmd(d, CMD_IDENTIFY, 0, 0, id, 512);
    if (rc != 0) {
        kprintf("[ahci] port%d IDENTIFY rc=%d\n", d->port, rc);
        kpmm_free_page((uint64_t)(uintptr_t)id);
        return rc;
    }
    /* Sanity: word 0 identifies the response. Spec-conforming
     * controllers return 0x00EC (IDENTIFY DEVICE); QEMU's IDE model
     * returns 0x0040 instead (ide_identify() in hw/ide/core.c writes
     * put_le16(p + 0, 0x0040)). Anything else means the buffer holds
     * stale or mis-directed DMA, not a device ID. */
    const uint8_t *b = (const uint8_t *)id;
    if (id[0] != 0x00EC && id[0] != 0x0040) {
        kprintf("[ahci] port%d IDENTIFY rejected, id0=%04x\n",
                d->port, id[0]);
        kpmm_free_page((uint64_t)(uintptr_t)id);
        return -4;
    }
    for (int i = 0; i < 40; i++) d->model[i]    = (char)b[54 + (i ^ 1)];
    d->model[40] = '\0';
    for (int i = 0; i < 8; i++)  d->firmware[i] = (char)b[46 + (i ^ 1)];
    d->firmware[8] = '\0';
    for (int i = 0; i < 20; i++) d->serial[i]   = (char)b[20 + (i ^ 1)];
    d->serial[20] = '\0';
    kakhi_id_trim(d->model);
    kakhi_id_trim(d->firmware);
    kakhi_id_trim(d->serial);

    /* capacity: the 48-bit field (words 100-103) when the device
     * populates it, else the legacy 28-bit field (words 60-61). The
     * word-83 bit-10 flag alone is not trusted: a device that fills
     * words 100-103 is by definition 48-bit capable, and a 28-bit
     * device leaves them zero. */
    uint64_t s48 = (uint64_t)id[100] | ((uint64_t)id[101] << 16) |
                 ((uint64_t)id[102] << 32) | ((uint64_t)id[103] << 48);
    d->lba48   = s48 ? 1 : ((id[83] >> 10) & 1);
    d->sectors = s48 ? s48 : ((uint64_t)id[60] | ((uint64_t)id[61] << 16));

    /* a word-0-valid response with no model and no capacity means the
     * DMA delivered little or nothing (seen once under QEMU/TCG: the
     * buffer held only the 2 bytes 40 00). Report it - the port still
     * works for reads, only the identity is lost. */
    if (!d->model[0] || !d->sectors)
        kprintf("[ahci] port%d IDENTIFY empty: id0=%04x id1=%04x "
                "id60=%04x id100=%04x\n",
                d->port, id[0], id[1], id[60], id[100]);

    kpmm_free_page((uint64_t)(uintptr_t)id);
    return 0;
}

int kakhi_read(kakhi_disk_t *d, uint64_t lba, uint32_t sectors, void *buf)
{
    if (!d->alive)
        return -1;
    uint8_t *p = (uint8_t *)buf;

    while (sectors) {
        uint32_t n = sectors > 256 ? 256 : sectors;   /* 128 KiB per cmd */
        int rc = kakhi_cmd(d, CMD_READ_DMA_EXT, lba, n, p, n * 512u);

        if (rc != 0)
            return rc;
        lba += n;
        p   += (uint64_t)n * 512u;
        sectors -= n;
    }
    return 0;
}

/* Write `sectors` 512 B sectors at `lba` from buf. The mirror of
 * kakhi_read: the same command layer (the H2D FIS and PRDT are
 * identical; only the command code differs) - the HBA DMA-reads the
 * PRDT buffer and writes it to the device. x86 DMA is cache-coherent,
 * so the buffer needs no flush. */
int kakhi_write(kakhi_disk_t *d, uint64_t lba, uint32_t sectors,
                const void *buf)
{
    if (!d->alive)
        return -1;
    const uint8_t *p = (const uint8_t *)buf;

    while (sectors) {
        uint32_t n = sectors > 256 ? 256 : sectors;   /* 128 KiB per cmd */
        int rc = kakhi_cmd(d, CMD_WRITE_DMA_EXT, lba, n, (void *)p,
                           n * 512u);

        if (rc != 0)
            return rc;
        lba += n;
        p   += (uint64_t)n * 512u;
        sectors -= n;
    }
    return 0;
}

/* Bring one port up: must report a device (SStatus DET == 3). Returns
 * 1 when the port is a usable disk, 0 otherwise. */
static int kakhi_port_init(kakhi_disk_t *d)
{
    volatile uint8_t *r = d->regs;

    /* wait-for-active: DET==3 = device present + link established.
     * A port reporting no device (DET==0) returns at once so scanning
     * empty ports is free; DET 1/2 (device detected, link still
     * training) gets a bounded 2 s wait. */
    uint32_t ssts;
    uint64_t tw = ktime_us();
    for (;;) {
        ssts = kakhi_rd(r + P_SSTS);
        if ((ssts & 0xFu) == 3)
            break;
        if ((ssts & 0xFu) == 0 || ktime_us() - tw > 2000000) {
            if ((ssts & 0xFu) != 0)
                kprintf("[ahci] port%d: link never up (ssts=%08x)\n",
                        d->port, ssts);
            return 0;
        }
    }

    /* stop whatever engine state the firmware left running */
    uint32_t cmd = kakhi_rd(r + P_CMD);
    if (cmd & (PCMD_START | PCMD_FISRX)) {
        kakhi_wr(r + P_CMD, cmd & ~(PCMD_START | PCMD_FISRX));
        uint64_t t0 = ktime_us();
        uint32_t c;
        while ((c = kakhi_rd(r + P_CMD)) & (PCMD_LIST_ON | PCMD_FIS_ON)) {
            if (ktime_us() - t0 > 1000000) {
                kprintf("[ahci] port%d: engine stop timeout (cmd=%08x)\n",
                        d->port, c);
                return 0;           /* engine stuck */
            }
        }
    }

    /* DMA structures: one page each (page-aligned, physically so) */
    d->clb_va = (uint8_t *)(uintptr_t)kakhi_alloc_page();
    d->tbl_va = (uint8_t *)(uintptr_t)kakhi_alloc_page();
    d->fis_va = (uint8_t *)(uintptr_t)kakhi_alloc_page();
    if (!d->clb_va || !d->tbl_va || !d->fis_va) {
        kprintf("[ahci] port%d: no DMA pages\n", d->port);
        if (d->clb_va)
            kpmm_free_page((uint64_t)(uintptr_t)d->clb_va);
        if (d->tbl_va)
            kpmm_free_page((uint64_t)(uintptr_t)d->tbl_va);
        if (d->fis_va)
            kpmm_free_page((uint64_t)(uintptr_t)d->fis_va);
        d->clb_va = d->tbl_va = d->fis_va = 0;
        return 0;
    }
    d->clb_pa = (uint64_t)(uintptr_t)d->clb_va;
    d->tbl_pa = (uint64_t)(uintptr_t)d->tbl_va;
    d->fis_pa = (uint64_t)(uintptr_t)d->fis_va;

    kakhi_wr(r + P_CLB,     (uint32_t)d->clb_pa);
    kakhi_wr(r + P_CLB_HI, (uint32_t)(d->clb_pa >> 32));
    kakhi_wr(r + P_FIS,     (uint32_t)d->fis_pa);
    kakhi_wr(r + P_FIS_HI, (uint32_t)(d->fis_pa >> 32));

    /* start: active ICC state, FIS RX and command list engines on;
     * aggressive link power management stays off */
    cmd = kakhi_rd(r + P_CMD);
    cmd &= ~(PCMD_ICC_MASK | PCMD_ASP | PCMD_ALPE);
    cmd |= PCMD_ICC_ACT | PCMD_FISRX | PCMD_START;
    kakhi_wr(r + P_CMD, cmd);
    uint64_t t0 = ktime_us();
    uint32_t c;
    for (;;) {
        c = kakhi_rd(r + P_CMD);
        if ((c & (PCMD_LIST_ON | PCMD_FIS_ON)) ==
            (PCMD_LIST_ON | PCMD_FIS_ON))
            break;
        if (ktime_us() - t0 > 1000000) {
            kprintf("[ahci] port%d: engine start timeout (cmd=%08x)\n",
                    d->port, c);
            goto fail;
        }
    }

    kakhi_wr(r + P_IS, 0xFFFFFFFFu);   /* clear stale completion bits */
    /* the engine is up; the probe read below decides usability */
    d->alive = 1;

    /* Probe LBA 0: a readable sector is what separates a real disk from
     * an ATAPI device or a dead port. */
    {
        uint64_t probe = kakhi_alloc_page();
        int rc;

        if (!probe) {
            kprintf("[ahci] port%d: no probe page\n", d->port);
            goto fail;
        }
        rc = kakhi_read(d, 0, 1, (void *)(uintptr_t)probe);
        if (rc != 0) {
            /* On failure, snapshot the port so a command-path stall
             * (engine up, command never completing) is distinguishable
             * from a device that never answers: IS shows which completion
             * or error bits latched, CMD the engine state, TFD/SIG the
             * task-file and device-presence. */
            kprintf("[ahci] port%d: probe read rc=%d is=%08x cmd=%08x "
                    "tfd=%08x sig=%08x\n",
                    d->port, rc, kakhi_rd(r + P_IS), kakhi_rd(r + P_CMD),
                    kakhi_rd(r + P_TFD), kakhi_rd(r + P_SIG));
            kpmm_free_page(probe);
            goto fail;
        }
        kpmm_free_page(probe);
    }

    /* IDENTIFY DEVICE: the port already proved itself with the probe
     * read, so an IDENTIFY failure here is not fatal - it just leaves
     * model/serial/capacity unknown and the GPT scan provides the
     * capacity instead. */
    kakhi_identify(d);
    return 1;

fail:
    d->alive = 0;
    /* abandoning this port: stop the engine so it can never fetch
     * from the command list / FIS buffer again, then release the
     * pages. If the stop times out the controller is already broken;
     * freeing anyway keeps the PMM consistent. */
    cmd = kakhi_rd(r + P_CMD);
    if (cmd & (PCMD_START | PCMD_FISRX)) {
        kakhi_wr(r + P_CMD, cmd & ~(PCMD_START | PCMD_FISRX));
        t0 = ktime_us();
        while (kakhi_rd(r + P_CMD) & (PCMD_LIST_ON | PCMD_FIS_ON)) {
            if (ktime_us() - t0 > 1000000)
                break;
        }
    }
    if (d->clb_va)
        kpmm_free_page((uint64_t)(uintptr_t)d->clb_va);
    if (d->tbl_va)
        kpmm_free_page((uint64_t)(uintptr_t)d->tbl_va);
    if (d->fis_va)
        kpmm_free_page((uint64_t)(uintptr_t)d->fis_va);
    d->clb_va = d->tbl_va = d->fis_va = 0;
    d->clb_pa = d->tbl_pa = d->fis_pa = 0;
    return 0;
}

int kakhi_init(void)
{
    uint8_t bus = 0, dev = 0, func = 0;

    if (g_ndisks)
        return g_ndisks;
    if (!pci_find(0x01, 0x06, &bus, &dev, &func)) {
        kprintf("ahci: no SATA controller\n");
        return 0;
    }

    /* the ABAR is not always BAR0 (ICH10-style layouts put it in
     * BAR5 behind legacy I/O BARs) - take the first memory BAR. The
     * kernel reaches it directly: kmmu mapped every assigned memory
     * BAR uncached before any driver ran. */
    int bar = pci_first_mem_bar(bus, dev, func);
    if (bar < 0)
        return 0;
    uint64_t abar_pa = pci_bar(bus, dev, func, bar);
    if (!abar_pa)
        return 0;
    g_abar = (volatile uint8_t *)(uintptr_t)abar_pa;

    /* NOTE: a full GHC.HR controller reset was tried in the preloader
     * and reverted: on the real ICH it clears the port state such that
     * the command list engine never re-raises LIST_ON (START-TIMEOUT),
     * i.e. bring-up relies on firmware having done the cold init.
     * Inherited state at least brings the port up. */

    uint32_t ctl = kakhi_rd(g_abar + H_CTL);
    if (!(ctl & GHC_AHCI_EN))
        kakhi_wr(g_abar + H_CTL, ctl | GHC_AHCI_EN);

    uint32_t pi = kakhi_rd(g_abar + H_PI);
    if (!pi) {                              /* pre-AHI-1.3: derive from CAP */
        uint32_t cap = kakhi_rd(g_abar + H_CAP);
        pi = (1u << ((cap & 0x1Fu) + 1)) - 1;
    }
    kprintf("ahci: %02x:%02x.%u ABAR %llx PI %08x\n",
            bus, dev, func, (unsigned long long)abar_pa, pi);

    for (int p = 0; p < 30 && g_ndisks < AHCI_MAX_DISKS; p++) {
        kakhi_disk_t *d;

        if (!(pi & (1u << p)))
            continue;
        d = &g_disks[g_ndisks];
        kakhi_memset((uint8_t *)d, 0, sizeof(*d));
        d->port = p;
        d->regs = g_abar + 0x100 + p * 0x80;
        if (kakhi_port_init(d))
            g_ndisks++;
    }
    return g_ndisks;
}

int kakhi_disk_count(void) { return g_ndisks; }

kakhi_disk_t *kakhi_disk_at(int i)
{
    return (i >= 0 && i < g_ndisks) ? &g_disks[i] : 0;
}
