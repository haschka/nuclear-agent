/* llm.c - OpenAI-compatible chat completions with streaming
 *
 * The stream is read as server-sent events. Each chunk's delta may carry
 * reasoning (reasoning_content, reasoning, reasoning_text), answer text
 * (content) and tool calls (tool_calls, by index, with the arguments in
 * pieces). Servers differ in which they use, and a model's chat template
 * decides whether thinking comes in a separate field or inline between
 * <think> and </think> in the content (or, when the template opened the
 * block itself, as text followed by a bare </think>). Tool calls that a
 * server failed to parse arrive as Qwen-style text in the content; the
 * text after "<tool_call>" (or "<function=") is held back, counted as
 * hidden tokens, and parsed into calls at the end. */
#define _GNU_SOURCE
#include "llm.h"
#include "net.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* ======================================================================
 * text-form tool calls
 * ====================================================================== */

/* the JSON schema type of a parameter of a tool, NULL if unknown */
static const char *param_type(json_object *tools, const char *fn, const char *param)
{
    if (!tools) return NULL;
    for (size_t i = 0; i < json_object_array_length(tools); i++) {
        json_object *t = json_object_array_get_idx(tools, i);
        json_object *f = jget(t, "function");
        const char *n = jstr(f, "name");
        if (!n || strcmp(n, fn)) continue;
        json_object *props = jget(jget(f, "parameters"), "properties");
        json_object *p = jget(props, param);
        json_object *ty = jget(p, "type");
        if (ty && json_object_is_type(ty, json_type_string)) return json_object_get_string(ty);
        if (ty && json_object_is_type(ty, json_type_array) && json_object_array_length(ty))
            return json_object_get_string(json_object_array_get_idx(ty, 0));
        return NULL;
    }
    return NULL;
}

/* a parameter value of the XML form as JSON: by the schema type, else a
 * guess (numbers, booleans, arrays and objects that parse) */
static json_object *param_value(const char *type, const char *v)
{
    if (type && !strcmp(type, "string")) return json_object_new_string(v);
    char *t = xstrdup(v);
    str_trim(t);
    json_object *o = NULL;
    if (type || *t == '[' || *t == '{' || !strcmp(t, "true") || !strcmp(t, "false") ||
        !strcmp(t, "null") || ((*t == '-' || isdigit((unsigned char)*t)) && strspn(t, "-+.0123456789eE") == strlen(t))) {
        o = jparse(t, NULL);
        if (!o && type && (!strcmp(type, "boolean"))) o = json_object_new_boolean(str_ieq(t, "true") || !strcmp(t, "1"));
    }
    free(t);
    return o ? o : json_object_new_string(v);
}

/* strip exactly one newline at the start and at the end (the template
 * puts the value on lines of its own) */
static char *strip_nl(const char *s, size_t n)
{
    if (n && s[0] == '\n') s++, n--;
    if (n && s[n - 1] == '\n') n--;
    return xstrndup(s, n);
}

/* one <function=name>...</function> body */
static int parse_xml_call(const char *p, const char *end, json_object *tools, toolcall_t *tc)
{
    const char *eq = strstr(p, "<function=");
    if (!eq || eq >= end) return 0;
    const char *ns = eq + 10, *ne = ns;
    while (ne < end && *ne != '>' && *ne != '\n') ne++;
    char *name = xstrndup(ns, (size_t)(ne - ns));
    str_trim(name);
    json_object *args = json_object_new_object();
    const char *q = ne < end ? ne + 1 : end;
    for (;;) {
        const char *ps = strstr(q, "<parameter=");
        if (!ps || ps >= end) break;
        const char *pn = ps + 11, *pe = pn;
        while (pe < end && *pe != '>' && *pe != '\n') pe++;
        char *pname = xstrndup(pn, (size_t)(pe - pn));
        str_trim(pname);
        const char *vs = pe < end ? pe + 1 : end;
        const char *ve = strstr(vs, "</parameter>");
        const char *next_p = strstr(vs, "<parameter=");
        const char *fend = strstr(vs, "</function>");
        /* a missing </parameter>: the value ends where the next one starts */
        if (!ve || ve > end || (next_p && next_p < ve)) ve = next_p && next_p < end ? next_p : (fend && fend < end ? fend : end);
        char *val = strip_nl(vs, (size_t)(ve - vs));
        json_object_object_add(args, pname, param_value(param_type(tools, name, pname), val));
        free(val);
        free(pname);
        q = ve;
        if (!strncmp(q, "</parameter>", 12)) q += 12;
    }
    tc->name = name;
    sb_init(&tc->args);
    sb_add(&tc->args, jtext(args));
    json_object_put(args);
    return 1;
}

