/* app.c - the screen of nuclear-agent
 *
 *  row 0        top bar: name, mode tabs, endpoint, status pills, clock
 *  rows 1..H-2  a frame: the side pane (agents, todos, files, servers) and
 *               the conversation of the agent being viewed, with the
 *               composer at its bottom
 *  row H-1      key hints, messages, the minibuffer
 *
 * Everything shared with the agent threads is read under app_lock().
 * Rendered messages are cached per message (UI thread only). */
#define _GNU_SOURCE
#define NCURSES_WIDECHAR 1
#include "access.h"
#include "agent.h"
#include "app.h"
#include "llm.h"
#include "lsp.h"
#include "mcp.h"
#include "skills.h"
#include "render.h"
#include "tools.h"
#include "ui.h"

#include <curses.h>
#include <dirent.h>
#include <limits.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

void app_woken(void);

/* ======================================================================
 * state of the screen
 * ====================================================================== */

typedef struct {
    rline_t *l;
    msg_t *m;
    int toggle; /* a header that folds/unfolds m */
} vline_t;

static struct {
    agent_t *view;       /* the agent whose conversation is shown */
    int side;            /* the side pane is shown */
    int side_w;
    /* conversation */
    vline_t *vl;
    int nvl, capvl;
    int top;             /* first transcript line shown */
    int follow;          /* stick to the end */
    int conv_y, conv_x, conv_h, conv_w;
    int side_y, side_x, side_h;
    agent_t *side_rows[256]; /* agent at a side pane row (relative) */
    int side_top, side_total; /* the side pane's scroll offset and content height */
    agent_t *side_view_shown; /* the viewed agent the pane last scrolled to */
    /* selection in transcript coordinates */
    int sel_on, sel_active;
    int sa_line, sa_col, sb_line, sb_col;
    /* composer */
    strbuf in;
    size_t cur;
    long mark;           /* -1 none */
    int in_y, in_h, in_x, in_w, in_first;
    image_t *att;
    int natt;
    strlist hist;
    int hist_pos;
    strlist queue;       /* messages sent when the run ends (ensemble, team, with images) */
    /* kill ring */
    strlist kills;
    int last_yank_i;
    size_t yank_start, yank_end;
    int last_cmd_yank;
    /* undo */
    strlist undo_text;
    long undo_cur[64];
    /* messages in the hint line */
    char msg[512];
    int msg_err;
    long long msg_until;
    int think_all;       /* show all thinking unfolded */
    int tools_all;       /* show all tool output unfolded */
    int help;
    int help_top, help_max; /* its scroll offset, and the largest one */
    int quit;
    int esc_armed;
    long long esc_ms;
    perm_req_t *perm_shown;
    int perm_top;
    /* the dialog on screen, since when, and whether the user was typing
     * then: keys typed into the composer must not answer a dialog that
     * appeared under them (y, a, RET, Y would allow or switch yolo on) */
    perm_req_t *perm_seen;
    long long perm_shown_ms, last_key_ms;
    int perm_typing;
    int dirty;
} S;

