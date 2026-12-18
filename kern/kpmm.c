/*
 * Velox v1.0 kernel - physical memory manager (see kpmm.h).
 *
 * Init walks the handoff memmap and frees every conventional page
 * below the 16 GiB cap (the bitmap starts zeroed: everything begins
 * used), then carves out the ranges the kernel already owns: the low
 * 2 MiB (firmware/BIOS structures live there even when the map calls
 * them conventional), the handoff region, the kernel image file, and
 * .bss (which holds the static stack, the kmmu tables and this
 * bitmap - all linked inside the reserved kernel window).
 *
 * VirtualStart is deliberately ignored: OVMF reports 0 for every
 * descriptor and the kernel maps everything physically, so a page is
 * usable exactly when the map says it is conventional.
 */
#include "kpmm.h"
#include "kprintf.h"

/* 1 = free. 16 GiB / 4 KiB = 4 M pages = 64 Ki words = 512 KiB,
 * linked into .bss (entry.S zeroes it before kmain runs). */
static uint64_t bmp[KPMM_MAX_PAGES / 64];
static uint64_t alloc_hint;          /* last allocation, for the scan */
static uint64_t total_pages;         /* conventional pages freed at init */

#define WORDS (KPMM_MAX_PAGES / 64)

/* ---- double-allocation guard (2026-12-16, v8 ADATA fatal) ----
 * state[] mirrors the allocation: bit 1 = handed out, 0 = not. It is
 * set on every allocation and cleared on every free, so it tracks the
 * real hand-out state while bmp[] tracks what the scanner believes.
 * The two can only disagree through a bug, and each direction is a
 * distinct one:
 *   alloc finds state 1  -> "double-alloc": the bitmap re-offered a
 *                           page still marked in-use (bmp[] corruption
 *                           or a lost free path)
 *   free finds state 0   -> "free-unalloc": freeing a page we never
 *                           handed out, or twice (double free)
 * Both fire zero times on a healthy system - the v8 ADATA fatal was
 * exactly a double-alloc (probe qTD on the hub head's qH page). The
 * event ring gives the recent alloc/free history around the alert.
 * Diagnostic: remove once the cause is found. */
static uint8_t state[KPMM_MAX_PAGES / 8];

#define KEV_MAX 16
enum { KEV_ALLOC = 1, KEV_CONTIG, KEV_FREE, KEV_CONTFREE };
static struct { uint8_t op; uint32_t idx; } g_kev[KEV_MAX];
static uint32_t g_kev_n;

/* Sticky re-report (2026-12-17): the real-machine UART drops chars
 * under burst and kser abandons a backpressured string - the c1040000
 * double-alloc ALERT never reached the log that boot. Once an alert
 * fires, every later PMM op re-prints one reminder line so at least
 * one copy survives. */
static int g_dup_seen;
static uint32_t g_dup_idx;
static const char *g_dup_tag;

static void dup_sticky(void)
{
    if (g_dup_seen)
        kprintf("pmm: sticky %s idx %05x\n", g_dup_tag, (unsigned)g_dup_idx);
}

/* How many pages disagree between the hand-out state and the bitmap?
 * state 1 (handed out) + bmp 1 (scanner says free) = handed out twice
 * while still live, or the bitmap bit re-set without a free call.
 * One or two pages = targeted corruption; dozens = a DMA burst into
 * .bss (bmp[] and state[] are both linked there). */
static void pmm_mismatch_scan(void)
{
    uint32_t n = 0, first = 0, printed = 0;

    for (uint64_t i = 0; i < KPMM_MAX_PAGES; i++) {
        int s = state[i >> 3] & (1u << (i & 7));
        int f = bmp[i >> 6] & (1ULL << (i & 63));

        if (s && f) {
            n++;
            if (!first)
                first = (uint32_t)i;
            if (printed < 8) {
                kprintf("pmm: mismatch idx %05x pa %08x\n", (unsigned)i,
                        (unsigned)(i << KPMM_PAGE_SHIFT));
                printed++;
            }
        }
    }
    kprintf("pmm: %u page(s) in-use-but-bitmap-free (first idx %05x)\n",
            n, (unsigned)first);
}

