/* tools_fs.c - file tools: view, write, edit, multiedit, ls, glob, grep
 *
 * Parameter names follow what Qwen and Claude-Code style agents were
 * trained on (file_path, old_string, new_string, replace_all, pattern,
 * include), and the usual alternatives small models invent are accepted
 * too. Errors tell the model what to do next. */
#define _GNU_SOURCE
#include "conf.h"
#include "diff.h"
#include "render.h"
#include "tools.h"

#include "access.h"
#include "util.h"

#include <limits.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#define VIEW_LIMIT 2000
#define VIEW_LINE_MAX 2000
#define LS_MAX 1000
#define GLOB_MAX 100
#define GLOB_WALK_MAX 200000
#define GREP_MAX 100

static const char *const K_PATH[] = {"file_path", "path", "filepath", "absolute_path", "filename",
                                     "file", "target_file", NULL};
static const char *const K_DIR[] = {"path", "directory", "dir", "dir_path", "file_path", NULL};
static const char *const K_OLD[] = {"old_string", "old_str", "old_text", "old", "search", NULL};
static const char *const K_NEW[] = {"new_string", "new_str", "new_text", "new", "replace",
                                    "replacement", NULL};
static const char *const K_CONTENT[] = {"content", "contents", "text", "file_content", "data",
                                        NULL};
static const char *const K_PATTERN[] = {"pattern", "regex", "query", "glob", "search", NULL};
static const char *const K_INCLUDE[] = {"include", "glob", "file_pattern", "files", NULL};

static size_t out_max(void) { return CF.tool_output_max > 0 ? (size_t)CF.tool_output_max : 30000; }

/* the result text, shortened in the middle if it is too long */
static void finish_out(toolctx_t *c)
{
    if (c->out.len > out_max()) {
        char *t = str_truncate_middle(c->out.s, out_max());
        sb_clear(&c->out);
        sb_add(&c->out, t);
        free(t);
    }
}

static char *pretty(toolctx_t *c, const char *abs) { return path_pretty(c->cwd, abs); }

static char *sum_path(json_object *args, tool_t *t)
{
    (void)t;
    const char *p = targ(args, K_PATH);
    return xstrdup(p ? p : "");
}

/* the 1-based line of byte offset off */
static int line_of(const char *s, size_t off)
{
    int n = 1;
    for (size_t i = 0; i < off && s[i]; i++)
        if (s[i] == '\n') n++;
    return n;
}

/* lines first..last (1-based, clipped) of text, numbered like view */
static void numbered(strbuf *b, const char *text, int first, int last)
{
    int ln = 1;
    const char *p = text;
    while (*p && ln <= last) {
        const char *nl = strchr(p, '\n');
        size_t n = nl ? (size_t)(nl - p) : strlen(p);
        if (ln >= first) {
            if (n > VIEW_LINE_MAX) n = VIEW_LINE_MAX;
            sb_printf(b, "%6d\t%.*s\n", ln, (int)n, p);
        }
        if (!nl) break;
        p = nl + 1;
        ln++;
    }
}

/* ---- similar names for a missing file ----------------------------------- */

static int lev(const char *a, const char *b)
{
    size_t na = strlen(a), nb = strlen(b);
    if (na > 200 || nb > 200) return 1000;
    int *row = xmalloc(sizeof(int) * (nb + 1));
    for (size_t j = 0; j <= nb; j++) row[j] = (int)j;
    for (size_t i = 1; i <= na; i++) {
        int prev = row[0];
        row[0] = (int)i;
        for (size_t j = 1; j <= nb; j++) {
            int cur = row[j];
            int cost = tolower((unsigned char)a[i - 1]) == tolower((unsigned char)b[j - 1]) ? 0 : 1;
            int v = prev + cost;
            if (row[j] + 1 < v) v = row[j] + 1;
            if (row[j - 1] + 1 < v) v = row[j - 1] + 1;
            row[j] = v;
            prev = cur;
        }
    }
    int r = row[nb];
    free(row);
    return r;
}

typedef struct {
    int score;
    char *name;
} cand_t;

static int cmp_cand(const void *a, const void *b)
{
    const cand_t *x = a, *y = b;
    return x->score != y->score ? x->score - y->score : strcmp(x->name, y->name);
}

static void missing_file(toolctx_t *c, const char *abs)
{
    char *dir = xstrdup(abs);
    char *sl = strrchr(dir, '/');
    if (sl) *sl = 0;
    if (!*dir) strcpy(dir, "/");
    char *pp = pretty(c, abs);
    if (!dir_exists(dir)) {
        char *pd = pretty(c, dir);
        tool_err(c, "File not found: %s (the directory %s does not exist either). Use ls or glob to "
                    "find the right path.", pp, pd);
        free(pd);
        free(pp);
        free(dir);
        return;
    }
    const char *base = path_base(abs);
    DIR *d = opendir(dir);
    cand_t *cv = NULL;
    int nc = 0, cap = 0;
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        int s = lev(base, e->d_name);
        if (strcasestr(e->d_name, base) || strcasestr(base, e->d_name)) s /= 2;
        if (s > (int)strlen(base) / 2 + 2) continue;
        if (nc == cap) {
            cap = cap ? cap * 2 : 16;
            cv = xrealloc(cv, sizeof(cand_t) * (size_t)cap);
        }
        cv[nc++] = (cand_t){s, xstrdup(e->d_name)};
    }
    if (d) closedir(d);
    if (nc > 1) qsort(cv, (size_t)nc, sizeof(cand_t), cmp_cand);
    int nb = nc < 5 ? nc : 5;
    strbuf b;
    sb_init(&b);
    sb_printf(&b, "File not found: %s.", pp);
    if (nb) {
        sb_add(&b, " Similar names in that directory:");
        for (int i = 0; i < nb; i++) {
            char *f = path_join(dir, cv[i].name);
            char *pf = pretty(c, f);
            sb_printf(&b, "\n  %s", pf);
            free(pf);
            free(f);
        }
    } else {
        sb_add(&b, " Use ls or glob to find the right path.");
    }
    tool_err(c, "%s", b.s);
    sb_free(&b);
    for (int i = 0; i < nc; i++) free(cv[i].name);
    free(cv);
    free(pp);
    free(dir);
}

/* ======================================================================
 * view
 * ====================================================================== */

