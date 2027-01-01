/* nmd.c - a Markdown reader for the terminal, with the renderer and the
 * colours of nuclear-agent
 *
 * It links render.c, ui.c and util.c of the agent, so a file looks exactly
 * as the agent's answers do. A document that fits on the screen is printed
 * and stays in the scrollback; a longer one opens in a pager. Without a
 * terminal on stdout it writes plain text. */
#define _GNU_SOURCE
#include "../src/render.h"
#include "../src/ui.h"
#include "../src/util.h"

#include <curses.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <locale.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef NA_VERSION
#define NA_VERSION "dev"
#endif

#define MAX_TEXT_W 100 /* longer lines are hard to read */

static int opt_width = -1; /* -w: -1 automatic, 0 the whole screen */
static int opt_ascii;

static void usage(FILE *f)
{
    fputs("usage: nmd [options] [file.md | directory | -]\n\n"
          "Renders Markdown in the terminal with the look of nuclear-agent. What fits on\n"
          "the screen is printed, longer files open in a pager. Without a file it reads\n"
          "standard input, or lists the Markdown files below the directory.\n\n"
          "  -p, --pager          always the pager\n"
          "  -n, --no-pager       always print\n"
          "  -w, --width N        text width (default: the screen, at most 100; 0: no limit)\n"
          "  -c, --color WHEN     auto, always or never (default auto; NO_COLOR is honoured)\n"
          "  -l, --lang LANG      show the input as source code in LANG\n"
          "      --ascii          no Unicode line drawing\n"
          "      --no-mouse       leave the mouse to the terminal\n"
          "  -h, --help           this text\n"
          "  -V, --version        the version\n\n"
          "pager keys, as in Emacs: C-s C-r search while you type (again: next match, RET\n"
          "stay, C-g back), C-v M-v page, C-n C-p line, M-< M-> start and end, M-n M-p next\n"
          "and previous heading, M-w copy the selection, C-x C-c quit. Short ones: space/b\n"
          "page, d/u half a page, j/k line, g/G start/end, ]/[ headings, / search, n/N next\n"
          "and previous match, t contents, r reload, q quit. A changed file is reloaded by\n"
          "itself. Dragging with the mouse copies.\n", f);
}

/* ======================================================================
 * the document
 * ====================================================================== */

typedef struct {
    char *path;  /* NULL: standard input */
    char *name;  /* for the title */
    char *text;
    char *lang;  /* source code, not Markdown */
    struct timespec mtime;
    off_t size;
    rlines_t l;
    int width;   /* l was laid out for it */
} doc_t;

/* YAML front matter (--- at the very start) is shown as a code block: as
 * Markdown it would be a rule and a heading */
static char *front_matter(char *t)
{
    if (strncmp(t, "---\n", 4)) return t;
    char *e = strstr(t + 3, "\n---\n");
    if (!e || e == t + 3) return t;
    char *r = xasprintf("```yaml\n%.*s\n```\n%s", (int)(e - t - 4), t + 4, e + 5);
    free(t);
    return r;
}

static int doc_set(doc_t *d, const char *raw, size_t n)
{
    if (is_binary(raw, n)) return -1;
    if (n >= 3 && !memcmp(raw, "\xEF\xBB\xBF", 3)) raw += 3, n -= 3; /* a BOM */
    free(d->text);
    d->text = u8_sanitize(raw, n);
    if (!d->lang) d->text = front_matter(d->text);
    d->width = 0;
    return 0;
}

static int is_md(const char *p)
{
    static const char *const ext[] = {".md", ".markdown", ".mdown", ".mkd", ".mkdn", ".mdx", ".qmd", ".rmd"};
    const char *dot = strrchr(path_base(p), '.');
    for (size_t i = 0; dot && i < ARRAY_LEN(ext); i++)
        if (!strcasecmp(dot, ext[i])) return 1;
    return 0;
}

static int doc_load(doc_t *d)
{
    struct stat st;
    size_t n;
    if (stat(d->path, &st) < 0) return -1;
    char *raw = file_read(d->path, &n);
    if (!raw) return -1;
    d->mtime = st.st_mtim;
    d->size = st.st_size;
    /* a source file is shown as code; anything unknown counts as Markdown */
    if (!d->lang && !is_md(d->path)) {
        const char *l = lang_for_path(d->path);
        if (l && strcasecmp(l, "markdown") && strcasecmp(l, "md")) d->lang = xstrdup(l);
    }
    int r = doc_set(d, raw, n);
    free(raw);
    if (r < 0) errno = EINVAL;
    return r;
}

