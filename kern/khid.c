/*
 * Velox v1.0 kernel - USB HID boot-protocol devices (M2.3).
 *
 * Decodes the two report layouts the USB boot protocol defines (the
 * same ones QEMU's usb-kbd/usb-mouse emit, verified against
 * hw/usb/dev-hid.c + hw/input/hid.c):
 *
 *   keyboard, 8 bytes: [modifiers, reserved, keycode x6]
 *     modifiers: bit0 L-Ctrl, 1 L-Shift, 2 L-Alt, 3 L-Gui, 4..7 right
 *     keycodes: USB HID usage ids (0x04-0x1D = a..z, 0x1E-0x27 = 1..0,
 *     0x28 Enter, 0x29 Esc, 0x2A Backspace, 0x2B Tab, 0x2C Space, ...)
 *
 *   mouse, 4 bytes (QEMU): [buttons, dx, dy, dz]
 *     buttons: bit0 L, bit1 R, bit2 M; dx/dy/dz signed bytes.
 *     Sign note: QEMU delivers dy screen-positive (down); a spec-
 *     conformant mouse reports Y up-positive, so real hardware may
 *     need the dy sign flipped here - the gate settles it.
 *
 * Reports are state-based on QEMU (the endpoint NAKs while idle, then
 * returns the current state), so identical consecutive reports are
 * deduplicated and press/release is derived from the delta against the
 * previous report.
 *
 * The mouse drives a 16x16 block cursor on the framebuffer console:
 * underlying pixels are saved and restored, so the cursor is clean
 * over text too. Serial-only machines: kgfx pixel access is a no-op.
 */
#include "kusb.h"
#include "kgfx.h"
#include "kprintf.h"

#define CUR_W 16
#define CUR_H 16

static int      cur_x = -1, cur_y = -1;      /* -1 = not on screen */
static uint32_t cur_saved[CUR_W * CUR_H];
static int      cur_valid;

static void cursor_show(int x, int y)
{
    int w = (int)kgfx_width(), h = (int)kgfx_height();

    if (!w || !h)
        return;
    if (x < 0)
        x = 0;
    if (y < 0)
        y = 0;
    if (x > w - CUR_W)
        x = w - CUR_W;
    if (y > h - CUR_H)
        y = h - CUR_H;

    uint32_t fg = kgfx_pack(0xFF, 0xFF, 0xFF);

    for (int j = 0; j < CUR_H; j++)
        for (int i = 0; i < CUR_W; i++)
            cur_saved[j * CUR_W + i] = kgfx_getpix(x + i, y + j);
    cur_valid = 1;
    kgfx_fill(x, y, CUR_W, CUR_H, fg);
    cur_x = x;
    cur_y = y;
}

static void cursor_hide(void)
{
    if (!cur_valid)
        return;
    for (int j = 0; j < CUR_H; j++)
        for (int i = 0; i < CUR_W; i++)
            kgfx_putpix(cur_x + i, cur_y + j,
                        cur_saved[j * CUR_W + i]);
    cur_valid = 0;
}

static void cursor_move(int dx, int dy)
{
    int w = (int)kgfx_width(), h = (int)kgfx_height();
    int nx, ny;

    if (cur_x < 0) {                    /* first movement: appear */
        cursor_show(w / 2, h / 2);
        return;
    }
    nx = cur_x + dx;
    ny = cur_y + dy;
    if (nx < 0) nx = 0;
    if (ny < 0) ny = 0;
    if (nx > w - CUR_W) nx = w - CUR_W;
    if (ny > h - CUR_H) ny = h - CUR_H;
    cursor_hide();
    cursor_show(nx, ny);
}

/* kgfx cursor hook (see kgfx.h): the cursor is a screen-space overlay.
 * mode 1 (pre-scroll): restore the saved background but keep the
 * state - the repaint follows right after the memmove. mode 2: repaint
 * at the stored screen coordinates (re-saves what is under it now).
 * mode 3 (screen cleared): reset to "not shown". */
void khid_cursor_hook(int mode)
{
    if (mode == 3) {
        cur_valid = 0;
        cur_x = cur_y = -1;
        return;
    }
    if (!cur_valid)
        return;
    if (mode == 1) {
        for (int j = 0; j < CUR_H; j++)
            for (int i = 0; i < CUR_W; i++)
                kgfx_putpix(cur_x + i, cur_y + j,
                            cur_saved[j * CUR_W + i]);
        return;
    }
    cursor_show(cur_x, cur_y);
}

/* ---- keyboard ---- */

/* usage id -> printable, or a named key. shift applies to the letter
 * and symbol range; returns 1 when *out or *name was filled. */
