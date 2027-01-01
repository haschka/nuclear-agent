/* mcp.c - Model Context Protocol client
 *
 * Three transports share one JSON-RPC layer:
 *  - stdio: a local process, newline-delimited JSON on its stdin/stdout,
 *    its stderr appended to data_dir()/mcp-<name>.log; a reader thread
 *    dispatches what arrives.
 *  - http (streamable HTTP): every message is a POST; the answer is JSON
 *    or an SSE stream that carries it (and maybe server requests first).
 *  - sse (legacy HTTP+SSE): a thread keeps a GET stream open; its first
 *    "endpoint" event names the URL that messages are POSTed to, answers
 *    come back as "message" events on the stream.
 *
 * Requests wait for their answer in a pending table (one mutex, one
 * condition variable). Replies to server requests on the HTTP transports
 * are sent from a short-lived thread, never from inside a transfer's
 * callback.
 *
 * Server status (state, error, tool count) changes only under the app
 * lock, so the UI can read it while it holds that lock. The MCP mutex is
 * never held while the app lock is taken. */
#define _GNU_SOURCE
#include "mcp.h"
#include "agent.h"
#include "conf.h"
#include "net.h"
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
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

#define PROTO_VERSION "2025-06-18"
#define INIT_TIMEOUT_MS 60000

enum { TR_STDIO = 0, TR_HTTP, TR_SSE };

typedef struct mtool {
    struct server *s;
    char *orig;          /* the tool's name on the server */
    char *full;          /* mcp_<server>_<tool> */
    char *want;          /* the same before a clash with another tool was resolved */
    int readonly;
    struct mtool *next;
} mtool_t;

typedef struct server {
    int idx;
    mcp_conf_t *cf;
    int transport;
    /* status: written under the app lock */
    int state;
    char *error;
    int ntools;
    /* connection (under mu unless noted) */
    int gen;             /* bumped on every (re)connect */
    int stopping;
    pid_t pid;
    int in_fd;           /* child's stdin */
    pthread_mutex_t wmu; /* serialises writes to in_fd */
    long long next_id;
    char *session_id;    /* streamable HTTP */
    char *proto;         /* negotiated protocol version */
    char *post_url;      /* legacy SSE */
    struct sse_conn *sse; /* the event stream of this connection, NULL none */
    int expired;         /* the HTTP session ended (404) */
    char *log_path;
    char *url;           /* cf->url with $VAR expanded, set before each connect;
                            the old one is kept: threads of an earlier
                            connection may still read it */
    mtool_t *tools;      /* never freed: tool_t.ud points here */
} server_t;

typedef struct pending {
    server_t *s;
    int gen;
    long long id;
    int done;
    json_object *resp;   /* the whole response message */
    char *why;           /* set when the connection failed */
    struct pending *next;
} pending_t;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static server_t *servers;
static int nservers;
static pending_t *pendings;

static void dispatch(server_t *s, int gen, json_object *msg);
static int send_msg(server_t *s, json_object *msg, int timeout_ms, volatile int *cancel, char **err);
static void *connect_thread(void *ud);

/* ======================================================================
 * small helpers
 * ====================================================================== */

/* $VAR and ${VAR} replaced from the environment */
static char *env_expand(const char *s)
{
    strbuf b;
    sb_init(&b);
    for (const char *p = s; p && *p;) {
        if (*p == '$' && (p[1] == '{' || isalpha((unsigned char)p[1]) || p[1] == '_')) {
            const char *start, *end;
            if (p[1] == '{') {
                start = p + 2;
                end = strchr(start, '}');
                if (!end) {
                    sb_add(&b, p);
                    break;
                }
            } else {
                start = p + 1;
                end = start;
                while (isalnum((unsigned char)*end) || *end == '_') end++;
            }
            char *name = xstrndup(start, (size_t)(end - start));
            const char *v = getenv(name);
            free(name);
            sb_add(&b, v ? v : "");
            p = p[1] == '{' ? end + 1 : end;
            continue;
        }
        sb_addc(&b, *p++);
    }
    return sb_steal(&b);
}

static const char *sname(const server_t *s) { return s->cf->name ? s->cf->name : "mcp"; }

/* status change: under the app lock, then wake the UI */
static void set_status(server_t *s, int state, const char *err, int ntools)
{
    app_lock();
    s->state = state;
    if (err || state != MCP_FAILED) {
        free(s->error);
        s->error = err ? xstrdup(err) : NULL;
    }
    if (ntools >= 0) s->ntools = ntools;
    app_unlock();
    app_wake();
}

/* the last lines of the server's stderr log */
static char *log_tail(server_t *s, size_t max)
{
    if (!s->log_path) return NULL;
    size_t n;
    char *d = file_read(s->log_path, &n);
    if (!d) return NULL;
    /* only what this run wrote: after the last start marker */
    char *mark = NULL, *p = d;
    while ((p = strstr(p, "--- nuclear-agent start"))) mark = p++;
    char *from = mark ? strchr(mark, '\n') : d;
    from = from ? from + (mark ? 1 : 0) : d;
    size_t len = strlen(from);
    if (len > max) {
        from += len - max;
        char *nl = strchr(from, '\n');
        if (nl) from = nl + 1;
    }
    char *r = xstrdup(from);
    free(d);
    str_trim(r);
    if (!*r) {
        free(r);
        r = NULL;
    }
    return r;
}

/* ======================================================================
 * pending requests
 * ====================================================================== */

static pending_t *pending_add(server_t *s, long long id)
{
    pending_t *p = xcalloc(1, sizeof(*p));
    p->s = s;
    p->gen = s->gen;
    p->id = id;
    p->next = pendings;
    pendings = p;
    return p;
}

static void pending_remove(pending_t *p)
{
    for (pending_t **pp = &pendings; *pp; pp = &(*pp)->next)
        if (*pp == p) {
            *pp = p->next;
            break;
        }
    if (p->resp) json_object_put(p->resp);
    free(p->why);
    free(p);
}

/* fail every request of the server (under mu) */
static void pending_fail_all(server_t *s, const char *why)
{
    for (pending_t *p = pendings; p; p = p->next)
        if (p->s == s && !p->done) {
            p->done = 1;
            p->why = xstrdup(why);
        }
    pthread_cond_broadcast(&cv);
}

/* ======================================================================
 * dispatch of incoming messages
 * ====================================================================== */

typedef struct {
    server_t *s;
    json_object *msg;
} async_t;

static void *async_send_thread(void *ud)
{
    async_t *a = ud;
    char *err = NULL;
    send_msg(a->s, a->msg, 30000, NULL, &err);
    if (err) logmsg("mcp %s: reply failed: %s", sname(a->s), err);
    free(err);
    json_object_put(a->msg);
    free(a);
    return NULL;
}

/* send without blocking the caller (HTTP transports: not from inside a
 * transfer callback) */
