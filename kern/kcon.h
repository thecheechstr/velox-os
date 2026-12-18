#pragma once
#include <stdint.h>
#include "handoff.h"

/*
 * Velox v1.0 kernel - console multiplexer (M2.1).
 *
 * Every kernel message goes to the serial port always and to the
 * framebuffer when one is live, so a headless machine still shows
 * everything and a graphical one shows it twice. Input comes only
 * from the serial port (kser_getc); USB HID input joins in M2.3.
 *
 * Two-phase init: kcon_init() brings up serial immediately (the
 * lifeline must exist before paging is attempted), kcon_gfx() adds
 * the framebuffer once kmmu has mapped it.
 */
void kcon_init(void);                          /* serial only            */
int  kcon_gfx(const velox_handoff_t *h);       /* 1 = fb console active  */
void kcon_write(const char *s);
void kcon_putc(char c);
int  kcon_getc(void);                          /* -1 when nothing pending */
