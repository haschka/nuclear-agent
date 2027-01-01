/* tools.c - the tool registry, helpers for tool implementations, and the
 * tools that act on agents: agent, agentic_fetch, todos, question, vote */
#define _GNU_SOURCE
#include "tools.h"

#include "access.h"
#include "lsp.h"

#include <errno.h>
#include <ctype.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* ======================================================================
 * registry
 * ====================================================================== */

static pthread_mutex_t reg_mu = PTHREAD_MUTEX_INITIALIZER;
static tool_t **reg;
static int nreg;
static strlist sess_off, sess_on; /* session toggles of the filter */

tool_t *tool_new(const char *name, const char *description, const char *schema_json, int flags,
                 tool_run_fn run, tool_sum_fn summary)
{
    tool_t *t = xcalloc(1, sizeof(*t));
    t->name = xstrdup(name);
    t->description = xstrdup(description);
    t->schema = schema_json ? jparse(schema_json, NULL) : NULL;
    if (!t->schema) {
        if (schema_json) logmsg("tool %s: invalid schema JSON", name);
        t->schema = jparse("{\"type\":\"object\",\"properties\":{}}", NULL);
    }
    t->flags = flags;
    t->run = run;
    t->summary = summary;
    t->origin = xstrdup("builtin");
    return t;
}

void tools_register(tool_t *t)
{
    pthread_mutex_lock(&reg_mu);
    for (int i = 0; i < nreg; i++)
        if (!strcmp(reg[i]->name, t->name)) {
            /* tools are referenced by running calls: keep the old one alive
             * (a leak only when a server re-registers) */
            reg[i] = t;
            pthread_mutex_unlock(&reg_mu);
            return;
        }
    reg = xrealloc(reg, sizeof(tool_t *) * (size_t)(nreg + 1));
    reg[nreg++] = t;
    pthread_mutex_unlock(&reg_mu);
}

void tools_unregister_origin(const char *origin)
{
    pthread_mutex_lock(&reg_mu);
    int k = 0;
    for (int i = 0; i < nreg; i++)
        if (strcmp(reg[i]->origin, origin)) reg[k++] = reg[i];
    nreg = k;
    pthread_mutex_unlock(&reg_mu);
}

/* names other agents and models use for our tools */
static const struct {
    const char *alias, *name;
} aliases[] = {
    {"read_file", "view"}, {"read", "view"}, {"cat", "view"}, {"open_file", "view"},
    {"view_file", "view"}, {"readfile", "view"}, {"file_read", "view"}, {"read_many_files", "view"},
    {"write_file", "write"}, {"create_file", "write"}, {"create", "write"}, {"file_write", "write"},
    {"writefile", "write"}, {"save_file", "write"},
    {"str_replace", "edit"}, {"replace", "edit"}, {"edit_file", "edit"}, {"replace_in_file", "edit"},
    {"search_replace", "edit"}, {"str_replace_editor", "edit"}, {"apply_edit", "edit"},
    {"file_edit", "edit"}, {"str_replace_based_edit_tool", "edit"},
    {"multi_edit", "multiedit"}, {"multiple_edits", "multiedit"},
    {"run_shell_command", "bash"}, {"shell", "bash"}, {"execute_command", "bash"},
    {"run_command", "bash"}, {"terminal", "bash"}, {"exec", "bash"}, {"execute", "bash"},
    {"run_terminal_cmd", "bash"}, {"command", "bash"}, {"sh", "bash"}, {"run", "bash"},
    {"execute_bash", "bash"}, {"bash_command", "bash"},
    {"list_directory", "ls"}, {"list_dir", "ls"}, {"list_files", "ls"}, {"dir", "ls"},
    {"find_files", "glob"}, {"glob_search", "glob"}, {"file_search", "glob"}, {"find", "glob"},
    {"grep_search", "grep"}, {"search_file_content", "grep"}, {"search", "grep"},
    {"ripgrep", "grep"}, {"rg", "grep"}, {"search_files", "grep"}, {"code_search", "grep"},
    {"web_fetch", "fetch"}, {"fetch_url", "fetch"}, {"read_url", "fetch"}, {"browse", "fetch"},
    {"open_url", "fetch"}, {"webfetch", "fetch"}, {"url_fetch", "fetch"},
    {"search_web", "web_search"}, {"websearch", "web_search"}, {"google_search", "web_search"},
    {"internet_search", "web_search"}, {"google_web_search", "web_search"},
    {"todo_write", "todos"}, {"todowrite", "todos"}, {"update_todos", "todos"},
    {"todo", "todos"}, {"todo_list", "todos"}, {"write_todos", "todos"},
    {"task", "agent"}, {"subagent", "agent"}, {"spawn_agent", "agent"},
    {"dispatch_agent", "agent"}, {"delegate", "agent"}, {"sub_agent", "agent"},
    {"ask_user", "question"}, {"ask_question", "question"}, {"ask", "question"},
    {"ask_followup_question", "question"},
    {"get_diagnostics", "lsp_diagnostics"}, {"diagnostics", "lsp_diagnostics"},
    {"go_to_definition", "lsp_definition"}, {"find_references", "lsp_references"},
};

static tool_t *find_exact(const char *name)
{
    for (int i = 0; i < nreg; i++)
        if (!strcmp(reg[i]->name, name)) return reg[i];
    return NULL;
}