static int kbd_char(uint8_t u, int shift, char *out, const char **name)
{
    static const char *sym_u[] = { "!","@","#","$","%","^","&","*" };
    static char fname[4];                /* F1..F10 (single-threaded) */

    *out = '\0';
    *name = 0;

    if (u >= 0x04 && u <= 0x1D) {               /* a..z */
        *out = (char)('a' + (u - 0x04));
        if (shift)
            *out = (char)(*out - 'a' + 'A');
        return 1;
    }
    if (u >= 0x1E && u <= 0x26) {               /* 1..9 */
        *out = shift ? sym_u[u - 0x1E][0] : (char)('1' + (u - 0x1E));
        return 1;
    }
    if (u == 0x27) {                            /* 0 */
        *out = shift ? ')' : '0';
        return 1;
    }
    switch (u) {
    case 0x28: *name = "ENTER";  return 1;
    case 0x29: *name = "ESC";    return 1;
    case 0x2A: *name = "BSP";    return 1;
    case 0x2B: *name = "TAB";    return 1;
    case 0x2C: *out = ' ';       return 1;
    case 0x2D: *out = shift ? '_' : '-'; return 1;
    case 0x2E: *out = shift ? '+' : '='; return 1;
    case 0x2F: *out = shift ? '{' : '['; return 1;
    case 0x30: *out = shift ? '}' : ']'; return 1;
    case 0x31: *out = shift ? '|' : '\\'; return 1;
    case 0x32: *out = shift ? '~' : '#'; return 1;
    case 0x33: *out = shift ? ':' : ';'; return 1;
    case 0x34: *out = shift ? '"' : '\''; return 1;
    case 0x35: *out = shift ? '~' : '`'; return 1;
    case 0x4F: *name = "RIGHT";  return 1;
    case 0x50: *name = "LEFT";   return 1;
    case 0x51: *name = "DOWN";   return 1;
    case 0x52: *name = "UP";     return 1;
    default:
        if (u >= 0x3A && u <= 0x44) {           /* F1..F11 */
            int n = u - 0x3A + 1;

            fname[0] = 'F';
            if (n < 10) {
                fname[1] = (char)('0' + n);
                fname[2] = '\0';
            } else {
                fname[1] = '1';
                fname[2] = (char)('0' + n - 10);
                fname[3] = '\0';
            }
            *name = fname;
            return 1;
        }
        return 0;
    }
}

/* per-device decode state: the previous report */
static uint8_t kbd_prev_mod;
static uint8_t kbd_prev_keys[6];

static void khid_keyboard(kusb_dev_t *d, const uint8_t *r)
{
    int shift = (r[0] & 0x02) != 0;      /* L or R shift */

    (void)d;
    for (int i = 0; i < 6; i++) {
        uint8_t now = r[2 + i], was = kbd_prev_keys[i];

        if (now == was)
            continue;
        if (now && !was) {               /* press */
            char c;
            const char *name;

            if (kbd_char(now, shift, &c, &name)) {
                if (name)
                    kprintf("key: %s\n", name);
                else
                    kprintf("key: %c\n", c);
            } else {
                kprintf("key: 0x%02x\n", now);
            }
        } else {                          /* release */
            char c;
            const char *name;

            if (kbd_char(was, shift, &c, &name)) {
                if (name)
                    kprintf("key up: %s\n", name);
                else
                    kprintf("key up: %c\n", c);
            } else {
                kprintf("key up: 0x%02x\n", was);
            }
        }
    }
    kbd_prev_mod = r[0];
    for (int i = 0; i < 6; i++)
        kbd_prev_keys[i] = r[2 + i];
}

/* ---- mouse ---- */

static uint8_t mse_prev_btn;
static int     mse_seen;                 /* first report drawn cursor */

static void khid_mouse(kusb_dev_t *d, const uint8_t *r, uint32_t len)
{
    (void)d;
    uint8_t btn = r[0];
    int dx = (int8_t)r[1];
    int dy = (int8_t)r[2];
    int dz = len > 3 ? (int8_t)r[3] : 0;

    if (!mse_seen) {
        mse_seen = 1;
        cursor_show((int)kgfx_width() / 2, (int)kgfx_height() / 2);
    }
    if (btn != mse_prev_btn) {
        static const char *names[3] = { "L", "R", "M" };

        for (int i = 0; i < 3; i++) {
            int now = (btn >> i) & 1, was = (mse_prev_btn >> i) & 1;

            if (now && !was)
                kprintf("mouse: %s press\n", names[i]);
            else if (!now && was)
                kprintf("mouse: %s release\n", names[i]);
        }
        mse_prev_btn = btn;
    }
    if (dx || dy || dz) {
        if (dz)
            kprintf("mouse: dx=%d dy=%d dz=%d\n", dx, dy, dz);
        else
            kprintf("mouse: dx=%d dy=%d\n", dx, dy);
    }
    if (dx || dy)
        cursor_move(dx, dy);
}

void khid_handle_report(kusb_dev_t *d, const uint8_t *rpt, uint32_t len)
{
    if (d->is_keyboard && len >= 8)
        khid_keyboard(d, rpt);
    else if (d->is_mouse && len >= 3)
        khid_mouse(d, rpt, len);
}