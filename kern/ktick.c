/*
 * Velox v1.0 kernel - tick implementation (see ktick.h).
 *
 * Three handoffs, A/B since 2026-12-17 (v13), settled in v20. The
 * EOI evidence from this board (the standing constraints):
 *   v16: firmware ICW state, no EOI anywhere    -> survives, count
 *        FROZEN at 1 (firmware's mode is MANUAL: the first delivery
 *        set in-service and inhibited the line)
 *   v17: firmware ICW state, EOI from the ISR   -> TRIPLE-FAULT
 *   v12: full ICW re-init (manual), EOI from the ISR -> TRIPLE-FAULT
 *   v18: full ICW re-init (AUTO), no EOI write at all -> TRIPLE-FAULT
 *   v19: firmware ICW state, EOI from the SHELL LOOP -> MEMORY
 *        SCRIBBLE + TRIPLE-FAULT (the in-service EOI is fatal from
 *        ANY context - the SMI/PIC virtualisation, per the
 *        preloader's note, fires on the port write itself)
 * so the complete 8259 rule set: (1) an in-service EOI is fatal
 * from every context (ISR v12/v17, shell v19); (2) the first
 * delivery after a full ICW re-init is fatal (v12, v18 - the
 * re-init poisons delivery); (3) an EOI with NOTHING in service is
 * fine (the v12/v18 write phases, the guarded start-path no-op);
 * (4) delivery under the firmware's own state is fine (v16). Net:
 * the 8259 can deliver AT MOST ONE tick per boot on this board.
 *
 *  - "lapic" (the real-machine ship path, v20): the tick is
 *    delivered by the CPU's local APIC timer - periodic mode, fixed
 *    delivery to vector 0x30 (ktick_init armed ktick_stub on every
 *    vector 0x20-0x7f), EOI by a zero-write to the DEDICATED EOI
 *    register from the ISR (xAPIC MMIO 0x0B0 / x2APIC MSR 0x80B -
 *    lapic_wr; NOT the SVR at 0x0F0, whose zero-write would clear
 *    the software-enable bit). No 8259
 *    involved at all: it bypasses the virtualised I/O ports
 *    entirely (the preloader's note suspects SMI/PIC
 *    virtualisation - the LAPIC is a different surface). Register
 *    access is MODE-TRANSPARENT (lapic_rd/lapic_wr): ktick_init
 *    reads the APIC base MSR (bit 10 = EXTD/x2APIC, bit 11 = EN)
 *    and follows whatever mode the firmware left. OVMF under the
 *    QEMU gate leaves it enabled in xAPIC (MMIO window 0xFEE00000,
 *    which kmmu maps - the UEFI map calls it Reserved, not MMIO);
 *    the x2APIC case (MSRs only) is handled but untested under the
 *    gate. The base MSR is written only to set the global EN in
 *    xAPIC mode when the firmware left it clear - in x2 mode an
 *    EN/EXTD combo write #GPs (SDM 10.12.5), so it is not written
 *    there. Requires a fresh 8259 line (the g_8259_live latch) - it
 *    masks the firmware's live IRQ0.
 *
 *  - "minimal" (kpic_minimal, A/B diagnostic): keep the firmware's
 *    ICW state untouched, flip ONLY the master IMR's IRQ0 bit
 *    (already clear on this board: a tick has been pending since
 *    preloader boot). v16 proved it is the only safe 8259 delivery
 *    state; it is ONE-SHOT (one delivery, frozen, the in-service
 *    latch persists until reboot - no EOI can clear it).
 *
 *  - "icw" (full takeover, kpic_takeover, the QEMU path): mask
 *    all, ICW re-init both chips (master base 0x20, slave 0x28,
 *    cascade, 8086 mode, AUTO EOI - ICW4 0x03), clear a stale
 *    in-service bit, program the PIT, unmask IRQ0 only. Works
 *    under the gate (OVMF leaves the 8259's vector base UNSET, so
 *    without a re-init IRQ0 arrives at vector 0 - the v0.3-v0.6
 *    "spurious #DE", never a divide error, an IRQ0 whose INTA
 *    vector was 0). FATAL on this board: the first delivery after
 *    the re-init triple-faults (v12, v18) - diagnostic only here.
 *
 *  History: the preloader's traps_ticks_enable is byte-identical to
 *  the icw sequence and was NEVER called on this board - it was
 *  disabled for exactly this instability - so "the preloader's
 *  proven recipe" was a misread. The all-gates arming in
 *  ktick_init (0x20-0x7f) makes any delivery land on our gate at
 *  whatever unreadable vector base the firmware left, and the ISR
 *  is COUNTER-ONLY except the LAPIC MMIO EOI (v20).
 *
 *  `tick selftest` (ktick_selftest) delivers the IST1 entry with the
 *    8259A left entirely alone (int $0x20 self-interrupts): it
 *    separates a broken TSS/IST path from a poisoned handoff.
 */
