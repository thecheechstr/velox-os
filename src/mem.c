/*
 * Velox OS - physical memory manager.
 *
 * Builds a one-bit-per-page map of all EfiConventionalMemory the
 * firmware reports (capped at the first 8 GiB) and hands out pages
 * from it. Firmware's VirtualStart per region is honored so we always
 * return addresses the CPU can use.
 */
#include "mem.h"
#include "panic.h"
#include "printf.h"
#include "mm.h"
#include "string.h"
#include "handoff.h"

#define PMM_MAX_BYTES  (8ULL << 30)                 /* managed window */
#define PMM_MIN_BYTES  (2ULL << 20)                 /* skip the guard hole */
#define PMM_MAX_PAGES  (PMM_MAX_BYTES >> PAGE_SHIFT)
#define BITMAP_BYTES   (PMM_MAX_PAGES / 8)
#define MAX_REGIONS    64

static UINT8  bitmap[BITMAP_BYTES];   /* 1 = used, 0 = free */
static UINT64 total_ram_bytes;        /* all conventional memory, uncapped */
static UINT64 managed_pages;
static UINT64 free_pages;
static UINT64 alloc_hint;

static struct {
    UINT64 phys;
    UINT64 virt;
    UINT64 npages;
} regions[MAX_REGIONS];
static UINTN nregions;

static inline int bit_test(UINT64 idx)
{
    return (bitmap[idx >> 3] >> (idx & 7)) & 1;
}

static inline void bit_set(UINT64 idx, int used)
{
    if (used)
        bitmap[idx >> 3] |= (UINT8)(1u << (idx & 7));
    else
        bitmap[idx >> 3] &= (UINT8)~(1u << (idx & 7));
}

static UINT64 vaddr_of(UINT64 phys)
{
    for (UINTN i = 0; i < nregions; i++)
        if (phys >= regions[i].phys &&
            phys < regions[i].phys + regions[i].npages * PAGE_SIZE)
            return regions[i].virt + (phys - regions[i].phys);
    return phys;   /* firmware reported no distinct mapping: identity */
}

static UINT64 phys_of(UINT64 virt)
{
    for (UINTN i = 0; i < nregions; i++)
        if (virt >= regions[i].virt &&
            virt < regions[i].virt + regions[i].npages * PAGE_SIZE)
            return regions[i].phys + (virt - regions[i].virt);
    return virt;
}

/* One GetMemoryMap + walk pass: query the size, fetch the map, walk the
 * descriptors and clear the bitmap for every conventional region inside
 * the managed window. Returns the usable page count. A valid firmware
 * map always carries conventional RAM above 2 MiB, so 0 means the
 * descriptor buffer came back empty or corrupted - the caller retries
 * with a fresh buffer before giving up. */
static UINT64 mem_walk_once(void)
{
    EFI_MEMORY_DESCRIPTOR *map = NULL;
    UINTN  size = 0, map_key = 0, desc_size = 0;
    UINT32 desc_ver = 0;
    UINT8 *p, *end;
    int    got_map = 0;

    /* bitmap starts fully "used"; conventional memory clears bits */
    velox_memset(bitmap, 0xFF, sizeof(bitmap));

    /* GetMemoryMap: query size, allocate, fetch (retry if map changed) */
    for (UINTN tries = 0; tries < 8; tries++) {
        EFI_STATUS st = gBS->GetMemoryMap(&size, map, &map_key,
                                          &desc_size, &desc_ver);
        if (st == EFI_SUCCESS) {
            got_map = 1;
            break;
        }
        if (st != EFI_BUFFER_TOO_SMALL)
            panic("GetMemoryMap failed: 0x%016llx", (unsigned long long)st);
        if (map)
            gBS->FreePool(map);
        map = NULL;
        st = gBS->AllocatePool(MEM_LOADER_DATA, size + PAGE_SIZE, (void **)&map);
        if (st != EFI_SUCCESS || !map)
            panic("cannot allocate memory map buffer");
    }
    if (!got_map)
        panic("GetMemoryMap never succeeded");

    p   = (UINT8 *)map;
    end = p + size;

    while (p + sizeof(EFI_MEMORY_DESCRIPTOR) <= end) {
        EFI_MEMORY_DESCRIPTOR *d = (EFI_MEMORY_DESCRIPTOR *)p;

        if (d->Type == MEM_CONVENTIONAL) {
            UINT64 pstart = d->PhysicalStart;
            UINT64 pend   = pstart + d->NumberOfPages * PAGE_SIZE;
            UINT64 lo, hi, i0, i1;

            total_ram_bytes += d->NumberOfPages * PAGE_SIZE;

            lo = pstart < PMM_MAX_BYTES ? pstart : PMM_MAX_BYTES;
            hi = pend < PMM_MAX_BYTES ? pend : PMM_MAX_BYTES;
            /* the firmware may report conventional memory below 2 MiB;
             * that region holds firmware/BIOS structures (IVT, BIOS data
             * area, EBDA) and a zero virtual address must never be handed
             * out, so the managed window starts at 2 MiB */
            if (lo < PMM_MIN_BYTES)
                lo = PMM_MIN_BYTES;
            if (hi <= lo)
                goto next;

            if (nregions < MAX_REGIONS) {
                UINT64 virt = d->VirtualStart;
                /* VirtualStart == 0 is not a usable mapping; treat as
                 * identity (boot services run with phys == virt anyway) */
                if (virt == 0)
                    virt = pstart;
                regions[nregions].phys   = pstart;
                regions[nregions].virt   = virt;
                regions[nregions].npages = d->NumberOfPages;
                nregions++;
            }
            i0 = lo >> PAGE_SHIFT;
            i1 = hi >> PAGE_SHIFT;
            for (UINT64 i = i0; i < i1; i++)
                bit_set(i, 0);
            managed_pages += i1 - i0;
            free_pages    += i1 - i0;
        }
    next:
        p += desc_size ? desc_size : sizeof(EFI_MEMORY_DESCRIPTOR);
    }

    gBS->FreePool(map);
    return managed_pages;
}

