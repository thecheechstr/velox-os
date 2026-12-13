/*
 * Velox v1.0 kernel entry.
 *
 * The preloader's bootk_jump leaves RDI = the handoff page's physical
 * address and jumps here with interrupts masked, in 64-bit flat
 * segments, on the preloader's page tables (identity + higher-half,
 * both inherited - see src/handoff.h). This stub:
 *
 *   1. zeroes .bss (including the static stack) while still on the
 *      preloader's stack - that memory is valid, just not ours to
 *      keep using (the kernel's future PMM will hand it out)
 *   2. switches to the kernel's own 16 KiB static stack
 *   3. calls kmain(handoff_phys) - SysV: RDI is already the argument
 *
 * kmain never returns; if it somehow does, park with IF=0.
 */
    .section .text.entry, "ax"
    .globl _start
_start:
    cli

    /* zero .bss: [__bss_start, __bss_end), byte by byte. The loop
     * runs on RSI/RCX - RDI holds the handoff page's physical address
     * (the SysV argument bootk_jump left for kmain) and must survive
     * untouched until the call below. */
    leaq    __bss_start(%rip), %rsi
    leaq    __bss_end(%rip), %rcx
1:  cmpq    %rcx, %rsi
    jae     2f
    movb    $0, (%rsi)
    incq    %rsi
    jmp     1b
2:
    /* own stack, 16-byte aligned (SysV: rsp % 16 == 0 at a call) */
    leaq    kstack_top(%rip), %rsp
    andq    $-16, %rsp
    xorq    %rbp, %rbp

    /* RDI = handoff_phys: kmain's first argument, still intact */
    call    kmain

    /* kmain must not return */
3:  cli
    hlt
    jmp     3b

    .bss
    .align 16
kstack:
    .space  16384
kstack_top: