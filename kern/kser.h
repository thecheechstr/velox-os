#pragma once
#include <stdint.h>

/*
 * Velox v1.0 kernel - minimal polled 16550 serial console.
 *
 * The kernel is firmware-free: no UEFI, no firmware data. Port I/O is
 * the one thing every x86 machine still guarantees, so COM1/COM2 is
 * the kernel's lifeline. Mirrors the preloader's proven init sequence
 * (src/serial.c): scratch-register handshake, 115200 8N1, polled I/O,
 * bounded spins that never wedge.
 */
int  kser_init(void);              /* probe COM1/COM2; 1 if a UART answered */
int  kser_putc(char c);            /* 1 sent, 0 dropped (bounded spin)      */
void kser_write(const char *s);    /* write until NUL or first drop         */
int  kser_getc(void);              /* next RX byte or -1 (polled)           */