#pragma once
#include "uefi.h"

/*
 * GPT creation (v1.0): builds a complete GUID Partition Table on a
 * disk - protective MBR at LBA 0, primary header + 128-entry array at
 * the front, backup header + array at the back - with a fixed layout:
 * a 512 MiB EFI System Partition at LBA 2048 and a raw data
 * partition filling the rest of the usable area. Writes go through
 * the firmware's BlockIO protocol (the UEFI-phase policy - see
 * fwio.h) with Velox's AHCI as the fallback, and every area is read
 * back and compared, so a silent write failure cannot leave a
 * half-written table.
 */

/* The fixed Velox disk layout, shared by fdisk (gpt.c), wipe (wipe.c)
 * and format (format.c). */
#define ESP_START    2048ULL        /* ESP LBA */
#define ESP_SECTORS  1048576ULL     /* 512 MiB */
/* smallest disk the layout fits on: ESP end + the 34-sector GPT tail
 * (backup entries + backup header) */
#define GPT_MIN_SECTORS (ESP_START + ESP_SECTORS + 34ULL)

/* CRC-32 (IEEE 802.3: poly 0xEDB88320, init/xor 0xFFFFFFFF) - the
 * checksum both GPT headers carry */
UINT32 gpt_crc32(const UINT8 *p, UINTN len);

/* Build the GPT layout on disk disk_i; 0 on success, -1 on failure.
 * Prints its own diagnostics. Existing partition contents are not
 * zeroed - only the tables and headers are touched. */
int gpt_create(int disk_i);

/* Firmware BlockIO fdisk - the UEFI-phase policy. gpt_fw_probe reports
 * whether the nth whole-disk 512 B BlockIO handle large enough for the
 * layout exists and its size; gpt_fw_create writes the table through
 * it without ever starting Velox's AHCI driver (sharing the controller
 * makes the firmware's writes vanish). Both return 0 on success, -1 on
 * failure. */
int gpt_fw_probe(UINTN idx, UINT64 *sectors);
int gpt_fw_create(UINTN idx);
