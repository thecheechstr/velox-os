/*
 * Velox v1.0 kernel - M2.1: the machine is ours, and we run it.
 *
 * Entered by the preloader's bootk with RDI = the handoff page's
 * physical address (see src/handoff.h). This milestone turns the M1
 * "validate and halt" skeleton into a working kernel foundation:
 *
 *   1. validate the handoff (v1 or v2 - a v1 preloader, like the
 *      frozen USB-stick one, simply hands over zero fb masks)
 *   2. bring up the serial console - the lifeline
 *   3. rebuild the physical memory manager from the handoff memmap
 *   4. build the kernel's own identity page tables and switch CR3
 *      (from here on the preloader's paging is gone for good)
 *   5. light up the framebuffer console when one exists
 *   6. report, then hand the machine to the serial shell
 *
 * M2.2 (AHCI) and M2.3+ (USB) build on exactly this.
 */
#include <stdint.h>
#include "handoff.h"
#include "kser.h"
#include "kcon.h"
#include "kprintf.h"
#include "kpmm.h"
#include "kmmu.h"
#include "kgfx.h"
#include "kusb.h"
#include "kpci.h"
#include "kshell.h"
#include "ktime.h"
#include "kexc.h"
#include "ktick.h"

static void puts_hex(uint64_t v)
{
    kprintf("0x%llx", (unsigned long long)v);
}

void kmain(uint64_t handoff_phys)
{
    /* the handoff page is immutable from here on (the preloader is
     * gone), so a plain pointer is honest; no volatile needed */
    const velox_handoff_t *h =
        (const velox_handoff_t *)(uintptr_t)handoff_phys;

    kcon_init();
    /* exception handlers first: from here on every fault prints a
     * diagnostic instead of triple-faulting into silence (the lesson
     * of the first real-hardware USB run) */
    kexc_init();
    /* IDT gate for the PIT tick (inert while IF=0 and IRQ0 is masked
     * - the shell's `tick <hz>` is what brings it alive; ktick.h) */
    ktick_init();
    kprintf("\n==============================================\n");
    kprintf(" VELOX KERNEL 1.0-M2\n");
    kprintf(" flat binary @ 0x400000 - no firmware in sight\n");
    kprintf("==============================================\n");

    if (!h || h->magic != VELOX_HANDOFF_MAGIC ||
        (h->version != 1 && h->version != 2)) {
        kprintf("handoff: BAD magic/version - cannot continue\n");
        goto halt;
    }

    kprintf("handoff: OK (VLXH v%llu%s)\n",
            (unsigned long long)h->version,
            h->version == 1 ? ", v1: no fb masks" : "");
    kprintf("  memmap    %llu descriptors x %llu bytes\n",
            (unsigned long long)h->memmap_desc_count,
            (unsigned long long)h->memmap_desc_size);
    kprintf("  tsc       %llu MHz\n",
            (unsigned long long)(h->tsc_hz / 1000000));
    if (h->fb_phys) {
        kprintf("  fb        ");
        puts_hex(h->fb_phys);
        kprintf(" %ux%u stride %u fmt %u\n",
                (unsigned)h->fb_width, (unsigned)h->fb_height,
                (unsigned)h->fb_stride, (unsigned)h->fb_pixfmt);
    } else {
        kprintf("  fb        none (serial-only)\n");
    }
    kprintf("  kernel    %llu bytes @ ",
            (unsigned long long)h->kernel_size);
    puts_hex(h->kernel_phys);
    kprintf("\n  firmware  ");
    {
        /* copy the vendor string out of the handoff page first: one
         * read, and kprintf gets a plain const char * */
        char fw[64];
        unsigned i;

        for (i = 0; i < sizeof(fw) - 1 && h->fw_vendor[i]; i++)
            fw[i] = h->fw_vendor[i];
        fw[i] = '\0';
        kprintf("%s (rev 0x%08x)\n", fw, h->fw_revision);
    }

    /* the memory map is the PMM input: spot-check it the way kpmm
     * consumes it before trusting it. First verify the array really
     * fits the handoff region, then walk it. */
    if (h->memmap_desc_count > VELOX_HANDOFF_MEMMAP_MAX ||
        h->memmap_desc_size < sizeof(kmem_desc_t) ||
        sizeof(*h) + h->memmap_desc_count * h->memmap_desc_size >
            VELOX_HANDOFF_PAGES * 4096ull) {
        kprintf("handoff: memmap does not fit the region - stopping\n");
        goto halt;
    }

    /* --- PMM, then the kernel's own paging -------------------------- */
    ktime_init(h->tsc_hz);
    kpmm_init(h);
    if (!kmmu_init(h)) {
        kprintf("kmmu: page-table setup failed - halting\n");
        goto halt;
    }
    kprintf("mmu:   own page tables live (identity, CR3 switched)\n");

    /* --- framebuffer console (no-op when serial-only) --------------- */
    if (kcon_gfx(h)) {
        kprintf("gfx:   framebuffer console %ux%u\n",
                (unsigned)kgfx_width(), (unsigned)kgfx_height());
        kgfx_set_cursor_hook(khid_cursor_hook);
    } else
        kprintf("gfx:   serial-only\n");

    kprintf("pmm:   %llu/%llu pages free\n",
            (unsigned long long)kpmm_free_count(),
            (unsigned long long)kpmm_total_count());

    /* --- one PCI sweep so the boot log shows what was found --------- */
    {
        int n = pci_scan();

        kprintf("pci:   %d device(s) enumerated\n", n);
    }

    kprintf("\nM2.1: kernel owns the machine - shell online.\n");
    kcon_write("velox> ");
    kshell_run(h);
    /* not reached */

halt:
    for (;;) {
        __asm__ volatile ("cli");
        __asm__ volatile ("hlt");
    }
}
