/* session.c - saving and loading the main conversation
 *
 * A session is one JSON file in ~/.local/share/nuclear-agent/sessions:
 * the project directory, the title, the mode, the endpoint and every
 * message of the main agent (with tool results, images and the UI
 * details needed to show them again). */
#define _GNU_SOURCE
#include "agent.h"

#include <dirent.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

static char *sessions_dir(void)
{
    char *d = xasprintf("%s/sessions", data_dir());
    mkdir_p(d);
    return d;
}

static void add_s(json_object *o, const char *k, const char *v)
{
    if (v && *v) json_object_object_add(o, k, json_object_new_string(v));
}

static json_object *msg_json(const msg_t *m)
{
    json_object *o = json_object_new_object();
    json_object_object_add(o, "role", json_object_new_int(m->role));
    add_s(o, "content", sb_str(&m->content));
    add_s(o, "reasoning", sb_str(&m->reasoning));
    if (m->ncalls) {
        json_object *c = json_object_new_array();
        for (int i = 0; i < m->ncalls; i++) {
            json_object *x = json_object_new_object();
            add_s(x, "id", m->calls[i].id);
            add_s(x, "name", m->calls[i].name);
            add_s(x, "args", sb_str(&m->calls[i].args));
            json_object_array_add(c, x);
        }
        json_object_object_add(o, "calls", c);
    }
    add_s(o, "call_id", m->call_id);
    add_s(o, "tool_name", m->tool_name);
    add_s(o, "tool_args", m->tool_args);
    add_s(o, "summary", m->summary);
    add_s(o, "display", m->display);
    add_s(o, "display_lang", m->display_lang);
    add_s(o, "model", m->model);
    if (m->status) json_object_object_add(o, "status", json_object_new_int(m->status));
    if (m->display_kind) json_object_object_add(o, "display_kind", json_object_new_int(m->display_kind));
    if (m->hidden) json_object_object_add(o, "hidden", json_object_new_boolean(1));
    if (m->midturn) json_object_object_add(o, "midturn", json_object_new_boolean(1));
    if (m->archived) json_object_object_add(o, "archived", json_object_new_boolean(1));
    if (m->masked) json_object_object_add(o, "masked", json_object_new_boolean(1));
    if (m->note_slot) json_object_object_add(o, "note_slot", json_object_new_int(m->note_slot));
    json_object_object_add(o, "t", json_object_new_int64(m->t_start));
    if (m->nimages) {
        json_object *im = json_object_new_array();
        for (int i = 0; i < m->nimages; i++) {
            json_object *x = json_object_new_object();
            add_s(x, "name", m->images[i].name);
            add_s(x, "mime", m->images[i].mime);
            add_s(x, "b64", m->images[i].b64);
            json_object_object_add(x, "bytes", json_object_new_int64((int64_t)m->images[i].bytes));
            json_object_object_add(x, "w", json_object_new_int(m->images[i].w));
            json_object_object_add(x, "h", json_object_new_int(m->images[i].h));
            json_object_array_add(im, x);
        }
        json_object_object_add(o, "images", im);
    }
    return o;
}

static char *dupj(json_object *o, const char *k)
{
    const char *s = jstr(o, k);
    return s ? xstrdup(s) : NULL;
}

static msg_t *msg_from(json_object *o)
{
    msg_t *m = msg_new((int)jint(o, "role", R_NOTE));
    sb_add(&m->content, jstr(o, "content"));
    sb_add(&m->reasoning, jstr(o, "reasoning"));
    json_object *c = jget(o, "calls");
    if (c && json_object_is_type(c, json_type_array)) {
        m->ncalls = (int)json_object_array_length(c);
        m->calls = xcalloc((size_t)(m->ncalls ? m->ncalls : 1), sizeof(toolcall_t));
        for (int i = 0; i < m->ncalls; i++) {
            json_object *x = json_object_array_get_idx(c, i);
            m->calls[i].id = dupj(x, "id");
            m->calls[i].name = xstrdup(jstr(x, "name"));
            sb_init(&m->calls[i].args);
            sb_add(&m->calls[i].args, jstr(x, "args"));
        }
    }
    m->call_id = dupj(o, "call_id");
    m->tool_name = dupj(o, "tool_name");
    m->tool_args = dupj(o, "tool_args");
    m->summary = dupj(o, "summary");
    m->display = dupj(o, "display");
    m->display_lang = dupj(o, "display_lang");
    m->model = dupj(o, "model");
    m->status = (int)jint(o, "status", 0);
    m->display_kind = (int)jint(o, "display_kind", 0);
    m->hidden = jbool(o, "hidden", 0);
    m->midturn = jbool(o, "midturn", 0);
    m->archived = jbool(o, "archived", 0);
    m->masked = jbool(o, "masked", 0);
    m->note_slot = (int)jint(o, "note_slot", 0);
    m->t_start = jint(o, "t", 0);
    json_object *im = jget(o, "images");
    if (im && json_object_is_type(im, json_type_array)) {
        m->nimages = (int)json_object_array_length(im);
        m->images = xcalloc((size_t)(m->nimages ? m->nimages : 1), sizeof(image_t));
        for (int i = 0; i < m->nimages; i++) {
            json_object *x = json_object_array_get_idx(im, i);
            m->images[i].name = xstrdup(jstr(x, "name"));
            m->images[i].mime = xstrdup(jstr(x, "mime"));
            m->images[i].b64 = xstrdup(jstr(x, "b64"));
            m->images[i].bytes = (size_t)jint(x, "bytes", 0);
            m->images[i].w = (int)jint(x, "w", 0);
            m->images[i].h = (int)jint(x, "h", 0);
        }
    }
    return m;
}

