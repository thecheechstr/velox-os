#!/usr/bin/env python3
"""
Velox bootk watcher - run `bootk` on the guest and capture the outcome.

Sends the command (char-at-a-time with --trigger-delay: the real
machine's serial RX drops chars at speed) and captures serial output
until the outcome is unambiguous:

  kernel banner ("VELOX KERNEL 1.0-M1")  -> handoff succeeded
  a bootk abort message                  -> back at the Velox shell
  "jumping to the kernel" then silence   -> kernel ran but said nothing

Deliberately does NOT use "power-cycle to return" as a marker: it is
in both the preloader's watchdog message and the kernel's halt line.

Usage:
  ./bootk-watch.py /dev/ttyS4                     # disk path (default)
  ./bootk-watch.py --cmd "bootk serial" /dev/ttyS4
  ./bootk-watch.py --sock /path/ser.sock
"""
import sys
import os
import time
import argparse

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sendfile as sf

BANNER_MARK = b"VELOX KERNEL 1.0-M1"      # kernel is alive and printing
POST_JUMP   = b"ExitBootServices OK - jumping to the kernel"
# bootk aborts back to the shell (src/bootk.c); any of these = no handoff
ABORT_MARKS = (
    b"- aborting",
    b"staying in Velox",
    b"read error",
    b"short read",
    b"no FAT volume",
    b"cannot mount",
    b"no kernel file",
    b"outside the 1..",
    b"GetMemoryMap failed",
    b"GetMemoryMap never",
    b"cannot allocate map buffer",
    b"no serial port",
)


def main():
    ap = argparse.ArgumentParser(
        description="run a guest command (default: bootk) and capture the "
                    "handoff outcome")
    ap.add_argument("device", nargs="?",
                    help="serial device, e.g. /dev/ttyS4 (omit with --sock)")
    ap.add_argument("--sock", help="unix socket instead of a device (QEMU)")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--cmd", default="bootk",
                    help="guest command to send (default: bootk)")
    ap.add_argument("--trigger-delay", type=float, default=0.04,
                    help="seconds between command characters (default 0.04; "
                         "the real machine's RX drops chars at speed)")
    ap.add_argument("--timeout", type=float, default=120.0,
                    help="overall capture window (default 120 s; the first "
                         "disk command can stall ~30 s on IDENTIFY)")
    ap.add_argument("--post-jump-quiet", type=float, default=6.0,
                    help="seconds of silence after the jump before "
                         "declaring the kernel silent (default 6)")
    args = ap.parse_args()

    if not args.sock and not args.device:
        ap.error("provide a device or --sock")

    link = sf.UnixSock(args.sock) if args.sock \
        else sf.SerialDev(args.device, args.baud)

    cmd = args.cmd.encode() + b"\r\n"
    if args.trigger_delay > 0:
        for ch in cmd:
            link.write(bytes([ch]))
            time.sleep(args.trigger_delay)
    else:
        link.write(cmd)

    buf = b""
    t0 = time.time()
    jumped_at = None
    outcome = f"no outcome within {args.timeout:.0f} s (machine state?)"
    while time.time() - t0 < args.timeout:
        c = link.read(4096, 0.5)
        if c:
            buf += c
            sys.stdout.write(f"[+{time.time() - t0:6.1f}s] ")
            sys.stdout.write(c.decode("latin-1", "replace"))
            sys.stdout.flush()
            if BANNER_MARK in buf:
                # let the halt line ("power-cycle to return to Velox.")
                # trail in, then stop
                t_end = time.time() + 2.0
                while time.time() < t_end:
                    c = link.read(4096, 0.3)
                    if c:
                        sys.stdout.write(c.decode("latin-1", "replace"))
                        sys.stdout.flush()
                outcome = "KERNEL RAN - banner captured"
                break
            if any(m in buf for m in ABORT_MARKS):
                outcome = "bootk aborted - back at the shell"
                break
            if POST_JUMP in buf and jumped_at is None:
                jumped_at = time.time()
        elif jumped_at is not None \
                and time.time() - jumped_at > args.post_jump_quiet:
            outcome = "SILENT - the jump happened but the kernel " \
                      "printed nothing"
            break

    print(f"\n[watch] {outcome} ({time.time() - t0:.1f}s)")
    return 0 if outcome.startswith("KERNEL RAN") else 1


if __name__ == "__main__":
    sys.exit(main())