tool_t *tools_find(const char *name)
{
    if (!name) return NULL;
    char *n = xstrdup(name);
    str_trim(n);
    /* "functions.bash", "default_api:bash" */
    const char *base = n;
    for (const char *p = n; *p; p++)
        if (*p == '.' || *p == ':') base = p + 1;
    pthread_mutex_lock(&reg_mu);
    tool_t *t = find_exact(n);
    if (!t) t = find_exact(base);
    if (!t) {
        char *low = xstrdup(base);
        for (char *p = low; *p; p++) *p = (char)(*p == '-' ? '_' : tolower((unsigned char)*p));
        t = find_exact(low);
        for (size_t i = 0; !t && i < ARRAY_LEN(aliases); i++)
            if (!strcmp(low, aliases[i].alias)) t = find_exact(aliases[i].name);
        free(low);
    }
    pthread_mutex_unlock(&reg_mu);
    free(n);
    return t;
}

void tools_names(strlist *l)
{
    pthread_mutex_lock(&reg_mu);
    for (int i = 0; i < nreg; i++) sl_push(l, reg[i]->name);
    pthread_mutex_unlock(&reg_mu);
}

int tools_disabled(const char *name)
{
    int off = 0;
    for (size_t i = 0; i < CF.disabled_tools.n; i++)
        if (glob_match(CF.disabled_tools.v[i], name) || !strcmp(CF.disabled_tools.v[i], name)) off = 1;
    pthread_mutex_lock(&reg_mu);
    if (sl_has(&sess_off, name)) off = 1;
    if (sl_has(&sess_on, name)) off = 0;
    pthread_mutex_unlock(&reg_mu);
    return off;
}

static void sl_remove(strlist *l, const char *s)
{
    size_t k = 0;
    for (size_t i = 0; i < l->n; i++) {
        if (!strcmp(l->v[i], s)) free(l->v[i]);
        else l->v[k++] = l->v[i];
    }
    l->n = k;
}

void tools_set_disabled(const char *name, int off)
{
    pthread_mutex_lock(&reg_mu);
    sl_remove(&sess_off, name);
    sl_remove(&sess_on, name);
    sl_push(off ? &sess_off : &sess_on, name);
    pthread_mutex_unlock(&reg_mu);
}

int tool_allowed_for(agent_t *a, tool_t *t)
{
    if (tools_disabled(t->name)) return 0;
    if (!strcmp(t->name, "vote")) return (a->flags & AF_VOTE) != 0;
    if (!strcmp(t->name, "steer")) return (a->flags & AF_STEER) != 0;
    if (!strcmp(t->name, "wait") || !strcmp(t->name, "stop_agent"))
        return a->kind == AK_MAIN && A.mode == MODE_ORCHESTRA;
    if (!strcmp(t->name, "question") || !strcmp(t->name, "request_access")) return !(a->flags & AF_NO_ASK);
    if ((!strcmp(t->name, "agent") || !strcmp(t->name, "agentic_fetch")) && (a->flags & AF_NO_AGENT))
        return 0;
    if (t->flags & T_HIDDEN) return 0;
    if ((a->flags & AF_READONLY) && !(t->flags & T_READONLY)) {
        /* research subagents may still run subagents of their own? no */
        return 0;
    }
    return 1;
}

/* the agent tool as the orchestrator (master) sees it: with the endpoints */
static json_object *orchestra_agent_tool(const agent_t *master)
{
    strbuf d;
    sb_init(&d);
    sb_add(&d, "Start a subagent on one of the model endpoints to work on a subtask "
               "independently. It returns at once and the subagent works in the background; call "
               "wait to get its report. Keep every slot busy: an endpoint with several slots runs "
               "that many subagents at once, so start one per free slot. Subagents do not see "
               "this conversation: "
               "the prompt must contain everything they need (goal, files, constraints, what to "
               "report). Use readonly=true for research (reading, searching, web), false when "
               "the subagent must change files or run commands. A subagent that changes files "
               "should get them in files: it may then change only those, and no other agent may "
               "change them while it runs, so parallel subagents cannot overwrite each other.\n\n"
               "Leave endpoint out to use the one with the most free slots; a task given to an endpoint "
               "without a free slot moves to one that has one.\n\n"
               "Endpoints:\n");
    json_object *en = json_object_new_array();
    int any = 0;
    for (int i = 0; i < CF.neps; i++) {
        endpoint_t *e = &CF.eps[i];
        if (e->removed) continue;
        if (!orch_worker_ep(e)) continue;
        int sl = e->parallel > 0 ? e->parallel : 1;
        int own = master && e == master->ep;
        sb_printf(&d, "- %s: %s (context %d tokens, %d slot%s%s%s)\n", e->name,
                  e->description ? e->description : ep_model(e), ep_context(e), sl, sl == 1 ? "" : "s",
                  e->vision ? ", sees images" : "",
                  own ? (sl > 1 ? "; you, the lead, run on it and use one of its slots"
                                : "; you, the lead, run on it: no slot for subagents")
                      : "");
        json_object_array_add(en, json_object_new_string(e->name));
        any = 1;
    }
    if (!any) {
        for (int i = 0; i < CF.neps; i++)
            if (!CF.eps[i].removed) json_object_array_add(en, json_object_new_string(CF.eps[i].name));
    }
    json_object *params = jparse(
        "{\"type\":\"object\",\"properties\":{"
        "\"description\":{\"type\":\"string\",\"description\":\"A short (3-6 words) name for the task\"},"
        "\"prompt\":{\"type\":\"string\",\"description\":\"The objective: the complete subtask, with its "
        "boundaries (what not to touch)\"},"
        "\"context\":{\"type\":\"string\",\"description\":\"What it needs to know: facts found so far, decisions "
        "taken, interfaces and conventions to follow\"},"
        "\"deliverable\":{\"type\":\"string\",\"description\":\"What to report and how to verify the work\"},"
        "\"readonly\":{\"type\":\"boolean\",\"description\":\"Only reading and research tools (default true)\"},"
        "\"files\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"With readonly=false: "
        "the files (paths or globs like src/net/**) the subagent may change; reserved for it while it runs\"}"
        "},\"required\":[\"prompt\"]}",
        NULL);
    json_object *ep = json_object_new_object();
    json_object_object_add(ep, "type", json_object_new_string("string"));
    json_object_object_add(ep, "enum", en);
    json_object_object_add(ep, "description", json_object_new_string("The endpoint (model) to run it on; default: the one with the most free slots"));
    json_object_object_add(jget(params, "properties"), "endpoint", ep);
    json_object *fn = json_object_new_object();
    json_object_object_add(fn, "name", json_object_new_string("agent"));
    json_object_object_add(fn, "description", json_object_new_string(d.s));
    json_object_object_add(fn, "parameters", params);
    sb_free(&d);
    json_object *t = json_object_new_object();
    json_object_object_add(t, "type", json_object_new_string("function"));
    json_object_object_add(t, "function", fn);
    return t;
}

