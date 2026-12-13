# Velox OS

A minimal x86-64 operating system that boots as a **UEFI application**
on any modern computer. No BIOS, no multiboot, no libc, no GRUB:
one self-contained `.efi` binary on a FAT32 partition.

## Why UEFI?

Modern machines ship UEFI-only. The classic "load a kernel at 0x100000
and write to VGA text mode at 0xB8000" model does not exist on them.
UEFI gives Velox, for free and without a single hardware driver:

- **Console output** — `EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL`
- **Keyboard input** — `EFI_SIMPLE_TEXT_INPUT_PROTOCOL` (USB, PS/2,
  anything the firmware bridged)
- **Memory discovery** — the firmware memory map
- **Timing** — the TSC, calibrated against a firmware timer event;
  a PIT tick clock has layered on top of it since v0.3, but v0.7
  ships with the tick disabled (see Known limitations) and runs on
  the TSC alone, exactly as v0.6 did
- **Reset** — `ResetSystem()`

The whole OS is ~10,000 lines of C and assembly, zero dependencies.
v0.6 adds read-only storage: an AHCI driver, GPT/MBR partition scans
and a FAT16/32 reader, surfaced as the `disk`, `ls` and `cat` shell
commands — validated on real hardware against a 1 TB GPT disk.
v0.7 adds dedicated IST stacks for every trap, a firmware-watchdog
crash-recovery net, GOP mode-switch validation, FAT12, volume
selection, IDENTIFY DEVICE, and serial hot-load (`flash`/`flashdisk`):
a new image can be received over the serial cable and run from RAM —
or written to the boot ESP — without touching the machine physically
(host side: `sendfile.py`, `flashdisk-send.py` and `putk-send.py` in
`tools/`).
v1.0 splits the system into a firmware-aware preloader and a
firmware-free flat-binary kernel: `bootk` verifies the handoff, fills
a `VLXH` handoff page, calls ExitBootServices and jumps (see the
v1.0 section below). `putk` receives a kernel image over serial and
persists it to the boot ESPs as `\KERNEL.BIN`; `fdisk` writes a
complete GPT through the firmware's own block-IO services.

## Building

Requires `clang` (>= 18) and `lld-link`:

```sh
make            # produces velox.efi
make clean
```

## Running under QEMU (development)

```sh
# 1. create a small FAT32 ESP image
dd if=/dev/zero of=esp.img bs=1M count=64
mformat -i esp.img -F 64K ::
mmd -i esp.img ::/EFI
mmd -i esp.img ::/EFI/BOOT
mcopy -i esp.img velox.efi ::/EFI/BOOT/BOOTX64.EFI

# 2. boot it with OVMF
cp /usr/share/OVMF/OVMF_VARS_4M.fd vars.fd
qemu-system-x86_64 -machine q35 \
  -drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd \
  -drive if=pflash,format=raw,file=vars.fd \
  -drive format=raw,file=esp.img,if=virtio \
  -net none
```

## Running on real hardware (USB stick)

1. Get a USB stick and create one FAT32 partition on it.
2. Copy the files so the stick has this layout:

   ```
   <USB>:
     EFI/
       BOOT/
         BOOTX64.EFI   <- velox.efi renamed
   ```

3. Boot the machine in UEFI mode (usually the "UEFI: <stick>" entry
   in the boot menu, F12/F11/F8 at power-on). Velox starts
   automatically — no bootloader configuration needed.

## Shell commands

| command     | description                                          |
|-------------|------------------------------------------------------|
| `help`      | list commands                                        |
| `about`     | CPU, firmware, console information                   |
| `mem`       | memory manager + heap statistics                     |
| `map`       | firmware conventional memory regions                 |
| `uptime`    | time since boot (TSC clock; tick off in v0.7)        |
| `time`      | TSC frequency and calibration status                 |
| `clear`     | clear the output window                              |
| `echo`      | print text                                           |
| `bench`     | memset/memcpy/ALU throughput test                    |
| `keys`      | show last raw key codes (scan/unicode)               |
| `traps`     | IDT/GDT ownership and PIT tick status                |
| `mm`        | page tables and higher-half layout                   |
| `fault`     | CPU exception test (ud2/div/gp/ro); `null` explains the disabled NULL guard |
| `gfxmode`   | list GOP modes / switch to mode n                    |
| `disk`      | disks, partitions and FAT volumes                    |
| `fdisk [d]` | write a GPT via firmware block IO (AHCI fallback): 512 MiB ESP + raw data (destructive) |
| `wipe [d]`  | zero-fill the whole disk via firmware block IO, verified chunk by chunk (destructive; `q` aborts) |
| `format [d]`| FAT32-format the fixed ESP region + seed a placeholder `\EFI\BOOT\BOOTX64.EFI` (destructive) |
| `ls [d:p] [path]` | list a directory of a FAT volume (default: first) |
| `cat [d:p] <path>` | print a file from a FAT volume (default: first) |
| `flash`     | receive an image over serial and run it (RAM-only)   |
| `flashdisk` | receive, write to the boot ESP, then run it          |
| `putk`      | receive a kernel image over serial, save as `\KERNEL.BIN` on the ESPs |
| `bootk [serial]` | hand off to the flat-binary kernel (one-way)    |
| `reset`     | warm reboot via UEFI ResetSystem (`reboot` alias)    |
| `halt`      | stop the CPU                                         |