static int t_view(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *p = targ(args, K_PATH);
    if (str_empty(p)) {
        tool_err(c, "Missing parameter file_path: the path of the file to read.");
        return -1;
    }
    char *abs = tool_path_access(c, p, 0);
    if (!abs) return -1;
    struct stat st;
    if (stat(abs, &st) < 0) {
        missing_file(c, abs);
        free(abs);
        return -1;
    }
    char *pp = pretty(c, abs);
    if (S_ISDIR(st.st_mode)) {
        tool_err(c, "%s is a directory. Use ls to list it, or view a file inside it.", pp);
        goto fail;
    }
    size_t len;
    char *data = tool_read(abs, &len);
    if (!data) {
        tool_err(c, "Cannot read %s: %s", pp, tool_read_error(errno));
        goto fail;
    }
    if (image_mime((const unsigned char *)data, len)) {
        free(data);
        char *err = NULL;
        image_t *im = image_load(abs, &err);
        if (!im) {
            tool_err(c, "%s is an image that cannot be shown to you: %s", pp, err ? err : "unknown error");
            free(err);
            goto fail;
        }
        char sz[32];
        fmt_size(sz, sizeof(sz), (long long)im->bytes);
        tool_out(c, "Image %s (%dx%d, %s) is attached below.", pp, im->w, im->h, sz);
        c->image = im;
        c->summary = xasprintf("%s (image)", pp);
        filetrack_read(c->agent, abs);
        free(pp);
        free(abs);
        return 0;
    }
    if (is_binary(data, len)) {
        char sz[32];
        fmt_size(sz, sizeof(sz), (long long)len);
        tool_err(c, "%s is a binary file (%s) and is not shown. Use bash (file, xxd | head, strings) "
                    "to inspect it.", pp, sz);
        free(data);
        goto fail;
    }
    long long off = jint(args, "offset", -1);
    if (off < 0) off = jint(args, "start_line", -1);
    if (off < 0) off = jint(args, "line", 1);
    if (off < 1) off = 1;
    long long lim = jint(args, "limit", -1);
    if (lim < 0) lim = jint(args, "lines", VIEW_LIMIT);
    if (lim < 1) lim = VIEW_LIMIT;
    if (lim > INT_MAX / 2) lim = INT_MAX / 2;
    int total = str_lines(data);
    if (total == 0) {
        tool_out(c, "%s is empty.", pp);
        c->summary = xasprintf("%s (empty)", pp);
        filetrack_read(c->agent, abs);
        free(data);
        free(pp);
        free(abs);
        return 0;
    }
    if (off > total) {
        tool_err(c, "%s has only %d lines; offset %lld is past the end.", pp, total, off);
        free(data);
        goto fail;
    }
    if (filetrack_same_view(c->agent, abs, off, lim)) {
        /* the same lines of an unchanged file are already in the context: a
         * second copy only crowds it (about a quarter of agents' reads) */
        tool_out(c, "%s (lines %lld to %lld) has not changed since you last viewed it; that output is "
                    "still above in this conversation. Use it, or view other lines.",
                 pp, off, off + lim - 1 < total ? off + lim - 1 : total);
        c->summary = xasprintf("%s (unchanged, not repeated)", pp);
        free(data);
        free(pp);
        free(abs);
        return 0;
    }
    strbuf disp;
    sb_init(&disp);
    int ln = 1, last = (int)off - 1, cut_lines = 0, budget_hit = 0;
    const char *q = data;
    size_t budget = out_max();
    while (*q) {
        const char *nl = strchr(q, '\n');
        size_t n = nl ? (size_t)(nl - q) : strlen(q);
        if (n && q[n - 1] == '\r') n--;
        if (ln >= off) {
            if (ln >= off + lim) break;
            if (c->out.len > budget) {
                budget_hit = 1;
                break;
            }
            size_t keep = n;
            if (keep > VIEW_LINE_MAX) {
                keep = VIEW_LINE_MAX;
                while (keep > 0 && ((unsigned char)q[keep] & 0xC0) == 0x80) keep--;
                cut_lines++;
            }
            sb_printf(&c->out, "%6d\t%.*s", ln, (int)keep, q);
            if (keep < n) sb_printf(&c->out, " [... line cut, %zu bytes in all]", n);
            sb_addc(&c->out, '\n');
            sb_addn(&disp, q, keep);
            sb_addc(&disp, '\n');
            last = ln;
        }
        if (!nl) break;
        q = nl + 1;
        ln++;
    }
    if (last < total) {
        if (budget_hit)
            sb_printf(&c->out, "... output limit reached; %d more lines. Call view with offset=%d "
                               "to continue.\n", total - last, last + 1);
        else
            sb_printf(&c->out, "... %d more lines; call view with offset=%d to continue.\n",
                      total - last, last + 1);
    }
    if (cut_lines) sb_printf(&c->out, "(%d long line%s cut at %d characters)\n", cut_lines,
                             cut_lines == 1 ? "" : "s", VIEW_LINE_MAX);
    filetrack_read(c->agent, abs);
    filetrack_viewed(c->agent, abs, off, lim, c->msg);
    c->display = sb_steal(&disp);
    c->display_kind = DK_CODE;
    const char *lang = lang_for_path(abs);
    c->display_lang = lang ? xstrdup(lang) : NULL;
    if (off == 1 && last == total) c->summary = xasprintf("%s (%d lines)", pp, total);
    else c->summary = xasprintf("%s:%lld-%d of %d", pp, off, last, total);
    free(data);
    free(pp);
    free(abs);
    return 0;
fail:
    free(pp);
    free(abs);
    return -1;
}

/* ======================================================================
 * shared by write / edit / multiedit
 * ====================================================================== */

/* 0 if the agent may change the existing file abs (it viewed it and it did
 * not change since), else an error was set */
static int must_have_read(toolctx_t *c, const char *abs, const char *pp)
{
    char *why = NULL;
    int r = filetrack_check(c->agent, abs, &why);
    if (r == 0) {
        free(why);
        return 0;
    }
    if (r == -1)
        tool_err(c, "You have not read %s yet. Call view on it first, then repeat this call.", pp);
    else
        tool_err(c, "%s changed on disk since you last read it%s%s. Call view on it again before "
                    "changing it.", pp, why ? ": " : "", why ? why : "");
    free(why);
    return -1;
}

/* the text of a file to change; files with NUL bytes are refused (string
 * functions would drop everything after the first one) */
static char *read_for_change(toolctx_t *c, const char *abs, const char *pp)
{
    size_t n = 0;
    char *t = tool_read(abs, &n);
    if (!t) {
        tool_err(c, "Cannot read %s: %s", pp, tool_read_error(errno));
        return NULL;
    }
    if (strlen(t) != n) {
        tool_err(c, "%s contains NUL bytes (a binary file): the text tools would damage it. Use a program "
                    "made for its format.", pp);
        free(t);
        return NULL;
    }
    return t;
}

/* confirm, write and record a new content of abs; old may be NULL (new
 * file). Sets the display to the diff. 0 ok. */
static int commit_change(toolctx_t *c, const char *tool, const char *abs, const char *pp,
                         const char *old, const char *new_text, int *added, int *removed)
{
    char *why = NULL;
    if (claims_check(c->agent, abs, &why)) {
        tool_err(c, "%s", why);
        free(why);
        return -1;
    }
    char *la = old ? xasprintf("a/%s", pp) : xstrdup("/dev/null");
    char *lb = xasprintf("b/%s", pp);
    int add = 0, rem = 0;
    char *d = diff_unified(old ? old : "", new_text, la, lb, 3, &add, &rem);
    free(la);
    free(lb);
    int ok;
    if (old) {
        ok = tool_confirm(c, tool, pp, d, DK_DIFF, tool);
    } else {
        ok = tool_confirm(c, tool, pp, new_text, DK_CODE, tool);
    }
    if (!ok) {
        free(d);
        return -1;
    }
    /* the question may have been open for long: the file (or a directory on
     * its path) may be another one now */
    char *again = NULL;
    if (access_check(c->agent, abs, 1, &again) < 0) {
        tool_err(c, "%s", again);
        free(again);
        free(d);
        return -1;
    }
    size_t nl = 0;
    char *now = old ? tool_read(abs, &nl) : NULL;
    int moved = old ? !now || nl != strlen(old) || memcmp(now, old, nl) : file_exists(abs);
    free(now);
    if (moved) {
        tool_err(c, "%s changed on disk while this change was waiting; nothing was written. View it and "
                    "make the change again.", pp);
        free(d);
        return -1;
    }
    if (file_write(abs, new_text, strlen(new_text)) < 0) {
        tool_err(c, "Cannot write %s: %s", pp, strerror(errno));
        free(d);
        return -1;
    }
    filetrack_wrote(c->agent, abs);
    app_file_changed(abs, add, rem);
    free(c->display);
    c->display = d;
    c->display_kind = DK_DIFF;
    if (added) *added = add;
    if (removed) *removed = rem;
    return 0;
}

static char *lf_to_crlf(const char *s);

static void append_lsp(toolctx_t *c, const char *abs)
{
    char *diag = tool_lsp_after_write(abs);
    if (diag && *diag) sb_add(&c->out, diag);
    free(diag);
}

/* ======================================================================
 * write
 * ====================================================================== */

static int t_write(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *p = targ(args, K_PATH);
    const char *content = targ(args, K_CONTENT);
    if (str_empty(p)) {
        tool_err(c, "Missing parameter file_path: the path of the file to write.");
        return -1;
    }
    if (!content) {
        tool_err(c, "Missing parameter content: the complete new content of the file.");
        return -1;
    }
    char *abs = tool_path_access(c, p, 1);
    if (!abs) return -1;
    char *pp = pretty(c, abs);
    char *old = NULL, *crlf = NULL;
    int ret = -1;
    if (dir_exists(abs)) {
        tool_err(c, "%s is a directory; give the path of a file inside it.", pp);
        goto out;
    }
    if (file_exists(abs)) {
        if (must_have_read(c, abs, pp) < 0) goto out;
        old = read_for_change(c, abs, pp);
        if (!old) goto out;
        /* a file whose lines all end in CRLF stays one */
        size_t lf = str_count(old, "\n");
        if (lf && lf == str_count(old, "\r\n") && !strchr(content, '\r')) content = crlf = lf_to_crlf(content);
        if (!strcmp(old, content)) {
            tool_out(c, "No changes: %s already has exactly this content.", pp);
            ret = 0;
            goto out;
        }
    }
    int add = 0, rem = 0;
    if (commit_change(c, "write", abs, pp, old, content, &add, &rem) < 0) goto out;
    if (old) tool_out(c, "Wrote %s (%d line%s, +%d -%d).", pp, str_lines(content),
                      str_lines(content) == 1 ? "" : "s", add, rem);
    else tool_out(c, "Created %s (%d line%s).", pp, str_lines(content), str_lines(content) == 1 ? "" : "s");
    if (crlf) sb_add(&c->out, " Its CRLF line endings were kept.");
    append_lsp(c, abs);
    c->summary = xasprintf("%s +%d -%d", pp, add, rem);
    ret = 0;
out:
    free(old);
    free(crlf);
    free(pp);
    free(abs);
    return ret;
}

