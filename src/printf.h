#pragma once
#include "uefi.h"
#include <stdarg.h>

/* formatted output into a caller buffer (returns logical length) */
INTN velox_vsnprintf(char *out, UINTN size, const char *fmt, va_list ap);
INTN velox_snprintf(char *out, UINTN size, const char *fmt, ...);

/* console output with color attribute (see console.h) */
void console_puts_attr(int attr, const char *s);
void cprintf(const char *fmt, ...);
void cprintf_attr(int attr, const char *fmt, ...);
