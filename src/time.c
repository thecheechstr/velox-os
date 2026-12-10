/*
 * Velox OS - timing via the timestamp counter.
 *
 * The TSC is read-only and always available on modern x86, so we get
 * precise timing without touching any hardware. Its frequency is
 * calibrated once at boot, in order of preference:
 *
 *   1. the 8254 PIT - exact by construction (its input clock is the
 *      NTSC colorburst, 1.193182 MHz), needs no interrupts and no
 *      firmware services, so it works on a chained instance whose
 *      predecessor already owns the IDT and the PIT (see pit_calibrate);
 *   2. a firmware timer event - the original method, now a *bounded*
 *      fallback for machines with no usable PIT (see fw_calibrate);
 *   3. a nominal 2 GHz, documented as the last resort.
 *
 * Why the PIT leads: the firmware-timer path used to call WaitForEvent
 * with no bound. On a chained image (serial `flash`) the first instance
 * has already taken over the IDT and reprogrammed the PIT, so the
 * firmware's timer events may never fire again and an unbounded wait
 * hung the new image in total silence before its first console output.
 * Measuring the PIT directly sidesteps firmware services entirely and
 * is more accurate besides.
 */
#include "time.h"
#include "uefi.h"
#include "traps.h"
#include "printf.h"

static UINT64 tsc_hz_g;
static UINT64 tsc0;
static int    calibrated;
static UINT64 cal_min, cal_max;
static UINT64 cal_hz[8];
static int    cal_n;

UINTN velox_rdtsc(void)
{
    UINT32 lo, hi;

    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((UINT64)hi << 32) | lo;
}

/* ---- 8254 PIT port I/O (calibration only; traps.c owns the rest) ---- */
static inline void pit_outb(UINT16 port, UINT8 val)
{
    __asm__ volatile ("outb %0, %1" :: "a"(val), "d"(port));
}
static inline UINT8 pit_inb(UINT16 port)
{
    UINT8 v;
    __asm__ volatile ("inb %1, %0" : "=a" (v) : "d" (port));
    return v;
}

/* 8254 input clock: the NTSC colorburst divided down, 1.193182 MHz.
 * Exact under emulation and to within the crystal tolerance (~0.01%)
 * on real hardware - a far better reference than a firmware timer. */
#define PIT_GATE_HZ  1193182ULL

/* bring-up diagnostic: dump the raw PIT-latch values of every
 * calibration sample to the console. Keep at 0 for shipping. */
#define TIME_CAL_DEBUG 0

/*
 * Calibrate the TSC against the PIT - no interrupts, no firmware
 * services, exact by construction.
 *
 * traps_init leaves channel 0 running; for the measurement we
 * temporarily reprogram it to divisor 65535, mode 3, a 55 ms free-run.
 * Two counter latches (command 0x00 to port 0x43) straddling a short
 * spin give the number of counter decrements between them - with one
 * crucial twist: in mode 3 the 8254 decrements the counter register by
 * *two* on every input clock (that is exactly how one down-counter
 * emits a 50% square wave), so the latched value advances at twice the
 * gate rate:
 *
 *     dc = (c1 - c2) mod 65536 = 2 * PIT_GATE_HZ * elapsed
 *     dt = TSC_hz * elapsed
 *     =>  TSC_hz = 2 * PIT_GATE_HZ * dt / dc
 *
 * Omitting the factor of 2 reads the TSC at exactly half its true rate
 * (measured on real hardware and under QEMU alike; see the 8254 mode-3
 * description and QEMU's i8254 pit_get_count, which counts 2*d). The
 * spin target keeps elapsed far below the 55 ms period for any
 * plausible TSC rate; every sample is sanity-checked into
 * [50 MHz, 10 GHz] and the median rejects the occasional latch pair
 * that straddles a counter reload. A dead or absent PIT yields no
 * valid sample and the caller falls through to the firmware-timer path.
 */