/* ======================================================================
 * edit matching
 * ====================================================================== */

typedef struct {
    size_t start, end; /* byte range in the text */
    char *repl;        /* replacement for this match (owned) */
} match_t;

typedef struct {
    match_t *v;
    int n, cap;
} matches_t;

static void m_push(matches_t *m, size_t s, size_t e, const char *repl)
{
    if (m->n == m->cap) {
        m->cap = m->cap ? m->cap * 2 : 8;
        m->v = xrealloc(m->v, sizeof(match_t) * (size_t)m->cap);
    }
    m->v[m->n++] = (match_t){s, e, xstrdup(repl)};
}

static void m_free(matches_t *m)
{
    for (int i = 0; i < m->n; i++) free(m->v[i].repl);
    free(m->v);
    m->v = NULL;
    m->n = m->cap = 0;
}

static void exact_matches(const char *text, const char *old, const char *repl, matches_t *m)
{
    size_t n = strlen(old);
    for (const char *p = text; (p = strstr(p, old)); p += n)
        m_push(m, (size_t)(p - text), (size_t)(p - text) + n, repl);
}

static char *lf_to_crlf(const char *s)
{
    strbuf b;
    sb_init(&b);
    for (; *s; s++) {
        if (*s == '\n' && (b.len == 0 || b.s[b.len - 1] != '\r')) sb_addc(&b, '\r');
        sb_addc(&b, *s);
    }
    return sb_steal(&b);
}

typedef struct {
    const char *s;
    size_t n;     /* without newline (and without a final \r) */
    size_t start; /* byte offset */
    size_t end;   /* offset after the newline (or the end) */
} tline_t;

static tline_t *text_lines(const char *t, int *n)
{
    int cap = 64, k = 0;
    tline_t *v = xmalloc(sizeof(*v) * (size_t)cap);
    const char *p = t;
    while (*p) {
        const char *nl = strchr(p, '\n');
        if (k == cap) {
            cap *= 2;
            v = xrealloc(v, sizeof(*v) * (size_t)cap);
        }
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        size_t full = nl ? len + 1 : len;
        if (len && p[len - 1] == '\r') len--;
        v[k++] = (tline_t){p, len, (size_t)(p - t), (size_t)(p - t) + full};
        if (!nl) break;
        p = nl + 1;
    }
    *n = k;
    return v;
}

static size_t lead_ws(const char *s, size_t n)
{
    size_t i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    return i;
}

static size_t trail_trim(const char *s, size_t n)
{
    while (n && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r')) n--;
    return n;
}

/* lines equal ignoring trailing whitespace (indent 0) or also leading
 * whitespace (indent 1) */
static int fuzzy_eq(const char *a, size_t na, const char *b, size_t nb, int indent)
{
    na = trail_trim(a, na);
    nb = trail_trim(b, nb);
    if (indent) {
        size_t la = lead_ws(a, na), lb = lead_ws(b, nb);
        a += la, na -= la;
        b += lb, nb -= lb;
    }
    return na == nb && !memcmp(a, b, na);
}

/* the indentation of a line of new_string in the file: old_string's lines
 * and the file's lines they matched give pairs (from, to). An indentation
 * old_string has is looked up; another one is moved by the same amount as
 * all pairs, when they agree. 0 when that is not known: guessing would put
 * the line into another block. */
typedef struct {
    const char *from, *to;
    size_t nf, nt;
} indent_t;

static int map_indent(strbuf *b, const char *p, size_t w, const indent_t *v, int n)
{
    for (int i = 0; i < n; i++)
        if (v[i].nf == w && !memcmp(v[i].from, p, w)) {
            sb_addn(b, v[i].to, v[i].nt);
            return 1;
        }
    if (!n) return 0;
    long d = (long)v[0].nt - (long)v[0].nf;
    char ch = v[0].nf ? v[0].from[0] : v[0].nt ? v[0].to[0] : w ? p[0] : ' ';
    for (int i = 0; i < n; i++) {
        if ((long)v[i].nt - (long)v[i].nf != d) return 0;
        for (size_t k = 0; k < v[i].nf; k++) if (v[i].from[k] != ch) return 0;
        for (size_t k = 0; k < v[i].nt; k++) if (v[i].to[k] != ch) return 0;
    }
    for (size_t k = 0; k < w; k++) if (p[k] != ch) return 0;
    if ((long)w + d < 0) return 0;
    for (long k = 0; k < (long)w + d; k++) sb_addc(b, ch);
    return 1;
}

/* re-indent repl, NULL when a line's indentation cannot be known. The first
 * line of old_string often starts after its indentation, while the others
 * are copied with it: it has a pair of its own. */
static char *reindent(const char *repl, const indent_t *first, const indent_t *v, int n)
{
    strbuf b;
    sb_init(&b);
    int one = 1, ok = 1;
    for (const char *p = repl; *p && ok;) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p), w = lead_ws(p, len);
        if (w == len || (w + 1 == len && p[w] == '\r')) {
            sb_addn(&b, p + w, len - w); /* blank */
        } else {
            ok = (one && map_indent(&b, p, w, first, 1)) || map_indent(&b, p, w, v, n);
            sb_addn(&b, p + w, len - w);
        }
        one = 0;
        if (!nl) break;
        sb_addc(&b, '\n');
        p = nl + 1;
    }
    if (ok) return sb_steal(&b);
    sb_free(&b);
    return NULL;
}

/* line-based fuzzy search; mode 0 trailing whitespace, 1 indentation */
static void fuzzy_matches(const char *text, const char *old, const char *repl, int indent,
                          int crlf, matches_t *m)
{
    int nt, no;
    tline_t *tl = text_lines(text, &nt);
    tline_t *ol = text_lines(old, &no);
    int old_eol = str_ends(old, "\n");
    /* blank lines at the ends of old_string carry no information */
    int first = 0, k = no;
    while (k > first && trail_trim(ol[k - 1].s, ol[k - 1].n) == 0) k--;
    while (first < k && trail_trim(ol[first].s, ol[first].n) == 0) first++;
    if (k - first <= 0) goto done;
    if (first > 0 || k < no) old_eol = 1;
    int span = k - first;
    for (int i = 0; i + span <= nt; i++) {
        int ok = 1;
        for (int j = 0; j < span && ok; j++)
            ok = fuzzy_eq(tl[i + j].s, tl[i + j].n, ol[first + j].s, ol[first + j].n, indent);
        if (!ok) continue;
        size_t s = tl[i].start;
        const tline_t *last = &tl[i + span - 1];
        size_t e = old_eol ? last->end : last->start + last->n;
        /* the replacement: like old_string, its blank edge lines go too */
        char *r = xstrdup(repl);
        if (first > 0 || k < no) {
            str_trim(r); /* only edge newlines matter here */
            /* keep the leading indentation of the first line */
            const char *rp = repl;
            while (*rp == '\n' || *rp == '\r') rp++;
            size_t li = lead_ws(rp, strlen(rp));
            char *withind = xasprintf("%.*s%s%s", (int)li, rp, r, old_eol ? "\n" : "");
            free(r);
            r = withind;
        }
        if (indent) {
            indent_t *v = xcalloc((size_t)span, sizeof(*v));
            int nv = 0;
            indent_t f1 = {ol[first].s, tl[i].s, lead_ws(ol[first].s, ol[first].n), lead_ws(tl[i].s, tl[i].n)};
            for (int j = 0; j < span; j++) {
                const tline_t *o = &ol[first + j], *t = &tl[i + j];
                if (!trail_trim(o->s, o->n)) continue;
                /* a first line without indentation is the cut-off one */
                if (!j && span > 1 && !f1.nf) continue;
                v[nv++] = (indent_t){o->s, t->s, lead_ws(o->s, o->n), lead_ws(t->s, t->n)};
            }
            if (!nv) v[nv++] = f1;
            char *ri = reindent(r, &f1, v, nv);
            free(v);
            if (!ri) { /* no match rather than a wrong one */
                free(r);
                continue;
            }
            free(r);
            r = ri;
        }
        if (crlf) {
            char *rc = lf_to_crlf(r);
            free(r);
            r = rc;
        }
        m_push(m, s, e, r);
        free(r);
        i += span - 1;
    }
done:
    free(tl);
    free(ol);
}