static void send_async(server_t *s, json_object *msg)
{
    if (s->transport == TR_STDIO) {
        char *err = NULL;
        send_msg(s, msg, 5000, NULL, &err);
        free(err);
        json_object_put(msg);
        return;
    }
    async_t *a = xmalloc(sizeof(*a));
    a->s = s;
    a->msg = msg;
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, async_send_thread, a) != 0) {
        json_object_put(msg);
        free(a);
    }
    pthread_attr_destroy(&at);
}

static void *relist_thread(void *ud);

static void handle_request(server_t *s, json_object *msg)
{
    const char *method = jstr(msg, "method");
    json_object *id = jget(msg, "id");
    json_object *reply = json_object_new_object();
    json_object_object_add(reply, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(reply, "id", id ? json_object_get(id) : NULL);
    if (!strcmp(method, "ping")) {
        json_object_object_add(reply, "result", json_object_new_object());
    } else if (!strcmp(method, "roots/list")) {
        json_object *res = json_object_new_object();
        json_object *roots = json_object_new_array();
        json_object *root = json_object_new_object();
        const char *cwd = A.cwd ? A.cwd : "/";
        char *uri = xasprintf("file://%s", cwd);
        json_object_object_add(root, "uri", json_object_new_string(uri));
        json_object_object_add(root, "name", json_object_new_string(path_base(cwd)));
        free(uri);
        json_object_array_add(roots, root);
        json_object_object_add(res, "roots", roots);
        json_object_object_add(reply, "result", res);
    } else {
        json_object *e = json_object_new_object();
        json_object_object_add(e, "code", json_object_new_int(-32601));
        char *m = xasprintf("method not supported: %s", method);
        json_object_object_add(e, "message", json_object_new_string(m));
        free(m);
        json_object_object_add(reply, "error", e);
    }
    send_async(s, reply);
}

static void dispatch(server_t *s, int gen, json_object *msg)
{
    if (!msg) return;
    if (json_object_is_type(msg, json_type_array)) {
        for (size_t i = 0; i < json_object_array_length(msg); i++)
            dispatch(s, gen, json_object_array_get_idx(msg, i));
        return;
    }
    if (!json_object_is_type(msg, json_type_object)) return;
    const char *method = jstr(msg, "method");
    json_object *id = jget(msg, "id");
    if (method && id) {
        handle_request(s, msg);
        return;
    }
    if (method) {
        if (!strcmp(method, "notifications/tools/list_changed")) {
            pthread_t th;
            pthread_attr_t at;
            pthread_attr_init(&at);
            pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
            pthread_create(&th, &at, relist_thread, s);
            pthread_attr_destroy(&at);
        } else if (!strcmp(method, "notifications/message")) {
            json_object *p = jget(msg, "params");
            logmsg("mcp %s: %s", sname(s), p ? jtext(p) : "");
        }
        return;
    }
    if (!id || (!jget(msg, "result") && !jget(msg, "error"))) return;
    long long rid = json_object_is_type(id, json_type_string) ? atoll(json_object_get_string(id))
                                                              : json_object_get_int64(id);
    pthread_mutex_lock(&mu);
    for (pending_t *p = pendings; p; p = p->next)
        if (p->s == s && p->gen == gen && p->id == rid && !p->done) {
            p->done = 1;
            p->resp = json_object_get(msg);
            pthread_cond_broadcast(&cv);
            break;
        }
    pthread_mutex_unlock(&mu);
}

/* ======================================================================
 * stdio transport
 * ====================================================================== */

static void server_fail(server_t *s, int gen, const char *why);

typedef struct {
    server_t *s;
    int fd;
    int gen;
} reader_t;

static void *stdio_reader(void *ud)
{
    reader_t *r = ud;
    server_t *s = r->s;
    strbuf line;
    sb_init(&line);
    char buf[65536];
    for (;;) {
        ssize_t n = read(r->fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] != '\n') {
                sb_addc(&line, buf[i]);
                continue;
            }
            char *l = str_trim(line.s ? line.s : (char *)"");
            if (*l == '{' || *l == '[') {
                json_object *m = jparse(l, NULL);
                if (m) {
                    dispatch(s, r->gen, m);
                    json_object_put(m);
                } else {
                    logmsg("mcp %s: unreadable line from server: %.200s", sname(s), l);
                }
            } else if (*l) {
                logmsg("mcp %s: stdout noise: %.200s", sname(s), l);
            }
            sb_clear(&line);
        }
    }
    sb_free(&line);
    close(r->fd);
    server_fail(s, r->gen, "the server process ended");
    free(r);
    return NULL;
}

static int stdio_start(server_t *s, int gen, char **err)
{
    mcp_conf_t *cf = s->cf;
    /* everything the child needs is prepared before fork: only
     * async-signal-safe calls happen after it */
    strlist argv, envv;
    sl_init(&argv);
    sl_init(&envv);
    char *cmd = env_expand(cf->command);
    sl_push_own(&argv, cmd);
    for (size_t i = 0; i < cf->args.n; i++) sl_push_own(&argv, env_expand(cf->args.v[i]));
    sl_push_own(&argv, NULL);
    for (char **e = environ; e && *e; e++) {
        int overridden = 0;
        const char *eq = strchr(*e, '=');
        size_t kl = eq ? (size_t)(eq - *e) : strlen(*e);
        for (size_t i = 0; i < cf->env.n; i++)
            if (!strncmp(cf->env.v[i], *e, kl) && cf->env.v[i][kl] == '=') overridden = 1;
        if (!overridden) sl_push(&envv, *e);
    }
    for (size_t i = 0; i < cf->env.n; i++) {
        const char *eq = strchr(cf->env.v[i], '=');
        if (!eq) continue;
        char *v = env_expand(eq + 1);
        sl_push_own(&envv, xasprintf("%.*s=%s", (int)(eq - cf->env.v[i]), cf->env.v[i], v));
        free(v);
    }
    sl_push_own(&envv, NULL);
    char *xcwd = cf->cwd ? env_expand(cf->cwd) : NULL;
    char *cwd = xcwd ? path_resolve(A.cwd, xcwd) : NULL;
    free(xcwd);

    /* the same path every start, set once: a reader of the previous start
     * may still be in log_tail with it */
    if (!s->log_path) s->log_path = xasprintf("%s/mcp-%s.log", data_dir(), sname(s));
    int logfd = open(s->log_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (logfd >= 0) {
        time_t t = time(NULL);
        char ts[64];
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(ts, sizeof(ts), "%F %T", &tm);
        dprintf(logfd, "--- nuclear-agent start %s: %s\n", ts, cmd);
    }

    int in[2] = {-1, -1}, out[2] = {-1, -1}, ep[2] = {-1, -1};
    if (pipe2(in, O_CLOEXEC) < 0 || pipe2(out, O_CLOEXEC) < 0 || pipe2(ep, O_CLOEXEC) < 0) {
        *err = xasprintf("pipe: %s", strerror(errno));
        int all[] = {in[0], in[1], out[0], out[1], ep[0], ep[1]};
        for (int i = 0; i < 6; i++)
            if (all[i] >= 0) close(all[i]);
        if (logfd >= 0) close(logfd);
        sl_free(&argv);
        sl_free(&envv);
        free(cwd);
        return -1;
    }
    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        signal(SIGPIPE, SIG_DFL);
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        dup2(in[0], 0);
        dup2(out[1], 1);
        if (logfd >= 0) dup2(logfd, 2);
        if (cwd && chdir(cwd) < 0) {
            int e = errno;
            if (write(ep[1], &e, sizeof(e)) < 0) _exit(127);
            _exit(127);
        }
        execvpe(argv.v[0], argv.v, envv.v);
        int e = errno;
        if (write(ep[1], &e, sizeof(e)) < 0) _exit(127);
        _exit(127);
    }
    close(in[0]);
    close(out[1]);
    close(ep[1]);
    if (logfd >= 0) close(logfd);
    int e = 0;
    ssize_t en = pid > 0 ? read(ep[0], &e, sizeof(e)) : -1;
    close(ep[0]);
    if (pid < 0 || en == (ssize_t)sizeof(e)) {
        *err = pid < 0 ? xasprintf("fork: %s", strerror(errno))
                       : xasprintf("cannot run %s: %s", argv.v[0], strerror(e));
        if (pid > 0) waitpid(pid, NULL, 0);
        close(in[1]);
        close(out[0]);
        sl_free(&argv);
        sl_free(&envv);
        free(cwd);
        return -1;
    }
    setpgid(pid, pid);
    sl_free(&argv);
    sl_free(&envv);
    free(cwd);
    fcntl(in[1], F_SETFL, O_NONBLOCK); /* see stdio_write */
    pthread_mutex_lock(&mu);
    int current = s->gen == gen && !s->stopping;
    if (current) {
        s->pid = pid;
        s->in_fd = in[1];
    }
    pthread_mutex_unlock(&mu);
    if (!current) {
        /* stopped or restarted meanwhile: nobody else knows this process */
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        waitpid(pid, NULL, 0);
        close(in[1]);
        close(out[0]);
        *err = xstrdup("the server was stopped");
        return -1;
    }
    reader_t *r = xmalloc(sizeof(*r));
    r->s = s;
    r->fd = out[0];
    r->gen = gen;
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, stdio_reader, r) != 0) {
        pthread_attr_destroy(&at);
        close(out[0]);
        free(r);
        *err = xstrdup("cannot start the reader thread");
        return -1;
    }
    pthread_attr_destroy(&at);
    return 0;
}