/* {"name": ..., "arguments": {...}} */
static int parse_json_call(const char *p, const char *end, toolcall_t *tc)
{
    char *body = xstrndup(p, (size_t)(end - p));
    json_object *o = jparse_lenient(body);
    free(body);
    if (!o) return 0;
    const char *name = jstr(o, "name");
    json_object *fn = jget(o, "function");
    if (!name && fn) name = json_object_is_type(fn, json_type_string) ? json_object_get_string(fn) : jstr(fn, "name");
    if (!name) {
        json_object_put(o);
        return 0;
    }
    json_object *args = jget(o, "arguments");
    if (!args) args = jget(o, "parameters");
    if (!args && fn) args = jget(fn, "arguments");
    tc->name = xstrdup(name);
    sb_init(&tc->args);
    if (args && json_object_is_type(args, json_type_string)) sb_add(&tc->args, json_object_get_string(args));
    else if (args) sb_add(&tc->args, jtext(args));
    else sb_add(&tc->args, "{}");
    json_object_put(o);
    return 1;
}

static void push_call(toolcall_t **calls, int *ncalls, toolcall_t t)
{
    *calls = xrealloc(*calls, sizeof(toolcall_t) * (size_t)(*ncalls + 1));
    t.id = rand_id("call_");
    (*calls)[(*ncalls)++] = t;
}

/* the end of the JSON value at p (after its last byte), or the end of the
 * text when it is not closed */
static const char *json_end(const char *p)
{
    int depth = 0, str = 0;
    for (; *p; p++) {
        if (str) {
            if (*p == '\\' && p[1]) p++;
            else if (*p == '"') str = 0;
        } else if (*p == '"') str = 1;
        else if (*p == '{' || *p == '[') depth++;
        else if ((*p == '}' || *p == ']') && --depth <= 0) return p + 1;
    }
    return p;
}

/* Mistral's forms: [TOOL_CALLS]name[ARGS]{...} (also with [CALL_ID]id, or
 * without [ARGS]), repeated per call, and the older
 * [TOOL_CALLS][{"name": ..., "arguments": {...}}, ...] */
static int parse_mistral_calls(const char *p, toolcall_t **calls, int *ncalls)
{
    int found = 0;
    while ((p = strstr(p, "[TOOL_CALLS]"))) {
        p += 12;
        while (isspace((unsigned char)*p)) p++;
        toolcall_t t;
        if (*p == '[' && p[1 + strspn(p + 1, " \n\t")] == '{') {
            const char *e = json_end(p);
            char *body = xstrndup(p, (size_t)(e - p));
            json_object *arr = jparse(body, NULL);
            free(body);
            for (size_t i = 0; arr && json_object_is_type(arr, json_type_array) && i < json_object_array_length(arr); i++) {
                const char *one = jtext(json_object_array_get_idx(arr, i));
                memset(&t, 0, sizeof(t));
                if (parse_json_call(one, one + strlen(one), &t)) push_call(calls, ncalls, t), found++;
            }
            if (arr) json_object_put(arr);
            p = e;
            continue;
        }
        size_t nl = strcspn(p, "[{ \n\t");
        const char *b = strchr(p, '{'), *again = strstr(p, "[TOOL_CALLS]");
        if (!nl || !b || (again && b > again)) continue;
        const char *e = json_end(b);
        memset(&t, 0, sizeof(t));
        t.name = xstrndup(p, nl);
        sb_init(&t.args);
        sb_addn(&t.args, b, (size_t)(e - b));
        push_call(calls, ncalls, t);
        found++;
        p = e;
    }
    return found;
}