static void kev_log(uint8_t op, uint64_t idx)
{
    g_kev[g_kev_n & (KEV_MAX - 1)].op  = op;
    g_kev[g_kev_n & (KEV_MAX - 1)].idx = (uint32_t)idx;
    g_kev_n++;
}

static void kev_dump(const char *tag, uint64_t idx)
{
    static const char *ops[5] =
        { "?", "alloc", "contig", "free", "contfree" };

    int n = (int)(g_kev_n < KEV_MAX ? g_kev_n : KEV_MAX);
    int k0 = (int)((g_kev_n - (uint32_t)n) & (KEV_MAX - 1));

    kprintf("pmm: ALERT %s page idx %05x - last %d events (oldest first):\n",
            tag, (unsigned)(idx & 0x7FFFFFFFu), n);
    for (int k = 0; k < n; k++) {
        int i = (k0 + k) & (KEV_MAX - 1);

        kprintf("  %-8s idx %05x\n", ops[g_kev[i].op], g_kev[i].idx);
    }
}

static inline void bit_clear(uint64_t idx)
{
    bmp[idx >> 6] &= ~(1ULL << (idx & 63));
}

/* set bits [i0, i1) to 1 (free) */
static void bits_free(uint64_t i0, uint64_t i1)
{
    uint64_t w0 = i0 >> 6, w1 = (i1 + 63) >> 6;

    for (uint64_t w = w0; w < w1; w++)
        bmp[w] = ~0ULL;
    /* trim the partial end words back to the exact range */
    if (i0 & 63)
        bmp[w0] &= (1ULL << (i0 & 63)) - 1;
    if (i1 & 63)
        bmp[w1 - 1] &= ~((1ULL << (i1 & 63)) - 1);
}

static void range_use(uint64_t lo, uint64_t hi)
{
    uint64_t i0 = lo >> KPMM_PAGE_SHIFT;
    uint64_t i1 = (hi + KPMM_PAGE_SIZE - 1) >> KPMM_PAGE_SHIFT;

    if (i1 > KPMM_MAX_PAGES)
        i1 = KPMM_MAX_PAGES;
    for (uint64_t i = i0; i < i1; i++)
        bit_clear(i);
}

void kpmm_init(const velox_handoff_t *h)
{
    /* The bitmap starts zeroed (.bss): every page begins USED. The
     * walk below frees conventional ranges; range_use carves out what
     * the kernel owns. (No priming pass: a free-everything default
     * would hand out pages the firmware never reported.) */

    for (uint64_t i = 0; i < h->memmap_desc_count; i++) {
        const kmem_desc_t *d = kmem_desc_at(h, i);
        uint64_t lo, hi;

        if (!d || d->type != KMEM_CONVENTIONAL)
            continue;
        /* VirtualStart is ignored: OVMF reports 0 for every descriptor
         * (the preloader's mem.c treats that as identity too), and the
         * kernel maps everything physically anyway. */

        lo = d->phys_start;
        hi = d->phys_start + d->n_pages * KPMM_PAGE_SIZE;
        if (lo < KPMM_MIN_BYTES)
            lo = KPMM_MIN_BYTES;
        if (hi > KPMM_MAX_BYTES)
            hi = KPMM_MAX_BYTES;
        if (hi <= lo)
            continue;

        bits_free(lo >> KPMM_PAGE_SHIFT, hi >> KPMM_PAGE_SHIFT);
        total_pages += (hi - lo) >> KPMM_PAGE_SHIFT;
    }

    /* carve out what the kernel already owns */
    range_use(0, KPMM_MIN_BYTES);   /* IVT, BIOS data area, EBDA       */
    range_use(VELOX_HANDOFF_PHYS,
              VELOX_HANDOFF_PHYS + VELOX_HANDOFF_PAGES * 4096);
    range_use(h->kernel_phys, h->kernel_phys + h->kernel_size);
    {
        extern char __bss_start[], __bss_end[];   /* link.ld symbols */
        range_use((uint64_t)(uintptr_t)__bss_start,
                  (uint64_t)(uintptr_t)__bss_end);
    }
}

