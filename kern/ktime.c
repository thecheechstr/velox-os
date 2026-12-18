/*
 * Velox v1.0 kernel - time base (see ktime.h).
 *
 * rdtsc is serialising enough for bounded waits (the AHCI poll re-reads
 * device registers between ticks anyway). A zero or missing calibration
 * falls back to 1 GHz: every wait stays bounded, only the numbers drift.
 */
#include "ktime.h"

static uint64_t tsc_hz;
static uint64_t tsc_base;

static inline uint64_t ktime_tsc(void)
{
    uint32_t lo, hi;

    __asm__ volatile ("rdtsc" : "=a" (lo), "=d" (hi));
    return ((uint64_t)hi << 32) | lo;
}

void ktime_init(uint64_t hz)
{
    tsc_hz = hz ? hz : 1000000000ULL;
    tsc_base = ktime_tsc();
}

uint64_t ktime_us(void)
{
    uint64_t d = ktime_tsc() - tsc_base;
    /* split so the 1e6 multiply cannot overflow 64 bits: an hour at
     * 4 GHz is ~1.4e13 ticks, and 1.4e13 * 1e6 would wrap */
    return (d / tsc_hz) * 1000000ULL + (d % tsc_hz) * 1000000ULL / tsc_hz;
}

void ktime_mdelay(uint64_t us)
{
    uint64_t end = ktime_us() + us;

    while (ktime_us() < end)
        ;
}
