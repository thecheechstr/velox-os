#pragma once
#include <stdint.h>
#include "handoff.h"

/*
 * Velox v1.0 kernel - framebuffer text console (M2.1).
 *
 * Renders into the GOP framebuffer the preloader handed over (the
 * kernel build shares src/font.h, the generated 8x16 bitmap font,
 * with the preloader's gfx backend - it is pure data, no UEFI in
 * sight). Pixel decoding follows the handoff's pixfmt plus the v2
 * colour masks; a v1 handoff (masks read as zero) falls back to BGRX
 * for PixelBitMask modes, exactly as handoff.h promises.
 *
 * The framebuffer pointer is its own physical address: kmmu maps it
 * (uncached) and the kernel runs identity-only.
 */
int  kgfx_init(const velox_handoff_t *h);  /* 1 = fb active, 0 = serial-only */
void kgfx_write(const char *s);
void kgfx_putc(char c);
void kgfx_clear(void);
void kgfx_bars(void);      /* full-screen colour bars: gate visual check */
int  kgfx_cols(void);
int  kgfx_rows(void);
uint32_t kgfx_pixfmt(void);
uint32_t kgfx_rmask(void);
uint32_t kgfx_gmask(void);
uint32_t kgfx_bmask(void);
uint64_t kgfx_phys(void);
uint32_t kgfx_width(void);
uint32_t kgfx_height(void);
uint32_t kgfx_stride(void);

/* raw pixel access (M2.3 cursor): pack an RGB triple through the
 * active pixel format, read/write one pixel, fill a clipped rect */
uint32_t kgfx_pack(int r, int g, int b);
uint32_t kgfx_getpix(int x, int y);
void kgfx_putpix(int x, int y, uint32_t p);
void kgfx_fill(int x, int y, int w, int h, uint32_t p);

/* The mouse cursor (khid) is a screen-space overlay: a scroll would
 * move its pixels under it and desync khid's save/restore (orphaned
 * block + stale-coordinate hide - caught by the M2.3 cursor check
 * once console output scrolled the screen). kgfx calls back into
 * khid so the cursor can erase itself before a scroll and repaint at
 * its screen coordinates after. mode: 1 = erase (keep state),
 * 2 = repaint at the stored position, 3 = destroy (screen cleared). */
void kgfx_set_cursor_hook(void (*fn)(int mode));
