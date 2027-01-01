/* ui.c - curses UI core
 *
 * The look follows hoopoe and iame: a dark theme with a single cool
 * accent (#66ccff, the colour of the fvwm and Emacs setups this belongs
 * to) for everything interactive and its warm complement for things that
 * want attention; the rest is grey. It renders in 24-bit colour where the
 * terminal has it (via the terminfo "-direct" entry), in the 256 colour
 * palette otherwise, and falls back to the sixteen ANSI colours. The theme
 * "terminal" uses only the terminal's own colours.
 *
 * Input is read with get_wch (UTF-8 characters arrive whole). Mouse
 * reports use button-event tracking (?1002) in SGR encoding (?1006) so a
 * drag can select text; bracketed paste (?2004) keeps pasted newlines from
 * sending the message. */
#define _GNU_SOURCE
#define NCURSES_WIDECHAR 1
#include "ui.h"
#include "render.h"
#include "util.h"

#include <curses.h>
#include <limits.h>
#include <locale.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wchar.h>

enum { DEPTH_16 = 0, DEPTH_256, DEPTH_DIRECT };
static int depth = DEPTH_16;
static int theme_terminal;

#define UI_RGB 0x1000000

typedef struct {
    const char *name;
    int rgb, c256, ansi;
} token_t;

static const token_t tokens[] = {
    {"accent", 0x66ccff, 81, 6},  {"accent2", 0xbea0ff, 147, 5}, {"warm", 0xffcc66, 221, 3},
    {"good", 0x77dd99, 114, 2},   {"bad", 0xff6e6e, 203, 1},     {"muted", 0x7a8590, 245, 8},
    {"subtle", 0x96a0aa, 248, 7}, {"frame", 0x56687a, 240, 8},   {"grid", 0x2c3a46, 237, 8},
    {"panel", 0x22303a, 236, 8},  {"ink", 0x0a1824, 16, 0},      {"sel", 0x2b5470, 24, 4},
    {"alert", 0xbe3c3c, 160, 1},  {"light", 0xfff0f0, 231, 15},
    /* org-block's background in the Emacs setup */
    {"code", 0x202020, 234, 0},   {"addbg", 0x143021, 22, 2},    {"delbg", 0x3a1a1e, 52, 1},
    {"think", 0x8a95a0, 246, 8},
};

typedef struct {
    int slot;
    const char *def; /* fg bg attrs */
} color_def;

static const color_def color_defs[] = {
    {C_NORMAL, "default default"},
    {C_ACCENT, "$accent default bold"},
    {C_ACCENT2, "$accent2 default"},
    {C_DIM, "$muted default"},
    {C_LABEL, "$subtle default"},
    {C_BORDER, "$frame default"},
    {C_TITLE, "$subtle default"},
    {C_TITLE_FOCUS, "$accent default bold"},
    {C_BADGE, "$ink $accent bold"},
    {C_TAB_ACTIVE, "$accent default bold"},
    {C_TAB, "$muted default"},
    {C_PILL_OK, "$ink $good"},
    {C_PILL_WARN, "$ink $warm"},
    {C_PILL_BAD, "$light $alert bold"},
    {C_PILL_INFO, "$ink $accent"},
    {C_PILL_ALT, "$ink $accent2"},
    {C_PILL_OFF, "$subtle $panel"},
    {C_HINT_KEY, "$accent default"},
    {C_HINT, "$muted default"},
    {C_SELECTED, "default $panel"},
    {C_SELECTED_DIM, "$subtle $panel"},
    {C_CURSORBAR, "$accent $panel"},
    {C_SELECTION, "default $sel"},
    {C_URL, "$accent default underline"},
    {C_MATCH, "$ink $warm"},
    {C_ERROR, "$bad default bold"},
    {C_OK, "$good default"},
    {C_WARN, "$warm default"},
    {C_PROMPT, "$accent default bold"},
    {C_COMPLETION, "default $panel"},
    {C_COMPLETION_SEL, "$ink $accent"},
    {C_GRID, "$grid default"},
    {C_USER, "$good default bold"},
    {C_ASSIST, "$accent default bold"},
    {C_THINK, "$think default"},
    {C_THINK_BAR, "$frame default"},
    {C_TOOL_NAME, "$accent default bold"},
    {C_TOOL_ARG, "$subtle default"},
    {C_TOOL_OUT, "$muted default"},
    {C_NOTE, "$muted default"},
    {C_PANEL, "default $panel"},
    {C_MD_H1, "$accent default bold"},
    {C_MD_H2, "$accent2 default bold"},
    {C_MD_H3, "default default bold"},
    {C_MD_CODE, "$warm default"},
    {C_MD_CODEBLOCK, "default $code"},
    {C_MD_CODELANG, "$muted $code"},
    {C_MD_QUOTE, "$subtle default"},
    {C_MD_BULLET, "$accent default"},
    {C_MD_RULE, "$frame default"},
    {C_MD_TABLE, "$frame default"},
    {C_MD_LINK, "$accent default"},
    {C_MD_EMPH, "default default"},
    {C_MD_STRONG, "default default bold"},
    {C_SYN_KW, "$accent $code"},
    {C_SYN_TYPE, "$good $code"},
    {C_SYN_STR, "$warm $code"},
    {C_SYN_COM, "$muted $code"},
    {C_SYN_NUM, "$accent2 $code"},
    {C_SYN_PRE, "$accent2 $code"},
    {C_SYN_FN, "$light $code"},
    {C_SYN_PUNCT, "$subtle $code"},
    {C_DIFF_ADD, "$good $addbg"},
    {C_DIFF_DEL, "$bad $delbg"},
    {C_DIFF_HUNK, "$accent2 default"},
    {C_DIFF_CTX, "$subtle default"},
    {C_DIFF_HDR, "$muted default"},
    {C_DIFF_LNO, "$frame default"},
};