static void message(int err, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void message(int err, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(S.msg, sizeof(S.msg), fmt, ap);
    va_end(ap);
    S.msg_err = err;
    S.msg_until = now_ms() + (err ? 6000 : 3500);
    S.dirty = 1;
}

/* ======================================================================
 * rendering messages
 * ====================================================================== */

static unsigned long hash_mix(unsigned long h, unsigned long v) { return (h ^ v) * 1099511628211UL; }

static const char *state_word(int st)
{
    switch (st) {
    case AS_IDLE: return "idle";
    case AS_WAITING: return "waiting";
    case AS_THINKING: return "thinking";
    case AS_WRITING: return "writing";
    case AS_CALLING: return "calling";
    case AS_TOOL: return "tool";
    case AS_ASKING: return "asking";
    case AS_DONE: return "done";
    case AS_ERROR: return "error";
    case AS_CANCELLED: return "cancelled";
    }
    return "";
}

static void fmt_time(char *b, size_t n, long long ms)
{
    time_t t = (time_t)(ms / 1000);
    struct tm tm;
    localtime_r(&t, &tm);
    strftime(b, n, "%H:%M", &tm);
}

static void fmt_dur(char *b, size_t n, long long ms)
{
    if (ms < 0) ms = 0;
    if (ms < 10000) snprintf(b, n, "%.1f s", ms / 1000.0);
    else if (ms < 60000) snprintf(b, n, "%lld s", ms / 1000);
    else if (ms < 3600000) snprintf(b, n, "%lldm %02llds", ms / 60000, (ms / 1000) % 60);
    else snprintf(b, n, "%lldh %02lldm", ms / 3600000, (ms / 60000) % 60);
}

/* add prefix columns (indentation) to every line of src, into dst */
static void indent_into(rlines_t *dst, rlines_t *src, const char *prefix, int pslot)
{
    for (int i = 0; i < src->n; i++) {
        rline_t *s = &src->v[i];
        rline_t *d = rl_add(dst, s->bg);
        d->cont = s->cont;
        if (prefix && *prefix) rl_span(d, prefix, strlen(prefix), pslot, 0);
        for (int k = 0; k < s->nsp; k++) rl_span(d, s->text + s->sp[k].off, s->sp[k].len, s->sp[k].slot, s->sp[k].fx);
        if (!s->nsp && s->text && *s->text) rl_spans(d, s->text, C_NORMAL, 0);
    }
    rl_clear(src);
}

/* the last n lines of text */
static const char *tail_lines(const char *s, size_t len, int n)
{
    const char *p = s + len;
    int k = 0;
    while (p > s) {
        p--;
        if (*p == '\n' && p != s + len - 1 && ++k >= n) return p + 1;
    }
    return s;
}

static int tool_fold_lines(const msg_t *m)
{
    const char *n = m->tool_name ? m->tool_name : "";
    if (!strcmp(n, "view") || !strcmp(n, "ls") || !strcmp(n, "glob") || !strcmp(n, "grep") ||
        !strcmp(n, "fetch") || !strcmp(n, "web_search") || !strcmp(n, "sourcegraph") ||
        !strncmp(n, "lsp_", 4) || !strcmp(n, "job_output"))
        return 0;
    if (!strcmp(n, "edit") || !strcmp(n, "write") || !strcmp(n, "multiedit")) return 24;
    if (!strcmp(n, "agent") || !strcmp(n, "agentic_fetch")) return 8;
    if (!strcmp(n, "todos")) return 20;
    return 10;
}

static void render_msg(msg_t *m, int w, agent_t *a, rlines_t *out)
{
    rlines_t tmp;
    rl_init(&tmp);
    char tb[32];
    int bw = w - 2 > 8 ? w - 2 : 8;
    switch (m->role) {
    case R_USER: {
        rline_t *h = rl_add(out, 0);
        rl_spans(h, "You", C_USER, FX_BOLD);
        fmt_time(tb, sizeof(tb), m->t_start);
        rl_spans(h, "  ", C_NORMAL, 0);
        rl_spans(h, tb, C_DIM, 0);
        for (int i = 0; i < m->nimages; i++) {
            rline_t *l = rl_add(out, 0);
            char sz[32];
            fmt_size(sz, sizeof(sz), (long long)m->images[i].bytes);
            rl_spans(l, "  image  ", C_DIM, 0);
            rl_spans(l, m->images[i].name, C_URL, FX_UNDERLINE);
            char *t = m->images[i].w ? xasprintf("  %dx%d  %s", m->images[i].w, m->images[i].h, sz)
                                     : xasprintf("  %s", sz);
            rl_spans(l, t, C_DIM, 0);
            free(t);
        }
        text_render(sb_str(&m->content), bw, C_NORMAL, 0, &tmp);
        indent_into(out, &tmp, "  ", C_NORMAL);
        break;
    }
    case R_ASSISTANT: {
        rline_t *h = rl_add(out, 0);
        rl_spans(h, m->model ? m->model : "assistant", C_ASSIST, FX_BOLD);
        fmt_time(tb, sizeof(tb), m->t_start);
        rl_spans(h, "  ", C_NORMAL, 0);
        rl_spans(h, tb, C_DIM, 0);
        if (m->completion_tokens) {
            char c[32];
            fmt_count(c, sizeof(c), m->completion_tokens);
            char *t = xasprintf("  %s tok", c);
            rl_spans(h, t, C_DIM, 0);
            free(t);
        }
        if (m->reasoning.len) {
            int open = m->streaming && !m->content.len && !m->ncalls;
            int show = open || S.think_all || m->expanded;
            rline_t *th = rl_add(out, 0);
            rl_spans(th, "  ", C_NORMAL, 0);
            rl_spans(th, show ? G.fold_open : G.fold_closed, C_THINK_BAR, 0);
            int lines = str_lines(m->reasoning.s);
            char *t;
            t = xasprintf(" %s  %d line%s", m->streaming && open ? "Thinking" : "Thought", lines, lines == 1 ? "" : "s");
            rl_spans(th, t, C_THINK, FX_ITALIC);
            free(t);
            if (show) {
                const char *src = m->reasoning.s;
                size_t len = m->reasoning.len;
                /* while it streams and folded globally: only the tail */
                if (open && !S.think_all && !m->expanded) src = tail_lines(src, len, 12);
                char *txt = xstrndup(src, len - (size_t)(src - m->reasoning.s));
                str_trim(txt);
                text_render(txt, bw - 2, C_THINK, FX_ITALIC, &tmp);
                free(txt);
                char *pre = xasprintf("  %s ", G.quote);
                indent_into(out, &tmp, pre, C_THINK_BAR);
                free(pre);
            }
        }
        if (m->content.len) {
            md_render(m->content.s, bw, C_NORMAL, &tmp);
            indent_into(out, &tmp, "  ", C_NORMAL);
        }
        if (m->streaming) {
            /* tool calls while their arguments arrive: the hidden tokens */
            for (int i = 0; i < m->ncalls; i++) {
                rline_t *l = rl_add(out, 0);
                rl_spans(l, "  ", C_NORMAL, 0);
                rl_spans(l, spinner(now_ms()), C_ACCENT, 0);
                rl_spans(l, " ", C_NORMAL, 0);
                rl_spans(l, m->calls[i].name ? m->calls[i].name : "tool", C_TOOL_NAME, FX_BOLD);
                char c[32];
                fmt_count(c, sizeof(c), m->calls[i].ntok);
                char *t = xasprintf("  receiving arguments  %s tok  %zu bytes", c, m->calls[i].args.len);
                rl_spans(l, t, C_DIM, 0);
                free(t);
            }
        }
        break;
    }
    case R_TOOL: {
        rline_t *h = rl_add(out, 0);
        const char *g;
        int gs;
        switch (m->status) {
        case TS_OK: g = G.check, gs = C_OK; break;
        case TS_ERROR: g = G.cross, gs = C_ERROR; break;
        case TS_DENIED: g = G.cross, gs = C_WARN; break;
        case TS_CANCELLED: g = G.cross, gs = C_DIM; break;
        case TS_RUNNING: g = spinner(now_ms()), gs = C_ACCENT; break;
        case TS_ASKING: g = "?", gs = C_WARN; break;
        default: g = G.sep, gs = C_DIM; break;
        }
        rl_spans(h, g, gs, 0);
        rl_spans(h, " ", C_NORMAL, 0);
        rl_spans(h, m->tool_name ? m->tool_name : "tool", C_TOOL_NAME, FX_BOLD);
        if (m->summary && *m->summary) {
            rl_spans(h, "  ", C_NORMAL, 0);
            char *s = xstrdup(m->summary);
            for (char *p = s; *p; p++)
                if (*p == '\n' || *p == '\t') *p = ' ';
            int room = w - rl_width(h) - 12;
            if (room > 4 && u8_width(s) > room) {
                s[u8_fit(s, room - 1, NULL)] = 0;
                char *t = xasprintf("%s%s", s, G.ell);
                free(s);
                s = t;
            }
            if (room > 4) rl_spans(h, s, C_TOOL_ARG, 0);
            free(s);
        }
        if (m->status == TS_DENIED) rl_spans(h, "  denied", C_WARN, 0);
        else if (m->status == TS_CANCELLED) rl_spans(h, "  cancelled", C_DIM, 0);
        else if (m->status == TS_ASKING) rl_spans(h, "  waiting for permission", C_WARN, 0);
        if (m->t_end > m->t_start && m->status >= TS_OK) {
            char d[32];
            fmt_dur(d, sizeof(d), m->t_end - m->t_start);
            char *t = xasprintf("  %s", d);
            rl_spans(h, t, C_DIM, 0);
            free(t);
        }
        int fold = tool_fold_lines(m);
        int expanded = m->expanded || S.tools_all;
        if (m->status == TS_RUNNING || m->status == TS_ASKING || m->status == TS_PENDING) {
            if (m->live.len) {
                const char *t = tail_lines(m->live.s, m->live.len, 8);
                text_render(t, bw - 2, C_TOOL_OUT, 0, &tmp);
                char *pre = xasprintf("  %s ", G.quote);
                indent_into(out, &tmp, pre, C_THINK_BAR);
                free(pre);
            }
            break;
        }
        const char *body = m->display ? m->display : sb_str(&m->content);
        int kind = m->display ? m->display_kind : DK_TEXT;
        if (m->status == TS_ERROR || m->status == TS_DENIED) {
            body = sb_str(&m->content);
            kind = DK_TEXT;
            if (!fold) fold = 6;
        }
        if (!*body) break;
        switch (kind) {
        case DK_DIFF: diff_render(body, bw, &tmp); break;
        case DK_CODE: code_render(body, m->display_lang, bw, 0, 1, &tmp); break;
        case DK_MARKDOWN: md_render(body, bw, C_NORMAL, &tmp); break;
        default:
            text_render(body, bw, m->status == TS_ERROR ? C_ERROR : m->status == TS_DENIED ? C_WARN : C_TOOL_OUT, 0, &tmp);
        }
        int total = tmp.n;
        if (!expanded && total > fold) {
            /* keep the first fold lines */
            rlines_t keep;
            rl_init(&keep);
            for (int i = 0; i < fold; i++) {
                rline_t *s = &tmp.v[i];
                rline_t *d = rl_add(&keep, s->bg);
                d->cont = s->cont;
                for (int k = 0; k < s->nsp; k++)
                    rl_span(d, s->text + s->sp[k].off, s->sp[k].len, s->sp[k].slot, s->sp[k].fx);
            }
            indent_into(out, &keep, "  ", C_NORMAL);
            rl_free(&keep);
            rl_clear(&tmp);
            rline_t *more = rl_add(out, 0);
            int k = total - fold;
            char *t = xasprintf("  %s %d %sline%s (click to unfold)", G.fold_closed, k, fold ? "more " : "", k == 1 ? "" : "s");
            rl_spans(more, t, C_DIM, 0);
            free(t);
        } else {
            indent_into(out, &tmp, "  ", C_NORMAL);
        }
        break;
    }
    case R_NOTE: {
        text_render(sb_str(&m->content), bw, m->note_slot ? m->note_slot : C_NOTE, FX_ITALIC, &tmp);
        char *pre = xasprintf("%s ", G.sep);
        indent_into(out, &tmp, pre, C_DIM);
        free(pre);
        break;
    }
    default: break;
    }
    rl_free(&tmp);
    (void)a;
}

static unsigned long msg_key(const msg_t *m, int w)
{
    unsigned long h = 1469598103934665603UL;
    h = hash_mix(h, (unsigned long)w);
    h = hash_mix(h, m->content.len);
    h = hash_mix(h, m->reasoning.len);
    h = hash_mix(h, (unsigned long)m->status);
    h = hash_mix(h, (unsigned long)m->expanded);
    h = hash_mix(h, (unsigned long)S.think_all * 2 + (unsigned long)S.tools_all);
    h = hash_mix(h, m->live.len);
    h = hash_mix(h, (unsigned long)m->ncalls);
    h = hash_mix(h, (unsigned long)m->streaming);
    h = hash_mix(h, m->display ? strlen(m->display) : 0);
    h = hash_mix(h, (unsigned long)m->completion_tokens);
    h = hash_mix(h, m->summary ? strlen(m->summary) : 0);
    for (int i = 0; i < m->ncalls; i++) h = hash_mix(h, (unsigned long)m->calls[i].ntok);
    /* animations */
    if (m->streaming || m->status == TS_RUNNING) h = hash_mix(h, (unsigned long)(now_ms() / 80));
    return h;
}

static rlines_t *msg_lines(msg_t *m, int w, agent_t *a)
{
    unsigned long k = msg_key(m, w);
    if (m->rcache && m->rc_key == k && m->rc_w == w) return m->rcache;
    if (!m->rcache) {
        m->rcache = xcalloc(1, sizeof(rlines_t));
        rl_init(m->rcache);
    } else {
        rl_clear(m->rcache);
    }
    render_msg(m, w, a, m->rcache);
    m->rc_key = k;
    m->rc_w = w;
    return m->rcache;
}

static void vl_push(rline_t *l, msg_t *m, int toggle)
{
    if (S.nvl == S.capvl) {
        S.capvl = S.capvl ? S.capvl * 2 : 1024;
        S.vl = xrealloc(S.vl, sizeof(vline_t) * (size_t)S.capvl);
    }
    S.vl[S.nvl++] = (vline_t){l, m, toggle};
}

static rline_t blank_line;

/* the transcript of the viewed agent as lines (under the lock) */
static void build_transcript(int w)
{
    S.nvl = 0;
    agent_t *a = S.view;
    if (!a) return;
    int first = 1;
    for (int i = 0; i < a->n; i++) {
        msg_t *m = a->m[i];
        if (m->hidden || m->role == R_SYSTEM) continue;
        if (m->role == R_ASSISTANT && !m->content.len && !m->reasoning.len && !m->ncalls && !m->streaming) continue;
        /* an assistant message that only calls tools has no header of its own
         * worth a blank line before the tools */
        int compact = (m->role == R_TOOL) || (m->role == R_ASSISTANT && !m->content.len && !m->reasoning.len && m->ncalls);
        if (!first && !compact) vl_push(&blank_line, NULL, 0);
        first = 0;
        rlines_t *r = msg_lines(m, w, a);
        int skip_header = m->role == R_ASSISTANT && !m->content.len && !m->reasoning.len && !m->streaming;
        for (int k = 0; k < r->n; k++) {
            if (skip_header && k == 0) continue;
            int toggle = (m->role == R_TOOL && k == 0) || (m->role == R_ASSISTANT && k == 1 && m->reasoning.len) ||
                         (m->role == R_TOOL && k == r->n - 1 && strstr(r->v[k].text ? r->v[k].text : "", "click to unfold"));
            vl_push(&r->v[k], m, toggle);
        }
    }
}

/* ======================================================================
 * drawing
 * ====================================================================== */

static int line_width(const rline_t *l) { return l->text ? u8_width(l->text) : 0; }

/* draw one rendered line at (y, x) clipped to w */
static void draw_rline(int y, int x, int w, const rline_t *l)
{
    if (l->bg) fill(y, x, w, sty(l->bg));
    int col = 0;
    for (int k = 0; k < l->nsp && col < w; k++) {
        const span_t *s = &l->sp[k];
        int attr = (l->bg ? sty_on(s->slot, l->bg) : sty(s->slot)) | fx_attr(s->fx);
        col += put_strn(y, x + col, w - col, attr, l->text + s->off, s->len);
    }
}

/* byte offset of display column col in s */
static size_t col_to_byte(const char *s, int col)
{
    int used;
    return u8_fit(s, col, &used);
}

static void sel_norm(int *al, int *ac, int *bl, int *bc)
{
    *al = S.sa_line, *ac = S.sa_col, *bl = S.sb_line, *bc = S.sb_col;
    if (*al > *bl || (*al == *bl && *ac > *bc)) {
        int t = *al;
        *al = *bl;
        *bl = t;
        t = *ac;
        *ac = *bc;
        *bc = t;
    }
}

static void draw_selection_line(int y, int x, int w, int li, const rline_t *l)
{
    if (!S.sel_on || !l->text) return;
    int al, ac, bl, bc;
    sel_norm(&al, &ac, &bl, &bc);
    if (li < al || li > bl) return;
    int lw = line_width(l);
    int c0 = li == al ? ac : 0, c1 = li == bl ? bc : lw;
    if (c1 > lw) c1 = lw;
    if (c0 >= c1) {
        if (li != bl && lw == 0) put_str(y, x, 1, sty(C_SELECTION), " ");
        return;
    }
    size_t b0 = col_to_byte(l->text, c0), b1 = col_to_byte(l->text, c1);
    int used;
    u8_fit(l->text, c0, &used);
    put_strn(y, x + used, w - used, sty(C_SELECTION), l->text + b0, b1 - b0);
}

/* most important first: what does not fit at the end is left out */
static const char *const hints_idle[] = {"F1", "help", "RET", "send", "M-RET", "newline", "C-x m", "mode",
                                          "M-x", "commands", "C-x e", "model", "C-x i", "image", NULL};
static const char *const hints_busy[] = {"F1", "help", "C-g", "cancel", "RET", "message",
                                          "C-x o", "agents", "C-t", "thinking", NULL};

/* the top bar. What it shows, by importance: the state, UNCONFINED and YOLO
 * and the active mode always; then, while there is room, the context use,
 * the ensemble or team status, the full name, every mode tab, the
 * endpoint and the model. Down to 80 columns it stays one readable line. */
static void draw_topbar(void)
{
    int w = COLS;
    fill(0, 0, w, sty(C_NORMAL));
    agent_t *v = S.view ? S.view : A.main;
    static const char *const tabs[] = {"Single", "Ensemble", "Orchestra", "Team"};

    /* the state */
    const char *pill = "READY";
    int ps = C_PILL_OK;
    if (A.perms) pill = "ASK", ps = C_PILL_WARN;
    else if (A.busy) {
        int st = v ? v->state : AS_IDLE;
        if (v && v->state == AS_IDLE) st = A.main->state;
        switch (st) {
        case AS_WAITING: pill = "WAIT", ps = C_PILL_INFO; break;
        case AS_THINKING: pill = "THINK", ps = C_PILL_ALT; break;
        case AS_WRITING: pill = "WRITE", ps = C_PILL_INFO; break;
        case AS_CALLING: pill = "CALL", ps = C_PILL_INFO; break;
        case AS_TOOL: pill = "TOOL", ps = C_PILL_WARN; break;
        default: pill = "BUSY", ps = C_PILL_INFO; break;
        }
    } else if (A.main && A.main->state == AS_ERROR) pill = "ERROR", ps = C_PILL_BAD;
    /* both, independently: unconfined (no sandbox, no access limits) and
     * yolo (nothing asks) */
    const char *unconf = CF.unconfined ? "UNCONFINED" : NULL;
    const char *yolo = A.yolo ? "YOLO" : NULL;

    /* the context use, long and short */
    char *ctx_l = NULL, *ctx_s = NULL;
    int ctx_warn = 0;
    if (v && v->ep) {
        int ctx = ep_context(v->ep);
        char a[16], b[16];
        fmt_count(a, sizeof(a), v->ctx_tokens);
        fmt_count(b, sizeof(b), ctx);
        int pct = ctx ? (int)((long long)v->ctx_tokens * 100 / ctx) : 0;
        ctx_l = xasprintf("ctx %d%% %s/%s", pct, a, b);
        ctx_s = xasprintf("ctx %d%%", pct);
        ctx_warn = pct >= 80;
    }
    char *os = orch_status();
    const char *epn = v && v->ep ? v->ep->name : NULL;
    const char *model = v && v->ep ? ep_model(v->ep) : NULL;

    /* the widths; avail leaves a column at each end */
    int pill_w = u8_width(pill) + 2, yolo_w = yolo ? u8_width(yolo) + 2 + 1 : 0;
    int unconf_w = unconf ? u8_width(unconf) + 2 + 1 : 0;
    int act_w = 1 + u8_width(tabs[A.mode]);
    int tabs_w = 0;
    for (int i = 0; i < MODE__COUNT; i++) tabs_w += 1 + u8_width(tabs[i]);
    int avail = w - 1;
    int used = 4 /* " na " */ + act_w + 2 + pill_w + yolo_w + unconf_w;
    int brand_full = 0, all_tabs = 0, ctx_mode = 0, os_w = 0, ep_w = 0;
    /* the upgrades in the order of importance */
    if (ctx_s && used + u8_width(ctx_s) + 2 <= avail) ctx_mode = 1, used += u8_width(ctx_s) + 2;
    if (os) {
        int tw = u8_width(os);
        if (used + tw + 2 <= avail) os_w = tw;
        else if (avail - used - 2 >= 10) os_w = avail - used - 2; /* shortened */
        used += os_w ? os_w + 2 : 0;
    }
    if (ctx_mode == 1 && used - u8_width(ctx_s) + u8_width(ctx_l) <= avail)
        ctx_mode = 2, used += u8_width(ctx_l) - u8_width(ctx_s);
    if (used + 11 <= avail) brand_full = 1, used += 11; /* " nuclear-agent " */
    /* every tab only on wide screens, so that the bar does not change its
     * layout when the status appears */
    if (w >= 100 && used - act_w + tabs_w <= avail) all_tabs = 1, used += tabs_w - act_w;
    if (epn && used + 3 + u8_width(epn) <= avail) ep_w = u8_width(epn), used += 3 + ep_w;
    int model_w = model && ep_w ? NA_MIN(avail - used - 1, 28) : 0;
    if (model_w < 6) model_w = 0;

    /* the left side */
    int x = 0;
    x += put_str(0, x, w - x, sty(C_BADGE), brand_full ? " nuclear-agent " : " na ");
    for (int i = 0; i < MODE__COUNT; i++) {
        if (!all_tabs && i != (int)A.mode) continue;
        x += put_str(0, x, w - x, sty(C_NORMAL), " ");
        x += put_str(0, x, w - x, sty(i == A.mode ? C_TAB_ACTIVE : C_TAB), tabs[i]);
    }
    if (ep_w) {
        x += 3;
        x += put_str(0, x, ep_w, sty(C_LABEL), epn);
        if (model_w) {
            char *ml = xasprintf(" %s", model);
            x += put_str_ell(0, x, model_w + 1, sty(C_DIM), ml);
            free(ml);
        }
    }
    /* the right side, from the right */
    int rx = w - 1;
    if (ctx_mode) {
        const char *t = ctx_mode == 2 ? ctx_l : ctx_s;
        int tw = u8_width(t);
        rx -= tw;
        put_str(0, rx, tw, sty(ctx_warn ? C_WARN : C_DIM), t);
        rx -= 2;
    }
    if (os_w) {
        rx -= os_w;
        put_str_ell(0, rx, os_w, sty(C_ACCENT2), os);
        rx -= 2;
    }
    rx -= pill_w;
    put_pill(0, rx, pill_w, ps, pill);
    if (yolo) {
        rx -= yolo_w;
        put_pill(0, rx, yolo_w - 1, C_PILL_BAD, yolo);
    }
    if (unconf) {
        rx -= unconf_w;
        put_pill(0, rx, unconf_w - 1, C_PILL_BAD, unconf);
    }
    free(os);
    free(ctx_l);
    free(ctx_s);
}

/* the side pane */
static void side_agent_row(int y, int x, int w, agent_t *a, int depth)
{
    int sel = a == S.view;
    if (sel) fill(y, x, w, sty(C_SELECTED));
    if (sel) put_str(y, x, 1, sty_on(C_ACCENT, C_SELECTED), G.bar);
    int c = x + 1 + depth * 2;
    const char *g = G.dot;
    int gs = C_DIM;
    int active = a->running && a->state != AS_IDLE && a->state != AS_DONE;
    switch (a->state) {
    case AS_IDLE: g = G.ring, gs = C_DIM; break;
    case AS_WAITING: g = spinner(now_ms()), gs = C_DIM; break;
    case AS_THINKING: g = spinner(now_ms()), gs = C_ACCENT2; break;
    case AS_WRITING: case AS_CALLING: g = spinner(now_ms()), gs = C_ACCENT; break;
    case AS_TOOL: g = spinner(now_ms()), gs = C_WARN; break;
    case AS_ASKING: g = "?", gs = C_WARN; break;
    case AS_DONE: g = G.check, gs = C_OK; break;
    case AS_ERROR: g = G.cross, gs = C_ERROR; break;
    case AS_CANCELLED: g = G.cross, gs = C_DIM; break;
    }
    (void)active;
    int bg = sel ? C_SELECTED : 0;
    c += put_str(y, c, x + w - c, bg ? sty_on(gs, bg) : sty(gs), g);
    c += put_str(y, c, 1, bg ? sty(bg) : sty(C_NORMAL), " ");
    char tok[16];
    fmt_count(tok, sizeof(tok), a->tok_completion);
    int tw = u8_width(tok);
    int nw = x + w - c - tw - 2;
    put_str_ell(y, c, nw, bg ? sty_on(a->unseen && !sel ? C_ACCENT : C_NORMAL, bg) : sty(a->unseen ? C_ACCENT : C_NORMAL), a->name);
    put_str(y, x + w - tw - 1, tw, bg ? sty_on(C_DIM, bg) : sty(C_DIM), tok);
}

static int side_heading(int y, int x, int w, const char *t, const char *count)
{
    int c = put_str(y, x + 1, w - 1, sty(C_LABEL) | A_BOLD, t);
    if (count) put_str(y, x + 2 + c, w - c - 2, sty(C_ACCENT), count);
    return 1;
}

/* the agents in the side pane's order: each one followed by its
 * subagents (two levels), as M-1..M-9 and C-x o count them */
static int side_order(agent_t **out, int max)
{
    int n = 0;
    for (int i = 0; i < A.nagents && n < max; i++) {
        agent_t *a = A.agents[i];
        if (a->parent) continue;
        out[n++] = a;
        for (int k = 0; k < A.nagents && n < max; k++) {
            agent_t *c = A.agents[k];
            if (c->parent != a) continue;
            out[n++] = c;
            for (int j = 0; j < A.nagents && n < max; j++)
                if (A.agents[j]->parent == c) out[n++] = A.agents[j];
        }
    }
    return n;
}

/* the side pane's agent at screen row y (for clicks) */
static void side_mark(int y, agent_t *a)
{
    int r = y - S.side_y;
    if (r >= 0 && r < S.side_h && r < 256) S.side_rows[r] = a;
}

static void side_clamp(void)
{
    int max = S.side_total - S.side_h;
    if (S.side_top > max) S.side_top = max;
    if (S.side_top < 0) S.side_top = 0;
}

/* the side pane scrolls: its content is drawn from row y0 - side_top on,
 * clipped to the pane, so that no section is left out on a small screen */
static void draw_side_content(int y0, int x, int h, int w, int *view_row);

static void draw_side(int y0, int x, int h, int w)
{
    S.side_y = y0;
    S.side_x = x;
    S.side_h = h;
    side_clamp();
    int vrow = -1;
    draw_side_content(y0, x, h, w, &vrow);
    /* another agent viewed (C-x o, M-1..9, a click): scroll to its row */
    agent_t *v = S.view ? S.view : A.main;
    if (v != S.side_view_shown) {
        S.side_view_shown = v;
        int top = S.side_top;
        if (vrow >= 0 && vrow < top) top = vrow > 1 ? vrow - 1 : 0;
        else if (vrow >= top + h) top = vrow - h + 2;
        if (top != S.side_top) {
            S.side_top = top;
            side_clamp();
            for (int r = 0; r < h; r++) fill(y0 + r, x, w, sty(C_NORMAL));
            draw_side_content(y0, x, h, w, &vrow);
        }
    }
    draw_scroll_edge(y0, x + w, h, S.side_top, S.side_total);
}

static void draw_side_content(int y0, int x, int h, int w, int *view_row)
{
    memset(S.side_rows, 0, sizeof(S.side_rows));
    ui_clip_rows(y0, y0 + h);
    int vy0 = y0 - S.side_top;
    int y = vy0, end = vy0 + 1000000; /* everything; the clip shows the window */
    /* agents: the main one, then the others in creation order, children
     * after their parents */
    char cnt[16];
    snprintf(cnt, sizeof(cnt), "%d", A.nagents);
    if (y < end) y += side_heading(y, x, w, "Agents", A.nagents > 1 ? cnt : NULL);
    for (int i = 0; i < A.nagents && y < end; i++) {
        agent_t *a = A.agents[i];
        if (a->parent) continue;
        side_agent_row(y, x, w, a, 0);
        side_mark(y, a);
        if (a == S.view) *view_row = y - vy0;
        y++;
        /* children, depth first (two levels) */
        for (int k = 0; k < A.nagents && y < end; k++) {
            agent_t *c = A.agents[k];
            if (c->parent != a) continue;
            side_agent_row(y, x, w, c, 1);
            side_mark(y, c);
            if (c == S.view) *view_row = y - vy0;
            y++;
            for (int j = 0; j < A.nagents && y < end; j++) {
                agent_t *g = A.agents[j];
                if (g->parent != c) continue;
                side_agent_row(y, x, w, g, 2);
                side_mark(y, g);
                if (g == S.view) *view_row = y - vy0;
                y++;
            }
        }
    }
    agent_t *v = S.view ? S.view : A.main;
    if (v && v->ntodos && y + 2 < end) {
        y++;
        int done = 0;
        for (int i = 0; i < v->ntodos; i++)
            if (!strcmp(v->todos[i].status, "completed")) done++;
        snprintf(cnt, sizeof(cnt), "%d/%d", done, v->ntodos);
        y += side_heading(y, x, w, "Todos", cnt);
        for (int i = 0; i < v->ntodos && y < end; i++, y++) {
            todo_t *t = &v->todos[i];
            int st = !strcmp(t->status, "completed") ? 0 : !strcmp(t->status, "in_progress") ? 1 : 2;
            const char *g = st == 0 ? G.check : st == 1 ? G.arrow : G.ring;
            put_str(y, x + 1, 2, sty(st == 0 ? C_OK : st == 1 ? C_ACCENT : C_DIM), g);
            const char *txt = st == 1 && t->active_form ? t->active_form : t->content;
            put_str_ell(y, x + 3, w - 4, sty(st == 0 ? C_DIM : st == 1 ? C_NORMAL : C_LABEL), txt);
        }
    }
    /* background jobs: the running ones, and those that ended in the last two minutes */
    job_info_t *jv = NULL;
    int nj = jobs_list(&jv), njs = 0, njr = 0;
    long long tnow = now_ms();
    for (int i = 0; i < nj; i++) {
        njr += jv[i].running;
        njs += jv[i].running || tnow - jv[i].t1 < 120000;
    }
    if (njs && y + 2 < end) {
        y++;
        snprintf(cnt, sizeof(cnt), "%d", njr);
        y += side_heading(y, x, w, "Jobs", njr ? cnt : NULL);
        for (int i = nj - 1; i >= 0 && y < end; i--) {
            job_info_t *j = &jv[i];
            if (!j->running && tnow - j->t1 >= 120000) continue;
            const char *g = j->running ? spinner(tnow) : j->code == 0 && !j->killed ? G.check : G.cross;
            put_str(y, x + 1, 2, sty(j->running ? C_ACCENT : j->code == 0 && !j->killed ? C_OK : C_ERROR), g);
            char d[32];
            fmt_dur(d, sizeof(d), (j->running ? tnow : j->t1) - j->t0);
            char *tail = j->running ? xstrdup(d) : j->killed ? xstrdup("stopped") : xasprintf("exit %d", j->code);
            int tw = u8_width(tail);
            char *lab = xasprintf("job_%d %s", j->id, j->cmd);
            for (char *q = lab; *q; q++)
                if (*q == '\n' || *q == '\t') *q = ' ';
            put_str_ell(y, x + 3, w - tw - 5, sty(j->running ? C_NORMAL : C_DIM), lab);
            put_str(y, x + w - tw - 1, tw, sty(C_DIM), tail);
            free(lab);
            free(tail);
            y++;
        }
    }
    jobs_list_free(jv, nj);
    if (A.nfiles && y + 2 < end) {
        y++;
        snprintf(cnt, sizeof(cnt), "%d", A.nfiles);
        y += side_heading(y, x, w, "Files", cnt);
        for (int i = A.nfiles - 1; i >= 0 && y < end; i--, y++) {
            char *p = path_pretty(A.cwd, A.files[i].path);
            char *nums = xasprintf("+%d -%d", A.files[i].added, A.files[i].removed);
            int nw = u8_width(nums);
            put_str_ell(y, x + 1, w - nw - 3, sty(C_NORMAL), p);
            int c = x + w - nw - 1;
            char *plus = xasprintf("+%d", A.files[i].added);
            c += put_str(y, c, nw, sty(C_OK), plus);
            put_str(y, c, nw, sty(C_ERROR), nums + strlen(plus));
            free(plus);
            free(nums);
            free(p);
        }
    }
    int nm = mcp_count(), nl = lsp_count(), shown = 0;
    for (int i = 0; i < nm; i++) shown += !mcp_removed(i);
    if ((shown || nl) && y + 2 < end) {
        y++;
        y += side_heading(y, x, w, "Servers", NULL);
        for (int i = 0; i < nm && y < end; i++) {
            if (mcp_removed(i)) continue;
            int st = mcp_state(i);
            const char *g = st == MCP_CONNECTING ? spinner(now_ms()) : st == MCP_READY ? G.dot : st == MCP_FAILED ? G.cross : G.ring;
            put_str(y, x + 1, 2, sty(st == MCP_READY ? C_OK : st == MCP_FAILED ? C_ERROR : C_DIM), g);
            char *t = xasprintf("%s", mcp_name(i));
            int c = x + 3 + put_str_ell(y, x + 3, w - 12, sty(C_NORMAL), t);
            free(t);
            char *n = st == MCP_READY ? xasprintf("%d tools", mcp_tool_count(i)) : xstrdup(st == MCP_FAILED ? "failed" : "");
            put_str(y, c + 1, x + w - c - 1, sty(C_DIM), n);
            free(n);
            y++;
        }
        for (int i = 0; i < nl && y < end; i++, y++) {
            int st = lsp_state(i);
            const char *g = st == 1 ? spinner(now_ms()) : st == 2 ? G.dot : st == 3 ? G.cross : G.ring;
            put_str(y, x + 1, 2, sty(st == 2 ? C_OK : st == 3 ? C_ERROR : C_DIM), g);
            int c = x + 3 + put_str_ell(y, x + 3, w - 12, sty(C_NORMAL), lsp_name(i));
            int d = lsp_diag_count(i);
            if (d) {
                char *n = xasprintf("%d diag", d);
                put_str(y, c + 1, x + w - c - 1, sty(C_WARN), n);
                free(n);
            }
        }
    }
    if (CF.neps > 1 && y + 2 < end) {
        y++;
        y += side_heading(y, x, w, "Endpoints", NULL);
        for (int i = 0; i < CF.neps && y < end; i++, y += !CF.eps[i - 1].removed) {
            endpoint_t *e = &CF.eps[i];
            if (e->removed) continue;
            const char *g = e->busy ? spinner(now_ms()) : e->probed < 0 ? G.cross : e->probed > 0 ? G.dot : G.ring;
            put_str(y, x + 1, 2, sty(e->busy ? C_ACCENT : e->probed < 0 ? C_ERROR : e->probed > 0 ? C_OK : C_DIM), g);
            int c = x + 3 + put_str_ell(y, x + 3, w - 10, sty(i == CF.default_ep ? C_NORMAL : C_LABEL), e->name);
            /* slots in use (queued requests after +) and the share of its slots
             * it kept busy since the start */
            char *n = e->waiting ? xasprintf("%d/%d+%d %d%%", e->busy, e->parallel, e->waiting, ep_util(e))
                                 : xasprintf("%d/%d %d%%", e->busy, e->parallel, ep_util(e));
            put_str(y, c + 1, x + w - c - 1, sty(e->busy ? C_NORMAL : C_DIM), n);
            free(n);
        }
    }
    ui_clip_rows(0, 0);
    S.side_total = y - vy0;
}

/* can a message typed now reach the running turn (single and orchestra:
 * the main agent's own loop runs)? Ensemble and team runs take it when
 * they end. */
static int can_steer(void)
{
    app_lock();
    int r = A.busy && A.main && A.main->running && (A.mode == MODE_SINGLE || A.mode == MODE_ORCHESTRA);
    app_unlock();
    return r;
}

/* the messages waiting: for the next step and for the end of the run */
static int pending_count(char **first)
{
    int n = 0;
    char *f = A.main ? agent_steer_peek(A.main, &n) : NULL;
    if (!f && S.queue.n) f = xstrdup(S.queue.v[0]);
    if (first) *first = f;
    else free(f);
    return n + (int)S.queue.n;
}

/* the activity line above the composer */
static void draw_activity(int y, int x, int w)
{
    agent_t *a = S.view;
    if (!a) return;
    long long t = now_ms();
    int st = a->state;
    int busy = a->running || (a == A.main && A.busy);
    if (!busy && st != AS_ERROR) {
        if (S.queue.n) put_str_ell(y, x, w, sty(C_DIM), S.queue.n == 1 ? "a message is queued" : "messages are queued");
        return;
    }
    strbuf b;
    sb_init(&b);
    char d[32], c1[16], c2[16];
    fmt_dur(d, sizeof(d), t - a->state_ms);
    switch (st) {
    case AS_WAITING:
        if (a->status) sb_printf(&b, "%s  %s", a->status, d);
        else {
            fmt_dur(d, sizeof(d), t - a->req_t0);
            sb_printf(&b, "waiting for %s  %s", a->ep->name, d);
            if (a->alive_ms > a->req_t0 + 1000 && t - a->alive_ms < 30000) sb_add(&b, "  (the server is reading the prompt)");
        }
        break;
    case AS_THINKING:
    case AS_WRITING:
    case AS_CALLING:
        fmt_count(c1, sizeof(c1), a->stream_tok);
        sb_printf(&b, "%s  %s tok", st == AS_THINKING ? "thinking" : st == AS_WRITING ? "writing" : "calling", c1);
        if (a->hidden_tok) {
            fmt_count(c2, sizeof(c2), a->hidden_tok);
            sb_printf(&b, "  (%s not shown)", c2);
        }
        if (a->tps > 0) sb_printf(&b, "  %.1f tok/s", a->tps);
        break;
    case AS_TOOL: sb_printf(&b, "%s  %s", a->status ? a->status : "running a tool", d); break;
    case AS_ASKING: sb_add(&b, "waiting for your answer"); break;
    case AS_ERROR: sb_printf(&b, "error: %s", a->error ? a->error : ""); break;
    default: sb_printf(&b, "%s", state_word(st)); break;
    }
    int c = 0;
    if (st != AS_ERROR) {
        c += put_str(y, x, 2, sty(st == AS_THINKING ? C_ACCENT2 : C_ACCENT), spinner(t));
        c += put_str(y, x + c, 1, sty(C_NORMAL), " ");
    }
    const char *hint = st == AS_ERROR ? "" : a->bash_fg > 0 ? "C-x & background  C-g cancel" : "C-g cancel";
    int hw = u8_width(hint);
    put_str_ell(y, x + c, w - c - hw - 2, sty(st == AS_ERROR ? C_ERROR : C_LABEL), b.s);
    put_str(y, x + w - hw, hw, sty(C_DIM), hint);
    sb_free(&b);
}

/* the composer: layout of the input as rows of byte ranges */
typedef struct {
    size_t off, len;
} crow_t;

static crow_t *composer_rows(int w, int *count)
{
    static crow_t *rows; /* only the UI thread comes here */
    static int cap;
    const char *s = sb_str(&S.in);
    size_t n = S.in.len, i = 0, start = 0, brk = 0; /* brk: after the last space of the row */
    int nr = 0, col = 0;
    if (w < 1) w = 1;
    while (i <= n) {
        if (nr == cap) {
            cap = cap ? cap * 2 : 64;
            rows = xrealloc(rows, (size_t)cap * sizeof(*rows));
        }
        if (i == n || s[i] == '\n') {
            rows[nr++] = (crow_t){start, i - start};
            if (i == n) break;
            i++;
            start = brk = i;
            col = 0;
            continue;
        }
        size_t cl = u8_len(s + i);
        int cw = u8_width_n(s + i, cl);
        if (s[i] == '\t') cw = 1;
        if (col + cw > w && i > start) {
            /* wrap after the last space of the row, or inside a long word */
            size_t end = (brk > start && s[i] != ' ') ? brk : i;
            rows[nr++] = (crow_t){start, end - start};
            start = brk = end;
            i = end;
            col = 0;
            continue;
        }
        col += cw;
        i += cl;
        if (s[i - 1] == ' ') brk = i;
    }
    *count = nr;
    return rows;
}

static void draw_composer(int y, int x, int h, int w, int *cy, int *cx)
{
    S.in_y = y;
    S.in_x = x + 2;
    S.in_w = w - 3; /* the last column stays free for the cursor */
    S.in_h = h;
    int rows_y = y;
    if (S.natt) {
        int c = x;
        for (int i = 0; i < S.natt && c < x + w; i++) {
            char sz[32];
            fmt_size(sz, sizeof(sz), (long long)S.att[i].bytes);
            char *t = xasprintf("image %s %s", S.att[i].name, sz);
            c += put_pill(y, c, x + w - c, C_PILL_OFF, t) + 1;
            free(t);
        }
        rows_y++;
        h--;
    }
    int nr;
    crow_t *rows = composer_rows(S.in_w, &nr);
    /* the row with the cursor */
    int crow = nr - 1;
    for (int i = 0; i < nr; i++)
        if (S.cur >= rows[i].off && S.cur <= rows[i].off + rows[i].len) {
            crow = i;
            if (S.cur < rows[i].off + rows[i].len || i == nr - 1 || rows[i + 1].off != S.cur) break;
        }
    int first = crow - h + 1 > 0 ? crow - h + 1 : 0;
    S.in_first = first;
    put_str(rows_y, x, 2, sty(C_PROMPT), G.arrow);
    const char *s = sb_str(&S.in);
    if (!S.in.len) {
        const char *ph = !A.busy ? "Ask anything; @file, /commands, C-x i attaches an image"
                         : can_steer() ? "Type a message: the agent reads it at its next step"
                         : A.mode == MODE_ENSEMBLE || A.mode == MODE_TEAM
                             ? "Type a message: the agents of the run read it at their next step"
                             : "Type a message: it is sent when this run ends";
        put_str_ell(rows_y, x + 2, w - 2, sty(C_DIM), ph);
    }
    long ms = S.mark, me = (long)S.cur;
    if (ms > me) {
        long t = ms;
        ms = me;
        me = t;
    }
    for (int i = first; i < nr && i - first < h; i++) {
        int yy = rows_y + i - first;
        if (S.mark >= 0 && ms != me) {
            /* the region */
            size_t a = rows[i].off, b = rows[i].off + rows[i].len;
            size_t r0 = (size_t)ms > a ? (size_t)ms : a, r1 = (size_t)me < b ? (size_t)me : b;
            if (r0 > b) r0 = b;
            int c = put_strn(yy, x + 2, S.in_w, sty(C_NORMAL), s + a, r0 > a ? r0 - a : 0);
            if (r1 > r0) c += put_strn(yy, x + 2 + c, S.in_w - c, sty(C_SELECTION), s + r0, r1 - r0);
            if (b > r1) put_strn(yy, x + 2 + c, S.in_w - c, sty(C_NORMAL), s + (r1 > a ? r1 : a), b - (r1 > a ? r1 : a));
        } else {
            put_strn(yy, x + 2, S.in_w, sty(C_NORMAL), s + rows[i].off, rows[i].len);
        }
        if (i == crow) {
            *cy = yy;
            *cx = x + 2 + u8_width_n(s + rows[i].off, S.cur - rows[i].off);
        }
    }
    if (nr - first > h) put_str(rows_y + h - 1, x + w - 1, 1, sty(C_DIM), G.ell);
}

/* w as passed to draw_composer */
static int composer_height(int w)
{
    int nr;
    composer_rows(w - 3, &nr);
    int h = nr < 1 ? 1 : nr;
    if (h > 10) h = 10;
    if (h > LINES / 3) h = LINES / 3 > 1 ? LINES / 3 : 1;
    return h + (S.natt ? 1 : 0);
}

static void draw_conversation(int y, int x, int h, int w)
{
    S.conv_y = y;
    S.conv_x = x;
    S.conv_h = h;
    S.conv_w = w;
    build_transcript(w - 1);
    int total = S.nvl;
    if (S.follow || S.top > total - h) S.top = total - h;
    if (S.top < 0) S.top = 0;
    if (S.top >= total - h) S.follow = 1;
    for (int i = 0; i < h; i++) {
        int li = S.top + i;
        if (li >= total) break;
        draw_rline(y + i, x, w - 1, S.vl[li].l);
        draw_selection_line(y + i, x, w - 1, li, S.vl[li].l);
    }
    if (!total) {
        const char *t1 = "nuclear-agent";
        char *t2 = xasprintf("%s on %s", mode_name(A.mode), S.view && S.view->ep ? S.view->ep->name : "");
        put_str(y + h / 2 - 1, x + (w - u8_width(t1)) / 2, w, sty(C_ACCENT), t1);
        put_str(y + h / 2, x + (w - u8_width(t2)) / 2, w, sty(C_DIM), t2);
        char *pp = path_pretty(NULL, A.cwd);
        int pw = u8_width(pp);
        /* a path wider than the pane: from its left edge, cut */
        if (pw >= w) put_str_ell(y + h / 2 + 1, x, w, sty(C_DIM), pp);
        else put_str(y + h / 2 + 1, x + (w - pw) / 2, w - (w - pw) / 2, sty(C_DIM), pp);
        free(pp);
        free(t2);
    }
}

/* what the user decides on must all be seen: characters that a terminal or
 * the renderer would swallow, or that reorder the line, are written out */
static char *reveal(const char *s)
{
    strbuf b;
    sb_init(&b);
    for (; s && *s;) {
        unsigned char c = (unsigned char)*s;
        size_t l = u8_len(s);
        if (c == '\n' || c == '\t') {
            sb_addc(&b, *s++);
        } else if (c < 0x20 || c == 0x7f) {
            sb_printf(&b, "^%c", c == 0x7f ? '?' : c + 64);
            s++;
        } else if (c == 0xc2 && (unsigned char)s[1] < 0xa0 && s[1]) {
            sb_printf(&b, "<U+%04X>", (unsigned char)s[1]);
            s += 2;
        } else if (l == 3 && c == 0xe2 && (((unsigned char)s[1] == 0x80 && (((unsigned char)s[2] >= 0x8b && (unsigned char)s[2] <= 0x8f) ||
                                                                       ((unsigned char)s[2] >= 0xa8 && (unsigned char)s[2] <= 0xae))) ||
                                           ((unsigned char)s[1] == 0x81 && (unsigned char)s[2] >= 0xa0))) {
            /* zero width and direction marks */
            sb_printf(&b, "<U+%04X>", 0x2000 | ((unsigned char)s[1] & 0x3f) << 6 | ((unsigned char)s[2] & 0x3f));
            s += 3;
        } else {
            sb_addn(&b, s, l);
            s += l;
        }
    }
    return sb_steal(&b);
}

/* the permission / question dialog */
static void draw_perm(perm_req_t *r)
{
    if (r != S.perm_seen) {
        S.perm_seen = r;
        S.perm_shown_ms = now_ms();
        S.perm_typing = S.perm_shown_ms - S.last_key_ms < 1000;
    }
    int w = COLS - 8 < 100 ? COLS - 8 : 100;
    if (w < 30) w = COLS - 2;
    int maxh = LINES - 4;
    rlines_t det;
    rl_init(&det);
    char *detail = r->detail ? reveal(r->detail) : NULL, *summary = reveal(r->summary);
    if (detail && *detail) {
        if (r->detail_kind == DK_DIFF) diff_render(detail, w - 4, &det);
        else if (r->detail_kind == DK_CODE) {
            const char *lang = !strcmp(r->tool, "bash") ? "sh"
                               : !strncmp(r->tool, "mcp_", 4) ? "json"
                                                               : lang_for_path(r->summary ? r->summary : "");
            code_render(detail, lang, w - 4, 0, 1, &det);
        }
        else text_render(detail, w - 4, C_NORMAL, 0, &det);
    }
    rlines_t sum;
    rl_init(&sum);
    text_render(summary, w - 4, r->is_question ? C_NORMAL : C_TOOL_ARG, r->is_question ? 0 : FX_BOLD, &sum);
    free(detail);
    free(summary);
    int nopt = (int)r->options.n;
    int q = r->is_question;
    /* rows that always show: the options, and a question's answer line */
    int tail = (nopt ? nopt + 1 : 0) + (q ? 2 : 0);
    int body = sum.n + (det.n ? det.n + 1 : 0) + tail;
    int h = body + 4;
    if (h > maxh) h = maxh;
    int y = (LINES - h) / 2, x = (COLS - w) / 2;
    for (int i = 0; i < h; i++) fill(y + i, x, w, sty(C_NORMAL));
    box_u(y, x, h, w, sty(C_ACCENT));
    char *title = q ? xasprintf("Question from %s", r->agent->name)
                    : xasprintf("Allow %s?  (%s)", r->tool, r->agent->name);
    edge_text(y, x + 2, w - 4, sty(C_TITLE_FOCUS), title);
    free(title);
    int yy = y + 1, inner = h - 3;
    /* the options and the answer line stay; the summary gets what is left
     * (a question's text scrolls with PgUp PgDn), then the detail scrolls */
    int sum_rows = inner - tail - (det.n ? 2 : 0);
    if (sum_rows < 1) sum_rows = 1;
    if (sum_rows > sum.n) sum_rows = sum.n;
    int sum_top = 0;
    if (q && sum.n > sum_rows) {
        if (S.perm_top > sum.n - sum_rows) S.perm_top = sum.n - sum_rows;
        if (S.perm_top < 0) S.perm_top = 0;
        sum_top = S.perm_top;
        draw_scroll_edge(yy, x + w - 1, sum_rows, sum_top, sum.n);
    }
    for (int i = 0; i < sum_rows; i++) draw_rline(yy++, x + 2, w - 4, &sum.v[sum_top + i]);
    int room = inner - sum_rows - tail - (det.n ? 1 : 0);
    if (room < 0) room = 0;
    if (det.n && room > 0) {
        yy++;
        if (S.perm_top > det.n - room) S.perm_top = det.n - room;
        if (S.perm_top < 0) S.perm_top = 0;
        for (int i = 0; i < room && S.perm_top + i < det.n; i++) draw_rline(yy++, x + 2, w - 4, &det.v[S.perm_top + i]);
        if (det.n > room) draw_scroll_edge(y + 2 + sum_rows, x + w - 1, room, S.perm_top, det.n);
    }
    if (nopt) {
        yy++;
        for (int i = 0; i < nopt && yy < y + h - 2; i++) {
            char k[16];
            snprintf(k, sizeof(k), "%d", i + 1);
            int c = put_str(yy, x + 2, 3, sty(C_HINT_KEY), k);
            put_str_ell(yy++, x + 3 + c, w - 6 - c, sty(C_NORMAL), r->options.v[i]);
        }
    }
    if (q && yy + 1 < y + h - 2) {
        /* what the user types (the composer is under the dialog) */
        yy++;
        int c = put_str(yy, x + 2, 2, sty(C_ACCENT), "> ");
        int avail = w - 4 - c - 1;
        const char *t = sb_str(&S.in);
        int tw = u8_width(t);
        const char *show = t;
        while (tw > avail && *show) {
            size_t l = u8_len(show);
            tw -= u8_width_n(show, l);
            show += l;
        }
        int used = put_str(yy, x + 2 + c, avail, sty(C_NORMAL), show);
        put_str(yy, x + 2 + c + used, 1, sty(C_SELECTION), " ");
    }
    static const char *const hp[] = {"y", "allow", "a", "always", "n", "deny", "e", "deny and say why", "Y", "yolo", NULL};
    static const char *const hf[] = {"y", "allow once", "n", "deny", "e", "deny and say why", NULL};
    static const char *const hq[] = {"RET", "answer", "1-9", "pick", "C-g", "skip", NULL};
    const char *const *hk = r->is_question ? hq : r->force ? hf : hp;
    static const char *const hg[] = {"", "keys go to your input until you pause", NULL};
    if (S.perm_typing || now_ms() - S.perm_shown_ms < 600) hk = hg;
    int hw = hints_width(hk);
    put_hints(y + h - 2, x + 2, w - 4, hk);
    if (!r->is_question && r->pattern && hw + 12 < w - 4) {
        char *p = xasprintf("always: %s", r->pattern);
        put_str_right(y + h - 1, x + 2, w - 4, sty(C_DIM), p);
        free(p);
    }
    rl_free(&det);
    rl_free(&sum);
}

static void draw_help(void)
{
    static const char *const keys[] = {
        "RET / M-RET C-j", "send / new line",
        "C-a C-e C-b C-f", "line start / end, back / forward",
        "M-b M-f M-d M-DEL", "word back / forward / kill / kill back",
        "C-k C-u C-w C-y M-y", "kill line / to start / region or word, yank, yank-pop",
        "C-SPC M-w", "set mark, copy region",
        "C-/ C-_", "undo",
        "M-p M-n  C-up C-down", "input history",
        "C-g  ESC ESC", "cancel the running turn",
        "PgUp PgDn M-< M->", "scroll the conversation, top, bottom",
        "C-t / C-o", "fold all thinking / all tool output",
        "C-x i", "attach an image (also: paste or drop a path)",
        "C-x m / C-x e", "switch mode / endpoint",
        "F3  /settings", "settings: endpoints, general, teams, MCP and language servers",
        "C-x o  M-1..M-9", "view the next / the n-th agent",
        "C-x y", "yolo mode on / off",
        "C-x t", "tools: switch tools on and off (the filter)",
        "C-x s / C-x n", "sessions / new session",
        "C-x c", "compact the conversation",
        "C-x j  /jobs", "background jobs: output, stop",
        "C-x &", "move the running command to the background",
        "C-x Q  /queued", "the waiting messages: read, inject, edit, delete",
        "C-x q", "take the waiting messages back into the input",
        "C-x 1", "show or hide the side pane",
        "M-PgUp M-PgDn", "scroll the side pane (also: the wheel over it)",
        "M-x", "commands, with completion",
        "/skills  /<skill> ...", "list the skills / use one for a request",
        "C-l", "redraw",
        "C-x C-c  C-q", "quit",
        "", "",
        "mouse", "drag selects into PRIMARY, middle click pastes,",
        "", "click folds/unfolds, wheel scrolls, F2 gives the mouse back",
        "/commands", "/mode /model /yolo /image /new /sessions /compact /tools /jobs /queued /help",
    };
    int n = (int)ARRAY_LEN(keys) / 2;
    int kw = 0, dw = 0;
    for (int i = 0; i < n; i++) {
        kw = NA_MAX(kw, u8_width(keys[2 * i]));
        dw = NA_MAX(dw, u8_width(keys[2 * i + 1]));
    }
    int w = NA_MIN(COLS - 4, kw + dw + 7), h = NA_MIN(LINES - 2, n + 4);
    int y = (LINES - h) / 2, x = (COLS - w) / 2;
    for (int i = 0; i < h; i++) fill(y + i, x, w, sty(C_NORMAL));
    box_u(y, x, h, w, sty(C_BORDER));
    edge_text(y, x + 2, w - 4, sty(C_TITLE_FOCUS), "Keys");
    /* on a small screen it scrolls (arrows, PgUp PgDn, the wheel) */
    int rows = h - 4;
    S.help_max = n > rows ? n - rows : 0;
    if (S.help_top > S.help_max) S.help_top = S.help_max;
    if (S.help_top < 0) S.help_top = 0;
    for (int r = 0; r < rows && S.help_top + r < n; r++) {
        int i = S.help_top + r;
        put_str(y + 2 + r, x + 2, kw, sty(C_HINT_KEY), keys[2 * i]);
        put_str_ell(y + 2 + r, x + 4 + kw, w - kw - 6, sty(C_NORMAL), keys[2 * i + 1]);
    }
    draw_scroll_edge(y + 2, x + w - 1, rows, S.help_top, n);
    edge_text_right(y + h - 1, x + w - 2, w - 4, sty(C_TITLE),
                    S.help_max ? (S.help_top < S.help_max ? "more below: arrows, PgDn; other keys close"
                                                          : "arrows, PgUp scroll; other keys close")
                               : "any key closes");
}

static void draw_hints(int y)
{
    fill(y, 0, COLS, sty(C_NORMAL));
    if (S.msg[0] && now_ms() < S.msg_until) {
        put_str_ell(y, 1, COLS - 2, S.msg_err ? sty(C_ERROR) : sty(C_OK), S.msg);
        return;
    }
    S.msg[0] = 0;
    put_hints(y, 1, COLS - 2, A.busy ? hints_busy : hints_idle);
}

/* the minibuffer, when a prompt is open, draws over the hint line */
static struct {
    int open;
    const char *prompt;
    strbuf text;
    size_t cur;
    strlist cands;
    int csel;
} MB;

static void draw_minibuffer(int y, int *cy, int *cx)
{
    fill(y, 0, COLS, sty(C_NORMAL));
    int x = 1 + put_str(y, 1, COLS - 2, sty(C_PROMPT), MB.prompt);
    x += put_str(y, x, 1, sty(C_NORMAL), " ");
    const char *t = sb_str(&MB.text);
    size_t cur = MB.cur <= MB.text.len ? MB.cur : MB.text.len;
    int avail = COLS - x - 2;
    if (avail < 1) avail = 1;
    /* scrolled only as far as the cursor needs: typing at the end shows
     * the tail, C-a the start */
    const char *shown = t;
    while (*shown && (size_t)(shown - t) < cur && u8_width_n(shown, cur - (size_t)(shown - t)) > avail)
        shown += u8_len(shown);
    put_str(y, x, COLS - x - 1, sty(C_NORMAL), shown);
    *cy = y;
    *cx = x + u8_width_n(shown, cur - (size_t)(shown - t));
    /* candidates above */
    int nc = (int)MB.cands.n;
    if (nc) {
        int h = nc < 10 ? nc : 10, w = 0;
        for (int i = 0; i < nc; i++) w = NA_MAX(w, u8_width(MB.cands.v[i]));
        w = NA_MIN(w + 4, COLS - 2);
        int first = MB.csel >= h ? MB.csel - h + 1 : 0;
        for (int i = 0; i < h; i++) {
            int k = first + i;
            int a = k == MB.csel ? sty(C_COMPLETION_SEL) : sty(C_COMPLETION);
            fill(y - h + i, x - 1, w, a);
            put_str_ell(y - h + i, x, w - 2, a, MB.cands.v[k]);
        }
    }
}

/* dialogs open on top of the screen (menus, forms), innermost last: each
 * frame draws them all, so a minibuffer or a nested menu keeps its dialog
 * visible, and the terminal gets one update per frame, never the screen
 * without its dialog first (that flickered and doubled the output) */
typedef struct {
    void (*fn)(void *);
    void *arg;
} overlay_t;
static overlay_t overlays[8];
static int noverlays;

static void overlay_push(void (*fn)(void *), void *arg)
{
    if (noverlays < (int)ARRAY_LEN(overlays)) overlays[noverlays] = (overlay_t){fn, arg};
    noverlays++;
}

static void overlay_pop(void) { noverlays--; }

/* the whole screen into curses' buffer, not yet sent: callers that paint
 * a box on top call refresh() once afterwards */
static void draw_frame(void)
{
    erase();
    app_lock();
    if (!S.view) S.view = A.main;
    draw_topbar();
    int top = 1, bottom = LINES - 2, h = bottom - top + 1;
    int sw = S.side && COLS >= 70 ? (COLS / 4 < 26 ? 26 : COLS / 4 > 40 ? 40 : COLS / 4) : 0;
    S.side_w = sw;
    box_u(top, 0, h, COLS, sty(C_BORDER));
    if (sw) {
        put_str(top, sw, 1, sty(C_BORDER), G.tt);
        vline_u(top + 1, sw, h - 2, sty(C_BORDER), G.v);
        put_str(bottom, sw, 1, sty(C_BORDER), G.bt);
        edge_text(top, 2, sw - 3, sty(C_TITLE), "Session");
        if (A.title) edge_text_right(bottom, sw - 1, sw - 4, sty(C_DIM), A.title);
        draw_side(top + 1, 1, h - 2, sw - 1);
    }
    int cx0 = sw ? sw + 1 : 1, cw = COLS - cx0 - 1;
    /* the conversation title */
    agent_t *v = S.view;
    if (v) {
        v->unseen = 0;
        edge_text(top, cx0 + 1, cw / 2, sty(C_TITLE_FOCUS), v->name);
        char *r = NULL;
        if (v->tok_prompt || v->tok_completion) {
            char a[16], b[16];
            fmt_count(a, sizeof(a), v->tok_prompt);
            fmt_count(b, sizeof(b), v->tok_completion);
            r = xasprintf("%s in  %s out", a, b);
        }
        if (r) edge_text_right(top, cx0 + cw - 1, cw / 2, sty(C_TITLE), r);
        free(r);
    }
    int ch = composer_height(cw - 1);
    int comp_y = bottom - ch;
    int act_y = comp_y - 1, sep_y = act_y - 1;
    int conv_h = sep_y - (top + 1);
    if (conv_h < 1) conv_h = 1;
    draw_conversation(top + 1, cx0 + 1, conv_h, cw - 1);
    if (S.nvl > conv_h) draw_scroll_edge(top + 1, COLS - 1, conv_h, S.top, S.nvl);
    /* the rule between the conversation and the composer */
    put_str(sep_y, cx0 - 1, 1, sty(C_BORDER), G.lt);
    hline_u(sep_y, cx0, cw, sty(C_BORDER), G.h);
    put_str(sep_y, COLS - 1, 1, sty(C_BORDER), G.rt);
    if (!S.follow) edge_text_right(sep_y, cx0 + cw - 1, cw / 2, sty(C_ACCENT), "more below (M->)");
    {
        /* the messages that wait, on the separator above the composer */
        char *first = NULL;
        int np = pending_count(&first);
        if (np) {
            for (char *q = first; *q; q++)
                if (*q == '\n' || *q == '\t') *q = ' ';
            char *t = np == 1 ? xasprintf("queued: %s", first) : xasprintf("%d queued: %s", np, first);
            static const char hint[] = "C-x Q view";
            int hw = (int)sizeof(hint) - 1 + 2;
            int room = S.follow ? cw - 4 : cw / 2 - 2;
            int tw = NA_MIN(u8_width(t) + 2, room - hw - 1);
            if (tw > 8) {
                edge_text(sep_y, cx0 + 1, tw, sty(C_ACCENT2), t);
                edge_text(sep_y, cx0 + 1 + tw + 1, hw, sty(C_DIM), hint);
            }
            free(t);
        }
        free(first);
    }
    draw_activity(act_y, cx0 + 1, cw - 1);
    int cy = -1, cxp = 0;
    draw_composer(comp_y, cx0 + 1, ch, cw - 1, &cy, &cxp);
    perm_req_t *pr = A.perms;
    if (pr != S.perm_shown) {
        S.perm_shown = pr;
        S.perm_top = 0;
    }
    if (pr) draw_perm(pr);
    app_unlock();
    if (S.help) draw_help();
    for (int i = 0; i < noverlays && i < (int)ARRAY_LEN(overlays); i++) overlays[i].fn(overlays[i].arg);
    if (MB.open) draw_minibuffer(LINES - 1, &cy, &cxp);
    else draw_hints(LINES - 1);
    if (cy >= 0 && !S.help && (!pr || MB.open) && (!noverlays || MB.open)) {
        curs_set(1);
        move(cy, cxp);
    } else {
        curs_set(0);
    }
}

static void draw(void)
{
    draw_frame();
    refresh();
}

/* ======================================================================
 * modal helpers: minibuffer and menus
 * ====================================================================== */

typedef void (*completer_fn)(const char *in, strlist *out);

static void wake_drain(void) { app_woken(); }

/* read a line in the minibuffer; NULL when cancelled */
static char *mb_read(const char *prompt, const char *initial, completer_fn comp)
{
    MB.open = 1;
    MB.prompt = prompt;
    sb_init(&MB.text);
    sb_add(&MB.text, initial ? initial : "");
    MB.cur = MB.text.len;
    sl_init(&MB.cands);
    MB.csel = 0;
    char *res = NULL;
    int done = 0;
    while (!done) {
        sl_free(&MB.cands);
        if (comp) comp(sb_str(&MB.text), &MB.cands);
        if (MB.csel >= (int)MB.cands.n) MB.csel = MB.cands.n ? (int)MB.cands.n - 1 : 0;
        draw();
        int k = ui_getkey(250);
        if (k < 0) {
            wake_drain();
            continue;
        }
        switch (k) {
        case KQUIT:
        case CTRL('g'):
        case 27: done = 1; break;
        case '\r':
        case CTRL('j'):
            if (MB.cands.n && comp && MB.csel < (int)MB.cands.n &&
                strcmp(sb_str(&MB.text), MB.cands.v[MB.csel]) && MB.text.len < strlen(MB.cands.v[MB.csel]) &&
                str_starts(MB.cands.v[MB.csel], sb_str(&MB.text)) && MB.cands.n == 1) {
                sb_clear(&MB.text);
                sb_add(&MB.text, MB.cands.v[MB.csel]);
            }
            res = xstrdup(sb_str(&MB.text));
            done = 1;
            break;
        case '\t':
            if (MB.cands.n) {
                const char *c = MB.cands.v[MB.csel < (int)MB.cands.n ? MB.csel : 0];
                /* the common prefix of all candidates, else the selected */
                size_t pl = strlen(MB.cands.v[0]);
                for (size_t i = 1; i < MB.cands.n; i++) {
                    size_t j = 0;
                    while (j < pl && MB.cands.v[i][j] == MB.cands.v[0][j]) j++;
                    pl = j;
                }
                sb_clear(&MB.text);
                if (pl > MB.text.len && MB.cands.n > 1) sb_addn(&MB.text, MB.cands.v[0], pl);
                else sb_add(&MB.text, c);
                MB.cur = MB.text.len;
            }
            break;
        case KEY_UP:
        case CTRL('p'):
            if (MB.csel > 0) MB.csel--;
            break;
        case KEY_DOWN:
        case CTRL('n'):
            if (MB.csel + 1 < (int)MB.cands.n) MB.csel++;
            break;
        case KEY_LEFT:
        case CTRL('b'):
            if (MB.cur) MB.cur -= u8_prev_len(MB.text.s, MB.cur);
            break;
        case KEY_RIGHT:
        case CTRL('f'):
            if (MB.cur < MB.text.len) MB.cur += u8_len(MB.text.s + MB.cur);
            break;
        case CTRL('a'):
        case KEY_HOME: MB.cur = 0; break;
        case CTRL('e'):
        case KEY_END: MB.cur = MB.text.len; break;
        case CTRL('u'):
            memmove(MB.text.s, MB.text.s + MB.cur, MB.text.len - MB.cur + 1);
            MB.text.len -= MB.cur;
            MB.cur = 0;
            break;
        case CTRL('k'):
            MB.text.len = MB.cur;
            if (MB.text.s) MB.text.s[MB.cur] = 0;
            break;
        case 127:
        case CTRL('h'):
            if (MB.cur) {
                size_t l = u8_prev_len(MB.text.s, MB.cur);
                memmove(MB.text.s + MB.cur - l, MB.text.s + MB.cur, MB.text.len - MB.cur + 1);
                MB.text.len -= l;
                MB.cur -= l;
            }
            break;
        case CTRL('w'):
        case KMETA | 127: {
            size_t n = MB.cur;
            while (n && MB.text.s[n - 1] == ' ') n--;
            while (n && MB.text.s[n - 1] != ' ' && MB.text.s[n - 1] != '/') n--;
            memmove(MB.text.s + n, MB.text.s + MB.cur, MB.text.len - MB.cur + 1);
            MB.text.len -= MB.cur - n;
            MB.cur = n;
            break;
        }
        case CTRL('y'): {
            char *p = ui_paste_primary();
            if (p) {
                char *nl = strchr(p, '\n');
                if (nl) *nl = 0;
                strbuf nb;
                sb_init(&nb);
                sb_addn(&nb, sb_str(&MB.text), MB.cur);
                sb_add(&nb, p);
                sb_add(&nb, sb_str(&MB.text) + MB.cur);
                MB.cur += strlen(p);
                sb_free(&MB.text);
                MB.text = nb;
                free(p);
            }
            break;
        }
        case KPASTE: {
            const char *p = ui_paste_text();
            strbuf nb;
            sb_init(&nb);
            sb_addn(&nb, sb_str(&MB.text), MB.cur);
            for (const char *q = p; *q; q++)
                if (*q != '\n') sb_addc(&nb, *q);
            size_t add = nb.len - MB.cur;
            sb_add(&nb, sb_str(&MB.text) + MB.cur);
            MB.cur += add;
            sb_free(&MB.text);
            MB.text = nb;
            break;
        }
        case KEY_RESIZE: break;
        case KMOUSE: {
            const mouse_ev *e = ui_last_mouse();
            if (e->type == MB_MIDDLE) {
                char *p = ui_paste_primary();
                if (p) {
                    char *nl = strchr(p, '\n');
                    if (nl) *nl = 0;
                    sb_add(&MB.text, p);
                    MB.cur = MB.text.len;
                    free(p);
                }
            }
            break;
        }
        default:
            if (k >= 0x20 && k < KMETA && k != 127 && k < 0x110000 && !(k >= KEY_MIN && k <= KEY_MAX)) {
                char mb[MB_LEN_MAX];
                mbstate_t st;
                memset(&st, 0, sizeof(st));
                size_t n = wcrtomb(mb, (wchar_t)k, &st);
                if (n != (size_t)-1) {
                    strbuf nb;
                    sb_init(&nb);
                    sb_addn(&nb, sb_str(&MB.text), MB.cur);
                    sb_addn(&nb, mb, n);
                    sb_add(&nb, sb_str(&MB.text) + MB.cur);
                    MB.cur += n;
                    sb_free(&MB.text);
                    MB.text = nb;
                    MB.csel = 0;
                }
            }
            break;
        }
    }
    MB.open = 0;
    sb_free(&MB.text);
    sl_free(&MB.cands);
    S.dirty = 1;
    return res;
}

typedef struct {
    const char *title, *footer;
    char **items;
    int n, sel, top, *toggles;
    int y, x, h, w, rows; /* the box, as last drawn (for the mouse) */
} menu_t;

static int menu_last_top; /* the scroll of the menu that closed last */

static void menu_draw(void *arg)
{
    menu_t *m = arg;
    int n = m->n, sel = m->sel;
    int w = 0;
    for (int i = 0; i < n; i++) w = NA_MAX(w, u8_width(m->items[i]));
    w += m->toggles ? 10 : 6;
    /* wide enough for the title and the footer too (still within the screen) */
    if (m->title) w = NA_MAX(w, u8_width(m->title) + 6);
    if (m->footer) w = NA_MAX(w, u8_width(m->footer) + 6);
    w = NA_MIN(NA_MAX(w, 40), COLS - 4);
    int h = NA_MIN(n + 4, LINES - 4);
    if (h < 5) h = NA_MIN(5, LINES);
    int y = (LINES - h) / 2, x = (COLS - w) / 2, rows = h - 4;
    if (rows < 1) rows = 1;
    if (sel < m->top) m->top = sel;
    if (sel >= m->top + rows) m->top = sel - rows + 1;
    if (m->top < 0) m->top = 0;
    int top = m->top;
    m->y = y, m->x = x, m->h = h, m->w = w, m->rows = rows;
    for (int i = 0; i < h; i++) fill(y + i, x, w, sty(C_NORMAL));
    box_u(y, x, h, w, sty(C_ACCENT));
    edge_text(y, x + 2, w - 4, sty(C_TITLE_FOCUS), m->title);
    for (int i = 0; i < rows && top + i < n; i++) {
        int k = top + i;
        int a = k == sel ? sty(C_SELECTED) : sty(C_NORMAL);
        fill(y + 2 + i, x + 1, w - 2, a);
        int c = x + 2;
        if (k == sel) put_str(y + 2 + i, x + 1, 1, sty_on(C_ACCENT, C_SELECTED), G.bar);
        if (m->toggles) {
            int on = m->toggles[k];
            c += put_str(y + 2 + i, c, 4, k == sel ? sty_on(on ? C_OK : C_DIM, C_SELECTED) : sty(on ? C_OK : C_DIM),
                         on ? "[x]" : "[ ]");
            c++;
        }
        put_str_ell(y + 2 + i, c, x + w - c - 2, a, m->items[k]);
    }
    if (n > rows) draw_scroll_edge(y + 2, x + w - 1, rows, top, n);
    edge_text_right(y + h - 1, x + w - 2, w - 4, sty(C_TITLE),
                    m->footer ? m->footer : m->toggles ? "SPC switch  RET done" : "RET choose  C-g cancel");
}

/* a list to choose from; returns the index or -1. With toggles (non-NULL)
 * SPC switches entries and RET closes. */
/* a framed list; RET returns the index, C-g -1; a key in keys returns
 * 1000 + the key (with *selp at the selected row) */
static int menu_ex(const char *title, char **items, int n, int *selp, int *toggles, const char *footer,
                   const char *keys)
{
    menu_t m = {.title = title, .footer = footer, .items = items, .n = n, .sel = *selp, .toggles = toggles};
    if (m.sel >= n) m.sel = n > 0 ? n - 1 : 0;
    if (m.sel < 0) m.sel = 0;
    overlay_push(menu_draw, &m);
#define MRET(v) \
    do { \
        overlay_pop(); \
        *selp = m.sel; \
        menu_last_top = m.top; \
        return (v); \
    } while (0)
    int redraw = 1;
    for (;;) {
        /* curses sends only what changed: an idle dialog costs the
         * terminal nothing, while the screen below may still move */
        if (redraw) draw();
        redraw = 1;
        int k = ui_getkey(250);
        if (k < 0) {
            wake_drain();
            continue;
        }
        if (k == KQUIT) MRET(-1);
        int sel = m.sel, rows = m.rows;
        switch (k) {
        case KEY_UP:
        case CTRL('p'): if (sel > 0) sel--; break;
        case KEY_DOWN:
        case CTRL('n'): if (sel + 1 < n) sel++; break;
        case KEY_PPAGE:
        case KMETA | 'v': sel = sel - rows > 0 ? sel - rows : 0; break;
        case KEY_NPAGE:
        case CTRL('v'): sel = sel + rows < n ? sel + rows : n - 1; break;
        case KEY_HOME:
        case KMETA | '<': sel = 0; break;
        case KEY_END:
        case KMETA | '>': sel = n - 1; break;
        case KEY_RESIZE: ui_force_full_redraw(); break;
        case ' ':
            if (toggles && n) toggles[sel] = !toggles[sel];
            else if (!toggles) {
                m.sel = sel;
                MRET(sel);
            }
            break;
        case '\r':
        case CTRL('j'): MRET(toggles ? 0 : sel);
        case CTRL('g'):
        case 27:
        case 'q': MRET(toggles ? 0 : -1);
        case KMOUSE: {
            const mouse_ev *e = ui_last_mouse();
            int row = e->y - (m.y + 2);
            if (e->type == MB_WHEEL_UP && sel > 0) sel--;
            else if (e->type == MB_WHEEL_DOWN && sel + 1 < n) sel++;
            else if ((e->type == MB_PRESS || e->type == MB_CLICK2) && row >= 0 && row < rows && m.top + row < n) {
                sel = m.top + row;
                if (toggles) toggles[sel] = !toggles[sel];
                else {
                    m.sel = sel;
                    MRET(sel);
                }
            } else {
                redraw = 0; /* motion, a release: nothing to show */
            }
            break;
        }
        default:
            if (keys && k > 0 && k < 128 && strchr(keys, k)) MRET(1000 + k);
            redraw = 0;
            break;
        }
        m.sel = sel;
    }
#undef MRET
}

static int menu(const char *title, char **items, int n, int sel, int *toggles, const char *footer)
{
    return menu_ex(title, items, n, &sel, toggles, footer, NULL);
}

/* ---- completers ------------------------------------------------------- */

static void complete_path(const char *in, strlist *out)
{
    char *dir, *base;
    const char *sl = strrchr(in, '/');
    if (sl) {
        dir = xstrndup(in, (size_t)(sl - in + 1));
        base = xstrdup(sl + 1);
    } else {
        dir = xstrdup("");
        base = xstrdup(in);
    }
    char *abs = path_resolve(A.cwd, *dir ? dir : ".");
    DIR *d = opendir(abs);
    struct dirent *e;
    while (d && (e = readdir(d)) && out->n < 200) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        if (e->d_name[0] == '.' && base[0] != '.') continue;
        if (!str_starts(e->d_name, base)) continue;
        char *full = path_join(abs, e->d_name);
        int isdir = dir_exists(full);
        free(full);
        sl_push_own(out, xasprintf("%s%s%s", dir, e->d_name, isdir ? "/" : ""));
    }
    if (d) closedir(d);
    sl_sort(out);
    free(abs);
    free(dir);
    free(base);
}

