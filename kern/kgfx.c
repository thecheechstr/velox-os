/*
 * Velox v1.0 kernel - framebuffer text console (see kgfx.h).
 *
 * Self-contained on purpose: the small memmove/memset below are
 * static here rather than a shared kstring layer, matching how the
 * rest of the kernel skeleton stays standalone until it needs to
 * grow (M2.2's AHCI driver is the first real consumer of a shared
 * string/memory layer).
 */
#include "kgfx.h"
#include "font.h"

/* EFI_GRAPHICS_PIXEL_FORMAT (UefiSpec.h; same numbers as the
 * preloader's src/uefi.h). UEFI names the formats by channel order
 * from the LEAST significant byte - the preloader's gfx.c (proven on
 * real hardware and OVMF) packs them exactly this way:
 *   fmt 0 "RGBX": R 0:7,  G 8:15,  B 16:23
 *   fmt 1 "BGRX": B 0:7,  G 8:15,  R 16:23
 */
#define GFX_PIX_RGBX  0
#define GFX_PIX_BGRX  1
#define GFX_PIX_BITMASK 2     /* handoff masks decide                  */

#define FG 0x00D7D7D7u        /* light grey on black, like a real POST */
#define BG 0x00000000u

static volatile uint32_t *fb;
static uint32_t scr_w, scr_h, scr_stride, scr_fmt;
static uint32_t rmask, gmask, bmask;
/* scr_stride is BYTES per line (the handoff contract: the preloader
 * writes PixelsPerScanLine * 4). The uint32-indexed draw paths use
 * scr_pixstride; byte math (clear/scroll) uses scr_stride. Getting
 * these two confused smears the screen by 4x and was caught only by
 * the M2.3 cursor check - the bars pattern is row-invariant and
 * cannot detect it. */
static uint32_t scr_pixstride;
static int cols, rows;
static int cx, cy;
static int gfx_on;

static void kgfx_memmove(uint8_t *d, const uint8_t *s, uint64_t n)
{
    if (d < s) {
        for (uint64_t i = 0; i < n; i++)
            d[i] = s[i];
    } else {
        for (uint64_t i = n; i > 0; i--)
            d[i - 1] = s[i - 1];
    }
}

static void kgfx_memset8(uint8_t *d, uint8_t v, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++)
        d[i] = v;
}

/* a colour mask is usable when it is a run of 1 bits inside 32 */
static int mask_ok(uint32_t m)
{
    return m && (m & (m + 1)) == 0;
}

static uint32_t kgfx_pixel(int r, int g, int b)
{
    if (scr_fmt == GFX_PIX_BITMASK &&
        mask_ok(rmask) && mask_ok(gmask) && mask_ok(bmask)) {
        uint32_t v = 0;

        v |= (uint32_t)r << __builtin_ctz(rmask);
        v |= (uint32_t)g << __builtin_ctz(gmask);
        v |= (uint32_t)b << __builtin_ctz(bmask);
        return v;
    }
    if (scr_fmt == GFX_PIX_BGRX ||
        (scr_fmt == GFX_PIX_BITMASK && !rmask && !gmask && !bmask))
        /* fmt 1, and the v1-handoff fallback for fmt 2: red on top */
        return (uint32_t)b | ((uint32_t)g << 8) | ((uint32_t)r << 16);
    /* RGBX (fmt 0), and the safe guess for anything else */
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16);
}

/* ---- raw pixel access (M2.3: the USB mouse cursor) ---- */

uint32_t kgfx_pack(int r, int g, int b)
{
    return kgfx_pixel(r, g, b);
}

uint32_t kgfx_getpix(int x, int y)
{
    if (!gfx_on || x < 0 || y < 0 || x >= (int)scr_w || y >= (int)scr_h)
        return 0;
    return fb[(uint64_t)y * scr_pixstride + x];
}

void kgfx_putpix(int x, int y, uint32_t p)
{
    if (!gfx_on || x < 0 || y < 0 || x >= (int)scr_w || y >= (int)scr_h)
        return;
    fb[(uint64_t)y * scr_pixstride + x] = p;
}

void kgfx_fill(int x, int y, int w, int h, uint32_t p)
{
    for (int yy = y; yy < y + h; yy++)
        for (int xx = x; xx < x + w; xx++)
            kgfx_putpix(xx, yy, p);
}

static void (*kgfx_cursor_hook)(int mode);   /* khid: cursor overlay */

void kgfx_set_cursor_hook(void (*fn)(int mode))
{
    kgfx_cursor_hook = fn;
}

static void kgfx_scroll(void)
{
    uint64_t rowbytes = (uint64_t)scr_stride;          /* one pixel row */
    uint64_t line = rowbytes * FONT_H;                 /* one text row  */

    /* erase the cursor first: its pixels must not ride the memmove
     * (that orphans a block at the old spot and desyncs the hide) */
    if (kgfx_cursor_hook)
        kgfx_cursor_hook(1);
    kgfx_memmove((uint8_t *)fb, (uint8_t *)fb + line,
                 line * (rows - 1));
    kgfx_memset8((uint8_t *)fb + line * (rows - 1), 0, line);
    /* repaint at the same screen coordinates - the cursor stays put
     * while the content moves under it */
    if (kgfx_cursor_hook)
        kgfx_cursor_hook(2);
}

