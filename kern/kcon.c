/*
 * Velox v1.0 kernel - console multiplexer (see kcon.h).
 */
#include "kcon.h"
#include "kser.h"
#include "kgfx.h"

static int gfx_live;

void kcon_init(void)
{
    kser_init();            /* COM1/COM2 probe; 0 = no UART, still run */
}

int kcon_gfx(const velox_handoff_t *h)
{
    gfx_live = kgfx_init(h);
    return gfx_live;
}

void kcon_write(const char *s)
{
    kser_write(s);
    if (gfx_live)
        kgfx_write(s);
}

void kcon_putc(char c)
{
    kser_putc(c);
    if (gfx_live)
        kgfx_putc(c);
}

int kcon_getc(void)
{
    return kser_getc();
}
