/*
 * Velox OS - virtual memory: Velox owns the page tables (v0.4).
 *
 * Building the tables from scratch would mean guessing the firmware's
 * memory types (the GOP framebuffer must stay uncacheable, device MMIO
 * must not become cacheable), so instead we copy the firmware's PML4
 * verbatim and patch one thing into our copy:
 *
 *   - a higher-half window maps the kernel image with read-only text,
 *     and execution is switched into it by mm_enter_highhalf()
 *
 * Everything else - identity mapping, memory types, firmware structures -
 * is the firmware's own, unchanged. The identity alias stays mapped so
 * UEFI protocol pointers keep working until ExitBootServices (v1.0).
 *
 * The low 2 MiB is deliberately left mapped. v0.4 briefly unmapped it as
 * a "NULL guard", but real firmware depends on that region - AMI's
 * keyboard driver reads the BIOS data area (0x400..0x4FF) - so the guard
 * turned every keypress into a #PF. See mm_init() for the full story.
 */
#include "mm.h"
#include "uefi.h"
#include "console.h"
#include "printf.h"
#include "panic.h"
#include "string.h"

/* ---- page table entry bits (x86-64) ---- */
#define PTE_P        0x001ULL   /* present */
#define PTE_W        0x002ULL   /* writable */
#define PTE_PCD      0x010ULL   /* page cache disable: device MMIO */
#define PTE_ADDR_MASK (((1ULL << 52) - 1) & ~0xFFFULL)   /* bits 51:12 */
#define PDE_PSE      0x080ULL   /* 2 MiB / 1 GiB large page */

/* PE header fields we need (little-endian, packed) */
typedef struct {
    UINT16 e_magic;
    UINT8  _pad0[58];
    UINT32 e_lfanew;            /* 0x3C: PE header offset */
} __attribute__((packed)) dos_t;

typedef struct {
    UINT8  name[8];
    UINT32 virtual_size;        /* 0x08 */
    UINT32 virtual_addr;        /* 0x0C */
    UINT32 raw_size;            /* 0x10 */
    UINT8  _pad[16];
    UINT32 characteristics;     /* 0x24 */
} __attribute__((packed)) sec_t;

#define SEC_CNT_CODE 0x20000000u

/* ---- our copies / new tables ---- */
static UINT64 pml4[512]   __attribute__((aligned(4096)));
static UINT64 pdpt_hi[512] __attribute__((aligned(4096)));
static UINT64 pd_hi[4]    __attribute__((aligned(4096)));
static UINT64 ipt_hi[4][512] __attribute__((aligned(4096)));
#define HI_MAX_PAGES (4 * 512)           /* 8 MiB high window */

/* ---- recorded state (for the `mm` command) ----
 * g_cr3 is volatile so the optimizer cannot forward the (runtime)
 * address of pml4 into mm_cr3() and print the high-alias form */
static volatile UINT64 g_cr3;
static UINT64 g_high, g_delta, g_img_base, g_img_size;
static int    g_hole, g_text_ro;
/* first free 4 KiB slot in the high window (image occupies slots
 * 0..g_img_size/4096-1); mm_map_mmio hands out slots from here up */
static UINT64 g_hi_slot;
/* the image's end slot, recorded once at mm_init: the hard floor below
 * which MMIO mappings must never fall. g_hi_slot is only ever set here
 * and advanced forward, so a value below this floor means the variable
 * was corrupted; mm_map_mmio restores it rather than handing out a slot
 * that would alias the image (seen once under QEMU/TCG: g_hi_slot read
 * as 0, the MMIO mapping landed on the image's page 0, and AHCI
 * "registers" came back as the PE DOS header, cap=0x00785a4d with "MZ"
 * in the low half-word). */
static UINT64 g_mmio_floor;

extern void mm_after_switch(void);   /* in main.c: rest of bring-up */
extern EFI_STATUS efi_main(EFI_HANDLE image, EFI_SYSTEM_TABLE *st);

static UINT64 read_cr3(void)
{
    UINT64 v;
    __asm__ volatile ("mov %%cr3, %0" : "=r" (v));
    return v;
}

static void load_cr3(UINT64 v)
{
    __asm__ volatile ("mov %0, %%cr3" :: "r" (v) : "memory");
}

/* find the image base by scanning down from efi_main's page for the
 * DOS header: every page above 1 MiB is mapped, so the scan cannot
 * fault, and a real MZ is confirmed by the PE signature it points at
 * (the pages in between are headers and the start of .text) */