json_object *tools_for_agent(agent_t *a)
{
    json_object *arr = json_object_new_array();
    pthread_mutex_lock(&reg_mu);
    tool_t **copy = xmalloc(sizeof(tool_t *) * (size_t)(nreg + 1));
    int n = nreg;
    memcpy(copy, reg, sizeof(tool_t *) * (size_t)nreg);
    pthread_mutex_unlock(&reg_mu);
    for (int i = 0; i < n; i++) {
        tool_t *t = copy[i];
        if (!tool_allowed_for(a, t)) continue;
        if (!strcmp(t->name, "agent") && A.mode == MODE_ORCHESTRA && a->kind == AK_MAIN) {
            /* built once per agent: the probe fills in models and contexts
             * later, and the prompt prefix must stay byte-stable; a team
             * change (or the master moving) builds it anew */
            int gen = orch_team_gen() * 64 + (int)(a->ep - CF.eps);
            if (!a->otool || a->otool_gen != gen) {
                json_object *o = orchestra_agent_tool(a);
                free(a->otool);
                a->otool = xstrdup(json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN));
                a->otool_gen = gen;
                json_object_put(o);
            }
            json_object_array_add(arr, jparse(a->otool, NULL));
            continue;
        }
        json_object *fn = json_object_new_object();
        json_object_object_add(fn, "name", json_object_new_string(t->name));
        json_object_object_add(fn, "description", json_object_new_string(t->description));
        json_object_object_add(fn, "parameters", json_object_get(t->schema));
        json_object *o = json_object_new_object();
        json_object_object_add(o, "type", json_object_new_string("function"));
        json_object_object_add(o, "function", fn);
        json_object_array_add(arr, o);
    }
    free(copy);
    return arr;
}

/* ======================================================================
 * helpers
 * ====================================================================== */

void tool_err(toolctx_t *c, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *s = NULL;
    if (vasprintf(&s, fmt, ap) < 0) s = NULL;
    va_end(ap);
    sb_clear(&c->out);
    sb_add(&c->out, s ? s : "error");
    free(s);
    c->is_error = 1;
}

void tool_out(toolctx_t *c, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char *s = NULL;
    if (vasprintf(&s, fmt, ap) < 0) s = NULL;
    va_end(ap);
    if (s) sb_add(&c->out, s);
    free(s);
}

static int confirm(toolctx_t *c, const char *tool, const char *summary, const char *detail, int detail_kind,
                   const char *pattern, int force);

int tool_confirm(toolctx_t *c, const char *tool, const char *summary, const char *detail,
                 int detail_kind, const char *pattern)
{
    return confirm(c, tool, summary, detail, detail_kind, pattern, 0);
}

int tool_confirm_forced(toolctx_t *c, const char *tool, const char *summary, const char *detail,
                        int detail_kind, const char *pattern)
{
    return confirm(c, tool, summary, detail, detail_kind, pattern, 1);
}

static int confirm(toolctx_t *c, const char *tool, const char *summary, const char *detail, int detail_kind,
                   const char *pattern, int force)
{
    char *reply = NULL;
    if (c->msg) {
        app_lock();
        c->msg->status = TS_ASKING;
        app_unlock();
    }
    int ok = perm_ask_ex(c->agent, tool, summary, detail, detail_kind, pattern, force, &reply);
    if (c->msg) {
        app_lock();
        c->msg->status = ok ? TS_RUNNING : TS_DENIED;
        app_unlock();
        app_wake();
    }
    if (!ok) {
        sb_clear(&c->out);
        if (reply && *reply)
            sb_printf(&c->out, "The user did not allow this %s call and said: %s", tool, reply);
        else
            sb_printf(&c->out, "The user did not allow this %s call. Do not retry the same action; "
                               "ask the user or choose another approach.", tool);
        c->is_error = 1;
    }
    free(reply);
    return ok;
}

void tool_live(toolctx_t *c, const char *s, size_t n)
{
    if (!c->msg || !n) return;
    app_lock();
    strbuf *l = &c->msg->live;
    sb_addn(l, s, n);
    if (l->len > 65536) {
        size_t drop = l->len - 49152;
        while (drop < l->len && (l->s[drop] & 0xC0) == 0x80) drop++;
        memmove(l->s, l->s + drop, l->len - drop + 1);
        l->len -= drop;
    }
    app_unlock();
    app_wake();
}

char *tool_path(toolctx_t *c, const char *p)
{
    agent_t *a = c->agent;
    char *abs = path_resolve(c->cwd ? c->cwd : A.cwd, p ? p : ".");
    if (a && (a->flags & AF_ISOLATED) && a->copy_root && a->proj_root) {
        size_t n = strlen(a->proj_root);
        if (!strncmp(abs, a->proj_root, n) && (abs[n] == '/' || !abs[n])) {
            char *m = xasprintf("%s%s", a->copy_root, abs + n);
            free(abs);
            abs = m;
        }
    }
    return abs;
}