int llm_parse_text_calls(char **content, json_object *tools, toolcall_t **calls, int *ncalls)
{
    char *c = *content;
    if (!c) return 0;
    char *mc = strstr(c, "[TOOL_CALLS]");
    if (mc && !strstr(c, "<tool_call>") && !strstr(c, "<function=")) {
        int n = parse_mistral_calls(mc, calls, ncalls);
        if (n) {
            while (mc > c && isspace((unsigned char)mc[-1])) mc--;
            *mc = 0;
        }
        return n;
    }
    const char *first = NULL;
    const char *tc = strstr(c, "<tool_call>");
    const char *fc = strstr(c, "<function=");
    first = tc && (!fc || tc < fc) ? tc : fc;
    if (!first) return 0;
    int found = 0;
    const char *p = first;
    while (p && *p) {
        const char *blk_start, *blk_end, *next;
        if (!strncmp(p, "<tool_call>", 11)) {
            blk_start = p + 11;
            const char *close = strstr(blk_start, "</tool_call>");
            blk_end = close ? close : blk_start + strlen(blk_start);
            next = close ? close + 12 : blk_end;
        } else {
            blk_start = p;
            const char *close = strstr(blk_start, "</function>");
            blk_end = close ? close + 11 : blk_start + strlen(blk_start);
            next = blk_end;
        }
        toolcall_t t;
        memset(&t, 0, sizeof(t));
        const char *s = blk_start;
        while (s < blk_end && isspace((unsigned char)*s)) s++;
        int ok = 0;
        if (s < blk_end && *s == '{') ok = parse_json_call(s, blk_end, &t);
        else ok = parse_xml_call(s, blk_end, tools, &t);
        if (ok) {
            push_call(calls, ncalls, t);
            found++;
        }
        /* the next block */
        const char *a = strstr(next, "<tool_call>"), *b = strstr(next, "<function=");
        p = a && (!b || a < b) ? a : b;
    }
    if (found) {
        /* the content is what came before the first call */
        size_t keep = (size_t)(first - c);
        while (keep && isspace((unsigned char)c[keep - 1])) keep--;
        c[keep] = 0;
    }
    return found;
}

char *llm_tools_prompt(json_object *tools)
{
    strbuf b;
    sb_init(&b);
    sb_add(&b, "# Tools\n\nYou may call one or more functions to assist with the user query.\n\n"
               "You are provided with function signatures within <tools></tools> XML tags:\n<tools>");
    for (size_t i = 0; tools && i < json_object_array_length(tools); i++) {
        sb_addc(&b, '\n');
        sb_add(&b, jtext(json_object_array_get_idx(tools, i)));
    }
    sb_add(&b, "\n</tools>\n\nFor each function call, return a json object with function name and "
               "arguments within <tool_call></tool_call> XML tags:\n<tool_call>\n"
               "{\"name\": <function-name>, \"arguments\": <args-json-object>}\n</tool_call>");
    return sb_steal(&b);
}

/* ======================================================================
 * streaming
 * ====================================================================== */

enum { M_CONTENT = 0, M_THINK, M_CALLS };

typedef struct {
    const llm_cb *cb;
    llm_result *r;
    json_object *tools;
    sse_parser sse;
    strbuf raw;        /* all content text as received */
    size_t pos;        /* processed up to here */
    int mode;
    size_t calls_at;   /* offset in raw where text-form calls start */
    strbuf content;    /* the answer as reported */
    strbuf reasoning;  /* the reasoning as reported */
    int saw_reasoning_field;
    int mistral_think; /* the open block is [THINK]...[/THINK] */
    int thought;       /* a thinking block was closed */
    int native_calls;  /* tool_calls deltas seen */
    int done;
    strbuf err;        /* an error object in the stream */
} stream_t;

static void emit_content(stream_t *s, const char *p, size_t n)
{
    if (!n) return;
    sb_addn(&s->content, p, n);
    if (s->cb->on_content) s->cb->on_content(s->cb->ud, p, n);
}

static void emit_reasoning(stream_t *s, const char *p, size_t n)
{
    if (!n) return;
    sb_addn(&s->reasoning, p, n);
    if (s->cb->on_reasoning) s->cb->on_reasoning(s->cb->ud, p, n);
}

/* the length of the longest suffix of p[0..n) that is a proper prefix of
 * one of the tags */
static size_t holdback(const char *p, size_t n, const char *const *tags)
{
    size_t best = 0;
    for (int i = 0; tags[i]; i++) {
        size_t tl = strlen(tags[i]);
        for (size_t k = tl - 1; k > best; k--)
            if (k <= n && !memcmp(p + n - k, tags[i], k)) {
                best = k;
                break;
            }
    }
    return best;
}

static const char *find_n(const char *p, size_t n, const char *tag)
{
    size_t tl = strlen(tag);
    if (n < tl) return NULL;
    return memmem(p, n, tag, tl);
}

static int only_space(const char *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!isspace((unsigned char)p[i])) return 0;
    return 1;
}

