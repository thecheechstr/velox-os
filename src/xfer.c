/*
 * Velox OS - serial file transfer + hot-load / persist (debug aid).
 *
 * Two shell commands share the receive path below:
 *
 *   flash      receive a PE/COFF image over the serial tap and hand it
 *              to the firmware with LoadImage + StartImage, so the new
 *              image runs immediately. RAM-only: a reboot boots the old
 *              media image again.
 *
 *   flashdisk  same receive, but the image is first written back to the
 *              ESP (\EFI\BOOT\BOOTX64.EFI on every volume that holds
 *              one) so the new image survives a reboot, and only then
 *              started from the RAM buffer. Destructive: confirms on
 *              the serial tap before touching any media.
 *
 * Why the hot-load works without ExitBootServices: Boot Services are
 * still live, so the firmware's PE/COFF loader (LoadImage) can map a
 * new image from a source buffer and StartImage can transfer control to
 * it. The new image re-runs the whole bring-up; mm_init() reads CR3,
 * copies the current tables and picks the next free higher-half window,
 * so a chained image maps itself alongside (not over) the running one.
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
 * checked for a PE signature before anything is done with it.
 */
#include "xfer.h"
#include "uefi.h"
#include "serial.h"
#include "console.h"
#include "printf.h"
#include "string.h"
#include "time.h"

#define XFER_CAP         (2u * 1024u * 1024u)  /* received image cap: 2 MiB */
#define FRAME_MAX        1024                  /* max payload per frame      */
#define FRAME_TIMEOUT_S  10                    /* per-frame wait, seconds    */
#define CONFIRM_TIMEOUT_S 20                   /* write confirmation wait    */
#define IO_CHUNK         0x10000               /* file Write chunk: 64 KiB   */
#define VERIFY_CHUNK     0x4000                /* read-back chunk: 16 KiB    */

#define SOF      0xA5
#define T_DATA   0x01
#define T_EOF    0x02
#define T_ABORT  0x03
#define ACK      0x06
#define NAK      0x15

#define STR2(x) #x
#define STR(x)  STR2(x)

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

/* ------------------------------------------------------------------ */
/* receive: one image from the wire protocol into buf[0..cap)          */
/* ------------------------------------------------------------------ */
/* check_pe: verify an MZ/PE signature before reporting success. The
 * flash/flashdisk path hands the buffer to the firmware's PE loader,
 * so the check belongs there; the v1.0 kernel path delivers a flat
 * binary (no signature to verify) and passes 0. On success *out_size
 * holds the image length; on failure a diagnostic is printed and the
 * buffer is undefined - the caller must not use it. */
