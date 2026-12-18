#pragma once
#include <stdint.h>
#include "kakhi.h"

/*
 * Velox v1.0 kernel - GPT partition scan (M2.2).
 *
 * Port of the preloader's scan (src/disk.c): LBA 1 must carry
 * "EFI PART", entries are walked at the header's own stride, UTF-16
 * names become ASCII. The preloader additionally probed every
 * partition for FAT and fell back to the MBR; the kernel M2.2 scope
 * is GPT only (the gate disk and the real board's ESP both are),
 * with the MBR scan returning whenever M2 needs it.
 */
#define KGPT_MAX_PARTS 8

int  kgpt_scan(kakhi_disk_t *d);   /* 1 when a GPT was parsed */
int  kgpt_parts(void);
uint64_t kgpt_part_start(int i);
uint64_t kgpt_part_secs(int i);
const char *kgpt_part_name(int i);
