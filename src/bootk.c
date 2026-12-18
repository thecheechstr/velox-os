/*
 * Velox v1.0 - bootk: hand the machine to a flat-binary kernel.
 *
 * The preloader keeps everything that needs firmware; `bootk` is the
 * one-way door: it loads a kernel image (from the FAT volume, or over
 * the serial tap), verifies the handoff is safe, fills the handoff
 * page, calls ExitBootServices (retrying over map-key churn) and
 * jumps to the kernel with RDI = the handoff page's physical address.
 * After the jump no firmware code or data is touched - the kernel
 * owns the machine (see handoff.h for the contract).
 *
 * Everything that can fail happens while Boot Services are still
 * alive: every check below aborts back to the shell with a reason.
 * The only irreversible point is the ExitBootServices call itself,
 * and the jump that follows it.
 */
#include "uefi.h"
#include "console.h"
#include "printf.h"
#include "string.h"
#include "serial.h"
#include "mem.h"
#include "time.h"
#include "mm.h"
#include "ahci.h"
#include "disk.h"
#include "fat.h"
#include "xfer.h"
#include "handoff.h"
#include "bootk.h"

/* ExitBootServices is a raw void* in uefi.h (BootServices offset 0xE8) */
typedef EFI_STATUS (*bootk_e82s_t)(EFI_HANDLE, UINTN);

/* kernel file locations on the FAT volume, in probe order */
static const char *const k_paths[] = {
    "/VELOX/KERNEL.BIN",
    "/KERNEL.BIN",
};

extern void bootk_jump(UINT64 entry, UINT64 arg);   /* stubs.S */
extern int  gfx_fb_info(UINT64 *, UINT32 *, UINT32 *, UINT32 *, UINT32 *,
                        UINT32 *, UINT32 *, UINT32 *);

static int ranges_overlap(UINT64 a0, UINT64 a1, UINT64 b0, UINT64 b1)
{
    return a0 < b1 && b0 < a1;
}

/* firmware vendor string (CHAR16) -> ASCII for the handoff page
 * (shell.c has the same helper for `about`; kept local so bootk
 * stays independent of the shell) */
