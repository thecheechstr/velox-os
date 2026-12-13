#!/usr/bin/env python3
"""
Velox serial file-transfer sender.

Pushes a file to a running Velox over its serial console using the
stop-and-wait framed protocol implemented in src/xfer.c, then triggers the
`flash` command so Velox receives the image and hot-loads it with
LoadImage + StartImage (no boot media, no reboot of the sender side).

Usage:
  ./sendfile.py /dev/ttyS4 velox.efi              # real PC (serial device)
  ./sendfile.py --sock /path/ser.sock velox.efi   # QEMU (unix socket)
  ./sendfile.py --no-trigger /dev/ttyS4 velox.efi # you typed `flash` already

The transfer is reliable: every 1024-byte frame carries a CRC-16 and is
ACKed; a NAK or timeout retransmits that frame. A duplicate is re-ACKed by
Velox without being stored, so a lost ACK cannot corrupt the stream.
"""
import sys
import os
import time
import socket
import argparse

SOF, T_DATA, T_EOF, T_ABORT = 0xA5, 0x01, 0x02, 0x03
ACK, NAK = 0x06, 0x15
FRAME = 1024
READY_MARK = b"VELOX-READY"


def crc16(data: bytes) -> int:
    """CRC-16/CCITT-FALSE, matching crc_buf() in src/xfer.c."""
    crc = 0xFFFF
    for b in data:
        crc ^= (b << 8) & 0xFFFF
        crc &= 0xFFFF
        for _ in range(8):
            crc = ((crc << 1) ^ 0x1021) & 0xFFFF if crc & 0x8000 \
                else (crc << 1) & 0xFFFF
    return crc


# ---------------------------------------------------------------- links
class SerialDev:
    def __init__(self, dev, baud):
        import serial
        self.s = serial.Serial(dev, baudrate=baud, timeout=0.2,
                               write_timeout=2, xonxoff=False,
                               rtscts=False, dsrdtr=False)
        try:
            self.s.reset_input_buffer()
        except Exception:
            pass

    def read(self, n, timeout):
        self.s.timeout = timeout
        return self.s.read(n)

    def write(self, data):
        self.s.write(data)
        self.s.flush()

    def close(self):
        try:
            self.s.close()
        except Exception:
            pass


class UnixSock:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.s.connect(path)
        self.s.settimeout(0.2)

    def read(self, n, timeout):
        self.s.settimeout(timeout)
        try:
            return self.s.recv(n)
        except socket.timeout:
            return b""
        except OSError:
            return b""

    def write(self, data):
        self.s.sendall(data)

    def close(self):
        try:
            self.s.close()
        except Exception:
            pass


# --------------------------------------------------------------- protocol
def make_frame(typ, seq, payload):
    body = bytes([SOF, typ, seq & 0xFF,
                  (len(payload) >> 8) & 0xFF, len(payload) & 0xFF]) + payload
    crc = crc16(body[1:])                      # over TYPE..PAYLOAD
    return body + bytes([(crc >> 8) & 0xFF, crc & 0xFF])


def wait_ack(link, timeout=2.0):
    """Return ACK / NAK / None - the first control byte Velox sends."""
    t0 = time.time()
    while time.time() - t0 < timeout:
        b = link.read(64, 0.2)
        if b:
            for ch in b:
                if ch == ACK:
                    return ACK
                if ch == NAK:
                    return NAK
    return None