### Line editing

- **History**: up/down arrows walk the last 16 commands. Typing after
  a recall *edits the recalled line in place* (characters append at
  the cursor, bash-style) — it is never discarded. Re-running a
  command never makes the next up-arrow skip a slot.
- **Editing**: left/right, home/end, backspace, forward-delete,
  insert-at-cursor.
- **Completion**: TAB completes to the first matching command name.
- **Escape**: a lone ESC clears the line. On a serial terminal the
  arrow/function keys arrive as escape sequences (`ESC [ A`,
  `ESC O A`, ...); they are assembled — including when the UART
  delivers them split across reads — and a sequence never clears the
  line.
- **Serial mirroring**: the input line is redrawn to a serial terminal
  after every batch of keys (CR + erase-to-EOL + rewrite + cursor
  reposition), so a serial console sees exactly what the display
  console shows.

## Storage (v0.6, extended in v0.7)

Read-only disk access, polled end to end (no interrupts, no DMA
interrupt handling — reliability first):

- **AHCI** (`src/ahci.c`): finds the controller by PCI class, maps
  its ABAR, and issues READ DMA EXT commands through the command list
  engine. Register layouts and FIS field maps were cross-checked
  against the Linux AHCI driver and the QEMU AHCI model. Port bring-up
  relies on the firmware's cold init — resetting the HBA (GHC.HR) was
  tried and reverted: on a real ICH it leaves the port engine unable
  to re-raise LIST_ON.
- **IDENTIFY DEVICE** (v0.7): issued over the same DMA command path
  as a read (the HBA delivers the 512-byte identity as a DMA write;
  no PIO Setup FIS exchange). Model/firmware/serial and the 48-bit
  capacity are parsed when the device populates them; an empty
  identity is reported on the console and falls back to the GPT/MBR
  capacity — an IDENTIFY failure is never fatal, because the port
  already proved itself with the probe read.
- **Partition scans** (`src/disk.c`): GPT is preferred (LBA 1,
  "EFI PART"); an MBR at LBA 0 is the fallback. Every partition gets
  a FAT mount probe so `ls`/`cat` can pick a volume without the user
  naming it; a `disk:part` prefix selects one explicitly (v0.7),
  defaulting to the first FAT volume found.
- **FAT** (`src/fat.c`): FAT12, FAT16 and FAT32, read-only — the type
  follows the cluster count (spec: < 4085 -> FAT12, < 65525 -> FAT16,
  else FAT32), with 1.5-byte FAT12 entries handled across sector
  boundaries. Long file names (LFN, up to 260 characters) are
  reassembled from their fragments; paths are case-insensitive.
  Volume labels and deleted entries are skipped.
- **Commands**: `disk` lists disks/partitions/volumes (plus the model
  string when IDENTIFY provided one), `ls` lists a directory, `cat`
  streams a file (1 MiB cap, non-printables shown as `.`).

What is still *not* in v0.7: NVMe. Disk writes arrived with v1.0:
`fdisk` writes whole sectors through the firmware's BlockIO protocol
(primary) or Velox's own AHCI path (fallback), while `flashdisk`/`putk`
write files through the firmware's FAT protocol.

## v1.0 — preloader/kernel split (M1)

v1.0 takes the shape every real UEFI OS uses: a firmware-aware
**preloader** (v0.7 — everything that needs the firmware) and a
firmware-free **flat-binary kernel** that owns the machine outright.
The `bootk` command is the one-way door between them.

- **`bootk`** (`src/bootk.c`): loads a kernel image — from the FAT
  volume (`/VELOX/KERNEL.BIN` or `/KERNEL.BIN`, the disk path) or over
  the serial tap (`bootk serial`) — into the reserved kernel window,
  then runs every check that can still abort back to the shell (size,
  overlap with the preloader image, identity mapping, write/readback
  probe, conventional-RAM fit), fills the handoff page, disarms the
  firmware watchdog, calls ExitBootServices (retrying over map-key
  churn) and jumps. Everything abortable happens while Boot Services
  are alive; only the E82S call and the jump are irreversible.
