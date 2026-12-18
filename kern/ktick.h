#pragma once
#include <stdint.h>

/*
 * Velox v1.0 kernel - PIT tick (M2.4 real-hardware experiment).
 *
 * History: the preloader's live 1 kHz tick (traps_ticks_enable)
 * destabilised the real AMI board from the PRE-ExitBootServices
 * context - polled serial RX corrupted, gfx glitches, reset hangs
 * (README Known limitations, 2026-12-12 A/B bisect) - and v0.7/v1.0
 * therefore ship interrupt-free (IF=0 from entry). Every symptom
 * mapped to a firmware subsystem that is no longer live after
 * ExitBootServices (the kernel has its own polled 16550 and its own
 * framebuffer console, no firmware ConIn/GOP/reset calls), so the
 * after-ExitBootServices retry is this module: the kernel owns the
 * IDT, the 8259A and the 8254 outright.
 *
 * Off by default. `tick [hz [lapic|icw|minimal|vec N]|off|selftest|
 * idtdump|tramp]` in the shell programs it. The EOI RULE (settled
 * v19/v20): an 8259 EOI while the line is in service is FATAL on
 * this board from every context (v17 from the ISR, v19 from the
 * shell - memory scribble + triple-fault; the SMI/PIC
 * virtualisation per the preloader's note fires on the port write
 * itself), and the first delivery after a full ICW re-init is
 * fatal too (v12, v18). So the real-machine ship handoff does not
 * use the 8259 at all:
 *  - `tick <hz> lapic` = the LAPIC timer: periodic mode, fixed
 *    delivery to vector 0x30 (ktick_init arms ktick_stub on
 *    0x20-0x7f), EOI by a zero-write to the DEDICATED EOI
 *    register (xAPIC MMIO 0x0B0 / x2APIC MSR 0x80B - NOT the
 *    SVR 0x0F0) from the ISR - a different surface from the
 *    virtualised I/O ports, the real-machine ship path (v20).
 *    Register access is mode-transparent (lapic_rd/lapic_wr: in
 *    x2APIC the register at xAPIC offset `off` is MSR
 *    0x800+(off>>4)); ktick_init follows the mode the firmware
 *    left (base MSR 0x1B: bit 10 = EXTD/x2, bit 11 = EN - the
 *    opposite of the intuitive order; OVMF leaves it enabled in
 *    xAPIC on both the gate and this board, so normally no MSR
 *    write at all). Masks the firmware's live IRQ0 (fresh line
 *    required - the g_8259_live latch);
 *  - bare `tick <hz>` (or `tick <hz> minimal`) = IMR-bit flip only,
 *    firmware ICW state untouched: the only safe 8259 delivery
 *    state (v16) but ONE-SHOT on this board (one delivery, frozen
 *    at 1, the in-service latch persists until reboot) - A/B
 *    diagnostic;
 *  - `tick <hz> icw` = the full 8259A re-init into AUTO-EOI: the
 *    QEMU/gate path (OVMF leaves the 8259 base unset - without the
 *    re-init IRQ0 arrives at vector 0), FATAL on this board (first
 *    delivery after the re-init - v12, v18), diagnostic only here;
 *  - `tick <hz> vec N` additionally arms the gate at N (A/B
 *    diagnostic, same one-shot manual-EOI dynamics as minimal).
 * `tick selftest` probes the IST1 entry via int $0x20 (safe with a
 * live tick: the ISR only touches the LAPIC MMIO EOI in lapic
 * mode), `tick idtdump` prints all 256 IDT entries, `tick tramp`
 * decodes the firmware's trampoline table, and `tick off` restores
 * the interrupt-free state (LAPIC timer masked, IRQ0 masked, IF=0).
 * ktick_init arms ktick_stub on 0x20-0x7f regardless, so any
 * delivery at whatever vector base lands on our gate. The handler
 * is COUNTER-ONLY: no serial (the shell polls the same 16550 - a
 * handler write would race it), no USB (the polled USB stack is
 * single-threaded and shares its setup buffer - the shell loop
 * stays the sole USB driver), no 8259 write (the fatal pattern on
 * this board). The tick's first production use is the hot-plug
 * hook: it sets a flag, and the shell loop polls hub port status
 * when it sees one (any device at any time, ~one tick of latency,
 * no interrupt-context USB).
 *
 * `tick off` masks the LAPIC timer and IRQ0 and restores IF=0 -
 * the interrupt-free state the rest of the kernel assumes; nothing
 * is persisted (the next reboot returns the 8259/PIC and the LAPIC
 * to firmware ownership).
 */

/* handoff modes for ktick_set_hz */
#define KT_MODE_MINIMAL   0   /* 8259 IMR-bit only (one-shot here) */
#define KT_MODE_ICW       1   /* 8259 full re-init, auto-EOI (QEMU) */
#define KT_MODE_LAPIC     2   /* local APIC timer (the ship path) */

/* IDT gates for 0x20-0x7f (call after kexc_init; inert while IF=0),
 * the firmware PIC + LAPIC state prints */
void ktick_init(void);
/* 0 = off (LAPIC timer + IRQ0 masked, IF cleared); 1..1000 = Hz.
 * 1 on success, 0 on refusal (including the one-shot latch: after
 * ANY 8259 handoff this boot, no further handoff may start - the
 * in-service line cannot be cleared safely, reboot first).
 * mode: KT_MODE_MINIMAL / KT_MODE_ICW / KT_MODE_LAPIC. The ISR is
 * 8259-free (an in-service 8259 EOI is fatal on this board from
 * any context - v12/v17/v19); its only device write is the LAPIC
 * MMIO EOI in lapic mode. vec_override: 32..255 = additionally arm
 * the gate at THAT vector (A/B diagnostic; 0 = none - ktick_init
 * already arms 0x20-0x7f). */
int  ktick_set_hz(int hz, int mode, int vec_override);
int  ktick_active(void);
int  ktick_hz(void);
uint64_t ktick_count(void);
int  ktick_full_icw(void);   /* 1 if the active handoff is the icw one */
int  ktick_vec(void);        /* vec handoff vector, 0 = gate at 0x20 */
int  ktick_lapic(void);      /* 1 if the active handoff is the LAPIC one */
int  ktick_8259_live(void);  /* 1 if a 8259 handoff ran this boot */
/* Shell-context non-specific EOI (master PIC) - v20: legal only in
 * the icw handoff, where the 8259 is auto-EOI and the write is a
 * no-op double-safety. NEVER for the minimal/vec handoffs on this
 * board (manual-EOI: an in-service EOI is fatal from any context).
 * Never from the ISR. */
void ktick_eoi(void);
/* n self-interrupts on vector 0x20 with the 8259A untouched;
 * returns the counter delta (== n when the IST1 path is healthy). */
uint64_t ktick_selftest(int n);
/* Decode the firmware's 16 B IDT dispatch stubs (this board:
 * IDT[0x21-0x7F] at 0xcafe1228+16n): names the 8259's unreadable
 * vector base - the stub whose jump target is unmapped is it. */
void ktick_tramp_dump(void);

/* IST1 entry used by the stub in kexcasm.S - never call directly */
void ktick_irq(uint64_t *frame);
