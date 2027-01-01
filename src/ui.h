/* ui.h - curses UI core: hoopoe's palette, glyphs, drawing helpers, keys,
 * mouse, primary selection */
#ifndef NA_UI_H
#define NA_UI_H

#include <stddef.h>
#include "util.h"

/* ---- colour slots ------------------------------------------------------
 * Colours are never raw curses pairs: every colour is one of these slots,
 * set up per theme in ui.c. Use sty(slot) / sty_on(slot, bgslot). */
enum {
    C_NORMAL = 1, C_ACCENT, C_ACCENT2, C_DIM, C_LABEL, C_BORDER, C_TITLE, C_TITLE_FOCUS,
    C_BADGE, C_TAB_ACTIVE, C_TAB, C_PILL_OK, C_PILL_WARN, C_PILL_BAD, C_PILL_INFO,
    C_PILL_ALT, C_PILL_OFF, C_HINT_KEY, C_HINT, C_SELECTED, C_SELECTED_DIM, C_CURSORBAR,
    C_SELECTION, C_URL, C_MATCH, C_ERROR, C_OK, C_WARN, C_PROMPT, C_COMPLETION,
    C_COMPLETION_SEL, C_GRID,
    /* conversation */
    C_USER, C_ASSIST, C_THINK, C_THINK_BAR, C_TOOL_NAME, C_TOOL_ARG, C_TOOL_OUT, C_NOTE,
    C_PANEL, /* plain text on the panel background (boxes, dialogs) */
    /* markdown */
    C_MD_H1, C_MD_H2, C_MD_H3, C_MD_CODE, C_MD_CODEBLOCK, C_MD_CODELANG, C_MD_QUOTE,
    C_MD_BULLET, C_MD_RULE, C_MD_TABLE, C_MD_LINK, C_MD_EMPH, C_MD_STRONG,
    /* syntax highlighting inside code blocks (drawn on C_MD_CODEBLOCK's
     * background) */
    C_SYN_KW, C_SYN_TYPE, C_SYN_STR, C_SYN_COM, C_SYN_NUM, C_SYN_PRE, C_SYN_FN, C_SYN_PUNCT,
    /* diffs */
    C_DIFF_ADD, C_DIFF_DEL, C_DIFF_HUNK, C_DIFF_CTX, C_DIFF_HDR, C_DIFF_LNO,
    C__COUNT
};

int sty(int slot);
/* the foreground and attributes of slot on the background of bgslot */
int sty_on(int slot, int bgslot);
/* the same style as an escape sequence, for output without curses (the
 * reader's print mode): bgslot 0 for the slot's own background, fx FX_* */
enum { UI_PLAIN = 0, UI_ANSI16, UI_ANSI256, UI_TRUECOLOR };
int ui_ansi_level(void); /* what $TERM, $COLORTERM and $NA_DEPTH allow */
void ui_sgr(strbuf *b, int slot, int bgslot, int fx, int level);
/* curses attributes for span effects (FX_* in render.h) */
int fx_attr(int fx);

/* ---- glyphs ------------------------------------------------------------ */
typedef struct {
    const char *h, *v, *tl, *tr, *bl, *br, *lt, *rt, *tt, *bt, *bar, *dot, *ring, *sep, *thumb,
        *ell, *bullet, *arrow, *check, *cross, *hbar, *quote, *fold_open, *fold_closed;
} glyphs_t;
extern glyphs_t G;
/* set the glyphs without curses (ui_init does it otherwise) */
void ui_glyphs(int ascii);
/* spinner frame for animations (t in ms) */
const char *spinner(long long t);

/* ---- drawing helpers (stdscr) ----------------------------------------- */
int put_str(int y, int x, int w, int attr, const char *s);
int put_strn(int y, int x, int w, int attr, const char *s, size_t n);
int put_str_ell(int y, int x, int w, int attr, const char *s);
void put_str_right(int y, int x, int w, int attr, const char *s);
void fill(int y, int x, int w, int attr);
/* only rows top..bot-1 are drawn (put_strn, fill and what uses them) until
 * ui_clip_rows(0, 0) lifts it: for a scrolled pane drawn at shifted rows */
void ui_clip_rows(int top, int bot);
void hline_u(int y, int x, int w, int attr, const char *glyph);
void vline_u(int y, int x, int h, int attr, const char *glyph);
void box_u(int y, int x, int h, int w, int attr);
int edge_text(int y, int x, int w, int attr, const char *s);
int edge_text_right(int y, int xend, int w, int attr, const char *s);
int put_pill(int y, int x, int w, int slot, const char *label);
int put_hints(int y, int x, int w, const char *const *kv);
int hints_width(const char *const *kv);
void draw_scroll_edge(int y, int x, int h, long top, long total);

/* ---- keys -------------------------------------------------------------- */
#define KMETA 0x1000000
#define KPASTE 0x2000000 /* ui_getkey: bracketed paste, text in ui_paste_text() */
#define KMOUSE 0x4000000 /* ui_getkey: a mouse event, see ui_last_mouse() */
#define KQUIT 0x8000000  /* ui_getkey: the terminal hung up or a quit was requested:
                            every dialog closes (as with C-g) and the program ends */
#define CTRL(c) ((c) & 0x1f)
/* ui_getkey: ncurses' extended keys (above KEY_MAX) are not characters:
 * Ctrl+arrows get these codes, any other one KEXT | code (never inserted) */
#define KEXT 0x10000000
#define KCTRL_UP (KEXT | 0x1001)
#define KCTRL_DOWN (KEXT | 0x1002)
#define KCTRL_LEFT (KEXT | 0x1003)
#define KCTRL_RIGHT (KEXT | 0x1004)

/* ask ui_getkey to return KQUIT from now on (async-signal-safe: for
 * SIGTERM and SIGHUP handlers); whether that happened */
void ui_request_quit(void);
int ui_quitting(void);

/* ---- mouse ------------------------------------------------------------- */
enum { MB_PRESS = 1, MB_RELEASE, MB_DRAG, MB_CLICK2, MB_CLICK3, MB_WHEEL_UP, MB_WHEEL_DOWN,
       MB_MIDDLE, MB_RIGHT };
typedef struct {
    int y, x, type, mods;
} mouse_ev;
const mouse_ev *ui_last_mouse(void);

/* key from the terminal, -1 if none within timeout_ms (or the wake fd
 * became readable); Meta keys have KMETA set, a bracketed paste is
 * KPASTE, a mouse event KMOUSE */
int ui_getkey(int timeout_ms);
const char *ui_paste_text(void);
void ui_set_wake_fd(int fd);

/* ---- selection / clipboard ------------------------------------------- */
/* copy text to PRIMARY (clipboard 0) or CLIPBOARD (1): wl-copy, xclip,
 * xsel or OSC 52 */
void ui_copy(const char *text, int clipboard);
/* the PRIMARY selection (malloc'd) or NULL */
char *ui_paste_primary(void);

/* ---- lifecycle --------------------------------------------------------- */
void ui_init(int ascii, int mouse);
void ui_end(void);
void ui_suspend(void);
void ui_resume(void);
void ui_force_full_redraw(void);
/* the user's locale, with UTF-8 and numbers as in C: first thing in main */
void ui_locale(void);
void ui_mouse_enable(int on);
int ui_mouse_is_on(void);

#endif
