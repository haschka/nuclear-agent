/* diff.c - line diffs (Myers' O(ND) algorithm) as unified diff text */
#define _GNU_SOURCE
#include "diff.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

/* above these the diff is a whole replacement of the changed middle */
#define DIFF_MAX_LINES 20000
#define DIFF_MAX_D 3000

typedef struct {
    const char *s;
    size_t n;
    int eol; /* ends with a newline */
} dline_t;

enum { OP_EQ = 0, OP_DEL, OP_INS };

typedef struct {
    int op;
    int ai, bi; /* line index in a / b (for an insertion ai is where it goes) */
} dop_t;

static dline_t *split_lines(const char *t, int *n)
{
    int cap = 64, k = 0;
    dline_t *v = xmalloc(sizeof(*v) * (size_t)cap);
    const char *p = t ? t : "";
    while (*p) {
        const char *nl = strchr(p, '\n');
        if (k == cap) {
            cap *= 2;
            v = xrealloc(v, sizeof(*v) * (size_t)cap);
        }
        v[k].s = p;
        v[k].n = nl ? (size_t)(nl - p) : strlen(p);
        v[k].eol = nl != NULL;
        k++;
        if (!nl) break;
        p = nl + 1;
    }
    *n = k;
    return v;
}

static int line_eq(const dline_t *x, const dline_t *y)
{
    return x->n == y->n && x->eol == y->eol && !memcmp(x->s, y->s, x->n);
}

typedef struct {
    dop_t *v;
    int n, cap;
} ops_t;

static void ops_push(ops_t *o, int op, int ai, int bi)
{
    if (o->n == o->cap) {
        o->cap = o->cap ? o->cap * 2 : 256;
        o->v = xrealloc(o->v, sizeof(dop_t) * (size_t)o->cap);
    }
    o->v[o->n++] = (dop_t){op, ai, bi};
}

/* Myers on a[0..N) and b[0..M) (already without the common prefix and
 * suffix, offsets ao/bo into the full arrays); appends the edit script to
 * o. Returns 0, or -1 when D grew too large (nothing appended). */
static int myers(const dline_t *a, int N, const dline_t *b, int M, int ao, int bo, ops_t *o)
{
    int MAX = N + M;
    if (MAX == 0) return 0;
    int lim = MAX < DIFF_MAX_D ? MAX : DIFF_MAX_D;
    /* trace[d] holds V[-d..d] after step d */
    int **trace = xcalloc((size_t)lim + 1, sizeof(int *));
    int *V = xcalloc((size_t)(2 * MAX + 3), sizeof(int));
    int off = MAX + 1;
    int found = -1;
    for (int d = 0; d <= lim && found < 0; d++) {
        for (int k = -d; k <= d; k += 2) {
            int x;
            if (k == -d || (k != d && V[off + k - 1] < V[off + k + 1])) x = V[off + k + 1];
            else x = V[off + k - 1] + 1;
            int y = x - k;
            while (x < N && y < M && line_eq(&a[x], &b[y])) x++, y++;
            V[off + k] = x;
            if (x >= N && y >= M) {
                found = d;
                break;
            }
        }
        trace[d] = xmalloc(sizeof(int) * (size_t)(2 * d + 1));
        for (int k = -d; k <= d; k++) trace[d][k + d] = V[off + k];
    }
    if (found < 0) {
        for (int d = 0; d <= lim; d++) free(trace[d]);
        free(trace);
        free(V);
        return -1;
    }
    /* backtrack, collecting the script in reverse */
    ops_t rev = {0};
    int x = N, y = M;
    for (int d = found; d > 0; d--) {
        /* trace[d - 1] is indexed by k + (d - 1); k +- 1 chosen by the
         * forward rule is always inside [-(d-1), d-1] */
        int *pv = trace[d - 1];
        int k = x - y;
        int down = k == -d || (k != d && pv[(k - 1) + (d - 1)] < pv[(k + 1) + (d - 1)]);
        int pk = down ? k + 1 : k - 1;
        int px = pv[pk + (d - 1)];
        int py = px - pk;
        /* the snake of step d starts right after the edit */
        int sx = down ? px : px + 1, sy = down ? py + 1 : py;
        while (x > sx && y > sy) {
            x--, y--;
            ops_push(&rev, OP_EQ, ao + x, bo + y);
        }
        if (down) ops_push(&rev, OP_INS, ao + px, bo + py);
        else ops_push(&rev, OP_DEL, ao + px, bo + py);
        x = px;
        y = py;
    }
    while (x > 0 && y > 0) {
        x--, y--;
        ops_push(&rev, OP_EQ, ao + x, bo + y);
    }
    for (int i = rev.n - 1; i >= 0; i--) ops_push(o, rev.v[i].op, rev.v[i].ai, rev.v[i].bi);
    free(rev.v);
    for (int d = 0; d <= found; d++) free(trace[d]);
    free(trace);
    free(V);
    return 0;
}