/* Hand out one page: the state guard, the bitmap, the trace. The
 * scanners (64-bit full window / 32-bit low 4 GiB) differ only in
 * which words they walk. */
static uint64_t alloc_one(uint64_t idx)
{
    if (state[idx >> 3] & (1u << (idx & 7))) {
        g_dup_seen = 1;
        g_dup_idx = (uint32_t)idx;
        g_dup_tag = "double-alloc";
        kev_dump("double-alloc", idx);
        pmm_mismatch_scan();
    }
    state[idx >> 3] |= 1u << (idx & 7);
    bit_clear(idx);
    alloc_hint = idx + 1;
    kev_log(KEV_ALLOC, idx);
    kprintf("pmm: alloc %016llx\n",
            (unsigned long long)(idx << KPMM_PAGE_SHIFT));
    dup_sticky();
    return idx << KPMM_PAGE_SHIFT;
}

uint64_t kpmm_alloc_page(void)
{
    uint64_t start = alloc_hint & (WORDS - 1);    /* WORDS is a power of 2 */

    for (uint64_t i = 0; i < WORDS; i++) {
        uint64_t w = bmp[(start + i) & (WORDS - 1)];
        uint64_t idx;

        if (!w)
            continue;
        idx = ((start + i) & (WORDS - 1)) * 64 +
              (uint64_t)__builtin_ctzll(w);
        return alloc_one(idx);
    }
    return 0;                               /* exhausted */
}

/* The low 4 GiB only (32-bit DMA masters - see kpmm.h). The general
 * kpmm_alloc_page hint is a PAGE index masked by the WORD mask, so
 * its scan start is scrambled: on the real i5-2400 box it regularly
 * lands above 4G and hands out 0x1_xxxxxxxx pages whose low word
 * aliases a live below-4G page (the 2026-12-17 EHCI forensics: v9's
 * "c1040000 double-alloc"). This scan is confined to below 4G (the
 * KPMM_WORDS32-1 mask keeps both start and wrap in range), so it
 * cannot. The box actually has ~811K free pages below 4G (2026-12-17:
 * kpmm_free32_count at USB init - the old "15 free pages" note was a
 * misread of the scrambled general-scan ORDER, not a budget), so
 * exhaustion is a robustness case, not an expected one - callers
 * still fail soft. */
#define KPMM_PAGES32    (4ULL << (30 - KPMM_PAGE_SHIFT))   /* 0x100000 */
#define KPMM_WORDS32    (KPMM_PAGES32 / 64)                /* power of 2 */

uint64_t kpmm_alloc_page32(void)
{
    uint64_t start = alloc_hint & (KPMM_WORDS32 - 1);

    for (uint64_t i = 0; i < KPMM_WORDS32; i++) {
        uint64_t w = bmp[(start + i) & (KPMM_WORDS32 - 1)];
        uint64_t idx;

        if (!w)
            continue;
        idx = ((start + i) & (KPMM_WORDS32 - 1)) * 64 +
              (uint64_t)__builtin_ctzll(w);
        return alloc_one(idx);
    }
    return 0;                               /* low 4 GiB exhausted */
}

uint64_t kpmm_free32_count(void)
{
    uint64_t n = 0;

    for (uint64_t w = 0; w < KPMM_WORDS32; w++)
        n += __builtin_popcountll(bmp[w]);
    return n;
}