static const char *const commands[] = {
    "new-session", "sessions", "mode-single", "mode-ensemble", "mode-orchestra", "mode-team", "endpoint", "settings",
    "yolo", "tools", "attach-image", "compact", "cancel", "agents", "toggle-thinking",
    "toggle-tool-output", "toggle-side-pane", "copy-last-answer", "copy-conversation",
    "mouse", "probe-endpoints", "mcp-restart", "lsp-restart", "skills", "write-config", "help", "quit",
    "jobs", "background-command", "queued",
};

static void complete_command(const char *in, strlist *out)
{
    for (size_t i = 0; i < ARRAY_LEN(commands); i++)
        if (strstr(commands[i], in)) sl_push(out, commands[i]);
}

/* ======================================================================
 * actions
 * ====================================================================== */

static void attach_path(const char *p)
{
    char *abs = path_resolve(A.cwd, p);
    char *err = NULL;
    image_t *im = image_load(abs, &err);
    free(abs);
    if (!im) {
        message(1, "%s", err);
        free(err);
        return;
    }
    S.att = xrealloc(S.att, sizeof(image_t) * (size_t)(S.natt + 1));
    S.att[S.natt++] = *im;
    free(im);
    endpoint_t *ep = S.view ? S.view->ep : NULL;
    if (ep && !ep->vision) message(1, "%s does not take images (vision is off for it)", ep->name);
    else message(0, "Attached %s", S.att[S.natt - 1].name);
}