/* process the raw content from s->pos; final: no more will come */
static void process_content(stream_t *s, int final)
{
    for (;;) {
        const char *p = s->raw.s + s->pos;
        size_t n = s->raw.len - s->pos;
        if (!n) return;
        if (s->mode == M_CALLS) {
            s->pos = s->raw.len;
            return;
        }
        if (s->mode == M_THINK) {
            const char *tag = s->mistral_think ? "[/THINK]" : "</think>"; /* both 8 bytes */
            const char *e = find_n(p, n, tag);
            if (e) {
                emit_reasoning(s, p, (size_t)(e - p));
                s->pos += (size_t)(e - p) + 8;
                s->mode = M_CONTENT;
                s->thought = 1;
                continue;
            }
            const char *const t[] = {tag, NULL};
            size_t hb = final ? 0 : holdback(p, n, t);
            emit_reasoning(s, p, n - hb);
            s->pos += n - hb;
            return;
        }
        /* M_CONTENT */
        const char *th = !s->content.len && !s->saw_reasoning_field ? find_n(p, n, "<think>") : NULL;
        const char *mth = !s->content.len && !s->saw_reasoning_field ? find_n(p, n, "[THINK]") : NULL;
        int mistral = mth && (!th || mth < th);
        if (mistral) th = mth;
        if (th && !only_space(p, (size_t)(th - p))) th = NULL;
        /* a bare </think> ends a block the template opened; after a block
         * that was closed it is text (an answer about such tags) */
        const char *eth = !s->saw_reasoning_field && !s->thought ? find_n(p, n, "</think>") : NULL;
        const char *tc = find_n(p, n, "<tool_call>");
        const char *fc = find_n(p, n, "<function=");
        const char *call = tc && (!fc || tc < fc) ? tc : fc;
        const char *mc = find_n(p, n, "[TOOL_CALLS]");
        if (mc && (!call || mc < call)) call = mc;
        if (s->native_calls) call = NULL; /* the server parses: text is text */
        const char *first = NULL;
        int which = 0;
        if (th) first = th, which = 1;
        if (eth && (!first || eth < first)) first = eth, which = 2;
        if (call && (!first || call < first)) first = call, which = 3;
        if (which == 1) {
            s->pos += (size_t)(th - p) + 7; /* both tags have 7 bytes */
            s->mode = M_THINK;
            s->mistral_think = mistral;
            continue;
        }
        if (which == 2) {
            /* everything reported as answer so far was reasoning */
            strbuf moved;
            sb_init(&moved);
            sb_add(&moved, sb_str(&s->content));
            sb_addn(&moved, p, (size_t)(eth - p));
            sb_add(&s->reasoning, sb_str(&moved));
            sb_clear(&s->content);
            sb_free(&moved);
            if (s->cb->on_replace) s->cb->on_replace(s->cb->ud, "", sb_str(&s->reasoning));
            s->pos += (size_t)(eth - p) + 8;
            s->thought = 1;
            /* skip the blank line after the block */
            while (s->pos < s->raw.len && s->raw.s[s->pos] == '\n') s->pos++;
            continue;
        }
        if (which == 3) {
            emit_content(s, p, (size_t)(call - p));
            s->calls_at = s->pos + (size_t)(call - p);
            s->pos = s->raw.len;
            s->mode = M_CALLS;
            return;
        }
        static const char *const tags[] = {"<think>", "</think>", "<tool_call>", "<function=", "[THINK]", "[TOOL_CALLS]", NULL};
        size_t hb = final ? 0 : holdback(p, n, tags);
        /* leading blank lines of an answer are noise */
        if (!s->content.len) {
            size_t k = 0;
            while (k < n - hb && (p[k] == '\n' || p[k] == '\r')) k++;
            s->pos += k;
            p += k;
            n -= k;
            if (n < hb) hb = n;
        }
        emit_content(s, p, n - hb);
        s->pos += n - hb;
        return;
    }
}

static void add_tool_delta(stream_t *s, json_object *tcs)
{
    llm_result *r = s->r;
    for (size_t i = 0; i < json_object_array_length(tcs); i++) {
        json_object *t = json_object_array_get_idx(tcs, i);
        int idx = (int)jint(t, "index", (long long)i);
        if (idx < 0 || idx > 64) idx = r->ncalls;
        while (r->ncalls <= idx) {
            r->calls = xrealloc(r->calls, sizeof(toolcall_t) * (size_t)(r->ncalls + 1));
            memset(&r->calls[r->ncalls], 0, sizeof(toolcall_t));
            sb_init(&r->calls[r->ncalls].args);
            r->ncalls++;
        }
        toolcall_t *c = &r->calls[idx];
        const char *id = jstr(t, "id");
        if (id && *id && !c->id) c->id = xstrdup(id);
        json_object *fn = jget(t, "function");
        const char *name = jstr(fn, "name");
        int started = 0;
        if (name && *name) {
            if (!c->name) {
                c->name = xstrdup(name);
                started = 1;
            } else if (strcmp(c->name, name)) {
                /* some servers send the name in pieces */
                char *nn = xasprintf("%s%s", c->name, name);
                free(c->name);
                c->name = nn;
            }
        }
        json_object *a = jget(fn, "arguments");
        const char *ad = NULL;
        if (a && json_object_is_type(a, json_type_string)) ad = json_object_get_string(a);
        else if (a && !json_object_is_type(a, json_type_null)) ad = jtext(a);
        if (ad) sb_add(&c->args, ad);
        c->ntok++;
        s->native_calls = 1;
        if (s->cb->on_tool && (started || (ad && *ad))) s->cb->on_tool(s->cb->ud, idx, c->id, c->name, ad ? ad : "");
    }
}

