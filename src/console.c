/*
 * Velox OS - console: framed text GUI with pluggable backends.
 *
 * Layout (in cells):
 *   0              title bar
 *   1 .. rows-3    scrolling output window with side borders
 *   rows-2         separator line
 *   rows-1         command input line with caret
 *
 * This file owns the shared window model: line buffering, wrapping and
 * scrolling. Backends (txtcon.c for UEFI text cells, gfx.c for the GOP
 * framebuffer) only paint rows and chrome. Output never uses firmware
 * auto-scroll, so the title bar and input line stay fixed while output
 * scrolls inside the window. All writes are bounds-checked.
 */
#include "console.h"
#include "panic.h"
#include "string.h"
#include "serial.h"

#define MAX_WIN_LINES 64
#define LINE_MAX      240

static const console_backend_t *be;

/* 1 when a UART sits beside a display console: committed output lines
 * are mirrored to it and typed characters echoed, so a serial terminal
 * can watch and type while the local display stays primary */
static int serial_tap;

/* Latched in console_init, before the higher-half switch: 1 when the
 * active backend streams output line-by-line (serial) and the window
 * model must not repaint it. It must be an int latched pre-switch:
 * comparing `be` against &serial_backend inside console_redraw_window
 * would run in higher-half code, where &serial_backend is a high-mapped
 * address while `be` still holds the identity-mapped address latched at
 * boot - the two never compare equal, and the guard would silently stop
 * guarding (re-streaming the whole window on every scroll). */
static int be_streams;

static int cols = 80, rows = 25;
static int pix_w, pix_h;
static int win_top = 1, win_bot = 22, sep_row = 23, input_row = 24;
static int win_h;                 /* rows in the output window */
static int win_count;             /* committed lines shown (<= win_h) */
static int attr_default = ATTR_DEFAULT;

static char  linebuf[MAX_WIN_LINES][LINE_MAX];
static UINT8 lineattr[MAX_WIN_LINES];

static char  pending[LINE_MAX];
static UINTN pend_len;
static int   pend_attr = ATTR_DEFAULT;

/* last input line state, so cursor(on/off) can repaint it */
static char  in_buf[LINE_MAX];
static UINTN in_len, in_pos;
static int   in_cursor = 1;

static UINTN g_input_pos = 4;     /* caret column on the input row */

/* ------------------------------------------------------------------ */
void console_set_geometry(int c, int r)
{
    if (c < 20) c = 20;
    if (r < 8)  r = 8;
    cols = c;
    rows = r;
    win_top = 1;
    win_h   = rows - 3;
    if (win_h > MAX_WIN_LINES)
        win_h = MAX_WIN_LINES;
    win_bot   = win_top + win_h - 1;
    sep_row   = rows - 2;
    input_row = rows - 1;
}

void console_set_pixels(int w, int h) { pix_w = w; pix_h = h; }

int  console_win_top(void)   { return win_top; }
int  console_win_h(void)     { return win_h; }
int  console_sep_row(void)   { return sep_row; }
int  console_input_row(void) { return input_row; }

void console_redraw_window(void)
{
    /* the serial backend streams: there is no window to repaint, and
     * repainting would resend every line to the terminal. be_streams is
     * latched pre-higher-half-switch in console_init (see its definition)
     * so this check never straddles the identity/high-half mappings. */
    if (be_streams)
        return;
    for (int i = 0; i < win_count; i++)
        be->draw_row(win_top + i, linebuf[i], lineattr[i]);
    for (int i = win_count; i < win_h; i++)
        be->draw_row(win_top + i, "", attr_default);
}

