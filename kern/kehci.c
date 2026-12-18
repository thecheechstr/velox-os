/*
 * Velox v1.0 kernel - EHCI host controller + USB enumeration (see kusb.h).
 *
 * Register map, qH/qTD layouts and bit positions follow the EHCI spec as
 * implemented by Linux (drivers/usb/host/ehci*.c) and, for the gate, by
 * QEMU's hw/usb/hcd-ehci.c - both were read side by side before writing
 * this, because the descriptor bit positions are exactly where silent
 * corruption lives (cf. the PDE-base lesson). Points worth remembering:
 *
 *  - The operational register block starts at CAPLENGTH (byte 0 of the
 *    ABAR), not at 0; PORTSC[p] sits at opreg+0x44+4p, CONFIGFLAG at
 *    opreg+0x40.
 *  - qH: next@0x00, epchar@0x04 (devaddr[6:0] | ep[11:8] | speed[13:12]
 *    | DTC[14] | H[15] | mplen[26:16]), epcap@0x08 (hubaddr[22:16] |
 *    port[29:23]), cur_qtd@0x0C, then the qTD overlay (next/alt/token/
 *    bufptr - the controller rewrites it at execute time; the driver
 *    writes only the next/alt pointers, at arm time, Linux qh_update
 *    style). qTD: next@0, alt@4, token@8, bufptr[5]@0x0C.
 *  - Token: toggle[31] | tbytes[30:16] | IOC[15] | cpage[13:12] |
 *    cerr[11:10] | pid[9:8] | ACTIVE[7] | HALT[6] | dberr[5] | babble[4]
 *    | xacterr[3]. A qTD buffer pointer carries the in-page offset in
 *    its low 12 bits (our pages are aligned: offset 0).
 *  - Async schedule: ASYNCLISTADDR points at any qH of the chain; the
 *    controller walks it looking for the H bit (head of reclamation).
 *    Horizontal links carry the qH type tag (pa | 0x2). The chain is a
 *    RING (tail qH -> head | tag), never LIST_END-terminated: the real
 *    i5-2400 ICH DMA-fetches a LIST_END (0x1) pointer as a physical
 *    address wherever it appears in a followed pointer (qH.next and the
 *    qH overlay alike) and HSE's on the abort - runs 6-19. QEMU's
 *    walker stops on circles (q->seen > 1), so the ring is gate-safe.
 *    One schedule per EHCI controller (g_c[]): this board splits its
 *    rear I/O across two controllers, and devices record which one
 *    they hung off (d->ctrl).
 *  - Arming a qTD goes through the qH OVERLAY (spec 4.10.2, exactly
 *    like Linux's qh_update): the controller executes whatever the
 *    overlay's "next qTD" pointer (qH+0x10) references - NOT the
 *    "current qTD" field (qH+0x0C), which is HC-owned writeback state
 *    and only consulted while the overlay token says ACTIVE. An idle
 *    qH points its overlay next/alt at a HALT-parked qTD (valid memory
 *    the walker skips); pointer 0 or LIST_END there gets fetched as a
 *    physical address and faults the HC. The ICH itself can violate
 *    this: finishing a qTD chain, it writes the last qTD's own next
 *    pointer into the overlay - for a single-qTD chain (every control
 *    qH here) that is LIST_END (0x1) - and the next walk reaching such
 *    a head HSEs (2026-12-16, deploy-fix4/5: EVERY fatal ring had a
 *    resident parked head with nxt/alt = LIST_END ahead of the armed
 *    head; the fatal doorbell can be any caller's - the poison sits
 *    in the ring). ke_doorbell enforces the invariant before every
 *    walk (ke_repair_idle_overlays): an idle head whose overlay does
 *    not name its own (parked) cur_qtd is re-parked there.
 *  - Doorbell (spec 4.8.2): after changing the schedule (linking a
 *    qH, re-pointing an endpoint, arming a qTD) software sets
 *    USBCMD.IAAD; the controller raises USBSTS.IAA when it has seen
 *    the change, and software must acknowledge it (write-1-clear) or
 *    the schedule walker stalls. QEMU implements this handshake
 *    exactly, so the gate exercises it.
 *  - Control transfers (Linux's proven recipe): SETUP qTD (DATA0), then
 *    data qTDs (first packet DATA1, toggle flips per full-maxpacket
 *    qTD), then a zero-length status qTD - always DATA1, PID inverted
 *    from the data stage; a no-data write's status is IN. We run the
 *    three phases through ONE qTD, re-arming it between phases (the
 *    controller frees the packet at writeback, so a re-arm between
 *    phases is race-free; an arm during flight merely cancels the
 *    cached queue, which the controller rebuilds).
 *  - Interrupt IN: the device NAKs while idle; a NAKed qTD stays ACTIVE
 *    and is retried without blocking the schedule walk, so "arm once,
 *    wait for ACTIVE to clear" delivers the report whenever it comes.
 *    On our timeout we set HALT to park the qTD, then re-arm next poll.
 *  - The qH speed field is set to high for every device: the gate's
 *    usb-kbd/usb-mouse are high-speed (usb_version=2 descriptors), and
 *    QEMU routes by device address regardless. Real-hardware full/low
 *    speed devices (if any) are an M2.6 revisit - PORTSC line status is
 *    the detection point.
 */
#include "kusb.h"
#include "kpci.h"
#include "kpmm.h"
#include "ktime.h"
#include "kprintf.h"
#include "kcon.h"

/* ---- capability registers (ABAR + 0) ---- */
#define CAP_CAPLENGTH 0x00     /* byte: operational block offset */
#define CAP_HCSPARAMS 0x04     /* [3:0] ports, [4] power control */
#define CAP_HCCPARAMS 0x08     /* [15:8] EHCI extended caps pointer (EECP) */

/* ---- operational registers (ABAR + CAPLENGTH) ---- */
#define O_USBCMD   0x00
#define O_USBSTS   0x04
#define O_USBINTR  0x08
#define O_FRINDEX  0x0C
#define O_PLIST    0x14
#define O_ALIST    0x18
#define O_CONFIGF  0x40
#define O_PORTSC(p) (0x44 + (p) * 4)

#define USBCMD_RUN    0x00000001u
#define USBCMD_RESET  0x00000002u
#define USBCMD_IAAD   0x00000040u   /* doorbell: async advance */
#define USBCMD_PSE    0x00000010u   /* periodic schedule enable */
#define USBCMD_ASE    0x00000020u

#define USBSTS_PCD    0x00000004u
#define USBSTS_HSE    0x00000010u   /* host system error - halts the HC
                                     * (bit 4, NOT bit 3: bit 3 is FLR,
                                     * frame-list rollover, which toggles
                                     * constantly in normal operation) */
#define USBSTS_IAA    0x00000020u   /* interrupt on async advance */
#define USBSTS_HALT   0x00001000u   /* HCHalted: 1 once RUN 1->0 stops */
#define USBSTS_PSS    0x00004000u   /* periodic schedule status: the
                                     * schedule's REAL state - the HC
                                     * updates it when PSE takes effect
                                     * (PSE is only evaluated at uframe
                                     * 000b); poll this, not the PSE
                                     * command bit (spec 2.3.2 / 4.6) */
#define USBSTS_ASS    0x00008000u

#define PORT_CONNECT  0x00000001u
#define PORT_CSC      0x00000002u
#define PORT_PED      0x00000004u
#define PORT_PEDC     0x00000008u
#define PORT_RESET    0x00000100u
#define PORT_POWER    0x00001000u
/* write-1-to-clear bits (QEMU masks the rest as read-only) */
#define PORT_RWC      (PORT_CSC | PORT_PEDC | 0x00000020u /* OCC */)

/* ---- qH / qTD ---- */
#define QH_NEXT_TAG   0x00000002u   /* type tag: queue head (async next
                                     * links and frame-list entries: the
                                     * type field is bits 2:1, QH = 1) */
#define LIST_END      0x00000001u   /* terminates async/periodic lists */
#define KE_FLIST_ENTRIES 1024       /* frame-list slots (FLS=00) */

#define EPCHAR_DEVADDR(a) ((a) & 0x7Fu)
#define EPCHAR_EP(e)      ((uint32_t)(e) << 8)
#define EPCHAR_SPEED(s)   ((uint32_t)(s) << 12)  /* 0 full, 1 low, 2 high */
#define EPCHAR_DTC        (1u << 14)   /* toggle from the qTD */
#define EPCHAR_HEAD       (1u << 15)
#define EPCHAR_MPLEN(m)   ((uint32_t)(m) << 16)
#define EPCHAR_C          (1u << 27)   /* control endpoint - the TT needs
                                        * it for split control sequencing
                                        * (Linux QH_CONTROL_EP, "for TT") */
#define EPCAP_HUBADDR(h)  ((uint32_t)(h) << 16)  /* 0 = root-direct */
#define EPCAP_PORT(p)     ((uint32_t)(p) << 23)
#define EPCAP_MULT1       (1u << 30)   /* high-bandwidth multiplier = 1:
                                        * the spec requires > 0 (a zero is
                                        * "undefined results"); Linux sets
                                        * EHCI_TUNE_MULT_TT=1 for every
                                        * LS/FS qH behind a TT */
#define EPCAP_SMASK_ALL   0x000000ffu  /* uframe (S) mask: all 8 */
#define EPCAP_CMASK_ALL   0x0000ff00u  /* C-frame mask: all 8 */
#define EPCAP_SMASK_START 0x00000001u  /* LS/FS split interrupt: start-split
                                        * at uframe 0 (spec 4.12.2.1 case 1) */
#define EPCAP_CMASK_SPLIT 0x00001c00u  /* LS/FS split interrupt: complete-split
                                        * at uframes 2-4 (spec Fig 4-17 case 1) */

#define TOK_TOGGLE   0x80000000u
#define TOK_TBYTES(n) ((uint32_t)(n) << 16)
#define TOK_IOC      0x00008000u
#define TOK_PID_OUT  0x00000000u
#define TOK_PID_IN   0x00000100u
#define TOK_PID_SETUP 0x00000200u
#define TOK_ACTIVE   0x00000080u
#define TOK_HALT     0x00000040u
#define TOK_ERRBITS  (0x00000038u)   /* dberr | babble | xacterr */

/* ---- USB hub class (bDeviceClass 0x09) ----
 * This board wires every USB connector through internal Intel
 * rate-matching hubs (8087:0024), one per EHCI controller - hub
 * recursion is what makes the rear ports visible. Class-request
 * encodings follow Linux's hub.c (USB 2.0 spec ch 11). */
#define HUB_PS_CONNECTION  0x0001u   /* GetPortStatus bits ... */
#define HUB_PS_RESET       0x0010u
#define HUB_PS_POWER       0x0100u
#define HUB_PS_LOW         0x0200u   /* ... negotiated speed, when reported */
#define HUB_PS_HIGH        0x0400u
#define HUB_CHG_CONNECT    0x0001u   /* GetPortStatus CHANGE word: any
                                      * connect-state change since the
                                      * last ack. Per USB 2.0 11.24.2.7.2
                                      * the latch is cleared ONLY by
                                      * ClearPortFeature(C_PORT_CONNECTION)
                                      * or a hub reset - NOT by the
                                      * GetPortStatus read. The poller's
                                      * action gate is the STATE compare
                                      * (conn vs live), so a stale latch
                                      * is harmless: the bit is just an
                                      * early-out filter that goes stale
                                      * after the port's first event. */
#define HUB_FEAT_RESET     4u        /* Set/ClearPortFeature selectors */
#define HUB_FEAT_POWER     8u
#define HUB_FEAT_C_RESET   20u
#define KEHUB_MAX_DEPTH    2         /* hub recursion levels */

typedef struct {
    uint32_t next;
    uint32_t epchar;
    uint32_t epcap;
    uint32_t cur_qtd;
    uint32_t next_qtd, alt_qtd, token;   /* overlay (HC-owned) */
    uint32_t bufptr[5];
    uint32_t bufptr_hi[5];
} __attribute__((packed, aligned(64))) kehci_qh_t;

typedef struct {
    uint32_t next;
    uint32_t altnext;
    uint32_t token;
    uint32_t bufptr[5];
    uint32_t bufptr_hi[5];
} __attribute__((packed, aligned(32))) kehci_qtd_t;

/* ---- controller state ----
 * One context per EHCI controller. This board's rear I/O is split
 * across TWO of them (00:1a.0 8086:1c2d + 00:1d.0 8086:1c26), and
 * each has its own operational registers, frame list and async
 * schedule - binding only the first (as M2.3 did) leaves every port
 * of the second invisible. QEMU's gate brings one up. */
#define KEHCI_MAX_CTRL 4

typedef struct {
    int      alive;
    int      ppc;                 /* port power control present */
    int      nports;
    uint8_t  bus, dev, func;      /* PCI location */
    volatile uint8_t *regs;       /* ABAR (kmmu mapped it uncached) */
    uint8_t *opreg;               /* regs + CAPLENGTH */
    uint64_t flist_pa;
    uint8_t *flist;               /* 1024-entry periodic frame list */
    uint64_t async_head_pa;       /* = dummy_pa: ALIST is the reclamation
                                   * header, always (see ke_async_rebuild) */
    uint64_t dummy_pa;            /* reclamation header qH: the H-bit list
                                   * head permanently at ASYNCLISTADDR
                                   * (EDK2 EhciSched.c recipe; EHCI 3.6.2.1
                                   * H / 4.8.3 / 4.8.6). Never NULL: the
                                   * real ICH raises HSE and halts on a
                                   * NULL async list - see ke_ctrl_init. */
    uint64_t dummy_qtd_pa;        /* the header's inert parked qTD - the
                                   * overlay must name a real qTD, never
                                   * LIST_END/0 (run 12) */
    /* async qH chain: control qHs only - the real ICH's async walker
     * does NOT service interrupt endpoints there (the spec puts
     * interrupt/iso in the periodic schedule; QEMU services them in
     * async either way, which is why the gate never saw it). The H bit
     * lives on the reclamation header (dummy_pa), never here; the chain
     * rings BEHIND the header (ke_async_rebuild). Rebuilt wholesale on
     * membership changes. */
    kehci_qh_t *qlist[2 * KUSB_MAX_DEVS];
    int qlen;
    /* periodic schedule: interrupt qHs, linked into every frame-list
     * slot (see ke_periodic_rebuild); pse_on mirrors the USBCMD.PSE
     * bit so the async halt-restart preserves it */
    kehci_qh_t *plist[2 * KUSB_MAX_DEVS];
    int plen;
    int pse_on;
    int recover_pending;   /* the hub sweep hit an HSE: kusb_scan must
                            * recover + rescan even if the HSE bit is no
                            * longer latched by the time the scan-level
                            * check runs (observed: this ICH had it set
                            * at the sweep's break and it did not
                            * trigger the rescan - the flag makes the
                            * trigger independent of the bit's lifetime) */
    int pool_exhausted;    /* an enumerate on this controller failed on
                             * ke_pool_alloc (no DMA pages): kusb_scan
                             * must reset the controller (ke_pool_thaw
                             * inside kehc_recover) and rescan - the
                             * quarantine is only released by an
                             * HCRESET, so without this a pool exhausted
                             * by hot-plug churn can never be reclaimed
                             * short of a reboot. Set in enumerate_dev,
                             * cleared by the recovery that thaws. */
    int hse_seen;          /* HSE latched since the last W1C: the
                             * doorbell path prints the ring dump once,
                             * on the transition (see ke_doorbell) */
    int hp_halted;         /* hot-plug poller: saw a halted controller
                             * last cycle - the auto-recovery trigger
                             * fires once per episode (0->1), never a
                             * second per second while the controller
                             * stays down or the budget is spent */
} kehci_ctrl_t;

static kehci_ctrl_t g_c[KEHCI_MAX_CTRL];
static int g_nc;                  /* controllers brought up so far */

/* controller-independent globals: the setup packet (transfers are
 * synchronous, so one is ever in flight) and the device table */
static uint8_t g_setup[8];       /* control setup packet (DMA-safe .bss) */
static kusb_dev_t g_devs[KUSB_MAX_DEVS];

/* Ports whose device took the controller down with a host system error
 * (HSE). A bad device STALLs/wedges the bus; after HSE recovery we skip
 * these on the rescan so the healthy neighbours on the same controller
 * can enumerate. Keyed (controller, hub port) - stable across the hub's
 * re-enumeration. M2: sticky for the boot (a port that proves fatal is
 * not retried). */
#define KE_BAD_MAX 8
static struct { uint8_t ctrl, port, in_use; } g_bad[KE_BAD_MAX];

static void ke_bad_mark(int ctrl, int port)
{
    for (int i = 0; i < KE_BAD_MAX; i++)
        if (g_bad[i].in_use && g_bad[i].ctrl == ctrl &&
            g_bad[i].port == port)
            return;
    for (int i = 0; i < KE_BAD_MAX; i++)
        if (!g_bad[i].in_use) {
            g_bad[i].ctrl  = (uint8_t)ctrl;
            g_bad[i].port  = (uint8_t)port;
            g_bad[i].in_use = 1;
            return;
        }
}

static int ke_bad_is(int ctrl, int port)
{
    for (int i = 0; i < KE_BAD_MAX; i++)
        if (g_bad[i].in_use && g_bad[i].ctrl == ctrl &&
            g_bad[i].port == port)
            return 1;
    return 0;
}

/* HSE-recovery budget per controller (boot-sticky): bounded so a bad
 * device that is still plugged in cannot loop the recovery forever. */
static uint8_t g_recovers[KEHCI_MAX_CTRL];

static inline uint32_t ke_rd(const volatile uint8_t *p)
{
    return *(const volatile uint32_t *)p;
}

static inline void ke_wr(volatile uint8_t *p, uint32_t v)
{
    *(volatile uint32_t *)p = v;
}

/* Diagnostic: dump the whole async schedule as the HC sees it - the
 * reclamation header and every member qH (epchar/epcap/cur_qtd/next)
 * plus whether the qTD at cur_qtd is still ACTIVE, i.e. whether the
 * walk the doorbell triggers has WORK in the ring. Printed on the HSE
 * latch transition (ke_doorbell) to pin the ring shape and armed state
 * of the fatal walk. */
static void ke_dump_async(kehci_ctrl_t *c, const char *tag)
{
    kehci_qh_t *hd = (kehci_qh_t *)(uintptr_t)c->dummy_pa;

    kprintf("usb: %s: sts %08x cmd %08x alist %08x qlen %d\n",
            tag, ke_rd(c->opreg + O_USBSTS), ke_rd(c->opreg + O_USBCMD),
            ke_rd(c->opreg + O_ALIST), c->qlen);
    kprintf("usb: %s: hdr %08x next %08x epchar %08x tok %08x\n",
            tag, (uint32_t)(uintptr_t)hd, hd->next, hd->epchar,
            hd->token);
    for (int i = 0; i < c->qlen; i++) {
        kehci_qh_t *q = c->qlist[i];
        uint32_t cq = q->cur_qtd & ~1u;
        int armed = 0;

        if (cq && cq != 0x1u)
            armed = ((kehci_qtd_t *)(uintptr_t)cq)->token & TOK_ACTIVE;
        kprintf("usb: %s: [%d] %08x next %08x epchar %08x epcap %08x "
                "cur %08x nxt %08x alt %08x %s\n",
                tag, i, (uint32_t)(uintptr_t)q, q->next, q->epchar,
                q->epcap, q->cur_qtd, q->next_qtd, q->alt_qtd,
                armed ? "ARMED" : "parked");
    }
}

/* Ring the async-schedule doorbell (spec 4.8.2) after a schedule
 * change or an arm: set USBCMD.IAAD, wait for the controller to
 * acknowledge with USBSTS.IAA, then clear it (write-1). Without the
 * acknowledge the schedule walker stalls forever - QEMU enforces
 * exactly this, so a missing ack here shows up as universal timeouts.
 * The wait is bounded: if the controller never raises IAA we proceed
 * anyway (a stale cache costs at most one extra schedule walk).
 *
 * HSE catch: the IAA ack means the walker REPOSITIONED - the walk it
 * triggers can then latch HSE behind our back (2026-12-16: the ack
 * came, the walk halted the controller, and only the NEXT doorbell
 * found it - "IAA never came"). So check the HSE bit on the transition
 * after every ack and dump the ring as it was when the fatal walk ran.
 */
/* defined below, after ke_dma_flush: re-park the idle qH overlays the
 * ICH has LIST_END-poisoned before the walk this doorbell triggers */
static void ke_repair_idle_overlays(kehci_ctrl_t *c);

static void ke_doorbell(kehci_ctrl_t *c)
{
    volatile uint8_t *r = c->opreg;
    uint64_t t0 = ktime_us();
    uint32_t sts;

    if ((ke_rd(r + O_USBSTS) & USBSTS_HSE) && !c->hse_seen) {
        /* latched before this doorbell even rang - the previous walk
         * is the fatal one; dump and stop poking this controller */
        c->hse_seen = 1;
        kprintf("usb: HSE already latched before doorbell\n");
        ke_dump_async(c, "HSE");
        return;
    }
    ke_repair_idle_overlays(c);
    ke_wr(r + O_USBCMD, ke_rd(r + O_USBCMD) | USBCMD_IAAD);
    while (!(sts = ke_rd(r + O_USBSTS) & (USBSTS_IAA | USBSTS_HSE))) {
        if (ktime_us() - t0 > 500000) {
            /* A SLOW ack, not a dead walker: on this ICH the IAA for a
             * walk that NAK-storms a split transfer regularly takes
             * well past 100 ms (the transfer then completes anyway).
             * The old 100 ms bound + hse_seen set + "HSE" dump was a
             * false alarm every time (sts had no HSE bit) and - worse
             * - the stolen hse_seen flag then MASKED a genuine HSE
             * transition check on the next doorbell. Proceed (the
             * designed behavior: a slow ack costs at most one extra
             * walk); do not touch hse_seen; one line, no dump. */
            kprintf("usb: doorbell: IAA slow (>500 ms, cmd %08x sts "
                    "%08x) - proceeding\n",
                    ke_rd(r + O_USBCMD), ke_rd(r + O_USBSTS));
            return;
        }
    }
    if (sts & USBSTS_HSE) {
        c->hse_seen = 1;
        kprintf("usb: HSE latched by this walk (sts %08x)\n",
                ke_rd(r + O_USBSTS));
        ke_dump_async(c, "HSE");
        return;
    }
    ke_wr(r + O_USBSTS, USBSTS_IAA);
}

static void ke_memset(uint8_t *d, uint8_t v, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++)
        d[i] = v;
}

/* Push a DMA buffer's cache lines out to memory (clflush per 64B line +
 * sfence). x86 DMA is normally snooping, so this is belt-and-braces; it
 * costs a few instructions per schedule touch and removes the
 * "device reads stale cache" variable entirely. */
static void ke_dma_flush(const void *va, uint64_t len)
{
    const uint8_t *p = (const uint8_t *)va;
    const uint8_t *end = p + len;

    for (; p < end; p += 64)
        __asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
    __asm__ volatile("sfence" ::: "memory");
}

/* Enforce the idle-overlay invariant (top of file, run 12) right
 * before the walk a doorbell triggers: this ICH does not leave an
 * idle qH's overlay alone - finishing a qTD chain, it writes the last
 * qTD's own next pointer into the overlay's next_qtd/alt_qtd, and for
 * a single-qTD chain (every control qH here) that is LIST_END (0x1).
 * The next walk reaching such a head DMA-fetches PA 0x1 and latches
 * HSE (2026-12-16, deploy-fix4/5: every fatal ring had a resident
 * parked head - the root-direct hub's control qH - with nxt/alt =
 * LIST_END ahead of the armed head; the fatal doorbell could be a
 * heal retry, a plain next request, or a NEIGHBOUR'S probe - the
 * poison sits in the ring, not in the caller). Re-park such an
 * overlay on the head's own last qTD (cur_qtd - HALT-parked by the
 * phase code after every completion), so the walker finds valid
 * memory to skip. Only IDLE heads are touched: cur_qtd must name a
 * real qTD whose token is not ACTIVE - a head mid-execution has
 * HC-owned overlay state that must not be rewritten under the walker.
 * Walks the SOFTWARE qlist (not the hardware links): a corrupted ring
 * must not be able to loop the repair. */
static void ke_repair_idle_overlays(kehci_ctrl_t *c)
{
    /* the reclamation header is in the ring the walk traverses (tail
     * -> header -> head) and its overlay is fetched like any qH's;
     * its cur_qtd stays 0 (the walker stops at its H bit without
     * executing it), so its home is the dedicated parked qTD */
    if (c->dummy_qtd_pa) {
        kehci_qh_t *hd = (kehci_qh_t *)(uintptr_t)c->dummy_pa;

        if (hd->next_qtd != (uint32_t)c->dummy_qtd_pa ||
            hd->alt_qtd  != (uint32_t)c->dummy_qtd_pa) {
            hd->next_qtd = (uint32_t)c->dummy_qtd_pa;
            hd->alt_qtd  = (uint32_t)c->dummy_qtd_pa;
            ke_dma_flush(hd, sizeof(*hd));
        }
    }
    for (int i = 0; i < c->qlen; i++) {
        kehci_qh_t *qh = c->qlist[i];
        uint32_t cur = qh->cur_qtd & ~1u;    /* LIST_END (0x1) -> 0 */

        if (!cur)
            continue;
        {
            kehci_qtd_t *qtd = (kehci_qtd_t *)(uintptr_t)cur;

            if (qtd->token & TOK_ACTIVE)
                continue;    /* mid-execution: HC owns the overlay */
            if (qh->next_qtd != cur || qh->alt_qtd != cur) {
                kprintf("usb: doorbell: re-parked idle overlay qh %08x "
                        "(nxt %08x -> %08x)\n", (uint32_t)(uintptr_t)qh,
                        qh->next_qtd, cur);
                qh->next_qtd = cur;
                qh->alt_qtd  = cur;
                ke_dma_flush(qh, sizeof(*qh));
            }
        }
    }
}

/* ---- 32-bit wire pool (2026-12-17, the c1040000 resolution) ----
 * The ICH9's EHCI DMA engine issues 32-bit addresses: every queue
 * structure and every buffer it walks is a 32-bit PA field, so a page
 * above 4 GiB is fetched by the ICH from the ALIASED low-word page.
 * The general PMM scan (page-index hint masked by the word mask - a
 * scrambled start) hands out 0x1_xxxxxxxx pages as soon as its start
 * wraps through the upper region: the v11 boot took 15 below-4G
 * pages in a row and then jumped to 0x1_01040000, which read like a
 * 15-page budget but was a scan-ORDER artifact - kpmm_free32_count
 * shows ~811K free pages below 4G on this box. v9's "c1040000
 * double-alloc" was exactly that: the hub's qH at 0x0_c1040000 and
 * the ADATA's qTD at 0x1_c1040000 - two distinct pages the PMM never
 * double-allocated, one wire address. The ICH walked the hub's qH
 * image as a qTD (the qH fields reinterpret as qTD token/buf0-2),
 * DMA'd to the reinterpreted PAs, and the stray writes into .bss
 * (bmp/state bits, the g_devs high words) were the downstream damage.
 *
 * The pool: below-4G pages, 128 B slots. Each qH (128 B
 * struct, the HC's cached writeback spans it), qTD (64 B) and report
 * buffer (<= 64 B) gets its own slot - unique wire PAs, no aliasing
 * possible. A freed slot is QUARANTINED: the ICH's PA-keyed qH cache
 * survives only an HCRESET, so a reused slot could be hit by a stale
 * cache writeback; ke_pool_thaw (every controller reset) releases
 * the quarantine. 16 pages = 512 slots (2026-12-17: 3 pages / 96
 * slots ran out under SUSTAINED churn - every teardown quarantines
 * its 5 slots and only a controller reset thaws them, so each
 * unplug/replug cycle burns 5 slots for the rest of the boot; ~13
 * fast cycles exhausted the 96-slot pool and left a connected but
 * unenumerable device. 512 slots = ~97 such cycles per boot; low
 * RAM is 3.19 GB on this board, 64 KB costs nothing. When it IS
 * exhausted: the poller one-shot-blocks the port (no 1/s retry
 * storm) and a manual `usb` spends the shared 4/boot budget on a
 * controller reset + thaw - see pool_exhausted). */