/* ---- the most similar region (for "not found") -------------------------- */

static int cmp_u32(const void *a, const void *b)
{
    unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return x < y ? -1 : x > y;
}

typedef struct {
    unsigned *v;
    int n;
} bigrams_t;

static bigrams_t bigrams(const char *s, size_t n)
{
    n = trail_trim(s, n);
    size_t l = lead_ws(s, n);
    s += l, n -= l;
    bigrams_t b = {NULL, 0};
    if (n < 2) {
        b.v = xmalloc(sizeof(unsigned));
        if (n == 1) b.v[b.n++] = (unsigned char)s[0];
        return b;
    }
    b.v = xmalloc(sizeof(unsigned) * (n - 1));
    for (size_t i = 0; i + 1 < n; i++)
        b.v[b.n++] = (unsigned)(unsigned char)s[i] << 8 | (unsigned char)s[i + 1];
    qsort(b.v, (size_t)b.n, sizeof(unsigned), cmp_u32);
    return b;
}

static double dice(const bigrams_t *a, const bigrams_t *b)
{
    if (!a->n && !b->n) return 1.0;
    if (!a->n || !b->n) return 0.0;
    int i = 0, j = 0, common = 0;
    while (i < a->n && j < b->n) {
        if (a->v[i] == b->v[j]) common++, i++, j++;
        else if (a->v[i] < b->v[j]) i++;
        else j++;
    }
    return 2.0 * common / (a->n + b->n);
}

/* append the region of text most similar to old (numbered) to b; 0 if
 * nothing is similar enough */
static int similar_region(strbuf *b, const char *text, const char *old)
{
    int nt, no;
    tline_t *tl = text_lines(text, &nt);
    tline_t *ol = text_lines(old, &no);
    while (no > 0 && trail_trim(ol[no - 1].s, ol[no - 1].n) == 0) no--;
    int found = 0;
    if (no == 0 || nt == 0) goto done;
    bigrams_t *bt = xcalloc((size_t)nt, sizeof(bigrams_t));
    bigrams_t *bo = xcalloc((size_t)no, sizeof(bigrams_t));
    for (int i = 0; i < nt; i++) bt[i] = bigrams(tl[i].s, tl[i].n);
    for (int j = 0; j < no; j++) bo[j] = bigrams(ol[j].s, ol[j].n);
    /* windows of no lines; stride to stay cheap on huge files */
    long long pairs = (long long)nt * no;
    int stride = pairs > 4000000 ? (int)(pairs / 4000000) + 1 : 1;
    double best = -1;
    int bi = 0;
    for (int i = 0; i + 1 <= nt; i += stride) {
        double s = 0;
        int span = no < nt - i ? no : nt - i;
        for (int j = 0; j < span; j++) s += dice(&bt[i + j], &bo[j]);
        if (s > best) {
            best = s;
            bi = i;
        }
    }
    if (best >= 0.5 * no && best > 0.3) {
        int last = bi + no + 1 < nt ? bi + no + 1 : nt;
        int first = bi > 0 ? bi : 1;
        for (int ln = first; ln <= last; ln++) {
            const tline_t *l = &tl[ln - 1];
            sb_printf(b, "%6d\t%.*s\n", ln, (int)(l->n > VIEW_LINE_MAX ? VIEW_LINE_MAX : l->n), l->s);
        }
        found = 1;
    }
    for (int i = 0; i < nt; i++) free(bt[i].v);
    for (int j = 0; j < no; j++) free(bo[j].v);
    free(bt);
    free(bo);
done:
    free(tl);
    free(ol);
    return found;
}

/* apply one replacement to text. Returns the new text, or NULL with an
 * error message in *err (malloc'd). *count gets the replacements, *first_off
 * the byte offset of the first one in the new text, *first_len its length,
 * *fuzzy what differed when old_string did not match exactly (or NULL) */
static char *apply_edit(const char *text, const char *old, const char *repl, int all, int *count,
                        size_t *first_off, size_t *first_len, const char **fuzzy, char **err)
{
    matches_t m = {0};
    const char *how = NULL;
    int crlf = strstr(text, "\r\n") != NULL && !strchr(old, '\r');
    {
        /* a one-line old_string matches as it is, but new lines need the
         * file's line endings */
        char *r1 = crlf && !strchr(repl, '\r') ? lf_to_crlf(repl) : xstrdup(repl);
        exact_matches(text, old, r1, &m);
        free(r1);
    }
    if (!m.n && crlf) {
        char *o2 = lf_to_crlf(old), *r2 = lf_to_crlf(repl);
        exact_matches(text, o2, r2, &m);
        free(o2);
        free(r2);
        if (m.n) how = "line endings";
    }
    if (!m.n) {
        fuzzy_matches(text, old, repl, 0, crlf, &m);
        if (m.n) how = "whitespace at line ends";
    }
    if (!m.n) {
        fuzzy_matches(text, old, repl, 1, crlf, &m);
        if (m.n) how = "indentation";
    }
    if (fuzzy) *fuzzy = how;
    if (!m.n) {
        strbuf b;
        sb_init(&b);
        sb_add(&b, "old_string was not found in the file.");
        strbuf r;
        sb_init(&r);
        if (similar_region(&r, text, old)) {
            sb_add(&b, " The most similar part of the file is:\n");
            sb_add(&b, r.s);
            sb_add(&b, "Copy the exact current text (without the line number and tab prefix) into "
                       "old_string and try again.");
        } else {
            sb_add(&b, " View the file to get its exact current text, then try again.");
        }
        sb_free(&r);
        *err = sb_steal(&b);
        return NULL;
    }
    if (m.n > 1 && !all) {
        strbuf b;
        sb_init(&b);
        sb_printf(&b, "old_string occurs %d times (at lines", m.n);
        for (int i = 0; i < m.n && i < 20; i++)
            sb_printf(&b, "%s %d", i ? "," : "", line_of(text, m.v[i].start));
        if (m.n > 20) sb_add(&b, ", ...");
        sb_add(&b, "). Include more surrounding lines in old_string so that it matches exactly one "
                   "place, or set replace_all to true to change every occurrence.");
        *err = sb_steal(&b);
        m_free(&m);
        return NULL;
    }
    strbuf o;
    sb_init(&o);
    size_t pos = 0;
    for (int i = 0; i < m.n; i++) {
        sb_addn(&o, text + pos, m.v[i].start - pos);
        if (i == 0) {
            *first_off = o.len;
            *first_len = strlen(m.v[i].repl);
        }
        sb_add(&o, m.v[i].repl);
        pos = m.v[i].end;
    }
    sb_add(&o, text + pos);
    *count = m.n;
    m_free(&m);
    return sb_steal(&o);
}

static void fuzzy_note(toolctx_t *c, const char *how)
{
    if (how) sb_printf(&c->out, "\n(old_string matched only after ignoring differences in %s; check that the "
                                "result is right.)\n", how);
}

/* a numbered snippet of the changed region with 3 lines of context */
static void edit_snippet(strbuf *b, const char *text, size_t off, size_t len)
{
    int first = line_of(text, off);
    int last = line_of(text, off + (len ? len - 1 : 0));
    int a = first - 3 < 1 ? 1 : first - 3;
    sb_add(b, "\n");
    numbered(b, text, a, last + 3);
}

/* ======================================================================
 * edit
 * ====================================================================== */

