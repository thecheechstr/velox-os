#!/usr/bin/env python3
"""
Velox putk sender - sendfile.py's transfer + the 'y' confirmation, for
the v1.0 kernel image.

Triggers `putk` instead of `flash`: the guest receives a flat-binary
kernel (no PE check) and writes it to \\KERNEL.BIN on every ESP volume
that holds the boot file (the same volume set flashdisk uses), then
returns to the shell - nothing is started. `bootk` on the guest boots
it. WARNING: this writes boot media (a new file; BOOTX64.EFI is never
touched).

Sequence (matches the guest side, xfer_putk in src/xfer.c):
  1. send "putk"  -> guest receives, prints VELOX-READY
  2. EOF          -> guest counts ESP volumes, prints
                     "putk: writes \\KERNEL.BIN ... type y to proceed"
  3. send "y"     -> guest writes + read-back-verifies each ESP and
                     prints "putk: wrote \\KERNEL.BIN to N volumes"

Usage:
  ./putk-send.py /dev/ttyS4 kernel.bin
  ./putk-send.py --sock /path/ser.sock kernel.bin
"""
import sys
import os
import time
import argparse

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sendfile as sf

READY_MARK = sf.READY_MARK
CONFIRM_MARK = b"type y to proceed"
DONE_MARK = b"putk: wrote"
# guest-side aborts before/after the confirm (src/xfer.c, xfer_putk)
FAIL_MARKS = (b"not confirmed - aborted", b"no volume holds",
              b"no file-system volumes", b"volume list changed",
              b"cannot allocate", b"no serial port", b"received no data",
              b"exceeds the", b"open-for-delete failed", b"delete failed",
              b"create failed", b"write failed", b"close failed",
              b"verify open failed", b"verify read failed",
              b"verify MISMATCH", b"wrote 0 of")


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
        description="send a kernel image to Velox over serial via `putk` "
                    "(writes \\KERNEL.BIN to the ESPs)")
    ap.add_argument("device", nargs="?",
                    help="serial device, e.g. /dev/ttyS4 (omit with --sock)")
    ap.add_argument("file", help="file to send (the flat-binary kernel)")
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
    ap.add_argument("--write-timeout", type=float, default=90.0,
                    help="seconds to watch the write+verify")
    args = ap.parse_args()

    if not args.sock and not args.device:
        ap.error("provide a device or --sock")
    if not os.path.exists(args.file):
        ap.error(f"no such file: {args.file}")

    with open(args.file, "rb") as f:
        data = f.read()
    total = len(data)
    print(f"[putk] {args.file}: {total} bytes")
    if total == 0:
        print("[putk] empty file - aborting")
        return 1
    if total > 2 * 1024 * 1024:
        print("[putk] file exceeds Velox's 2 MiB cap - aborting")
        return 1

    if args.sock:
        link = sf.UnixSock(args.sock)
    else:
        link = sf.SerialDev(args.device, args.baud)

    try:
        # --- trigger + wait for the READY marker ----------------------
        if args.trigger_delay > 0:
            for ch in b"putk\r\n":
                link.write(bytes([ch])); time.sleep(args.trigger_delay)
        else:
            link.write(b"putk\r\n")
        buf = b""
        t0 = time.time()
        while time.time() - t0 < args.ready_timeout:
            c = link.read(512, 0.3)
            if c:
                buf += c
                if READY_MARK in buf:
                    break
        if READY_MARK in buf:
            print("[putk] Velox is ready")
        else:
            print("[putk] (no READY seen - aborting; is Velox at a shell?)")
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
                print(f"\n[putk] FAILED: no ACK for data seq {seq} "
                      f"(offset {off})")
                return 1
            seq = (seq + 1) & 0xFF
            pct = off * 100 // total
            if pct != last_pct:
                print(f"\r[putk] {off}/{total} bytes ({pct}%)", end="",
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
            print("[putk] FAILED: EOF not ACKed")
            return 1
        print("[putk] transfer complete - waiting for the y-prompt")

        # --- wait for the guest's write confirmation -------------------
        buf = drain(link, args.confirm_timeout, until=CONFIRM_MARK)
        if CONFIRM_MARK not in buf:
            for m in FAIL_MARKS:
                if m in buf:
                    print(f"[putk] guest aborted before confirm: {m!r}")
                    return 1
            print("[putk] FAILED: no y-prompt within "
                  f"{args.confirm_timeout} s - nothing was written")
            return 1

        # --- answer y, watch write + verify ----------------------------
        print("[putk] confirming with 'y'")
        link.write(b"y\r\n")
        buf = drain(link, args.write_timeout, until=DONE_MARK)
        for m in FAIL_MARKS:
            if m in buf:
                print(f"\n[putk] FAILED after confirm: {m!r}")
                return 1
        if DONE_MARK not in buf:
            print(f"\n[putk] INDETERMINATE: no 'putk: wrote' within "
                  f"{args.write_timeout} s - check the machine")
            return 1
        print("\n[putk] kernel image is on the ESP(s) - boot it with `bootk`")
        return 0
    finally:
        link.close()


if __name__ == "__main__":
    sys.exit(main())