#!/usr/bin/env python3
"""
Velox flashdisk sender - sendfile.py plus the 'y' confirmation.

Same stop-and-wait CRC transfer as sendfile.py, but triggers
`flashdisk` instead of `flash` and answers the guest's write
confirmation, so the received image is persisted to every ESP volume
that holds \\EFI\\BOOT\\BOOTX64.EFI and then run (see xfer_flashdisk()
in src/xfer.c). WARNING: this overwrites boot media.

Sequence (matches the guest side):
  1. send "flashdisk"  -> guest receives the image, prints VELOX-READY
  2. EOF               -> guest counts ESP volumes holding the boot file
                          and prints "... type y to proceed (20 s)"
  3. send "y"          -> guest writes + read-back-verifies each ESP,
                          prints "persisted to N volumes", then runs it

Usage:
  ./flashdisk-send.py /dev/ttyS4 velox.efi
  ./flashdisk-send.py --sock /path/ser.sock velox.efi
"""
import sys
import os
import time
import argparse

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sendfile as sf

READY_MARK = sf.READY_MARK
CONFIRM_MARK = b"type y to proceed"
BANNER_MARK = b"Velox OS"
# guest-side aborts after the confirm (src/xfer.c, xfer_flashdisk)
FAIL_MARKS = (b"NOT starting the new", b"not confirmed - aborted",
              b"no volume holds", b"no file-system volumes",
              b"volume list changed", b"cannot allocate",
              b"lacks LocateHandleBuffer", b"no serial port")


def drain(link, timeout, until=None):
    """Read for `timeout` s (or until a marker shows); echo to stdout."""
    buf = b""
    t0 = time.time()
    while time.time() - t0 < timeout:
        c = link.read(512, 0.3)
        if c:
            buf += c
            sys.stdout.write(c.decode("latin-1"))
            sys.stdout.flush()
            if until and until in buf:
                break
    return buf


def main():
    ap = argparse.ArgumentParser(
        description="send a file to Velox over serial via `flashdisk` "
                    "(OVERWRITES BOOT MEDIA)")
    ap.add_argument("device", nargs="?",
                    help="serial device, e.g. /dev/ttyS4 (omit with --sock)")
    ap.add_argument("file", help="file to send (a PE/COFF .efi image)")
    ap.add_argument("--sock", help="unix socket instead of a device (QEMU)")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--trigger-delay", type=float, default=0.0,
                    help="seconds between trigger characters - the real "
                         "machine's serial RX drops chars at speed "
                         "(try 0.04)")
    ap.add_argument("--ready-timeout", type=float, default=8.0)
    ap.add_argument("--confirm-timeout", type=float, default=15.0,
                    help="seconds to wait for the guest's y-prompt "
                         "(guest itself gives up after 20 s)")
    ap.add_argument("--run-timeout", type=float, default=90.0,
                    help="seconds to watch the write+verify+relaunch")
    ap.add_argument("--probe", action="store_true",
                    help="after the new banner, send 'about' to check "
                         "liveness")
    args = ap.parse_args()

    if not args.sock and not args.device:
        ap.error("provide a device or --sock")
    if not os.path.exists(args.file):
        ap.error(f"no such file: {args.file}")

    with open(args.file, "rb") as f:
        data = f.read()
    total = len(data)
    print(f"[fdisk] {args.file}: {total} bytes")
    if total == 0:
        print("[fdisk] empty file - aborting")
        return 1
    if total > 2 * 1024 * 1024:
        print("[fdisk] file exceeds Velox's 2 MiB cap - aborting")
        return 1

    if args.sock:
        link = sf.UnixSock(args.sock)
    else:
        link = sf.SerialDev(args.device, args.baud)

    try:
        # --- trigger + wait for the READY marker ----------------------
        if args.trigger_delay > 0:
            for ch in b"flashdisk\r\n":
                link.write(bytes([ch])); time.sleep(args.trigger_delay)
        else:
            link.write(b"flashdisk\r\n")
        buf = b""
        t0 = time.time()
        while time.time() - t0 < args.ready_timeout:
            c = link.read(512, 0.3)
            if c:
                buf += c
                if READY_MARK in buf:
                    break
        if READY_MARK in buf:
            print("[fdisk] Velox is ready")
        else:
            print("[fdisk] (no READY seen - aborting; is Velox at a shell?)")
            return 1

        # --- data frames, stop-and-wait (same as sendfile.py) ---------
        seq = 0
        off = 0
        last_pct = -1
        while off < total:
            chunk = data[off:off + sf.FRAME]
            off += len(chunk)
            frame = sf.make_frame(sf.T_DATA, seq, chunk)
            ok = False
            for _attempt in range(6):
                link.write(frame)
                if sf.wait_ack(link, timeout=2.0) == sf.ACK:
                    ok = True
                    break
            if not ok:
                print(f"\n[fdisk] FAILED: no ACK for data seq {seq} "
                      f"(offset {off})")
                return 1
            seq = (seq + 1) & 0xFF
            pct = off * 100 // total
            if pct != last_pct:
                last_pct = pct
                print(f"\r[fdisk] {off}/{total} bytes ({pct}%)", end="",
                      flush=True)
        print()

        # --- EOF frame -------------------------------------------------
        frame = sf.make_frame(sf.T_EOF, seq, b"")
        ok = False
        for _attempt in range(6):
            link.write(frame)
            if sf.wait_ack(link, timeout=2.0) == sf.ACK:
                ok = True
                break
        if not ok:
            print("[fdisk] FAILED: EOF not ACKed")
            return 1
        print("[fdisk] transfer complete - waiting for the y-prompt")

        # --- wait for the guest's overwrite confirmation ----------------
        buf = drain(link, args.confirm_timeout, until=CONFIRM_MARK)
        if CONFIRM_MARK not in buf:
            for m in FAIL_MARKS:
                if m in buf:
                    print(f"[fdisk] guest aborted before confirm: {m!r}")
                    return 1
            print("[fdisk] FAILED: no y-prompt within "
                  f"{args.confirm_timeout} s - nothing was written")
            return 1

        # --- answer y, watch write + verify + relaunch ------------------
        print("[fdisk] confirming with 'y'")
        link.write(b"y\r\n")
        buf = drain(link, args.run_timeout, until=BANNER_MARK)
        for m in FAIL_MARKS:
            if m in buf:
                print(f"\n[fdisk] FAILED after confirm: {m!r}")
                return 1
        if BANNER_MARK not in buf:
            print(f"\n[fdisk] INDETERMINATE: no new banner within "
                  f"{args.run_timeout} s - check the machine")
            return 1
        print("\n[fdisk] new image is running")

        # --- optional liveness probe ------------------------------------
        if args.probe:
            print("[fdisk] probing with 'about' ...")
            link.write(b"about\r\n")
            buf = drain(link, 5.0)
            if b"Velox OS" in buf or b"firmware" in buf or b"mm " in buf:
                print("[fdisk] PROBE: new image is ALIVE and answering")
            else:
                print("[fdisk] PROBE: NO response - new image is not at "
                      "a shell")
                return 1
        return 0
    finally:
        link.close()


if __name__ == "__main__":
    sys.exit(main())