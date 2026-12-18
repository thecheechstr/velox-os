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

### Kernel shell (after `bootk`)

| command       | description                                          |
|---------------|------------------------------------------------------|
| `usb`         | enumerate + list EHCI USB devices (root + hub children) |
| `usb poll`    | start the periodic schedule; deliver interrupt reports (keys, mouse) to the console |
| `usb led [n]` | HID SET_LED (n: bit0 caps, bit1 num, bit2 scroll), bracketed by class GET_REPORT readbacks — hands-off control-path check |
| `usb gr [wValue]` | raw class GET_REPORT (wValue = report type\<<8\|ID; default 0x0100 = input report) |
| `usb htest`   | diagnostic: schedule the hub's status EP, force a port change, report if the periodic walker delivers it |
| `usb ltest`   | diagnostic: run the real interrupt-IN qTD on the keyboard's own qH + a fresh one; per-phase verdict (HC-never-visits vs NAKs vs works) |
| `usb devdump` | raw device-slot table (used or not) — a vanished device shows with its exact state |
| `usb ptest <step>` | split-pipeline diagnostics on the behind-hub keyboard: `pre` state dump (cmd/sts, qH/qTD tokens, hub port status), `poff`/`pjoin` PSE off / re-join armed, `a`/`b`/`b2` GET_DESC / spec / legacy EP1 clear, `t` request-shape token tour (kbd + mouse), `s`/`g` EP1 GET_STATUS halt probe, `m` mouse qH/qTD dump + 5 poll rounds, `f` SET/CLR-FEATURE round-trip halt witness, `c` clean poll |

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
  and halts. M2.1 (2026-12-13) turns this into the working foundation:
  own page tables + CR3 switch, bitmap PMM, framebuffer text console,
  kernel printf, serial shell, PCI enumeration - see Verification.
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
- **M2.1 kernel foundation — QEMU gate 14/14** (2026-12-13): the
  kernel stops borrowing the preloader's machine and owns it. Handoff
  v2 adds the GOP colour masks (struct size pinned at 208 B across
  v1/v2 - the masks reuse v1's `reserved[0..3]`, so the frozen v1 USB
  stick preloader can still deliver a v2 kernel over serial). The
  kernel builds its own identity page tables (2 MiB pages, CR4.PSE,
  CR3 switched and proven by re-reading the handoff magic through the
  new map), a bitmap PMM over the handoff memmap (16 GiB window;
  OVMF reports `VirtualStart == 0`, treated as identity), a GOP
  framebuffer text console sharing the generated 8x16 font, a kernel
  printf, a serial shell (`help`/`version`/`mem`/`pci`/`fb`/`halt`)
  and PCI enumeration. The gate streams the kernel over `bootk serial`
  and verifies the framebuffer with a QEMU-monitor screendump: eight
  colour bars in exact palette order at the handed-over resolution.
  UEFI pixel formats name channels from the least-significant byte
  (fmt 0 = R at bits 0:7) - the bars caught the kernel's first
  swapped-channel attempt. Preloader smoke gate re-run: 24/24.
- **M2.2 AHCI + GPT in the kernel — QEMU gate 21/21** (2026-12-13):
  the kernel drives its own disk. `kern/kakhi.c` ports the preloader's
  AHCI driver onto kernel foundations (identity MMIO pointers, PMM DMA
  buffers, TSC-bounded waits) keeping every quirk: engine reset after
  an abandoned command, HBDS/HBFS bus-error checks, tolerant IDENTIFY.
  `kmmu` grew a PCI BAR sweep - every assigned memory BAR is mapped
  uncached at boot (the firmware memmap does not reliably describe
  them), with the standard save/probe/restore sizing probe. `kern/kgpt.c`
  scans the GPT (LBA 1 "EFI PART", entries at the header's own stride,
  UTF-16 names); new shell commands `disk`, `lba N [M]` and `wtest`
  (write/read/verify one sector in the raw data partition - the gate's
  round-trip). The gate adds a QEMU AHCI controller (`-device ahci` +
  `ide-hd` on qdisk.img) and checks IDENTIFY model, both GPT
  partitions and the sector signatures.
- **M2.3 EHCI + USB HID in the kernel — QEMU gate 34/34**
  (2026-12-13): the kernel grows a USB stack. `kern/kehci.c` brings up
  the EHCI controller (CAPLENGTH-relative opregs, HCRESET, frame list,
  async schedule only - no periodic, no interrupts: everything is
  polled) and enumerates root-hub-direct devices with a Linux-shaped
  control-transfer engine (SETUP/DATA/STATUS phases re-armed through
  one qTD, toggle rules per the spec). `kern/khid.c` decodes USB HID
  boot-protocol reports (keyboard 8 B, mouse 4 B) and drives a 16x16
  save/restore cursor on the framebuffer console. Shell: `usb` (scan +
  list) and `usb poll [s]` (arm interrupt qTDs, decode events). The
  gate adds `-device usb-ehci` with `usb-kbd`/`usb-mouse`, injects
  `sendkey`/`mouse_move`/`mouse_button` through the QEMU monitor and
  verifies the events on the serial shell plus the cursor position in
  a screendump. Three driver bugs cost debug cycles, each documented
  in AGENTS.md: PORTSC write semantics (a bare RWC ack clears PED),
  qH overlay arming (execute via next_qtd, not cur_qtd), and the
  handoff's byte-unit fb_stride vs pixel indexing.
- **M2.3 real-hardware EHCI bring-up — enumeration works on the
  i5-2400** (2026-12-14): the real EHCI (00:1a.0, 8086:1c2d) raised
  HSE milliseconds after every ASE-on, invariant to schedule contents
  (runs 6-19: NULL list, dummy qH, LIST_END overlay, parked qTD - all
  identical, the qTD never once executed). Root cause (run 20): the
  ICH's async walker DMA-fetches a LIST_END (0x1) pointer as a
  physical address wherever it appears in a followed pointer - the
  tail qH's `next` link included - and master-aborts on the fetch.
  Fix: ring the async chain (tail qH -> head | QH_NEXT_TAG) instead of
  LIST_END-terminating it; QEMU's walker tolerates both (circle
  detection), so the gate stays green either way. The cleaned kernel
  then enumerated the machine's internal hub (8087:0024, addr 1,
  high-speed) on the first `usb` scan. Two more real-ICH quirks
  fixed/documented on the way: an ASE 0->1 write while RUN is on
  clears ASYNCLISTADDR (so the enable is halt -> write ALIST ->
  RUN|ASE in one write), and a halted controller's MMIO reads return
  garbage (a symptom of HSE, not a cause).
