/* lsp.c - Language Server Protocol client and the lsp_* tools
 *
 * One process per (server, project root), started lazily by the thread
 * that first needs it. Messages are JSON-RPC with Content-Length framing
 * over the server's stdin/stdout; a reader thread per server collects
 * responses and diagnostics and answers the few requests servers make.
 *
 * Locking: one mutex (L) guards every server's tables; a condition
 * variable (CV) is broadcast whenever a response or diagnostics arrive.
 * Writes to a server have their own mutex and are never done while L is
 * held (a server that blocks on its stdout while we block on its stdin
 * would otherwise deadlock with the reader thread).
 *
 * Positions: LSP counts characters in UTF-16 code units; everything here
 * converts to and from byte offsets of the UTF-8 text. */
#define _GNU_SOURCE
#include "lsp.h"

#include "access.h"

#include "agent.h"
#include "conf.h"
#include "diff.h"
#include "tools.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define REQ_TIMEOUT_MS 20000
#define INIT_TIMEOUT_MS 60000

/* ======================================================================
 * server definitions
 * ====================================================================== */

typedef struct {
    char *name, *command;
    strlist args, exts, markers;
    json_object *init_options; /* a reference of its own */
} ldef_t;

/* the definitions in use: replaced as a whole by lsp_reconfigure (read
 * without a lock, so a set is never changed or freed once published:
 * servers and running tools may still point into an old one) */
typedef struct {
    ldef_t *v;
    int n;
} defset_t;

static defset_t *DS;

static defset_t *cur_defs(void) { return __atomic_load_n(&DS, __ATOMIC_ACQUIRE); }

static const struct {
    const char *name;
    const char *argv[3];
    const char *exts, *markers;
} autos[] = {
    {"clangd", {"clangd", NULL}, "c h cc cpp cxx c++ hpp hh hxx h++ ipp m mm",
     "compile_commands.json compile_flags.txt .clangd .git Makefile"},
    {"pylsp", {"pylsp", NULL}, "py pyi", "pyproject.toml setup.py setup.cfg .git"},
    {"pyright", {"pyright-langserver", "--stdio"}, "py pyi", "pyproject.toml setup.py setup.cfg .git"},
    {"basedpyright", {"basedpyright-langserver", "--stdio"}, "py pyi",
     "pyproject.toml setup.py setup.cfg .git"},
    {"rust-analyzer", {"rust-analyzer", NULL}, "rs", "Cargo.toml"},
    {"gopls", {"gopls", NULL}, "go", "go.mod go.work .git"},
    {"typescript-language-server", {"typescript-language-server", "--stdio"},
     "ts tsx js jsx mjs cjs mts cts", "package.json tsconfig.json jsconfig.json .git"},
    {"lua-language-server", {"lua-language-server", NULL}, "lua", ".luarc.json .git"},
    {"bash-language-server", {"bash-language-server", "start"}, "sh bash", ".git"},
    {"zls", {"zls", NULL}, "zig", "build.zig .git"},
};

static void split_words(strlist *l, const char *s)
{
    char *d = xstrdup(s);
    for (char *save = NULL, *w = strtok_r(d, " ", &save); w; w = strtok_r(NULL, " ", &save))
        sl_push(l, w);
    free(d);
}

static ldef_t *def_for_ext(defset_t *ds, const char *ext)
{
    for (int i = 0; ds && i < ds->n; i++)
        for (size_t k = 0; k < ds->v[i].exts.n; k++)
            if (str_ieq(ds->v[i].exts.v[k], ext)) return &ds->v[i];
    return NULL;
}

static ldef_t *def_add(defset_t *ds, const char *name, const char *command)
{
    ds->v = xrealloc(ds->v, sizeof(ldef_t) * (size_t)(ds->n + 1));
    ldef_t *d = &ds->v[ds->n++];
    memset(d, 0, sizeof(*d));
    d->name = xstrdup(name);
    d->command = xstrdup(command);
    sl_init(&d->args);
    sl_init(&d->exts);
    sl_init(&d->markers);
    return d;
}

static pthread_once_t init_once = PTHREAD_ONCE_INIT;

/* the definitions from the configuration (read on the UI thread) */
static defset_t *build_defs(void)
{
    defset_t *ds = xcalloc(1, sizeof(*ds));
    /* every configured name, disabled ones too: a built-in server of that
     * name is replaced (or switched off) by it */
    strlist named;
    sl_init(&named);
    for (int i = 0; i < CF.nlsps; i++) {
        lsp_conf_t *c = &CF.lsps[i];
        if (c->removed) continue;
        sl_push(&named, c->name ? c->name : "");
        if (c->disabled || !c->command || !*c->command) continue;
        ldef_t *d = def_add(ds, c->name ? c->name : c->command, c->command);
        for (size_t k = 0; k < c->args.n; k++) sl_push(&d->args, c->args.v[k]);
        for (size_t k = 0; k < c->filetypes.n; k++) {
            const char *e = c->filetypes.v[k];
            sl_push(&d->exts, e[0] == '.' ? e + 1 : e);
        }
        for (size_t k = 0; k < c->root_markers.n; k++) sl_push(&d->markers, c->root_markers.v[k]);
        if (!d->markers.n) sl_push(&d->markers, ".git");
        d->init_options = c->init_options ? json_object_get(c->init_options) : NULL;
    }
    if (CF.lsp_auto) {
        for (size_t i = 0; i < ARRAY_LEN(autos); i++) {
            if (sl_has(&named, autos[i].name)) continue;
            strlist ex;
            sl_init(&ex);
            split_words(&ex, autos[i].exts);
            /* a server for these files already: configured, or an earlier
             * alternative (pylsp before pyright) */
            int taken = ex.n && def_for_ext(ds, ex.v[0]);
            if (taken || !have_prog(autos[i].argv[0])) {
                sl_free(&ex);
                continue;
            }
            ldef_t *d = def_add(ds, autos[i].name, autos[i].argv[0]);
            for (int k = 1; k < 3 && autos[i].argv[k]; k++) sl_push(&d->args, autos[i].argv[k]);
            d->exts = ex;
            split_words(&d->markers, autos[i].markers);
        }
    }
    sl_free(&named);
    return ds;
}

static void do_init(void) { __atomic_store_n(&DS, build_defs(), __ATOMIC_RELEASE); }

void lsp_init(void) { pthread_once(&init_once, do_init); }

static const char *path_ext(const char *path)
{
    const char *b = path_base(path);
    const char *dot = strrchr(b, '.');
    return dot && dot != b ? dot + 1 : NULL;
}

static ldef_t *def_for_path(const char *path)
{
    lsp_init();
    const char *e = path_ext(path);
    return e ? def_for_ext(cur_defs(), e) : NULL;
}

static const char *language_id(const char *path)
{
    static const struct { const char *ext, *id; } m[] = {
        {"c", "c"}, {"h", "c"}, {"cc", "cpp"}, {"cpp", "cpp"}, {"cxx", "cpp"}, {"c++", "cpp"},
        {"hpp", "cpp"}, {"hh", "cpp"}, {"hxx", "cpp"}, {"h++", "cpp"}, {"ipp", "cpp"},
        {"m", "objective-c"}, {"mm", "objective-cpp"}, {"py", "python"}, {"pyi", "python"},
        {"rs", "rust"}, {"go", "go"}, {"ts", "typescript"}, {"mts", "typescript"},
        {"cts", "typescript"}, {"tsx", "typescriptreact"}, {"js", "javascript"},
        {"mjs", "javascript"}, {"cjs", "javascript"}, {"jsx", "javascriptreact"},
        {"lua", "lua"}, {"sh", "shellscript"}, {"bash", "shellscript"}, {"zig", "zig"},
    };
    const char *e = path_ext(path);
    for (size_t i = 0; e && i < ARRAY_LEN(m); i++)
        if (str_ieq(m[i].ext, e)) return m[i].id;
    return "plaintext";
}

/* nearest ancestor with a marker; inside the project not above it */
static char *find_root(const ldef_t *d, const char *path)
{
    const char *cwd = A.cwd;
    size_t cl = cwd ? strlen(cwd) : 0;
    int inside = cwd && !strncmp(path, cwd, cl) && (path[cl] == '/' || (cl == 1 && cwd[0] == '/'));
    char *dir = xstrdup(path);
    char *sl = strrchr(dir, '/');
    if (sl) *(sl == dir ? sl + 1 : sl) = 0;
    char *fallback = inside ? xstrdup(cwd) : xstrdup(dir);
    for (;;) {
        for (size_t i = 0; i < d->markers.n; i++) {
            char *f = path_join(dir, d->markers.v[i]);
            int ok = file_exists(f);
            free(f);
            if (ok) {
                free(fallback);
                return dir;
            }
        }
        if (inside && !strcmp(dir, cwd)) break;
        if (!strcmp(dir, "/")) break;
        sl = strrchr(dir, '/');
        if (!sl) break;
        *(sl == dir ? sl + 1 : sl) = 0;
    }
    free(dir);
    return fallback;
}

/* ======================================================================
 * URIs and positions
 * ====================================================================== */

static char *uri_from_path(const char *p)
{
    strbuf b;
    sb_init(&b);
    sb_add(&b, "file://");
    for (const unsigned char *s = (const unsigned char *)p; *s; s++) {
        if (isalnum(*s) || strchr("-._~/", *s)) sb_addc(&b, (char)*s);
        else sb_printf(&b, "%%%02X", *s);
    }
    return sb_steal(&b);
}

static char *path_from_uri(const char *u)
{
    if (!u) return xstrdup("");
    if (str_starts(u, "file://")) u += 7;
    strbuf b;
    sb_init(&b);
    for (const char *s = u; *s; s++) {
        if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char h[3] = {s[1], s[2], 0};
            sb_addc(&b, (char)strtol(h, NULL, 16));
            s += 2;
        } else {
            sb_addc(&b, *s);
        }
    }
    return sb_steal(&b);
}

static size_t u8_clen(unsigned char c)
{
    return c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
}

/* byte offset in line[0..n) of UTF-16 character ch */
static size_t u16_to_byte(const char *s, size_t n, long ch)
{
    size_t i = 0;
    long u = 0;
    while (i < n && u < ch) {
        size_t l = u8_clen((unsigned char)s[i]);
        if (i + l > n) l = n - i;
        u += l == 4 ? 2 : 1;
        i += l;
    }
    return i;
}

/* UTF-16 characters in s[0..b) */
static long byte_to_u16(const char *s, size_t b)
{
    size_t i = 0;
    long u = 0;
    while (i < b) {
        size_t l = u8_clen((unsigned char)s[i]);
        u += l == 4 ? 2 : 1;
        i += l;
    }
    return u;
}

/* the start of line (0-based) in text and its length without newline;
 * NULL if there is no such line */
