/*
 * Velox OS - console backend: UEFI Simple Text Output.
 *
 * Paints cells through ConOut. Works on every UEFI machine, including
 * headless ones without a usable framebuffer; the gfx backend is
 * preferred when available.
 */
#include "console.h"
#include "panic.h"
#include "string.h"

#define WBUF_MAX 512

static EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *out;

static void widen(const char *s, UINTN len, CHAR16 *dst)
{
    for (UINTN i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        dst[i] = (c < 0x80) ? (CHAR16)c : (CHAR16)'?';
    }
    dst[len] = 0;
}

static void txt_row(int r, const char *text, int attr)
{
    /* clang vectorizes the widening loop below with aligned SSE stores;
     * pin the buffer to 16 bytes so the frame can never misalign it */
    CHAR16 wbuf[WBUF_MAX] __attribute__((aligned(16)));
    UINTN  len = velox_strlen(text);
    int    cols = console_cols();
    UINTN  width = (UINTN)cols - 2;
    UINTN  i;

    if (r < console_win_top() || r > console_win_top() + console_win_h() - 1)
        return;
    if (len > width)
        len = width;

    for (i = 0; i < len; i++)
        wbuf[i] = (CHAR16)(unsigned char)text[i];
    for (; i < width; i++)
        wbuf[i] = ' ';
    wbuf[i] = 0;

    out->SetAttribute(out, attr);
    out->SetCursorPosition(out, 1, (UINTN)r);
    out->OutputString(out, wbuf);
}

static void txt_input(const char *text, UINTN len, UINTN pos, int cursor_on)
{
    CHAR16 wbuf[WBUF_MAX] __attribute__((aligned(16)));
    CHAR16 cc[2] __attribute__((aligned(16)));
    UINTN  i, n = 0;
    int    cols = console_cols();
    UINTN  width = (UINTN)cols - 1;

    wbuf[n++] = '|';
    wbuf[n++] = ' ';
    wbuf[n++] = '>';
    wbuf[n++] = ' ';
    for (i = 0; i < len && n + 1 < width; i++)
        wbuf[n++] = (CHAR16)(unsigned char)text[i];
    while (n < width)
        wbuf[n++] = ' ';
    wbuf[n++] = '|';
    wbuf[n] = 0;

    out->SetAttribute(out, ATTR_INPUT);
    out->SetCursorPosition(out, 0, (UINTN)console_input_row());
    out->OutputString(out, wbuf);

    if (cursor_on) {
        cc[0] = (pos < len) ? (CHAR16)(unsigned char)text[pos] : ' ';
        cc[1] = 0;
        out->SetAttribute(out, ATTR_CURSOR);
        out->SetCursorPosition(out, 4 + pos, (UINTN)console_input_row());
        out->OutputString(out, cc);
    }

    out->SetAttribute(out, ATTR_DEFAULT);
    out->SetCursorPosition(out, 4 + pos, (UINTN)console_input_row());
    out->EnableCursor(out, cursor_on ? TRUE : FALSE);
}

static void txt_title_right(const char *s)
{
    UINTN len = velox_strlen(s);
    int   cols = console_cols();
    UINTN col;

    if (len == 0 || len > (UINTN)cols - 18)
        return;
    col = (UINTN)cols - len;

    out->SetAttribute(out, ATTR_TITLE);
    out->SetCursorPosition(out, col, 0);
    {
        CHAR16 wbuf[WBUF_MAX] __attribute__((aligned(16)));
        widen(s, len, wbuf);
        out->OutputString(out, wbuf);
    }
    out->SetAttribute(out, ATTR_DEFAULT);
    out->SetCursorPosition(out, 4, (UINTN)console_input_row());
}

static void txt_cursor(int on)
{
    out->EnableCursor(out, on ? TRUE : FALSE);
}

static void txt_init(void)
{
    UINTN c = 0, r = 0, fs = 0;
    int   cols, rows;

    out = gST->ConOut;
    if (!out)
        panic("text console: no Simple Text Output protocol");

    if (out->QueryMode(out, 0, &c, &r, &fs) != EFI_SUCCESS || c == 0 || r == 0) {
        c = 80;
        r = 25;
    }
    cols = (int)c;
    rows = (int)r;
    console_set_geometry(cols, rows);
    cols = console_cols();
    rows = console_rows();

    out->ClearScreen(out);

    /* title bar */
    out->SetAttribute(out, ATTR_TITLE);
    out->SetCursorPosition(out, 0, 0);
    {
        CHAR16 bar[WBUF_MAX] __attribute__((aligned(16)));
        for (int i = 0; i < cols; i++)
            bar[i] = ' ';
        bar[cols] = 0;
        out->OutputString(out, bar);
    }
    out->SetCursorPosition(out, 0, 0);
    {
        CHAR16 tw[WBUF_MAX] __attribute__((aligned(16)));
        widen(VELOX_TITLE, velox_strlen(VELOX_TITLE), tw);
        out->OutputString(out, tw);
    }

    /* separator */
    out->SetAttribute(out, ATTR_SYS);
    out->SetCursorPosition(out, 0, (UINTN)console_sep_row());
    {
        CHAR16 sep[WBUF_MAX] __attribute__((aligned(16)));
        for (int i = 0; i < cols; i++)
            sep[i] = '=';
        sep[cols] = 0;
        out->OutputString(out, sep);
    }

    /* side borders for the window and the input row */
    out->SetAttribute(out, ATTR_BORDER);
    for (int rr = console_win_top(); rr <= console_win_top() + console_win_h() - 1; rr++) {
        out->SetCursorPosition(out, 0, (UINTN)rr);
        out->OutputString(out, L"|");
        out->SetCursorPosition(out, (UINTN)cols - 1, (UINTN)rr);
        out->OutputString(out, L"|");
    }
    out->SetCursorPosition(out, 0, (UINTN)console_input_row());
    out->OutputString(out, L"|");
    out->SetCursorPosition(out, (UINTN)cols - 1, (UINTN)console_input_row());
    out->OutputString(out, L"|");

    out->SetAttribute(out, ATTR_DEFAULT);
    out->EnableCursor(out, TRUE);
}

const console_backend_t txt_backend = {
    "text",
    txt_init,
    txt_row,
    txt_input,
    txt_title_right,
    txt_cursor,
};