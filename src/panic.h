#pragma once
#include "uefi.h"

void panic(const char *fmt, ...) __attribute__((noreturn, format(printf, 1, 2)));
void __stack_chk_fail(void) __attribute__((noreturn));

#define assert(x) \
    ((x) ? (void)0 : panic("assertion failed: \"%s\" at %s:%d", #x, __FILE__, __LINE__))