static void cmd_attach(void)
{
    char *p = mb_read("Attach image:", "", complete_path);
    if (p && *p) attach_path(p);
    free(p);
}

static void set_view(agent_t *a)
{
    S.view = a;
    S.follow = 1;
    S.sel_on = 0;
    S.dirty = 1;
}

/* the one way the main agent changes endpoint (C-x e, /model NAME, a mode
 * switch): the choice is remembered for the mode (the orchestra's master or
 * the default), and the move goes through agent_switch_endpoint, which
 * compacts first when the conversation is too long for the new context */
static int main_use_endpoint(endpoint_t *e, int remember, int quiet)
{
    if (!e || !A.main) return 0;
    if (remember) {
        if (A.mode == MODE_ORCHESTRA) {
            free(CF.orchestra.master);
            CF.orchestra.master = xstrdup(e->name);
        } else {
            CF.default_ep = (int)(e - CF.eps);
        }
    }
    if (A.main->ep == e && !A.main->ep_next) return 0;
    agent_switch_endpoint(A.main, e);
    if (!quiet)
        message(0, "The main agent %s %s (%s)", A.main->ep == e ? "now uses" : "moves at its next request to",
                e->name, ep_model(e));
    return 1;
}

static void cmd_mode(int m)
{
    if (A.busy) {
        message(1, "Wait for the turn to end (or cancel it with C-g) before switching modes");
        return;
    }
    if (m < 0) m = (A.mode + 1) % MODE__COUNT;
    app_lock();
    A.mode = m;
    app_unlock();
    /* the orchestra's master leads there; the default everywhere else */
    endpoint_t *e = m == MODE_ORCHESTRA && CF.orchestra.master ? conf_endpoint(CF.orchestra.master) : NULL;
    if (!e && CF.default_ep >= 0 && CF.default_ep < CF.neps && !CF.eps[CF.default_ep].removed)
        e = &CF.eps[CF.default_ep];
    const char *what = m == MODE_SINGLE ? "one model answers"
                       : m == MODE_ENSEMBLE ? "workers answer independently, a judge votes"
                       : m == MODE_ORCHESTRA ? "the master delegates to subagents on the endpoints"
                                             : "plan, two ideas, solve, test, review and repair";
    if (main_use_endpoint(e, 0, 1))
        message(0, "Mode: %s (%s); the main agent is on %s", mode_name(m), what, e->name);
    else
        message(0, "Mode: %s (%s)", mode_name(m), what);
}

/* ======================================================================
 * settings: endpoints, general settings and teams
 * ====================================================================== */

enum { FT_STR, FT_SECRET, FT_INT, FT_DBL, FT_BOOL, FT_TRI, FT_CHOICE, FT_ACTION };

typedef struct {
    const char *label;
    int type;
    void *ptr;                /* char **, int *, double * */
    const char *const *opts;  /* FT_CHOICE: NULL-terminated */
    const char *hint;
} field_t;

static char *field_value(const field_t *f)
{
    switch (f->type) {
    case FT_STR: {
        char *v = *(char **)f->ptr;
        return xstrdup(v && *v ? v : "-");
    }
    case FT_SECRET: {
        char *v = *(char **)f->ptr;
        return v && *v ? xasprintf("set (%zu characters)", strlen(v)) : xstrdup("-");
    }
    case FT_INT: return xasprintf("%d", *(int *)f->ptr);
    case FT_DBL: {
        double d = *(double *)f->ptr;
        return d == NA_UNSET ? xstrdup("server default") : xasprintf("%g", d);
    }
    case FT_BOOL: return xstrdup(*(int *)f->ptr ? "yes" : "no");
    case FT_TRI: {
        int v = *(int *)f->ptr;
        return xstrdup(v < 0 ? "server default" : v ? "on" : "off");
    }
    case FT_CHOICE: return xstrdup(f->opts[*(int *)f->ptr]);
    default: return xstrdup("");
    }
}

/* edit one field; 1 if it changed */
static int field_edit(field_t *f)
{
    switch (f->type) {
    case FT_STR:
    case FT_SECRET: {
        char *cur = *(char **)f->ptr;
        char *pr = xasprintf("%s%s%s: ", f->label, f->hint ? " " : "", f->hint ? f->hint : "");
        char *v = mb_read(pr, f->type == FT_SECRET ? "" : cur, NULL);
        free(pr);
        if (!v) return 0;
        str_trim(v);
        if (f->type == FT_SECRET && !*v) {
            free(v);
            return 0; /* empty keeps the key */
        }
        if (f->type == FT_SECRET && !strcmp(v, "-")) {
            free(v);
            *(char **)f->ptr = NULL; /* "-" removes it; the old string may be in use: kept */
            return 1;
        }
        *(char **)f->ptr = *v ? v : NULL; /* the old string may still be in use: kept */
        if (!*v) free(v);
        return 1;
    }
    case FT_INT:
    case FT_DBL: {
        char *cur = field_value(f);
        char *pr = xasprintf("%s%s%s: ", f->label, f->hint ? " " : "", f->hint ? f->hint : "");
        char *v = mb_read(pr, f->type == FT_DBL && *(double *)f->ptr == NA_UNSET ? "" : cur, NULL);
        free(pr);
        free(cur);
        if (!v) return 0;
        str_trim(v);
        if (f->type == FT_INT) *(int *)f->ptr = atoi(v);
        else *(double *)f->ptr = *v ? atof(v) : NA_UNSET;
        free(v);
        return 1;
    }
    case FT_BOOL: *(int *)f->ptr = !*(int *)f->ptr; return 1;
    case FT_TRI: {
        int *v = f->ptr;
        *v = *v < 0 ? 1 : *v ? 0 : -1;
        return 1;
    }
    case FT_CHOICE: {
        int n = 0;
        while (f->opts[n]) n++;
        char **items = xcalloc((size_t)n, sizeof(char *));
        for (int i = 0; i < n; i++) items[i] = (char *)f->opts[i];
        int k = menu(f->label, items, n, *(int *)f->ptr, NULL, NULL);
        free(items);
        if (k < 0) return 0;
        *(int *)f->ptr = k;
        return 1;
    }
    default: return 0;
    }
}

/* a form: returns the index of the action chosen, -1 on C-g; *dirty set
 * when a field changed */
static int form_sel; /* the row of the last form, kept across its actions */

static int form(const char *title, field_t *f, int n, int *dirty)
{
    int sel = form_sel < n ? form_sel : 0;
    for (;;) {
        int lw = 0;
        for (int i = 0; i < n; i++) lw = NA_MAX(lw, u8_width(f[i].label));
        char **items = xcalloc((size_t)n, sizeof(char *));
        for (int i = 0; i < n; i++) {
            if (f[i].type == FT_ACTION) {
                items[i] = xasprintf("%s %s", G.arrow, f[i].label);
            } else {
                char *v = field_value(&f[i]);
                items[i] = xasprintf("%-*s  %s", lw, f[i].label, v);
                free(v);
            }
        }
        static const char footer[] = "RET edit  SPC switch  C-g back";
        int k = menu_ex(title, items, n, &sel, NULL, footer, " ");
        form_sel = sel;
        if (k == 1000 + ' ') k = sel;
        if (k >= 0 && f[k].type != FT_ACTION) {
            /* the form stays on screen under the minibuffer or the choice */
            menu_t keep = {.title = title, .footer = footer, .items = items, .n = n, .sel = sel, .top = menu_last_top};
            overlay_push(menu_draw, &keep);
            if (field_edit(&f[k]) && dirty) *dirty = 1;
            overlay_pop();
            k = -2;
        }
        for (int i = 0; i < n; i++) free(items[i]);
        free(items);
        if (k == -1) return -1;
        if (k >= 0) return k;
    }
}

/* the configuration strings of the copy may be shared with the live
 * endpoint: not freed; the probe results are its own (see edit_endpoint) */
static void free_ep_copy(endpoint_t *t)
{
    free(t->detected_model);
    free(t->probe_err);
    t->detected_model = t->probe_err = NULL;
}

/* test a (copy of an) endpoint: probe it and say what was found (also
 * kept in test_result for a form's title) */
static char test_result[256];

static void test_endpoint(endpoint_t *e)
{
    message(0, "Testing %s (%s) ...", e->name, e->url);
    draw();
    refresh();
    e->probed = 0;
    free(e->detected_model);
    e->detected_model = NULL;
    e->detected_ctx = 0;
    llm_probe(e);
    if (e->probed > 0) {
        char c[16];
        fmt_count(c, sizeof(c), ep_context(e));
        snprintf(test_result, sizeof(test_result), "works: %s, %s context", ep_model(e), c);
        message(0, "%s answers: model %s, context %d tokens", e->name, ep_model(e), ep_context(e));
    } else {
        snprintf(test_result, sizeof(test_result), "FAILS: %s", e->probe_err ? e->probe_err : "no answer");
        message(1, "%s: %s", e->name, e->probe_err ? e->probe_err : "no answer");
    }
}

/* the endpoint form on a copy; applied on "Done". 1 if it changed */
static int edit_endpoint(endpoint_t *e, int is_new)
{
    app_lock();
    endpoint_t t = *e;
    /* testing the copy replaces its probe results: they must not be the
     * live endpoint's strings, which agents and the top bar still use */
    t.detected_model = e->detected_model ? xstrdup(e->detected_model) : NULL;
    t.probe_err = e->probe_err ? xstrdup(e->probe_err) : NULL;
    app_unlock();
    int dirty = is_new;
    static const char *const tri_dummy[] = {NULL};
    (void)tri_dummy;
    field_t f[] = {
        {"Name", FT_STR, &t.name, NULL, NULL},
        {"URL", FT_STR, &t.url, NULL, "(ending in /v1)"},
        {"Model", FT_STR, &t.model, NULL, "(auto: the server's first)"},
        {"API key", FT_SECRET, &t.api_key, NULL, "(typed: saved in the config, readable only by you; -: remove)"},
        {"API key variable", FT_STR, &t.api_key_env, NULL, "(or: the environment variable that holds it)"},
        {"Description", FT_STR, &t.description, NULL, NULL},
        {"Context window", FT_INT, &t.context_window, NULL, "(0: from the server)"},
        {"Parallel requests", FT_INT, &t.parallel, NULL, "(the server's slots)"},
        {"Max tokens", FT_INT, &t.max_tokens, NULL, "(0: not sent)"},
        {"Temperature", FT_DBL, &t.temperature, NULL, "(empty: server default)"},
        {"Top p", FT_DBL, &t.top_p, NULL, "(empty: server default)"},
        {"Top k", FT_INT, &t.top_k, NULL, "(-1: server default)"},
        {"Min p", FT_DBL, &t.min_p, NULL, "(empty: server default)"},
        {"Presence penalty", FT_DBL, &t.presence_penalty, NULL, "(empty: server default)"},
        {"Repeat penalty", FT_DBL, &t.repeat_penalty, NULL, "(empty: server default)"},
        {"Thinking", FT_TRI, &t.thinking, NULL, NULL},
        {"Reasoning effort", FT_STR, &t.reasoning_effort, NULL, "(low, medium, high)"},
        {"Images", FT_BOOL, &t.vision, NULL, NULL},
        {"Native tool calls", FT_BOOL, &t.native_tools, NULL, NULL},
        {"Send thinking back", FT_BOOL, &t.send_reasoning, NULL, NULL},
        {"Connect timeout (s)", FT_INT, &t.connect_timeout_s, NULL, NULL},
        {"Idle timeout (s)", FT_INT, &t.idle_timeout_s, NULL, "(0: wait forever)"},
        {"Test the connection", FT_ACTION, NULL, NULL, NULL},
        {"Done", FT_ACTION, NULL, NULL, NULL},
    };
    int nf = (int)ARRAY_LEN(f);
    int ok = 0;
    form_sel = 0;
    test_result[0] = 0;
    char *title = NULL;
    for (;;) {
        free(title);
        title = is_new ? xasprintf("New endpoint%s%s", *test_result ? ": " : "", test_result)
                       : xasprintf("Endpoint %s%s%s", e->name, *test_result ? ": " : "", test_result);
        int k = form(title, f, nf, &dirty);
        if (k < 0) break;
        if (!strcmp(f[k].label, "Test the connection")) {
            /* a variable changed in the form supplies the key (an unchanged one already did) */
            if (t.api_key_env != e->api_key_env && t.api_key_env && *t.api_key_env && getenv(t.api_key_env))
                t.api_key = xstrdup(getenv(t.api_key_env));
            test_endpoint(&t);
            continue;
        }
        /* Done */
        if (!t.name || !*t.name || !t.url || !*t.url) {
            message(1, "An endpoint needs a name and a URL");
            continue;
        }
        int other = conf_endpoint_index(t.name);
        if (other >= 0 && &CF.eps[other] != e) {
            message(1, "There is already an endpoint named %s", t.name);
            continue;
        }
        ok = 1;
        break;
    }
    free(title);
    if (!ok || !dirty) {
        free_ep_copy(&t);
        return 0;
    }
    if (t.parallel < 1) t.parallel = 1;
    /* the key: a variable named in the form supplies it; a key typed in the
     * form replaces a variable (the file then keeps the key itself) */
    if (t.api_key_env != e->api_key_env && t.api_key_env && *t.api_key_env) {
        const char *v = getenv(t.api_key_env);
        if (v && *v) t.api_key = xstrdup(v);
        else {
            t.api_key = NULL; /* the old string may be in use: kept */
            message(1, "$%s is not set in this session: the endpoint has no key until it is", t.api_key_env);
        }
    } else if (t.api_key != e->api_key) {
        t.api_key_env = NULL;
    }
    if (t.api_key_env && !*t.api_key_env) t.api_key_env = NULL;
    size_t n = t.url ? strlen(t.url) : 0;
    while (n && t.url[n - 1] == '/') t.url[--n] = 0;
    app_lock();
    char *oldname = e->name;
    int renamed = !is_new && strcmp(oldname, t.name);
    /* runtime fields stay; the configuration is the edited one */
    t.busy = e->busy;
    t.waiting = e->waiting;
    t.waiting_prio = e->waiting_prio;
    t.busy_ms = e->busy_ms;
    t.busy_t = e->busy_t;
    t.removed = 0;
    /* e's old strings stay alive: agents may be reading them right now */
    *e = t;
    app_unlock();
    if (renamed) {
        /* the teams refer to endpoints by name */
        strlist *ls[] = {&CF.ensemble.workers, &CF.orchestra.workers};
        for (int l = 0; l < 2; l++)
            for (size_t i = 0; i < ls[l]->n; i++)
                if (!strcmp(ls[l]->v[i], oldname)) ls[l]->v[i] = xstrdup(t.name);
        if (CF.ensemble.judge && !strcmp(CF.ensemble.judge, oldname)) CF.ensemble.judge = xstrdup(t.name);
        if (CF.orchestra.master && !strcmp(CF.orchestra.master, oldname)) CF.orchestra.master = xstrdup(t.name);
        char **roles[] = {&CF.team.plan, &CF.team.solve, &CF.team.review, &CF.team.repair};
        for (size_t i = 0; i < ARRAY_LEN(roles); i++)
            if (*roles[i] && !strcmp(*roles[i], oldname)) *roles[i] = xstrdup(t.name);
        for (size_t i = 0; i < CF.team.ideate.n; i++)
            if (!strcmp(CF.team.ideate.v[i], oldname)) CF.team.ideate.v[i] = xstrdup(t.name);
    }
    return 1;
}

/* names of the live endpoints, with "(default)" first when with_default */
static const char **ep_names(int with_default, int **map)
{
    const char **o = xcalloc((size_t)CF.neps + 2, sizeof(char *));
    *map = xcalloc((size_t)CF.neps + 2, sizeof(int));
    int n = 0;
    if (with_default) {
        (*map)[n] = -1;
        o[n++] = "(the default endpoint)";
    }
    for (int i = 0; i < CF.neps; i++)
        if (!CF.eps[i].removed) {
            (*map)[n] = i;
            o[n++] = CF.eps[i].name;
        }
    return o;
}

static int choice_of(const char *name, const int *map, int n)
{
    for (int i = 0; i < n; i++)
        if (map[i] >= 0 && name && !strcmp(CF.eps[map[i]].name, name)) return i;
    return 0;
}

/* the ensemble workers: a count per endpoint */
static int edit_ensemble_workers(void)
{
    int sel = 0, dirty = 0;
    for (;;) {
        int *map = xcalloc((size_t)CF.neps, sizeof(int)), n = 0;
        char **items = xcalloc((size_t)CF.neps, sizeof(char *));
        for (int i = 0; i < CF.neps; i++) {
            if (CF.eps[i].removed) continue;
            int c = 0;
            for (size_t k = 0; k < CF.ensemble.workers.n; k++) c += !strcmp(CF.ensemble.workers.v[k], CF.eps[i].name);
            map[n] = i;
            items[n++] = c ? xasprintf("%-16s %d worker%s", CF.eps[i].name, c, c == 1 ? "" : "s")
                           : xasprintf("%-16s -", CF.eps[i].name);
        }
        int k = menu_ex("Ensemble workers", items, n, &sel, NULL, "+ add  - remove  RET done", "+-");
        for (int i = 0; i < n; i++) free(items[i]);
        free(items);
        if (k < 1000) {
            free(map);
            return dirty;
        }
        const char *name = CF.eps[map[sel]].name;
        if (k == 1000 + '+') {
            sl_push(&CF.ensemble.workers, name);
            dirty = 1;
        } else {
            for (size_t i = CF.ensemble.workers.n; i-- > 0;)
                if (!strcmp(CF.ensemble.workers.v[i], name)) {
                    /* drop one (the list is never shrunk in place by others) */
                    for (size_t j = i; j + 1 < CF.ensemble.workers.n; j++) CF.ensemble.workers.v[j] = CF.ensemble.workers.v[j + 1];
                    CF.ensemble.workers.n--;
                    dirty = 1;
                    break;
                }
        }
        free(map);
    }
}

static int edit_ensemble(void)
{
    int dirty = 0, *map;
    const char **names = ep_names(1, &map);
    int nn = 0;
    while (names[nn]) nn++;
    int judge = choice_of(CF.ensemble.judge, map, nn);
    static const char *const iso[] = {"readonly: workers only read", "copy: each works in a copy", NULL};
    static const char *const jm[] = {"end: after all workers", "live: watches and steers", NULL};
    int isol = CF.ensemble.isolation == ISO_COPY, live = CF.ensemble.live;
    field_t f[] = {
        {"Workers ...", FT_ACTION, NULL, NULL, NULL},
        {"Judge", FT_CHOICE, &judge, names, NULL},
        {"Isolation", FT_CHOICE, &isol, iso, NULL},
        {"Judge mode", FT_CHOICE, &live, jm, NULL},
        {"Debate rounds", FT_INT, &CF.ensemble.rounds, NULL, "(0 recommended)"},
        {"Different approaches", FT_BOOL, &CF.ensemble.diverse, NULL, NULL},
        {"Apply without asking", FT_BOOL, &CF.ensemble.auto_apply, NULL, NULL},
        {"Test command", FT_STR, &CF.ensemble.test_command, NULL, "(run in every candidate)"},
        {"Check timeout (s)", FT_INT, &CF.ensemble.check_timeout, NULL, NULL},
        {"Live: look every N calls", FT_INT, &CF.ensemble.live_every, NULL, NULL},
        {"Live: looks at most", FT_INT, &CF.ensemble.live_max_visits, NULL, "(0: no limit)"},
        {"Workers if none listed", FT_INT, &CF.ensemble.n, NULL, "(0: by the endpoints' slots)"},
        {"Done", FT_ACTION, NULL, NULL, NULL},
    };
    form_sel = 0;
    for (;;) {
        char *title = xasprintf("Ensemble: %zu worker%s", CF.ensemble.workers.n, CF.ensemble.workers.n == 1 ? "" : "s");
        int k = form(title, f, (int)ARRAY_LEN(f), &dirty);
        free(title);
        if (k == 0) {
            dirty |= edit_ensemble_workers();
            continue;
        }
        break;
    }
    CF.ensemble.judge = map[judge] >= 0 ? xstrdup(CF.eps[map[judge]].name) : NULL;
    CF.ensemble.isolation = isol ? ISO_COPY : ISO_READONLY;
    CF.ensemble.live = live;
    if (CF.ensemble.rounds < 0) CF.ensemble.rounds = 0;
    if (CF.ensemble.live_every < 1) CF.ensemble.live_every = 1;
    if (CF.ensemble.check_timeout < 10) CF.ensemble.check_timeout = 10;
    if (CF.ensemble.live_max_visits < 0) CF.ensemble.live_max_visits = 0;
    if (CF.ensemble.n < 0) CF.ensemble.n = 0;
    free(names);
    free(map);
    return dirty;
}

static int edit_orchestra(void)
{
    int dirty = 0, *map;
    const char **names = ep_names(1, &map);
    int nn = 0;
    while (names[nn]) nn++;
    int master = choice_of(CF.orchestra.master, map, nn);
    field_t f[] = {
        {"Master", FT_CHOICE, &master, names, NULL},
        {"Subagent endpoints ...", FT_ACTION, NULL, NULL, NULL},
        {"At most in parallel", FT_INT, &CF.orchestra.max_parallel, NULL, "(0: every slot)"},
        {"Done", FT_ACTION, NULL, NULL, NULL},
    };
    form_sel = 0;
    for (;;) {
        int k = form("Orchestra", f, (int)ARRAY_LEN(f), &dirty);
        if (k == 1) {
            /* toggles over the live endpoints; none ticked means all */
            int n = 0, *idx = xcalloc((size_t)CF.neps, sizeof(int)), *tog = xcalloc((size_t)CF.neps, sizeof(int));
            char **items = xcalloc((size_t)CF.neps, sizeof(char *));
            for (int i = 0; i < CF.neps; i++) {
                if (CF.eps[i].removed) continue;
                idx[n] = i;
                tog[n] = !CF.orchestra.workers.n || sl_has(&CF.orchestra.workers, CF.eps[i].name);
                items[n++] = xasprintf("%-16s %s", CF.eps[i].name, ep_model(&CF.eps[i]));
            }
            menu("Subagents may run on", items, n, 0, tog, NULL);
            strlist nw;
            sl_init(&nw);
            for (int i = 0; i < n; i++)
                if (tog[i]) sl_push(&nw, CF.eps[idx[i]].name);
            CF.orchestra.workers = nw; /* the old list may be read elsewhere: kept */
            dirty = 1;
            for (int i = 0; i < n; i++) free(items[i]);
            free(items);
            free(idx);
            free(tog);
            continue;
        }
        break;
    }
    CF.orchestra.master = map[master] >= 0 ? xstrdup(CF.eps[map[master]].name) : NULL;
    if (CF.orchestra.max_parallel < 0) CF.orchestra.max_parallel = 0;
    free(names);
    free(map);
    return dirty;
}

/* the team mode: an endpoint per role ("automatic": spread over the
 * endpoints), the test command, the repair rounds */
static int edit_team(void)
{
    int dirty = 0, *map;
    const char **names = ep_names(1, &map);
    int nn = 0;
    while (names[nn]) nn++;
    names[0] = "(automatic)";
    int plan = choice_of(CF.team.plan, map, nn);
    int ida = choice_of(CF.team.ideate.n > 0 ? CF.team.ideate.v[0] : NULL, map, nn);
    int idb = choice_of(CF.team.ideate.n > 1 ? CF.team.ideate.v[1] : NULL, map, nn);
    int solve = choice_of(CF.team.solve, map, nn);
    int review = choice_of(CF.team.review, map, nn);
    int repair = choice_of(CF.team.repair, map, nn);
    char *cmd = CF.team.test_command;
    field_t f[] = {
        {"Planner", FT_CHOICE, &plan, names, NULL},
        {"Ideator A", FT_CHOICE, &ida, names, NULL},
        {"Ideator B", FT_CHOICE, &idb, names, NULL},
        {"Solver", FT_CHOICE, &solve, names, NULL},
        {"Reviewer", FT_CHOICE, &review, names, NULL},
        {"Repairer", FT_CHOICE, &repair, names, NULL},
        {"Test command", FT_STR, &cmd, NULL, "(empty: the planner writes a check)"},
        {"Ideators", FT_INT, &CF.team.ideators, NULL, "(0: one per endpoint, 2 to 4)"},
        {"Lanes", FT_INT, &CF.team.solvers, NULL, "(candidates at once; 0: two per endpoint, at most 8)"},
        {"Rounds", FT_INT, &CF.team.rounds, NULL, "(per candidate: manager, worker, test)"},
        {"Candidates", FT_INT, &CF.team.candidates, NULL, "(in all; 0: twice the solvers)"},
        {"Time budget", FT_INT, &CF.team.budget, NULL, "(minutes, then the best so far; 0: none)"},
        {"Test timeout (s)", FT_INT, &CF.team.check_timeout, NULL, NULL},
        {"Done", FT_ACTION, NULL, NULL, NULL},
    };
    form_sel = 0;
    form("Team", f, (int)ARRAY_LEN(f), &dirty);
    if (dirty) {
        /* the old strings may be read elsewhere: kept */
#define ROLE(v) (map[v] >= 0 ? xstrdup(CF.eps[map[v]].name) : NULL)
        CF.team.plan = ROLE(plan);
        CF.team.solve = ROLE(solve);
        CF.team.review = ROLE(review);
        CF.team.repair = ROLE(repair);
        strlist id;
        sl_init(&id);
        if (map[ida] >= 0 || map[idb] >= 0) {
            /* an automatic ideator next to a set one: keep the slot with "" */
            sl_push(&id, map[ida] >= 0 ? CF.eps[map[ida]].name : "");
            if (map[idb] >= 0) sl_push(&id, CF.eps[map[idb]].name);
        }
        CF.team.ideate = id;
#undef ROLE
        CF.team.test_command = cmd;
        if (CF.team.rounds < 1) CF.team.rounds = 1;
        if (CF.team.candidates < 0) CF.team.candidates = 0;
        if (CF.team.budget < 0) CF.team.budget = 0;
        if (CF.team.check_timeout < 10) CF.team.check_timeout = 10;
    }
    free(names);
    free(map);
    return dirty;
}

/* ---- MCP servers ------------------------------------------------------- */

/* a list as one line of words: quoted where needed */
static char *words_join(const strlist *l)
{
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < l->n; i++) {
        const char *w = l->v[i];
        if (i) sb_addc(&b, ' ');
        if (*w && !strpbrk(w, " \t'\"\\")) {
            sb_add(&b, w);
            continue;
        }
        sb_addc(&b, '\'');
        for (const char *p = w; *p; p++) {
            if (*p == '\'') sb_add(&b, "'\\''");
            else sb_addc(&b, *p);
        }
        sb_addc(&b, '\'');
    }
    return sb_steal(&b);
}