- **Handoff contract** (`src/handoff.h`, shared verbatim by both
  sides so the layout cannot drift): a 16-page region at 0x3F0000
  ending exactly at the kernel window at 0x400000. A `VLXH v1` header
  — magic, version, the verbatim firmware memory map, framebuffer,
  calibrated TSC, firmware identity, kernel size — is followed
  in-place by the descriptor array. The jump passes RDI = the handoff
  page's physical address; the kernel starts with IF=0 in 64-bit flat
  segments on the preloader's page tables (identity + higher-half,
  both inherited).
- **AHCI quiesce**: the disk path's first command can time out (the
  port0 IDENTIFY quirk) and deliberately leaves the engine running; a
  bus-mastering engine surviving ExitBootServices can still DMA into
  host memory, which a bare-metal kernel has no firmware to stop.
  `ahci_quiesce()` stops every port engine at the point of no return
  (while the watchdog is still armed). Without it the kernel was
  silent after the jump on the real board — this was the fix.
- **Kernel M1** (`kern/`): a flat binary linked at 0x400000
  (`kern/link.ld`), entered through an assembly stub that zeroes .bss
  and switches to the kernel's own static stack (`kern/entry.S`), then
  `kmain` validates the handoff, reports it over a standalone polled
  16550 driver (`kern/kser.c` — no shared code with the preloader),
  and halts. M2 adds the interactive kernel (PMM rebuild, gfx, input).
- **Disk tooling** (`src/gpt.c`): `fdisk`, which builds a complete GPT
  from scratch: protective MBR, primary header + 128-entry array at the
  front, backup header + array at the back. The layout is fixed — a
  512 MiB ESP at LBA 2048 and a raw data partition filling the rest of
  the usable area — with fixed disk and partition GUIDs, so re-runs are
  byte-identical. Every area is read back and compared after writing
  (a sentinel fill catches a readback that "succeeds" without touching
  the buffer), and the table is only announced once all five areas
  verify. Like `flashdisk`, `fdisk` confirms on the serial tap before
  touching anything. CRC-32 and the generated bytes are verified
  offline against `sgdisk`, and end-to-end under QEMU: the guest's
  `fdisk` run produces a table byte-identical to the offline reference
  (sgdisk-accepted; all script checks pass).
- **Clean-disk flow** (`src/wipe.c`, `src/format.c`): `wipe` zero-fills
  the whole disk through firmware block IO in 1 MiB chunks, each one
  written, flushed and read back against a sentinel before the next —
  progress and MiB/s every GiB, `q` aborts between chunks, and the
  watchdog is petted internally. `format` then writes a standard FAT32
  volume over the fixed ESP region — boot sector, FSInfo, backup boot
  record, dual FATs — with a layout verified field-for-field against
  `mkfs.fat -F32`, plus a small placeholder `\EFI\BOOT\BOOTX64.EFI`
  file (one real cluster — the firmware's FAT driver rejects a 0-byte
  entry and refuses to mount the volume, found by the QEMU gate) so
  `flashdisk`/`putk` recognise the fresh volume. `format` writes
  structure only (the data region is untouched), so the clean-disk flow
  is always `wipe` → `fdisk` → `format` → `reset` → `flashdisk`, all on
  a disk-untouched boot instance. The reset is load-bearing: the
  firmware enumerates partitions at boot, so the GPT `fdisk` wrote is
  only visible to the firmware's file protocols (and hence to
  `flashdisk`'s volume scan) after a reboot.
- **UEFI-phase write policy**: the UEFI-phase disk writes (`fdisk`,
  `wipe`, `format`) go through the firmware's own
  BlockIO protocol whenever a whole-disk handle exists
  (`gpt_fw_create`, `wipe_disk`, `format_esp` — the shared transport in
  `src/fwio.c`); Velox's AHCI write path (`ahci_write`,
  `disk_write` — the read path's mirror) is the fallback for when no
  firmware handle exists (`fdisk` only). Two hardware facts drive this. First, the
  real machine's drive stalls the AHCI DMA-write path (WRITE DMA EXT
  dies in BSY+DRQ, PxSERR DIAG_H — a data-FIS transmission error the
  HBA does not retry) while the firmware driver writes the same media
  fine. Second, sharing the controller is fatal in the other
  direction: once Velox's `disk_init` has reprogrammed the AHCI
  engine, the firmware's writes silently vanish (verified on QEMU:
  the same writes land when the controller has not been touched) — so
  `fdisk` never runs `disk_init` when a firmware handle exists — and
  `wipe`/`format` have no AHCI path at all. Table
  buffers are firmware-owned (`gBS->AllocatePool`, the same pattern
  `flashdisk` uses) so the firmware's block-IO driver can never hand
  them out to itself mid-write. The firmware path also needs an
  untouched AHCI engine: if a disk command (`disk`, `ls`, `cat`) already
  ran in this boot instance, Velox's `disk_init` has reprogrammed the
  shared controller and the firmware's writes may silently vanish —
  `fdisk` warns in that case and points at `reset` first; the
  readback verify (with its sentinel fill) is the backstop. (`wipe`
  and `format` share the warning; they have no AHCI fallback at all.)
  Verified on
  the real i5-2400 board (2026-12-13): the full table went out through
  AMI's BlockIO, every readback verified, and Velox's AHCI read path
  then listed the new layout with the old ESP contents intact.

