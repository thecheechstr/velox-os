/*
 * Velox v1.0 kernel - PCI config access + enumeration (see kpci.h).
 *
 * The scan prints class/vendor/device with a short name for the
 * classes M2 drives; unknown classes print as hex. Class codes are
 * the standard PCI base-class/sub-class pairs (q35 + ICH9 and the
 * real AMI board both fall out of this).
 */
#include "kpci.h"
#include "kcon.h"
#include "kprintf.h"

#define PCI_ADDR    0x0CF8
#define PCI_DATA    0x0CFC
#define PCI_ENABLE  0x80000000u

static inline void pci_outl(uint16_t port, uint32_t val)
{
    __asm__ volatile ("outl %0, %1" :: "a" (val), "d" (port));
}

static inline uint32_t pci_inl(uint16_t port)
{
    uint32_t v;

    __asm__ volatile ("inl %1, %0" : "=a" (v) : "d" (port));
    return v;
}

static uint32_t pci_select(uint8_t bus, uint8_t dev, uint8_t func,
                           uint8_t off)
{
    return PCI_ENABLE | ((uint32_t)bus << 16) | ((uint32_t)dev << 11) |
           ((uint32_t)func << 8) | (off & 0xFCu);
}

uint32_t pci_cfg32(uint8_t bus, uint8_t dev, uint8_t func, uint8_t off)
{
    pci_outl(PCI_ADDR, pci_select(bus, dev, func, off));
    return pci_inl(PCI_DATA);
}

void pci_cfg_write32(uint8_t bus, uint8_t dev, uint8_t func, uint8_t off,
                     uint32_t val)
{
    pci_outl(PCI_ADDR, pci_select(bus, dev, func, off));
    pci_outl(PCI_DATA, val);
}

uint16_t pci_cfg16(uint8_t bus, uint8_t dev, uint8_t func, uint8_t off)
{
    pci_outl(PCI_ADDR, pci_select(bus, dev, func, off & ~2u));
    return (uint16_t)(pci_inl(PCI_DATA) >> ((off & 2u) * 8));
}

uint8_t pci_cfg8(uint8_t bus, uint8_t dev, uint8_t func, uint8_t off)
{
    pci_outl(PCI_ADDR, pci_select(bus, dev, func, off & ~3u));
    return (uint8_t)(pci_inl(PCI_DATA) >> ((off & 3u) * 8));
}

static const char *pci_class_name(uint8_t base, uint8_t sub)
{
    switch (base) {
    case 0x00: return "host bridge";
    case 0x01:
        if (sub == 0x06) return "SATA";
        if (sub == 0x08) return "NVMe";
        return "mass storage";
    case 0x02: return "network";
    case 0x03:
        if (sub == 0x00) return "VGA";
        return "display";
    case 0x04: return "multimedia";
    case 0x06:
        if (sub == 0x00) return "PCI host";
        if (sub == 0x01) return "ISA";
        if (sub == 0x04) return "PCI bridge";
        return "bridge";
    case 0x0c:
        if (sub == 0x03) return "USB";
        if (sub == 0x05) return "SMBus";
        return "serial bus";
    case 0x0d: return "wireless";
    default:   return "other";
    }
}

int pci_scan(void)
{
    int found = 0;

    for (uint32_t bus = 0; bus < 256; bus++) {
        for (uint32_t dev = 0; dev < 32; dev++) {
            /* All eight functions are probed unconditionally: real
             * firmware sets the multifunction bit in function 0's
             * header, but emulators (QEMU models each function as an
             * independent device) may not - reading a nonexistent
             * function costs one all-FFs read and finds nothing. */
            for (uint32_t func = 0; func < 8; func++) {
                uint32_t vd = pci_cfg32((uint8_t)bus, (uint8_t)dev,
                                        (uint8_t)func, 0);
                uint32_t cls;

                if (vd == 0xFFFFFFFFu)
                    continue;
                cls = pci_cfg32((uint8_t)bus, (uint8_t)dev,
                                (uint8_t)func, 0x08);
                kprintf("pci %02x:%02x.%u  %04x:%04x  %02x%02x%02x  %s\n",
                        bus, dev, func, vd & 0xFFFFu, vd >> 16,
                        (cls >> 24) & 0xFF, (cls >> 16) & 0xFF,
                        (cls >> 8) & 0xFF,
                        pci_class_name((uint8_t)((cls >> 24) & 0xFF),
                                       (uint8_t)((cls >> 16) & 0xFF)));
                found++;
            }
        }
    }
    kprintf("pci: %d device(s)\n", found);
    return found;
}

