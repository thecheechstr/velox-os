/*
 * Velox OS - PCI config space access and device discovery (v0.6).
 *
 * Legacy mechanism only: address port 0xCF8 selects bus/dev/func/reg,
 * data port 0xCFC reads/writes it. No ECAM, no enumeration beyond a
 * linear scan - enough to find the one device class we care about.
 */
#include "pci.h"

#define PCI_ADDR    0x0CF8
#define PCI_DATA    0x0CFC
#define PCI_ENABLE  0x80000000u

static inline void pci_outl(UINT16 port, UINT32 val)
{
    __asm__ volatile ("outl %0, %1" :: "a" (val), "d" (port));
}

static inline UINT32 pci_inl(UINT16 port)
{
    UINT32 v;
    __asm__ volatile ("inl %1, %0" : "=a" (v) : "d" (port));
    return v;
}

static inline UINT16 pci_inw(UINT16 port)
{
    UINT16 v;
    __asm__ volatile ("inw %1, %0" : "=a" (v) : "d" (port));
    return v;
}

static UINT32 pci_select(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off)
{
    return PCI_ENABLE | ((UINT32)bus << 16) | ((UINT32)dev << 11) |
           ((UINT32)func << 8) | (off & 0xFCu);
}

UINT32 pci_cfg32(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off)
{
    pci_outl(PCI_ADDR, pci_select(bus, dev, func, off));
    return pci_inl((UINT16)(PCI_DATA + (off & 3u)));
}

UINT16 pci_cfg16(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off)
{
    pci_outl(PCI_ADDR, pci_select(bus, dev, func, off));
    return pci_inw((UINT16)(PCI_DATA + (off & 2u)));
}

int pci_find(UINT8 base_class, UINT8 sub_class,
             UINT8 *bus, UINT8 *dev, UINT8 *func)
{
    for (UINT32 b = 0; b < 256; b++) {
        for (UINT32 d = 0; d < 32; d++) {
            for (UINT32 f = 0; f < 8; f++) {
                UINT16 vendor = pci_cfg16((UINT8)b, (UINT8)d, (UINT8)f, 0);

                if (vendor == 0xFFFF)
                    continue;
                /* class register at 0x08, little-endian u32:
                 * [7:0] revision, [15:8] prog-if, [23:16] subclass,
                 * [31:24] base class */
                UINT32 cls = pci_cfg32((UINT8)b, (UINT8)d, (UINT8)f, 0x08);
                if ((UINT8)(cls >> 24) == base_class &&
                    (UINT8)(cls >> 16) == sub_class) {
                    if (bus)  *bus  = (UINT8)b;
                    if (dev)  *dev  = (UINT8)d;
                    if (func) *func = (UINT8)f;
                    return 1;
                }
            }
        }
    }
    return 0;
}

UINT64 pci_bar(UINT8 bus, UINT8 dev, UINT8 func, int bar)
{
    UINT32 lo = pci_cfg32(bus, dev, func, (UINT8)(0x10 + bar * 4));

    if (lo & 1u)
        return 0;                     /* I/O BAR - not what we map */
    if ((lo & 6u) == 4u) {            /* 64-bit memory BAR */
        UINT32 hi = pci_cfg32(bus, dev, func, (UINT8)(0x14 + bar * 4));
        return ((UINT64)hi << 32) | (lo & ~0xFu);
    }
    return lo & ~0xFu;                /* 32-bit memory BAR */
}

int pci_first_mem_bar(UINT8 bus, UINT8 dev, UINT8 func)
{
    int bar = 0;

    while (bar < 6) {
        UINT32 lo = pci_cfg32(bus, dev, func, (UINT8)(0x10 + bar * 4));
        int is64 = ((lo & 6u) == 4u);

        if (!(lo & 1u) && (lo & ~0xFu))
            return bar;               /* assigned memory BAR */
        bar += is64 ? 2 : 1;          /* 64-bit pairs span two registers */
    }
    return -1;
}