static int slot_fg[C__COUNT], slot_bg[C__COUNT], slot_at[C__COUNT], slot_attr[C__COUNT];

#define MAX_PAIRS 255
static int pair_fg[MAX_PAIRS + 1], pair_bg[MAX_PAIRS + 1];
static int npairs;

static int index_rgb(int i)
{
    static const int base[16] = {0x000000, 0xcd0000, 0x00cd00, 0xcdcd00, 0x0000ee, 0xcd00cd,
                                 0x00cdcd, 0xe5e5e5, 0x7f7f7f, 0xff0000, 0x00ff00, 0xffff00,
                                 0x5c5cff, 0xff00ff, 0x00ffff, 0xffffff};
    if (i < 16) return base[i];
    if (i < 232) {
        i -= 16;
        static const int lv[6] = {0, 95, 135, 175, 215, 255};
        return lv[i / 36] << 16 | lv[(i / 6) % 6] << 8 | lv[i % 6];
    }
    int g = 8 + (i - 232) * 10;
    return g << 16 | g << 8 | g;
}

static int rgb_dist(int a, int b)
{
    int dr = ((a >> 16) & 255) - ((b >> 16) & 255);
    int dg = ((a >> 8) & 255) - ((b >> 8) & 255);
    int db = (a & 255) - (b & 255);
    return dr * dr * 3 + dg * dg * 4 + db * db * 2;
}

static int nearest_index(int rgb, int from, int to)
{
    int best = from, bd = 1 << 30;
    for (int i = from; i < to; i++) {
        int d = rgb_dist(rgb, index_rgb(i));
        if (d < bd) {
            bd = d;
            best = i;
        }
    }
    return best;
}

static int resolve(int c, int is_bg, int *attr)
{
    if (c < 0) return -1;
    int rgb = c & UI_RGB ? c & 0xffffff : -1;
    switch (depth) {
    case DEPTH_DIRECT:
        if (rgb < 0) {
            if (c < 8) return c;
            rgb = index_rgb(c);
        }
        return rgb < 8 ? 8 : rgb;
    case DEPTH_256:
        if (rgb < 0) return c;
        return nearest_index(rgb, 16, 256);
    default: {
        int i = rgb >= 0 ? nearest_index(rgb, 0, 16) : c;
        if (i >= 16) i = nearest_index(index_rgb(i), 0, 16);
        if (i >= COLORS) {
            if (!is_bg && attr) *attr |= A_BOLD;
            i = i == 8 ? (is_bg ? -1 : 0) : i - 8;
            if (i == -1 && is_bg && attr) *attr |= A_REVERSE;
        }
        return i;
    }
    }
}

static int token_value(const char *n)
{
    for (size_t i = 0; i < ARRAY_LEN(tokens); i++)
        if (!strcmp(tokens[i].name, n)) {
            /* backgrounds that are only tints have no ANSI equivalent */
            if (theme_terminal || depth == DEPTH_16) {
                if (!strcmp(n, "code") || !strcmp(n, "addbg") || !strcmp(n, "delbg")) return -1;
                return tokens[i].ansi;
            }
            if (depth == DEPTH_256) return tokens[i].c256;
            return UI_RGB | tokens[i].rgb;
        }
    return -1;
}

static int pair_for(int fg, int bg)
{
    for (int i = 1; i <= npairs; i++)
        if (pair_fg[i] == fg && pair_bg[i] == bg) return i;
    if (npairs >= MAX_PAIRS || npairs + 1 >= COLOR_PAIRS) return 0;
    int p = ++npairs;
    pair_fg[p] = fg;
    pair_bg[p] = bg;
#if defined(NCURSES_EXT_COLORS) && NCURSES_EXT_COLORS
    init_extended_pair(p, fg, bg);
#else
    init_pair((short)p, (short)fg, (short)bg);
#endif
    return p;
}

static void parse_style(int slot, const char *spec)
{
    char *dup = xstrdup(spec), *save = NULL;
    int fg = -1, bg = -1, attr = 0, ncol = 0;
    for (char *w = strtok_r(dup, " ", &save); w; w = strtok_r(NULL, " ", &save)) {
        if (!strcmp(w, "bold")) attr |= A_BOLD;
        else if (!strcmp(w, "underline")) attr |= A_UNDERLINE;
        else if (!strcmp(w, "reverse")) attr |= A_REVERSE;
        else if (!strcmp(w, "italic")) attr |= A_ITALIC;
        else {
            int c = w[0] == '$' ? token_value(w + 1) : -1;
            if (ncol == 0) fg = c;
            else if (ncol == 1) bg = c;
            ncol++;
        }
    }
    free(dup);
    if (has_colors()) {
        int f = resolve(fg, 0, &attr), b = resolve(bg, 1, &attr);
        slot_fg[slot] = f;
        slot_bg[slot] = b;
        slot_at[slot] = attr;
        slot_attr[slot] = (int)COLOR_PAIR(pair_for(f, b)) | attr;
    } else {
        slot_fg[slot] = slot_bg[slot] = -1;
        if (bg >= 0) attr |= A_REVERSE;
        slot_at[slot] = attr;
        slot_attr[slot] = attr;
    }
}

