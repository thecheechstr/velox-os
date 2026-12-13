/*
 * Velox OS - trap entry points (clang integrated assembler, AT&T syntax).
 *
 * traps_exc_N      CPU exception vector N (0..31). On entry the CPU has
 *                  pushed the x86-64 frame SS, RSP, RFLAGS, CS, RIP (SS
 *                  and RSP are always pushed in long mode, even without a
 *                  privilege change) plus, for vectors 8, 10..14, 17 and
 *                  21, a hardware error code on top of the stack.
 *
 *                  The stub normalises the frame to
 *                      rsp -> vec, err, rip, cs, rflags, rsp, ss
 *                  by pushing the vector number (and a dummy error code
 *                  when the CPU did not push one), then calls traps_exc_c
 *                  using the Microsoft x64 convention (first argument in
 *                  RCX, 16-byte aligned stack, 32-byte shadow space).
 *
 * traps_irq0_stub  8254 PIT tick (IRQ0, vector 0x20). Saves every GP
 *                  register, calls traps_irq0_c, restores everything and
 *                  drops the synthetic vec/err words. It then either
 *                  tail-jumps to the firmware's original IRQ0 handler
 *                  with the pristine CPU frame (so firmware timer
 *                  machinery keeps working) or returns via IRETQ itself.
 */

    .text

/* ------------------------------------------------------------------ */
/* CPU exceptions                                                       */
/* ------------------------------------------------------------------ */

    .macro EXC vec, has_err
    .globl traps_exc_\vec
traps_exc_\vec:
    .if \has_err
    pushq  $\vec              /* hardware error code already on top */
    .else
    pushq  $0                 /* dummy error code */
    pushq  $\vec              /* vector number */
    .endif
    jmp    traps_exc_common
    .endm

/* vectors 8, 10..14, 17 and 21 push a hardware error code; every other
 * vector gets a dummy zero so the C-side frame layout is uniform */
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

traps_exc_common:
    /* stack: [rsp] = vec, [rsp+8] = err, then rip cs rflags rsp ss */
    leaq   (%rsp), %rcx       /* frame pointer for traps_exc_c */
    and    $-16, %rsp         /* align for the C call (frame is above) */
    sub    $0x20, %rsp        /* Microsoft x64 shadow space */
    call   traps_exc_c
    cli
    hlt
.Lexc_hang:                   /* unreachable: traps_exc_c never returns */
    jmp    .Lexc_hang

/* ------------------------------------------------------------------ */
/* IRQ0: 8254 PIT tick                                                 */
/* ------------------------------------------------------------------ */

    .globl traps_irq0_stub
traps_irq0_stub:
    pushq  $0                 /* dummy error code (external IRQ) */
    pushq  $0x20              /* vector 32 */

    /* save every general-purpose register */
    pushq  %r15
    pushq  %r14
    pushq  %r13
    pushq  %r12
    pushq  %r11
    pushq  %r10
    pushq  %r9
    pushq  %r8
    pushq  %rdi
    pushq  %rsi
    pushq  %rbp
    pushq  %rbx
    pushq  %rdx
    pushq  %rcx
    pushq  %rax

    movq   %rsp, g_irq0_sp(%rip)   /* remember the exact stack top */
    and    $-16, %rsp              /* align for the C call */
    sub    $0x20, %rsp             /* Microsoft x64 shadow space */
    call   traps_irq0_c
    movq   g_irq0_sp(%rip), %rsp   /* restore the exact stack top */

    /* restore every general-purpose register */
    popq   %rax
    popq   %rcx
    popq   %rdx
    popq   %rbx
    popq   %rbp
    popq   %rsi
    popq   %rdi
    popq   %r8
    popq   %r9
    popq   %r10
    popq   %r11
    popq   %r12
    popq   %r13
    popq   %r14
    popq   %r15

    addq   $0x10, %rsp        /* drop vec + dummy err -> pure CPU frame */

    /* Chaining hook: if g_chain_irq0 is non-zero, tail-jump to the
     * firmware's original IRQ0 handler with the pristine CPU frame.
     * Velox currently leaves it zero (it owns 0x20 outright - see
     * traps.c), so this path is dormant but kept for future use. */
    movq   g_chain_irq0(%rip), %rax
    testq  %rax, %rax
    jz     .Lirq0_iret
    jmp    *%rax
.Lirq0_iret:
    iretq
/* ------------------------------------------------------------------ */
/* higher-half trampoline (v0.4)                                       */
/* ------------------------------------------------------------------ */

/* void mm_enter_highhalf(UINT64 delta): jumps to mm_after_switch's
 * higher-half alias. Pure asm with no prologue, so the callee is
 * entered with the standard ABI stack parity (a C trampoline would
 * push a frame register and skew every aligned SSE store downstream).
 */
    .globl mm_enter_highhalf
mm_enter_highhalf:
    lea    mm_after_switch(%rip), %rax
    add    %rcx, %rax
    jmp    *%rax

/* ------------------------------------------------------------------ */
/* v1.0 handoff jump (bootk)                                           */
/* ------------------------------------------------------------------ */

/* void bootk_jump(UINT64 entry, UINT64 arg): the one-way handoff to
 * the flat-binary kernel. The preloader is Microsoft x64 (arguments in
 * RCX and RDX); the kernel is SysV and takes its first argument - the
 * handoff page's physical address - in RDI, so the stub converts and
 * jumps. Interrupts are masked here: the kernel starts with IF=0.
 * Pure asm, no prologue: the stack is untouched (the kernel switches
 * to its own static stack immediately). Never returns. */
    .globl bootk_jump
bootk_jump:
    cli
    mov  %rdx, %rdi
    jmp  *%rcx
