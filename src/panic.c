/*
 * Velox OS - panic handler + stack-protector hooks.
 *
 * Reliability: every fatal condition prints a full diagnostic to the
 * console and parks the machine there, so failures are loud and
 * debuggable instead of silently corrupting state.
 */
#include "panic.h"
#include "console.h"
#include "printf.h"
#include "uefi.h"
#include <stdarg.h>

volatile int g_panic = 0;

/* stack protector hooks (clang -fstack-protector-strong) */
uint64_t __stack_chk_guard = 0x5E10C0DEDEADBEEFULL;

void __stack_chk_fail(void)
{
    panic("stack smashing detected");
}

void panic(const char *fmt, ...)
{
    va_list ap;
    char    buf[1024];

    g_panic = 1;

    /* stop taking interrupts; we are dying anyway */
    __asm__ volatile("cli");

    va_start(ap, fmt);
    velox_vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    console_puts_attr(ATTR_PANIC, "\n");
    console_puts_attr(ATTR_PANIC, "==============================================\n");
    console_puts_attr(ATTR_PANIC, " KERNEL PANIC\n");
    console_puts_attr(ATTR_PANIC, "==============================================\n");
    console_puts_attr(ATTR_PANIC, buf);
    console_puts_attr(ATTR_PANIC, "\nSystem halted. Reset the machine to continue.\n");

    /* park forever, but keep answering keys so the box stays sane */
    for (;;) {
        EFI_EVENT ev;
        UINTN     idx;

        if (!gST || !gST->ConIn)
            __asm__ volatile("hlt");
        ev = gST->ConIn->WaitForKey;
        gBS->WaitForEvent(1, &ev, &idx);
        {
            EFI_INPUT_KEY k;
            while (gST->ConIn->ReadKeyStroke(gST->ConIn, &k) == EFI_SUCCESS)
                ;   /* drain */
        }
    }
}