static int pit_calibrate(void)
{
    UINT64 hz[8];
    int    n = 0;

    /* mode 3, lo/hi, divisor 65535: a 55 ms free-run */
    pit_outb(0x43, 0x36);
    pit_outb(0x40, 0xFF);
    pit_outb(0x40, 0xFF);
    {   /* let the new divisor take hold before the first latch */
        UINT64 s = velox_rdtsc();
        while (velox_rdtsc() - s < 200000ULL)
            ;
    }

    for (int i = 0; i < 5; i++) {
        UINT16 c1, c2;
        UINT64 t1, t2, dc, dt, h;

        pit_outb(0x43, 0x00);             /* latch channel 0 counter */
        c1 = (UINT16)(pit_inb(0x40) | (pit_inb(0x40) << 8));
        t1 = velox_rdtsc();
        do {
            t2 = velox_rdtsc();
        } while (t2 - t1 < 4000000ULL);   /* ~1-40 ms of wall time */
        pit_outb(0x43, 0x00);
        c2 = (UINT16)(pit_inb(0x40) | (pit_inb(0x40) << 8));
        t2 = velox_rdtsc();

        dt = t2 - t1;
        dc = (UINT16)(c1 - c2);           /* the counter counts down */
        if (!dt || !dc)
            continue;
        h = PIT_GATE_HZ * dt * 2 / dc;    /* mode 3 decrements by 2 per clock */
#if TIME_CAL_DEBUG
        cprintf("[time] pit sample %d: c1=%u c2=%u dt=%llu dc=%llu -> %llu MHz\n",
                i, (unsigned)c1, (unsigned)c2, dt, dc, h / 1000000ULL);
#endif
        if (h < 50000000ULL || h > 10000000000ULL)
            continue;                     /* implausible: skip sample */
        hz[n++] = h;
    }

    /* restore Velox's tick configuration: mode 3, divisor 1193 */
    pit_outb(0x43, 0x36);
    pit_outb(0x40, 0xA9);
    pit_outb(0x40, 0x04);

    if (!n)
        return 0;
    for (int i = 1; i < n; i++) {         /* insertion sort (n <= 5) */
        UINT64 v = hz[i];
        int    j = i - 1;
        while (j >= 0 && hz[j] > v) {
            hz[j + 1] = hz[j];
            j--;
        }
        hz[j + 1] = v;
    }
    cal_min    = hz[0];
    cal_max    = hz[n - 1];
    cal_n      = n;
    tsc_hz_g   = hz[n / 2];
    calibrated = 1;
    return 1;
}

/* Upper bound for the firmware-timer liveness probe, in TSC cycles. At
 * any plausible TSC rate this is ~0.1-1 s of wall time: long enough for
 * a live 5 ms timer to fire even under heavy emulation jitter, short
 * enough that a dead timer service costs a fraction of a second. */
#define FW_PROBE_BOUND  (1ULL << 28)

/*
 * Calibrate against a firmware timer event - the original v0.1 method,
 * now a fallback for machines with no usable PIT.
 *
 * It is strictly bounded: a plain WaitForEvent would hang forever when
 * the firmware's timer service is dead, which is exactly the state a
 * chained image (serial `flash`) inherits from a predecessor that has
 * already taken over the IDT and the PIT. We first arm a short timer and
 * poll CheckEvent against FW_PROBE_BOUND; only if it actually fires do
 * we run the eight 50 ms windows, and then WaitForEvent is known to
 * return promptly.
 */
