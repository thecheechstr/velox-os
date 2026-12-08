/*
 * Velox OS - serial file transfer + hot-load (debug aid).
 *
 * `flash` receives a PE/COFF image from the serial tap using a simple
 * stop-and-wait framed protocol, then hands it to the firmware with
 * LoadImage + StartImage so the new image runs immediately - no boot
 * media required. Built for iterating on Velox over a serial cable while
 * debugging; the received image is never written to disk.
 *
 * Why this works without ExitBootServices: Boot Services are still live,
 * so the firmware's PE/COFF loader (LoadImage) can map a new image from a
 * source buffer and StartImage can transfer control to it. The new image
 * re-runs the whole bring-up; mm_init() reads CR3, copies the current
 * tables and picks the next free higher-half window, so a chained image
 * maps itself alongside (not over) the running one.
 *
 * Wire protocol (sender -> Velox), one frame in flight at a time:
 *
 *   [SOF 0xA5][TYPE][SEQ][LEN_HI][LEN_LO][PAYLOAD ...][CRC_HI][CRC_LO]
 *
 *   TYPE  0x01 = DATA, 0x02 = EOF, 0x03 = ABORT
 *   SEQ   frame number, starts at 0, wraps at 256
 *   LEN   payload length (0..1024), big-endian
 *   CRC   CRC-16/CCITT-FALSE over TYPE..PAYLOAD, big-endian
 *
 * Velox answers each frame with one byte: 0x06 = ACK, 0x15 = NAK (bad CRC
 * or oversize). The sender retransmits on NAK or timeout. A duplicate of
 * an already-accepted frame is re-ACKed without being stored, so a lost
 * ACK cannot corrupt the stream. On a valid EOF frame the buffer is
 * checked for a PE signature, then loaded and started.
 */
#include "xfer.h"
#include "uefi.h"
#include "serial.h"
#include "console.h"
#include "printf.h"
#include "time.h"

#define XFER_CAP         (2u * 1024u * 1024u)  /* received image cap: 2 MiB */
#define FRAME_MAX        1024                  /* max payload per frame      */
#define FRAME_TIMEOUT_S  10                    /* per-frame wait, seconds    */

#define SOF      0xA5
#define T_DATA   0x01
#define T_EOF    0x02
#define T_ABORT  0x03
#define ACK      0x06
#define NAK      0x15

/* ---- CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF, no reflect/xor) ---- */
static UINT16 crc_upd(UINT16 crc, UINT8 b)
{
    crc ^= (UINT16)b << 8;
    for (int i = 0; i < 8; i++)
        crc = (crc & 0x8000) ? (UINT16)((crc << 1) ^ 0x1021)
                             : (UINT16)(crc << 1);
    return crc;
}

static UINT16 crc_buf(UINT16 crc, const UINT8 *p, UINTN n)
{
    for (UINTN i = 0; i < n; i++)
        crc = crc_upd(crc, p[i]);
    return crc;
}

/* read one byte, or -1 once (start + limit) TSC ticks have elapsed */
static int getc_dl(UINT64 start, UINT64 limit)
{
    for (;;) {
        int c = serial_getc();
        if (c >= 0)
            return c;
        if ((UINT64)(velox_rdtsc() - start) >= limit)
            return -1;
    }
}

