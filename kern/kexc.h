#pragma once
#include <stdint.h>

/*
 * Velox v1.0 kernel - exception layer (M2.3 real-hardware hardening).
 *
 * The kernel ran without an IDT: any fault (a page fault on an
 * unmapped MMIO access, a general protection, ...) triple-faulted the
 * machine into silence - which is exactly how the first real-hardware
 * USB run died with no clue where. This layer ports the preloader's
 * proven trap design (src/traps.c + src/stubs.S) down to the kernel:
 *
 *   - the loaded IDT/GDT (the preloader's copies, themselves firmware
 *     copies) are snapshotted with sidt/sgdt into kernel .bss and the
 *     kernel loads its copies; every descriptor is identical, so all
 *     selectors stay valid
 *   - vectors 0..31 are overlaid with diagnostic stubs running on a
 *     dedicated IST stack (a fault - e.g. a bad stack - still gets
 *     room to print)
 *   - the handler prints vector, error code, RIP, CR2, RFLAGS, RSP and
 *     SS over the console (serial + framebuffer), then parks
 *
 * The kernel boots interrupt-free (pure polling, IF=0 from entry).
 * The one exception: the PIT tick (ktick.c/h) overlays vector 0x20
 * via kexc_irq_gate() and stays off until the shell runs `tick <hz>`
 * - see ktick.h for the preloader-history and the counter-only
 * handler discipline (no serial, no USB in IRQ context).
 */

/*
 * Uniform exception frame built by kexcasm.S; the stack grows down, so
 * the lowest-address word (vec) comes first:
 *
 *   rsp -> vec, err, rip, cs, rflags, rsp, ss
 *
 * Vectors the CPU gives an error code to (8, 10..14, 17, 21) get the
 * hardware code; every other vector gets a dummy zero, so the layout
 * is identical everywhere.
 */
typedef struct {
    uint64_t vec;
    uint64_t err;
    uint64_t rip;
    uint64_t cs;
    uint64_t rflags;
    uint64_t rsp;
    uint64_t ss;
} kexc_frame_t;

void kexc_init(void);      /* own IDT/GDT + TSS/IST, overlay 0..31 */
void kexc_irq_gate(int vec, void *handler);   /* overlay an IRQ gate (vec >= 32) */
void kexc_idt_dump(void);   /* print all 256 IDT entries (diagnostic) */

/* C entry used by kexcasm.S - never call directly */
void kexc_c(kexc_frame_t *f);