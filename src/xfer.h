#pragma once
/*
 * Serial file transfer + hot-load / persist (debug aid). See xfer.c for
 * the wire protocol. `flash` receives a PE image over the serial tap and
 * hands it to the firmware with LoadImage + StartImage, so a freshly
 * built kernel can be pushed down a serial cable and run immediately -
 * RAM-only, gone at the next reboot. `flashdisk` does the same receive
 * but first writes the image back to \EFI\BOOT\BOOTX64.EFI on every ESP
 * volume it can find, so the new image survives a reboot.
 */
void xfer_flash(void);      /* shell: receive an image and run it (RAM)   */
void xfer_flashdisk(void);  /* shell: receive, persist to the ESP, run it */