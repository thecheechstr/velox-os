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

EFI_STATUS efi_main(EFI_HANDLE image_handle, EFI_SYSTEM_TABLE *st)
{
    gImageHandle = image_handle;   /* kept for LoadImage (serial `flash`) */

    gST = st;
    gBS = st->BootServices;
    gRT = st->RuntimeServices;

    if (!gST || !gBS || !gST->ConOut || !gST->ConIn)
        panic("firmware did not provide a usable system table");

    console_init();

    /* Arm the firmware watchdog as a crash-recovery net. AMI (and some
     * other firmware) arms a watchdog during boot - on this board it
     * expires after ~5 minutes and resets the machine. Velox runs as a
     * UEFI app and never calls ExitBootServices, so the timer stays
     * under our control from here on: we keep it armed and the shell
     * loop re-arms it about once a second (wdog_pet in shell.c), so a
     * healthy system is never reset. If Velox hangs or triple-faults,
     * the shell loop stops petting, the countdown expires after
     * VELOX_WDT_SECS, and the firmware resets the box - an unattended
     * crash recovers by itself. (WatchdogTimeout == 0 disables it.) */
    if (gBS->SetWatchdogTimer)
        gBS->SetWatchdogTimer(VELOX_WDT_SECS, 0, 0, NULL);

    /* order matters: console first (we can report failures), then
     * hardware detection, then the trap layer - it owns the IDT and
     * programs the PIT, which the TSC calibration then measures against
     * (pit_calibrate needs a running counter), and installing the trap
     * stubs early means any fault below is diagnosed instead of
     * triple-faulting - then calibration, then our page tables, then
     * execution moves to the higher half and the rest of bring-up
     * continues there. The PIC handoff (traps_ticks_enable, which
     * unmasks IRQ0) is deliberately NOT part of this sequence - in
     * fact this build never calls it at all; see the comment at the
     * shell in mm_after_switch() for why the tick stays off. */
    cpu_detect();
    traps_init();
    time_init();
    mm_init();
    mm_enter_highhalf(mm_high_delta());   /* never returns: mm_after_switch() */
}

/* continuation of efi_main once execution runs in the higher-half
 * mapping; everything here uses the high aliases of kernel code and
 * the identity aliases of firmware structures */
void mm_after_switch(void)
{
    mem_init();
    kmalloc_init();

    {
        char title[48];
        velox_snprintf(title, sizeof(title), "TSC %u MHz",
                       (unsigned)(time_hz() / 1000000));
        console_title_right(title);
    }

    shell_init();

    /* The 1 kHz tick stays OFF in this build. traps_ticks_enable()
     * (8259A handoff + IRQ0 unmask + sti) is the one v0.7 addition
     * the real AMI board cannot tolerate: with its tick live, polled
     * serial RX corrupted on roughly half of all xfer frames, gfx mode
     * switches glitched or hard-froze the machine, `reset` hung, and
     * the shell died idle within minutes. A build identical in every
     * other respect, with this single call removed, was clean on all
     * four - xfer 8/8 first-try ACKs, the full gfxmode walk rendered
     * correctly, reset rebooted, idle stable (A/B bisect, 2026-12-12).
     * The tick was a precision nicety for `uptime`; time.c runs on
     * the calibrated TSC clock instead, exactly as v0.6 did. Bring-up
     * likewise stays interrupt-free, keeping the silent-boot-crash
     * window of early v0.7 closed. traps.c keeps the handoff
     * implementation for a board that tolerates it. */
    shell_loop();          /* never returns */
}