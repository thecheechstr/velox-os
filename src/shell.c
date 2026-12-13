/*
 * Velox OS - interactive shell.
 *
 * Line editor with history and command completion on top of the
 * input ring buffer. Commands are a flat table; unknown commands
 * report an error instead of doing nothing.
 */
#include "shell.h"
#include "console.h"
#include "input.h"
#include "serial.h"
#include "printf.h"
#include "string.h"
#include "mem.h"
#include "kmalloc.h"
#include "cpu.h"
#include "time.h"
#include "traps.h"
#include "mm.h"
#include "uefi.h"
#include "xfer.h"
#include "bootk.h"
#include "disk.h"
#include "gpt.h"
#include "wipe.h"
#include "format.h"
#include "fat.h"
#include "ahci.h"

#define LINE_MAX_CMD 200
#define HIST_MAX     16
#define HIST_LEN     128

static char  line[LINE_MAX_CMD + 1];
static UINTN line_len;
static UINTN line_pos;

static char  hist[HIST_MAX][HIST_LEN];
static int   hist_count;
static int   hist_sel;      /* 0 = current line, 1..n = history */
static char  hist_saved[LINE_MAX_CMD + 1];

/* ------------------------------------------------------------------ */
static void hist_push(const char *s)
{
    UINTN n;

    if (!s[0])
        return;
    /* do not store the same command twice in a row */
    if (hist_count > 0 && !velox_strcmp(hist[hist_count - 1], s))
        return;
    if (hist_count == HIST_MAX) {
        for (int i = 1; i < HIST_MAX; i++)
            velox_memcpy(hist[i - 1], hist[i], HIST_LEN);
        hist_count--;
    }
    n = velox_strnlen(s, HIST_LEN - 1);
    velox_memcpy(hist[hist_count], s, n);
    hist[hist_count][n] = '\0';
    hist_count++;
    hist_sel = 0;
}

static void hist_recall(int sel)
{
    const char *s;

    if (sel == 0) {
        s = hist_saved;
    } else if (sel <= hist_count) {
        s = hist[hist_count - sel];
    } else {
        return;
    }
    line_len = velox_strnlen(s, LINE_MAX_CMD);
    velox_memcpy(line, s, line_len);
    line[line_len] = '\0';
    line_pos = line_len;
    hist_sel = sel;
}

static void line_insert(char c)
{
    if (line_len >= LINE_MAX_CMD)
        return;
    if (line_pos < line_len)
        velox_memmove(line + line_pos + 1, line + line_pos,
                      line_len - line_pos);
    line[line_pos] = c;
    line_len++;
    line_pos++;
}

static void line_bs(void)
{
    if (line_pos == 0)
        return;
    velox_memmove(line + line_pos - 1, line + line_pos,
                  line_len - line_pos);
    line_len--;
    line_pos--;
}

static void line_del(void)
{
    if (line_pos >= line_len)
        return;
    velox_memmove(line + line_pos, line + line_pos + 1,
                  line_len - line_pos - 1);
    line_len--;
}

static void line_redraw(void)
{
    console_input_set(line, line_len, line_pos, 1);
}

/* line_pos/line_len are plain .bss state. Intermittent memory/read
 * instability (observed under QEMU/TCG; does not reproduce under KVM)
 * can corrupt kernel state and these two words are not exempt. The
 * shell logic itself always maintains line_pos <= line_len, so a
 * violation means foreign damage: clamp and log, never hang. Left
 * unchecked, line_pos > line_len underflows the sync loop below into
 * ~2^64 '\b' emissions, and an oversized line_len smashes the ENTER
 * branch's cmd buffer. */
static void line_validate(const char *where)
{
    if (line_len > LINE_MAX_CMD) {
        cprintf_attr(ATTR_ERR, "[shell] DIAG %s: line_len=%llu clamped\n",
                     where, (unsigned long long)line_len);
        line_len = LINE_MAX_CMD;
    }
    if (line_pos > line_len) {
        cprintf_attr(ATTR_ERR, "[shell] DIAG %s: line_pos=%llu clamped"
                     " (was > line_len=%llu)\n",
                     where, (unsigned long long)line_pos,
                     (unsigned long long)line_len);
        line_pos = line_len;
    }
}

/* Mirror the input line to a serial terminal. Recall, completion and
 * cursor moves produce no per-character echo, so redraw the whole
 * line: carriage return, erase to end of line, rewrite the text, then
 * step the cursor back to line_pos with backspaces (plain ANSI -
 * every terminal understands it). */
static void line_serial_sync(void)
{
    if (!serial_present())
        return;
    line_validate("sync");
    line[line_len] = '\0';
    serial_write("\r\033[K");
    if (line_len)
        serial_write(line);
    for (UINTN i = line_len - line_pos; i > 0; i--)
        serial_putc('\b');
}

/* ------------------------------------------------------------------ */
/* commands                                                            */
/* ------------------------------------------------------------------ */
static const char *cmd_names[] = {
    "help", "about", "mem", "map", "uptime", "time", "clear", "echo",
    "bench", "keys", "traps", "mm", "fault", "gfxmode",
    "disk", "fdisk", "wipe", "format", "ls", "cat", "flash", "flashdisk",
    "bootk", "putk", "reset", "halt",
};
#define NCMDS ((int)(sizeof(cmd_names) / sizeof(cmd_names[0])))

