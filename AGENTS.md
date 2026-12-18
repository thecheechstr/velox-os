# Project instructions

- there is an actual computer at /dev/ttyS4.
- the computer at /dev/ttyS4 tries boot at HDD and falls back to USB boot.
- do not modify the USB contents, they are a backup boot.
- the harddrive at /dev/ttyS4 is to be used for all testing that has passed the qemu test portion from now on.
- PPM files can be converted to .png with ffmpeg and viewed.
- usb and ahci drivers do not need to meet the minimal requirements, more support is better.
- all changes are documented.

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
- M2 kernel gate: `python3 /tmp/opencode/m23-gate.py` (superset of
  m22-gate: adds `-device usb-ehci` + usb-kbd/usb-mouse, enumerates via
  the `usb` shell command, injects sendkey/mouse_move/mouse_button
  through the monitor during `usb poll`, screendump-verifies the cursor,
  hot-plug phase (device_add/device_del usb-mouse on port2), HSE
  auto-recovery phase (`usb recover 0`, NO `usb` - the poller must
  recover; ~17 s, sized quiet window), and ends with the `exc 6`
  kexc diagnostic check - which parks the machine, so it must be
  the last one).
  QEMU + OVMF, `bootk serial` streams kernel.bin, checks the shell and
  verifies `fb bars` through a QEMU-monitor `screendump`. KVM does not log
  guest exceptions; for exception-level debugging run the gate with
  `QEMU_ACCEL=tcg QEMU_CPU=qemu64 QEMU_D=int,page` (`-cpu host`
  requires KVM, so TCG needs an explicit model).
- binary size fluctuates under `-O2` between otherwise-identical
  content (67320 -> 67848 -> 68920 ...); verify content by `strings`,
  not by file size.
