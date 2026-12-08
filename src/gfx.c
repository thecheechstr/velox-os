/*
 * Velox OS - console backend: GOP framebuffer.
 *
 * Renders the same framed window as the text backend, but directly into
 * the firmware's linear framebuffer using an embedded 8x16 bitmap font.
 * Chosen automatically at boot when the console handle exposes a
 * Graphics Output Protocol with a usable framebuffer; the UEFI text
 * backend remains the fallback.
 *
 * The framebuffer base is used as a virtual address directly: under
 * UEFI boot services on x86-64 the CPU runs without paging and every
 * region the firmware describes is identity-mapped (same assumption
 * the physical memory manager makes).
 */
#include "console.h"
#include "panic.h"
#include "string.h"
#include "font.h"
#include "edid.h"
#include "printf.h"

/* ------------------------------------------------------------------ */
static EFI_GRAPHICS_OUTPUT_PROTOCOL *gop;
static volatile UINT32 *fb;
static UINT32 pix_per_scan;
static UINT32 pix_fmt;
static EFI_PIXEL_BITMASK pix_info;
static int gfx_hres, gfx_vres;

/* standard VGA 16-color palette, 8 bits per channel */
static const unsigned char pal[16][3] = {
    {  0,   0,   0}, {  0,   0, 170}, {  0, 170,   0}, {  0, 170, 170},
    {170,   0,   0}, {170,   0, 170}, {170,  85,   0}, {170, 170, 170},
    { 85,  85,  85}, { 85,  85, 255}, { 85, 255,  85}, { 85, 255, 255},
    {255,  85,  85}, {255,  85, 255}, {255, 255,  85}, {255, 255, 255},
};

static UINT32 scale8(UINT32 val, UINT32 mask)
{
    int sh, w;

    if (!mask)
        return 0;
    sh = __builtin_ctz(mask);
    w  = __builtin_popcount(mask);
    return (val >> (8 - w)) << sh;
}

/* color index (0..15) -> framebuffer pixel value */
static UINT32 color_u32(int idx)
{
    UINT32 r = pal[idx & 15][0];
    UINT32 g = pal[idx & 15][1];
    UINT32 b = pal[idx & 15][2];

    switch (pix_fmt) {
    case 0:                                  /* RGBX */
        return r | (g << 8) | (b << 16);
    case 1:                                  /* BGRX */
        return b | (g << 8) | (r << 16);
    default:                                 /* BitMask */
        return scale8(r, pix_info.RedMask) |
               scale8(g, pix_info.GreenMask) |
               scale8(b, pix_info.BlueMask);
    }
}

static void put_pixel(UINT32 x, UINT32 y, UINT32 v)
{
    if (x < (UINT32)gfx_hres && y < (UINT32)gfx_vres)
        fb[y * pix_per_scan + x] = v;
}

static void fill_rect(UINT32 x, UINT32 y, UINT32 w, UINT32 h, UINT32 v)
{
    for (UINT32 yy = y; yy < y + h && yy < (UINT32)gfx_vres; yy++) {
        volatile UINT32 *row = &fb[yy * pix_per_scan];
        for (UINT32 xx = x; xx < x + w && xx < (UINT32)gfx_hres; xx++)
            row[xx] = v;
    }
}

static void draw_char(UINT32 cx, UINT32 cy, char ch, UINT32 fg, UINT32 bg)
{
    const unsigned char *glyph;
    int code = (unsigned char)ch;

    fill_rect(cx * FONT_W, cy * FONT_H, FONT_W, FONT_H, bg);
    if (code < FONT_FIRST || code >= FONT_FIRST + FONT_COUNT)
        return;                               /* blank cell */
    glyph = font8x16[code - FONT_FIRST];

    for (UINT32 y = 0; y < FONT_H; y++) {
        UINT8 bits = glyph[y];
        if (!bits)
            continue;
        for (UINT32 x = 0; x < FONT_W; x++) {
            if (bits & (0x80 >> x))
                put_pixel(cx * FONT_W + x, cy * FONT_H + y, fg);
        }
    }
}

static void draw_cells(int row, const char *text, UINTN len, int attr,
                       UINT32 x0)
{
    UINT32 fg = color_u32(attr & 15);
    UINT32 bg = color_u32((attr >> 4) & 15);
    int    cols = console_cols();
    UINTN  width = (UINTN)cols - 2;           /* inner columns */

    if (row < console_win_top() ||
        row >= console_win_top() + console_win_h())
        return;
    if (len > width)
        len = width;

    /* background for the inner span of the row */
    fill_rect(x0 * FONT_W, (UINT32)row * FONT_H,
              (UINT32)width * FONT_W, FONT_H, bg);

    for (UINTN i = 0; i < len; i++)
        draw_char((UINT32)(x0 + i), (UINT32)row, text[i], fg, bg);
}