static void handoff_vendor(char *dst, UINTN dsize)
{
    const CHAR16 *src = gST->FirmwareVendor;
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

/* ------------------------------------------------------------------ */
/* the point of no return: verify, fill the handoff, E82S, jump       */
/* ------------------------------------------------------------------ */
/* ksize: bytes already sitting in the reserved kernel window.
 * from:  human-readable source, for the console report. */
static void bootk_go(UINT64 ksize, const char *from)
{
    UINT8 *win = (UINT8 *)(UINTN)VELOX_KERNEL_PHYS;
    velox_handoff_t *h;
    EFI_MEMORY_DESCRIPTOR *map = NULL;
    UINTN msize = 0, mkey = 0, mdsz = 0;
    UINT32 mver = 0;
    EFI_STATUS st = EFI_DEVICE_ERROR;

    /* --- size --- */
    if (!ksize || ksize > VELOX_KERNEL_MAX) {
        cprintf_attr(ATTR_ERR,
            "bootk: kernel size %llu outside 1..%u MiB - aborting\n",
            (unsigned long long)ksize, (UINT32)(VELOX_KERNEL_MAX >> 20));
        return;
    }

    /* --- the preloader's own image must stay clear of both regions
     *     (the PMM reservation keeps allocations away; this catches
     *     the firmware's own image placement) --- */
    {
        UINT64 ib  = mm_image_base();
        UINT64 isz = mm_image_size();

        if (ranges_overlap(ib, ib + isz, VELOX_KERNEL_PHYS,
                                   VELOX_KERNEL_PHYS + VELOX_KERNEL_MAX) ||
            ranges_overlap(ib, ib + isz, VELOX_HANDOFF_PHYS,
                           VELOX_HANDOFF_PHYS +
                               VELOX_HANDOFF_PAGES * PAGE_SIZE)) {
            cprintf_attr(ATTR_ERR,
                "bootk: the preloader image (0x%llx +%llx) overlaps the "
                "kernel window - aborting\n",
                (unsigned long long)ib, (unsigned long long)isz);
            return;
        }
    }

    /* --- identity alias present for both handoff regions (each end
     *     checked: a mapping that stops mid-region fails here) --- */
    if (!mm_va_readable(VELOX_HANDOFF_PHYS) ||
        !mm_va_readable(VELOX_HANDOFF_PHYS +
                        VELOX_HANDOFF_PAGES * PAGE_SIZE - PAGE_SIZE) ||
        !mm_va_readable(VELOX_KERNEL_PHYS)) {
        cprintf_attr(ATTR_ERR,
            "bootk: firmware identity map does not cover the handoff "
            "regions - aborting\n");
        return;
    }

    /* --- write/read probe at the far ends of the kernel image: a
     *     mapping that lies (wrong page behind the identity alias)
     *     fails here, while Boot Services can still explain it --- */
    {
        volatile UINT8 *p0 = (volatile UINT8 *)(UINTN)win;
        volatile UINT8 *p1 = (volatile UINT8 *)(UINTN)(win + ksize - 1);
        UINT8 s0 = *p0, s1 = *p1;

        *p0 = (UINT8)(s0 ^ 0xA5);
        *p1 = (UINT8)(s1 ^ 0xA5);
        if (*p0 != (UINT8)(s0 ^ 0xA5) || *p1 != (UINT8)(s1 ^ 0xA5)) {
            cprintf_attr(ATTR_ERR,
                "bootk: kernel window does not read back what was "
                "written - aborting\n");
            return;
        }
        *p0 = s0;
        *p1 = s1;
    }

    /* --- the handoff page + kernel window must be conventional RAM
     *     (a reserved/ACPI/MMIO region there would belong to the
     *     firmware even after E82S) --- */
    {
        EFI_MEMORY_DESCRIPTOR *m = NULL;
        UINTN sz = 0, key = 0, dsz = 0;
        UINT32 ver = 0;
        EFI_STATUS gst;

        for (int t = 0; t < 8; t++) {
            gst = gBS->GetMemoryMap(&sz, m, &key, &dsz, &ver);
            if (gst == EFI_SUCCESS)
                break;
            if (gst != EFI_BUFFER_TOO_SMALL) {
                cprintf_attr(ATTR_ERR,
                    "bootk: GetMemoryMap failed (0x%llx)\n",
                    (unsigned long long)gst);
                return;
            }
            if (m)
                gBS->FreePool(m);
            m = NULL;
            if (gBS->AllocatePool(MEM_LOADER_DATA, sz + PAGE_SIZE,
                                  (void **)&m) != EFI_SUCCESS || !m) {
                cprintf_attr(ATTR_ERR, "bootk: cannot allocate map buffer\n");
                return;
            }
        }
        if (gst != EFI_SUCCESS) {
            cprintf_attr(ATTR_ERR, "bootk: GetMemoryMap never succeeded\n");
            return;
        }

        /* pre-check the fit while everything is still abortable (and
         * the watchdog still armed): real firmware maps are big -
         * OVMF publishes ~135 x 48 B - so the region is 16 pages, not
         * one. The E82S loop below re-checks each fetch anyway. */
        {
            UINT64 cnt = dsz ? sz / dsz : 0;

            if (!cnt || cnt > VELOX_HANDOFF_MEMMAP_MAX ||
                sizeof(velox_handoff_t) + cnt * dsz >
                    VELOX_HANDOFF_PAGES * PAGE_SIZE) {
                cprintf_attr(ATTR_ERR,
                    "bootk: memory map (%llu x %llu B) does not fit the "
                    "%u-page handoff region - aborting\n",
                    (unsigned long long)cnt, (unsigned long long)dsz,
                    VELOX_HANDOFF_PAGES);
                gBS->FreePool(m);
                return;
            }
            cprintf_attr(ATTR_SYS,
                "bootk: memory map: %llu x %llu B - fits the handoff "
                "region\n", (unsigned long long)cnt,
                (unsigned long long)dsz);
        }

        for (UINT64 p = VELOX_HANDOFF_PHYS;
             p < VELOX_KERNEL_PHYS + VELOX_KERNEL_MAX; p += PAGE_SIZE) {
            int conv = 0;
            UINT32 bad_type = 0xFFFFFFFF;

            for (EFI_MEMORY_DESCRIPTOR *d =
                     (EFI_MEMORY_DESCRIPTOR *)(UINTN)m;
                 (UINT8 *)d + dsz <= (UINT8 *)m + sz;
                 d = (EFI_MEMORY_DESCRIPTOR *)((UINT8 *)d + dsz)) {
                if (p >= d->PhysicalStart &&
                    p < d->PhysicalStart + d->NumberOfPages * PAGE_SIZE) {
                    if (d->Type == MEM_CONVENTIONAL) {
                        conv = 1;
                        break;
                    }
                    bad_type = d->Type;
                }
            }
            if (!conv) {
                cprintf_attr(ATTR_ERR,
                    "bootk: page 0x%llx of the handoff/kernel window is "
                    "not conventional memory (type %u) - aborting\n",
                    (unsigned long long)p, bad_type);
                gBS->FreePool(m);
                return;
            }
        }
        gBS->FreePool(m);
    }

    /* --- fill the handoff region (identity alias; reserved, mapped) --- */
    h = (velox_handoff_t *)(UINTN)VELOX_HANDOFF_PHYS;
    velox_memset(h, 0, sizeof(*h));
    h->magic       = VELOX_HANDOFF_MAGIC;
    h->version     = VELOX_HANDOFF_VERSION;
    h->tsc_hz      = time_hz();
    handoff_vendor(h->fw_vendor, sizeof(h->fw_vendor));
    h->fw_revision = gST->FirmwareRevision;
    h->kernel_phys = VELOX_KERNEL_PHYS;
    h->kernel_size = ksize;
    if (!gfx_fb_info(&h->fb_phys, &h->fb_width, &h->fb_height,
                     &h->fb_stride, &h->fb_pixfmt,
                     &h->fb_red_mask, &h->fb_green_mask, &h->fb_blue_mask))
        h->fb_phys = 0;                    /* serial-only handoff */

    cprintf_attr(ATTR_SYS,
        "bootk: %s: %llu bytes at 0x%llx - checks passed\n",
        from, (unsigned long long)ksize,
        (unsigned long long)VELOX_KERNEL_PHYS);
    cprintf_attr(ATTR_SYS,
        "bootk: handoff region 0x%llx +%u pages (VLXH v%u)\n",
        (unsigned long long)VELOX_HANDOFF_PHYS, VELOX_HANDOFF_PAGES,
        VELOX_HANDOFF_VERSION);

    /* --- quiesce the disk controller: a bus-mastering AHCI engine
     *     left running through E82S can still touch host memory (late
     *     completions, retries of a timed-out command), and the kernel
     *     has no firmware to arbitrate that. No-op when the controller
     *     was never touched (the serial path). Done while the watchdog
     *     is still armed, so a stuck engine-stop is recoverable. --- */
    {
        int n = ahci_quiesce();

        cprintf_attr(ATTR_SYS,
            "bootk: AHCI quiesced - %d engine%s stopped\n",
            n, n == 1 ? "" : "s");
    }

    /* --- disarm the watchdog: after E82S the kernel cannot pet it,
     *     and a reset landing mid-kernel is worse than none --- */
    if (gBS->SetWatchdogTimer)
        gBS->SetWatchdogTimer(0, 0, 0, NULL);
    cprintf_attr(ATTR_SYS,
        "bootk: watchdog disarmed - the kernel runs without a crash "
        "net; power-cycle to return to Velox\n");

    /* --- ExitBootServices (retry over map-key churn). Each attempt
     *     publishes exactly the map E82S is about to consume, so the
     *     handoff region always ends up holding the consumed one. --- */
    for (int attempt = 0; attempt < 8; attempt++) {
        EFI_STATUS gst = gBS->GetMemoryMap(&msize, map, &mkey, &mdsz,
                                           &mver);
        UINT64 count;

        if (gst == EFI_BUFFER_TOO_SMALL) {
            if (map)
                gBS->FreePool(map);
            map = NULL;
            if (gBS->AllocatePool(MEM_LOADER_DATA, msize + PAGE_SIZE,
                                  (void **)&map) != EFI_SUCCESS || !map) {
                cprintf_attr(ATTR_ERR,
                    "bootk: cannot allocate map buffer - staying in "
                    "Velox\n");
                return;
            }
            continue;
        }
        if (gst != EFI_SUCCESS) {
            cprintf_attr(ATTR_ERR,
                "bootk: GetMemoryMap failed (0x%llx) - staying in Velox\n",
                (unsigned long long)gst);
            if (map)
                gBS->FreePool(map);
            return;
        }

        /* the whole map must fit beside the struct in the region */
        count = mdsz ? msize / mdsz : 0;
        if (!count || count > VELOX_HANDOFF_MEMMAP_MAX ||
            sizeof(*h) + count * mdsz > VELOX_HANDOFF_PAGES * PAGE_SIZE) {
            cprintf_attr(ATTR_ERR,
                "bootk: memory map (%llu x %llu B) does not fit the "
                "%u-page handoff region - aborting\n",
                (unsigned long long)count, (unsigned long long)mdsz,
                VELOX_HANDOFF_PAGES);
            gBS->FreePool(map);
            return;
        }

        h->memmap_desc_size  = mdsz;
        h->memmap_desc_count = count;
        velox_memcpy((UINT8 *)h + sizeof(*h), map, count * mdsz);

        st = ((bootk_e82s_t)gBS->ExitBootServices)(gImageHandle, mkey);
        if (st == EFI_SUCCESS)
            break;
        cprintf_attr(ATTR_ERR,
            "bootk: ExitBootServices rejected (0x%llx) - map changed, "
            "retrying\n", (unsigned long long)st);
    }
    if (st != EFI_SUCCESS) {
        cprintf_attr(ATTR_ERR,
            "bootk: ExitBootServices failed after 8 attempts - staying "
            "in Velox\n");
        gBS->FreePool(map);
        return;
    }

    /* past this point no boot service may be touched again (the map
     * buffer is simply leaked - the machine is handed off). Console
     * output goes through firmware on the text backend, so the only
     * safe confirmation here is the polled UART. */
    if (serial_present())
        serial_write("bootk: ExitBootServices OK - jumping to the "
                     "kernel\r\n");

    /* let the line above reach the wire, then jump */
    {
        UINT64 t0 = velox_rdtsc();

        while (velox_rdtsc() - t0 < time_hz() / 2)
            __asm__ volatile ("pause");
    }
    bootk_jump(VELOX_KERNEL_PHYS, VELOX_HANDOFF_PHYS);

    /* not reached */
    for (;;)
        __asm__ volatile ("hlt");
}

/* ------------------------------------------------------------------ */
/* bootk: kernel from the FAT volume                                   */
/* ------------------------------------------------------------------ */
/* Loads /VELOX/KERNEL.BIN (or /KERNEL.BIN) from the default FAT volume
 * into the reserved kernel window, 128 KiB at a time through a DMA
 * bounce buffer (same pattern as `cat`). */
static void bootk_disk(void)
{
    fat_vol_t v;
    fat_file_t f;
    int di = -1, pi = 0;
    const char *path = NULL;
    UINT64 ksize, done = 0;
    UINT8 *bounce;
    int rc = 0;

    disk_init();
    if (!disk_default_fat_part(&di, &pi)) {
        cprintf_attr(ATTR_ERR, "bootk: no FAT volume found (see 'disk')\n");
        return;
    }
    if (fat_mount(di, pi, &v) != 0) {
        cprintf_attr(ATTR_ERR, "bootk: cannot mount disk%d part%d\n",
                      di, pi);
        return;
    }
    for (unsigned i = 0; i < sizeof(k_paths) / sizeof(k_paths[0]); i++) {
        if (fat_open(&v, k_paths[i], &f) == 0) {
            path = k_paths[i];
            break;
        }
    }
    if (!path) {
        cprintf_attr(ATTR_ERR,
            "bootk: no kernel file on disk%d part%d (tried %s and %s)\n",
            di, pi, k_paths[0], k_paths[1]);
        fat_unmount(&v);
        return;
    }
    ksize = f.ent.size;
    if (!ksize || ksize > VELOX_KERNEL_MAX) {
        cprintf_attr(ATTR_ERR,
            "bootk: %s is %llu bytes - outside the 1..%u MiB window\n",
            path, (unsigned long long)ksize,
            (UINT32)(VELOX_KERNEL_MAX >> 20));
        fat_unmount(&v);
        return;
    }
    cprintf_attr(ATTR_SYS, "bootk: %s (%llu bytes) from disk%d part%d\n",
                 path, (unsigned long long)ksize, di, pi);

    bounce = (UINT8 *)(UINTN)mem_alloc_pages(32);   /* 128 KiB, DMA-safe */
    while (done < ksize) {
        UINT32 got = 0;

        /* fat_read fills whole clusters and hands back only the valid
         * tail, so the buffer must cover at least one cluster: pass the
         * whole bounce, never the remaining file size - a file smaller
         * than one cluster (3809 B on a 4 KiB-cluster volume) would
         * otherwise be rejected outright */
        rc = fat_read(&v, &f, bounce, 32u * 4096u, &got);
        if (rc != 0) {
            cprintf_attr(ATTR_ERR, "bootk: read error at offset %llu\n",
                         (unsigned long long)done);
            break;
        }
        if (!got) {
            cprintf_attr(ATTR_ERR,
                "bootk: short read at offset %llu (file changed?)\n",
                (unsigned long long)done);
            rc = -1;
            break;
        }
        velox_memcpy((UINT8 *)(UINTN)VELOX_KERNEL_PHYS + done, bounce, got);
        done += got;
    }
    mem_free_page((UINT64)(UINTN)bounce);
    fat_unmount(&v);
    if (rc != 0)
        return;
    bootk_go(done, path);
}

/* ------------------------------------------------------------------ */
/* bootk serial: kernel from the wire                                  */
/* ------------------------------------------------------------------ */
/* Receives a flat-binary kernel over the serial tap straight into the
 * reserved window (every frame is CRC-protected; the window is
 * PMM-reserved, so nothing else can touch it mid-transfer). */
static void bootk_serial(void)
{
    UINT8 *win = (UINT8 *)(UINTN)VELOX_KERNEL_PHYS;
    UINTN  size = 0;

    if (!serial_present()) {
        cprintf_attr(ATTR_ERR, "bootk: no serial port - cannot receive\n");
        return;
    }
    if (xfer_recv_flat("bootk", win, VELOX_KERNEL_MAX, &size)
            != EFI_SUCCESS)
        return;
    bootk_go(size, "serial");
}

void bootk_run(const char *arg)
{
    if (arg && *arg) {
        if (!velox_strcmp(arg, "serial")) {
            bootk_serial();
            return;
        }
        cprintf_attr(ATTR_ERR,
            "bootk: unknown mode '%s' (usage: bootk | bootk serial)\n",
            arg);
        return;
    }
    bootk_disk();
}