int sty(int slot) { return slot > 0 && slot < C__COUNT ? slot_attr[slot] : 0; }

int sty_on(int slot, int bgslot)
{
    if (slot <= 0 || slot >= C__COUNT) slot = C_NORMAL;
    if (bgslot <= 0 || bgslot >= C__COUNT) return sty(slot);
    if (!has_colors()) return slot_at[slot] | A_REVERSE;
    int at = slot_at[slot] & ~A_REVERSE;
    return (int)COLOR_PAIR(pair_for(slot_fg[slot], slot_bg[bgslot])) | at | (slot_at[bgslot] & A_REVERSE);
}

int fx_attr(int fx)
{
    int a = 0;
    if (fx & FX_BOLD) a |= A_BOLD;
    if (fx & FX_ITALIC) a |= A_ITALIC;
    if (fx & FX_UNDERLINE) a |= A_UNDERLINE;
    if (fx & FX_REVERSE) a |= A_REVERSE;
    if (fx & (FX_DIM | FX_STRIKE)) a |= A_DIM; /* curses cannot strike */
    return a;
}

/* ---- the palette without curses ----------------------------------------- */

int ui_ansi_level(void)
{
    const char *term = getenv("TERM"), *ct = getenv("COLORTERM"), *want = getenv("NA_DEPTH");
    if (!term || !*term || !strcmp(term, "dumb")) return UI_PLAIN;
    if (want && !strcmp(want, "16")) return UI_ANSI16;
    if (want && !strcmp(want, "256")) return UI_ANSI256;
    if (want && (str_ieq(want, "truecolor") || str_ieq(want, "24bit"))) return UI_TRUECOLOR;
    if ((ct && (strstr(ct, "truecolor") || strstr(ct, "24bit"))) || strstr(term, "direct")) return UI_TRUECOLOR;
    if (!strncmp(term, "xterm", 5) || strstr(term, "256")) return UI_ANSI256;
    return UI_ANSI16;
}

static void sgr_color(strbuf *b, const char *name, int is_bg, int level)
{
    const token_t *t = NULL;
    for (size_t i = 0; i < ARRAY_LEN(tokens); i++)
        if (!strcmp(tokens[i].name, name)) t = &tokens[i];
    if (!t) return;
    const char *nt = getenv("NA_THEME");
    if (level == UI_ANSI16 || (nt && str_ieq(nt, "terminal"))) {
        if (is_bg && (!strcmp(name, "code") || !strcmp(name, "addbg") || !strcmp(name, "delbg"))) return;
        sb_printf(b, ";%d", (t->ansi < 8 ? 30 + t->ansi : 82 + t->ansi) + (is_bg ? 10 : 0));
    } else if (level == UI_ANSI256) {
        sb_printf(b, ";%d;5;%d", is_bg ? 48 : 38, t->c256);
    } else {
        sb_printf(b, ";%d;2;%d;%d;%d", is_bg ? 48 : 38, t->rgb >> 16 & 255, t->rgb >> 8 & 255, t->rgb & 255);
    }
}

void ui_sgr(strbuf *b, int slot, int bgslot, int fx, int level)
{
    if (level == UI_PLAIN) return;
    sb_add(b, "\033[0");
    for (size_t i = 0; i < ARRAY_LEN(color_defs); i++) {
        int is_slot = color_defs[i].slot == slot, is_bg = color_defs[i].slot == (bgslot > 0 ? bgslot : slot);
        if (!is_slot && !is_bg) continue;
        char *dup = xstrdup(color_defs[i].def), *save = NULL;
        int ncol = 0;
        for (char *w = strtok_r(dup, " ", &save); w; w = strtok_r(NULL, " ", &save)) {
            if (!strcmp(w, "bold")) fx |= is_slot ? FX_BOLD : 0;
            else if (!strcmp(w, "underline")) fx |= is_slot ? FX_UNDERLINE : 0;
            else {
                if (*w == '$' && (ncol ? is_bg : is_slot)) sgr_color(b, w + 1, ncol, level);
                ncol++;
            }
        }
        free(dup);
    }
    static const struct { int fx, code; } at[] = {{FX_BOLD, 1}, {FX_DIM, 2}, {FX_ITALIC, 3},
                                                  {FX_UNDERLINE, 4}, {FX_REVERSE, 7}, {FX_STRIKE, 9}};
    for (size_t i = 0; i < ARRAY_LEN(at); i++)
        if (fx & at[i].fx) sb_printf(b, ";%d", at[i].code);
    sb_addc(b, 'm');
}

/* ---- glyphs ------------------------------------------------------------ */

glyphs_t G;

static const glyphs_t glyphs_unicode = {
    "─", "│", "╭", "╮", "╰", "╯", "├", "┤", "┬", "┴", "▌", "●", "○", "·", "┃", "…",
    "•", "›", "✓", "✗", "─", "│", "▾", "▸"};