- **M2.3 hub recursion + HSE recovery — one bad device no longer kills
   the bus** (2026-12-14): the EHCI driver grows hub recursion (class
   0x09 devices: GetHubDescriptor, per-port power/reset/GetPortStatus
   with the Linux ch11 encodings; children's qHs carry the hub address
   + port so the controller routes split transactions through the hub's
   integrated TT; depth capped at 2). The machine's internal rate-
   matching hubs (8087:0024, 6 and 8 ports, one per controller) now
   enumerate on both controllers. A low-speed keyboard behind one RMH
   STALLs every split descriptor read and, after the STALL storm,
   escalates to a host system error (USBSTS.HSE — bit 4, *not* bit 3:
   bit 3 is FLR, frame-list rollover, which toggles constantly in
   normal operation; mixing the two up produced a false recovery
   trigger in QEMU). HSE halts the controller (RUN cleared, HALT set,
   ASYNCLISTADDR reads garbage) and takes the whole subtree down —
   including a healthy flash drive on a neighbouring port. The fix:
   ports whose device raises an HSE are marked bad and skipped on the
   rescan, and the controller is recovered in place (HCRESET — which
   also clears the poisoned queue-head cache — op-register re-init on
   the dummy schedule, a settle wait, then a connect poll per root
   port; after a halt the ports read CONNECT=0 with power on and the
   attached hub's pull-up re-asserts a few hundred ms later on its own
   — resetting a port before that wedges the hub again, so the reset
   cycle is only the fallback).
   Verified on the real machine: the keyboard's STALL storm no longer
   reaches the flash — recovery marks the keyboard's hub port bad and
   the rescan enumerates the 125f:db8a ADATA drive (3 devices total).
   Budget: 2 recoveries per controller, bad marks boot-sticky (a port
   that proves fatal is not retried until reboot). The same session
   also fixed the keyboard itself: its STALL was our LS-split queue
   head missing two fields Linux sets for every LS/FS endpoint behind a
   TT — the C bit (epchar 27, "control endpoint, for TT") and a nonzero
   high-bandwidth multiplier (epcap MULT=1; the spec calls a zero
   multiplier "undefined results"). With both set the split SETUP
   succeeds first try and the low-speed Dell keyboard (413c:2113)
   enumerates with its interrupt endpoint; `usb poll` then runs clean
   (idle NAKs park and re-arm, no controller wedge). High-speed qHs are
   untouched (MULT=0 there is proven on this ICH).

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

### USB (M2, real hardware / i5-2400)

- **The ICH9's EHCI DMA is 32-bit only; the v12 32-bit wire pool fixed
  the v8–v11 corruption.** Every queue structure and buffer the ICH
  walks is a 32-bit PA field, so a page above 4 GiB is fetched from the
  aliased low-word page. The general PMM scan (a page-index hint masked
  by the word mask — a scrambled start) hands out 0x1_xxxxxxxx pages as
  soon as its start wraps through the upper region. v9's "c1040000
  double-alloc" was exactly that: the hub's qH at 0x0_c1040000 and the
  ADATA's qTD at 0x1_c1040000 — two distinct pages the PMM never
  double-allocated, one wire address; the ICH walked the qH image as a
  qTD and DMA'd to the reinterpreted PAs, and the stray `.bss` writes
  were the downstream damage. The fix (`ke_pool_*` in kern/kehci.c):
  three below-4G pages, 128 B slots, one slot per qH (128 B), qTD
  (64 B) and report buffer — unique wire PAs, no aliasing possible.
  Freed slots are QUARANTINED until the next controller-reset thaw:
  the ICH's PA-keyed qH cache survives only an HCRESET. Verified on
  hardware (v12, 5 devices): every device's slot map unique,
  contiguous, below 4G; zero REWRITE/ARM-ALIAS/alias evidence. The box
  has ~811K free pages below 4G (`kpmm_free32_count` at USB init) —
  the old "15 free pages" note was a misread of the scrambled
  general-scan ORDER (15 below-4G pages in a row, then a jump to
  0x1_01040000), not a budget.
- **The ICH9's EHCI register map is the SPARSE 0.95 layout**, not the
  packed 1.0 map Linux's headers imply: USBCMD 0x00, USBSTS 0x04,
  CMDCFG 0x08, USBFN 0x0C, PERIODIC 0x14, ASYNC 0x18, CONFIGFLAG 0x40,
  PORTSC 0x44+4p (Linux's packed map is ASYNC 0x14 / PERIODIC 0x18 /
  ports 0x24+4p — wrong for this hardware, proven empirically on
  ICH9+QEMU). The ALIST register (0x18) is written by the ICH itself —
  it exposes the walker's position; no software write site can produce
  its values.
- **`EPCAP_MULT1` is bit 30 (0x40000000) in Velox**, not the spec/
  Linux bit 15 (0x00020000). Splits work regardless (the ICH derives
  the split decision from the epchar speed field and accepts bit 30);
  `EPCAP_PORT` is 1-based (`EPCAP_PORT(port + 1)`).
- **Two soft HSEs per boot are pre-existing and self-contained.** v10
  and v12 both show identical pairs: an HSE latches on a child
  device's FIRST transfer doorbell (v12: the G403, then the ADATA;
  v10: the keyboard), sts 0x8029/0x802d (ASS|IAA|HSE|Err|NAK, no
  FL-underrun), with the ring dump entirely valid (unique pool slots,
  overlays repaired) → an ICH reposition-walk fault of unknown
  mechanism. The transfer completes anyway (probe rc=0), later
  doorbells are fine, enumeration completes. Two ICH soft-HSE
  behaviours: the HSE bit self-clears with no W1C (no recovery write
  ever runs on this path), and PSE is dropped by the fault and never
  re-armed — the final state is periodic walker OFF (no
  keyboard/mouse input after enumeration). PSE re-arm is a known gap;
  hot-plug will need it.
