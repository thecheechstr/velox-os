/*
 * Velox v1.0 kernel - exception stubs (clang integrated assembler,
 * AT&T syntax). Port of src/stubs.S (preloader) to the kernel's
 * SysV ABI - the kernel shares no code with the preloader, only the
 * proven design.
 *
 * kexc_exc_N: CPU exception vector N (0..31). On entry the CPU has
 * pushed the x86-64 frame SS, RSP, RFLAGS, CS, RIP (SS and RSP are
 * always pushed in long mode, even without a privilege change) plus,
 * for vectors 8, 10..14, 17 and 21, a hardware error code on top.
 *
 * The stub normalises the frame to
 *     rsp -> vec, err, rip, cs, rflags, rsp, ss
 * by pushing the vector number (and a dummy error code when the CPU
 * did not push one), then calls kexc_c with the frame pointer in RDI
 * (SysV first argument, 16-byte aligned stack). The C handler never
 * returns; the stub parks after it.
 */
    .text

    .macro EXC vec, has_err
    .globl kexc_exc_\vec
kexc_exc_\vec:
    .if \has_err
    pushq  $\vec              /* hardware error code already on top */
    .else
    pushq  $0                 /* dummy error code */
    pushq  $\vec              /* vector number */
    .endif
    jmp    kexc_exc_common
    .endm

/* vectors 8, 10..14, 17 and 21 push a hardware error code; every
 * other vector gets a dummy zero so the C-side layout is uniform */
EXC 0, 0
EXC 1, 0
EXC 2, 0
EXC 3, 0
EXC 4, 0
EXC 5, 0
EXC 6, 0
EXC 7, 0
EXC 8, 1
EXC 9, 0
EXC 10, 1
EXC 11, 1
EXC 12, 1
EXC 13, 1
EXC 14, 1
EXC 15, 0
EXC 16, 0
EXC 17, 1
EXC 18, 0
EXC 19, 0
EXC 20, 0
EXC 21, 1
EXC 22, 0
EXC 23, 0
EXC 24, 0
EXC 25, 0
EXC 26, 0
EXC 27, 0
EXC 28, 0
EXC 29, 0
EXC 30, 0
EXC 31, 0

kexc_exc_common:
    /* stack: [rsp] = vec, [rsp+8] = err, then rip cs rflags rsp ss */
    movq   %rsp, %rdi         /* frame pointer for kexc_c (SysV: RDI) */
    andq   $-16, %rsp         /* 16-byte align for the C call */
    call   kexc_c
    cli
1:  hlt
    jmp    1b                 /* unreachable: kexc_c never returns */

/* ktick_stub: PIT tick, vector 0x20 (the kernel's only IRQ to date;
 * see ktick.h for the experiment's history). Unlike the exception
 * stubs this one RETURNS: it normalises the same frame as the
 * exception stubs (vec, err, then the CPU's rip cs rflags rsp ss),
 * calls the counter-only C handler (SysV: frame pointer in RDI,
 * 16-byte aligned stack), unwinds and irets. The EOI is in the C
 * handler (manual-EOI mode; the preloader's design).
 *
 * The unwind is a computation, not a fixed add: RBP carries the RSP
 * right after the rbp push, so the vec push (the frame top) is always
 * RBP - 88 regardless of how aligned the entry RSP was: 0x58 below
 * rbp = the rbp push (8) plus the nine scratch pushes (72) plus the
 * err and vec pushes (16) = 12 qwords = 0x60 below the entry RSP.
 * (2026-12-17: this used to be RBP - 16, which landed inside the
 * scratch area; the 10 pops then walked up through the CPU's
 * interrupt frame and into the TSS, and the iretq popped TSS bytes
 * as the return frame (RIP 0x533010<<32, CS 0) - the reproducible
 * #GP(0) at the stub's own iretq, fault RSP 0x533030 = TSS+0x20.
 * Traced from the parked-guest dump: one IST-delivered tick is
 * enough, no nesting.) */
    .globl ktick_stub
ktick_stub:
    pushq  %rbp
    movq   %rsp, %rbp         /* rbp = RSP after the rbp push */
    /* SAVE THE CALLER-SAVED GPRS (SysV scratch: RAX RCX RDX RSI RDI
     * R8-R11): this stub RETURNS to the middle of the interrupted
     * context (unlike the exception stubs above, which park), so
     * that context's live scratch values must survive the trip.
     * The C handler clobbers all of them (and this stub itself
     * uses RDI). Found 2026-12-17: the 100 Hz 8259 gate tick
     * rarely landed between a scratch load and its use, but the
     * LAPIC tick (~1-3 kHz under the gate) did - a tick landing
     * in the shell's line assembly clobbered the in-flight byte
     * or its destination pointer: mangled console echoes
     * ("tM-Pck"), a dropped byte ("tck off" -> unknown command),
     * and a wild store that zeroed the .bss tick globals (status
     * printed "off, 0 Hz, count 0" after no off command - the
     * off path cannot zero the count). The same class of wild
     * store then hit fatal state (IDT/TSS/IST/code) and the next
     * delivery triple-faulted the guest (QEMU exits on -no-reboot). */
    pushq  %rax
    pushq  %rcx
    pushq  %rdx
    pushq  %rsi
    pushq  %rdi
    pushq  %r8
    pushq  %r9
    pushq  %r10
    pushq  %r11
    pushq  $0                 /* dummy err (IRQs push no error code) */
    pushq  $0x20              /* vector */
    movq   %rsp, %rdi         /* frame pointer for ktick_irq (SysV) */
    andq   $-16, %rsp         /* 16-byte align for the C call */
    call   ktick_irq
    leaq   -88(%rbp), %rsp    /* back to the frame top (vec, err) */
    addq   $16, %rsp          /* skip vec, err -> r11 slot */
    popq   %r11
    popq   %r10
    popq   %r9
    popq   %r8
    popq   %rdi
    popq   %rsi
    popq   %rdx
    popq   %rcx
    popq   %rax
    popq   %rbp               /* RSP = entry RSP, rbp restored */
    iretq