typedef struct {
    server_t *s;
    int fd;
    volatile int *cancel;
} wstop_t;

static int write_stop(void *ud)
{
    wstop_t *w = ud;
    if (w->cancel && *w->cancel) return 1;
    pthread_mutex_lock(&mu);
    int gone = w->s->in_fd != w->fd; /* transport_close wants it */
    pthread_mutex_unlock(&mu);
    return gone;
}

static void server_fail(server_t *s, int gen, const char *why);

/* a line for the server. It may not read its input (or wait for us to read
 * its output): this never waits for ever */
static int stdio_write(server_t *s, const char *text, int timeout_ms, volatile int *cancel, char **err)
{
    char *line = xasprintf("%s\n", text);
    pthread_mutex_lock(&s->wmu);
    pthread_mutex_lock(&mu);
    int fd = s->in_fd, gen = s->gen;
    pthread_mutex_unlock(&mu);
    size_t done = 0;
    wstop_t w = {s, fd, cancel};
    int ok = fd >= 0 && fd_write_all(fd, line, strlen(line), timeout_ms > 0 ? timeout_ms : 30000, write_stop, &w, &done) == 0;
    int e = errno;
    pthread_mutex_unlock(&s->wmu);
    free(line);
    if (!ok) {
        *err = xasprintf("cannot write to the server: %s", fd < 0 ? "not running" : e == ETIMEDOUT ? "it does not read its input" : strerror(e));
        /* half a message: the next one would be read as its rest */
        if (fd >= 0 && done) server_fail(s, gen, "a message could not be sent completely");
    }
    return ok ? 0 : -1;
}

/* ======================================================================
 * HTTP transports
 * ====================================================================== */

/* the headers of a POST: NULL terminated, strings owned by l */
static const char **http_headers(server_t *s, strlist *l, int is_post)
{
    if (is_post) {
        sl_push(l, "Content-Type: application/json");
        sl_push(l, s->transport == TR_HTTP ? "Accept: application/json, text/event-stream"
                                           : "Accept: application/json");
    } else {
        sl_push(l, "Accept: text/event-stream");
    }
    pthread_mutex_lock(&mu);
    if (s->transport == TR_HTTP && s->session_id)
        sl_push_own(l, xasprintf("Mcp-Session-Id: %s", s->session_id));
    if (s->proto) sl_push_own(l, xasprintf("MCP-Protocol-Version: %s", s->proto));
    pthread_mutex_unlock(&mu);
    for (size_t i = 0; i < s->cf->headers.n; i++) sl_push_own(l, env_expand(s->cf->headers.v[i]));
    const char **v = xcalloc(l->n + 1, sizeof(char *));
    for (size_t i = 0; i < l->n; i++) v[i] = l->v[i];
    return v;
}

typedef struct {
    server_t *s;
    int gen;
    http_resp *r;
    sse_parser sp;
    int sse;
    strbuf body;
    long long want_id; /* stop the stream once this answer came; -1 none */
    int got;
} post_ctx;

static int want_done(post_ctx *p)
{
    if (p->want_id < 0) return 0;
    int done = 0;
    pthread_mutex_lock(&mu);
    for (pending_t *q = pendings; q; q = q->next)
        if (q->s == p->s && q->id == p->want_id) done = q->done;
    pthread_mutex_unlock(&mu);
    return done;
}

static void post_sse_event(void *ud, const char *event, const char *data, const char *id)
{
    (void)id;
    post_ctx *p = ud;
    if (strcmp(event, "message") || !*data) return;
    json_object *m = jparse(data, NULL);
    if (m) {
        dispatch(p->s, p->gen, m);
        json_object_put(m);
        if (want_done(p)) p->got = 1;
    }
}

static int post_chunk(void *ud, const char *d, size_t n)
{
    post_ctx *p = ud;
    const char *ct = p->r->content_type;
    if (ct && !strcmp(ct, "text/event-stream")) {
        if (!p->sse) {
            sse_init(&p->sp, post_sse_event, p);
            p->sse = 1;
        }
        sse_feed(&p->sp, d, n);
        return p->got;
    }
    sb_addn(&p->body, d, n);
    return 0;
}