static void cmd_help(void)
{
    cprintf_attr(ATTR_SYS, "Velox OS commands:\n");
    cprintf("  help            this list\n");
    cprintf("  about           CPU, firmware and system information\n");
    cprintf("  mem             memory manager and heap statistics\n");
    cprintf("  map             firmware conventional memory regions\n");
    cprintf("  uptime          time since boot\n");
    cprintf("  time            TSC frequency and calibration status\n");
    cprintf("  clear           clear the output window\n");
    cprintf("  echo <text>     print text\n");
    cprintf("  gfxmode [n]     list GOP modes / switch to mode n\n");
    cprintf("  disk            disks, partitions and FAT volumes\n");
    cprintf("  fdisk [disk]    write a GPT: 512 MiB ESP + raw data (DESTRUCTIVE)\n");
    cprintf("  wipe [disk]     zero-fill the whole disk, verified (DESTRUCTIVE)\n");
    cprintf("  format [disk]   FAT32-format the ESP region + boot placeholder\n");
    cprintf("  ls [d:p] [path] list a directory (d:p = disk:part)\n");
    cprintf("  cat [d:p] <path> print a file (d:p = disk:part)\n");
    cprintf("  flash           receive an image over serial and run it\n");
    cprintf("  flashdisk       receive, write to the boot ESP, then run\n");
    cprintf("  bootk           hand off to /KERNEL.BIN (one-way)\n");
    cprintf("  bootk serial    receive a kernel over serial, hand off\n");
    cprintf("  putk            receive a kernel image, save it to ESPs\n");
    cprintf("  bench           memory and ALU throughput test\n");
    cprintf("  keys            show last raw key codes (scan/unicode)\n");
    cprintf("  traps           IDT/GDT ownership and PIT tick status\n");
    cprintf("  mm              page tables and higher-half layout\n");
    cprintf("  fault <kind>    CPU exception test (ud2|div|gp|ro)\n");
    cprintf("  reset           warm reboot via UEFI ResetSystem\n");
    cprintf("  halt            stop the CPU (power cycle to restart)\n");
}

static void utf16asc(char *dst, UINTN dsize, const CHAR16 *src)
{
    UINTN i = 0;

    if (!src) {
        dst[0] = '\0';
        return;
    }
    while (src[i] && i + 1 < dsize) {
        UINTN c = src[i];
        dst[i] = (c >= 32 && c < 127) ? (char)c : '?';
        i++;
    }
    dst[i] = '\0';
}

static void cmd_about(void)
{
    char feats[128];
    char fw[64];

    cpu_feature_string(feats, sizeof(feats));
    utf16asc(fw, sizeof(fw), gST->FirmwareVendor);

    cprintf_attr(ATTR_SYS, "Velox OS 0.7 (UEFI x86-64)\n");
    cprintf("  firmware  %s (rev %08x)\n", fw, gST->FirmwareRevision);
    cprintf("  cpu       %s\n", g_cpu.brand[0] ? g_cpu.brand : "(unknown)");
    cprintf("  vendor    %s\n", g_cpu.vendor);
    cprintf("  family    %u model %u stepping %u (ext %u/%u)\n",
            g_cpu.family, g_cpu.model, g_cpu.stepping,
            g_cpu.ext_family, g_cpu.ext_model);
    cprintf("  features  %s\n", feats);
    if (console_pix_w())
        cprintf("  console   %dx%d cells, %dx%d GOP framebuffer (%s)\n",
                console_cols(), console_rows(),
                console_pix_w(), console_pix_h(), console_backend());
    else
        cprintf("  console   %dx%d text cells (%s)\n",
                console_cols(), console_rows(), console_backend());
    if (serial_present())
        cprintf("  serial    %s 115200 8N1 (%s)\n", serial_port(),
                velox_strcmp(console_backend(), "serial") == 0
                    ? "console" : "tap");
    else
        cprintf("  serial    none detected\n");
    if (traps_active())
        cprintf("  traps     IDT/GDT owned, TSC timebase (tick off)\n");
    cprintf("  mm        page tables owned (%s)\n",
            mm_hole() == 1 ? "higher-half + NULL guard"
                           : "higher-half");
}

static void cmd_mem(void)
{
    cprintf_attr(ATTR_SYS, "memory:\n");
    cprintf("  ram total      %u MiB (%llu bytes reported by firmware)\n",
            (UINT32)(mem_total_ram() >> 20),
            (unsigned long long)mem_total_ram());
    cprintf("  ram managed    %u MiB (bitmap window, first 8 GiB)\n",
            (UINT32)(mem_managed_bytes() >> 20));
    cprintf("  pages free     %llu of %llu (%u MiB free)\n",
            (unsigned long long)mem_free_pages(),
            (unsigned long long)(mem_free_pages() + mem_used_pages()),
            (UINT32)(mem_free_pages() * PAGE_SIZE >> 20));
    cprintf("  heap           %llu bytes total, %llu in use, %u blocks\n",
            (unsigned long long)kmalloc_total(),
            (unsigned long long)kmalloc_used(),
            kmalloc_blocks());
}

static void cmd_map(void)
{
    UINTN n = mem_region_count();

    cprintf_attr(ATTR_SYS, "conventional memory regions (PMM window):\n");
    for (UINTN i = 0; i < n; i++) {
        UINT64 p, v, np;
        mem_region(i, &p, &v, &np);
        cprintf("  [%2u] phys %016llx  virt %016llx  %6llu pages (%u MiB)\n",
                (UINT32)i, (unsigned long long)p, (unsigned long long)v,
                (unsigned long long)np, (UINT32)(np * PAGE_SIZE >> 20));
    }
}

