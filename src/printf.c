/*
 * Velox OS - kernel printf.
 *
 * Supports: %d %i %u %x %X %c %s %p %%, flags '-' '0' ' ',
 * field width, precision for %s. Freestanding: no libc.
 */
#include "printf.h"
#include "string.h"

typedef struct {
    char  *buf;
    UINTN  size;
    UINTN  pos;      /* characters written so far (logical) */
    UINTN  cap;      /* bytes actually stored (size-1) */
} pbuf_t;

static void pb_putc(pbuf_t *b, char c)
{
    if (b->pos < b->cap)
        b->buf[b->pos] = c;
    b->pos++;
}

static void pb_puts(pbuf_t *b, const char *s, UINTN len)
{
    for (UINTN i = 0; i < len; i++)
        pb_putc(b, s[i]);
}

static void pb_pad(pbuf_t *b, char c, int n)
{
    while (n-- > 0)
        pb_putc(b, c);
}

static void pb_u64(pbuf_t *b, uint64_t v, unsigned base, int upper,
                   int width, int zero, int left, int sign)
{
    char tmp[24];
    int  n = 0;
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int  total;

    if (v == 0)
        tmp[n++] = '0';
    while (v) {
        tmp[n++] = digits[v % base];
        v /= base;
    }
    total = n + (sign ? 1 : 0);          /* width includes the sign */

    if (width > total) {
        if (left) {
            if (sign)
                pb_putc(b, '-');
            while (n--)
                pb_putc(b, tmp[n]);
            pb_pad(b, ' ', width - total);
            return;
        }
        if (zero) {
            if (sign)
                pb_putc(b, '-');
            pb_pad(b, '0', width - total);
        } else {
            pb_pad(b, ' ', width - total);
            if (sign)
                pb_putc(b, '-');
        }
    } else if (sign) {
        pb_putc(b, '-');
    }
    while (n--)
        pb_putc(b, tmp[n]);
}

static void pb_s(pbuf_t *b, const char *s, int width, int prec, int left)
{
    UINTN len;
    int   pad;

    if (!s) {
        s = "(null)";
        if (prec < 0)
            prec = 6;
    }
    len = velox_strlen(s);
    if (prec >= 0 && (UINTN)prec < len)
        len = (UINTN)prec;
    pad = width > (int)len ? width - (int)len : 0;
    if (!left)
        pb_pad(b, ' ', pad);
    pb_puts(b, s, len);
    if (left)
        pb_pad(b, ' ', pad);
}

INTN velox_vsnprintf(char *out, UINTN size, const char *fmt, va_list ap)
{
    pbuf_t b = { out, size, 0, size ? size - 1 : 0 };

    if (!out || size == 0)
        return 0;

    while (*fmt) {
        int   left = 0, zero = 0;
        int   width = 0, prec = -1;
        int   lng = 0;               /* number of 'l' modifiers */
        char  c;

        if (*fmt != '%') {
            pb_putc(&b, *fmt++);
            continue;
        }
        fmt++;
        for (;;) {
            if (*fmt == '-') { left = 1; fmt++; }
            else if (*fmt == '0') { zero = 1; fmt++; }
            else if (*fmt == ' ') { fmt++; }
            else break;
        }
        while (*fmt >= '0' && *fmt <= '9')
            width = width * 10 + (*fmt++ - '0');
        if (*fmt == '.') {
            fmt++;
            prec = 0;
            while (*fmt >= '0' && *fmt <= '9')
                prec = prec * 10 + (*fmt++ - '0');
        }
        while (*fmt == 'l') { lng++; fmt++; }
        c = *fmt++;
        switch (c) {
        case 'd': case 'i': {
            int64_t sv;
            uint64_t u;
            int neg;

            if (lng)
                sv = va_arg(ap, int64_t);
            else
                sv = va_arg(ap, int);
            neg = sv < 0;
            if (neg)
                u = (uint64_t)(-(sv + 1)) + 1;
            else
                u = (uint64_t)sv;
            pb_u64(&b, u, 10, 0, width, zero, left, neg);
            break;
        }
        case 'u':
            if (lng)
                pb_u64(&b, va_arg(ap, uint64_t), 10, 0, width, zero, left, 0);
            else
                pb_u64(&b, va_arg(ap, unsigned), 10, 0, width, zero, left, 0);
            break;
        case 'x': case 'X':
            if (lng)
                pb_u64(&b, va_arg(ap, uint64_t), 16, c == 'X', width, zero, left, 0);
            else
                pb_u64(&b, va_arg(ap, unsigned), 16, c == 'X', width, zero, left, 0);
            break;
        case 'c':
            pb_putc(&b, (char)va_arg(ap, int));
            break;
        case 's':
            pb_s(&b, va_arg(ap, const char *), width, prec, left);
            break;
        case 'p': {
            uint64_t v = (uint64_t)(uintptr_t)va_arg(ap, void *);
            pb_puts(&b, "0x", 2);
            pb_u64(&b, v, 16, 0, 16, 1, 0, 0);
            break;
        }
        case '%':
            pb_putc(&b, '%');
            break;
        case '\0':
            fmt--;
            break;
        default:
            pb_putc(&b, '%');
            pb_putc(&b, c);
            break;
        }
    }
    /* terminate at the end of the content, not just at the cap,
     * or callers scanning for NUL run into uninitialized bytes */
    if (b.pos < b.cap)
        b.buf[b.pos] = '\0';
    b.buf[b.cap] = '\0';
    return (INTN)b.pos;
}

INTN velox_snprintf(char *out, UINTN size, const char *fmt, ...)
{
    va_list ap;
    INTN    n;

    va_start(ap, fmt);
    n = velox_vsnprintf(out, size, fmt, ap);
    va_end(ap);
    return n;
}

void cprintf_attr(int attr, const char *fmt, ...)
{
    char  buf[1024];
    va_list ap;

    va_start(ap, fmt);
    velox_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    console_puts_attr(attr, buf);
}

void cprintf(const char *fmt, ...)
{
    char  buf[1024];
    va_list ap;

    va_start(ap, fmt);
    velox_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    console_puts_attr(-1, buf);   /* -1 = default attribute */
}
