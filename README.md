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

The whole OS is ~7,700 lines of C and assembly, zero dependencies.
v0.6 adds read-only storage: an AHCI driver, GPT/MBR partition scans
and a FAT16/32 reader, surfaced as the `disk`, `ls` and `cat` shell
commands — validated on real hardware against a 1 TB GPT disk.
v0.7 adds dedicated IST stacks for every trap, a firmware-watchdog
crash-recovery net, GOP mode-switch validation, FAT12, volume
selection, IDENTIFY DEVICE, and serial hot-load (`flash`/`flashdisk`):
a new image can be received over the serial cable and run from RAM —
or written to the boot ESP — without touching the machine physically
(host side: `sendfile.py` / `flashdisk-send.py` in the repo root).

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
| `fault`     | trigger a CPU exception (ud2/div/gp/null/ro)         |
| `gfxmode`   | list GOP modes / switch to mode n                    |
| `disk`      | disks, partitions and FAT volumes                    |
| `ls [d:p] [path]` | list a directory of a FAT volume (default: first) |
| `cat [d:p] <path>` | print a file from a FAT volume (default: first) |
| `flash`     | receive an image over serial and run it (RAM-only)   |
| `flashdisk` | receive, write to the boot ESP, then run it          |
| `reset`     | warm reboot via UEFI ResetSystem                     |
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

What is still *not* in v0.7: disk writes (the ESP is only written by
the `flashdisk` debug aid, through the firmware's FAT protocol) and
NVMe.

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
  ahci.c      AHCI driver: polling, DMA reads only
  disk.c      disk registry, GPT/MBR scans, FAT mount probes
  fat.c       FAT16/32 reader (LFN, case-insensitive paths)
  xfer.c      serial file transfer + flash/flashdisk hot-load
  cpu.c       CPUID identification
  time.c      TSC timing, calibrated via firmware timer event
  traps.c     IDT/GDT ownership, IST stacks, exception diagnostics,
              PIT tick handoff (present, disabled in this build)
  stubs.S     exception/IRQ0 assembly stubs (frame -> C handoff)
  printf.c    freestanding formatted output
  string.c    freestanding string/memory routines
  panic.c     fatal-error handler
tools/
  gen_font.py generates src/font.h from a TrueType font (PIL)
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
- **Storage I/O (v0.6).** Every DMA buffer comes from the page
  allocator (physically contiguous, identity-mapped); static/.bss
  buffers are CPU-only scratch and never touch the bus. Reads are
  probe-first: a volume is only trusted after a real read succeeds,
  because an empty or missing disk must look empty, not corrupt.
  `cat` streams through a 128 KiB bounce buffer with a 1 MiB cap so a
  huge or binary file can never flood the console or the stack.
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
  firmware happened to leave on. Pixel formats RGBX, BGRX and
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
- **Read-only**: no disk writes; the ESP is only written by the
  `flashdisk` debug aid (through the firmware's FAT protocol). Note
  that `flashdisk` writes *every* firmware-visible volume holding
  `\EFI\BOOT\BOOTX64.EFI` — including USB sticks, which Velox's own
  disk layer cannot see (the firmware's FS enumeration does). On
  2026-12-12 this persisted the RC to both the disk ESP and the
  USB stick, replacing the v0.6 stick contents.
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

## Roadmap

- [x] v0.1 — UEFI app: console GUI, shell, PMM, heap, CPUID, TSC
- [x] v0.2 — GOP framebuffer text renderer (graphical console)
- [x] v0.3 — IDT/GDT ownership, exception diagnostics, PIT tick clock
- [x] v0.4 — virtual memory (paging), higher-half kernel
- [x] v0.5 — serial console (16550 UART): headless console + display tap
- [x] v0.6 — storage: AHCI + GPT/MBR + FAT16/32 reader (`disk`/`ls`/`cat`)
- [x] v0.7 — IST stacks, firmware watchdog, gfx mode validation, FAT12, volume selection, IDENTIFY, serial hot-load; PIC handoff implemented, tick disabled on real boards (see Known limitations)
- [ ] v1.0  — ExitBootServices transition, own drivers, own scheduler