int session_save(void)
{
    agent_t *a = A.main;
    if (!a) return -1;
    json_object *root = json_object_new_object();
    app_lock();
    if (!A.session_id) {
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        char ts[32];
        strftime(ts, sizeof(ts), "%Y%m%d-%H%M%S", &tm);
        char *r = rand_id("");
        A.session_id = xasprintf("%s-%.6s", ts, r);
        free(r);
    }
    int any_user = 0;
    add_s(root, "id", A.session_id);
    add_s(root, "cwd", A.cwd);
    add_s(root, "title", A.title);
    add_s(root, "mode", mode_name(A.mode));
    add_s(root, "endpoint", a->ep ? a->ep->name : NULL);
    json_object_object_add(root, "saved", json_object_new_int64(wall_ms()));
    json_object *msgs = json_object_new_array();
    for (int i = 0; i < a->n; i++) {
        msg_t *m = a->m[i];
        if (m->role == R_SYSTEM || m->streaming) continue; /* rebuilt on load */
        if (m->role == R_USER) any_user = 1;
        json_object_array_add(msgs, msg_json(m));
    }
    json_object_object_add(root, "messages", msgs);
    char *id = xstrdup(A.session_id);
    app_unlock();
    int rc = 0;
    if (any_user) {
        char *dir = sessions_dir(); /* below data_dir(), which only the user can enter */
        char *p = xasprintf("%s/%s.json", dir, id);
        const char *txt = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE);
        rc = file_write(p, txt, strlen(txt));
        if (rc < 0) logmsg("session_save %s failed", p);
        free(p);
        free(dir);
    }
    free(id);
    json_object_put(root);
    return rc;
}

#define INTERRUPTED "(interrupted: the program ended before this call had a result)"

/* the calls of am that have no result get one: every call needs exactly
 * one, or the server refuses the conversation */
static void close_calls(agent_t *a, msg_t *am, char **have)
{
    for (int c = 0; am && c < am->ncalls; c++) {
        if ((*have)[c]) continue;
        msg_t *m = msg_new(R_TOOL);
        m->call_id = am->calls[c].id ? xstrdup(am->calls[c].id) : NULL;
        m->tool_name = am->calls[c].name ? xstrdup(am->calls[c].name) : NULL;
        m->status = TS_CANCELLED;
        m->archived = am->archived;
        sb_add(&m->content, INTERRUPTED);
        agent_push(a, m);
    }
    free(*have);
    *have = NULL;
}

