#pragma once
#include "uefi.h"

/* UEFI text attributes: same 16-color palette as VGA.
 * attr = (background << 4) | foreground */
enum {
    C_BLACK = 0, C_BLUE, C_GREEN, C_CYAN, C_RED, C_MAGENTA, C_BROWN,
    C_LGRAY, C_DGRAY, C_LBLUE, C_LGREEN, C_LCYAN, C_LRED, C_LMAGENTA,
    C_LBROWN, C_WHITE
};

#define ATTR(fg, bg)        ((int)(((bg) << 4) | (fg)))
#define ATTR_DEFAULT        ATTR(C_LGRAY,  C_BLACK)
#define ATTR_TITLE          ATTR(C_WHITE,  C_BLUE)
#define ATTR_SYS            ATTR(C_LCYAN,  C_BLACK)
#define ATTR_PROMPT         ATTR(C_LGREEN, C_BLACK)
#define ATTR_ERR            ATTR(C_LRED,   C_BLACK)
#define ATTR_INPUT          ATTR(C_WHITE,  C_BLACK)
#define ATTR_BORDER         ATTR(C_DGRAY,  C_BLACK)
#define ATTR_PANIC          ATTR(C_WHITE,  C_RED)
#define ATTR_CURSOR         ATTR(C_BLACK,  C_WHITE)

#define VELOX_TITLE         " VELOX OS 0.5 "

/* ------------------------------------------------------------------ */
/* Backend interface.                                                   */
/*                                                                       */
/* The shared window model in console.c owns line buffering, scrolling  */
/* and wrapping. A backend only knows how to paint rows of cells onto   */
/* its device (UEFI text cells, or GOP framebuffer pixels) and how to   */
/* draw its chrome (title bar, separator, borders).                     */
/* ------------------------------------------------------------------ */
typedef struct {
    const char *name;
    void (*init)(void);                       /* probe, set geometry,      */
                                              /* clear + draw chrome       */
    void (*draw_row)(int row, const char *text, int attr);
    void (*draw_input)(const char *text, UINTN len, UINTN pos, int cursor_on);
    void (*draw_title_right)(const char *s);
    void (*cursor)(int on);
} console_backend_t;

extern const console_backend_t txt_backend;
extern const console_backend_t gfx_backend;
extern const console_backend_t serial_backend;

/* ------------------------------------------------------------------ */
/* Public API (used by shell, printf, panic)                            */
/* ------------------------------------------------------------------ */
void console_init(void);
int  console_cols(void);
int  console_rows(void);
const char *console_backend(void);
int  console_pix_w(void);
int  console_pix_h(void);

void console_puts_attr(int attr, const char *s);  /* attr -1 = default */
void console_newline(void);                       /* commit partial line */
void console_clear_output(void);

/* input line (bottom row): redraw with caret at `pos` */
void console_input_set(const char *text, UINTN len, UINTN pos, int cursor_on);

/* right-aligned status text on the title bar */
void console_title_right(const char *s);

void console_cursor(int on);
void console_repaint_input(void);

/* ------------------------------------------------------------------ */
/* Provided by console.c for the backends                               */
/* ------------------------------------------------------------------ */
void console_set_geometry(int cols, int rows);
void console_set_pixels(int w, int h);
int  console_win_top(void);
int  console_win_h(void);
int  console_sep_row(void);
int  console_input_row(void);
void console_redraw_window(void);