static const glyphs_t glyphs_ascii = {
    "-", "|", "+", "+", "+", "+", "+", "+", "+", "+", ">", "*", "o", "-", "#", "..",
    "*", ">", "+", "x", "-", "|", "v", ">"};

void ui_glyphs(int ascii) { G = ascii ? glyphs_ascii : glyphs_unicode; }

const char *spinner(long long t)
{
    /* a circle whose dark half turns round */
    static const char *const u[] = {"\u25d0", "\u25d3", "\u25d1", "\u25d2"};
    static const char *const a[] = {"|", "/", "-", "\\"};
    if (G.h[0] == '-') return a[(t / 150) % 4];
    return u[(t / 150) % 4];
}

/* ---- drawing helpers --------------------------------------------------- */

static int clip_top, clip_bot; /* clip_bot 0: no clip */

void ui_clip_rows(int top, int bot)
{
    clip_top = top;
    clip_bot = bot;
}

static int clipped(int y) { return clip_bot && (y < clip_top || y >= clip_bot); }

int put_strn(int y, int x, int w, int attr, const char *s, size_t n)
{
    if (w <= 0 || !s || y < 0 || y >= LINES || x >= COLS) return 0;
    /* a clipped row still reports its width, so that layouts stay the same */
    if (clipped(y)) {
        char *t = xstrndup(s, n);
        int sw = u8_width(t);
        free(t);
        return sw < w ? sw : w;
    }
    if (x + w > COLS) w = COLS - x;
    attrset(attr);
    move(y, x);
    int used = 0;
    const char *p = s, *end = s + n;
    while (p < end && *p && used < w) {
        unsigned char c = (unsigned char)*p;
        if (c < 0x20 || c == 0x7f) {
            if (c == '\t') {
                int sp = 4 - (used % 4);
                while (sp-- > 0 && used < w) {
                    addch(' ');
                    used++;
                }
            } else {
                addch(' ');
                used++;
            }
            p++;
            continue;
        }
        const char *q = p;
        while (q < end && *q && (unsigned char)*q >= 0x20 && *q != 0x7f) q++;
        char *run = xstrndup(p, (size_t)(q - p));
        int u;
        size_t nb = u8_fit(run, w - used, &u);
        if (nb) addnstr(run, (int)nb);
        free(run);
        used += u;
        if (p + nb < q) break;
        p = q;
    }
    attrset(A_NORMAL);
    return used;
}

int put_str(int y, int x, int w, int attr, const char *s)
{
    return s ? put_strn(y, x, w, attr, s, strlen(s)) : 0;
}

int put_str_ell(int y, int x, int w, int attr, const char *s)
{
    if (w <= 0 || !s) return 0;
    if (u8_width(s) <= w && !strchr(s, '\n')) return put_str(y, x, w, attr, s);
    const char *nl = strchr(s, '\n');
    char *one = nl ? xstrndup(s, (size_t)(nl - s)) : xstrdup(s);
    int ew = u8_width(G.ell);
    int used;
    if (u8_width(one) <= w - ew) used = put_str(y, x, w, attr, one);
    else used = put_str(y, x, w - ew, attr, one);
    used += put_str(y, x + used, ew, attr, G.ell);
    free(one);
    return used;
}

void put_str_right(int y, int x, int w, int attr, const char *s)
{
    int sw = u8_width(s);
    if (sw > w) sw = w;
    put_str(y, x + w - sw, sw, attr, s);
}

void fill(int y, int x, int w, int attr)
{
    if (w <= 0 || y < 0 || y >= LINES || clipped(y)) return;
    if (x + w > COLS) w = COLS - x;
    attrset(attr);
    mvhline(y, x, ' ', w);
    attrset(A_NORMAL);
}

void hline_u(int y, int x, int w, int attr, const char *g)
{
    if (w <= 0 || y < 0 || y >= LINES) return;
    attrset(attr);
    move(y, x);
    for (int i = 0; i < w && x + i < COLS; i++) addstr(g);
    attrset(A_NORMAL);
}

void vline_u(int y, int x, int h, int attr, const char *g)
{
    attrset(attr);
    for (int i = 0; i < h; i++)
        if (y + i >= 0 && y + i < LINES) mvaddstr(y + i, x, g);
    attrset(A_NORMAL);
}

void box_u(int y, int x, int h, int w, int attr)
{
    if (w < 2 || h < 2) return;
    attrset(attr);
    mvaddstr(y, x, G.tl);
    for (int i = 1; i < w - 1; i++) addstr(G.h);
    addstr(G.tr);
    for (int i = 1; i < h - 1; i++) {
        mvaddstr(y + i, x, G.v);
        mvaddstr(y + i, x + w - 1, G.v);
    }
    mvaddstr(y + h - 1, x, G.bl);
    for (int i = 1; i < w - 1; i++) addstr(G.h);
    addstr(G.br);
    attrset(A_NORMAL);
}

int edge_text(int y, int x, int w, int attr, const char *s)
{
    if (str_empty(s) || w < 3) return 0;
    int used = put_str(y, x, 1, sty(C_BORDER), " ");
    used += put_str_ell(y, x + used, w - 2, attr, s);
    used += put_str(y, x + used, 1, sty(C_BORDER), " ");
    return used;
}

