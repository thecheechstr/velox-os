#pragma once
#include <stdint.h>

/*
 * Velox v1.0 - preloader/kernel handoff.
 *
 * v0.7 (the preloader) runs as a UEFI application. v1.0 splits the
 * system in two: the preloader keeps everything that needs firmware
 * (GOP mode queries, ConIn, StartImage, the firmware FAT protocol),
 * and the `bootk` command hands off to a flat-binary kernel that owns
 * the machine outright - no firmware code or data is touched after the
 * handoff. This is the same shape every real UEFI OS uses: firmware-
 * aware bootloader -> firmware-free kernel.
 *
 * This header is shared verbatim by both sides (the preloader build
 * and the kernel build include this exact file), so the struct layout
 * cannot drift. It therefore uses only <stdint.h> types - the kernel
 * never sees uefi.h.
 *
 * The handoff region (VELOX_HANDOFF_PAGES pages at VELOX_HANDOFF_PHYS,
 * ending exactly at the kernel window) and the kernel load window
 * (VELOX_KERNEL_PHYS .. +VELOX_KERNEL_MAX) are reserved in the PMM at
 * mem_init(), before anything else can allocate them. Both sit above
 * the 2 MiB mark on purpose: the kernel reads the handoff through the
 * identity alias, which only exists above that line. The region is
 * more than one page because real firmware maps are big (OVMF alone
 * publishes ~135 x 48 B descriptors): the header is followed in-place
 * by the verbatim descriptor array. The preloader verifies at bootk
 * time that its own image does not overlap either region, and that
 * both are conventional memory in the firmware memory map.
 *
 * Passing convention across the jump: RDI = VELOX_HANDOFF_PHYS. The
 * kernel starts with IF=0 (the preloader never sti's), in 64-bit flat
 * segments, on the preloader's page tables (identity + higher-half,
 * both inherited). It zeroes its own .bss, switches to its own static
 * stack, and rebuilds the PMM from the descriptor array that follows
 * the header in the handoff region.
 */

#define VELOX_HANDOFF_MAGIC   0x564C5848u   /* "VLXH" */
#define VELOX_HANDOFF_VERSION 2u

/* The handoff region is 16 pages (64 KiB) and ends exactly where the
 * kernel window begins: header first, then the verbatim memory map.
 * 64 KiB holds ~1300 descriptors at the firmware's usual stride - far
 * beyond any real map (OVMF: ~135; AMI Aptio is in the same class). */
#define VELOX_HANDOFF_PHYS    0x003F0000ull /* region base (== 0x400000 - 16p) */
#define VELOX_HANDOFF_PAGES   16            /* region size in 4 KiB pages */
#define VELOX_KERNEL_PHYS     0x00400000ull /* flat-binary load address */
#define VELOX_KERNEL_MAX      0x00200000ull /* 2 MiB image cap          */
#define VELOX_HANDOFF_MEMMAP_MAX 1024       /* descriptor cap (sanity)  */

_Static_assert(VELOX_HANDOFF_PHYS + VELOX_HANDOFF_PAGES * 4096ull ==
               VELOX_KERNEL_PHYS, "handoff region must end at the kernel");

typedef struct {
    uint32_t magic;
    uint32_t version;

    /* firmware memory map, copied verbatim from the last successful
     * GetMemoryMap() before ExitBootServices (the kernel rebuilds its
     * PMM from this; descriptors are EFI_MEMORY_DESCRIPTOR, walked at
     * the firmware's own descriptor stride) */
    uint64_t memmap_desc_size;
    uint64_t memmap_desc_count;

    /* framebuffer, 0/0 when no usable GOP framebuffer existed (the
     * kernel then runs serial-only). Physical base; the kernel maps
     * or identity-reads it like the preloader does. */
    uint64_t fb_phys;
    uint32_t fb_width;
    uint32_t fb_height;
    uint32_t fb_stride;        /* bytes per line                       */
    uint32_t fb_pixfmt;        /* EFI_GFX_PIXEL format, 0 = none       */

    /* timing: the preloader's calibrated TSC frequency (the kernel
     * cannot run firmware timer events to calibrate for itself) */
    uint64_t tsc_hz;

    /* firmware identity, copied at boot (the kernel must not read
     * gST after the handoff) */
    char     fw_vendor[64];
    uint32_t fw_revision;

    /* where the kernel actually landed (== VELOX_KERNEL_PHYS unless
     * that ever changes) and how many bytes */
    uint64_t kernel_phys;
    uint64_t kernel_size;

    /* v2: the active mode's colour masks, so a PixelBitMask framebuffer
     * (EFI_GFX_PIXEL 2) can be decoded without firmware. Zero when the
     * format is RGBX/BGRX or no framebuffer exists; a v1 handoff also
     * reads as zeros here - the kernel then falls back to BGRX.
     *
     * The struct size is pinned across versions (the masks occupy what
     * was v1's reserved[0..3]): a v1 preloader zeroes the whole header,
     * the memmap still follows at the same offset, and an old kernel
     * reading a v2 handoff finds the same layout. The real-machine
     * boot path depends on this - the USB stick's preloader is frozen
     * at v1 (backup boot, contents off-limits) and delivers a v2
     * kernel over serial. */
    uint32_t fb_red_mask;
    uint32_t fb_green_mask;
    uint32_t fb_blue_mask;
    uint32_t _pad;

    uint64_t reserved[6];      /* padding: both sides share this header */
} velox_handoff_t;

/* Preloader side: fill + publish the handoff, then E82S + jump.
 * Kernel side: read through the identity alias at VELOX_HANDOFF_PHYS. */