static EFI_STATUS xfer_recv2(const char *tag, UINT8 *buf, UINTN cap,
                             UINTN *out_size, int check_pe)
{
    UINTN  size = 0;
    UINT8  expect = 0;                 /* next sequence number we accept */
    int    done = 0;

    cprintf_attr(ATTR_SYS,
        "%s: listening on %s - start the sender now\n"
        "       (aborts after %u s of silence)\n",
        tag, serial_port(), FRAME_TIMEOUT_S);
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
                cprintf_attr(ATTR_ERR, "%s: timeout waiting for start\n", tag);
                return EFI_DEVICE_ERROR;
            }
        }
        /* --- header: TYPE SEQ LEN_HI LEN_LO --- */
        for (int i = 0; i < 4; i++) {
            c = getc_dl(t0, limit);
            if (c < 0) {
                cprintf_attr(ATTR_ERR, "%s: timeout reading header\n", tag);
                return EFI_DEVICE_ERROR;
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
                cprintf_attr(ATTR_ERR, "%s: timeout reading payload\n", tag);
                return EFI_DEVICE_ERROR;
            }
            pay[i] = (UINT8)c;
        }
        /* --- CRC-16 over header + payload --- */
        for (int i = 0; i < 2; i++) {
            c = getc_dl(t0, limit);
            if (c < 0) {
                cprintf_attr(ATTR_ERR, "%s: timeout reading CRC\n", tag);
                return EFI_DEVICE_ERROR;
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
                if (size + plen > cap) {
                    cprintf_attr(ATTR_ERR,
                        "%s: image exceeds the %u MiB cap\n", tag,
                        (UINT32)(cap >> 20));
                    return EFI_DEVICE_ERROR;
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
            cprintf_attr(ATTR_ERR, "%s: sender aborted\n", tag);
            return EFI_DEVICE_ERROR;
        } else {
            serial_putc((char)NAK);         /* unknown frame type */
        }
    }

    if (size == 0) {
        cprintf_attr(ATTR_ERR, "%s: received no data\n", tag);
        return EFI_DEVICE_ERROR;
    }

    /* --- verify a PE/COFF signature before handing anything to the
     *     firmware or the disk, so a truncated or corrupt image fails
     *     here instead of crashing inside LoadImage (or, worse, being
     *     written to the boot media). The flat-binary kernel path
     *     (check_pe == 0) has no signature to check. --- */
    if (check_pe) {
        const UINT8 *p = buf;
        UINT32 off;

        if (!(p[0] == 'M' && p[1] == 'Z')) {
            cprintf_attr(ATTR_ERR, "%s: not a PE image (no MZ magic)\n", tag);
            return EFI_DEVICE_ERROR;
        }
        off = *(const UINT32 *)(p + 0x3C);
        if (off + 4 > size || *(const UINT32 *)(p + off) != 0x00004550) {
            cprintf_attr(ATTR_ERR, "%s: bad PE header offset\n", tag);
            return EFI_DEVICE_ERROR;
        }
    }

    *out_size = size;
    return EFI_SUCCESS;
}

static EFI_STATUS xfer_recv(const char *tag, UINT8 *buf, UINTN cap,
                            UINTN *out_size)
{
    return xfer_recv2(tag, buf, cap, out_size, 1);
}

EFI_STATUS xfer_recv_flat(const char *tag, UINT8 *buf, UINTN cap,
                          UINTN *out_size)
{
    return xfer_recv2(tag, buf, cap, out_size, 0);
}