#define KE_POOL_PGS    16
#define KE_POOL_SPP    (4096 / 128)          /* 32 slots per page */
static uint64_t  g_pool_pgs[KE_POOL_PGS];
static uint32_t  g_pool_used[KE_POOL_PGS];   /* one bit per slot */
static uint32_t  g_pool_quar[KE_POOL_PGS];   /* free but not allocatable */
static int       g_pool_ready;

/* One zeroed below-4G page from the PMM; 0 on exhaustion. */
static uint64_t ke_page32(void)
{
    uint64_t p = kpmm_alloc_page32();

    if (p) {
        kprintf("usb: page32 %016llx\n", (unsigned long long)p);
        ke_memset((uint8_t *)(uintptr_t)p, 0, 4096);
    }
    return p;
}

static int ke_pool_init(void)
{
    int n = 0;

    g_pool_ready = 0;
    for (int p = 0; p < KE_POOL_PGS; p++)
        if ((g_pool_pgs[p] = ke_page32()))
            n++;
        else
            break;
    g_pool_used[0] = g_pool_used[1] = g_pool_used[2] = 0;
    g_pool_quar[0] = g_pool_quar[1] = g_pool_quar[2] = 0;
    kprintf("usb: pool32 %d/%d page(s) below 4G (%llu free there)\n",
            n, KE_POOL_PGS,
            (unsigned long long)kpmm_free32_count());
    if (n < KE_POOL_PGS) {
        /* without the full pool the slot math below (512 slots for
         * 5 devices + hubs + retry/retire churn + the quarantine
         * burn of hot-plug cycles) runs out; a partial pool just
         * trades the alias bug for a mid-boot exhaustion */
        for (int p = 0; p < n; p++)
            kpmm_free_page(g_pool_pgs[p]);
        g_pool_pgs[0] = 0;
        return 0;
    }
    g_pool_ready = 1;
    return 1;
}

/* One zeroed 128 B slot; 0 when the pool is exhausted. Re-zeroed on
 * every hand-out: a thawed slot carries its last occupant's fields
 * (qh_init does not write every word - a stale overlay bufptr would
 * send the ICH's DMA at the old buffer). */
static uint64_t ke_pool_alloc(void)
{
    if (!g_pool_ready)
        return 0;
    for (int p = 0; p < KE_POOL_PGS; p++) {
        uint32_t f = ~(g_pool_used[p] | g_pool_quar[p]);

        if (!f)
            continue;
        int s = __builtin_ctz(f);
        uint64_t pa = g_pool_pgs[p] + (uint64_t)s * 128;

        g_pool_used[p] |= 1u << s;
        ke_memset((uint8_t *)(uintptr_t)pa, 0, 128);
        return pa;
    }
    return 0;
}

/* Quarantine a slot (the ICH may still hold a cached copy keyed by
 * its PA). A non-pool address (0, or a pre-pool page) is ignored. */
static void ke_pool_free(uint64_t pa)
{
    if (!g_pool_ready || !pa)
        return;
    for (int p = 0; p < KE_POOL_PGS; p++) {
        uint64_t lo = g_pool_pgs[p], hi = g_pool_pgs[p] + 4096;

        if (pa < lo || pa >= hi)
            continue;
        int s = (int)((pa - lo) / 128);

        if (g_pool_used[p] & (1u << s)) {
            g_pool_used[p] &= ~(1u << s);
            g_pool_quar[p] |= 1u << s;
        }
        return;
    }
}

/* After an HCRESET the ICH's queue-head cache is gone: quarantined
 * slots are clean to hand out again, and any hub port the poller
 * parked on pool exhaustion can retry (the reset reclaimed the pool
 * it was blocked for). */
static void ke_pool_thaw(void)
{
    g_pool_quar[0] = g_pool_quar[1] = g_pool_quar[2] = 0;
    for (int i = 0; i < KUSB_MAX_DEVS; i++)
        g_devs[i].hp_poolblock = 0;
}

/* ---- async schedule membership ---- */

/* Re-link this controller's async chain and point ASYNCLISTADDR at it.
 *
 * Topology (EDK2 EhciSched.c, the proven real-ICH recipe; EHCI 3.6.2.1
 * H / 4.8.3 / 4.8.6): ASYNCLISTADDR is permanently the RECLAMATION
 * HEADER - a dedicated inert qH carrying the H bit, self-linked when the
 * schedule is empty. The active control qHs ring BEHIND it:
 *   header -> qh0 -> qh1 -> ... -> qhN -> header
 * The H bit marks the walk's stop point (4.8.3: a walk reaching the H qH
 * with the USBSTS Reclamation bit clear stops traversal there), so it
 * must never sit on a live device qH: the old H-on-qlist[0] layout put
 * the hub's qH - a live control qH - at ALIST with the H bit, and every
 * walk stopped at it, starving every qH linked behind it (the behind-hub
 * enumeration HSE: the root-direct hub always enumerated because it WAS
 * the head; the device behind it never ran). QEMU's model (waitlisthead:
 * find the H qH, REC 1->0 at the first H hit, stop at the second) hides
 * the difference, which is why the gate stayed green.
 *
 * Every horizontal link is a qH PA with the QH type tag - the ring never
 * carries LIST_END (run 20: the real ICH's async walker DMA-fetches a
 * LIST_END (0x1) pointer as a physical address; the tail links back to
 * the header instead).
 *
 * ASE follows the schedule: it is enabled exactly while c->qlen > 0.
 * The real i5-2400 ICH raises HSE - host system error - the instant
 * the async walker runs on an empty schedule (NULL list runs 6-7,
 * dummy-head list runs 9-10: same signature, RUN cleared, HALT set,
 * and PORTSC wiped to 0 - the halt also takes the port state down,
 * which is what made PR look "stuck": a halted controller ignores
 * PORTSC writes). Run 10 proved the other half: RUN-only (ASE off)
 * keeps the HC healthy and the port reset/release/PED all work first
 * try. So: walk only real qHs; an empty schedule means ASE off. */
static void ke_async_rebuild(kehci_ctrl_t *c, int doorbell)
{
    volatile uint8_t *r = c->opreg;
    kehci_qh_t *hd = (kehci_qh_t *)(uintptr_t)c->dummy_pa;

    for (int i = 0; i < c->qlen; i++) {
        kehci_qh_t *qh = c->qlist[i];
        /* RING the chain: the tail qH links back to the header (not
         * LIST_END - run 20). */
        kehci_qh_t *nx = (i + 1 < c->qlen) ? c->qlist[i + 1] : hd;
        uint64_t nxt = (uint64_t)(uintptr_t)nx | QH_NEXT_TAG;

        qh->next = (uint32_t)nxt;
        qh->epchar &= ~EPCHAR_HEAD;   /* the header owns the H bit */
    }
    /* the header links to the first active qH - or to itself when the
     * schedule is empty (ASE is off then; the walker never runs) */
    hd->next = (uint32_t)((c->qlen ? (uint64_t)(uintptr_t)c->qlist[0]
                                   : c->dummy_pa) | QH_NEXT_TAG);
    hd->epchar |= EPCHAR_HEAD;
    /* the re-link dirtied the qH cache lines - push them out */
    for (int i = 0; i < c->qlen; i++)
        ke_dma_flush(c->qlist[i], sizeof(kehci_qh_t));
    ke_dma_flush(hd, sizeof(*hd));
    /* ALIST is the header, always: never 0 (the real ICH HSEs and halts
     * on a NULL async list) and never a live qH (the H-bit walk stop). */
    c->async_head_pa = c->dummy_pa;
    ke_wr(r + O_ALIST, (uint32_t)c->dummy_pa);
    /* ASE on iff the chain is non-empty - ALIST points at real qHs
     * (behind the header) before the walker is allowed to see them */
    uint32_t cmd = ke_rd(r + O_USBCMD);
    uint32_t want = c->qlen ? (cmd | USBCMD_ASE) : (cmd & ~USBCMD_ASE);

    if (c->qlen && (want & USBCMD_ASE) && !(cmd & USBCMD_ASE)) {
        /* This ICH clears ASYNCLISTADDR when the ASE 0->1 write lands
         * while RUN is on, and the walker fetches it the instant ASE
         * goes up - a post-ASE re-write is too late (the HC has already
         * HSE'd on the PA-0 fetch). So halt, (re)write the head, then
         * start RUN+ASE in one write (the spec's clean-start order). */
        ke_wr(r + O_USBCMD, 0);                 /* halt */
        ke_wr(r + O_ALIST, (uint32_t)c->dummy_pa);
        /* halt clears PSE too - restore it when the periodic schedule
         * is live, or a later device's enumeration would silently stop
         * the interrupt-endpoint walker */
        ke_wr(r + O_USBCMD, USBCMD_RUN | USBCMD_ASE |
                             (c->pse_on ? USBCMD_PSE : 0));
    } else if (want != cmd) {
        ke_wr(r + O_USBCMD, want);
    }
    /* The doorbell is the CALLER's call. ke_async_add (an armed qH just
     * joined) must ring it: that walk has work. ke_async_remove must
     * NOT: the old code never doorbelled a ring without an armed qTD,
     * and this ICH halts (HSE) on an async walk that traverses the ring
     * without executing a qTD - 2026-12-16 the transfer-end unlink's
     * doorbell walked a parked-only ring and the controller died
     * (deploy-fix1; the pre-unlink boots never doorbelled such a ring
     * and sat parked, ASE-on, for minutes healthy - the walker is
     * event-driven, it walks on IAAD, never spontaneously). A RAM-only
     * remove is picked up by the NEXT armed add's doorbell, whose walk
     * has the proven-safe shape: parked HS heads, then the armed qH.
     * (An empty header-only schedule also gets no doorbell - nothing
     * changed for the walker, and QEMU's doorbell servicing on an idle
     * schedule is fragile - AGENTS.md EHCI gotchas.) */
    if (doorbell && c->qlen)
        ke_doorbell(c);
}

static void ke_async_add(kehci_ctrl_t *c, kehci_qh_t *qh)
{
    if (c->qlen < (int)(sizeof(c->qlist) / sizeof(c->qlist[0])))
        c->qlist[c->qlen++] = qh;
    /* 2026-12-17: full-width trace of what the qlist actually holds
     * (the .bss-pointer corruption hunt). Diagnostic. */
    kprintf("usb: async add qh %016llx (qlen %d)\n",
            (unsigned long long)(uintptr_t)qh, c->qlen);
    ke_async_rebuild(c, 1);
}

/* Drop a qH from the chain (enumeration failure cleanup, and - since
 * the parked-split-qH fix - every split control transfer's exit).
 * Doorbell-less: see ke_async_rebuild. The pages stay allocated - the
 * controller may still hold a cached queue on them; M2 simplicity. */
static void ke_async_remove(kehci_ctrl_t *c, kehci_qh_t *qh)
{
    for (int i = 0; i < c->qlen; i++) {
        if (c->qlist[i] != qh)
            continue;
        for (int j = i; j + 1 < c->qlen; j++)
            c->qlist[j] = c->qlist[j + 1];
        c->qlen--;
        break;
    }
    ke_async_rebuild(c, 0);
}

/* ---- periodic schedule (interrupt endpoints) ----
 * The real i5-2400 ICH does NOT service interrupt endpoints in the
 * async schedule: with the interrupt qH ringed into async, 250+
 * doorbells left its qTD untouched (token frozen at the armed value,
 * no error bits, controller healthy) while control qTDs interleaved
 * in the same ring executed fine - the async walker skips interrupt
 * qHs silently. The spec puts interrupt/iso in the periodic schedule
 * (Linux allocates periodic slots for every PIPE_INTERRUPT qH,
 * ehci-q.c); QEMU services interrupt qHs in async too, which is why
 * the QEMU gate never caught the divergence.
 *
 * Every interrupt qH goes into EVERY frame-list slot by default
 * (step 1): the HC then services each endpoint once per frame. That
 * is the poll model we want (a keypress is picked up within ~1 ms of
 * the arm, no interval bookkeeping), and an idle visit is cheap - the
 * qTD stays HALT-parked between arms, so the walker just fetches qH +
 * qTD and moves on. step > 1 links the chain head into every step-th
 * slot (the bInterval placement Linux uses, ehci-sched.c
 * qh_link_periodic) - the LS probe's Linux-placement phase uses it.
 * The chain inside a slot: slot -> qh0 -> qh1 -> ... -> LIST_END (the
 * horizontal link, qH.next, is a normal next-link pointer: QH_NEXT_TAG
 * for another qH, LIST_END for the tail).
 *
 * Restart discipline (spec 4.6): PSE is only EVALUATED at uframe 000b,
 * and the schedule must not hold an ACTIVE SPLIT work item straddling
 * uframe 000b when PSE goes 1->0 - otherwise the result is undefined.
 * A restart therefore first pulls every qH out of the walk (slots ->
 * LIST_END) and lets an in-flight split finish (start at uframe 0
 * completes by uframe 4, FrameTag expiry within ~2 frames; 4 ms =
 * 4 frames covers it), THEN does the proven full halt/re-enable and
 * waits on the STATUS bits (HCHalted for the stop, PSS - the
 * schedule's real state - for the start) instead of assuming the
 * transitions took. */
static void ke_periodic_rebuild(kehci_ctrl_t *c, int step)
{
    volatile uint8_t *r = c->opreg;
    uint32_t *fl = (uint32_t *)(uintptr_t)c->flist;
    int n = c->plen;
    uint32_t sts;

    if (step < 1)
        step = 1;
    /* 1. new schedule contents in RAM (chain links + slot values) */
    for (int i = 0; i < n; i++) {
        kehci_qh_t *qh = c->plist[i];
        uint32_t nx = (i + 1 < n)
                    ? ((uint32_t)(uintptr_t)c->plist[i + 1] | QH_NEXT_TAG)
                    : LIST_END;

        qh->next = nx;
        qh->epchar &= ~EPCHAR_HEAD;     /* H bit is async-head only */
        ke_dma_flush(qh, sizeof(*qh));
    }
    for (int s = 0; s < KE_FLIST_ENTRIES; s++)
        fl[s] = (n && (s % step) == 0)
              ? ((uint32_t)(uintptr_t)c->plist[0] | QH_NEXT_TAG)
              : LIST_END;
    ke_dma_flush(c->flist, KE_FLIST_ENTRIES * 4);

    /* 2. if the walker is live on the OLD contents, spec 4.6 prep:
     *    empty the walk and give any in-flight split a couple of
     *    frames to complete before PSE is dropped. */
    if ((ke_rd(r + O_USBCMD) & USBCMD_PSE) ||
        (ke_rd(r + O_USBSTS) & USBSTS_PSS)) {
        for (int s = 0; s < KE_FLIST_ENTRIES; s++)
            fl[s] = LIST_END;
        ke_dma_flush(c->flist, KE_FLIST_ENTRIES * 4);
        ktime_mdelay(4000);
    }

    /* 3. the proven full halt/re-enable: halt (also drops PSE), wait
     *    for the stop, ALIST (an ASE 0->1 write while RUN is on
     *    clears ALIST on this ICH - see ke_async_rebuild), PLIST
     *    re-asserted (this ICH's enable writes are quirk-prone; the
     *    periodic walker must not come up on a clobbered base). */
    ke_wr(r + O_USBCMD, 0);
    for (int i = 0; i < 200; i++) {
        sts = ke_rd(r + O_USBSTS);
        if (sts & USBSTS_HALT)
            break;
        ktime_mdelay(1000);
    }
    ke_wr(r + O_ALIST, (uint32_t)c->async_head_pa);
    ke_wr(r + O_PLIST, (uint32_t)c->flist_pa);

    /* 4. re-assert the new slots (the stop prep clobbered them) and
     *    start the walker: PSE on iff the chain is non-empty. */
    for (int s = 0; s < KE_FLIST_ENTRIES; s++)
        fl[s] = (n && (s % step) == 0)
              ? ((uint32_t)(uintptr_t)c->plist[0] | QH_NEXT_TAG)
              : LIST_END;
    ke_dma_flush(c->flist, KE_FLIST_ENTRIES * 4);

    if (n) {
        ke_wr(r + O_USBCMD, USBCMD_RUN | USBCMD_PSE |
                         (c->qlen ? USBCMD_ASE : 0u));
        for (int i = 0; i < 200; i++) {
            sts = ke_rd(r + O_USBSTS);
            if (sts & USBSTS_PSS)
                break;
            ktime_mdelay(1000);
        }
        if (!(sts & USBSTS_PSS))
            kcon_write("usb: WARN: PSS low after PSE start\n");
        c->pse_on = 1;
        ke_doorbell(c);
    } else {
        c->pse_on = 0;
    }
}

/* ---- qTD engine ---- */

/* qH/qTD initialization (defined below, with the enumeration code):
 * point a qH at (devaddr, ep) with the idle overlay parked on a real
 * qTD. */
static void qh_init(kehci_qh_t *qh, uint8_t devaddr, int ep, int port,
                    uint8_t hubaddr, int speed, uint16_t mplen, int control,
                    uint64_t qtd_pa);
static int hub_port_reset(kusb_dev_t *hub, int port1);
static void kehp_teardown(kusb_dev_t *d);

/* ClearTTBuffer + endpoint-halt-clear for a behind-hub LS/FS device
 * (defined below with the hub code); ke_intr_live_join heals a wedged
 * TT before retrying a dead periodic seed. */
static int ke_clear_tt_buffer(kusb_dev_t *hub, uint8_t devaddr);

/* Wait for the qTD to leave the ACTIVE state. Returns 0 when it
 * completed cleanly, -1 on error bits, -2 on timeout. The qTD is left
 * as the controller wrote it back (ACTIVE clear); the caller decides
 * whether to HALT-park it (poll timeouts) or re-arm it. */
static int ke_qtd_wait(kehci_qtd_t *qtd, uint32_t timeout_us)
{
    uint64_t t0 = ktime_us();

    for (;;) {
        uint32_t tok = qtd->token;

        if (!(tok & TOK_ACTIVE)) {
            if (tok & (TOK_HALT | TOK_ERRBITS))
                return -1;
            return 0;
        }
        if (ktime_us() - t0 > timeout_us)
            return -2;
    }
}

/* Park a qTD the controller may still be retrying: HALT + inactive.
 * A controller hold on the old token merely cancels its cached queue
 * (verify mismatch), which it rebuilds on the next pass. */
static void ke_qtd_park(kehci_qtd_t *qtd)
{
    qtd->token = (qtd->token & ~(TOK_ACTIVE | TOK_TOGGLE)) | TOK_HALT;
}

/* Canary: 1 if (cqh_pa, cqtd_pa) collide with anything the ICH walks
 * or writes on this controller: a ring qH slot, a ring qH's parked
 * qTD slot, or the reclamation header / its qTD / the frame list.
 * With the 32-bit wire pool (see ke_pool_init) every structure has a
 * unique below-4G slot, so a hit means the pool bitmap or the .bss
 * holding the slot PAs got corrupted - refuse the arm and let the
 * log say so, instead of handing the ICH a colliding pair (v9's
 * ADATA qTD-on-hub-qH arm was exactly that, via an above-4G alias). */
static int ke_ring_alias(kusb_dev_t *d)
{
    kehci_ctrl_t *c = &g_c[d->ctrl];

    if (d->cqh_pa == d->cqtd_pa)
        return 1;
    if (d->cqh_pa == c->dummy_pa || d->cqtd_pa == c->dummy_pa ||
        d->cqh_pa == c->dummy_qtd_pa || d->cqtd_pa == c->dummy_qtd_pa ||
        d->cqh_pa == c->flist_pa || d->cqtd_pa == c->flist_pa)
        return 1;
    uint32_t hlo = (uint32_t)d->cqh_pa;   /* wire width: 32 bits (v11) */
    uint32_t tlo = (uint32_t)d->cqtd_pa;

    for (int i = 0; i < c->qlen; i++) {
        kehci_qh_t *qh = c->qlist[i];
        uint64_t p   = (uint64_t)(uintptr_t)qh;
        uint64_t cur = qh->cur_qtd & ~1u;   /* LIST_END (0x1) -> 0 */
        /* Strictly our own entry (full 64 bits): an entry with the
         * same low word but a different high word is the alias we are
         * hunting, not ourselves - it must hit the checks below. */
        int mine = (p == d->cqh_pa);

        /* 2026-12-17: low-word compare (the ICH only ever sees 32-bit
         * PAs), full-width prints - the v10 boot hid a corrupted high
         * word in the .bss-held pointers that a 64-bit compare missed.
         * Diagnostic: shows WHICH entry/check fired. */
        if (tlo == (uint32_t)p) {
            kprintf("usb: ARM-ALIAS hit: qtd %016llx == ring qh %016llx\n",
                    (unsigned long long)d->cqtd_pa,
                    (unsigned long long)p);
            return 1;
        }
        if (!mine && hlo == (uint32_t)p) {
            kprintf("usb: ARM-ALIAS hit: qh %016llx == ring qh %016llx\n",
                    (unsigned long long)d->cqh_pa,
                    (unsigned long long)p);
            return 1;
        }
        if (hlo == (uint32_t)cur) {
            kprintf("usb: ARM-ALIAS hit: qh %016llx == ring cur %016llx\n",
                    (unsigned long long)d->cqh_pa,
                    (unsigned long long)cur);
            return 1;
        }
        if (!mine && cur && tlo == (uint32_t)cur) {
            kprintf("usb: ARM-ALIAS hit: qtd %016llx == ring cur %016llx\n",
                    (unsigned long long)d->cqtd_pa,
                    (unsigned long long)cur);
            return 1;
        }
    }
    return 0;
}

/* The last control phase's final qTD token, as the controller left
 * it BEFORE the driver parked/overwrote it (ptest t captures it per
 * request: on a len=0 request the last phase is the status IN, so
 * this is the status writeback the 0x42 werr question is about). */
static uint32_t g_last_ctok;

/* One control phase: arm the single qTD (pid/len/toggle/buffer),
 * point the qH overlay at it, ring the doorbell, wait for completion.
 * buf == 0 means a zero-length phase. */
static int ke_ctrl_phase(kusb_dev_t *d, uint32_t pid, uint32_t toggle,
                         uint32_t len, uint8_t *buf, uint32_t timeout_us)
{
    kehci_qh_t *qh = (kehci_qh_t *)(uintptr_t)d->cqh_pa;
    kehci_qtd_t *qtd = (kehci_qtd_t *)(uintptr_t)d->cqtd_pa;
    uint64_t bp = buf ? (uint64_t)(uintptr_t)buf : 0;

    if (ke_ring_alias(d)) {
        kprintf("usb: ARM-ALIAS dev qh %016llx qtd %016llx hits a live "
                "structure - refusing arm\n",
                (unsigned long long)d->cqh_pa,
                (unsigned long long)d->cqtd_pa);
        return -1;
    }

    qtd->next     = LIST_END;
    qtd->altnext  = LIST_END;
    qtd->token    = TOK_ACTIVE | pid | toggle | TOK_TBYTES(len);
    qtd->bufptr[0] = (uint32_t)bp;
    for (int i = 1; i < 5; i++)
        qtd->bufptr[i] = 0;
    /* commit the arm through the overlay: "next qTD" (qH+0x10) is
     * what the controller executes; cur_qtd (qH+0x0C) stays HC-owned
     * from here on (qh_init seeded control qHs with the parked qTD,
     * never 0 - see qh_init). Both overlay pointers name the real
     * qTD - never LIST_END: the real ICH DMA-fetches a LIST_END (0x1)
     * pointer as a physical address and HSE's (run 12). */
    qh->next_qtd = d->cqtd_pa;
    qh->alt_qtd  = d->cqtd_pa;
    /* The controller mirrors a qTD's final token into the qH overlay
     * (qH+0x18); after a STALL/wire error that mirror says HALT, and
     * the schedule walker SKIPS a qH whose overlay says HALT - the
     * re-armed qTD would never execute again (proven on both the real
     * ICH and QEMU: one STALLed string request wedged every later
     * control transfer of that device - qTD frozen ACTIVE, no writeback,
     * no error). A successful transfer leaves the mirror HALT-free,
     * which is why the enumeration chain never noticed; re-arming must
     * present the same clean overlay a fresh qH has. */
    qh->token = 0;
    /* arm + buffer must be visible to the controller */
    ke_dma_flush(qh, sizeof(*qh));
    ke_dma_flush(qtd, sizeof(*qtd));
    if (buf)
        ke_dma_flush(buf, len);
    /* Arm-before-add: the qH joins the async schedule only here, with
     * its qTD already armed. The old order (link in idle at enumeration,
     * arm at the first transfer) let the add's doorbell walk fetch the
     * qH while its qTD was still parked - and this ICH's queue-head
     * cache, keyed by qH PA, then skips every later arm on that PA
     * unexecuted (the retry path's fresh pages were the workaround for
     * exactly this poisoning; "a same-address re-init never clears it").
     * Root-direct devices escaped only by race timing: their qH joined
     * through the ASE 0->1 halt/restart, which delayed the walk past
     * the arm. */
    if (!d->in_async) {
        d->in_async = 1;
        ke_async_add(&g_c[d->ctrl], qh);
    }
    ke_doorbell(&g_c[d->ctrl]);

    int rc = ke_qtd_wait(qtd, timeout_us);
    g_last_ctok = qtd->token;      /* before park/overwrite (ptest t) */

    if (rc == -2) {
        /* the token as the controller left it, before we park: ACTIVE
         * still set + no error bits = the qTD never ran (the walker
         * did not pick it up); error bits = it ran and failed on the
         * wire */
        kprintf("usb: ctrl-timeout qtd tok %08x active %d\n",
                qtd->token, (qtd->token & TOK_ACTIVE) ? 1 : 0);
        ke_qtd_park(qtd);
    } else if (rc == -1) {
        /* ran and failed on the wire: token as the controller left it
         * (error bits + HALT). pid in bits 8-9 says which phase: 0x200
         * setup, 0x100 in, 0x000 out. errbits: 0x08 dberr, 0x10
         * babble, 0x20 xacterr. */
        kprintf("usb: ctrl-werr tok %08x (dberr %d babble %d xerr %d)\n",
                qtd->token, !!(qtd->token & 0x08), !!(qtd->token & 0x10),
                !!(qtd->token & 0x20));
    } else if (rc == 0) {
        /* park the finished qTD so the next schedule pass skips it -
         * an ACTIVE-clear, HALT-clear qTD the overlay still points at
         * is ambiguous territory (the controller may re-execute it) */
        qtd->token = TOK_HALT;
    }
    return rc;
}

/* Point the device's control qH at FRESH slots and re-init it for the
 * given speed. A wire-error walk (STALL/xacterr) poisons the
 * controller's PA-keyed queue-head cache - only HCRESET or a
 * never-walked physical address is a guaranteed clean fetch (the
 * probe-retry path's rule) - so a failed transfer retires its slots
 * (quarantined: the warm cache is released by the next controller
 * reset, see ke_pool_free) and the next transfer starts on a fresh
 * pair. 1 on swap; 0 on pool exhaustion (the old pair is kept -
 * better than none). */
