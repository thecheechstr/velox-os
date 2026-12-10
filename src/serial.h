#pragma once
#include "uefi.h"

/*
 * Serial (16550/16450 UART) console support.
 *
 * Velox probes COM1/COM2 at boot. When a UART is present it can:
 *   - act as the primary console on machines with no framebuffer
 *     (clean streaming text + input, instead of a raw ConOut stream), or
 *   - act as a secondary "tap" beside a graphical/text console: mirror
 *     committed output lines, echo typed characters and accept input.
 *
 * Everything is polled (no interrupts, no IRQ wiring) so the driver is
 * safe to use before/without any trap or PIC setup, and a misbehaving
 * UART disables itself instead of hanging the kernel.
 */

int  serial_init(void);            /* probe COM1/COM2; 1 if a UART answered */
int  serial_present(void);         /* 1 once a UART has been claimed        */
int  serial_putc(char c);          /* 1 sent, 0 dropped (bounded spin)      */
void serial_write(const char *s);  /* write until NUL or first drop         */
void serial_tx_revive(void);       /* re-enable TX after a mute (self-heal) */
int  serial_getc(void);            /* polled read: next RX byte or -1       */
const char *serial_port(void);     /* "COM1"/"COM2"/"none" for diagnostics  */