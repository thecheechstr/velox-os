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

/* ------------------------------------------------------------------ */
/* commands                                                            */
/* ------------------------------------------------------------------ */
static const char *cmd_names[] = {
    "help", "about", "mem", "map", "uptime", "time", "clear", "echo",
    "bench", "keys", "traps", "mm", "fault", "gfxmode", "gopscan",
    "flash", "reset", "halt",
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
    cprintf("  gopscan         list handles exposing GOP\n");
    cprintf("  flash           receive an image over serial and run it\n");
    cprintf("  bench           memory and ALU throughput test\n");
    cprintf("  keys            show last raw key codes (scan/unicode)\n");
    cprintf("  traps           IDT/GDT ownership and PIT tick status\n");
    cprintf("  mm              page tables and higher-half layout\n");
    cprintf("  fault <kind>    trigger a CPU exception (ud2|div|gp|null|ro)\n");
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

    cprintf_attr(ATTR_SYS, "Velox OS 0.5 (UEFI x86-64)\n");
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
        cprintf("  traps     IDT/GDT owned, PIT 1 kHz timebase\n");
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
        if (gfx_mode_set(idx) != 0) {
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

static void cmd_gopscan(void)
{
    extern int gfx_scan_gop(void);
    if (gfx_scan_gop() < 0)
        cprintf_attr(ATTR_ERR, "gopscan: handle scan unavailable\n");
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
    else if (!velox_strcmp(cmd, "gopscan")) cmd_gopscan();
    else if (!velox_strcmp(cmd, "flash"))   xfer_flash();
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
        "Velox OS 0.5 - UEFI x86-64 kernel\n"
        "Type 'help' for commands.\n\n");
    line_len = line_pos = 0;
    hist_count = 0;
    hist_sel = 0;
    hist_saved[0] = '\0';
    line_redraw();
}

void shell_loop(void)
{
    for (;;) {
        int k;

        input_poll();
        while ((k = input_get()) >= 0) {
            if (k >= 32 && k < 127) {
                if (hist_sel) {
                    /* typing while browsing history starts a new line */
                    hist_sel = 0;
                    line_len = line_pos = 0;
                    line[0] = '\0';
                }
                line_insert((char)k);
                if (serial_present())
                    serial_putc((char)k);      /* echo to a serial terminal */
            } else if (k == KEY_ENTER) {
                char cmd[LINE_MAX_CMD + 1];

                line[line_len] = '\0';
                velox_memcpy(cmd, line, line_len + 1);
                hist_push(cmd);
                hist_saved[0] = '\0';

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
                if (serial_present())
                    serial_write("\b \b");     /* erase echoed char */
            } else if (k == KEY_DEL) {
                line_del();
            } else if (k == KEY_LEFT) {
                if (line_pos)
                    line_pos--;
            } else if (k == KEY_RIGHT) {
                if (line_pos < line_len)
                    line_pos++;
            } else if (k == KEY_HOME) {
                line_pos = 0;
            } else if (k == KEY_END) {
                line_pos = line_len;
            } else if (k == KEY_UP) {
                if (hist_sel == 0) {
                    velox_memcpy(hist_saved, line, line_len + 1);
                }
                hist_recall(hist_sel + 1);
            } else if (k == KEY_DOWN) {
                if (hist_sel > 0)
                    hist_recall(hist_sel - 1);
            } else if (k == KEY_TAB) {
                try_complete();
            } else if (k == KEY_ESC) {
                line_len = line_pos = 0;
                line[0] = '\0';
                hist_sel = 0;
            } else {
                continue;
            }
            line_redraw();
        }
    }
}