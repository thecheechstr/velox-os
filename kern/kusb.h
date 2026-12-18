#pragma once
#include <stdint.h>

/*
 * Velox v1.0 kernel - USB (M2.3).
 *
 * EHCI host controller + HID devices, polled end to end (no interrupts,
 * matching the rest of the M2 kernel): the shell arms an interrupt-endpoint
 * qTD, the host controller retries it (NAK included) until the device has a
 * report, and the kernel decodes USB HID boot-protocol reports.
 *
 * Scope: root-hub-direct devices plus hub recursion (the i5-2400 board
 * wires ALL its USB connectors through internal Intel rate-matching
 * hubs - 8087:0024 - one per EHCI controller, so hub support is what
 * makes the rear ports visible; up to two hub levels). A device behind
 * a hub gets split transactions when it is full/low speed: its qH
 * carries the speed field and the EPCAP hub-address/port fields so the
 * controller routes through the hub's integrated TT. No isochronous.
 * Control/bulk transfers run through the async schedule; interrupt EPs
 * run through the periodic schedule (frame list, M2.4): the real
 * i5-2400 ICH's async walker silently skips interrupt qHs, and a
 * non-zero S-mask marks a qH as interrupt on either schedule - with
 * spec 4.10.3's qHTransactionCounter (loaded from Mult, mandatory for
 * interrupt qHs) exiting the state when zero, interrupt qHs must carry
 * MULT >= 1 (QEMU masks the violation by defaulting a zero Mult to 4,
 * so the gate cannot catch it).
 * Every EHCI controller on the system is bound (this board splits its
 * rear I/O across two of them); each gets its own frame list and async
 * schedule, and devices are tagged with their controller. The QEMU
 * gate's EHCI model was verified against this design point by point
 * (device routing by qH address, PED set by the controller on reset
 * release, NAK retry without blocking the schedule walk, state-based
 * HID reports that NAK while idle); QEMU emulates no hubs, so the hub
 * path is verified on the real machine only.
 */

#define KUSB_MAX_DEVS 8

/* The first periodic split IN after every PSE start misfires on the
 * i5-2400 ICH (2026-12-17, fresh boots): the kbd xacterr'd on one
 * boot and 0x42-halted (complete-split posted, no error bits) on the
 * next; the mouse dberr'd and sat ACTIVE. Every IN after the
 * misfire delivered (18/18 across two poll windows) - the HC/TT
 * split pipeline warms up over the first frame. Failures inside this
 * window are plain re-arms: no EP1 clear, no tt_suspect, no control
 * traffic into the TT (that traffic was the old code's fatal step -
 * the clear's own status IN 0x42s, it sets tt_suspect, and the device
 * starves forever). */
#define KUSB_INTR_WARMUP 4

