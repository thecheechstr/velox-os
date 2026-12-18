#pragma once
#include <stdint.h>
#include "handoff.h"
#include "kpmm.h"

/*
 * Velox v1.0 kernel - own page tables (M2.1).
 *
 * The kernel stops borrowing the preloader's paging and builds its
 * own: a single identity map of physical memory, 2 MiB pages, from
 * zero up to the end of what the handoff memmap reports (capped at
 * 16 GiB - see kpmm.h). Cache policy follows the memory map:
 * conventional RAM write-back, device MMIO uncached (the same rule
 * the preloader's mm.c enforces for the GOP framebuffer and device
 * BARs), everything else simply absent - touching it faults, which
 * is the point.
 *
 * After loading CR3 the kernel re-reads the handoff magic through
 * the new mapping; kmain treats a zero return as fatal.
 */
#define KMMU_MAP_MAX   KPMM_MAX_BYTES   /* identity map covers 16 GiB */

/* build the tables and switch CR3; 1 = live, 0 = would not be safe */
int kmmu_init(const velox_handoff_t *h);