uint64_t pci_bar(uint8_t bus, uint8_t dev, uint8_t func, int bar)
{
    uint32_t lo = pci_cfg32(bus, dev, func, (uint8_t)(0x10 + bar * 4));
    uint32_t hi = 0;

    if ((lo & 0x6u) == 0x4u) {               /* 64-bit BAR: hi follows   */
        hi = pci_cfg32(bus, dev, func, (uint8_t)(0x14 + bar * 4));
        return ((uint64_t)hi << 32) | (lo & 0xFFFFFFF0u);
    }
    if (lo & 0x1u)                           /* I/O BAR: not memory      */
        return 0;
    return lo & 0xFFFFFFF0u;
}

int pci_find(uint8_t base_class, uint8_t sub_class,
             uint8_t *bus, uint8_t *dev, uint8_t *func)
{
    for (uint32_t b = 0; b < 256; b++) {
        for (uint32_t d = 0; d < 32; d++) {
            for (uint32_t f = 0; f < 8; f++) {
                uint32_t vd = pci_cfg32((uint8_t)b, (uint8_t)d,
                                        (uint8_t)f, 0);
                uint32_t cls;

                if (vd == 0xFFFFFFFFu)
                    continue;
                cls = pci_cfg32((uint8_t)b, (uint8_t)d, (uint8_t)f, 0x08);
                if ((uint8_t)(cls >> 24) == base_class &&
                    (uint8_t)(cls >> 16) == sub_class) {
                    if (bus)  *bus  = (uint8_t)b;
                    if (dev)  *dev  = (uint8_t)d;
                    if (func) *func = (uint8_t)f;
                    return 1;
                }
            }
        }
    }
    return 0;
}

int pci_foreach_class(uint8_t base_class, uint8_t sub_class,
                      int (*cb)(uint8_t bus, uint8_t dev, uint8_t func,
                                void *ctx), void *ctx)
{
    int n = 0;

    for (uint32_t b = 0; b < 256; b++) {
        for (uint32_t d = 0; d < 32; d++) {
            for (uint32_t f = 0; f < 8; f++) {
                uint32_t vd = pci_cfg32((uint8_t)b, (uint8_t)d,
                                        (uint8_t)f, 0);
                uint32_t cls;

                if (vd == 0xFFFFFFFFu)
                    continue;
                cls = pci_cfg32((uint8_t)b, (uint8_t)d, (uint8_t)f, 0x08);
                if ((uint8_t)(cls >> 24) == base_class &&
                    (uint8_t)(cls >> 16) == sub_class) {
                    n++;
                    if (cb && cb((uint8_t)b, (uint8_t)d, (uint8_t)f, ctx))
                        return n;
                }
            }
        }
    }
    return n;
}

int pci_first_mem_bar(uint8_t bus, uint8_t dev, uint8_t func)
{
    int bar = 0;

    while (bar < 6) {
        uint32_t lo = pci_cfg32(bus, dev, func, (uint8_t)(0x10 + bar * 4));
        int is64 = ((lo & 0x6u) == 0x4u);

        if (!(lo & 0x1u) && (lo & ~0xFu))
            return bar;               /* assigned memory BAR */
        bar += is64 ? 2 : 1;          /* 64-bit pairs span two registers */
    }
    return -1;
}

uint64_t pci_bar_size(uint8_t bus, uint8_t dev, uint8_t func, int bar)
{
    uint32_t off = (uint8_t)(0x10 + bar * 4);
    uint32_t saved = pci_cfg32(bus, dev, func, (uint8_t)off);
    uint32_t saved_hi = 0;
    uint32_t r_lo, r_hi = 0;
    uint64_t r;
    int is64 = ((saved & 0x6u) == 0x4u);

    if (saved & 0x1u)                  /* I/O BAR: no memory size    */
        return 0;
    /* write all-1s: every writable address bit reads back 1, the
     * size-defining low bits are hardwired 0; the lowest set bit of
     * the (flag-masked) readback is therefore the size itself */
    if (is64) {
        saved_hi = pci_cfg32(bus, dev, func, (uint8_t)(off + 4));
        pci_cfg_write32(bus, dev, func, (uint8_t)off, 0xFFFFFFFFu);
        pci_cfg_write32(bus, dev, func, (uint8_t)(off + 4), 0xFFFFFFFFu);
        r_hi = pci_cfg32(bus, dev, func, (uint8_t)(off + 4));
        r_lo = pci_cfg32(bus, dev, func, (uint8_t)off);
        pci_cfg_write32(bus, dev, func, (uint8_t)off, saved);
        pci_cfg_write32(bus, dev, func, (uint8_t)(off + 4), saved_hi);
    } else {
        pci_cfg_write32(bus, dev, func, (uint8_t)off, 0xFFFFFFFFu);
        r_lo = pci_cfg32(bus, dev, func, (uint8_t)off);
        pci_cfg_write32(bus, dev, func, (uint8_t)off, saved);
    }
    r = is64 ? (((uint64_t)r_hi << 32) | r_lo) : (uint64_t)r_lo;
    r &= ~0xFu;                        /* drop the type flag bits   */
    return r & (0ull - r);             /* lowest set bit == size    */
}