static void cmd_uptime(void)
{
    UINT64 us = time_us();
    UINT32 h, m, s;

    time_hms(us / 1000, &h, &m, &s);
    us %= 1000000;
    cprintf_attr(ATTR_SYS, "up %02u:%02u:%02u.%06u (%s)\n",
            h, m, s, (UINT32)us,
            traps_active() && traps_ticks()
                ? "PIT ticks + TSC"
                : "TSC ticks since calibration");
}

static void cmd_time(void)
{
    cprintf_attr(ATTR_SYS, "tsc: %u MHz", (UINT32)(time_hz() / 1000000));
    if (time_calibrated())
        cprintf(" (calibration windows %u..%u MHz)\n",
                (UINT32)(time_hz_min() / 1000000),
                (UINT32)(time_hz_max() / 1000000));
    else
        cprintf(" (nominal fallback, calibration failed)\n");
}

static void cmd_echo(const char *arg)
{
    cprintf("%s\n", arg);
}

static void cmd_gfxmode(const char *arg)
{
    extern int gfx_mode_count(void);
    extern int gfx_mode_current(void);
    extern int gfx_mode_get(int, int *, int *, int *, int *);
    extern int gfx_mode_set(int);

    int n = gfx_mode_count();
    if (n <= 0) {
        cprintf_attr(ATTR_ERR, "gfxmode: no graphics output modes\n");
        return;
    }

    if (arg && *arg) {
        int idx = 0;
        for (int i = 0; arg[i]; i++) {
            if (arg[i] < '0' || arg[i] > '9') {
                cprintf_attr(ATTR_ERR, "gfxmode: bad mode number\n");
                return;
            }
            idx = idx * 10 + (arg[i] - '0');
        }
        if (idx >= n) {
            cprintf_attr(ATTR_ERR, "gfxmode: mode %d out of range (0..%d)\n",
                         idx, n - 1);
            return;
        }
        int rc = gfx_mode_set(idx);
        if (rc == -2)
            return;         /* framebuffer rejected: gfx_mode_set has
                             * already said why and reverted */
        if (rc != 0) {
            cprintf_attr(ATTR_ERR, "gfxmode: SetMode(%d) failed\n", idx);
            return;
        }
        cprintf("gfxmode: now in mode %d\n", idx);
        return;
    }

    {
        int cur = gfx_mode_current();
        cprintf("gfxmode: %d modes (* = current)\n", n);
        for (int i = 0; i < n; i++) {
            int h = 0, v = 0, f = 0, s = 0;
            if (gfx_mode_get(i, &h, &v, &f, &s) != 0)
                continue;
            cprintf("  %c%2d: %4dx%-4d fmt %d scan %d\n",
                    i == cur ? '*' : ' ', i, h, v, f, s);
        }
    }
}

static void cmd_keys(void)
{
    UINT32 log[8];
    UINTN  n = input_keylog(8, log);

    cprintf_attr(ATTR_SYS, "key log (newest first), drops=%llu:\n",
            (unsigned long long)input_drops());
    for (UINTN i = 0; i < n; i++)
        cprintf("  scan=%04x unicode=%04x\n",
                (UINT32)(log[i] >> 16), (UINT32)(log[i] & 0xFFFF));
}

static UINT8 velox_inb(UINT16 port)
{
    UINT8 v;
    __asm__ volatile ("inb %1, %0" : "=a" (v) : "d" (port));
    return v;
}

static void cmd_traps(void)
{
    UINT64 chk;

    cprintf_attr(ATTR_SYS, "traps:\n");
    if (!traps_active()) {
        cprintf("  not active\n");
        return;
    }
    cprintf("  idt/gdt     owned (firmware tables copied; %d exception"
            " vectors + IRQ0 overlaid)\n", traps_fw_vectors());
    cprintf("  irq0        %s\n",
            traps_irq0_fw_present()
                ? "firmware handler present; bypassed"
                : "no firmware handler; Velox owns vector 0x20");
    cprintf("  pit         1000.15 Hz (divisor 1193, programmed by Velox)\n");
    cprintf("  ticks       %llu\n", (unsigned long long)traps_ticks());
    {
        UINT8  imr = velox_inb(0x21);          /* master PIC mask */
        UINT64 k0  = traps_ticks();
        UINT64 t0  = velox_rdtsc();

        cprintf("  pic imr     %02x%s\n", (UINT32)imr,
                (imr & 1) ? "  (IRQ0 MASKED)" : "");
        while (velox_rdtsc() - t0 < time_hz() / 10)
            ;                                   /* 100 ms of TSC */
        chk = traps_ticks() - k0;
        cprintf("  tick chk    %llu ticks / 100 ms\n",
                (unsigned long long)chk);
    }
    if (traps_ticks() && chk) {
        UINT64 dt = velox_rdtsc() - traps_tsc_base();
        if (dt) {
            UINT64 hz = ((unsigned long long)traps_ticks() * time_hz()) / dt;
            cprintf("  measured    %llu Hz (ticks vs TSC at %u MHz)\n",
                    (unsigned long long)hz,
                    (UINT32)(time_hz() / 1000000));
        }
    } else {
        cprintf("  WARNING     IRQ0 silent - no PIT ticks seen\n");
    }
}

