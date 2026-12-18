/*
 * Velox v1.0 kernel - serial shell (see kshell.h).
 *
 * Line editor: printable chars echo and accumulate, backspace edits,
 * CR/LF executes. Empty lines just reprint the prompt. The prompt
 * itself ("velox> ") is what the QEMU gate waits for.
 */
#include "kshell.h"
#include "kcon.h"
#include "kprintf.h"
#include "kser.h"
#include "kgfx.h"
#include "kpmm.h"
#include "kpci.h"
#include "kakhi.h"
#include "kgpt.h"
#include "kusb.h"
#include "ktime.h"
#include "ktick.h"
#include "kexc.h"

#define LINE_MAX 128

static const velox_handoff_t *g_h;

/* freestanding: no <string.h> in the kernel build */
static int streq(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static void cmd_help(void)
{
    kcon_write("commands:\n");
    kcon_write("  help      this list\n");
    kcon_write("  version   kernel + handoff identity\n");
    kcon_write("  mem       PMM stats and memory-map summary\n");
    kcon_write("  pci       enumerate PCI devices\n");
    kcon_write("  fb        framebuffer info\n");
    kcon_write("  fb bars   draw colour bars (display self-test)\n");
    kcon_write("  fb cls    clear the framebuffer\n");
    kcon_write("  disk      AHCI disks: identity + GPT partitions\n");
    kcon_write("  lba N [M] read M sectors at LBA N, hexdump + 55AA\n");
    kcon_write("  wtest     write/read/verify one scratch sector\n");
    kcon_write("  usb       USB devices: EHCI scan + list\n");
    kcon_write("  usb poll [s] poll HID endpoints for s seconds (events)\n");
    kcon_write("  usb htest   diagnostic: periodic-walker probe (hub EP)\n");
    kcon_write("  usb hse [n] [addr] force an HSE on controller n\n");
    kcon_write("  usb recover [n] synthetic HSE: the poller auto-recovers\n");
    kcon_write("  usb ltest   diagnostic: LS-interrupt IN probe (orig+fresh qH)\n");
    kcon_write("  usb led [n] set keyboard LEDs (1=caps 2=num 4=scroll)\n");
    kcon_write("  exc N     raise CPU exception N (debug: kexc path)\n");
    kcon_write("  tick      PIT tick status (off by default)\n");
    kcon_write("  tick N    start the PIT tick at N Hz (1..1000)\n");
    kcon_write("  tick off  stop it (back to interrupt-free, IF=0)\n");
    kcon_write("  reboot    warm reboot (8042 pulse, triple-fault\n");
    kcon_write("             fallback; `reboot tf` = fault only)\n");
    kcon_write("  halt      park the CPU (power-cycle to return)\n");
}

static void cmd_version(void)
{
    kprintf("Velox kernel 1.0-M2.3 (handoff v%u, firmware ",
            g_h->version);
    kcon_write(g_h->fw_vendor);
    kprintf(" rev 0x%08x)\n", g_h->fw_revision);
}

static void cmd_mem(void)
{
    uint64_t total = kpmm_total_count();
    uint64_t free = kpmm_free_count();
    uint64_t conv = 0, mmio = 0;

    for (uint64_t i = 0; i < g_h->memmap_desc_count; i++) {
        const kmem_desc_t *d = kmem_desc_at(g_h, i);

        if (!d)
            continue;
        if (d->type == KMEM_CONVENTIONAL)
            conv++;
        else if (d->type == KMEM_MMIO)
            mmio++;
    }
    kprintf("mem: %llu conventional + %llu MMIO descriptors\n",
            conv, mmio);
    kprintf("pmm: %llu/%llu pages free (%llu MiB of %llu MiB), ",
            free, total, free * 4096 / (1024 * 1024),
            total * 4096 / (1024 * 1024));
    kprintf("%llu reserved\n", total - free);
}

static void cmd_fb(const char *arg)
{
    if (!kgfx_cols()) {
        kcon_write("fb: no framebuffer (serial-only)\n");
        return;
    }
    if (arg && arg[0] == 'b') {
        kgfx_bars();
        kcon_write("fb: bars drawn\n");
        return;
    }
    if (arg && arg[0] == 'c') {
        kgfx_clear();
        return;
    }
    kprintf("fb: %ux%u stride %u phys 0x%llx fmt %u masks %08x/%08x/%08x\n",
            kgfx_width(), kgfx_height(), kgfx_stride(),
            (uint64_t)kgfx_phys(), kgfx_pixfmt(),
            kgfx_rmask(), kgfx_gmask(), kgfx_bmask());
    kprintf("    %d x %d cells of 8x16\n", kgfx_cols(), kgfx_rows());
}

static void cmd_halt(void)
{
    kcon_write("kernel halted - power-cycle to return\n");
    for (;;)
        __asm__ volatile ("cli; hlt");
}

/* 8042 port access (the UART helpers in kser.c are static) */
static inline void ksh_outb(uint16_t port, uint8_t val)
{
    __asm__ volatile ("outb %0, %1" :: "a" (val), "d" (port));
}

static inline uint8_t ksh_inb(uint16_t port)
{
    uint8_t v;

    __asm__ volatile ("inb %1, %0" : "=a" (v) : "d" (port));
    return v;
}

/* Triple-fault reboot: null the IDT so kexc cannot catch anything,
 * then take an exception - the fault on vector lookup nests into a
 * triple fault, and platforms that do not simply hang convert that
 * into a reset. The i5-2400 board ignores the 8042 pulse (the kernel
 * sailed through it and answered `version` 10 s later), so this is
 * the fallback that may actually reset it. */
static void ksh_triple_fault(void)
{
    struct { uint16_t limit; uint64_t base; }
        __attribute__((packed)) idt = { 0, 0 };

    kcon_write("ksh: triple-fault fallback\n");
    ktime_mdelay(20);              /* let the UART drain */
    __asm__ volatile ("cli");
    __asm__ volatile ("lidt %0" :: "m" (idt));
    __asm__ volatile ("int $3");
    /* unreachable on any platform that honors a triple fault */
    kcon_write("ksh: triple fault did not reset - parked\n");
    for (;;)
        __asm__ volatile ("cli; hlt");
}

/* Warm reboot. `reboot`: the classic 8042 reset pulse (command 0xFE
 * on port 0x64) - QEMU and most boards honor it; a warm reset goes
 * through a full POST, so on the i5-2400 it lands back at the
 * preloader (HDD first, USB fallback) - exactly what `bootk serial`
 * needs. If the pulse is ignored (this board ignores it), fall back
 * to the triple fault. `reboot tf`: straight to the triple fault
 * (isolated testing of the fallback). */
static void cmd_reboot(const char *arg)
{
    int tf_only = arg && (arg[0] == 't' || arg[0] == '-');

    if (!tf_only) {
        kcon_write("ksh: rebooting (8042 pulse)...\n");
        ktime_mdelay(20);          /* let the UART drain first */
        /* some controllers drop the pulse while the input buffer is
         * full - bounded drain, then pulse anyway */
        for (int i = 0; i < 100 && (ksh_inb(0x64) & 0x02); i++)
            ktime_mdelay(1);
        ksh_outb(0x64, 0xFE);
        ktime_mdelay(500);
        kcon_write("ksh: 8042 pulse did not fire\n");
    }
    ksh_triple_fault();
}

/* ---- M2.2: storage ---- */

static uint64_t parse_dec(const char *s, uint64_t *out)
{
    uint64_t v = 0;
    int any = 0;

    while (*s >= '0' && *s <= '9') {
        v = v * 10 + (uint64_t)(*s++ - '0');
        any = 1;
    }
    if (!any)
        return 0;
    *out = v;
    return 1;
}

static void cmd_disk(void)
{
    int n = kakhi_init();            /* idempotent: reprints the list */

    if (!n) {
        kcon_write("disk: no AHCI disk\n");
        return;
    }
    kprintf("disk: %d disk(s)\n", n);
    for (int i = 0; i < n; i++) {
        kakhi_disk_t *d = kakhi_disk_at(i);
        /* scan the GPT before printing: when IDENTIFY failed (the real
         * machine's drive answers it with a PIO Setup FIS this poll
         * cannot complete - see src/ahci.c), kgpt_scan fills the size
         * in from the header's LastUsableLBA, the preloader's fallback */
        int has_gpt = kgpt_scan(d);

        kprintf("  port%d  %s  sectors=%llu  lba48=%d\n",
                d->port, d->model,
                (unsigned long long)d->sectors, d->lba48);
        if (has_gpt) {
            kprintf("  gpt: %d partition(s)\n", kgpt_parts());
            for (int p = 0; p < kgpt_parts(); p++)
                kprintf("    %d: %-24s start=%-10llu sectors=%llu\n",
                        p, kgpt_part_name(p),
                        (unsigned long long)kgpt_part_start(p),
                        (unsigned long long)kgpt_part_secs(p));
        } else {
            kcon_write("  gpt: none (no \"EFI PART\" at LBA 1)\n");
        }
    }
}

static void cmd_lba(char *arg)
{
    kakhi_disk_t *d = kakhi_disk_at(0);
    uint64_t lba = 0, secs = 1;
    uint64_t p;
    int rc;

    if (!d || !d->alive) {
        kcon_write("lba: no live disk\n");
        return;
    }
    if (!arg || !parse_dec(arg, &lba)) {
        kcon_write("usage: lba N [M]\n");
        return;
    }
    while (*arg == ' ')
        arg++;
    if (*arg)
        parse_dec(arg, &secs);
    if (!secs || secs > 8)
        secs = 8;

    p = kpmm_alloc_page();
    if (!p) {
        kcon_write("lba: no memory\n");
        return;
    }
    rc = kakhi_read(d, lba, (uint32_t)secs, (void *)(uintptr_t)p);
    if (rc) {
        kprintf("lba %llu: read rc=%d\n",
                (unsigned long long)lba, rc);
        kpmm_free_page(p);
        return;
    }
    {
        const uint8_t *b = (const uint8_t *)(uintptr_t)p;
        int i, j;

        for (i = 0; i < 64; i += 16) {
            for (j = 0; j < 16; j++)
                kprintf("%02x%s", b[i + j], j == 15 ? "\n" : " ");
        }
    }
    {
        const uint8_t *b = (const uint8_t *)(uintptr_t)p;

        if (secs >= 1 && b[510] == 0x55 && b[511] == 0xAA)
            kcon_write("lba: 55AA signature present\n");
        else
            kcon_write("lba: no 55AA signature\n");
    }
    kpmm_free_page(p);
}

/* write/read/verify one sector inside the raw data partition: scratch
 * space that belongs to no table and no filesystem */
static void cmd_wtest(void)
{
    kakhi_disk_t *d = kakhi_disk_at(0);
    uint64_t lba, wp, rp;
    uint8_t *w, *r;
    int rc, ok = 1;

    if (!d || !d->alive) {
        kcon_write("wtest: no live disk\n");
        return;
    }
    if (!kgpt_parts()) {
        kcon_write("wtest: no GPT to locate a scratch sector\n");
        return;
    }
    lba = kgpt_part_start(kgpt_parts() - 1) + 8;
    wp = kpmm_alloc_page();
    rp = kpmm_alloc_page();
    if (!wp || !rp) {
        if (wp) kpmm_free_page(wp);
        if (rp) kpmm_free_page(rp);
        kcon_write("wtest: no memory\n");
        return;
    }
    w = (uint8_t *)(uintptr_t)wp;
    r = (uint8_t *)(uintptr_t)rp;
    for (int i = 0; i < 512; i++)
        w[i] = (uint8_t)(i ^ 0xA5);

    rc = kakhi_write(d, lba, 1, w);
    if (rc == 0)
        rc = kakhi_read(d, lba, 1, r);
    if (rc) {
        kprintf("wtest: lba %llu rc=%d\n",
                (unsigned long long)lba, rc);
        ok = 0;
    } else {
        for (int i = 0; i < 512; i++)
            if (w[i] != r[i]) {
                ok = 0;
                break;
            }
    }
    kprintf("wtest: lba %llu %s\n", (unsigned long long)lba,
            ok ? "PASS" : "FAIL");
    kpmm_free_page(wp);
    kpmm_free_page(rp);
}

/* ---- M2.3: USB ---- */

static void cmd_usb(const char *arg)
{
    if (!kusb_init())
        return;

    /* `usb htest`: diagnostic - schedule the HS hub's interrupt EP into
     * the periodic frame list, force a port status change, and report
     * whether the periodic walker delivers the IN report (tells a broken
     * walker from an LS-split-specific keyboard failure). */
    if (arg && arg[0] == 'h' && arg[1] == 't') {
        kusb_scan();
        kusb_hub_test();
        return;
    }

    /* `usb hse [n] [addr]`: real HSE trigger (see kusb_hse_test in
     * kehci.c) - works where the bad qTD fetch master-aborts (the
     * ICH); QEMU 10.2.1 ignores DMA errors and misses by design.
     * Tests the poller's auto-recovery - the controller stays down
     * after a latched HSE; the NEXT idle tick recovers it without
     * any `usb` - and, repeated 5x, the boot-sticky budget (after
     * which the poller parks with a one-time warning and only a
     * manual `usb` or reboot recovers). */
    if (arg && arg[0] == 'h' && arg[1] == 's' && arg[2] == 'e') {
        int ci = 0;
        uint32_t addr = 0;
        const char *num = arg + 3;

        while (*num == ' ')
            num++;
        if (*num >= '0' && *num <= '9') {
            ci = 0;
            while (*num >= '0' && *num <= '9')
                ci = ci * 10 + (*num++ - '0');
        }
        while (*num == ' ')
            num++;
        if (*num) {
            unsigned v = 0;

            if (num[0] == '0' && (num[1] == 'x' || num[1] == 'X'))
                num += 2;
            while (*num) {
                char ch = *num;
                int d;

                if (ch >= '0' && ch <= '9')
                    d = ch - '0';
                else if (ch >= 'a' && ch <= 'f')
                    d = ch - 'a' + 10;
                else if (ch >= 'A' && ch <= 'F')
                    d = ch - 'A' + 10;
                else
                    break;
                v = v * 16 + (unsigned)d;
                num++;
            }
            addr = (uint32_t)v;
        }
        kusb_hse_test(ci, addr);
        return;
    }

    /* `usb recover [n]`: synthetic HSE (see kusb_force_recover in
     * kehci.c) - sets the poller's auto-recovery condition so the
     * next idle tick runs kusb_scan's bounded recover+rescan with no
     * `usb` needed. The gate's trigger: QEMU 10.2.1 cannot fault a
     * poisoned qTD fetch, so `usb hse` misses there. */
    if (arg && arg[0] == 'r' && arg[1] == 'e' && arg[2] == 'c' &&
        arg[3] == 'o' && arg[4] == 'v' && arg[5] == 'e' &&
        arg[6] == 'r') {
        int ci = 0;
        const char *num = arg + 7;

        while (*num == ' ')
            num++;
        if (*num >= '0' && *num <= '9') {
            ci = 0;
            while (*num >= '0' && *num <= '9')
                ci = ci * 10 + (*num++ - '0');
        }
        kusb_force_recover(ci);
        return;
    }

    /* `usb ltest`: diagnostic - run the real interrupt-IN qTD (the one
     * `usb poll` executes) on the keyboard's own qH and on a fresh one;
     * reports decode to key events, and the per-phase overlay verdict
     * separates "HC never visits" from "visits + NAKs" from "works". */
    if (arg && arg[0] == 'l' && arg[1] == 't') {
        kusb_scan();
        kusb_ls_test();
        return;
    }

    /* `usb gr [wValue]`: raw class GET_REPORT (rt 0xA1) with an
     * arbitrary wValue = (report type << 8) | report ID. Defaults to
     * 0x0100 (input report ID 0, the kb216's report); pass e.g. 0 to
     * see the invalid-report-type STALL. */
    if (arg && arg[0] == 'g' && arg[1] == 'r') {
        const char *num = arg + 2;
        unsigned v = 0;
        int have = 0;

        kusb_scan();
        kusb_dev_t *kb = 0;
        for (int i = 0; ; i++) {
            kusb_dev_t *d = kusb_dev_at(i);

            if (!d)
                break;
            if (d->is_keyboard) {
                kb = d;
                break;
            }
        }
        if (!kb) {
            kcon_write("usb: no keyboard\n");
            return;
        }
        while (*num == ' ')
            num++;
        while (*num >= '0' && *num <= '9') {
            v = v * 10 + (unsigned)(*num++ - '0');
            have = 1;
        }
        if (!have)
            v = 0x0100;     /* input report ID 0 - the kb216's report */
        uint8_t buf[8] = { 0 };
        int rc = kusb_ctrl(kb, 0xA1, 0x01, (uint16_t)v, 0, 8, buf, 100000);
        kprintf("usb gr %u: rc=%d %02x %02x %02x %02x %02x %02x %02x %02x\n",
                v, rc, buf[0], buf[1], buf[2], buf[3],
                buf[4], buf[5], buf[6], buf[7]);
        return;
    }

    /* `usb devdump`: raw device-slot table (used or not). */
    if (arg && arg[0] == 'd' && arg[1] == 'e' &&
        arg[2] == 'v' && arg[3] == 'd') {
        kusb_devdump();
        return;
    }

    /* `usb ptest <pre|poff|a|b|b2|pjoin|c>`: PSE/split bisection for
     * the fresh-boot input regression (see kusb_ptest in kehci.c). No
     * kusb_scan first: the bisection measures the exact current state,
     * and the device table is valid from the last scan. */
    if (arg && arg[0] == 'p' && arg[1] == 't' && arg[2] == 'e' &&
        arg[3] == 's' && arg[4] == 't') {
        const char *step = arg + 5;

        while (*step == ' ')
            step++;
        kusb_ptest(*step ? step : "help");
        return;
    }

    /* `usb led [n]`: set the keyboard's LEDs (n: bit0 caps, bit1 num,
     * bit2 scroll; default 0 = all off) via SET_LED, bracketing it
     * with a GET_REPORT before/after. The standard boot report
     * carries key state only, but if this keyboard mirrors the LED
     * state in it, the diff makes this a fully hands-off round trip. */
    if (arg && arg[0] == 'l' && arg[1] == 'e' && arg[2] == 'd') {
        kusb_scan();
        const char *num = arg + 3;
        int leds = 0;

        while (*num == ' ')
            num++;
        if (*num >= '0' && *num <= '9') {
            leds = 0;
            while (*num >= '0' && *num <= '9')
                leds = leds * 10 + (*num++ - '0');
        }
        kusb_dev_t *kb = 0;
        for (int i = 0; ; i++) {
            kusb_dev_t *d = kusb_dev_at(i);

            if (!d)
                break;
            if (d->is_keyboard) {
                kb = d;
                break;
            }
        }
        if (!kb) {
            kcon_write("usb: no keyboard\n");
            return;
        }
        uint8_t pre[8] = { 0 }, post[8] = { 0 };
        int rcpre, rcpost;

        /* GET_REPORT is a CLASS request (HID 1.11): 0xA1 = IN|class|
         * interface, and wValue must be (report type << 8) | report
         * ID. 0x0100 = input report ID 0 - the only report the kb216
         * exposes (ltest GR proves it). wValue=0 is report type 0,
         * invalid, and the kb216 STALLs it (which, behind a hub,
         * also wedges the TT until cleared). */
        rcpre = kusb_ctrl(kb, 0xA1, 0x01, 0x0100, 0, 8, pre, 100000);
        if (rcpre)
            kprintf("usb led: GET_REPORT pre failed rc=%d (no baseline)\n",
                    rcpre);
        else
            kprintf("usb led: GET_REPORT pre  %02x %02x %02x %02x "
                    "%02x %02x %02x %02x\n",
                    pre[0], pre[1], pre[2], pre[3], pre[4], pre[5],
                    pre[6], pre[7]);
        int rc = kusb_ctrl(kb, 0x21, 0x09, (uint16_t)leds, 0, 0, 0, 100000);
        kprintf("usb led: SET_LED %d rc=%d (1=caps 2=num 4=scroll)\n",
                leds, rc);
        ktime_mdelay(50);
        rcpost = kusb_ctrl(kb, 0xA1, 0x01, 0x0100, 0, 8, post, 100000);
        if (rcpost)
            kprintf("usb led: GET_REPORT post failed rc=%d (no readback)\n",
                    rcpost);
        else
            kprintf("usb led: GET_REPORT post %02x %02x %02x %02x "
                    "%02x %02x %02x %02x\n",
                    post[0], post[1], post[2], post[3], post[4], post[5],
                    post[6], post[7]);
        if (rcpre == 0 && rcpost == 0)
            kprintf("usb led: control GET_REPORT OK - control path "
                    "confirmed hands-off\n");
        if (rc == 0) {
            int same = pre[0] == post[0] && pre[1] == post[1] &&
                pre[2] == post[2] && pre[3] == post[3] &&
                pre[4] == post[4] && pre[5] == post[5] &&
                pre[6] == post[6] && pre[7] == post[7];
            kprintf("usb led: SET_LED accepted, report %s after\n",
                    same ? "unchanged (LED not mirrored in boot "
                          "report)" : "CHANGED (LED mirrored)");
        } else if (rcpre == 0)
            kprintf("usb led: SET_LED STALLed rc=%d - device-side "
                    "(kb216 does not implement HID SET_LED); the "
                    "GET_REPORT above still proves the control path\n",
                    rc);
        return;
    }

    /* `usb poll [secs]`: scan once, then poll every interrupt endpoint
     * in a loop until the window expires; reports decode to events.
     * Per-device wait is 100 ms: a NAKing device keeps its qTD armed
     * (the controller NAK-retries it, the queue head stays hot) and
     * the next round re-arms in place (events wait in the device,
     * never lost). rc -2 (no report in the window) is the normal
     * idle state and stays quiet; a wire error prints. */
    if (arg && arg[0] == 'p' && arg[1] == 'o' && arg[2] == 'l' &&
        arg[3] == 'l') {
        const char *num = arg + 4;
        uint64_t secs = 5;

        while (*num == ' ')
            num++;
        if (*num >= '0' && *num <= '9') {
            secs = 0;
            while (*num >= '0' && *num <= '9')
                secs = secs * 10 + (uint64_t)(*num++ - '0');
            if (!secs)
                secs = 1;
        }
        kusb_scan();
        if (!kusb_dev_count()) {
            kcon_write("usb: nothing to poll\n");
            return;
        }
        kprintf("usb: polling HID for %llu s\n",
                (unsigned long long)secs);
        uint64_t end = ktime_us() + secs * 1000000ULL;

        while (ktime_us() < end) {
            for (int i = 0; ; i++) {
                kusb_dev_t *d = kusb_dev_at(i);
                int rc;

                if (!d)
                    break;
                if (!d->has_intr)
                    continue;
                rc = kusb_intr_poll(d, 100000);
                if (rc > 0)
                    khid_handle_report(d, d->rpt, (uint32_t)rc);
                else if (rc < 0 && rc != -2)
                    kprintf("usb: poll rc=%d\n", rc);
            }
        }
        return;
    }

    /* bare `usb`: scan and list */
    kusb_scan();
    int n = kusb_dev_count();

    kprintf("usb: %d device(s)\n", n);
    for (int i = 0; i < n; i++) {
        kusb_dev_t *d = kusb_dev_at(i);

        kprintf("  ehci%d %s%d addr=%d %04x:%04x %-24s %s%s%s\n",
                d->ctrl, d->parent >= 0 ? "hubport" : "port",
                d->port, d->addr, d->vid, d->pid,
                d->product[0] ? d->product : "(no name)",
                d->speed == 2 ? "high" : d->speed == 1 ? "low" : "full",
                d->is_keyboard ? " kbd" : "",
                d->is_mouse ? " mouse" : "");
        if (d->has_intr)
            kprintf("    intr ep %02x maxp=%u interval=%u\n",
                    d->intr_ep, d->intr_maxp, d->intr_interval);
    }
}

/* Debug: raise a CPU exception deliberately, to prove the kexc
 * diagnostic path works before relying on it on real hardware (the
 * QEMU gate runs `exc 6`; the machine parks after the diagnostic and
 * a power cycle returns it). Only three vectors are triggerable. */
static void cmd_exc(const char *arg)
{
    uint64_t n = 0;

    while (arg && *arg == ' ')
        arg++;
    if (!arg || !parse_dec(arg, &n)) {
        kcon_write("usage: exc 0|6|14  (raise a CPU exception)\n");
        return;
    }
    kprintf("exc: raising vector %llu - kexc must catch it\n",
            (unsigned long long)n);
    switch (n) {
    case 0: {
        /* volatile forces a runtime divide: #DE, vector 0 */
        volatile int z = 0;
        volatile int x = 7;

        kprintf("exc: %d\n", x / z);
        break;
    }
    case 6:
        __asm__ volatile ("ud2");         /* #UD, vector 6 */
        break;
    case 14: {
        /* 0xdeadbeef000 is far outside any mapping: #PF, vector 14 */
        volatile uint64_t *p =
            (volatile uint64_t *)(uintptr_t)0xdeadbeef000ull;

        kprintf("exc: %llu\n", (unsigned long long)*p);
        break;
    }
    default:
        kcon_write("exc: only 0 (#DE), 6 (#UD) and 14 (#PF) "
                   "are triggerable\n");
        return;
    }
    kcon_write("exc: unreachable\n");
}

/* ---- M2.4: PIT tick (see ktick.h) ---- */

/* hex digit value, -1 if not a hex digit */
static int hexval(int c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

static void cmd_tick(char *arg)
{
    if (!arg || !*arg) {
        kprintf("tick: %s, %d Hz, count %lld",
                ktick_active() ? "on" : "off", ktick_hz(),
                (long long)ktick_count());
        if (ktick_active()) {
            if (ktick_lapic())
                kprintf(" (lapic)\n");
            else if (ktick_full_icw())
                kprintf(" (icw-auto)\n");
            else if (ktick_vec())
                kprintf(" (vec %02x)\n", ktick_vec());
            else
                kprintf(" (minimal)\n");
        } else {
            kprintf("\n");
        }
        return;
    }
    if (streq(arg, "off")) {
        ktick_set_hz(0, 0, 0);
        kcon_write("tick: off (IRQ0 masked, IF cleared)\n");
        return;
    }
    if (streq(arg, "selftest")) {
        /* safe with a live tick (v18): the ISR is PIC-free, so a real
         * delivery interleaving the loop just adds to the delta */
        uint64_t d = ktick_selftest(1000);

        kprintf("tick selftest: %llu/1000 counter steps (IST1, no 8259A)\n",
                (unsigned long long)d);
        return;
    }
    if (streq(arg, "idtdump")) {
        kexc_idt_dump();
        return;
    }
    if (streq(arg, "tramp")) {
        ktick_tramp_dump();
        return;
    }
    {
        uint64_t hz;
        char *rest;
        int mode = KT_MODE_MINIMAL;   /* default: the 8259 IMR-bit
                                         * diagnostic (one-shot on
                                         * this board - v19's
                                         * shell-loop EOI died on the
                                         * first in-service write; the
                                         * ship path is lapic) */
        int vec = 0;

        if (!parse_dec(arg, &hz) || hz < 1 || hz > 1000) {
            kcon_write("tick: usage: tick [hz [lapic|icw|minimal|vec "
                       "N]|off|selftest|idtdump|tramp]\n");
            return;
        }
        rest = arg;
        while (*rest >= '0' && *rest <= '9')
            rest++;
        while (*rest == ' ')
            rest++;
        if (*rest) {
            if (streq(rest, "lapic")) {
                mode = KT_MODE_LAPIC;  /* the real-machine ship path
                                         * (v20): LAPIC timer, EOI by
                                         * MMIO, no 8259 involved */
            } else if (streq(rest, "icw")) {
                mode = KT_MODE_ICW;    /* the QEMU handoff (the gate
                                         * pins it); FATAL on this
                                         * board - first delivery
                                         * after the re-init (v12,
                                         * v18) */
            } else if (streq(rest, "minimal")) {
                mode = KT_MODE_MINIMAL; /* alias for the default */
            } else if (streq(rest, "vec")) {
                /* vec N: N is 1-2 hex digits (optional 0x), 32..255 */
                char *np = rest + 3;
                int d1, d2, n;

                while (*np == ' ')
                    np++;
                if (np[0] == '0' && (np[1] == 'x' || np[1] == 'X'))
                    np += 2;
                d1 = hexval((unsigned char)*np);
                d2 = (np[1] ? hexval((unsigned char)np[1]) : 0);
                if (d1 < 0 || (np[1] && d2 < 0) || np[2] != '\0') {
                    kcon_write("tick: usage: tick [hz [lapic|icw|"
                               "minimal|vec N]|off|selftest|idtdump|"
                               "tramp]\n");
                    return;
                }
                n = d1 * 16 + d2;
                if (n < 32 || n > 255) {
                    kcon_write("tick: vec must be 0x20..0xff\n");
                    return;
                }
                vec = n;
                mode = KT_MODE_MINIMAL;  /* the vec handoff is the
                                           * firmware-base diagnostic:
                                           * no re-init (that is the
                                           * whole point - test the
                                           * firmware's own unreadable
                                           * base), so it is minimal
                                           * family by construction */
            } else {
                kcon_write("tick: usage: tick [hz [lapic|icw|minimal|"
                           "vec N]|off|selftest|idtdump|tramp]\n");
                return;
            }
        }
        if (!ktick_set_hz((int)hz, mode, vec)) {
            if (ktick_8259_live())
                kcon_write("tick: rejected (8259 was live this boot - "
                           "its in-service line cannot be cleared "
                           "safely on this board; reboot first)\n");
            else
                kcon_write("tick: rejected\n");
            return;
        }
        if (mode == KT_MODE_LAPIC)
            kprintf("tick: on, %llu Hz (lapic)\n", (unsigned long long)hz);
        else if (mode == KT_MODE_ICW)
            kprintf("tick: on, %llu Hz (icw-auto)\n", (unsigned long long)hz);
        else if (vec)
            kprintf("tick: on, %llu Hz (vec %02x)\n", (unsigned long long)hz,
                    vec);
        else
            kprintf("tick: on, %llu Hz (minimal)\n", (unsigned long long)hz);
    }
}

static void dispatch(char *line)
{
    /* first word */
    char *cmd = line;
    char *arg = 0;
    char *p = line;

    while (*p && *p != ' ')
        p++;
    if (*p) {
        *p++ = '\0';
        while (*p == ' ')
            p++;
        arg = *p ? p : 0;
    }

    if (!*cmd)
        return;
    if (streq(cmd, "help"))
        cmd_help();
    else if (streq(cmd, "version"))
        cmd_version();
    else if (streq(cmd, "mem"))
        cmd_mem();
    else if (streq(cmd, "pci"))
        pci_scan();
    else if (streq(cmd, "fb"))
        cmd_fb(arg);
    else if (streq(cmd, "disk"))
        cmd_disk();
    else if (streq(cmd, "lba"))
        cmd_lba(arg);
    else if (streq(cmd, "wtest"))
        cmd_wtest();
    else if (streq(cmd, "usb"))
        cmd_usb(arg);
    else if (streq(cmd, "exc"))
        cmd_exc(arg);
    else if (streq(cmd, "tick"))
        cmd_tick(arg);
    else if (streq(cmd, "reboot") || streq(cmd, "reset"))
        cmd_reboot(arg);
    else if (streq(cmd, "halt"))
        cmd_halt();
    else
        kprintf("ksh: unknown command '%s' (try 'help')\n", cmd);
}

void kshell_run(const velox_handoff_t *h)
{
    static char line[LINE_MAX];
    int len = 0;
    uint64_t last_tick = 0;
    uint64_t last_hp = 0;

    g_h = h;
    for (;;) {
        /* tick EOI (v19, restricted in v20): v19's design - one 8259
         * EOI per counter advance, to clear the firmware's manual-
         * EOI in-service latch - DIED on this board: the first
         * in-service EOI scribbled memory and triple-faulted it
         * (same family as v17's from-ISR death: an in-service EOI
         * is fatal from ANY context). v20 therefore sends it ONLY
         * in the icw handoff, where the 8259 is re-inited into
         * AUTO-EOI: the in-service bit clears in hardware after
         * INTA, and this loop write is a no-op double-safety (it
         * is what the gate exercises). In lapic mode the EOI is
         * the ISR's LAPIC MMIO store; in the minimal/vec modes
         * (one-shot on this board) no EOI is sent at all. */
        if (ktick_active() && ktick_full_icw()) {
            uint64_t tc = ktick_count();

            if (tc != last_tick) {
                last_tick = tc;
                ktick_eoi();
            }
        }
        /* Hot-plug poll at ~1 Hz (2026-12-17): the USB stack is only
         * safe in shell context, and this loop is the kernel's
         * "between work" state (kcon_getc is non-blocking, so the
         * loop spins idle). Detection is deferred across a
         * long-running command (no scheduler yet - M3). */
        if (ktime_us() - last_hp >= 1000000ULL) {
            last_hp = ktime_us();
            kusb_hp_poll();
        }
        int c = kcon_getc();

        if (c < 0)
            continue;
        if (c == '\r' || c == '\n') {
            kcon_write("\n");
            line[len] = '\0';
            dispatch(line);
            len = 0;
            kcon_write("velox> ");
        } else if (c == '\b' || c == 0x7f) {
            if (len > 0) {
                len--;
                kcon_write("\b \b");
            }
        } else if (c >= 0x20 && c < 0x7f && len < LINE_MAX - 1) {
            line[len++] = (char)c;
            kcon_putc((char)c);
        }
    }
}