Verified on the real i5-2400 / AMI board (2026-12-12): `bootk` from
the disk path and `bootk serial` both reach the kernel banner, and a
cold boot — firmware loads the persisted preloader from USB, `bootk`
reads the kernel from the disk ESP — hands off end to end.

## Architecture

```
src/
  uefi.h      self-contained UEFI definitions (verified vs EDK2)
  main.c      efi_main: bring-up order, watchdog arming, title bar
  console.c   shared window model + backend dispatch
  txtcon.c    console backend: UEFI Simple Text Output
  gfx.c       console backend: GOP framebuffer + 8x16 font
  edid.c      EDID base-block parse (boot-time native resolution)
  serial.h    serial (16550 UART) console API
  serial.c    serial backend + polled UART driver
  font.h      generated bitmap font (tools/gen_font.py)
  input.c     keyboard ring buffer on Simple Text Input (+ serial RX,
              escape-sequence assembly; master PIC masked around the
              firmware ConIn call, mask state saved and restored)
  shell.c     line editor + commands
  mem.c       physical memory manager (bitmap over UEFI memory map)
  kmalloc.c   kernel heap (arena, first-fit, coalescing)
  mm.h        paging API (mm_init, mm_enter_highhalf, accessors)
  mm.c        virtual memory: page-table copy + higher-half window
  pci.c       PCI config access (legacy 0xCF8/0xCFC) + device scan
  ahci.c      AHCI driver: polling, DMA reads + writes
  disk.c      disk registry, GPT/MBR scans, FAT mount probes
  gpt.c       v1.0: GPT creation (fdisk): CRC-32 + table building,
              firmware BlockIO (primary) / AHCI (fallback) writes
  fwio.c      shared firmware BlockIO transport: handle matching,
              write + flush + sentinel readback (fdisk/wipe/format)
  wipe.c      v1.0: whole-disk zero-fill (wipe): verified 1 MiB
              chunks, progress + MiB/s, 'q' abort, internal WDT pet
  format.c    v1.0: FAT32 ESP formatter (format): mkfs.fat-compatible
              layout + placeholder \EFI\BOOT\BOOTX64.EFI file
  fat.c       FAT16/32 reader (LFN, case-insensitive paths)
  xfer.c      serial file transfer + flash/flashdisk/putk hot-load
  bootk.c     v1.0: hand off to the flat-binary kernel (E82S + jump)
  handoff.h   v1.0: preloader/kernel handoff contract (shared verbatim)
  cpu.c       CPUID identification
  time.c      TSC timing, calibrated via firmware timer event
  traps.c     IDT/GDT ownership, IST stacks, exception diagnostics,
              PIT tick handoff (present, disabled in this build)
  stubs.S     exception/IRQ0 assembly stubs (frame -> C handoff)
  printf.c    freestanding formatted output
  string.c    freestanding string/memory routines
  panic.c     fatal-error handler
kern/
  entry.S     kernel entry: zero .bss, switch to the kernel stack
  main.c      kmain: validate the handoff, report it, halt (M1)
  kser.c      standalone polled 16550 driver (no shared code)
  link.ld     flat-binary linker script (load at 0x400000)
tools/
  gen_font.py       generates src/font.h from a TrueType font (PIL)
  sendfile.py       host side of `flash`: serial file transfer
  flashdisk-send.py host side of `flashdisk`: transfer + ESP persist
  putk-send.py      host side of `putk`: transfer + \KERNEL.BIN persist
  bootk-watch.py    serial watcher for kernel handoff runs
```

### Design notes

- **Reliability first.** Every fatal condition panics loudly with a
  full diagnostic instead of corrupting state. All console writes are
  bounds-checked. The memory manager panics on double-free and
  out-of-memory rather than silently returning garbage.
- **Speed.** Word-oriented string routines, bitmap page allocator,
  fixed-size kernel heap with O(n) scans (n is tiny and deterministic),
  TSC-based timing with no interrupts required.
- **The text GUI** keeps its own window of committed lines and never
  uses the firmware's auto-scroll, so the title bar and input line
  stay fixed while output scrolls inside the window.