static const char *line_at(const char *text, size_t len, long line, size_t *ll)
{
    size_t i = 0;
    for (long l = 0; l < line; l++) {
        const char *nl = memchr(text + i, '\n', len - i);
        if (!nl) return NULL;
        i = (size_t)(nl - text) + 1;
    }
    if (i > len) return NULL;
    const char *nl = memchr(text + i, '\n', len - i);
    *ll = nl ? (size_t)(nl - (text + i)) : len - i;
    return text + i;
}

static size_t pos_to_off(const char *text, size_t len, long line, long ch)
{
    size_t ll;
    const char *l = line_at(text, len, line, &ll);
    if (!l) return len;
    return (size_t)(l - text) + u16_to_byte(l, ll, ch);
}

/* files read while formatting one answer */
typedef struct {
    char *path[16], *text[16];
    size_t len[16];
    int n;
} linecache;

static const char *lc_text(linecache *lc, const char *path, size_t *len)
{
    for (int i = 0; i < lc->n; i++)
        if (!strcmp(lc->path[i], path)) {
            *len = lc->len[i];
            return lc->text[i];
        }
    size_t n = 0;
    char *t = file_read(path, &n);
    if (!t) return NULL;
    int k = lc->n < 16 ? lc->n++ : 15;
    if (k == 15 && lc->path[15]) {
        free(lc->path[15]);
        free(lc->text[15]);
    }
    lc->path[k] = xstrdup(path);
    lc->text[k] = t;
    lc->len[k] = n;
    *len = n;
    return t;
}

static void lc_free(linecache *lc)
{
    for (int i = 0; i < lc->n; i++) {
        free(lc->path[i]);
        free(lc->text[i]);
    }
    lc->n = 0;
}

static char *pretty(const char *path) { return path_pretty(A.cwd, path); }

/* "path:line:col: source text" for a range start */
static void put_loc(strbuf *o, linecache *lc, const char *uri, json_object *range)
{
    char *path = path_from_uri(uri);
    json_object *st = jget(range, "start");
    long line = jint(st, "line", 0), ch = jint(st, "character", 0);
    size_t len, ll = 0;
    const char *text = lc_text(lc, path, &len);
    const char *l = text ? line_at(text, len, line, &ll) : NULL;
    long col = l ? (long)u16_to_byte(l, ll, ch) + 1 : ch + 1;
    char *pp = pretty(path);
    sb_printf(o, "%s:%ld:%ld", pp, line + 1, col);
    if (l) {
        while (ll && isspace((unsigned char)*l)) l++, ll--;
        while (ll && isspace((unsigned char)l[ll - 1])) ll--;
        if (ll > 200) ll = 200;
        if (ll) sb_printf(o, ": %.*s", (int)ll, l);
    }
    sb_addc(o, '\n');
    free(pp);
    free(path);
}

/* ======================================================================
 * server processes
 * ====================================================================== */

typedef struct pend {
    long id;
    int done;
    json_object *result;
    char *err;
    struct pend *next;
} pend_t;

typedef struct ldoc {
    char *path, *uri;
    int version;
    long long mtime_ns;
    long long size;
    struct ldoc *next;
} ldoc_t;

typedef struct ldiag {
    char *uri;
    json_object *diags;
    long seq;
    struct ldiag *next;
} ldiag_t;

enum { S_OFF = 0, S_STARTING, S_READY, S_FAILED };

typedef struct srv {
    ldef_t *def;
    char *root;
    int state;
    char *err;
    pid_t pid;
    int wfd, rfd;
    pthread_t th;
    int have_th;
    pthread_mutex_t wmu;
    long next_id;
    pend_t *pend;
    ldoc_t *docs;
    ldiag_t *diags;
    long seq;
    int dead, stopping;
    int retired; /* dropped by lsp_reconfigure: never started again */
} srv_t;

static pthread_mutex_t L = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t CV = PTHREAD_COND_INITIALIZER;
static srv_t **srvs;
static int nsrvs;

/* wait on CV for at most ms (L held) */
static void cv_wait(int ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000L;
    }
    pthread_cond_timedwait(&CV, &L, &ts);
}

static int send_json(srv_t *s, json_object *msg)
{
    const char *js = jtext(msg);
    char *all = xasprintf("Content-Length: %zu\r\n\r\n%s", strlen(js), js);
    int ok = 0;
    size_t done = 0;
    pthread_mutex_lock(&s->wmu);
    if (s->wfd >= 0) {
        /* a server that does not read must not hold up the agent, nor the UI
         * that stops the server */
        ok = fd_write_all(s->wfd, all, strlen(all), 5000, NULL, NULL, &done) == 0;
        if (!ok && done) {
            /* half a message: nothing after it can be understood */
            close(s->wfd);
            s->wfd = -1;
            logmsg("lsp: %s does not read its input; stopped", s->def->name);
            if (s->pid > 0) kill(-s->pid, SIGKILL);
        }
    }
    pthread_mutex_unlock(&s->wmu);
    free(all);
    return ok ? 0 : -1;
}