/* the words of a line, with '...', "..." and \ as in the shell */
static void words_split(const char *s, strlist *out)
{
    sl_init(out);
    const char *p = s ? s : "";
    for (;;) {
        while (*p == ' ' || *p == '\t') p++;
        if (!*p) break;
        strbuf w;
        sb_init(&w);
        sb_add(&w, "");
        while (*p && *p != ' ' && *p != '\t') {
            if (*p == '\'') {
                for (p++; *p && *p != '\''; p++) sb_addc(&w, *p);
                if (*p) p++;
            } else if (*p == '"') {
                for (p++; *p && *p != '"'; p++) {
                    if (*p == '\\' && (p[1] == '"' || p[1] == '\\')) p++;
                    sb_addc(&w, *p);
                }
                if (*p) p++;
            } else if (*p == '\\' && p[1]) {
                sb_addc(&w, p[1]);
                p += 2;
            } else {
                sb_addc(&w, *p++);
            }
        }
        sl_push_own(out, sb_steal(&w));
    }
}

/* "Name: value" headers as one line, separated by "; " */
static char *headers_join(const strlist *l)
{
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < l->n; i++) sb_printf(&b, "%s%s", i ? "; " : "", l->v[i]);
    return sb_steal(&b);
}

static void headers_split(const char *s, strlist *out)
{
    sl_init(out);
    char *t = xstrdup(s ? s : "");
    for (char *p = strtok(t, ";"); p; p = strtok(NULL, ";")) {
        char *h = xstrdup(p);
        str_trim(h);
        if (*h && strchr(h, ':')) sl_push_own(out, h);
        else free(h);
    }
    free(t);
}

static const char *const mcp_types[] = {"stdio", "http", "sse", NULL};

/* the MCP server form on CF.mcps[i]; applied on "Done", then the server
 * reconnects. 1 if it changed */
static int edit_mcp(int i, int is_new)
{
    mcp_conf_t *m = &CF.mcps[i];
    char *name = m->name ? xstrdup(m->name) : NULL;
    int type = m->type && str_ieq(m->type, "sse") ? 2 : m->type && str_ieq(m->type, "http") ? 1
               : m->type || m->command ? 0 : 1;
    if (is_new) type = 0;
    char *command = m->command ? xstrdup(m->command) : NULL;
    char *args = words_join(&m->args);
    char *env = words_join(&m->env);
    char *cwd = m->cwd ? xstrdup(m->cwd) : NULL;
    char *url = m->url ? xstrdup(m->url) : NULL;
    char *headers = headers_join(&m->headers);
    int timeout = m->timeout_s, enabled = !m->disabled;
    field_t f[] = {
        {"Name", FT_STR, &name, NULL, "(tools become mcp_<name>_<tool>)"},
        {"Type", FT_CHOICE, &type, mcp_types, NULL},
        {"Command", FT_STR, &command, NULL, "(stdio: the program, e.g. npx)"},
        {"Arguments", FT_STR, &args, NULL, "(stdio: as in the shell)"},
        {"Environment", FT_STR, &env, NULL, "(NAME=value ..., $VAR allowed)"},
        {"Working directory", FT_STR, &cwd, NULL, "(stdio)"},
        {"URL", FT_STR, &url, NULL, "(http, sse)"},
        {"Headers", FT_STR, &headers, NULL, "(Name: value; Name: ${TOKEN})"},
        {"Timeout per call (s)", FT_INT, &timeout, NULL, "(0: none)"},
        {"Enabled", FT_BOOL, &enabled, NULL, NULL},
        {"Done", FT_ACTION, NULL, NULL, NULL},
    };
    int dirty = is_new, ok = 0;
    form_sel = 0;
    for (;;) {
        char *title = is_new ? xstrdup("New MCP server") : xasprintf("MCP server %s", m->name);
        int k = form(title, f, (int)ARRAY_LEN(f), &dirty);
        free(title);
        if (k < 0) break;
        if (str_empty(name) || strpbrk(name, " \t/")) {
            message(1, "An MCP server needs a name without spaces or slashes");
            continue;
        }
        int clash = 0;
        for (int j = 0; j < CF.nmcps; j++)
            if (j != i && !CF.mcps[j].removed && !strcmp(CF.mcps[j].name, name)) clash = 1;
        if (clash) {
            message(1, "There is already an MCP server named %s", name);
            continue;
        }
        if (type == 0 && str_empty(command)) {
            message(1, "A stdio server needs a command");
            continue;
        }
        if (type != 0 && str_empty(url)) {
            message(1, "An %s server needs a URL", mcp_types[type]);
            continue;
        }
        ok = 1;
        break;
    }
    if (ok && dirty) {
        /* stop it under its old name (its tools go away), then the new
         * configuration; the old strings may still be read: kept */
        mcp_server_stop(i);
        strlist la, le, lh;
        words_split(args, &la);
        words_split(env, &le);
        headers_split(headers, &lh);
        app_lock();
        m->name = xstrdup(name);
        m->type = xstrdup(mcp_types[type]);
        m->command = str_empty(command) ? NULL : xstrdup(command);
        m->args = la;
        m->env = le;
        m->cwd = str_empty(cwd) ? NULL : xstrdup(cwd);
        m->url = str_empty(url) ? NULL : xstrdup(url);
        m->headers = lh;
        m->timeout_s = timeout < 0 ? 0 : timeout;
        m->disabled = !enabled;
        m->removed = 0;
        app_unlock();
        if (enabled) mcp_server_start(i);
        message(0, enabled ? "MCP server %s: connecting" : "MCP server %s: disabled", name);
    }
    free(name);
    free(command);
    free(args);
    free(env);
    free(cwd);
    free(url);
    free(headers);
    return ok && dirty;
}

/* a settings row for CF.mcps[i]: state, tools or the error */
static char *mcp_row(int i)
{
    mcp_conf_t *m = &CF.mcps[i];
    int st = i < mcp_count() ? mcp_state(i) : MCP_OFF;
    char *what = NULL;
    app_lock();
    if (m->disabled) what = xstrdup("disabled");
    else if (st == MCP_READY) what = xasprintf("ready, %d tools", mcp_tool_count(i));
    else if (st == MCP_CONNECTING) what = xstrdup("connecting");
    else if (st == MCP_FAILED) what = xasprintf("failed: %s", mcp_error(i) ? mcp_error(i) : "?");
    else what = xstrdup("off");
    app_unlock();
    const char *g = m->disabled || st == MCP_OFF ? G.ring : st == MCP_READY ? G.dot : st == MCP_FAILED ? G.cross : G.ring;
    char *r = xasprintf("%s MCP %-12.12s %-5s  %s", g, m->name, m->type ? m->type : "", what);
    free(what);
    return r;
}

/* ---- language servers ------------------------------------------------- */

/* an entry that only switches off the built-in server of its name */
static int lsp_switch_off(const lsp_conf_t *l) { return l->disabled && !l->filetypes.n; }

/* the configured entry of that name (not deleted), -1 */
static int lsp_conf_index(const char *name)
{
    for (int i = 0; i < CF.nlsps; i++)
        if (!CF.lsps[i].removed && !strcmp(CF.lsps[i].name, name)) return i;
    return -1;
}

/* the state of a server for a settings row; *g gets its glyph, *ok > 0
 * running, < 0 a problem */
static char *lsp_state_text(const char *name, const char *command, int enabled, int builtin, int *ok)
{
    *ok = 0;
    if (!enabled) return xstrdup(builtin ? "built-in, switched off" : "switched off");
    if (builtin && !CF.lsp_auto) return xstrdup("built-in, off (General: Built-in language servers)");
    if (str_empty(command) || !have_prog(command)) {
        *ok = builtin ? 0 : -1; /* a built-in one not installed is no problem */
        return xasprintf("not installed: %s is not in PATH", str_empty(command) ? "?" : command);
    }
    if (!lsp_defined(name)) return xstrdup("not used: another server handles its files");
    int n = 0;
    char *err = NULL;
    int st = lsp_status(name, &n, &err);
    char *r;
    if (st == 2) {
        *ok = 1;
        r = n > 1 ? xasprintf("running for %d projects", n) : xstrdup("running");
    } else if (st == 1) r = xstrdup("starting");
    else if (st == 3) {
        *ok = -1;
        r = xasprintf("failed: %s", err ? err : "?");
    } else r = xstrdup("ready: starts when a tool needs it");
    free(err);
    return r;
}

/* a settings row: a configured server (i >= 0) or a built-in one (p) */
static char *lsp_row(int i, int p)
{
    const char *name, *command, *ft;
    char *fts = NULL;
    int enabled, builtin = i < 0;
    if (builtin) {
        name = lsp_preset_name(p);
        command = lsp_preset_command(p);
        ft = lsp_preset_filetypes(p);
        int j = lsp_conf_index(name);
        enabled = j < 0 || !CF.lsps[j].disabled;
    } else {
        lsp_conf_t *l = &CF.lsps[i];
        name = l->name;
        command = l->command;
        ft = fts = words_join(&l->filetypes);
        enabled = !l->disabled;
    }
    int ok;
    char *what = lsp_state_text(name, command, enabled, builtin, &ok);
    const char *g = ok > 0 ? G.dot : ok < 0 ? G.cross : G.ring;
    /* the file types cut with an ellipsis */
    char ftc[32];
    if (strlen(ft) > 16) snprintf(ftc, sizeof(ftc), "%.13s...", ft);
    else snprintf(ftc, sizeof(ftc), "%s", ft);
    char *r = xasprintf("%s LSP %-26.26s %-16s %s", g, name, ftc, what);
    free(what);
    free(fts);
    return r;
}

/* the language server form on CF.lsps[i]; with preset >= 0 and nothing
 * configured yet, the fields start from that built-in server. Applied on
 * "Done" (the servers then restart). 1 if it changed */
static int edit_lsp(int i, int preset, int is_new)
{
    lsp_conf_t *l = &CF.lsps[i];
    int from_preset = preset >= 0 && !l->filetypes.n;
    char *name = xstrdup(l->name ? l->name : "");
    char *command = NULL;
    strlist pa, pe, pm;
    sl_init(&pa);
    sl_init(&pe);
    sl_init(&pm);
    if (from_preset) lsp_preset(preset, &command, &pa, &pe, &pm);
    else command = l->command ? xstrdup(l->command) : NULL;
    char *args = words_join(from_preset ? &pa : &l->args);
    char *ftypes = words_join(from_preset ? &pe : &l->filetypes);
    char *markers = words_join(from_preset ? &pm : &l->root_markers);
    sl_free(&pa);
    sl_free(&pe);
    sl_free(&pm);
    char *init = l->init_options ? xstrdup(json_object_to_json_string_ext(l->init_options, JSON_C_TO_STRING_PLAIN |
                                                                                            JSON_C_TO_STRING_NOSLASHESCAPE))
                                 : NULL;
    int enabled = !l->disabled;
    field_t f[] = {
        {"Name", FT_STR, &name, NULL, "(a built-in server's name replaces it)"},
        {"Command", FT_STR, &command, NULL, "(the program, e.g. clangd, or its full path)"},
        {"Arguments", FT_STR, &args, NULL, "(as in the shell, e.g. --stdio)"},
        {"File types", FT_STR, &ftypes, NULL, "(the extensions it handles, e.g. c h cpp)"},
        {"Root markers", FT_STR, &markers, NULL, "(files that mark a project's root; empty: .git)"},
        {"Init options", FT_STR, &init, NULL, "(a JSON object sent at the start; empty: none)"},
        {"Enabled", FT_BOOL, &enabled, NULL, NULL},
        {"Done", FT_ACTION, NULL, NULL, NULL},
    };
    int dirty = is_new || from_preset, ok = 0;
    json_object *opts = NULL;
    form_sel = 0;
    for (;;) {
        /* the title says at once whether the command can be found */
        const char *found = str_empty(command) ? "no command yet"
                            : have_prog(command) ? "the command is installed"
                                                 : "the command is NOT in PATH: install it or give its full path";
        char *title = from_preset ? xasprintf("Built-in %s (Done makes it your own): %s", l->name, found)
                      : is_new    ? xasprintf("New language server: %s", found)
                                  : xasprintf("Language server %s: %s", l->name, found);
        int k = form(title, f, (int)ARRAY_LEN(f), &dirty);
        free(title);
        if (k < 0) break;
        if (str_empty(name) || strpbrk(name, " \t/")) {
            message(1, "A language server needs a name without spaces or slashes");
            continue;
        }
        int j = lsp_conf_index(name);
        if (j >= 0 && j != i) {
            message(1, "There is already a language server named %s", name);
            continue;
        }
        if (str_empty(command)) {
            message(1, "A language server needs a command");
            continue;
        }
        if (strpbrk(command, " \t") && !have_prog(command)) {
            /* "server --stdio" typed as the command: the words after the
             * program go to the arguments */
            strlist w;
            words_split(command, &w);
            if (w.n > 1) {
                strbuf b;
                sb_init(&b);
                char *rest = words_join(&(strlist){.v = w.v + 1, .n = w.n - 1});
                sb_printf(&b, "%s%s%s", rest, str_empty(args) ? "" : " ", str_empty(args) ? "" : args);
                free(rest);
                free(command); /* the form's own copies */
                free(args);
                command = xstrdup(w.v[0]);
                args = sb_steal(&b);
                message(0, "The words after %s were moved to the arguments: check them and choose Done", command);
                sl_free(&w);
                continue;
            }
            sl_free(&w);
        }
        strlist ft;
        words_split(ftypes, &ft);
        size_t nft = ft.n;
        sl_free(&ft);
        if (!nft) {
            message(1, "Give the file types it handles (extensions such as c h cpp)");
            continue;
        }
        if (opts) json_object_put(opts);
        opts = NULL;
        if (!str_empty(init)) {
            char *perr = NULL;
            opts = jparse(init, &perr);
            if (!opts || !json_object_is_type(opts, json_type_object)) {
                message(1, "Init options: not a JSON object (%s)", perr ? perr : "e.g. {\"key\": 1}");
                free(perr);
                if (opts) json_object_put(opts);
                opts = NULL;
                continue;
            }
        }
        ok = 1;
        break;
    }
    if (ok && dirty) {
        strlist la, le, lm;
        words_split(args, &la);
        words_split(ftypes, &le);
        words_split(markers, &lm);
        for (size_t k = 0; k < le.n; k++)
            if (le.v[k][0] == '.') memmove(le.v[k], le.v[k] + 1, strlen(le.v[k])); /* ".c" is "c" */
        /* the old strings and options may still be read: kept */
        app_lock();
        l->name = xstrdup(name);
        l->command = xstrdup(command);
        l->args = la;
        l->filetypes = le;
        l->root_markers = lm;
        l->init_options = opts;
        opts = NULL;
        l->disabled = !enabled;
        l->removed = 0;
        app_unlock();
        lsp_reconfigure();
        if (!have_prog(command))
            message(1, "Language server %s saved, but %s is not in PATH yet", name, command);
        else
            message(0, enabled ? "Language server %s: starts when a tool needs it" : "Language server %s: switched off",
                    name);
    }
    if (opts) json_object_put(opts);
    free(name);
    free(command);
    free(args);
    free(ftypes);
    free(markers);
    free(init);
    return ok && dirty;
}

/* "+ Add a language server": a custom one, or one that starts from a
 * built-in server. 1 if one was added */
static int add_lsp(void)
{
    int np = lsp_preset_count();
    char **items = xcalloc((size_t)np + 1, sizeof(char *));
    int *map = xcalloc((size_t)np + 1, sizeof(int));
    int n = 0;
    items[n] = xstrdup("Your own server ...");
    map[n++] = -1;
    for (int p = 0; p < np; p++) {
        int j = lsp_conf_index(lsp_preset_name(p));
        if (j >= 0 && !lsp_switch_off(&CF.lsps[j])) continue; /* already your own */
        items[n] = xasprintf("Based on %-26s %-14.14s %s", lsp_preset_name(p), lsp_preset_filetypes(p),
                             have_prog(lsp_preset_command(p)) ? "installed" : "not installed");
        map[n++] = p;
    }
    int k = menu("Add a language server", items, n, 0, NULL, NULL);
    int p = k >= 0 ? map[k] : -2;
    for (int i = 0; i < n; i++) free(items[i]);
    free(items);
    free(map);
    if (p == -2) return 0;
    int i;
    if (p >= 0) {
        /* a built-in server's switch-off entry becomes the full one */
        i = lsp_conf_index(lsp_preset_name(p));
        if (i < 0) {
            lsp_conf_t *l = conf_lsp_new(lsp_preset_name(p));
            if (!l) {
                message(1, "All %d language server slots are used", LSP_MAX);
                return 0;
            }
            i = (int)(l - CF.lsps);
        }
        return edit_lsp(i, p, i >= 0 && CF.lsps[i].removed);
    }
    char *nm = mb_read("Name of the new language server: ", "", NULL);
    if (nm) str_trim(nm);
    int r = 0;
    if (nm && *nm) {
        lsp_conf_t *l = conf_lsp_new(nm);
        if (!l) message(1, "There is already a language server named %s (or all %d slots are used)", nm, LSP_MAX);
        else r = edit_lsp((int)(l - CF.lsps), lsp_preset_find(nm), 1);
    }
    free(nm);
    return r;
}

/* switch a server on or off: a configured one (i >= 0) or a built-in
 * one (p); 1 if it changed */
static int toggle_lsp(int i, int p)
{
    const char *name;
    int now_on;
    if (i < 0) {
        name = lsp_preset_name(p);
        int j = lsp_conf_index(name);
        if (j >= 0) {
            /* a switch-off entry: gone, the built-in server is back */
            app_lock();
            CF.lsps[j].removed = 1;
            app_unlock();
            now_on = 1;
        } else {
            lsp_conf_t *l = conf_lsp_new(name);
            if (!l) {
                message(1, "All %d language server slots are used", LSP_MAX);
                return 0;
            }
            app_lock();
            l->command = xstrdup(name);
            l->disabled = 1;
            l->removed = 0;
            app_unlock();
            now_on = 0;
        }
    } else {
        lsp_conf_t *l = &CF.lsps[i];
        name = l->name;
        app_lock();
        l->disabled = !l->disabled;
        app_unlock();
        now_on = !l->disabled;
    }
    lsp_reconfigure();
    if (now_on && i < 0 && !CF.lsp_auto)
        message(1, "%s is on, but built-in servers are off: switch them on in General", name);
    else
        message(0, now_on ? "Language server %s: on, starts when a tool needs it" : "Language server %s: switched off",
                name);
    return 1;
}

/* what an endpoint does now */
static char *ep_roles(const endpoint_t *e)
{
    strbuf b;
    sb_init(&b);
    if (A.main && A.main->ep == e) sb_add(&b, "main ");
    if (A.main && A.main->ep_next == e) sb_add(&b, "main(next) ");
    if (CF.orchestra.master && !strcmp(CF.orchestra.master, e->name)) sb_add(&b, "master ");
    if (CF.ensemble.judge && !strcmp(CF.ensemble.judge, e->name)) sb_add(&b, "judge ");
    int c = 0;
    for (size_t k = 0; k < CF.ensemble.workers.n; k++) c += !strcmp(CF.ensemble.workers.v[k], e->name);
    if (c) sb_printf(&b, "workers:%d ", c);
    if (CF.orchestra.workers.n && sl_has(&CF.orchestra.workers, e->name)) sb_add(&b, "subagents ");
    return sb_steal(&b);
}

/* ---- general settings ---------------------------------------------------- */

static const char *const search_providers[] = {"auto", "searxng", "brave", "duckduckgo", NULL};
static const char *const themes[] = {"default", "terminal", NULL};

static int choice_index(const char *const *opts, const char *v)
{
    for (int i = 0; opts[i]; i++)
        if (v && str_ieq(opts[i], v)) return i;
    return 0;
}

/* a string field: changed (by content) */
static int str_changed(const char *a, const char *b) { return strcmp(a ? a : "", b ? b : ""); }

/* a list field edited as one line of words: applied if it changed */
static void list_apply(strlist *l, char *line, char *before, const char *key)
{
    if (!str_changed(line, before)) return;
    strlist n;
    words_split(line, &n);
    app_lock();
    *l = n; /* the old list may be read elsewhere: kept */
    app_unlock();
    conf_mark_changed(key);
}

/* everything that is not an endpoint, a team or an MCP server; the keys
 * changed are marked for saving. 1 if something changed */
static int edit_general(void)
{
    int mode = CF.mode, max_steps = CF.max_steps, tool_out = CF.tool_output_max;
    double compact = CF.compact_at;
    int yolo = A.yolo, lsp_auto = CF.lsp_auto, skills = CF.skills.enabled, unconf = CF.unconfined;
    int ascii = CF.ascii, mouse = CF.mouse;
    int prov = choice_index(search_providers, CF.search.provider), theme = choice_index(themes, CF.theme);
    char *s_url = CF.search.url, *s_key = CF.search.api_key, *shell = CF.shell, *extra = CF.system_extra;
    char *allowed = words_join(&CF.allowed_tools), *disabled = words_join(&CF.disabled_tools);
    char *ctx = words_join(&CF.context_files), *skp = words_join(&CF.skills.paths);
    char *allowed0 = xstrdup(allowed), *disabled0 = xstrdup(disabled), *ctx0 = xstrdup(ctx), *skp0 = xstrdup(skp);
    char *acr = words_join(&CF.access_read), *acw = words_join(&CF.access_write);
    char *acr0 = xstrdup(acr), *acw0 = xstrdup(acw);
    strlist tl;
    trust_list(&tl);
    char *trusted = words_join(&tl), *trusted0 = xstrdup(trusted);
    sl_free(&tl);
    static const char *modes[MODE__COUNT + 1];
    for (int i = 0; i < MODE__COUNT; i++) modes[i] = mode_name(i);
    field_t f[] = {
        {"Start mode", FT_CHOICE, &mode, modes, NULL},
        {"Model calls per turn", FT_INT, &max_steps, NULL, "(max_steps; 0: no limit)"},
        {"Compact at", FT_DBL, &compact, NULL, "(share of the context, 0.85; 0: never)"},
        {"Tool output max", FT_INT, &tool_out, NULL, "(characters to the model, at least 2000)"},
        {"Yolo", FT_BOOL, &yolo, NULL, NULL},
        {"Unconfined (this run)", FT_BOOL, &unconf, NULL, NULL},
        {"Allowed tools", FT_STR, &allowed, NULL, "(run without asking: view 'bash:git status*' ...)"},
        {"Disabled tools", FT_STR, &disabled, NULL, "(never offered: globs)"},
        {"Readable outside project", FT_STR, &acr, NULL, "(directories the models may read besides the project and /tmp)"},
        {"Writable outside project", FT_STR, &acw, NULL, "(directories the models may also change)"},
        {"Trusted directories", FT_STR, &trusted, NULL, "(each with everything below it; saved at once, asked at the start)"},
        {"Context files", FT_STR, &ctx, NULL, "(read into the prompt of new agents)"},
        {"Built-in language servers", FT_BOOL, &lsp_auto, NULL, "(those found in PATH)"},
        {"Skills", FT_BOOL, &skills, NULL, NULL},
        {"Skill paths", FT_STR, &skp, NULL, "(more directories with <skill>/SKILL.md)"},
        {"Web search", FT_CHOICE, &prov, search_providers, NULL},
        {"SearXNG URL", FT_STR, &s_url, NULL, NULL},
        {"Brave API key", FT_SECRET, &s_key, NULL, "(typed: saved in the config; -: remove)"},
        {"Shell", FT_STR, &shell, NULL, "(for the bash tool)"},
        {"Extra system prompt", FT_STR, &extra, NULL, "(new agents)"},
        {"Theme", FT_CHOICE, &theme, themes, NULL},
        {"ASCII glyphs", FT_BOOL, &ascii, NULL, NULL},
        {"Mouse", FT_BOOL, &mouse, NULL, NULL},
        {"Done", FT_ACTION, NULL, NULL, NULL},
    };
    int dirty = 0;
    form_sel = 0;
    form("General (theme, ASCII, mouse, skills: after a restart)", f, (int)ARRAY_LEN(f), &dirty);
    if (dirty) {
        if (max_steps < 0) max_steps = 0;
        if (compact == NA_UNSET || compact < 0) compact = 0;
        if (compact > 1) compact = 1;
        if (tool_out < 2000) tool_out = 2000;
        app_lock();
#define SETI(dst, v, key)                                                                                  \
    if ((dst) != (v)) {                                                                                    \
        (dst) = (v);                                                                                       \
        conf_mark_changed(key);                                                                            \
    }
        SETI(CF.mode, mode, "mode");
        SETI(CF.max_steps, max_steps, "max_steps");
        SETI(CF.tool_output_max, tool_out, "tool_output_max");
        SETI(CF.lsp_auto, lsp_auto, "lsp_auto");
        SETI(CF.skills.enabled, skills, "skills.enabled");
        SETI(CF.ascii, ascii, "ui.ascii");
        SETI(CF.mouse, mouse, "ui.mouse");
#undef SETI
        if (CF.compact_at != compact) {
            CF.compact_at = compact;
            conf_mark_changed("compact_at");
        }
        /* yolo and unconfined: for this run only, never saved */
        if (yolo != A.yolo) A.yolo = CF.yolo = yolo;
        if (unconf != CF.unconfined) {
            int ok = 1;
            if (unconf) {
                /* drawn without the lock: the question waits for a key */
                app_unlock();
                char *yn[] = {"Keep the models confined", "Unconfined: this machine is a sandbox"};
                ok = menu("Only for a sandboxed VM: unconfined lets the models read and change ALL "
                          "your files, without a sandbox",
                          yn, 2, 0, NULL, NULL) == 1;
                app_lock();
            }
            if (ok) {
                CF.unconfined = unconf;
                /* the agents' system prompts describe their access: tell them */
                for (int i = 0; i < A.nagents; i++)
                    if (A.agents[i] == A.main || A.agents[i]->running)
                        agent_inbox(A.agents[i],
                                    unconf ? "The user switched unconfined mode on: you can now read and change "
                                             "files anywhere the user's account can, and shell commands run "
                                             "without a sandbox. Stay within what the task needs."
                                           : "The user switched unconfined mode off: you can again read and "
                                             "change files only in the working directory and in /tmp, and "
                                             "shell commands run in the sandbox.");
            }
        }
        /* the old strings may be read elsewhere: kept */
#define SETS(dst, v, key)                                                                                  \
    if (str_changed((dst), (v))) {                                                                         \
        (dst) = (v) && *(v) ? xstrdup(v) : NULL;                                                           \
        conf_mark_changed(key);                                                                            \
    }
        SETS(CF.search.provider, search_providers[prov], "web_search.provider");
        SETS(CF.search.url, s_url, "web_search.url");
        SETS(CF.search.api_key, s_key, "web_search.api_key");
        SETS(CF.shell, shell, "shell");
        SETS(CF.system_extra, extra, "system_prompt_extra");
        SETS(CF.theme, themes[theme], "ui.theme");
#undef SETS
        app_unlock();
        list_apply(&CF.allowed_tools, allowed, allowed0, "permissions.allowed_tools");
        list_apply(&CF.disabled_tools, disabled, disabled0, "permissions.disabled_tools");
        list_apply(&CF.context_files, ctx, ctx0, "context_files");
        list_apply(&CF.skills.paths, skp, skp0, "skills.paths");
        if (sl_has(&CF.changed, "lsp_auto")) lsp_reconfigure();
        list_apply(&CF.access_read, acr, acr0, "access.read");
        list_apply(&CF.access_write, acw, acw0, "access.write");
        if (str_changed(trusted, trusted0)) {
            strlist nt, real;
            words_split(trusted, &nt);
            sl_init(&real);
            for (size_t i = 0; i < nt.n; i++) {
                char *r = path_resolve(A.cwd, nt.v[i]);
                if (!sl_has(&real, r)) sl_push(&real, r);
                free(r);
            }
            if (trust_save(&real) == 0) message(0, "Trusted directories saved (%zu)", real.n);
            else message(1, "Cannot save the trusted directories in %s", config_dir());
            sl_free(&nt);
            sl_free(&real);
        }
        dirty = CF.changed.n > 0;
    }
    free(allowed);
    free(disabled);
    free(ctx);
    free(skp);
    free(allowed0);
    free(disabled0);
    free(acr);
    free(acw);
    free(acr0);
    free(acw0);
    free(trusted);
    free(trusted0);
    free(ctx0);
    free(skp0);
    return dirty;
}