- **Traps (v0.3).** Velox copies the firmware's IDT and GDT into its
  own memory and loads the copies, so every firmware selector stays
  valid while Velox owns the tables. Vectors 0-31 get diagnostic stubs
  that print the full machine state (vector, error code, RIP, flags,
  RSP, CR2 for page faults) and panic instead of triple-faulting into
  silence. The memory dumps at the faulting RIP/RSP are guarded by a
  fault-free page-table walk (`mm_va_readable`), so a fault at a wild
  pointer still produces the complete report instead of a nested fault
  parking the machine mid-diagnostic. Since v0.7 every gate runs on a
   dedicated IST stack (TSS + IST1), so a tick or exception landing in
   a deep context can no longer overflow the stack of the code it
   interrupted.

   Vector 0x20 is Velox's tick clock: the PIT is programmed for
   ~1000 Hz and every tick would timestamp the TSC. The full 8259A
   handoff (mask all, ICW re-init, drain, unmask IRQ0) lives in
   `traps_ticks_enable()` - but v0.7 does not call it. An A/B bisect
   on the real AMI board (2026-12-12) showed a live tick destabilises
   the machine: polled serial RX corrupted on roughly half of all xfer
   frames, gfx mode switches glitched or froze the box, `reset` hung,
   and the shell died idle within minutes - while an otherwise identical
   build with this single call removed was clean on all four. Velox
   therefore runs interrupt-free on the pure TSC clock, exactly as v0.6
   did; `uptime` prints "(TSC ticks since calibration)" and `traps`
   reports the silent tick honestly. The handoff implementation stays
   in traps.c for a board that tolerates it. Under OVMF the handoff is
   also load-bearing: the firmware leaves the PIC's vector base unset,
   so an unmasked IRQ0 arrives as vector 0 - the "spurious vector-0
   exception" of v0.3-v0.6. A full ICW re-init fixes the base, which
   is why the tick build booted fine under QEMU and died on the real
   board for a different reason. The same rule keeps the input path
   honest: `input_poll()` masks the master PIC around the firmware's
   ConIn (firmware re-enables interrupts, so `cli` alone does not hold
   a pending tick out) and restores the mask it found - Velox never
   changes the firmware's PIC state.
- **Watchdog (v0.7).** Some firmware (including this AMI board) arms a
  watchdog during boot and leaves it armed; Velox takes ownership of
  it: `SetWatchdogTimer(300 s)` at boot, re-armed about once a second
  from the shell loop. An unattended crash that stops the petting
  resets the box by itself. A timeout of 0 disables it (v0.6's
  behaviour).
- **Mode-switch validation (v0.7).** `gfx_mode_set()` verifies the
  firmware actually entered the requested GOP mode and reverts to the
  previous one if it did not; a failed switch is reported by `gfxmode`
  instead of leaving the console rendering into a dead framebuffer.
  Committed lines are mirrored to a serial tap before being drawn, so
  a bad mode can never take the serial console down with it.
- **Virtual memory (v0.4).** Building page tables from scratch would
  mean guessing the firmware's memory types (the GOP framebuffer must
  stay uncacheable, device MMIO must not become cacheable), so Velox
  copies the firmware's PML4 verbatim and patches one thing into its own
  copy: a higher-half window maps the kernel image with read-only text.
  Execution is switched into the high alias by a stack-neutral assembly
  trampoline (`mm_enter_highhalf` in `stubs.S`). The identity alias stays
  mapped so UEFI protocol pointers keep working until ExitBootServices
  (v1.0). The low 2 MiB is deliberately left mapped: v0.4 briefly unmapped
  it as a "NULL guard", but real firmware depends on that region - an AMI
  board's keyboard driver reads the BIOS data area (0x400..0x4FF), so the
  guard turned every keypress into a #PF. OVMF's pure-UEFI keyboard driver
  never touches low memory, which is why this never showed under emulation;
  real-hardware reliability wins.
