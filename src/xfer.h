#pragma once
/*
 * Serial file transfer + hot-load (debug aid). See xfer.c for the wire
 * protocol. `flash` receives a PE image over the serial tap and hands it
 * to the firmware with LoadImage + StartImage, so a freshly built kernel
 * can be pushed down a serial cable and run immediately - no boot media.
 */
void xfer_flash(void);   /* shell command: receive an image and run it */