- Tick on this board (v20, settled v12->v20; the 8259 route is
  EXHAUSTED and the ship path is the LAPIC timer - see the v20
  paragraph below): the 8259 has TWO independent fatal patterns -
  (1) an 8259 write from INSIDE the IRQ0 ISR triple-faults the
  board (v12 manual-EOI and v17, both EOI-from-ISR), and (2) the
  FIRST DELIVERY after a full ICW re-init triple-faults it (v12
  manual and v18 auto-EOI, which differ in EOI mode and ISR
  writes - the re-init itself poisons delivery).
  Shell-context 8259 writes, incl. the whole ICW sequence, complete
  fine in all of them (v12/v18 write phases landed before the
  deaths). The firmware leaves IRQ0 UNMASKED (reproducible snapshot
  `tick: fw IMR m=0xfb s=0xff port61=0x2c`) with the PIT already at
  1 kHz from preloader boot - a tick is PENDING since boot and the
  first `sti` delivers it; its EOI mode is MANUAL (v16: count
  froze at 1 without an EOI). The 8259 vector base is UNREADABLE,
  and the firmware's IDT holds a 16 B trampoline TABLE for
  0x21-0x7F at 0xcafe1228+16n (v13's #PF target 0xcab753f8 is a
  jump target inside the dispatch, not an IDT offset - N is not
  statically decodable). v19 (v16 handoff + SHELL-LOOP EOI)
  completed the 8259 rule set: an in-service EOI scribbles memory
  + triple-faults from EVERY context (ISR v12/v17, shell v19) -
  the SMI/PIC virtualisation fires on the port write itself. v20
  (SHIP): the 8259 is bypassed entirely - the tick is the LAPIC
  timer (`tick <hz> lapic`): periodic, vector 0x30 (ktick_init
  arms ktick_stub on 0x20-0x7f, any base lands on our gate), EOI
  = zero-write to the DEDICATED EOI register (xAPIC MMIO 0x0B0 /
  x2APIC MSR 0x80B - NOT the SVR 0x0F0: a zero there clears the
  software-enable bit). lapic_rd/lapic_wr is mode-transparent
  (x2APIC reg = MSR 0x800+(off>>4), 4:1 compression). APIC base
  MSR 0x1B bits: 10=EXTD (x2APIC), 11=EN - the OPPOSITE of the
  intuitive order (swapping them was the v20 session detour: the
  "x2APIC under the gate" forensics was a phantom). OVMF (gate
  AND this board) leaves it ENABLED IN XAPIC (x2=0, base
  0xFEE00000), so the normal path writes NO MSR - verify/set
  SPIV bit 7 (SVR 0x0F0) only; in x2 it is SVR bit 9 via MSR
  0x80F and the base MSR is NEVER written (an EN/EXTD combo
  write #GPs, SDM 10.12.5). Boot print `tick: apic x2=<d>
  base=0x%llx enabled=<d>` (x2 adds "(msr access)"); the gate
  and real-deploy.py check enabled=1 + base=0xfee00000. The
  one-shot 8259 latch (g_8259_live) stands: after ANY 8259
  handoff, no further handoffs this boot - reboot first. The
  gate pins `tick 100 lapic` (check = "delivers repeatedly" -
  the emulated timer runs at the CPU clock, not 100 Hz guest
  time) AND `tick 100 icw` (OVMF leaves the 8259 base unset -
  without the re-init IRQ0 arrives at vector 0 there; fatal on
  this board, QEMU-only). `tick selftest` (1000/1000 proven)
  isolates the IST path and is safe with a live tick.
  PROVEN ON THE BOARD (2026-12-17): `tick 100 lapic` delivered the
  first real LAPIC tick clean (the 8259/SMI virtualisation does not
  reach the LAPIC MMIO); rate 99.7-99.8% of 100 Hz over the 3 s
  window and the 10-min soak (100 MHz bus-clock assumption exact),
  600 s soak serial-silent (no kexc/HSE/panic), USB coexistence
  IF=1 enumerates all 5 devices with tick on and off.
- ktick_stub (kexcasm.S) is the ONLY stub that IRETs into the
  interrupted context: it must save ALL nine SysV caller-saved
  GPRs (rax rcx rdx rsi rdi r8-r11) around the C call, and the
  unwind constants must be recomputed from the push list (the
  frame top sits at RBP - (1 + 9 + 2) * 8 = RBP - 88; a v20
  `lea -16(%rbp)` walked the pops up through the CPU interrupt
  frame into the TSS and the iretq popped TSS bytes as the
  return frame - RIP 0x533010<<32, CS 0 -> #GP(0) at the stub's
  own iretq, fault RSP = TSS+0x20; one IST-delivered tick, no
  nesting). Exception stubs park (no IRET) - no save needed.
- m23-gate.log is the RAW serial tee (the gate's Link log) = the
  forensic source for guest console output. Guest UART TX
  (kser.c) drops chars after a bounded spin when the far end
  backpressures the THR, and the QEMU unix-socket chardev backs
  up within a few hundred unread bytes: any multi-hundred-byte
  burst printed while the reader sleeps is PARTIALLY LOST - use
  the Ticker drainer, and never judge a print from a quiet loop.
- QEMU is launched with -no-reboot: a guest triple fault / reset
  EXITS the QEMU process - the serial socket dies mid-run
  (BrokenPipeError in the gate's keepalive) and the log ends
  abruptly. A silent early exit = the guest triple-faulted; look
  for the last console line, not for a QEMU error.
- Parked-guest forensics (kexc park loop = cli;hlt): read stable
  state through the QEMU monitor - `xp /NxF 0xADDR` (F is one
  char: x/w/l = 8/16/32-bit; there is NO q or 64-bit form - pair
  two l's; lines are 16-digit zero-padded addr: 0xNNNNNNNN ... in
  address order) and `info registers` (prints IDT/GDT/TR/CR3 -
  the IDT base there settles "which table is loaded" instantly).
  The kernel is flat + identity-mapped (VA == PA in the RAM
  blocks), so kernel.elf symbol addresses are xp addresses.
- `reboot tf` is a safe self-reboot: it lands in the PRELOADER shell
  (the "Velox OS 0.7 - UEFI x86-64 kernel" banner is the preloader,
  `src/shell.c:1027`, not the kernel). Booting the kernel from there
  needs the `bootk serial` stream; `real-deploy.py` handles both states
  (kernel shell -> `reboot tf`; preloader -> straight to the stream).
- Split-IN input on the i5-2400 (fixed 2026-12-17, board-proven):
  the FIRST periodic split IN after every PSE start misfires
  (xacterr `80000108` / 0x42-halt `00080182` / dberr-stuck-ACTIVE
  `00080188` — variant per boot); every IN after it delivers. Fix:
  warmup window (KUSB_INTR_WARMUP 4 — failures in-window are in-place
  re-arms, NO control traffic into the TT); past it the EP1 clear
  runs and its outcome is verified by GET_STATUS readback
  (ke_ep_halted), never by the clear's rc. EP1 is NOT halted on a
  fresh boot (`ptest s`: st=0000) — the old "kb216 EP1 STALLs after
  a port reset" premise is REFUTED, and the kb216 IGNORES
  endpoint-recipient SET/CLEAR_FEATURE (`ptest f`: GET_STAT stays 0
  after a SET_FEATURE halt). 0x42 rule: EVERY control ending on a
  zero-length status IN behind this TT 0x42s (tok 80000142, no IOC,
  no error bits; SETUP ACKs) — the 2-byte GET_STAT IN is the one
  behind-hub IN that completes. NEVER retire a periodic qH page on a
  stale qH-overlay error mirror: a fresh re-join is a full PSE
  restart, the first-frame misfire re-fires forever, and a
  quarantined pool pair burns per round (tried, wrong). Doorbell IAA
  cap is 500 ms (the NAK-storm ack is >100 ms slow; the old 100 ms
  bound + hse_seen set was a false alarm that MASKED real HSE).
  `usb ptest <step>` (pre|poff|a|b|b2|t|s|g|m|f|pjoin|c) is the
  split-pipeline diagnostic suite on the behind-hub kbd (`t` = the
  request-shape token tour incl. the mouse; `f` = the SET/CLR-FEATURE
  halt witness; `m` = mouse dump + 5 poll rounds).
- Hot-plug (M2.3c, 2026-12-17, hardened 2026-12-17/18: gate
  green 65-67 + board churn-soak-clean, ~45 fast cycles, zero
  HSEs; re-plug-attach HSE issue (a) and the pool-exhaustion
  corner CLOSED - see the tail of this entry): the 1 Hz poller
  (`kusb_hp_poll`) lives in the `kshell_run` IDLE loop
  (`ktime_us()` throttled) - shell context is the only context the
  USB stack is safe in (single-threaded, shared control pages,
  bounded spins), and detection is DEFERRED across any running
  command (no scheduler yet - M3). Do not move it to a tick ISR
  (the tick stays opt-in; the gate's tick phase runs BOTH lapic and
  icw handoffs - an auto-arm would double-deliver). Detection model:
  root ports = PORTSC CSC bit (W1C-ack via PORT_RWC after acting),
  hub ports = one GetPortStatus per port per second (a quiet hub
  costs its port count, 6+8 here, in small INs/s). HUB change bits
  are NOT cleared by the GetPortStatus read - per USB 2.0
  11.24.2.7.2 only ClearPortFeature(C_PORT_CONNECTION) or a hub
  reset clears them - so the latch goes stale after a port's first
  event and the chg filter stops filtering there; that is by
  design, the real gate is the state compare (conn vs live), which
  is self-stabilising (post-attach: conn+live => no-op;
  post-teardown: !conn+!live => no-op). The ClearPortFeature ack is
  deliberately NOT issued (events are rare; every such control
  0x42s its status ZLP on this TT). Known limitation: a device that
  stays connected but never enumerates retries 1/s and burns 5 pool
  slots per failed attempt (none on this board; symptoms =
  "connected - enumerating" spam then pool exhaustion). EVERY physical connector on this board sits behind
  the internal rate-matching hubs - the root path alone can never
  see a real plug (the root ports only see the hubs). Attach =
  200 ms debounce re-read, then the scan's own recipe (root:
  ke_port_up + enumerate_dev; hub: `kehub_port_attach` = the boot
  sweep's per-port body extracted verbatim, so hot == cold
  byte-identical, prints preserved). Detach = `kehp_teardown`:
  periodic-ring removal + ke_periodic_rebuild (PSE stop when the
  ring empties), async removal if present, ke_pool_free of all 5
  wire slots QUARANTINED until the next controller-reset thaw, slot
  zeroed; a hub takes its children (recursion before the memset).
  A LIVE device's port is NEVER reset (port reset drops it to
  address 0 / unconfigured - this is what protects the ADATA
  port6, kbd and mouse from poller and rescan alike). HCRESET
  clears both latch sets, so a fresh boot is QUIET - no false
  hot-plug, and the first `usb` still does the initial enumeration
  (verified on the board: clean boot, 120 s idle soak silent with
  the full poller live, `usb poll 10` still delivering). QEMU's
  usb-ehci PORTSC layout (bit0=connect, 1=CSC, 2=PED, 8=reset,
  12=power, RWC mask 0x2a) IS the driver's PORT_* defines, proven
  on this ICH9 - the EHCI spec's layout differs; do NOT "fix" the
  defines. Gate hot-plug phase (after tick, before the `exc 6`
  kexc check which parks - keep it last): monitor
  `device_add usb-mouse,id=hp-m0,bus=ehci0.0` (kbd/mouse hold
  ehci0 ports 0/1, the hot-plug lands on port2) -> pump ~10 s ->
  `usb` lists 3x 0627:0001 -> `device_del hp-m0` -> teardown prints
  -> `usb` back to 2. QEMU emulates no hubs: the hub path is
  real-machine-only. Physical INPUT is board-proven (2026-12-17):
  `usb poll 30` with real hands decoded 53 named key press/release
  pairs + 103 mouse dy/dz deltas (wheel notches too), zero error
  lines in 184 raw interrupt reports. Physical PLUG/UNPLUG is
  board-proven with console capture (same-day stress session):
  kbd moved hubport4->0->1, mouse unplugged/re-plugged on port5,
  all inside the 1 s poll period - every detach printed
  `disconnected - teardown` + `ring removed, 5 pool slots
  quarantined`; every attach ran debounce + hub reset + enumerate.
  Two board-only findings from that session: (1) the FIRST attach
  attempt after a fresh port reset can fail (SET_CONFIGURATION
  werr tok 00080242, qtd 00080280 stuck ACTIVE, IAA >500 ms -
  the first-transfer-after-reset misfire family); the poller's
  per-second STATE retry (the latch is stale, the state compare
  still says conn+!live) re-runs the full recipe next cycle and
  succeeds - the retry design is load-bearing, not defensive.
  (2) TWO HSEs in the session, both with the identical signature
  (IAA-slow >500 ms x2 + ctrl-timeout qtd 00080280 stuck ACTIVE)
  and both tied to a physical RE-PLUG's attach recipe (port reset
  + immediate control traffic on a port that just saw an unplug
  with a NAK-retrying qTD parked ACTIVE on it): one during the
  rapid churn, one when the user unplugged+re-plugged the mouse
  after the stress test. The mouse re-plug's attach never
  completed: the HSE took the controller down mid-attach, and the
  poller SKIPS a halted controller (kehc_halted) - by design, but
  it then stays blind forever, so the re-plug was never detected
  ("mouse doesn't detect"). The next `usb` (or `usb poll`) caught
  the latched HSE, ran the proven controller-reset + rescan
  recovery, and the mouse came back; post-recovery input decoded
  clean (key d/g/h, mouse L click) and the first-frame misfire
  re-fired on the fresh PSE start (80000108/00080182) with the
  warmup window absorbing it, as always. ADATA port6 was never
  touched by any event (live-device rule held through the whole
  stress session). HSE AUTO-RECOVERY (same day - was open issue
  (b), now CLOSED): the poller was BLIND after an HSE until a
  manual `usb`. Now kusb_hp_poll checks, per controller, BEFORE
  the port loop: kehc_halted(ci) || c->recover_pending, and once
  per episode (the hp_halted latch) prints "HSE - auto-recovery
  (poller)" and runs kusb_scan - the SAME bounded recover+rescan
  `usb` runs (kehc_recover + ke_ctrl_free_devs, budget
  g_recovers[ci] boot-sticky 4, SHARED with manual scans) from
  the idle loop (shell context = the only safe USB context). A
  still-flapping port then consumes the shared budget and parks
  with a one-time "HSE - recovery budget spent (4/boot, shared
  with 'usb') - reboot" (board-verified: after exhaustion the
  MANUAL `usb` also gives up - the scan sees the budget spent and
  breaks - a reboot is the only recovery; the device slots stay
  in_use, so the list still shows the stale devices).
  Triggers: `usb hse [n] [addr]` = the REAL HSE (poison the first
  live qH's next-qTD with a bad PA - default 0xF0000000, must be
  EVEN: the walker's pointer-validity check is bit 0, an odd value
  is a LIST_END-like terminator and is skipped - and ring the
  doorbell; the ICH master-aborts the fetch: deterministic).
  QEMU 10.2.1 CANNOT latch an HSE from a bad fetch: its EHCI
  get_dwords IGNORES the dma_memory_read return (verified in the
  10.2.1 source - the only HSE raises are the `!ehci->as`
  guards), so the poisoned qTD zero-fills and the trigger "misses"
  there by design; the gate uses `usb recover [n]`
  (kusb_force_recover) which sets recover_pending = the same
  condition the poller checks, same poller code. Gate phase 7f:
  `usb recover 0` -> NO `usb` -> "HSE - auto-recovery (poller)" +
  "recover: done" + the poller's rescan back to 2 devices;
  kehc_recover takes ~17 s on the gate (per-empty-root-port
  CONNECT polls: 2.5 s + fallback 150 ms + 1.5 s, x 4 empty
  ports) - the gate's quiet window must beat that. BOARD-VERIFIED
  (2026-12-17): the 32-bit hole scan (preloader `map`: top of the
  low RAM 0xC7B4B000 on this 16 GiB board, hole to 0xFFFFFFFF)
  found the trigger gap at 0xF0000000 (the 3.75 GiB boundary,
  unmapped) - misses: 0xC7B50000 (the RAM-top sliver is owned),
  0x1 (the IVT is RAM, reads fine), the PCI-config window
  0xFFFE0000+ (a master read decodes as a config access and
  RETURNS DATA, no abort); a RAM address (the old 0xDEADBEE0
  default = 3.48 GiB, inside this board's RAM) is DANGEROUS - the
  fetch succeeds and hands the walker a garbage qTD (a random
  DMA, not an HSE). `usb hse 0` / `usb hse 1` with the default:
  HSE latched (sts 0x9019/0x901d, HSE+HALT) and the poller
  auto-recovered BOTH controllers with NO `usb` - controller 1's
  full set (kbd hubport1, mouse hubport5, ADATA hubport6)
  re-enumerated; input decoded clean after recovery (138 lines,
  zero errors); a physical mouse unplug/replug ran the normal
  poller path (teardown + debounce + hub reset + enumerate); the
  budget was driven to 4/4 with the one-time warning on the 5th
  trigger (controller left down until the reboot). RE-PLUG-ATTACH
  HSE - open issue (a), CLOSED (2026-12-17/18): root cause = the
  unplug's teardown ran the schedule change (ke_periodic_rebuild's
  spec-4.6 FULL HALT, USBCMD 0) with the yanked port's split still
  in flight - the rebuild's grace window is 4 ms, a NAK-retrying
  split lives far longer, and the halt mid-split is the suspected
  escalation (both observed HSEs followed an unplug whose port then
  ran the attach recipe; the boot sweep runs the same recipe on
  QUIET ports and never HSEs). Fix in kehp_teardown, BEFORE any
  schedule change: (1) a port reset of the now-EMPTY hub port (the
  boot sweep's own hub_port_reset recipe, d->port+1, hub children
  only - the root-direct/QEMU path is unchanged) to clear the
  hub's port state machine and error the split cleanly; (2) a
  bounded ke_qtd_wait (500 ms) for the device's interrupt qTD to
  leave ACTIVE, ke_qtd_park on timeout (the driver already had both
  primitives - the teardown just wasn't using them).
  BOARD-VERIFIED: three churn sessions, ~45 fast unplug/re-plug
  cycles total - ZERO HSEs, zero auto-recoveries; every teardown
  printed the new "hub reset pN ... post st=0100" and no qTD ever
  needed the park (all died promptly after the reset); every sts
  read clean (0x800f, no HSE/HALT). POOL EXHAUSTION (surfaced BY
  the (a) fix, 2026-12-17/18): with no more HSE-driven controller
  resets, the churn hit the limitation the old stress session had
  never seen - the HSEs had been thawing the pool BY ACCIDENT.
  Every teardown quarantines its 5 slots (the ICH's PA-keyed qH
  cache survives only HCRESET: ke_pool_free quarantines,
  ke_pool_thaw releases, and a MANUAL `usb` on a RUNNING
  controller does NOT reset/thaw - kusb_scan only recovers when
  halted/recover_pending) and a failed attach attempt past
  dev_alloc burns its 5 too (enumerate_dev's fail: keeps the
  pages), so 3 pages/96 slots died at ~13-14 fast cycles: a
  connected device then can never enumerate, and the old poller
  retried 1/s forever ("connected - enumerating" + "no DMA pages"
  spam). Fixed in three parts: (1) KE_POOL_PGS 3 -> 16 (512 slots
  = ~97 churn cycles/boot; 64 KB of the 3.19 GB low RAM); (2) the
  poller PARKS the port on a pool-exhausted attach (kehub_port_
  attach returns 3 via g_c[ci].pool_exhausted, set in enumerate_
  dev's dev_alloc failure; hub->hp_poolblock bit, cleared by a
  real !conn status read or a thaw - the 1/s storm is gone, one
  "pool exhausted - port parked" per PHYSICAL re-plug); (3) a
  manual `usb` sees pool_exhausted and spends the SHARED 4/boot
  budget on the controller reset that thaws (kehc_recover),
  rescanning with the reclaimed pool ("pool exhausted -
  reclaiming via controller reset"). BOARD-VERIFIED (3-page test
  build): ~14 churn cycles exhausted the pool, the port parked and
  STAYED SILENT through a 12 s hands-off window (mouse plugged in,
  zero retry lines), and the post-churn `usb` reclaimed (pass 1)
  with all 5 devices back at the correct topology; the 16-page
  build then soaked 20+ cycles with no exhaustion, no HSE, 5
  devices clean. M2.3c hot-plug has NO remaining open issues.
