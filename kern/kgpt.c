/*
 * Velox v1.0 kernel - GPT partition scan (see kgpt.h).
 */
#include "kgpt.h"
#include "kpmm.h"
#include "kprintf.h"

#define KGPT_ESP_TYPE_LEN 16

/* ESP type GUID (C12A7328-F81F-11D2-BA4B-00A0C93EC93B), little-endian
 * layout as stored in the GPT - the same constant gpt.c writes */
static const uint8_t g_esp_type[KGPT_ESP_TYPE_LEN] = {
    0x28, 0x73, 0x2A, 0xC1, 0x1F, 0xF8, 0xD2, 0x11,
    0xBA, 0x4B, 0x00, 0xA0, 0xC9, 0x3E, 0xC9, 0x3B,
};

static uint32_t kgpt_ld32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t kgpt_ld64(const uint8_t *p)
{
    return (uint64_t)kgpt_ld32(p) | ((uint64_t)kgpt_ld32(p + 4) << 32);
}

static void kgpt_name_ascii(char *dst, uint32_t dsize, const uint8_t *utf16)
{
    uint32_t i = 0, o = 0;

    while (i + 1 < 72 && o + 1 < dsize) {
        uint16_t c = (uint16_t)(utf16[i] | (utf16[i + 1] << 8));

        if (!c)
            break;
        dst[o++] = (c >= 32 && c < 127) ? (char)c : '?';
        i += 2;
    }
    dst[o] = '\0';
}

typedef struct {
    uint64_t start, secs;
    char     label[37];
} kgpt_part_t;

static kgpt_part_t g_parts[KGPT_MAX_PARTS];
static int g_nparts;

static int kgpt_memcmp(const uint8_t *a, const uint8_t *b, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++)
        if (a[i] != b[i])
            return a[i] - b[i];
    return 0;
}

int kgpt_scan(kakhi_disk_t *d)
{
    uint64_t b1p = kpmm_alloc_page();
    uint8_t *b1 = (uint8_t *)(uintptr_t)b1p;
    uint64_t entry_lba, last, tabpa, npages;
    uint32_t nent, esz;
    uint8_t *tab;
    uint64_t table_bytes, table_secs;

    g_nparts = 0;
    if (!b1)
        return 0;
    if (kakhi_read(d, 0, 1, b1) != 0 ||
        kakhi_read(d, 1, 1, b1 + 512) != 0) {
        kpmm_free_page(b1p);
        return 0;
    }
    if (kgpt_memcmp(b1 + 512, (const uint8_t *)"EFI PART", 8) != 0) {
        kpmm_free_page(b1p);
        return 0;
    }

    /* GPT header (92 bytes): signature@0x00 (of LBA 1), LastUsableLBA
     * @0x30, PartitionEntryLBA@0x48, NumberOfPartitionEntries@0x50,
     * SizeOfPartitionEntry@0x54 */
    entry_lba = kgpt_ld64(b1 + 512 + 0x48);
    nent      = kgpt_ld32(b1 + 512 + 0x50);
    esz       = kgpt_ld32(b1 + 512 + 0x54);
    last      = kgpt_ld64(b1 + 512 + 0x30);

    if (esz < 128 || nent == 0 || nent > 512) {
        kpmm_free_page(b1p);
        return 0;
    }
    if (d->sectors == 0 && last)
        d->sectors = last + 1;

    table_bytes = (uint64_t)nent * esz;
    table_secs  = (table_bytes + 511) / 512;
    npages = (table_bytes + 4095) / 4096 + 1;
    tabpa = kpmm_alloc_contig((uint32_t)npages);
    if (!tabpa) {
        kpmm_free_page(b1p);
        return 0;
    }
    tab = (uint8_t *)(uintptr_t)tabpa;
    if (kakhi_read(d, entry_lba, (uint32_t)table_secs, tab) != 0) {
        kpmm_free_contig(tabpa, (uint32_t)npages);
        kpmm_free_page(b1p);
        return 0;
    }

    for (uint32_t e = 0; e < nent && g_nparts < KGPT_MAX_PARTS; e++) {
        const uint8_t *en = tab + (uint64_t)e * esz;
        int empty = 1;

        for (int i = 0; i < 16; i++)
            if (en[i]) { empty = 0; break; }
        if (empty)
            continue;                       /* unused slot */

        /* entry layout: TypeGUID@0x00, UniqueGUID@0x10, StartLBA@0x20,
         * EndLBA@0x28, Attributes@0x30, Name@0x38 (UTF-16LE, 72 B) */
        kgpt_part_t *p = &g_parts[g_nparts++];

        p->start = kgpt_ld64(en + 0x20);
        p->secs  = 0;
        {
            uint64_t end = kgpt_ld64(en + 0x28);

            p->secs = (end >= p->start) ? end - p->start + 1 : 0;
        }
        kgpt_name_ascii(p->label, sizeof(p->label), en + 0x38);
        if (kgpt_memcmp(en, g_esp_type, KGPT_ESP_TYPE_LEN) == 0 &&
            !p->label[0]) {
            static const char esp_name[] = "EFI System Partition";
            uint32_t n = sizeof(esp_name) - 1;

            if (n > sizeof(p->label) - 1)
                n = sizeof(p->label) - 1;
            for (uint32_t i = 0; i < n; i++)
                p->label[i] = esp_name[i];
            p->label[n] = '\0';
        }
    }

    kpmm_free_contig(tabpa, (uint32_t)npages);
    kpmm_free_page(b1p);
    return 1;
}

int kgpt_parts(void) { return g_nparts; }

uint64_t kgpt_part_start(int i)
{
    return (i >= 0 && i < g_nparts) ? g_parts[i].start : 0;
}

uint64_t kgpt_part_secs(int i)
{
    return (i >= 0 && i < g_nparts) ? g_parts[i].secs : 0;
}

const char *kgpt_part_name(int i)
{
    return (i >= 0 && i < g_nparts) ? g_parts[i].label : "";
}