static int http_post(server_t *s, json_object *msg, int timeout_ms, volatile int *cancel, char **err)
{
    const char *url;
    pthread_mutex_lock(&mu);
    char *u = xstrdup(s->transport == TR_SSE ? s->post_url : s->url);
    int gen = s->gen;
    pthread_mutex_unlock(&mu);
    url = u;
    if (!*url) {
        *err = xstrdup("the server gave no endpoint to post to");
        free(u);
        return -1;
    }
    strlist hl;
    sl_init(&hl);
    const char **hv = http_headers(s, &hl, 1);
    const char *text = jtext(msg);
    json_object *idj = jget(msg, "id");
    int is_request = idj && jstr(msg, "method");
    http_resp r;
    post_ctx p = {.s = s, .gen = gen, .r = &r, .want_id = is_request ? json_object_get_int64(idj) : -1};
    sb_init(&p.body);
    int idle = s->cf->timeout_s > 0 ? s->cf->timeout_s : 0;
    int rc = http_stream_for("POST", url, hv, text, strlen(text), 30, idle, timeout_ms, cancel, post_chunk, &p, &r);
    if (p.sse) {
        sse_finish(&p.sp);
        sse_free(&p.sp);
    }
    int ret = 0;
    if (rc < 0) {
        *err = xstrdup(r.err ? r.err : "request failed");
        ret = -1;
    } else if (r.status == 404 && s->transport == TR_HTTP && s->session_id) {
        *err = xstrdup("the server ended the session (HTTP 404)");
        pthread_mutex_lock(&mu);
        s->expired = 1;
        pthread_mutex_unlock(&mu);
        ret = -1;
    } else if (r.moved) {
        *err = xasprintf("the server redirects to another one (%s): put that URL into the configuration", r.moved);
        ret = -1;
    } else if (r.err && is_request && !want_done(&p)) {
        *err = xstrdup(r.err); /* broke off, or too late */
        ret = -1;
    } else if (r.status < 200 || r.status >= 300) {
        char *body = u8_sanitize(r.body ? r.body : "", NA_MIN(r.len, (size_t)300));
        *err = xasprintf("HTTP %ld%s%s", r.status, *body ? ": " : "", body);
        free(body);
        ret = -1;
    } else {
        if (s->transport == TR_HTTP) {
            const char *sid = http_header(&r, "mcp-session-id");
            if (sid && *sid) {
                pthread_mutex_lock(&mu);
                if (!s->session_id || strcmp(s->session_id, sid)) {
                    free(s->session_id);
                    s->session_id = xstrdup(sid);
                }
                pthread_mutex_unlock(&mu);
            }
        }
        if (p.body.len) {
            json_object *m = jparse(p.body.s, NULL);
            if (m) {
                dispatch(s, gen, m);
                json_object_put(m);
            } else if (is_request) {
                *err = xstrdup("the server's answer is not JSON");
                ret = -1;
            }
        }
    }
    sb_free(&p.body);
    http_resp_free(&r);
    sl_free(&hl);
    free(hv);
    free(u);
    return ret;
}

/* legacy SSE: the GET stream */
typedef struct sse_conn {
    server_t *s;
    int gen;
    volatile int cancel; /* of this connection: a restart makes a new one */
} sse_reader_t;

static void sse_event(void *ud, const char *event, const char *data, const char *id)
{
    (void)id;
    sse_reader_t *r = ud;
    server_t *s = r->s;
    if (!strcmp(event, "endpoint")) {
        char *url;
        const char *base = s->url;
        if (str_starts(data, "http://") || str_starts(data, "https://")) {
            url = xstrdup(data);
        } else if (data[0] == '/') {
            /* scheme://host[:port] of the base */
            const char *p = strstr(base, "://");
            const char *slash = p ? strchr(p + 3, '/') : NULL;
            size_t n = slash ? (size_t)(slash - base) : strlen(base);
            url = xasprintf("%.*s%s", (int)n, base, data);
        } else {
            const char *q = strchr(base, '?');
            size_t n = q ? (size_t)(q - base) : strlen(base);
            const char *ls = memrchr(base, '/', n);
            size_t dn = ls ? (size_t)(ls - base) + 1 : n;
            url = xasprintf("%.*s%s", (int)dn, base, data);
        }
        if (!url_same_server(base, url)) {
            /* the configured headers (keys) go there */
            logmsg("mcp %s: refused to post to another server: %s", sname(s), url);
            free(url);
            return;
        }
        pthread_mutex_lock(&mu);
        if (s->gen == r->gen) {
            free(s->post_url);
            s->post_url = url;
        } else {
            free(url); /* an old connection */
        }
        pthread_cond_broadcast(&cv);
        pthread_mutex_unlock(&mu);
        return;
    }
    if (strcmp(event, "message") || !*data) return;
    json_object *m = jparse(data, NULL);
    if (m) {
        dispatch(s, r->gen, m);
        json_object_put(m);
    }
}

static int sse_chunk(void *ud, const char *d, size_t n)
{
    sse_parser *p = ud;
    sse_feed(p, d, n);
    return 0;
}

static void *sse_reader(void *ud)
{
    sse_reader_t *r = ud;
    server_t *s = r->s;
    strlist hl;
    sl_init(&hl);
    const char **hv = http_headers(s, &hl, 0);
    sse_parser p;
    sse_init(&p, sse_event, r);
    http_resp res;
    int rc = http_stream("GET", s->url, hv, NULL, 0, 30, 0, &r->cancel, sse_chunk, &p, &res);
    sse_finish(&p);
    sse_free(&p);
    char *why;
    if (rc < 0) why = xasprintf("event stream: %s", res.err ? res.err : "failed");
    else if (res.status < 200 || res.status >= 300) why = xasprintf("event stream: HTTP %ld", res.status);
    else why = xstrdup("the event stream ended");
    http_resp_free(&res);
    sl_free(&hl);
    free(hv);
    pthread_mutex_lock(&mu);
    if (s->sse == r) s->sse = NULL;
    pthread_mutex_unlock(&mu);
    server_fail(s, r->gen, why);
    free(why);
    free(r);
    return NULL;
}

static int sse_start(server_t *s, int gen, char **err)
{
    pthread_mutex_lock(&mu);
    free(s->post_url);
    s->post_url = NULL;
    sse_reader_t *r = xcalloc(1, sizeof(*r));
    r->s = s;
    r->gen = gen;
    int current = s->gen == gen && !s->stopping;
    if (current) s->sse = r;
    pthread_mutex_unlock(&mu);
    if (!current) {
        free(r);
        *err = xstrdup("the server was stopped");
        return -1;
    }
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    int ok = pthread_create(&th, &at, sse_reader, r) == 0;
    pthread_attr_destroy(&at);
    if (!ok) {
        pthread_mutex_lock(&mu);
        if (s->sse == r) s->sse = NULL;
        pthread_mutex_unlock(&mu);
        free(r);
        *err = xstrdup("cannot start the event stream thread");
        return -1;
    }
    /* wait for the endpoint event */
    struct timespec dl;
    clock_gettime(CLOCK_REALTIME, &dl);
    dl.tv_sec += 30;
    pthread_mutex_lock(&mu);
    while (!s->post_url && s->gen == gen && s->state != MCP_FAILED)
        if (pthread_cond_timedwait(&cv, &mu, &dl) == ETIMEDOUT) break;
    int have = s->post_url != NULL && s->gen == gen;
    if (!have && s->sse == r) r->cancel = 1;
    pthread_mutex_unlock(&mu);
    if (!have) {
        *err = xstrdup("the event stream sent no endpoint on this server");
        return -1;
    }
    return 0;
}