static void srv_notify(srv_t *s, const char *method, json_object *params)
{
    json_object *m = json_object_new_object();
    json_object_object_add(m, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(m, "method", json_object_new_string(method));
    if (params) json_object_object_add(m, "params", params);
    send_json(s, m);
    json_object_put(m);
}

/* a request; *res gets the result (a new reference, may be NULL for a null
 * result). 0 ok, -1 with *err (malloc'd) */
static int srv_request(srv_t *s, const char *method, json_object *params, int timeout_ms,
                       volatile int *cancel, json_object **res, char **err)
{
    *res = NULL;
    pend_t p;
    memset(&p, 0, sizeof(p));
    pthread_mutex_lock(&L);
    if (s->dead) {
        pthread_mutex_unlock(&L);
        if (params) json_object_put(params);
        if (err) *err = xstrdup("the language server is not running");
        return -1;
    }
    p.id = ++s->next_id;
    p.next = s->pend;
    s->pend = &p;
    pthread_mutex_unlock(&L);

    json_object *m = json_object_new_object();
    json_object_object_add(m, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(m, "id", json_object_new_int64(p.id));
    json_object_object_add(m, "method", json_object_new_string(method));
    if (params) json_object_object_add(m, "params", params);
    int sent = send_json(s, m);
    json_object_put(m);

    long long deadline = now_ms() + (timeout_ms > 0 ? timeout_ms : REQ_TIMEOUT_MS);
    int timed_out = 0, cancelled = 0;
    pthread_mutex_lock(&L);
    while (sent == 0 && !p.done && !s->dead) {
        if (cancel && *cancel) {
            cancelled = 1;
            break;
        }
        if (now_ms() >= deadline) {
            timed_out = 1;
            break;
        }
        cv_wait(100);
    }
    for (pend_t **pp = &s->pend; *pp; pp = &(*pp)->next)
        if (*pp == &p) {
            *pp = p.next;
            break;
        }
    int dead = s->dead;
    pthread_mutex_unlock(&L);

    if (p.done && !p.err) {
        *res = p.result;
        return 0;
    }
    if (p.result) json_object_put(p.result);
    if (timed_out || cancelled) {
        json_object *cp = json_object_new_object();
        json_object_object_add(cp, "id", json_object_new_int64(p.id));
        srv_notify(s, "$/cancelRequest", cp);
    }
    if (err) {
        if (p.err) *err = xasprintf("%s: %s", method, p.err);
        else if (sent) *err = xstrdup("cannot write to the language server");
        else if (cancelled) *err = xstrdup("cancelled");
        else if (timed_out)
            *err = xasprintf("%s: no answer from %s within %d s", method, s->def->name,
                             (timeout_ms > 0 ? timeout_ms : REQ_TIMEOUT_MS) / 1000);
        else if (dead) *err = xasprintf("%s exited", s->def->name);
        else *err = xstrdup("no answer");
    }
    free(p.err);
    return -1;
}

static ldiag_t *diag_find(srv_t *s, const char *uri)
{
    for (ldiag_t *d = s->diags; d; d = d->next)
        if (!strcmp(d->uri, uri)) return d;
    return NULL;
}

/* answer a request from the server (reader thread, L not held) */
static void answer_server(srv_t *s, json_object *msg, const char *method)
{
    json_object *id = jget(msg, "id");
    json_object *r = json_object_new_object();
    json_object_object_add(r, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(r, "id", json_object_get(id));
    if (!strcmp(method, "workspace/configuration")) {
        json_object *items = jget(jget(msg, "params"), "items");
        json_object *arr = json_object_new_array();
        size_t n = items && json_object_is_type(items, json_type_array) ? json_object_array_length(items) : 1;
        for (size_t i = 0; i < n; i++)
            json_object_array_add(arr, s->def->init_options ? json_object_get(s->def->init_options) : NULL);
        json_object_object_add(r, "result", arr);
    } else if (!strcmp(method, "client/registerCapability") ||
               !strcmp(method, "client/unregisterCapability") ||
               !strcmp(method, "window/workDoneProgress/create") ||
               !strcmp(method, "window/showMessageRequest") ||
               !strcmp(method, "workspace/semanticTokens/refresh") ||
               !strcmp(method, "workspace/inlayHint/refresh") ||
               !strcmp(method, "workspace/codeLens/refresh") ||
               !strcmp(method, "workspace/diagnostic/refresh")) {
        json_object_object_add(r, "result", NULL);
    } else if (!strcmp(method, "workspace/applyEdit")) {
        json_object *a = json_object_new_object();
        json_object_object_add(a, "applied", json_object_new_boolean(0));
        json_object_object_add(a, "failureReason", json_object_new_string("not supported by this client"));
        json_object_object_add(r, "result", a);
    } else if (!strcmp(method, "workspace/workspaceFolders")) {
        json_object *arr = json_object_new_array();
        json_object *f = json_object_new_object();
        char *u = uri_from_path(s->root);
        json_object_object_add(f, "uri", json_object_new_string(u));
        json_object_object_add(f, "name", json_object_new_string(path_base(s->root)));
        free(u);
        json_object_array_add(arr, f);
        json_object_object_add(r, "result", arr);
    } else {
        json_object *e = json_object_new_object();
        json_object_object_add(e, "code", json_object_new_int(-32601));
        json_object_object_add(e, "message", json_object_new_string("method not supported"));
        json_object_object_add(r, "error", e);
    }
    send_json(s, r);
    json_object_put(r);
}

static void handle_msg(srv_t *s, const char *js)
{
    json_object *o = jparse(js, NULL);
    if (!o) return;
    const char *method = jstr(o, "method");
    json_object *idv = NULL;
    int has_id = json_object_object_get_ex(o, "id", &idv) && idv;
    if (method && has_id) {
        answer_server(s, o, method);
    } else if (method) {
        if (!strcmp(method, "textDocument/publishDiagnostics")) {
            json_object *pr = jget(o, "params");
            const char *uri = jstr(pr, "uri");
            json_object *dg = jget(pr, "diagnostics");
            if (uri) {
                pthread_mutex_lock(&L);
                ldiag_t *d = diag_find(s, uri);
                if (!d) {
                    d = xcalloc(1, sizeof(*d));
                    d->uri = xstrdup(uri);
                    d->next = s->diags;
                    s->diags = d;
                }
                if (d->diags) json_object_put(d->diags);
                d->diags = dg ? json_object_get(dg) : json_object_new_array();
                d->seq = ++s->seq;
                pthread_cond_broadcast(&CV);
                pthread_mutex_unlock(&L);
                app_wake();
            }
        }
    } else if (has_id) {
        long id = (long)json_object_get_int64(idv);
        pthread_mutex_lock(&L);
        for (pend_t *p = s->pend; p; p = p->next) {
            if (p->id != id) continue;
            json_object *e = jget(o, "error");
            if (e) {
                const char *m = jstr(e, "message");
                p->err = xasprintf("%s (%lld)", m ? m : "error", jint(e, "code", 0));
            } else {
                p->result = json_object_get(jget(o, "result"));
            }
            p->done = 1;
            break;
        }
        pthread_cond_broadcast(&CV);
        pthread_mutex_unlock(&L);
    }
    json_object_put(o);
}

static void *reader_main(void *ud)
{
    srv_t *s = ud;
    int fd = s->rfd;
    strbuf buf;
    sb_init(&buf);
    size_t off = 0;
    char tmp[65536];
    for (;;) {
        char *he = buf.len > off ? memmem(buf.s + off, buf.len - off, "\r\n\r\n", 4) : NULL;
        if (he) {
            long clen = -1;
            for (char *l = buf.s + off; l < he;) {
                char *e = memmem(l, (size_t)(he - l), "\r\n", 2);
                if (!e) e = he;
                if (!strncasecmp(l, "Content-Length:", 15)) clen = strtol(l + 15, NULL, 10);
                l = e + 2;
            }
            size_t body = (size_t)(he - buf.s) + 4;
            if (clen < 0) {
                off = body; /* a header without length: skip it */
                continue;
            }
            if (buf.len >= body + (size_t)clen) {
                char *js = xstrndup(buf.s + body, (size_t)clen);
                handle_msg(s, js);
                free(js);
                off = body + (size_t)clen;
                continue;
            }
        }
        if (off) {
            memmove(buf.s, buf.s + off, buf.len - off);
            buf.len -= off;
            buf.s[buf.len] = 0;
            off = 0;
        }
        ssize_t n = read(fd, tmp, sizeof(tmp));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        sb_addn(&buf, tmp, (size_t)n);
    }
    sb_free(&buf);
    pthread_mutex_lock(&L);
    s->dead = 1;
    if (!s->stopping) {
        s->state = S_FAILED;
        free(s->err);
        s->err = xasprintf("%s exited (see %s/lsp-%s.log)", s->def->name, data_dir(), s->def->name);
    }
    pthread_cond_broadcast(&CV);
    pthread_mutex_unlock(&L);
    app_wake();
    return NULL;
}

static json_object *init_params(srv_t *s)
{
    static const char *caps =
        "{\"textDocument\":{\"synchronization\":{\"didSave\":true,\"dynamicRegistration\":false},"
        "\"publishDiagnostics\":{\"relatedInformation\":true},"
        "\"definition\":{\"linkSupport\":true},\"references\":{},"
        "\"hover\":{\"contentFormat\":[\"markdown\",\"plaintext\"]},"
        "\"documentSymbol\":{\"hierarchicalDocumentSymbolSupport\":true},"
        "\"rename\":{\"prepareSupport\":false},\"callHierarchy\":{}},"
        "\"workspace\":{\"symbol\":{},\"workspaceFolders\":true,\"configuration\":true,"
        "\"applyEdit\":false},"
        "\"window\":{\"workDoneProgress\":false},"
        "\"general\":{\"positionEncodings\":[\"utf-16\"]}}";
    json_object *p = json_object_new_object();
    char *u = uri_from_path(s->root);
    json_object_object_add(p, "processId", json_object_new_int(getpid()));
    json_object *ci = json_object_new_object();
    json_object_object_add(ci, "name", json_object_new_string("nuclear-agent"));
    json_object_object_add(ci, "version", json_object_new_string(NA_VERSION));
    json_object_object_add(p, "clientInfo", ci);
    json_object_object_add(p, "rootUri", json_object_new_string(u));
    json_object_object_add(p, "rootPath", json_object_new_string(s->root));
    json_object *wf = json_object_new_array();
    json_object *f = json_object_new_object();
    json_object_object_add(f, "uri", json_object_new_string(u));
    json_object_object_add(f, "name", json_object_new_string(path_base(s->root)));
    json_object_array_add(wf, f);
    json_object_object_add(p, "workspaceFolders", wf);
    json_object_object_add(p, "capabilities", jparse(caps, NULL));
    if (s->def->init_options)
        json_object_object_add(p, "initializationOptions", json_object_get(s->def->init_options));
    free(u);
    return p;
}

/* start the process and initialise it (no lock held); 0 ok */
static int srv_start(srv_t *s, char **err)
{
    int in[2], out[2];
    if (pipe2(in, O_CLOEXEC) < 0) {
        *err = xasprintf("pipe: %s", strerror(errno));
        return -1;
    }
    if (pipe2(out, O_CLOEXEC) < 0) {
        close(in[0]);
        close(in[1]);
        *err = xasprintf("pipe: %s", strerror(errno));
        return -1;
    }
    char *log = xasprintf("%s/lsp-%s.log", data_dir(), s->def->name);
    int lf = open(log, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    free(log);
    const char **argv = xcalloc(s->def->args.n + 2, sizeof(char *));
    argv[0] = s->def->command;
    for (size_t i = 0; i < s->def->args.n; i++) argv[i + 1] = s->def->args.v[i];
    signal(SIGPIPE, SIG_IGN);
    pid_t pid = fork();
    if (pid < 0) {
        *err = xasprintf("fork: %s", strerror(errno));
        free(argv);
        close(in[0]);
        close(in[1]);
        close(out[0]);
        close(out[1]);
        if (lf >= 0) close(lf);
        return -1;
    }
    if (pid == 0) {
        setpgid(0, 0);
        signal(SIGPIPE, SIG_DFL);
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        dup2(in[0], 0);
        dup2(out[1], 1);
        if (lf >= 0) dup2(lf, 2);
        else {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) dup2(dn, 2);
        }
        if (chdir(s->root) < 0) {}
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    free(argv);
    setpgid(pid, pid);
    close(in[0]);
    close(out[1]);
    if (lf >= 0) close(lf);
    fcntl(in[1], F_SETFL, O_NONBLOCK); /* see send_json */
    pthread_mutex_lock(&L);
    s->pid = pid;
    s->wfd = in[1];
    s->rfd = out[0];
    s->dead = 0;
    s->stopping = 0;
    pthread_mutex_unlock(&L);
    if (pthread_create(&s->th, NULL, reader_main, s) != 0) {
        *err = xstrdup("cannot start a thread");
        kill(-pid, SIGKILL);
        waitpid(pid, NULL, 0);
        close(s->wfd);
        close(s->rfd);
        s->wfd = s->rfd = -1;
        return -1;
    }
    s->have_th = 1;
    json_object *res = NULL;
    char *e = NULL;
    if (srv_request(s, "initialize", init_params(s), INIT_TIMEOUT_MS, NULL, &res, &e) < 0) {
        *err = xasprintf("%s did not start: %s", s->def->name, e ? e : "no answer");
        free(e);
        return -1;
    }
    if (res) json_object_put(res);
    srv_notify(s, "initialized", json_object_new_object());
    logmsg("lsp: %s ready for %s", s->def->name, s->root);
    return 0;
}

static void doc_free_all(srv_t *s)
{
    for (ldoc_t *d = s->docs, *n; d; d = n) {
        n = d->next;
        free(d->path);
        free(d->uri);
        free(d);
    }
    s->docs = NULL;
    for (ldiag_t *d = s->diags, *n; d; d = n) {
        n = d->next;
        free(d->uri);
        if (d->diags) json_object_put(d->diags);
        free(d);
    }
    s->diags = NULL;
}

/* end the process (no lock held); the server is S_OFF afterwards */
static void srv_stop(srv_t *s)
{
    pthread_mutex_lock(&L);
    /* another thread stops it already (the UI's restart and the tool at
     * once): wait for that, do not join and close twice */
    while (s->stopping) pthread_cond_wait(&CV, &L);
    if (!s->pid) {
        s->state = S_OFF;
        pthread_mutex_unlock(&L);
        return;
    }
    s->stopping = 1;
    int dead = s->dead;
    int ready = s->state == S_READY;
    pthread_mutex_unlock(&L);
    if (!dead && ready) {
        json_object *r = NULL;
        if (srv_request(s, "shutdown", NULL, 2000, NULL, &r, NULL) == 0 && r) json_object_put(r);
        srv_notify(s, "exit", NULL);
    }
    pthread_mutex_lock(&s->wmu);
    if (s->wfd >= 0) close(s->wfd);
    s->wfd = -1;
    pthread_mutex_unlock(&s->wmu);
    int st;
    long long t0 = now_ms();
    int reaped = 0;
    while (now_ms() - t0 < 1000) {
        if (waitpid(s->pid, &st, WNOHANG) == s->pid) {
            reaped = 1;
            break;
        }
        struct timespec ts = {0, 20000000L};
        nanosleep(&ts, NULL);
    }
    kill(-s->pid, SIGKILL);
    if (!reaped) {
        kill(s->pid, SIGKILL);
        waitpid(s->pid, &st, 0);
    }
    if (s->have_th) pthread_join(s->th, NULL);
    s->have_th = 0;
    if (s->rfd >= 0) close(s->rfd);
    s->rfd = -1;
    pthread_mutex_lock(&L);
    s->pid = 0;
    s->state = S_OFF;
    s->dead = 1;
    s->stopping = 0;
    doc_free_all(s);
    pthread_cond_broadcast(&CV);
    pthread_mutex_unlock(&L);
    app_wake();
}

/* retired servers stay allocated, a tool may still hold one; the list keeps
 * them reachable (under L) */
static srv_t **graveyard;
static int ngrave;

static void bury(srv_t *s)
{
    s->retired = 1;
    graveyard = xrealloc(graveyard, sizeof(*graveyard) * (size_t)(ngrave + 1));
    graveyard[ngrave++] = s;
}

/* the running server for a file, starting it if needed; NULL with *err */
static srv_t *srv_for(const char *path, char **err)
{
    ldef_t *d = def_for_path(path);
    if (!d) {
        if (err) *err = xasprintf("no language server for %s files is configured or installed",
                                  path_ext(path) ? path_ext(path) : "these");
        return NULL;
    }
    char *root = find_root(d, path);
    pthread_mutex_lock(&L);
    srv_t *s = NULL;
    for (int i = 0; i < nsrvs; i++)
        if (srvs[i]->def == d && !strcmp(srvs[i]->root, root)) s = srvs[i];
    if (!s) {
        s = xcalloc(1, sizeof(*s));
        s->def = d;
        s->root = root;
        root = NULL;
        s->wfd = s->rfd = -1;
        pthread_mutex_init(&s->wmu, NULL);
        srvs = xrealloc(srvs, sizeof(srv_t *) * (size_t)(nsrvs + 1));
        srvs[nsrvs++] = s;
    }
    free(root);
    while (s->state == S_STARTING) cv_wait(200);
    if (s->retired) {
        if (err) *err = xstrdup("the language servers were just reconfigured; try again");
        pthread_mutex_unlock(&L);
        return NULL;
    }
    if (s->state == S_READY) {
        pthread_mutex_unlock(&L);
        return s;
    }
    if (s->state == S_FAILED) {
        if (err) *err = xstrdup(s->err ? s->err : "the language server failed");
        pthread_mutex_unlock(&L);
        return NULL;
    }
    s->state = S_STARTING;
    pthread_mutex_unlock(&L);
    app_wake();
    char *e = NULL;
    int r = srv_start(s, &e);
    if (r < 0) {
        /* clean up the process if it got that far */
        srv_stop(s);
        pthread_mutex_lock(&L);
        s->state = S_FAILED;
        free(s->err);
        s->err = e;
        if (err) *err = xstrdup(e);
        pthread_cond_broadcast(&CV);
        pthread_mutex_unlock(&L);
        logmsg("lsp: %s", e);
        app_wake();
        return NULL;
    }
    pthread_mutex_lock(&L);
    s->state = S_READY;
    int retired = s->retired;
    pthread_cond_broadcast(&CV);
    pthread_mutex_unlock(&L);
    app_wake();
    if (retired) {
        /* dropped by lsp_reconfigure while it started: no list holds it */
        srv_stop(s);
        if (err) *err = xstrdup("the language servers were just reconfigured; try again");
        return NULL;
    }
    return s;
}

static ldoc_t *doc_find(srv_t *s, const char *path)
{
    for (ldoc_t *d = s->docs; d; d = d->next)
        if (!strcmp(d->path, path)) return d;
    return NULL;
}

static json_object *text_doc(const char *uri)
{
    json_object *t = json_object_new_object();
    json_object_object_add(t, "uri", json_object_new_string(uri));
    return t;
}

/* bring the server's copy of a file up to date: open it, or send the new
 * content when force is set or the file changed on disk. Returns 1 if it
 * was opened now, 0 if it was already open, -1 on error. */
static int doc_sync(srv_t *s, const char *path, int force, char **err)
{
    struct stat st;
    if (stat(path, &st) < 0) {
        if (err) *err = xasprintf("%s: %s", path, strerror(errno));
        return -1;
    }
    long long mt = (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
    pthread_mutex_lock(&L);
    ldoc_t *d = doc_find(s, path);
    int open_now = 0, change = 0, version = 0;
    if (!d) {
        d = xcalloc(1, sizeof(*d));
        d->path = xstrdup(path);
        d->uri = uri_from_path(path);
        d->version = 1;
        d->next = s->docs;
        s->docs = d;
        open_now = 1;
    } else if (force || d->mtime_ns != mt || d->size != (long long)st.st_size) {
        change = 1;
        d->version++;
    }
    d->mtime_ns = mt;
    d->size = (long long)st.st_size;
    version = d->version;
    char *uri = xstrdup(d->uri);
    pthread_mutex_unlock(&L);
    if (open_now || change) {
        size_t len = 0;
        char *text = file_read(path, &len);
        if (!text) {
            if (err) *err = xasprintf("%s: %s", path, strerror(errno));
            free(uri);
            return -1;
        }
        char *clean = u8_sanitize(text, len);
        free(text);
        if (open_now) {
            json_object *p = json_object_new_object();
            json_object *td = text_doc(uri);
            json_object_object_add(td, "languageId", json_object_new_string(language_id(path)));
            json_object_object_add(td, "version", json_object_new_int(version));
            json_object_object_add(td, "text", json_object_new_string(clean));
            json_object_object_add(p, "textDocument", td);
            srv_notify(s, "textDocument/didOpen", p);
        } else {
            json_object *p = json_object_new_object();
            json_object *td = text_doc(uri);
            json_object_object_add(td, "version", json_object_new_int(version));
            json_object_object_add(p, "textDocument", td);
            json_object *ch = json_object_new_array();
            json_object *c = json_object_new_object();
            json_object_object_add(c, "text", json_object_new_string(clean));
            json_object_array_add(ch, c);
            json_object_object_add(p, "contentChanges", ch);
            srv_notify(s, "textDocument/didChange", p);
            json_object *sp = json_object_new_object();
            json_object_object_add(sp, "textDocument", text_doc(uri));
            srv_notify(s, "textDocument/didSave", sp);
        }
        free(clean);
    }
    free(uri);
    return open_now ? 1 : change ? 2 : 0;
}

/* ======================================================================
 * diagnostics
 * ====================================================================== */

static const char *sev_name(long s)
{
    switch (s) {
    case 2: return "WARNING";
    case 3: return "INFO";
    case 4: return "HINT";
    default: return "ERROR";
    }
}

/* format diagnostics of one file with severity <= max_sev, errors first;
 * appends to o, returns how many were written (at most *room, which is
 * decreased) */
static int fmt_diags(strbuf *o, json_object *diags, const char *path, int max_sev, int *room)
{
    if (!diags || !json_object_is_type(diags, json_type_array)) return 0;
    size_t n = json_object_array_length(diags);
    size_t len = 0;
    char *text = file_read(path, &len);
    char *pp = pretty(path);
    int written = 0;
    for (int sev = 1; sev <= max_sev; sev++) {
        for (size_t i = 0; i < n && *room > 0; i++) {
            json_object *d = json_object_array_get_idx(diags, i);
            long s = jint(d, "severity", 1);
            if (s != sev) continue;
            json_object *st = jget(jget(d, "range"), "start");
            long line = jint(st, "line", 0), ch = jint(st, "character", 0);
            size_t ll = 0;
            const char *l = text ? line_at(text, len, line, &ll) : NULL;
            long col = l ? (long)u16_to_byte(l, ll, ch) + 1 : ch + 1;
            char *msg = xstrdup(jstr(d, "message") ? jstr(d, "message") : "");
            for (char *p = msg; *p; p++)
                if (*p == '\n') *p = ' ';
            str_trim(msg);
            const char *src = jstr(d, "source");
            sb_printf(o, "%s %s:%ld:%ld %s", sev_name(s), pp, line + 1, col, msg);
            if (src && *src) sb_printf(o, " [%s]", src);
            sb_addc(o, '\n');
            free(msg);
            written++;
            (*room)--;
        }
    }
    free(pp);
    free(text);
    return written;
}

static int diag_count_sev(json_object *diags, int max_sev)
{
    int c = 0;
    if (!diags || !json_object_is_type(diags, json_type_array)) return 0;
    for (size_t i = 0; i < json_object_array_length(diags); i++)
        if (jint(json_object_array_get_idx(diags, i), "severity", 1) <= max_sev) c++;
    return c;
}

/* wait until diagnostics for uri newer than seq arrive (at most ms);
 * returns a new reference to them (or NULL if none came), *fresh 1 if
 * they are new. Servers may publish twice for one change (clangd first
 * with the cached preamble of the includes, then again once that is
 * rebuilt), so after a fresh publication this waits SETTLE_MS more for a
 * newer one and returns the latest. seq < 0: what is known now, if
 * anything, else the first publication. */
#define SETTLE_MS 750

static json_object *diag_wait(srv_t *s, const char *uri, long seq, int ms, int *fresh,
                              volatile int *cancel)
{
    long long deadline = now_ms() + ms, settle = 0;
    long got = -1;
    json_object *r = NULL;
    *fresh = 0;
    pthread_mutex_lock(&L);
    for (;;) {
        ldiag_t *d = diag_find(s, uri);
        if (seq < 0 && d) { /* anything known will do */
            *fresh = 1;
            r = json_object_get(d->diags);
            break;
        }
        if (d && d->seq > seq && d->seq != got) {
            got = d->seq;
            *fresh = 1;
            settle = now_ms() + SETTLE_MS;
        }
        long long now = now_ms();
        int stop = s->dead || (cancel && *cancel) || (got >= 0 ? now >= settle : now >= deadline);
        if (stop) {
            r = d ? json_object_get(d->diags) : NULL;
            break;
        }
        cv_wait(50);
    }
    pthread_mutex_unlock(&L);
    return r;
}

char *lsp_file_changed(const char *abs_path, int wait_ms)
{
    if (!def_for_path(abs_path)) return xstrdup("");
    srv_t *s = srv_for(abs_path, NULL);
    if (!s) return xstrdup("");
    pthread_mutex_lock(&L);
    long seq = s->seq;
    pthread_mutex_unlock(&L);
    if (doc_sync(s, abs_path, 1, NULL) < 0) return xstrdup("");
    if (wait_ms <= 0) return xstrdup("");
    char *uri = uri_from_path(abs_path);
    int fresh = 0;
    json_object *dg = diag_wait(s, uri, seq, wait_ms, &fresh, NULL);
    free(uri);
    strbuf o;
    sb_init(&o);
    if (dg && fresh) {
        int room = 30;
        fmt_diags(&o, dg, abs_path, 2, &room);
        int total = diag_count_sev(dg, 2);
        if (total > 30) sb_printf(&o, "(%d more)\n", total - 30);
    }
    if (dg) json_object_put(dg);
    return sb_steal(&o);
}

char *tool_lsp_after_write(const char *abs_path)
{
    if (!def_for_path(abs_path)) return xstrdup("");
    srv_t *s = srv_for(abs_path, NULL);
    if (!s) return xstrdup("");
    pthread_mutex_lock(&L);
    int was_open = doc_find(s, abs_path) != NULL;
    pthread_mutex_unlock(&L);
    char *d = lsp_file_changed(abs_path, was_open ? 2000 : 5000);
    if (!*d) return d;
    char *r = xasprintf("\n\nDiagnostics after the change:\n%s", d);
    free(d);
    return r;
}

/* ======================================================================
 * tools: shared argument handling
 * ====================================================================== */

static const char *const k_path[] = {"file_path", "path", "file", "filename", "filepath", NULL};
static const char *const k_symbol[] = {"symbol", "name", "identifier", "symbol_name", NULL};

static int is_ident(unsigned char c) { return isalnum(c) || c == '_' || c == '$' || c >= 0x80; }

/* byte offset of sym in line, preferring a whole-word match; -1 if absent */
static long find_word(const char *line, size_t ll, const char *sym)
{
    size_t sl = strlen(sym);
    if (!sl || sl > ll) return -1;
    long any = -1;
    for (size_t i = 0; i + sl <= ll; i++) {
        if (memcmp(line + i, sym, sl)) continue;
        if (any < 0) any = (long)i;
        int lb = i == 0 || !is_ident((unsigned char)line[i - 1]);
        int rb = i + sl == ll || !is_ident((unsigned char)line[i + sl]);
        if (lb && rb) return (long)i;
    }
    return any;
}

/* "foo()", "struct foo", "obj.method" -> the identifier to look for */
static char *clean_symbol(const char *s)
{
    char *t = xstrdup(s);
    str_trim(t);
    size_t n = strlen(t);
    while (n && (t[n - 1] == ')' || t[n - 1] == '(' || t[n - 1] == ';' || t[n - 1] == ' ')) t[--n] = 0;
    /* last identifier when there are several words or a qualifier */
    char *last = t;
    for (char *p = t; *p; p++)
        if (!is_ident((unsigned char)*p) && is_ident((unsigned char)p[1])) last = p + 1;
    if (last != t) memmove(t, last, strlen(last) + 1);
    return t;
}

typedef struct {
    char *path, *uri;
    long line, ch;  /* LSP position */
    srv_t *s;
    char *word;     /* the identifier at the position (for messages) */
} lpos_t;

static void lpos_free(lpos_t *p)
{
    free(p->path);
    free(p->uri);
    free(p->word);
}

static char *word_at(const char *l, size_t ll, size_t b)
{
    size_t a = b, e = b;
    while (a > 0 && is_ident((unsigned char)l[a - 1])) a--;
    while (e < ll && is_ident((unsigned char)l[e])) e++;
    return xstrndup(l + a, e - a);
}

/* file, line and column (or symbol) from the arguments; opens the file
 * in its server. 0 ok, -1 with the error written to c */
static int get_pos(toolctx_t *c, json_object *args, lpos_t *p)
{
    memset(p, 0, sizeof(*p));
    const char *fp = targ(args, k_path);
    if (!fp || !*fp) {
        tool_err(c, "file_path is required");
        return -1;
    }
    p->path = tool_path_access(c, fp, 0);
    if (!p->path) return -1;
    size_t len = 0;
    char *text = file_read(p->path, &len);
    if (!text) {
        tool_err(c, "cannot read %s: %s", fp, strerror(errno));
        lpos_free(p);
        return -1;
    }
    long line = jint(args, "line", jint(args, "line_number", 0));
    long col = jint(args, "column", jint(args, "character", jint(args, "col", 0)));
    const char *sym = targ(args, k_symbol);
    long found_line = -1;
    size_t found_byte = 0;
    if (sym && *sym) {
        char *w = clean_symbol(sym);
        /* the given line, then the lines around it, then the whole file */
        long nlines = str_lines(text);
        long order[11];
        int no = 0;
        if (line > 0) {
            order[no++] = line - 1;
            for (int d = 1; d <= 5; d++) {
                order[no++] = line - 1 - d;
                order[no++] = line - 1 + d;
            }
        }
        for (int i = 0; i < no && found_line < 0; i++) {
            size_t ll;
            const char *l = order[i] >= 0 ? line_at(text, len, order[i], &ll) : NULL;
            long b = l ? find_word(l, ll, w) : -1;
            if (b >= 0) {
                found_line = order[i];
                found_byte = (size_t)b;
            }
        }
        for (long i = 0; found_line < 0 && i < nlines; i++) {
            size_t ll;
            const char *l = line_at(text, len, i, &ll);
            long b = l ? find_word(l, ll, w) : -1;
            /* whole-word matches only when searching the whole file */
            if (b >= 0 && (b == 0 || !is_ident((unsigned char)l[b - 1])) &&
                ((size_t)b + strlen(w) == ll || !is_ident((unsigned char)l[b + strlen(w)]))) {
                found_line = i;
                found_byte = (size_t)b;
            }
        }
        if (found_line < 0) {
            tool_err(c, "symbol \"%s\" not found in %s%s", w, fp, line > 0 ? " near that line" : "");
            free(w);
            free(text);
            lpos_free(p);
            return -1;
        }
        free(w);
    } else if (line > 0 && col > 0) {
        size_t ll;
        const char *l = line_at(text, len, line - 1, &ll);
        if (!l) {
            tool_err(c, "%s has no line %ld", fp, line);
            free(text);
            lpos_free(p);
            return -1;
        }
        /* column counts characters */
        size_t b = 0;
        for (long k = 1; k < col && b < ll; k++) b += u8_clen((unsigned char)l[b]);
        if (b > ll) b = ll;
        found_line = line - 1;
        found_byte = b;
    } else {
        tool_err(c, "give the symbol (the identifier, preferred) or line and column");
        free(text);
        lpos_free(p);
        return -1;
    }
    size_t ll;
    const char *l = line_at(text, len, found_line, &ll);
    p->line = found_line;
    p->ch = l ? byte_to_u16(l, found_byte) : 0;
    p->word = l ? word_at(l, ll, found_byte) : xstrdup("");
    free(text);
    char *err = NULL;
    p->s = srv_for(p->path, &err);
    if (!p->s) {
        tool_err(c, "%s", err ? err : "no language server");
        free(err);
        lpos_free(p);
        return -1;
    }
    if (doc_sync(p->s, p->path, 0, &err) < 0) {
        tool_err(c, "%s", err ? err : "cannot open the file in the language server");
        free(err);
        lpos_free(p);
        return -1;
    }
    p->uri = uri_from_path(p->path);
    return 0;
}

static json_object *pos_params(const lpos_t *p)
{
    json_object *o = json_object_new_object();
    json_object_object_add(o, "textDocument", text_doc(p->uri));
    json_object *pos = json_object_new_object();
    json_object_object_add(pos, "line", json_object_new_int64(p->line));
    json_object_object_add(pos, "character", json_object_new_int64(p->ch));
    json_object_object_add(o, "position", pos);
    return o;
}

/* a request on a position; NULL result is fine; -1 if it failed (error
 * written) */
static int pos_request(toolctx_t *c, lpos_t *p, const char *method, json_object *params,
                       json_object **res)
{
    char *err = NULL;
    if (srv_request(p->s, method, params, REQ_TIMEOUT_MS, c->cancel, res, &err) < 0) {
        tool_err(c, "%s", err ? err : "the language server did not answer");
        free(err);
        return -1;
    }
    return 0;
}

static char *sum_pos(json_object *args, tool_t *t)
{
    (void)t;
    const char *fp = targ(args, k_path);
    const char *sym = targ(args, k_symbol);
    long line = jint(args, "line", 0);
    strbuf b;
    sb_init(&b);
    sb_add(&b, fp ? fp : "?");
    if (line > 0) sb_printf(&b, ":%ld", line);
    if (sym) sb_printf(&b, " %s", sym);
    const char *nn = jstr(args, "new_name");
    if (nn) sb_printf(&b, " -> %s", nn);
    return sb_steal(&b);
}

/* print Location | Location[] | LocationLink[] */
static int put_locations(strbuf *o, json_object *res, int max)
{
    linecache lc = {0};
    int n = 0;
    json_object *one = NULL;
    size_t cnt = 1;
    int arr = res && json_object_is_type(res, json_type_array);
    if (arr) cnt = json_object_array_length(res);
    for (size_t i = 0; i < cnt && n < max; i++) {
        one = arr ? json_object_array_get_idx(res, i) : res;
        if (!one) continue;
        const char *uri = jstr(one, "uri");
        json_object *range = jget(one, "range");
        if (!uri) {
            uri = jstr(one, "targetUri");
            range = jget(one, "targetSelectionRange");
            if (!range) range = jget(one, "targetRange");
        }
        if (!uri || !range) continue;
        put_loc(o, &lc, uri, range);
        n++;
    }
    if (arr && cnt > (size_t)max) sb_printf(o, "(%zu more)\n", cnt - (size_t)max);
    lc_free(&lc);
    return n;
}

/* ======================================================================
 * the tools
 * ====================================================================== */

static int t_definition(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    lpos_t p;
    if (get_pos(c, args, &p) < 0) return -1;
    json_object *res = NULL;
    if (pos_request(c, &p, "textDocument/definition", pos_params(&p), &res) < 0) {
        lpos_free(&p);
        return -1;
    }
    if (put_locations(&c->out, res, 50) == 0)
        tool_out(c, "No definition found for \"%s\".", p.word);
    if (res) json_object_put(res);
    lpos_free(&p);
    return 0;
}

static int t_references(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    lpos_t p;
    if (get_pos(c, args, &p) < 0) return -1;
    json_object *prm = pos_params(&p);
    json_object *ctx = json_object_new_object();
    json_object_object_add(ctx, "includeDeclaration",
                           json_object_new_boolean(jbool(args, "include_declaration", 1)));
    json_object_object_add(prm, "context", ctx);
    json_object *res = NULL;
    if (pos_request(c, &p, "textDocument/references", prm, &res) < 0) {
        lpos_free(&p);
        return -1;
    }
    size_t total = res && json_object_is_type(res, json_type_array) ? json_object_array_length(res) : 0;
    if (total) {
        tool_out(c, "%zu reference%s to \"%s\":\n", total, total == 1 ? "" : "s", p.word);
        put_locations(&c->out, res, 200);
    } else {
        tool_out(c, "No references found for \"%s\".", p.word);
    }
    if (res) json_object_put(res);
    lpos_free(&p);
    return 0;
}

static void hover_text(strbuf *o, json_object *v)
{
    if (!v) return;
    if (json_object_is_type(v, json_type_string)) {
        sb_add(o, json_object_get_string(v));
        sb_addc(o, '\n');
    } else if (json_object_is_type(v, json_type_array)) {
        for (size_t i = 0; i < json_object_array_length(v); i++)
            hover_text(o, json_object_array_get_idx(v, i));
    } else if (json_object_is_type(v, json_type_object)) {
        const char *lang = jstr(v, "language");
        const char *val = jstr(v, "value");
        if (!val) return;
        if (lang) sb_printf(o, "```%s\n%s\n```\n", lang, val);
        else {
            sb_add(o, val);
            sb_addc(o, '\n');
        }
    }
}

static int t_hover(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    lpos_t p;
    if (get_pos(c, args, &p) < 0) return -1;
    json_object *res = NULL;
    if (pos_request(c, &p, "textDocument/hover", pos_params(&p), &res) < 0) {
        lpos_free(&p);
        return -1;
    }
    strbuf h;
    sb_init(&h);
    hover_text(&h, jget(res, "contents"));
    char *txt = sb_steal(&h);
    str_trim(txt);
    if (*txt) tool_out(c, "%s", txt);
    else tool_out(c, "No information for \"%s\".", p.word);
    free(txt);
    if (res) json_object_put(res);
    lpos_free(&p);
    return 0;
}

static const char *kind_name(long k)
{
    static const char *const n[] = {"?", "file", "module", "namespace", "package", "class",
                                    "method", "property", "field", "constructor", "enum",
                                    "interface", "function", "variable", "constant", "string",
                                    "number", "boolean", "array", "object", "key", "null",
                                    "enum member", "struct", "event", "operator", "type parameter"};
    return k > 0 && k < (long)ARRAY_LEN(n) ? n[k] : "symbol";
}

static void put_doc_symbols(strbuf *o, json_object *arr, int depth, int *room)
{
    if (!arr || !json_object_is_type(arr, json_type_array)) return;
    for (size_t i = 0; i < json_object_array_length(arr) && *room > 0; i++) {
        json_object *s = json_object_array_get_idx(arr, i);
        json_object *range = jget(s, "selectionRange");
        if (!range) range = jget(s, "range");
        if (!range) range = jget(jget(s, "location"), "range");
        long line = jint(jget(range, "start"), "line", 0) + 1;
        const char *detail = jstr(s, "detail");
        const char *container = jstr(s, "containerName");
        sb_printf(o, "%*s%s %s", depth * 2, "", kind_name(jint(s, "kind", 0)),
                  jstr(s, "name") ? jstr(s, "name") : "?");
        if (detail && *detail) sb_printf(o, " (%s)", detail);
        else if (container && *container && depth == 0) sb_printf(o, " in %s", container);
        sb_printf(o, "  line %ld\n", line);
        (*room)--;
        put_doc_symbols(o, jget(s, "children"), depth + 1, room);
    }
}

static int t_symbols(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *fp = targ(args, k_path);
    const char *query = jstr(args, "query");
    char *err = NULL;
    if (fp && *fp && !(query && *query)) {
        char *path = tool_path_access(c, fp, 0);
        if (!path) return -1;
        srv_t *s = srv_for(path, &err);
        if (!s || doc_sync(s, path, 0, &err) < 0) {
            tool_err(c, "%s", err ? err : "no language server");
            free(err);
            free(path);
            return -1;
        }
        char *uri = uri_from_path(path);
        json_object *prm = json_object_new_object();
        json_object_object_add(prm, "textDocument", text_doc(uri));
        json_object *res = NULL;
        int r = srv_request(s, "textDocument/documentSymbol", prm, REQ_TIMEOUT_MS, c->cancel, &res, &err);
        if (r < 0) {
            tool_err(c, "%s", err ? err : "no answer");
            free(err);
        } else {
            int room = 500;
            char *pp = pretty(path);
            tool_out(c, "Symbols in %s:\n", pp);
            free(pp);
            put_doc_symbols(&c->out, res, 0, &room);
            if (!res || !json_object_array_length(res)) tool_out(c, "(none)\n");
            if (room <= 0) tool_out(c, "(more symbols left out)\n");
        }
        if (res) json_object_put(res);
        free(uri);
        free(path);
        return r;
    }
    if (!query || !*query) {
        tool_err(c, "give file_path (the symbols of a file) or query (search the workspace)");
        return -1;
    }
    /* workspace search: the server of file_path, or every running one */
    srv_t *list[32];
    int nl = 0;
    if (fp && *fp) {
        char *path = tool_path_access(c, fp, 0);
        if (!path) return -1;
        srv_t *s = srv_for(path, &err);
        free(path);
        if (!s) {
            tool_err(c, "%s", err ? err : "no language server");
            free(err);
            return -1;
        }
        list[nl++] = s;
    } else {
        pthread_mutex_lock(&L);
        for (int i = 0; i < nsrvs && nl < 32; i++)
            if (srvs[i]->state == S_READY) list[nl++] = srvs[i];
        pthread_mutex_unlock(&L);
    }
    if (!nl) {
        tool_err(c, "no language server is running yet: pass file_path of a source file so "
                    "the right one is started");
        return -1;
    }
    int found = 0;
    linecache lc = {0};
    for (int i = 0; i < nl; i++) {
        json_object *prm = json_object_new_object();
        json_object_object_add(prm, "query", json_object_new_string(query));
        json_object *res = NULL;
        if (srv_request(list[i], "workspace/symbol", prm, REQ_TIMEOUT_MS, c->cancel, &res, &err) < 0) {
            tool_out(c, "%s: %s\n", list[i]->def->name, err ? err : "no answer");
            free(err);
            err = NULL;
            continue;
        }
        size_t n = res && json_object_is_type(res, json_type_array) ? json_object_array_length(res) : 0;
        /* symbols in the project first, then (a few) from elsewhere */
        int outside = 0;
        for (size_t k = 0; k < 2 * n && found < 200; k++) {
            json_object *s = json_object_array_get_idx(res, k % n);
            json_object *loc = jget(s, "location");
            const char *uri = jstr(loc, "uri");
            char *sp = path_from_uri(uri);
            size_t cl = A.cwd ? strlen(A.cwd) : 0;
            int in = cl && !strncmp(sp, A.cwd, cl) && sp[cl] == '/';
            free(sp);
            if (in != (k < n)) continue;
            if (!in && ++outside > 20) continue;
            const char *cont = jstr(s, "containerName");
            sb_printf(&c->out, "%s %s%s%s  ", kind_name(jint(s, "kind", 0)),
                      jstr(s, "name") ? jstr(s, "name") : "?", cont && *cont ? " in " : "",
                      cont && *cont ? cont : "");
            if (uri && jget(loc, "range")) put_loc(&c->out, &lc, uri, jget(loc, "range"));
            else if (uri) {
                char *pth = path_from_uri(uri), *pp = pretty(pth);
                sb_printf(&c->out, "%s\n", pp);
                free(pp);
                free(pth);
            } else sb_addc(&c->out, '\n');
            found++;
        }
        if (res) json_object_put(res);
    }
    lc_free(&lc);
    if (!found) tool_out(c, "No symbols match \"%s\".", query);
    return 0;
}

static int t_call_hierarchy(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *dir = jstr(args, "direction");
    int outgoing = dir && (str_ieq(dir, "outgoing") || str_ieq(dir, "out") || str_ieq(dir, "callees"));
    lpos_t p;
    if (get_pos(c, args, &p) < 0) return -1;
    json_object *items = NULL;
    if (pos_request(c, &p, "textDocument/prepareCallHierarchy", pos_params(&p), &items) < 0) {
        lpos_free(&p);
        return -1;
    }
    if (!items || !json_object_is_type(items, json_type_array) || !json_object_array_length(items)) {
        tool_out(c, "\"%s\" is not a function or method the server knows calls for.", p.word);
        if (items) json_object_put(items);
        lpos_free(&p);
        return 0;
    }
    json_object *item = json_object_array_get_idx(items, 0);
    json_object *prm = json_object_new_object();
    json_object_object_add(prm, "item", json_object_get(item));
    json_object *res = NULL;
    const char *m = outgoing ? "callHierarchy/outgoingCalls" : "callHierarchy/incomingCalls";
    if (pos_request(c, &p, m, prm, &res) < 0) {
        json_object_put(items);
        lpos_free(&p);
        return -1;
    }
    size_t n = res && json_object_is_type(res, json_type_array) ? json_object_array_length(res) : 0;
    tool_out(c, "%s %s:\n", outgoing ? "Calls made by" : "Callers of",
             jstr(item, "name") ? jstr(item, "name") : p.word);
    linecache lc = {0};
    for (size_t i = 0; i < n && i < 200; i++) {
        json_object *call = json_object_array_get_idx(res, i);
        json_object *it = jget(call, outgoing ? "to" : "from");
        sb_printf(&c->out, "%s %s  ", kind_name(jint(it, "kind", 0)), jstr(it, "name") ? jstr(it, "name") : "?");
        /* where the call happens: in the caller for incoming calls */
        json_object *fr = jget(call, "fromRanges");
        json_object *range = fr && json_object_array_length(fr) ? json_object_array_get_idx(fr, 0) : NULL;
        const char *uri = outgoing ? jstr(item, "uri") : jstr(it, "uri");
        if (!range) {
            range = jget(it, "selectionRange");
            uri = jstr(it, "uri");
        }
        if (uri && range) put_loc(&c->out, &lc, uri, range);
        else sb_addc(&c->out, '\n');
    }
    if (!n) tool_out(c, "(none)\n");
    lc_free(&lc);
    if (res) json_object_put(res);
    json_object_put(items);
    lpos_free(&p);
    return 0;
}

/* ---- rename: apply a WorkspaceEdit -------------------------------------- */

typedef struct {
    size_t a, b;
    char *text;
} tedit_t;

typedef struct {
    char *path;
    tedit_t *e;
    int n;
    char *old, *new;
    size_t oldlen;
} fedit_t;

static fedit_t *fe_get(fedit_t **v, int *n, const char *path)
{
    for (int i = 0; i < *n; i++)
        if (!strcmp((*v)[i].path, path)) return &(*v)[i];
    *v = xrealloc(*v, sizeof(fedit_t) * (size_t)(*n + 1));
    fedit_t *f = &(*v)[(*n)++];
    memset(f, 0, sizeof(*f));
    f->path = xstrdup(path);
    return f;
}

static int cmp_tedit(const void *x, const void *y)
{
    const tedit_t *a = x, *b = y;
    return a->a < b->a ? 1 : a->a > b->a ? -1 : 0; /* back to front */
}

/* read the file and turn the TextEdits into byte ranges; -1 on error */
static int fe_add(fedit_t *f, json_object *edits, char **err)
{
    if (!f->old) {
        f->old = file_read(f->path, &f->oldlen);
        if (!f->old) {
            *err = xasprintf("cannot read %s: %s", f->path, strerror(errno));
            return -1;
        }
    }
    size_t n = edits && json_object_is_type(edits, json_type_array) ? json_object_array_length(edits) : 0;
    for (size_t i = 0; i < n; i++) {
        json_object *e = json_object_array_get_idx(edits, i);
        json_object *r = jget(e, "range");
        json_object *s = jget(r, "start"), *en = jget(r, "end");
        size_t a = pos_to_off(f->old, f->oldlen, jint(s, "line", 0), jint(s, "character", 0));
        size_t b = pos_to_off(f->old, f->oldlen, jint(en, "line", 0), jint(en, "character", 0));
        if (b < a) b = a;
        f->e = xrealloc(f->e, sizeof(tedit_t) * (size_t)(f->n + 1));
        f->e[f->n].a = a;
        f->e[f->n].b = b;
        f->e[f->n].text = xstrdup(jstr(e, "newText"));
        f->n++;
    }
    return 0;
}

static int fe_apply(fedit_t *f, char **err)
{
    qsort(f->e, (size_t)f->n, sizeof(tedit_t), cmp_tedit);
    for (int i = 1; i < f->n; i++)
        if (f->e[i].b > f->e[i - 1].a) {
            *err = xasprintf("overlapping edits in %s", f->path);
            return -1;
        }
    strbuf b;
    sb_init(&b);
    sb_addn(&b, f->old, f->oldlen);
    for (int i = 0; i < f->n; i++) {
        tedit_t *e = &f->e[i];
        strbuf nb;
        sb_init(&nb);
        sb_addn(&nb, b.s, e->a);
        sb_add(&nb, e->text);
        sb_addn(&nb, b.s + e->b, b.len - e->b);
        sb_free(&b);
        b = nb;
    }
    f->new = sb_steal(&b);
    return 0;
}

static void fe_free(fedit_t *v, int n)
{
    for (int i = 0; i < n; i++) {
        for (int k = 0; k < v[i].n; k++) free(v[i].e[k].text);
        free(v[i].e);
        free(v[i].path);
        free(v[i].old);
        free(v[i].new);
    }
    free(v);
}

static int t_rename(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *nn = jstr(args, "new_name");
    if (!nn) nn = jstr(args, "newName");
    if (!nn || !*nn) {
        tool_err(c, "new_name is required");
        return -1;
    }
    lpos_t p;
    if (get_pos(c, args, &p) < 0) return -1;
    json_object *prm = pos_params(&p);
    json_object_object_add(prm, "newName", json_object_new_string(nn));
    json_object *res = NULL;
    if (pos_request(c, &p, "textDocument/rename", prm, &res) < 0) {
        lpos_free(&p);
        return -1;
    }
    fedit_t *fv = NULL;
    int nf = 0;
    char *err = NULL;
    strbuf skipped;
    sb_init(&skipped);
    json_object *changes = jget(res, "changes");
    json_object *dchanges = jget(res, "documentChanges");
    if (changes && json_object_is_type(changes, json_type_object)) {
        json_object_object_foreach(changes, uri, edits) {
            char *path = path_from_uri(uri);
            fedit_t *f = fe_get(&fv, &nf, path);
            free(path);
            if (fe_add(f, edits, &err) < 0) break;
        }
    }
    if (!err && dchanges && json_object_is_type(dchanges, json_type_array)) {
        for (size_t i = 0; i < json_object_array_length(dchanges) && !err; i++) {
            json_object *dc = json_object_array_get_idx(dchanges, i);
            const char *kind = jstr(dc, "kind");
            if (kind) {
                sb_printf(&skipped, "  %s operation (not applied)\n", kind);
                continue;
            }
            const char *uri = jstr(jget(dc, "textDocument"), "uri");
            if (!uri) continue;
            char *path = path_from_uri(uri);
            fedit_t *f = fe_get(&fv, &nf, path);
            free(path);
            fe_add(f, jget(dc, "edits"), &err);
        }
    }
    if (res) json_object_put(res);
    for (int i = 0; i < nf && !err; i++) {
        char *why = NULL;
        if (access_check(c->agent, fv[i].path, 1, &why) < 0 || claims_check(c->agent, fv[i].path, &why)) {
            err = xasprintf("the rename would change a file you may not change: %s", why ? why : "?");
            free(why);
        }
    }
    for (int i = 0; i < nf && !err; i++) fe_apply(&fv[i], &err);
    if (err) {
        tool_err(c, "%s", err);
        free(err);
        fe_free(fv, nf);
        sb_free(&skipped);
        lpos_free(&p);
        return -1;
    }
    if (!nf) {
        tool_err(c, "the language server found nothing to rename for \"%s\"", p.word);
        fe_free(fv, nf);
        sb_free(&skipped);
        lpos_free(&p);
        return -1;
    }
    /* one combined diff for the permission and the UI */
    strbuf diff;
    sb_init(&diff);
    int nedits = 0;
    int *adds = xcalloc((size_t)nf, sizeof(int)), *dels = xcalloc((size_t)nf, sizeof(int));
    for (int i = 0; i < nf; i++) {
        char *rel = pretty(fv[i].path);
        char *la = xasprintf("a/%s", rel), *lb = xasprintf("b/%s", rel);
        char *d = diff_unified(fv[i].old, fv[i].new, la, lb, 3, &adds[i], &dels[i]);
        sb_add(&diff, d);
        free(d);
        free(la);
        free(lb);
        free(rel);
        nedits += fv[i].n;
    }
    char *summary = xasprintf("rename %s to %s (%d edit%s in %d file%s)", p.word, nn, nedits,
                              nedits == 1 ? "" : "s", nf, nf == 1 ? "" : "s");
    if (!tool_confirm(c, "lsp_rename", summary, sb_str(&diff), DK_DIFF, "lsp_rename")) {
        free(summary);
        sb_free(&diff);
        free(adds);
        free(dels);
        fe_free(fv, nf);
        sb_free(&skipped);
        lpos_free(&p);
        return -1;
    }
    int failed = 0;
    tool_out(c, "Renamed %s to %s: %d edit%s in %d file%s\n", p.word, nn, nedits,
             nedits == 1 ? "" : "s", nf, nf == 1 ? "" : "s");
    int *ok = xcalloc((size_t)nf, sizeof(int));
    for (int i = 0; i < nf; i++) {
        char *rel = pretty(fv[i].path);
        if (file_write(fv[i].path, fv[i].new, strlen(fv[i].new)) < 0) {
            tool_out(c, "  %s: write failed: %s\n", rel, strerror(errno));
            failed = 1;
        } else {
            tool_out(c, "  %s (%d edit%s)\n", rel, fv[i].n, fv[i].n == 1 ? "" : "s");
            app_file_changed(fv[i].path, adds[i], dels[i]);
            filetrack_wrote(c->agent, fv[i].path);
            ok[i] = 1;
        }
        free(rel);
    }
    /* tell the server only when every file is written: a file parsed
     * between two writes would see a half renamed project; headers go
     * first so the sources are parsed against the new declarations */
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0; i < nf; i++) {
            const char *e = path_ext(fv[i].path);
            int hdr = e && (e[0] == 'h' || !strcmp(e, "hpp") || !strcmp(e, "ipp"));
            if (!ok[i] || hdr != (pass == 0)) continue;
            char *d = lsp_file_changed(fv[i].path, 0);
            free(d);
        }
    free(ok);
    if (skipped.len) tool_out(c, "Not applied:\n%s", skipped.s);
    if (failed) c->is_error = 1;
    c->display = sb_steal(&diff);
    c->display_kind = DK_DIFF;
    free(summary);
    free(adds);
    free(dels);
    fe_free(fv, nf);
    sb_free(&skipped);
    lpos_free(&p);
    return failed ? -1 : 0;
}

/* ---- diagnostics and restart -------------------------------------------- */

static int t_diagnostics(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *fp = targ(args, k_path);
    char *err = NULL;
    if (fp && *fp) {
        char *path = tool_path_access(c, fp, 0);
        if (!path) return -1;
        srv_t *s = srv_for(path, &err);
        if (!s) {
            tool_err(c, "%s", err ? err : "no language server");
            free(err);
            free(path);
            return -1;
        }
        char *uri = uri_from_path(path);
        pthread_mutex_lock(&L);
        ldiag_t *d = diag_find(s, uri);
        long seq = s->seq;
        int have = d != NULL;
        pthread_mutex_unlock(&L);
        int opened = doc_sync(s, path, 0, &err);
        if (opened < 0) {
            tool_err(c, "%s", err ? err : "cannot open the file");
            free(err);
            free(uri);
            free(path);
            return -1;
        }
        /* fresh results when the file was just opened or changed, or nothing is known */
        int fresh = 0;
        json_object *dg = diag_wait(s, uri, (opened || !have) ? seq : -1, 5000, &fresh, c->cancel);
        char *pp = pretty(path);
        int room = 100;
        int tot = diag_count_sev(dg, 3);
        if (!tot) tool_out(c, "No problems reported for %s.", pp);
        else {
            tool_out(c, "%d problem%s in %s:\n", tot, tot == 1 ? "" : "s", pp);
            fmt_diags(&c->out, dg, path, 3, &room);
        }
        if (!dg) tool_out(c, " (the server sent no diagnostics within 5 s)");
        free(pp);
        if (dg) json_object_put(dg);
        free(uri);
        free(path);
        return 0;
    }
    /* everything known */
    typedef struct { char *path; json_object *dg; } one_t;
    one_t *v = NULL;
    int n = 0;
    pthread_mutex_lock(&L);
    for (int i = 0; i < nsrvs; i++)
        for (ldiag_t *d = srvs[i]->diags; d; d = d->next)
            if (diag_count_sev(d->diags, 2)) {
                v = xrealloc(v, sizeof(one_t) * (size_t)(n + 1));
                v[n].path = path_from_uri(d->uri);
                v[n].dg = json_object_get(d->diags);
                n++;
            }
    int running = 0;
    for (int i = 0; i < nsrvs; i++) running += srvs[i]->state == S_READY;
    pthread_mutex_unlock(&L);
    if (!n) {
        tool_out(c, "No errors or warnings known%s. Language servers report on files they "
                    "have opened: pass file_path to check a file.",
                 running ? "" : " (no language server is running)");
    }
    int room = 150;
    for (int i = 0; i < n; i++) {
        if (room > 0) fmt_diags(&c->out, v[i].dg, v[i].path, 2, &room);
        free(v[i].path);
        json_object_put(v[i].dg);
    }
    if (n && room <= 0) tool_out(c, "(more left out)\n");
    free(v);
    return 0;
}

static int t_restart(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *name = jstr(args, "name");
    srv_t *list[64];
    int nl = 0;
    pthread_mutex_lock(&L);
    for (int i = 0; i < nsrvs && nl < 64; i++)
        if (!name || !*name || str_ieq(srvs[i]->def->name, name)) list[nl++] = srvs[i];
    pthread_mutex_unlock(&L);
    if (!nl) {
        tool_out(c, "No language server%s%s has been started; servers start when a tool needs one.",
                 name && *name ? " named " : "", name && *name ? name : "");
        return 0;
    }
    for (int i = 0; i < nl; i++) {
        srv_stop(list[i]);
        pthread_mutex_lock(&L);
        list[i]->state = S_OFF;
        free(list[i]->err);
        list[i]->err = NULL;
        pthread_mutex_unlock(&L);
        char *pp = pretty(list[i]->root);
        tool_out(c, "Stopped %s (%s); it starts again when it is next needed.\n", list[i]->def->name, pp);
        free(pp);
    }
    return 0;
}

static char *sum_name(json_object *args, tool_t *t)
{
    (void)t;
    const char *n = jstr(args, "name");
    return xstrdup(n && *n ? n : "all");
}

static char *sum_diag(json_object *args, tool_t *t)
{
    (void)t;
    const char *fp = targ(args, k_path);
    return xstrdup(fp && *fp ? fp : "all files");
}

static char *sum_symbols(json_object *args, tool_t *t)
{
    (void)t;
    const char *q = jstr(args, "query");
    const char *fp = targ(args, k_path);
    if (q && *q) return xasprintf("\"%s\"", q);
    return xstrdup(fp ? fp : "?");
}

#define POS_PROPS                                                                              \
    "\"file_path\":{\"type\":\"string\",\"description\":\"Path of the source file\"},"         \
    "\"symbol\":{\"type\":\"string\",\"description\":\"The identifier to look up, exactly as " \
    "written in the file (preferred over column)\"},"                                          \
    "\"line\":{\"type\":\"integer\",\"description\":\"1-based line where the symbol occurs "  \
    "(optional with symbol: without it the first occurrence in the file is used)\"},"          \
    "\"column\":{\"type\":\"integer\",\"description\":\"1-based column, only if no symbol "     \
    "is given\"}"

static void reg(const char *name, const char *desc, const char *schema, int flags, tool_run_fn run,
                tool_sum_fn sum)
{
    tool_t *t = tool_new(name, desc, schema, T_LSP | flags, run, sum);
    free(t->origin);
    t->origin = xstrdup("lsp");
    tools_register(t);
}

void lsp_register_tools(void)
{
    lsp_init();
    reg("lsp_diagnostics",
        "Errors and warnings from the language server (compiler diagnostics) for a file, or "
        "all that are known when no file_path is given. Use it after changing code to check "
        "that it still compiles.",
        "{\"type\":\"object\",\"properties\":{\"file_path\":{\"type\":\"string\",\"description\":"
        "\"Path of the source file (optional)\"}}}",
        T_READONLY, t_diagnostics, sum_diag);
    reg("lsp_definition",
        "Find where a symbol (function, type, variable, macro) is defined, using the language "
        "server. Give the file it is used in and the symbol name.",
        "{\"type\":\"object\",\"properties\":{" POS_PROPS "},\"required\":[\"file_path\"]}",
        T_READONLY, t_definition, sum_pos);
    reg("lsp_references",
        "Find all references to a symbol in the project, using the language server.",
        "{\"type\":\"object\",\"properties\":{" POS_PROPS
        ",\"include_declaration\":{\"type\":\"boolean\",\"description\":\"Also list the "
        "declaration (default true)\"}},\"required\":[\"file_path\"]}",
        T_READONLY, t_references, sum_pos);
    reg("lsp_hover",
        "Type, signature and documentation of a symbol, as the language server shows it on hover.",
        "{\"type\":\"object\",\"properties\":{" POS_PROPS "},\"required\":[\"file_path\"]}",
        T_READONLY, t_hover, sum_pos);
    reg("lsp_symbols",
        "List the symbols (functions, types, variables) of a file as an outline, or search the "
        "whole workspace for symbols matching a query.",
        "{\"type\":\"object\",\"properties\":{\"file_path\":{\"type\":\"string\",\"description\":"
        "\"A file to list the symbols of (with query: selects the language server)\"},"
        "\"query\":{\"type\":\"string\",\"description\":\"Search the workspace for symbols with "
        "this name\"}}}",
        T_READONLY, t_symbols, sum_symbols);
    reg("lsp_call_hierarchy",
        "Who calls a function (direction incoming) or which functions it calls (outgoing).",
        "{\"type\":\"object\",\"properties\":{" POS_PROPS
        ",\"direction\":{\"type\":\"string\",\"enum\":[\"incoming\",\"outgoing\"],"
        "\"description\":\"incoming: the callers (default); outgoing: the callees\"}},"
        "\"required\":[\"file_path\"]}",
        T_READONLY, t_call_hierarchy, sum_pos);
    reg("lsp_rename",
        "Rename a symbol everywhere it is used in the project, with the language server "
        "(safer than search and replace).",
        "{\"type\":\"object\",\"properties\":{" POS_PROPS
        ",\"new_name\":{\"type\":\"string\",\"description\":\"The new name\"}},"
        "\"required\":[\"file_path\",\"new_name\"]}",
        0, t_rename, sum_pos);
    reg("lsp_restart",
        "Restart a language server (or all) when it reports stale or wrong results, e.g. "
        "after compile_commands.json or the build configuration changed.",
        "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\",\"description\":"
        "\"Server name such as clangd (default: all)\"}}}",
        T_READONLY, t_restart, sum_name);
}

/* ======================================================================
 * status and shutdown
 * ====================================================================== */

void lsp_stop_all(void)
{
    srv_t **list;
    int n;
    pthread_mutex_lock(&L);
    n = nsrvs;
    list = xcalloc((size_t)(n ? n : 1), sizeof(srv_t *));
    if (n) memcpy(list, srvs, sizeof(srv_t *) * (size_t)n);
    pthread_mutex_unlock(&L);
    for (int i = 0; i < n; i++) srv_stop(list[i]);
    free(list);
}

int lsp_count(void)
{
    pthread_mutex_lock(&L);
    int n = nsrvs;
    pthread_mutex_unlock(&L);
    return n;
}

const char *lsp_name(int i)
{
    pthread_mutex_lock(&L);
    const char *n = i >= 0 && i < nsrvs ? srvs[i]->def->name : "";
    pthread_mutex_unlock(&L);
    return n;
}

int lsp_state(int i)
{
    pthread_mutex_lock(&L);
    int s = i >= 0 && i < nsrvs ? srvs[i]->state : S_OFF;
    pthread_mutex_unlock(&L);
    return s;
}

int lsp_diag_count(int i)
{
    int c = 0;
    pthread_mutex_lock(&L);
    if (i >= 0 && i < nsrvs)
        for (ldiag_t *d = srvs[i]->diags; d; d = d->next) c += diag_count_sev(d->diags, 2);
    pthread_mutex_unlock(&L);
    return c;
}

/* ======================================================================
 * the settings pane
 * ====================================================================== */

int lsp_preset_count(void) { return (int)ARRAY_LEN(autos); }
const char *lsp_preset_name(int i) { return i >= 0 && i < (int)ARRAY_LEN(autos) ? autos[i].name : ""; }
const char *lsp_preset_command(int i) { return i >= 0 && i < (int)ARRAY_LEN(autos) ? autos[i].argv[0] : ""; }
const char *lsp_preset_filetypes(int i) { return i >= 0 && i < (int)ARRAY_LEN(autos) ? autos[i].exts : ""; }

int lsp_preset_find(const char *name)
{
    for (int i = 0; name && i < (int)ARRAY_LEN(autos); i++)
        if (!strcmp(autos[i].name, name)) return i;
    return -1;
}

void lsp_preset(int i, char **command, strlist *args, strlist *exts, strlist *markers)
{
    if (i < 0 || i >= (int)ARRAY_LEN(autos)) return;
    *command = xstrdup(autos[i].argv[0]);
    for (int k = 1; k < 3 && autos[i].argv[k]; k++) sl_push(args, autos[i].argv[k]);
    split_words(exts, autos[i].exts);
    split_words(markers, autos[i].markers);
}

int lsp_defined(const char *name)
{
    defset_t *ds = cur_defs();
    for (int i = 0; ds && i < ds->n; i++)
        if (!strcmp(ds->v[i].name, name)) return 1;
    return 0;
}

int lsp_status(const char *name, int *running, char **err)
{
    static const int rank[] = {0, 2, 3, 1}; /* off < failed < starting < ready */
    int best = S_OFF, n = 0;
    if (err) *err = NULL;
    pthread_mutex_lock(&L);
    for (int i = 0; i < nsrvs; i++) {
        srv_t *s = srvs[i];
        if (strcmp(s->def->name, name)) continue;
        if (s->state == S_READY || s->state == S_STARTING) n++;
        if (s->state == S_FAILED && err && !*err && s->err) *err = xstrdup(s->err);
        if (rank[s->state] > rank[best]) best = s->state;
    }
    pthread_mutex_unlock(&L);
    if (running) *running = n;
    return best;
}

/* stop the servers of a definition name (NULL: all); they start again
 * when next needed. The number stopped */
int lsp_restart(const char *name)
{
    srv_t **list;
    int n = 0;
    pthread_mutex_lock(&L);
    list = xcalloc((size_t)(nsrvs ? nsrvs : 1), sizeof(srv_t *));
    for (int i = 0; i < nsrvs; i++)
        if (!name || !strcmp(srvs[i]->def->name, name)) list[n++] = srvs[i];
    pthread_mutex_unlock(&L);
    for (int i = 0; i < n; i++) {
        srv_stop(list[i]);
        pthread_mutex_lock(&L);
        list[i]->state = S_OFF;
        free(list[i]->err);
        list[i]->err = NULL;
        pthread_mutex_unlock(&L);
    }
    free(list);
    return n;
}

void lsp_stop_under(const char *dir)
{
    srv_t **old = NULL;
    int n = 0;
    size_t dl = strlen(dir);
    pthread_mutex_lock(&L);
    for (int i = 0; i < nsrvs;) {
        if (strncmp(srvs[i]->root, dir, dl) || (srvs[i]->root[dl] != '/' && srvs[i]->root[dl])) {
            i++;
            continue;
        }
        old = xrealloc(old, sizeof(*old) * (size_t)(n + 1));
        old[n++] = srvs[i];
        bury(srvs[i]);
        memmove(&srvs[i], &srvs[i + 1], sizeof(*srvs) * (size_t)(nsrvs - i - 1));
        nsrvs--;
    }
    pthread_mutex_unlock(&L);
    for (int i = 0; i < n; i++) srv_stop(old[i]);
    free(old);
}

void lsp_reconfigure(void)
{
    lsp_init();
    /* the running servers are retired (still allocated: a tool may hold
     * one) and stopped; the new definitions start theirs when needed */
    srv_t **old;
    int n;
    pthread_mutex_lock(&L);
    old = srvs;
    n = nsrvs;
    srvs = NULL;
    nsrvs = 0;
    for (int i = 0; i < n; i++) bury(old[i]);
    __atomic_store_n(&DS, build_defs(), __ATOMIC_RELEASE);
    pthread_mutex_unlock(&L);
    for (int i = 0; i < n; i++) srv_stop(old[i]);
    app_wake();
}
