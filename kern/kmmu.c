/*
 * Velox v1.0 kernel - own page tables (see kmmu.h).
 *
 * Table storage is static .bss (entry.S has zeroed it by the time
 * kmain runs): one PML4, one PML3, and 16 PML1 tables of 512 2 MiB
 * entries each = 18 pages = 72 KiB, well inside the kernel window.
 * Physical == virtual, so every entry stores a physical address that
 * is also its own virtual address.
 *
 * The switch itself: CR4.PSE must be set for 2 MiB pages to be
 * decoded in long mode (firmware leaves it off), then CR3, then a
 * re-read of the handoff magic through the new mapping proves the
 * identity map is live before anything else runs on it.
 *
 * NX is deliberately not enabled (CR4.NXE stays off, PDEs carry no
 * NX bit): text and data share one mapping. That is a later
 * hardening step, not an M2.1 concern.
 */
#include "kmmu.h"
#include "kser.h"
#include "kpci.h"

#define PTE_P    0x001ULL          /* present                          */
#define PTE_W    0x002ULL          /* writable                         */
#define PTE_PCD  0x010ULL          /* page cache disable: device MMIO  */
#define PTE_PSE  0x080ULL          /* 2 MiB large page (in a PDE)      */
#define CR4_PSE  0x0000000000000010ULL

#define KMMU_PD_COUNT  (KMMU_MAP_MAX >> 30)   /* 16 GiB / 1 GiB per PML1 */

static uint64_t kmmu_pml4[512] __attribute__((aligned(4096)));
static uint64_t kmmu_pdpt[512] __attribute__((aligned(4096)));
static uint64_t kmmu_pd[KMMU_PD_COUNT][512] __attribute__((aligned(4096)));

static inline uint64_t kmmu_pa(const void *p)
{
    return (uint64_t)(uintptr_t)p;      /* identity: VA == PA */
}

static void kmmu_cr4_pse_on(void)
{
    uint64_t cr4;

    __asm__ volatile ("mov %%cr4, %0" : "=r" (cr4));
    if (!(cr4 & CR4_PSE)) {
        cr4 |= CR4_PSE;
        __asm__ volatile ("mov %0, %%cr4" :: "r" (cr4) : "memory");
    }
}

/* map every 2 MiB block in [lo, hi) with the given entry value;
 * `uc` upgrades an existing write-back entry to uncached but never
 * downgrades uncached to write-back (the framebuffer rule below
 * relies on uncached winning) */
static void kmmu_map(uint64_t lo, uint64_t hi, uint64_t ent, int uc)
{
    lo &= ~0x1FFFFFULL;
    hi = (hi + 0x1FFFFFULL) & ~0x1FFFFFULL;
    if (hi > KMMU_MAP_MAX)
        hi = KMMU_MAP_MAX;

    for (uint64_t b = lo; b < hi; b += 0x200000ull) {
        uint64_t *pd = kmmu_pd[b >> 30];
        uint64_t idx = (b >> 21) & 0x1FF;

        if (uc && (pd[idx] & (PTE_P | PTE_PCD)) == (PTE_P | PTE_PCD))
            continue;               /* already uncached */
        /* a PSE entry is the block's physical base OR'd with the
         * flags - identity paging means base == block address */
        pd[idx] = b | ent;
    }
}

/* PCI BARs: the firmware memory map does not reliably describe device
 * BARs, and the kernel's drivers touch ABAR/USB registers directly, so
 * map every assigned memory BAR uncached here. The all-1s size probe
 * is the standard post-handoff technique: the kernel owns the machine
 * and no driver is running yet, so nothing can race the probe. */
static void kmmu_map_pci_bars(void)
{
    for (uint32_t bus = 0; bus < 256; bus++) {
        for (uint32_t dev = 0; dev < 32; dev++) {
            for (uint32_t func = 0; func < 8; func++) {
                uint32_t vd = pci_cfg32((uint8_t)bus, (uint8_t)dev,
                                        (uint8_t)func, 0);
                int bar = 0;

                if (vd == 0xFFFFFFFFu)
                    continue;
                while (bar < 6) {
                    uint32_t lo = pci_cfg32((uint8_t)bus, (uint8_t)dev,
                                            (uint8_t)func,
                                            (uint8_t)(0x10 + bar * 4));
                    uint64_t base, size;
                    int is64 = ((lo & 0x6u) == 0x4u);
                    int b = bar;

                    bar += is64 ? 2 : 1;   /* 64-bit pairs span two */
                    if (lo & 0x1u)
                        continue;          /* I/O BAR: ports, not mem */
                    base = pci_bar((uint8_t)bus, (uint8_t)dev,
                                   (uint8_t)func, b);
                    if (!base)
                        continue;          /* unassigned */
                    size = pci_bar_size((uint8_t)bus, (uint8_t)dev,
                                        (uint8_t)func, b);
                    if (!size)
                        size = 0x1000;     /* probe failed: assume a page */
                    kmmu_map(base, base + size,
                             PTE_P | PTE_W | PTE_PCD | PTE_PSE, 1);
                }
            }
        }
    }
}

