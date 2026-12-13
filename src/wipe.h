#pragma once
#include "uefi.h"

/*
 * Zero-fill the whole disk behind firmware BlockIO handle `idx` (the
 * nth whole-disk 512 B handle large enough for the Velox layout),
 * verifying every chunk by readback. The "delete everything" half of
 * the clean-disk flow: wipe -> fdisk -> format -> flashdisk.
 * 0 on success, -1 on failure or user abort ('q' between chunks).
 * Prints its own diagnostics.
 */
int wipe_disk(UINTN idx);