- **Storage I/O (v0.6).** Every Velox-DMA buffer comes from the page
  allocator (physically contiguous, identity-mapped); static/.bss
  buffers are CPU-only scratch and never touch the bus. (The one
  exception: `fdisk`'s firmware-transport buffers are
  `gBS->AllocatePool` pages — owned by the firmware's driver, not
  Velox's.) Reads are probe-first: a volume is only trusted after a
  real read succeeds, because an empty or missing disk must look
  empty, not corrupt. `cat` streams through a 128 KiB bounce buffer
  with a 1 MiB cap so a huge or binary file can never flood the
  console or the stack.
- **Serial backpressure (v0.6).** A serial terminal that stops reading
  eventually fills the far end of the link; the UART then refuses
  writes. Velox treats this as normal: a bounded spin, then the
  character is dropped and, after repeated failures, *only TX* is
  muted — the receiver stays alive so the keyboard/serial input never
  dies with a stuck output, and TX re-enables itself as soon as the
  far end drains. Input-line mirroring is coalesced per batch of keys
  (a terminal only needs the final state), so burst input cannot flood
  the link in the first place.

## Consoles

Velox picks its console at boot, in this order:

- **gfx** (preferred): the firmware's Graphics Output Protocol
  framebuffer, rendered with an embedded 8x16 bitmap font
  (`src/font.h`, generated by `tools/gen_font.py` from DejaVu Sans
  Mono). The boot mode is chosen from the monitor's EDID preferred
  timing when available, instead of trusting whatever mode the
  firmware happened to leave on. The EDID lookup scans the whole handle
   database, because firmware often installs it on a GPU child handle
   rather than the console-output handle (on the test board the console
   handle carried no EDID, so a console-handle-only lookup silently
   fell back to the firmware default). Pixel formats RGBX, BGRX and
  arbitrary bitmask layouts are supported.
- **serial** (headless): when there is no framebuffer but a real
  16550/16450 UART answers at COM1/COM2, the UART becomes the whole
  console — clean streaming text plus interactive input, at 115200
  8N1. This replaces the raw firmware ConOut stream a `-vga none`
  machine would otherwise produce, and adds the input side that
  stream lacks (there, ConIn stays on the keyboard).
- **text** (fallback): the UEFI Simple Text Output protocol, used when
  there is neither a framebuffer nor a UART.

When a UART sits *beside* a display console (gfx or text) it is not the
backend but a **tap**: committed output lines are mirrored to it, the
input line is mirrored after every batch of keys, and characters typed
on a serial terminal are fed into the shell alongside the keyboard
(including arrow/function keys, assembled from their escape
sequences). So a graphical machine is also reachable over a serial
cable, with no doubling. The UART is polled (no interrupts), and a
backpressured or dead UART degrades gracefully instead of hanging the
kernel.

The shared window model (line buffering, wrapping, scrolling) lives in
`src/console.c`; backends only paint rows (`src/txtcon.c`, `src/gfx.c`,
`src/serial.c`). `about` reports which backend is active and whether a
serial port is present as a console or a tap.

## Verification

The build is regression-tested under QEMU (OVMF, q35) and on real
hardware:

- **QEMU**: cold-boot checks across console backends and GOP modes;
  a storage matrix (FAT16 + FAT32 dual-disk, FAT32-only, GPT-only)
  exercising `disk`/`ls`/`cat`, LFN names, nested directories,
  64 KiB+ files and the `cat` cap; a line-editor suite (history
  wraparound, long commands, mid-line editing, completion, escape
  sequences split across UART reads); CPU-exception campaigns
  (`fault ud2/div/gp/ro` must panic with the right vector);
  `halt` and `reset` behavior; and a mixed-command soak.
- **Real hardware** (Intel i5-2400, AMI UEFI, Intel 6-port AHCI
  controller, SATA GEN3 link): full storage validation against a
  1 TB GPT disk (GPT scan, FAT32 ESP mount, directory listings,
  LFN names, `cat` of real files), serial console + tap, keyboard,
  graphics across five adapters / thirty modes / an EDID sweep, TSC
  calibration (3092–3094 MHz), and the complete line-editor suite
  over a 115200 8N1 serial link.
- **v0.7 release candidate** (2026-12-12): QEMU/KVM cold-boot gate —
  12/12 boots reach the shell and pass the `disk` marker; the same
  binary hot-loaded onto the real machine: identity checks
  (`traps`/`about`/`uptime`), gfx walk through all eleven modes with
  visual confirmation, `reset`, full disk validation (GPT scan, FAT32
  mount, listings), an 8/8-first-try xfer probe (eight real 1024 B
  frames, zero NAKs, clean abort), a 1 h 14 m idle soak, the watchdog
  halt test (decisive negative — see Known limitations), and
  `flashdisk` ESP persistence: the image was written to the boot ESP
  through the firmware FAT protocol, read-back-verified by the guest
  and independently confirmed by `ls /EFI/BOOT` (75264 B on disk),
  and the machine then rebooted into v0.7 from the persisted media —
  boot-from-media on real hardware, the last untested path.
- **EDID native-resolution fix** (2026-12-12): on the real machine the
   monitor's EDID sat on a GPU child handle, not the console handle, so
   boot-mode selection found no EDID and stayed at the firmware default
   800x600 even though the panel's native 1920x1080 was already in the
   GOP mode list. The EDID lookup now scans the whole handle database
   (the same fallback GOP discovery already used); the machine now
   cold-boots to the panel's native 1920x1080 (240x67 cells, GOP mode
   5), confirmed by `about` and `gfxmode`, and the fixed image was
   persisted to the disk ESP (`ls /EFI/BOOT` shows 75776 B) and the USB
   stick.