/* ======================================================================
 * JSON-RPC
 * ====================================================================== */

static int send_msg(server_t *s, json_object *msg, int timeout_ms, volatile int *cancel, char **err)
{
    if (s->transport == TR_STDIO) return stdio_write(s, jtext(msg), timeout_ms, cancel, err);
    return http_post(s, msg, timeout_ms, cancel, err);
}

static void notify(server_t *s, const char *method, json_object *params)
{
    json_object *m = json_object_new_object();
    json_object_object_add(m, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(m, "method", json_object_new_string(method));
    if (params) json_object_object_add(m, "params", params);
    char *err = NULL;
    send_msg(s, m, 10000, NULL, &err);
    if (err) logmsg("mcp %s: %s: %s", sname(s), method, err);
    free(err);
    json_object_put(m);
}

/* tell the server that nobody waits for request id any more; without
 * waiting for it */
static void notify_cancelled(server_t *s, long long id, const char *reason)
{
    json_object *m = json_object_new_object(), *p = json_object_new_object();
    json_object_object_add(m, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(m, "method", json_object_new_string("notifications/cancelled"));
    json_object_object_add(p, "requestId", json_object_new_int64(id));
    json_object_object_add(p, "reason", json_object_new_string(reason));
    json_object_object_add(m, "params", p);
    send_async(s, m);
}

/* a request; the "result" (a new reference) or NULL with *err set.
 * timeout_ms 0 waits forever; cancel may be NULL */
static json_object *rpc(server_t *s, const char *method, json_object *params, int timeout_ms,
                        volatile int *cancel, char **err)
{
    pthread_mutex_lock(&mu);
    long long id = ++s->next_id;
    pending_t *p = pending_add(s, id);
    pthread_mutex_unlock(&mu);

    json_object *m = json_object_new_object();
    json_object_object_add(m, "jsonrpc", json_object_new_string("2.0"));
    json_object_object_add(m, "id", json_object_new_int64(id));
    json_object_object_add(m, "method", json_object_new_string(method));
    if (params) json_object_object_add(m, "params", params);
    char *serr = NULL;
    long long start = now_ms();
    int rc = send_msg(s, m, timeout_ms, cancel, &serr);
    json_object_put(m);
    if (rc < 0) {
        pthread_mutex_lock(&mu);
        pending_remove(p);
        pthread_mutex_unlock(&mu);
        int late = timeout_ms > 0 && now_ms() - start >= timeout_ms;
        if (s->transport != TR_STDIO && ((cancel && *cancel) || late) && strcmp(method, "initialize"))
            notify_cancelled(s, id, late ? "timed out" : "cancelled by the user");
        if (cancel && *cancel) {
            free(serr);
            *err = xstrdup("cancelled");
        } else if (late) {
            free(serr);
            *err = xasprintf("no answer within %d s", timeout_ms / 1000);
        } else {
            *err = serr;
        }
        return NULL;
    }

    int cancelled = 0, timed_out = 0;
    pthread_mutex_lock(&mu);
    while (!p->done) {
        if (cancel && *cancel) {
            cancelled = 1;
            break;
        }
        if (timeout_ms > 0 && now_ms() - start > timeout_ms) {
            timed_out = 1;
            break;
        }
        if (s->transport == TR_HTTP) {
            /* the POST is over: an answer that did not come with it will
             * not come (no standalone GET stream is kept) */
            break;
        }
        struct timespec dl;
        clock_gettime(CLOCK_REALTIME, &dl);
        dl.tv_nsec += 100 * 1000000L;
        if (dl.tv_nsec >= 1000000000L) {
            dl.tv_sec++;
            dl.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&cv, &mu, &dl);
    }
    json_object *resp = p->done && p->resp ? json_object_get(p->resp) : NULL;
    char *why = p->done && p->why ? xstrdup(p->why) : NULL;
    int done = p->done;
    pending_remove(p);
    pthread_mutex_unlock(&mu);

    if (!done) {
        if (cancelled || timed_out) {
            notify_cancelled(s, id, cancelled ? "cancelled by the user" : "timed out");
            *err = cancelled ? xstrdup("cancelled")
                             : xasprintf("no answer within %d s", timeout_ms / 1000);
        } else {
            *err = xstrdup("the server did not answer the request");
        }
        return NULL;
    }
    if (!resp) {
        *err = why ? why : xstrdup("the connection was lost");
        return NULL;
    }
    free(why);
    json_object *e = jget(resp, "error");
    if (e) {
        const char *msg = jstr(e, "message");
        long long code = jint(e, "code", 0);
        json_object *data = jget(e, "data");
        *err = xasprintf("%s (error %lld)%s%s", msg ? msg : "error", code, data ? ": " : "",
                         data ? jtext(data) : "");
        json_object_put(resp);
        return NULL;
    }
    json_object *r = jget(resp, "result");
    json_object *ret = r ? json_object_get(r) : json_object_new_object();
    json_object_put(resp);
    return ret;
}

/* ======================================================================
 * tools
 * ====================================================================== */

static unsigned name_hash(const char *s)
{
    unsigned h = 2166136261u;
    for (; *s; s++) h = (h ^ (unsigned char)*s) * 16777619u;
    return (h ^ h >> 16) & 0xffff;
}

static char *tool_full_name(const char *server, const char *tool)
{
    char *raw = xasprintf("mcp_%s_%s", server, tool);
    for (char *p = raw; *p; p++)
        if (!isalnum((unsigned char)*p) && *p != '_' && *p != '-') *p = '_';
    if (strlen(raw) > 64) {
        /* cut, with a hash of the whole name: two long names may start alike */
        char h[8];
        snprintf(h, sizeof(h), "_%04x", name_hash(tool));
        strcpy(raw + 59, h);
    }
    return raw;
}

static char *mcp_summary(json_object *args, tool_t *t)
{
    (void)t;
    const char *s = args ? jtext(args) : "{}";
    if (!strcmp(s, "{}")) return xstrdup("");
    int used;
    size_t n = u8_fit(s, 80, &used);
    if (!s[n]) return xstrdup(s);
    n = u8_fit(s, 77, &used);
    return xasprintf("%.*s...", (int)n, s);
}

static void add_image(toolctx_t *c, json_object *item, strbuf *out)
{
    const char *data = jstr(item, "data");
    const char *mime = jstr(item, "mimeType");
    if (!data) return;
    size_t n = 0;
    unsigned char *raw = base64_decode(data, &n);
    if (!raw) {
        sb_add(out, "[image: invalid data]\n");
        return;
    }
    if (c->image) {
        sb_printf(out, "[another image (%s) was left out]\n", mime ? mime : "image");
        free(raw);
        return;
    }
    image_t *im = xcalloc(1, sizeof(*im));
    const char *magic = image_mime(raw, n);
    im->mime = xstrdup(mime ? mime : magic ? magic : "image/png");
    im->name = xasprintf("mcp image (%s)", im->mime);
    im->b64 = xstrdup(data);
    im->bytes = n;
    image_size(raw, n, &im->w, &im->h);
    free(raw);
    c->image = im;
    if (im->w) sb_printf(out, "[image %s %dx%d attached]\n", im->mime, im->w, im->h);
    else sb_printf(out, "[image %s attached]\n", im->mime);
}

/* connect_thread's first exchange */
static int handshake(server_t *s, char **err);

/* a new HTTP session after the server ended the one named old; 0 ok */
static int session_renew(server_t *s, const char *old, char **err)
{
    static pthread_mutex_t one = PTHREAD_MUTEX_INITIALIZER;
    int r = 0;
    pthread_mutex_lock(&one);
    pthread_mutex_lock(&mu);
    /* another call may have renewed it already */
    int need = s->expired && (!s->session_id || !old || !strcmp(s->session_id, old));
    if (need) {
        free(s->session_id);
        s->session_id = NULL;
        free(s->proto);
        s->proto = NULL;
        s->expired = 0;
    }
    pthread_mutex_unlock(&mu);
    if (need) {
        logmsg("mcp %s: the session ended; starting a new one", sname(s));
        r = handshake(s, err);
    }
    pthread_mutex_unlock(&one);
    return r;
}

static int mcp_run(toolctx_t *c, json_object *args, tool_t *t)
{
    mtool_t *mt = t->ud;
    server_t *s = mt->s;
    if (s->state != MCP_READY) {
        tool_err(c, "MCP server %s is not connected%s%s", sname(s), s->error ? ": " : "",
                 s->error ? s->error : "");
        return -1;
    }
    if (!mt->readonly) {
        char *sum = mcp_summary(args, t);
        const char *pretty = args ? json_object_to_json_string_ext(
                                        args, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_NOSLASHESCAPE)
                                  : "{}";
        int ok = tool_confirm(c, t->name, sum, pretty, DK_CODE, t->name);
        free(sum);
        if (!ok) return -1;
    }
    json_object *params = json_object_new_object();
    json_object_object_add(params, "name", json_object_new_string(mt->orig));
    json_object_object_add(params, "arguments", args ? json_object_get(args) : json_object_new_object());
    char *err = NULL;
    int tmo = s->cf->timeout_s > 0 ? s->cf->timeout_s * 1000 : 0;
    pthread_mutex_lock(&mu);
    char *sid = s->session_id ? xstrdup(s->session_id) : NULL;
    pthread_mutex_unlock(&mu);
    json_object *res = rpc(s, "tools/call", json_object_get(params), tmo, c->cancel, &err);
    if (!res && s->expired && !(c->cancel && *c->cancel)) {
        /* refused before it ran: safe to send again */
        free(err);
        err = NULL;
        if (session_renew(s, sid, &err) == 0) res = rpc(s, "tools/call", json_object_get(params), tmo, c->cancel, &err);
    }
    free(sid);
    json_object_put(params);
    if (!res) {
        tool_err(c, "%s", err ? err : "failed");
        free(err);
        return -1;
    }
    strbuf out;
    sb_init(&out);
    json_object *content = jget(res, "content");
    size_t nitems = content && json_object_is_type(content, json_type_array)
                        ? json_object_array_length(content) : 0;
    for (size_t i = 0; i < nitems; i++) {
        json_object *it = json_object_array_get_idx(content, i);
        const char *type = jstr(it, "type");
        if (!type) continue;
        if (!strcmp(type, "text")) {
            const char *tx = jstr(it, "text");
            if (tx) {
                if (out.len && out.s[out.len - 1] != '\n') sb_addc(&out, '\n');
                sb_add(&out, tx);
            }
        } else if (!strcmp(type, "image")) {
            if (out.len && out.s[out.len - 1] != '\n') sb_addc(&out, '\n');
            add_image(c, it, &out);
        } else if (!strcmp(type, "resource")) {
            json_object *r = jget(it, "resource");
            const char *tx = jstr(r, "text");
            const char *uri = jstr(r, "uri");
            if (out.len && out.s[out.len - 1] != '\n') sb_addc(&out, '\n');
            if (tx) sb_add(&out, tx);
            else sb_printf(&out, "[resource %s]", uri ? uri : "?");
        } else if (!strcmp(type, "resource_link")) {
            const char *uri = jstr(it, "uri");
            const char *name = jstr(it, "name");
            if (out.len && out.s[out.len - 1] != '\n') sb_addc(&out, '\n');
            sb_printf(&out, "[link %s%s%s]", uri ? uri : "?", name ? " " : "", name ? name : "");
        } else if (!strcmp(type, "audio")) {
            if (out.len && out.s[out.len - 1] != '\n') sb_addc(&out, '\n');
            sb_add(&out, "[audio omitted]");
        }
    }
    if (!nitems) {
        json_object *sc = jget(res, "structuredContent");
        if (sc) sb_add(&out, json_object_to_json_string_ext(sc, JSON_C_TO_STRING_PRETTY |
                                                                    JSON_C_TO_STRING_NOSLASHESCAPE));
    }
    int is_err = jbool(res, "isError", 0);
    json_object_put(res);
    if (!out.len) sb_add(&out, is_err ? "(the tool failed without a message)" : "(no output)");
    size_t max = CF.tool_output_max > 0 ? (size_t)CF.tool_output_max : 30000;
    char *clean = u8_sanitize(out.s, out.len);
    sb_free(&out);
    char *cut = str_truncate_middle(clean, max);
    free(clean);
    sb_add(&c->out, cut);
    free(cut);
    if (is_err) c->is_error = 1;
    return is_err ? -1 : 0;
}

static mtool_t *mtool_get(server_t *s, const char *orig)
{
    mtool_t *m;
    char *full = tool_full_name(sname(s), orig);
    for (m = s->tools; m; m = m->next)
        if (!strcmp(m->orig, orig)) break;
    if (m && !strcmp(m->want, full)) {
        free(full);
        return m;
    }
    /* "a.b" and "a_b" would get the same name */
    char *name = xstrdup(full);
    for (mtool_t *o = s->tools; o; o = o->next)
        if (o != m && !strcmp(o->full, name)) {
            free(name);
            name = xasprintf("%.59s_%04x", full, name_hash(orig));
            break;
        }
    if (m) { /* the server was renamed (the old names may still be read: kept) */
        m->want = full;
        m->full = name;
        return m;
    }
    m = xcalloc(1, sizeof(*m));
    m->s = s;
    m->orig = xstrdup(orig);
    m->want = full;
    m->full = name;
    pthread_mutex_lock(&mu);
    m->next = s->tools;
    s->tools = m;
    pthread_mutex_unlock(&mu);
    return m;
}

/* tools/list (all pages) and registration; the number of tools or -1 */
static int list_tools(server_t *s, char **err)
{
    json_object *all = json_object_new_array();
    char *cursor = NULL;
    for (int page = 0; page < 100; page++) {
        json_object *params = json_object_new_object();
        if (cursor) json_object_object_add(params, "cursor", json_object_new_string(cursor));
        free(cursor);
        cursor = NULL;
        json_object *res = rpc(s, "tools/list", params, INIT_TIMEOUT_MS, NULL, err);
        if (!res) {
            json_object_put(all);
            return -1;
        }
        json_object *tl = jget(res, "tools");
        for (size_t i = 0; tl && json_object_is_type(tl, json_type_array) && i < json_object_array_length(tl); i++)
            json_object_array_add(all, json_object_get(json_object_array_get_idx(tl, i)));
        const char *nc = jstr(res, "nextCursor");
        if (nc && *nc) cursor = xstrdup(nc);
        json_object_put(res);
        if (!cursor) break;
    }
    free(cursor);
    char *origin = xasprintf("mcp:%s", sname(s));
    tools_unregister_origin(origin);
    int n = 0;
    for (size_t i = 0; i < json_object_array_length(all); i++) {
        json_object *td = json_object_array_get_idx(all, i);
        const char *name = jstr(td, "name");
        if (!name || !*name) continue;
        const char *desc = jstr(td, "description");
        const char *title = jstr(td, "title");
        json_object *schema = jget(td, "inputSchema");
        int ro = jbool(jget(td, "annotations"), "readOnlyHint", 0);
        mtool_t *mt = mtool_get(s, name);
        mt->readonly = ro;
        char *d = xasprintf("[MCP %s] %s", sname(s), desc && *desc ? desc : title ? title : name);
        const char *sj = schema && json_object_is_type(schema, json_type_object)
                             ? jtext(schema) : "{\"type\":\"object\",\"properties\":{}}";
        tool_t *t = tool_new(mt->full, d, sj, T_MCP | (ro ? T_READONLY : 0), mcp_run, mcp_summary);
        free(d);
        t->ud = mt;
        free(t->origin);
        t->origin = xstrdup(origin);
        tools_register(t);
        n++;
    }
    free(origin);
    json_object_put(all);
    return n;
}

static void *relist_thread(void *ud)
{
    server_t *s = ud;
    if (s->state != MCP_READY) return NULL;
    char *err = NULL;
    int n = list_tools(s, &err);
    if (n >= 0) set_status(s, MCP_READY, NULL, n);
    else logmsg("mcp %s: tools/list after a change failed: %s", sname(s), err ? err : "?");
    free(err);
    return NULL;
}

/* ======================================================================
 * connection life cycle
 * ====================================================================== */

/* end the transport of the server (any thread); mu must not be held */
static void transport_close(server_t *s)
{
    pthread_mutex_lock(&mu);
    pid_t pid = s->pid;
    int fd = s->in_fd;
    s->pid = 0;
    s->in_fd = -1;
    char *sid = s->transport == TR_HTTP ? s->session_id : NULL;
    if (sid) s->session_id = NULL;
    if (s->sse) s->sse->cancel = 1;
    pthread_mutex_unlock(&mu);
    /* a writer that waits for the server sees in_fd change and lets go */
    if (fd >= 0) {
        pthread_mutex_lock(&s->wmu);
        close(fd);
        pthread_mutex_unlock(&s->wmu);
    }
    if (pid > 0) {
        long long t0 = now_ms();
        int st;
        /* closed stdin is the polite way to ask; then signals */
        while (now_ms() - t0 < 300 && waitpid(pid, &st, WNOHANG) == 0) usleep(20000);
        if (waitpid(pid, &st, WNOHANG) == 0) {
            kill(-pid, SIGTERM);
            kill(pid, SIGTERM);
            t0 = now_ms();
            while (now_ms() - t0 < 1000 && waitpid(pid, &st, WNOHANG) == 0) usleep(20000);
            if (waitpid(pid, &st, WNOHANG) == 0) {
                kill(-pid, SIGKILL);
                kill(pid, SIGKILL);
                waitpid(pid, &st, 0);
            }
        }
    }
    if (sid) {
        strlist hl;
        sl_init(&hl);
        sl_push_own(&hl, xasprintf("Mcp-Session-Id: %s", sid));
        for (size_t i = 0; i < s->cf->headers.n; i++) sl_push_own(&hl, env_expand(s->cf->headers.v[i]));
        const char **hv = xcalloc(hl.n + 1, sizeof(char *));
        for (size_t i = 0; i < hl.n; i++) hv[i] = hl.v[i];
        http_resp r;
        http_request("DELETE", s->url, hv, NULL, 0, 3000, 4096, NULL, &r);
        http_resp_free(&r);
        free(hv);
        sl_free(&hl);
        free(sid);
    }
}

/* the connection of generation gen broke */
static void server_fail(server_t *s, int gen, const char *why)
{
    pthread_mutex_lock(&mu);
    int current = s->gen == gen && !s->stopping;
    pthread_mutex_unlock(&mu);
    if (!current) return;
    char *tail = s->transport == TR_STDIO ? log_tail(s, 400) : NULL;
    char *msg = tail ? xasprintf("%s; stderr: %s", why, tail) : xstrdup(why);
    free(tail);
    logmsg("mcp %s: %s", sname(s), msg);
    char *origin = xasprintf("mcp:%s", sname(s));
    tools_unregister_origin(origin);
    free(origin);
    /* the state before the waiters wake, so a connect still waiting for
     * an answer sees that the failure is reported already */
    int was = s->state;
    set_status(s, MCP_FAILED, msg, 0);
    pthread_mutex_lock(&mu);
    pending_fail_all(s, msg);
    pthread_mutex_unlock(&mu);
    free(msg);
    if (was == MCP_READY || was == MCP_CONNECTING) transport_close(s);
}

typedef struct {
    server_t *s;
    int gen;
} start_t;

static int is_current(server_t *s, int gen)
{
    pthread_mutex_lock(&mu);
    int c = s->gen == gen && !s->stopping;
    pthread_mutex_unlock(&mu);
    return c;
}

static int handshake(server_t *s, char **err)
{
    json_object *params = json_object_new_object();
    json_object_object_add(params, "protocolVersion", json_object_new_string(PROTO_VERSION));
    json_object *caps = json_object_new_object();
    json_object *roots = json_object_new_object();
    json_object_object_add(roots, "listChanged", json_object_new_boolean(0));
    json_object_object_add(caps, "roots", roots);
    json_object_object_add(params, "capabilities", caps);
    json_object *ci = json_object_new_object();
    json_object_object_add(ci, "name", json_object_new_string("nuclear-agent"));
    json_object_object_add(ci, "version", json_object_new_string(NA_VERSION));
    json_object_object_add(params, "clientInfo", ci);
    json_object *res = rpc(s, "initialize", params, INIT_TIMEOUT_MS, NULL, err);
    if (!res) return -1;
    const char *pv = jstr(res, "protocolVersion");
    pthread_mutex_lock(&mu);
    s->proto = xstrdup(pv ? pv : PROTO_VERSION);
    pthread_mutex_unlock(&mu);
    json_object *si = jget(res, "serverInfo");
    logmsg("mcp %s: connected to %s %s (protocol %s)", sname(s), jstr(si, "name") ? jstr(si, "name") : "?",
           jstr(si, "version") ? jstr(si, "version") : "", s->proto);
    json_object_put(res);
    notify(s, "notifications/initialized", NULL);
    return 0;
}

static void *connect_thread(void *ud)
{
    start_t *st = ud;
    server_t *s = st->s;
    int gen = st->gen;
    free(st);
    int current;
    char *err = NULL;
    int rc = 0;
    if (!is_current(s, gen)) return NULL;
    if (s->transport == TR_STDIO) rc = stdio_start(s, gen, &err);
    else if (s->transport == TR_SSE) rc = sse_start(s, gen, &err);
    if (rc < 0) goto fail;

    if (handshake(s, &err) < 0) goto fail;
    int n = list_tools(s, &err);
    if (n < 0) goto fail;
    if (is_current(s, gen) && s->state == MCP_CONNECTING) set_status(s, MCP_READY, NULL, n);
    return NULL;

fail:
    current = is_current(s, gen);
    if (current) {
        if (s->state == MCP_FAILED) {
            /* the transport already reported why (process ended) */
        } else {
            char *tail = s->transport == TR_STDIO ? log_tail(s, 400) : NULL;
            char *msg = tail ? xasprintf("%s; stderr: %s", err ? err : "failed", tail)
                             : xstrdup(err ? err : "failed");
            free(tail);
            logmsg("mcp %s: %s", sname(s), msg);
            set_status(s, MCP_FAILED, msg, 0);
            free(msg);
            pthread_mutex_lock(&mu);
            s->stopping = 1; /* the transport's own failure report is moot */
            pending_fail_all(s, "connection failed");
            pthread_mutex_unlock(&mu);
            transport_close(s);
        }
    }
    free(err);
    return NULL;
}

/* the state is CONNECTING when this returns, so mcp_all_settled() and a
 * stop right after it see the connection attempt */
static void start_server(server_t *s)
{
    start_t *st = xmalloc(sizeof(*st));
    st->s = s;
    pthread_mutex_lock(&mu);
    st->gen = ++s->gen;
    s->stopping = 0;
    free(s->proto);
    s->proto = NULL;
    free(s->session_id);
    s->session_id = NULL;
    s->expired = 0;
    pthread_mutex_unlock(&mu);
    set_status(s, MCP_CONNECTING, NULL, 0);
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, connect_thread, st) != 0) {
        free(st);
        set_status(s, MCP_FAILED, "cannot start a thread", 0);
    }
    pthread_attr_destroy(&at);
}

