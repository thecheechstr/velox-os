/*
 * Velox v1.0 kernel - M1 milestone: the machine is ours.
 *
 * Entered by the preloader's bootk with RDI = the handoff page's
 * physical address (see src/handoff.h). No firmware in sight: the
 * handoff page - memory map, framebuffer, TSC calibration, firmware
 * identity - is the only record of the boot environment, read through
 * the inherited identity mapping. This milestone validates the
 * handoff, reports what it received, and parks; the interactive
 * kernel (PMM rebuild, gfx, input) starts at M2.
 */
#include <stdint.h>
#include "handoff.h"
#include "kser.h"

static void puts_hex(uint64_t v)
{
    static const char digits[] = "0123456789abcdef";
    char buf[17];
    int i;

    buf[16] = '\0';
    for (i = 16; i > 0; i--) {
        buf[i - 1] = digits[v & 0xF];
        v >>= 4;
    }
    kser_write(buf);
}

static void puts_dec(uint64_t v)
{
    char buf[21];
    int i = 20;

    buf[i] = '\0';
    if (!v)
        buf[--i] = '0';
    while (v) {
        buf[--i] = (char)('0' + (v % 10));
        v /= 10;
    }
    kser_write(&buf[i]);
}

void kmain(uint64_t handoff_phys)
{
    const volatile velox_handoff_t *h =
        (const volatile velox_handoff_t *)(uintptr_t)handoff_phys;

    kser_init();

    kser_write("\n==============================================\n");
    kser_write(" VELOX KERNEL 1.0-M1\n");
    kser_write(" flat binary @ 0x400000 - no firmware in sight\n");
    kser_write("==============================================\n");

    if (!h || h->magic != VELOX_HANDOFF_MAGIC ||
        h->version != VELOX_HANDOFF_VERSION) {
        kser_write("handoff: BAD magic/version - cannot continue\n");
        goto halt;
    }

    kser_write("handoff: OK (VLXH v");
    puts_dec(h->version);
    kser_write(")\n");
    kser_write("  memmap    ");
    puts_dec(h->memmap_desc_count);
    kser_write(" descriptors x ");
    puts_dec(h->memmap_desc_size);
    kser_write(" bytes\n");
    kser_write("  tsc       ");
    puts_dec(h->tsc_hz / 1000000);
    kser_write(" MHz\n");
    if (h->fb_phys) {
        kser_write("  fb        0x");
        puts_hex(h->fb_phys);
        kser_write(" ");
        puts_dec(h->fb_width);
        kser_write("x");
        puts_dec(h->fb_height);
        kser_write(" stride ");
        puts_dec(h->fb_stride);
        kser_write(" fmt ");
        puts_dec(h->fb_pixfmt);
        kser_write("\n");
    } else {
        kser_write("  fb        none (serial-only)\n");
    }
    kser_write("  kernel    ");
    puts_dec(h->kernel_size);
    kser_write(" bytes @ 0x");
    puts_hex(h->kernel_phys);
    kser_write("\n");
    {
        /* copy the vendor string out of the volatile handoff page
         * first: one read, and kser_write gets a plain const char * */
        char fw[64];
        unsigned i;

        for (i = 0; i < sizeof(fw) - 1 && h->fw_vendor[i]; i++)
            fw[i] = h->fw_vendor[i];
        fw[i] = '\0';
        kser_write("  firmware  ");
        kser_write(fw);
    }
    kser_write(" (rev 0x");
    puts_hex(h->fw_revision);
    kser_write(")\n");

    /* the memory map is the kernel's future PMM input: spot-check it
     * the way the kernel will consume it (descriptor-stride walk;
     * Type is the first field of EFI_MEMORY_DESCRIPTOR). First verify
     * the array really fits the handoff region before walking it. */
    if (h->memmap_desc_count > VELOX_HANDOFF_MEMMAP_MAX ||
        h->memmap_desc_size < 16 ||
        sizeof(*h) + h->memmap_desc_count * h->memmap_desc_size >
            VELOX_HANDOFF_PAGES * 4096ull) {
        kser_write("handoff: memmap does not fit the region - stopping\n");
        goto halt;
    }
    {
        const uint8_t *mm =
            (const uint8_t *)(uintptr_t)handoff_phys + sizeof(*h);
        uint64_t left = h->memmap_desc_count;
        uint64_t conv = 0;

        while (left--) {
            if (mm[0] == 7 /* EfiConventionalMemory */)
                conv++;
            mm += h->memmap_desc_size;
        }
        kser_write("  memmap    ");
        puts_dec(conv);
        kser_write(" conventional descriptors\n");
    }

    kser_write("\nM1: the kernel owns the machine - halting.\n");
    kser_write("power-cycle to return to Velox.\n");

halt:
    for (;;) {
        __asm__ volatile ("cli");
        __asm__ volatile ("hlt");
    }
}