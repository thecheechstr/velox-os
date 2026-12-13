#pragma once
#include "uefi.h"

/*
 * FAT32-format the fixed ESP region (LBA ESP_START .. ESP_START +
 * ESP_SECTORS) of the disk behind firmware BlockIO handle `idx`:
 * boot sector + FSInfo + backup boot record + dual FATs + the
 * \EFI\BOOT directory tree with a small placeholder BOOTX64.EFI file,
 * so `flashdisk`/`putk` can identify the volume and replace the
 * placeholder with a real image. The placeholder is a real (non-zero)
 * file: the firmware's FAT driver rejects a 0-byte entry and refuses
 * to mount the volume. Structure only - the data region beyond the
 * seeded areas is not touched, so run after `wipe` for a clean disk.
 * The layout matches mkfs.fat -F32 (verified field by field;
 * total-sector count is the true one). 0 on success, -1 on failure.
 * Prints its own diagnostics.
 */
int format_esp(UINTN idx);