static void cmd_mm(void)
{
    cprintf_attr(ATTR_SYS, "mm:\n");
    cprintf("  cr3         %016llx (firmware PML4 copy, patched)\n",
            (unsigned long long)mm_cr3());
    cprintf("  image       %016llx .. +%llx (%s)\n",
            (unsigned long long)mm_image_base(),
            (unsigned long long)mm_image_size(),
            mm_text_ro() ? "text read-only in high alias"
                         : "text NOT protected");
    cprintf("  higher-half %016llx (delta %016llx)\n",
            (unsigned long long)mm_high_base(),
            (unsigned long long)mm_high_delta());
    cprintf("  low 2 MiB   %s\n",
            mm_hole() == 2 ? "unmapped by firmware"
                           : "mapped (firmware needs it; no NULL guard)");
}

static void cmd_fault(const char *arg)
{
    if (!arg || !*arg) {
        cprintf_attr(ATTR_ERR, "usage: fault <ud2|div|gp|null|ro>\n");
        return;
    }
    if (!velox_strcmp(arg, "ud2")) {
        cprintf("triggering invalid opcode (#UD)...\n");
        __asm__ volatile ("ud2");
    } else if (!velox_strcmp(arg, "div")) {
        UINT64 z = 0;
        cprintf("triggering divide error (#DE)...\n");
        __asm__ volatile ("xorl %%edx, %%edx\n\tdivq %[z]" :: [z] "r" (z));
    } else if (!velox_strcmp(arg, "gp")) {
        cprintf("triggering general protection (#GP)...\n");
        __asm__ volatile ("movabsq $0xdeadbeefdeadbeef, %%rax\n\t"
                          "call *%%rax" ::: "rax");
    } else if (!velox_strcmp(arg, "null")) {
        cprintf_attr(ATTR_ERR,
            "fault null: the NULL guard is disabled - low memory must "
            "stay mapped for firmware (see `mm`)\n");
        return;
    } else if (!velox_strcmp(arg, "ro")) {
        /* write through our own text: post-switch the symbol address
         * the compiler emits is the read-only higher-half alias */
        UINT64 *p = (UINT64 *)(UINTN)&cmd_fault;
        cprintf("triggering write to read-only text (#PF)...\n");
        *p = 0;
    } else {
        cprintf_attr(ATTR_ERR, "fault: unknown kind '%s' (ud2|div|gp|null|ro)\n", arg);
        return;
    }
    /* not reached: the exception panics the kernel */
    for (;;)
        __asm__ volatile ("hlt");
}

static void cmd_bench(void)
{
    static _Alignas(64) char a[1 << 20];
    static _Alignas(64) char b[1 << 20];
    const UINTN reps = 64;
    UINT64   t0, t1;
    UINT64   ms;

    cprintf_attr(ATTR_SYS, "bench (1 MiB buffers, %u reps):\n", (UINT32)reps);

    t0 = velox_rdtsc();
    for (UINTN i = 0; i < reps; i++)
        velox_memset(a, (int)i, sizeof(a));
    t1 = velox_rdtsc();
    ms = (t1 - t0) * 1000 / time_hz();
    cprintf("  memset  %3llu ms  -> %4u MiB/s\n",
            (unsigned long long)ms,
            ms ? (UINT32)((reps * 1ull) * 1000 / ms) : 0);

    velox_memcpy(b, a, sizeof(b));
    t0 = velox_rdtsc();
    for (UINTN i = 0; i < reps; i++)
        velox_memcpy(a, b, sizeof(b));
    t1 = velox_rdtsc();
    ms = (t1 - t0) * 1000 / time_hz();
    cprintf("  memcpy  %3llu ms  -> %4u MiB/s\n",
            (unsigned long long)ms,
            ms ? (UINT32)((reps * 1ull) * 1000 / ms) : 0);

    t0 = velox_rdtsc();
    {
        volatile uint64_t acc = 0;
        for (uint64_t i = 0; i < 50000000ull; i++)
            acc += i * 31;
        if (acc == 12345)
            cprintf(" ");   /* keep the loop alive */
    }
    t1 = velox_rdtsc();
    ms = (t1 - t0) * 1000 / time_hz();
    cprintf("  alu     %3llu ms  (50M dependent adds)\n",
            (unsigned long long)ms);
}

/* ---- v0.7: storage ---- */

static void cmd_disk(void)
{
    int n = disk_init();

    if (!n) {
        cprintf_attr(ATTR_SYS, "no AHCI disks found\n");
        return;
    }
    cprintf_attr(ATTR_SYS, "disks: %d\n", n);
    for (int i = 0; i < n; i++) {
        disk_t *d = disk_at(i);

        cprintf("[%d] %.40s  %llu sectors  %s\n", i, d->model,
                (unsigned long long)d->sectors,
                d->gpt ? "GPT" : "MBR");
        for (int p = 0; p < d->nparts; p++) {
            const disk_part_t *pt = &d->parts[p];
            const char *fs = pt->fat == 32 ? "FAT32" :
                             pt->fat == 16 ? "FAT16" :
                             pt->fat == 12 ? "FAT12" : "-";
            cprintf("    %d: %llu +%llu  type 0x%02x  %-5s", p,
                    (unsigned long long)pt->start_lba,
                    (unsigned long long)pt->n_sectors, pt->type, fs);
            if (pt->label[0])
                cprintf("  \"%s\"", pt->label);
            cprintf("\n");
        }
        if (!d->nparts)
            cprintf("    (no partitions)\n");
    }
}

#define FD_CONFIRM_S 20    /* wait for the destructive-op confirmation */

/* Serial-only y confirmation with the FD_CONFIRM_S window: the prompt
 * goes to the serial tap, y/Y confirms, a bare CR/NL aborts, any other
 * key is swallowed. 1 if confirmed. Shared by the destructive commands
 * (fdisk, wipe, format). */
