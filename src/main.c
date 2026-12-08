/*
 * Velox OS - kernel entry point.
 *
 * Runs as a UEFI boot application on x86-64 (PE32+, subsystem 10).
 * The firmware hands us the system table; everything else is built
 * from there. No libc, no multiboot, no BIOS: this boots on any
 * modern UEFI machine straight from a FAT32 ESP.
 */
#include "uefi.h"
#include "console.h"
#include "input.h"
#include "mem.h"
#include "kmalloc.h"
#include "cpu.h"
#include "time.h"
#include "shell.h"
#include "printf.h"
#include "panic.h"
#include "traps.h"
#include "mm.h"

EFI_SYSTEM_TABLE     *gST;
EFI_BOOT_SERVICES    *gBS;
EFI_RUNTIME_SERVICES *gRT;
EFI_HANDLE           gImageHandle;

/* Boot trace: a one-word marker after each bring-up stage. Invaluable
 * for localising a silent hang - e.g. the serial-`flash` chain, where a
 * chained image used to die inside time_init with no output at all.
 * Set to 0 for a clean boot; keep at 1 while bring-up is in progress. */
#define VELOX_BOOT_TRACE 1
#if VELOX_BOOT_TRACE
#define TRACE(stage) cprintf("[boot] " stage "\n")
#else
#define TRACE(stage) ((void)0)
#endif

EFI_STATUS efi_main(EFI_HANDLE image_handle, EFI_SYSTEM_TABLE *st)
{
    gImageHandle = image_handle;   /* kept for LoadImage (serial `flash`) */

    gST = st;
    gBS = st->BootServices;
    gRT = st->RuntimeServices;

    if (!gST || !gBS || !gST->ConOut || !gST->ConIn)
        panic("firmware did not provide a usable system table");

    console_init();
    TRACE("console up");

    /* Kill the firmware watchdog before it can fire. AMI (and some other
     * firmware) arms a watchdog during boot - on this board it expires
     * after ~5 minutes. Velox runs as a UEFI app and never calls
     * ExitBootServices, so nothing else disables it; left armed, the
     * firmware resets the machine every time it expires. Captured live:
     * reboots locked to a 308-309 s period, silent (no Velox panic), and
     * never seen under OVMF/QEMU because OVMF arms no watchdog. UEFI
     * WatchdogTimeout == 0 disables the timer. */
    if (gBS->SetWatchdogTimer)
        gBS->SetWatchdogTimer(0, 0, 0, NULL);

    /* order matters: console first (we can report failures), then
     * hardware detection, then the trap layer - it owns the IDT and
     * programs the PIT, which the TSC calibration then measures against
     * (pit_calibrate needs a running counter), and installing the trap
     * stubs early means any fault below is diagnosed instead of
     * triple-faulting - then calibration, then our page tables, then
     * execution moves to the higher half and the rest of bring-up
     * continues there */
    cpu_detect();
    TRACE("cpu");
    traps_init();
    TRACE("traps");
    time_init();
    TRACE("time");
    mm_init();
    TRACE("mm");
    mm_enter_highhalf(mm_high_delta());   /* never returns: mm_after_switch() */
}

/* continuation of efi_main once execution runs in the higher-half
 * mapping; everything here uses the high aliases of kernel code and
 * the identity aliases of firmware structures */
void mm_after_switch(void)
{
    TRACE("higher half");
    mem_init();
    kmalloc_init();
    TRACE("mem/heap");

    {
        char title[48];
        velox_snprintf(title, sizeof(title), "TSC %u MHz",
                       (unsigned)(time_hz() / 1000000));
        console_title_right(title);
    }

    shell_init();
    shell_loop();          /* never returns */
}