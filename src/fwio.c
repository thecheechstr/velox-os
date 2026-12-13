/*
 * Velox OS - firmware BlockIO transport (see fwio.h).
 */
#include "fwio.h"
#include "string.h"
#include "console.h"
#include "printf.h"
#include "uefi.h"

static const EFI_GUID k_bio_guid = EFI_BLOCK_IO_PROTOCOL_GUID;

int fwio_find(UINTN idx, UINT64 min_sectors, fwio_bio_t *out)
{
    EFI_HANDLE *handles = NULL;
    UINTN n = 0, seen = 0;
    EFI_STATUS st;

    if (!gBS->LocateHandleBuffer)
        return -1;
    st = gBS->LocateHandleBuffer(2 /* ByProtocol */, (EFI_GUID *)&k_bio_guid,
                                 NULL, &n, &handles);
    if (st != EFI_SUCCESS || !n || !handles)
        return -1;
    for (UINTN i = 0; i < n; i++) {
        EFI_BLOCK_IO_PROTOCOL *bio = NULL;
        EFI_BLOCK_IO_MEDIA *m;

        if (gBS->HandleProtocol(handles[i], (EFI_GUID *)&k_bio_guid,
                                (void **)&bio) != EFI_SUCCESS || !bio)
            continue;
        m = bio->Media;
        if (!m || m->LogicalPartition || m->BlockSize != 512)
            continue;
        if (m->LastBlock + 1 < min_sectors)
            continue;
        if (seen++ == idx) {
            out->bio      = bio;
            out->media_id = m->MediaId;
            gBS->FreePool(handles);
            return 0;
        }
    }
    gBS->FreePool(handles);
    return -1;
}

int fwio_wrv(fwio_bio_t *bio, const char *tag, UINT64 lba,
             UINT32 nsecs, const UINT8 *src, UINT8 *scratch)
{
    UINTN len = (UINTN)nsecs * 512;
    EFI_STATUS st;

    velox_memcpy(scratch, src, len);
    st = bio->bio->WriteBlocks(bio->bio, bio->media_id, lba, len, scratch);
    if (st != EFI_SUCCESS) {
        cprintf_attr(ATTR_ERR, "%s: firmware write LBA %llu (%u sec) "
                     "failed: %llx\n", tag, (unsigned long long)lba, nsecs,
                     (unsigned long long)st);
        return -1;
    }
    st = bio->bio->FlushBlocks(bio->bio, bio->media_id);
    if (st != EFI_SUCCESS)
        cprintf_attr(ATTR_ERR, "%s: firmware flush after LBA %llu: %llx "
                     "(continuing)\n", tag, (unsigned long long)lba,
                     (unsigned long long)st);

    /* sentinel: a ReadBlocks that reports success without filling the
     * buffer must not pass the compare below */
    velox_memset(scratch, 0xA5, len);
    st = bio->bio->ReadBlocks(bio->bio, bio->media_id, lba, len, scratch);
    if (st != EFI_SUCCESS) {
        cprintf_attr(ATTR_ERR, "%s: firmware readback LBA %llu (%u sec) "
                     "failed: %llx\n", tag, (unsigned long long)lba, nsecs,
                     (unsigned long long)st);
        return -1;
    }
    if (velox_memcmp(scratch, src, len)) {
        UINTN i = 0;
        while (i < len && scratch[i] == src[i])
            i++;
        cprintf_attr(ATTR_ERR,
                     "%s: readback mismatch at LBA %llu off %u: "
                     "want %02x%02x%02x%02x got %02x%02x%02x%02x\n",
                     tag, (unsigned long long)lba, (UINT32)i,
                     src[i], src[i + 1], src[i + 2], src[i + 3],
                     scratch[i], scratch[i + 1], scratch[i + 2],
                     scratch[i + 3]);
        return -1;
    }
    return 0;
}