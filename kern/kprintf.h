#pragma once

/*
 * Velox v1.0 kernel - formatted output (M2.1).
 *
 * Minimal vprintf-shaped formatter for the kernel console: %s %c
 * %d %i %u %x %X %p %%, optional '0' zero-pad and '-' left-align
 * flags with field width, and l/ll length modifiers (64-bit args are
 * the norm here). Everything
 * goes out through kcon_putc, so serial and framebuffer see the
 * same stream. No floating point, no positional args, no library
 * dependency beyond the compiler's built-in va_list.
 */
void kprintf(const char *fmt, ...);
