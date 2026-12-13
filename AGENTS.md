# Project instructions

- qemu is for testing before deploying.
- there is an actual computer at /dev/ttyS4.
- the computer at /dev/ttyS4 boots only from USB.
- the harddrive at /dev/ttyS4 gets nothing written to it, with one
  exception: the full-disk wipe + repartition + format was explicitly
  approved by the user on 2026-12-13. Inform the user again before
  every real-machine disk run; the approval does not carry over.
- repeatedly forgotten commands need to be documented here by you.

## repeatedly forgotten commands and gotchas

- clean-disk flow (QEMU gate and real machine alike):
  `wipe` -> `fdisk` -> `format` -> `reset` -> `flashdisk`, all on one
  boot instance that has not touched the disk with Velox's own driver.
  The `reset` is load-bearing: the firmware enumerates partitions at
  boot (BDS/connect time) only, so a GPT written by `fdisk` is
  invisible to the firmware's file protocols - and to `flashdisk`'s
  volume scan - until the next boot.
- UEFI-phase disk writes go through the firmware's BlockIO protocol
  (src/fwio.c). Once Velox's `disk_init` reprograms the controller,
  firmware writes silently vanish (the 0xA5 sentinel catches it) -
  never mix firmware writes and Velox AHCI writes in one boot.
- real-machine serial (/dev/ttyS4, AX99100): the guest RX drops chars
  at speed - send critical commands one char at a time (~40 ms/char)
  with pyserial:
  `serial.Serial(DEV, 115200, timeout=0.3, xonxoff=False, rtscts=False, dsrdtr=False)`.
- QEMU for the gate: launch with `setsid nohup qemu-system-x86_64 ... &`
  then `disown` (a plain `&` gets QEMU killed when the parent shell
  command exits); `rm -f` the serial socket first; kill with
  `pkill -9 -x qemu-system-x86`; never use `-gdb tcp::1234`.
  QEMU's chardev serves one client: close the gate's socket before
  spawning tools/flashdisk-send.py, then reconnect.
- mtools refuses to overwrite: `mdel` the file before `mcopy`, and
  always pass `-i esp.img`.
- host-compiling project C for tests:
  `clang -std=c11 -idirafter /home/steve/Ai-linux/src` (a plain `-I`
  lets src/string.h shadow the system one). zlib.crc32 == GPT CRC-32.
- a hung guest kernel needs a physical power cycle on the real machine
  (the board WDT expiry is a no-op - proven; `bootk` disarms the WDT
  before ExitBootServices).
- real-machine `wipe` throughput: ~122 MiB/s average (931 GiB took
  ~2.2 h) through firmware BlockIO - budget ~2.5 h per TB; the
  first-GiB progress line gives an accurate ETA; `q` aborts between
  chunks and `fdisk` afterwards makes the disk usable again.