#pragma once

/*
 * Velox v1.0 - bootk: the one-way door to the flat-binary kernel.
 * `bootk`         load /VELOX/KERNEL.BIN (or /KERNEL.BIN) from the
 *                 default FAT volume, verify, ExitBootServices, jump
 * `bootk serial`  receive the image over the serial tap first
 * See handoff.h for the contract and bootk.c for the failure modes
 * (every check aborts back to the shell; only the jump is irreversible).
 */
void bootk_run(const char *arg);