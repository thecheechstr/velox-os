/*
 * Velox v1.0 kernel - flat-binary link script.
 *
 * The preloader loads the kernel at VELOX_KERNEL_PHYS (0x400000, see
 * src/handoff.h) and jumps to the very first byte, so the entry
 * section must lead the image. Plain bytes only: no ELF headers, no
 * relocation sections, nothing dynamic - the kernel runs exactly
 * where it was linked, on the preloader's inherited identity mapping.
 */
ENTRY(_start)

SECTIONS
{
    . = 0x400000;

    .text.entry : { *(.text.entry) }
    .text       : { *(.text*) }
    .rodata     : { *(.rodata*) }
    .data       : { *(.data*) }

    /* .bss is NOLOAD: the flat file stops after .data, and the entry
     * stub zeroes this range (including the static stack) before
     * switching rsp to it. The whole kernel - file plus .bss - must
     * stay inside the 2 MiB window the preloader reserved at
     * VELOX_KERNEL_PHYS (src/handoff.h); M2.1's PMM bitmap and page
     * tables live here, so the guard is load-bearing. */
    .bss (NOLOAD) : {
        __bss_start = .;
        *(COMMON)
        *(.bss*)
        __bss_end = .;
        ASSERT(__bss_end <= 0x400000 + 0x200000,
               "kernel .bss overflows the 2 MiB window");
    }

    /DISCARD/ : { *(.comment*) *(.note*) *(.eh_frame*) }
}