static int ke_ctrl_pages_fresh(kusb_dev_t *d, int speed)
{
    uint64_t nqh  = ke_pool_alloc();
    uint64_t nqtd = ke_pool_alloc();

    if (!nqh || !nqtd) {
        if (nqh)
            ke_pool_free(nqh);
        return 0;
    }
    /* retire the old pair: quarantined (the ICH's PA-keyed cache for
     * the just-failed walk is still warm), thawed at the next reset */
    ke_pool_free(d->cqh_pa);
    ke_pool_free(d->cqtd_pa);
    d->cqh_pa  = nqh;
    d->cqtd_pa = nqtd;
    d->cqh     = (uint8_t *)(uintptr_t)nqh;
    d->cqtd    = (uint8_t *)(uintptr_t)nqtd;
    qh_init((kehci_qh_t *)(uintptr_t)nqh, d->addr, 0, d->port,
            d->hubaddr, speed,
            speed == 1 ? 8 : (d->ep0_maxp ? d->ep0_maxp : 64),
            1, nqtd);
    return 1;
}

/* One full setup[/data]/status sequence, no retry. kusb_ctrl() wraps
 * this with a TT heal for behind-hub devices.
 *
 * An IDLE SPLIT (LS/FS, C-bit) control queue head must never sit parked
 * in the async ring: the i5-2400 ICH raises HSE when its walk visits
 * such a qH and then reaches an armed qH behind it (PA-keyed qHD cache,
 * the periodic-side rule proven by ltest P0/P1) - the G403 mouse's
 * parked FS control qH left the ADATA flash's armed SETUP unexecuted
 * (cur_qtd 0) with HSE latched in USBSTS (0x800f) before the controller
 * dropped RUN and stopped acknowledging doorbells (2026-12-16, every
 * failing boot vs the clean mouse-off boot, same kernel; the post-HSE
 * rescan lost the mouse the same way with only a parked LS qH ahead of
 * the armed FS one). A parked LS head alone let a NEW HS fetch through,
 * but the safe rule is uniform: only HS (non-split) heads stay resident
 * (the RMH's qH has sat parked across every enumeration, harmless) -
 * split heads unlink at EVERY transfer end, success AND failure (a
 * failed walk also poisons the PA and HALT-mirrors the overlay, and
 * the heal/retry paths retire the pages anyway), and re-arm at the
 * next transfer. The walker is event-driven (walks on doorbells only),
 * so the unlink lands before any walk can see the qH parked. QEMU's
 * walker has none of this cache, so the gate cannot see it. */
static int kusb_ctrl_once(kusb_dev_t *d, uint8_t rt, uint8_t req,
                          uint16_t value, uint16_t index, uint16_t len,
                          uint8_t *buf, uint32_t timeout_us)
{
    uint8_t *s = g_setup;
    int dir = (rt & 0x80) != 0;
    int rc;

    /* NB: no in_use check - enumeration drives transfers before the
     * slot is live; the qH pointer alone gates us */
    if (!d->cqh_pa)
        return -1;
    if (len > 4096)
        return -1;

    /* setup packet (USB 2.0 9.3): always DATA0, always 8 bytes */
    s[0] = rt;
    s[1] = req;
    s[2] = (uint8_t)value;
    s[3] = (uint8_t)(value >> 8);
    s[4] = (uint8_t)index;
    s[5] = (uint8_t)(index >> 8);
    s[6] = (uint8_t)len;
    s[7] = (uint8_t)(len >> 8);

    rc = ke_ctrl_phase(d, TOK_PID_SETUP, 0, 8, s, timeout_us);
    if (rc == 0 && len) {
        /* data stage: first packet DATA1; one qTD covers up to a page,
         * the controller splits it into maxpacket transactions */
        uint32_t pid = dir ? TOK_PID_IN : TOK_PID_OUT;

        rc = ke_ctrl_phase(d, pid, TOK_TOGGLE, len, buf, timeout_us);
        if (rc == 0)
            /* status: zero length, DATA1, PID inverted (Linux's recipe) */
            rc = ke_ctrl_phase(d, pid ^ (TOK_PID_IN | TOK_PID_OUT),
                               TOK_TOGGLE, 0, 0, timeout_us);
    } else if (rc == 0) {
        /* no data stage: status is always IN, DATA1 */
        rc = ke_ctrl_phase(d, TOK_PID_IN, TOK_TOGGLE, 0, 0, timeout_us);
    }
    /* SINGLE EXIT, success AND failure: the transfer is done and its
     * qTD is parked - pull a split control qH out of the ring before
     * the walker can walk it parked (the rule at the top of this
     * function). The failure case matters just as much: a qH parked
     * behind a failed walk is dead weight in the ring (PA poisoned,
     * overlay HALT-mirrored) and the next transfer gets fresh pages
     * anyway (heal/retry retire them). HS qHs stay resident. */
    if (d->speed != 2 && d->in_async) {
        ke_async_remove(&g_c[d->ctrl],
                        (kehci_qh_t *)(uintptr_t)d->cqh_pa);
        d->in_async = 0;
    }
    return rc;
}

int kusb_ctrl(kusb_dev_t *d, uint8_t rt, uint8_t req, uint16_t value,
              uint16_t index, uint16_t len, uint8_t *buf,
              uint32_t timeout_us)
{
    int rc = kusb_ctrl_once(d, rt, req, value, index, len, buf, timeout_us);

    if (rc == 0) {
        if (d->tt_suspect && d->speed != 2 && d->parent >= 0) {
            /* the split transfer completed THROUGH the TT: it posts
             * complete-splits again, the flag's premise is gone. This
             * is also the starve-and-probe recovery: after a failed
             * heal the caller's next request is the probe, and the
             * TT self-recovers in milliseconds (deploy-fix4: the
             * iProduct@LANGID read succeeded a few transfers after
             * the storm, every boot). */
            d->tt_suspect = 0;
        }
        return rc;
    }
    if (d->speed == 2 || d->parent < 0 || d->addr == 0)
        return rc;

    /* A wedged hub TT is the known cause of clean control werrs for
     * behind-hub LS/FS devices (the kb216 iProduct STALL leaves the
     * single-TT root hub's TT in that state on this machine).
     *
     * The heal is TRANSFER-FRUGAL by design (2026-12-16 fix5, from
     * the deploy-fix4 boots): it retires the poisoned pages, asks
     * the hub to ClearTTBuffer, and returns the error. The CALLER'S
     * NEXT request is the probe - on fresh pages, no re-heal while
     * suspect, and (crucially) no extra split transfer from the heal
     * itself. What fix4 proved with the old heal (ClearTTBuffer, EP1
     * halt clear, retry):
     *   - the EP1 halt clear failed 4/4 (3 status-IN werrs, 1 SETUP
     *     hang) - always right after SUCCESSFUL string reads, i.e.
     *     it fed the TT a transfer the TT was not ready for, and it
     *     is unrelated to the failing EP0 request anyway;
     *   - the retry had 0 successes and 1 HSE: its SETUP start-split
     *     was posted to the still-failing TT, the complete-split
     *     never arrived, the qTD sat ACTIVE in the ring across the
     *     frame boundary, and the ICH latched HSE and halting the
     *     whole controller;
     *   - meanwhile the TT SELF-RECOVERED in milliseconds every time
     *     it was starved: the iProduct@LANGID read a few transfers
     *     after the storm succeeded on every boot, heal or no heal.
     * So a heal that feeds the TT extra transfers converts a
     * recoverable werr storm into an HSE. A werr (0x42, complete-
     * split posted with error) is the survivable form; the fatal
     * form is the hang (complete-split never posted), and the only
     * mitigation is to stop feeding.
     *
     * The SUSPECT gate: set when the hub does not even process the
     * ClearTTBuffer (its ep0 control pipe is broken - a rarer tier
     * than the TT itself). While set: no heal, and kusb_intr_poll
     * refuses to arm the split IN. Cleared by a successful split
     * control transfer (the TT posted a complete-split: healthy
     * again - checked at the top of this function) or by a
     * successful ClearTTBuffer in enumerate_dev's finalize; a fresh
     * enumeration resets it. */
    if (d->tt_suspect) {
        kprintf("usb: ctrl fail rc=%d devaddr=%d - TT suspect, not "
                "healing (incomplete-split HSE avoidance)\n", rc, d->addr);
        return rc;
    }
    kprintf("usb: ctrl fail rc=%d devaddr=%d - healing hub TT\n",
            rc, d->addr);
    /* The failed walk poisoned the qH's PA (wire error): the NEXT
     * transfer (a later kusb_ctrl call - the string path's LANGID
     * retry, the finalize, a probe) runs on FRESH pages - a same-PA
     * re-arm only works while the qH never left the walk. The failed
     * once() already unlinked the split qH. */
    ke_ctrl_pages_fresh(d, d->speed);
    /* ClearTTBuffer is routed direct to the hub's ep0 (never through
     * the TT) and resets the hub's TT state machine. A protocol
     * failure here means the hub's own control pipe is broken. */
    if (ke_clear_tt_buffer(&g_devs[d->parent], d->addr) != 0)
        d->tt_suspect = 1;    /* the hub did not process the clear */
    return rc;
}

/* ---- interrupt endpoint ---- */

/* Arm the device's interrupt qTD for one report (IN, one maxpacket,
 * into the report buffer) and point the qH overlay at it (DTC=0: the
 * controller maintains the data toggle in the overlay - keep that
 * bit; the qTD's own toggle bit is ignored).
 *
 * THE ORDERING MATTERS on this ICH: a split (LS/FS) queue head that
 * is FIRST walked while its qTD is parked gets its idle state cached
 * by the periodic walker (the qHD cache is keyed by qH PA) and never
 * re-reads a later in-place arm on that PA - the queue is then
 * frozen with a cleanly armed qTD in RAM (the boot schedule sat like
 * that through 60 s of `usb poll`: tok/cur untouched, FRINDEX
 * running, controller healthy; a fresh PA with the same contents
 * delivered reports immediately). A full PSE stop/start does not
 * clear the cache; only a never-walked PA does. So a queue head
 * enters the schedule already armed (Linux's periodic scheduler
 * links interrupt qHs only with a queued URB and unlinks them when
 * the endpoint goes idle - it never links one parked), and a page
 * that has been walked is never re-added. HS (non-split) queue heads
 * are not affected (the `usb htest` hub qH was parked at first walk
 * and its in-place arm still delivered), but arming first is free.
 * QEMU emulates none of this (no split pipeline at all). */
static void ke_intr_arm(kusb_dev_t *d)
{
    kehci_qtd_t *qtd = (kehci_qtd_t *)(uintptr_t)d->iqtd_pa;
    kehci_qh_t *qh = (kehci_qh_t *)(uintptr_t)d->iqh_pa;

    qtd->next      = LIST_END;
    qtd->altnext   = LIST_END;
    qtd->token     = TOK_ACTIVE | TOK_PID_IN | TOK_TBYTES(d->intr_maxp);
    qtd->bufptr[0] = (uint32_t)d->rpt_pa;
    for (int i = 1; i < 5; i++)
        qtd->bufptr[i] = 0;
    qh->next_qtd   = (uint32_t)d->iqtd_pa;
    qh->alt_qtd    = (uint32_t)d->iqtd_pa;
    /* wedge guard (as ke_ctrl_phase): a HALTed qH overlay makes the
     * walker skip the qH, so clear the error state on re-arm - but
     * keep the DTOGGLE bit: the controller carries the interrupt
     * endpoint's data toggle in the overlay, and zeroing it would
     * restart every report at DATA0. */
    qh->token &= ~(TOK_HALT | TOK_ACTIVE | TOK_ERRBITS);
    /* arm + report buffer must be visible to the controller */
    ke_dma_flush((void *)(uintptr_t)d->iqh_pa, sizeof(kehci_qh_t));
    ke_dma_flush(qtd, sizeof(*qtd));
    ke_dma_flush(d->rpt, d->intr_maxp);
}

/* Join the armed qH into the periodic schedule and verify the walker
 * actually VISITS it. This ICH seeds its periodic queue-head cache at
 * the FIRST PSE start after a controller reset (boot bring-up or HSE
 * recovery); on that first start the seed comes out DEAD - the qH is
 * never visited again (no overlay write, ever), no matter how many
 * later starts or in-place re-arms, while a FRESH PA on a later start
 * is always live (ltest's P2/P3 contrast, both boots). A dead seed is
 * invisible to the qTD wait (the transfer simply never executes), so
 * detect it by the absence of ANY overlay write: a live armed qH
 * shows its state (Status mirror, cur_qtd) within a frame of the
 * first visit; a dead one stays exactly as we left it (the P1
 * "frozen" lines). On a dead seed: retire the PA (leaked - the ICH
 * may hold a cached queue keyed by it) and re-join on a fresh page,
 * bounded to 3 starts. Returns 1 when a live qH is in the schedule. */
static int ke_intr_live_join(kusb_dev_t *d)
{
    kehci_ctrl_t *c = &g_c[d->ctrl];

    for (int tries = 0; tries < 3; tries++) {
        kehci_qh_t *qh = (kehci_qh_t *)(uintptr_t)d->iqh_pa;
        int i;

        for (i = 0; i < c->plen; i++)
            if (c->plist[i] == qh)
                break;
        if (i == c->plen) {
            if (c->plen >= (int)(sizeof(c->plist) / sizeof(c->plist[0])))
                return 0;
            c->plist[c->plen++] = qh;
        }
        ke_periodic_rebuild(c, 1);

        /* a settled split qHD is visited within a frame (1 ms) -
         * ltest's P1 (a later start) moves in its first sample - but
         * the first starts right after a controller reset come up
         * SLOW: on the i5-2400 the first overlay write of a post-boot
         * join landed 300-500 ms after the PSE start (a 300 ms window
         * then retired live qHs and burned all its starts; the qH
         * delivered reports in the polls that followed the false
         * "dead" verdict). Give a slow start 1.5 s; a genuinely dead
         * seed costs 1.5 s x 3 starts. */
        for (i = 0; i < 1500; i++) {
            if (qh->token != 0 || qh->cur_qtd != 0) {
                kprintf("usb: intr: join start %d live (qh.tok %08x "
                        "cur %08x)\n", tries + 1, qh->token,
                        qh->cur_qtd);
                return 1;
            }
            ktime_mdelay(1);
        }

        kprintf("usb: intr: join start %d dead (retiring page)\n",
                tries + 1);

        /* dead seed: pull the qH out of the chain (a dead qH in the
         * walk stops it - the P0 hub-report contrast) and retire the
         * PA. A wedged hub TT is the other known cause of a never
         * completing split (observed: the post-HSE boot's join ran
         * dead while usb led's control INs were failing, and the
         * ltest hygiene sequence revived the pipeline), so heal it
         * before the next start: the ClearTTBuffer FIRST - it resets
         * the hub's TT state machine for the device, and on a wedged
         * TT the following halt clear's status IN could not get
         * through - then the endpoint halt clear, which on the
         * now-clean TT reaches the device and clears a stale EP STALL
         * (the one the iProduct string read leaves behind). */
        for (i = 0; i < c->plen; i++)
            if (c->plist[i] == qh) {
                c->plist[i] = c->plist[c->plen - 1];
                c->plen--;
                break;
            }
        if (tries == 2)
            return 0;
        if (d->speed != 2 && d->parent >= 0) {
            ke_clear_tt_buffer(&g_devs[d->parent], d->addr);
            kusb_ctrl_once(d, 0x02, 0x01, d->intr_ep, 0, 0, 0, 200000);
        }
        {
            uint64_t nqh = ke_pool_alloc(), nqt = ke_pool_alloc();

            if (!nqh || !nqt) {
                if (nqh)
                    ke_pool_free(nqh);
                return 0;
            }
            ke_pool_free(d->iqh_pa);    /* quarantined (warm cache) */
            ke_pool_free(d->iqtd_pa);
            d->iqh_pa  = nqh;
            d->iqtd_pa = nqt;
            d->iqh  = (uint8_t *)(uintptr_t)nqh;
            d->iqtd = (uint8_t *)(uintptr_t)nqt;
            /* init the NEW page: a fresh qH is all zero until
             * qh_init writes its epchar/epcap/masks - a zero-mask
             * qH is never scheduled and reads dead (the first
             * retry version init'd the retired page and burned all
             * its starts on zero-mask qHs) */
            qh_init((kehci_qh_t *)(uintptr_t)nqh, d->addr,
                    d->intr_ep & 0x7f, d->port, d->hubaddr,
                    d->speed, d->intr_maxp, 0, d->iqtd_pa);
            ke_intr_arm(d);
        }
    }
    return 0;
}

/* GET_STATUS(endpoint) on d->intr_ep: a 2-byte IN data request - the
 * one behind-hub IN that reliably completes on this ICH (GET_DESC and
 * GET_STAT work; the zero-length status IN of a behind-hub CLEAR/SET-
 * FEATURE 0x42s, its status ZLP lost in the TT). Bit 0 of the word is
 * the endpoint-halt state, so the halt must be READ, not inferred from
 * the clear's rc. 0 on a read, the status word in *st. */
static int ke_ep_halted(kusb_dev_t *d, uint8_t *st)
{
    if (!ke_ctrl_pages_fresh(d, d->speed))
        return -1;
    return kusb_ctrl_once(d, 0x82, 0x00, 0, d->intr_ep, 2, st, 200000);
}

int kusb_intr_poll(kusb_dev_t *d, uint32_t timeout_us)
{
    kehci_qtd_t *qtd;

    if (!d->in_use || !d->has_intr || !d->iqtd_pa)
        return -1;
    if (d->tt_suspect)
        /* the TT is suspected wedged: arming the split IN into the
         * periodic schedule would run the same incomplete-split
         * lottery on the frame side (the async HSE's periodic twin).
         * No arm, no print - the flag clears on a successful
         * ClearTTBuffer (enumerate_dev's finalize) and the next poll
         * resumes. Silent: this runs in the input-poll hot path. */
        return -1;
    qtd = (kehci_qtd_t *)(uintptr_t)d->iqtd_pa;

    if (d->intr_live) {
        /* first, a completion that landed while ANOTHER device was
         * the one being waited on: its qTD was still armed from the
         * previous round's NAK retry, the controller wrote the
         * report back (inactive, non-zero token, data in the buffer),
         * and this device's round has not come around yet. Consume
         * it BEFORE the re-arm below overwrites the token and loses
         * the report (the QEMU gate lost the mouse motion this way).
         * A consumed completion is marked by a zeroed token (the
         * idle state), so a pending one is any non-zero inactive
         * error-free token. */
        uint32_t tok = qtd->token;

        if ((tok & TOK_ACTIVE) == 0 && (tok & TOK_HALT) == 0 &&
            (tok & TOK_ERRBITS) == 0 && tok != 0) {
            qtd->token = 0;
            d->intr_halt_done = 0;    /* a clean report ends the episode */
            d->intr_warm = 0;
            ke_dma_flush(qtd, sizeof(*qtd));
            kprintf("usb: intr rpt addr=%d: %02x%02x%02x%02x%02x%02x%02x%02x\n",
                    d->addr,
                    d->rpt[0], d->rpt[1], d->rpt[2], d->rpt[3],
                    d->rpt[4], d->rpt[5], d->rpt[6], d->rpt[7]);
            return d->intr_maxp;       /* HID boot reports are never short */
        }
        /* in the schedule and already executed (or NAK-retrying):
         * the controller's own completion/re-arm cycle is live, and
         * the in-place re-arm is visible (proven: the report burst
         * on a fresh page - ten completions with in-place re-arms
         * between them). An in-flight overlay is safe to rewrite:
         * the controller works from its overlay copy until the qTD
         * retires, then writes back to this page. */
        ke_intr_arm(d);
    } else {
        /* join the schedule ARMED (see ke_intr_arm): a page that has
         * ever been walked is re-added only on a fresh one. The old
         * page is retired (leaked - the controller may hold a
         * cached queue keyed by its PA, same as the async side). */
        if (d->intr_walked) {
            uint64_t nqh = ke_pool_alloc(), nqt = ke_pool_alloc();

            if (!nqh || !nqt) {
                if (nqh)
                    ke_pool_free(nqh);
                return -1;
            }
            ke_pool_free(d->iqh_pa);    /* quarantined (warm cache) */
            ke_pool_free(d->iqtd_pa);
            d->iqh_pa = nqh;
            d->iqtd_pa = nqt;
            d->iqh  = (uint8_t *)(uintptr_t)nqh;
            d->iqtd = (uint8_t *)(uintptr_t)nqt;
            qtd = (kehci_qtd_t *)(uintptr_t)nqt;
        }
        qh_init((kehci_qh_t *)(uintptr_t)d->iqh_pa, d->addr,
                d->intr_ep & 0x7f, d->port, d->hubaddr, d->speed,
                d->intr_maxp, 0, d->iqtd_pa);
        ke_intr_arm(d);
        if (!ke_intr_live_join(d))
            kcon_write("usb: WARN: interrupt qH dead on 3 seeded starts; "
                       "waiting anyway (events may not arrive)\n");
        qtd = (kehci_qtd_t *)(uintptr_t)d->iqtd_pa;  /* join may have
                                                      * swapped the PA */
        d->intr_live   = 1;
        d->intr_walked = 1;
    }
    ke_doorbell(&g_c[d->ctrl]);

    int rc = ke_qtd_wait(qtd, timeout_us);

    if (rc == -2) {
        /* a report can land between the wait expiring and here:
         * re-check the token, or the event is lost (the QEMU gate's
         * press report arrived exactly this way). If the controller
         * still holds the qTD (ACTIVE), leave it armed: the NAK
         * retry keeps the queue head hot and the next call re-arms
         * in place. (The old code HALT-parked here - that is the
         * parked-first-walk state this ICH's split walker freezes
         * on, so parking a live schedule qTD is no longer safe.) */
        if (qtd->token & TOK_ACTIVE) {
            /* A NAK-retrying idle device (a mouse with no idle
             * reports) parks here every round - normal, leave it hot.
             * NOTE (2026-12-17): the qH overlay mirror may show a
             * one-shot dberr from the FIRST post-PSE-start walk (the
             * mouse's first FS split IN dberr'd on every boot - the
             * first-frame misfire's third variant); the re-armed qTD
             * is walked normally after that (the chain is provably
             * alive: the kbd delivers in the same schedule) and the
             * mirror stays stale. Retiring the page on that stale
             * mirror was tried and is WRONG: every fresh re-join is a
             * full PSE restart, so the first-frame misfire re-fires on
             * the new page forever - a retire/re-join loop that burns
             * a quarantined pool pair per round. */
            return -2;
        }
        rc = (qtd->token & (TOK_HALT | TOK_ERRBITS)) ? -1 : 0;
    }
    if (rc == -1) {
        d->intr_warm++;
        /* The FIRST periodic split IN after every PSE start misfires
         * on this ICH (xacterr / 0x42-halt / dberr variants, fresh
         * boots 2026-12-17) and every later IN delivers - so failures
         * inside the warmup window are plain re-arms: the next round
         * re-arms in place, no control traffic into the TT. The old
         * code escalated on the FIRST failure: the EP1 halt clear's
         * own status IN 0x42s on this ICH (the TT drops the behind-
         * hub status ZLP), the failed clear set tt_suspect, and the
         * device starved forever - with its EP1 provably NOT halted
         * (GET_STATUS says 0 on a fresh boot, and SET_FEATURE cannot
         * even halt it: the kb216 PS/2 bridge ignores endpoint-
         * recipient feature requests). Past the window the failure is
         * persistent and the endpoint may genuinely be halted (a
         * device that arrived halted): one targeted halt clear per
         * episode, through kusb_ctrl's transfer-frugal heal - and the
         * clear's OUTCOME is verified by GET_STATUS (the one behind-
         * hub IN that completes) instead of trusting the clear's rc:
         * not halted -> the clear reached a device that is fine, no
         * suspect (keep polling); still halted -> the clear did not
         * take -> suspect: the poll gate at the top then starves the
         * TT (no arm, no feed) until a successful control transfer or
         * a re-enumeration proves it healthy - the device loses input
         * rather than the controller raising HSE. */
        if (d->speed != 2 && d->parent >= 0 && !d->intr_halt_done &&
            d->intr_warm > KUSB_INTR_WARMUP) {
            kprintf("usb: devaddr=%d intr IN err x%d - clearing EP%d "
                    "halt (one per episode)\n", d->addr, d->intr_warm,
                    d->intr_ep & 0x7f);
            int hrc = kusb_ctrl(d, 0x02, 0x01, d->intr_ep, 0, 0, 0,
                                200000);
            d->intr_halt_done = 1;
            uint8_t st[2] = { 0xff, 0xff };

            if (hrc == 0 || ke_ep_halted(d, st) == 0) {
                if (!(st[0] & 1)) {
                    kprintf("usb: devaddr=%d EP%d verified NOT halted "
                            "(clear rc=%d) - no suspect\n", d->addr,
                            d->intr_ep & 0x7f, hrc);
                    return rc;
                }
            }
            d->tt_suspect = 1;
        }
        return rc;
    }
    if (rc)
        return rc;
    /* mark the completion consumed: the controller leaves its
     * writeback (inactive, non-zero) in the token, and the pending
     * check at the top of the next round would re-deliver the same
     * report; zero it back to the idle state. */
    qtd->token = 0;
    d->intr_halt_done = 0;    /* a clean report ends the error episode */
    d->intr_warm = 0;
    ke_dma_flush(qtd, sizeof(*qtd));
    kprintf("usb: intr rpt addr=%d: %02x%02x%02x%02x%02x%02x%02x%02x\n",
            d->addr,
            d->rpt[0], d->rpt[1], d->rpt[2], d->rpt[3],
            d->rpt[4], d->rpt[5], d->rpt[6], d->rpt[7]);
    return d->intr_maxp;       /* HID boot reports are never short */
}

/* ---- ptest: PSE / split bisection (2026-12-17) ----
 * The fresh-boot input regression: the FIRST periodic split IN to the
 * kb216 xacterrs (its EP1 STALLs after the enumeration's port reset),
 * and the on-demand EP1 halt clear that kusb_intr_poll's error path
 * then issues times out against the still-running periodic feed - the
 * device is left behind a wedged TT (a STARVED failing TT self-
 * recovers in milliseconds, deploy-fix4; a FED one stays wedged).
 * This bisection separates the three surfaces:
 *   a  a split CONTROL with PSE off (TT starved) - the healthy
 *      baseline the enumeration itself runs in
 *   b  the spec EP1 halt clear, PSE off + starved
 *   c  the periodic split IN itself, after the starved-TT clear
 * Steps (all against the first behind-hub keyboard):
 *   pre   dump USBCMD/USBSTS/PSS + the kbd's IN qH/qTD overlay +
 *         the hub's GetPortStatus rc (hub liveness, non-split)
 *   poff  spec 4.6 PSE stop (empty the walk, drain the in-flight
 *         split, PSE 0, wait PSS) + 300 ms starve
 *   a     fresh control pages + kbd GET_DESCRIPTOR -> rc
 *   b     fresh pages + spec EP1 clear (rt 0x01, value 0, index ep)
 *   b2    fresh pages + legacy-encoding EP1 clear (rt 0x02, value ep,
 *         index 0 - what kusb_intr_poll's error path issues today)
 *   pjoin join the kbd IN qH (PSE on) - kusb_intr_poll's first-use
 *         path, fresh page per the dead-seed rule, episode state
 *         reset (a fresh experimental context)
 *   c     5 x kusb_intr_poll(kbd, 200 ms) -> rc per round
 * a/b/b2 force PSE off first: they measure the starved surface, and
 * feeding a wedged TT a clear with the periodic split IN still
 * NAK-storming is exactly what reproduces the bad state. */
static int ptest_eq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static kusb_dev_t *ptest_find_kbd(void)
{
    for (int i = 0; ; i++) {
        kusb_dev_t *d = kusb_dev_at(i);

        if (!d)
            return 0;
        if (d->is_keyboard && d->has_intr && d->parent >= 0)
            return d;
    }
}

