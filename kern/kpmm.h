#pragma once
#include <stdint.h>
#include "handoff.h"

/*
 * Velox v1.0 kernel - physical memory manager (M2.1).
 *
 * One bit per physical page over a fixed 16 GiB window, built from the
 * handoff's memory map: every EfiConventionalMemory page below the
 * cap starts free, then the ranges the kernel already owns (its image,
 * .bss, the handoff region) are marked used. 1 = free.
 *
 * Physical == virtual everywhere: the kernel maps itself identity-only
 * (kmmu.c), so an allocation returns the address to use directly.
 */

/* EFI memory-map descriptor, x64 natural layout - matches the
 * preloader's src/uefi.h definition, which was verified against real
 * AMI firmware and OVMF. Walk the array by the handoff's descriptor
 * stride (firmware packs it), not by sizeof(). */
typedef struct {
    uint32_t type;            /* 0x00 */
    uint64_t phys_start;      /* 0x08 */
    uint64_t virt_start;      /* 0x10 */
    uint64_t n_pages;         /* 0x18 */
    uint64_t attr;            /* 0x20 */
} kmem_desc_t;

/* EFI_MEMORY_TYPE values - same list as src/uefi.h (stable since
 * UEFI 1.0). The kernel only acts on CONVENTIONAL (allocatable) and
 * MMIO (mapped uncached by kmmu); everything else stays unmapped. */
#define KMEM_RESERVED         0
#define KMEM_LOADER_CODE      1
#define KMEM_LOADER_DATA      2
#define KMEM_BOOT_CODE        3
#define KMEM_BOOT_DATA        4
#define KMEM_RT_CODE          5
#define KMEM_RT_DATA          6
#define KMEM_CONVENTIONAL     7
#define KMEM_UNUSABLE         8
#define KMEM_ACPI_RECLAIM     9
#define KMEM_ACPI_NVS         10
#define KMEM_MMIO             11
#define KMEM_MMIO_PORT        12
#define KMEM_PAL_CODE         13
#define KMEM_PERSISTENT       14

/* the managed window: 16 GiB covers every machine this kernel runs
 * on (the real i5-2400 box and the QEMU gate alike); conventional
 * memory above it stays mapped-but-reserved until the window grows */
#define KPMM_MAX_BYTES    (16ULL << 30)
#define KPMM_PAGE_SHIFT   12
#define KPMM_PAGE_SIZE    (1ULL << KPMM_PAGE_SHIFT)
#define KPMM_MAX_PAGES    (KPMM_MAX_BYTES >> KPMM_PAGE_SHIFT)
#define KPMM_MIN_BYTES    (2ULL << 20)   /* never hand out the low 2 MiB */

/* descriptor i of the handoff memmap, or 0 when out of range */
static inline const kmem_desc_t *kmem_desc_at(const velox_handoff_t *h,
                                              uint64_t i)
{
    const uint8_t *base;

    if (i >= h->memmap_desc_count ||
        h->memmap_desc_size < sizeof(kmem_desc_t))
        return 0;
    base = (const uint8_t *)h + sizeof(*h);
    return (const kmem_desc_t *)(base + i * h->memmap_desc_size);
}

void     kpmm_init(const velox_handoff_t *h);
uint64_t kpmm_alloc_page(void);      /* phys == VA to use; 0 = exhausted */
/* 32-bit DMA masters (the ICH9 EHCI: every queue structure and buffer
 * it walks is a 32-bit PA field) can only address the low 4 GiB: a
 * page handed out above the line is fetched by the engine from the
 * aliased low-word page. This scans the low 4 GiB only. */
uint64_t kpmm_alloc_page32(void);
uint64_t kpmm_free32_count(void);    /* free pages below 4 GiB           */
void     kpmm_free_page(uint64_t phys);
/* npages physically contiguous pages (the PRDT contract for multi-page
 * DMA buffers); 0 when the window cannot satisfy the run */
uint64_t kpmm_alloc_contig(uint32_t npages);
void     kpmm_free_contig(uint64_t phys, uint32_t npages);
uint64_t kpmm_free_count(void);      /* popcount over the bitmap         */
uint64_t kpmm_total_count(void);     /* pages the init freed (pre-reserve) */
