#pragma once
#include "handoff.h"

/*
 * Velox v1.0 kernel - serial shell (M2.1).
 *
 * The interactive half of the kernel: line-edited commands over the
 * serial console (the framebuffer mirrors output only for now; USB
 * HID input arrives in M2.3). Commands are deliberately few - each
 * one exists to prove an M2 subsystem works.
 */
void kshell_run(const velox_handoff_t *h);  /* never returns */