- **The KB216 STALLs two device-side requests, deterministically, on
  every boot.** iProduct (string index 2) STALLs, so the product name
  falls back to the VID/PID table ("Dell KB216 Wired Keyboard"); and
  HID SET_LED (0x09) STALLs, so `usb led` cannot write the LEDs — the
  KB216 does not implement that class request. Both are device firmware
  behaviour, not a driver or TT fault: the control path itself is proven
  by class GET_REPORT (input report, wValue 0x0100) returning rc=0
  hands-off from a fresh boot. (GET_REPORT with wValue 0 — report type
  0, invalid — also STALLs; the request type and wValue must both be
  well-formed.) QEMU's virtual EHCI devices (0627:0001) are the mirror
  image — they STALL string 0 itself and a STALLed SETUP can wedge the
  control pipe — so the KB216's direct-0x0409 iProduct path is
  device-specific and the gate's devices keep widx0-first.
- **The hub's TT wedges on any STALLed split control transfer** and
  stays wedged until cleared. The `kusb_ctrl` wrapper heals this
  clear-first (Clear_TT_Buffer on the hub for the control EP0 and the
  interrupt EP1, both directions, then CLEAR_FEATURE(ENDPOINT_HALT) on
  the interrupt EP) and retries the transfer once. The heal is what lets
  the iProduct STALL and the SET_LED STALL leave a usable TT instead of
  poisoning every later transfer of that device.
- **Zero-byte split-IN completions are normal ICH behaviour.** An idle
  keyboard behind the hub produces ~1–2 zero-byte interrupt completions
  per second under `usb poll` (19–30 during an ltest P1 window); the
  report buffer is all zeros. Real key-press data was verified at
  the board 2026-12-17: physical taps under `usb poll 30` decoded
  to 53 named `key:`/`key up:` pairs and 103 mouse `dx/dy/dz`
  deltas (wheel notches included), zero error lines — see the
  M2.3b note, the fresh-boot input fix below, and Hot-plug (M2.3c).
- **An HSE recovery can lose hub children until reboot.** When a
  controller HSEs, `kusb_scan` frees the controller's devices and
  re-enumerates; the root hub comes back, but a device behind it (the
  keyboard) is not always re-found — its port's pull-up re-asserts
  after the reset, later than the rescan's port check. The device then
  shows as gone (`usb` lists fewer devices, `usb led` reports "no
  keyboard") until a reboot re-enumerates it. This is why a
  diagnostic that can trigger an HSE (an unscheduled `usb` rescan, or
  `usb ltest`) can consume a boot's device state; a physical power
  cycle is never needed — `reboot tf` (which lands in the preloader,
  then needs the `bootk serial` kernel stream) or a full power cycle
  restores it.
- **Disconnect teardown quarantines the pool slots (hot-plug
  milestone, 2026-12-17); the pool was sized for it (2026-12-17/18
  churn soak).** The old `usb` scan released an unplugged
  device's slot WITHOUT its queue-head slots, leaking them until a
  controller-reset thaw (and leaving the qH linked in the periodic
  ring - a walk of a dead qH is how the ICH raises HSE). `kehp_teardown`
  now does the full job: (first, the re-plug-attach HSE fix - a
  port reset of the now-empty hub port + a bounded qTD wait, see
  the hot-plug detach bullet) periodic-ring removal +
  `ke_periodic_rebuild` (PSE stop when the ring empties),
  async-list removal, then `ke_pool_free` of all five wire slots
  (cqh/cqtd/iqh/iqtd/rpt) - QUARANTINED, not handed back: the ICH's
  PA-keyed cache may still write back into them, and `ke_pool_thaw`
  at the next controller reset is what actually releases them. A
  hub takes its children with it (recursion before the slot
  memset). The churn soak (2026-12-17/18, three sessions, ~45 fast
  unplug/re-plug cycles) sized the accounting: every teardown
  quarantines 5 slots that ONLY a controller reset thaws, and a
  failed attach attempt past `dev_alloc` burns its 5 - with the
  old 3-page pool (96 slots) that exhausted at ~13-14 fast cycles
  (the 2026-12-17 stress session had never hit it because its two
  HSEs did controller resets that thawed the pool by accident).
  The pool is now 16 pages = 512 slots (~97 churn cycles per boot;
  64 KB of the 3.19 GB low RAM), the poller PARKS a
  pool-exhausted port instead of retrying 1/s (one "pool exhausted
  - port parked" per physical re-plug, silent otherwise - verified
  through a 12 s hands-off window), and a manual `usb` spends the
  shared 4/boot recovery budget on the controller reset that thaws
  the pool and re-enumerates the parked port ("pool exhausted -
  reclaiming via controller reset" - board-verified: full 5-device
  topology back).
- **The "kb216 EP1 is HALTed after a port reset" premise is REFUTED;
  the kb216 ignores endpoint-recipient feature requests.** Fresh boot:
  `usb ptest s` reads `GET_STAT EP1 rc=0 st=0000 (halted 0)`. The `f`
  witness (SET_FEATURE halt, then GET_STAT, then CLEAR_FEATURE, then
  GET_STAT) shows the SET_FEATURE never sets the halt bit — both
  GET_STAT readbacks are 0 — so the kb216's PS/2-bridge firmware
  ignores endpoint-recipient SET/CLEAR_FEATURE entirely (the same
  firmware that STALLs iProduct and SET_LED). The old code's "clear
  EP1 halt" paths (the speculative clear at enumeration, the on-error
  clear) treated a disease this device does not have.
- **Every control transfer ending on a zero-length status IN behind
  this hub's TT fails with a 0x42 writeback.** `usb ptest t`/`f`
  (2026-12-17): CLEAR_FEATURE EP1 (spec rt 0x01 AND legacy rt 0x02),
  SET_FEATURE, even a malformed request (rt 0x03/req 0x00) — all
  return tok `80000142` (complete-split posted, HALT, no IOC, no error
  bits) on BOTH the kbd and the mouse, with the SETUP stage ACKing
  clean. GET_DESCRIPTOR and the 2-byte GET_STAT (IN data stage)
  complete on the same TT seconds before and after. The TT drops the
  behind-hub status ZLP — the survivable form of the fix5-era
  "complete-split posted with error" werr. Driver corollary: halt
  state is READ with GET_STAT (the one behind-hub IN that reliably
  completes), never inferred from a clear's rc.