/* ------------------------------------------------------------------ */
static void gfx_row(int row, const char *text, int attr)
{
    draw_cells(row, text, velox_strlen(text), attr, 1);
}

static void gfx_input(const char *text, UINTN len, UINTN pos, int cursor_on)
{
    int    cols = console_cols();
    int    row  = console_input_row();
    UINT32 fg = color_u32(ATTR_INPUT & 15);
    UINT32 bg = color_u32((ATTR_INPUT >> 4) & 15);
    UINT32 cfg = color_u32(ATTR_CURSOR & 15);
    UINT32 cbg = color_u32((ATTR_CURSOR >> 4) & 15);

    /* whole row: borders + prompt + text */
    fill_rect(0, (UINT32)row * FONT_H, (UINT32)cols * FONT_W, FONT_H, bg);
    draw_char(0, (UINT32)row, '|', color_u32(ATTR_BORDER & 15), bg);
    draw_char((UINT32)cols - 1, (UINT32)row, '|',
              color_u32(ATTR_BORDER & 15), bg);
    draw_char(2, (UINT32)row, '>', color_u32(ATTR_PROMPT & 15), bg);

    if (len > (UINTN)cols - 5)
        len = (UINTN)cols - 5;
    for (UINTN i = 0; i < len; i++)
        draw_char((UINT32)(4 + i), (UINT32)row, text[i], fg, bg);

    if (cursor_on) {
        UINT32 ccx = 4 + pos;
        if (ccx <= (UINT32)cols - 2) {
            if (pos < len)
                draw_char(ccx, (UINT32)row, text[pos], cfg, cbg);
            else
                fill_rect(ccx * FONT_W, (UINT32)row * FONT_H,
                          FONT_W, FONT_H, cbg);
        }
    }
}

static void gfx_title_right(const char *s)
{
    int    cols = console_cols();
    UINTN  len  = velox_strlen(s);
    UINT32 bg = color_u32((ATTR_TITLE >> 4) & 15);
    UINT32 fg = color_u32(ATTR_TITLE & 15);

    if (len == 0 || len > (UINTN)cols - 18)
        return;

    fill_rect((UINT32)(cols - (int)len) * FONT_W, 0,
              (UINT32)len * FONT_W, FONT_H, bg);
    for (UINTN i = 0; i < len; i++)
        draw_char((UINT32)(cols - (int)len + (int)i), 0, s[i], fg, bg);
}

static void gfx_cursor(int on)
{
    (void)on;   /* the caret is painted by gfx_input */
}

/* Locate a GOP interface. Prefer the console handle; on firmware whose
 * console output is a serial/text device the GPU's GOP lives on a
 * different handle, so fall back to scanning the handle database for any
 * handle exposing GOP. Returns NULL when no GOP is present. */
static void *gfx_find_gop(EFI_GUID *guid)
{
    void *iface = NULL;
    UINTN count = 0, i;
    EFI_HANDLE *handles = NULL;

    if (gST->ConsoleOutHandle &&
        gBS->HandleProtocol(gST->ConsoleOutHandle, guid, &iface)
            == EFI_SUCCESS && iface)
        return iface;

    if (!gBS->LocateHandleBuffer)
        return NULL;
    if (gBS->LocateHandleBuffer(2 /* ByProtocol */, guid, NULL,
                                &count, &handles) != EFI_SUCCESS ||
        count == 0 || !handles)
        return NULL;
    for (i = 0; i < count; i++) {
        iface = NULL;
        if (gBS->HandleProtocol(handles[i], guid, &iface) == EFI_SUCCESS &&
            iface)
            break;
    }
    gBS->FreePool(handles);
    return iface;
}

/* Boot-time mode selection. If the firmware exposes the monitor's EDID
 * (EFI_EDID_ACTIVE / _DISCOVERED on the console handle) and the EDID's
 * preferred (native) timing exists as a GOP mode, switch to it before we
 * draw, so we never land on a resolution the panel cannot display. This
 * matters on real PCs where a blank framebuffer cannot be fixed
 * interactively. No-op when no EDID is present (e.g. OVMF/QEMU). */
