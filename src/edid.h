#pragma once

/*
 * Velox OS - EDID base-block parsing (pure, no UEFI dependencies).
 *
 * Extracts the monitor's preferred (native) timing so the graphics
 * backend can boot into a resolution the panel can actually display.
 */

/* Return 0 and fill hres and vres from one detailed timing descriptor. */
int edid_dtd(const unsigned char *d, int *hres, int *vres);

/* Return 0 and fill hres and vres with the preferred (native) timing:
 * the first non-empty detailed timing descriptor (DTD1..DTD4).
 * Returns -1 if the blob is not a valid EDID or has no detailed timing. */
int edid_preferred(const unsigned char *edid, int *hres, int *vres);