static void on_event(void *ud, const char *event, const char *data, const char *id)
{
    (void)id;
    stream_t *s = ud;
    if (s->done) return;
    if (event && strcmp(event, "message") && strcmp(event, "error")) return;
    while (*data == ' ') data++;
    if (!*data) return;
    if (!strcmp(data, "[DONE]")) {
        s->done = 1;
        return;
    }
    json_object *o = jparse(data, NULL);
    if (!o) return;
    json_object *err = jget(o, "error");
    if (err || (event && !strcmp(event, "error"))) {
        const char *m = err ? (json_object_is_type(err, json_type_string) ? json_object_get_string(err)
                                                                           : jstr(err, "message"))
                            : NULL;
        sb_add(&s->err, m ? m : data);
        json_object_put(o);
        s->done = 1;
        return;
    }
    json_object *ch = jget(o, "choices");
    json_object *c0 = ch && json_object_is_type(ch, json_type_array) && json_object_array_length(ch)
                          ? json_object_array_get_idx(ch, 0)
                          : NULL;
    json_object *d = jget(c0, "delta");
    if (!d) d = jget(c0, "message"); /* a server that ignores stream */
    int hidden = 0, any = 0;
    if (d) {
        const char *rs = jstr(d, "reasoning_content");
        if (!rs) rs = jstr(d, "reasoning");
        if (!rs) rs = jstr(d, "reasoning_text");
        if (!rs) rs = jstr(d, "thinking");
        if (rs && *rs) {
            s->saw_reasoning_field = 1;
            emit_reasoning(s, rs, strlen(rs));
            any = 1;
        }
        const char *ct = jstr(d, "content");
        if (ct && *ct) {
            sb_add(&s->raw, ct);
            process_content(s, 0);
            if (s->mode == M_CALLS) hidden = 1;
            any = 1;
        }
        json_object *tcs = jget(d, "tool_calls");
        if (tcs && json_object_is_type(tcs, json_type_array) && json_object_array_length(tcs)) {
            add_tool_delta(s, tcs);
            hidden = 1;
            any = 1;
        }
    }
    const char *fr = jstr(c0, "finish_reason");
    if (fr && *fr) {
        free(s->r->finish_reason);
        s->r->finish_reason = xstrdup(fr);
    }
    json_object *u = jget(o, "usage");
    if (u && json_object_is_type(u, json_type_object)) {
        s->r->prompt_tokens = (int)jint(u, "prompt_tokens", s->r->prompt_tokens);
        s->r->completion_tokens = (int)jint(u, "completion_tokens", s->r->completion_tokens);
        json_object *det = jget(u, "prompt_tokens_details");
        if (det) s->r->cached_tokens = (int)jint(det, "cached_tokens", s->r->cached_tokens);
    }
    json_object *tm = jget(o, "timings"); /* llama.cpp */
    if (tm && !s->r->cached_tokens) s->r->cached_tokens = (int)jint(tm, "cache_n", 0);
    if (any) {
        s->r->got_output = 1;
        if (s->cb->on_chunk) s->cb->on_chunk(s->cb->ud, hidden);
    }
    json_object_put(o);
}

static int on_bytes(void *ud, const char *data, size_t n)
{
    stream_t *s = ud;
    if (s->cb->on_alive) s->cb->on_alive(s->cb->ud);
    sse_feed(&s->sse, data, n);
    return 0;
}

static void add_num(json_object *body, const char *k, double v)
{
    if (v > NA_UNSET / 2) json_object_object_add(body, k, json_object_new_double(v));
}

/* the error text of a failed response body */
static char *error_text(const http_resp *h)
{
    json_object *o = h->body ? jparse(h->body, NULL) : NULL;
    char *msg = NULL;
    if (o) {
        json_object *e = jget(o, "error");
        const char *m = e ? (json_object_is_type(e, json_type_string) ? json_object_get_string(e)
                                                                       : jstr(e, "message"))
                          : jstr(o, "message");
        if (!m) m = jstr(o, "detail");
        if (m) msg = xstrdup(m);
        json_object_put(o);
    }
    if (!msg && h->body && *h->body) {
        char *t = u8_sanitize(h->body, h->len < 400 ? h->len : 400);
        msg = xstrdup(str_trim(t));
        free(t);
    }
    char *r = xasprintf("HTTP %ld%s%s", h->status, msg ? ": " : "", msg ? msg : "");
    free(msg);
    return r;
}