static void gfx_apply_edid_mode(void)
{
    EFI_GUID guid_active = EFI_EDID_ACTIVE_PROTOCOL_GUID;
    EFI_GUID guid_disc  = EFI_EDID_DISCOVERED_PROTOCOL_GUID;
    EFI_GUID *guid = &guid_active;
    void *iface = NULL;
    EFI_EDID_PROTOCOL *edid;
    int ph = 0, pv = 0;
    UINT32 cur, m;

    if (gBS->HandleProtocol(gST->ConsoleOutHandle, guid, &iface)
            != EFI_SUCCESS || !iface) {
        guid = &guid_disc;
        iface = NULL;
        if (gBS->HandleProtocol(gST->ConsoleOutHandle, guid, &iface)
                != EFI_SUCCESS || !iface)
            return;
    }
    edid = (EFI_EDID_PROTOCOL *)iface;
    if (!edid->Edid || edid->SizeOfEdid < 128)
        return;
    if (edid_preferred(edid->Edid, &ph, &pv) != 0)
        return;

    cur = gop->Mode->Mode;
    for (m = 0; m < gop->Mode->MaxMode; m++) {
        EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *mi = NULL;
        UINTN sz = 0;
        if (gop->QueryMode(gop, m, &sz, &mi) != EFI_SUCCESS || !mi)
            continue;
        if ((int)mi->HorizontalResolution == ph &&
            (int)mi->VerticalResolution == pv) {
            if (m != cur && gop->SetMode)
                gop->SetMode(gop, m);
            return;
        }
    }
}

int gfx_probe(void)
{
    EFI_GUID guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    void *iface = NULL;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info;
    UINTN fbsize_need;

    if (!gST || !gBS)
        return -1;
    iface = gfx_find_gop(&guid);
    if (!iface)
        return -1;
    gop = (EFI_GRAPHICS_OUTPUT_PROTOCOL *)iface;
    if (!gop->Mode || !gop->Mode->Info || !gop->Mode->FrameBufferBase)
        return -1;

    gfx_apply_edid_mode();

    info = gop->Mode->Info;
    if (info->PixelFormat > 2)                 /* BltOnly: no framebuffer */
        return -1;
    gfx_hres = (int)info->HorizontalResolution;
    gfx_vres = (int)info->VerticalResolution;
    if (gfx_hres < 320 || gfx_vres < 200)
        return -1;

    pix_per_scan = info->PixelsPerScanLine;
    /* the scanline stride must cover a full row; firmware reporting a
     * stride shorter than the width would write each row into the next
     * and skew the whole console, so refuse such a mode */
    if (pix_per_scan < (UINT32)gfx_hres)
        return -1;
    pix_fmt  = (UINT32)info->PixelFormat;
    pix_info = info->PixelInformation;
    /* a PixelBitMask mode whose masks are all zero renders every colour
     * as black (a blank screen); fall back to the common BGRX layout so
     * the console stays visible */
    if (pix_fmt == 2 &&
        !(pix_info.RedMask | pix_info.GreenMask | pix_info.BlueMask))
        pix_fmt = 1;
    fb = (volatile UINT32 *)(UINTN)gop->Mode->FrameBufferBase;

    fbsize_need = (UINTN)pix_per_scan * (UINTN)gfx_vres * 4;
    if (gop->Mode->FrameBufferSize < fbsize_need)
        return -1;

    /* cell geometry: 8x16 font; keep a sane minimum window */
    if (gfx_hres / FONT_W < 40 || gfx_vres / FONT_H < 12)
        return -1;

    return 0;
}

static void gfx_init(void)
{
    int cols = gfx_hres / FONT_W;
    int rows = gfx_vres / FONT_H;

    console_set_geometry(cols, rows);
    console_set_pixels(gfx_hres, gfx_vres);

    /* clear the whole screen to black */
    fill_rect(0, 0, (UINT32)gfx_hres, (UINT32)gfx_vres,
              color_u32(C_BLACK));

    /* title bar */
    fill_rect(0, 0, (UINT32)gfx_hres, FONT_H, color_u32((ATTR_TITLE >> 4) & 15));
    {
        UINT32 fg = color_u32(ATTR_TITLE & 15);
        const char *t = VELOX_TITLE;
        for (UINTN i = 0; t[i]; i++)
            draw_char((UINT32)i, 0, t[i], fg, color_u32((ATTR_TITLE >> 4) & 15));
    }

    /* separator */
    fill_rect(0, (UINT32)console_sep_row() * FONT_H,
              (UINT32)gfx_hres, FONT_H, color_u32((ATTR_SYS >> 4) & 15));
    {
        UINT32 fg = color_u32(ATTR_SYS & 15);
        for (int i = 0; i < cols; i++)
            draw_char((UINT32)i, (UINT32)console_sep_row(), '=', fg,
                      color_u32((ATTR_SYS >> 4) & 15));
    }

    /* side borders of the window */
    {
        UINT32 bc = color_u32(ATTR_BORDER & 15);
        UINT32 bg = color_u32((ATTR_BORDER >> 4) & 15);
        for (int r = console_win_top(); r < console_win_top() + console_win_h(); r++) {
            draw_char(0, (UINT32)r, '|', bc, bg);
            draw_char((UINT32)cols - 1, (UINT32)r, '|', bc, bg);
        }
    }
}

