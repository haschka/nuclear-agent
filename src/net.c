/* net.c - HTTP over libcurl and a server-sent events parser */
#define _GNU_SOURCE
#include "net.h"

#include <ctype.h>
#include <curl/curl.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

void net_global_init(void) { curl_global_init(CURL_GLOBAL_DEFAULT); }

typedef struct {
    http_resp *r;
    strbuf body;
    size_t max;
    volatile int *cancel;
    http_chunk_fn fn;
    void *ud;
    int stopped;
    CURL *h;
    int decided, pass; /* stream mode: body goes to fn (2xx) or is kept */
} xfer_t;

static size_t on_header(char *buf, size_t sz, size_t n, void *ud)
{
    xfer_t *x = ud;
    size_t len = sz * n;
    char *line = xstrndup(buf, len);
    str_trim(line);
    if (str_starts(line, "HTTP/")) {
        /* a new response (after a redirect or 100 Continue) */
        sl_free(&x->r->headers);
        free(line);
        return len;
    }
    char *colon = strchr(line, ':');
    if (colon) {
        for (char *p = line; p < colon; p++) *p = (char)tolower((unsigned char)*p);
        char *v = colon + 1;
        while (*v == ' ') v++;
        char *h = xasprintf("%.*s: %s", (int)(colon - line), line, v);
        sl_push_own(&x->r->headers, h);
        if (!strncmp(line, "content-type", 12) && colon - line == 12) {
            free(x->r->content_type);
            char *ct = xstrdup(v);
            char *semi = strchr(ct, ';');
            if (semi) *semi = 0;
            str_trim(ct);
            for (char *p = ct; *p; p++) *p = (char)tolower((unsigned char)*p);
            x->r->content_type = ct;
        }
    }
    free(line);
    return len;
}

static size_t on_body(char *buf, size_t sz, size_t n, void *ud)
{
    xfer_t *x = ud;
    size_t len = sz * n;
    if (x->cancel && *x->cancel) return 0;
    if (x->fn) {
        if (!x->decided) {
            long st = 0;
            curl_easy_getinfo(x->h, CURLINFO_RESPONSE_CODE, &st);
            x->pass = st >= 200 && st < 300;
            x->decided = 1;
        }
        if (x->pass) {
            if (x->fn(x->ud, buf, len)) {
                x->stopped = 1;
                return 0;
            }
            return len;
        }
    }
    if (x->max && x->body.len + len > x->max) {
        size_t take = x->max > x->body.len ? x->max - x->body.len : 0;
        sb_addn(&x->body, buf, take);
        x->r->truncated = 1;
        return 0;
    }
    sb_addn(&x->body, buf, len);
    return len;
}

static int on_progress(void *ud, curl_off_t a, curl_off_t b, curl_off_t c, curl_off_t d)
{
    (void)a, (void)b, (void)c, (void)d;
    xfer_t *x = ud;
    return x->cancel && *x->cancel ? 1 : 0;
}

/* curl_easy_perform with the cancel flag looked at every 200 ms in every
 * phase: libcurl calls the progress function only now and then, not at
 * all while a TLS handshake hangs, so C-g (and quitting, which waits for
 * the agents) would wait for the connect timeout */
static CURLcode run_transfer(CURL *h, xfer_t *x)
{
    CURLM *m = curl_multi_init();
    if (!m) return curl_easy_perform(h);
    if (curl_multi_add_handle(m, h) != CURLM_OK) {
        curl_multi_cleanup(m);
        return curl_easy_perform(h);
    }
    CURLcode rc = CURLE_OK;
    int running = 1;
    for (;;) {
        if (curl_multi_perform(m, &running) != CURLM_OK) {
            rc = CURLE_FAILED_INIT;
            break;
        }
        if (!running) {
            int q;
            CURLMsg *msg;
            while ((msg = curl_multi_info_read(m, &q)))
                if (msg->msg == CURLMSG_DONE && msg->easy_handle == h) rc = msg->data.result;
            break;
        }
        if (x->cancel && *x->cancel) {
            rc = CURLE_ABORTED_BY_CALLBACK;
            break;
        }
        curl_multi_poll(m, NULL, 0, 200, NULL);
    }
    curl_multi_remove_handle(m, h);
    curl_multi_cleanup(m);
    return rc;
}

static size_t url_server(const char *u, const char **host)
{
    const char *p = strstr(u, "://");
    *host = p ? p + 3 : u;
    size_t n = strcspn(*host, "/?#");
    const char *at = memchr(*host, '@', n); /* user:password@ */
    if (at) {
        n -= (size_t)(at + 1 - *host);
        *host = at + 1;
    }
    if (n > 4 && !strncasecmp(*host, "www.", 4)) {
        *host += 4;
        n -= 4;
    }
    /* the port of the scheme */
    if (!strncasecmp(u, "http://", 7) && n > 3 && !memcmp(*host + n - 3, ":80", 3)) n -= 3;
    if (!strncasecmp(u, "https://", 8) && n > 4 && !memcmp(*host + n - 4, ":443", 4)) n -= 4;
    return n;
}