int edge_text_right(int y, int xend, int w, int attr, const char *s)
{
    if (str_empty(s)) return 0;
    int tw = NA_MIN(u8_width(s) + 2, w);
    return edge_text(y, xend - tw, tw, attr, s);
}

int put_pill(int y, int x, int w, int slot, const char *label)
{
    char *t = xasprintf(" %s ", label);
    int used = put_str(y, x, w, sty(slot), t);
    free(t);
    return used;
}

int hints_width(const char *const *kv)
{
    int used = 0;
    for (int i = 0; kv[i] && kv[i + 1]; i += 2)
        used += u8_width(kv[i]) + 1 + u8_width(kv[i + 1]) + (used ? 3 : 0);
    return used;
}

int put_hints(int y, int x, int w, const char *const *kv)
{
    int used = 0;
    for (int i = 0; kv[i] && kv[i + 1]; i += 2) {
        int need = u8_width(kv[i]) + 1 + u8_width(kv[i + 1]) + (used ? 3 : 0);
        if (used + need > w) continue; /* a shorter later one may still fit */
        if (used) used += put_str(y, x + used, 3, sty(C_HINT), "   ");
        used += put_str(y, x + used, w - used, sty(C_HINT_KEY), kv[i]);
        used += put_str(y, x + used, w - used, sty(C_HINT), " ");
        used += put_str(y, x + used, w - used, sty(C_HINT), kv[i + 1]);
    }
    return used;
}

void draw_scroll_edge(int y, int x, int h, long top, long total)
{
    if (total <= h || h < 2) return;
    int thumb = (int)NA_MAX(1, (long)h * h / total);
    long range = total - h;
    int pos = range > 0 ? (int)((long)(h - thumb) * top / range) : 0;
    for (int i = 0; i < thumb && pos + i < h; i++) put_str(y + pos + i, x, 1, sty(C_ACCENT), G.thumb);
}

/* ======================================================================
 * keys and mouse
 * ====================================================================== */

static mouse_ev last_mouse;
static int mouse_on, mouse_down;
static int click_count, click_y, click_x;
static long long click_ms;
static int wake_fd = -1;
static strbuf paste;

const mouse_ev *ui_last_mouse(void) { return &last_mouse; }
const char *ui_paste_text(void) { return sb_str(&paste); }
void ui_set_wake_fd(int fd) { wake_fd = fd; }

static int mouse_event(int y, int x, int wheel, int button, int press, int release, int motion, int mods)
{
    mouse_ev *ev = &last_mouse;
    memset(ev, 0, sizeof(*ev));
    ev->y = y;
    ev->x = x;
    ev->mods = mods;
    if (wheel) {
        ev->type = wheel < 0 ? MB_WHEEL_UP : MB_WHEEL_DOWN;
        return 1;
    }
    if (motion) {
        if (!mouse_down) return 0;
        ev->type = MB_DRAG;
        return 1;
    }
    if (button == 2 && press) {
        ev->type = MB_MIDDLE;
        return 1;
    }
    if (button == 3 && press) {
        ev->type = MB_RIGHT;
        return 1;
    }
    if (button != 1) return 0;
    if (press) {
        long long t = now_ms();
        if (t - click_ms < 400 && y == click_y && abs(x - click_x) <= 1) click_count++;
        else click_count = 1;
        click_ms = t;
        click_y = y;
        click_x = x;
        mouse_down = press == 1;
        ev->type = click_count >= 3 ? MB_CLICK3 : click_count == 2 ? MB_CLICK2 : MB_PRESS;
        return 1;
    }
    if (release) {
        mouse_down = 0;
        ev->type = MB_RELEASE;
        return 1;
    }
    return 0;
}

static int mouse_translate(void)
{
    MEVENT me;
    if (getmouse(&me) != OK) return 0;
    mmask_t b = me.bstate;
    int mods = (b & BUTTON_SHIFT ? 1 : 0) | (b & BUTTON_CTRL ? 2 : 0) | (b & BUTTON_ALT ? 4 : 0);
    int wheel = (b & BUTTON4_PRESSED) ? -1 : 0;
#ifdef BUTTON5_PRESSED
    if (b & BUTTON5_PRESSED) wheel = 1;
#endif
    if (wheel) return mouse_event(me.y, me.x, wheel, 0, 0, 0, 0, mods);
    if (b & (BUTTON2_PRESSED | BUTTON2_CLICKED)) return mouse_event(me.y, me.x, 0, 2, 1, 0, 0, mods);
    if (b & (BUTTON3_PRESSED | BUTTON3_CLICKED)) return mouse_event(me.y, me.x, 0, 3, 1, 0, 0, mods);
    if (b & (BUTTON1_PRESSED | BUTTON1_CLICKED | BUTTON1_DOUBLE_CLICKED))
        return mouse_event(me.y, me.x, 0, 1, (b & BUTTON1_PRESSED) ? 1 : 2, 0, 0, mods);
    if (b & BUTTON1_RELEASED) return mouse_event(me.y, me.x, 0, 1, 0, 1, 0, mods);
    if (b & REPORT_MOUSE_POSITION) return mouse_event(me.y, me.x, 0, 1, 0, 0, 1, mods);
    return 0;
}