static int serial_yes(const char *prompt)
{
    UINT64 t0 = velox_rdtsc();
    UINT64 limit = time_hz() * FD_CONFIRM_S;
    int c;

    serial_write(prompt);
    for (;;) {
        c = serial_getc();
        if (c >= 0) {
            if (c == 'y' || c == 'Y') {
                serial_write("y\r\n");
                return 1;
            }
            if (c == '\r' || c == '\n') {
                serial_write("\r\n");
                return 0;
            }
            /* swallow any other keystrokes up to the line end */
            continue;
        }
        if ((UINT64)(velox_rdtsc() - t0) >= limit)
            return 0;
    }
}

/* Parse the optional "[disk]" argument of the disk commands; 1 on
 * success (*di filled, default 0), 0 with the reason printed. */
static int parse_disk_arg(const char *tag, const char *arg, int *di)
{
    *di = 0;
    if (!arg || !*arg)
        return 1;
    if (*arg < '0' || *arg > '9') {
        cprintf_attr(ATTR_ERR, "%s: bad disk index\n", tag);
        return 0;
    }
    while (*arg >= '0' && *arg <= '9')
        *di = *di * 10 + (*arg++ - '0');
    while (*arg == ' ')
        arg++;
    if (*arg) {
        cprintf_attr(ATTR_ERR, "%s: usage: %s [disk]\n", tag, tag);
        return 0;
    }
    return 1;
}

/* The shared-controller caveat: once the disk layer has run this boot,
 * Velox's AHCI driver owns the engine and the firmware's BlockIO writes
 * can silently vanish (see fwio.h) - warn before a destructive
 * firmware write. */
static void fwio_started_warn(const char *tag)
{
    if (disk_started())
        cprintf_attr(ATTR_ERR, "%s: WARNING: a disk command already ran "
                     "this boot - Velox reprogrammed the AHCI engine and "
                     "the firmware's writes may silently vanish; `reset` "
                     "and re-run %s for a clean attempt\n", tag, tag);
}

static int fdisk_confirm(void)
{
    cprintf_attr(ATTR_ERR, "fdisk: DESTROYS the partition table (MBR, GPT "
                     "and backups) and writes:\n");
    cprintf_attr(ATTR_ERR, "fdisk:   ESP   512 MiB at LBA 2048\n");
    cprintf_attr(ATTR_ERR, "fdisk:   data  the rest of the disk, left raw\n");
    cprintf_attr(ATTR_ERR, "fdisk: existing partition contents are not "
                     "zeroed\n");

    /* --- confirm on the serial tap: this rewrites the table --- */
    return serial_yes("fdisk: WIPES PARTITION TABLE - type y to proceed "
                      "(20 s)\r\n");
}

/* fdisk [disk]: (over)write the disk's partition table as GPT - a
 * 512 MiB ESP at LBA 2048 plus a raw data partition filling the rest
 * of the usable area. The firmware's BlockIO is the transport when a
 * whole-disk handle exists (UEFI-phase policy - see the gpt.c file
 * header); Velox's AHCI write path is the fallback. Destructive:
 * confirms on the serial tap first, like flashdisk/putk. */
static void cmd_fdisk(const char *arg)
{
    int di = 0;
    int n;
    disk_t *d;
    UINT64 fwn = 0;

    /* validate the argument before touching the disk: the first disk
     * command of a boot instance can stall for tens of seconds */
    if (!parse_disk_arg("fdisk", arg, &di))
        return;
    /* UEFI-phase policy: the firmware's own block IO whenever a
     * whole-disk handle exists - Velox's AHCI driver must not run
     * first (sharing the controller makes the firmware's writes
     * vanish; see the gpt.c file header) */
    if (gpt_fw_probe((UINTN)di, &fwn) == 0) {
        cprintf_attr(ATTR_ERR, "fdisk: disk %d: firmware block IO, "
                     "%llu sectors\n", di, (unsigned long long)fwn);
        fwio_started_warn("fdisk");
        if (!fdisk_confirm()) {
            cprintf_attr(ATTR_ERR, "fdisk: not confirmed - aborted\n");
            return;
        }
        if (gpt_fw_create((UINTN)di) != 0)
            return;
        cprintf_attr(ATTR_SYS,
                     "fdisk: done - `disk` shows the new layout\n");
        return;
    }

    /* no firmware handle: Velox's own AHCI path */
    n = disk_init();
    if (!n) {
        cprintf_attr(ATTR_SYS, "no AHCI disks found\n");
        return;
    }
    d = disk_at(di);
    if (!d) {
        cprintf_attr(ATTR_ERR, "fdisk: no disk %d\n", di);
        return;
    }
    if (!d->usable) {
        cprintf_attr(ATTR_ERR, "fdisk: disk %d is not usable\n", di);
        return;
    }
    if (d->sectors == 0) {
        cprintf_attr(ATTR_ERR, "fdisk: disk %d: size unknown - refusing\n",
                     di);
        return;
    }

    cprintf_attr(ATTR_ERR, "fdisk: disk %d: %.40s, %llu sectors\n", di,
                 d->model, (unsigned long long)d->sectors);
    if (!fdisk_confirm()) {
        cprintf_attr(ATTR_ERR, "fdisk: not confirmed - aborted\n");
        return;
    }
    if (gpt_create(di) != 0)
        return;
    disk_rescan(di);          /* refresh the cache so `disk` is current */
    cprintf_attr(ATTR_SYS, "fdisk: done - `disk` shows the new layout\n");
}