- **fdisk QEMU gate + two fixes** (2026-12-12): the first fdisk gate
  run under QEMU exposed a latent boot race — `input_poll` restored
  the firmware's PIC mask exactly as found, so an unmasked IRQ0 let
  the latched PIT tick fire into vector 0 (#DE panic, ~1 boot in 5);
  IRQ0 now stays masked on restore, and every boot since is clean
  (20+ runs, including the fdisk gate runs). The gate also exposed a
  `disk` display bug: GPT names were read from the Attributes offset
  (0x30) instead of Name (0x38), and the unnamed-ESP fallback tested
  the wrong type GUID. With both fixed, the guest-written table is
  byte-identical to the offline reference.
- **Real-machine fdisk** (2026-12-13): the firmware-first `fdisk`
  wrote the complete table to the real 1 TB drive through AMI's
  BlockIO — every area written and readback-verified, no stall — and
  Velox's AHCI read path then listed the new layout (ESP + data) with
  the pre-existing FAT32 ESP contents intact. Re-running after a
  `disk` command reproduces the shared-controller failure honestly
  (readback mismatch caught by the sentinel verify) — the basis of
  the `fdisk` warning and the Known-limitations entry above.
- **Cleanup + full smoke gate** (2026-12-13): comment/documentation
  accuracy pass (file headers, help strings and this README checked
  against actual behaviour; dead `btest` relaxation removed), clean
  zero-warning rebuild, and a 24/24 QEMU smoke gate on the final
  binary: every shell command, `fdisk` abort + confirm over an
  existing table, the guest-written table passing all offline checks
  (38 of 2097152 sectors touched; the FAT inside the ESP range
  untouched and mountable), the `fdisk`-after-`disk_init` warning +
  clean abort, `reset` and the `fault div` panic report. The same
  binary was flashed to the real machine and re-verified there
  (fdisk + `disk` + warning path).
- **wipe/format QEMU gate — 34/34** (2026-12-13): the clean-disk flow
  gated end to end: `wipe` prompt/abort paths (bare CR and mid-run
  `q`, host checking the untouched pattern survives), the full
  zero-fill with host-side zero checks at the first, middle and last
  sectors, `fdisk` + the offline GPT verifier, `format` + `fsck.fat`
  clean (rc=0) + mdir listings, the mandatory `reset`, then
  `flashdisk` persisting to both volumes — the fresh disk ESP
  included ("2 volumes") — with the persisted BOOTX64.EFI md5
  matching the sent image. The gate also root-caused two facts now
  baked into the flow: firmware partition handles exist only from
  boot-time enumeration (hence the reset), and fsck.fat requires
  conventional `.`/`..` entries with a top-level `..` pointing at
  cluster 0 — per dosfstools' `handle_dot()`, read out of the v4.2
  source. A host-side SFS probe (fsprobe) confirmed OVMF's FatPkg
  mounts the formatted volume without complaint, isolating the
  earlier "1 volumes" `flashdisk` result to enumeration timing, not
  volume content.
- **Clean-disk flow on real hardware** (2026-12-13): the full
  `wipe` → `fdisk` → `format` → `reset` → `flashdisk` sequence ran on
  the i5-2400/AMI machine against the 1 TB disk: `wipe` erased and
  verified all 931 GiB in ~2.2 h (~122 MiB/s average through firmware
  BlockIO, first-GiB ETA accurate to ~20 %), `fdisk` wrote the GPT
  (512 MiB ESP + raw data partition), `format` seeded the FAT32 ESP,
  and after the mandatory `reset` `flashdisk` persisted the image to
  both volumes ("persisted to 2 volumes"). The machine then booted the
  new build from the USB stick and verified: `disk` shows the GPT
  layout (ESP + "Velox Data"), `ls` mounts the FAT32 ESP, and
  `\EFI\BOOT\BOOTX64.EFI` reads back at 96256 B with the conventional
  `.`/`..` entries. IDENTIFY still answers empty on this controller
  (known limitation; capacity falls back to the GPT).

Development-harness notes: QEMU's TCG mode has known serial read
glitches under fast load — use KVM; OVMF occasionally fails to load
the boot file from a freshly written ESP (a harness flake, auto-
retried).

## Known limitations

- **Repeated serial flashing consumes higher-half window slots.** Each
  `flash`/`flashdisk` StartImage maps the new image permanently; after
  ~4–5 flashes in one power cycle the window exhausts and Velox panics
  with "no free higher-half window". A cold boot or `reset` reclaims
  it. Normal boot-from-media use never hits this.
- **IDENTIFY can answer empty**: the test machine's controller
  returned no identity strings, so `disk` shows no model there and
  capacity falls back to the GPT's LastUsableLBA; an empty identity
  is reported on the console and never treated as a device failure.
- **Writes are raw-sector only** (plus one filesystem writer): the
  AHCI write path (`ahci_write`,
  `disk_write`) writes whole sectors; the only filesystem writer is
  `format`'s fixed-layout FAT32 ESP builder (`src/format.c` — structure
  only, run after `wipe`), and it too goes through the firmware's
  block IO. `fdisk` prefers the firmware's BlockIO protocol (the real machine's
  drive stalls the AHCI DMA-write path — see the UEFI-phase write
  policy above); the ESP is written by the `flashdisk`/`putk` debug
  aids through the firmware's FAT protocol. Note that `flashdisk` and
  `putk` write *every* firmware-visible volume holding the target file
  — including USB sticks, which Velox's own disk layer cannot see (the
  firmware's FS enumeration does). On 2026-12-12 a `flashdisk` run
  persisted the RC to both the disk ESP and the USB stick, replacing
  the v0.6 stick contents.