static void ptest_poff(kusb_dev_t *d)
{
    kehci_ctrl_t *c = &g_c[d->ctrl];
    volatile uint8_t *r = c->opreg;
    uint32_t *fl = (uint32_t *)(uintptr_t)c->flist;

    if ((ke_rd(r + O_USBCMD) & USBCMD_PSE) ||
        (ke_rd(r + O_USBSTS) & USBSTS_PSS)) {
        /* spec 4.6: an in-flight split must not straddle uframe 000b
         * when PSE goes 1->0 - empty the walk, give the split a few
         * frames to finish, then drop PSE and wait for PSS (the
         * schedule's real state) to fall. RUN/ASE are preserved. */
        for (int s = 0; s < KE_FLIST_ENTRIES; s++)
            fl[s] = LIST_END;
        ke_dma_flush(c->flist, KE_FLIST_ENTRIES * 4);
        ktime_mdelay(4000);
        ke_wr(r + O_USBCMD, ke_rd(r + O_USBCMD) & ~USBCMD_PSE);
        for (int i = 0; i < 200; i++) {
            if (!(ke_rd(r + O_USBSTS) & USBSTS_PSS))
                break;
            ktime_mdelay(1000);
        }
        kprintf("usb ptest: PSE dropped (pss %d cmd %08x)\n",
                !!(ke_rd(r + O_USBSTS) & USBSTS_PSS),
                ke_rd(r + O_USBCMD));
    } else {
        kprintf("usb ptest: PSE already off (cmd %08x)\n",
                ke_rd(r + O_USBCMD));
    }
    c->plen = 0;
    for (int i = 0; i < kusb_dev_count(); i++) {
        kusb_dev_t *e = kusb_dev_at(i);

        if (e && e->ctrl == d->ctrl && e->intr_live)
            e->intr_live = 0;
    }
    c->pse_on = 0;
    ktime_mdelay(300000);     /* starve: a failing TT self-recovers in ms */
}

static void ptest_pjoin(kusb_dev_t *d)
{
    kehci_qh_t *qh;
    uint64_t nqh, nqt;

    /* a fresh experimental context: the starved-TT clear (b) has done
     * its probing; drop the episode gates so c runs the real path */
    d->tt_suspect    = 0;
    d->intr_halt_done = 0;

    if (d->intr_walked) {
        /* the walked page may carry a poisoned cache: retire it and
         * re-join on fresh ones (kusb_intr_poll's own rule) */
        nqh = ke_pool_alloc();
        nqt = ke_pool_alloc();
        if (!nqh || !nqt) {
            if (nqh)
                ke_pool_free(nqh);
            kcon_write("usb ptest: no pool page for the join\n");
            return;
        }
        ke_pool_free(d->iqh_pa);
        ke_pool_free(d->iqtd_pa);
        d->iqh_pa = nqh;
        d->iqtd_pa = nqt;
        d->iqh  = (uint8_t *)(uintptr_t)nqh;
        d->iqtd = (uint8_t *)(uintptr_t)nqt;
    }
    qh_init((kehci_qh_t *)(uintptr_t)d->iqh_pa, d->addr,
            d->intr_ep & 0x7f, d->port, d->hubaddr, d->speed,
            d->intr_maxp, 0, d->iqtd_pa);
    ke_intr_arm(d);
    if (!ke_intr_live_join(d))
        kcon_write("usb ptest: WARN interrupt qH dead on 3 seeded starts\n");
    d->intr_live   = 1;
    d->intr_walked = 1;
    ke_doorbell(&g_c[d->ctrl]);
    qh = (kehci_qh_t *)(uintptr_t)d->iqh_pa;
    kprintf("usb ptest: joined iqh %08x epchar %08x epcap %08x "
            "(pss %d cmd %08x)\n",
            (uint32_t)(uintptr_t)qh, qh->epchar, qh->epcap,
            !!(ke_rd(g_c[d->ctrl].opreg + O_USBSTS) & USBSTS_PSS),
            ke_rd(g_c[d->ctrl].opreg + O_USBCMD));
}

/* One t-tour leg: fresh control pages (the production rule) + one RAW
 * control - kusb_ctrl_once, no heal, no tt_suspect side effects: the
 * tour measures per-request behavior in isolation. Prints rc and the
 * controller's final token on the last phase. */
static void ptest_leg(const char *tag, kusb_dev_t *d, uint8_t rt,
                      uint8_t req, uint16_t value, uint16_t index,
                      uint16_t len, uint8_t *buf)
{
    int rc;

    if (!ke_ctrl_pages_fresh(d, d->speed)) {
        kcon_write("usb ptest t: no pool page\n");
        return;
    }
    rc = kusb_ctrl_once(d, rt, req, value, index, len, buf, 200000);
    kprintf("usb ptest t: %s rc=%d tok %08x\n", tag, rc, g_last_ctok);
}

void kusb_ptest(const char *step)
{
    kusb_dev_t *d;

    d = ptest_find_kbd();
    if (!d) {
        kcon_write("usb ptest: no behind-hub keyboard\n");
        return;
    }
    {
        kehci_ctrl_t *c = &g_c[d->ctrl];
        volatile uint8_t *r = c->opreg;
        kehci_qh_t *qh  = (kehci_qh_t *)(uintptr_t)d->iqh_pa;
        kehci_qtd_t *qtd = (kehci_qtd_t *)(uintptr_t)d->iqtd_pa;

        if (ptest_eq(step, "pre")) {
            kprintf("usb ptest: ehci%d cmd %08x sts %08x (pss %d "
                    "plen %d pse_on %d)\n",
                    d->ctrl, ke_rd(r + O_USBCMD),
                    ke_rd(r + O_USBSTS),
                    !!(ke_rd(r + O_USBSTS) & USBSTS_PSS),
                    c->plen, c->pse_on);
            kprintf("usb ptest: kbd iqh %08x epchar %08x epcap %08x "
                    "tok %08x cur %08x nxt %08x alt %08x\n",
                    (uint32_t)(uintptr_t)qh, qh->epchar, qh->epcap,
                    qh->token, qh->cur_qtd, qh->next_qtd, qh->alt_qtd);
            kprintf("usb ptest: kbd iqtd %08x tok %08x live %d "
                    "walked %d suspect %d halt_done %d\n",
                    (uint32_t)(uintptr_t)qtd, qtd->token, d->intr_live,
                    d->intr_walked, d->tt_suspect, d->intr_halt_done);
            if (d->parent >= 0 && d->parent < KUSB_MAX_DEVS) {
                kusb_dev_t *hub = &g_devs[d->parent];
                uint8_t ps4[4] = { 0 };
                int rc = kusb_ctrl(hub, 0xA3, 0x00, 0,
                                   (uint16_t)(d->port + 1), 4, ps4,
                                   200000);

                kprintf("usb ptest: hub port%d status rc=%d st=%04x\n",
                        d->port, rc,
                        (uint16_t)(ps4[0] | (ps4[1] << 8)));
            }
            return;
        }
        if (ptest_eq(step, "poff")) {
            ptest_poff(d);
            return;
        }
        if (ptest_eq(step, "a") || ptest_eq(step, "b") ||
            ptest_eq(step, "b2")) {
            ptest_poff(d);
            if (!ke_ctrl_pages_fresh(d, d->speed)) {
                kcon_write("usb ptest: no pool page for control\n");
                return;
            }
            uint8_t dd[8] = { 0 };
            int rc;

            if (ptest_eq(step, "a")) {
                rc = kusb_ctrl(d, 0x80, 0x06, 0x0100, 0, 8, dd, 200000);
                kprintf("usb ptest a: GET_DESCRIPTOR rc=%d bLength=%d\n",
                        rc, dd[0]);
            } else if (ptest_eq(step, "b")) {
                rc = kusb_ctrl(d, 0x01, 0x01, 0, d->intr_ep, 0, 0,
                               200000);
                kprintf("usb ptest b: spec EP1 clear rc=%d\n", rc);
            } else {
                rc = kusb_ctrl(d, 0x02, 0x01, d->intr_ep, 0, 0, 0,
                               200000);
                kprintf("usb ptest b2: legacy EP1 clear rc=%d\n", rc);
            }
            return;
        }
        if (ptest_eq(step, "t")) {
            /* token tour (2026-12-17): which request shape breaks the
             * starved-TT zero-length status IN, and does a failed clear
             * poison what follows. The 0x42 werr (complete-split posted,
             * HALT writeback, no error bits) hit the spec EP1 clear in
             * ptest b while GET_DESCRIPTOR - an IN data stage plus a
             * status OUT - succeeded seconds earlier on the same TT.
             * Legs (each on a fresh page pair):
             *   1-6  kbd: GET_DESC / SET_ADDR (zero-len status IN, a
             *        request the kb216 cannot STALL) / spec clear /
             *        GET_DESC / legacy clear / GET_DESC
             *   7-9  the mouse rides the SAME single-TT RMH and its EP1
             *        is not STALLed: a mouse-only failure says TT/hub
             *        state, a kbd-only failure says kb216 */
            kusb_dev_t *ms = 0;
            uint8_t dd[8] = { 0 };

            for (int i = 0; ; i++) {
                kusb_dev_t *e = kusb_dev_at(i);

                if (!e)
                    break;
                if (e->is_mouse && e->has_intr && e->parent >= 0 &&
                    e->ctrl == d->ctrl)
                    ms = e;
            }
            ptest_poff(d);
            kprintf("usb ptest t: tour (kbd addr=%d ep=%02x; mouse %s)\n",
                    d->addr, d->intr_ep, ms ? "present" : "ABSENT");
            ptest_leg("1 kbd GET_DESC ", d, 0x80, 0x06, 0x0100, 0, 8, dd);
            ptest_leg("2 kbd SET_ADDR ", d, 0x00, 0x05, d->addr, 0, 0, 0);
            ptest_leg("3 kbd spec clr ", d, 0x01, 0x01, 0, d->intr_ep,
                      0, 0);
            ptest_leg("4 kbd GET_DESC ", d, 0x80, 0x06, 0x0100, 0, 8, dd);
            ptest_leg("5 kbd leg clr  ", d, 0x02, 0x01, d->intr_ep, 0,
                      0, 0);
            ptest_leg("6 kbd GET_DESC ", d, 0x80, 0x06, 0x0100, 0, 8, dd);
            if (ms) {
                ptest_leg("7 mse SET_ADDR ", ms, 0x00, 0x05, ms->addr, 0,
                          0, 0);
                ptest_leg("8 mse spec clr ", ms, 0x01, 0x01, 0, ms->intr_ep,
                          0, 0);
                ptest_leg("9 mse GET_DESC ", ms, 0x80, 0x06, 0x0100, 0, 8,
                          dd);
            }
            return;
        }
        if (ptest_eq(step, "s") || ptest_eq(step, "g")) {
            /* GET_STATUS probes (2026-12-17). The t tour showed EVERY
             * non-GET_DESC control ending on a zero-length status IN
             * (CLEAR_FEATURE spec/legacy, even a malformed request)
             * fails with the 0x42 status writeback on kbd AND mouse,
             * while GET_DESC (IN data + status OUT) works - and the
             * enumeration's SET_ADDRESS (rt 0x00, also a zero-length
             * status IN) works. Two questions this answers:
             *   s  fresh-boot: is the kb216's EP1 actually in the
             *      halted state after the enumeration's port reset,
             *      or was the first-periodic-IN xacterr a misread?
             *   g  does a CLEAR_FEATURE actually clear it: GET_STATUS
             *      (endpoint) carries a 2-byte IN data stage - that
             *      path works (GET_DESC proves it) - and bit 0 of the
             *      returned word is the endpoint-halt state. */
            uint8_t st[2];

            ptest_poff(d);
            if (!ke_ctrl_pages_fresh(d, d->speed)) {
                kcon_write("usb ptest: no pool page\n");
                return;
            }
            if (ptest_eq(step, "s")) {
                int rc = kusb_ctrl_once(d, 0x82, 0x00, 0, d->intr_ep,
                                        2, st, 200000);
                kprintf("usb ptest s: GET_STAT EP1 rc=%d st=%02x%02x "
                        "(halted %d) tok %08x\n", rc, st[1], st[0],
                        (st[0] & 1) ? 1 : 0, g_last_ctok);
                return;
            }
            kprintf("usb ptest g: probe (kbd addr=%d ep=%02x)\n",
                    d->addr, d->intr_ep);
            ptest_leg("1 spec clr  ", d, 0x01, 0x01, 0, d->intr_ep, 0, 0);
            ke_ctrl_pages_fresh(d, d->speed);
            {
                int rc = kusb_ctrl_once(d, 0x82, 0x00, 0, d->intr_ep,
                                        2, st, 200000);
                kprintf("usb ptest g: 2 GET_STAT  rc=%d st=%02x%02x "
                        "(halted %d) tok %08x\n", rc, st[1], st[0],
                        (st[0] & 1) ? 1 : 0, g_last_ctok);
            }
            ptest_leg("3 leg clr   ", d, 0x02, 0x01, d->intr_ep, 0, 0, 0);
            ke_ctrl_pages_fresh(d, d->speed);
            {
                int rc = kusb_ctrl_once(d, 0x82, 0x00, 0, d->intr_ep,
                                        2, st, 200000);
                kprintf("usb ptest g: 4 GET_STAT  rc=%d st=%02x%02x "
                        "(halted %d) tok %08x\n", rc, st[1], st[0],
                        (st[0] & 1) ? 1 : 0, g_last_ctok);
            }
            return;
        }
        if (ptest_eq(step, "m")) {
            /* mouse twin of pre+c: is the G403's split IN qH in the
             * schedule, and does it deliver? (the poll loop polls ALL
             * has_intr devices; this isolates the mouse's path - the
             * 8-byte "intr rpt" lines do not distinguish kbd rc=8 from
             * a 3-byte mouse report zero-padded) */
            kusb_dev_t *ms = 0;

            for (int i = 0; ; i++) {
                kusb_dev_t *e = kusb_dev_at(i);

                if (!e)
                    break;
                if (e->is_mouse && e->has_intr && e->parent >= 0)
                    ms = e;
            }
            if (!ms) {
                kcon_write("usb ptest m: no behind-hub mouse\n");
                return;
            }
            {
                kehci_qh_t *mqh  = (kehci_qh_t *)(uintptr_t)ms->iqh_pa;
                kehci_qtd_t *mqtd = (kehci_qtd_t *)(uintptr_t)ms->iqtd_pa;

                kprintf("usb ptest m: mse iqh %08x epchar %08x epcap "
                        "%08x tok %08x cur %08x\n",
                        (uint32_t)(uintptr_t)mqh, mqh->epchar,
                        mqh->epcap, mqh->token, mqh->cur_qtd);
                kprintf("usb ptest m: mse iqtd %08x tok %08x live %d "
                        "walked %d suspect %d halt_done %d\n",
                        (uint32_t)(uintptr_t)mqtd, mqtd->token,
                        ms->intr_live, ms->intr_walked, ms->tt_suspect,
                        ms->intr_halt_done);
            }
            for (int i = 1; i <= 5; i++) {
                int rc = kusb_intr_poll(ms, 200000);

                kprintf("usb ptest m: round %d rc=%d\n", i, rc);
                if (rc > 0)
                    break;
            }
            return;
        }
        if (ptest_eq(step, "f")) {
            /* SET/CLEAR_FEATURE round trip (2026-12-17): does the
             * request BODY reach the device behind the TT? GET_STAT
             * EP1 (a working 2-byte IN data request, bit 0 = halted)
             * is the witness:
             *  1 GET_STAT          baseline (fresh boot: halted 0)
             *  2 SET_FEATURE halt  (expect 0x42 status failure)
             *  3 GET_STAT          halted 1 => the request reached the
             *                      device - only the status ZLP is lost
             *  4 CLEAR_FEATURE     (expect 0x42 status failure)
             *  5 GET_STAT          halted 0 => the clear reached the
             *                      device: the clear path is functional
             *                      despite the 0x42 */
            uint8_t st[2];
            int rc;

            ptest_poff(d);
            kprintf("usb ptest f: round trip (kbd addr=%d ep=%02x)\n",
                    d->addr, d->intr_ep);
            ke_ctrl_pages_fresh(d, d->speed);
            rc = kusb_ctrl_once(d, 0x82, 0x00, 0, d->intr_ep, 2, st,
                                200000);
            kprintf("usb ptest f: 1 GET_STAT rc=%d st=%02x%02x "
                    "(halted %d) tok %08x\n", rc, st[1], st[0],
                    (st[0] & 1) ? 1 : 0, g_last_ctok);
            ptest_leg("2 SET_FEATURE", d, 0x03, 0x01, 0, d->intr_ep,
                      0, 0);
            ke_ctrl_pages_fresh(d, d->speed);
            rc = kusb_ctrl_once(d, 0x82, 0x00, 0, d->intr_ep, 2, st,
                                200000);
            kprintf("usb ptest f: 3 GET_STAT rc=%d st=%02x%02x "
                    "(halted %d) tok %08x\n", rc, st[1], st[0],
                    (st[0] & 1) ? 1 : 0, g_last_ctok);
            ptest_leg("4 CLR_FEATURE", d, 0x01, 0x01, 0, d->intr_ep,
                      0, 0);
            ke_ctrl_pages_fresh(d, d->speed);
            rc = kusb_ctrl_once(d, 0x82, 0x00, 0, d->intr_ep, 2, st,
                                200000);
            kprintf("usb ptest f: 5 GET_STAT rc=%d st=%02x%02x "
                    "(halted %d) tok %08x\n", rc, st[1], st[0],
                    (st[0] & 1) ? 1 : 0, g_last_ctok);
            return;
        }
        if (ptest_eq(step, "pjoin")) {
            ptest_pjoin(d);
            return;
        }
        if (ptest_eq(step, "c")) {
            for (int i = 1; i <= 5; i++) {
                int rc = kusb_intr_poll(d, 200000);

                kprintf("usb ptest c: round %d rc=%d\n", i, rc);
                if (rc > 0)
                    break;
            }
            return;
        }
    }
    kprintf("usb ptest: unknown step \"%s\" "
            "(pre|poff|a|b|b2|t|s|g|m|f|pjoin|c)\n",
            step);
}

/* ---- controller bring-up ---- */

/* Bring up one EHCI controller into slot idx: BAR, bus master, legacy
 * handoff, controller reset, frame list, reclamation header, RUN. The
 * async schedule stays OFF until the first qH joins (ke_async_rebuild
 * turns ASE on with it) - run 10 proved RUN|ASE on an empty/dummy list
 * HSE's the instant the walker touches it, while RUN-only keeps the
 * HC healthy and the port reset/release/PED working first try. */
static int ke_ctrl_init(int idx, uint8_t bus, uint8_t dev, uint8_t func)
{
    kehci_ctrl_t *c = &g_c[idx];
    int bar;
    uint64_t abar_pa;

    bar = pci_first_mem_bar(bus, dev, func);
    if (bar < 0) {
        kprintf("usb: EHCI %02x:%02x.%u has no memory BAR\n",
                bus, dev, func);
        return 0;
    }
    abar_pa = pci_bar(bus, dev, func, bar);
    if (!abar_pa)
        return 0;
    c->bus = bus;
    c->dev = dev;
    c->func = func;
    c->regs = (volatile uint8_t *)(uintptr_t)abar_pa;

    /* Make sure MEM + Bus Master are on in the PCI command register:
     * the async walker's DMA fetches are master-aborted (HSE) without
     * them. Linux's usb_hcd_pci_probe() does the same (pci_set_master).
     * QEMU does not police the bit; the real i5-2400 BIOS had it on. */
    {
        uint32_t cmdreg = pci_cfg32(bus, dev, func, 0x04);

        pci_cfg_write32(bus, dev, func, 0x04, cmdreg | 0x0006u);
    }

    /* Pre-OS -> OS handoff (EHCI spec 2.1.7 + 5.1). The firmware's USB
     * legacy support may still own the controller (HC BIOS Owned
     * semaphore) with its SMI handler armed for USB events. Taking it
     * over without the handoff leaves the firmware reacting to our
     * reset/run events - on the real i5-2400 that froze the machine
     * mid-print (an SMI storm is invisible to the OS, uncatchable by
     * kexc, and persists until a power cycle; QEMU has neither SMI nor
     * legacy support, which is why the gate never saw it). Claim OS
     * ownership through the USBLEGSUP extended capability - HCCPARAMS
     * bits 15:8 (EECP) point at it in PCI config space (>= 0x40) - and
     * wait for the firmware to release its semaphore. Bounded, with a
     * diagnostic either way. Each controller has its own legacy cap. */
    {
        uint32_t hcc = ke_rd((volatile uint8_t *)(uintptr_t)
                             (abar_pa + CAP_HCCPARAMS));
        uint32_t eecp = (hcc >> 8) & 0xFFu;

        if (eecp >= 0x40) {
            uint32_t legsup = pci_cfg32(bus, dev, func, (uint8_t)eecp);

            if ((legsup & 0xFFu) == 0x01u &&       /* Legacy Support cap */
                (legsup & 0x00010000u)) {         /* HC BIOS Owned       */
                pci_cfg_write32(bus, dev, func, (uint8_t)eecp,
                                legsup | 0x01000000u);   /* HC OS Owned  */
                uint64_t th = ktime_us();

                for (;;) {
                    legsup = pci_cfg32(bus, dev, func, (uint8_t)eecp);
                    if (!(legsup & 0x00010000u) && (legsup & 0x01000000u))
                        break;                    /* firmware released */
                    if (ktime_us() - th > 1000000) {
                        kprintf("usb: handoff timeout (legsup %x)\n",
                                legsup);
                        break;
                    }
                }
            }

            /* USBLEGCTLSTS (EECP+4) arms the firmware's SMI reactions
             * (SMI-on-OS-ownership, SMI-on-async-advance, ...). The OS
             * owns the HC now - no SMI path may touch our controller -
             * so disarm them. (On the i5-2400 bit 18 is sticky and the
             * zero-write does not fully stick; harmless either way.) */
            {
                uint32_t ctl = pci_cfg32(bus, dev, func,
                                         (uint8_t)(eecp + 4));

                if (ctl)
                    pci_cfg_write32(bus, dev, func, (uint8_t)(eecp + 4), 0);
            }
        }
    }

    uint32_t caplen = c->regs[CAP_CAPLENGTH];
    c->opreg = (uint8_t *)(uintptr_t)(abar_pa + caplen);
    volatile uint8_t *o = c->opreg;
    uint32_t hcs = ke_rd((volatile uint8_t *)(uintptr_t)(abar_pa + CAP_HCSPARAMS));

    c->nports = hcs & 0xFu;
    c->ppc    = (hcs >> 4) & 1;
    if (!c->nports || c->nports > 15) {
        kprintf("usb: ehci%d bad port count %u\n", idx, c->nports);
        return 0;
    }

    /* controller reset: QEMU does it synchronously, real hardware in
     * microseconds; bounded either way */
    uint32_t cmd = ke_rd(o + O_USBCMD);
    ke_wr(o + O_USBCMD, cmd | USBCMD_RESET);
    uint64_t t0 = ktime_us();
    while (ke_rd(o + O_USBCMD) & USBCMD_RESET) {
        if (ktime_us() - t0 > 100000) {
            kprintf("usb: ehci%d controller reset timeout\n", idx);
            return 0;
        }
    }

    /* frame list: 1024 entries (FLS=00), every slot LIST_END-terminated
     * (a zero entry would be a fetch of PA 0 - the same gotcha as the
     * NULL async list). PSE stays off until the first interrupt qH
     * joins (ke_intr_live_join); the register is set so the enable is
     * a one-bit write later. */
    uint64_t fp = ke_page32();   /* the ICH fetches this every frame */
    if (!fp)
        return 0;
    c->flist_pa = fp;
    c->flist = (uint8_t *)(uintptr_t)fp;
    uint32_t *fl = (uint32_t *)(uintptr_t)fp;

    for (int s = 0; s < KE_FLIST_ENTRIES; s++)
        fl[s] = LIST_END;
    ke_dma_flush(c->flist, KE_FLIST_ENTRIES * 4);
    ke_wr(o + O_PLIST, (uint32_t)fp);
    ke_wr(o + O_CONFIGF, 1);

    /* Reclamation header: the H-bit qH that ASYNCLISTADDR points at
     * permanently (EDK2 EhciSched.c; EHCI 3.6.2.1 H / 4.8.3 / 4.8.6 -
     * the H bit marks the walk's stop point, so it lives on a dedicated
     * inert self-link, never on a live device qH). Also never NULL: the
     * real ICH takes that as a host system error (USBSTS.HSE), halts -
     * clearing RUN - and a halted controller ignores PORTSC writes,
     * which froze port bring-up on the i5-2400 (runs 4-6: PR/PED stuck
     * at 0x1101). QEMU tolerates ALIST=0, real hardware does not. */
    {
        uint64_t dp = ke_pool_alloc();
        uint64_t dq = ke_pool_alloc();
        kehci_qh_t *dqh;
        kehci_qtd_t *dqt;

        if (!dp || !dq) {
            if (dp)
                ke_pool_free(dp);
            return 0;
        }
        dqh = (kehci_qh_t *)(uintptr_t)dp;   /* the slot is zeroed */
        dqt = (kehci_qtd_t *)(uintptr_t)dq;
        dqh->next     = (uint32_t)dp | QH_NEXT_TAG;  /* self-ring: never
                                                       * LIST_END (run 20) */
        dqh->epchar   = EPCHAR_HEAD;
        dqh->cur_qtd  = 0;
        /* the overlay must name a real parked qTD, never LIST_END/0
         * (run 12: the ICH DMA-fetches such a pointer as a PA and
         * HSEs); HALT overlay + HALT qTD = the walker skips it twice */
        dqh->next_qtd = (uint32_t)dq;
        dqh->alt_qtd  = (uint32_t)dq;
        dqh->token    = TOK_HALT;
        dqt->next     = LIST_END;
        dqt->altnext  = LIST_END;
        dqt->token    = TOK_HALT;
        ke_dma_flush(dqh, sizeof(*dqh));
        ke_dma_flush(dqt, sizeof(*dqt));
        c->dummy_pa = dp;
        c->dummy_qtd_pa = dq;
        ke_wr(o + O_ALIST, (uint32_t)dp);
    }

    /* run: no interrupts (USBINTR = 0, polled) - and clear any status
     * the firmware or the reset left latched (W1C), the way the spec's
     * handoff code does */
    ke_wr(o + O_USBINTR, 0);
    ke_wr(o + O_USBSTS, 0x0000003Fu);
    ke_wr(o + O_USBCMD, USBCMD_RUN);
    ke_async_rebuild(c, 0);   /* empty schedule: header only, no walk */

    c->alive = 1;
    kprintf("usb: ehci%d %02x:%02x.%u ABAR %llx caplen %u ports %d%s\n",
            idx, bus, dev, func, (unsigned long long)abar_pa, caplen,
            c->nports, c->ppc ? " ppc" : "");
    return 1;
}

/* pci_foreach_class callback: bring each EHCI up into the next slot.
 * Nonzero return stops the sweep (slots full). */
static int ke_ctrl_probe_cb(uint8_t bus, uint8_t dev, uint8_t func,
                            void *ctx)
{
    (void)ctx;
    if (g_nc >= KEHCI_MAX_CTRL)
        return 1;
    if (ke_ctrl_init(g_nc, bus, dev, func))
        g_nc++;
    return 0;
}

int kusb_init(void)
{
    if (g_nc)
        return 1;
    /* the 32-bit wire pool first: every structure the ICH walks must
     * live below 4 GiB (see ke_pool_init) - without it the EHCI is
     * unsafe on any machine whose free low-4G pages are scarce */
    if (!ke_pool_init()) {
        kprintf("usb: no 32-bit pool - EHCI disabled\n");
        return 0;
    }
    /* every USB2 controller, not just the first: this board splits its
     * rear I/O across 00:1a.0 and 00:1d.0 */
    pci_foreach_class(0x0c, 0x03, ke_ctrl_probe_cb, 0);
    if (!g_nc) {
        kprintf("usb: no EHCI controller\n");
        return 0;
    }
    return 1;
}

int kusb_alive(void) { return g_nc > 0; }

/* ---- port bring-up ---- */

