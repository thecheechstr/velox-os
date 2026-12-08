#pragma once

/* Interactive shell: line editor + command table. */

void shell_init(void);   /* prints banner into the console */
void shell_loop(void);   /* never returns */