int url_same_server(const char *from, const char *to)
{
    const char *a, *b;
    size_t na = url_server(from, &a), nb = url_server(to, &b);
    if (na != nb || strncasecmp(a, b, na)) return 0;
    int sa = !strncasecmp(from, "https://", 8), sb = !strncasecmp(to, "https://", 8);
    return sa == sb || sb; /* never from https to http */
}

static int perform(const char *method, const char *url, const char *const *headers, const char *body,
                   size_t blen, long timeout_ms, long connect_s, long idle_s, xfer_t *x)
{
    http_resp *r = x->r;
    CURL *h = curl_easy_init();
    if (!h) {
        r->err = xstrdup("curl_easy_init failed");
        return -1;
    }
    x->h = h;
    char errbuf[CURL_ERROR_SIZE] = "";
    struct curl_slist *hl = NULL;
    for (int i = 0; headers && headers[i]; i++) hl = curl_slist_append(hl, headers[i]);
    hl = curl_slist_append(hl, "Expect:");
    curl_easy_setopt(h, CURLOPT_URL, url);
    curl_easy_setopt(h, CURLOPT_HTTPHEADER, hl);
    curl_easy_setopt(h, CURLOPT_USERAGENT, "nuclear-agent/" NA_VERSION);
    curl_easy_setopt(h, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(h, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(h, CURLOPT_ERRORBUFFER, errbuf);
    curl_easy_setopt(h, CURLOPT_HEADERFUNCTION, on_header);
    curl_easy_setopt(h, CURLOPT_HEADERDATA, x);
    curl_easy_setopt(h, CURLOPT_WRITEFUNCTION, on_body);
    curl_easy_setopt(h, CURLOPT_WRITEDATA, x);
    curl_easy_setopt(h, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(h, CURLOPT_XFERINFOFUNCTION, on_progress);
    curl_easy_setopt(h, CURLOPT_XFERINFODATA, x);
    curl_easy_setopt(h, CURLOPT_CONNECTTIMEOUT, connect_s > 0 ? connect_s : 20L);
    curl_easy_setopt(h, CURLOPT_TCP_KEEPALIVE, 1L);
    if (timeout_ms > 0) curl_easy_setopt(h, CURLOPT_TIMEOUT_MS, timeout_ms);
    if (idle_s > 0) {
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_LIMIT, 1L);
        curl_easy_setopt(h, CURLOPT_LOW_SPEED_TIME, idle_s);
    }
    if (!strcmp(method, "POST")) {
        curl_easy_setopt(h, CURLOPT_POST, 1L);
        curl_easy_setopt(h, CURLOPT_POSTFIELDS, body ? body : "");
        curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)(body ? blen : 0));
    } else if (!strcmp(method, "GET")) {
        curl_easy_setopt(h, CURLOPT_HTTPGET, 1L);
    } else {
        curl_easy_setopt(h, CURLOPT_CUSTOMREQUEST, method);
        if (body) {
            curl_easy_setopt(h, CURLOPT_POSTFIELDS, body);
            curl_easy_setopt(h, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)blen);
        }
    }
    long status = 0;
    CURLcode rc;
    for (int hops = 0;; hops++) {
        rc = run_transfer(h, x);
        status = 0;
        curl_easy_getinfo(h, CURLINFO_RESPONSE_CODE, &status);
        char *to = NULL, *from = NULL;
        if (rc != CURLE_OK || status < 300 || status > 399 || hops >= 8) break;
        curl_easy_getinfo(h, CURLINFO_REDIRECT_URL, &to);
        curl_easy_getinfo(h, CURLINFO_EFFECTIVE_URL, &from);
        if (!to || !from) break;
        if (!url_same_server(from, to)) {
            r->moved = xstrdup(to);
            break;
        }
        char *next = xstrdup(to); /* setting the URL may free it */
        curl_easy_setopt(h, CURLOPT_URL, next);
        free(next);
        if (status == 303) curl_easy_setopt(h, CURLOPT_HTTPGET, 1L);
        sb_clear(&x->body);
        x->decided = 0;
    }
    r->status = status;
    int ret = 0;
    if (rc != CURLE_OK && !(rc == CURLE_WRITE_ERROR && (x->stopped || r->truncated))) {
        if (x->cancel && *x->cancel) r->err = xstrdup("cancelled");
        else if (rc == CURLE_OPERATION_TIMEDOUT)
            r->err = xasprintf("timed out%s%s", *errbuf ? ": " : "", errbuf);
        else r->err = xstrdup(*errbuf ? errbuf : curl_easy_strerror(rc));
        ret = status ? 0 : -1;
        if (!status) r->status = 0;
    }
    curl_slist_free_all(hl);
    curl_easy_cleanup(h);
    r->len = x->body.len;
    r->body = sb_steal(&x->body);
    return ret;
}