static void cmd_settings(void)
{
    int sel = 0, dirty = 0;
    static const char *const origin[] = {"global", "project", "file", "new"};
    for (;;) {
        int n = 0;
        size_t cap = (size_t)(CF.neps + CF.nmcps + CF.nlsps + lsp_preset_count()) + 10;
        int *map = xcalloc(cap, sizeof(int));
        char **items = xcalloc(cap, sizeof(char *));
        for (int i = 0; i < CF.neps; i++) {
            endpoint_t *e = &CF.eps[i];
            if (e->removed) continue;
            char *roles = ep_roles(e);
            char ctx[16];
            fmt_count(ctx, sizeof(ctx), ep_context(e));
            items[n] = xasprintf("%s %-12.12s %-22.22s %6s  %-7s %s", e->probed > 0 ? G.dot : e->probed < 0 ? G.cross : G.ring,
                                 e->name, ep_model(e), ctx, origin[e->origin], roles);
            free(roles);
            map[n++] = i;
        }
        int nep = n;
        items[n] = xstrdup("+ Add an endpoint");
        map[n++] = -1;
        if (CF.max_steps > 0)
            items[n] = xasprintf("  General: start in %s mode, at most %d model calls per turn%s%s", mode_name(CF.mode),
                                 CF.max_steps, CF.unconfined ? ", UNCONFINED" : "", A.yolo ? ", yolo" : "");
        else
            items[n] = xasprintf("  General: start in %s mode, no limit on model calls per turn%s%s", mode_name(CF.mode),
                                 CF.unconfined ? ", UNCONFINED" : "", A.yolo ? ", yolo" : "");
        map[n++] = -6;
        items[n] = xasprintf("  Ensemble team: %zu workers, judge %s%s", CF.ensemble.workers.n,
                             CF.ensemble.judge ? CF.ensemble.judge : "default", CF.ensemble.live ? ", live" : "");
        map[n++] = -2;
        items[n] = xasprintf("  Orchestra team: master %s", CF.orchestra.master ? CF.orchestra.master : "default");
        map[n++] = -3;
        items[n] = xasprintf("  Team: %s%s, %d round%s per candidate",
                             CF.team.test_command && *CF.team.test_command ? "test " : "the planner writes the check",
                             CF.team.test_command && *CF.team.test_command ? CF.team.test_command : "",
                             CF.team.rounds, CF.team.rounds == 1 ? "" : "s");
        map[n++] = -4;
        for (int i = 0; i < CF.nmcps; i++) {
            if (CF.mcps[i].removed) continue;
            items[n] = mcp_row(i);
            map[n++] = -100 - i;
        }
        items[n] = xstrdup("+ Add an MCP server");
        map[n++] = -5;
        /* language servers: your own, then the built-in ones */
        for (int i = 0; i < CF.nlsps; i++) {
            if (CF.lsps[i].removed || lsp_switch_off(&CF.lsps[i])) continue;
            items[n] = lsp_row(i, -1);
            map[n++] = -200 - i;
        }
        for (int p = 0; p < lsp_preset_count(); p++) {
            int j = lsp_conf_index(lsp_preset_name(p));
            if (j >= 0 && !lsp_switch_off(&CF.lsps[j])) continue; /* replaced by your own */
            items[n] = lsp_row(-1, p);
            map[n++] = -300 - p;
        }
        items[n] = xstrdup("+ Add a language server");
        map[n++] = -7;
        char *title = xasprintf("Settings%s", dirty ? " (changed)" : "");
        int k = menu_ex(title, items, n, &sel, NULL,
                        "RET edit  a add  d delete  e on/off  t test/restart  m main  s save  C-g close", "adetms");
        free(title);
        for (int i = 0; i < n; i++) free(items[i]);
        free(items);
        int row = sel < n ? map[sel] : -9;
        free(map);
        if (k == -1) break;
        endpoint_t *e = row >= 0 ? &CF.eps[row] : NULL;
        int mi = row <= -100 && row > -200 ? -100 - row : -1; /* an MCP server's slot */
        int li = row <= -200 && row > -300 ? -200 - row : -1; /* a language server's slot */
        int lp = row <= -300 ? -300 - row : -1;               /* a built-in language server */
        if ((li >= 0 || lp >= 0 || row == -7) && k != 1000 + 's' && k != -1) {
            if (k == 1000 + 'a' || (row == -7 && k >= 0 && k < 1000)) {
                dirty |= add_lsp();
            } else if (k >= 0 && k < 1000) {
                if (li >= 0) {
                    dirty |= edit_lsp(li, lsp_preset_find(CF.lsps[li].name), 0);
                } else {
                    /* a built-in one: edited as your own copy */
                    int j = lsp_conf_index(lsp_preset_name(lp));
                    int is_new = j < 0;
                    if (j < 0) {
                        lsp_conf_t *l = conf_lsp_new(lsp_preset_name(lp));
                        j = l ? (int)(l - CF.lsps) : -1;
                    }
                    if (j < 0) message(1, "All %d language server slots are used", LSP_MAX);
                    else dirty |= edit_lsp(j, lp, is_new);
                }
            } else if (k == 1000 + 'e') {
                dirty |= toggle_lsp(li, lp);
            } else if (k == 1000 + 't') {
                const char *nm = li >= 0 ? CF.lsps[li].name : lsp_preset_name(lp);
                int c = lsp_restart(nm);
                message(0, c ? "%s stopped; it starts again when a tool needs it" : "%s is not running; it starts when a tool needs it", nm);
            } else if (k == 1000 + 'd' && lp >= 0) {
                int j = lsp_conf_index(lsp_preset_name(lp));
                if (j >= 0) message(0, "%s is already switched off (e switches it on)", lsp_preset_name(lp));
                else {
                    dirty |= toggle_lsp(-1, lp);
                    message(0, "Built-in servers are switched off rather than deleted: e switches %s on again",
                            lsp_preset_name(lp));
                }
            } else if (k == 1000 + 'd' && li >= 0) {
                lsp_conf_t *l = &CF.lsps[li];
                int bp = lsp_preset_find(l->name);
                char *q = xasprintf("Delete the language server %s?%s", l->name,
                                    bp >= 0 ? " (the built-in one of that name is used again)" : "");
                char *yn[] = {"Delete it", "Keep it"};
                int c = menu(q, yn, 2, 1, NULL, NULL);
                free(q);
                if (c == 0) {
                    app_lock();
                    l->removed = 1;
                    app_unlock();
                    lsp_reconfigure();
                    dirty = 1;
                    message(0, "Language server %s deleted", l->name);
                }
            } else if (k == 1000 + 'm') {
                message(1, "m chooses an endpoint for the main agent");
            }
            continue;
        }
        if (mi >= 0 && k == 1000 + 'e') {
            mcp_conf_t *m = &CF.mcps[mi];
            app_lock();
            m->disabled = !m->disabled;
            app_unlock();
            if (m->disabled) mcp_server_stop(mi);
            else mcp_server_start(mi);
            dirty = 1;
            message(0, m->disabled ? "MCP server %s: disabled" : "MCP server %s: connecting", m->name);
            continue;
        }
        if ((k == 1000 + 'a' && (mi >= 0 || row == -5)) || (k >= 0 && k < 1000 && row == -5)) {
            char *nm = mb_read("Name of the new MCP server: ", "", NULL);
            if (nm) str_trim(nm);
            if (nm && *nm) {
                mcp_conf_t *m = conf_mcp_new(nm);
                if (!m) message(1, "There is already an MCP server named %s (or all %d slots are used)", nm, MCP_MAX);
                else if (edit_mcp((int)(m - CF.mcps), 1)) dirty = 1;
            }
            free(nm);
            continue;
        }
        if (mi >= 0 && k >= 0 && k < 1000) {
            dirty |= edit_mcp(mi, 0);
            continue;
        }
        if (mi >= 0 && k == 1000 + 't') {
            if (CF.mcps[mi].disabled) message(1, "%s is disabled: enable it in its form", CF.mcps[mi].name);
            else {
                mcp_server_start(mi);
                message(0, "MCP server %s: reconnecting", CF.mcps[mi].name);
            }
            continue;
        }
        if (mi >= 0 && k == 1000 + 'd') {
            char *q = xasprintf("Delete the MCP server %s?", CF.mcps[mi].name);
            char *yn[] = {"Delete it", "Keep it"};
            int c = menu(q, yn, 2, 1, NULL, NULL);
            free(q);
            if (c == 0) {
                mcp_server_stop(mi);
                app_lock();
                CF.mcps[mi].removed = 1;
                app_unlock();
                dirty = 1;
                message(0, "MCP server %s deleted", CF.mcps[mi].name);
                if (sel > 0) sel--;
            }
            continue;
        }
        if (k == 1000 + 'a' || (k >= 0 && k < 1000 && row == -1)) {
            endpoint_t *ne = conf_endpoint_new();
            if (!ne) {
                message(1, "At most %d endpoints", EP_MAX);
                continue;
            }
            ne->removed = 1; /* not offered anywhere until it is done */
            if (edit_endpoint(ne, 1)) {
                ne->removed = 0;
                dirty = 1;
                if (ne->probed == 0) test_endpoint(ne);
            }
        } else if (k >= 0 && k < 1000) {
            if (e) dirty |= edit_endpoint(e, 0);
            else if (row == -2) dirty |= edit_ensemble();
            else if (row == -3) dirty |= edit_orchestra();
            else if (row == -4) dirty |= edit_team();
            else if (row == -6) dirty |= edit_general();
        } else if (k == 1000 + 't' && e) {
            test_endpoint(e);
        } else if (k == 1000 + 'm' && e) {
            /* in the orchestra the main agent is the master */
            if (A.mode == MODE_ORCHESTRA) CF.orchestra.master = xstrdup(e->name);
            else CF.default_ep = row;
            agent_switch_endpoint(A.main, e);
            dirty = 1;
            message(0, "The main agent moves to %s at its next request", e->name);
        } else if (k == 1000 + 'd' && e) {
            if (nep <= 1) {
                message(1, "The last endpoint cannot be deleted");
                continue;
            }
            char *roles = ep_roles(e);
            char *q = xasprintf("Delete %s%s%s?", e->name, *roles ? ", now " : "", roles);
            char *yn[] = {"Delete it", "Keep it"};
            int c = menu(q, yn, 2, 1, NULL, NULL);
            free(q);
            free(roles);
            if (c != 0) continue;
            app_lock();
            conf_endpoint_remove(e);
            /* out of the teams */
            strlist *ls[] = {&CF.ensemble.workers, &CF.orchestra.workers};
            for (int l = 0; l < 2; l++) {
                strlist nl;
                sl_init(&nl);
                for (size_t i = 0; i < ls[l]->n; i++)
                    if (strcmp(ls[l]->v[i], e->name)) sl_push(&nl, ls[l]->v[i]);
                *ls[l] = nl;
            }
            if (CF.ensemble.judge && !strcmp(CF.ensemble.judge, e->name)) CF.ensemble.judge = NULL;
            if (CF.orchestra.master && !strcmp(CF.orchestra.master, e->name)) CF.orchestra.master = NULL;
            /* out of the team roles: they fall back to automatic */
            char **tr[] = {&CF.team.plan, &CF.team.solve, &CF.team.review, &CF.team.repair};
            for (size_t i = 0; i < ARRAY_LEN(tr); i++)
                if (*tr[i] && !strcmp(*tr[i], e->name)) *tr[i] = NULL;
            for (size_t i = 0; i < CF.team.ideate.n; i++)
                if (!strcmp(CF.team.ideate.v[i], e->name)) CF.team.ideate.v[i] = xstrdup("");
            if (CF.eps[CF.default_ep].removed)
                for (int i = 0; i < CF.neps; i++)
                    if (!CF.eps[i].removed) {
                        CF.default_ep = i;
                        break;
                    }
            app_unlock();
            dirty = 1;
            orch_team_changed();
            message(0, "%s deleted", e->name);
            if (sel > 0) sel--;
            continue;
        } else if (k == 1000 + 's') {
            char *where = NULL, *err = NULL;
            if (conf_save_team(&where, &err) == 0) {
                message(0, "Saved to %s", where);
                dirty = 0;
            } else {
                message(1, "Not saved: %s", err ? err : "?");
            }
            free(where);
            free(err);
            continue;
        }
        orch_team_changed();
    }
    if (dirty) {
        char *q = xasprintf("Save the changes to %s?", conf_primary_path());
        char *yn[] = {"Save", "Only for this session"};
        if (menu(q, yn, 2, 0, NULL, NULL) == 0) {
            char *where = NULL, *err = NULL;
            if (conf_save_team(&where, &err) == 0) message(0, "Saved to %s", where);
            else message(1, "Not saved: %s", err ? err : "?");
            free(where);
            free(err);
        }
        free(q);
    }
    orch_team_changed();
}

static void cmd_endpoint(void)
{
    char **items = xcalloc((size_t)CF.neps + 1, sizeof(char *));
    int *map = xcalloc((size_t)CF.neps + 1, sizeof(int));
    int sel = 0, n = 0;
    for (int i = 0; i < CF.neps; i++) {
        endpoint_t *e = &CF.eps[i];
        if (e->removed) continue;
        items[n] = xasprintf("%-12s %s  %s%s", e->name, ep_model(e), e->url, e->probed < 0 ? "  (unreachable)" : "");
        if (A.main && A.main->ep == e) sel = n;
        map[n++] = i;
    }
    items[n] = xstrdup("Edit endpoints ...");
    map[n++] = -1;
    int k = menu("Endpoint for the main agent", items, n, sel, NULL, NULL);
    if (k >= 0 && map[k] < 0) {
        for (int i = 0; i < n; i++) free(items[i]);
        free(items);
        free(map);
        cmd_settings();
        return;
    }
    if (k >= 0) {
        endpoint_t *e = &CF.eps[map[k]];
        if (!main_use_endpoint(e, 1, 0)) message(0, "The main agent stays on %s", e->name);
    }
    for (int i = 0; i < n; i++) free(items[i]);
    free(items);
    free(map);
}

static void cmd_tools(void)
{
    strlist names;
    sl_init(&names);
    tools_names(&names);
    int n = (int)names.n;
    if (!n) return;
    char **items = xcalloc((size_t)n, sizeof(char *));
    int *on = xcalloc((size_t)n, sizeof(int));
    for (int i = 0; i < n; i++) {
        tool_t *t = tools_find(names.v[i]);
        on[i] = !tools_disabled(names.v[i]);
        const char *d = t ? t->description : "";
        char *first = xstrdup(d);
        char *dot = strpbrk(first, ".\n");
        if (dot) *dot = 0;
        items[i] = xasprintf("%-22s %s", names.v[i], first);
        free(first);
    }
    menu("Tools offered to the models (the filter)", items, n, 0, on, "SPC switch  RET done");
    int changed = 0;
    for (int i = 0; i < n; i++) {
        if (on[i] == !tools_disabled(names.v[i])) continue;
        tools_set_disabled(names.v[i], !on[i]);
        changed++;
    }
    if (changed) message(0, "%d tool%s switched (for this session; disabled_tools in the config makes it permanent)", changed, changed == 1 ? "" : "s");
    for (int i = 0; i < n; i++) free(items[i]);
    free(items);
    free(on);
    sl_free(&names);
}

/* the rendered lines of a conversation that is not shown any more (only
 * this thread uses them) */
static void drop_cache(agent_t *a)
{
    S.nvl = 0;
    for (int i = 0; i < a->n; i++) {
        msg_t *m = a->m[i];
        if (!m->rcache) continue;
        rl_free(m->rcache);
        free(m->rcache);
        m->rcache = NULL;
    }
}

static void new_session(void)
{
    if (A.busy) {
        message(1, "A turn is running; cancel it first (C-g)");
        return;
    }
    app_lock();
    endpoint_t *ep = A.main->ep;
    free(A.session_id);
    A.session_id = NULL;
    free(A.title);
    A.title = NULL;
    A.nfiles = 0;
    /* old agents stay allocated (pointers may be held), but are no longer
     * listed */
    for (int i = 0; i < A.nagents; i++) drop_cache(A.agents[i]);
    A.nagents = 0;
    app_unlock();
    A.main = agent_new(AK_MAIN, "main", ep, 0, NULL, A.cwd);
    set_view(A.main);
    message(0, "New session");
}

/* ---- background jobs --------------------------------------------------- */

/* terminal output as plain lines: escape sequences out, carriage returns
 * keep what was written last on the line, tabs become spaces */
static void term_lines(const char *p, size_t n, strlist *out)
{
    strbuf line;
    sb_init(&line);
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if (c == 27) {
            /* CSI ... final byte, OSC ... BEL or ST, or one character */
            if (i + 1 < n && p[i + 1] == '[') {
                i += 2;
                while (i < n && !((unsigned char)p[i] >= 0x40 && (unsigned char)p[i] <= 0x7e)) i++;
            } else if (i + 1 < n && p[i + 1] == ']') {
                i += 2;
                while (i < n && p[i] != 7 && !(p[i] == 27 && i + 1 < n && p[i + 1] == '\\')) i++;
                if (i < n && p[i] == 27) i++;
            } else {
                i++;
            }
            continue;
        }
        if (c == '\n') {
            sl_push(out, sb_str(&line));
            sb_clear(&line);
        } else if (c == '\r') {
            if (i + 1 < n && p[i + 1] != '\n') sb_clear(&line);
        } else if (c == '\t') {
            do sb_addc(&line, ' ');
            while (line.len % 8);
        } else if (c >= 0x20 && c != 0x7f) {
            sb_addc(&line, (char)c);
        }
    }
    if (line.len) sl_push(out, sb_str(&line));
    sb_free(&line);
}

static int job_info_find(job_info_t *v, int n, int id)
{
    for (int i = 0; i < n; i++)
        if (v[i].id == id) return i;
    return -1;
}

/* a job's output, following its end while it runs; k stops it */
static void view_job_output(int id)
{
    int top = 0, follow = 1;
    for (;;) {
        job_info_t *v = NULL;
        int n = jobs_list(&v), i = job_info_find(v, n, id);
        if (i < 0) {
            jobs_list_free(v, n);
            return;
        }
        /* the last 1 MiB is plenty for a screen */
        size_t len = 0;
        char *all = file_read(v[i].path, &len);
        size_t from = len > (1u << 20) ? len - (1u << 20) : 0;
        char *clean = u8_sanitize(all ? all + from : "", all ? len - from : 0);
        free(all);
        strlist lines;
        sl_init(&lines);
        term_lines(clean, strlen(clean), &lines);
        free(clean);
        int nl = (int)lines.n;

        draw_frame();
        curs_set(0);
        int w = COLS - 4, h = LINES - 2;
        int y = 1, x = 2, rows = h - 4;
        if (rows < 1) rows = 1;
        if (follow) top = nl > rows ? nl - rows : 0;
        if (top > (nl > rows ? nl - rows : 0)) top = nl > rows ? nl - rows : 0;
        if (top < 0) top = 0;
        for (int r = 0; r < h; r++) fill(y + r, x, w, sty(C_NORMAL));
        box_u(y, x, h, w, sty(C_ACCENT));
        char *title = xasprintf("job_%d  %s", id, v[i].cmd);
        for (char *q = title; *q; q++)
            if (*q == '\n' || *q == '\t') *q = ' ';
        edge_text(y, x + 2, w - 4, sty(C_TITLE_FOCUS), title);
        free(title);
        for (int r = 0; r < rows && top + r < nl; r++)
            put_str_ell(y + 2 + r, x + 2, w - 4, sty(C_NORMAL), lines.v[top + r]);
        if (!nl) put_str(y + 2, x + 2, w - 4, sty(C_DIM), "(no output yet)");
        if (nl > rows) draw_scroll_edge(y + 2, x + w - 1, rows, top, nl);
        char d[32];
        fmt_dur(d, sizeof(d), (v[i].running ? now_ms() : v[i].t1) - v[i].t0);
        char *st = v[i].running ? xasprintf("running %s  k stop", d)
                   : v[i].killed ? xasprintf("stopped after %s", d)
                                 : xasprintf("exited with code %d after %s", v[i].code, d);
        char *foot = xasprintf("%s  PgUp PgDn  q close", st);
        edge_text_right(y + h - 1, x + w - 2, w - 4, sty(C_TITLE), foot);
        free(foot);
        free(st);
        refresh();
        int running = v[i].running;
        jobs_list_free(v, n);
        sl_free(&lines);

        int k = ui_getkey(running ? 300 : 1000);
        if (k < 0) {
            wake_drain();
            continue;
        }
        int maxtop = nl > rows ? nl - rows : 0;
        switch (k) {
        case KEY_UP:
        case CTRL('p'): top = top > 0 ? top - 1 : 0; follow = 0; break;
        case KEY_DOWN:
        case CTRL('n'): top = top < maxtop ? top + 1 : maxtop; follow = top >= maxtop; break;
        case KEY_PPAGE:
        case KMETA | 'v': top = top > rows ? top - rows : 0; follow = 0; break;
        case KEY_NPAGE:
        case CTRL('v'): top = top + rows < maxtop ? top + rows : maxtop; follow = top >= maxtop; break;
        case KEY_HOME:
        case KMETA | '<': top = 0; follow = 0; break;
        case KEY_END:
        case KMETA | '>': follow = 1; break;
        case KMOUSE: {
            const mouse_ev *e = ui_last_mouse();
            if (e->type == MB_WHEEL_UP) {
                top = top > 3 ? top - 3 : 0;
                follow = 0;
            } else if (e->type == MB_WHEEL_DOWN) {
                top = top + 3 < maxtop ? top + 3 : maxtop;
                follow = top >= maxtop;
            }
            break;
        }
        case 'k':
            if (running) {
                job_stop_user(id);
                message(0, "Stopped job_%d", id);
            }
            break;
        case KQUIT:
        case 'q':
        case 27:
        case CTRL('g'):
        case '\r':
            return;
        default: break;
        }
    }
}

/* the jobs dialog: RET shows the output, k stops a job */
static void cmd_jobs(void)
{
    int sel = -1;
    for (;;) {
        job_info_t *v = NULL;
        int n = jobs_list(&v);
        if (!n) {
            jobs_list_free(v, n);
            message(0, "No background jobs (bash run_in_background, or C-x & while a command runs)");
            return;
        }
        if (sel < 0 || sel >= n) sel = n - 1;
        char **items = xcalloc((size_t)n, sizeof(char *));
        long long t = now_ms();
        for (int i = 0; i < n; i++) {
            char d[32];
            fmt_dur(d, sizeof(d), (v[i].running ? t : v[i].t1) - v[i].t0);
            char *st = v[i].running ? xasprintf("running %s", d)
                       : v[i].killed ? xasprintf("stopped %s", d)
                                     : xasprintf("exit %d %s", v[i].code, d);
            items[i] = xasprintf("job_%-3d %-18s %s  (%s)", v[i].id, st, v[i].cmd, v[i].owner);
            for (char *q = items[i]; *q; q++)
                if (*q == '\n' || *q == '\t') *q = ' ';
            free(st);
        }
        int r = menu_ex("Background jobs", items, n, &sel, NULL, "RET output  k stop  C-g close", "k");
        int id = sel >= 0 && sel < n ? v[sel].id : -1, running = sel >= 0 && sel < n && v[sel].running;
        for (int i = 0; i < n; i++) free(items[i]);
        free(items);
        jobs_list_free(v, n);
        if (r < 0) return;
        if (r == 1000 + 'k') {
            if (running) {
                job_stop_user(id);
                message(0, "Stopped job_%d", id);
            } else {
                message(0, "job_%d has already ended", id);
            }
            continue;
        }
        view_job_output(id);
    }
}

/* a text in a box, read-only: arrows, PgUp PgDn, the wheel scroll; other keys close */
static void view_text(const char *title, const char *text)
{
    int top = 0;
    for (;;) {
        draw_frame();
        curs_set(0);
        int w = COLS - 4, h = LINES - 2;
        int y = 1, x = 2, rows = h - 4;
        if (rows < 1) rows = 1;
        strlist lines;
        sl_init(&lines);
        wrap_text(text, w - 4 > 10 ? w - 4 : 10, &lines);
        int nl = (int)lines.n, maxtop = nl > rows ? nl - rows : 0;
        if (top > maxtop) top = maxtop;
        if (top < 0) top = 0;
        for (int r = 0; r < h; r++) fill(y + r, x, w, sty(C_NORMAL));
        box_u(y, x, h, w, sty(C_ACCENT));
        edge_text(y, x + 2, w - 4, sty(C_TITLE_FOCUS), title);
        for (int r = 0; r < rows && top + r < nl; r++) put_str_ell(y + 2 + r, x + 2, w - 4, sty(C_NORMAL), lines.v[top + r]);
        if (nl > rows) draw_scroll_edge(y + 2, x + w - 1, rows, top, nl);
        edge_text_right(y + h - 1, x + w - 2, w - 4, sty(C_TITLE), nl > rows ? "PgUp PgDn  other keys close" : "any key closes");
        refresh();
        sl_free(&lines);
        int k = ui_getkey(1000);
        if (k < 0) {
            wake_drain();
            continue;
        }
        switch (k) {
        case KEY_UP: case CTRL('p'): top--; break;
        case KEY_DOWN: case CTRL('n'): top++; break;
        case KEY_PPAGE: case KMETA | 'v': top -= rows; break;
        case KEY_NPAGE: case CTRL('v'): case ' ': top += rows; break;
        case KEY_HOME: case KMETA | '<': top = 0; break;
        case KEY_END: case KMETA | '>': top = maxtop; break;
        case KMOUSE: {
            const mouse_ev *e = ui_last_mouse();
            if (e->type == MB_WHEEL_UP) top -= 3;
            else if (e->type == MB_WHEEL_DOWN) top += 3;
            else if (e->type == MB_PRESS) return;
            break;
        }
        case KEY_RESIZE: ui_force_full_redraw(); break;
        default: return;
        }
    }
}

/* the waiting messages: those for the running turn's next step and those
 * for the end of the run. RET reads one in full; i sends an end-of-run
 * one into the running turn now; e takes one back into the composer; d
 * drops it. Delivered ones leave the list as they go. */