static int looks_like_overflow(const char *e)
{
    if (!e) return 0;
    char *l = xstrdup(e);
    for (char *p = l; *p; p++) *p = (char)tolower((unsigned char)*p);
    int r = (strstr(l, "context") && (strstr(l, "exceed") || strstr(l, "too long") ||
                                       strstr(l, "length") || strstr(l, "larger") || strstr(l, "overflow"))) ||
            strstr(l, "maximum context") || strstr(l, "prompt is too long") ||
            strstr(l, "too many tokens");
    free(l);
    return r;
}

/* arguments that are not one JSON object: repaired where that is safe, else
 * the call is marked and its arguments become {} (the history goes back to
 * the server, and many chat templates refuse, with a 500 on every later
 * request, a call whose arguments do not parse). With the token limit
 * reached, the last call is never repaired: it was cut off. */
static void check_calls(llm_result *r, int text_form)
{
    int limit = r->finish_reason && !strcmp(r->finish_reason, "length");
    for (int i = 0; i < r->ncalls; i++) {
        toolcall_t *c = &r->calls[i];
        int last = i == r->ncalls - 1;
        if (limit && last && text_form) {
            /* recovered from text: the parser closed it, its end is unknown */
            c->bad = TC_CUT;
        } else {
            json_object *o = c->args.len ? jparse(c->args.s, NULL) : json_object_new_object();
            int ok = o && json_object_is_type(o, json_type_object);
            if (o) json_object_put(o);
            if (ok) {
                if (!c->args.len) sb_add(&c->args, "{}");
                continue;
            }
            o = limit && last ? NULL : jparse_lenient(c->args.s);
            if (o) {
                sb_clear(&c->args);
                sb_add(&c->args, jtext(o));
                json_object_put(o);
                continue;
            }
            c->bad = limit && last ? TC_CUT : TC_INVALID;
        }
        sb_clear(&c->args);
        sb_add(&c->args, "{}");
    }
}