#include <stdint.h>
#include "ktick.h"
#include "kexc.h"
#include "kprintf.h"

extern void ktick_stub(void);     /* IST1 entry stub (kexcasm.S) */

static volatile uint64_t g_count;
static int g_active;
static int g_hz;
static int g_full;             /* handoff-mode display flag: 1 = the
                                  auto-EOI re-init handoff (icw - the
                                  QEMU path; fatal on this board, v12/
                                  v18), 0 = the 8259 IMR-bit handoffs
                                  (minimal/vec - one-shot diagnostics
                                  here). The LAPIC handoff is g_lapic.
                                  The ISR NEVER writes the 8259 (v18:
                                  an EOI write from inside the IRQ0
                                  ISR triple-faults this board - v12
                                  and v17, both EOI-from-ISR; v19
                                  proved the in-service EOI is fatal
                                  from the shell too); the only ISR
                                  device write is the LAPIC MMIO EOI */
static int g_vec;              /* vec handoff: the gate was installed
                                  at this vector (the firmware's own
                                  8259 base) instead of 0x20; 0 = none */
static int g_lapic;            /* 1 = the LAPIC timer handoff (v20):
                                  the tick is delivered by the local
                                  APIC timer (vector 0x30) - the 8259
                                  is not involved. EOI is an MMIO store
                                  (xAPIC) or an MSR write (x2APIC) -
                                  see lapic_rd/lapic_wr */
static int g_lapic_x2;         /* 1 = the CPU is in x2APIC mode (bit 10
                                  of the APIC base MSR - EXTD; note bit
                                  11 is the ENABLE, the order is the
                                  opposite of the intuitive one): the
                                  LAPIC is then accessed via MSRs
                                  0x800+(off>>4), NOT the 0xFEE00000
                                  MMIO window. OVMF under the QEMU gate
                                  AND the real board's OVMF leave it in
                                  xAPIC (x2=0) - the x2 path is a
                                  robustness fallback. v20 never writes
                                  the base MSR in x2 mode (an EN/EXTD
                                  combo write #GPs - SDM 10.12.5) */
static uint64_t g_lapic_base;  /* LAPIC base (0xFEE00000); the MMIO
                                  window in xAPIC mode. 0 with x2 clear
                                  = LAPIC globally disabled, handoff
                                  refused */
static int g_8259_live;        /* a 8259 handoff ran this session.
                                  One-shot latch: on this board the
                                  manual-EOI in-service bit cannot be
                                  cleared safely (an in-service EOI
                                  triple-faults from ANY context -
                                  v17 ISR, v19 shell), so once a 8259
                                  handoff has delivered, nothing else
                                  may use the line this boot */

/* LAPIC register access, mode-transparent (v20): the register LAYOUT
 * is identical in xAPIC and x2APIC - only the access surface differs.
 * The `off` argument is always the xAPIC MMIO offset (0x320 Timer LVT,
 * 0x380 initial count, 0x3E0 divide, 0x0B0 EOI, 0x0F0 SVR, ...); in
 * x2APIC mode the same register is the MSR 0x800 + (off >> 4) (the
 * x2APIC MSR space is compressed 4:1 - e.g. SVR 0x0F0 -> MSR 0x80F,
 * EOI 0x0B0 -> MSR 0x80B, Timer LVT 0x320 -> MSR 0x832). The timer
 * handoff, the off path and the ISR EOI all go through these. */