typedef struct {
    int      in_use;
    int      ctrl;             /* EHCI controller index (g_c[] in kehci.c) */
    int      port;             /* root port index (root-direct) or hub port
                                * index (behind a hub), both 0-based */
    int      parent;           /* -1 = root-direct; else the g_devs slot of
                                * the hub this device sits behind */
    int      is_hub;           /* bDeviceClass 0x09: enumerate its ports */
    uint8_t  hub_nports;       /* bNbrPorts of a hub device (0 otherwise):
                                 * the hot-plug poller's port range */
    uint8_t  hubaddr;          /* parent hub's USB address (0 root-direct) */
    uint8_t  addr;             /* assigned USB address */
    uint8_t  speed;            /* 0 full, 1 low, 2 high (qH convention;
                                * root-direct devices assume high) */
    uint16_t vid, pid;
    char     product[32];      /* iProduct string, "" when absent */
    uint8_t  ep0_maxp;
    uint8_t  dev_class;
    /* interrupt-IN endpoint located through the configuration descriptor */
    int      has_intr;
    uint8_t  intr_ep;          /* bEndpointAddress (bit 7 = IN) */
    uint16_t intr_maxp;
    uint8_t  intr_interval;
    int      is_keyboard;
    int      is_mouse;
    /* DMA structures: one page each (phys == VA, identity paging) */
    uint64_t cqh_pa, cqtd_pa;  /* control queue head + its qTD   */
    uint64_t iqh_pa, iqtd_pa;  /* interrupt queue head + its qTD */
    uint64_t rpt_pa;           /* interrupt report buffer        */
    uint8_t *cqh, *cqtd;
    uint8_t *iqh, *iqtd;
    uint8_t *rpt;
    int      in_async;         /* control qH linked in the async list */
    int      intr_live;        /* interrupt qH currently in the periodic
                                * schedule (kusb_intr_poll manages it) */
    int      intr_walked;      /* the qH page has ever been in the
                                * schedule: it must never be re-added
                                * (this ICH's periodic walker caches a
                                * split qH's idle state at first fetch
                                * keyed by PA and never re-reads a
                                * later in-place arm - re-adds use a
                                * fresh page) */
    int      tt_suspect;       /* the parent hub's TT (or the hub's own
                                 * control pipe) is suspected broken: set
                                 * when the hub does not even process the
                                 * heal's ClearTTBuffer, or when the
                                 * on-demand EP1 halt clear (kusb_intr_
                                 * poll) fails. Feeding a failing TT more
                                 * split transfers is what converts a
                                 * werr into an HSE: a SETUP start-split
                                 * is posted, the complete-split never
                                 * arrives, the qTD sits ACTIVE in the
                                 * ring across the frame boundary and the
                                 * ICH halts the whole controller (2026-12-
                                 * 16, kb216 iProduct STALL on the single-
                                 * TT root hub; deploy-fix4 pass 0: the
                                 * fatal transfer was always a heal's extra
                                 * split transfer - halt clear or retry -
                                 * into the TT). While set, kusb_ctrl()
                                 * skips its heal and kusb_intr_poll()
                                 * refuses to arm the split IN. Cleared by
                                 * a SUCCESSFUL split control transfer
                                 * (the TT posted a complete-split - it
                                 * self-recovers in milliseconds when
                                 * starved; the iProduct@LANGID read a few
                                 * transfers after the storm succeeded on
                                 * every boot), by a successful ClearTT-
                                 * Buffer in enumerate_dev's finalize, or
                                 * by a fresh enumeration. */
    int      intr_halt_done;   /* one on-demand EP1 halt clear has already
                                 * run for the current error episode
                                 * (kusb_intr_poll, rc == -1). Prevents a
                                 * persistently failing clear from being
                                 * re-issued on every poll - that would
                                 * feed the suspect TT once per poll. A
                                 * clean report ends the episode. */
    int      intr_warm;        /* consecutive split-IN failures since the
                                  * last clean report (see
                                  * KUSB_INTR_WARMUP). The first
                                  * post-PSE-start IN misfires on this
                                  * ICH; failures inside the window are
                                  * plain re-arms. The clear path runs
                                  * only past the window, and then
                                  * verifies the halt state with
                                  * GET_STATUS instead of trusting the
                                  * clear's rc (this ICH drops the clear's
                                  * status ZLP - 0x42 writeback). A clean
                                  * report and a fresh enumeration reset
                                  * it. */
    uint16_t hp_poolblock;    /* hub ports (bitmask, 0-based) whose
                                 attach FAILED on pool exhaustion: the
                                 poller stops the 1/s retry storm and
                                 retries only on a real disconnect/
                                 connect edge, or after ke_pool_thaw
                                 (a controller reset) clears the bits */
} kusb_dev_t;

/* Bring the EHCI controller up (idempotent); 1 when a controller runs. */
int  kusb_init(void);
int  kusb_alive(void);

/* Reset + enumerate every connected port; returns the device count.
 * Devices that vanished keep their slots (pages are not reclaimed -
 * M2 simplicity, noted at the free site). */
int  kusb_scan(void);

/* `usb hse [n] [addr]`: host-system-error trigger (bad qTD fetch on
 * controller n, default addr 0xF0000000 - board-verified unmapped
 * gap in the i5-2400's 32-bit MMIO hole; pass an explicit addr on
 * other hardware) for testing the
 * paths - the poller's auto-recovery and the scan's bounded budget -
 * without hardware luck. 0 when HSE latched. QEMU 10.2.1 can never
 * latch it (get_dwords ignores DMA errors) - use kusb_force_recover
 * there. See kusb_hse_test in kehci.c. */
int  kusb_hse_test(int ci, uint32_t bad_pa);

/* `usb recover [n]`: SYNTHETIC HSE - sets the same condition the
 * poller's auto-recovery checks (recover_pending, the flag a
 * mid-sweep HSE raises) so the next idle tick runs kusb_scan's
 * bounded recover+rescan. The gate's trigger for the poller path on
 * QEMU 10.2.1, where `usb hse` cannot fault the fetch. */