int llm_chat(endpoint_t *ep, json_object *messages, json_object *tools, const llm_cb *cb,
             volatile int *cancel, llm_result *out)
{
    memset(out, 0, sizeof(*out));
    json_object *body = json_object_new_object();
    json_object_object_add(body, "model", json_object_new_string(ep_model(ep)));
    int have_tools = tools && json_object_array_length(tools) > 0;
    if (have_tools && !ep->native_tools) {
        /* describe the tools in the system prompt instead */
        json_object *msgs = json_object_new_array();
        char *tp = llm_tools_prompt(tools);
        for (size_t i = 0; i < json_object_array_length(messages); i++) {
            json_object *m = json_object_array_get_idx(messages, i);
            if (i == 0 && str_ieq(jstr(m, "role"), "system")) {
                json_object *c = json_object_new_object();
                json_object_object_add(c, "role", json_object_new_string("system"));
                char *t = xasprintf("%s\n\n%s", jstr(m, "content") ? jstr(m, "content") : "", tp);
                json_object_object_add(c, "content", json_object_new_string(t));
                free(t);
                json_object_array_add(msgs, c);
            } else {
                json_object_array_add(msgs, json_object_get(m));
            }
        }
        free(tp);
        json_object_object_add(body, "messages", msgs);
    } else {
        json_object_object_add(body, "messages", json_object_get(messages));
        if (have_tools) json_object_object_add(body, "tools", json_object_get(tools));
    }
    json_object_object_add(body, "stream", json_object_new_boolean(1));
    json_object *so = json_object_new_object();
    json_object_object_add(so, "include_usage", json_object_new_boolean(1));
    json_object_object_add(body, "stream_options", so);
    if (ep->max_tokens > 0) json_object_object_add(body, "max_tokens", json_object_new_int(ep->max_tokens));
    add_num(body, "temperature", ep->temperature);
    add_num(body, "top_p", ep->top_p);
    add_num(body, "min_p", ep->min_p);
    add_num(body, "presence_penalty", ep->presence_penalty);
    add_num(body, "repeat_penalty", ep->repeat_penalty);
    if (ep->top_k >= 0) json_object_object_add(body, "top_k", json_object_new_int(ep->top_k));
    if (ep->thinking >= 0) {
        json_object *k = json_object_new_object();
        json_object_object_add(k, "enable_thinking", json_object_new_boolean(ep->thinking));
        json_object_object_add(body, "chat_template_kwargs", k);
    }
    if (ep->reasoning_effort)
        json_object_object_add(body, "reasoning_effort", json_object_new_string(ep->reasoning_effort));
    if (ep->extra) {
        json_object_object_foreach(ep->extra, k, v) json_object_object_add(body, k, json_object_get(v));
    }
    const char *js = json_object_to_json_string_ext(body, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE);

    strlist hdr;
    sl_init(&hdr);
    sl_push(&hdr, "Content-Type: application/json");
    sl_push(&hdr, "Accept: text/event-stream");
    if (ep->api_key && *ep->api_key) sl_push_own(&hdr, xasprintf("Authorization: Bearer %s", ep->api_key));
    for (size_t i = 0; i < ep->headers.n; i++) sl_push(&hdr, ep->headers.v[i]);
    sl_push_own(&hdr, NULL);
    hdr.n--;
    char *url = xasprintf("%s/chat/completions", ep->url);

    stream_t s;
    memset(&s, 0, sizeof(s));
    s.cb = cb;
    s.r = out;
    s.tools = tools;
    sse_init(&s.sse, on_event, &s);
    http_resp h;
    int rc = http_stream("POST", url, (const char *const *)hdr.v, js, strlen(js), ep->connect_timeout_s,
                         ep->idle_timeout_s, cancel, on_bytes, &s, &h);
    sse_finish(&s.sse);
    process_content(&s, 1);
    free(url);
    sl_free(&hdr);
    json_object_put(body);

    if (rc < 0 || h.err) {
        out->error = xstrdup(h.err ? h.err : "request failed");
        /* also after some output: no tool has run yet, and the partial
         * answer is not sent again */
        out->retryable = !(cancel && *cancel);
    } else if (h.status < 200 || h.status >= 300) {
        out->error = error_text(&h);
        out->retryable = h.status == 429 || h.status == 408 || h.status >= 500;
        out->ctx_overflow = looks_like_overflow(out->error);
        if (out->ctx_overflow) out->retryable = 0;
        const char *ra = http_header(&h, "retry-after");
        if (ra) out->retry_after_s = atoi(ra);
    } else if (s.err.len) {
        out->error = xstrdup(s.err.s);
        out->ctx_overflow = looks_like_overflow(out->error);
        out->retryable = !out->got_output && !out->ctx_overflow;
    } else if (!s.done && !out->got_output && !out->finish_reason && !(cancel && *cancel)) {
        out->error = xstrdup("the server closed the stream without an answer");
        out->retryable = 1;
    }
    out->http_status = h.status;
    http_resp_free(&h);

    /* text-form tool calls */
    if (s.mode == M_CALLS && !out->ncalls) {
        char *t = xstrdup(s.raw.s + s.calls_at);
        toolcall_t *calls = NULL;
        int n = 0;
        if (llm_parse_text_calls(&t, tools, &calls, &n) && n) {
            out->calls = calls;
            out->ncalls = n;
        } else {
            /* not a call after all: it is text */
            emit_content(&s, s.raw.s + s.calls_at, s.raw.len - s.calls_at);
        }
        free(t);
    }
    /* a stream that ended without [DONE] or a finish_reason was cut off: a
     * call in it may be half a call, and must not run */
    int cut = !s.done && !out->finish_reason;
    if (!out->error && cut && !(cancel && *cancel) && (out->ncalls || s.mode == M_CALLS)) {
        out->error = xstrdup("the connection ended in the middle of a tool call");
        out->retryable = 1;
    }
    check_calls(out, s.mode == M_CALLS);
    for (int i = 0; i < out->ncalls; i++) {
        if (!out->calls[i].id || !*out->calls[i].id) {
            free(out->calls[i].id);
            out->calls[i].id = rand_id("call_");
        }
        if (!out->calls[i].name) out->calls[i].name = xstrdup("");
    }
    /* drop calls without a name (a broken stream) */
    int k = 0;
    for (int i = 0; i < out->ncalls; i++) {
        if (*out->calls[i].name) out->calls[k++] = out->calls[i];
        else {
            free(out->calls[i].id);
            free(out->calls[i].name);
            sb_free(&out->calls[i].args);
        }
    }
    out->ncalls = k;
    out->content = sb_steal(&s.content);
    out->reasoning = sb_steal(&s.reasoning);
    sb_free(&s.raw);
    sb_free(&s.err);
    sse_free(&s.sse);
    if (cancel && *cancel && !out->error) out->error = xstrdup("cancelled");
    return out->error ? -1 : 0;
}

