/*
 * Velox OS - serial console (16550/16450 UART), polled.
 *
 * Two roles, decided by console.c at boot:
 *   - primary console  on machines with no framebuffer (clean streaming
 *     text plus interactive input, replacing a raw ConOut stream);
 *   - secondary tap    beside a gfx/text console: mirrors committed
 *     output lines, echoes typed characters, accepts serial input.
 *
 * Polled I/O only (no IRQs), so it works before traps/PIT are set up.
 * A UART that stops accepting writes is disabled rather than spinning
 * forever - reliability over heroics.
 */
#include "serial.h"
#include "console.h"
#include "string.h"

/* ---- raw port I/O ---- */
static inline void outb(UINT16 port, UINT8 val)
{
    __asm__ volatile ("outb %0, %1" :: "a"(val), "d"(port));
}
static inline UINT8 inb(UINT16 port)
{
    UINT8 v;
    __asm__ volatile ("inb %1, %0" : "=a" (v) : "d" (port));
    return v;
}

/* 16550 register offsets from the base */
#define RTHR  0x0     /* transmit hold (write)          */
#define RRBR  0x0     /* receive buffer   (read)        */
#define RIER  0x1     /* interrupt enable               */
#define RFCR  0x2     /* FIFO control (write)           */
#define RLCR  0x3     /* line control (DLAB selects DLL/DLH) */
#define RMCR  0x4     /* modem control                  */
#define RLSR  0x5     /* line status                    */
#define RMSR  0x6     /* modem status                   */
#define RSCR  0x7     /* scratch                        */

#define LSR_THRE 0x20 /* transmitter hold empty         */
#define LSR_DR   0x01 /* data ready                     */
#define LCR_DLAB 0x80

#define TX_TIMEOUT 0x4000   /* bounded spin (~16 ms at PIO speed), then
                             * drop the character: a backpressured far
                             * end must never wedge the kernel */

static UINT16 g_base;          /* 0 = no UART claimed */
static int    g_on;            /* 1 = UART claimed and initialized   */
static int    g_tx_on;         /* 0 = TX muted (RX stays alive!)     */
static int    g_tx_fails;      /* consecutive putc timeouts          */

static const struct { UINT16 port; const char *name; } g_cands[] = {
    { 0x3F8, "COM1" },
    { 0x2F8, "COM2" },
};

/* scratch-register handshake: a real 16450/16550 echoes what we write */
static int uart_probe(UINT16 base)
{
    outb(base + RIER, 0x00);
    outb(base + RLCR, 0x00);          /* DLAB off: reach SCR */
    outb(base + RSCR, 0x5A);
    if (inb(base + RSCR) != 0x5A)
        return 0;
    outb(base + RSCR, 0xA5);
    if (inb(base + RSCR) != 0xA5)
        return 0;
    outb(base + RSCR, 0x00);
    return 1;
}

static void uart_init(UINT16 base)
{
    outb(base + RIER, 0x00);          /* no interrupts: polled only   */
    outb(base + RLCR, LCR_DLAB);
    outb(base + RTHR, 0x01);          /* DLL: divisor 1  = 115200 baud */
    outb(base + RIER, 0x00);          /* DLH: 0                              */
    outb(base + RLCR, 0x03);          /* 8 data, no parity, 1 stop       */
    outb(base + RFCR, 0xC7);          /* FIFO on, clear RX+TX, 4-byte trigger */
    outb(base + RMCR, 0x0B);          /* DTR | RTS | OUT2               */
    outb(base + RIER, 0x00);
    /* drop any byte the firmware left in the FIFO */
    for (int i = 0; i < 8 && (inb(base + RLSR) & LSR_DR); i++)
        (void)inb(base + RRBR);
}

int serial_init(void)
{
    for (unsigned i = 0; i < sizeof(g_cands) / sizeof(g_cands[0]); i++) {
        if (uart_probe(g_cands[i].port)) {
            g_base = g_cands[i].port;
            uart_init(g_base);
            g_on = 1;
            g_tx_on = 1;
            g_tx_fails = 0;
            return 1;
        }
    }
    g_base = 0;
    g_on = 0;
    g_tx_on = 0;
    return 0;
}

int serial_present(void) { return g_on; }

const char *serial_port(void)
{
    if (!g_on)
        return "none";
    for (unsigned i = 0; i < sizeof(g_cands) / sizeof(g_cands[0]); i++)
        if (g_cands[i].port == g_base)
            return g_cands[i].name;
    return "uart";
}

/* Write one character; returns 1 when sent, 0 when dropped (the far
 * end is backpressured). The spin is bounded, and a stalled write
 * must never wedge the kernel: serial_write() aborts the rest of a
 * string on the first drop, so one stuck character costs one spin,
 * not one per character. */
int serial_putc(char c)
{
    if (!g_on || !g_tx_on)
        return 0;
    for (UINT32 t = TX_TIMEOUT; t; t--) {
        if (inb(g_base + RLSR) & LSR_THRE) {
            outb(g_base + RTHR, (UINT8)c);
            g_tx_fails = 0;
            return 1;
        }
    }
    /* THRE never came up: the far end is backpressured (its socket is
     * full) or the UART is wedged. Drop the character - never spin
     * forever - and after a few consecutive failures mute TX only:
     * a stuck output must never take the keyboard (RX) down with it.
     * serial_tx_revive() re-enables TX once the far end drains. */
    if (++g_tx_fails >= 8)
        g_tx_on = 0;
    return 0;
}

/* Poll the transmitter once per input pass: when TX was muted, bring
 * it back as soon as the UART accepts again (self-healing). */
void serial_tx_revive(void)
{
    if (g_on && !g_tx_on && (inb(g_base + RLSR) & LSR_THRE))
        g_tx_on = 1;
}

void serial_write(const char *s)
{
    while (*s) {
        if (!serial_putc(*s))
            break;              /* stalled: drop the rest, don't crawl */
        s++;
    }
}

int serial_getc(void)
{
    if (!g_on)
        return -1;
    if (inb(g_base + RLSR) & LSR_DR)
        return inb(g_base + RRBR);
    return -1;
}

/* ------------------------------------------------------------------ */
/* console backend: used as the primary console on headless machines   */
/* ------------------------------------------------------------------ */

static void ser_init(void)
{
    console_set_geometry(80, 24);
    console_set_pixels(0, 0);
}

static void ser_draw_row(int row, const char *text, int attr)
{
    (void)row; (void)attr;
    if (!text[0])
        return;                 /* blank commits add no stray newline */
    serial_write(text);
    serial_putc('\r');
    serial_putc('\n');
}

static void ser_draw_input(const char *t, UINTN n, UINTN p, int c)
{
    (void)t; (void)n; (void)p; (void)c;
    /* typed characters are echoed per-char by the shell; there is no
     * caret/frame to repaint on a raw serial line */
}

static void ser_title_right(const char *s) { (void)s; }
static void ser_cursor(int on)             { (void)on; }

const console_backend_t serial_backend = {
    "serial",
    ser_init,
    ser_draw_row,
    ser_draw_input,
    ser_title_right,
    ser_cursor,
};