static uint32_t lapic_rd(uint32_t off)
{
    unsigned lo, hi;

    if (g_lapic_x2) {
        __asm__ volatile ("rdmsr" : "=a" (lo), "=d" (hi)
                          : "c" ((unsigned)(0x800u + (off >> 4))));
        return lo;
    }
    return *(volatile uint32_t *)(g_lapic_base + off);
}

static void lapic_wr(uint32_t off, uint32_t v)
{
    if (g_lapic_x2) {
        __asm__ volatile ("wrmsr"
                          :
                          : "a" (v), "d" ((unsigned)0),
                            "c" ((unsigned)(0x800u + (off >> 4))));
    } else {
        *(volatile uint32_t *)(g_lapic_base + off) = v;
    }
}

/* the lapic handoff may run only if a LAPIC access path exists */
static int lapic_ok(void)
{
    return g_lapic_x2 || g_lapic_base != 0;
}

/* ---- I/O ports (kser.c style) ---- */
static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile ("outb %0, %1" :: "a" (val), "d" (port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t v;

    __asm__ volatile ("inb %1, %0" : "=a" (v) : "d" (port));
    return v;
}

/* Full 8259A takeover - the ship handoff since v18 (see the file
 * header for the why). v12 (the original, manual-EOI variant)
 * triple-faulted on the FIRST tick delivery on the real board with
 * the EOI sent from the ISR; v18 switches ICW4 to AUTO EOI (0x03)
 * and makes the ISR PIC-free, and that is the combination the gate
 * and the board must now both prove. `tick 100` (the default) and
 * `tick 100 icw` both run this path; it is also the only QEMU-safe
 * handoff (OVMF leaves the vector base unset, so without it IRQ0
 * arrives at vector 0 under the gate). */
static void kpic_takeover(void)
{
    outb(0x21, 0xFF);           /* master: mask all lines */
    outb(0xA1, 0xFF);           /* slave:  mask all lines */
    outb(0x20, 0x11);           /* master ICW1: edge, ICW4 follows, cascade */
    outb(0x21, 0x20);           /* master ICW2: vector base 0x20 */
    outb(0x21, 0x04);           /* master ICW3: slave on IRQ2 */
    outb(0x21, 0x03);           /* master ICW4: 8086 mode, AUTO EOI */
    outb(0x21, 0xFF);           /* mask all again (ICW window closed) */
    outb(0xA0, 0x11);           /* slave ICW1 */
    outb(0xA1, 0x28);           /* slave ICW2: vector base 0x28 */
    outb(0xA1, 0x02);           /* slave ICW3: cascaded via IRQ2 */
    outb(0xA1, 0x03);           /* slave ICW4: AUTO EOI */
    outb(0xA1, 0xFF);           /* mask all again */
    outb(0x20, 0x20);           /* master: non-specific EOI (stale ISR;
                                   no-op in auto mode, shell-context
                                   write - proven safe here) */
}

/* Minimal handoff (2026-12-17, DIAGNOSTIC since v18): keep the
 * firmware's ICW state untouched, flip ONLY the master IMR's IRQ0
 * bit. No ICW sequence, no EOI anywhere - the ISR is PIC-free (v18)
 * and the firmware's mode is proven manual (v16: count froze at 1,
 * IRQ0 in-service inhibiting the line). Broken by design on this
 * board; kept for A/B data. PIT writes are proven safe here - the
 * preloader programs 0x43/0x40 on every boot. */
static void kpic_minimal(void)
{
    outb(0x21, (uint8_t)(inb(0x21) & 0xFEu));
}

/* PIT channel 0, mode 3 (square wave - the preloader's proven mode:
 * the 8259's edge trigger qualifies once per full period, so the tick
 * rate is exactly crystal/divisor), binary count. Crystal 1193182.5 Hz. */
static void kpit_rate(int hz)
{
    uint32_t div = 11931825u / (10u * (uint32_t)hz);
    uint8_t lo, hi;

    if (div < 1)
        div = 1;
    if (div > 65535)
        div = 65535;
    lo = (uint8_t)(div & 0xFF);
    hi = (uint8_t)(div >> 8);
    outb(0x43, 0x36);           /* ch0, lo/hi, mode 3, binary */
    outb(0x40, lo);
    outb(0x40, hi);
}

/* ------------------------------------------------------------------ */
void ktick_init(void)
{
    /* the base gate only: inert while IF=0. The IST1 entry
     * (kexcasm.S ktick_stub) is exercised for the first time by
     * `tick <hz>` or `tick selftest`. */
    kexc_irq_gate(0x20, (void *)ktick_stub);

    /* All-gates arming (2026-12-17, v16): the real AMI board's 8259
     * vector base is UNREADABLE, and its IDT holds a trampoline table
     * for 0x21-0x7F (16 B dispatch stubs at 0xcafe1228+16n - `tick
     * idtdump`/`tick tramp`): each stub loads its vector into AL and
     * jumps to a common firmware dispatcher whose legacy targets are
     * half-unmapped - v13's first sti #PF'd through one of them
     * (rip == cr2 == 0xcab753f8: a jump target inside the dispatch,
     * not an IDT offset, so the base vector cannot be read out of
     * the bytes). The kernel uses no other IRQ (the IMR snapshot
     * m=0xfb s=0xff shows only IRQ0 live, everything else masked),
     * so arm ktick_stub on EVERY vector 0x21-0x7F: whatever base
     * the firmware left, the first tick lands on OUR gate. 0x21-
     * 0x2F are reserved CPU exceptions (never generated in long
     * mode - kexc's diagnostic stubs for them are never reached),
     * 0x30-0x7F are the firmware's stale entries. */
    for (int v = 0x21; v <= 0x7f; v++)
        kexc_irq_gate(v, (void *)ktick_stub);
    kprintf("tick: gates armed 0x20-0x7f (96 vectors)\n");

    /* Read-only firmware PIC snapshot (2026-12-17, v14): the real AMI
     * board leaves IRQ0 UNMASKED (m bit 0 = 0) with the PIT already
     * ticking at the preloader's 1 kHz - a tick is PENDING from boot
     * (held by IF=0) and the first `sti` delivers it. This line +
     * `tick idtdump` map that state without touching it. */
    kprintf("tick: fw IMR m=0x%02x s=0x%02x port61=0x%02x\n",
            (unsigned)inb(0x21), (unsigned)inb(0xA1), (unsigned)inb(0x61));

    /* LAPIC probe (2026-12-17, v20): APIC base MSR (0x1B). The 8259
     * route on this board is exhausted (any in-service EOI
     * triple-faults it - v17/v19 - and the first delivery after a
     * full ICW re-init does too - v12/v18), so the tick's delivery
     * path is the local APIC timer: vector straight to the CPU,
     * EOI by the mode's register interface, no 8259 involved.
     * Base-MSR bit fields (SDM Vol 4 / Linux msr.h - note the order
     * is the OPPOSITE of the intuitive one):
     *   bit 10 = EXTD (x2APIC mode)
     *   bit 11 = EN   (APIC global enable)
     *   bits 12+ = base address (0xFEE00000)
     * Both the global enable (EN) AND the Spurious-Vector software
     * enable must be set for the APIC to deliver: the SPIV software
     * enable is bit 7 of the SPIV register in xAPIC (MMIO 0xF0) and
     * bit 9 in x2APIC (MSR 0x80F). OVMF under the QEMU gate leaves
     * the APIC enabled in xAPIC mode (EN=1, EXTD=0, base
     * 0xFEE00000), so the normal case is: no base-MSR write, MMIO
     * access, verify the SPIV software enable. The x2APIC case
     * (EXTD=1) uses the MSR interface (lapic_rd/lapic_wr) and does
     * not write the base MSR (in x2 mode only the EXTD bit is
     * writable there; an EN/EXTD combo write #GPs - SDM 10.12.5).
     * Safe at this point: IF=0, nothing is being delivered. */
    {
        unsigned lo, hi;

        __asm__ volatile ("rdmsr" : "=a" (lo), "=d" (hi)
                          : "c" ((unsigned)0x1B));
        g_lapic_x2 = (lo >> 10) & 1u;          /* EXTD */
        g_lapic_base = ((uint64_t)hi << 32)
                       | ((uint64_t)lo & 0xFFFFF000ull);
        if (g_lapic_x2) {
            /* x2APIC: registers via MSR (lapic_rd/lapic_wr). Set the
             * SPIV software enable (bit 9 of the SVR, MSR 0x80F =
             * 0x800 + (0x0F0 >> 4)); the global EN is the
             * firmware's (the base MSR is not written in x2 mode -
             * see above). */
            unsigned sv;

            __asm__ volatile ("rdmsr" : "=a" (sv), "=d" (hi)
                              : "c" ((unsigned)0x80F));
            if (!(sv & (1u << 9))) {
                __asm__ volatile ("wrmsr"
                                  :
                                  : "a" (sv | (1u << 9)),
                                    "d" ((unsigned)0),
                                    "c" ((unsigned)0x80F));
            }
            kprintf("tick: apic x2=1 base=0x%llx enabled=%d "
                    "(msr access)\n",
                    (unsigned long long)g_lapic_base,
                    (int)((lo >> 11) & 1u));
        } else {
            /* xAPIC: registers via the 0xFEE00000 MMIO window
             * (kmmu maps it). */
            if (!(lo & (1u << 11))) {
                /* global EN clear: set it (writable in xAPIC mode) */
                unsigned base = (unsigned)(lo & 0xFFFFF000u);

                if (!base)
                    base = 0xFEE00000u;
                __asm__ volatile ("wrmsr"
                                  :
                                  : "a" (base | (1u << 11)),
                                    "d" ((unsigned)hi),
                                    "c" ((unsigned)0x1B));
                __asm__ volatile ("rdmsr" : "=a" (lo), "=d" (hi)
                                  : "c" ((unsigned)0x1B));
                g_lapic_base = ((uint64_t)hi << 32)
                               | ((uint64_t)lo & 0xFFFFF000ull);
            }
            if (!(lo & (1u << 11))) {
                g_lapic_base = 0;  /* still globally disabled: refuse */
            } else if (g_lapic_base) {
                /* SPIV software enable (bit 7), verify + set */
                uint32_t spiv =
                    *(volatile uint32_t *)(g_lapic_base + 0xF0u);

                if (!(spiv & (1u << 7)))
                    *(volatile uint32_t *)(g_lapic_base + 0xF0u) =
                        spiv | (1u << 7);
            }
            kprintf("tick: apic x2=0 base=0x%llx enabled=%d\n",
                    (unsigned long long)g_lapic_base,
                    (int)((lo >> 11) & 1u));
        }
    }
}

int ktick_set_hz(int hz, int mode, int vec_override)
{
    if (hz < 0 || hz > 1000)
        return 0;

    if (hz == 0) {
        if (g_active) {
            if (g_lapic) {
                /* stop the LAPIC timer (mask the LVT) */
                lapic_wr(0x320, lapic_rd(0x320) | (1u << 16));
                g_lapic = 0;
            }
            /* NO 8259 EOI here (v20): if a 8259 handoff was live the
             * line is IN SERVICE (manual mode, the v16 freeze) and an
             * in-service EOI is fatal on this board from ANY context
             * (v17 ISR, v19 shell) - it stays latched, masked and
             * inert until reboot. If nothing was live there is
             * nothing to clear. */
            /* back to interrupt-free: mask IRQ0, drop IF. Bit-only
             * in all handoff modes: the other IMR bits are the
             * firmware's (icw mode) or ours (minimal/vec - nothing
             * else was ever unmasked) */
            outb(0x21, (uint8_t)(inb(0x21) | 0x01));
            __asm__ volatile ("cli" ::: "memory");
            g_active = 0;
        }
        g_hz = 0;
        g_full = 0;
        g_vec = 0;
        g_lapic = 0;
        return 1;
    }

    /* One-shot latch (v20): a 8259 handoff that delivered leaves the
     * line in-service on this board, and no EOI can clear it safely
     * (v17: fatal from the ISR, v19: fatal + memory scribble from
     * the shell). So after ANY 8259 handoff, no other handoff may
     * run this boot (a lapic start would mask a line it cannot
     * prove not-in-service; a second 8259 start would stack
     * in-service bits). Reboot (or `reboot tf`) first. */
    if (g_8259_live)
        return 0;

    /* IF must be off while the PIT is reprogrammed: a tick landing
     * mid-count-load would arrive at a scrambled rate */
    __asm__ volatile ("cli" ::: "memory");
    g_count = 0;
    /* defensive EOI: safe here because g_8259_live == 0 means no
     * 8259 delivery ever happened this boot - the line can be at
     * most PENDING (latched in IRR, never INTA'd: IF=0 until now),
     * so nothing is in service and the EOI is a no-op. (The
     * v19 version ran this unconditionally and died on its first
     * in-service EOI - the guarded version is the fix.) */
    outb(0x20, 0x20);
    if (mode == KT_MODE_ICW) {
        /* QEMU path: full re-init into AUTO-EOI, base 0x20 (our
         * gate), slave masked. Mandatory under the gate (OVMF
         * leaves the vector base unset - without it IRQ0 arrives at
         * vector 0). FATAL on this board: the first delivery after
         * a full ICW re-init triple-faults (v12 manual, v18 auto -
         * the re-init itself poisons delivery there). */
        kpic_takeover();
        kpit_rate(hz);
        outb(0x21, 0xFE);       /* unmask IRQ0 ONLY (slave stays masked) */
        g_full = 1;
        g_vec = 0;
        g_8259_live = 1;
    } else if (vec_override >= 32 && vec_override <= 255) {
        /* vec handoff (A/B diagnostic): the firmware left the 8259's
         * vector base at an UNREADABLE value N (this board: not
         * 0x20, not 0 - the v13 minimal #PF landed in a stale
         * trampoline). Install OUR gate at N (the stale entry is
         * garbage - overwriting it costs nothing), unmask IRQ0.
         * One-shot on this board: the manual-EOI in-service latch
         * (the g_8259_live rule above). */
        kexc_irq_gate(vec_override, (void *)ktick_stub);
        kpit_rate(hz);
        kpic_minimal();
        g_full = 0;
        g_vec = vec_override;
        g_8259_live = 1;
    } else if (mode == KT_MODE_LAPIC) {
        /* LAPIC timer handoff (2026-12-17, v20) - the real-machine
         * ship path: the 8259 route on this board is exhausted
         * (any in-service EOI triple-faults it - v17/v19 - and the
         * first delivery after a full ICW re-init does too -
         * v12/v18), so the tick is delivered by the local APIC
         * timer: periodic mode, fixed delivery to vector 0x30
         * (ktick_init armed ktick_stub on every vector 0x20-0x7f),
         * EOI by a zero-write to the DEDICATED EOI register from
         * the ISR (xAPIC MMIO 0x0B0 / x2APIC MSR 0x80B - lapic_wr;
         * NOT the SVR 0x0F0) - standard LAPIC usage, no 8259
         * involved. The 8259 line (firmware: IRQ0
         * unmasked, PIT at 1 kHz) is masked below: g_8259_live == 0
         * above means it was never INTA'd this boot - at most
         * PENDING - which masking handles without an EOI. The timer
         * clock is assumed 100 MHz (the divide-16 count for hz fits
         * 24 bits for hz >= 4; the tick/soak rate tolerance
         * 0.4x-2.5x covers a 40-250 MHz bus clock - TSC
         * calibration lands later). Register access is mode-transparent
         * (lapic_wr: MMIO in xAPIC, MSR in x2APIC). Under the QEMU
         * gate (x2 mode) the emulated timer runs at the CPU clock,
         * so the gate's lapic check is "delivers repeatedly", not a
         * rate. */
        uint32_t cnt;

        if (!lapic_ok())
            return 0;       /* no LAPIC access path (see the apic
                               print in ktick_init) */
        /* mask the firmware's live IRQ0 (see above) */
        outb(0x21, (uint8_t)(inb(0x21) | 0x01));
        /* LAPIC timer: divide by 16, initial count, then ONE LVT
         * write that arms (vector 0x30, fixed delivery, periodic
         * bit 23, unmasked). Order matters: the count must be
         * loaded before the LVT unmask, or the first period runs
         * from a stale count. */
        cnt = 100000000u / (16u * (uint32_t)hz);
        if (cnt < 1)
            cnt = 1;
        if (cnt > 0x00FFFFFFu)
            cnt = 0x00FFFFFFu;
        lapic_wr(0x3E0, 0x03);                /* divide config: 16 */
        lapic_wr(0x380, cnt);                 /* initial count */
        lapic_wr(0x320, 0x30u | (1u << 17) | (1u << 23));
                                              /* vec 0x30, fixed,
                                                 periodic, unmasked */
        g_lapic = 1;
        g_full = 0;
        g_vec = 0;
    } else {
        /* minimal handoff (A/B diagnostic on this board since v20):
         * IMR bit flip only, the firmware's ICW state untouched.
         * v16 proved delivery under the firmware's own state is the
         * only safe one on this board; its count froze at 1 because
         * the firmware's mode is manual and no EOI can be sent
         * safely (v19: the shell-loop EOI died on the first
         * in-service write). One-shot: one delivery, frozen, the
         * in-service latch persists until reboot. */
        kpit_rate(hz);
        kpic_minimal();
        g_full = 0;
        g_vec = 0;
        g_8259_live = 1;
    }
    g_hz = hz;
    g_active = 1;
    __asm__ volatile ("sti" ::: "memory");   /* the kernel's first IF=1 */
    return 1;
}

int      ktick_active(void)  { return g_active; }
int      ktick_hz(void)      { return g_hz; }
uint64_t ktick_count(void)   { return g_count; }

/* IST1 entry (kexcasm.S ktick_stub): counter only, and fast - no
 * serial (the shell polls the same 16550), no USB (the stack is
 * single-threaded, shared setup buffer), no allocation, and - since
 * v18 (2026-12-17) - NO 8259 WRITE AT ALL: an 8259 write executed
 * from inside the IRQ0 ISR TRIPLE-FAULTS this board (v12 and v17;
 * shell-context 8259 writes complete fine - the entire ICW sequence
 * of the takeover - but the same EOI from the ISR kills; the
 * preloader's "SMI/PIC virtualisation suspected" note is the
 * standing suspect). v20 adds the ONE exception: the LAPIC EOI is
 * a zero-write to the DEDICATED EOI register (xAPIC MMIO 0x0B0 /
 * x2APIC MSR 0x80B - lapic_wr; NOT the SVR 0x0F0, whose bit 7 a
 * zero-write would clear), not an 8259 I/O port write - a
 * different surface entirely, and the standard way every OS ends a
 * LAPIC timer interrupt. (If the board's virtualisation reaches
 * the LAPIC MMIO too, this is the next single variable to move.)
 * Reentry on IRQ0 is impossible while it is in-service (manual
 * mode) - which is also why the count cannot advance while the EOI
 * is outstanding. */
void ktick_irq(uint64_t *frame)
{
    (void)frame;
    g_count++;
    if (g_lapic)
        lapic_wr(0x0B0u, 0);    /* LAPIC EOI: the DEDICATED EOI
                                   register (xAPIC MMIO 0x0B0 / x2APIC
                                   MSR 0x80B) - NOT the SVR at 0x0F0,
                                   whose bit 7 (xAPIC software enable)
                                   a zero-write would clear */
}

/* Shell-context 8259 EOI (v19, 2026-12-17): the non-specific EOI
 * to the master PIC from the SHELL LOOP. v19's design (one per
 * counter advance, the firmware's manual-EOI mode) died on this
 * board - the first in-service EOI scribbled memory and
 * triple-faulted it (v19, same family as v17's from-ISR death).
 * So v20 restricts it to the ICW handoff, where the 8259 is in
 * AUTO-EOI mode: the in-service bit clears in hardware after INTA,
 * and the loop's EOI is a harmless no-op (a double-safety if a
 * platform's firmware ever left the re-init 8259 in manual mode).
 * NEVER call it for the minimal/vec handoffs on this board: the
 * line is manual-EOI, and an in-service EOI is fatal from any
 * context. A stray EOI with nothing in service is a no-op, and
 * shell-context 8259 writes are proven safe on the board (v12/v18:
 * the whole write phase, including the takeover's EOI line,
 * completed before those deaths).
 */
void ktick_eoi(void)
{
    outb(0x20, 0x20);           /* non-specific EOI, master PIC */
}

int ktick_full_icw(void)  { return g_full; }
int ktick_vec(void)       { return g_vec; }
int ktick_lapic(void)     { return g_lapic; }
int ktick_8259_live(void) { return g_8259_live; }

/* Firmware trampoline decode (2026-12-17, v15). `tick idtdump` on
 * this board shows IDT[0x21-0x7F] as a contiguous table of 16 B
 * dispatch stubs at 0xcafe1228 + 16*n (95 entries), IDT[0x80-0xFF]
 * all empty, and NO entry with the v13 #PF target 0xcab753f8 - so
 * the 8259's unreadable vector base N is in 0x21-0x7F, and the
 * #PF was the trampoline at N fetching fine (its page is mapped)
 * and jumping into an UNMAPPED legacy handler at 0xcab753f8.
 * Decoding each trampoline's first bytes names N exactly: E9 = near
 * jmp rel32, E8 = near call rel32, EA = far jmp ip:cs, anything
 * else printed raw. Read-only; the region is board-specific (like
 * EPCAP bit 30) - if it were unmapped on another board the read
 * would fault and park, which this one-board diagnostic accepts. */
#define KT_TRAMP_VLO    0x21
#define KT_TRAMP_VHI    0x7f
#define KT_TRAMP_ADDR(v) (0xcafe1228u + (uint32_t)((v) - KT_TRAMP_VLO) * 16u)

void ktick_tramp_dump(void)
{
    for (int v = KT_TRAMP_VLO; v <= KT_TRAMP_VHI; v++) {
        const uint8_t *p = (const uint8_t *)(uintptr_t)KT_TRAMP_ADDR(v);
        uint64_t target = 0;
        int known = 0;

        if (p[0] == 0xE9 || p[0] == 0xE8) {
            int32_t rel = (int32_t)((uint32_t)p[1]
                            | ((uint32_t)p[2] << 8)
                            | ((uint32_t)p[3] << 16)
                            | ((uint32_t)p[4] << 24));

            target = (uint64_t)(int64_t)((int64_t)(uintptr_t)p + 5 + rel);
            known = 1;
        } else if (p[0] == 0xEA) {
            uint32_t ip = (uint32_t)p[1] | ((uint32_t)p[2] << 8);
            uint32_t cs = (uint32_t)p[3] | ((uint32_t)p[4] << 8);

            target = ip | ((uint64_t)cs << 16);
            known = 1;
        }
        kprintf("tramp %02x: %02x %02x %02x %02x %02x %02x %02x %02x%s "
                "%016llx\n", v, p[0], p[1], p[2], p[3], p[4], p[5], p[6],
                p[7], known ? " ->" : " (raw)",
                (unsigned long long)target);
    }
}

/* IST1 probe with the 8259A untouched (2026-12-17): n self-interrupts
 * on vector 0x20. `int` does not need IF, so this runs in the
 * kernel's normal interrupt-free state and exercises exactly the
 * delivery machinery the real tick uses - IDT gate, TSS/IST1 stack
 * switch, ktick_stub's unwind, the C handler - and NOTHING else
 * (the v18 ISR is PIC-free, so a live tick interleaving the loop is
 * harmless - the delta then includes it). Proven 1000/1000 on the
 * real board (v13/v14): the IST path is healthy there; the v12
 * death sat in the 8259 side. A broken IST path dies here instead
 * (the exception stubs print + park). */
uint64_t ktick_selftest(int n)
{
    uint64_t c0;

    if (n < 1 || n > 100000)
        n = 1000;
    c0 = g_count;
    __asm__ volatile (
        "1: int $0x20\n\t"
        "   loop 1b"
        :: "c" (n) : "memory", "cc");
    return g_count - c0;
}
