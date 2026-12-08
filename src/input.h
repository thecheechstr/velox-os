#pragma once
#include "uefi.h"

/* key codes delivered to the shell (printable ASCII passes through) */
#define KEY_ENTER 0x0D
#define KEY_BS    0x7F
#define KEY_TAB   0x09
#define KEY_ESC   0x1B
#define KEY_UP    0x101
#define KEY_DOWN  0x102
#define KEY_LEFT  0x103
#define KEY_RIGHT 0x104
#define KEY_HOME  0x105
#define KEY_END   0x106
#define KEY_DEL   0x107

void    input_poll(void);     /* drain ConIn into the ring buffer */
int     input_get(void);      /* next key code, or -1 when empty */
UINT64  input_drops(void);    /* keys dropped on overflow */
UINT16  input_last_scan(void);
UINT16  input_last_uni(void);
UINTN   input_keylog(UINTN max, UINT32 *out);   /* newest first */