/* the transport and the expanded URL from the configuration, before a
 * connect (the settings may have changed them) */
static void server_prepare(server_t *s)
{
    const char *ty = s->cf->type;
    if (ty && str_ieq(ty, "sse")) s->transport = TR_SSE;
    else if (ty && (str_ieq(ty, "http") || str_ieq(ty, "streamable-http") || str_ieq(ty, "streamable_http")))
        s->transport = TR_HTTP;
    else if (ty && str_ieq(ty, "stdio")) s->transport = TR_STDIO;
    else s->transport = s->cf->command ? TR_STDIO : TR_HTTP;
    s->url = s->cf->url ? env_expand(s->cf->url) : NULL;
}

/* connect it unless it is disabled or incomplete */
static void server_go(server_t *s)
{
    if (s->cf->disabled || s->cf->removed) return;
    server_prepare(s);
    if (s->transport == TR_STDIO && str_empty(s->cf->command)) {
        set_status(s, MCP_FAILED, "no command configured", 0);
        return;
    }
    if (s->transport != TR_STDIO && str_empty(s->url)) {
        set_status(s, MCP_FAILED, "no url configured", 0);
        return;
    }
    start_server(s);
}

/* a server for every configured slot (CF.mcps has MCP_MAX slots, so the
 * cf pointers stay valid; servers never moves either: pending calls and
 * tools point into it) */
