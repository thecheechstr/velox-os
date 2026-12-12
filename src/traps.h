#pragma once
#include "uefi.h"

/*
 * Trap layer: owns the IDT and GDT, diagnoses exceptions, and drives
 * timekeeping from the 8254 PIT (IRQ0 at ~1000 Hz).
 *
 * Reliability: every CPU exception prints a full diagnostic (vector,
 * error code, RIP, CS, RFLAGS, RSP, SS, CR2 for page faults) and
 * panics, instead of triple-faulting into silence.
 *
 * Coexistence: the firmware's IDT and GDT are copied verbatim and only
 * the vectors Velox needs are overridden. A firmware handler at IRQ0
 * (vector 0x20), if any, is detected but bypassed: Velox owns the
 * vector and the PIT counter outright (see traps.c for why).
 */

/*
 * Uniform exception frame built by stubs.S. The stack grows down, so the
 * lowest-address word (vec) comes first:
 *
 *   rsp -> vec, err, rip, cs, rflags, rsp, ss
 *
 * For vectors the CPU gives an error code to (8, 10..14, 17, 21) the
 * stub pushes only the vector; for every other vector it pushes a dummy
 * zero error code first, so the layout is identical everywhere.
 */
typedef struct {
    UINT64 vec;
    UINT64 err;
    UINT64 rip;
    UINT64 cs;
    UINT64 rflags;
    UINT64 rsp;
    UINT64 ss;
} exc_frame_t;

void    traps_init(void);          /* copy+own IDT/GDT, program PIT */
/* v0.7 PIC handoff: mask the 8259As, drain, re-assert the PIT and
 * unmask IRQ0 - call once after time_init() so ticks start at the
 * final divisor. Safe to call only after traps_init(). */
void    traps_ticks_enable(void);
int     traps_active(void);
UINT64  traps_ticks(void);         /* IRQ0 ticks since init */
UINT64  traps_tick_tsc(void);      /* TSC value recorded at last tick */
UINT64  traps_tsc_base(void);      /* TSC value at init */
int     traps_irq0_fw_present(void); /* 1 if firmware had a handler at 0x20 */
int     traps_fw_vectors(void);    /* firmware exception gates found (0..31) */

/* C entry points used by stubs.S - never call these directly */
void    traps_exc_c(exc_frame_t *f);
void    traps_irq0_c(void);

/* assembly entry points defined in stubs.S */
void    traps_irq0_stub(void);