void llm_result_free(llm_result *r)
{
    free(r->content);
    free(r->reasoning);
    for (int i = 0; i < r->ncalls; i++) {
        free(r->calls[i].id);
        free(r->calls[i].name);
        sb_free(&r->calls[i].args);
    }
    free(r->calls);
    free(r->finish_reason);
    free(r->error);
    memset(r, 0, sizeof(*r));
}

/* ======================================================================
 * probing
 * ====================================================================== */

/* the first integer member with one of the names, searched depth first */
static long long find_int(json_object *o, const char *const *names, int depth)
{
    if (!o || depth > 4) return 0;
    if (json_object_is_type(o, json_type_object)) {
        for (int i = 0; names[i]; i++) {
            long long v = jint(o, names[i], 0);
            if (v > 0) return v;
        }
        json_object_object_foreach(o, k, v)
        {
            (void)k;
            long long r = find_int(v, names, depth + 1);
            if (r > 0) return r;
        }
    } else if (json_object_is_type(o, json_type_array)) {
        for (size_t i = 0; i < json_object_array_length(o) && i < 4; i++) {
            long long r = find_int(json_object_array_get_idx(o, i), names, depth + 1);
            if (r > 0) return r;
        }
    }
    return 0;
}

int llm_probe(endpoint_t *ep)
{
    strlist hdr;
    sl_init(&hdr);
    if (ep->api_key && *ep->api_key) sl_push_own(&hdr, xasprintf("Authorization: Bearer %s", ep->api_key));
    for (size_t i = 0; i < ep->headers.n; i++) sl_push(&hdr, ep->headers.v[i]);
    sl_push_own(&hdr, NULL);
    hdr.n--;
    char *url = xasprintf("%s/models", ep->url);
    http_resp h;
    int rc = http_request("GET", url, (const char *const *)hdr.v, NULL, 0, 15000, 4 << 20, NULL, &h);
    free(url);
    char *model = NULL, *err = NULL;
    long long ctx = 0;
    if (rc < 0 || h.err) err = xstrdup(h.err ? h.err : "no answer");
    else if (h.status != 200) err = error_text(&h);
    else {
        json_object *o = jparse(h.body, NULL);
        json_object *data = jget(o, "data");
        if (!data) data = jget(o, "models");
        json_object *m0 = NULL;
        if (data && json_object_is_type(data, json_type_array)) {
            /* the configured model if listed, else the first */
            for (size_t i = 0; i < json_object_array_length(data); i++) {
                json_object *m = json_object_array_get_idx(data, i);
                const char *id = jstr(m, "id");
                if (!id) id = jstr(m, "name");
                if (!m0) m0 = m;
                if (id && ep->model && !strcmp(id, ep->model)) {
                    m0 = m;
                    break;
                }
            }
        }
        if (m0) {
            const char *id = jstr(m0, "id");
            if (!id) id = jstr(m0, "name");
            if (id) model = xstrdup(id);
            static const char *const nctx[] = {"n_ctx", "max_model_len", "context_window",
                                               "context_length", "max_context_length", NULL};
            static const char *const nctx_train[] = {"n_ctx_train", NULL};
            ctx = find_int(m0, nctx, 0);
            if (!ctx) ctx = find_int(o, nctx, 0);
            if (!ctx) ctx = find_int(m0, nctx_train, 0);
        }
        if (o) json_object_put(o);
    }
    http_resp_free(&h);
    if (!ctx && !err) {
        /* llama.cpp: /props next to /v1 */
        char *base = xstrdup(ep->url);
        if (str_ends(base, "/v1")) base[strlen(base) - 3] = 0;
        char *pu = xasprintf("%s/props", base);
        free(base);
        if (http_request("GET", pu, (const char *const *)hdr.v, NULL, 0, 10000, 4 << 20, NULL, &h) == 0 &&
            h.status == 200) {
            json_object *o = jparse(h.body, NULL);
            static const char *const nctx[] = {"n_ctx", NULL};
            ctx = find_int(o, nctx, 0);
            if (o) json_object_put(o);
        }
        http_resp_free(&h);
        free(pu);
    }
    sl_free(&hdr);
    app_lock();
    /* replaced strings stay alive: request code and the UI read them without
     * the lock. So only a new name replaces the old one (several agents may
     * ask at once), and a failed probe does not take a known name away */
    if (model && (!ep->detected_model || strcmp(ep->detected_model, model))) ep->detected_model = model;
    else free(model);
    if (ctx > 0) ep->detected_ctx = (int)ctx;
    if (err && ep->probe_err && !strcmp(err, ep->probe_err)) free(err);
    else ep->probe_err = err;
    ep->probed = ep->probe_err ? -1 : 1;
    app_unlock();
    app_wake();
    return err ? -1 : 0;
}