/* wipe [disk]: zero-fill the whole disk through firmware block IO,
 * every chunk write-verified - the "delete everything" half of the
 * clean-disk flow (wipe -> fdisk -> format -> flashdisk). No AHCI
 * fallback: Velox's own write path stalls on the real machine's drive,
 * so the command only exists on the firmware transport. 'q' between
 * chunks aborts; `fdisk` afterwards makes the disk usable again. */
static void cmd_wipe(const char *arg)
{
    int di = 0;

    if (!parse_disk_arg("wipe", arg, &di))
        return;
    fwio_started_warn("wipe");
    if (!serial_yes("wipe: ERASES EVERY SECTOR ON THE DISK - type y to "
                    "proceed (20 s, 'q' aborts mid-run)\r\n")) {
        cprintf_attr(ATTR_ERR, "wipe: not confirmed - aborted\n");
        return;
    }
    if (wipe_disk((UINTN)di) != 0)
        return;
    cprintf_attr(ATTR_SYS, "wipe: disk erased - run `fdisk` next\n");
}

/* format [disk]: FAT32-format the fixed ESP region of the disk through
 * firmware block IO (the "make it bootable" half of the clean-disk
 * flow): boot sector, FSInfo, backup boot record, dual FATs and a
 * seeded \EFI\BOOT\BOOTX64.EFI placeholder file, so flashdisk/putk can
 * identify the volume. Structure only - run after `wipe` for a clean
 * volume (old data would sit in unallocated clusters otherwise). */
static void cmd_format(const char *arg)
{
    int di = 0;

    if (!parse_disk_arg("format", arg, &di))
        return;
    fwio_started_warn("format");
    if (!serial_yes("format: REWRITES THE ESP REGION AS FAT32 - type y to "
                    "proceed (20 s)\r\n")) {
        cprintf_attr(ATTR_ERR, "format: not confirmed - aborted\n");
        return;
    }
    if (format_esp((UINTN)di) != 0)
        return;
    cprintf_attr(ATTR_SYS, "format: `reset`, then `flashdisk` - the "
                 "firmware sees the fresh ESP only after a reboot\n");
}

/* Parse an optional "disk:part" volume selector at the head of an
 * argument (v0.7 volume selection: `ls 1:0 /dir`, `cat 0:2 file`).
 * Returns 1 and fills the disk/part indices, advancing *rest past the
 * selector and any spaces; returns 0 when there is no selector (the
 * whole argument is a path - bare `ls`/`ls /path` and `cat /path`
 * keep working). */
static int vol_parse(const char *arg, int *di, int *pi, const char **rest)
{
    int d = 0, p = 0;
    const char *s = arg;

    if (!s || (*s < '0' || *s > '9'))
        return 0;
    while (*s >= '0' && *s <= '9')
        d = d * 10 + (*s++ - '0');
    if (*s != ':')
        return 0;
    s++;
    if (*s < '0' || *s > '9')
        return 0;
    while (*s >= '0' && *s <= '9')
        p = p * 10 + (*s++ - '0');
    while (*s == ' ')
        s++;
    *di = d;
    *pi = p;
    *rest = s;
    return 1;
}

/* shared prologue for ls/cat: init the registry and mount the volume.
 * *di < 0 picks the default FAT volume (and is then resolved to the
 * disk that holds it, so callers can report what was mounted);
 * otherwise disk *di part *pi is mounted as named (validated against
 * the registry, but not required to be a probed FAT volume - the
 * mount decides). Returns 1 with v filled; prints the reason otherwise. */
static int vol_open(fat_vol_t *v, int *di, int *pi)
{
    disk_init();
    if (*di < 0) {
        if (!disk_default_fat_part(di, pi)) {
            cprintf_attr(ATTR_SYS, "no FAT volume found (see 'disk')\n");
            return 0;
        }
    } else {
        disk_t *d = disk_at(*di);
        if (!d || !d->usable || *pi < 0 || *pi >= d->nparts) {
            cprintf_attr(ATTR_ERR, "no disk%d part%d (see 'disk')\n",
                         *di, *pi);
            return 0;
        }
    }
    if (fat_mount(*di, *pi, v) != 0) {
        cprintf_attr(ATTR_SYS, "cannot mount disk%d part%d\n", *di, *pi);
        return 0;
    }
    return 1;
}

static void cmd_ls(const char *arg)
{
    fat_vol_t v;
    int di = -1, pi = 0;
    const char *path = arg;

    if (vol_parse(arg, &di, &pi, &path)) {
        /* "disk:part" selector consumed; the remainder is the path */
    }
    if (!vol_open(&v, &di, &pi))
        return;

    /* static: a 64-entry array would blow the stack frame (and drag
     * in __chkstk); the shell is single-threaded and never reentrant */
    static fat_ent_t ents[64];
    int overflow = 0;
    int n = fat_ls(&v, (path && *path) ? path : "/", ents, 64, &overflow);

    if (n < 0) {
        cprintf("ls: cannot list '%s'\n", (path && *path) ? path : "/");
        fat_unmount(&v);
        return;
    }
    cprintf_attr(ATTR_SYS, "%s  (disk%d part%d, FAT%d)\n",
                 (path && *path) ? path : "/", di, pi, v.bits);
    for (int i = 0; i < n; i++) {
        if (ents[i].is_dir)
            cprintf("  %-32.32s  <DIR>\n", ents[i].name);
        else
            cprintf("  %-32.32s  %10llu\n", ents[i].name,
                    (unsigned long long)ents[i].size);
    }
    if (overflow)
        cprintf("  ... (more entries, list truncated)\n");
    fat_unmount(&v);
}