static void put_line(strbuf *b, char pfx, const dline_t *l)
{
    sb_addc(b, pfx);
    sb_addn(b, l->s, l->n);
    sb_addc(b, '\n');
    if (!l->eol) sb_add(b, "\\ No newline at end of file\n");
}

char *diff_unified(const char *a, const char *b, const char *label_a, const char *label_b,
                   int ctx, int *added, int *removed)
{
    int na, nb;
    dline_t *la = split_lines(a, &na), *lb = split_lines(b, &nb);
    if (added) *added = 0;
    if (removed) *removed = 0;
    if (ctx < 0) ctx = 0;
    /* common prefix and suffix */
    int pre = 0;
    while (pre < na && pre < nb && line_eq(&la[pre], &lb[pre])) pre++;
    int suf = 0;
    while (suf < na - pre && suf < nb - pre && line_eq(&la[na - 1 - suf], &lb[nb - 1 - suf])) suf++;
    if (pre == na && pre == nb) {
        free(la);
        free(lb);
        return xstrdup("");
    }
    ops_t o = {0};
    for (int i = 0; i < pre; i++) ops_push(&o, OP_EQ, i, i);
    int ma = na - pre - suf, mb = nb - pre - suf;
    int big = ma > DIFF_MAX_LINES || mb > DIFF_MAX_LINES;
    if (big || myers(la + pre, ma, lb + pre, mb, pre, pre, &o) < 0) {
        for (int i = 0; i < ma; i++) ops_push(&o, OP_DEL, pre + i, pre);
        for (int i = 0; i < mb; i++) ops_push(&o, OP_INS, pre + ma, pre + i);
    }
    for (int i = 0; i < suf; i++) ops_push(&o, OP_EQ, na - suf + i, nb - suf + i);

    strbuf out;
    sb_init(&out);
    sb_printf(&out, "--- %s\n+++ %s\n", label_a ? label_a : "a", label_b ? label_b : "b");
    int nadd = 0, ndel = 0;
    int i = 0;
    while (i < o.n) {
        int c = i;
        while (c < o.n && o.v[c].op == OP_EQ) c++;
        if (c >= o.n) break;
        int s = c - ctx < i ? i : c - ctx;
        /* extend over changes separated by at most 2 * ctx equal lines */
        int e = c;
        for (;;) {
            while (e + 1 < o.n && o.v[e + 1].op != OP_EQ) e++;
            int nx = e + 1;
            while (nx < o.n && o.v[nx].op == OP_EQ) nx++;
            if (nx < o.n && nx - (e + 1) <= 2 * ctx) e = nx;
            else break;
        }
        int end = e + 1 + ctx > o.n ? o.n : e + 1 + ctx;
        int ac = 0, bc = 0;
        for (int k = s; k < end; k++) {
            if (o.v[k].op != OP_INS) ac++;
            if (o.v[k].op != OP_DEL) bc++;
        }
        int as = o.v[s].ai, bs = o.v[s].bi;
        sb_printf(&out, "@@ -%d,%d +%d,%d @@\n", ac ? as + 1 : as, ac, bc ? bs + 1 : bs, bc);
        for (int k = s; k < end; k++) {
            const dop_t *d = &o.v[k];
            if (d->op == OP_EQ) put_line(&out, ' ', &la[d->ai]);
            else if (d->op == OP_DEL) {
                put_line(&out, '-', &la[d->ai]);
                ndel++;
            } else {
                put_line(&out, '+', &lb[d->bi]);
                nadd++;
            }
        }
        i = end;
    }
    free(o.v);
    free(la);
    free(lb);
    if (added) *added = nadd;
    if (removed) *removed = ndel;
    return sb_steal(&out);
}