/* a mouse report or paste that curses did not recognise, after "ESC [":
 * 1 mouse event, 2 paste, 0 ignore, -1 not ours (c pushed back) */
static int raw_seq(wint_t c)
{
    if (c == '<') { /* SGR: ESC [ < b ; x ; y M|m */
        int v[3] = {0, 0, 0}, k = 0;
        for (int n = 0; n < 24; n++) {
            wint_t d;
            timeout(50);
            if (get_wch(&d) == ERR) return 0;
            if (d >= '0' && d <= '9') v[k] = v[k] * 10 + (int)(d - '0');
            else if (d == ';' && k < 2) k++;
            else if (d == 'M' || d == 'm') {
                int b = v[0], mods = (b & 4 ? 1 : 0) | (b & 16 ? 2 : 0) | (b & 8 ? 4 : 0);
                if (b & 64) return d == 'M' ? mouse_event(v[2] - 1, v[1] - 1, b & 1 ? 1 : -1, 0, 0, 0, 0, mods) : 0;
                int btn = (b & 3) + 1;
                if (b & 32) return mouse_event(v[2] - 1, v[1] - 1, 0, btn, 0, 0, 1, mods);
                return mouse_event(v[2] - 1, v[1] - 1, 0, btn, d == 'M', d == 'm', 0, mods);
            } else return 0;
        }
        return 0;
    }
    if (c == 'M') { /* X10: ESC [ M b x y */
        wint_t r[3];
        for (int n = 0; n < 3; n++) {
            timeout(50);
            if (get_wch(&r[n]) == ERR) return 0;
        }
        int b = (int)r[0] - 32, x = (int)r[1] - 33, y = (int)r[2] - 33;
        int mods = (b & 4 ? 1 : 0) | (b & 16 ? 2 : 0) | (b & 8 ? 4 : 0);
        if (b & 64) return mouse_event(y, x, b & 1 ? 1 : -1, 0, 0, 0, 0, mods);
        if (b & 32) return mouse_event(y, x, 0, 1, 0, 0, 1, mods);
        if ((b & 3) == 3) return mouse_event(y, x, 0, 1, 0, 1, 0, mods);
        return mouse_event(y, x, 0, (b & 3) + 1, 1, 0, 0, mods);
    }
    if (c >= '0' && c <= '9') {
        /* CSI parameters: "200~" starts a bracketed paste */
        char buf[16];
        int n = 0;
        buf[n++] = (char)c;
        wint_t d = 0;
        for (;;) {
            timeout(50);
            if (get_wch(&d) == ERR) return 0;
            if (d >= 0x40 && d <= 0x7e) break;
            if (n < 15) buf[n++] = (char)d;
        }
        buf[n] = 0;
        if (d == '~' && !strcmp(buf, "200")) {
            sb_clear(&paste);
            /* until ESC [ 2 0 1 ~ */
            for (;;) {
                timeout(1000);
                wint_t ch;
                int r = get_wch(&ch);
                if (r == ERR) break;
                if (r == KEY_CODE_YES) continue;
                if (ch < 0x80) sb_addc(&paste, (char)ch);
                else {
                    char mb[MB_LEN_MAX];
                    mbstate_t st;
                    memset(&st, 0, sizeof(st));
                    size_t k = wcrtomb(mb, (wchar_t)ch, &st);
                    if (k != (size_t)-1) sb_addn(&paste, mb, k);
                }
                if (paste.len >= 6 && !memcmp(paste.s + paste.len - 6, "\033[201~", 6)) {
                    paste.len -= 6;
                    paste.s[paste.len] = 0;
                    break;
                }
            }
            /* \r from some terminals */
            for (size_t i = 0; i < paste.len; i++)
                if (paste.s[i] == '\r') paste.s[i] = '\n';
            return 2;
        }
        return 0; /* an unknown key: drop it rather than typing its tail */
    }
    unget_wch((wchar_t)c);
    return -1;
}

static volatile sig_atomic_t quit_flag;

void ui_request_quit(void) { quit_flag = 1; }
int ui_quitting(void) { return quit_flag; }

/* the terminal is gone (hang-up, error, closed): nothing can be read
 * any more, so waiting for a key would return at once forever */
static int tty_gone(short revents)
{
    if (revents & (POLLHUP | POLLERR | POLLNVAL)) {
        quit_flag = 1;
        return 1;
    }
    return 0;
}