static void doc_free(doc_t *d)
{
    free(d->path);
    free(d->name);
    free(d->text);
    free(d->lang);
    rl_free(&d->l);
    memset(d, 0, sizeof(*d));
}

static void doc_layout(doc_t *d, int width)
{
    if (width < 1) width = 1;
    if (d->width == width) return;
    rl_clear(&d->l);
    if (d->lang) code_render(d->text, d->lang, width, 1, 1, &d->l);
    else md_render(d->text, width, C_NORMAL, &d->l);
    d->width = width;
}

static int text_width(int avail)
{
    if (opt_width > 0) return NA_MIN(opt_width, avail);
    return opt_width == 0 ? avail : NA_MIN(avail, MAX_TEXT_W);
}

/* ======================================================================
 * printing
 * ====================================================================== */

/* s without what a terminal would act on (DEL and the C1 controls, which
 * are valid UTF-8 and pass u8_sanitize) */
static void add_clean(strbuf *b, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == 0xC2 && i + 1 < n && (unsigned char)s[i + 1] < 0xA0) {
            i++;
            continue;
        }
        if (c >= 0x20 && c != 0x7f) sb_addc(b, (char)c);
    }
}

static int print_doc(doc_t *d, int cols, int level)
{
    int margin = level != UI_PLAIN && cols > 20 ? 2 : 0;
    doc_layout(d, text_width(cols - 2 * margin));
    strbuf b;
    sb_init(&b);
    for (int i = 0; i < d->l.n; i++) {
        const rline_t *l = &d->l.v[i];
        for (int k = 0; k < margin; k++) sb_addc(&b, ' ');
        size_t at = 0, len = strlen(l->text);
        for (int k = 0; k < l->nsp && level != UI_PLAIN; k++) {
            const span_t *s = &l->sp[k];
            if (s->off > at) {
                ui_sgr(&b, C_NORMAL, l->bg, 0, level);
                add_clean(&b, l->text + at, s->off - at);
            }
            ui_sgr(&b, s->slot, l->bg, s->fx, level);
            add_clean(&b, l->text + s->off, s->len);
            at = s->off + s->len;
        }
        if (at < len) add_clean(&b, l->text + at, len - at);
        if (level != UI_PLAIN) {
            if (l->bg) {
                /* the block's background to the full width */
                ui_sgr(&b, l->bg, 0, 0, level);
                for (int w = rl_width(l); w < d->width; w++) sb_addc(&b, ' ');
            }
            sb_add(&b, "\033[0m");
        } else {
            while (b.len && b.s[b.len - 1] == ' ') b.s[--b.len] = 0;
        }
        sb_addc(&b, '\n');
        if (b.len > 1 << 16) {
            if (fwrite(b.s, 1, b.len, stdout) != b.len) break;
            sb_clear(&b);
        }
    }
    if (b.len) fwrite(b.s, 1, b.len, stdout);
    sb_free(&b);
    return fflush(stdout) == 0 && !ferror(stdout) ? 0 : 1;
}

/* ======================================================================
 * the pager
 * ====================================================================== */

typedef struct {
    int line;       /* -1 none */
    size_t off;     /* byte */
} pos_t;

static struct {
    doc_t *d;
    int top;
    char *find;     /* the search text */
    char *msg;      /* shown once in the last row */
    pos_t a, b;     /* the mouse selection */
    pos_t cur;      /* the match the search is at */
    const char *label; /* while searching: shown in the last row with the text */
} P;

static int page_h(void) { return NA_MAX(LINES - 4, 1); } /* bar, frame, hints */
static int text_x(void) { return 2; }

static void say(const char *s)
{
    free(P.msg);
    P.msg = s ? xstrdup(s) : NULL;
}

static void clamp_top(void)
{
    P.top = NA_MAX(0, NA_MIN(P.top, P.d->l.n - page_h()));
}

/* lay out for the screen, keeping the place: the count of unwrapped lines
 * above is the same at every width */
static void relayout(void)
{
    int w = text_width(COLS - 5), logical = 0;
    if (P.d->width != w || !P.d->l.n) {
        for (int i = 0; i < P.top && i < P.d->l.n; i++) logical += !P.d->l.v[i].cont;
        doc_layout(P.d, w);
        int i = 0;
        for (; i < P.d->l.n && logical > 0; i++) logical -= !P.d->l.v[i].cont;
        P.top = i;
        P.a.line = P.cur.line = -1;
    }
    clamp_top();
}

