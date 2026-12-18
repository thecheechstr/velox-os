#pragma once
#include <stdint.h>

/*
 * Velox v1.0 kernel - time base (M2.2).
 *
 * The handoff carries the preloader's calibrated TSC frequency; the
 * kernel cannot run firmware timer events to calibrate for itself, so
 * every bounded wait in the kernel (AHCI command polls, link training)
 * is measured against the TSC with that frequency. ktime_init stores
 * it once; ktime_us is monotonic microseconds since then.
 */
void     ktime_init(uint64_t tsc_hz);
uint64_t ktime_us(void);          /* us since ktime_init (wraps at 2^64) */
void     ktime_mdelay(uint64_t us);   /* bounded busy-wait, TSC-based    */