int session_load(const char *id, char **err)
{
    char *dir = sessions_dir();
    char *p = strchr(id, '/') ? xstrdup(id) : xasprintf("%s/%s.json", dir, id);
    free(dir);
    size_t len;
    char *txt = file_read(p, &len);
    free(p);
    if (!txt) {
        *err = xasprintf("no session %s", id);
        return -1;
    }
    json_object *root = jparse(txt, NULL);
    free(txt);
    if (!root) {
        *err = xasprintf("session %s is damaged", id);
        return -1;
    }
    json_object *msgs = jget(root, "messages");
    if (!json_object_is_type(root, json_type_object) || (msgs && !json_object_is_type(msgs, json_type_array))) {
        json_object_put(root);
        *err = xasprintf("session %s is damaged", id);
        return -1;
    }
    agent_t *a = A.main;
    app_lock();
    free(A.session_id);
    /* it becomes a file name: an id of ours or none (a new one is made) */
    const char *sid = jstr(root, "id");
    if (!sid && !strchr(id, '/')) sid = id;
    size_t ok = sid ? strspn(sid, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-") : 0;
    A.session_id = ok && !sid[ok] && ok < 100 ? xstrdup(sid) : NULL;
    free(A.title);
    A.title = jstr(root, "title") ? xstrdup(jstr(root, "title")) : NULL;
    const char *ep = jstr(root, "endpoint");
    if (ep && conf_endpoint(ep)) a->ep = conf_endpoint(ep);
    int md = mode_from_name(jstr(root, "mode"));
    if (md >= 0) A.mode = md;
    /* the old messages stay allocated (the UI may hold them); start over */
    a->n = 0;
    app_unlock();
    size_t n = msgs ? json_object_array_length(msgs) : 0;
    msg_t *am = NULL; /* the last answer with calls, and which have a result */
    char *have = NULL;
    for (size_t i = 0; i < n; i++) {
        json_object *o = json_object_array_get_idx(msgs, i);
        int role = o && json_object_is_type(o, json_type_object) ? (int)jint(o, "role", -1) : -1;
        if (role <= R_SYSTEM || role > R_NOTE) continue;
        msg_t *m = msg_from(o);
        if (role == R_TOOL) {
            int k = am ? am->ncalls : 0;
            for (int c = 0; c < (am ? am->ncalls : 0) && k == am->ncalls; c++)
                if (!have[c] && am->calls[c].id && m->call_id && !strcmp(am->calls[c].id, m->call_id)) k = c;
            if (!am || k == am->ncalls) { /* a result without its call: servers refuse it */
                msg_free(m);
                continue;
            }
            have[k] = 1;
            if (m->status < TS_OK) {
                m->status = TS_CANCELLED;
                if (!m->content.len) sb_add(&m->content, INTERRUPTED);
            }
        } else if (role != R_NOTE) {
            close_calls(a, am, &have);
            am = NULL;
            if (role == R_ASSISTANT && m->ncalls) {
                am = m;
                have = xcalloc((size_t)m->ncalls, 1);
            }
        }
        agent_push(a, m);
    }
    close_calls(a, am, &have);
    json_object_put(root);
    return 0;
}

void session_save_soon(void)
{
    /* a long one takes a while to write: at most a small part of the time */
    static pthread_mutex_t m = PTHREAD_MUTEX_INITIALIZER;
    static long long next;
    if (pthread_mutex_trylock(&m)) return;
    long long t = now_ms();
    if (t >= next) {
        session_save();
        long long d = now_ms() - t;
        next = now_ms() + NA_MAX(3000, 50 * d);
    }
    pthread_mutex_unlock(&m);
}

typedef struct {
    char *id, *title, *date;
    long long t;
} sess_t;

static int cmp_sess(const void *a, const void *b)
{
    const sess_t *x = a, *y = b;
    return x->t < y->t ? 1 : x->t > y->t ? -1 : 0;
}

void session_list(strlist *ids, strlist *titles, strlist *dates)
{
    char *dir = sessions_dir();
    DIR *d = opendir(dir);
    sess_t *v = NULL;
    int n = 0;
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (!str_ends(e->d_name, ".json")) continue;
        char *p = xasprintf("%s/%s", dir, e->d_name);
        struct stat st;
        if (stat(p, &st) == 0) {
            /* the title and cwd are near the start; read only the head */
            FILE *f = fopen(p, "r");
            char head[4096] = "";
            if (f) {
                size_t k = fread(head, 1, sizeof(head) - 1, f);
                head[k] = 0;
                fclose(f);
            }
            char *title = NULL, *cwd = NULL;
            for (int which = 0; which < 2; which++) {
                const char *key = which ? "\"cwd\":\"" : "\"title\":\"";
                char *s = strstr(head, key);
                if (!s) continue;
                s += strlen(key);
                strbuf b;
                sb_init(&b);
                for (; *s && *s != '"'; s++) {
                    if (*s == '\\' && s[1]) {
                        s++;
                        sb_addc(&b, *s == 'n' ? ' ' : *s);
                    } else sb_addc(&b, *s);
                }
                if (which) cwd = sb_steal(&b);
                else title = sb_steal(&b);
            }
            /* only sessions of this project */
            if (!cwd || !strcmp(cwd, A.cwd)) {
                v = xrealloc(v, sizeof(sess_t) * (size_t)(n + 1));
                v[n].id = xstrndup(e->d_name, strlen(e->d_name) - 5);
                v[n].title = title ? title : xstrdup("(untitled)");
                title = NULL;
                char date[32];
                struct tm tm;
                localtime_r(&st.st_mtime, &tm);
                strftime(date, sizeof(date), "%a %d %b %H:%M", &tm);
                v[n].date = xstrdup(date);
                v[n].t = (long long)st.st_mtime;
                n++;
            }
            free(title);
            free(cwd);
        }
        free(p);
    }
    if (d) closedir(d);
    free(dir);
    if (n > 1) qsort(v, (size_t)n, sizeof(sess_t), cmp_sess);
    for (int i = 0; i < n; i++) {
        sl_push_own(ids, v[i].id);
        sl_push_own(titles, v[i].title);
        sl_push_own(dates, v[i].date);
    }
    free(v);
}
