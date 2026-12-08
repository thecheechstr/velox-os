#pragma once
#include "uefi.h"

void  *velox_memcpy(void *dst, const void *src, UINTN n);
void  *velox_memmove(void *dst, const void *src, UINTN n);
void  *velox_memset(void *dst, int c, UINTN n);
int    velox_memcmp(const void *a, const void *b, UINTN n);
UINTN  velox_strlen(const char *s);
int    velox_strcmp(const char *a, const char *b);
int    velox_strncmp(const char *a, const char *b, UINTN n);
UINTN  velox_strnlen(const char *s, UINTN n);
