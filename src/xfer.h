#pragma once
#include "uefi.h"
/*
 * Serial file transfer + hot-load / persist (debug aid). See xfer.c for
 * the wire protocol. `flash` receives a PE image over the serial tap and
 * hands it to the firmware with LoadImage + StartImage, so a freshly
 * built kernel can be pushed down a serial cable and run immediately -
 * RAM-only, gone at the next reboot. `flashdisk` does the same receive
 * but first writes the image back to \EFI\BOOT\BOOTX64.EFI on every ESP
 * volume it can find, so the new image survives a reboot.
 *
 * v1.0 adds the kernel path: `putk` receives a flat-binary kernel (no
 * PE check) and saves it as \KERNEL.BIN on the ESP volumes; `bootk`
 * (src/bootk.c) then hands the machine to it.
 */
void xfer_flash(void);      /* shell: receive an image and run it (RAM)   */
void xfer_flashdisk(void);  /* shell: receive, persist to the ESP, run it */
void xfer_putk(void);       /* shell: receive a kernel, save it to ESPs   */

/* The receive loop without the PE-signature check: the v1.0 kernel is
 * a flat binary (nothing to sign). On success *out_size holds the
 * image length and buf holds exactly the received bytes. */
EFI_STATUS xfer_recv_flat(const char *tag, UINT8 *buf, UINTN cap,
                          UINTN *out_size);