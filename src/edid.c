/*
 * Velox OS - EDID base-block parsing (pure, no UEFI dependencies).
 *
 * The preferred (native) timing of a monitor is, by convention, the first
 * non-empty detailed timing descriptor (DTD1) in the EDID base block. We
 * read it so the graphics backend can boot into a resolution the panel can
 * actually display instead of trusting whatever mode the firmware chose.
 */
#include "edid.h"

int edid_dtd(const unsigned char *d, int *hres, int *vres)
{
    unsigned pxclk;
    int h, v;

    /* pixel clock in 10 kHz units; a zero clock means an unused slot */
    pxclk = (unsigned)d[0] | ((unsigned)d[1] << 8);
    if (pxclk == 0)
        return -1;

    h = d[2] | ((d[4] & 0xF0) << 4);
    v = d[5] | ((d[7] & 0xF0) << 4);
    if (h == 0 || v == 0)
        return -1;

    *hres = h;
    *vres = v;
    return 0;
}

int edid_preferred(const unsigned char *e, int *hres, int *vres)
{
    /* EDID base block header magic: 00 FF FF FF FF FF FF 00 */
    if (e[0] != 0x00 || e[1] != 0xFF || e[2] != 0xFF || e[3] != 0xFF ||
        e[4] != 0xFF || e[5] != 0xFF || e[6] != 0xFF || e[7] != 0x00)
        return -1;

    /* detailed timing descriptors live at 0x36, 0x48, 0x5A, 0x6C */
    {
        static const int off[4] = { 0x36, 0x48, 0x5A, 0x6C };
        int i;
        for (i = 0; i < 4; i++) {
            if (edid_dtd(e + off[i], hres, vres) == 0)
                return 0;
        }
    }
    return -1;
}