static int t_edit(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *p = targ(args, K_PATH);
    const char *old = targ(args, K_OLD);
    const char *nw = targ(args, K_NEW);
    int all = jbool(args, "replace_all", 0);
    if (str_empty(p)) {
        tool_err(c, "Missing parameter file_path: the path of the file to edit.");
        return -1;
    }
    if (!old) old = "";
    if (!nw) {
        tool_err(c, "Missing parameter new_string: the text that replaces old_string.");
        return -1;
    }
    if (!strcmp(old, nw)) {
        tool_err(c, "old_string and new_string are the same; there is nothing to change.");
        return -1;
    }
    char *abs = tool_path_access(c, p, 1);
    if (!abs) return -1;
    char *pp = pretty(c, abs);
    char *text = NULL, *res = NULL;
    int ret = -1;
    if (dir_exists(abs)) {
        tool_err(c, "%s is a directory; give the path of a file.", pp);
        goto out;
    }
    int exists = file_exists(abs);
    if (!*old) {
        if (exists) {
            text = read_for_change(c, abs, pp);
            if (!text) goto out;
            if (*text) {
                tool_err(c, "old_string is empty but %s exists and is not empty. Give the exact text "
                            "to replace in old_string, or use write to replace the whole file.", pp);
                goto out;
            }
        }
        if (commit_change(c, "edit", abs, pp, exists ? (text ? text : "") : NULL, nw, NULL, NULL) < 0)
            goto out;
        tool_out(c, "Created %s (%d line%s).", pp, str_lines(nw), str_lines(nw) == 1 ? "" : "s");
        append_lsp(c, abs);
        c->summary = xasprintf("%s (new)", pp);
        ret = 0;
        goto out;
    }
    if (!exists) {
        missing_file(c, abs);
        sb_add(&c->out, "\nTo create a new file, use write (or edit with an empty old_string).");
        goto out;
    }
    if (must_have_read(c, abs, pp) < 0) goto out;
    text = read_for_change(c, abs, pp);
    if (!text) goto out;
    int count = 0;
    size_t foff = 0, flen = 0;
    char *err = NULL;
    const char *fz = NULL;
    res = apply_edit(text, old, nw, all, &count, &foff, &flen, &fz, &err);
    if (!res) {
        tool_err(c, "%s: %s", pp, err);
        free(err);
        goto out;
    }
    if (!strcmp(res, text)) {
        tool_err(c, "The edit would not change %s.", pp);
        goto out;
    }
    int add = 0, rem = 0;
    if (commit_change(c, "edit", abs, pp, text, res, &add, &rem) < 0) goto out;
    tool_out(c, "Edited %s: %d replacement%s (+%d -%d lines). The changed region now reads:", pp,
             count, count == 1 ? "" : "s", add, rem);
    edit_snippet(&c->out, res, foff, flen);
    fuzzy_note(c, fz);
    append_lsp(c, abs);
    finish_out(c);
    c->summary = xasprintf("%s +%d -%d", pp, add, rem);
    ret = 0;
out:
    free(text);
    free(res);
    free(pp);
    free(abs);
    return ret;
}

/* ======================================================================
 * multiedit
 * ====================================================================== */

static int t_multiedit(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *p = targ(args, K_PATH);
    json_object *edits = jget(args, "edits");
    if (str_empty(p)) {
        tool_err(c, "Missing parameter file_path: the path of the file to edit.");
        return -1;
    }
    /* some models send the array as a JSON string */
    json_object *parsed = NULL;
    if (edits && json_object_is_type(edits, json_type_string)) {
        parsed = jparse(json_object_get_string(edits), NULL);
        edits = parsed;
    }
    if (!edits || !json_object_is_type(edits, json_type_array) || !json_object_array_length(edits)) {
        tool_err(c, "Missing parameter edits: an array of {old_string, new_string, replace_all} "
                    "objects, applied in order.");
        if (parsed) json_object_put(parsed);
        return -1;
    }
    char *abs = tool_path_access(c, p, 1);
    if (!abs) return -1;
    char *pp = pretty(c, abs);
    char *text = NULL, *cur = NULL;
    int ret = -1;
    int nedits = (int)json_object_array_length(edits);
    int exists = file_exists(abs);
    if (exists) {
        if (must_have_read(c, abs, pp) < 0) goto out;
        text = read_for_change(c, abs, pp);
        if (!text) goto out;
    } else {
        /* a new file: the first edit must create it */
        json_object *e0 = json_object_array_get_idx(edits, 0);
        const char *o0 = targ(e0, K_OLD);
        if (o0 && *o0) {
            missing_file(c, abs);
            goto out;
        }
        text = xstrdup("");
    }
    cur = xstrdup(text);
    int total = 0;
    size_t foff = (size_t)-1, flen = 0;
    const char *how = NULL;
    for (int i = 0; i < nedits; i++) {
        json_object *e = json_object_array_get_idx(edits, i);
        const char *old = targ(e, K_OLD);
        const char *nw = targ(e, K_NEW);
        if (!nw) {
            tool_err(c, "Edit %d of %d has no new_string. No edits were applied.", i + 1, nedits);
            goto out;
        }
        if (!old) old = "";
        if (!*old) {
            if (*cur) {
                tool_err(c, "Edit %d of %d has an empty old_string but the file is not empty. No "
                            "edits were applied.", i + 1, nedits);
                goto out;
            }
            free(cur);
            cur = xstrdup(nw);
            total++;
            if (foff == (size_t)-1) foff = 0, flen = strlen(nw);
            continue;
        }
        if (!strcmp(old, nw)) {
            tool_err(c, "Edit %d of %d: old_string and new_string are the same. No edits were "
                        "applied.", i + 1, nedits);
            goto out;
        }
        int n = 0;
        size_t o1 = 0, l1 = 0;
        const char *fz = NULL;
        char *err = NULL;
        char *r = apply_edit(cur, old, nw, jbool(e, "replace_all", 0), &n, &o1, &l1, &fz, &err);
        if (!r) {
            tool_err(c, "Edit %d of %d failed: %s\nNo edits were applied; fix this edit and send all "
                        "of them again.", i + 1, nedits, err);
            free(err);
            goto out;
        }
        free(cur);
        cur = r;
        total += n;
        if (fz) how = fz;
        if (foff == (size_t)-1 || o1 < foff) foff = o1, flen = l1;
    }
    if (!strcmp(cur, text) && exists) {
        tool_err(c, "The edits would not change %s.", pp);
        goto out;
    }
    int add = 0, rem = 0;
    if (commit_change(c, "multiedit", abs, pp, exists ? text : NULL, cur, &add, &rem) < 0) goto out;
    tool_out(c, "Applied %d edit%s to %s: %d replacement%s (+%d -%d lines).", nedits,
             nedits == 1 ? "" : "s", pp, total, total == 1 ? "" : "s", add, rem);
    if (nedits == 1 && foff != (size_t)-1) {
        sb_add(&c->out, " The changed region now reads:");
        edit_snippet(&c->out, cur, foff, flen);
    }
    fuzzy_note(c, how);
    append_lsp(c, abs);
    finish_out(c);
    c->summary = xasprintf("%s %d edits +%d -%d", pp, nedits, add, rem);
    ret = 0;
out:
    if (parsed) json_object_put(parsed);
    free(text);
    free(cur);
    free(pp);
    free(abs);
    return ret;
}

/* ======================================================================
 * ls
 * ====================================================================== */

typedef struct {
    char *name;
    int dir;
} dent_t;

static int cmp_dent(const void *a, const void *b)
{
    const dent_t *x = a, *y = b;
    return strcmp(x->name, y->name);
}

/* the entries of dir, sorted; hidden and ignored directories skipped */
static dent_t *read_dir(const char *dir, int *n, int skip_hidden_dirs)
{
    *n = 0;
    DIR *d = opendir(dir);
    if (!d) return NULL;
    int cap = 32;
    dent_t *v = xmalloc(sizeof(dent_t) * (size_t)cap);
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        int isdir = e->d_type == DT_DIR;
        if (e->d_type == DT_UNKNOWN || e->d_type == DT_LNK) {
            char *f = path_join(dir, e->d_name);
            isdir = e->d_type == DT_UNKNOWN ? dir_exists(f) : 0;
            free(f);
        }
        if (isdir && (path_ignored_dir(e->d_name) || (skip_hidden_dirs && e->d_name[0] == '.')))
            continue;
        if (*n == cap) {
            cap *= 2;
            v = xrealloc(v, sizeof(dent_t) * (size_t)cap);
        }
        v[*n].name = xstrdup(e->d_name);
        v[*n].dir = isdir;
        (*n)++;
    }
    closedir(d);
    qsort(v, (size_t)*n, sizeof(dent_t), cmp_dent);
    return v;
}

static void free_dents(dent_t *v, int n)
{
    for (int i = 0; i < n; i++) free(v[i].name);
    free(v);
}

typedef struct {
    strbuf out;
    int count, truncated;
    json_object *ignore;
    volatile int *cancel;
} ls_t;

static int ls_ignored(ls_t *l, const char *name, const char *rel)
{
    if (!l->ignore || !json_object_is_type(l->ignore, json_type_array)) return 0;
    for (size_t i = 0; i < json_object_array_length(l->ignore); i++) {
        json_object *g = json_object_array_get_idx(l->ignore, i);
        if (!json_object_is_type(g, json_type_string)) continue;
        const char *pat = json_object_get_string(g);
        if (glob_match(pat, name) || glob_match(pat, rel)) return 1;
    }
    return 0;
}

