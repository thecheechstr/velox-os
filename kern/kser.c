/*
 * Velox v1.0 kernel - polled 16550 serial (see kser.h).
 * Standalone: no shared headers with the preloader beyond nothing -
 * the register set and init sequence mirror src/serial.c, which was
 * proven on real AMI firmware and OVMF.
 */
#include "kser.h"

/* register offsets (DLAB=0 unless noted) */
#define RRBR 0x0       /* receive buffer            (DLL when DLAB=1) */
#define RTHR 0x0       /* transmit holding          (DLL when DLAB=1) */
#define RIER 0x1       /* interrupt enable          (DLH when DLAB=1) */
#define RFCR 0x2       /* FIFO control (write-only)                    */
#define RLCR 0x3       /* line control                                     */
#define RMCR 0x4       /* modem control                                    */
#define RLSR 0x5       /* line status                                      */
#define RSCR 0x7       /* scratch                                          */

#define LSR_THRE 0x20  /* transmitter hold empty */
#define LSR_DR   0x01  /* data ready             */
#define LCR_DLAB 0x80  /* divisor latch access   */

#define TX_TIMEOUT 0x4000   /* bounded spin (~16 ms at PIO speed), then
                             * drop the character: a backpressured far end
                             * must never wedge the kernel (as src/serial.c) */

static uint16_t g_base;      /* 0 = no UART claimed */
static int      g_on;

static inline void outb(uint16_t port, uint8_t val)
{
    __asm__ volatile ("outb %0, %1" :: "a" (val), "d" (port));
}

static inline uint8_t inb(uint16_t port)
{
    uint8_t v;
    __asm__ volatile ("inb %1, %0" : "=a" (v) : "d" (port));
    return v;
}

/* scratch-register handshake: a real 16450/16550 echoes what we write */
static int uart_probe(uint16_t base)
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

static void uart_init(uint16_t base)
{
    outb(base + RIER, 0x00);          /* no interrupts: polled only */
    outb(base + RLCR, LCR_DLAB);
    outb(base + RTHR, 0x01);          /* DLL: divisor 1 = 115200 baud */
    outb(base + RIER, 0x00);          /* DLH: 0                            */
    outb(base + RLCR, 0x03);          /* 8 data, no parity, 1 stop        */
    outb(base + RFCR, 0xC7);          /* FIFO on, clear RX+TX, 4-byte trig */
    outb(base + RMCR, 0x0B);          /* DTR | RTS | OUT2                  */
    outb(base + RIER, 0x00);
    /* drop any byte the preloader left in the FIFO */
    for (int i = 0; i < 8 && (inb(base + RLSR) & LSR_DR); i++)
        (void)inb(base + RRBR);
}

int kser_init(void)
{
    static const uint16_t cands[] = { 0x3F8, 0x2F8 };

    for (unsigned i = 0; i < sizeof(cands) / sizeof(cands[0]); i++) {
        if (uart_probe(cands[i])) {
            g_base = cands[i];
            uart_init(g_base);
            g_on = 1;
            return 1;
        }
    }
    g_base = 0;
    g_on = 0;
    return 0;
}

int kser_putc(char c)
{
    if (!g_on)
        return 0;
    for (uint32_t t = TX_TIMEOUT; t; t--) {
        if (inb(g_base + RLSR) & LSR_THRE) {
            outb(g_base + RTHR, (uint8_t)c);
            return 1;
        }
    }
    return 0;                       /* stalled: drop, never spin forever */
}

void kser_write(const char *s)
{
    while (*s) {
        if (!kser_putc(*s))
            break;                  /* stalled: drop the rest, don't crawl */
        s++;
    }
}

int kser_getc(void)
{
    if (!g_on)
        return -1;
    if (inb(g_base + RLSR) & LSR_DR)
        return inb(g_base + RRBR);
    return -1;
}