/* ------------------------------------------------------------------ */
/* mode inspection / switching (shell `gfxmode`)                        */
/* ------------------------------------------------------------------ */
int gfx_mode_count(void)
{
    if (!gop || !gop->Mode)
        return 0;
    return (int)gop->Mode->MaxMode;
}

int gfx_mode_current(void)
{
    if (!gop || !gop->Mode)
        return -1;
    return (int)gop->Mode->Mode;
}

int gfx_mode_get(int idx, int *hres, int *vres, int *pfmt, int *pscan)
{
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info = NULL;
    UINTN size = 0;

    if (!gop || !gop->QueryMode)
        return -1;
    if (gop->QueryMode(gop, (UINT32)idx, &size, &info) != EFI_SUCCESS || !info)
        return -1;
    *hres = (int)info->HorizontalResolution;
    *vres = (int)info->VerticalResolution;
    *pfmt = (int)info->PixelFormat;
    *pscan = (int)info->PixelsPerScanLine;
    return 0;
}

/* re-read the active mode after a SetMode and repaint everything */
static void gfx_apply_mode(void)
{
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info;

    if (!gop || !gop->Mode || !gop->Mode->Info || !gop->Mode->FrameBufferBase)
        return;
    info = gop->Mode->Info;
    gfx_hres     = (int)info->HorizontalResolution;
    gfx_vres     = (int)info->VerticalResolution;
    pix_per_scan = info->PixelsPerScanLine;
    pix_fmt      = (UINT32)info->PixelFormat;
    pix_info     = info->PixelInformation;
    fb = (volatile UINT32 *)(UINTN)gop->Mode->FrameBufferBase;
    if (pix_fmt == 2 &&
        !(pix_info.RedMask | pix_info.GreenMask | pix_info.BlueMask))
        pix_fmt = 1;
    gfx_init();
    console_redraw_window();
    console_repaint_input();
}

int gfx_mode_set(int idx)
{
    if (!gop || !gop->SetMode)
        return -1;
    if (gop->SetMode(gop, (UINT32)idx) != EFI_SUCCESS)
        return -1;
    gfx_apply_mode();
    return 0;
}

/* Diagnostic (shell `gopscan`): list every handle exposing GOP, so a
 * firmware whose console output is not the GPU can still be inspected. */
int gfx_scan_gop(void)
{
    EFI_GUID guid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
    UINTN count = 0, i;
    EFI_HANDLE *handles = NULL;

    if (!gBS || !gBS->LocateHandleBuffer)
        return -1;
    if (gBS->LocateHandleBuffer(2 /* ByProtocol */, &guid, NULL,
                                &count, &handles) != EFI_SUCCESS || !handles)
        return 0;
    cprintf("gopscan: %d handle(s) expose GOP\n", (int)count);
    for (i = 0; i < count; i++) {
        void *iface = NULL;
        if (gBS->HandleProtocol(handles[i], &guid, &iface) == EFI_SUCCESS &&
            iface) {
            EFI_GRAPHICS_OUTPUT_PROTOCOL *g =
                (EFI_GRAPHICS_OUTPUT_PROTOCOL *)iface;
            if (g->Mode && g->Mode->Info)
                cprintf("  handle %u: %ux%u fmt %d scan %u\n",
                        (unsigned)i,
                        g->Mode->Info->HorizontalResolution,
                        g->Mode->Info->VerticalResolution,
                        (int)g->Mode->Info->PixelFormat,
                        g->Mode->Info->PixelsPerScanLine);
            else
                cprintf("  handle %u: GOP (no mode info)\n", (unsigned)i);
        }
    }
    gBS->FreePool(handles);
    return (int)count;
}

const console_backend_t gfx_backend = {
    "gfx",
    gfx_init,
    gfx_row,
    gfx_input,
    gfx_title_right,
    gfx_cursor,
};