static void cmd_queued(void)
{
    int sel = 0;
    for (;;) {
        strlist steer;
        sl_init(&steer);
        if (A.main) agent_steer_list(A.main, &steer);
        int ns = (int)steer.n, n = ns + (int)S.queue.n;
        if (!n) {
            sl_free(&steer);
            message(0, "No message is waiting");
            return;
        }
        if (sel >= n) sel = n - 1;
        char **items = xcalloc((size_t)n, sizeof(char *));
        for (int i = 0; i < n; i++) {
            const char *t = i < ns ? steer.v[i] : S.queue.v[i - ns];
            items[i] = xasprintf("%-11s %s", i < ns ? "next step" : "end of run", t);
            for (char *q = items[i]; *q; q++)
                if (*q == '\n' || *q == '\t') *q = ' ';
        }
        int r = menu_ex("Waiting messages", items, n, &sel, NULL, "RET read  i inject  e edit  d delete  C-g close",
                        "ied");
        for (int i = 0; i < n; i++) free(items[i]);
        free(items);
        if (r < 0 || sel < 0 || sel >= n) {
            sl_free(&steer);
            return;
        }
        int is_steer = sel < ns;
        char *text = xstrdup(is_steer ? steer.v[sel] : S.queue.v[sel - ns]);
        sl_free(&steer);
        /* drop it from where it waits; a next-step one may have gone out meanwhile */
        int gone = 0;
#define TAKE_IT()                                                                   \
        do {                                                                        \
            if (is_steer) gone = !agent_steer_remove(A.main, text);                 \
            else {                                                                  \
                free(S.queue.v[sel - ns]);                                          \
                memmove(S.queue.v + (sel - ns), S.queue.v + (sel - ns) + 1,         \
                        sizeof(char *) * (S.queue.n - (size_t)(sel - ns) - 1));     \
                S.queue.n--;                                                        \
            }                                                                       \
        } while (0)
        if (r == 1000 + 'i') {
            if (is_steer) {
                message(0, "It goes out at the agent's next step already");
            } else if (!A.busy) {
                message(0, "The run has ended: it is sent now");
            } else if (S.natt) {
                /* the queue keeps the text; the attachments wait in the composer */
                message(1, "An image is attached: it goes out with the waiting messages when the run ends");
            } else if (can_steer()) {
                TAKE_IT();
                agent_steer(A.main, text);
                message(0, "Injected: the agent reads it at its next step");
            } else if (orch_user_message(text)) {
                TAKE_IT();
                msg_t *m = msg_user(text, NULL, 0);
                m->midturn = 1;
                agent_push(A.main, m);
                message(0, "Injected: the agents of the run read it at their next step");
            } else {
                message(1, "The running turn cannot take messages; it waits for the end of the run");
            }
        } else if (r == 1000 + 'e') {
            TAKE_IT();
            if (gone) {
                message(0, "It has just gone out to the agent");
            } else {
                strbuf q;
                sb_init(&q);
                sb_add(&q, text);
                if (S.in.len) sb_printf(&q, "\n\n%s", sb_str(&S.in));
                sb_clear(&S.in);
                sb_add(&S.in, q.s);
                S.cur = S.in.len;
                sb_free(&q);
                message(0, "The message is back in the input");
                free(text);
                return;
            }
        } else if (r == 1000 + 'd') {
            TAKE_IT();
            message(0, gone ? "It has just gone out to the agent" : "The message was dropped");
        } else {
            view_text(is_steer ? "Waiting message (next step)" : "Waiting message (end of run)", text);
        }
#undef TAKE_IT
        free(text);
    }
}

/* C-x &: the foreground command of the agent in view (or of any agent)
 * goes on as a background job; the agent gets its output so far */
static void background_command(void)
{
    agent_t *a = S.view && S.view->bash_fg > 0 ? S.view : NULL;
    app_lock();
    for (int i = 0; !a && i < A.nagents; i++)
        if (A.agents[i]->bash_fg > 0) a = A.agents[i];
    app_unlock();
    if (!a) {
        message(1, "No command is running in the foreground");
        return;
    }
    a->bash_detach = 1;
    message(0, "Moving the running command of %s to the background", a->name ? a->name : "the agent");
}

static void cmd_sessions(void)
{
    if (A.busy) {
        /* loading would take the conversation away under the running agent */
        message(1, "A turn is running; cancel it first (C-g)");
        return;
    }
    strlist ids, titles, dates;
    sl_init(&ids);
    sl_init(&titles);
    sl_init(&dates);
    session_list(&ids, &titles, &dates);
    if (!ids.n) {
        message(0, "No saved sessions for this directory");
        return;
    }
    char **items = xcalloc(ids.n, sizeof(char *));
    for (size_t i = 0; i < ids.n; i++) items[i] = xasprintf("%s  %s", dates.v[i], titles.v[i]);
    int k = menu("Sessions in this directory", items, (int)ids.n, 0, NULL, NULL);
    if (k >= 0) {
        new_session();
        char *err = NULL;
        if (session_load(ids.v[k], &err) < 0) {
            message(1, "%s", err);
            free(err);
        } else {
            set_view(A.main);
            message(0, "Session %s", titles.v[k]);
        }
    }
    for (size_t i = 0; i < ids.n; i++) free(items[i]);
    free(items);
    sl_free(&ids);
    sl_free(&titles);
    sl_free(&dates);
}

static char *conversation_text(agent_t *a)
{
    strbuf b;
    sb_init(&b);
    app_lock();
    for (int i = 0; i < a->n; i++) {
        msg_t *m = a->m[i];
        if (m->hidden || m->role == R_SYSTEM) continue;
        if (m->role == R_USER) sb_printf(&b, "## You\n\n%s\n\n", sb_str(&m->content));
        else if (m->role == R_ASSISTANT && m->content.len) sb_printf(&b, "## %s\n\n%s\n\n", m->model ? m->model : "assistant", m->content.s);
        else if (m->role == R_TOOL) sb_printf(&b, "> %s %s\n\n", m->tool_name ? m->tool_name : "", m->summary ? m->summary : "");
    }
    app_unlock();
    return sb_steal(&b);
}

static void probe_all(void);
static void submit(void);

static void cmd_skills(void);
/* text for the composer after a /command cleared it (cmd_skills) */
static char *composer_next;

static void run_command(const char *c)
{
    if (!c || !*c) return;
    if (!strcmp(c, "new-session") || !strcmp(c, "new")) new_session();
    else if (!strcmp(c, "sessions")) cmd_sessions();
    else if (!strcmp(c, "jobs")) cmd_jobs();
    else if (!strcmp(c, "queued")) cmd_queued();
    else if (!strcmp(c, "background-command")) background_command();
    else if (!strcmp(c, "mode-single") || !strcmp(c, "single")) cmd_mode(MODE_SINGLE);
    else if (!strcmp(c, "mode-ensemble") || !strcmp(c, "ensemble")) cmd_mode(MODE_ENSEMBLE);
    else if (!strcmp(c, "mode-orchestra") || !strcmp(c, "orchestra")) cmd_mode(MODE_ORCHESTRA);
    else if (!strcmp(c, "mode-team") || !strcmp(c, "team")) cmd_mode(MODE_TEAM);
    else if (!strcmp(c, "endpoint") || !strcmp(c, "model")) cmd_endpoint();
    else if (!strcmp(c, "settings") || !strcmp(c, "config")) cmd_settings();
    else if (!strcmp(c, "yolo")) {
        app_lock();
        A.yolo = !A.yolo;
        app_unlock();
        if (A.yolo)
            message(1, CF.unconfined ? "YOLO: tools run without asking (and UNCONFINED: no sandbox)"
                                     : "YOLO: tools run without asking (directories outside the project still ask)");
        else
            message(0, CF.unconfined ? "Tools ask for permission again; still UNCONFINED (F3, General, to confine "
                                       "the models)"
                                     : "Tools ask for permission again");
    } else if (!strcmp(c, "tools")) cmd_tools();
    else if (!strcmp(c, "attach-image") || !strcmp(c, "image")) cmd_attach();
    else if (!strcmp(c, "compact")) {
        if (A.busy) message(1, "A turn is running");
        else {
            /* on a thread: it calls the model */
            agent_t *a = A.main;
            A.busy = 1;
            a->running = 1;
            pthread_t th;
            extern void *compact_thread(void *);
            if (pthread_create(&th, NULL, compact_thread, a) == 0) pthread_detach(th);
            else A.busy = a->running = 0;
        }
    } else if (!strcmp(c, "cancel")) orch_cancel();
    else if (!strcmp(c, "agents")) {
        /* other threads add agents: a copy of the list */
        app_lock();
        int n = A.nagents;
        agent_t **ag = xcalloc((size_t)n + 1, sizeof(*ag));
        for (int i = 0; i < n; i++) ag[i] = A.agents[i];
        char **items = xcalloc((size_t)n + 1, sizeof(char *));
        int sel = 0;
        for (int i = 0; i < n; i++) {
            agent_t *a = ag[i];
            items[i] = xasprintf("%-40s %-10s %s", a->name, state_word(a->state), a->ep ? a->ep->name : "");
            if (a == S.view) sel = i;
        }
        app_unlock();
        int k = menu("Agents", items, n, sel, NULL, NULL);
        if (k >= 0) set_view(ag[k]);
        free(ag);
        for (int i = 0; i < n; i++) free(items[i]);
        free(items);
    } else if (!strcmp(c, "toggle-thinking")) S.think_all = !S.think_all;
    else if (!strcmp(c, "toggle-tool-output")) S.tools_all = !S.tools_all;
    else if (!strcmp(c, "toggle-side-pane")) S.side = !S.side;
    else if (!strcmp(c, "copy-last-answer")) {
        char *t = agent_last_text(S.view ? S.view : A.main);
        if (t) {
            ui_copy(t, 0);
            ui_copy(t, 1);
            message(0, "Copied the last answer (%d lines)", str_lines(t));
            free(t);
        }
    } else if (!strcmp(c, "copy-conversation")) {
        char *t = conversation_text(S.view ? S.view : A.main);
        ui_copy(t, 0);
        ui_copy(t, 1);
        message(0, "Copied the conversation as Markdown");
        free(t);
    } else if (!strcmp(c, "mouse")) {
        ui_mouse_enable(!ui_mouse_is_on());
        message(0, ui_mouse_is_on() ? "The mouse is used here (F2 gives it to the terminal)"
                                    : "The terminal has the mouse (F2 takes it back)");
    } else if (!strcmp(c, "probe-endpoints")) probe_all();
    else if (!strcmp(c, "skills")) cmd_skills();
    else if (!strcmp(c, "mcp-restart")) {
        for (int i = 0; i < mcp_count(); i++) mcp_restart(mcp_name(i));
        message(0, "Restarting the MCP servers");
    } else if (!strcmp(c, "lsp-restart")) {
        lsp_stop_all();
        message(0, "Language servers stopped; they start again when needed");
    } else if (!strcmp(c, "write-config")) {
        char *p = conf_write_example();
        if (p) message(0, "Configuration: %s", p);
        else message(1, "Cannot write the configuration");
        free(p);
    } else if (!strcmp(c, "help")) S.help = 1, S.help_top = 0;
    else if (!strcmp(c, "quit")) S.quit = 1;
    else message(1, "Unknown command: %s", c);
}

void *compact_thread(void *p);
void *compact_thread(void *p)
{
    agent_t *a = p;
    a->cancel = 0;
    agent_compact(a);
    agent_set_state(a, AS_IDLE, NULL);
    session_save();
    app_lock();
    a->running = 0;
    A.busy = 0;
    app_unlock();
    app_wake();
    return NULL;
}

static void *probe_thread(void *p)
{
    (void)p;
    for (int i = 0; i < CF.neps; i++)
        if (!CF.eps[i].removed) llm_probe(&CF.eps[i]);
    return NULL;
}

static void probe_all(void)
{
    pthread_t th;
    if (pthread_create(&th, NULL, probe_thread, NULL) == 0) pthread_detach(th);
}

/* the skills; the chosen one goes into the composer as /<name> */
static void cmd_skills(void)
{
    int n = skills_count();
    if (!n) {
        message(0, "No skills: put <name>/SKILL.md into ~/.config/nuclear-agent/skills or "
                   ".nuclear-agent/skills of the project (read at the start)");
        return;
    }
    char **items = xcalloc((size_t)n, sizeof(char *));
    for (int i = 0; i < n; i++) items[i] = xasprintf("%-18s %s", skill_at(i)->name, skill_at(i)->description);
    int k = menu("Skills (RET: use one)", items, n, 0, NULL, NULL);
    for (int i = 0; i < n; i++) free(items[i]);
    free(items);
    if (k < 0) return;
    free(composer_next);
    composer_next = xasprintf("/%s ", skill_at(k)->name);
    if (!S.in.len || S.in.s[0] != '/') {
        /* from M-x: the composer is not cleared after it; a draft stays
         * after the skill's name */
        strbuf nb;
        sb_init(&nb);
        sb_add(&nb, composer_next);
        sb_add(&nb, sb_str(&S.in));
        sb_free(&S.in);
        S.in = nb;
        S.cur = strlen(composer_next);
        free(composer_next);
        composer_next = NULL;
    }
}

/* "/<skill> request": the request with the skill's instructions
 * (malloc'd), or NULL when t does not name a skill */
static char *skill_message(const char *t)
{
    if (t[0] != '/' || t[1] == '/') return NULL;
    size_t n = strcspn(t + 1, " \n");
    char *name = xstrndup(t + 1, n);
    const skill_t *sk = skill_find(name);
    free(name);
    if (!sk) return NULL;
    char *body = skill_body(sk);
    if (!body) return NULL;
    const char *req = t + 1 + n;
    while (*req == ' ' || *req == '\n') req++;
    char *m = xasprintf("Use the skill \"%s\" for this%s%s\n\n<skill name=\"%s\" directory=\"%s\">\n%s\n</skill>",
                        sk->name, *req ? ": " : " (no further request).", req, sk->name, sk->dir, body);
    free(body);
    return m;
}

/* /commands typed into the composer; 1 if it was one */
static int slash_command(const char *t)
{
    if (t[0] != '/' || t[1] == '/' || strchr(t, '\n')) return 0;
    char *c = xstrdup(t + 1);
    char *arg = strchr(c, ' ');
    if (arg) {
        *arg++ = 0;
        while (*arg == ' ') arg++;
    }
    int ok = 1;
    if (!strcmp(c, "mode")) {
        int m = arg && *arg ? mode_from_name(arg) : -1;
        if (arg && *arg && m < 0) message(1, "Modes: single, ensemble, orchestra, team");
        else cmd_mode(m);
    } else if (!strcmp(c, "model") || !strcmp(c, "endpoint")) {
        if (arg && *arg) {
            int k = conf_endpoint_index(arg);
            if (k < 0 || CF.eps[k].removed) message(1, "No endpoint %s", arg);
            else if (!main_use_endpoint(&CF.eps[k], 1, 0)) message(0, "The main agent stays on %s", arg);
        } else cmd_endpoint();
    } else if (!strcmp(c, "image") || !strcmp(c, "img")) {
        if (arg && *arg) attach_path(arg);
        else cmd_attach();
    } else if (!strcmp(c, "yolo") || !strcmp(c, "new") || !strcmp(c, "sessions") || !strcmp(c, "compact") ||
               !strcmp(c, "tools") || !strcmp(c, "help") || !strcmp(c, "quit") || !strcmp(c, "agents") ||
               !strcmp(c, "cancel") || !strcmp(c, "settings") || !strcmp(c, "config") || !strcmp(c, "jobs") ||
               !strcmp(c, "queued")) {
        run_command(!strcmp(c, "new") ? "new-session" : c);
    } else if (!strcmp(c, "exit")) {
        S.quit = 1;
    } else if (!strcmp(c, "skills")) {
        cmd_skills();
    } else {
        ok = 0;
    }
    free(c);
    return ok;
}

/* is this text a path to an image (a drop from a file manager)? */
static int maybe_attach_paste(const char *t)
{
    char *s = xstrdup(t);
    str_trim(s);
    if (str_starts(s, "file://")) memmove(s, s + 7, strlen(s + 7) + 1);
    /* %20 and friends */
    char *d = s;
    for (char *p = s; *p; p++) {
        if (*p == '%' && p[1] && p[2]) {
            char hx[3] = {p[1], p[2], 0};
            *d++ = (char)strtol(hx, NULL, 16);
            p += 2;
        } else *d++ = *p;
    }
    *d = 0;
    if ((s[0] == '\'' || s[0] == '"') && strlen(s) > 1 && s[strlen(s) - 1] == s[0]) {
        s[strlen(s) - 1] = 0;
        memmove(s, s + 1, strlen(s));
    }
    int ok = 0;
    if (*s && !strchr(s, '\n') && (s[0] == '/' || s[0] == '~' || s[0] == '.')) {
        char *abs = path_resolve(A.cwd, s);
        size_t len = 0;
        if (file_exists(abs) && !dir_exists(abs)) {
            char head[16] = "";
            FILE *f = fopen(abs, "rb");
            if (f) {
                len = fread(head, 1, sizeof(head), f);
                fclose(f);
            }
            if (image_mime((const unsigned char *)head, len)) {
                attach_path(abs);
                ok = 1;
            }
        }
        free(abs);
    }
    free(s);
    return ok;
}

static void submit(void)
{
    char *t = xstrdup(sb_str(&S.in));
    char *trimmed = xstrdup(t);
    str_trim(trimmed);
    /* the history keeps what was typed, the message gets the skill */
    char *typed = xstrdup(trimmed);
    char *sm = skill_message(trimmed);
    if (sm) {
        free(trimmed);
        trimmed = sm;
    }
    if (!*trimmed && !S.natt) {
        free(t);
        free(trimmed);
        free(typed);
        return;
    }
    if (slash_command(trimmed)) {
        sb_clear(&S.in);
        S.cur = 0;
        S.mark = -1;
        if (composer_next) {
            sb_add(&S.in, composer_next);
            S.cur = S.in.len;
            free(composer_next);
            composer_next = NULL;
        }
        free(t);
        free(trimmed);
        free(typed);
        return;
    }
    if (A.busy) {
        /* single and orchestra: into the running turn, at its next step;
         * else (and with attachments) when the run ends */
        if (can_steer() && !S.natt) {
            agent_steer(A.main, trimmed);
            message(0, "Sent: the agent reads it at its next step (C-x q takes it back)");
        } else if (!S.natt && orch_user_message(trimmed)) {
            /* ensemble and team: given to the run's agents at once; here
             * it stays in the conversation */
            msg_t *m = msg_user(trimmed, NULL, 0);
            m->midturn = 1;
            agent_push(A.main, m);
            message(0, "Sent to the agents of the run: each reads it at its next step");
        } else {
            sl_push(&S.queue, trimmed);
            message(0, "Queued: it is sent when the run ends (C-x q takes it back)");
        }
        if (!sl_has(&S.hist, typed)) sl_push(&S.hist, typed);
        S.hist_pos = (int)S.hist.n;
        sb_clear(&S.in);
        S.cur = 0;
        free(t);
        free(trimmed);
        free(typed);
        return;
    }
    if (!sl_has(&S.hist, typed)) sl_push(&S.hist, typed);
    S.hist_pos = (int)S.hist.n;
    sb_clear(&S.in);
    S.cur = 0;
    S.mark = -1;
    set_view(A.main);
    orch_submit(trimmed, S.att, S.natt);
    for (int i = 0; i < S.natt; i++) image_free(&S.att[i]);
    free(S.att);
    S.att = NULL;
    S.natt = 0;
    free(t);
    free(trimmed);
    free(typed);
}

/* ======================================================================
 * the composer: Emacs editing
 * ====================================================================== */

static void undo_push(void)
{
    if (S.undo_text.n && !strcmp(S.undo_text.v[S.undo_text.n - 1], sb_str(&S.in))) return;
    if (S.undo_text.n >= 64) {
        free(S.undo_text.v[0]);
        memmove(S.undo_text.v, S.undo_text.v + 1, sizeof(char *) * (S.undo_text.n - 1));
        memmove(S.undo_cur, S.undo_cur + 1, sizeof(long) * 63);
        S.undo_text.n--;
    }
    S.undo_cur[S.undo_text.n] = (long)S.cur;
    sl_push(&S.undo_text, sb_str(&S.in));
}

static void in_insert(const char *s, size_t n)
{
    strbuf nb;
    sb_init(&nb);
    sb_addn(&nb, sb_str(&S.in), S.cur);
    sb_addn(&nb, s, n);
    sb_add(&nb, sb_str(&S.in) + S.cur);
    sb_free(&S.in);
    S.in = nb;
    S.cur += n;
}

static void in_delete(size_t a, size_t b)
{
    if (b <= a || b > S.in.len) return;
    memmove(S.in.s + a, S.in.s + b, S.in.len - b + 1);
    S.in.len -= b - a;
    if (S.cur > b) S.cur -= b - a;
    else if (S.cur > a) S.cur = a;
}

static void kill_push(const char *s, size_t n, int append)
{
    if (!n) return;
    if (append && S.kills.n) {
        char *o = S.kills.v[S.kills.n - 1];
        char *t = xasprintf("%s%.*s", o, (int)n, s);
        free(o);
        S.kills.v[S.kills.n - 1] = t;
    } else {
        sl_push_own(&S.kills, xstrndup(s, n));
        if (S.kills.n > 30) {
            free(S.kills.v[0]);
            memmove(S.kills.v, S.kills.v + 1, sizeof(char *) * (S.kills.n - 1));
            S.kills.n--;
        }
    }
    ui_copy(S.kills.v[S.kills.n - 1], 0);
}

static int is_word(unsigned char c) { return c >= 0x80 || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }

static size_t word_fwd(size_t p)
{
    const char *s = sb_str(&S.in);
    while (p < S.in.len && !is_word((unsigned char)s[p])) p++;
    while (p < S.in.len && is_word((unsigned char)s[p])) p++;
    return p;
}

static size_t word_back(size_t p)
{
    const char *s = sb_str(&S.in);
    while (p > 0 && !is_word((unsigned char)s[p - 1])) p--;
    while (p > 0 && is_word((unsigned char)s[p - 1])) p--;
    return p;
}

static size_t line_start(size_t p)
{
    const char *s = sb_str(&S.in);
    while (p > 0 && s[p - 1] != '\n') p--;
    return p;
}

static size_t line_end(size_t p)
{
    const char *s = sb_str(&S.in);
    while (p < S.in.len && s[p] != '\n') p++;
    return p;
}

/* up/down by a visual row; 0 if already at the first / last */
static int in_vertical(int dir)
{
    int w = S.in_w > 2 ? S.in_w : COLS - 4;
    int nr;
    crow_t *rows = composer_rows(w, &nr);
    int r = nr - 1;
    for (int i = 0; i < nr; i++)
        if (S.cur >= rows[i].off && S.cur <= rows[i].off + rows[i].len) {
            r = i;
            if (S.cur < rows[i].off + rows[i].len || i == nr - 1 || rows[i + 1].off != S.cur) break;
        }
    int t = r + dir;
    if (t < 0 || t >= nr) return 0;
    const char *s = sb_str(&S.in);
    int col = u8_width_n(s + rows[r].off, S.cur - rows[r].off);
    char *row = xstrndup(s + rows[t].off, rows[t].len);
    size_t k = u8_fit(row, col, NULL);
    free(row);
    S.cur = rows[t].off + k;
    return 1;
}

static void history(int dir)
{
    if (!S.hist.n) return;
    int p = S.hist_pos + dir;
    if (p < 0) p = 0;
    if (p > (int)S.hist.n) p = (int)S.hist.n;
    S.hist_pos = p;
    sb_clear(&S.in);
    if (p < (int)S.hist.n) sb_add(&S.in, S.hist.v[p]);
    S.cur = S.in.len;
}

/* TAB in the composer: complete "/command" or "@path" */
static void in_complete(void)
{
    const char *s = sb_str(&S.in);
    size_t st = S.cur;
    while (st > 0 && s[st - 1] != ' ' && s[st - 1] != '\n') st--;
    char *word = xstrndup(s + st, S.cur - st);
    strlist c;
    sl_init(&c);
    int is_path = word[0] == '@';
    if (word[0] == '/' && st == 0) {
        static const char *const sc[] = {"/mode", "/model", "/image", "/yolo", "/new", "/sessions", "/compact",
                                         "/tools", "/agents", "/help", "/quit", "/cancel", "/settings", "/config", "/jobs"};
        for (size_t i = 0; i < ARRAY_LEN(sc); i++)
            if (str_starts(sc[i], word)) sl_push(&c, sc[i]);
    } else if (is_path) {
        complete_path(word + 1, &c);
    }
    if (c.n == 1) {
        in_delete(st, S.cur);
        S.cur = st;
        char *ins = is_path ? xasprintf("@%s", c.v[0]) : xstrdup(c.v[0]);
        in_insert(ins, strlen(ins));
        if (!str_ends(ins, "/")) in_insert(" ", 1);
        free(ins);
    } else if (c.n > 1) {
        size_t pl = strlen(c.v[0]);
        for (size_t i = 1; i < c.n; i++) {
            size_t j = 0;
            while (j < pl && c.v[i][j] == c.v[0][j]) j++;
            pl = j;
        }
        size_t have = strlen(word) - (is_path ? 1 : 0);
        if (pl > have) {
            in_delete(st, S.cur);
            S.cur = st;
            if (is_path) in_insert("@", 1);
            in_insert(c.v[0], pl);
        } else {
            strbuf b;
            sb_init(&b);
            for (size_t i = 0; i < c.n && i < 12; i++) sb_printf(&b, "%s  ", path_base(c.v[i]));
            message(0, "%s", b.s);
            sb_free(&b);
        }
    }
    sl_free(&c);
    free(word);
}