/* contiguous run of npages free bits: linear scan from the hint,
 * restarting the run check wherever it breaks. The GPT table is the
 * only multi-page DMA buffer in M2 (<= 16 pages), so the scan cost is
 * irrelevant at this milestone. */
uint64_t kpmm_alloc_contig(uint32_t npages)
{
    uint64_t start = alloc_hint & (KPMM_MAX_PAGES - 1);
    uint64_t run = 0;

    if (!npages)
        return 0;
    for (uint64_t i = 0; i < KPMM_MAX_PAGES; i++) {
        uint64_t idx = (start + i) & (KPMM_MAX_PAGES - 1);
        uint64_t w = bmp[idx >> 6];

        if ((w >> (idx & 63)) & 1) {
            run++;
            if (run == npages) {
                uint64_t base = idx - npages + 1;
                int dup = 0;

                for (uint64_t j = 0; j < npages; j++) {
                    if (state[(base + j) >> 3] & (1u << ((base + j) & 7)))
                        dup = 1;
                    else
                        state[(base + j) >> 3] |= 1u << ((base + j) & 7);
                }
                if (dup) {
                    g_dup_seen = 1;
                    g_dup_idx = (uint32_t)base;
                    g_dup_tag = "double-alloc";
                    kev_dump("double-alloc", base);
                    pmm_mismatch_scan();
                }
                for (uint64_t j = 0; j < npages; j++)
                    bit_clear(base + j);
                alloc_hint = (base + npages) & (KPMM_MAX_PAGES - 1);
                kev_log(KEV_CONTIG, base);
                kprintf("pmm: contig %016llx x%u\n",
                        (unsigned long long)(base << KPMM_PAGE_SHIFT),
                        npages);
                dup_sticky();
                return base << KPMM_PAGE_SHIFT;
            }
        } else {
            run = 0;
        }
    }
    return 0;
}

void kpmm_free_contig(uint64_t phys, uint32_t npages)
{
    uint64_t idx = phys >> KPMM_PAGE_SHIFT;
    int bad = 0;

    for (uint32_t i = 0; i < npages; i++)
        if (idx + i < KPMM_MAX_PAGES) {
            if (!(state[(idx + i) >> 3] & (1u << ((idx + i) & 7))))
                bad = 1;               /* never handed out / already freed */
            state[(idx + i) >> 3] &= ~(1u << ((idx + i) & 7));
            bmp[(idx + i) >> 6] |= 1ULL << ((idx + i) & 63);
        }
    if (bad) {
        g_dup_seen = 1;
        g_dup_idx = (uint32_t)idx;
        g_dup_tag = "free-unalloc";
        kev_dump("free-unalloc", idx);
    }
    kev_log(KEV_CONTFREE, idx);
    kprintf("pmm: contfree %016llx x%u\n",
            (unsigned long long)(idx << KPMM_PAGE_SHIFT), npages);
    dup_sticky();
}

void kpmm_free_page(uint64_t phys)
{
    uint64_t idx = phys >> KPMM_PAGE_SHIFT;

    if (idx < KPMM_MAX_PAGES) {
        if (!(state[idx >> 3] & (1u << (idx & 7)))) {
            g_dup_seen = 1;
            g_dup_idx = (uint32_t)idx;
            g_dup_tag = "free-unalloc";
            kev_dump("free-unalloc", idx);
        }
        state[idx >> 3] &= ~(1u << (idx & 7));
        bmp[idx >> 6] |= 1ULL << (idx & 63);
        kev_log(KEV_FREE, idx);
        kprintf("pmm: free %016llx\n",
                (unsigned long long)(idx << KPMM_PAGE_SHIFT));
        dup_sticky();
    }
}

uint64_t kpmm_free_count(void)
{
    uint64_t n = 0;

    for (uint64_t w = 0; w < WORDS; w++)
        n += (uint64_t)__builtin_popcountll(bmp[w]);
    return n;
}

uint64_t kpmm_total_count(void)
{
    return total_pages;
}