static int fw_calibrate(void)
{
    EFI_EVENT  ev = NULL;
    EFI_STATUS st;
    int        alive = 0;
    UINT64     t0;

    st = gBS->CreateEvent(EVT_TIMER, TPL_APPLICATION, NULL, NULL, &ev);
    if (st != EFI_SUCCESS || !ev)
        return 0;

    t0 = velox_rdtsc();
    if (gBS->SetTimer(ev, 1, 50000) == EFI_SUCCESS) {    /* 5 ms */
        while (velox_rdtsc() - t0 < FW_PROBE_BOUND) {
            if (gBS->CheckEvent(ev) == EFI_SUCCESS) {
                alive = 1;
                break;
            }
            __asm__ volatile ("pause");
        }
    }
    gBS->CloseEvent(ev);
    if (!alive)
        return 0;

    /* service proven alive: fresh event, eight 50 ms windows, median of
     * the per-window rates (robust against emulation scheduling jitter) */
    st = gBS->CreateEvent(EVT_TIMER, TPL_APPLICATION, NULL, NULL, &ev);
    if (st != EFI_SUCCESS || !ev)
        return 0;
    for (int i = 0; i < 8; i++) {
        UINT64 a = velox_rdtsc();
        UINT64 d, h;
        UINTN  idx = 0;

        if (gBS->SetTimer(ev, 1, 500000) != EFI_SUCCESS) /* 50 ms */
            break;
        if (gBS->WaitForEvent(1, &ev, &idx) != EFI_SUCCESS)
            break;
        d = velox_rdtsc() - a;
        if (!d)
            continue;
        h = d * 20;                    /* hz = ticks / 0.05 s */
        cal_hz[cal_n++] = h;
    }
    gBS->CloseEvent(ev);
    if (!cal_n)
        return 0;
    for (int i = 1; i < cal_n; i++) {  /* insertion sort (n <= 8) */
        UINT64 v = cal_hz[i];
        int    j = i - 1;
        while (j >= 0 && cal_hz[j] > v) {
            cal_hz[j + 1] = cal_hz[j];
            j--;
        }
        cal_hz[j + 1] = v;
    }
    cal_min    = cal_hz[0];
    cal_max    = cal_hz[cal_n - 1];
    tsc_hz_g   = cal_hz[cal_n / 2];
    calibrated = 1;
    return 1;
}

void time_init(void)
{
    tsc0       = velox_rdtsc();
    calibrated = 0;
    cal_n      = 0;
    cal_min    = 0;
    cal_max    = 0;

    /* PIT first (exact, interrupt-free, works chained), firmware timer
     * as a bounded fallback, nominal 2 GHz as the documented last
     * resort. See the file header for why the order matters. */
    if (pit_calibrate())
        return;
    if (fw_calibrate())
        return;
    tsc_hz_g = 2000000000ULL;   /* nominal fallback, documented */
}

UINT64 time_hz_min(void) { return cal_min; }
UINT64 time_hz_max(void) { return cal_max; }

UINT64 time_ticks(void) { return velox_rdtsc() - tsc0; }
UINT64 time_hz(void)    { return tsc_hz_g; }
int    time_calibrated(void) { return calibrated; }

/*
 * Clock source: the 8254 PIT tick counter (IRQ0). Velox programs the
 * PIT itself (divisor 1193, mode 3) and owns the vector, so the tick
 * period is exact by construction: 1193 / 1193182.5 s = 999847 ns,
 * plus/minus the PIT crystal's tolerance. The TSC fills in the
 * fraction of the current tick; if IRQ0 is masked or absent (ticks
 * stay zero) we fall back to a pure TSC clock.
 */
#define PIT_TICK_NS  999847ULL

UINT64 time_us(void)
{
    if (traps_active() && traps_ticks() > 0) {
        UINT64 t  = traps_ticks();
        UINT64 dt = velox_rdtsc() - traps_tick_tsc();
        return (t * PIT_TICK_NS) / 1000ULL +
               (dt * 1000000ULL) / (tsc_hz_g ? tsc_hz_g : 2000000000ULL);
    }
    return (time_ticks() * 1000000ULL) /
           (tsc_hz_g ? tsc_hz_g : 2000000000ULL);
}

UINT64 time_ms(void) { return time_us() / 1000; }

void time_hms(UINT64 ms, UINT32 *h, UINT32 *m, UINT32 *s)
{
    UINT64 t = ms / 1000;

    *h = (UINT32)(t / 3600);
    *m = (UINT32)((t / 60) % 60);
    *s = (UINT32)(t % 60);
}