/* 1..3 when line i starts a heading */
static int heading(int i)
{
    const rline_t *l = &P.d->l.v[i];
    if (P.d->lang || l->cont || l->bg || !l->nsp || l->sp[0].off) return 0;
    int s = l->sp[0].slot;
    return s == C_MD_H1 ? 1 : s == C_MD_H2 ? 2 : s == C_MD_H3 ? 3 : 0;
}

/* capitals in the search text make it case sensitive */
static const char *find_in(const char *s)
{
    for (const char *c = P.find; *c; c++)
        if (*c >= 'A' && *c <= 'Z') return strstr(s, P.find);
    return strcasestr(s, P.find);
}

/* the next match after (dir 1) or before (-1) p, also at p itself with
 * here; the result in *out, 0 if there is none up to the end */
static int match_from(pos_t p, int dir, int here, pos_t *out)
{
    if (str_empty(P.find)) return 0;
    for (int i = p.line; i >= 0 && i < P.d->l.n; i += dir) {
        const char *t = P.d->l.v[i].text, *last = NULL;
        for (const char *m = t; (m = find_in(m)); m++) {
            size_t off = (size_t)(m - t);
            if (i == p.line && (dir > 0 ? off < p.off + !here : off + !here > p.off)) {
                if (dir > 0) continue;
                break;
            }
            last = m;
            if (dir > 0) break;
        }
        if (last) {
            *out = (pos_t){i, (size_t)(last - t)};
            return 1;
        }
    }
    return 0;
}

/* go to a match; the page moves only when it is not on the screen */
static void go_match(pos_t p)
{
    P.cur = p;
    if (p.line < P.top || p.line >= P.top + page_h()) P.top = p.line - page_h() / 3;
    clamp_top();
}

/* where a search starts: the current match if it is on the screen, else the
 * edge of the page */
static pos_t search_origin(int dir)
{
    if (P.cur.line >= P.top && P.cur.line < P.top + page_h()) return P.cur;
    if (dir > 0) return (pos_t){P.top, 0};
    return (pos_t){NA_MIN(P.top + page_h(), P.d->l.n) - 1, (size_t)1 << 30};
}

static pos_t doc_edge(int dir)
{
    return dir > 0 ? (pos_t){0, 0} : (pos_t){P.d->l.n - 1, (size_t)1 << 30};
}

/* n and N: the next match of the last search, around the end */
static void search_again(int dir)
{
    pos_t p, from = search_origin(dir);
    int at_match = from.line == P.cur.line && from.off == P.cur.off;
    if (str_empty(P.find)) say("nothing to search for yet (C-s)");
    else if (match_from(from, dir, !at_match, &p)) go_match(p);
    else if (match_from(doc_edge(dir), dir, 1, &p)) {
        go_match(p);
        say("search continued at the other end");
    } else say("not found");
}

static void sel_order(pos_t *a, pos_t *b)
{
    *a = P.a, *b = P.b;
    if (a->line > b->line || (a->line == b->line && a->off > b->off)) *a = P.b, *b = P.a;
}

static void draw_line(int y, int i, int w)
{
    const rline_t *l = &P.d->l.v[i];
    int x = text_x(), cx = x;
    if (l->bg) fill(y, x, w, sty(l->bg));
    for (int k = 0; k < l->nsp; k++) {
        const span_t *s = &l->sp[k];
        int at = (l->bg ? sty_on(s->slot, l->bg) : sty(s->slot)) | fx_attr(s->fx);
        cx += put_strn(y, cx, w - (cx - x), at, l->text + s->off, s->len);
    }
    if (!str_empty(P.find)) {
        size_t fl = strlen(P.find);
        for (const char *m = l->text; (m = find_in(m)); m += fl) {
            int mx = u8_width_n(l->text, (size_t)(m - l->text));
            int here = P.cur.line == i && P.cur.off == (size_t)(m - l->text);
            put_strn(y, x + mx, w - mx, sty(here ? C_BADGE : C_MATCH), m, fl);
        }
    }
    if (P.a.line >= 0) {
        pos_t a, b;
        sel_order(&a, &b);
        if (i >= a.line && i <= b.line) {
            size_t len = strlen(l->text), f = i == a.line ? a.off : 0, t = i == b.line ? b.off : len;
            t = NA_MIN(t, len);
            if (t > f) {
                int mx = u8_width_n(l->text, f);
                put_strn(y, x + mx, w - mx, sty(C_SELECTION), l->text + f, t - f);
            }
        }
    }
}