#define CAT_CAP (1024 * 1024)     /* 1 MiB: serial-safe upper bound */

static void cmd_cat(const char *arg)
{
    fat_vol_t v;
    int di = -1, pi = 0;
    const char *path = arg;

    if (vol_parse(arg, &di, &pi, &path)) {
        /* "disk:part" selector consumed; the remainder is the path */
    }
    if (!path || !*path) {
        cprintf("usage: cat [disk:part] <path>\n");
        return;
    }
    if (!vol_open(&v, &di, &pi))
        return;

    fat_file_t f;
    if (fat_open(&v, path, &f) != 0) {
        cprintf("cat: '%s': not found\n", path);
        fat_unmount(&v);
        return;
    }
    cprintf_attr(ATTR_SYS, "%s  (%llu bytes)\n", path,
                 (unsigned long long)f.ent.size);

    /* DMA bounce buffer: physically contiguous, identity-mapped */
    UINT8 *buf = (UINT8 *)(UINTN)mem_alloc_pages(32);   /* 128 KiB */
    UINT64 total = 0;
    int truncated = 0;

    for (;;) {
        UINT32 got = 0;
        int rc = fat_read(&v, &f, buf, 32 * 4096, &got);
        if (rc != 0) {
            cprintf("cat: read error (cluster too large for buffer?)\n");
            break;
        }
        if (!got)
            break;                              /* EOF */
        if (total + got > CAT_CAP) {
            got = (UINT32)(CAT_CAP - total);
            truncated = 1;
        }
        /* serial/console-safe: keep printable ASCII and newlines.
         * unsigned comparison - a signed char would let every byte
         * >= 0x80 through (they are negative, never > 0x7E) */
        for (UINT32 i = 0; i < got; i++) {
            unsigned char c = (unsigned char)buf[i];
            if (c != '\n' && (c < 0x20 || c > 0x7E))
                buf[i] = '.';
        }
        buf[got] = '\0';
        console_puts_attr(0, (char *)buf);
        total += got;
        if (truncated)
            break;
    }
    if (truncated)
        cprintf("\n[cat: stopped at %d KiB]\n", CAT_CAP / 1024);
    mem_free_page((UINT64)(UINTN)buf);
    fat_unmount(&v);
}

static void cmd_reset(void)
{
    cprintf_attr(ATTR_SYS, "resetting...\n");
    /* give the firmware a moment to flush output */
    for (int i = 0; i < 30000000; i++)
        __asm__ volatile("pause");
    gRT->ResetSystem(EFI_RESET_WARM, EFI_SUCCESS, 0, NULL);
    /* not reached */
    for (;;)
        __asm__ volatile("hlt");
}

static void cmd_halt(void)
{
    cprintf_attr(ATTR_SYS, "halting. power-cycle the machine to restart.\n");
    __asm__ volatile("cli");
    for (;;)
        __asm__ volatile("hlt");
}

static void run_command(char *cmd)
{
    char *arg = NULL;
    UINTN n;

    /* skip leading spaces */
    while (*cmd == ' ')
        cmd++;
    if (!*cmd)
        return;

    /* split at first space */
    n = velox_strlen(cmd);
    for (UINTN i = 0; i < n; i++) {
        if (cmd[i] == ' ') {
            cmd[i] = '\0';
            arg = cmd + i + 1;
            while (*arg == ' ')
                arg++;
            break;
        }
    }

    if (!velox_strcmp(cmd, "help"))        cmd_help();
    else if (!velox_strcmp(cmd, "about"))  cmd_about();
    else if (!velox_strcmp(cmd, "mem"))    cmd_mem();
    else if (!velox_strcmp(cmd, "map"))    cmd_map();
    else if (!velox_strcmp(cmd, "uptime")) cmd_uptime();
    else if (!velox_strcmp(cmd, "time"))   cmd_time();
    else if (!velox_strcmp(cmd, "clear"))  console_clear_output();
    else if (!velox_strcmp(cmd, "echo"))   cmd_echo(arg ? arg : "");
    else if (!velox_strcmp(cmd, "bench"))  cmd_bench();
    else if (!velox_strcmp(cmd, "keys"))   cmd_keys();
    else if (!velox_strcmp(cmd, "traps"))  cmd_traps();
    else if (!velox_strcmp(cmd, "mm"))     cmd_mm();
    else if (!velox_strcmp(cmd, "fault"))  cmd_fault(arg);
    else if (!velox_strcmp(cmd, "gfxmode")) cmd_gfxmode(arg);
    else if (!velox_strcmp(cmd, "disk"))   cmd_disk();
    else if (!velox_strcmp(cmd, "fdisk"))  cmd_fdisk(arg);
    else if (!velox_strcmp(cmd, "wipe"))   cmd_wipe(arg);
    else if (!velox_strcmp(cmd, "format")) cmd_format(arg);
    else if (!velox_strcmp(cmd, "ls"))     cmd_ls(arg);
    else if (!velox_strcmp(cmd, "cat"))    cmd_cat(arg);
    else if (!velox_strcmp(cmd, "flash"))   xfer_flash();
    else if (!velox_strcmp(cmd, "flashdisk")) xfer_flashdisk();
    else if (!velox_strcmp(cmd, "bootk"))   bootk_run(arg);
    else if (!velox_strcmp(cmd, "putk"))    xfer_putk();
    else if (!velox_strcmp(cmd, "reset") || !velox_strcmp(cmd, "reboot"))
        cmd_reset();
    else if (!velox_strcmp(cmd, "halt"))   cmd_halt();
    else
        cprintf_attr(ATTR_ERR, "velox: unknown command: %s (try 'help')\n", cmd);
}