int http_request(const char *method, const char *url, const char *const *headers,
                 const char *body, size_t blen, int timeout_ms, size_t max_bytes,
                 volatile int *cancel, http_resp *r)
{
    memset(r, 0, sizeof(*r));
    sl_init(&r->headers);
    xfer_t x = {.r = r, .max = max_bytes, .cancel = cancel};
    sb_init(&x.body);
    return perform(method, url, headers, body, blen, timeout_ms, 20, 0, &x);
}

int http_stream(const char *method, const char *url, const char *const *headers,
                const char *body, size_t blen, int connect_timeout_s, int idle_timeout_s,
                volatile int *cancel, http_chunk_fn fn, void *ud, http_resp *r)
{
    return http_stream_for(method, url, headers, body, blen, connect_timeout_s, idle_timeout_s, 0, cancel, fn, ud, r);
}

int http_stream_for(const char *method, const char *url, const char *const *headers,
                    const char *body, size_t blen, int connect_timeout_s, int idle_timeout_s, int total_ms,
                    volatile int *cancel, http_chunk_fn fn, void *ud, http_resp *r)
{
    memset(r, 0, sizeof(*r));
    sl_init(&r->headers);
    xfer_t x = {.r = r, .max = 1 << 20, .cancel = cancel, .fn = fn, .ud = ud};
    sb_init(&x.body);
    return perform(method, url, headers, body, blen, total_ms, connect_timeout_s, idle_timeout_s, &x);
}

const char *http_header(const http_resp *r, const char *name)
{
    size_t n = strlen(name);
    for (size_t i = 0; i < r->headers.n; i++) {
        const char *h = r->headers.v[i];
        if (!strncasecmp(h, name, n) && h[n] == ':') return h + n + 2;
    }
    return NULL;
}

void http_resp_free(http_resp *r)
{
    free(r->body);
    free(r->content_type);
    free(r->err);
    free(r->moved);
    sl_free(&r->headers);
    memset(r, 0, sizeof(*r));
}

/* ---- SSE --------------------------------------------------------------- */

void sse_init(sse_parser *p, sse_event_fn fn, void *ud)
{
    memset(p, 0, sizeof(*p));
    sb_init(&p->line);
    sb_init(&p->data);
    p->fn = fn;
    p->ud = ud;
}

static void sse_dispatch(sse_parser *p)
{
    if (p->data.len || p->event) {
        /* the data ends with the newline added after each data line */
        if (p->data.len && p->data.s[p->data.len - 1] == '\n') p->data.s[--p->data.len] = 0;
        p->fn(p->ud, p->event ? p->event : "message", sb_str(&p->data), p->id);
    }
    sb_clear(&p->data);
    free(p->event);
    p->event = NULL;
}

static void sse_line(sse_parser *p, char *l, size_t n)
{
    if (n && l[n - 1] == '\r') l[--n] = 0;
    if (!n) {
        sse_dispatch(p);
        return;
    }
    if (l[0] == ':') return;
    char *colon = memchr(l, ':', n);
    const char *field = l, *val = "";
    if (colon) {
        *colon = 0;
        val = colon + 1;
        if (*val == ' ') val++;
    }
    if (!strcmp(field, "data")) {
        sb_add(&p->data, val);
        sb_addc(&p->data, '\n');
    } else if (!strcmp(field, "event")) {
        free(p->event);
        p->event = xstrdup(val);
    } else if (!strcmp(field, "id")) {
        free(p->id);
        p->id = xstrdup(val);
    }
}

void sse_feed(sse_parser *p, const char *s, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int lf_of_crlf = s[i] == '\n' && p->cr;
        p->cr = s[i] == '\r';
        if (lf_of_crlf) continue;
        if (s[i] == '\n' || s[i] == '\r') {
            char *l = p->line.s ? p->line.s : (char *)"";
            size_t len = p->line.len;
            if (!p->begun && len >= 3 && !memcmp(l, "\xef\xbb\xbf", 3)) l += 3, len -= 3; /* a BOM */
            p->begun = 1;
            sse_line(p, l, len);
            sb_clear(&p->line);
        } else {
            sb_addc(&p->line, s[i]);
        }
    }
}

void sse_finish(sse_parser *p)
{
    if (p->line.len) {
        sse_line(p, p->line.s, p->line.len);
        sb_clear(&p->line);
    }
    sse_dispatch(p);
}

void sse_free(sse_parser *p)
{
    sb_free(&p->line);
    sb_free(&p->data);
    free(p->event);
    free(p->id);
}