static void draw(void)
{
    relayout();
    erase();
    int n = P.d->l.n, h = page_h(), W = COLS;
    /* the top bar */
    int x = put_str(0, 0, W, sty(C_BADGE), " nmd ");
    char info[64];
    int last = NA_MIN(P.top + h, n);
    snprintf(info, sizeof(info), "%d%%", n <= h ? 100 : (int)((long)last * 100 / n));
    int iw = u8_width(info) + 2;
    put_str_ell(0, x + 1, W - x - iw - 3, sty(C_ACCENT), P.d->name);
    put_pill(0, NA_MAX(W - iw, 0), iw, last >= n ? C_PILL_OK : C_PILL_INFO, info);
    if (LINES < 4 || W < 8) {
        refresh();
        return;
    }
    /* the frame, with the section the page is in */
    box_u(1, 0, LINES - 2, W, sty(C_BORDER));
    for (int i = NA_MIN(P.top, n - 1); i >= 0; i--)
        if (heading(i)) {
            edge_text(1, 2, W - 6, sty(C_TITLE_FOCUS), P.d->l.v[i].text);
            break;
        }
    for (int i = 0; i < h && P.top + i < n; i++) draw_line(2 + i, P.top + i, W - 4);
    draw_scroll_edge(2, W - 1, h, P.top, n);
    static const char *const keys[] = {"C-s C-r", "search", "C-v M-v", "page", "M-n M-p", "heading",
                                       "t", "contents", "r", "reload", "q", "quit", NULL, NULL};
    if (P.label) {
        int px = 1 + put_str(LINES - 1, 1, W - 2, sty(C_PROMPT), P.label);
        px += put_str(LINES - 1, px, W - px - 1, sty(C_NORMAL), P.find ? P.find : "");
        put_str(LINES - 1, px, 1, sty(C_BADGE), " ");
    } else if (P.msg) {
        put_str_ell(LINES - 1, 1, W - 2, sty(C_WARN), P.msg);
        say(NULL);
    } else {
        put_hints(LINES - 1, 1, W - 2, keys);
    }
    refresh();
}

static void mouse(void);

/* Incremental search as in Emacs: every letter moves to the first match from
 * where the search began, C-s and C-r go on in their direction (past the end
 * when it failed there), with no text yet they take the last one. RET stays,
 * C-g goes back, any other key ends the search and does its work: it is
 * returned (0: none). */
static int isearch(int dir)
{
    static const char *const labels[2][3] = {
        {"I-search backward: ", "Failing I-search backward: ", "Wrapped I-search backward: "},
        {"I-search: ", "Failing I-search: ", "Wrapped I-search: "}};
    char *old = P.find;
    int top0 = P.top, failed = 0, wrapped = 0, key = 0;
    pos_t cur0 = P.cur, start = search_origin(dir), p;
    strbuf b;
    sb_init(&b);
    P.find = NULL;
    P.cur.line = -1;
    for (;;) {
        P.label = labels[dir > 0][failed ? 1 : wrapped ? 2 : 0];
        draw();
        int k = ui_getkey(1000), edited = 0;
        if (k == -1 || k == KEY_RESIZE) continue;
        if (k == KMOUSE && ui_last_mouse()->type != MB_PRESS) {
            mouse();
            clamp_top();
            continue;
        }
        if (k == CTRL('g') || k == 27) {
            free(P.find);
            P.find = old;
            old = NULL;
            P.top = top0;
            P.cur = cur0;
            break;
        }
        if (k == CTRL('s') || k == CTRL('r')) {
            int d = k == CTRL('s') ? 1 : -1, turned = d != dir;
            dir = d;
            if (!b.len) {
                if (str_empty(old)) continue;
                sb_add(&b, old);
                edited = 1;
            } else {
                int found = failed && !turned ? match_from(doc_edge(dir), dir, 1, &p)
                                              : match_from(P.cur.line >= 0 ? P.cur : start, dir, 0, &p);
                if (found && failed && !turned) wrapped = 1;
                failed = !found;
                if (found) {
                    go_match(p);
                    start = p; /* more letters go on from here */
                }
                continue;
            }
        } else if (k == 127 || k == CTRL('h') || k == KEY_BACKSPACE) {
            if (b.len) b.len -= u8_prev_len(b.s, b.len), b.s[b.len] = 0;
            edited = 1;
        } else if (k == KPASTE) {
            const char *t = ui_paste_text();
            sb_addn(&b, t, strcspn(t, "\n"));
            edited = 1;
        } else if (k >= 0x20 && k < 0x110000 && !(k >= KEY_MIN && k <= KEY_MAX)) {
            char mb[8];
            int l = wctomb(mb, (wchar_t)k);
            if (l > 0) sb_addn(&b, mb, (size_t)l);
            edited = 1;
        }
        if (!edited) {
            if (k != '\r' && k != CTRL('j')) key = k;
            break;
        }
        free(P.find);
        P.find = b.len ? xstrdup(b.s) : NULL;
        wrapped = 0;
        failed = b.len && !match_from(start, dir, 1, &p);
        if (b.len && !failed) go_match(p);
        else {
            P.cur.line = -1;
            if (!b.len) P.top = top0;
        }
    }
    P.label = NULL;
    if (!P.find) P.find = old; /* nothing typed: n still repeats the last */
    else free(old);
    sb_free(&b);
    return key;
}