- **The tick is off in v0.7.** The 1 kHz PIT tick (PIC handoff +
  IRQ0 unmask + `sti`) is implemented in `traps_ticks_enable()` but
  not called: on the real AMI board a live tick destabilises the
  machine (see the Traps design note for the bisect evidence).
  `uptime` runs on the TSC clock, as in v0.6; `traps` reports the
  silent tick and the PIC mask state honestly. Why a firing tick
  corrupts polled UART RX on this board (SMI/PIC virtualisation
  suspected) was not pinned down.
- **The firmware watchdog does not recover this board.** The WDT is
  armed (300 s) and petted (1 Hz) — petting is proven by hour-long
  uptimes without spurious resets — but the decisive test (2026-12-12:
  `halt`, petting stops, 7 minutes watched on serial and screen)
  produced no reset and no output: on this AMI board the expiry path
  never fires, or fires into nothing observable. The `halt` message's
  advice to power-cycle is accurate here. The design stays in (it
  costs nothing and may work on other boards), but do not count on it
  for unattended recovery on this machine.
- **FAT paths use forward slashes**: `ls \EFI\BOOT` is rejected
  ("cannot list"); `ls /EFI/BOOT` works. Backslash normalization is
  not implemented.
- **Partition handles exist only from boot-time enumeration.** The
  firmware creates partition/SFS handles at BDS/connect time only, so
  a GPT written by `fdisk` in the same boot instance is invisible to
  the firmware's file protocols: `flashdisk` right after `fdisk`
  reports "1 volumes" (the USB stick) and cannot reach the fresh ESP
  until a `reset`. The clean-disk flow includes the reset for this
  reason.
- **The firmware-write disk commands need a disk-untouched boot
  instance.** If
  `disk`/`ls`/`cat` (anything calling `disk_init`) ran first, Velox's
  AHCI driver has reprogrammed the shared controller and the
  firmware's BlockIO writes can silently vanish — the readback verify
  catches it honestly (`gpt: readback mismatch ... got a5a5a5a5`,
  nothing announced; the same sentinel guards `wipe`/`format`).
  `fdisk`, `wipe` and `format` warn up front in that case; `reset`
  and re-run for a clean attempt.

## Roadmap

- [x] v0.1 — UEFI app: console GUI, shell, PMM, heap, CPUID, TSC
- [x] v0.2 — GOP framebuffer text renderer (graphical console)
- [x] v0.3 — IDT/GDT ownership, exception diagnostics, PIT tick clock
- [x] v0.4 — virtual memory (paging), higher-half kernel
- [x] v0.5 — serial console (16550 UART): headless console + display tap
- [x] v0.6 — storage: AHCI + GPT/MBR + FAT16/32 reader (`disk`/`ls`/`cat`)
- [x] v0.7 — IST stacks, firmware watchdog, gfx mode validation, FAT12, volume selection, IDENTIFY, serial hot-load; PIC handoff implemented, tick disabled on real boards (see Known limitations)
- [ ] v1.0  — ExitBootServices transition, own drivers, own scheduler
  - [x] M1 — `bootk` handoff (disk + serial), flat-binary kernel at
    0x400000, AHCI quiesce before E82S; verified cold-boot on real HW
  - [x] disk tooling — `fdisk` (GPT: 512 MiB ESP + raw data partition);
    firmware BlockIO primary + AHCI write fallback; offline-verified
    against `sgdisk`; QEMU-gated byte-identical; real-hardware verified
    2026-12-13
  - [x] clean-disk flow — `wipe` (whole-disk verified zero-fill, `q`
    aborts) + `format` (FAT32 ESP, mkfs.fat-compatible layout, seeded
    `\EFI\BOOT\BOOTX64.EFI` placeholder, fsck.fat-clean); firmware-
    BlockIO only; QEMU-gated 34/34 including the mandatory `reset`
    before `flashdisk`; real-hardware verified 2026-12-13 (931 GiB
    wipe, 2-volume flashdisk, boot-from-stick + `disk`/`ls` checks)
  - [ ] M2 — kernel PMM rebuild, gfx, input (interactive kernel)
  - [ ] M3 — own drivers (NVMe, ...), scheduler