void xfer_flash(void)
{
    UINT8 *buf = NULL;
    UINTN  size = 0;
    UINT8  expect = 0;                 /* next sequence number we accept */
    int    done = 0;

    if (!serial_present()) {
        cprintf_attr(ATTR_ERR, "flash: no serial port - cannot receive\n");
        return;
    }
    if (gBS->AllocatePool(4 /* EfiBootServicesData */, XFER_CAP,
                          (void **)&buf) != EFI_SUCCESS || !buf) {
        cprintf_attr(ATTR_ERR, "flash: cannot allocate %u MiB buffer\n",
                     (UINT32)(XFER_CAP >> 20));
        return;
    }

    cprintf_attr(ATTR_SYS,
        "flash: listening on %s - start the sender now\n"
        "       (aborts after %u s of silence)\n",
        serial_port(), FRAME_TIMEOUT_S);
    serial_write("VELOX-READY\r\n");

    while (!done) {
        UINT64 t0    = velox_rdtsc();
        UINT64 limit = time_hz() * FRAME_TIMEOUT_S;
        UINT8  hdr[4];
        UINT8  pay[FRAME_MAX];
        UINT16 crc_r = 0, crc_c;
        UINTN  plen = 0;
        int    type, c;

        /* --- wait for SOF, resyncing over any garbage --- */
        for (;;) {
            c = getc_dl(t0, limit);
            if (c == SOF)
                break;
            if (c < 0) {
                cprintf_attr(ATTR_ERR, "flash: timeout waiting for start\n");
                goto out;
            }
        }
        /* --- header: TYPE SEQ LEN_HI LEN_LO --- */
        for (int i = 0; i < 4; i++) {
            c = getc_dl(t0, limit);
            if (c < 0) {
                cprintf_attr(ATTR_ERR, "flash: timeout reading header\n");
                goto out;
            }
            hdr[i] = (UINT8)c;
        }
        type = hdr[0];
        plen = ((UINTN)hdr[2] << 8) | hdr[3];
        if (plen > FRAME_MAX) {
            serial_putc((char)NAK);
            continue;                       /* oversize: ask for a resend */
        }
        /* --- payload --- */
        for (UINTN i = 0; i < plen; i++) {
            c = getc_dl(t0, limit);
            if (c < 0) {
                cprintf_attr(ATTR_ERR, "flash: timeout reading payload\n");
                goto out;
            }
            pay[i] = (UINT8)c;
        }
        /* --- CRC-16 over header + payload --- */
        for (int i = 0; i < 2; i++) {
            c = getc_dl(t0, limit);
            if (c < 0) {
                cprintf_attr(ATTR_ERR, "flash: timeout reading CRC\n");
                goto out;
            }
            crc_r = (UINT16)(crc_r << 8) | (UINT8)c;
        }
        crc_c = 0xFFFF;
        crc_c = crc_buf(crc_c, hdr, 4);
        crc_c = crc_buf(crc_c, pay, plen);
        if (crc_c != crc_r) {
            serial_putc((char)NAK);         /* corrupt: request a resend */
            continue;
        }

        /* --- valid frame: dispatch --- */
        if (type == T_DATA) {
            if (hdr[1] == expect) {         /* a new frame */
                if (size + plen > XFER_CAP) {
                    cprintf_attr(ATTR_ERR,
                        "flash: image exceeds the %u MiB cap\n",
                        (UINT32)(XFER_CAP >> 20));
                    goto out;
                }
                for (UINTN i = 0; i < plen; i++)
                    buf[size + i] = pay[i];
                size += plen;
                expect = (UINT8)(expect + 1);
            }
            /* a stale duplicate is re-ACKed so the sender can advance */
            serial_putc((char)ACK);
        } else if (type == T_EOF) {
            serial_putc((char)ACK);
            done = 1;
        } else if (type == T_ABORT) {
            serial_putc((char)ACK);
            cprintf_attr(ATTR_ERR, "flash: sender aborted\n");
            goto out;
        } else {
            serial_putc((char)NAK);         /* unknown frame type */
        }
    }

    if (size == 0) {
        cprintf_attr(ATTR_ERR, "flash: received no data\n");
        goto out;
    }

    /* --- verify a PE/COFF signature before handing anything to the
     *     firmware, so a truncated or corrupt image fails here instead
     *     of crashing inside LoadImage --- */
    {
        const UINT8 *p = buf;
        UINT32 off;

        if (!(p[0] == 'M' && p[1] == 'Z')) {
            cprintf_attr(ATTR_ERR, "flash: not a PE image (no MZ magic)\n");
            goto out;
        }
        off = *(const UINT32 *)(p + 0x3C);
        if (off + 4 > size || off + 4 > XFER_CAP ||
            *(const UINT32 *)(p + off) != 0x00004550) {   /* "PE\0\0" */
            cprintf_attr(ATTR_ERR, "flash: bad PE header offset\n");
            goto out;
        }
    }

    cprintf_attr(ATTR_SYS, "flash: got %u bytes - loading...\n",
                 (UINT32)size);

    /* --- hand off: load the image from the buffer, then start it --- */
    {
        EFI_HANDLE child = NULL;
        EFI_STATUS st = gBS->LoadImage(FALSE, gImageHandle, NULL, buf,
                                       size, &child);
        EFI_STATUS st2;

        if (st != EFI_SUCCESS || !child) {
            cprintf_attr(ATTR_ERR, "flash: LoadImage failed (%llx)\n",
                         (unsigned long long)st);
            goto out;
        }
        cprintf_attr(ATTR_SYS, "flash: starting the new image - bye\n");
        st2 = gBS->StartImage(child, NULL, NULL);
        /* Reaching here means StartImage RETURNED: the new image exited
         * or never really ran. In the working case control never comes
         * back. Report it so a silent hand-off is distinguishable from a
         * returned one, then park. */
        cprintf_attr(ATTR_ERR,
            "flash: StartImage returned (%llx) - new image did not take "
            "over; parking\n", (unsigned long long)st2);
        for (;;)
            __asm__ volatile ("hlt");
    }

out:
    if (buf)
        gBS->FreePool(buf);
}