/* a list to choose from, typing filters; the index or -1 */
static int choose(const char *title, const strlist *items, int cur)
{
    strbuf q;
    sb_init(&q);
    int top = 0, res = -1;
    int *map = xcalloc(items->n + 1, sizeof(int));
    for (;;) {
        int n = 0, at = 0;
        for (size_t i = 0; i < items->n; i++)
            if (!q.len || strcasestr(items->v[i], q.s)) {
                if ((int)i <= cur) at = n;
                map[n++] = (int)i;
            }
        int h = page_h();
        top = NA_MAX(0, NA_MIN(NA_MAX(NA_MIN(top, at), at - h + 1), n - h));
        erase();
        int x = put_str(0, 0, COLS, sty(C_BADGE), " nmd ");
        x += 1 + put_str(0, x + 1, COLS - x - 1, sty(C_ACCENT), title);
        if (q.len) put_str_ell(0, x + 2, COLS - x - 2, sty(C_LABEL), q.s);
        box_u(1, 0, LINES - 2, COLS, sty(C_BORDER));
        for (int i = 0; i < h && top + i < n; i++) {
            int sel = top + i == at;
            if (sel) {
                fill(2 + i, 1, COLS - 2, sty(C_SELECTED));
                put_str(2 + i, 1, 1, sty(C_CURSORBAR), G.bar);
            }
            put_str_ell(2 + i, 3, COLS - 5, sty(sel ? C_SELECTED : C_NORMAL), items->v[map[top + i]]);
        }
        if (!n) put_str(2, 3, COLS - 5, sty(C_DIM), "nothing matches");
        draw_scroll_edge(2, COLS - 1, h, top, n);
        static const char *const keys[] = {"RET", "open", "esc", "back", "type", "filter", NULL, NULL};
        put_hints(LINES - 1, 1, COLS - 2, keys);
        refresh();
        int k = ui_getkey(1000);
        if (k == KQUIT || k == 27 || k == CTRL('g') || k == CTRL('c') || k == CTRL('q') || (k == 'q' && !q.len)) break;
        if (k == KMOUSE) {
            const mouse_ev *e = ui_last_mouse();
            if (e->type == MB_WHEEL_UP) k = KEY_UP;
            else if (e->type == MB_WHEEL_DOWN) k = KEY_DOWN;
            else if (e->type == MB_PRESS && e->y >= 2 && e->y < 2 + h && top + e->y - 2 < n) {
                res = map[top + e->y - 2];
                break;
            }
        }
        if (k == '\r' || k == CTRL('j')) {
            if (n) res = map[at];
            if (n) break;
        } else if (k == KEY_UP || k == CTRL('p') || k == CTRL('r')) at--;
        else if (k == KEY_DOWN || k == CTRL('n') || k == CTRL('s')) at++;
        else if (k == KEY_PPAGE || k == (KMETA | 'v')) at -= h;
        else if (k == KEY_NPAGE || k == CTRL('v')) at += h;
        else if (k == KEY_HOME || k == (KMETA | '<')) at = 0;
        else if (k == KEY_END || k == (KMETA | '>')) at = n - 1;
        else if (k == 127 || k == CTRL('h')) {
            if (q.len) q.len -= u8_prev_len(q.s, q.len), q.s[q.len] = 0;
            continue;
        } else if (k >= 0x20 && k < 0x7f) {
            sb_addc(&q, (char)k);
            continue;
        }
        at = NA_MAX(0, NA_MIN(at, n - 1));
        if (n) cur = map[at];
    }
    free(map);
    sb_free(&q);
    return res;
}