/* commit the pending line into the window, scrolling if needed */
static void commit_line(void)
{
    int slot;

    if (win_count < win_h) {
        slot = win_count++;
    } else {
        /* shift the window up by one line */
        for (int i = 0; i < win_h - 1; i++) {
            lineattr[i] = lineattr[i + 1];
            for (int j = 0; j < LINE_MAX; j++)
                linebuf[i][j] = linebuf[i + 1][j];
        }
        slot = win_h - 1;
        console_redraw_window();
    }

    {
        UINTN n = pend_len < LINE_MAX - 1 ? pend_len : LINE_MAX - 1;
        for (UINTN i = 0; i < n; i++)
            linebuf[slot][i] = pending[i];
        linebuf[slot][n] = '\0';
    }
    lineattr[slot] = (UINT8)pend_attr;
    pend_len = 0;

    /* Mirror to the UART tap before drawing: if the display backend
     * faults mid-row (e.g. a framebuffer invalidated by a mode
     * change), the line still reaches the tap - a panic that dies
     * inside its own draw would otherwise be silent on serial. Blank
     * lines are skipped so routine empty commits add no stray
     * newlines. */
    if (serial_tap && linebuf[slot][0]) {
        serial_write(linebuf[slot]);
        serial_putc('\r');
        serial_putc('\n');
    }

    be->draw_row(win_top + slot, linebuf[slot], lineattr[slot]);
}

/* ------------------------------------------------------------------ */
void console_init(void)
{
    /* Backend choice:
     *   1. graphical framebuffer (GOP) when present;
     *   2. otherwise a real UART, when present: a polled 16550 gives a
     *      clean streaming console with interactive input, which beats
     *      a raw ConOut stream (and on headless/QEMU "-vga none" the
     *      firmware ConOut is itself just that raw stream);
     *   3. otherwise UEFI text cells (panics inside if ConOut is absent).
     * When a UART sits beside a display console it is not the backend but
     * a tap: mirror + echo + serial input (see serial_tap). */
    extern int gfx_probe(void);

    serial_init();

    if (gfx_probe() == 0)
        be = &gfx_backend;
    else
    if (serial_present())
        be = &serial_backend;
    else
        be = &txt_backend;
    be->init();

    /* latch the streaming-backend decision here, while `be` and the
     * backend symbols still share one mapping (this runs before the
     * higher-half switch); see the be_streams definition */
    be_streams = (be == &serial_backend);

    serial_tap = serial_present() && !be_streams;

    win_count = 0;
    pend_len  = 0;
    console_redraw_window();

    in_len = in_pos = 0;
    in_buf[0] = '\0';
    in_cursor = 1;
    be->draw_input(in_buf, in_len, in_pos, in_cursor);
}

int console_cols(void) { return cols; }
int console_rows(void) { return rows; }
const char *console_backend(void) { return be ? be->name : "(none)"; }
int console_pix_w(void) { return pix_w; }
int console_pix_h(void) { return pix_h; }

void console_puts_attr(int attr, const char *s)
{
    if (attr < 0)
        attr = attr_default;

    while (*s) {
        char c = *s++;

        if (c == '\n') {
            pend_attr = attr;
            commit_line();
            continue;
        }
        if (c == '\r')
            continue;
        if (pend_len + 1 >= (UINTN)cols - 2) {
            pend_attr = attr;
            commit_line();               /* manual wrap */
        }
        pending[pend_len++] = c;
    }
}

void console_newline(void)
{
    pend_attr = attr_default;
    commit_line();
}

void console_clear_output(void)
{
    win_count = 0;
    pend_len  = 0;
    console_redraw_window();
}

void console_input_set(const char *text, UINTN len, UINTN pos, int cursor_on)
{
    if (pos > len)
        pos = len;
    if (len >= LINE_MAX)
        len = LINE_MAX - 1;
    g_input_pos = 4 + pos;

    for (UINTN i = 0; i < len; i++)
        in_buf[i] = text[i];
    in_buf[len] = '\0';
    in_len  = len;
    in_pos  = pos;
    in_cursor = cursor_on;

    be->draw_input(in_buf, len, pos, cursor_on);
}

void console_title_right(const char *s)
{
    be->draw_title_right(s);
}

void console_cursor(int on)
{
    in_cursor = on;
    be->draw_input(in_buf, in_len, in_pos, on);
}

/* redraw the input row from the stored state (used after a mode change
 * repaints the screen from scratch) */
void console_repaint_input(void)
{
    be->draw_input(in_buf, in_len, in_pos, in_cursor);
}