char *tool_path_access(toolctx_t *c, const char *p, int write)
{
    char *abs = tool_path(c, p);
    char *why = NULL;
    if (access_check(c->agent, abs, write, &why) < 0) {
        tool_err(c, "%s", why);
        free(why);
        free(abs);
        return NULL;
    }
    return abs;
}

char *tool_read(const char *path, size_t *len)
{
    return file_read_max(path, len, TOOL_FILE_MAX);
}

const char *tool_read_error(int e)
{
    return e == EFBIG    ? "the file is over 64 MB; use bash (head, tail, sed -n, grep) to look at parts of it"
           : e == EINVAL ? "not a regular file (a pipe, socket or device)"
                         : strerror(e);
}

const char *targ(json_object *args, const char *const *names) { return jstr_any(args, names); }

/* ---- file tracking ------------------------------------------------------ */

typedef struct ftrack {
    char *path;
    long long mtime_ns;
    long long size;
    long long seen_mt, seen_sz; /* the state the agent was last told about */
    long long view_off, view_lim, view_mt, view_sz; /* the last view of it */
    msg_t *view_msg;     /* its result */
    struct ftrack *next;
} ftrack_t;

/* who wrote a file last with the file tools: to say who changed it */
typedef struct jrnl {
    char *path, *who;
    long long mtime_ns, size;
    struct jrnl *next;
} jrnl_t;

static pthread_mutex_t ft_mu = PTHREAD_MUTEX_INITIALIZER;
static jrnl_t *journal;