static void contents(void)
{
    strlist l;
    sl_init(&l);
    int *at = xcalloc((size_t)P.d->l.n + 1, sizeof(int)), cur = 0;
    for (int i = 0; i < P.d->l.n; i++) {
        int lv = heading(i);
        if (!lv) continue;
        if (i <= P.top) cur = (int)l.n;
        at[l.n] = i;
        sl_push_own(&l, xasprintf("%*s%s", (lv - 1) * 2, "", P.d->l.v[i].text));
    }
    if (!l.n) say("no headings");
    else {
        int c = choose("Contents", &l, cur);
        if (c >= 0) P.top = at[c];
    }
    free(at);
    sl_free(&l);
}

static pos_t mouse_pos(const mouse_ev *e)
{
    pos_t p = {NA_MAX(0, NA_MIN(P.top + e->y - 2, P.d->l.n - 1)), 0};
    if (P.d->l.n) p.off = u8_fit(P.d->l.v[p.line].text, NA_MAX(e->x - text_x(), 0), NULL);
    return p;
}

static void copy_selection(int clipboard)
{
    pos_t a, b;
    sel_order(&a, &b);
    strbuf s;
    sb_init(&s);
    for (int i = a.line; i <= b.line; i++) {
        const char *t = P.d->l.v[i].text;
        size_t len = strlen(t), f = i == a.line ? a.off : 0, e = i == b.line ? NA_MIN(b.off, len) : len;
        if (i > a.line) sb_addc(&s, P.d->l.v[i].cont && !P.d->l.v[i].bg ? ' ' : '\n');
        if (e > f) sb_addn(&s, t + f, e - f);
    }
    if (s.len) ui_copy(s.s, clipboard);
    sb_free(&s);
}

static void mouse(void)
{
    const mouse_ev *e = ui_last_mouse();
    switch (e->type) {
    case MB_WHEEL_UP: P.top -= 3; break;
    case MB_WHEEL_DOWN: P.top += 3; break;
    case MB_PRESS:
        if (!P.d->l.n) break;
        P.a = P.b = mouse_pos(e);
        break;
    case MB_DRAG:
        if (P.a.line < 0) break;
        if (e->y < 2) P.top--;
        else if (e->y >= 2 + page_h()) P.top++;
        clamp_top();
        P.b = mouse_pos(e);
        break;
    case MB_RELEASE:
        if (P.a.line < 0) break;
        if (P.a.line == P.b.line && P.a.off == P.b.off) P.a.line = -1;
        else copy_selection(0);
        break;
    default: break;
    }
}

static void reload(int by_hand)
{
    if (!P.d->path) return;
    struct stat st;
    if (!by_hand && (stat(P.d->path, &st) < 0 ||
                     (st.st_mtim.tv_sec == P.d->mtime.tv_sec && st.st_mtim.tv_nsec == P.d->mtime.tv_nsec &&
                      st.st_size == P.d->size)))
        return;
    int top = P.top; /* the old lines cannot place it: the text changed */
    if (doc_load(P.d) < 0) {
        /* an editor may be replacing it: the next look finds it */
        if (by_hand) say("cannot read the file");
        return;
    }
    doc_layout(P.d, text_width(COLS - 5));
    P.top = top;
    P.a.line = P.cur.line = -1;
    say("reloaded");
}

