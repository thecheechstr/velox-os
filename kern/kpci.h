#pragma once
#include <stdint.h>

/*
 * Velox v1.0 kernel - PCI config access + enumeration (M2.1).
 * Port of the preloader's src/pci.c (legacy mechanism 1: port
 * 0xCF8 selects, 0xCFC reads/writes) plus a scan the kernel's own
 * shell can list. Same caveat as the preloader: no ECAM, no
 * extended config space - enough to find the controllers M2 cares
 * about (SATA, USB, VGA) on every machine this kernel targets.
 */
uint32_t pci_cfg32(uint8_t bus, uint8_t dev, uint8_t func, uint8_t off);
void     pci_cfg_write32(uint8_t bus, uint8_t dev, uint8_t func,
                         uint8_t off, uint32_t val);
uint16_t pci_cfg16(uint8_t bus, uint8_t dev, uint8_t func, uint8_t off);
uint8_t  pci_cfg8(uint8_t bus, uint8_t dev, uint8_t func, uint8_t off);

/* scan bus 0..255, function 0..7 (following the multifunction bit);
 * prints one line per function found and returns the count */
int pci_scan(void);

/* BAR0 physical base of (bus,dev.func), 0 when absent/64-bit-unhandled
 * (M2.2's AHCI needs BAR5; this returns whatever the BAR holds) */
uint64_t pci_bar(uint8_t bus, uint8_t dev, uint8_t func, int bar);

/* first device with the given base/sub class; 0 when none */
int pci_find(uint8_t base_class, uint8_t sub_class,
             uint8_t *bus, uint8_t *dev, uint8_t *func);

/* call cb for EVERY device with the given base/sub class (full sweep,
 * no early exit); cb returning nonzero stops the sweep. Returns the
 * number of devices cb was called for. */
int pci_foreach_class(uint8_t base_class, uint8_t sub_class,
                      int (*cb)(uint8_t bus, uint8_t dev, uint8_t func,
                                void *ctx), void *ctx);

/* first assigned memory BAR of the function (-1 when none); a 64-bit
 * BAR consumes the pair, so the scan skips two registers for it */
int pci_first_mem_bar(uint8_t bus, uint8_t dev, uint8_t func);

/* BAR size in bytes via the standard probe (save, write all-1s, read
 * back, restore); 0 when the BAR is unassigned or the probe fails */
uint64_t pci_bar_size(uint8_t bus, uint8_t dev, uint8_t func, int bar);