/* Reset one port and enable it. Returns 1 when a device is connected
 * and the port is enabled (PED), 0 otherwise.
 *
 * Reset sequencing: assert PR, then wait up to 1.5 s - a
 * hardware-driven controller clears PR itself, a driver-driven one
 * (QEMU's model performs the device reset and sets PED for
 * high-speed devices on the PR falling edge, hcd-ehci.c) holds it
 * until the driver releases. Release only if still set (with retries -
 * a dropped PR=0 write was seen once on the real machine), then PED
 * in a separate write with a margin.
 *
 * PORTSC writes carry-the-value semantics for everything but the
 * write-1-to-clear change bits: every write must preserve the bits it
 * does not mean to change (a bare RWC ack would clear CONNECT/POWER/
 * PED - QEMU reads PED=0 as "guest disabled the port"). */
static int ke_port_up(kehci_ctrl_t *c, int p)
{
    volatile uint8_t *o = c->opreg;
    volatile uint8_t *ps = o + O_PORTSC(p);
    uint64_t t0;
    uint32_t sc;

    sc = ke_rd(ps);
    if (!(sc & PORT_CONNECT))
        return 0;

    /* acknowledge the change bits, then assert the reset */
    ke_wr(ps, sc | PORT_RWC);
    ke_wr(ps, ke_rd(ps) | PORT_RESET);

    /* wait for the reset to complete (spec: 50 ms; some controllers
     * hold it far longer) */
    t0 = ktime_us();
    for (;;) {
        uint64_t el = ktime_us() - t0;

        if (!(ke_rd(ps) & PORT_RESET) || el > 1500000)
            break;
        ktime_mdelay(50000);
    }

    /* release the reset - retry in case a write was dropped */
    for (int tries = 0; tries < 3 && (ke_rd(ps) & PORT_RESET); tries++) {
        ke_wr(ps, ke_rd(ps) & ~PORT_RESET);
        ktime_mdelay(20000);
    }
    ktime_mdelay(10000);                 /* device power-up margin */

    /* ack what the reset latched, then enable the port */
    ke_wr(ps, ke_rd(ps) | PORT_RWC);
    ke_wr(ps, ke_rd(ps) | PORT_PED | (c->ppc ? PORT_POWER : 0));

    t0 = ktime_us();
    while (!(ke_rd(ps) & PORT_PED)) {
        if (ktime_us() - t0 > 1000000) {
            /* one retry in case the PED write was dropped */
            ke_wr(ps, ke_rd(ps) | PORT_PED);
            ktime_mdelay(50000);
            if (!(ke_rd(ps) & PORT_PED)) {
                kprintf("usb: port%d PED never set (sc=%08x)\n",
                        p, ke_rd(ps));
                return 0;
            }
            break;
        }
    }
    ke_wr(ps, ke_rd(ps) | PORT_RWC);     /* ack PEDC, keep the rest */
    return 1;
}

/* ---- HSE recovery ----
 * A misbehaving device (one that STALLs or wedges every split transfer)
 * can take the controller down with a host system error: USBSTS.HSE set,
 * RUN cleared, the async walker stopped - and every later request on the
 * controller times out, healthy ports included (observed on the i5-2400:
 * a low-speed device behind the RMH stalling the descriptor read HSE'd
 * the controller and the flash on a neighbouring port went unreachable).
 * Recovery resets the controller - which also clears the poisoned
 * queue-head cache, a wire error wedging the HC's cached qHD by physical
 * address - points it at an empty (dummy) schedule with ASE off, and
 * re-enables the root ports; the caller then rescans (skipping the ports
 * marked bad). Bounded by the caller so a still-present bad device
 * cannot loop it. */
static int kehc_halted(int ci)
{
    uint32_t sts = ke_rd(g_c[ci].opreg + O_USBSTS);

    return (sts & (USBSTS_HSE | USBSTS_HALT)) != 0;
}

/* Release one controller's device slots (hub + its children). The DMA
 * slots are quarantined (the controller may still hold a cached queue
 * keyed by their PAs until the reset that follows this call) and are
 * handed back out by ke_pool_thaw; the rescan allocates fresh ones. */
static void ke_ctrl_free_devs(int ci)
{
    for (int i = 0; i < KUSB_MAX_DEVS; i++)
        if (g_devs[i].in_use && g_devs[i].ctrl == ci) {
            ke_pool_free(g_devs[i].cqh_pa);
            ke_pool_free(g_devs[i].cqtd_pa);
            ke_pool_free(g_devs[i].iqh_pa);
            ke_pool_free(g_devs[i].iqtd_pa);
            ke_pool_free(g_devs[i].rpt_pa);
            g_devs[i].in_use = 0;
            for (int j = 0; j < KUSB_MAX_DEVS; j++)
                if (g_devs[j].parent == i) {
                    ke_pool_free(g_devs[j].cqh_pa);
                    ke_pool_free(g_devs[j].cqtd_pa);
                    ke_pool_free(g_devs[j].iqh_pa);
                    ke_pool_free(g_devs[j].iqtd_pa);
                    ke_pool_free(g_devs[j].rpt_pa);
                    g_devs[j].in_use = 0;
                }
        }
    g_c[ci].qlen = 0;
    /* periodic too: stale frame-list entries would point the walker at
     * dead qHs; kehc_recover drops PSE with the RUN-only restart, and
     * the rescan re-links whatever enumerates */
    g_c[ci].plen = 0;
    g_c[ci].pse_on = 0;
}

static int kehc_recover(int ci)
{
    kehci_ctrl_t *c = &g_c[ci];
    volatile uint8_t *o = c->opreg;
    uint64_t t0;

    /* halt + controller reset: clears HSE/HALT and the poisoned
     * queue-head cache (only a reset clears a wedged cached qHD). */
    ke_wr(o + O_USBCMD, 0);
    ke_wr(o + O_USBCMD, USBCMD_RESET);
    t0 = ktime_us();
    while (ke_rd(o + O_USBCMD) & USBCMD_RESET) {
        if (ktime_us() - t0 > 100000) {
            kprintf("usb: ehci%d: recover: reset timeout\n", ci);
            return 0;
        }
    }
    /* the reset cleared this controller's PA-keyed qH cache: the
     * quarantined pool slots (freed by ke_ctrl_free_devs before the
     * reset) are clean to hand out again */
    ke_pool_thaw();
    /* frame list + config (reuse the existing page; periodic stays off) */
    ke_wr(o + O_PLIST, (uint32_t)c->flist_pa);
    ke_wr(o + O_CONFIGF, 1);
    /* empty async schedule: the dummy head, ASE off - the real ICH HSEs
     * the instant the walker runs an empty/dummy list with ASE on */
    ke_wr(o + O_ALIST, (uint32_t)c->dummy_pa);
    ke_wr(o + O_USBINTR, 0);
    /* W1C: clear the latched error status - bits 0-5 (incl. HSE, bit 4)
     * and HALT (bit 12), what the host system error left set; ASS is
     * read-only */
    ke_wr(o + O_USBSTS, 0x0000103Fu);
    c->hse_seen = 0;      /* the W1C cleared the latch: re-arm the
                             * doorbell-path transition dump */
    ke_wr(o + O_USBCMD, USBCMD_RUN);     /* RUN, ASE off */
    /* settle: the halt leaves the root ports reading CONNECT=0 with PP
     * on, and the device behind them (the RMH) re-asserts its pull-up a
     * few hundred ms later on its own. Touching the ports before that
     * (a reset cycle on a half-recovered hub) wedges them again - and
     * re-raises HSE - so wait first and let the ports come back by
     * themselves; the reset cycle below is only the fallback. */
    ktime_mdelay(300000);

    int nconn = 0;
    for (int p = 0; p < c->nports; p++) {
        volatile uint8_t *ps = o + O_PORTSC(p);

        /* poll CONNECT: the device re-asserts its pull-up on its own */
        t0 = ktime_us();
        while (ktime_us() - t0 < 2500000) {
            if (ke_rd(ps) & PORT_CONNECT)
                break;
            ktime_mdelay(5000);
        }
        if (!(ke_rd(ps) & PORT_CONNECT)) {
            /* fallback: a reset cycle, then poll again (PED 0 while
             * reset is asserted, per spec; ke_port_up on the rescan
             * enables the port after its own reset) */
            ke_wr(ps, PORT_RESET | (c->ppc ? PORT_POWER : 0));
            t0 = ktime_us();
            while ((ke_rd(ps) & PORT_RESET) && ktime_us() - t0 < 150000)
                ktime_mdelay(2000);
            for (int tries = 0; tries < 3 && (ke_rd(ps) & PORT_RESET);
                 tries++) {
                ke_wr(ps, ke_rd(ps) & ~PORT_RESET);
                ktime_mdelay(5000);
            }
            t0 = ktime_us();
            while (ktime_us() - t0 < 1500000) {
                if (ke_rd(ps) & PORT_CONNECT)
                    break;
                ktime_mdelay(5000);
            }
        }
        ke_wr(ps, ke_rd(ps) | PORT_RWC);    /* ack the change bits */
        if (ke_rd(ps) & PORT_CONNECT)
            nconn++;
    }
    /* last resort: a transient HSE re-raise during the port work would
     * halt the controller again - clear it so the rescan can run */
    uint32_t sts = ke_rd(o + O_USBSTS);

    if (sts & (USBSTS_HSE | USBSTS_HALT)) {
        ke_wr(o + O_USBSTS, 0x0000103Fu);
        sts = ke_rd(o + O_USBSTS);
    }
    kprintf("usb: ehci%d: recover: done cmd %08x sts %08x conn %d\n",
            ci, ke_rd(o + O_USBCMD), sts, nconn);
    return 1;
}

/* ---- descriptor parsing ---- */