/* until the user leaves */
static void pager(doc_t *d)
{
    memset(&P, 0, sizeof(P));
    P.d = d;
    P.a.line = P.cur.line = -1;
    for (int next = 0;;) {
        if (!next) draw();
        int k = next ? next : ui_getkey(1000), h = page_h();
        next = 0;
        switch (k) {
        case KQUIT:
        case 'q':
        case 'Q':
        case CTRL('q'):
        case CTRL('c'): goto out; /* C-x C-c too: the C-x does nothing */
        case -1: reload(0); break;
        case KMOUSE: mouse(); break;
        case 27:
        case CTRL('g'):
            free(P.find);
            P.find = NULL;
            P.a.line = P.cur.line = -1;
            break;
        case KMETA | 'w':
            if (P.a.line < 0) say("select with the mouse first");
            else {
                copy_selection(1);
                say("copied to the clipboard");
            }
            break;
        case ' ':
        case 'f':
        case CTRL('v'):
        case CTRL('f'):
        case KEY_NPAGE: P.top += NA_MAX(h - 2, 1); break;
        case 'b':
        case KMETA | 'v':
        case CTRL('b'):
        case KEY_PPAGE: P.top -= NA_MAX(h - 2, 1); break;
        case 'd':
        case CTRL('d'): P.top += NA_MAX(h / 2, 1); break;
        case 'u':
        case CTRL('u'): P.top -= NA_MAX(h / 2, 1); break;
        case 'j':
        case '\r':
        case CTRL('n'):
        case KEY_DOWN: P.top++; break;
        case 'k':
        case CTRL('p'):
        case KEY_UP: P.top--; break;
        case 'g':
        case '<':
        case KMETA | '<':
        case KEY_HOME: P.top = 0; break;
        case 'G':
        case '>':
        case KMETA | '>':
        case KEY_END: P.top = d->l.n; break;
        case KMETA | 'n':
        case ']':
            for (int i = P.top + 1; i < d->l.n; i++)
                if (heading(i)) {
                    P.top = i;
                    break;
                }
            break;
        case KMETA | 'p':
        case '[':
            for (int i = NA_MIN(P.top, d->l.n) - 1; i >= 0; i--)
                if (heading(i)) {
                    P.top = i;
                    break;
                }
            break;
        case 't': contents(); break;
        case 'r':
        case 'R': reload(1); break;
        case CTRL('l'): ui_force_full_redraw(); break;
        case CTRL('z'):
            ui_suspend();
            raise(SIGTSTP);
            ui_resume();
            break;
        case '/':
        case CTRL('s'): next = isearch(1); break;
        case CTRL('r'): next = isearch(-1); break;
        case 'n': search_again(1); break;
        case 'N': search_again(-1); break;
        default: break;
        }
        if (k != -1) clamp_top();
    }
out:
    free(P.find);
    free(P.msg);
    memset(&P, 0, sizeof(P));
}

/* ======================================================================
 * files
 * ====================================================================== */

static void find_files(const char *dir, const char *rel, int depth, strlist *out)
{
    DIR *dp = depth < 8 && out->n < 5000 ? opendir(dir) : NULL;
    if (!dp) return;
    for (struct dirent *e; (e = readdir(dp));) {
        if (e->d_name[0] == '.' || path_ignored_dir(e->d_name)) continue;
        char *p = path_join(dir, e->d_name), *r = path_join(rel, e->d_name);
        struct stat st;
        /* links to directories are not followed: they can form a loop */
        if (lstat(p, &st) == 0) {
            if (S_ISDIR(st.st_mode)) find_files(p, r, depth + 1, out);
            else if (is_md(p) && (S_ISREG(st.st_mode) || S_ISLNK(st.st_mode))) sl_push(out, r);
        }
        free(p);
        free(r);
    }
    closedir(dp);
}

static int browse(const char *dir, int mouse_on)
{
    strlist l;
    sl_init(&l);
    find_files(dir, "", 0, &l);
    sl_sort(&l);
    if (!l.n) {
        fprintf(stderr, "nmd: no Markdown files in %s\n", dir);
        return 1;
    }
    ui_init(opt_ascii, mouse_on);
    int c = 0;
    while (!ui_quitting() && (c = choose("Markdown files", &l, c)) >= 0) {
        doc_t d = {0};
        rl_init(&d.l);
        d.path = path_join(dir, l.v[c]);
        d.name = xstrdup(l.v[c]);
        if (doc_load(&d) == 0) pager(&d);
        doc_free(&d);
    }
    ui_end();
    sl_free(&l);
    return 0;
}