- **The FIRST periodic split IN after every PSE start misfires — and
  the old error path turned that misfire into permanent starvation
  (fixed 2026-12-17).** The first IN after a schedule (re)start fails,
  non-deterministically per boot: kbd xacterr (`80000108`) or
  0x42-halt (`00080182`); the mouse's first walk dberrs and sits
  ACTIVE (`00080188`); every IN after the misfire delivers (18/18
  across poll windows) — the HC/TT split pipeline warms up over the
  first frame. The old code escalated on the FIRST failure: the EP1
  halt clear (a request the TT 0x42s, above), the failed clear set
  `tt_suspect`, and the device starved forever — with its EP1
  provably not halted. The fix, one variable per step: (1) a warmup
  window (`KUSB_INTR_WARMUP 4`) — failures inside it are plain
  in-place re-arms, no control traffic into the TT; past it one
  targeted clear per episode runs; (2) the clear's OUTCOME is
  verified by GET_STAT readback (`ke_ep_halted`) instead of the
  clear's rc — not halted → no suspect, still halted → suspect;
  (3) the doorbell IAA cap 100 ms → 500 ms: the ack for a walk that
  NAK-storms a split transfer regularly takes >100 ms on this ICH,
  and the old bound + `hse_seen` set was a false alarm every time
  that ALSO masked the genuine HSE transition check. One
  tried-and-wrong variant to remember: retiring the mouse's page on
  the stale qH-overlay dberr mirror loops forever — every re-join is
  a full PSE restart, so the first-frame misfire re-fires on the
  fresh page, burning a quarantined pool pair per round.