static uint16_t ld16(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

/* UTF-16LE string descriptor -> ASCII (non-ASCII becomes '?').
 * Byte 0 is bLength, byte 1 is bDescriptorType - the characters
 * start at byte 2. */
static void str_desc_ascii(char *dst, uint32_t dsize,
                           const uint8_t *d, uint32_t dlen)
{
    uint32_t i = 2, o = 0;

    while (i + 1 < dlen && o + 1 < dsize) {
        uint16_t c = ld16(d + i);

        dst[o++] = (c >= 32 && c < 127) ? (char)c : '?';
        i += 2;
    }
    dst[o] = '\0';
}

/* Find the interrupt-IN endpoint of the first HID interface. The
 * configuration blob starts past the 9-byte config header. Boot
 * protocol (subclass 1) decides keyboard vs mouse; the endpoint is
 * recorded for any HID-class interface. */
static void parse_config(kusb_dev_t *d, const uint8_t *cfg, uint32_t len)
{
    uint32_t off = 9;
    int in_hid = 0;

    while (off + 1 < len) {
        uint8_t dlen = cfg[off];
        uint8_t type = cfg[off + 1];

        if (dlen < 2 || off + dlen > len)
            break;
        if (type == 0x04) {             /* interface */
            uint8_t cls = cfg[off + 5];
            uint8_t sub = cfg[off + 6];

            in_hid = (cls == 0x03);
            if (in_hid && sub == 0x01) { /* boot protocol */
                d->is_keyboard = (cfg[off + 7] == 0x01);
                d->is_mouse    = (cfg[off + 7] == 0x02);
            }
        } else if (type == 0x05 && in_hid && !d->has_intr) {
            uint8_t addr = cfg[off + 2];
            uint8_t attr = cfg[off + 3];

            if ((addr & 0x80) && (attr & 0x03) == 0x03) {
                d->has_intr      = 1;
                d->intr_ep       = addr;
                d->intr_maxp     = ld16(cfg + off + 4);
                d->intr_interval = cfg[off + 6];
            }
        }
        off += dlen;
    }
}

/* ---- enumeration ---- */

static kusb_dev_t *dev_free_slot(void)
{
    for (int i = 0; i < KUSB_MAX_DEVS; i++)
        if (!g_devs[i].in_use)
            return &g_devs[i];
    return 0;
}

/* Allocate the DMA slots for a device (control qH+qTD, interrupt
 * qH+qTD, report buffer - all pool slots, all below 4 GiB). Returns 1
 * on success. */
static int dev_alloc(kusb_dev_t *d)
{
    uint64_t pa[5];

    pa[0] = ke_pool_alloc();  d->cqh_pa  = pa[0];
    pa[1] = ke_pool_alloc();  d->cqtd_pa = pa[1];
    pa[2] = ke_pool_alloc();  d->iqh_pa  = pa[2];
    pa[3] = ke_pool_alloc();  d->iqtd_pa = pa[3];
    pa[4] = ke_pool_alloc();  d->rpt_pa  = pa[4];
    if (!pa[0] || !pa[1] || !pa[2] || !pa[3] || !pa[4]) {
        for (int i = 0; i < 5; i++)
            ke_pool_free(pa[i]);
        return 0;
    }
    {
        volatile uint64_t *vf[5] = { &d->cqh_pa, &d->cqtd_pa, &d->iqh_pa,
                                     &d->iqtd_pa, &d->rpt_pa };
        static const char *fn[5] = { "cqh", "cqtd", "iqh", "iqtd", "rpt" };

        /* In-band .bss probe (2026-12-17): read the fields back through
         * volatile. A mismatch means an external writer hit the g_devs
         * .bss between the store and the load - the v9/v10 corruption
         * (bmp/state bits, the cqh high word) was exactly such a stray
         * write; with the alias bug gone this should stay quiet. */
        kprintf("usb: dev slots cqh %08x cqtd %08x iqh %08x iqtd %08x "
                "rpt %08x\n", (uint32_t)pa[0], (uint32_t)pa[1],
                (uint32_t)pa[2], (uint32_t)pa[3], (uint32_t)pa[4]);
        for (int i = 0; i < 5; i++)
            if (*vf[i] != pa[i])
                kprintf("usb: REWRITE new %s %08x readback %08x\n",
                        fn[i], (uint32_t)pa[i], (uint32_t)*vf[i]);
    }
    d->cqh  = (uint8_t *)(uintptr_t)d->cqh_pa;
    d->cqtd = (uint8_t *)(uintptr_t)d->cqtd_pa;
    d->iqh  = (uint8_t *)(uintptr_t)d->iqh_pa;
    d->iqtd = (uint8_t *)(uintptr_t)d->iqtd_pa;
    d->rpt  = (uint8_t *)(uintptr_t)d->rpt_pa;
    return 1;
}

/* Point a qH at (devaddr, ep): speed high, control qHs carry DTC.
 *
 * The idle overlay must reference a REAL qTD - parked with HALT - and
 * never LIST_END. Run 12 proved why: the real ICH's async walker
 * raised HSE the instant it processed a qH whose overlay "next qTD
 * pointer" was LIST_END (0x1) - it treats that as a physical address
 * and DMA-fetches a qTD from PA 0x1, which faults. LIST_END is a
 * valid terminator for the HORIZONTAL links (qH.next, qTD.next), but
 * the overlay pointer is not a link - it must name a qTD. A HALT-
 * parked qTD is valid memory and the controller skips it by spec
 * (this is how Linux parks idle endpoints). Pointer 0 is doubly bad
 * (the controller would fetch the qTD at PA 0). QEMU recognizes 0x1
 * as "terminate" and never faults, which is why the gate stayed green
 * through every one of these runs.
 *
 * Run 20 settled the horizontal-link question too: the ICH fetches a
 * LIST_END (0x1) pointer as a physical address wherever it appears in a
 * followed qH link - ke_async_rebuild rings the chain instead of
 * tailing it with LIST_END (see there). LIST_END in a qTD link
 * (qTD.next/altnext) is fine: enumeration ran qTDs through them on the
 * real machine without an HSE. */
static void qh_init(kehci_qh_t *qh, uint8_t devaddr, int ep, int port,
                    uint8_t hubaddr, int speed, uint16_t mplen, int control,
                    uint64_t qtd_pa)
{
    kehci_qtd_t *qtd = (kehci_qtd_t *)(uintptr_t)qtd_pa;

    qh->next      = LIST_END;
    /* idle overlay -> the (parked) qTD, on both pointers */
    qh->next_qtd  = (uint32_t)qtd_pa;
    qh->alt_qtd   = (uint32_t)qtd_pa;
    qh->epchar    = EPCHAR_DEVADDR(devaddr) | EPCHAR_EP(ep) |
                    EPCHAR_SPEED(speed) | EPCHAR_MPLEN(mplen);
    if (control)
        qh->epchar |= EPCHAR_DTC;
    /* hubaddr 0 = root-direct; a device behind a hub carries the hub's
     * address + port so the controller routes split transactions (full/
     * low speed) through the hub's integrated TT. Root-direct qHs keep
     * BOTH port fields 0 (Linux's qh_compile does the same): a nonzero
     * PORTNUM with HUBADDR 0 is a spec deviation QEMU tolerates. */
    qh->epcap     = EPCAP_HUBADDR(hubaddr) |
                    (hubaddr ? EPCAP_PORT(port + 1) : 0u);
    /* LS/FS endpoints run as split transactions through the hub's TT
     * (Linux ehci-q.c, the USB_SPEED_LOW/FALLTHROUGH-FULL case): the C
     * bit marks a control endpoint for the TT, and MULT must be nonzero
     * (spec: a zero multiplier yields undefined results; Linux sets
     * EHCI_TUNE_MULT_TT=1). */
    if (speed != 2) {
        qh->epcap |= EPCAP_MULT1;
        if (control)
            qh->epchar |= EPCHAR_C;
    }
    /* Interrupt qHs need MULT != 0 at every speed: spec 4.10.3 loads
     * the HC's internal qHTransactionCounter from the Mult field - it
     * is mandatory for interrupt queue heads - and a zero counter
     * makes the HC exit the state before the transaction, silently
     * (no error bits, no HSE). That is the real i5-2400 ICH's
     * periodic freeze: the HS hub status qH carried MULT=0 and its
     * armed IN qTD was never touched across 3 s of polls, even with
     * the S-mask pre-condition (FRINDEX[2:0] vs S-mask) satisfied.
     * QEMU cannot catch this - ehci_state_fetchqh defaults a zero
     * MULT to 4 ("guest bug in some versions of windows"), so the
     * gate stayed green. Control/bulk qHs keep MULT=0: implementations
     * may ignore Mult on the async schedule, and that path is proven
     * on this ICH (RMH + flash enumerate with it). No high-bandwidth
     * interrupt EPs on this board, so 1 is the right multiplier. */
    if (!control)
        qh->epcap |= EPCAP_MULT1;
    /* Periodic uframe masks (interrupt qHs only): a non-zero S-mask
     * marks a qH as an interrupt endpoint at all (spec 3.6.2), and
     * the HC's pre-condition is FRINDEX[2:0] hitting a set S-mask
     * bit; a zero S-mask in the periodic schedule yields undefined
     * results (spec 4.10.7 - the real ICH then never schedules the
     * qH). High-speed interrupt qHs use every uframe (proven on this
     * ICH: the hub status EP delivers). LS/FS interrupt qHs run
     * through the TT's periodic split pipeline (spec 4.12.2.1): the
     * HC executes start-splits in S-mask uframes while SplitXState
     * says Do_Start, and complete-splits in C-mask uframes while it
     * says Do_Complete - software budgets the exact uframes. The
     * all-ones masks this driver used before are non-canonical for
     * splits, and the real i5-2400 ICH never visited such a qH (the
     * `usb ltest` OUT probe - a guaranteed device STALL on any
     * visit - stayed frozen ~10 s, cur_qtd 0). The canonical
     * case-1 schedule (spec Fig 4-17; TinyUSB's EHCI port uses the
     * same values): start-split at uframe 0, complete-split at
     * uframes 2-4. QEMU ignores the masks, so the gate cannot see
     * any of this. */
    if (!control)
        qh->epcap |= (speed == 2)
                   ? EPCAP_SMASK_ALL
                   : (EPCAP_SMASK_START | EPCAP_CMASK_SPLIT);
    /* cur_qtd is HC-owned after the first walk, but the PRE-first-walk
     * value is fetched too: this ICH DMA-fetches whatever cur_qtd
     * names and HSEs on 0 (run 12: same behaviour for the overlay
     * pointers; 2026-12-16: the arm-before-add doorbell walked a
     * fresh control qH with cur_qtd 0 in the async ring and halted
     * the controller - sts 901f, the fatal qH cur 00000000 while the
     * resident hub qH's cur always named a real parked qTD and
     * survived identical walks). A control qH therefore starts with
     * the shape of one that has already run a transfer: cur -> the
     * parked qTD the overlay already names, and the arm's next_qtd
     * update presents the armed qTD exactly like every hub re-arm.
     * Interrupt qHs keep cur 0: the PERIODIC walker tolerates it
     * (freezes rather than HSEs - ltest P1, the dead-seed history),
     * and ke_intr_live_join's dead-seed check keys on the HC writing
     * cur/token after a visit. */
    qh->cur_qtd   = control ? (uint32_t)qtd_pa : 0;
    /* the qH token is HC-owned state: for interrupt endpoints (DTC
     * clear) it carries the data toggle the controller maintains -
     * start clean (DATA0 expected, matching the device after config;
     * a stale HALT/ACTIVE bit here would park the endpoint forever) */
    qh->token     = 0;
    /* the qTD starts parked: valid page, HALT set, links terminated -
     * the walker sees a real qTD and skips it */
    qtd->next     = LIST_END;
    qtd->altnext  = LIST_END;
    qtd->token    = TOK_HALT;
    ke_dma_flush(qh, sizeof(*qh));
    ke_dma_flush(qtd, sizeof(*qtd));
}

/* Hub levels above this device (0 = root-direct) */
static int dev_depth(const kusb_dev_t *d)
{
    int n = 0;

    while (d->parent >= 0) {
        d = &g_devs[d->parent];
        n++;
    }
    return n;
}

static int enumerate_dev(kusb_dev_t *d, int ctrl_idx, int port,
                         int parent, uint8_t hubaddr, int speed);

/* Enumerate one hub's ports (class 0x09). Hub class requests (Linux
 * ch11.h encodings - USB_RT_HUB = class|device, USB_RT_PORT =
 * class|other): GetHubDescriptor rt=0xA0 req=6 (GET_DESCRIPTOR)
 * value=0x2900 (USB_DT_HUB<<8) index=0; GetPortStatus rt=0xA3 req=0
 * value=0 index=port1 -> 4 bytes (status + change) - the port number
 * goes in wIndex, NOT wValue (Linux/u-boot; a swapped pair makes the
 * hub STALL, and a control STALL poisons the qH: every later qTD on it
 * then times out unexecuted while the HC stays healthy); Set/ClearPortFeature
 * rt=0x23 req=3/1 value=feature index=port1. Port reset =
 * SET_FEATURE(RESET), wait for
 * the bit to clear, CLEAR_FEATURE(C_RESET). Devices behind the hub get
 * the hub's address + port in their qH EPCAP (split transactions route
 * through the hub's TT); speed comes from the port status when the hub
 * reports it (bits 0x0200 low / 0x0400 high), otherwise enumerate_dev
 * probes full/low/high. Recursion depth is capped by the caller
 * (KEHUB_MAX_DEPTH, checked via dev_depth). */
/* Attach (reset + enumerate) one port of a hub, by 0-based port
 * index. Shared by the boot sweep (enumerate_hub_ports) and the
 * hot-plug poller (kusb_hp_poll): a port that CONNECTS at any time
 * gets exactly the recipe the boot sweep used. Returns 1 when a
 * device enumerated, 0 when nothing is there (or it failed), 2 when
 * the enumeration took the controller down (HSE - the caller stops
 * its sweep). */
static int kehub_port_attach(int hubslot, int h)
{
    kusb_dev_t *hub = &g_devs[hubslot];
    int ctrl_idx = hub->ctrl;
    uint8_t ps4[4];
    uint16_t st;
    int rc;

    rc = kusb_ctrl(hub, 0xA3, 0x00, 0, (uint16_t)(h + 1), 4, ps4,
                   200000);
    if (rc) {
        volatile uint8_t *o = g_c[ctrl_idx].opreg;

        kprintf("usb: ehci%d hubport%d: status rc=%d cmd %08x "
                "sts %08x\n",
                ctrl_idx, h, rc, ke_rd(o + O_USBCMD),
                ke_rd(o + O_USBSTS));
        return 0;                       /* port does not answer */
    }
    st = (uint16_t)(ps4[0] | (ps4[1] << 8));
    kprintf("usb: ehci%d hubport%d: st=%04x chg=%04x\n", ctrl_idx, h,
            st, (uint16_t)(ps4[2] | (ps4[3] << 8)));
    if (!(st & HUB_PS_CONNECTION))
        return 0;
    if (!(st & HUB_PS_POWER)) {
        kusb_ctrl(hub, 0x23, 3, HUB_FEAT_POWER, (uint16_t)(h + 1), 0, 0,
                  200000);
        ktime_mdelay(100);
    }
    int rst = hub_port_reset(hub, h + 1);
    if (rst < 0 || !(rst & HUB_PS_CONNECTION))
        return 0;                      /* vanished during reset */

    st = (uint16_t)rst;
    kprintf("usb: ehci%d hubport%d: post st=%04x\n", ctrl_idx, h, st);
    int speed = -1;                    /* -1 = probe in enumerate_dev */
    if (st & HUB_PS_HIGH)
        speed = 2;
    else if (st & HUB_PS_LOW)
        speed = 1;

    kusb_dev_t *d = dev_free_slot();

    if (!d) {
        kprintf("usb: ehci%d: no device slot for hub port %d\n",
                ctrl_idx, h);
        return 0;
    }
    ke_memset((uint8_t *)d, 0, sizeof(*d));
    if (enumerate_dev(d, ctrl_idx, h, hubslot, hub->addr, speed)) {
        kprintf("usb: ehci%d port%d.%d: %04x:%04x %s%s%s "
                "ep0=%u intr=%s\n",
                ctrl_idx, hub->port, h, d->vid, d->pid,
                d->product[0] ? d->product : "(no name)",
                d->is_keyboard ? " kbd" : "",
                d->is_mouse ? " mouse" : "",
                d->ep0_maxp,
                d->has_intr ? "yes" : "no");
        return 1;
    }
    if (kehc_halted(ctrl_idx)) {
        /* the device took the controller down with an HSE: mark the
         * port so the recovery rescan skips it, flag the controller
         * for recovery (see recover_pending - the HSE bit itself
         * may be gone by the time kusb_scan checks it) */
        ke_bad_mark(ctrl_idx, h);
        g_c[ctrl_idx].recover_pending = 1;
        kprintf("usb: ehci%d hubport%d: HSE - port marked bad\n",
                ctrl_idx, h);
        return 2;
    }
    if (g_c[ctrl_idx].pool_exhausted)
        /* the pool, not the port, is the problem (enumerate_dev set
         * the flag on its ke_pool_alloc failure): the caller BLOCKS
         * this port - a 1/s retry only burns more of the empty pool
         * (the flag persists until a controller reset thaws it) */
        return 3;
    return 0;
}

static void enumerate_hub_ports(int hubslot, int ctrl_idx)
{
    kusb_dev_t *hub = &g_devs[hubslot];
    uint8_t hdesc[9];
    int rc = kusb_ctrl(hub, 0xA0, 0x06, 0x2900, 0,
                       sizeof(hdesc), hdesc, 200000);

    if (rc) {
        kprintf("usb: ehci%d: hub descriptor rc=%d\n", ctrl_idx, rc);
        return;
    }
    int nports = hdesc[2];

    kprintf("usb: ehci%d: hub len=%u type=%02x ports=%d char=%04x\n",
            ctrl_idx, hdesc[0], hdesc[1], nports,
            (unsigned)(hdesc[3] | ((unsigned)hdesc[4] << 8)));
    /* The RMH ports come up unpowered (POWER=0 in port status), and a
     * bus-powered device on an unpowered port has no D+ pullup - so
     * CONN reads 0 and the device stays invisible (and the per-port
     * power-on below would never trigger: it keys off CONN). Power
     * every port up front so connection detection can see them. */
    for (int h = 0; h < nports; h++)
        kusb_ctrl(hub, 0x23, 3, HUB_FEAT_POWER, (uint16_t)(h + 1), 0, 0,
                  200000);
    ktime_mdelay(100);
    hub->hub_nports = (uint8_t)nports;  /* the hot-plug poller's range */
    for (int h = 0; h < nports; h++) {
        if (ke_bad_is(ctrl_idx, h))
            continue;                   /* port that took the HC down */
        if (kehub_port_attach(hubslot, h) == 2)
            break;                      /* HSE: the rest of the hub is
                                           unreachable until recovery */
    }

    /* diagnostic after the sweep: is the hub reachable again, and does
     * port 1's GetPortStatus work on a retry? (the first attempt
     * STALLed and every later qTD then timed out unexecuted) - skipped
     * when the controller is down; recovery + rescan take over there */
    if (!kehc_halted(ctrl_idx)) {
        uint8_t ps4b[4];
        int rc2;

        rc = kusb_ctrl(hub, 0xA0, 0x06, 0x2900, 0, sizeof(hdesc), hdesc,
                       200000);
        rc2 = kusb_ctrl(hub, 0xA3, 0x00, 0, 1, 4, ps4b, 200000);
        kprintf("usb: ehci%d: recheck desc rc=%d port1 rc=%d\n",
                ctrl_idx, rc, rc2);
    }
}

/* Reset a hub port (1-based port number) and wait for the reset to
 * complete, then clear the reset-change bit. Returns the post-reset
 * port status (low 16 bits), or -1 if the port stops answering. A
 * control STALL on ep0 leaves the device's control pipe stalled and -
 * behind a hub - the port's TT split state wedged, so later transfers
 * fail (or time out) even on a fresh qH; this is the recovery. */
static int hub_port_reset(kusb_dev_t *hub, int port1)
{
    uint8_t ps[4];
    uint64_t t0;
    uint16_t st;
    int rc;

    rc = kusb_ctrl(hub, 0x23, 3, HUB_FEAT_RESET, (uint16_t)port1, 0, 0,
                   200000);
    t0 = ktime_us();
    for (;;) {
        if (kusb_ctrl(hub, 0xA3, 0x00, 0, (uint16_t)port1, 4, ps,
                      100000))
            return -1;
        st = (uint16_t)(ps[0] | (ps[1] << 8));
        if (!(st & HUB_PS_RESET) || ktime_us() - t0 > 500000)
            break;
        ktime_mdelay(10);
    }
    ktime_mdelay(50);                  /* TRSTRCY + margin */
    kusb_ctrl(hub, 0x23, 1, HUB_FEAT_C_RESET, (uint16_t)port1, 0, 0,
              200000);
    if (kusb_ctrl(hub, 0xA3, 0x00, 0, (uint16_t)port1, 4, ps, 200000))
        return -1;
    st = (uint16_t)(ps[0] | (ps[1] << 8));
    kprintf("usb: hub reset p%d feat rc=%d post st=%04x\n", port1, rc,
            st);
    return (int)st;
}

/* Diagnostic (real-ICH M2.4 debug): decisive periodic-walker probe.
 *
 * The keyboard's LS interrupt qTD never executes on the real i5-2400
 * (cur_qtd stays 0 across hundreds of polls, no error bits) while the
 * QEMU gate delivers it fine. This probe schedules ONLY the HIGH-SPEED
 * hub's interrupt endpoint (no split transactions, and the keyboard's
 * LS-split qH leaves the frame list for the probe's duration - one
 * variable at a time), forces a port status change with a reset, and
 * waits for C_RESET to latch in the hub's port status before polling.
 * A latched change bit means the hub's status-change endpoint has a
 * report pending, so a NAK would be a protocol violation.
 *
 *   report arrives              => the walker works; the keyboard
 *                                  failure is chain/LS-split-specific.
 *   C_RESET latched, no report  => the periodic walker is the bug.
 *   no C_RESET                  => inconclusive (nothing to report).
 *
 * On-demand only - normal enumeration is untouched, so the QEMU gate is
 * unaffected. Resets a populated hub port (harmless to the flash disk);
 * nothing is written to any device. The hub-only schedule lasts until
 * the next reboot (the keyboard qH stays out of the frame list). */
int kusb_hub_test(void)
{
    kusb_dev_t *hub = 0;
    uint8_t cfg[512];
    uint32_t total, off;
    uint8_t iep = 0;
    uint16_t imaxp = 0;
    int port1 = 0, i, b, rc;

    /* target the hub the keyboard sits behind (same controller as the
     * failing interrupt qH); fall back to the first hub */
    for (i = 0; i < kusb_dev_count() && !hub; i++) {
        kusb_dev_t *d = kusb_dev_at(i);

        if (d && d->is_keyboard && d->parent >= 0)
            hub = &g_devs[d->parent];
    }
    if (!hub)
        for (i = 0; i < kusb_dev_count(); i++) {
            kusb_dev_t *d = kusb_dev_at(i);

            if (d && d->is_hub)
                hub = d;
        }
    if (!hub) {
        kcon_write("usb htest: no hub found\n");
        return -1;
    }

    /* reset a non-keyboard child's port (the flash): a populated port
     * guarantees a status-change report; the keyboard port is left
     * alone (its STALL history) */
    for (i = 0; i < kusb_dev_count(); i++) {
        kusb_dev_t *c = kusb_dev_at(i);

        if (c && c->parent == (int)(hub - g_devs) && !c->is_keyboard) {
            port1 = c->port + 1;
            break;
        }
    }
    if (!port1)
        port1 = 1;

    /* the hub's interrupt IN endpoint (parse_config only records HID) */
    rc = kusb_ctrl(hub, 0x80, 0x06, 0x0200, 0, 9, cfg, 200000);
    if (rc) {
        kprintf("usb htest: cfg hdr rc=%d\n", rc);
        return -1;
    }
    total = ld16(cfg + 2);
    if (total > sizeof(cfg))
        total = sizeof(cfg);
    if (total > 9 &&
        kusb_ctrl(hub, 0x80, 0x06, 0x0200, 0, total, cfg, 200000) == 0)
        for (off = 9; off + 7 <= total; ) {
            uint8_t dlen = cfg[off];

            if (dlen < 2 || off + dlen > total)
                break;
            if (cfg[off + 1] == 0x05 && (cfg[off + 2] & 0x80) &&
                (cfg[off + 3] & 0x03) == 0x03) {
                iep   = cfg[off + 2];
                imaxp = ld16(cfg + off + 4);
                hub->intr_interval = cfg[off + 6];
                break;
            }
            off += dlen;
        }
    if (!iep || !imaxp) {
        kcon_write("usb htest: hub has no interrupt EP\n");
        return -1;
    }

    /* schedule the hub's interrupt qH ALONE (HS: qh_init leaves MULT=0,
     * no C bit, no CMASK): the keyboard's LS-split qH leaves the frame
     * list for the duration of the probe. If this qH delivers, the
     * walker is fine and the chain/LS-split is the problem; if it does
     * not, the walker itself is. */
    hub->has_intr  = 1;
    hub->intr_ep   = iep;
    hub->intr_maxp = imaxp;
    qh_init((kehci_qh_t *)(uintptr_t)hub->iqh_pa, hub->addr,
            iep & 0x7f, hub->port, hub->hubaddr, hub->speed, imaxp, 0,
            hub->iqtd_pa);
    {
        kehci_ctrl_t *c = &g_c[hub->ctrl];

        /* arm BEFORE the rebuild: the qH enters the walk with its
         * qTD already armed (the split-walker cache rule - see
         * ke_intr_arm). The children's qHs leave the schedule with
         * it: drop their live flag so a later `usb poll` re-adds
         * them armed on a fresh page. */
        ke_intr_arm(hub);
        for (i = 0; i < kusb_dev_count(); i++) {
            kusb_dev_t *ch = kusb_dev_at(i);

            if (ch && ch->parent == (int)(hub - g_devs) && ch->has_intr)
                ch->intr_live = 0;
        }
        c->plist[0] = (kehci_qh_t *)(uintptr_t)hub->iqh_pa;
        c->plen     = 1;
        ke_periodic_rebuild(c, 1);   /* full stop/start (reads HW state) */
        /* the qH is in the schedule and armed: the kusb_intr_poll
         * loop below takes the in-place re-arm path (HS qH - the
         * in-place arm is proven visible on this ICH) */
        hub->intr_live   = 1;
        hub->intr_walked = 1;
    }
    kprintf("usb htest: hub ehci%d p%d addr=%d speed=%d iep=%02x "
            "maxp=%u -> reset p%d (hub-only schedule)\n", hub->ctrl,
            hub->port, hub->addr, hub->speed, iep, imaxp, port1);

    /* force a status change: reset the flash port and WAIT for C_RESET
     * to latch. The reset takes ~10-100 ms; reading the status right
     * after SetPortFeature lands mid-reset with no change bit (the
     * first probe run did exactly that - inconclusive verdict). */
    rc = kusb_ctrl(hub, 0x23, 3, HUB_FEAT_RESET, (uint16_t)port1, 0, 0,
                   200000);
    kprintf("usb htest: SetPortFeature RESET p%d rc=%d\n", port1, rc);
    int latched = 0;

    for (i = 0; i < 30; i++) {   /* up to ~1.5 s */
        uint8_t ps[4] = {0};

        ktime_mdelay(50);
        kusb_ctrl(hub, 0xA3, 0x00, 0, (uint16_t)port1, 4, ps, 100000);
        if ((uint16_t)(ps[2] | (ps[3] << 8)) & HUB_PS_RESET) {
            latched = 1;
            break;
        }
    }
    {
        uint8_t ps[4] = {0};
        uint16_t st = 0, chg = 0;

        ktime_mdelay(50);
        kusb_ctrl(hub, 0xA3, 0x00, 0, (uint16_t)port1, 4, ps, 100000);
        st  = (uint16_t)(ps[0] | (ps[1] << 8));
        chg = (uint16_t)(ps[2] | (ps[3] << 8));
        kprintf("usb htest: p%d status=%04x change=%04x %s\n", port1,
                st, chg, latched ? "(C_RESET latched)"
                                 : "(NO CHANGE BIT - inconclusive)");
    }

    /* the firmware SMI path: USBLEGCTLSTS (EECP+4). Bit 18 is sticky
     * on this ICH; if it is still set the firmware's SMI reactions are
     * armed and could interfere with the periodic schedule in an
     * ICH-specific way (async demonstrably works with it). */
    {
        kehci_ctrl_t *c = &g_c[hub->ctrl];
        uint32_t hcc  = ke_rd(c->regs + CAP_HCCPARAMS);
        uint8_t  eecp = (uint8_t)((hcc >> 8) & 0xFFu);

        if (eecp >= 0x40) {
            uint32_t ctl = pci_cfg32(c->bus, c->dev, c->func,
                                     (uint8_t)(eecp + 4));

            kprintf("usb htest: USBLEGCTLSTS=%08x%s\n", ctl,
                    (ctl & 0x00040000u)
                        ? " (bit 18 SET - firmware SMI path armed)"
                        : " (bit 18 clear)");
        } else
            kprintf("usb htest: no legacy cap (eecp=%02x)\n", eecp);
    }

    /* poll the hub's interrupt qTD; a completed report proves the
     * periodic walker executed it */
    for (i = 0; i < 30; i++) {
        rc = kusb_intr_poll(hub, 100000);
        if (rc > 0) {
            kprintf("usb htest: REPORT after %d poll(s):", i);
            for (b = 0; b < rc && b < 8; b++)
                kprintf(" %02x", hub->rpt[b]);
            kprintf("\nusb htest: => PERIODIC WALKER WORKS (hub-only "
                    "schedule delivered)\n");
            return 1;
        }
    }
    if (!latched) {
        kprintf("usb htest: => INCONCLUSIVE: the port reset produced no "
                "C_RESET change bit - the hub may have had nothing to "
                "report\n");
        return -1;
    }
    kprintf("usb htest: => NO REPORT despite a confirmed latched status "
            "change: the periodic walker is not delivering qHs on this "
            "ICH\n");
    return 0;
}

/* ClearTTBuffer is defined below (hub class request 8) - forward decl
 * so the LS probe can pre-clear TT state wedged by the enumeration's
 * split STALL. */
static int ke_clear_tt_buffer(kusb_dev_t *hub, uint8_t devaddr);

/* Diagnostic (real-ICH M2.x): decisive LS-interrupt VISIT probe.
 *
 * kusb_hub_test proves the periodic walker delivers interrupt qTDs
 * when data is guaranteed pending - but an idle keyboard NAKs, and a
 * NAK leaves the qTD active with no writeback: indistinguishable from
 * "the walker never visited". This probe removes the device from the
 * equation: it re-arms the keyboard's interrupt qTD as an OUT
 * transfer. EP 0x81 is IN-only, so any visit ends in a device STALL -
 * and a STALL is terminal: the controller halts the qTD and writes it
 * back (ACTIVE clear / HALT / error bits), the same writeback the HS
 * probe showed once the MULT=0 freeze was fixed.
 *
 * The qH and qTD live on FRESH pages: a STALL/wire error poisons the
 * controller's cached queue head (qHD) by physical address - only
 * HCRESET clears it - and this keyboard's enumeration did see split
 * STALLs, so a poisoned page could wedge every visit. Fresh pages
 * rule that out in one shot (the probe leaks the two pages - M2
 * simplicity, one-shot diagnostic).
 *
 * The poll loop also watches the qH overlay token and the qTD token
 * for ANY change: the HC keeps the split state machine (SplitXState,
 * spec 4.12.2.1) in the overlay token, so a visit that dies silently
 * in the TT's periodic pipeline would still show token movement -
 * total silence means the walker never came near the qH.
 *
 *   writeback            => the walker visits the LS qH and the split
 *                           path executes; the IN-window zeros were
 *                           NAKs (no report pending).
 *   token frozen, cur=0,
 *   no overlay movement  => the walker never visits LS-split qHs at
 *                           all - a schedule-level failure.
 *
 * A split STALL can escalate to HSE on this ICH (the pre-C/MULT-fix
 * enumeration storms did), so the loop watches USBSTS.HSE and bails
 * out with a clear report instead of polluting the verdict. The
 * keyboard's hub port is bus-reset afterwards (clears the EP1 STALL
 * and the data toggle), and the original qH goes back on the frame
 * list, leaving the device healthy for polling. On-demand only; the
 * QEMU gate is unaffected. */
/* One IN-probe phase: arm the qH's qTD for interrupt IN (the qTD `usb
 * poll` runs), watch for `polls` iterations (10 ms cadence for the
 * first ~0.8 s to catch the brief in-flight overlay, then 50 ms),
 * print overlay/qTD movement and any report. Returns the report
 * count. qh must already be in the periodic schedule (caller sets
 * plist + rebuilds). The FRINDEX delta at ~0.8 s proves the frame
 * counter (and thus the schedule clock) runs during the window; the
 * idle lines carry cur_qtd + PSS so a "frozen" verdict is backed by
 * the schedule state, not just the tokens. */
static int ltest_probe(kehci_ctrl_t *c, kehci_qh_t *qh, kehci_qtd_t *qtd,
                       kusb_dev_t *d, int polls, const char *tag)
{
    uint32_t ot, tt, f0, f1 = 0;
    int i, reports = 0, moved = 0;

    /* arm interrupt IN, one maxpacket report (DTC=0: the controller
     * carries the toggle in the qH overlay - keep that bit) */
    qtd->next      = LIST_END;
    qtd->altnext   = LIST_END;
    qtd->token     = TOK_ACTIVE | TOK_PID_IN | TOK_TBYTES(d->intr_maxp);
    qtd->bufptr[0] = (uint32_t)d->rpt_pa;
    for (i = 1; i < 5; i++)
        qtd->bufptr[i] = 0;
    qh->next_qtd   = (uint32_t)(uintptr_t)qtd;
    qh->alt_qtd    = (uint32_t)(uintptr_t)qtd;
    qh->token     &= ~(TOK_HALT | TOK_ACTIVE | TOK_ERRBITS);
    ke_dma_flush(qh, sizeof(*qh));
    ke_dma_flush(qtd, sizeof(*qtd));
    ke_dma_flush(d->rpt, d->intr_maxp);
    ke_doorbell(c);
    ot = qh->token;
    tt = qtd->token;
    f0 = ke_rd(c->opreg + O_FRINDEX);

    for (i = 0; i < polls; i++) {
        uint32_t tok = qtd->token;
        uint32_t delay = (i < 80) ? 10 : 50;

        ktime_mdelay(delay);
        if (ke_rd(c->opreg + O_USBSTS) & USBSTS_HSE) {
            kprintf("usb ltest %s: => HSE after %d poll(s) - controller "
                    "halted\n", tag, i);
            break;
        }
        if (i == 40) {
            f1 = ke_rd(c->opreg + O_FRINDEX);
            kprintf("usb ltest %s: fridx %08x -> %08x (%d uframes in "
                    "0.8 s)\n", tag, f0, f1, (int)(f1 - f0));
        }
        if (qh->token != ot || tok != tt) {
            moved = 1;
            kprintf("usb ltest %s: t=%2ds qh.tok=%08x cur=%08x "
                    "qtd.tok=%08x\n", tag, (i * (int)delay) / 1000,
                    qh->token, qh->cur_qtd, tok);
            ot = qh->token;
            tt = tok;
        } else if (i && (i % 100) == 0) {
            uint32_t sts = ke_rd(c->opreg + O_USBSTS);

            kprintf("usb ltest %s: %2ds idle qh.tok=%08x cur=%08x "
                    "qtd.tok=%08x PSS=%d ASS=%d reports=%d\n", tag,
                    (i * (int)delay) / 1000, qh->token, qh->cur_qtd,
                    tok, (sts >> 14) & 1, (sts >> 15) & 1, reports);
        }
        if (!(tok & TOK_ACTIVE)) {
            if (tok & (TOK_HALT | TOK_ERRBITS))
                kprintf("usb ltest %s: qTD error tok=%08x\n", tag, tok);
            else {
                reports++;
                kprintf("usb ltest %s: => REPORT #%d: %02x%02x%02x%02x"
                        "%02x%02x%02x%02x\n", tag, reports, d->rpt[0],
                        d->rpt[1], d->rpt[2], d->rpt[3], d->rpt[4],
                        d->rpt[5], d->rpt[6], d->rpt[7]);
                khid_handle_report(d, d->rpt, d->intr_maxp);
            }
            /* re-arm for the next report (keep the overlay toggle) */
            qtd->token = TOK_ACTIVE | TOK_PID_IN | TOK_TBYTES(d->intr_maxp);
            qtd->bufptr[0] = (uint32_t)d->rpt_pa;
            qh->next_qtd = (uint32_t)(uintptr_t)qtd;
            qh->alt_qtd  = (uint32_t)(uintptr_t)qtd;
            qh->token   &= ~(TOK_HALT | TOK_ACTIVE | TOK_ERRBITS);
            ke_dma_flush(qh, sizeof(*qh));
            ke_dma_flush(qtd, sizeof(*qtd));
            ke_doorbell(c);
            ot = ~0u;
            tt = ~0u;
        }
    }
    if (reports)
        kprintf("usb ltest %s: => %d REPORT(S): the LS-split IN pipeline "
                "WORKS\n", tag, reports);
    else if (moved)
        kprintf("usb ltest %s: => HC visits + attempts splits, but the "
                "device NAKed the whole window\n", tag);
    else
        kprintf("usb ltest %s: => overlay FROZEN: the HC never visits this "
                "qH\n", tag);
    return reports;
}

/* Diagnostic (real-ICH M2.5): the decisive LS-split IN probe set.
 *
 * P0 and GR need NO key press; P1-P3 need keys held.
 *
 *   P0   chain = [kbd split qH, hub status qH] + a forced C_RESET on
 *        the flash port (guaranteed status data). The uframe walk must
 *        pass THROUGH the split qH to reach the hub qH: a delivered
 *        hub report => the walker traverses past the split qH (its
 *        silence then says the split EXECUTION, not the walk, is the
 *        bug); no report => the split qH kills the whole uframe walk.
 *   GR   GET_REPORT to EP1 via control (EP0): rc=0 (even an all-zero
 *        report) proves the device's EP1 data path + TT + split
 *        routing are alive; STALL/timeout isolates the device.
 *   P1   the device's own qH in the natural schedule (every slot) -
 *        the exact qH `usb poll` uses; interrupt IN, ~27 s window.
 *   P2   (only if P1 got nothing) a fresh qH+qTD page: separates a
 *        page/qHD-cache issue from a pipeline issue.
 *   P3   (only if P1 got nothing) Linux's exact placement: the qH in
 *        every bInterval-th (24th) frame slot instead of every slot.
 *        Linux's check_intr_schedule computes the SAME masks we use
 *        (start uframe 0, complete 2-4) for this case, so the slot
 *        cadence is the only remaining Linux delta.
 *
 * Per IN-phase verdict: REPORT(s) => the LS-split IN pipeline works
 * end to end; overlay moves, no report => visited + NAKed (no key
 * pressed); overlay frozen => never visited.
 *
 * NO port reset on the keyboard port (it drops the address to 0); the
 * stale EP1 STALL and TT buffer are cleared first. Every phase arms
 * its qTD BEFORE the rebuild that walks it (the split-walker cache
 * rule - see ke_intr_arm). The P0/P2/P3 pages are leaked (one-shot
 * diagnostic). On-demand only; the QEMU gate is unaffected. */

/* Arm a (qh, qtd) pair for one interrupt-IN read into buf (the
 * ke_intr_arm block for arbitrary pages: the probe's fresh pages are
 * not a device's own iqh/iqtd). */
static void ltest_arm(kehci_qh_t *qh, kehci_qtd_t *qtd, uint64_t buf,
                      uint16_t len)
{
    qtd->next      = LIST_END;
    qtd->altnext   = LIST_END;
    qtd->token     = TOK_ACTIVE | TOK_PID_IN | TOK_TBYTES(len);
    qtd->bufptr[0] = (uint32_t)buf;
    for (int i = 1; i < 5; i++)
        qtd->bufptr[i] = 0;
    qh->next_qtd   = (uint32_t)(uintptr_t)qtd;
    qh->alt_qtd    = (uint32_t)(uintptr_t)qtd;
    qh->token     &= ~(TOK_HALT | TOK_ACTIVE | TOK_ERRBITS);
    ke_dma_flush(qh, sizeof(*qh));
    ke_dma_flush(qtd, sizeof(*qtd));
    ke_dma_flush((void *)(uintptr_t)buf, len);
}

int kusb_ls_test(void)
{
    kusb_dev_t *d = 0, *hub;
    kehci_qh_t *oqh, *fqh, *hqh;
    kehci_qtd_t *oqtd, *fqtd, *hqtd;
    kehci_ctrl_t *c;
    uint64_t nqh = 0, nqt = 0, hqp = 0, hqt = 0, hrb = 0;
    uint8_t cfg[512], gr[8];
    uint32_t total, off;
    uint8_t iep = 0;
    uint16_t imaxp = 0;
    int port1 = 1, i, b, rc, r1, r2 = 0, r3 = 0;

    for (i = 0; i < kusb_dev_count(); i++) {
        kusb_dev_t *cand = kusb_dev_at(i);

        if (cand && cand->is_keyboard && cand->has_intr && cand->iqh_pa &&
            cand->iqtd_pa && cand->parent >= 0) {
            d = cand;
            break;
        }
    }
    if (!d) {
        kcon_write("usb ltest: no keyboard with an interrupt EP\n");
        return -1;
    }
    hub  = &g_devs[d->parent];
    c    = &g_c[d->ctrl];
    oqh  = (kehci_qh_t *)(uintptr_t)d->iqh_pa;
    oqtd = (kehci_qtd_t *)(uintptr_t)d->iqtd_pa;

    kprintf("usb ltest: IN probe kbd ehci%d addr=%d ep=%02x maxp=%u hub p%d "
            "speed=%d iqh=%08x interval=%d\n", d->ctrl, d->addr,
            d->intr_ep, d->intr_maxp, d->port + 1, d->speed,
            (uint32_t)d->iqh_pa, d->intr_interval);

    /* Clear the TT buffer state (a split STALL can wedge it) and any
     * stale EP1 STALL - CLEAR_FEATURE(ENDPOINT_HALT) also resets the EP
     * toggle to DATA0, resyncing the qH. Both are no-ops on a clean
     * device. NO port reset: it drops the device to address 0 and
     * XACTERRs every split to its real address (the old ltest's bug). */
    ke_clear_tt_buffer(hub, d->addr);
    kusb_ctrl(d, 0x02, 0x01, d->intr_ep, 0, 0, 0, 200000);

    /* ---- P0: does the uframe walk pass THROUGH the split qH? ---- */
    for (i = 0; i < kusb_dev_count(); i++) {
        kusb_dev_t *ch = kusb_dev_at(i);

        if (ch && ch->parent == (int)(hub - g_devs) && !ch->is_keyboard) {
            port1 = ch->port + 1;
            break;
        }
    }
    rc = kusb_ctrl(hub, 0x80, 0x06, 0x0200, 0, 9, cfg, 200000);
    if (!rc) {
        total = ld16(cfg + 2);
        if (total > sizeof(cfg))
            total = sizeof(cfg);
        if (total > 9 &&
            kusb_ctrl(hub, 0x80, 0x06, 0x0200, 0, total, cfg, 200000) == 0)
            for (off = 9; off + 7 <= total; ) {
                uint8_t dlen = cfg[off];

                if (dlen < 2 || off + dlen > total)
                    break;
                if (cfg[off + 1] == 0x05 && (cfg[off + 2] & 0x80) &&
                    (cfg[off + 3] & 0x03) == 0x03) {
                    iep   = cfg[off + 2];
                    imaxp = ld16(cfg + off + 4);
                    break;
                }
                off += dlen;
            }
    }
    hqp = ke_pool_alloc();
    hqt = ke_pool_alloc();
    hrb = ke_pool_alloc();
    if (iep && imaxp && hqp && hqt && hrb) {
        hqh  = (kehci_qh_t *)(uintptr_t)hqp;
        hqtd = (kehci_qtd_t *)(uintptr_t)hqt;
        qh_init(oqh, d->addr, d->intr_ep & 0x7f, d->port, d->hubaddr,
                d->speed, d->intr_maxp, 0, d->iqtd_pa);
        qh_init(hqh, hub->addr, iep & 0x7f, hub->port, hub->hubaddr,
                hub->speed, imaxp, 0, hqt);
        /* arm BOTH before the rebuild: the split qH must enter the
         * walk already armed, or this ICH caches its idle state at
         * first fetch and the phase would be uninterpretable (see
         * ke_intr_arm). */
        ke_intr_arm(d);
        ltest_arm(hqh, hqtd, hrb, imaxp);
        c->plist[0] = oqh;       /* split qH FIRST: the walk must pass */
        c->plist[1] = hqh;       /* through it to reach the hub qH */
        c->plen     = 2;
        ke_periodic_rebuild(c, 1);
        kprintf("usb ltest P0: usbcmd=%08x usbsts=%08x plist=%08x "
                "fl0=%08x => forcing C_RESET on p%d\n",
                ke_rd(c->opreg + O_USBCMD), ke_rd(c->opreg + O_USBSTS),
                ke_rd(c->opreg + O_PLIST),
                ((uint32_t *)(uintptr_t)c->flist)[0], port1);
        rc = kusb_ctrl(hub, 0x23, 3, HUB_FEAT_RESET, (uint16_t)port1, 0, 0,
                       200000);
        kprintf("usb ltest P0: SetPortFeature RESET p%d rc=%d\n", port1,
                rc);
        {
            int latched = 0, got = 0;

            for (i = 0; i < 30; i++) {
                uint8_t ps[4] = {0};

                ktime_mdelay(50);
                kusb_ctrl(hub, 0xA3, 0x00, 0, (uint16_t)port1, 4, ps,
                          100000);
                if ((uint16_t)(ps[2] | (ps[3] << 8)) & HUB_PS_RESET) {
                    latched = 1;
                    break;
                }
            }
            kprintf("usb ltest P0: p%d %s\n", port1,
                    latched ? "C_RESET latched" : "NO CHANGE BIT");
            for (i = 0; i < 500 && !got; i++) {
                uint32_t tok = hqtd->token;

                ktime_mdelay(10);
                if (ke_rd(c->opreg + O_USBSTS) & USBSTS_HSE) {
                    kprintf("usb ltest P0: => HSE - controller halted\n");
                    got = 2;
                    break;
                }
                if (!(tok & TOK_ACTIVE)) {
                    if (tok & (TOK_HALT | TOK_ERRBITS)) {
                        kprintf("usb ltest P0: hub qTD error tok=%08x\n",
                                tok);
                    } else {
                        got = 1;
                        kprintf("usb ltest P0: => HUB REPORT past the "
                                "split qH (the walk traverses THROUGH "
                                "it):");
                        for (b = 0; b < imaxp && b < 4; b++)
                            kprintf(" %02x",
                                    ((uint8_t *)(uintptr_t)hrb)[b]);
                        kprintf("\n");
                    }
                    break;
                }
            }
            if (got == 0)
                kprintf("usb ltest P0: => NO HUB REPORT past the split "
                        "qH: the split qH kills the uframe walk\n");
        }
        ke_qtd_park(oqtd);
        ke_qtd_park(hqtd);
    } else {
        ke_pool_free(hqp);    /* whatever the allocs got (0 = no-op) */
        ke_pool_free(hqt);
        ke_pool_free(hrb);
        kcon_write("usb ltest P0: skipped (no hub int EP or no pages)\n");
    }

    /* ---- GR: EP1 liveness via GET_REPORT (control/EP0, no key) ---- */
    rc = kusb_ctrl(d, 0xA1, 0x01, 0x0100, 0, 8, gr, 200000);
    if (rc == 0)
        kprintf("usb ltest GR: GET_REPORT EP1 OK - data path alive: "
                "%02x%02x%02x%02x%02x%02x%02x%02x\n", gr[0], gr[1], gr[2],
                gr[3], gr[4], gr[5], gr[6], gr[7]);
    else if (rc == -1)
        kprintf("usb ltest GR: GET_REPORT EP1 STALL - EP1 halted at the "
                "device\n");
    else
        kprintf("usb ltest GR: GET_REPORT EP1 timeout - EP1 path dead\n");

    /* ---- P1: the natural schedule (every slot), ~27 s, keys held ----
     * The qH re-enters the walk already armed (the split-walker cache
     * rule): P0 primed this qHD, and even without that the arm
     * precedes the first walk of the re-enabled schedule. */
    qh_init(oqh, d->addr, d->intr_ep & 0x7f, d->port, d->hubaddr,
            d->speed, d->intr_maxp, 0, d->iqtd_pa);
    ke_intr_arm(d);
    c->plist[0] = oqh;
    c->plen     = 1;
    ke_periodic_rebuild(c, 1);
    kprintf("usb ltest P1: usbcmd=%08x usbsts=%08x plist=%08x fl0=%08x "
            "PSS=%d => PRESS AND HOLD KEYS now (P1 ~27 s%s)\n",
            ke_rd(c->opreg + O_USBCMD), ke_rd(c->opreg + O_USBSTS),
            ke_rd(c->opreg + O_PLIST),
            ((uint32_t *)(uintptr_t)c->flist)[0],
            (ke_rd(c->opreg + O_USBSTS) >> 14) & 1,
            " + P2/P3 ~13 s each if P1 finds nothing");
    r1 = ltest_probe(c, oqh, oqtd, d, 600, "P1-nat");
    ke_qtd_park(oqtd);

    /* ---- P2: a fresh qH+qTD page (only if P1 got nothing):
     *     separates a page/qHD-cache issue from a pipeline bug ---- */
    if (!r1) {
        nqh = ke_pool_alloc();
        nqt = ke_pool_alloc();
        if (!nqh || !nqt) {
            if (nqh)
                ke_pool_free(nqh);
            nqh = nqt = 0;
            kcon_write("usb ltest P2: no pool slots, skipped\n");
        } else {
            fqh  = (kehci_qh_t *)(uintptr_t)nqh;
            fqtd = (kehci_qtd_t *)(uintptr_t)nqt;

            qh_init(fqh, d->addr, d->intr_ep & 0x7f, d->port, d->hubaddr,
                    d->speed, d->intr_maxp, 0, nqt);
            ltest_arm(fqh, fqtd, d->rpt_pa, d->intr_maxp);
            c->plist[0] = fqh;
            c->plen     = 1;
            ke_periodic_rebuild(c, 1);
            kusb_ctrl(d, 0x02, 0x01, d->intr_ep, 0, 0, 0, 200000);
            r2 = ltest_probe(c, fqh, fqtd, d, 260, "P2-fresh");
        }
    }

    /* ---- P3: Linux's exact placement (only if P1 got nothing):
     *     the qH in every bInterval-th frame slot, not every slot.
     *     Fresh pages again: P1/P2 walked their pages, and a re-added
     *     page would confound the slot-cadence verdict. ---- */
    if (!r1) {
        /* P2's slots were walked: retire them (quarantined - a
         * re-added slot would confound this test's fresh-PA verdict)
         * so P3 starts on a never-walked pair */
        ke_pool_free(nqh);
        ke_pool_free(nqt);
        nqh = ke_pool_alloc();
        nqt = ke_pool_alloc();
        if (!nqh || !nqt) {
            if (nqh)
                ke_pool_free(nqh);
            nqh = nqt = 0;
            kcon_write("usb ltest P3: no pool slots, skipped\n");
        } else {
            fqh  = (kehci_qh_t *)(uintptr_t)nqh;
            fqtd = (kehci_qtd_t *)(uintptr_t)nqt;

            qh_init(fqh, d->addr, d->intr_ep & 0x7f, d->port, d->hubaddr,
                    d->speed, d->intr_maxp, 0, nqt);
            ltest_arm(fqh, fqtd, d->rpt_pa, d->intr_maxp);
            c->plist[0] = fqh;
            c->plen     = 1;
            ke_periodic_rebuild(c,
                                d->intr_interval > 0 ? d->intr_interval : 1);
            r3 = ltest_probe(c, fqh, fqtd, d, 260, "P3-linux");
        }
    }

    /* tear down the diagnostic schedule: PSE off, empty flist - the
     * same state as before the first `usb poll` (boot leaves the
     * periodic walker down; it starts only when the first interrupt
     * qH joins). The next `usb poll` re-inits + re-arms the keyboard
     * qH on its device page and joins it armed, then probes the
     * overlay: if the ICH cached an idle state against that PA, the
     * join retires the page and retries on a fresh one (see
     * ke_intr_live_join). The device is still at its address and
     * configured. */
    c->plen = 0;
    ke_periodic_rebuild(c, 1);
    d->intr_live   = 0;
    hub->intr_live = 0;
    /* retire the walked slots: quarantined (the ICH's PA-keyed cache
     * is warm), released by the next controller reset */
    ke_pool_free(hqp);
    ke_pool_free(hqt);
    ke_pool_free(hrb);
    ke_pool_free(nqh);
    ke_pool_free(nqt);
    kprintf("usb ltest: done - P1 %d, P2 %d, P3 %d report(s)\n", r1, r2, r3);
    return r1 + (r2 > 0 ? r2 : 0) + (r3 > 0 ? r3 : 0);
}

/* ClearTTBuffer (hub class request 8; the recipe Linux's
 * usb_hub_clear_tt_buffer uses): a STALL or wire error on a
 * split control transfer can wedge the transaction translator's buffer
 * state - until it is cleared the hub may not service further FS/LS
 * transfers on its ports (on the i5-2400 RMH the controller halts
 * outright - RUN cleared, HALT|HSE set - and every later request on it
 * times out, taking the neighbouring ports down with it). wValue =
 * (device address << 4) | (endpoint type << 11) | (direction << 15);
 * ep0 is the control endpoint (type 0, number 0) and a control pipe
 * needs both directions cleared (Linux sends the IN one first). wIndex
 * = TT port, 1 for a single-TT hub (Linux's value). Sent to the hub -
 * the TT's owner - recipient = port. */
static int ke_clear_tt_buffer(kusb_dev_t *hub, uint8_t devaddr)
{
    /* Clear_TT_Buffer (USB 2.0 11.24.2.3; Linux usb_hub_clear_tt_buffer):
     * class request 8 to the hub, wValue = devinfo
     *   bit 15  direction (1 = IN), bits 14:11 xfer type (0 ctrl, 3 intr),
     *   bits 10:4 devaddr, bits 3:0 endpoint number,
     * wIndex = the TT port (1 on this single-TT hub; tt->multi ? ttport : 1).
     * The TT buffers are per endpoint, so clear the ones this device
     * actually uses: control EP0 (the old form) and the interrupt EP.
     * Each request's rc is visible through kusb_ctrl's werr print; the
     * return value tells the caller whether the hub actually processed
     * all four (0) or not (-1) - the tt_suspect clear keys on it, so
     * a failing clear must not look like a successful one. */
    uint16_t dev = (uint16_t)(devaddr << 4);
    uint16_t ep;
    int rc = 0;

    rc |= kusb_ctrl(hub, 0x23, 8, dev, 1, 0, 0, 200000) != 0;     /* ctrl OUT */
    rc |= kusb_ctrl(hub, 0x23, 8, (uint16_t)(dev | 0x8000u), 1,
                    0, 0, 200000) != 0;                           /* ctrl IN  */
    /* interrupt EP of the downstream device: type 3 << 11, endpoint 1 */
    ep = (uint16_t)((0x3u << 11) | dev | 0x1u);
    rc |= kusb_ctrl(hub, 0x23, 8, ep, 1, 0, 0, 200000) != 0;      /* intr OUT */
    rc |= kusb_ctrl(hub, 0x23, 8, (uint16_t)(ep | 0x8000u), 1,
                    0, 0, 200000) != 0;                           /* intr IN  */
    return rc ? -1 : 0;
}

/* Enumerate the device on (ctrl_idx, port). Root-direct: parent -1,
 * hubaddr 0, speed 2 (high - root ports assume high, gate-proven).
 * Behind a hub: parent = the hub's slot, hubaddr = its address, speed
 * as reported or -1 to probe (full, low, high - each miss costs one
 * short timeout; the qH speed field is what makes the controller use
 * split transactions through the hub's TT for full/low speed). */
static int enumerate_dev(kusb_dev_t *d, int ctrl_idx, int port,
                         int parent, uint8_t hubaddr, int speed)
{
    kehci_ctrl_t *c = &g_c[ctrl_idx];
    kehci_qh_t *qh;          /* assigned after dev_alloc: cqh_pa is not
                              * valid before the pages exist */
    uint8_t dd[64];       /* first descriptor read asks for 64 (Windows
                           * hub-driver recipe: some devices misbehave on
                           * smaller requests); only bytes 0-17 are used */
    uint8_t cfg[512];
    uint16_t total;
    int rc;

    if (!dev_alloc(d)) {
        kprintf("usb: port%d: no DMA pages\n", port);
        /* the quarantine (freed slots waiting out the ICH's PA-keyed
         * qH cache) is only released by a controller reset: flag the
         * controller so kusb_scan can spend the shared budget on one
         * (kehc_recover thaws the pool) instead of retrying the same
         * empty pool (the poller blocks the port in the meantime) */
        g_c[ctrl_idx].pool_exhausted = 1;
        return 0;
    }
    qh = (kehci_qh_t *)(uintptr_t)d->cqh_pa;
    d->ctrl    = ctrl_idx;
    d->port    = port;
    d->parent  = parent;
    d->hubaddr = hubaddr;
    d->addr    = 0;
    d->speed   = (uint8_t)(speed < 0 ? 0 : speed);   /* probe starts full */
    d->tt_suspect = 0;   /* dev_alloc does not zero the slot: a reused
                          * slot (HSE recovery pass, hot re-plug) starts
                          * un-suspect - this enumeration's port reset is
                          * a fresh chance for the TT, and a stale flag
                          * from the previous occupant would silently
                          * skip this device's string read */
    d->intr_halt_done = 0;    /* same: a stale episode flag would suppress
                               * this device's on-demand halt clear */
    d->intr_warm = 0;         /* same: a stale failure count would push
                               * this device straight into the clear
                               * path on its (expected) first post-
                               * PSE-start misfire */
    /* control maxpacket: low-speed ep0 is always 8; full/high use 64
     * (gate/real-machine proven). A 64-byte qH maxpacket on an LS ep0
     * makes the controller issue transactions the LS device cannot
     * answer. */
    qh_init(qh, 0, 0, port, hubaddr, d->speed,
            d->speed == 1 ? 8 : 64, 1, d->cqtd_pa);
    /* NB: the qH joins the async schedule at its first arm
     * (ke_ctrl_phase, arm-before-add) - linking it in idle here would
     * let the add's doorbell walk cache it as idle on this ICH. */

    /* Device descriptor at the default address. The hub's post-reset
     * port status may report the negotiated speed - trust it for the
     * first attempt, but retry it and fall back to probing full ->
     * low -> high if it fails: a device fresh out of reset (low-speed
     * behind a TT especially) can error the first control transfer,
     * and a wire error can wedge the controller's cached queue on the
     * qH - later qTDs then time out unexecuted. Every attempt after
     * the first reinit + re-adds the qH pointing it at the speed being
     * tried: that re-points the speed field and forces the controller
     * to re-fetch a clean queue. */
    int try_s[4];
    int ntry = 0;
    int i;

    if (speed >= 0)
        try_s[ntry++] = speed;
    for (int s = 0; s < 3; s++) {
        int dup = 0;

        for (i = 0; i < ntry; i++)
            if (try_s[i] == s)
                dup = 1;
        if (!dup)
            try_s[ntry++] = s;
    }
    rc = -1;
    for (i = 0; i < ntry && rc != 0; i++) {
        int s = try_s[i];
        int att;

        for (att = 0; att < 3; att++) {
            if (i > 0 || att > 0) {
                /* STALL recovery first: a control STALL on ep0 leaves
                 * the device stalled and - behind a hub - the port's TT
                 * split state wedged, so later attempts fail even on a
                 * fresh qH. Reset the port to clear both. */
                if (parent >= 0) {
                    int pst = hub_port_reset(&g_devs[parent], port + 1);

                    if (pst < 0 || !(pst & HUB_PS_CONNECTION)) {
                        rc = -1;
                        break;      /* device vanished */
                    }
                }
                /* A wire error (or STALL) wedges the controller's
                 * cached qHD for this qH's physical address: every
                 * later qTD on it times out armed-but-unexecuted at
                 * any speed, and a same-address re-init never clears
                 * it. The HS flash on a later port enumerating fine on
                 * the same controller proves the HC itself is healthy -
                 * only the poisoned address is. A fresh qH+qTD
                 * physical address is the only guaranteed clean fetch.
                 * The wedged pages leak - M2 simplicity. (A split qH
                 * already left the ring at the failed transfer's exit;
                 * the remove here covers the HS heads that stay
                 * resident parked.) */
                ke_async_remove(c, qh);
                d->in_async = 0;   /* re-added (armed) at the next arm */
                if (!ke_ctrl_pages_fresh(d, s)) {
                    rc = -1;
                    break;
                }
                qh = (kehci_qh_t *)(uintptr_t)d->cqh_pa;
            }
            rc = kusb_ctrl(d, 0x80, 0x06, 0x0100, 0, sizeof(dd), dd,
                           200000);
            if (rc == 0)
                break;
            /* PROBE-DUMP (temporary): the first behind-hub control
             * attempt just failed. Dump exactly what the controller was
             * looking at - the qH fields, the armed qTD, the ALIST/cmd/
             * sts registers and the whole async ring - to tell whether
             * the walker ever saw this qH at all (cur_qtd) and what the
             * ring links look like from the HC's point of view. */
            if (i == 0 && att == 0 && parent >= 0) {
                volatile uint8_t *o = c->opreg;
                kehci_qtd_t *ptd = (kehci_qtd_t *)(uintptr_t)d->cqtd_pa;

                kprintf("PROBE-DUMP port%d s=%d hubaddr=%d\n",
                        port, s, hubaddr);
                kprintf("PROBE-DUMP qh %08x epchar %08x epcap %08x "
                        "next %08x cur_qtd %08x nxt_qtd %08x alt_qtd "
                        "%08x tok %08x\n",
                        (uint32_t)(uintptr_t)qh, qh->epchar, qh->epcap,
                        qh->next, qh->cur_qtd, qh->next_qtd, qh->alt_qtd,
                        qh->token);
                kprintf("PROBE-DUMP qtd %08x tok %08x buf0 %08x/%08x\n",
                        (uint32_t)(uintptr_t)d->cqtd_pa, ptd->token,
                        ptd->bufptr[0], ptd->bufptr_hi[0]);
                kprintf("PROBE-DUMP cmd %08x sts %08x alist %08x sc %08x\n",
                        ke_rd(o + O_USBCMD), ke_rd(o + O_USBSTS),
                        ke_rd(o + O_ALIST),
                        ke_rd(o + O_PORTSC(g_devs[d->parent].port)));
                {
                    kehci_qh_t *hd = (kehci_qh_t *)(uintptr_t)c->dummy_pa;

                    kprintf("PROBE-DUMP hdr %08x next %08x epchar %08x "
                            "tok %08x\n",
                            (uint32_t)(uintptr_t)hd, hd->next, hd->epchar,
                            hd->token);
                }
                for (int k = 0; k < c->qlen; k++) {
                    kehci_qh_t *e = c->qlist[k];

                    kprintf("PROBE-DUMP ring[%d] %08x next %08x epchar "
                            "%08x epcap %08x cur_qtd %08x\n",
                            k, (uint32_t)(uintptr_t)e, e->next,
                            e->epchar, e->epcap, e->cur_qtd);
                }
            }
            /* A wire error (STALL etc.) on a split transfer can wedge
             * the TT's buffer state - on the i5-2400 the controller can
             * even halt outright, and every later request on it then
             * times out, neighbouring ports included. Clear it now,
             * while the hub still answers, before the next attempt's
             * reset/re-arm. (A timeout means the walker is not
             * servicing at all - a hub request could not complete
             * either, so there is nothing to clear.) */
            if (rc == -1 && parent >= 0)
                ke_clear_tt_buffer(&g_devs[parent], (uint8_t)d->addr);
            ktime_mdelay(100);       /* let a settling device recover */
        }
        kprintf("usb: ehci%d port%d: probe s=%d rc=%d\n",
                ctrl_idx, port, s, rc);
        if (rc == 0) {
            d->speed = (uint8_t)s;
            break;
        }
    }
    if (rc) {
        kprintf("usb: ehci%d port%d: GET_DESCRIPTOR dev rc=%d\n",
                ctrl_idx, port, rc);
        /* post-mortem: is the HC still alive (HSE/HALT = the walker
         * killed it), and what did the qTD park as */
        {
            volatile uint8_t *o = c->opreg;
            kehci_qtd_t *qtd = (kehci_qtd_t *)(uintptr_t)d->cqtd_pa;

            kprintf("usb: fail cmd %08x sts %08x sc %08x alist %08x "
                    "qtd tok %08x\n",
                    ke_rd(o + O_USBCMD), ke_rd(o + O_USBSTS),
                    ke_rd(o + O_PORTSC(d->parent >= 0
                                       ? g_devs[d->parent].port
                                       : port)),
                    ke_rd(o + O_ALIST), qtd->token);
        }
        goto fail;
    }
    d->vid = ld16(dd + 8);
    d->pid = ld16(dd + 10);
    d->dev_class = dd[4];
    d->ep0_maxp = dd[7];           /* bMaxPacketSize0, not the VID low */

    /* assign an address (1-based, first free; host-global space, so
     * hubs and behind-hub devices never collide) */
    uint8_t newaddr = 0;
    for (int i = 1; i <= KUSB_MAX_DEVS && !newaddr; i++) {
        int taken = 0;

        for (int j = 0; j < KUSB_MAX_DEVS; j++)
            if (g_devs[j].in_use && j != (int)(d - g_devs) &&
                g_devs[j].addr == i)
                taken = 1;
        if (!taken)
            newaddr = (uint8_t)i;
    }
    if (!newaddr) {
        kprintf("usb: no free address\n");
        goto fail;
    }
    rc = kusb_ctrl(d, 0x00, 0x05, newaddr, 0, 0, 0, 200000);
    if (rc) {
        kprintf("usb: ehci%d port%d: SET_ADDRESS rc=%d\n",
                ctrl_idx, port, rc);
        goto fail;
    }
    d->addr = newaddr;
    /* re-point the control qH at the new address; the controller's
     * cached queue for the old address is cancelled by its own verify
     * step and rebuilt. The H bit is re-applied by the rebuild. */
    /* ep0 maxpacket: the device's own bMaxPacketSize0 (8 for low-speed,
     * whatever the descriptor says otherwise) - not a hardcoded 64.
     * The C bit (LS/FS control endpoint, for the TT) must survive this
     * rewrite - a control qH dropped from the schedule and re-added
     * keeps whatever epchar says, and the TT needs it. */
    qh->epchar = EPCHAR_DEVADDR(newaddr) | EPCHAR_EP(0) |
                 EPCHAR_SPEED(d->speed) |
                 EPCHAR_MPLEN(d->ep0_maxp ? d->ep0_maxp : 64) |
                 EPCHAR_DTC |
                 (d->speed != 2 ? EPCHAR_C : 0);
    ke_dma_flush(qh, sizeof(*qh));
    /* doorbell-less: no transfer is armed right now - a doorbell here
     * would walk a parked-only ring (the 2026-12-16 deploy-fix1 HSE
     * shape). The new address is picked up by the next transfer's arm
     * doorbell (the qHD verify re-fetches the changed qH). */
    ke_async_rebuild(c, 0);

    /* configuration descriptor: header first, then the whole blob */
    rc = kusb_ctrl(d, 0x80, 0x06, 0x0200, 0, 9, cfg, 200000);
    if (rc) {
        kprintf("usb: ehci%d port%d: GET_DESCRIPTOR cfg hdr rc=%d\n",
                ctrl_idx, port, rc);
        goto fail;
    }
    total = ld16(cfg + 2);
    if (total > sizeof(cfg))
        total = sizeof(cfg);
    if (total > 9) {
        rc = kusb_ctrl(d, 0x80, 0x06, 0x0200, 0, total, cfg, 200000);
        if (rc) {
            kprintf("usb: ehci%d port%d: GET_DESCRIPTOR cfg rc=%d\n",
                    ctrl_idx, port, rc);
            goto fail;
        }
        parse_config(d, cfg, total);
    }

    rc = kusb_ctrl(d, 0x00, 0x09, 1, 0, 0, 0, 200000);  /* SET_CONFIGURATION */
    if (rc) {
        kprintf("usb: ehci%d port%d: SET_CONFIGURATION rc=%d\n",
                ctrl_idx, port, rc);
        goto fail;
    }

    /* strings (best effort - not all devices answer): default is the
     * product string with wIndex = 0 - the majority of devices ignore
     * the language index and answer (QEMU's virtual devices and the
     * ADATA flash do); on a wire failure, read string 0 for the LANGID
     * and retry with it (spec 9.6.7 wants the language ID in wIndex
     * for every string request except descriptor 0).
     *
     * The Dell KB216 (413c:2113) is the reverse: it validates the
     * language index and STALLs the wIndex=0 read - deterministically,
     * on every scan, every boot. And on the i5-2400 that STALL is the
     * seed of every HSE storm: a STALLed split control IN wedges the
     * shared single root-hub TT, every later split transfer (the
     * neighbour's probe included) stalls while the TT self-recovers,
     * and a doorbell walk passing the stalled in-flight qH latches
     * HSE (2026-12-16, deploy-fix4/5/6: the widx0 iProduct werr is
     * first in every fatal sequence; the G403 lost its port to the
     * wedge it probes into). deploy-fix7 added: the KB216 fails
     * STRING 0 too (werr on every boot, on a fresh TT - the name
     * always came from the 0x0409 fallback), so even a "LANGID-first"
     * order still issues one failing split request and re-seeds the
     * wedge. The cure is to issue NO failing request at all: for
     * this one device the only string read is iProduct @ 0x0409,
     * its real LANGID, which has never failed - the TT sees no
     * STALL, stays clean, and the neighbours enumerate. QEMU's
     * virtual devices (0627:0001) are the mirror image - they STALL
     * string 0 itself and a STALLed SETUP can wedge the control pipe
     * - so the direct-0x0409 path stays KB216-specific and the
     * gate's devices keep widx0-first. */
    if (dd[15]) {                  /* iProduct (14 is iManufacturer) */
        uint8_t sb[64];
        uint8_t lb[4] = { 0 };
        uint16_t pv = (uint16_t)(0x0300 | dd[15]);
        uint16_t lang = 0x0409;    /* English (US) fallback */

        if (d->vid == 0x413c && d->pid == 0x2113) {
            /* The KB216's strict firmware rejects every string
             * request except the product string at its own LANGID
             * (see above): widx0 STALLs, string 0 werrs - both
             * deterministically, and both wedge the shared TT.
             * Go straight to the one request it answers. */
            rc = kusb_ctrl(d, 0x80, 0x06, pv, 0x0409, sizeof(sb), sb,
                           200000);
        } else {
            rc = kusb_ctrl(d, 0x80, 0x06, pv, 0, sizeof(sb), sb, 200000);
            if (rc) {
                kprintf("usb: ehci%d port%d: iProduct %d widx0 rc=%d - "
                        "trying LANGID\n", ctrl_idx, port, dd[15], rc);
                rc = kusb_ctrl(d, 0x80, 0x06, 0, 0, sizeof(lb), lb,
                               200000);
                if (rc == 0 && lb[0] >= 4 && lb[1] == 0x03)
                    lang = (uint16_t)(lb[2] | (lb[3] << 8));
                rc = kusb_ctrl(d, 0x80, 0x06, pv, lang, sizeof(sb), sb,
                               200000);
            }
        }
        if (rc == 0 && sb[1] == 0x03)
            str_desc_ascii(d->product, sizeof(d->product), sb, sb[0]);
        else
            kprintf("usb: ehci%d port%d: iProduct %d rd failed rc=%d "
                    "(lang %04x, no name)\n", ctrl_idx, port, dd[15],
                    rc, lang);
    }
    /* live from here on: the address must be visible to the next
     * device's address search (hub expansion below allocates more) */
    d->in_use = 1;

    /* LS/FS behind a hub: clear the hub TT's buffer state and any
     * endpoint STALL before the device goes live. Enumeration itself
     * can wedge the TT: a STALLed or erroring split control transfer
     * poisons the TT's buffer state, and from then on every split
     * transfer to the device fails (observed on the kb216: its
     * iProduct STALL - and a post-HSE rescan, whose hub reset caught
     * the TT mid-transaction - both left the later control INs dead
     * until the periodic pipeline ran; ltest's GR/P1 contrast). The
     * order is the ltest-proven one: ClearTTBuffer FIRST - it resets
     * the hub's TT state machine for the device - then the endpoint
     * halt clear, which on the now-clean TT reaches the device and
     * drops a stale EP1 STALL (kb216 EP1 after a port reset). Both
     * are no-ops on a clean device. */
    if (d->speed != 2 && d->parent >= 0) {
        /* A clear the hub actually processed resets the TT state
         * machine after the enumeration's split traffic (the kb216
         * iProduct STALL leaves the TT failing - see kusb_ctrl's
         * heal comment) and lifts the tt_suspect flag, so the
         * device goes live un-suspect. A failed clear keeps the
         * flag: the interrupt pipeline then bails at its suspect
         * gate (the device loses input rather than the controller
         * raising HSE).
         *
         * No EP1 halt clear here (fix5): the old unconditional halt
         * clear failed 4/4 in the deploy-fix4 boots (3 status-IN
         * werrs, 1 SETUP hang - the hang's heal-retry was the HSE)
         * always right after successful string reads. The STALL case
         * it was for is served on demand: kusb_intr_poll issues it
         * when the first interrupt IN actually errors. */
        if (ke_clear_tt_buffer(&g_devs[d->parent], d->addr) == 0)
            d->tt_suspect = 0;
    }

    /* hub: expand its ports (recursion capped at KEHUB_MAX_DEPTH) */
    if (d->dev_class == 0x09) {
        d->is_hub = 1;
        if (dev_depth(d) < KEHUB_MAX_DEPTH)
            enumerate_hub_ports((int)(d - g_devs), ctrl_idx);
    }

    /* interrupt qH: EP from the config descriptor, DTC off (the
     * controller maintains the toggle). Initialized but NOT linked
     * into the periodic schedule: the real ICH's periodic walker
     * caches a split queue head's idle state at first fetch (keyed
     * by qH PA) and never re-reads a later in-place arm on that PA
     * - a qH linked parked at boot was frozen through 60 s of armed
     * polls while a fresh PA delivered immediately (see
     * ke_intr_arm). kusb_intr_poll joins it armed on first use, and
     * only then does the periodic schedule come up (Linux links
     * interrupt qHs only with a queued URB). Hubs keep theirs out:
     * M2 re-polls hub port status on demand instead of port-change
     * notifications. */
    if (d->has_intr && d->intr_maxp && !d->is_hub) {
        d->intr_live   = 0;
        d->intr_walked = 0;
        qh_init((kehci_qh_t *)(uintptr_t)d->iqh_pa, d->addr,
                d->intr_ep & 0x7f, port, hubaddr, d->speed,
                d->intr_maxp, 0, d->iqtd_pa);
    }

    return 1;

fail:
    /* take the qH(s) back out of the schedule; the pages stay
     * allocated (the controller may still hold a cached queue) */
    if (d->in_async) {
        ke_async_remove(c, qh);
        d->in_async = 0;
    }
    return 0;
}

/* Scan every root port of one controller. A hub on a root port expands
 * through enumerate_hub_ports. Stops early if the controller goes down
 * mid-scan (a bad device raising an HSE) - kusb_scan handles recovery.
 *
 * Port numbers are per-controller (a "port0" on ehci0 is a different
 * connector than "port0" on ehci1), so device slots match on
 * (ctrl, port). Only root-direct devices match a root port; behind-hub
 * devices hang off their hub's slot and are released with it (one-level
 * cascade - a hub that vanishes takes its children with it). A rescan
 * does not re-poll hub ports: devices behind a hub enumerate once, at
 * boot or first scan (M2 simplicity - hot-unplug behind a hub is not
 * detected). */
static void ke_scan_ctrl(int ci)
{
    kehci_ctrl_t *c = &g_c[ci];

    for (int p = 0; p < c->nports; p++) {
        volatile uint8_t *ps = c->opreg + O_PORTSC(p);

        if (kehc_halted(ci))
            break;              /* controller down: no point scanning on */

        if (!(ke_rd(ps) & PORT_CONNECT)) {
            /* disconnect: full teardown (2026-12-17, hot-plug
             * milestone): ring removal + pool quarantine + slot
             * release (a hub takes its children with it). The old
             * code released the slot WITHOUT the pool slots, leaking
             * them until a controller-reset thaw. */
            for (int i = 0; i < KUSB_MAX_DEVS; i++)
                if (g_devs[i].in_use && g_devs[i].parent < 0 &&
                    g_devs[i].ctrl == ci && g_devs[i].port == p)
                    kehp_teardown(&g_devs[i]);
            continue;
        }
        /* a live device on this port stays untouched: port reset
         * would drop it back to address 0/unconfigured and force a
         * re-enumerate */
        int live = 0;
        for (int i = 0; i < KUSB_MAX_DEVS; i++)
            if (g_devs[i].in_use && g_devs[i].parent < 0 &&
                g_devs[i].ctrl == ci && g_devs[i].port == p)
                live = 1;
        if (live)
            continue;

        if (!ke_port_up(c, p))
            continue;

        kusb_dev_t *d = dev_free_slot();

        if (!d) {
            kprintf("usb: ehci%d port%d: no device slot\n", ci, p);
            continue;
        }
        ke_memset((uint8_t *)d, 0, sizeof(*d));
        if (enumerate_dev(d, ci, p, -1, 0, 2)) {
            kprintf("usb: ehci%d port%d: %04x:%04x %s%s%s "
                    "ep0=%u intr=%s\n",
                    ci, p, d->vid, d->pid,
                    d->product[0] ? d->product : "(no name)",
                    d->is_keyboard ? " kbd" : "",
                    d->is_mouse ? " mouse" : "",
                    d->ep0_maxp,
                    d->has_intr ? "yes" : "no");
        }
    }
}

/* Scan every port of every controller, with HSE recovery: if a device
 * takes a controller down mid-scan, reset + re-init it and rescan,
 * looping until the controller scans clean (observed on the i5-2400:
 * two different ports HSE on one boot - the ADATA flash on the first
 * sweep, the mouse on the recovery rescan - so one recovery per scan
 * call was not enough). The budget is per-controller and boot-sticky,
 * and no loop risk: a port that HSEs is marked bad and never
 * re-probed, so each pass can consume the budget at most once. A
 * still-broken controller is left as found (the next kusb_scan tries
 * again within the same budget). The fatal port is marked bad and
 * skipped on the rescan, so the healthy neighbours on the same
 * controller still enumerate. */
int kusb_scan(void)
{
    if (!g_nc)
        return 0;

    for (int ci = 0; ci < g_nc; ci++) {
        for (int pass = 0; pass < 4; pass++) {
            ke_scan_ctrl(ci);
            int pool = g_c[ci].pool_exhausted;
            g_c[ci].pool_exhausted = 0;
            if (!(kehc_halted(ci) || g_c[ci].recover_pending || pool))
                break;              /* scanned clean */
            if (g_recovers[ci] >= 4)
                break;              /* boot budget spent: leave it */
            g_c[ci].recover_pending = 0;
            g_recovers[ci]++;
            /* both reasons need the same medicine: a controller reset
             * (kehc_recover's HCRESET thaws the quarantine, its
             * re-enum re-runs the attach) - the pool case just has no
             * HSE bit to trigger it, which is what left a churned pool
             * un-reclaimable short of a reboot before the flag */
            kprintf("usb: ehci%d: %s (pass %d)\n", ci,
                    pool ? "pool exhausted - reclaiming via controller "
                         "reset" : "HSE - recovering",
                    pass + 1);
            ke_ctrl_free_devs(ci);
            if (kehc_recover(ci))
                continue;           /* rescan the same controller */
            kprintf("usb: ehci%d: recovery failed\n", ci);
            break;
        }
    }
    return kusb_dev_count();
}

/* `usb hse [n] [addr]`: attempt a host system error on controller n
 * (default 0, address 0xF0000000, board-verified on the i5-2400) by
 * poisoning the first live qH's next-qTD pointer with an invalid PA
 * and ringing the doorbell. On hardware that master-aborts the bad
 * fetch (the ICH: a bad pointer in a followed position aborts -
 * runs 6-20) the walker's qTD fetch aborts, HSE latches and RUN
 * clears: a deterministic HSE for testing the recovery paths
 * (the poller's auto-recovery, kusb_hp_poll, and the scan's bounded
 * budget) without hardware luck. QEMU 10.2.1 CANNOT fault this way:
 * its get_dwords ignores the DMA return value (verified in the 10.2.1
 * source - the only HSE raises are the `!ehci->as` guards), so the
 * fetch zero-fills and the trigger "misses" there; `usb recover` is
 * the synthetic equivalent for the gate. The poisoned pointer sits on
 * a slot the recovery's controller reset + ke_ctrl_free_devs frees
 * and the thaw re-issues, so nothing outlives it; a halted controller
 * never walks it, and the fetch itself DMA-reads nothing (it aborts
 * on the qTD's own fetch). */
int kusb_hse_test(int ci, uint32_t bad_pa)
{
    kehci_qh_t *qh;
    uint32_t sts;
    uint64_t t0;

    if (ci < 0 || ci >= g_nc)
        ci = 0;
    if (!g_nc)
        return -1;
    kehci_ctrl_t *c = &g_c[ci];
    if (!bad_pa)
        bad_pa = 0xF0000000u;

    if (!c->qlen) {
        kprintf("usb: hse test: ehci%d has no live qH to poison - run "
                "'usb' first\n", ci);
        return -1;
    }
    qh = c->qlist[0];
    kprintf("usb: hse test: ehci%d poisoning qh %016llx next_qtd -> "
            "0x%08x\n", ci,
            (unsigned long long)(uintptr_t)qh, bad_pa);
    /* EVEN: the walker's validity check is bit 0 of the pointer
     * (QEMU NLPTR_TBIT, the spec's T-bit) - an odd value is a
     * LIST_END-like terminator and is SKIPPED (0xdeadbeef missed
     * the fetch on the gate for exactly this reason). The default
     * 0xF0000000 is BOARD-VERIFIED (2026-12-17, i5-2400/ICH7,
     * 16 GiB): the preloader `map` puts the top of the low RAM at
     * 0xC7B4B000, and the 3.75 GiB boundary sits unmapped inside
     * the 32-bit MMIO hole - the qTD fetch master-aborts and HSE
     * latches (sts 0x9019 / 0x901d, HSE+HALT, on both controllers).
     * It is a heuristic for THIS board's hole, not a proof for
     * others - pass an explicit addr elsewhere and scan the hole
     * (the preloader `map` gives the top of the low RAM). Misses
     * observed on this board: 0xC7B50000 (the RAM-top sliver is
     * owned), 0x1 (the IVT is RAM - reads fine). The PCI-config
     * window (0xFFFE0000-0xFFFFFFFF) is NOT a hole either: a
     * master read there decodes as a config access and RETURNS
     * DATA, no abort. A RAM address is the dangerous one - the
     * fetch succeeds and hands the walker a garbage qTD (a random
     * DMA, not an HSE); the old 0xDEADBEE0 default was exactly that
     * on this 16 GiB board. (QEMU 10.2.1 CANNOT fault any address -
     * its get_dwords ignores the DMA return value, the only HSE
     * raises are the `!ehci->as` guards - so the trigger "misses"
     * there by design; `usb recover` is the gate's synthetic
     * twin.) */
    qh->next_qtd = bad_pa;
    ke_dma_flush(qh, sizeof(*qh));
    /* Ring IAAD RAW, not via ke_doorbell: the doorbell's
     * ke_repair_idle_overlays re-parks every idle overlay's
     * next_qtd to its parked qTD before the ring - it would repair
     * the poison (it is built for exactly this corruption: the ICH's
     * LIST_END-poisoned idle overlays). The raw ring lets the
     * walker fetch the bad pointer: the ICH master-aborts (run-12
     * family) and QEMU's get_dwords fails -> HSE + RUN clear. The
     * doorbell's own HSE dump (hse_seen) then fires on the NEXT
     * doorbell - the first control of the recovery's pass-0 sweep -
     * the same sequence a real HSE leaves behind. */
    ke_wr(c->opreg + O_USBCMD,
          ke_rd(c->opreg + O_USBCMD) | USBCMD_IAAD);
    t0 = ktime_us();
    for (;;) {
        sts = ke_rd(c->opreg + O_USBSTS);
        if ((sts & USBSTS_HSE) || (ktime_us() - t0 > 500000))
            break;
        ktime_mdelay(1000);
    }
    if (sts & USBSTS_HSE) {
        kprintf("usb: hse test: ehci%d sts=%08x cmd=%08x "
                "(HSE latched)\n", ci, sts, ke_rd(c->opreg + O_USBCMD));
    } else {
        kprintf("usb: hse test: ehci%d sts=%08x cmd=%08x "
                "(no HSE - trigger missed: this hardware did not abort "
                "the fetch; QEMU 10.2.1 never does - use 'usb recover' "
                "there)\n", ci, sts, ke_rd(c->opreg + O_USBCMD));
    }
    return (sts & USBSTS_HSE) ? 0 : -1;
}

/* `usb recover [n]`: SYNTHETIC HSE for hardware where `usb hse`
 * cannot fault the fetch (QEMU 10.2.1 - get_dwords ignores the DMA
 * return value, so the poisoned qTD reads zero instead of aborting).
 * Sets the SAME condition the poller's auto-recovery checks
 * (recover_pending - the flag a mid-sweep HSE raises for kusb_scan)
 * so the NEXT idle tick runs the poller's path: "HSE - auto-recovery
 * (poller)" + kusb_scan's bounded recover+rescan (budget g_recovers
 * shared with manual scans). The board uses `usb hse` for the real
 * path; this is the gate's trigger for the same poller code. */
int kusb_force_recover(int ci)
{
    if (ci < 0 || ci >= g_nc)
        ci = 0;
    if (!g_nc)
        return -1;
    g_c[ci].recover_pending = 1;
    kprintf("usb: ehci%d: recovery forced - poller runs auto-recovery\n",
            ci);
    return 0;
}

int kusb_dev_count(void)
{
    int n = 0;

    for (int i = 0; i < KUSB_MAX_DEVS; i++)
        if (g_devs[i].in_use)
            n++;
    return n;
}

kusb_dev_t *kusb_dev_at(int i)
{
    int n = 0;

    for (int j = 0; j < KUSB_MAX_DEVS; j++) {
        if (!g_devs[j].in_use)
            continue;
        if (n == i)
            return &g_devs[j];
        n++;
    }
    return 0;
}

/* Diagnostic: dump every device slot (used or not) so a vanished
 * device is visible with its exact state instead of inferred. */
void kusb_devdump(void)
{
    for (int i = 0; i < KUSB_MAX_DEVS; i++) {
        kusb_dev_t *d = &g_devs[i];

        kprintf("usb dev[%d]: use=%d ctrl=%d port=%d parent=%d hub=%d "
                "hubaddr=%d addr=%d speed=%d %04x:%04x ep0=%u devcls=%d "
                "intr=%d ep=%02x maxp=%u intv=%d kbd=%d mse=%d\n",
                i, d->in_use, d->ctrl, d->port, d->parent, d->is_hub,
                d->hubaddr, d->addr, d->speed, d->vid, d->pid,
                d->ep0_maxp, d->dev_class, d->has_intr, d->intr_ep,
                d->intr_maxp, d->intr_interval, d->is_keyboard,
                d->is_mouse);
        kprintf("usb dev[%d]:   cqh=%08x cqtd=%08x iqh=%08x iqtd=%08x "
                "rpt=%08x async=%d live=%d walked=%d name=%s\n",
                i, (uint32_t)d->cqh_pa, (uint32_t)d->cqtd_pa,
                (uint32_t)d->iqh_pa, (uint32_t)d->iqtd_pa,
                (uint32_t)d->rpt_pa, d->in_async, d->intr_live,
                d->intr_walked, d->product);
    }
}

/* ---- hot-plug (2026-12-17) ---- */

/* Unplug teardown: remove the device's queue heads from the
 * schedules (periodic ring, async list), quarantine all five wire
 * slots, and release the device slot (a hub takes its children with
 * it). The slots are QUARANTINED, not handed back: the ICH's PA-keyed
 * cache may still hold the queues - a freed-then-reused slot under a
 * dangling cache entry is exactly the aliasing the pool exists to
 * prevent (ke_pool_thaw releases them at the next controller reset).
 * Supersedes the raw in_use=0 slot release in ke_scan_ctrl's
 * disconnect branch, which leaked the slots (the README's deferred
 * "pool slots are not freed on disconnect" lands here). */
static void kehp_teardown(kusb_dev_t *d)
{
    kehci_ctrl_t *c = &g_c[d->ctrl];
    int slot = (int)(d - g_devs);
    int i;

    for (i = 0; i < KUSB_MAX_DEVS; i++) {
        kusb_dev_t *e = &g_devs[i];

        if (i != slot && e->in_use && e->parent == slot)
            kehp_teardown(e);          /* a hub takes its children */
    }
    /* Kill the in-flight transfer on the port BEFORE touching the
     * schedules (issue (a) - the re-plug-attach HSEs, 2026-12-17
     * stress session): a device yanked mid-split leaves a
     * NAK-retrying split parked ACTIVE well past
     * ke_periodic_rebuild's 4 ms spec-4.6 grace window, and the
     * rebuild's halt (USBCMD 0) with a live split is the suspected
     * escalation - both observed HSEs followed an unplug whose port
     * then ran the attach recipe, while the boot sweep (quiet ports,
     * same recipe) never HSEs. A port reset on the now-EMPTY port
     * clears the hub's port state machine and errors the split
     * cleanly; the bounded wait below lets the qTD die before the
     * schedule change. Root-direct devices (the QEMU gate path)
     * have no hub port: their in-flight transfers are plain qTDs
     * that complete on their own, and the wait still covers them. */
    if (d->parent >= 0 && g_devs[d->parent].in_use)
        hub_port_reset(&g_devs[d->parent], d->port + 1);
    if (d->intr_live) {
        kehci_qtd_t *iqtd = (kehci_qtd_t *)(uintptr_t)d->iqtd_pa;
        int w = ke_qtd_wait(iqtd, 500000);
        int in_ring = 0;

        if (w == -2) {
            kprintf("usb: unplug: ehci%d %s%d: qtd still active after "
                    "500 ms - parked\n", d->ctrl,
                    d->parent < 0 ? "port" : "hubport", d->port);
            ke_qtd_park(iqtd);
        }
        for (i = 0; i < c->plen; i++)
            if (c->plist[i] == (kehci_qh_t *)(uintptr_t)d->iqh_pa) {
                in_ring = 1;
                break;
            }
        if (in_ring) {
            for (int j = i; j + 1 < c->plen; j++)
                c->plist[j] = c->plist[j + 1];
            c->plen--;
            ke_periodic_rebuild(c, 1);  /* relink + PSE re-start (or
                                           off when the ring emptied) */
        }
        d->intr_live = 0;
    }
    if (d->in_async) {
        ke_async_remove(c, (kehci_qh_t *)(uintptr_t)d->cqh_pa);
        d->in_async = 0;
    }
    ke_pool_free(d->cqh_pa);
    ke_pool_free(d->cqtd_pa);
    ke_pool_free(d->iqh_pa);
    ke_pool_free(d->iqtd_pa);
    ke_pool_free(d->rpt_pa);
    kprintf("usb: unplug: ehci%d %s%d (%04x:%04x): ring removed, "
            "5 pool slots quarantined\n",
            d->ctrl, d->parent < 0 ? "port" : "hubport", d->port,
            d->vid, d->pid);
    ke_memset((uint8_t *)d, 0, sizeof(*d));
}

void kusb_hp_poll(void)
{
    if (!kusb_alive())
        return;

    for (int ci = 0; ci < KEHCI_MAX_CTRL; ci++) {
        kehci_ctrl_t *c = &g_c[ci];

        if (!c->opreg)
            continue;
        /* HSE (or a mid-sweep HSE whose bit already cleared): the
         * controller is down and every port read from now on is
         * garbage - the old code skipped it, which left the poller
         * BLIND until a human typed `usb` (board, 2026-12-17: a
         * re-plug HSE'd mid-attach and the mouse sat undetected
         * until the next manual scan). Auto-recovery runs the SAME
         * proven path `usb` runs - kusb_scan's bounded
         * recover+rescan (kehc_recover + ke_ctrl_free_devs, budget
         * g_recovers shared with manual scans, boot-sticky) - from
         * the idle loop, which is exactly the shell context a scan
         * needs. One trigger per episode (hp_halted 0->1); a
         * still-flapping port then consumes the shared budget and
         * eventually parks here with a one-time warning instead of
         * looping controller resets. */
        if (kehc_halted(ci) || c->recover_pending) {
            if (!c->hp_halted) {
                c->hp_halted = 1;
                if (g_recovers[ci] >= 4)
                    kprintf("usb: ehci%d: HSE - recovery budget spent "
                            "(4/boot, shared with 'usb') - reboot\n",
                            ci);
                else {
                    kprintf("usb: ehci%d: HSE - auto-recovery "
                            "(poller)\n", ci);
                    kusb_scan();
                }
            }
            continue;
        }
        c->hp_halted = 0;
        for (int p = 0; p < c->nports; p++) {
            volatile uint8_t *ps = c->opreg + O_PORTSC(p);
            uint32_t sc = ke_rd(ps);
            int i;

            if (!(sc & PORT_CSC))
                continue;              /* no change since the last ack */
            for (i = 0; i < KUSB_MAX_DEVS; i++)
                if (g_devs[i].in_use && g_devs[i].parent < 0 &&
                    g_devs[i].ctrl == ci && g_devs[i].port == p)
                    break;
            int live = (i < KUSB_MAX_DEVS);
            int conn = !!(sc & PORT_CONNECT);

            if (conn && !live) {
                /* plug: debounce (a real pull-up stays, a bounce
                 * drops), re-verify, then the scan's own recipe
                 * (reset + power + PED, then enumerate) */
                ktime_mdelay(200000);
                sc = ke_rd(ps);
                if (!(sc & PORT_CONNECT)) {
                    ke_wr(ps, sc | PORT_RWC);
                    continue;          /* false plug */
                }
                kprintf("usb: hotplug: ehci%d port%d: connected - "
                        "enumerating\n", ci, p);
                if (!ke_port_up(c, p))
                    continue;
                kusb_dev_t *d = dev_free_slot();

                if (!d) {
                    kprintf("usb: hotplug: no device slot for ehci%d "
                            "port%d\n", ci, p);
                    ke_wr(ps, ke_rd(ps) | PORT_RWC);
                    continue;
                }
                ke_memset((uint8_t *)d, 0, sizeof(*d));
                if (enumerate_dev(d, ci, p, -1, 0, 2))
                    kprintf("usb: hotplug: ehci%d port%d: %04x:%04x "
                            "%s%s%s%s\n",
                            ci, p, d->vid, d->pid,
                            d->product[0] ? d->product : "(no name)",
                            d->is_keyboard ? " kbd" : "",
                            d->is_mouse ? " mouse" : "",
                            d->is_hub ? " hub" : "");
            } else if (!conn && live) {
                kprintf("usb: hotplug: ehci%d port%d: disconnected - "
                        "teardown\n", ci, p);
                kehp_teardown(&g_devs[i]);
            }
            /* ack with a FRESH read: on the attach path ke_port_up
             * (and enumeration) have rewritten PORTSC since sc was
             * taken - writing the stale value back would clear the
             * PED bit the reset just set (port disable on a real
             * ICH; QEMU does not model the traffic loss) */
            ke_wr(ps, ke_rd(ps) | PORT_RWC);
        }
    }

    /* HUB ports: on this board every physical connector sits behind
     * the internal rate-matching hubs (the root ports only ever see
     * the hubs themselves), so the PORTSC loop above can never see a
     * real plug. One GetPortStatus per port per hub per second; a
     * quiet hub costs its port count in small INs and nothing else.
     * Note: the change word is NOT cleared by this read (USB 2.0
     * 11.24.2.7.2 - only ClearPortFeature or a hub reset clears it),
     * so the latch goes stale after a port's first event and the
     * chg early-out filter stops filtering on that port. That is
     * intentional and safe: the real gate is the state compare
     * (conn vs live) below, which is self-stabilising (after an
     * attach, live>=0 makes every later conn+chg poll a no-op;
     * after a teardown, live<0 makes every later !conn+chg poll a
     * no-op) - a sub-second bounce lands as conn-back-to-old-value +
     * live, which is verified and dropped. The spec's
     * ClearPortFeature(C_PORT_CONNECTION) ack is deliberately NOT
     * issued (events are rare, and every such control 0x42s its
     * status ZLP on this TT - the data stage still lands, but the
     * extra traffic buys nothing the state compare doesn't give).
     * A device that stays CONNECTED but never enumerates (a
     * permanently broken device) is retried once per second; a
     * failed attempt that got past dev_alloc burns its 5 pool slots
     * (the pages stay allocated - the ICH's PA-keyed qH cache). The
     * 2026-12-17 churn soak proved the end state: after ~13 fast
     * unplug/replug cycles (each teardown quarantines 5 more slots
     * that only a controller reset thaws) the pool runs out, and a
     * connected device then can never enumerate - the "no DMA pages"
     * storm. Both ends are now handled: on a pool-exhausted attach
     * failure the port is PARKED (hub->hp_poolblock, one print, no
     * 1/s storm - it retries on a real disconnect/connect edge) and
     * a manual `usb` sees pool_exhausted and spends the shared
     * 4/boot budget on the controller reset that thaws the pool
     * (ke_pool_thaw also clears the block bits, so the parked port
     * re-enumerates right after). Hubs come from g_devs, so a hub
     * is pollable only after it is enumerated (the first `usb`) -
     * the boot sequence stays exactly as the scan left it. */
    for (int i = 0; i < KUSB_MAX_DEVS; i++) {
        kusb_dev_t *hub = &g_devs[i];
        int h;

        if (!hub->in_use || !hub->is_hub || !hub->hub_nports)
            continue;
        if (kehc_halted(hub->ctrl))
            continue;
        for (h = 0; h < (int)hub->hub_nports; h++) {
            uint8_t ps4[4];
            int live = -1;
            int j;

            if (ke_bad_is(hub->ctrl, h))
                continue;
            if (kusb_ctrl(hub, 0xA3, 0x00, 0, (uint16_t)(h + 1), 4,
                          ps4, 50000))
                continue;              /* not answering: retry next second;
                                         * a pending change stays latched */
            uint16_t st = (uint16_t)(ps4[0] | (ps4[1] << 8));
            uint16_t chg = (uint16_t)(ps4[2] | (ps4[3] << 8));

            if (!(chg & HUB_CHG_CONNECT))
                continue;
            for (j = 0; j < KUSB_MAX_DEVS; j++)
                if (g_devs[j].in_use && g_devs[j].parent == i &&
                    g_devs[j].port == h) {
                    live = j;
                    break;
                }
            /* the port no longer has a device: a previously blocked
             * (pool-exhausted) port is free to retry on the next plug */
            if (!(st & HUB_PS_CONNECTION))
                hub->hp_poolblock &= ~(uint16_t)(1u << h);
            if (st & HUB_PS_CONNECTION) {
                if (live >= 0)
                    continue;          /* bounce: state back to the old
                                         * value - the read above already
                                         * cleared the latch */
                if (hub->hp_poolblock & (uint16_t)(1u << h))
                    continue;          /* the pool ran out here last time:
                                         * stay quiet (no 1/s retry storm)
                                         * until a disconnect clears it, or a
                                         * controller reset (manual `usb`)
                                         * thaws the pool and the bits */
                /* plug: debounce (a real pull-up stays, a bounce
                 * drops), re-verify, then the boot sweep's own
                 * per-port recipe (power + reset + enumerate) */
                ktime_mdelay(200000);
                if (kusb_ctrl(hub, 0xA3, 0x00, 0, (uint16_t)(h + 1),
                              4, ps4, 50000))
                    continue;
                if (!(ps4[0] & HUB_PS_CONNECTION))
                    continue;          /* false plug */
                kprintf("usb: hotplug: ehci%d hubport%d: connected - "
                        "enumerating\n", hub->ctrl, h);
                int arc = kehub_port_attach(i, h);

                if (arc == 3) {
                    hub->hp_poolblock |= (uint16_t)(1u << h);
                    kprintf("usb: hotplug: ehci%d hubport%d: pool exhausted "
                            "- port parked ('usb' reclaims it via a "
                            "controller reset, or reboot; unplug/re-plug "
                            "retries)\n", hub->ctrl, h);
                }
            } else if (live >= 0) {
                kprintf("usb: hotplug: ehci%d hubport%d: disconnected - "
                        "teardown\n", hub->ctrl, h);
                kehp_teardown(&g_devs[live]);
            }
        }
    }
}