/* tab completion over command names */
static void try_complete(void)
{
    const char *best = NULL;

    if (line_pos == 0 || line_len == 0)
        return;

    for (int i = 0; i < NCMDS; i++) {
        UINTN n = velox_strnlen(line, line_pos);
        if (velox_strncmp(cmd_names[i], line, n) == 0 &&
            velox_strlen(cmd_names[i]) > n) {
            best = cmd_names[i];
            break;
        }
    }
    if (best) {
        UINTN bl = velox_strlen(best);
        if (bl > LINE_MAX_CMD)
            bl = LINE_MAX_CMD;
        velox_memcpy(line, best, bl);
        line_len = bl;
        line_pos = bl;
        line_redraw();
    }
}

/* ------------------------------------------------------------------ */
void shell_init(void)
{
    cprintf_attr(ATTR_SYS,
        "Velox OS 0.7 - UEFI x86-64 kernel\n"
        "Type 'help' for commands.\n\n");
    line_len = line_pos = 0;
    hist_count = 0;
    hist_sel = 0;
    hist_saved[0] = '\0';
    line_redraw();
}

/* ---- firmware watchdog (crash-recovery net) -------------------------
 * main.c arms the firmware watchdog at boot; this re-arms it about once
 * a second from the shell loop. A healthy shell keeps resetting the
 * countdown, so the machine is never reset while Velox is running. When
 * a command hangs or the CPU triple-faults, this stops running, the
 * countdown expires (VELOX_WDT_SECS), and the firmware resets the box -
 * an unattended crash recovers by itself, no power cycle needed. */
static UINT64 wdog_last_pet;

static void wdog_pet(void)
{
    UINT64 now = velox_rdtsc();

    if (wdog_last_pet != 0 && now - wdog_last_pet < time_hz())
        return;                     /* petted within the last second */
    wdog_last_pet = now;
    if (gBS && gBS->SetWatchdogTimer)
        gBS->SetWatchdogTimer(VELOX_WDT_SECS, 0, 0, NULL);
}

void shell_loop(void)
{
    for (;;) {
        int k;
        int sync_dirty = 0;

        wdog_pet();          /* feed the crash-recovery watchdog */
        input_poll();
        while ((k = input_get()) >= 0) {
            if (k >= 32 && k < 127) {
                /* typing edits the recalled line in place, like a
                 * normal shell: after a recall the cursor sits at
                 * the end, so characters append to the command */
                line_insert((char)k);
                sync_dirty = 1;
            } else if (k == KEY_ENTER) {
                char cmd[LINE_MAX_CMD + 1];

                line_validate("enter");
                line[line_len] = '\0';
                velox_memcpy(cmd, line, line_len + 1);
                hist_push(cmd);
                hist_saved[0] = '\0';
                hist_sel = 0;          /* hist_push may skip (dup/empty):
                                        * always land back on the new line,
                                        * or the next up-arrow skips a slot */

                /* mirror the finished line before ending it: with the
                 * coalesced sync below, the batch's echo may not have
                 * gone out yet */
                if (sync_dirty)
                    line_serial_sync();
                if (serial_present())
                    serial_write("\r\n");      /* end the echoed input line */
                console_newline();
                line_len = line_pos = 0;
                line[0] = '\0';
                line_redraw();      /* empty the input line before running */
                if (cmd[0]) {
                    cprintf_attr(ATTR_PROMPT, "> %s\n", cmd);
                    run_command(cmd);
                }
                continue;
            } else if (k == KEY_BS) {
                line_bs();
                sync_dirty = 1;
            } else if (k == KEY_DEL) {
                line_del();
                sync_dirty = 1;
            } else if (k == KEY_LEFT) {
                if (line_pos)
                    line_pos--;
                sync_dirty = 1;
            } else if (k == KEY_RIGHT) {
                if (line_pos < line_len)
                    line_pos++;
                sync_dirty = 1;
            } else if (k == KEY_HOME) {
                line_pos = 0;
                sync_dirty = 1;
            } else if (k == KEY_END) {
                line_pos = line_len;
                sync_dirty = 1;
            } else if (k == KEY_UP) {
                if (hist_sel == 0) {
                    velox_memcpy(hist_saved, line, line_len + 1);
                }
                hist_recall(hist_sel + 1);
                sync_dirty = 1;
            } else if (k == KEY_DOWN) {
                if (hist_sel > 0) {
                    hist_recall(hist_sel - 1);
                    sync_dirty = 1;
                }
            } else if (k == KEY_TAB) {
                try_complete();
                sync_dirty = 1;
            } else if (k == KEY_ESC) {
                line_len = line_pos = 0;
                line[0] = '\0';
                hist_sel = 0;
                sync_dirty = 1;
            } else {
                continue;
            }
            line_redraw();      /* gfx redraw per key: cheap, no flow control */
        }
        /* One serial mirror per batch of keys, not per key: a terminal
         * only needs the final state, and per-key mirroring (each sync
         * costs O(line length)) floods the UART under burst input -
         * that flood backpressures the far end and can stall the
         * transmitter for good. Single-key typing still syncs per key,
         * so the terminal experience is unchanged. */
        if (sync_dirty)
            line_serial_sync();
    }
}