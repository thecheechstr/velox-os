/*
 * Velox OS - whole-disk zero-fill (v1.0).
 *
 * `wipe` is the "delete everything" half of the clean-disk flow: it
 * zero-fills every sector of the disk through the firmware's BlockIO
 * protocol (the UEFI-phase policy - see fwio.h), verifying each chunk
 * by reading it back, so `fdisk` and `format` then rebuild the layout
 * on a disk that provably holds nothing but zeros.
 *
 * The firmware's BlockIO is the only transport: Velox's own AHCI write
 * path stalls on the real machine's drive, and sharing the controller
 * with it makes the firmware's writes vanish (see fwio.h). The shell
 * command warns when the disk layer already ran this boot.
 */
#include "wipe.h"
#include "fwio.h"
#include "gpt.h"          /* GPT_MIN_SECTORS */
#include "string.h"
#include "console.h"
#include "printf.h"
#include "time.h"
#include "serial.h"
#include "uefi.h"

#define WIPE_CHUNK_SECS  2048        /* 1 MiB per WriteBlocks */
#define WIPE_CHUNK       ((UINTN)WIPE_CHUNK_SECS * 512)
#define WIPE_PET_SECS    (64ULL * WIPE_CHUNK_SECS)   /* pet every 64 MiB */
#define WIPE_PROG_SECS   (1024ULL * WIPE_CHUNK_SECS) /* progress per GiB */

int wipe_disk(UINTN idx)
{
    fwio_bio_t bio;
    UINT64 n, done = 0, next_prog = WIPE_PROG_SECS;
    UINT8 *zbuf = NULL, *vbuf = NULL;
    UINT64 t0, tsec;
    int rc = -1;

    if (fwio_find(idx, GPT_MIN_SECTORS, &bio) != 0) {
        cprintf_attr(ATTR_ERR, "wipe: no firmware block IO handle %llu\n",
                     (unsigned long long)idx);
        return -1;
    }
    n = bio.bio->Media->LastBlock + 1;

    if (gBS->AllocatePool(MEM_BOOT_SERVICES_DATA, WIPE_CHUNK,
                          (void **)&zbuf) ||
        gBS->AllocatePool(MEM_BOOT_SERVICES_DATA, WIPE_CHUNK,
                          (void **)&vbuf)) {
        cprintf_attr(ATTR_ERR, "wipe: out of firmware pool memory\n");
        return -1;
    }
    velox_memset(zbuf, 0, WIPE_CHUNK);

    cprintf_attr(ATTR_SYS, "wipe: zero-filling %llu sectors (%llu GiB) "
                 "via firmware block IO...\n",
                 (unsigned long long)n,
                 (unsigned long long)(n >> 21));
    t0 = velox_rdtsc();

    for (UINT64 lba = 0; lba < n; lba += WIPE_CHUNK_SECS) {
        UINT32 nsecs = (n - lba < WIPE_CHUNK_SECS)
                     ? (UINT32)(n - lba) : (UINT32)WIPE_CHUNK_SECS;
        int c = serial_getc();

        /* abort key between chunks: the disk then holds zeros up to
         * `done` and whatever it held before - `fdisk` after */
        if (c == 'q' || c == 'Q') {
            cprintf_attr(ATTR_ERR, "wipe: aborted by user at %llu GiB - "
                         "run `fdisk` to make the disk usable again\n",
                         (unsigned long long)(done >> 21));
            goto out;
        }
        if (fwio_wrv(&bio, "wipe", lba, nsecs, zbuf, vbuf))
            goto out;
        done += nsecs;

        if ((done % WIPE_PET_SECS) == 0)
            gBS->SetWatchdogTimer(VELOX_WDT_SECS, 0, 0, NULL);
        if (done >= next_prog) {
            tsec = (velox_rdtsc() - t0) / time_hz();
            cprintf_attr(ATTR_SYS, "wipe: %llu/%llu GiB (%llu MiB/s)\n",
                         (unsigned long long)(done >> 21),
                         (unsigned long long)(n >> 21),
                         (unsigned long long)(tsec
                             ? (done * 512 / 1048576) / tsec : 0));
            next_prog += WIPE_PROG_SECS;
        }
    }
    tsec = (velox_rdtsc() - t0) / time_hz();
    cprintf_attr(ATTR_SYS, "wipe: %llu sectors zeroed and verified "
                 "(%llu s)\n", (unsigned long long)n,
                 (unsigned long long)tsec);
    rc = 0;
out:
    if (zbuf) gBS->FreePool(zbuf);
    if (vbuf) gBS->FreePool(vbuf);
    return rc;
}