static void sync_servers(void)
{
    if (!servers) servers = xcalloc(MCP_MAX, sizeof(server_t));
    while (nservers < CF.nmcps && nservers < MCP_MAX) {
        server_t *s = &servers[nservers];
        s->idx = nservers;
        s->cf = &CF.mcps[nservers];
        s->in_fd = -1;
        pthread_mutex_init(&s->wmu, NULL);
        app_lock();
        nservers++;
        app_unlock();
    }
}

void mcp_start_all(void)
{
    signal(SIGPIPE, SIG_IGN);
    sync_servers();
    for (int i = 0; i < nservers; i++) server_go(&servers[i]);
}

static void stop_server(server_t *s)
{
    pthread_mutex_lock(&mu);
    s->stopping = 1;
    s->gen++;
    pending_fail_all(s, "the server was stopped");
    pthread_mutex_unlock(&mu);
    char *origin = xasprintf("mcp:%s", sname(s));
    tools_unregister_origin(origin);
    free(origin);
    transport_close(s);
}

void mcp_stop_all(void)
{
    for (int i = 0; i < nservers; i++) {
        server_t *s = &servers[i];
        if (s->state == MCP_OFF) continue;
        stop_server(s);
        set_status(s, MCP_OFF, NULL, 0);
    }
}

