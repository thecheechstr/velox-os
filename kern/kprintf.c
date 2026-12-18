/*
 * Velox v1.0 kernel - formatted output (see kprintf.h).
 */
#include <stdarg.h>
#include <stdint.h>
#include "kprintf.h"
#include "kcon.h"

static void emit_ch(char c)
{
    kcon_putc(c);
}

static void emit_str(const char *s)
{
    while (*s)
        emit_ch(*s++);
}

/* pad to width with '0' or ' ' (the only two pad characters);
 * left flips the padding to the trailing side (space-padded) */
static void emit_pad(char pad, int n)
{
    while (n-- > 0)
        emit_ch(pad);
}

static void emit_num(uint64_t v, int base, int neg, int upper,
                     char pad, int width, int left)
{
    static const char digs_l[] = "0123456789abcdef";
    static const char digs_u[] = "0123456789ABCDEF";
    const char *digs = upper ? digs_u : digs_l;
    char buf[21];
    int i = (int)sizeof(buf) - 1;
    int n;

    buf[i] = '\0';
    if (!v)
        buf[--i] = '0';
    while (v) {
        buf[--i] = digs[v % (uint64_t)base];
        v /= (uint64_t)base;
    }
    if (neg)
        buf[--i] = '-';
    n = (int)sizeof(buf) - 1 - i;
    if (left) {
        emit_str(&buf[i]);
        emit_pad(' ', width > n ? width - n : 0);
        return;
    }
    if (neg && pad == '0') {        /* "-0005", not "0-05" */
        int len = n + 1;

        emit_ch('-');
        emit_pad('0', width > len ? width - len : 0);
        emit_str(&buf[i + 1]);
        return;
    }
    emit_pad(pad, width > n ? width - n : 0);
    emit_str(&buf[i]);
}

void kprintf(const char *fmt, ...)
{
    va_list ap;
    int width, pad, lmod, conv, left;
    char c;

    va_start(ap, fmt);
    while ((c = *fmt++) != '\0') {
        if (c != '%') {
            emit_ch(c);
            continue;
        }

        /* flags: '0' zero-pad and '-' left-align are implemented */
        pad = ' ';
        left = 0;
        for (;;) {
            if (*fmt == '0') {
                pad = '0';
                fmt++;
            } else if (*fmt == '-') {
                left = 1;
                fmt++;
            } else {
                break;
            }
        }

        /* width */
        width = 0;
        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + (*fmt++ - '0');

        /* length modifiers: any run of l's means 64-bit here */
        lmod = 0;
        while (*fmt == 'l') {
            lmod = 1;
            fmt++;
        }

        conv = *fmt++;
        switch (conv) {
        case 's': {
            const char *s = va_arg(ap, const char *);
            int n = 0;

            while (s[n])
                n++;
            if (left) {
                emit_str(s);
                emit_pad(' ', width > n ? width - n : 0);
            } else {
                emit_pad(' ', width > n ? width - n : 0);
                emit_str(s);
            }
            break;
        }
        case 'c':
            emit_ch((char)va_arg(ap, int));
            break;
        case 'd':
        case 'i': {
            int64_t v = lmod ? va_arg(ap, int64_t)
                             : (int64_t)(int)va_arg(ap, int);
            uint64_t u = v < 0 ? -(uint64_t)v : (uint64_t)v;

            emit_num(u, 10, v < 0, 0, pad, width, left);
            break;
        }
        case 'u': {
            uint64_t v = lmod ? va_arg(ap, uint64_t)
                              : (uint64_t)(unsigned)va_arg(ap, unsigned);

            emit_num(v, 10, 0, 0, pad, width, left);
            break;
        }
        case 'x':
        case 'X': {
            uint64_t v = lmod ? va_arg(ap, uint64_t)
                              : (uint64_t)(unsigned)va_arg(ap, unsigned);

            emit_num(v, 16, 0, conv == 'X', pad, width, left);
            break;
        }
        case 'p':
            emit_str("0x");
            emit_num((uint64_t)(uintptr_t)va_arg(ap, void *), 16, 0, 0,
                     ' ', 0, 0);
            break;
        case '%':
            emit_ch('%');
            break;
        default:
            /* unknown spec: echo "%" + the char verbatim rather than
             * desync the stream */
            emit_ch('%');
            emit_ch((char)conv);
            break;
        }
    }
    va_end(ap);
}