static void ls_walk(ls_t *l, const char *dir, const char *rel, int depth, int maxdepth)
{
    int n;
    dent_t *v = read_dir(dir, &n, 1);
    if (!v) {
        for (int k = 0; k < depth; k++) sb_add(&l->out, "  ");
        sb_printf(&l->out, "(cannot be read: %s)\n", strerror(errno));
        return;
    }
    for (int i = 0; i < n && !l->truncated; i++) {
        if (l->cancel && *l->cancel) break;
        char *r = *rel ? xasprintf("%s/%s", rel, v[i].name) : xstrdup(v[i].name);
        if (ls_ignored(l, v[i].name, r)) {
            free(r);
            continue;
        }
        if (l->count >= LS_MAX) {
            l->truncated = 1;
            free(r);
            break;
        }
        l->count++;
        for (int k = 0; k < depth; k++) sb_add(&l->out, "  ");
        if (v[i].dir) {
            char *sub = path_join(dir, v[i].name);
            if (depth + 1 >= maxdepth) {
                int sn;
                dent_t *sv = read_dir(sub, &sn, 1);
                free_dents(sv, sn);
                if (sv) sb_printf(&l->out, "%s/ (%d entr%s)\n", v[i].name, sn, sn == 1 ? "y" : "ies");
                else sb_printf(&l->out, "%s/ (cannot be read)\n", v[i].name);
            } else {
                sb_printf(&l->out, "%s/\n", v[i].name);
                ls_walk(l, sub, r, depth + 1, maxdepth);
            }
            free(sub);
        } else {
            sb_printf(&l->out, "%s\n", v[i].name);
        }
        free(r);
    }
    free_dents(v, n);
}

static char *sum_dir(json_object *args, tool_t *t)
{
    (void)t;
    const char *p = targ(args, K_DIR);
    return xstrdup(p ? p : ".");
}

static int t_ls(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *p = targ(args, K_DIR);
    char *abs = tool_path_access(c, p ? p : ".", 0);
    if (!abs) return -1;
    char *pp = pretty(c, abs);
    if (!dir_exists(abs)) {
        if (file_exists(abs)) tool_err(c, "%s is a file, not a directory. Use view to read it.", pp);
        else missing_file(c, abs);
        free(pp);
        free(abs);
        return -1;
    }
    int depth = (int)jint(args, "depth", 3);
    if (depth < 1) depth = 1;
    if (depth > 20) depth = 20;
    ls_t l = {.ignore = jget(args, "ignore"), .cancel = c->cancel};
    sb_init(&l.out);
    sb_printf(&l.out, "%s/\n", abs);
    ls_walk(&l, abs, "", 1, depth + 1);
    if (l.count == 0 && access(abs, R_OK | X_OK) == 0) sb_add(&l.out, "  (empty)\n");
    if (l.truncated)
        sb_printf(&l.out, "(listing stopped at %d entries; list a subdirectory or use glob to "
                          "narrow it down)\n", LS_MAX);
    sb_add(&c->out, l.out.s);
    sb_free(&l.out);
    finish_out(c);
    c->summary = xasprintf("%s (%d entries)", pp, l.count);
    free(pp);
    free(abs);
    return 0;
}

/* ======================================================================
 * glob
 * ====================================================================== */

typedef struct {
    char *path; /* relative to the base */
    long long mtime;
} gent_t;

typedef struct {
    gent_t *v;
    int n, cap;
    int visited;
    const char *pat;
    volatile int *cancel;
} glob_t_;

static void glob_walk(glob_t_ *g, const char *dir, const char *rel)
{
    int n;
    dent_t *v = read_dir(dir, &n, 0);
    if (!v) return;
    for (int i = 0; i < n; i++) {
        if (g->visited++ > GLOB_WALK_MAX || (g->cancel && *g->cancel)) break;
        char *r = *rel ? xasprintf("%s/%s", rel, v[i].name) : xstrdup(v[i].name);
        char *full = path_join(dir, v[i].name);
        if (v[i].dir) {
            /* hidden directories only when the pattern asks for them */
            if (v[i].name[0] != '.' || strstr(g->pat, "/.") || g->pat[0] == '.')
                glob_walk(g, full, r);
        } else if (glob_match(g->pat, r)) {
            struct stat st;
            long long mt = stat(full, &st) == 0 ? (long long)st.st_mtime : 0;
            if (g->n == g->cap) {
                g->cap = g->cap ? g->cap * 2 : 64;
                g->v = xrealloc(g->v, sizeof(gent_t) * (size_t)g->cap);
            }
            g->v[g->n++] = (gent_t){xstrdup(r), mt};
        }
        free(full);
        free(r);
    }
    free_dents(v, n);
}

static int cmp_gent(const void *a, const void *b)
{
    const gent_t *x = a, *y = b;
    if (x->mtime != y->mtime) return x->mtime > y->mtime ? -1 : 1;
    return strcmp(x->path, y->path);
}

static char *sum_glob(json_object *args, tool_t *t)
{
    (void)t;
    const char *p = targ(args, K_PATTERN);
    const char *d = jstr(args, "path");
    return d ? xasprintf("%s in %s", p ? p : "", d) : xstrdup(p ? p : "");
}

static int t_glob(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *pat = targ(args, K_PATTERN);
    if (str_empty(pat)) {
        tool_err(c, "Missing parameter pattern: a glob like \"**/*.c\" or \"src/*.h\".");
        return -1;
    }
    const char *d = jstr_any(args, (const char *const[]){"path", "directory", "dir", NULL});
    char *base = tool_path(c, d ? d : ".");
    char *pat2 = NULL;
    /* an absolute pattern: split off its fixed directory part */
    if (pat[0] == '/' || pat[0] == '~') {
        char *ap = tool_path(c, pat);
        char *cut = ap;
        char *firstmeta = strpbrk(ap, "*?[{");
        if (firstmeta) {
            cut = firstmeta;
            while (cut > ap && *cut != '/') cut--;
        } else {
            cut = strrchr(ap, '/');
        }
        if (cut && cut > ap) {
            *cut = 0;
            free(base);
            base = xstrdup(ap);
            pat2 = xstrdup(cut + 1);
        } else {
            pat2 = xstrdup(ap + 1);
            free(base);
            base = xstrdup("/");
        }
        free(ap);
        pat = pat2;
    } else if (str_starts(pat, "./")) {
        pat += 2;
    }
    {
        char *why = NULL;
        if (access_check(c->agent, base, 0, &why) < 0) {
            tool_err(c, "%s", why);
            free(why);
            free(base);
            free(pat2);
            return -1;
        }
    }
    if (!dir_exists(base)) {
        missing_file(c, base);
        free(base);
        free(pat2);
        return -1;
    }
    glob_t_ g = {.pat = pat, .cancel = c->cancel};
    glob_walk(&g, base, "");
    if (g.n) qsort(g.v, (size_t)g.n, sizeof(gent_t), cmp_gent);
    if (!g.n) {
        tool_out(c, "No files match %s.", pat);
    } else {
        for (int i = 0; i < g.n && i < GLOB_MAX; i++) {
            char *full = path_join(base, g.v[i].path);
            char *rel = path_relative(c->cwd, full);
            sb_printf(&c->out, "%s\n", rel);
            free(rel);
            free(full);
        }
        if (g.n > GLOB_MAX)
            sb_printf(&c->out, "(%d more files not shown; use a more specific pattern or path)\n",
                      g.n - GLOB_MAX);
    }
    if (g.visited > GLOB_WALK_MAX)
        sb_add(&c->out, "(the search stopped early in a very large tree; give a narrower path)\n");
    finish_out(c);
    c->summary = xasprintf("%s: %d file%s", pat, g.n, g.n == 1 ? "" : "s");
    for (int i = 0; i < g.n; i++) free(g.v[i].path);
    free(g.v);
    free(base);
    free(pat2);
    return 0;
}

/* ======================================================================
 * grep
 * ====================================================================== */

typedef struct {
    strbuf out;
    char *cur_file;
    int matches, files, truncated;
    const char *cwd;
} gout_t;

static void gout_line(gout_t *o, const char *file, int ln, char sep, const char *text, size_t n)
{
    if (sep == ':') {
        if (o->matches >= GREP_MAX) {
            o->truncated = 1;
            return;
        }
        o->matches++;
    } else if (o->matches >= GREP_MAX) {
        return;
    }
    if (!o->cur_file || strcmp(o->cur_file, file)) {
        free(o->cur_file);
        o->cur_file = xstrdup(file);
        char *rel = path_relative(o->cwd, file);
        sb_printf(&o->out, "%s%s:\n", o->out.len ? "\n" : "", rel);
        free(rel);
        o->files++;
    }
    if (n > 400) n = 400;
    sb_printf(&o->out, "  %d%c %.*s\n", ln, sep, (int)n, text);
}

