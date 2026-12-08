#pragma once
#include "uefi.h"

/* Simple kernel heap: a fixed arena of pages from the PMM, carved into
 * 8-byte-aligned blocks with first-fit allocation and forward
 * coalescing on free. Deterministic and bounded: the arena cannot be
 * exhausted by fragmentation of anything outside it. */

void   kmalloc_init(void);
void  *kmalloc(UINTN n);          /* NULL on exhaustion */
void   kfree(void *p);            /* NULL-safe */
UINT64 kmalloc_total(void);       /* arena bytes */
UINT64 kmalloc_used(void);        /* bytes in allocated blocks */
UINT32 kmalloc_blocks(void);      /* allocated block count */