def send_file(link, path, trigger=True, cmd="flash", ready_timeout=8.0,
              watch=6.0, probe=False, trigger_delay=0.0):
    with open(path, "rb") as f:
        data = f.read()
    total = len(data)
    print(f"[xfer] {path}: {total} bytes")
    if total == 0:
        print("[xfer] empty file - aborting")
        return False
    if total > 2 * 1024 * 1024:
        print("[xfer] file exceeds Velox's 2 MiB cap - aborting")
        return False

    # --- trigger + wait for the READY marker -------------------------
    if trigger:
        if trigger_delay > 0:
            # real-machine serial RX drops chars at speed: send the
            # trigger one char at a time (the guest echoes each back)
            for ch in (cmd + "\r\n").encode():
                link.write(bytes([ch]))
                time.sleep(trigger_delay)
        else:
            link.write((cmd + "\r\n").encode())
    t0 = time.time()
    buf = b""
    ready = False
    while time.time() - t0 < ready_timeout:
        c = link.read(512, 0.3)
        if c:
            buf += c
            if READY_MARK in buf:
                ready = True
                break
    if ready:
        print("[xfer] Velox is ready")
    else:
        print("[xfer] (no READY seen - sending anyway; Velox may already "
              "be listening)")

    # --- data frames, stop-and-wait ----------------------------------
    seq = 0
    off = 0
    last_pct = -1
    while off < total:
        chunk = data[off:off + FRAME]
        off += len(chunk)
        frame = make_frame(T_DATA, seq, chunk)
        ok = False
        for _attempt in range(6):
            link.write(frame)
            a = wait_ack(link, timeout=2.0)
            if a == ACK:
                ok = True
                break
            # NAK or timeout -> retransmit the same seq
        if not ok:
            print(f"\n[xfer] FAILED: no ACK for data seq {seq} "
                  f"(offset {off})")
            return False
        seq = (seq + 1) & 0xFF
        pct = off * 100 // total
        if pct != last_pct:
            last_pct = pct
            print(f"\r[xfer] {off}/{total} bytes ({pct}%)", end="",
                  flush=True)
    print()

    # --- EOF frame ----------------------------------------------------
    frame = make_frame(T_EOF, seq, b"")
    ok = False
    for _attempt in range(6):
        link.write(frame)
        if wait_ack(link, timeout=2.0) == ACK:
            ok = True
            break
    if not ok:
        print("[xfer] FAILED: EOF not ACKed")
        return False
    print("[xfer] transfer complete - Velox is loading the image")

    # --- watch for the new image's banner ----------------------------
    if watch > 0:
        t0 = time.time()
        seen = b""
        while time.time() - t0 < watch:
            c = link.read(512, 0.3)
            if c:
                seen += c
                sys.stdout.write(c.decode("latin-1"))
                sys.stdout.flush()
        print("\n[xfer] done watching")

    # --- optional liveness probe: is the new image at a shell? -------
    if probe:
        print("[xfer] probing with 'about' ...")
        link.write(b"about\r\n")
        t0 = time.time()
        resp = b""
        while time.time() - t0 < 5:
            c = link.read(512, 0.3)
            if c:
                resp += c
                sys.stdout.write(c.decode("latin-1"))
                sys.stdout.flush()
        print()
        if b"Velox OS" in resp or b"firmware" in resp or b"mm " in resp:
            print("[xfer] PROBE: new image is ALIVE and answering")
        else:
            print("[xfer] PROBE: NO response - new image is not at a shell")
    return True


def main():
    ap = argparse.ArgumentParser(description="send a file to Velox over serial")
    # Positional order is <device> <file>, matching the usage examples below.
    # (device is optional so --sock mode can pass just the file; argparse
    # sends a lone positional to the required `file`, and a pair to device+file.)
    ap.add_argument("device", nargs="?",
                    help="serial device, e.g. /dev/ttyS4 (omit with --sock)")
    ap.add_argument("file", help="file to send (a PE/COFF .efi image)")
    ap.add_argument("--sock", help="unix socket instead of a device (QEMU)")
    ap.add_argument("--baud", type=int, default=115200)
    ap.add_argument("--no-trigger", action="store_true",
                    help="do not send 'flash' (you already typed it)")
    ap.add_argument("--cmd", default="flash",
                    help="guest command that triggers the receive "
                         "(default: flash; e.g. 'bootk serial')")
    ap.add_argument("--trigger-delay", type=float, default=0.0,
                    help="seconds between trigger characters - the real "
                         "machine's serial RX drops chars at speed, so "
                         "send critical commands char-at-a-time (try 0.04)")
    ap.add_argument("--ready-timeout", type=float, default=8.0)
    ap.add_argument("--watch", type=float, default=6.0,
                    help="seconds to watch for the new banner after EOF")
    ap.add_argument("--probe", action="store_true",
                    help="after watching, send 'about' to check liveness")
    args = ap.parse_args()

    if not args.sock and not args.device:
        ap.error("provide a device or --sock")
    if not os.path.exists(args.file):
        ap.error(f"no such file: {args.file}")
    # Catch the argument-order mistake: the device must be a serial port,
    # not a regular file. (Opening a regular file as a port fails with an
    # opaque ENOTTY from termios, so say it plainly.)
    if args.device and not args.sock and os.path.isfile(args.device):
        ap.error(f"device '{args.device}' is a regular file, not a serial "
                 f"port - arguments are <device> <file>, e.g. "
                 f"sendfile.py /dev/ttyS4 velox.efi")

    if args.sock:
        link = UnixSock(args.sock)
    else:
        link = SerialDev(args.device, args.baud)

    try:
        ok = send_file(link, args.file, trigger=not args.no_trigger,
                       cmd=args.cmd, ready_timeout=args.ready_timeout,
                       watch=args.watch, probe=args.probe,
                       trigger_delay=args.trigger_delay)
    finally:
        link.close()
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()