/* parse "file\0" "12:text" / "12-text" (rg --null ends the file name with
 * a NUL, so any file name is safe) */
static int parse_rg_line(const char *l, size_t n, char **file, int *ln, char *sep,
                         const char **text)
{
    const char *z = memchr(l, 0, n);
    if (!z) return 0;
    const char *q = z + 1;
    if (!isdigit((unsigned char)*q)) return 0;
    *ln = atoi(q);
    while (isdigit((unsigned char)*q)) q++;
    if (*q != ':' && *q != '-') return 0;
    *sep = *q;
    *file = xstrndup(l, (size_t)(z - l));
    *text = q + 1;
    return 1;
}

static void raw_out(void *ud, const char *s, size_t n)
{
    strbuf *b = ud;
    if (b->len < (8u << 20)) sb_addn(b, s, n);
}

static int grep_rg(toolctx_t *c, gout_t *o, const char *pat, const char *base, const char *include,
                   int literal, int icase, int ctx, char **err)
{
    const char *argv[24];
    int k = 0;
    char ctxs[16];
    argv[k++] = "rg";
    argv[k++] = "--no-heading";
    argv[k++] = "--no-messages"; /* an unreadable directory must not hide the matches */
    argv[k++] = "-n";
    argv[k++] = "--color";
    argv[k++] = "never";
    argv[k++] = "-H";
    argv[k++] = "--null";
    argv[k++] = "--max-columns";
    argv[k++] = "400";
    argv[k++] = "--sort";
    argv[k++] = "path";
    if (literal) argv[k++] = "-F";
    if (icase) argv[k++] = "-i";
    if (include && *include) {
        argv[k++] = "-g";
        argv[k++] = include;
    }
    if (ctx > 0) {
        snprintf(ctxs, sizeof(ctxs), "%d", ctx);
        argv[k++] = "-C";
        argv[k++] = ctxs;
    }
    argv[k++] = "-e";
    argv[k++] = pat;
    argv[k++] = "--";
    argv[k++] = base;
    argv[k] = NULL;
    proc_result r;
    strbuf rawb;
    sb_init(&rawb);
    strbuf *raw = &rawb;
    if (proc_run(argv, c->cwd, NULL, 120000, 8 << 20, c->cancel, raw_out, raw, &r) < 0) {
        sb_free(raw);
        *err = xstrdup(r.out ? r.out : "cannot run rg");
        proc_result_free(&r);
        return -1;
    }
    if (r.status >= 2 && !r.len) {
        *err = xstrdup("rg failed");
        proc_result_free(&r);
        sb_free(raw);
        return -1;
    }
    if (r.status == 2 && !strchr(r.out, '\n')) {
        *err = xstrdup(r.out);
        proc_result_free(&r);
        sb_free(raw);
        return -1;
    }
    /* the raw output: u8_sanitize in proc_run drops the NULs, so the
     * captured text is useless here; read it through on_out instead */
    const char *p = raw->s ? raw->s : "";
    const char *pe = p + raw->len;
    while (p < pe && !o->truncated) {
        const char *nl = memchr(p, '\n', (size_t)(pe - p));
        size_t n = nl ? (size_t)(nl - p) : (size_t)(pe - p);
        char *line = xstrndup(p, n);
        char *file;
        int ln;
        char sep;
        const char *text;
        if (!strcmp(line, "--")) {
            if (o->matches < GREP_MAX && o->out.len) sb_add(&o->out, "  --\n");
        } else if (parse_rg_line(line, n, &file, &ln, &sep, &text)) {
            char *clean = u8_sanitize(text, strlen(text));
            char *abs = path_resolve(c->cwd, file);
            gout_line(o, abs, ln, sep, clean, strlen(clean));
            free(clean);
            free(abs);
            free(file);
        } else if (r.status == 2 && str_starts(line, "rg:")) {
            /* a regex error comes as "rg: regex parse error: ..." */
            if (!o->matches) {
                *err = xstrdup(r.out);
                free(line);
                proc_result_free(&r);
                sb_free(raw);
                return -1;
            }
        }
        free(line);
        if (!nl) break;
        p = nl + 1;
    }
    proc_result_free(&r);
    sb_free(raw);
    return 0;
}

typedef struct {
    gout_t *o;
    regex_t re;
    const char *lit;
    int literal, icase, ctx;
    const char *include;
    const char *base;
    volatile int *cancel;
    int visited;
    agent_t *agent; /* for the access check of symbolic links */
} gwalk_t;

static int line_hit(gwalk_t *g, const char *line)
{
    if (g->literal) return (g->icase ? strcasestr(line, g->lit) : strstr(line, g->lit)) != NULL;
    return regexec(&g->re, line, 0, NULL, 0) == 0;
}

static void grep_file(gwalk_t *g, const char *path)
{
    /* a link may point outside what the agent may read */
    struct stat lst;
    if (lstat(path, &lst) == 0 && S_ISLNK(lst.st_mode)) {
        char *why = NULL;
        int no = access_check(g->agent, path, 0, &why) < 0;
        free(why);
        if (no) return;
    }
    size_t len;
    char *data = tool_read(path, &len);
    if (!data) return;
    if (is_binary(data, len)) {
        free(data);
        return;
    }
    int n;
    tline_t *tl = text_lines(data, &n);
    int last_shown = 0;
    for (int i = 0; i < n && !g->o->truncated; i++) {
        char *line = xstrndup(tl[i].s, tl[i].n);
        int hit = line_hit(g, line);
        free(line);
        if (!hit) continue;
        int a = i - g->ctx < 0 ? 0 : i - g->ctx;
        if (a < last_shown) a = last_shown;
        if (g->ctx && last_shown && a > last_shown && g->o->cur_file && !strcmp(g->o->cur_file, path))
            sb_add(&g->o->out, "  --\n");
        for (int j = a; j < i; j++) gout_line(g->o, path, j + 1, '-', tl[j].s, tl[j].n);
        gout_line(g->o, path, i + 1, ':', tl[i].s, tl[i].n);
        int e = i + g->ctx;
        for (int j = i + 1; j <= e && j < n; j++) {
            char *l2 = xstrndup(tl[j].s, tl[j].n);
            int h2 = line_hit(g, l2);
            free(l2);
            if (h2) {
                e = j + g->ctx;
                gout_line(g->o, path, j + 1, ':', tl[j].s, tl[j].n);
            } else {
                gout_line(g->o, path, j + 1, '-', tl[j].s, tl[j].n);
            }
            i = j;
        }
        last_shown = i + 1;
    }
    free(tl);
    free(data);
}

static void grep_walk(gwalk_t *g, const char *dir)
{
    int n;
    dent_t *v = read_dir(dir, &n, 1);
    if (!v) return;
    for (int i = 0; i < n && !g->o->truncated; i++) {
        if (g->visited++ > GLOB_WALK_MAX || (g->cancel && *g->cancel)) break;
        char *full = path_join(dir, v[i].name);
        if (v[i].dir) {
            grep_walk(g, full);
        } else if (v[i].name[0] != '.') {
            char *rel = path_relative(g->base, full);
            if (!g->include || !*g->include || glob_match(g->include, rel)) grep_file(g, full);
            free(rel);
        }
        free(full);
    }
    free_dents(v, n);
}

static char *sum_grep(json_object *args, tool_t *t)
{
    (void)t;
    const char *p = targ(args, K_PATTERN);
    const char *d = jstr(args, "path");
    const char *inc = jstr(args, "include");
    strbuf b;
    sb_init(&b);
    sb_add(&b, p ? p : "");
    if (d) sb_printf(&b, " in %s", d);
    if (inc) sb_printf(&b, " (%s)", inc);
    return sb_steal(&b);
}

