#pragma once
#include "uefi.h"

/* PCI config space (ports 0xCF8/0xCFC) and device discovery.
 * v0.6 uses this to find the AHCI controller (class 0x01, sub 0x06)
 * and read its ABAR. */

UINT32 pci_cfg32(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off);
UINT16 pci_cfg16(UINT8 bus, UINT8 dev, UINT8 func, UINT8 off);

/* First device whose class register matches base/subclass. Fills the
 * location; returns 1, or 0 when no such device exists. */
int pci_find(UINT8 base_class, UINT8 sub_class,
             UINT8 *bus, UINT8 *dev, UINT8 *func);

/* Physical base address of memory BAR `bar` (0-5); 0 if the BAR is
 * empty or an I/O BAR. Handles 64-bit BAR pairs. The address is what
 * the firmware's PCI enumeration assigned - v0.6 does not re-size or
 * re-assign BARs. */
UINT64 pci_bar(UINT8 bus, UINT8 dev, UINT8 func, int bar);

/* Index (0-5) of the first assigned memory BAR, or -1. The AHCI base
 * address is not always BAR0: ICH10-style southbridges (and QEMU's
 * ahci device, which impersonates one) put legacy I/O BARs in front
 * and the ABAR in BAR5. 64-bit pairs count as one BAR. */
int pci_first_mem_bar(UINT8 bus, UINT8 dev, UINT8 func);