/* keys for the composer; 1 if handled */
static int composer_key(int k)
{
    int yank = 0, killed = 0;
    static int last_kill;
    switch (k) {
    case CTRL('a'):
    case KEY_HOME: S.cur = line_start(S.cur); break;
    case CTRL('e'):
    case KEY_END: S.cur = line_end(S.cur); break;
    case CTRL('b'):
    case KEY_LEFT:
        if (S.cur) S.cur -= u8_prev_len(S.in.s, S.cur);
        break;
    case CTRL('f'):
    case KEY_RIGHT:
        if (S.cur < S.in.len) S.cur += u8_len(S.in.s + S.cur);
        break;
    case KMETA | 'b':
    case KCTRL_LEFT:
    case KMETA | KEY_LEFT: S.cur = word_back(S.cur); break;
    case KMETA | 'f':
    case KCTRL_RIGHT:
    case KMETA | KEY_RIGHT: S.cur = word_fwd(S.cur); break;
    case KEY_UP:
    case CTRL('p'):
        if (!in_vertical(-1)) history(-1);
        break;
    case KEY_DOWN:
    case CTRL('n'):
        if (!in_vertical(1)) history(1);
        break;
    case KMETA | 'p':
    case KCTRL_UP: history(-1); break;
    case KMETA | 'n':
    case KCTRL_DOWN: history(1); break;
    case 127:
    case CTRL('h'):
    case KEY_BACKSPACE:
        if (S.cur) {
            undo_push();
            size_t l = u8_prev_len(S.in.s, S.cur);
            in_delete(S.cur - l, S.cur);
        }
        break;
    case CTRL('d'):
    case KEY_DC:
        if (S.cur < S.in.len) {
            undo_push();
            in_delete(S.cur, S.cur + u8_len(S.in.s + S.cur));
        }
        break;
    case KMETA | 'd': {
        undo_push();
        size_t e = word_fwd(S.cur);
        kill_push(S.in.s + S.cur, e - S.cur, last_kill);
        in_delete(S.cur, e);
        killed = 1;
        break;
    }
    case KMETA | 127:
    case KMETA | KEY_BACKSPACE:
    case KMETA | CTRL('h'): {
        undo_push();
        size_t b = word_back(S.cur);
        kill_push(S.in.s + b, S.cur - b, 0);
        in_delete(b, S.cur);
        killed = 1;
        break;
    }
    case CTRL('w'):
        undo_push();
        if (S.mark >= 0) {
            size_t a = (size_t)S.mark < S.cur ? (size_t)S.mark : S.cur, b = (size_t)S.mark < S.cur ? S.cur : (size_t)S.mark;
            if (b > S.in.len) b = S.in.len;
            kill_push(S.in.s + a, b - a, 0);
            in_delete(a, b);
            S.mark = -1;
        } else {
            size_t b = S.cur;
            while (b > 0 && S.in.s[b - 1] == ' ') b--;
            while (b > 0 && S.in.s[b - 1] != ' ' && S.in.s[b - 1] != '\n') b--;
            kill_push(S.in.s + b, S.cur - b, 0);
            in_delete(b, S.cur);
        }
        killed = 1;
        break;
    case KMETA | 'w':
        if (S.mark >= 0) {
            size_t a = (size_t)S.mark < S.cur ? (size_t)S.mark : S.cur, b = (size_t)S.mark < S.cur ? S.cur : (size_t)S.mark;
            if (b > S.in.len) b = S.in.len;
            if (b > a) {
                kill_push(S.in.s + a, b - a, 0);
                ui_copy(S.kills.v[S.kills.n - 1], 1);
                message(0, "Copied");
            }
            S.mark = -1;
        } else {
            run_command("copy-last-answer");
        }
        break;
    case CTRL('k'): {
        undo_push();
        size_t e = line_end(S.cur);
        if (e == S.cur && e < S.in.len) e++;
        kill_push(S.in.s + S.cur, e - S.cur, last_kill);
        in_delete(S.cur, e);
        killed = 1;
        break;
    }
    case CTRL('u'): {
        undo_push();
        size_t b = line_start(S.cur);
        kill_push(S.in.s + b, S.cur - b, 0);
        in_delete(b, S.cur);
        killed = 1;
        break;
    }
    case CTRL('y'):
        if (S.kills.n) {
            undo_push();
            S.yank_start = S.cur;
            const char *t = S.kills.v[S.kills.n - 1];
            in_insert(t, strlen(t));
            S.yank_end = S.cur;
            S.last_yank_i = (int)S.kills.n - 1;
            yank = 1;
        } else {
            char *p = ui_paste_primary();
            if (p) {
                undo_push();
                in_insert(p, strlen(p));
                free(p);
            }
        }
        break;
    case KMETA | 'y':
        if (S.last_cmd_yank && S.kills.n > 1) {
            in_delete(S.yank_start, S.yank_end);
            S.cur = S.yank_start;
            S.last_yank_i = (S.last_yank_i + (int)S.kills.n - 1) % (int)S.kills.n;
            const char *t = S.kills.v[S.last_yank_i];
            in_insert(t, strlen(t));
            S.yank_end = S.cur;
            yank = 1;
        }
        break;
    case 0: /* C-SPC, C-@ */
        S.mark = (long)S.cur;
        message(0, "Mark set");
        break;
    case CTRL('_'):
    case CTRL('/'):
        if (S.undo_text.n) {
            S.undo_text.n--;
            sb_clear(&S.in);
            sb_add(&S.in, S.undo_text.v[S.undo_text.n]);
            S.cur = (size_t)S.undo_cur[S.undo_text.n];
            if (S.cur > S.in.len) S.cur = S.in.len;
            free(S.undo_text.v[S.undo_text.n]);
        }
        break;
    case KMETA | '\r':
    case CTRL('j'):
        undo_push();
        in_insert("\n", 1);
        break;
    case '\t': in_complete(); break;
    case KMETA | 'u':
    case KMETA | 'l':
    case KMETA | 'c': {
        size_t e = word_fwd(S.cur);
        for (size_t i = S.cur; i < e; i++) {
            char c = S.in.s[i];
            if (k == (KMETA | 'u')) S.in.s[i] = (char)(c >= 'a' && c <= 'z' ? c - 32 : c);
            else if (k == (KMETA | 'l')) S.in.s[i] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
            else if (i == S.cur || !is_word((unsigned char)S.in.s[i - 1]))
                S.in.s[i] = (char)(c >= 'a' && c <= 'z' ? c - 32 : c);
        }
        S.cur = e;
        break;
    }
    case KPASTE: {
        const char *p = ui_paste_text();
        if (!maybe_attach_paste(p)) {
            undo_push();
            /* tabs as spaces: the composer's rows, its drawing and the
             * cursor would each count a tab differently */
            strbuf e;
            sb_init(&e);
            for (const char *q = p; *q; q++) {
                if (*q == '\t') sb_add(&e, "    ");
                else sb_addc(&e, *q);
            }
            in_insert(sb_str(&e), e.len);
            sb_free(&e);
        }
        break;
    }
    default:
        if (k >= 0x20 && k < 0x110000 && k != 127 && !(k >= KEY_MIN && k <= KEY_MAX)) {
            char mb[MB_LEN_MAX];
            mbstate_t st;
            memset(&st, 0, sizeof(st));
            size_t n = wcrtomb(mb, (wchar_t)k, &st);
            if (n != (size_t)-1) {
                if (k == ' ' || S.undo_text.n == 0) undo_push();
                in_insert(mb, n);
            }
            break;
        }
        return 0;
    }
    S.last_cmd_yank = yank;
    last_kill = killed;
    return 1;
}

/* ======================================================================
 * mouse
 * ====================================================================== */

/* transcript position of a screen cell in the conversation; 0 if outside */
static int conv_pos(int y, int x, int *line, int *col)
{
    if (y < S.conv_y || y >= S.conv_y + S.conv_h || x < S.conv_x || x >= S.conv_x + S.conv_w) return 0;
    *line = S.top + (y - S.conv_y);
    *col = x - S.conv_x;
    if (*line >= S.nvl) *line = S.nvl - 1;
    if (*line < 0) return 0;
    return 1;
}

static char *selection_text(void)
{
    int al, ac, bl, bc;
    sel_norm(&al, &ac, &bl, &bc);
    strbuf b;
    sb_init(&b);
    for (int li = al; li <= bl && li < S.nvl; li++) {
        const rline_t *l = S.vl[li].l;
        const char *t = l->text ? l->text : "";
        int lw = u8_width(t);
        int c0 = li == al ? ac : 0, c1 = li == bl ? bc : lw;
        if (c1 > lw) c1 = lw;
        /* the two columns of message indentation are not text */
        if (c0 < 2 && S.vl[li].m && S.vl[li].m->role != R_TOOL && li != al) c0 = 2;
        if (c0 > c1) c0 = c1;
        size_t b0 = col_to_byte(t, c0), b1 = col_to_byte(t, c1);
        if (li > al) {
            /* a wrapped continuation joins its line */
            if (l->cont) sb_addc(&b, ' ');
            else sb_addc(&b, '\n');
        }
        size_t e = b1;
        while (e > b0 && t[e - 1] == ' ') e--;
        sb_addn(&b, t + b0, e - b0);
    }
    return sb_steal(&b);
}

static void select_word(int line, int col)
{
    const rline_t *l = S.vl[line].l;
    const char *t = l->text ? l->text : "";
    size_t p = col_to_byte(t, col), a = p, e = p;
    while (a > 0 && t[a - 1] != ' ') a--;
    while (t[e] && t[e] != ' ') e++;
    S.sa_line = S.sb_line = line;
    S.sa_col = u8_width_n(t, a);
    S.sb_col = u8_width_n(t, e);
    S.sel_on = 1;
}

static void on_mouse(void)
{
    const mouse_ev *e = ui_last_mouse();
    int line, col;
    app_lock();
    perm_req_t *pr = A.perms;
    app_unlock();
    if (S.help) {
        if (e->type == MB_WHEEL_UP || e->type == MB_WHEEL_DOWN) S.help_top += e->type == MB_WHEEL_UP ? -3 : 3;
        else if (e->type == MB_PRESS) S.help = 0;
        return;
    }
    if (pr) {
        if (e->type == MB_WHEEL_UP) S.perm_top -= 3;
        else if (e->type == MB_WHEEL_DOWN) S.perm_top += 3;
        return;
    }
    switch (e->type) {
    case MB_WHEEL_UP:
    case MB_WHEEL_DOWN: {
        int d = e->type == MB_WHEEL_UP ? -3 : 3;
        if (e->x < S.side_w) {
            /* over the side pane: it scrolls */
            S.side_top += d;
            side_clamp();
            break;
        }
        S.top += d;
        if (S.top < 0) S.top = 0;
        S.follow = S.top >= S.nvl - S.conv_h;
        break;
    }
    case MB_PRESS:
        if (conv_pos(e->y, e->x, &line, &col)) {
            S.sel_on = 0;
            S.sel_active = 1;
            S.sa_line = S.sb_line = line;
            S.sa_col = S.sb_col = col;
        } else if (S.side_w && e->x < S.side_w && e->y >= S.side_y && e->y < S.side_y + S.side_h) {
            int r = e->y - S.side_y;
            if (r < 256 && S.side_rows[r]) set_view(S.side_rows[r]);
        } else if (e->y >= S.in_y && e->y < S.in_y + S.in_h) {
            /* put the cursor where clicked */
            int nr;
            crow_t *rows = composer_rows(S.in_w, &nr);
            int r = e->y - S.in_y - (S.natt ? 1 : 0) + S.in_first;
            if (r >= 0 && r < nr) {
                char *row = xstrndup(sb_str(&S.in) + rows[r].off, rows[r].len);
                S.cur = rows[r].off + u8_fit(row, e->x - S.in_x, NULL);
                free(row);
            }
        }
        break;
    case MB_DRAG:
        if (S.sel_active) {
            if (e->y < S.conv_y && S.top > 0) S.top--, S.follow = 0;
            if (e->y >= S.conv_y + S.conv_h && S.top < S.nvl - S.conv_h) S.top++;
            int y = e->y < S.conv_y ? S.conv_y : e->y >= S.conv_y + S.conv_h ? S.conv_y + S.conv_h - 1 : e->y;
            int x = e->x < S.conv_x ? S.conv_x : e->x;
            if (conv_pos(y, x, &line, &col)) {
                S.sb_line = line;
                S.sb_col = col;
                S.sel_on = S.sa_line != S.sb_line || S.sa_col != S.sb_col;
                if (S.sel_on) S.follow = 0;
            }
        }
        break;
    case MB_RELEASE:
        if (S.sel_active) {
            S.sel_active = 0;
            if (S.sel_on) {
                char *t = selection_text();
                if (*t) {
                    ui_copy(t, 0);
                    message(0, "Copied %d characters to the primary selection", u8_width(t));
                }
                free(t);
            } else if (conv_pos(e->y, e->x, &line, &col) && S.vl[line].toggle && S.vl[line].m) {
                S.vl[line].m->expanded = !S.vl[line].m->expanded;
                S.follow = 0;
            }
        }
        break;
    case MB_CLICK2:
        if (conv_pos(e->y, e->x, &line, &col)) {
            select_word(line, col);
            S.sel_active = 0;
            char *t = selection_text();
            if (*t) ui_copy(t, 0);
            free(t);
        }
        break;
    case MB_CLICK3:
        if (conv_pos(e->y, e->x, &line, &col)) {
            S.sa_line = S.sb_line = line;
            S.sa_col = 0;
            S.sb_col = line_width(S.vl[line].l);
            S.sel_on = 1;
            S.sel_active = 0;
            char *t = selection_text();
            if (*t) ui_copy(t, 0);
            free(t);
        }
        break;
    case MB_MIDDLE: {
        char *p = ui_paste_primary();
        if (p) {
            if (!maybe_attach_paste(p)) {
                undo_push();
                in_insert(p, strlen(p));
            }
            free(p);
        }
        break;
    }
    case MB_RIGHT:
        if (conv_pos(e->y, e->x, &line, &col) && S.vl[line].m) {
            msg_t *m = S.vl[line].m;
            app_lock();
            char *t = xstrdup(m->role == R_TOOL && m->display ? m->display : sb_str(&m->content));
            app_unlock();
            ui_copy(t, 0);
            ui_copy(t, 1);
            message(0, "Copied the message");
            free(t);
        }
        break;
    }
}

/* ======================================================================
 * keys
 * ====================================================================== */

static void perm_key(perm_req_t *r, int k)
{
    if (r->is_question) {
        if (k >= '1' && k <= '9' && (size_t)(k - '1') < r->options.n && !S.in.len) {
            perm_answer(r, 1, 0, r->options.v[k - '1']);
            return;
        }
        if (k == '\r') {
            char *ans = xstrdup(sb_str(&S.in));
            str_trim(ans);
            if (*ans) {
                perm_answer(r, 1, 0, ans);
                sb_clear(&S.in);
                S.cur = 0;
            } else {
                free(ans);
                ans = mb_read("Answer:", "", NULL);
                if (ans) perm_answer(r, 1, 0, ans);
            }
            free(ans);
            return;
        }
        if (k == CTRL('g') || k == 27) {
            perm_answer(r, 0, 0, NULL);
            return;
        }
        /* a long question scrolls; C-o (the same code as C-/, undo) does nothing here */
        if (k == KEY_NPAGE || k == CTRL('v')) {
            S.perm_top += 5;
            return;
        }
        if (k == KEY_PPAGE || k == (KMETA | 'v')) {
            S.perm_top -= 5;
            return;
        }
        if (k == CTRL('o')) return;
        composer_key(k);
        return;
    }
    switch (k) {
    case 'y':
    case '\r': perm_answer(r, 1, 0, NULL); break;
    case 'a':
    case 'A': perm_answer(r, 1, 1, NULL); break;
    case 'n':
    case CTRL('g'):
    case 27: perm_answer(r, 0, 0, NULL); break;
    case 'e':
    case 'r': {
        char *why = mb_read("Deny and tell the model:", "", NULL);
        if (why) perm_answer(r, 0, 0, why);
        free(why);
        break;
    }
    case 'Y':
        if (r->force) {
            /* an unconfined command: it asks every time, yolo or not */
            message(1, "This command runs without a sandbox: it asks every time (y allows it once)");
            break;
        }
        app_lock();
        A.yolo = 1;
        app_unlock();
        perm_answer(r, 1, 0, NULL);
        /* answer everything else that is waiting, except questions and the
         * requests that always ask */
        for (;;) {
            app_lock();
            perm_req_t *n = A.perms;
            while (n && (n->is_question || n->force)) n = n->next;
            app_unlock();
            if (!n) break;
            perm_answer(n, 1, 0, NULL);
        }
        message(1, "YOLO: tools run without asking (C-x y switches it off)");
        break;
    case KEY_NPAGE:
    case CTRL('v'):
    case ' ': S.perm_top += 10; break;
    case KEY_PPAGE:
    case KMETA | 'v': S.perm_top -= 10; break;
    case KEY_DOWN:
    case CTRL('n'): S.perm_top++; break;
    case KEY_UP:
    case CTRL('p'): S.perm_top--; break;
    default: break;
    }
}

static int cx_prefix;

static void cancel_turn(void)
{
    if (!A.busy) return;
    orch_cancel();
    message(0, "Cancelling");
}

/* keys go to the composer, not to the dialog: it is new, or it appeared
 * while the user was typing and they have not paused since */
static int perm_grace(perm_req_t *pr, long long t)
{
    if (pr != S.perm_seen) return 1; /* not drawn yet */
    if (t - S.perm_shown_ms < 600) return 1;
    if (S.perm_typing && t - S.last_key_ms < 1000) return 1;
    S.perm_typing = 0;
    return 0;
}

static void on_key(int k)
{
    if (k == KMOUSE) {
        on_mouse();
        return;
    }
    if (k == KEY_RESIZE) {
        ui_force_full_redraw();
        return;
    }
    if (S.help) {
        /* scrolling keys move it; any other closes it */
        int pg = LINES > 8 ? LINES - 8 : 1;
        switch (k) {
        case KEY_UP: case CTRL('p'): S.help_top--; break;
        case KEY_DOWN: case CTRL('n'): S.help_top++; break;
        case KEY_PPAGE: case KMETA | 'v': S.help_top -= pg; break;
        case KEY_NPAGE: case CTRL('v'): case ' ': S.help_top += pg; break;
        case KEY_HOME: case KMETA | '<': S.help_top = 0; break;
        case KEY_END: case KMETA | '>': S.help_top = S.help_max; break;
        default: S.help = 0; break;
        }
        if (S.help_top < 0) S.help_top = 0;
        if (S.help_top > S.help_max) S.help_top = S.help_max;
        return;
    }
    app_lock();
    perm_req_t *pr = A.perms;
    app_unlock();
    long long tk = now_ms();
    int grace = pr && perm_grace(pr, tk);
    S.last_key_ms = tk;
    if (pr && !cx_prefix && !grace) {
        if (k == CTRL('q') || k == KEY_F(1)) {
            /* fall through to the global keys */
        } else {
            perm_key(pr, k);
            return;
        }
    }
    if (cx_prefix) {
        cx_prefix = 0;
        if (!strcmp(S.msg, "C-x-")) S.msg[0] = 0; /* the prefix is complete */
        switch (k) {
        case CTRL('c'): S.quit = 1; break;
        case 'i':
        case CTRL('f'): cmd_attach(); break;
        case 'm': cmd_mode(-1); break;
        case 'e': cmd_endpoint(); break;
        case 'y': run_command("yolo"); break;
        case 't': cmd_tools(); break;
        case 's': cmd_sessions(); break;
        case 'n': new_session(); break;
        case 'j': cmd_jobs(); break;
        case '&': background_command(); break;
        case 'c': run_command("compact"); break;
        case '1': S.side = !S.side; break;
        case 'u': composer_key(CTRL('_')); break;
        case 'Q': cmd_queued(); break;
        case 'q': {
            /* the waiting messages back into the composer, to change or drop */
            char *left = A.main ? agent_steer_take(A.main) : NULL;
            strbuf q;
            sb_init(&q);
            if (left) sb_add(&q, left);
            for (size_t i = 0; i < S.queue.n; i++) sb_printf(&q, "%s%s", q.len ? "\n\n" : "", S.queue.v[i]);
            sl_free(&S.queue);
            sl_init(&S.queue);
            free(left);
            if (q.len) {
                if (S.in.len) sb_add(&q, "\n\n");
                sb_add(&q, sb_str(&S.in));
                sb_clear(&S.in);
                sb_add(&S.in, q.s);
                S.cur = S.in.len;
                message(0, "The waiting messages are back in the input");
            } else {
                message(0, "No message is waiting");
            }
            sb_free(&q);
            break;
        }
        case 'o':
        case 'a': {
            app_lock();
            agent_t **ord = xcalloc((size_t)A.nagents + 1, sizeof(agent_t *));
            int no = side_order(ord, A.nagents), i = 0;
            for (; i < no; i++)
                if (ord[i] == S.view) break;
            agent_t *n = no ? ord[(i + 1) % no] : A.main;
            free(ord);
            app_unlock();
            set_view(n);
            break;
        }
        case 'h':
            /* mark the whole input */
            S.mark = 0;
            S.cur = S.in.len;
            break;
        case 'b': run_command("agents"); break;
        default: message(1, "C-x %s is not bound", k < 0x80 && k >= 0x20 ? (char[]){(char)k, 0} : "?"); break;
        }
        return;
    }
    if (k != 27) S.esc_armed = 0;
    switch (k) {
    case CTRL('x'): cx_prefix = 1; message(0, "C-x-"); return;
    case CTRL('q'): S.quit = 1; return;
    case CTRL('c'): cancel_turn(); return;
    case CTRL('g'):
        if (S.mark >= 0) S.mark = -1;
        else if (S.sel_on) S.sel_on = 0;
        else if (A.busy) cancel_turn();
        else if (S.queue.n) {
            sl_free(&S.queue);
            sl_init(&S.queue);
            message(0, "The queued messages were dropped");
        }
        return;
    case 27:
        if (S.sel_on) {
            S.sel_on = 0;
            return;
        }
        if (A.busy) {
            if (S.esc_armed && now_ms() - S.esc_ms < 1500) {
                cancel_turn();
                S.esc_armed = 0;
            } else {
                S.esc_armed = 1;
                S.esc_ms = now_ms();
                message(0, "ESC again cancels the turn");
            }
        }
        return;
    case CTRL('l'): ui_force_full_redraw(); return;
    case KEY_F(1): S.help = 1, S.help_top = 0; return;
    case KEY_F(2): run_command("mouse"); return;
    case KEY_F(3): cmd_settings(); return;
    case KMETA | 'x': {
        char *c = mb_read("M-x", "", complete_command);
        if (c) {
            /* a unique match is enough */
            strlist m;
            sl_init(&m);
            complete_command(c, &m);
            int exact = 0;
            for (size_t i = 0; i < ARRAY_LEN(commands); i++)
                if (!strcmp(commands[i], c)) exact = 1;
            run_command(!exact && m.n == 1 ? m.v[0] : c);
            sl_free(&m);
        }
        free(c);
        return;
    }
    case KMETA | KEY_PPAGE:
    case KMETA | KEY_NPAGE:
        /* the side pane, a page at a time */
        if (S.side_w) {
            int pg = S.side_h > 3 ? S.side_h - 2 : 1;
            S.side_top += k == (KMETA | KEY_PPAGE) ? -pg : pg;
            side_clamp();
        }
        return;
    case KEY_PPAGE:
    case KMETA | 'v':
        S.top -= S.conv_h - 2;
        if (S.top < 0) S.top = 0;
        S.follow = 0;
        return;
    case KEY_NPAGE:
    case CTRL('v'):
        S.top += S.conv_h - 2;
        S.follow = S.top >= S.nvl - S.conv_h;
        return;
    case KMETA | '<':
        S.top = 0;
        S.follow = 0;
        return;
    case KMETA | '>':
        S.follow = 1;
        return;
    case CTRL('t'): S.think_all = !S.think_all; message(0, S.think_all ? "All thinking unfolded" : "Thinking folded"); return;
    case CTRL('o'): S.tools_all = !S.tools_all; message(0, S.tools_all ? "All tool output unfolded" : "Tool output folded"); return;
    case '\r':
    case KEY_ENTER: submit(); return;
    default: break;
    }
    if (k >= (KMETA | '1') && k <= (KMETA | '9')) {
        int i = k - (KMETA | '1');
        app_lock();
        agent_t *ord[9];
        int no = side_order(ord, 9);
        agent_t *a = i < no ? ord[i] : NULL;
        app_unlock();
        if (a) set_view(a);
        return;
    }
    if (composer_key(k)) {
        S.sel_on = 0;
        return;
    }
}

/* ======================================================================
 * the main loop
 * ====================================================================== */

static volatile sig_atomic_t got_term;
static void on_term(int sig)
{
    (void)sig;
    got_term = 1;
    ui_request_quit(); /* open dialogs close too */
}

int app_run(void)
{
    S.side = 1;
    S.follow = 1;
    S.mark = -1;
    sb_init(&S.in);
    sl_init(&S.hist);
    sl_init(&S.queue);
    sl_init(&S.kills);
    sl_init(&S.undo_text);
    S.view = A.main;
    signal(SIGTERM, on_term);
    signal(SIGHUP, on_term);
    ui_init(CF.ascii, CF.mouse);
    ui_set_wake_fd(A.wake_fd[0]);
    probe_all();
    long long last_draw = 0;
    int was_busy = 0;
    while (!S.quit && !got_term && !ui_quitting()) {
        perm_reap();
        long long t = now_ms();
        /* animations need about 12 frames a second while something runs */
        int animate = A.busy || A.perms;
        if (S.dirty || animate || t - last_draw > 1000) {
            if (t - last_draw >= (animate ? 80 : 0)) {
                draw();
                last_draw = t;
                S.dirty = 0;
            }
        }
        int k = ui_getkey(animate ? 80 : 1000);
        if (k == KQUIT) break;
        if (k < 0) {
            wake_drain();
            S.dirty = 1;
        } else {
            on_key(k);
            S.dirty = 1;
            /* take all pending keys before drawing again (a paste) */
            for (int n = 0; n < 64 && !S.quit; n++) {
                int k2 = ui_getkey(0);
                if (k2 < 0 || k2 == KQUIT) break;
                on_key(k2);
            }
        }
        /* a queued message goes out when the turn ends */
        if (was_busy && !A.busy) {
            /* what did not reach the turn (it was cancelled, or the run
             * takes messages only at its end) */
            app_lock();
            int cancelled = A.main->state == AS_CANCELLED;
            app_unlock();
            char *left = agent_steer_take(A.main);
            strbuf q;
            sb_init(&q);
            if (left) sb_add(&q, left);
            for (size_t i = 0; i < S.queue.n; i++) sb_printf(&q, "%s%s", q.len ? "\n\n" : "", S.queue.v[i]);
            sl_free(&S.queue);
            sl_init(&S.queue);
            free(left);
            if (q.len && cancelled) {
                /* back to the composer, in front of what is being typed */
                if (S.in.len) sb_add(&q, "\n\n");
                sb_add(&q, sb_str(&S.in));
                sb_clear(&S.in);
                sb_add(&S.in, q.s);
                S.cur = S.in.len;
                message(0, "The turn was cancelled: your waiting messages are back in the input");
            } else if (q.len) {
                /* what is being typed stays */
                char *draft = S.in.len ? xstrdup(S.in.s) : NULL;
                size_t cur = S.cur;
                long mark = S.mark;
                sb_clear(&S.in);
                sb_add(&S.in, q.s);
                S.cur = S.in.len;
                submit();
                if (draft && !S.in.len) {
                    sb_add(&S.in, draft);
                    S.cur = cur;
                    S.mark = mark;
                }
                free(draft);
            }
            sb_free(&q);
        }
        /* a job of the main agent ended while it was idle (or as its turn
         * ended): it continues with the note, as if told */
        if (!A.busy && A.job_wake) {
            app_lock();
            int go = A.main->inbox.n > 0 && !A.main->running && A.main->state != AS_CANCELLED &&
                     (A.mode == MODE_SINGLE || A.mode == MODE_ORCHESTRA);
            A.job_wake = 0;
            app_unlock();
            if (go) {
                message(0, "A background job ended: the agent continues");
                agent_start(A.main);
            }
        }
        was_busy = A.busy;
        if (S.quit && A.busy) {
            /* confirm quitting a running turn */
            S.quit = 0;
            char *a = mb_read("A turn is running. Quit anyway? (yes/no)", "", NULL);
            if (a && (str_ieq(a, "yes") || str_ieq(a, "y"))) S.quit = 1;
            free(a);
        }
    }
    app_lock();
    A.quitting = 1;
    pthread_cond_broadcast(&A.perm_cv);
    app_unlock();
    orch_cancel();
    /* the agents stop before anything is torn down: main() frees the jobs,
     * the language and MCP servers, and the exit handlers run, while a
     * thread still in a request or a tool would use them (free(): invalid
     * size at quit). Cancelled requests and tools end within moments. */
    long long until = now_ms() + 10000;
    int shown = 0;
    for (;;) {
        app_lock();
        int left = A.busy;
        for (int i = 0; i < A.nagents && !left; i++) left = A.agents[i]->running;
        app_unlock();
        if (!left) break;
        if (now_ms() > until) {
            A.quit_unclean = 1;
            break;
        }
        if (!shown && now_ms() > until - 9700) {
            message(0, "Stopping the agents...");
            draw();
            shown = 1;
        }
        app_woken();
        struct timespec ts = {0, 20 * 1000000};
        nanosleep(&ts, NULL);
    }
    ui_end();
    return 0;
}