- **Proven on the board (2026-12-17): fresh boot → `usb poll 5`
  delivers 10 kbd idle reports with the first xacterr absorbed
  silently; a 10 s soak is 22/22 kbd reports, zero error lines; the
  mouse qTD sits hot in NAK-retry (rc=-2 — the mouse reports only on
  motion, move it under `usb poll` to see data). The QEMU gate is
  green 54/54 on the fixed production path. `usb ptest` is the
  diagnostic suite that root-caused this (see the kernel shell
  table): `pre`/`poff`/`pjoin` state and schedule control,
  `a`/`b`/`b2` request legs, `t` the request-shape token tour,
  `s`/`g`/`f` the EP1 halt witness, `m` the mouse dump, `c` a clean
  poll.

 ### Hot-plug (M2.3c, real hardware / i5-2400)

 A device plugged or unplugged at any time is detected, enumerated, or
 torn down automatically - no manual `usb` rescan. (2026-12-17.)

 The detector is `kusb_hp_poll`, called from the `kshell_run` idle
 loop at ~1 Hz (`ktime_us()` throttled). Shell context is the only
 context the USB stack is safe in (single-threaded, shared control
 pages, bounded spin waits), and the shell loop is the kernel's
 "between work" state - `kcon_getc` is non-blocking, so the loop
 spins idle and the poller runs there. Consequence: detection is
 deferred across a long-running command (there is no scheduler yet -
 M3); a plug that lands mid-`usb poll` is seen when the command
 returns. The poller does NOT auto-arm the tick (the tick stays
 opt-in; the gate's tick phase runs both lapic and icw handoffs, and
 an auto-arm would double-deliver).

 Detection model, per port:

 - **Root ports** are PORTSC MMIO (no wire traffic): the poller acts
   only when the connect-status change bit (CSC) is set, verifies the
   current connect state against the device table, and W1C-acks the
   change with the RWC mask after acting (or dropping a bounce).
   HCRESET clears the latches, so a boot with devices already present
   is quiet - the first `usb` scan still does the initial
   enumeration, exactly as before.
 - **Hub ports** are one GetPortStatus per port per second. On this
   board every physical connector sits behind the internal
   rate-matching hubs (the root ports only ever see the hubs
   themselves), so the hub path is where real plugs land. The
   response's change word latches any connect change, but per USB
   2.0 11.24.2.7.2 it is cleared ONLY by
   ClearPortFeature(C_PORT_CONNECTION) or a hub reset - NOT by the
   GetPortStatus read - so after a port's first event the latch
   goes stale and the early-out filter stops filtering on it. The
   real gate is the state compare (connected vs the device
   table), which is self-stabilising: after an attach every later
   poll on that port is a no-op, and the same after a teardown. A
   change whose state is back to the old value (a sub-second
   bounce) is verified and dropped. The spec's
   ClearPortFeature ack is deliberately not issued (events are
   rare, and every such control 0x42s its status ZLP on this TT).
   Hubs come from the device table, so a hub is pollable only
   after it is enumerated. A device that stays connected but never
   enumerates is retried once per second and each failed attempt
   past `dev_alloc` burns its 5 pool slots (the pages stay
   allocated - the ICH's PA-keyed qH cache). The 2026-12-17/18
   churn soak proved the end state of that burn (a 3-page test
   pool ran out at ~14 fast cycles) and both ends are now
   handled: on a pool-exhausted attach failure the port is PARKED
   (one print, no 1/s retry storm - it retries on a real
   disconnect/connect edge), and a manual `usb` spends the shared
   4/boot budget on the controller reset that thaws the pool, so
   the parked port re-enumerates right after (see the pool bullet
   in Known limitations).

 On a verified change the two directions run the recipes the scan
 already proved:

 - **attach**: 200 ms debounce re-read (a real pull-up stays, a
   bounce drops), then the scan's own per-port recipe - root:
   `ke_port_up` (reset + power + PED) + `enumerate_dev`; hub:
   `kehub_port_attach`, the boot sweep's per-port body extracted
   verbatim (power + reset + enumerate, prints preserved), so a hot
   attach is byte-identical to a cold one. A device that enumerates
   as a hub gets its own ports swept (and polled) too.
 - **detach**: `kehp_teardown` - FIRST (2026-12-17/18, closes the
   re-plug-attach HSE, issue (a)): a port reset of the now-EMPTY
   hub port (the boot sweep's own `hub_port_reset` recipe,
   hub children only) kills the in-flight transfer on the wire,
   then a bounded `ke_qtd_wait` (500 ms) lets the device's
   interrupt qTD leave ACTIVE (`ke_qtd_park` on timeout). Only
   THEN the schedules change: periodic-ring removal +
   `ke_periodic_rebuild` (the spec-4.6 PSE stop when the ring
   empties), async-list removal if present, `ke_pool_free` of all
   five wire slots (cqh/cqtd/iqh/iqtd/rpt) QUARANTINED until the
   next controller-reset thaw (see the pool bullet below), slot
   zeroed; a hub takes its children with it (recursion before the
   memset). The ordering is the fix: the rebuild's full halt
   (USBCMD 0) used to land 4 ms after the unplug with the
   NAK-retrying split still in flight - the suspected HSE
   escalation. The rebuild now always sees a quiet port, exactly
   the state the boot sweep (same recipe, never HSE'd) runs.
   Board-verified over three churn sessions (~45 fast
   unplug/re-plug cycles, zero HSEs, zero parked qTDs).

 Protection rules: a LIVE device's port is never reset (port reset
 drops it to address 0 / unconfigured - this is what keeps the
 ADATA drive, the kbd and the mouse untouched by the poller and by
 any `usb` rescan); the teardown's port reset is the exception by
 construction - it runs on a port the poller just verified is
 EMPTY (the device it served is being torn down), which is exactly
 the state the attach recipe and the boot sweep run. And a change
 event with no state mismatch does nothing.

 **HSE auto-recovery** (same day - closes the "poller is blind
 after an HSE" gap the stress session exposed): a Host System Error
 takes the whole controller down (every port read after it is
 garbage), and the old poller deliberately skipped a halted
 controller - so the re-plug that HSE'd mid-attach sat undetected
 until a human typed `usb`. The poller now closes that: per
 controller, before its port loop, it checks the same condition a
 mid-sweep HSE leaves behind (`kehc_halted` - the latched HSE/HALT
 status bits - or `recover_pending`) and, once per episode, runs
 the proven recovery from the idle loop: `kusb_scan`'s bounded
 recover+rescan (`kehc_recover`'s controller reset + settle + the
 rescan), on the SAME boot-sticky budget manual scans use
 (4/controller, shared, `g_recovers`) so a still-flapping port
 cannot loop controller resets - when the budget is spent the
 poller parks with a one-time warning
 (`HSE - recovery budget spent (4/boot, shared with 'usb') -
 reboot`) and a manual `usb` or reboot is needed again. Print:
 `HSE - auto-recovery (poller)`. Real-hardware trigger for the full
 path: `usb hse [n] [addr]` - poisons the first live qH's
 next-qTD pointer with a bad PA and rings the doorbell; on the ICH
 the walker's qTD fetch master-aborts the bad pointer and the HSE
 latches (deterministic). The default is 0xF0000000,
 board-VERIFIED on this machine (2026-12-17): the preloader `map`
 puts the top of the low RAM at 0xC7B4B000 on this 16 GiB board,
 and the 3.75 GiB boundary sits UNMAPPED inside the 32-bit MMIO
 hole, so the fetch aborts (sts 0x9019/0x901d, HSE+HALT, on both
 controllers). It is a heuristic for THIS board's hole, not a proof
 for others - pass an explicit addr elsewhere and scan the hole.
 Misses observed here: 0xC7B50000 (the RAM-top sliver is owned)
 and 0x1 (the IVT is RAM - reads fine); the PCI-config window
 0xFFFE0000-0xFFFFFFFF is no hole either (a master read there
 decodes as a config access and returns data, no abort). A RAM
 address is the dangerous one: the fetch succeeds and hands the
 walker a garbage qTD (a random DMA, not an HSE) - the original
 0xDEADBEE0 default was exactly that on this board. The value must
 be EVEN (the walker's pointer-validity check is bit 0; an odd
 value is a LIST_END-like terminator and is skipped). QEMU 10.2.1
 can never latch an HSE that way: its EHCI `get_dwords` ignores
 the DMA read's return value, so a bad descriptor fetch silently
 zero-fills (verified in the 10.2.1 source - the only HSE raise in
 that build is a NULL address space). The gate therefore uses the
 synthetic twin `usb recover [n]`, which sets the same
 `recover_pending` condition and exercises the identical poller
 code.

 Verified: QEMU gate green (65-67 checks - the count varies with
the gate's bootk retry path; 67/67 on the 2026-12-18 shipping
binary) incl. a hot-plug phase (monitor
 `device_add usb-mouse` on a free root port -> debounce + reset +
 enumerate -> `usb` lists 3; `device_del` -> disconnect + teardown
 prints (the new port-reset line is skipped for root-direct
 devices) -> `usb` back to 2; QEMU emulates no hubs, so the hub
 path is board-only) and an HSE auto-recovery phase (`usb recover
 0` -> NO `usb` -> `HSE - auto-recovery (poller)` + `recover: done`
 + the poller's own rescan back to the 2-device baseline; the
 recovery takes ~17 s there - `kehc_recover`'s per-empty-root-port
 CONNECT polls - and the gate's quiet window is sized to beat
 that).
 Real board (2026-12-17): fresh boot quiet (no
 false hot-plug lines - HCRESET cleared both latch sets), a 120 s
 idle soak with the full poller live (root CSC + 14 hub INs/s)
 printed nothing, and `usb poll 10` still delivers the kbd idle
 reports with the first-frame misfire absorbed by the warmup window.
 Physical input was verified at the board under `usb poll 30`:
 53 named key press/release pairs (`key: a` ... `key up: y`) and
 103 mouse deltas (`dx/dy/dz`, wheel notches included) decoded from
 real hands, zero error lines in 184 raw interrupt reports.
 Physical plug/unplug was verified with the console captured
 (2026-12-17 stress session): the kbd was moved hubport4 -> 0 -> 1
 and the mouse unplugged/re-plugged on port5, all inside the
 poller's 1 s period. Every detach printed `disconnected -
 teardown` + `ring removed, 5 pool slots quarantined`; every
 attach ran debounce + hub reset + enumerate (`connected -
 enumerating` -> `port0.1: 413c:2113 ... kbd`). One first-attempt
 attach FAILED (a SET_CONFIGURATION werr immediately after the
 fresh port reset - the first-transfer-after-reset misfire family)
 and the poller's per-second state retry succeeded on the next
 cycle, exactly as designed. TWO HSEs occurred in the session,
 both with the same signature (IAA >500 ms, control stuck
 ACTIVE) and both tied to a re-plug's attach recipe (port reset
 + first control on a port that just saw an unplug): one during
 the rapid churn, one when the mouse was unplugged and re-plugged
 afterwards. The second one left the re-plug unattached until the
 next `usb` ran the proven HSE recovery (controller reset +
 rescan) - the poller then deliberately skipped a halted
 controller and had no self-recovery path; the HSE auto-recovery
 above closes exactly that gap (same day);
 after the recovery all 5 devices were back at the correct
 physical topology (kbd port1, mouse port5, ADATA port6) and key
 taps (d/g/h) plus a mouse click decoded clean. The ADATA port
 was never touched by any of it (live-device rule).

 HSE auto-recovery was board-verified the same day (2026-12-17)
 with the real trigger: a 32-bit hole scan first (the preloader
 `map` puts the top of the low RAM at 0xC7B4B000 on this 16 GiB
 board; the trigger gap is 0xF0000000, the unmapped 3.75 GiB
 boundary - 0xC7B50000 is owned, 0x1 is IVT RAM, and the
 0xFFFE0000+ PCI-config window returns data instead of aborting,
 which is why the default is board-specific and overridable).
 `usb hse 0` and `usb hse 1` each latched a real HSE (sts 0x9019 /
 0x901d: HSE+HALT) and the poller auto-recovered BOTH controllers
 with no `usb` typed: controller 1's full device set (kbd
 hubport1, mouse hubport5, ADATA hubport6) re-enumerated through
 the proven reset+rescan. Input decoded clean after the recovery
 (138 lines - keys with press/release, mouse deltas, wheel
 notches - zero error lines), a physical mouse unplug/replug on
 hubport5 ran the normal poller path hands-off (teardown ->
 debounce -> hub reset -> enumerate), and the budget guard was
 driven to 4/4: the 5th trigger printed the one-time
 "recovery budget spent" warning and parked the controller (the
 manual `usb` shares the budget and gives up too; a reboot
 resets it - the post-test deploy did exactly that).

 **Re-plug-attach HSE, fixed** (was open issue (a), closed
 2026-12-17/18): the stress session's two HSEs both followed a
 physical unplug whose port immediately ran the attach recipe -
 and the teardown that ran on the unplug was the escalator: it
 changed the schedules (the rebuild's full halt, USBCMD 0) with
 the yanked port's NAK-retrying split still in flight, past the
 4 ms spec-4.6 grace window. The boot sweep runs the SAME attach
 recipe on quiet ports and never HSEs, which is what pointed at
 the port state. The fix makes the teardown leave a quiet port
 behind, BEFORE any schedule change: a port reset of the now-empty
 hub port (the boot sweep's own `hub_port_reset` recipe) + a
 bounded 500 ms wait for the interrupt qTD to leave ACTIVE (park
 on timeout) - the driver already had both primitives, the
 teardown just wasn't using them. Board-verified over three churn
 sessions (~45 fast unplug/re-plug cycles, including the exact
 unplug-then-immediate-re-plug timing that HSE'd before): zero
 HSEs, zero auto-recoveries, every teardown printed its port
 reset, no qTD ever needed the park. The same soak exposed the
 pool-exhaustion corner (see the pool bullet in Known
 limitations) - now handled with the 16-page pool, the parked
 port, and the `usb` controller-reset reclaim.

 ### Tick (M2.4, real hardware / i5-2400)

 The preloader's `traps_ticks_enable()` was disabled for this board
 (live tick destabilised the PRE-ExitBootServices state: polled-serial
 corruption, gfx glitches, reset hangs — see Known limitations), and
 v0.7/v1.0 therefore ship interrupt-free. M2.4 moves the tick to the
 kernel side (the kernel owns the IDT, the 8259A, the 8254 and the
 LAPIC after ExitBootServices) and proves it on the real board. The
 investigation ran v12→v20 (2026-12-16/17); each version changed
 exactly one variable:

 - **The firmware leaves IRQ0 UNMASKED with a tick PENDING since
   boot.** Read-only snapshot at kernel start (reproducible,
   `tick: fw IMR` line): master IMR `m=0xfb` (only bit 0 clear —
   IRQ0 live), slave `s=0xff`, port 61 `0x2c`. The preloader's PIT
   is running at 1 kHz the whole time, so by the time the kernel
   does its first `sti` a tick has been waiting behind IF=0 for
   ~10 s. QEMU/OVMF by contrast leaves `m=0xff s=0xff` port61
   `0x30` — IRQ0 masked, no pending tick. Anything that "just
   works" under the gate and dies here is a firmware-state
   difference.
 - **v12 (full 8259A re-init, manual EOI, EOI from the ISR):
   triple-fault on the FIRST tick delivery**, after every 8259
   write in the shell context had completed ("tick: on" landed).
   The QEMU gate passed it 45/45. Note: the preloader's
   `traps_ticks_enable` is byte-identical to this ICW sequence and
   was NEVER run on this board — it was disabled for exactly this
   instability — so "the preloader's proven recipe" was a
   misread; it was never actually proven here.
 - **`tick selftest` isolated the IST path: 1000/1000 on the real
   board.** `int $0x20` self-interrupts (no 8259A involved)
   exercise the IDT gate, the TSS/IST1 stack switch, the stub
   unwind and the C handler — the v12 death is NOT the IST/TSS
   path (v13/v14/v15 boots all show 1000/1000).
 - **v13 (minimal handoff: no ICW writes, IMR bit only) died a
   controlled death: kexc #PF with `rip == cr2 == 0xcab753f8`,
   not-present** — the boot-pending tick arrived at the
   firmware's stale 8259 vector, not our gate. The 8259's vector
   base is UNREADABLE on this board (no I/O port exposes it), and
   `0xcab753f8` is a jump TARGET inside the firmware's dispatch,
   not an IDT offset — no IDT entry has it.
 - **The firmware's IDT holds a 16 B trampoline TABLE for
   0x21–0x7F** (`tick idtdump`/`tick tramp`): 95 contiguous slots
   at `0xcafe1228 + 16n`, each `50 53 b0 NN 48 bb ...` — push
   rax, push rbx, load ITS OWN vector into AL, mov rbx imm64,
   jump to a common dispatcher that selects the legacy handler by
   AL. Static discovery of the base vector N is impossible from
   the bytes (the handler is chosen inside the dispatcher) — and
   unnecessary:
 - **v16: arm `ktick_stub` on EVERY vector 0x20–0x7F at boot**
   (ktick_init loop; the lines are all masked per the IMR
   snapshot, the targets half-unmapped — overwriting is safe).
   Whatever base the firmware left, the first tick lands on OUR
   gate: v16 survived the first delivery (count 1) — but the
   count then FROZE (1 → 1 over 3.5 s). That is the signature of
   **manual-EOI mode**: the first delivery put IRQ0 in-service,
   the line is inhibited, and without an EOI nothing more is
   delivered. (QEMU auto-EOI would not show this — one more
   firmware-state difference.)
 - **v17 (EOI write from the ISR on every delivery):
   triple-fault** — the same signature as v12. The discriminating
   fact across v12/v17: 8259 writes from the SHELL context
   complete fine (the entire ICW sequence, the stale-in-service
   EOI line of the takeover), but the same EOI executed from
   inside the IRQ0 ISR kills the board. The preloader's "SMI/PIC
   virtualisation suspected" note is the standing suspect. Rule:
   **the tick ISR must never write the 8259.**
 - **v18 (full re-init into AUTO-EOI (ICW4 0x03), base 0x20,
   PIC-free ISR, no EOI write anywhere): triple-fault on the
   first delivery — like v12.** This is the decisive comparison:
   v12 and v18 differ in EOI mode (manual vs auto) and in ISR
   writes (yes vs none) — but both re-init the 8259 and both die
   on the first delivery after the re-init, while v16 (no re-init)
   survives delivery. So there are TWO independent fatal
   patterns on this board: an 8259 write from inside the IRQ0 ISR
   (v17; v12 also had it), and the first delivery after a full ICW
   re-init (v12, v18) — the re-init itself poisons delivery,
   whatever the EOI mode. The only proven-safe delivery state is
   the firmware's own ICW state (v16).
 - **v19 (the v16 handoff + a SHELL-LOOP EOI — `kshell_run` sends
   one non-specific EOI per counter advance): memory scribble +
   triple-fault.** The v19 status line captured the corruption
   first ("tick: on, 889682859 Hz, count -7736971209474317894" —
   the ktick globals overwritten with random garbage within ~50 ms
   of the first delivery), then the board died. This completes the
   8259 rule set: **an EOI while the line is in service is fatal
   from EVERY context** (ISR: v12/v17; shell: v19) — the
   SMI/PIC virtualisation (the preloader's note) fires on the I/O
   port write itself, and the SMI stack (TSS.RSP0) is independent
   of the caller, so no context or cli wrapping can fix it. With
   it: the 8259 can deliver **at most one tick per boot** on this
   board (delivery under the firmware's state is safe — v16 — but
   the manual-EOI in-service latch can never be cleared).
 - **v20: the ship handoff — the LAPIC timer, the 8259 bypassed
   entirely.** Periodic local-APIC timer, fixed delivery to vector
   0x30 (ktick_init arms ktick_stub on every vector 0x20–0x7f, so
   the gate is already there), EOI from the ISR by a zero-write to
   the DEDICATED EOI register — xAPIC MMIO offset 0x0B0 / x2APIC
   MSR 0x80B (NOT the SVR at 0x0F0: a zero-write there would clear
   the software-enable bit) — standard LAPIC usage, and a
   DIFFERENT surface from the virtualised 8259 I/O ports. The
   handoff masks the firmware's live IRQ0 (the PIT is still at
   1 kHz: an unmasked line would keep delivering and re-arm the
   fatal path) — legal only on a fresh line (the one-shot latch:
   once any 8259 handoff ran this boot, the in-service line cannot
   be proven clear, so the kernel refuses further handoffs until
   reboot). Register access is MODE-TRANSPARENT (lapic_rd/lapic_wr):
   the register layout is identical in xAPIC and x2APIC, only the
   surface differs — in x2APIC the register at xAPIC offset `off`
   is MSR 0x800 + (off >> 4) (the x2 space is compressed 4:1:
   SVR 0x0F0 → 0x80F, EOI 0x0B0 → 0x80B, Timer LVT 0x320 → 0x832).
   ktick_init probes the APIC base MSR (0x1B) and FOLLOWS the mode
   the firmware left. The bit order is the OPPOSITE of the
   intuitive one: **bit 10 = EXTD (x2APIC), bit 11 = EN (global
   enable)** — a swap of the two cost a session detour: the
   "x2APIC under the gate" forensics was a phantom, the "switch
   write" had been fine, the "enable write" #GP was actually
   setting EXTD while enabled (illegal), and the x2-register MSR
   #GPs were reads of x2-only MSRs while the CPU sat in xAPIC. In
   reality OVMF (gate AND this board) leaves the APIC ENABLED IN
   XAPIC all along (base 0xFEE00000, EN=1, EXTD=0), so the normal
   path writes no MSR at all: MMIO access, verify/set the SPIV
   software-enable (SVR bit 7). The x2APIC case is handled as a
   robustness fallback and is untestable under the gate (KVM #GPs
   the x2 register MSRs): there the base MSR is never written (an
   EN/EXTD combo write #GPs, SDM 10.12.5) and the SPIV
   software-enable is SVR bit 9 via MSR 0x80F. The boot print
   `tick: apic x2=<d> base=0x%llx enabled=<d>` (x2 adds
   "(msr access)") pins the end state (the gate and the deploy
   check it: enabled=1, base=0xfee00000). kmmu maps the
   0xFEE00000 window unconditionally (the architectural xAPIC
   base, fixed on every xAPIC-mode CPU; the UEFI memory map calls
   it Reserved, not MMIO — without the mapping the timer's MMIO
   access would #PF). The timer clock is assumed 100 MHz (the
   tick/soak rate tolerance 0.4×–2.5× covers 40–250 MHz; TSC
   calibration is the follow-up). `tick <hz> lapic` is this
   handoff; bare `tick <hz>`
   (minimal: the v16 one-shot 8259 state), `tick <hz> icw` (the
   full re-init — the only QEMU-safe 8259 handoff: OVMF leaves the
   base unset, so the gate pins it; fatal on this board) and
   `tick <hz> vec N` are A/B diagnostics. `tick selftest` is safe
   with a live tick (the ISR's only device write is the LAPIC EOI).
 - **The two QEMU root causes that blocked the v20 verification —
   both in the stub, both found via the parked-guest forensic
   dumps read through the QEMU monitor (`xp`/`info registers`
   while the guest sits in the kexc park loop):** (1) the stub
   IRETs into the interrupted context but only saved RBP — it used
   RDI itself and the C handler clobbers RAX/RCX/RDX/RSI/R8–R11;
   a tick landing between a scratch load and its use mangled
   shell state (console bytes, line assembly, wild .bss stores).
   Fixed by saving all nine SysV caller-saved GPRs around the C
   call. (2) The unwind epilogue restored RSP from RBP with the
   wrong offset (`lea -16(%rbp)` where the frame top sits at
   RBP − 88 — rbp push + nine scratch + err + vec = 12 qwords
   below the entry RSP): the ten pops then walked UP through the
   CPU's interrupt frame into the TSS, and the iretq popped TSS
   bytes as the return frame (RIP 0x533010<<32, CS 0) — a
   reproducible #GP(0) at the stub's own iretq with fault RSP
   0x533030 (TSS+0x20); one IST-delivered tick is enough, no
   nesting. The 100 Hz 8259 gate tick (v19) rarely hit (1) at its
   rate and passed the gate; (2) arrived with the (1) fix itself
   and the LAPIC tick (~1–3 kHz emulated under the gate) hit it on
   the first delivery.
 - **The result (2026-12-17): the tick is proven on the real board
   via the LAPIC.** After the v20 deploy, `tick 100 lapic` was
   accepted and the FIRST real LAPIC delivery landed clean (no
   triple-fault, no reboot — the board's 8259/SMI virtualisation
   does not reach the LAPIC MMIO surface). Counter rate: 346/347
   (99.7%) over the 3 s tick-phase window, and 59975/60111 (99.8%
   of 100 Hz) across the full 10-minute user-approved soak — the
   100 MHz bus-clock assumption is essentially exact on this board
   (TSC calibration remains the follow-up). The 600 s soak window
   was serial-silent: no kexc dump, no HSE, no panic, no watchdog
   text. With IF=1 the full USB scan enumerated all 5 devices
   (both interrupt endpoints live) both with the tick ON and after
   the clean `tick off` (IRQ0 masked, IF cleared). The real-
   hardware tick milestone is done: PIT/8259 exhausted on this
   board (v12–v19), the ship path is the LAPIC timer.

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
  - [x] M2.1 — kernel foundation: own page tables (identity, CR3
    switch), bitmap PMM from the handoff memmap, GOP framebuffer text
    console (handoff v2 colour masks), kernel printf, serial shell,
    PCI enumeration; QEMU gate 14/14 incl. screendump-verified colour
    bars; preloader smoke gate re-run 24/24 (2026-12-13)
  - [x] M2.2 — AHCI kernel driver (port of src/ahci.c: polling, DMA
    reads/writes, IDENTIFY, engine-reset quirk), PCI BAR sweep in the
    page tables (every assigned memory BAR mapped uncached), GPT
    partition scan, `disk`/`lba`/`wtest` shell commands; QEMU gate
    21/21 incl. a write/read/verify round-trip on the raw data
    partition (2026-12-13)
  - [x] M2.3 — EHCI + USB HID keyboard/mouse (+ cursor): polled EHCI
     (async schedule, no interrupts), control-transfer engine, HID boot
     protocol decode, framebuffer cursor; QEMU gate 36/36 incl.
     monitor-injected key/mouse events and a screendump-verified
     cursor (2026-12-13); real-hardware enumeration on the i5-2400
     after the ring-the-async-chain HSE fix (2026-12-14)
  - [x] M2.3b — real-hardware split IN pipeline + hands-off control path
      (i5-2400, 2026-12-16): the low/full-speed interrupt-IN qH runs
      through the ICH's EHI TT split schedule — ltest shows 19–30
      keyboard reports with the qTD completing and re-arming, no key
      press required. The control path is self-healing from a fresh
      boot: a STALLed behind-hub control transfer wedges the hub TT, so
      the `kusb_ctrl` wrapper clears the TT buffers (Clear_TT_Buffer,
      control EP0 + interrupt EP1, both directions) then re-clears the
      endpoint halt, and retries once. Class GET_REPORT (input report,
      wValue 0x0100) returns rc=0 hands-off from boot. SET_LED is a
      device-side STALL on the KB216 (it does not implement HID
      SET_LED), so the control path is proven by GET_REPORT instead.
      See Known limitations (USB) for the deterministic iProduct STALL,
      the zero-byte split-IN completions, and the HSE-recovery rescan
      gap (2026-12-16). The fresh-boot input regression found on top of
      that (the first split IN after a PSE start misfires, and the old
      error path turned it into permanent starvation) was root-caused
      with `usb ptest` and fixed + board-proven 2026-12-17 (warmup
      window + GET_STATUS-verified clear) — see Known limitations (USB).
  - [x] M2.3c — hot-plug (2026-12-17, hardened 2026-12-17/18):
    a 1 Hz poller in the shell idle loop watches every port -
    root ports via PORTSC CSC, hub ports via GetPortStatus change
    latches (this board's physical connectors all sit behind the
    internal rate-matching hubs) - attach = 200 ms debounce + the
    scan's own reset/enumerate recipe, detach = `kehp_teardown`
    (EMPTY-port reset + bounded qTD wait FIRST, then periodic-ring
    removal + PSE stop when empty + 5 pool slots quarantined +
    slot release, a hub takes its children). Live devices are
    never reset. HSE auto-recovery in the poller (shared 4/boot
    budget with `usb`); pool sized for churn (16 pages/512 slots)
    with a parked-port end state + the `usb` controller-reset
    reclaim. Gate green (65-67 checks) incl. the monitor
    device_add/del hot-plug phase; board: quiet fresh boot + 120 s
    silent idle soak; physical input proven under `usb poll 30`
    (53 named key press/release pairs + 103 mouse dy/dz deltas
    from real hands); physical plug/unplug board-proven under
    console capture (stress session + three 2026-12-17/18 churn
    soaks: ~45 fast unplug/re-plug cycles, zero HSEs after the
    re-plug-attach fix, pool-exhaustion corner exercised on a
    3-page test build - parked port silent, `usb` reclaimed all 5
    devices - and the 16-page build clean through 20+ cycles).
    See Hot-plug (M2.3c) in Known limitations.
  - [ ] M2.4 — xHCI on the same USB core
  - [ ] M2.5 — USB mass storage (BOT)
  - [ ] M2.6 — integration + real-hardware kernel run (serial delivery;
    the USB stick is a frozen backup boot, contents off-limits)
  - [ ] M3 — own drivers (NVMe, ...), scheduler
