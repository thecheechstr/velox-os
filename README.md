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
  since v0.3 an exact PIT tick clock layered on top of it
- **Reset** — `ResetSystem()`

The whole OS is ~4100 lines of C and assembly, zero dependencies.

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

| command  | description                                  |
|----------|----------------------------------------------|
| `help`   | list commands                                |
| `about`  | CPU, firmware, console information           |
| `mem`    | memory manager + heap statistics             |
| `map`    | firmware conventional memory regions         |
| `uptime` | time since boot (PIT ticks + TSC)            |
| `time`   | TSC frequency and calibration status         |
| `clear`  | clear the output window                      |
| `echo`   | print text                                   |
| `bench`  | memset/memcpy/ALU throughput test            |
| `keys`   | show last raw key codes (scan/unicode)       |
| `traps`  | IDT/GDT ownership and PIT tick status        |
| `mm`     | paging state: CR3, image, higher-half window |
| `fault`  | trigger a CPU exception (ud2/div/gp/null/ro) |
| `reset`  | warm reboot via UEFI ResetSystem             |
| `halt`   | stop the CPU                                 |

Line editing: arrows, home/end, backspace, delete, up/down history,
tab completion, escape clears the line.

## Architecture

```
src/
  uefi.h      self-contained UEFI definitions (verified vs EDK2)
  main.c      efi_main: bring-up order + title bar
  console.c   shared window model + backend dispatch
  txtcon.c    console backend: UEFI Simple Text Output
  gfx.c       console backend: GOP framebuffer + 8x16 font
  serial.h    serial (16550 UART) console API
  serial.c    serial backend + polled UART driver
  font.h      generated bitmap font (tools/gen_font.py)
  input.c     keyboard ring buffer on Simple Text Input (+ serial RX)
  shell.c     line editor + commands
  mem.c       physical memory manager (bitmap over UEFI memory map)
  kmalloc.c   kernel heap (arena, first-fit, coalescing)
  mm.h        paging API (mm_init, mm_enter_highhalf, accessors)
  mm.c        virtual memory: page-table copy + higher-half window
  cpu.c       CPUID identification
  time.c      TSC timing, calibrated via firmware timer event
  traps.c     IDT/GDT ownership, exception diagnostics, PIT ticks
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
  silence. Vector 0x20 is Velox's tick clock: the PIT is programmed for
  ~1000 Hz and every tick timestamps the TSC, which fills in the
  sub-millisecond fraction; `uptime` combines the exact tick count with
  that fraction. A firmware handler at 0x20 is detected but bypassed -
  chaining left OVMF's handler running under our table/PIT ownership,
  and it was observed to fault (spurious #GP in firmware code) after
  minutes of idling; firmware timer services are not needed at runtime
  (v0.1 ran with no interrupts at all), so owning the vector and the
  counter outright is the reliable choice. Under OVMF the master PIC
  still arrives with IRQ0 masked (IMR 0xff): `traps` reports the mask
  state and a live tick check, and the clock falls back to pure TSC
  when ticks are silent. Unmasking the PIC at boot was observed to
  trip a spurious exception under OVMF; fixing the handoff mask
  remains open.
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

## Roadmap

- [x] v0.1 — UEFI app: console GUI, shell, PMM, heap, CPUID, TSC
- [x] v0.2 — GOP framebuffer text renderer (graphical console)
- [x] v0.3 — IDT/GDT ownership, exception diagnostics, PIT tick clock
- [x] v0.4 — virtual memory (paging), higher-half kernel
- [x] v0.5 — serial console (16550 UART): headless console + display tap
- [ ] v0.6 — storage: AHCI/NVMe read support
- [ ] v1.0  — ExitBootServices transition, own drivers, own scheduler

## Consoles

Velox picks its console at boot, in this order:

- **gfx** (preferred): the firmware's Graphics Output Protocol
  framebuffer, rendered with an embedded 8x16 bitmap font
  (`src/font.h`, generated by `tools/gen_font.py` from DejaVu Sans
  Mono). On the test VM this is 160x50 cells on a 1280x800 framebuffer.
  Pixel formats RGBX, BGRX and arbitrary bitmask layouts are supported.
- **serial** (headless): when there is no framebuffer but a real
  16550/16450 UART answers at COM1/COM2, the UART becomes the whole
  console — clean streaming text plus interactive input, at 115200 8N1.
  This replaces the raw firmware ConOut stream a `-vga none` machine
  would otherwise produce, and adds the input side that stream lacks
  (there, ConIn stays on the keyboard).
- **text** (fallback): the UEFI Simple Text Output protocol, used when
  there is neither a framebuffer nor a UART.

When a UART sits *beside* a display console (gfx or text) it is not the
backend but a **tap**: committed output lines are mirrored to it, typed
characters are echoed back, and characters typed on a serial terminal
are fed into the shell alongside the keyboard. So a graphical machine
is also reachable over a serial cable, with no doubling. The UART is
polled (no interrupts), and a UART that stops accepting writes disables
itself rather than hanging the kernel.

The shared window model (line buffering, wrapping, scrolling) lives in
`src/console.c`; backends only paint rows (`src/txtcon.c`, `src/gfx.c`,
`src/serial.c`). `about` reports which backend is active and whether a
serial port is present as a console or a tap.