static int stat_of(const char *p, long long *mt, long long *sz)
{
    struct stat st;
    if (stat(p, &st) < 0) return -1;
    *mt = (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec;
    *sz = (long long)st.st_size;
    return 0;
}

static void ft_set(agent_t *a, const char *p)
{
    long long mt = 0, sz = 0;
    if (stat_of(p, &mt, &sz) < 0) return;
    pthread_mutex_lock(&ft_mu);
    ftrack_t *f;
    for (f = a->ftrack; f; f = f->next)
        if (!strcmp(f->path, p)) break;
    if (!f) {
        f = xcalloc(1, sizeof(*f));
        f->path = xstrdup(p);
        f->next = a->ftrack;
        a->ftrack = f;
    }
    f->mtime_ns = f->seen_mt = mt;
    f->size = f->seen_sz = sz;
    pthread_mutex_unlock(&ft_mu);
}

void filetrack_read(agent_t *a, const char *p)
{
    if (a) ft_set(a, p);
}

void filetrack_wrote(agent_t *a, const char *p)
{
    if (!a) return;
    ft_set(a, p);
    long long mt = 0, sz = 0;
    if (stat_of(p, &mt, &sz) < 0) return;
    pthread_mutex_lock(&ft_mu);
    jrnl_t *j;
    for (j = journal; j; j = j->next)
        if (!strcmp(j->path, p)) break;
    if (!j) {
        j = xcalloc(1, sizeof(*j));
        j->path = xstrdup(p);
        j->next = journal;
        journal = j;
    }
    free(j->who);
    j->who = xstrdup(a->name ? a->name : "an agent");
    j->mtime_ns = mt;
    j->size = sz;
    pthread_mutex_unlock(&ft_mu);
}

char *filetrack_changes(agent_t *a)
{
    if (!a) return NULL;
    strbuf b;
    sb_init(&b);
    int n = 0;
    pthread_mutex_lock(&ft_mu);
    for (ftrack_t *f = a->ftrack; f; f = f->next) {
        long long mt = -1, sz = -1;
        if (stat_of(f->path, &mt, &sz) < 0) mt = sz = -1;
        if (mt == f->seen_mt && sz == f->seen_sz) continue;
        f->seen_mt = mt;
        f->seen_sz = sz;
        const char *who = NULL;
        for (jrnl_t *j = journal; j; j = j->next)
            if (!strcmp(j->path, f->path)) {
                if (j->mtime_ns == mt && j->size == sz && (!a->name || strcmp(j->who, a->name))) who = j->who;
                break;
            }
        char *pp = path_pretty(a->cwd ? a->cwd : A.cwd, f->path);
        if (mt < 0)
            sb_printf(&b, "\n- %s was deleted", pp);
        else if (who)
            sb_printf(&b, "\n- %s was changed by %s", pp, who);
        else
            sb_printf(&b, "\n- %s was changed outside the file tools (by a command, the user or "
                          "another program)", pp);
        free(pp);
        n++;
    }
    pthread_mutex_unlock(&ft_mu);
    if (!n) {
        sb_free(&b);
        return NULL;
    }
    char *r = xasprintf("Files you have read changed since your last step:%s\nView them again before you "
                        "rely on their content or change them.", b.s);
    sb_free(&b);
    return r;
}

msg_t *filetrack_same_view(agent_t *a, const char *p, long long off, long long lim)
{
    if (!a) return NULL;
    long long mt = 0, sz = 0;
    if (stat_of(p, &mt, &sz) < 0) return NULL;
    msg_t *r = NULL;
    pthread_mutex_lock(&ft_mu);
    for (ftrack_t *f = a->ftrack; f; f = f->next)
        if (!strcmp(f->path, p)) {
            if (f->view_msg && f->view_off == off && f->view_lim == lim && f->view_mt == mt && f->view_sz == sz)
                r = f->view_msg;
            break;
        }
    pthread_mutex_unlock(&ft_mu);
    if (r) {
        /* only while the model still has that output */
        app_lock();
        int live = 0;
        for (int i = 0; i < a->n; i++)
            if (a->m[i] == r) live = !r->archived && !r->masked && r->status == TS_OK;
        app_unlock();
        if (!live) r = NULL;
    }
    return r;
}

void filetrack_viewed(agent_t *a, const char *p, long long off, long long lim, msg_t *m)
{
    if (!a) return;
    long long mt = 0, sz = 0;
    if (stat_of(p, &mt, &sz) < 0) return;
    pthread_mutex_lock(&ft_mu);
    for (ftrack_t *f = a->ftrack; f; f = f->next)
        if (!strcmp(f->path, p)) {
            f->view_off = off;
            f->view_lim = lim;
            f->view_mt = mt;
            f->view_sz = sz;
            f->view_msg = m;
            break;
        }
    pthread_mutex_unlock(&ft_mu);
}

void filetrack_clear(agent_t *a)
{
    if (!a) return;
    pthread_mutex_lock(&ft_mu);
    ftrack_t *f = a->ftrack;
    while (f) {
        ftrack_t *nx = f->next;
        free(f->path);
        free(f);
        f = nx;
    }
    a->ftrack = NULL;
    pthread_mutex_unlock(&ft_mu);
}

/* ---- file claims (orchestra) --------------------------------------------- */

typedef struct claim {
    char *pat;
    agent_t *owner;
    struct claim *next;
} claim_t;

static claim_t *claims;

static int claim_overlap(const char *a, const char *b)
{
    return !strcmp(a, b) || glob_match(a, b) || glob_match(b, a);
}

int claims_add(agent_t *owner, const strlist *pats, char **err)
{
    pthread_mutex_lock(&ft_mu);
    for (size_t i = 0; i < pats->n; i++)
        for (claim_t *c = claims; c; c = c->next)
            if (c->owner != owner && claim_overlap(pats->v[i], c->pat)) {
                char *pp = path_pretty(A.cwd, c->pat);
                *err = xasprintf("%s is claimed by the running subagent \"%s\"; wait for its report or "
                                 "give this work to it",
                                 pp, c->owner->name ? c->owner->name : "?");
                free(pp);
                pthread_mutex_unlock(&ft_mu);
                return -1;
            }
    for (size_t i = 0; i < pats->n; i++) {
        claim_t *c = xcalloc(1, sizeof(*c));
        c->pat = xstrdup(pats->v[i]);
        c->owner = owner;
        c->next = claims;
        claims = c;
    }
    pthread_mutex_unlock(&ft_mu);
    return 0;
}

void claims_release(agent_t *owner)
{
    pthread_mutex_lock(&ft_mu);
    claim_t **pp = &claims;
    while (*pp) {
        claim_t *c = *pp;
        if (c->owner == owner) {
            *pp = c->next;
            free(c->pat);
            free(c);
        } else {
            pp = &c->next;
        }
    }
    pthread_mutex_unlock(&ft_mu);
}

/* p inside dir (or dir itself) */
static int path_under(const char *p, const char *dir)
{
    size_t n = strlen(dir);
    while (n > 1 && dir[n - 1] == '/') n--;
    return !strncmp(p, dir, n) && (p[n] == '/' || !p[n]);
}

int claims_check(agent_t *a, const char *abs, char **why)
{
    int own = 0, mine = 0, r = 0;
    /* claims name project paths: an isolated agent's copy maps back */
    char *p = NULL;
    if (a && a->copy_root && a->proj_root && path_under(abs, a->copy_root))
        p = xasprintf("%s%s", a->proj_root, abs + strlen(a->copy_root));
    else
        p = xstrdup(abs);
    const char *root = a && a->proj_root ? a->proj_root : A.cwd;
    /* the agent's own directory for the messages, where it resolves paths */
    const char *base = a && a->cwd ? a->cwd : A.cwd;
    pthread_mutex_lock(&ft_mu);
    for (claim_t *c = claims; c; c = c->next) {
        int m = !strcmp(c->pat, p) || glob_match(c->pat, p);
        if (c->owner == a) {
            own = 1;
            if (m) mine = 1;
        } else if (m && !r) {
            char *pp = path_pretty(base, p);
            *why = xasprintf("%s belongs to the running subagent \"%s\" until it finishes; do not change "
                             "it now", pp, c->owner->name ? c->owner->name : "?");
            free(pp);
            r = -1;
        }
    }
    /* outside the project (scratch files in /tmp) nobody else works */
    if (!r && own && !mine && path_under(p, root)) {
        strbuf b;
        sb_init(&b);
        for (claim_t *c = claims; c; c = c->next)
            if (c->owner == a) sb_printf(&b, "%s%s", b.len ? ", " : "", c->pat);
        *why = xasprintf("You may only change the files of your task in the project (%s), not %s. Other "
                         "agents work on the other files; mention needed changes there in your report "
                         "instead of making them another way.", b.s, p);
        sb_free(&b);
        r = -1;
    }
    pthread_mutex_unlock(&ft_mu);
    free(p);
    return r;
}

int filetrack_check(agent_t *a, const char *p, char **why)
{
    if (!a) return 0;
    long long mt = 0, sz = 0;
    if (stat_of(p, &mt, &sz) < 0) return 0; /* a new file */
    pthread_mutex_lock(&ft_mu);
    ftrack_t *f;
    for (f = a->ftrack; f; f = f->next)
        if (!strcmp(f->path, p)) break;
    int r = 0;
    char *pp = path_pretty(A.cwd, p);
    if (!f) {
        r = -1;
        if (why) *why = xasprintf("You must view %s before you change it (use the view tool first).", pp);
    } else if (f->mtime_ns != mt || f->size != sz) {
        r = -2;
        if (why)
            *why = xasprintf("%s was changed on disk since you last viewed it (by the user or another "
                             "agent). View it again before you change it.", pp);
    }
    free(pp);
    pthread_mutex_unlock(&ft_mu);
    return r;
}

/* ======================================================================
 * agent tools
 * ====================================================================== */

static const char *const k_prompt[] = {"prompt", "task", "instructions", "query", "description", NULL};

static int run_agent(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *prompt = targ(args, k_prompt);
    if (str_empty(prompt)) {
        tool_err(c, "The agent tool needs a prompt: the complete task for the subagent.");
        return 0;
    }
    const char *ep = jstr(args, "endpoint");
    int ro = jbool(args, "readonly", 1);
    if (A.mode != MODE_ORCHESTRA) ro = 1; /* outside the orchestra mode only research */
    char *err = NULL;
    json_object *files = jget(args, "files");
    json_object *tmp = NULL;
    if (files && json_object_is_type(files, json_type_string)) {
        /* "a.c, b.c" instead of a list */
        tmp = json_object_new_array();
        char *s = xstrdup(json_object_get_string(files)), *save = NULL;
        for (char *w = strtok_r(s, ", \n", &save); w; w = strtok_r(NULL, ", \n", &save))
            json_object_array_add(tmp, json_object_new_string(w));
        free(s);
        files = tmp;
    }
    if (A.mode == MODE_ORCHESTRA && c->agent->kind == AK_MAIN) {
        /* the master: in the background */
        char *msg = NULL;
        /* the brief: objective, context, deliverable */
        strbuf brief;
        sb_init(&brief);
        const char *ctx = jstr(args, "context"), *del = jstr(args, "deliverable");
        sb_printf(&brief, "# Your task\n%s", prompt);
        if (!str_empty(ctx)) sb_printf(&brief, "\n\n# Context from the lead\n%s", ctx);
        if (!str_empty(del)) sb_printf(&brief, "\n\n# What to deliver\n%s", del);
        int id = orch_start_subagent(c->agent, brief.s, ep, ro, files, jstr(args, "description"), &msg);
        sb_free(&brief);
        if (tmp) json_object_put(tmp);
        if (id < 0) tool_err(c, "The subagent was not started: %s", msg ? msg : "unknown error");
        else tool_out(c, "%s", msg);
        free(msg);
        return 0;
    }
    char *res = orch_run_subagent(c->agent, prompt, ep, ro, files, &err);
    if (tmp) json_object_put(tmp);
    if (!res) {
        tool_err(c, "The subagent failed: %s", err ? err : "unknown error");
        free(err);
        return 0;
    }
    char *tr = str_truncate_middle(res, (size_t)CF.tool_output_max);
    sb_add(&c->out, tr);
    c->display = xstrdup(tr);
    c->display_kind = DK_MARKDOWN;
    free(tr);
    free(res);
    return 0;
}

static char *sum_agent(json_object *args, tool_t *t)
{
    (void)t;
    const char *d = jstr(args, "description");
    const char *p = d ? d : targ(args, k_prompt);
    const char *ep = jstr(args, "endpoint");
    char *line = xstrdup(p ? p : "");
    char *nl = strchr(line, '\n');
    if (nl) *nl = 0;
    char *r = ep ? xasprintf("%s: %s", ep, line) : xstrdup(line);
    free(line);
    return r;
}

static int run_agentic_fetch(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *prompt = targ(args, k_prompt);
    const char *url = jstr(args, "url");
    if (str_empty(prompt)) {
        tool_err(c, "agentic_fetch needs a prompt: what to find out.");
        return 0;
    }
    char *task = url ? xasprintf("Fetch %s (follow links when useful, use web_search when the page is "
                                 "not enough) and answer: %s\n\nReport concisely with the relevant "
                                 "facts, code and the URLs you used.", url, prompt)
                     : xasprintf("Search the web and read the relevant pages to answer: %s\n\nReport "
                                 "concisely with the relevant facts, code and the URLs you used.", prompt);
    char *err = NULL;
    char *res = orch_run_subagent(c->agent, task, NULL, 1, NULL, &err);
    free(task);
    if (!res) {
        tool_err(c, "The research subagent failed: %s", err ? err : "unknown error");
        free(err);
        return 0;
    }
    char *tr = str_truncate_middle(res, (size_t)CF.tool_output_max);
    sb_add(&c->out, tr);
    c->display = xstrdup(tr);
    c->display_kind = DK_MARKDOWN;
    free(tr);
    free(res);
    return 0;
}

static char *sum_agentic_fetch(json_object *args, tool_t *t)
{
    (void)t;
    const char *u = jstr(args, "url");
    const char *p = targ(args, k_prompt);
    return xasprintf("%s%s%s", u ? u : "", u && p ? ": " : "", p ? p : "");
}

static const char *norm_status(const char *s)
{
    if (!s) return "pending";
    if (str_ieq(s, "completed") || str_ieq(s, "done") || str_ieq(s, "complete")) return "completed";
    if (str_ieq(s, "in_progress") || str_ieq(s, "in-progress") || str_ieq(s, "active") ||
        str_ieq(s, "doing") || str_ieq(s, "inprogress"))
        return "in_progress";
    if (str_ieq(s, "cancelled") || str_ieq(s, "canceled")) return "cancelled";
    return "pending";
}

static int run_todos(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    json_object *arr = jget(args, "todos");
    if (!arr) arr = jget(args, "items");
    if (arr && json_object_is_type(arr, json_type_string)) {
        json_object *p = jparse(json_object_get_string(arr), NULL);
        if (p && json_object_is_type(p, json_type_array)) {
            arr = p;
            json_object_object_add(args, "todos", p); /* args owns it, and frees the string */
        } else if (p) {
            json_object_put(p);
        }
    }
    if (!arr || !json_object_is_type(arr, json_type_array)) {
        tool_err(c, "todos needs \"todos\": an array of {\"content\": \"...\", \"status\": "
                    "\"pending\"|\"in_progress\"|\"completed\"}. It replaces the whole list.");
        return 0;
    }
    int n = (int)json_object_array_length(arr);
    todo_t *v = xcalloc((size_t)(n ? n : 1), sizeof(todo_t));
    int cnt[3] = {0, 0, 0};
    strbuf disp;
    sb_init(&disp);
    for (int i = 0; i < n; i++) {
        json_object *e = json_object_array_get_idx(arr, i);
        const char *ct = json_object_is_type(e, json_type_string) ? json_object_get_string(e)
                                                                   : jstr(e, "content");
        if (!ct) ct = jstr(e, "task");
        if (!ct) ct = jstr(e, "title");
        if (!ct) ct = jstr(e, "description");
        v[i].content = xstrdup(ct ? ct : "");
        v[i].status = xstrdup(norm_status(jstr(e, "status")));
        const char *af = jstr(e, "active_form");
        if (!af) af = jstr(e, "activeForm");
        v[i].active_form = af ? xstrdup(af) : NULL;
        int k = !strcmp(v[i].status, "completed") ? 0 : !strcmp(v[i].status, "in_progress") ? 1 : 2;
        cnt[k]++;
        sb_printf(&disp, "%s %s\n", k == 0 ? "[x]" : k == 1 ? "[>]" : "[ ]", v[i].content);
    }
    agent_t *a = c->agent;
    app_lock();
    for (int i = 0; i < a->ntodos; i++) {
        free(a->todos[i].content);
        free(a->todos[i].status);
        free(a->todos[i].active_form);
    }
    free(a->todos);
    a->todos = v;
    a->ntodos = n;
    app_unlock();
    app_wake();
    tool_out(c, "The todo list is updated: %d completed, %d in progress, %d pending.", cnt[0], cnt[1], cnt[2]);
    if (cnt[1] == 0 && cnt[2] > 0) tool_out(c, " Mark the task you work on next as in_progress.");
    c->display = sb_steal(&disp);
    c->display_kind = DK_TEXT;
    return 0;
}

static char *sum_todos(json_object *args, tool_t *t)
{
    (void)t;
    json_object *arr = jget(args, "todos");
    int n = arr && json_object_is_type(arr, json_type_array) ? (int)json_object_array_length(arr) : 0;
    return xasprintf("%d item%s", n, n == 1 ? "" : "s");
}

static int run_question(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    static const char *const kq[] = {"question", "prompt", "text", "message", NULL};
    const char *q = targ(args, kq);
    if (str_empty(q)) {
        tool_err(c, "question needs \"question\": what to ask the user.");
        return 0;
    }
    strlist opts;
    sl_init(&opts);
    json_object *o = jget(args, "options");
    if (!o) o = jget(args, "choices");
    if (o && json_object_is_type(o, json_type_array))
        for (size_t i = 0; i < json_object_array_length(o); i++) {
            json_object *e = json_object_array_get_idx(o, i);
            const char *s = json_object_is_type(e, json_type_string) ? json_object_get_string(e)
                                                                      : jstr(e, "label");
            if (s) sl_push(&opts, s);
        }
    char *ans = ask_user(c->agent, q, &opts);
    sl_free(&opts);
    if (!ans) {
        tool_err(c, "The user did not answer the question.");
        return 0;
    }
    tool_out(c, "The user answered: %s", ans);
    free(ans);
    return 0;
}

static char *sum_question(json_object *args, tool_t *t)
{
    (void)t;
    const char *q = jstr(args, "question");
    return xstrdup(q ? q : "");
}

static int run_vote(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    long long ch = jint(args, "choice", 0);
    if (!ch) ch = jint(args, "candidate", 0);
    if (!ch) ch = jint(args, "winner", 0);
    const char *reason = jstr(args, "reason");
    if (ch < 1) {
        tool_err(c, "vote needs \"choice\": the number of the best candidate (1, 2, ...).");
        return 0;
    }
    app_lock();
    c->agent->vote = (int)ch;
    free(c->agent->vote_reason);
    c->agent->vote_reason = xstrdup(reason ? reason : "");
    app_unlock();
    tool_out(c, "Vote recorded for candidate %lld.", ch);
    return 0;
}

static int run_steer(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    long long w = jint(args, "worker", 0);
    const char *action = jstr(args, "action");
    const char *message = jstr(args, "message");
    long long from = jint(args, "from", 0);
    char *err = NULL;
    if (orch_steer(c->agent, (int)w, action ? action : "hint", message, (int)from, &err)) {
        tool_err(c, "%s", err ? err : "not possible");
        free(err);
        return 0;
    }
    tool_out(c, "Queued: %s for worker %lld. It takes effect when you end this look.", action ? action : "hint", w);
    return 0;
}

static char *sum_steer(json_object *args, tool_t *t)
{
    (void)t;
    const char *action = jstr(args, "action");
    long long from = jint(args, "from", 0);
    if (from) return xasprintf("worker %lld: %s (from worker %lld)", jint(args, "worker", 0), action ? action : "hint", from);
    return xasprintf("worker %lld: %s", jint(args, "worker", 0), action ? action : "hint");
}

static int run_wait(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    char *r = orch_wait(c->agent, (int)jint(args, "timeout", 0));
    sb_add(&c->out, r);
    c->display = xstrdup(r);
    c->display_kind = DK_MARKDOWN;
    free(r);
    return 0;
}

static char *sum_wait(json_object *args, tool_t *t)
{
    (void)args;
    (void)t;
    return xstrdup("for subagents");
}

static int run_stop_agent(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    char *msg = NULL;
    long long id = jint(args, "id", 0);
    if (!id) id = jint(args, "agent", 0);
    if (orch_stop_subagent(c->agent, (int)id, &msg)) tool_err(c, "%s", msg);
    else tool_out(c, "%s", msg);
    free(msg);
    return 0;
}

static char *sum_stop_agent(json_object *args, tool_t *t)
{
    (void)t;
    return xasprintf("#%lld", jint(args, "id", 0));
}

static char *sum_vote(json_object *args, tool_t *t)
{
    (void)t;
    return xasprintf("candidate %lld", jint(args, "choice", 0));
}

void tools_agent_register(void)
{
    tools_register(tool_new(
        "agent",
        "Launch a subagent that researches a question on its own (reading files, searching the "
        "code, fetching web pages) and reports back. Use it for broad searches whose details you "
        "do not need in this conversation; it cannot change files. Several calls in one response "
        "run in parallel. The subagent does not see this conversation: give it the full task.",
        "{\"type\":\"object\",\"properties\":{"
        "\"description\":{\"type\":\"string\",\"description\":\"A short (3-6 words) name for the task\"},"
        "\"prompt\":{\"type\":\"string\",\"description\":\"The complete task for the subagent, with "
        "what it should report\"}},\"required\":[\"prompt\"]}",
        T_READONLY, run_agent, sum_agent));
    tools_register(tool_new(
        "agentic_fetch",
        "Answer a question from the web: a subagent fetches the URL (or searches the web when no "
        "URL is given), follows links and reports the relevant facts. Prefer it to fetch when a "
        "page is large or the answer needs several pages.",
        "{\"type\":\"object\",\"properties\":{"
        "\"prompt\":{\"type\":\"string\",\"description\":\"What to find out\"},"
        "\"url\":{\"type\":\"string\",\"description\":\"A page to start from (optional)\"}},"
        "\"required\":[\"prompt\"]}",
        T_READONLY, run_agentic_fetch, sum_agentic_fetch));
    tools_register(tool_new(
        "todos",
        "Keep a todo list for a task with several steps, visible to the user. Each call replaces "
        "the whole list. Mark exactly one item in_progress while you work on it and mark items "
        "completed as soon as they are done. Not needed for simple one-step requests.",
        "{\"type\":\"object\",\"properties\":{\"todos\":{\"type\":\"array\",\"items\":{"
        "\"type\":\"object\",\"properties\":{"
        "\"content\":{\"type\":\"string\",\"description\":\"The task, imperative (\\\"Fix the parser\\\")\"},"
        "\"status\":{\"type\":\"string\",\"enum\":[\"pending\",\"in_progress\",\"completed\"]},"
        "\"active_form\":{\"type\":\"string\",\"description\":\"Present continuous (\\\"Fixing the parser\\\")\"}"
        "},\"required\":[\"content\",\"status\"]}}},\"required\":[\"todos\"]}",
        T_READONLY, run_todos, sum_todos));
    tools_register(tool_new(
        "question",
        "Ask the user a question and wait for the answer. Use it only when you cannot continue "
        "without a decision or information that only the user has; offer options when there are "
        "obvious choices.",
        "{\"type\":\"object\",\"properties\":{"
        "\"question\":{\"type\":\"string\"},"
        "\"options\":{\"type\":\"array\",\"items\":{\"type\":\"string\"},\"description\":\"Possible "
        "answers (optional)\"}},\"required\":[\"question\"]}",
        T_READONLY, run_question, sum_question));
    tools_register(tool_new(
        "vote",
        "Cast your vote for the best candidate answer. Call it exactly once.",
        "{\"type\":\"object\",\"properties\":{"
        "\"choice\":{\"type\":\"integer\",\"description\":\"The number of the best candidate\"},"
        "\"reason\":{\"type\":\"string\",\"description\":\"Why it is the best, in one or two sentences\"}},"
        "\"required\":[\"choice\",\"reason\"]}",
        T_READONLY, run_vote, sum_vote));
    tools_register(tool_new(
        "wait",
        "Wait for your subagents: returns as soon as one or more finish, with their reports, the "
        "subagents still running and the idle endpoints. Then check the reports, update the plan "
        "and start new work on the idle endpoints.",
        "{\"type\":\"object\",\"properties\":{"
        "\"timeout\":{\"type\":\"integer\",\"description\":\"Return after this many seconds even if none "
        "finished (default: no limit)\"}}}",
        T_READONLY, run_wait, sum_wait));
    tools_register(tool_new(
        "stop_agent",
        "Stop a running subagent (when its work is no longer needed or it goes the wrong way); "
        "wait then returns what it has so far.",
        "{\"type\":\"object\",\"properties\":{"
        "\"id\":{\"type\":\"integer\",\"description\":\"The subagent's number (#N)\"}},"
        "\"required\":[\"id\"]}",
        T_READONLY, run_stop_agent, sum_stop_agent));
    tools_register(tool_new(
        "steer",
        "Steer a worker while it works. hint: send it a note (with from=N, also worker N's current "
        "changes, to pass on a good partial fix). stop: end a worker that is clearly failing. fork: "
        "replace the worker's copy of the project with worker from's current state and let it "
        "continue from there. Workers you do not steer simply continue.",
        "{\"type\":\"object\",\"properties\":{"
        "\"worker\":{\"type\":\"integer\",\"description\":\"The worker to steer (1, 2, ...)\"},"
        "\"action\":{\"type\":\"string\",\"enum\":[\"hint\",\"stop\",\"fork\"]},"
        "\"message\":{\"type\":\"string\",\"description\":\"For the worker: what to do or consider, and why\"},"
        "\"from\":{\"type\":\"integer\",\"description\":\"hint: share this worker's changes; fork: copy this "
        "worker's state\"}},"
        "\"required\":[\"worker\",\"action\",\"message\"]}",
        T_READONLY, run_steer, sum_steer));
}

void tools_init(void)
{
    tools_fs_register();
    tools_sh_register();
    tools_display_register();
    tools_web_register();
    tools_agent_register();
    access_register_tools();
    lsp_register_tools();
}