/* Reserve [phys, phys+bytes) in the PMM: mark every page used so no
 * allocation can ever hand it out (v1.0: the preloader writes the
 * kernel image and the handoff page there directly, outside the
 * allocator; see handoff.h). Pages the walk already marked used (the
 * bitmap starts fully used) are left alone - no double accounting. */
static void mem_reserve(UINT64 phys, UINT64 bytes)
{
    UINT64 i0 = phys >> PAGE_SHIFT;
    UINT64 i1 = (phys + bytes + PAGE_SIZE - 1) >> PAGE_SHIFT;

    if (i1 > PMM_MAX_PAGES)
        i1 = PMM_MAX_PAGES;
    for (UINT64 i = i0; i < i1; i++) {
        if (!bit_test(i)) {
            bit_set(i, 1);
            free_pages--;
        }
    }
}

void mem_init(void)
{
    /* A valid firmware map always reports conventional RAM above 2 MiB,
     * so a walk that finds nothing usable means the descriptor buffer
     * was corrupted in transit (observed intermittently under QEMU: the
     * "no usable memory" panic, ~1 boot in 3 on one build). Refetch
     * with a fresh buffer up to two more times - if the corruption was
     * transient the machine boots anyway instead of halting - and only
     * panic when three passes in a row come up empty. */
    for (int attempt = 0; ; attempt++) {
        UINT64 usable = mem_walk_once();

        if (usable > 0) {
            /* v1.0: keep the preloader->kernel handoff region and the
             * kernel load window out of the allocator forever */
            mem_reserve(VELOX_HANDOFF_PHYS,
                        VELOX_HANDOFF_PAGES * PAGE_SIZE);
            mem_reserve(VELOX_KERNEL_PHYS, VELOX_KERNEL_MAX);
            return;
        }
        if (attempt >= 2)
            panic("no usable memory found in firmware memory map");
        cprintf("[mem] attempt %d: firmware map yielded no usable memory"
                " - refetching\n", attempt + 1);
        /* reset PMM state for a clean retry: a failed pass could have
         * accumulated total_ram_bytes before finding nothing usable */
        total_ram_bytes = 0;
        managed_pages   = 0;
        free_pages      = 0;
        nregions        = 0;
    }
}

UINT64 mem_alloc_page(void)
{
    UINT64 idx, start;

    /* scan from the hint, wrapping once */
    start = alloc_hint;
    for (UINTN pass = 0; pass < 2; pass++) {
        for (idx = start; idx < PMM_MAX_PAGES; idx++) {
            if (!bit_test(idx)) {
                bit_set(idx, 1);
                free_pages--;
                alloc_hint = idx + 1;
                return vaddr_of(idx << PAGE_SHIFT);
            }
        }
        start = 0;
    }
    panic("out of physical memory");
}

UINT64 mem_alloc_pages(UINT64 npages)
{
    if (npages == 0)
        return 0;

    {
        UINT64 run_start = 0, run_len = 0;

        for (UINT64 i = 0; i <= PMM_MAX_PAGES; i++) {
            int free_bit = (i < PMM_MAX_PAGES) && !bit_test(i);

            if (free_bit) {
                if (run_len == 0)
                    run_start = i;
                run_len++;
            } else {
                if (run_len >= npages) {
                    for (UINT64 j = run_start; j < run_start + npages; j++)
                        bit_set(j, 1);
                    free_pages -= npages;
                    return vaddr_of(run_start << PAGE_SHIFT);
                }
                run_len = 0;
            }
        }
    }
    /* exhaustion is fatal: every caller needs its pages to function */
    panic("mem_alloc_pages: no contiguous run of %llu pages free",
          (unsigned long long)npages);
}

void mem_free_page(UINT64 vaddr)
{
    UINT64 idx = phys_of(vaddr) >> PAGE_SHIFT;

    if (idx >= PMM_MAX_PAGES)
        panic("mem_free_page: address outside managed window");
    if (!bit_test(idx))
        panic("mem_free_page: double free of page 0x%016llx",
              (unsigned long long)vaddr);
    bit_set(idx, 0);
    free_pages++;
}

UINT64 mem_total_ram(void)    { return total_ram_bytes; }
UINT64 mem_managed_bytes(void){ return managed_pages * PAGE_SIZE; }
UINT64 mem_free_pages(void)   { return free_pages; }
UINT64 mem_used_pages(void)   { return managed_pages - free_pages; }

UINT64 mem_phys_of(UINT64 vaddr) { return phys_of(vaddr); }

UINTN mem_region_count(void) { return nregions; }

void mem_region(UINTN i, UINT64 *phys, UINT64 *virt, UINT64 *npages)
{
    if (i >= nregions) {
        if (phys) *phys = 0;
        if (virt) *virt = 0;
        if (npages) *npages = 0;
        return;
    }
    if (phys)   *phys   = regions[i].phys;
    if (virt)   *virt   = regions[i].virt;
    if (npages) *npages = regions[i].npages;
}