int kmmu_init(const velox_handoff_t *h)
{
    /* --- skeleton: PML4 -> PML3 -> 16 x PML1 ----------------------- */
    kmmu_pml4[0] = kmmu_pa(kmmu_pdpt) | PTE_P | PTE_W;
    for (uint64_t g = 0; g < KMMU_PD_COUNT; g++)
        kmmu_pdpt[g] = kmmu_pa(kmmu_pd[g]) | PTE_P | PTE_W;

    /* --- pass 1: RAM (and the ACPI tables the later milestones will
     * read) as write-back; pass 2 upgrades device MMIO to uncached.
     * Two passes so MMIO always wins a block it shares with RAM. --- */
    for (int pass = 0; pass < 2; pass++) {
        for (uint64_t i = 0; i < h->memmap_desc_count; i++) {
            const kmem_desc_t *d = kmem_desc_at(h, i);

            if (!d)
                continue;

            if (pass == 0) {
                if (d->type != KMEM_CONVENTIONAL &&
                    d->type != KMEM_ACPI_RECLAIM &&
                    d->type != KMEM_ACPI_NVS)
                    continue;
                kmmu_map(d->phys_start,
                         d->phys_start + d->n_pages * KPMM_PAGE_SIZE,
                         PTE_P | PTE_W | PTE_PSE, 0);
            } else {
                if (d->type != KMEM_MMIO)
                    continue;
                kmmu_map(d->phys_start,
                         d->phys_start + d->n_pages * KPMM_PAGE_SIZE,
                         PTE_P | PTE_W | PTE_PCD | PTE_PSE, 1);
            }
        }
    }

    /* --- device BARs before any driver can touch one ---------------- */
    kmmu_map_pci_bars();

    /* --- the framebuffer is uncached on every machine so far (the
     * preloader's mm.h calls this out from real-hardware experience):
     * force its blocks to uncached even when the map calls them
     * conventional --- */
    if (h->fb_phys && h->fb_height && h->fb_stride) {
        uint64_t lo = h->fb_phys;
        uint64_t hi = h->fb_phys + (uint64_t)h->fb_stride * h->fb_height;

        kmmu_map(lo, hi, PTE_P | PTE_W | PTE_PCD | PTE_PSE, 1);
    }

    /* --- the LAPIC: the kernel's tick is delivered by the local APIC
     * timer (v20: the 8259 route on this board is exhausted - any EOI
     * while the line is in service triple-faults it, and the first
     * delivery after a full ICW re-init does too), and the UEFI map
     * reports the 0xFEE00000 window as Reserved (type 1), not MMIO
     * (type 11) - map it here or the timer's MMIO access faults.
     * 0xFEE00000 is the ARCHITECTURAL xAPIC base (fixed, every
     * xAPIC-mode CPU), so map it unconditionally. ktick_init
     * follows whatever mode the firmware left (xAPIC -> this MMIO
     * window is the LAPIC; x2APIC -> the LAPIC is MSRs and this
     * window is never touched, the mapping is then inert but
     * harmless). Device attributes: PCD (uncached - it is MMIO),
     * PSE (2 MiB). */
    if (0xFEE00000ull + 0x10000ull <= KMMU_MAP_MAX)
        kmmu_map(0xFEE00000ull, 0xFEE10000ull,
                 PTE_P | PTE_W | PTE_PCD | PTE_PSE, 1);

    /* --- the kernel image must be mapped or nothing below works;
     * the preloader verified it is conventional, this is the
     * belt-and-braces check --- */
    {
        uint64_t b = h->kernel_phys & ~0x1FFFFFULL;

        if ((b >> 30) >= KMMU_PD_COUNT) {
            kser_write("kmmu: kernel image above the map cap - aborting\n");
            return 0;
        }
        if ((kmmu_pd[b >> 30][(b >> 21) & 0x1FF] & PTE_P) == 0) {
            kser_write("kmmu: kernel image not mapped - aborting\n");
            return 0;
        }
    }

    /* --- switch: CR4.PSE (2 MiB decoding), then CR3 ---------------- */
    kmmu_cr4_pse_on();
    __asm__ volatile ("mov %0, %%cr3" :: "r" (kmmu_pa(kmmu_pml4))
                      : "memory");

    /* --- prove it: re-read the handoff magic through the new map --- */
    if (((const volatile velox_handoff_t *)h)->magic != VELOX_HANDOFF_MAGIC) {
        kser_write("kmmu: handoff unreadable after CR3 switch\n");
        return 0;
    }
    return 1;
}