static UINT64 find_image_base(void)
{
    UINT64 p = (UINT64)(UINTN)efi_main & ~0xFFFULL;

    while (p > 0x100000) {
        const UINT8 *h = (const UINT8 *)(UINTN)p;

        if (h[0] == 'M' && h[1] == 'Z') {
            UINT32 off = *(const UINT32 *)(p + 0x3C);
            if (off > 0 && off < 0x10000 &&
                *(const UINT32 *)(p + off) == 0x00004550)  /* "PE\0\0" */
                return p;
        }
        p -= 0x1000;
    }
    panic("mm: image base not found");
}

/* map [virt, virt+n) -> [phys, phys+n) in ipt_hi with per-page
 * read-only text; returns 1 if any code page was seen */
static int map_image_high(UINT64 virt, UINT64 phys, UINT64 size,
                          const sec_t *secs, int nsecs)
{
    UINT64 npages = (size + 4095) / 4096;
    int    saw_code = 0;

    (void)virt;                    /* high window always starts at 0 */

    if (npages > HI_MAX_PAGES)
        panic("mm: image too large for high window");

    for (UINT64 i = 0; i < npages; i++) {
        UINT64 va = i * 4096;
        int    code = 0;

        for (int s = 0; s < nsecs; s++) {
            UINT64 rva = secs[s].virtual_addr;
            UINT64 sz  = secs[s].virtual_size ? secs[s].virtual_size
                                              : secs[s].raw_size;
            if (va < rva + sz && rva < va + 4096 &&
                (secs[s].characteristics & SEC_CNT_CODE)) {
                code = 1;
                break;
            }
        }
        ipt_hi[i >> 9][i & 511] = (phys + va) | PTE_P | (code ? 0 : PTE_W);
        if (code)
            saw_code = 1;
    }
    return saw_code;
}

void mm_init(void)
{
    UINT64 cr3   = read_cr3() & PTE_ADDR_MASK;
    UINT64 img   = find_image_base();
    const dos_t *dos = (const dos_t *)img;
    const UINT8 *nt  = (const UINT8 *)(UINTN)(img + dos->e_lfanew);
    const UINT8 *coff = nt + 4;
    const sec_t *secs;
    int          nsecs;
    UINT64       hi = 0, hi_idx = 0;

    if (*(const UINT32 *)nt != 0x00004550)          /* "PE\0\0" */
        panic("mm: bad PE header at image base");

    nsecs = *(const UINT16 *)(coff + 2);
    {
        UINT32 opt_size = *(const UINT16 *)(coff + 16);
        secs = (const sec_t *)(coff + 20 + opt_size);
    }
    if (nsecs < 1 || nsecs > 96)
        panic("mm: implausible section count %d", nsecs);

    /* image extent: SizeOfImage from the optional header (the loaded
     * footprint; file-only sections like .debug must not count) */
    {
        const UINT8 *opt = coff + 20;
        g_img_base = img;
        g_img_size = *(const UINT32 *)(opt + 0x38);
    }
    g_img_size = (g_img_size + 4095) & ~0xFFFULL;
    g_hi_slot  = g_img_size / 4096;    /* image owns slots [0, g_hi_slot) */
    g_mmio_floor = g_hi_slot;          /* MMIO must never drop below this */

    /* copy the firmware's PML4 verbatim */
    velox_memcpy(pml4, (const void *)cr3, 4096);
    g_cr3 = (UINT64)(UINTN)pml4;

    /* Low 2 MiB: left mapped exactly as the firmware set it up.
     *
     * v0.4 used to unmap this region as a "NULL guard" so that NULL and
     * low-pointer dereferences would fault (#PF, CR2 = 0) instead of
     * silently corrupting memory. Real firmware depends on it, though:
     * on an AMI board the keyboard driver reads the BIOS data area, and
     * the guard turned every keypress into a page fault (captured live:
     * CR2 = 0x496, a read inside 0x400..0x4FF, RIP in firmware code).
     * OVMF's pure-UEFI keyboard driver never touches low memory, which
     * is why this never showed under emulation. NULL (0x0) and the BIOS
     * data area (0x400..) share page 0, so the guard cannot coexist with
     * that firmware access - reliability on real hardware wins and the
     * guard is removed. A later revision may re-add NULL detection with
     * a fault handler that maps-and-retries only when the faulting RIP
     * is firmware rather than Velox. */
    if (!(pml4[0] & PTE_P))
        g_hole = 2;                    /* firmware left it unmapped */
    else
        g_hole = 0;                    /* mapped; NULL guard disabled */

    /* higher-half window: first candidate PML4 slot the firmware does
     * not use; map the image with read-only text */
    {
        static const UINT64 cand[] = {
            0xFFFF800000000000ULL, 0xFFFFC00000000000ULL,
            0xFFFFE00000000000ULL, 0xFFFFFFFF00000000ULL,
        };
        for (unsigned i = 0; i < sizeof(cand) / sizeof(cand[0]); i++) {
            UINT64 idx = (cand[i] >> 39) & 0x1FF;
            if (!pml4[idx]) {
                hi = cand[i];
                hi_idx = idx;
                break;
            }
        }
    }
    if (!hi)
        panic("mm: no free higher-half window");

    g_high  = hi;
    g_delta = hi - img;
    g_text_ro = map_image_high(hi, img, g_img_size, secs, nsecs);

    pml4[hi_idx]  = (UINT64)(UINTN)pdpt_hi | PTE_P | PTE_W;
    /* PDPT index inside the window: bits 30..38 of the base. Zero for
     * the 512-GiB-aligned candidates, but 508 for 0xFFFFFFFF00000000 -
     * there those bits are sign extension, not zero, so wiring only
     * pdpt_hi[0] leaves the window unreachable (caught by a 4-deep
     * chain: #PF instruction-fetch at the window's first code page). */
    pdpt_hi[(hi >> 30) & 0x1FF] = (UINT64)(UINTN)pd_hi | PTE_P | PTE_W;
    for (int pt = 0; pt < 4; pt++)
        pd_hi[pt] = (UINT64)(UINTN)ipt_hi[pt] | PTE_P | PTE_W;

    load_cr3(g_cr3);
}