/* ------------------------------------------------------------------ */
/* run: hand a received image to the firmware and transfer control     */
/* ------------------------------------------------------------------ */
static void xfer_run(UINT8 *buf, UINTN size)
{
    EFI_HANDLE child = NULL;
    EFI_STATUS st = gBS->LoadImage(FALSE, gImageHandle, NULL, buf,
                                   size, &child);
    EFI_STATUS st2;

    if (st != EFI_SUCCESS || !child) {
        cprintf_attr(ATTR_ERR, "flash: LoadImage failed (%llx)\n",
                     (unsigned long long)st);
        return;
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

/* ------------------------------------------------------------------ */
/* flash: receive an image and run it (RAM-only, gone at next reboot)  */
/* ------------------------------------------------------------------ */
void xfer_flash(void)
{
    UINT8 *buf = NULL;
    UINTN  size = 0;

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
    if (xfer_recv("flash", buf, XFER_CAP, &size) == EFI_SUCCESS)
        xfer_run(buf, size);
    gBS->FreePool(buf);
}

/* ------------------------------------------------------------------ */
/* flashdisk: persist a received image to the ESP, then run it         */
/* ------------------------------------------------------------------ */
/* The boot file on every SimpleFileSystem volume that already holds
 * \EFI\BOOT\BOOTX64.EFI is replaced (delete + recreate + write + verify
 * read-back). The firmware closes its handle to the image file once
 * LoadImage has returned, so the delete normally succeeds; if some
 * other agent holds it open, that volume is skipped with an error. */
static const EFI_GUID k_sfs_guid = EFI_SIMPLE_FILE_SYSTEM_PROTOCOL_GUID;

static const CHAR16 k_esp_path[] = {
    '\\', 'E', 'F', 'I', '\\', 'B', 'O', 'O', 'T', '\\',
    'B', 'O', 'O', 'T', 'X', '6', '4', '.', 'E', 'F', 'I', 0
};

/* v1.0: where putk stores the kernel image (FAT root, 8.3 name) */
static const CHAR16 k_kernel_path[] = {
    '\\', 'K', 'E', 'R', 'N', 'E', 'L', '.', 'B', 'I', 'N', 0
};

/* root file handle of a volume, or NULL */
static EFI_FILE_PROTOCOL *vol_root(EFI_HANDLE hnd)
{
    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *sfs = NULL;
    EFI_FILE_PROTOCOL *root = NULL;
    EFI_STATUS st;

    st = gBS->HandleProtocol(hnd, (EFI_GUID *)&k_sfs_guid, (void **)&sfs);
    if (st != EFI_SUCCESS || !sfs)
        return NULL;
    st = sfs->OpenVolume(sfs, &root);
    if (st != EFI_SUCCESS || !root)
        return NULL;
    return root;
}

/* pass 1: does this volume hold the boot file? */
static int esp_has_bootfile(EFI_HANDLE hnd)
{
    EFI_FILE_PROTOCOL *root = vol_root(hnd);
    EFI_FILE_PROTOCOL *f = NULL;
    int has = 0;

    if (!root)
        return 0;
    if (root->Open(root, &f, (CHAR16 *)k_esp_path,
                   EFI_FILE_MODE_READ, 0) == EFI_SUCCESS && f) {
        has = 1;
        f->Close(f);
    }
    root->Close(root);
    return has;
}

/* pass 2: replace `path` with img[0..size), then read it back and
 * compare. EFI_SUCCESS only when the bytes on media match. `tag`
 * names the caller in the diagnostics (flashdisk / putk). */
static EFI_STATUS esp_write_file(EFI_HANDLE hnd, const char *tag,
                                 const CHAR16 *path, const UINT8 *img,
                                 UINTN size)
{
    EFI_FILE_PROTOCOL *root = vol_root(hnd);
    EFI_FILE_PROTOCOL *f = NULL;
    UINT8 *vb = NULL;                    /* read-back scratch (pooled:
                                          * a >1-page stack frame would
                                          * make clang emit __chkstk) */
    EFI_STATUS st;
    UINTN off;

    if (!root)
        return EFI_DEVICE_ERROR;
    if (gBS->AllocatePool(4 /* EfiBootServicesData */, VERIFY_CHUNK,
                          (void **)&vb) != EFI_SUCCESS || !vb) {
        root->Close(root);
        return EFI_OUT_OF_RESOURCES;
    }

    /* If the target already exists, delete it first: the file protocol
     * has no truncate, and overwriting in place would leave a stale
     * tail when the new image is smaller. A first-time putk has nothing
     * to delete - EFI_NOT_FOUND there is normal, so fall through and
     * let the create below make the file. */
    st = root->Open(root, &f, (CHAR16 *)path,
                    EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE, 0);
    if (st == EFI_SUCCESS && f) {
        st = f->Delete(f);
        f = NULL;                       /* Delete closes the handle per
                                         * spec ("Close and delete the
                                         * file handle"); FatPkg does the
                                         * same - closing again would be
                                         * a use-after-free */
        if (st != EFI_SUCCESS) {
            cprintf_attr(ATTR_ERR,
                "%s: delete failed (%llx) - read-only or in use?\n", tag,
                (unsigned long long)st);
            goto out;
        }
    } else {
        f = NULL;                       /* Open failed: handle undefined */
        if (st != EFI_NOT_FOUND) {
            cprintf_attr(ATTR_ERR, "%s: open-for-delete failed (%llx)\n",
                         tag, (unsigned long long)st);
            if (st == EFI_SUCCESS)
                st = EFI_DEVICE_ERROR;
            goto out;
        }
        /* EFI_NOT_FOUND: nothing to delete; create below will make it */
    }

    /* create a fresh file of exactly this size. FatPkg accepts only the
     * exact mode combos READ / READ|WRITE / READ|WRITE|CREATE (its
     * FatOpenEx switches on the whole value), so creation must carry
     * READ too even though we only write. */
    st = root->Open(root, &f, (CHAR16 *)path,
                    EFI_FILE_MODE_READ | EFI_FILE_MODE_WRITE |
                    EFI_FILE_MODE_CREATE, 0);
    if (st != EFI_SUCCESS || !f) {
        cprintf_attr(ATTR_ERR, "%s: create failed (%llx)\n", tag,
                     (unsigned long long)st);
        if (st == EFI_SUCCESS)
            st = EFI_DEVICE_ERROR;
        goto out;
    }
    for (off = 0; off < size; ) {
        UINTN n = size - off;

        if (n > IO_CHUNK)
            n = IO_CHUNK;
        st = f->Write(f, &n, (void *)(img + off));
        if (st != EFI_SUCCESS || n == 0) {
            if (st == EFI_SUCCESS)
                st = EFI_DEVICE_ERROR;
            cprintf_attr(ATTR_ERR, "%s: write failed (%llx) at %u\n", tag,
                         (unsigned long long)st, (UINT32)off);
            f->Close(f);
            f = NULL;
            goto out;
        }
        off += n;
    }
    f->Flush(f);
    st = f->Close(f);
    f = NULL;
    if (st != EFI_SUCCESS) {
        cprintf_attr(ATTR_ERR, "%s: close failed (%llx)\n", tag,
                     (unsigned long long)st);
        goto out;
    }

    /* verify: read the file back and compare byte for byte */
    st = root->Open(root, &f, (CHAR16 *)path, EFI_FILE_MODE_READ, 0);
    if (st != EFI_SUCCESS || !f) {
        cprintf_attr(ATTR_ERR, "%s: verify open failed (%llx)\n", tag,
                     (unsigned long long)st);
        if (st == EFI_SUCCESS)
            st = EFI_DEVICE_ERROR;
        goto out;
    }
    for (off = 0; off < size; ) {
        UINTN n = size - off;

        if (n > VERIFY_CHUNK)
            n = VERIFY_CHUNK;
        st = f->Read(f, &n, vb);
        if (st != EFI_SUCCESS || n == 0) {
            cprintf_attr(ATTR_ERR, "%s: verify read failed (%llx)"
                          " at %u\n", tag, (unsigned long long)st,
                          (UINT32)off);
            if (st == EFI_SUCCESS)
                st = EFI_DEVICE_ERROR;
            goto out;
        }
        if (velox_memcmp(vb, img + off, n) != 0) {
            cprintf_attr(ATTR_ERR, "%s: verify MISMATCH at %u\n", tag,
                         (UINT32)off);
            st = EFI_DEVICE_ERROR;
            goto out;
        }
        off += n;
    }
out:
    if (f)
        f->Close(f);
    if (root)
        root->Close(root);
    if (vb)
        gBS->FreePool(vb);
    return st;
}

void xfer_flashdisk(void)
{
    UINT8 *buf = NULL;
    UINTN  size = 0;
    EFI_HANDLE *handles = NULL;
    UINTN  nhandles = 0, n_esp = 0, n_ok = 0;
    EFI_STATUS st;

    if (!serial_present()) {
        cprintf_attr(ATTR_ERR,
            "flashdisk: no serial port - cannot receive\n");
        return;
    }
    if (!gBS->LocateHandleBuffer) {
        cprintf_attr(ATTR_ERR,
            "flashdisk: firmware lacks LocateHandleBuffer\n");
        return;
    }
    if (gBS->AllocatePool(4 /* EfiBootServicesData */, XFER_CAP,
                          (void **)&buf) != EFI_SUCCESS || !buf) {
        cprintf_attr(ATTR_ERR, "flashdisk: cannot allocate %u MiB buffer\n",
                     (UINT32)(XFER_CAP >> 20));
        return;
    }

    st = xfer_recv("flashdisk", buf, XFER_CAP, &size);
    if (st != EFI_SUCCESS)
        goto out;

    /* --- pass 1: count the volumes that hold the boot file --- */
    st = gBS->LocateHandleBuffer(2 /* ByProtocol */, (EFI_GUID *)&k_sfs_guid,
                                 NULL, &nhandles, &handles);
    if (st != EFI_SUCCESS || nhandles == 0) {
        cprintf_attr(ATTR_ERR, "flashdisk: no file-system volumes "
                     "visible (%llx)\n", (unsigned long long)st);
        goto out;
    }
    for (UINTN i = 0; i < nhandles; i++)
        if (esp_has_bootfile(handles[i]))
            n_esp++;
    gBS->FreePool(handles);
    handles = NULL;

    if (n_esp == 0) {
        cprintf_attr(ATTR_ERR,
            "flashdisk: no volume holds \\EFI\\BOOT\\BOOTX64.EFI - "
            "not booted from an ESP?\n");
        goto out;
    }
    cprintf_attr(ATTR_SYS,
        "flashdisk: got %u bytes; %u ESP volume%s hold the boot file\n",
        (UINT32)size, (UINT32)n_esp, n_esp == 1 ? "" : "s");

    /* --- confirm on the serial tap: this overwrites boot media --- */
    {
        UINT64 t0 = velox_rdtsc();
        UINT64 limit = time_hz() * CONFIRM_TIMEOUT_S;
        int c, ok = 0;

        serial_write("flashdisk: OVERWRITES BOOT MEDIA - type y to "
                     "proceed (" STR(CONFIRM_TIMEOUT_S) " s)\r\n");
        for (;;) {
            c = getc_dl(t0, limit);
            if (c == 'y' || c == 'Y') {
                serial_write("y\r\n");
                ok = 1;
                break;
            }
            if (c < 0 || c == '\r' || c == '\n') {
                serial_write("\r\n");
                break;
            }
            /* swallow any other keystrokes up to the line end */
        }
        if (!ok) {
            cprintf_attr(ATTR_ERR, "flashdisk: not confirmed - aborted\n");
            goto out;
        }
    }

    /* --- pass 2: write + verify each ESP volume --- */
    st = gBS->LocateHandleBuffer(2 /* ByProtocol */, (EFI_GUID *)&k_sfs_guid,
                                 NULL, &nhandles, &handles);
    if (st != EFI_SUCCESS) {
        cprintf_attr(ATTR_ERR, "flashdisk: volume list changed (%llx)\n",
                     (unsigned long long)st);
        goto out;
    }
    for (UINTN i = 0; i < nhandles; i++) {
        if (!esp_has_bootfile(handles[i]))
            continue;                   /* not an ESP for us */
        if (esp_write_file(handles[i], "flashdisk", k_esp_path, buf, size)
                == EFI_SUCCESS)
            n_ok++;
    }
    gBS->FreePool(handles);

    if (n_ok != n_esp) {
        cprintf_attr(ATTR_ERR,
            "flashdisk: wrote %u of %u volumes - NOT starting the new "
            "image; retry after fixing the failures\n",
            (UINT32)n_ok, (UINT32)n_esp);
        goto out;
    }
    cprintf_attr(ATTR_SYS,
        "flashdisk: persisted to %u volume%s - now running the new "
        "image\n", (UINT32)n_ok, n_ok == 1 ? "" : "s");

    xfer_run(buf, size);

out:
    if (buf)
        gBS->FreePool(buf);
}
/* ------------------------------------------------------------------ */
/* putk: persist a kernel image to the ESPs (v1.0)                     */
/* ------------------------------------------------------------------ */
/* Receives a flat-binary kernel (no PE check - the kernel is not a PE
 * image) and writes it to \KERNEL.BIN on every ESP volume that holds
 * the boot file: the same volume set flashdisk uses. Nothing is
 * started; the image waits on media until `bootk` hands off to it. */
void xfer_putk(void)
{
    UINT8 *buf = NULL;
    UINTN  size = 0;
    EFI_HANDLE *handles = NULL;
    UINTN  nhandles = 0, n_esp = 0, n_ok = 0;
    EFI_STATUS st;

    if (!serial_present()) {
        cprintf_attr(ATTR_ERR, "putk: no serial port - cannot receive\n");
        return;
    }
    if (!gBS->LocateHandleBuffer) {
        cprintf_attr(ATTR_ERR,
            "putk: firmware lacks LocateHandleBuffer\n");
        return;
    }
    if (gBS->AllocatePool(4 /* EfiBootServicesData */, XFER_CAP,
                          (void **)&buf) != EFI_SUCCESS || !buf) {
        cprintf_attr(ATTR_ERR, "putk: cannot allocate %u MiB buffer\n",
                      (UINT32)(XFER_CAP >> 20));
        return;
    }

    st = xfer_recv_flat("putk", buf, XFER_CAP, &size);
    if (st != EFI_SUCCESS)
        goto out;

    /* --- pass 1: count the ESP volumes (flashdisk's scan) --- */
    st = gBS->LocateHandleBuffer(2 /* ByProtocol */, (EFI_GUID *)&k_sfs_guid,
                                 NULL, &nhandles, &handles);
    if (st != EFI_SUCCESS || nhandles == 0) {
        cprintf_attr(ATTR_ERR, "putk: no file-system volumes "
                     "visible (%llx)\n", (unsigned long long)st);
        goto out;
    }
    for (UINTN i = 0; i < nhandles; i++)
        if (esp_has_bootfile(handles[i]))
            n_esp++;
    gBS->FreePool(handles);
    handles = NULL;

    if (n_esp == 0) {
        cprintf_attr(ATTR_ERR,
            "putk: no volume holds \\EFI\\BOOT\\BOOTX64.EFI - "
            "not booted from an ESP?\n");
        goto out;
    }
    cprintf_attr(ATTR_SYS,
        "putk: got %u bytes; %u ESP volume%s hold the boot file\n",
        (UINT32)size, (UINT32)n_esp, n_esp == 1 ? "" : "s");

    /* --- confirm on the serial tap: this writes boot media --- */
    {
        UINT64 t0 = velox_rdtsc();
        UINT64 limit = time_hz() * CONFIRM_TIMEOUT_S;
        int c, ok = 0;

        serial_write("putk: writes \\KERNEL.BIN to boot media - "
                     "type y to proceed (" STR(CONFIRM_TIMEOUT_S) " s)\r\n");
        for (;;) {
            c = getc_dl(t0, limit);
            if (c == 'y' || c == 'Y') {
                serial_write("y\r\n");
                ok = 1;
                break;
            }
            if (c < 0 || c == '\r' || c == '\n') {
                serial_write("\r\n");
                break;
            }
            /* swallow any other keystrokes up to the line end */
        }
        if (!ok) {
            cprintf_attr(ATTR_ERR, "putk: not confirmed - aborted\n");
            goto out;
        }
    }

    /* --- pass 2: write + verify each ESP volume --- */
    st = gBS->LocateHandleBuffer(2 /* ByProtocol */, (EFI_GUID *)&k_sfs_guid,
                                 NULL, &nhandles, &handles);
    if (st != EFI_SUCCESS) {
        cprintf_attr(ATTR_ERR, "putk: volume list changed (%llx)\n",
                      (unsigned long long)st);
        goto out;
    }
    for (UINTN i = 0; i < nhandles; i++) {
        if (!esp_has_bootfile(handles[i]))
            continue;                   /* not an ESP for us */
        if (esp_write_file(handles[i], "putk", k_kernel_path, buf, size)
                == EFI_SUCCESS)
            n_ok++;
    }
    gBS->FreePool(handles);

    if (n_ok != n_esp) {
        cprintf_attr(ATTR_ERR,
            "putk: wrote %u of %u volumes - check the failures above\n",
            (UINT32)n_ok, (UINT32)n_esp);
        goto out;
    }
    cprintf_attr(ATTR_SYS,
        "putk: wrote \\KERNEL.BIN to %u volume%s - boot it with "
        "`bootk`\n", (UINT32)n_ok, n_ok == 1 ? "" : "s");

out:
    if (buf)
        gBS->FreePool(buf);
}