static int t_grep(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *pat = targ(args, (const char *const[]){"pattern", "regex", "query", "search", NULL});
    if (str_empty(pat)) {
        tool_err(c, "Missing parameter pattern: the regular expression to search for.");
        return -1;
    }
    const char *d = jstr_any(args, (const char *const[]){"path", "directory", "dir", NULL});
    const char *include = targ(args, (const char *const[]){"include", "file_pattern", "glob", NULL});
    (void)K_INCLUDE;
    int literal = jbool(args, "literal_text", jbool(args, "literal", jbool(args, "fixed_strings", 0)));
    int icase = jbool(args, "ignore_case", jbool(args, "case_insensitive", jbool(args, "-i", 0)));
    int ctx = (int)jint(args, "context", jint(args, "context_lines", jint(args, "-C", 0)));
    if (ctx < 0) ctx = 0;
    if (ctx > 10) ctx = 10;
    char *base = tool_path_access(c, d ? d : ".", 0);
    if (!base) return -1;
    if (!file_exists(base)) {
        missing_file(c, base);
        free(base);
        return -1;
    }
    gout_t o = {.cwd = c->cwd};
    sb_init(&o.out);
    char *err = NULL;
    int used_rg = 0;
    if (have_prog("rg")) {
        if (grep_rg(c, &o, pat, base, include, literal, icase, ctx, &err) < 0) {
            str_trim(err);
            tool_err(c, "grep failed: %s%s", err,
                     literal ? "" : "\n(If the pattern is plain text, set literal_text to true.)");
            free(err);
            sb_free(&o.out);
            free(o.cur_file);
            free(base);
            return -1;
        }
        used_rg = 1;
    }
    if (!used_rg) {
        gwalk_t g = {.o = &o, .lit = pat, .literal = literal, .icase = icase, .ctx = ctx,
                     .include = include, .base = dir_exists(base) ? base : c->cwd, .cancel = c->cancel,
                     .agent = c->agent};
        if (!literal) {
            int rc = regcomp(&g.re, pat, REG_EXTENDED | REG_NOSUB | (icase ? REG_ICASE : 0));
            if (rc) {
                char eb[256];
                regerror(rc, &g.re, eb, sizeof(eb));
                tool_err(c, "Invalid regular expression: %s. (If the pattern is plain text, set "
                            "literal_text to true.)", eb);
                sb_free(&o.out);
                free(base);
                return -1;
            }
        }
        if (dir_exists(base)) grep_walk(&g, base);
        else grep_file(&g, base);
        if (!literal) regfree(&g.re);
    }
    if (!o.matches) {
        tool_out(c, "No matches found for %s. (Hidden files, build directories and files .gitignore names are not "
                    "searched; use grep in bash for those.)", pat);
    } else {
        sb_add(&c->out, o.out.s);
        if (o.truncated)
            sb_printf(&c->out, "\n(showing the first %d matches; narrow the search with path or "
                               "include)\n", GREP_MAX);
    }
    finish_out(c);
    c->summary = xasprintf("%s: %d match%s in %d file%s", pat, o.matches,
                           o.matches == 1 ? "" : "es", o.files, o.files == 1 ? "" : "s");
    sb_free(&o.out);
    free(o.cur_file);
    free(base);
    return 0;
}

/* ======================================================================
 * registration
 * ====================================================================== */

void tools_fs_register(void)
{
    tools_register(tool_new(
        "view",
        "Read a text file. Returns lines numbered like `cat -n` (number, tab, text); the number and "
        "tab are NOT part of the file. Reads up to 2000 lines from offset; for longer files call it "
        "again with a later offset. Images (PNG, JPEG, GIF, WebP) are shown to you. You must view a "
        "file before you edit or overwrite it.",
        "{\"type\":\"object\",\"properties\":{"
        "\"file_path\":{\"type\":\"string\",\"description\":\"Path of the file, absolute or relative "
        "to the working directory\"},"
        "\"offset\":{\"type\":\"integer\",\"description\":\"Line number to start at (1-based, "
        "default 1)\"},"
        "\"limit\":{\"type\":\"integer\",\"description\":\"Number of lines to read (default 2000)\"}"
        "},\"required\":[\"file_path\"]}",
        T_READONLY, t_view, sum_path));

    tools_register(tool_new(
        "write",
        "Create a file or replace its whole content. Parent directories are created. To change part "
        "of an existing file use edit instead. An existing file must be viewed first.",
        "{\"type\":\"object\",\"properties\":{"
        "\"file_path\":{\"type\":\"string\",\"description\":\"Path of the file to write\"},"
        "\"content\":{\"type\":\"string\",\"description\":\"The complete new content of the file\"}"
        "},\"required\":[\"file_path\",\"content\"]}",
        0, t_write, sum_path));

    tools_register(tool_new(
        "edit",
        "Replace text in a file: old_string must match the file exactly (including indentation) and "
        "occur only once, unless replace_all is true. Copy old_string from the output of view "
        "without the line number prefix, and include enough surrounding lines to make it unique. "
        "With an empty old_string a new file is created with new_string as its content. View the "
        "file before editing it.",
        "{\"type\":\"object\",\"properties\":{"
        "\"file_path\":{\"type\":\"string\",\"description\":\"Path of the file to change\"},"
        "\"old_string\":{\"type\":\"string\",\"description\":\"The exact text to replace\"},"
        "\"new_string\":{\"type\":\"string\",\"description\":\"The text to put in its place\"},"
        "\"replace_all\":{\"type\":\"boolean\",\"description\":\"Replace every occurrence (default "
        "false)\"}"
        "},\"required\":[\"file_path\",\"old_string\",\"new_string\"]}",
        0, t_edit, sum_path));

    tools_register(tool_new(
        "multiedit",
        "Make several edits to one file in a single step. Each edit works like the edit tool and "
        "applies to the result of the previous one; if any edit fails, none is applied. Prefer this "
        "over several edit calls on the same file.",
        "{\"type\":\"object\",\"properties\":{"
        "\"file_path\":{\"type\":\"string\",\"description\":\"Path of the file to change\"},"
        "\"edits\":{\"type\":\"array\",\"description\":\"Edits, applied in order\",\"items\":{"
        "\"type\":\"object\",\"properties\":{"
        "\"old_string\":{\"type\":\"string\",\"description\":\"The exact text to replace\"},"
        "\"new_string\":{\"type\":\"string\",\"description\":\"The text to put in its place\"},"
        "\"replace_all\":{\"type\":\"boolean\",\"description\":\"Replace every occurrence\"}},"
        "\"required\":[\"old_string\",\"new_string\"]}}"
        "},\"required\":[\"file_path\",\"edits\"]}",
        0, t_multiedit, sum_path));

    tools_register(tool_new(
        "ls",
        "List a directory as a tree (directories end with /). Hidden directories and build or "
        "dependency directories (.git, node_modules, ...) are skipped.",
        "{\"type\":\"object\",\"properties\":{"
        "\"path\":{\"type\":\"string\",\"description\":\"Directory to list (default: the working "
        "directory)\"},"
        "\"ignore\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Glob "
        "patterns of names to leave out\"},"
        "\"depth\":{\"type\":\"integer\",\"description\":\"How many levels deep to list (default "
        "3)\"}"
        "}}",
        T_READONLY, t_ls, sum_dir));

    tools_register(tool_new(
        "glob",
        "Find files by name pattern, newest first. Patterns: `*` and `?` within a name, `**` for "
        "any number of directories, `{a,b}` for alternatives. A pattern without / matches file "
        "names at any depth: \"*.c\", \"src/**/*.h\", \"**/test_*.py\".",
        "{\"type\":\"object\",\"properties\":{"
        "\"pattern\":{\"type\":\"string\",\"description\":\"The glob pattern\"},"
        "\"path\":{\"type\":\"string\",\"description\":\"Directory to search in (default: the "
        "working directory)\"}"
        "},\"required\":[\"pattern\"]}",
        T_READONLY, t_glob, sum_glob));

    tools_register(tool_new(
        "grep",
        "Search file contents with a regular expression (ripgrep syntax). Returns matching lines "
        "with line numbers, grouped by file. Hidden files and those in .gitignore are skipped. Use include to limit the files (\"*.c\", "
        "\"*.{ts,tsx}\") and literal_text for plain text that contains characters like ( [ . *.",
        "{\"type\":\"object\",\"properties\":{"
        "\"pattern\":{\"type\":\"string\",\"description\":\"Regular expression to search for\"},"
        "\"path\":{\"type\":\"string\",\"description\":\"File or directory to search (default: the "
        "working directory)\"},"
        "\"include\":{\"type\":\"string\",\"description\":\"Glob of files to search\"},"
        "\"literal_text\":{\"type\":\"boolean\",\"description\":\"Treat pattern as plain text "
        "(default false)\"},"
        "\"ignore_case\":{\"type\":\"boolean\",\"description\":\"Case-insensitive search (default "
        "false)\"},"
        "\"context\":{\"type\":\"integer\",\"description\":\"Lines of context around each match "
        "(default 0)\"}"
        "},\"required\":[\"pattern\"]}",
        T_READONLY, t_grep, sum_grep));
}
