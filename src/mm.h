#pragma once
#include "uefi.h"

/*
 * Virtual memory (v0.4): Velox owns the page tables.
 *
 * The firmware's PML4 is copied verbatim - its memory types matter
 * (the GOP framebuffer must stay uncacheable, device MMIO must not
 * become cacheable) - and then patched in two places:
 *
 *   - the low 2 MiB is unmapped, so NULL and low-pointer dereferences
 *     fault (#PF with CR2 = 0) instead of silently corrupting memory
 *   - a higher-half window maps the kernel image with read-only text,
 *     and execution is switched into it (mm_enter_highhalf)
 *
 * The identity alias stays mapped for firmware interop (UEFI protocol
 * pointers, firmware callbacks) until ExitBootServices in v1.0.
 */

void    mm_init(void);             /* build + load page tables */
__attribute__((noreturn))
void    mm_enter_highhalf(UINT64 delta);  /* jump into the high alias */
UINT64  mm_cr3(void);              /* physical base of the loaded PML4 */
UINT64  mm_high_base(void);        /* virtual base of the high window */
UINT64  mm_high_delta(void);       /* high_virt - identity_virt of image */
UINT64  mm_image_base(void);
UINT64  mm_image_size(void);

/* Map a physical device range (MMIO) into the higher-half window,
 * read/write and uncached (PTE.PCD). Returns the kernel VA. Slots come
 * off the top of the window after the image; panics if exhausted. */
UINT64  mm_map_mmio(UINT64 phys, UINT64 size);
int     mm_hole(void);             /* 2 if firmware left low 2 MiB unmapped, else 0 (mapped) */
int     mm_text_ro(void);          /* 1 if text mapped read-only in high */
int     mm_va_readable(UINT64 va); /* fault-free page-table presence walk */