int  kusb_force_recover(int ci);

/* Hot-plug poll (2026-12-17): detect port attach/detach WITHOUT a
 * manual `usb` rescan - called from the shell idle loop at ~1 Hz
 * (kshell_run, ktime-throttled). Shell context is the only context
 * the USB stack is safe in (single-threaded, shared control pages,
 * bounded spin waits), and the shell loop is the kernel's "between
 * work" state (kcon_getc is non-blocking, the loop spins idle);
 * detection is deferred across a long-running command (no scheduler
 * yet - M3). That is the M2 definition of "any time". Root ports are
 * PORTSC MMIO (no wire traffic); hub ports are one GetPortStatus per
 * port (the change word's C bit latches the event, the read clears
 * it). A LIVE device's port is never reset (port reset drops it to
 * address 0 / unconfigured): attach = debounce + reset + enumerate
 * (the scan's own recipe), detach = ring removal + pool quarantine.
 */
void kusb_hp_poll(void);
int  kusb_dev_count(void);
kusb_dev_t *kusb_dev_at(int i);
void kusb_devdump(void);

/* One control transfer over ep0. rt = bmRequestType (bit 7: 1 = IN
 * direction), req = bRequest. buf/len: data stage (len 0 = no data
 * stage). 0 on success. */
int  kusb_ctrl(kusb_dev_t *d, uint8_t rt, uint8_t req, uint16_t value,
               uint16_t index, uint16_t len, uint8_t *buf,
               uint32_t timeout_us);

/* Arm one interrupt-IN read and wait for the report; it lands in
 * d->rpt (d->intr_maxp bytes). Returns bytes delivered (>0), -1 on a
 * wire error, -2 on timeout (device idle: the qTD stays armed and
 * NAK-retrying in the schedule, so the next call just re-arms in
 * place). A report that completed while ANOTHER device was the one
 * being waited on is consumed on the next call, before the re-arm
 * would overwrite it (the qTD token: non-zero inactive = pending
 * report, zeroed = consumed). First use joins the qH to the periodic
 * schedule ALREADY ARMED and probes the overlay: this ICH seeds a
 * DEAD queue-head cache on the first PSE start after a controller
 * reset (the qH is never visited), so a dead seed is retired and the
 * join retries on a fresh page, up to 3 starts (see kehci.c). */
int  kusb_intr_poll(kusb_dev_t *d, uint32_t timeout_us);

/* Diagnostic (real-ICH M2.4): schedule a HS hub's interrupt EP, force a
 * port status change, and report whether the periodic walker delivers
 * the IN report (decisive periodic-walker probe; see kusb_hub_test). */
int  kusb_hub_test(void);

/* Diagnostic (2026-12-17): PSE/split bisection for the fresh-boot input
 * regression - the first periodic split IN xacterrs (the kb216's EP1
 * STALLs after the enumeration's port reset) and the on-demand EP1 halt
 * clear then times out against the still-running periodic feed. Steps:
 * "pre" (state dump + hub liveness), "poff" (spec 4.6 PSE stop + starve),
 * "a" (split control, PSE off), "b" (spec EP1 clear), "b2" (legacy
 * encoding), "t" (token tour: per-request rc + the controller's final
 * qTD token, kbd and mouse, isolating the 0x42 status-IN werr),
 * "pjoin" (join the kbd IN qH), "c" (5x kusb_intr_poll).
 * See the ptest block in kehci.c. */
void kusb_ptest(const char *step);

/* Diagnostic (real-ICH): run the keyboard's interrupt-IN qTD (the `usb
 * poll` path) on its own qH and on a fresh one, decoding any report; the
 * per-phase overlay verdict separates "HC never visits the qH" from
 * "visits + NAKs" from "splits complete". No port reset (it would reset
 * the device address and XACTERR every split). */
int  kusb_ls_test(void);

/* HID boot-protocol decode of one report (khid.c): prints events and
 * drives the framebuffer cursor. len is the report size. */
void khid_handle_report(kusb_dev_t *d, const uint8_t *rpt, uint32_t len);
void khid_cursor_hook(int mode);   /* kgfx cursor-overlay hook (kgfx.h) */