void mm_enter_highhalf(UINT64 delta);  /* in stubs.S: asm trampoline */

/* ---- accessors ---- */
UINT64  mm_cr3(void)        { return g_cr3; }
UINT64  mm_high_base(void)  { return g_high; }
UINT64  mm_high_delta(void) { return g_delta; }
UINT64  mm_image_base(void) { return g_img_base; }
UINT64  mm_image_size(void) { return g_img_size; }
int     mm_hole(void)       { return g_hole; }
int     mm_text_ro(void)    { return g_text_ro; }

/* Fault-free presence walk of the live page tables for one virtual
 * address: PML4 -> PDPT -> PD (honoring PSE big pages) -> PT. The walk
 * starts at the current CR3 and touches only page-table pages, which
 * are mapped by definition (the CPU itself walks them on every
 * access), so it can never fault itself - that is the point: the
 * exception diagnostics use it to decide whether the faulting
 * RIP/RSP are safe to read. Walking the live CR3 (rather than a
 * private copy) keeps the answer truthful at every boot stage,
 * including before mm_init() has installed our own tables. */
int mm_va_readable(UINT64 va)
{
    UINT64 *tbl = (UINT64 *)(UINTN)(read_cr3() & 0x000FFFFFFFFFF000ULL);
    UINT64  ent;

    for (int shift = 39; shift >= 21; shift -= 9) {
        ent = tbl[(va >> shift) & 0x1FF];
        if (!(ent & PTE_P))
            return 0;
        if ((shift == 30 || shift == 21) && (ent & 0x80))
            return 1;                 /* PSE: 1 GiB / 2 MiB page here */
        tbl = (UINT64 *)(UINTN)(ent & PTE_ADDR_MASK);
    }
    ent = tbl[(va >> 12) & 0x1FF];
    return (ent & PTE_P) ? 1 : 0;
}

/* Map a physical device range into the high window, uncached and
 * writable (MMIO: PTE.PCD keeps the mapping out of the caches, which
 * matters for register blocks whose contents change under us). Slots
 * are never reused, so no stale TLB entry can exist for them; the
 * invlpg is belt-and-braces for slots a previous mapping may have
 * touched (it cannot - g_hi_slot only moves forward). */
UINT64 mm_map_mmio(UINT64 phys, UINT64 size)
{
    UINT64 npages = (size + 4095) / 4096;
    UINT64 slot0, va;

    /* g_hi_slot only ever moves forward from the image's end, so a
     * value below the floor means it was corrupted. Reset the frontier
     * instead of handing out a slot that would alias the image - see the
     * g_mmio_floor comment. */
    if (g_hi_slot < g_mmio_floor)
        g_hi_slot = g_mmio_floor;
    slot0 = g_hi_slot;

    if (slot0 + npages > HI_MAX_PAGES)
        panic("mm: high window exhausted mapping MMIO");

    for (UINT64 i = 0; i < npages; i++) {
        UINT64 slot = slot0 + i;
        ipt_hi[slot >> 9][slot & 511] =
            (phys + i * 4096) | PTE_P | PTE_W | PTE_PCD;
        UINT64 va = g_high + slot * 4096;
        __asm__ volatile ("invlpg (%0)" :: "r" (va) : "memory");
    }
    g_hi_slot += npages;
    va = g_high + slot0 * 4096;
    return va;
}