void mcp_restart(const char *name)
{
    for (int i = 0; i < nservers; i++) {
        server_t *s = &servers[i];
        if (s->cf->removed || strcmp(sname(s), name)) continue;
        mcp_server_stop(i);
        server_go(s);
    }
}

void mcp_server_stop(int i)
{
    if (i < 0 || i >= nservers) return;
    server_t *s = &servers[i];
    if (s->state != MCP_OFF) stop_server(s);
    set_status(s, MCP_OFF, NULL, 0);
}

void mcp_server_start(int i)
{
    signal(SIGPIPE, SIG_IGN);
    sync_servers();
    if (i < 0 || i >= nservers) return;
    mcp_server_stop(i);
    server_go(&servers[i]);
}

/* ======================================================================
 * status
 * ====================================================================== */

int mcp_count(void) { return nservers; }
int mcp_removed(int i) { return i < 0 || i >= nservers || servers[i].cf->removed; }
const char *mcp_name(int i) { return i >= 0 && i < nservers ? sname(&servers[i]) : ""; }
int mcp_state(int i) { return i >= 0 && i < nservers ? servers[i].state : MCP_OFF; }
int mcp_tool_count(int i) { return i >= 0 && i < nservers ? servers[i].ntools : 0; }
const char *mcp_error(int i) { return i >= 0 && i < nservers ? servers[i].error : NULL; }

int mcp_all_settled(void)
{
    int r = 1;
    app_lock();
    for (int i = 0; i < nservers; i++)
        if (servers[i].state == MCP_CONNECTING) r = 0;
    app_unlock();
    return r;
}
