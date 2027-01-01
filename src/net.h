/* net.h - HTTP over libcurl (blocking, thread safe, cancellable) and a
 * server-sent events parser */
#ifndef NA_NET_H
#define NA_NET_H

#include <stddef.h>
#include "util.h"

typedef struct {
    long status;        /* HTTP status, 0 if no response */
    char *body;         /* NUL terminated (may contain binary data) */
    size_t len;
    char *content_type; /* lower case, without parameters */
    strlist headers;    /* "name: value" with the name in lower case */
    char *err;          /* transport error text, NULL if a response came */
    int truncated;      /* body longer than max_bytes */
    char *moved;        /* a redirect to another server that was not followed: its URL */
} http_resp;

/* call once from main before threads start */
void net_global_init(void);

/* Redirects are followed on the same server only, and the method is kept:
 * the headers may hold keys, and the user agreed to one server.
 * headers: NULL terminated "Name: value" list (may be NULL). timeout_ms
 * is for the whole transfer (0 = none). Returns 0 if a response arrived
 * (any status), -1 on a transport error (r->err set) */
int http_request(const char *method, const char *url, const char *const *headers,
                 const char *body, size_t blen, int timeout_ms, size_t max_bytes,
                 volatile int *cancel, http_resp *r);

/* scheme, host and port of two URLs are the same (also with and without
 * "www.", and from http to https) */
int url_same_server(const char *from, const char *to);

/* chunk callback for streaming; return non-zero to stop the transfer */
typedef int (*http_chunk_fn)(void *ud, const char *data, size_t n);

/* like http_request, but the body of a 2xx response goes to fn as it
 * arrives. idle_timeout_s: abort when nothing arrives for that long
 * (0 = never). The body of an error response is collected in r->body. */
int http_stream(const char *method, const char *url, const char *const *headers,
                const char *body, size_t blen, int connect_timeout_s, int idle_timeout_s,
                volatile int *cancel, http_chunk_fn fn, void *ud, http_resp *r);
/* ... with a limit for the whole transfer too (0 = none) */
int http_stream_for(const char *method, const char *url, const char *const *headers,
                    const char *body, size_t blen, int connect_timeout_s, int idle_timeout_s, int total_ms,
                    volatile int *cancel, http_chunk_fn fn, void *ud, http_resp *r);

/* response header value (case-insensitive name), NULL if absent */
const char *http_header(const http_resp *r, const char *name);
void http_resp_free(http_resp *r);

/* ---- server-sent events ----------------------------------------------- */
typedef void (*sse_event_fn)(void *ud, const char *event, const char *data, const char *id);
typedef struct {
    strbuf line, data;
    char *event, *id;
    int cr, begun; /* the last byte was a CR; a line has been read */
    sse_event_fn fn;
    void *ud;
} sse_parser;
void sse_init(sse_parser *p, sse_event_fn fn, void *ud);
void sse_feed(sse_parser *p, const char *s, size_t n);
void sse_finish(sse_parser *p); /* dispatch a pending event at end of stream */
void sse_free(sse_parser *p);

#endif
