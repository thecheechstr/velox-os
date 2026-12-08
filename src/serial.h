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
void serial_putc(char c);          /* blocking write, polls THRE (bounded)  */
void serial_write(const char *s);  /* write a NUL-terminated string         */
int  serial_getc(void);            /* polled read: next RX byte or -1       */
const char *serial_port(void);     /* "COM1"/"COM2"/"none" for diagnostics  */