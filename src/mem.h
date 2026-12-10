#pragma once
#include "uefi.h"

#define PAGE_SHIFT 12
#define PAGE_SIZE  4096ULL

/* Physical memory manager: owns all EfiConventionalMemory reported by
 * the firmware, handed out as 4 KiB pages. Returns kernel virtual
 * addresses (UEFI tells us the virtual mapping per region). */

void    mem_init(void);
UINT64  mem_alloc_page(void);              /* panics if exhausted */
UINT64  mem_alloc_pages(UINT64 npages);    /* contiguous; panics if unavailable */
void    mem_free_page(UINT64 vaddr);

/* Physical address behind a kernel VA (region table; identity
 * fallback). DMA descriptors need this: the HBA sees physical
 * addresses, we hold virtual ones. */
UINT64  mem_phys_of(UINT64 vaddr);

UINTN   mem_region_count(void);
void    mem_region(UINTN i, UINT64 *phys, UINT64 *virt, UINT64 *npages);

UINT64  mem_total_ram(void);               /* conventional bytes, uncapped  */
UINT64  mem_managed_bytes(void);           /* bytes inside the managed window */
UINT64  mem_free_pages(void);
UINT64  mem_used_pages(void);