static void kgfx_glyph(char c)
{
    const unsigned char *g = font8x16[c - FONT_FIRST];
    uint32_t fg = kgfx_pixel(0xD7, 0xD7, 0xD7);
    uint32_t bg = kgfx_pixel(0, 0, 0);

    for (int y = 0; y < FONT_H; y++) {
        uint32_t bits = g[y];
        uint32_t *row = (uint32_t *)((uint8_t *)fb +
                       ((uint64_t)(cy * FONT_H + y) * scr_stride));
        for (int x = 0; x < FONT_W; x++)
            row[cx * FONT_W + x] = (bits & (0x80 >> x)) ? fg : bg;
    }}

static void kgfx_newline(void)
{
    cx = 0;
    cy++;
    if (cy >= rows) {
        kgfx_scroll();
        cy = rows - 1;
    }
}

void kgfx_putc(char c)
{
    if (!gfx_on)
        return;

    if (c == '\n') {
        kgfx_newline();
    } else if (c == '\r') {
        cx = 0;
    } else if (c == '\b') {
        if (cx > 0)
            cx--;
    } else if (c == '\t') {
        cx = (cx + FONT_W) & ~(FONT_W - 1);
        if (cx >= cols)
            kgfx_newline();
    } else if ((unsigned char)c >= FONT_FIRST &&
               (unsigned char)c < FONT_FIRST + FONT_COUNT) {
        kgfx_glyph(c);
        cx++;
        if (cx >= cols)
            kgfx_newline();
    }
    /* NB: no cursor repaint here. A second cursor_show in the same
     * line as a scroll would re-save the white block itself as
     * "background" (the erase phase then paints white instead, and
     * the white rides the next memmove - stacked blocks; caught by
     * the cursor screendump). A glyph landing on the cursor block
     * is a known cosmetic gap for M2 - scroll/clear/bars keep the
     * overlay clean. */
}

void kgfx_write(const char *s)
{
    if (!gfx_on)
        return;
    while (*s)
        kgfx_putc(*s++);
}

void kgfx_clear(void)
{
    if (!gfx_on)
        return;
    kgfx_memset8((uint8_t *)fb, 0, (uint64_t)scr_stride * scr_h);
    cx = cy = 0;
    if (kgfx_cursor_hook)
        kgfx_cursor_hook(3);      /* screen blank: cursor state reset */
}

void kgfx_bars(void)
{
    static const int pal[8][3] = {
        {0xFF, 0xFF, 0xFF}, {0xFF, 0xFF, 0x00}, {0x00, 0xFF, 0xFF},
        {0x00, 0xFF, 0x00}, {0xFF, 0x00, 0xFF}, {0xFF, 0x00, 0x00},
        {0x00, 0x00, 0xFF}, {0xAA, 0xAA, 0xAA},
    };

    if (!gfx_on)
        return;
    for (uint32_t y = 0; y < scr_h; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)fb +
                       (uint64_t)y * scr_stride);
        for (uint32_t x = 0; x < scr_w; x++) {
            /* eight vertical bars, each scr_w/8 pixels wide */
            int bar = (int)((uint64_t)x * 8 / scr_w);
            const int *c;

            if (bar > 7)
                bar = 7;
            c = pal[bar];
            row[x] = kgfx_pixel(c[0], c[1], c[2]);
        }
    }
    cx = cy = 0;
    if (kgfx_cursor_hook)
        kgfx_cursor_hook(2);      /* cursor stays on top of the bars */
}

int kgfx_init(const velox_handoff_t *h)
{
    if (!h->fb_phys || !h->fb_width || !h->fb_height || !h->fb_stride)
        return 0;

    fb = (volatile uint32_t *)(uintptr_t)h->fb_phys;
    scr_w = h->fb_width;
    scr_h = h->fb_height;
    scr_stride = h->fb_stride;      /* bytes per line (contract) */
    scr_pixstride = scr_stride / 4; /* 32 bpp: pixels per line    */
    scr_fmt = h->fb_pixfmt;
    rmask = h->fb_red_mask;
    gmask = h->fb_green_mask;
    bmask = h->fb_blue_mask;
    cols = (int)(scr_w / FONT_W);
    rows = (int)(scr_h / FONT_H);
    if (!cols || !rows)
        return 0;

    gfx_on = 1;
    kgfx_clear();
    return 1;
}

int kgfx_cols(void)  { return gfx_on ? cols : 0; }
int kgfx_rows(void)  { return gfx_on ? rows : 0; }
uint32_t kgfx_pixfmt(void) { return gfx_on ? scr_fmt : 0; }
uint32_t kgfx_rmask(void)  { return gfx_on ? rmask : 0; }
uint32_t kgfx_gmask(void)  { return gfx_on ? gmask : 0; }
uint32_t kgfx_bmask(void)  { return gfx_on ? bmask : 0; }
uint64_t kgfx_phys(void)   { return gfx_on ? (uint64_t)(uintptr_t)fb : 0; }
uint32_t kgfx_width(void)  { return scr_w; }
uint32_t kgfx_height(void) { return scr_h; }
uint32_t kgfx_stride(void) { return scr_stride; }
