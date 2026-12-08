#pragma once
#include "uefi.h"

/* TSC-based timing. Calibrated once at boot against a 10 ms firmware
 * timer event, so no interrupts or hardware programming are needed. */

void    time_init(void);
UINT64  time_ticks(void);            /* TSC ticks since calibration */
UINT64  time_us(void);
UINT64  time_ms(void);
UINT64  time_hz(void);
UINT64  time_hz_min(void);
UINT64  time_hz_max(void);
int     time_calibrated(void);
void    time_hms(UINT64 ms, UINT32 *h, UINT32 *m, UINT32 *s);