int ui_getkey(int timeout_ms)
{
    for (;;) {
        if (quit_flag) return KQUIT;
        if (wake_fd >= 0 && timeout_ms != 0) {
            /* wait for a key or a wake-up from another thread */
            struct pollfd pf[2] = {{0, POLLIN, 0}, {wake_fd, POLLIN, 0}};
            int pr = poll(pf, 2, timeout_ms);
            if (pr < 0) {
                /* a signal; SIGWINCH queues KEY_RESIZE inside curses, which
                 * poll on stdin does not see: ask for it now, so the new
                 * size is drawn at once and not a second later */
                if (quit_flag) return KQUIT;
                timeout(0);
                wint_t c;
                int rr = get_wch(&c);
                if (rr == KEY_CODE_YES && c == KEY_RESIZE) return KEY_RESIZE;
                if (rr == KEY_CODE_YES) ungetch((int)c);
                else if (rr == OK) unget_wch(c);
                return -1;
            }
            if (pr == 0) return -1;
            if (tty_gone(pf[0].revents)) return KQUIT;
            if (!(pf[0].revents & POLLIN)) return -1;
            timeout(0);
        } else {
            timeout(timeout_ms);
        }
        wint_t ch;
        int r = get_wch(&ch);
        if (r == ERR) {
            struct pollfd p0 = {0, POLLIN, 0};
            if (poll(&p0, 1, 0) > 0 && tty_gone(p0.revents)) return KQUIT;
            return quit_flag ? KQUIT : -1;
        }
        if (r == KEY_CODE_YES) {
            static int kprv3 = -2, knxt3 = -2;
            if (kprv3 == -2) {
                /* Alt+PgUp/PgDn as xterm and most others send them, when
                 * the terminal description knows them (kPRV3, kNXT3) */
                kprv3 = key_defined("\033[5;3~");
                knxt3 = key_defined("\033[6;3~");
            }
            if (kprv3 > 0 && (int)ch == kprv3) return KMETA | KEY_PPAGE;
            if (knxt3 > 0 && (int)ch == knxt3) return KMETA | KEY_NPAGE;
            if ((int)ch > KEY_MAX && ch != KEY_MOUSE && ch != KEY_RESIZE) {
                /* extended keys share numbers with real characters (C-Up was
                 * inserted as a letter): Ctrl+arrows by name, the rest out
                 * of the way */
                static int cu = -2, cd, cl, cr;
                if (cu == -2) {
                    cu = key_defined("\033[1;5A");
                    cd = key_defined("\033[1;5B");
                    cr = key_defined("\033[1;5C");
                    cl = key_defined("\033[1;5D");
                }
                if (cu > 0 && (int)ch == cu) return KCTRL_UP;
                if (cd > 0 && (int)ch == cd) return KCTRL_DOWN;
                if (cl > 0 && (int)ch == cl) return KCTRL_LEFT;
                if (cr > 0 && (int)ch == cr) return KCTRL_RIGHT;
                return KEXT | (int)ch;
            }
            if (ch == KEY_MOUSE) {
                if (mouse_translate()) return KMOUSE;
                timeout_ms = 0;
                continue;
            }
            if (ch == KEY_BACKSPACE) return 127;
            if (ch == KEY_ENTER) return '\r';
            return (int)ch;
        }
        if (ch == 27) {
            timeout(40);
            wint_t c2;
            int r2 = get_wch(&c2);
            if (r2 == ERR) return 27;
            if (r2 == KEY_CODE_YES) return KMETA | (int)c2;
            if (c2 == 27) return 27;
            if (c2 == '[') {
                timeout(100);
                wint_t c3;
                int r3 = get_wch(&c3);
                if (r3 == OK) {
                    int m = raw_seq(c3);
                    if (m == 1) return KMOUSE;
                    if (m == 2) return KPASTE;
                    if (m == 0) {
                        timeout_ms = 0;
                        continue;
                    }
                } else if (r3 == KEY_CODE_YES) {
                    ungetch((int)c3);
                }
            }
            if (c2 == 'O') {
                /* SS3 keys curses did not know */
                timeout(40);
                wint_t c3;
                if (get_wch(&c3) == OK) {
                    timeout_ms = 0;
                    continue;
                }
            }
            if (c2 == '\r' || c2 == '\n') return KMETA | '\r';
            return KMETA | (int)c2;
        }
        if (ch == '\n') return CTRL('j');
        if (ch == 8) return CTRL('h');
        return (int)ch;
    }
}

/* ======================================================================
 * selection / clipboard
 * ====================================================================== */

static char *last_copy;

static const char *copy_cmd(int clipboard)
{
    if (getenv("WAYLAND_DISPLAY") && have_prog("wl-copy")) return clipboard ? "wl-copy" : "wl-copy --primary";
    if (getenv("DISPLAY")) {
        if (have_prog("xclip")) return clipboard ? "xclip -selection clipboard -in" : "xclip -selection primary -in";
        if (have_prog("xsel")) return clipboard ? "xsel --clipboard --input" : "xsel --primary --input";
    }
    return NULL;
}

void ui_copy(const char *text, int clipboard)
{
    if (!text) return;
    free(last_copy);
    last_copy = xstrdup(text);
    const char *cmd = copy_cmd(clipboard);
    int use_osc = !cmd;
    if (cmd) {
        /* xclip keeps running while it owns the selection: detach it */
        char *full = xasprintf("(%s) >/dev/null 2>&1", cmd);
        FILE *f = popen(full, "w");
        if (f) {
            fputs(text, f);
            if (pclose(f) != 0) use_osc = 1;
        } else {
            use_osc = 1;
        }
        free(full);
    }
    if (use_osc) {
        char *b64 = base64_encode((const unsigned char *)text, strlen(text));
        printf("\033]52;%c;%s\a", clipboard ? 'c' : 'p', b64);
        fflush(stdout);
        free(b64);
    }
}