static void on_quit(int sig)
{
    (void)sig;
    ui_request_quit();
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        {"pager", no_argument, 0, 'p'},       {"no-pager", no_argument, 0, 'n'},
        {"width", required_argument, 0, 'w'}, {"color", required_argument, 0, 'c'},
        {"lang", required_argument, 0, 'l'},  {"ascii", no_argument, 0, 1},
        {"no-mouse", no_argument, 0, 2},      {"help", no_argument, 0, 'h'},
        {"version", no_argument, 0, 'V'},     {0, 0, 0, 0}};
    int want = 0, color = 0, mouse_on = 1, c; /* want: 1 pager, -1 print; color: 1 always, -1 never */
    const char *lang = NULL;
    while ((c = getopt_long(argc, argv, "pnw:c:l:hV", opts, NULL)) != -1) {
        switch (c) {
        case 'p': want = 1; break;
        case 'n': want = -1; break;
        case 'w': {
            char *e;
            long v = strtol(optarg, &e, 10);
            if (*e || e == optarg || v < 0 || v > 10000) {
                fprintf(stderr, "nmd: --width needs a number of columns\n");
                return 2;
            }
            opt_width = (int)v;
            break;
        }
        case 'c':
            if (!strcmp(optarg, "always")) color = 1;
            else if (!strcmp(optarg, "never")) color = -1;
            else if (!strcmp(optarg, "auto")) color = 0;
            else {
                fprintf(stderr, "nmd: --color is auto, always or never\n");
                return 2;
            }
            break;
        case 'l': lang = optarg; break;
        case 1: opt_ascii = 1; break;
        case 2: mouse_on = 0; break;
        case 'h': usage(stdout); return 0;
        case 'V': printf("nmd (nuclear-agent) %s\n", NA_VERSION); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (argc - optind > 1) {
        fprintf(stderr, "nmd: one file at a time\n");
        return 2;
    }
    ui_locale();
    ui_glyphs(opt_ascii || MB_CUR_MAX == 1); /* tables are laid out with them */
    /* SIGPIPE keeps its default: "nmd x.md | head" ends quietly */
    struct sigaction sa = {0};
    sa.sa_handler = on_quit;
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);

    const char *arg = optind < argc ? argv[optind] : NULL;
    int out_tty = isatty(1);
    if (!arg && isatty(0)) arg = ".";
    if (arg && strcmp(arg, "-") && dir_exists(arg)) {
        if (!out_tty || !isatty(0)) {
            fprintf(stderr, "nmd: %s is a directory\n", arg);
            return 1;
        }
        return browse(arg, mouse_on);
    }

    doc_t d = {0};
    rl_init(&d.l);
    d.lang = lang ? xstrdup(lang) : NULL;
    int rc = 0;
    if (!arg || !strcmp(arg, "-")) {
        strbuf b;
        sb_init(&b);
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0) sb_addn(&b, buf, n);
        d.name = xstrdup("standard input");
        rc = doc_set(&d, sb_str(&b), b.len);
        if (rc < 0) errno = EINVAL;
        sb_free(&b);
    } else {
        d.path = xstrdup(arg);
        d.name = xstrdup(arg);
        rc = doc_load(&d);
    }
    if (rc < 0) {
        fprintf(stderr, "nmd: %s: %s\n", d.name, errno == EINVAL ? "not a text file" : strerror(errno));
        doc_free(&d);
        return 1;
    }

    struct winsize ws = {0};
    const char *ce = getenv("COLUMNS"), *term = getenv("TERM");
    int cols = 80, rows = 24;
    if (out_tty && ioctl(1, TIOCGWINSZ, &ws) == 0 && ws.ws_col) cols = ws.ws_col, rows = ws.ws_row;
    else if (ce && atoi(ce) > 0) cols = atoi(ce);
    const char *nc = getenv("NO_COLOR");
    int level = color < 0 || (!color && (!out_tty || (nc && *nc))) ? UI_PLAIN : ui_ansi_level();
    if (color > 0 && level == UI_PLAIN) level = UI_ANSI256;

    int pg = want > 0;
    if (!want && out_tty) {
        doc_layout(&d, text_width(cols - 4));
        pg = d.l.n > rows - 2;
    }
    if (pg && out_tty && term && strcmp(term, "dumb")) {
        /* the keys come from the terminal when the text came from a pipe */
        int t = isatty(0) ? 0 : open("/dev/tty", O_RDONLY | O_CLOEXEC);
        if (t > 0) {
            dup2(t, 0);
            close(t);
        }
        if (t >= 0) {
            ui_init(opt_ascii, mouse_on);
            pager(&d);
            ui_end();
            doc_free(&d);
            return 0;
        }
    }
    rc = print_doc(&d, cols, level);
    doc_free(&d);
    return rc;
}
