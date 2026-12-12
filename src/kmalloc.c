/*
 * Velox OS - kernel heap.
 *
 * Arena of contiguous pages from the PMM. Blocks carry an 8-byte
 * header {size, used}; sizes are multiples of 8 so payloads stay
 * 8-byte aligned. First fit with splitting; on free we coalesce
 * forward. Allocation scans are O(arena) which is trivial at 256 KiB
 * and keeps the allocator free of list-corruption failure modes.
 */
#include "kmalloc.h"
#include "mem.h"
#include "panic.h"
#include "printf.h"
#include "string.h"

#define HDR_SIZE   8
#define MIN_BLOCK  16
#define HEAP_PAGES 64

typedef struct {
    UINT32 size;   /* block size incl. header, multiple of 8 */
    UINT32 used;   /* 1 = allocated */
} blk_t;

static UINT8  *heap;
static UINT64  heap_size;
static UINT64  heap_used;
static UINT32  heap_blocks;

void kmalloc_init(void)
{
    UINT64 base;

    base = mem_alloc_pages(HEAP_PAGES);

    heap      = (UINT8 *)(UINTN)base;
    heap_size = HEAP_PAGES * PAGE_SIZE;
    heap_used = 0;
    heap_blocks = 0;

    /* one big free block covering the arena */
    ((blk_t *)heap)->size  = (UINT32)heap_size;
    ((blk_t *)heap)->used  = 0;
}

void *kmalloc(UINTN n)
{
    UINT64 need = (n + HDR_SIZE + 7) & ~(UINT64)7;
    UINT64 off  = 0;

    if (need < MIN_BLOCK)
        need = MIN_BLOCK;

    while (off < heap_size) {
        blk_t *blk = (blk_t *)(heap + off);

        if (!blk->used && blk->size >= need) {
            if ((UINT64)blk->size - need >= MIN_BLOCK) {
                blk_t *nb = (blk_t *)(heap + off + need);
                nb->size = (UINT32)((UINT64)blk->size - need);
                nb->used = 0;
                blk->size = (UINT32)need;
            }
            blk->used = 1;
            heap_used += blk->size;
            heap_blocks++;
            return heap + off + HDR_SIZE;
        }
        off += blk->size;
    }
    return NULL;
}

void kfree(void *p)
{
    UINT8 *raw;
    blk_t *blk;
    UINT8 *next;

    if (!p)
        return;
    raw = (UINT8 *)p - HDR_SIZE;
    blk = (blk_t *)raw;
    if (!blk->used)
        panic("kfree: double free of %p", p);

    blk->used = 0;
    heap_used -= blk->size;
    heap_blocks--;

    /* forward coalesce: absorb a following free block */
    next = raw + blk->size;
    if (next + HDR_SIZE <= heap + heap_size) {
        blk_t *nb = (blk_t *)next;
        if (!nb->used)
            blk->size += nb->size;
    }
}

UINT64 kmalloc_total(void)  { return heap_size; }
UINT64 kmalloc_used(void)   { return heap_used; }
UINT32 kmalloc_blocks(void) { return heap_blocks; }