char *ui_paste_primary(void)
{
    const char *cmd = NULL;
    if (getenv("WAYLAND_DISPLAY") && have_prog("wl-paste")) cmd = "wl-paste --primary --no-newline";
    else if (getenv("DISPLAY") && have_prog("xclip")) cmd = "xclip -selection primary -out";
    else if (getenv("DISPLAY") && have_prog("xsel")) cmd = "xsel --primary --output";
    if (cmd) {
        char *full = xasprintf("(%s) 2>/dev/null", cmd);
        FILE *f = popen(full, "r");
        free(full);
        if (f) {
            strbuf b;
            sb_init(&b);
            char buf[4096];
            size_t n;
            while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && b.len < (1 << 20)) sb_addn(&b, buf, n);
            int st = pclose(f);
            if (st == 0 && b.len) {
                char *s = u8_sanitize(b.s, b.len);
                sb_free(&b);
                return s;
            }
            sb_free(&b);
        }
    }
    return last_copy ? xstrdup(last_copy) : NULL;
}

/* ======================================================================
 * lifecycle
 * ====================================================================== */

void ui_locale(void)
{
    setlocale(LC_ALL, "");
    /* LANG=C: the text is UTF-8 all the same */
    if (MB_CUR_MAX == 1 && !setlocale(LC_CTYPE, "C.UTF-8")) setlocale(LC_CTYPE, "en_US.UTF-8");
    /* "0.7" in the configuration and the settings, also where people write 0,7 */
    setlocale(LC_NUMERIC, "C");
}

void ui_mouse_enable(int on)
{
    if (on) {
        mousemask(ALL_MOUSE_EVENTS | REPORT_MOUSE_POSITION, NULL);
        mouseinterval(0);
        refresh();
        /* button-event tracking: motion only while a button is held */
        printf("\033[?1002h\033[?1006h");
    } else if (mouse_on) {
        printf("\033[?1002l\033[?1003l\033[?1006l");
        mousemask(0, NULL);
    }
    fflush(stdout);
    mouse_on = on;
}

int ui_mouse_is_on(void) { return mouse_on; }

static SCREEN *open_direct(void)
{
    const char *term = getenv("TERM");
    const char *want = getenv("NA_DEPTH");
    if (!term || strstr(term, "direct") || theme_terminal) return NULL;
    if (want && (!strcmp(want, "256") || !strcmp(want, "16"))) return NULL;
    const char *ct = getenv("COLORTERM");
    int truec = (want && (str_ieq(want, "truecolor") || str_ieq(want, "24bit"))) ||
                (ct && (strstr(ct, "truecolor") || strstr(ct, "24bit"))) || !strncmp(term, "xterm", 5);
    if (!truec) return NULL;
    char base[64];
    snprintf(base, sizeof(base), "%s", term);
    char *dash = strstr(base, "-256color");
    if (!dash) dash = strstr(base, "-color");
    if (dash) *dash = 0;
    const char *cands[2] = {base, !strncmp(term, "xterm", 5) ? "xterm" : NULL};
    for (int i = 0; i < 2; i++) {
        if (!cands[i]) continue;
        char *name = xasprintf("%s-direct", cands[i]);
        SCREEN *scr = newterm(name, stdout, stdin);
        free(name);
        if (scr) return scr;
    }
    return NULL;
}

static int want_mouse;

void ui_init(int ascii, int mouse)
{
    ui_locale();
    const char *th = getenv("NA_THEME");
    theme_terminal = th && str_ieq(th, "terminal");
    G = (ascii || MB_CUR_MAX == 1) ? glyphs_ascii : glyphs_unicode;
    SCREEN *scr = open_direct();
    if (scr) {
        set_term(scr);
        depth = has_colors() ? DEPTH_DIRECT : DEPTH_16;
    } else {
        initscr();
        if (has_colors()) start_color(); /* COLORS is known only after this */
        /* TERM may already name a direct-colour entry (xterm-direct): its
         * colour numbers are RGB values, not palette indices */
        depth = !has_colors() ? DEPTH_16 : COLORS > 256 && !theme_terminal ? DEPTH_DIRECT : COLORS >= 256 ? DEPTH_256 : DEPTH_16;
    }
    raw();
    noecho();
    nonl();
    keypad(stdscr, TRUE);
    set_escdelay(40);
    curs_set(0);
    meta(stdscr, TRUE);
    if (has_colors()) {
        start_color();
        use_default_colors();
    }
    npairs = 0;
    for (size_t i = 0; i < ARRAY_LEN(color_defs); i++) parse_style(color_defs[i].slot, color_defs[i].def);
    /* a black background, like the rest of the desktop */
    bkgd((chtype)sty(C_NORMAL));
    want_mouse = mouse;
    printf("\033[?2004h"); /* bracketed paste */
    fflush(stdout);
    ui_mouse_enable(mouse);
}

void ui_theme_terminal(int on);
void ui_theme_terminal(int on) { theme_terminal = on; }

void ui_end(void)
{
    if (!isendwin()) {
        ui_mouse_enable(0);
        printf("\033[?2004l");
        fflush(stdout);
        endwin();
    }
}

void ui_suspend(void)
{
    def_prog_mode();
    if (mouse_on) printf("\033[?1002l\033[?1006l");
    printf("\033[?2004l");
    fflush(stdout);
    endwin();
}

void ui_resume(void)
{
    reset_prog_mode();
    ui_force_full_redraw();
    refresh();
    printf("\033[?2004h");
    fflush(stdout);
    if (want_mouse) ui_mouse_enable(1);
}

void ui_force_full_redraw(void) { clearok(curscr, TRUE); }
