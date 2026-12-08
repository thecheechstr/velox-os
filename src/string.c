/*
 * Velox OS - freestanding string/memory routines.
 * Word-oriented copies for speed; no libc assumptions anywhere.
 */
#include "string.h"

void *velox_memcpy(void *dst, const void *src, UINTN n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;

    /* 8-byte chunks while possible */
    while (((uintptr_t)d & 7) && n) { *d++ = *s++; n--; }
    while (n >= 8) {
        uint64_t v;
        __builtin_memcpy(&v, s, 8);
        __builtin_memcpy(d, &v, 8);
        d += 8; s += 8; n -= 8;
    }
    if (n) {
        /* volatile byte loop: clang must not expand this into a
         * memcpy/memmove libc call (we link against no libc) */
        volatile uint8_t *vd = (volatile uint8_t *)d;
        const volatile uint8_t *vs = (const volatile uint8_t *)s;
        do { *vd++ = *vs++; } while (--n);
    }
    return dst;
}

void *velox_memmove(void *dst, const void *src, UINTN n)
{
    uint8_t *d = dst;
    const uint8_t *s = src;

    if (d == s || n == 0)
        return dst;
    if (d < s) {
        return velox_memcpy(dst, src, n);
    }
    d += n; s += n;
    while (n--)
        *--d = *--s;
    return dst;
}

void *velox_memset(void *dst, int c, UINTN n)
{
    uint8_t *d = dst;
    uint64_t v = (uint8_t)c;
    v |= v << 8; v |= v << 16; v |= v << 32;

    while (((uintptr_t)d & 7) && n) { *d++ = (uint8_t)c; n--; }
    while (n >= 8) {
        __builtin_memcpy(d, &v, 8);
        d += 8; n -= 8;
    }
    if (n) {
        /* volatile byte loop: never expands into a libc memset call */
        volatile uint8_t *vd = (volatile uint8_t *)d;
        uint8_t cv = (uint8_t)c;
        do { *vd++ = cv; } while (--n);
    }
    return dst;
}

int velox_memcmp(const void *a, const void *b, UINTN n)
{
    const uint8_t *x = a, *y = b;
    while (n--) {
        if (*x != *y)
            return (int)*x - (int)*y;
        x++; y++;
    }
    return 0;
}

UINTN velox_strlen(const char *s)
{
    const char *p = s;
    while (*p)
        p++;
    return (UINTN)(p - s);
}

int velox_strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

int velox_strncmp(const char *a, const char *b, UINTN n)
{
    while (n && *a && *a == *b) { a++; b++; n--; }
    if (!n)
        return 0;
    return (int)(uint8_t)*a - (int)(uint8_t)*b;
}

UINTN velox_strnlen(const char *s, UINTN n)
{
    UINTN i = 0;
    while (i < n && s[i])
        i++;
    return i;
}

/*
 * libc-compatible entry points. Clang expands __builtin_memcpy and
 * friends with variable sizes into calls to these symbols; since we
 * link against no libc, we provide them ourselves. (The velox_
 * routines above use volatile loops for their tails, so there is no
 * recursion risk.)
 */
void *memcpy(void *d, const void *s, unsigned long n)
{ return velox_memcpy(d, s, n); }
void *memmove(void *d, const void *s, unsigned long n)
{ return velox_memmove(d, s, n); }
void *memset(void *d, int c, unsigned long n)
{ return velox_memset(d, c, n); }
int memcmp(const void *a, const void *b, unsigned long n)
{ return velox_memcmp(a, b, n); }
