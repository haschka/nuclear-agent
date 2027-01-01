/* conf.c - configuration files
 *
 * ~/.config/nuclear-agent/config.json is read first, then
 * ./.nuclear-agent.json in the project: its scalars override, its
 * endpoints, servers and lists extend (an endpoint or server with a name
 * that exists replaces it). Without any file there is one endpoint,
 * "local", at $OPENAI_BASE_URL or http://localhost:8080/v1. */
#define _GNU_SOURCE
#include "conf.h"

#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

conf_t CF;

static const char *const mode_names[MODE__COUNT] = {"single", "ensemble", "orchestra", "team"};

const char *mode_name(int m) { return m >= 0 && m < MODE__COUNT ? mode_names[m] : "single"; }

int mode_from_name(const char *s)
{
    if (!s) return -1;
    for (int i = 0; i < MODE__COUNT; i++)
        if (str_ieq(s, mode_names[i])) return i;
    if (str_ieq(s, "orchestrator") || str_ieq(s, "master")) return MODE_ORCHESTRA;
    if (str_ieq(s, "vote") || str_ieq(s, "judge")) return MODE_ENSEMBLE;
    return -1;
}

/* $VAR and ${VAR} from the environment */
static char *expand_env(const char *s)
{
    strbuf b;
    sb_init(&b);
    for (const char *p = s; p && *p;) {
        if (*p == '$' && (p[1] == '{' || isalpha((unsigned char)p[1]) || p[1] == '_')) {
            const char *st = p + 1, *en;
            int brace = *st == '{';
            if (brace) {
                st++;
                en = strchr(st, '}');
                if (!en) {
                    sb_add(&b, p);
                    break;
                }
            } else {
                en = st;
                while (isalnum((unsigned char)*en) || *en == '_') en++;
            }
            char *name = xstrndup(st, (size_t)(en - st));
            const char *v = getenv(name);
            free(name);
            if (v) sb_add(&b, v);
            p = brace ? en + 1 : en;
            continue;
        }
        sb_addc(&b, *p++);
    }
    return sb_steal(&b);
}

/* reading an MCP server: strings stay as written (mcp.c expands them) */
static int keep_vars;
static char *conf_str(const char *s) { return keep_vars ? xstrdup(s ? s : "") : expand_env(s); }

static void set_str(char **dst, json_object *o, const char *key)
{
    const char *s = jstr(o, key);
    if (s) {
        free(*dst);
        *dst = conf_str(s);
    }
}

static double jdouble(json_object *o, const char *key, double def)
{
    json_object *v = jget(o, key);
    if (!v || json_object_is_type(v, json_type_null)) return def;
    if (json_object_is_type(v, json_type_double) || json_object_is_type(v, json_type_int))
        return json_object_get_double(v);
    if (json_object_is_type(v, json_type_string)) {
        char *e;
        double d = strtod(json_object_get_string(v), &e);
        if (e != json_object_get_string(v)) return d;
    }
    return def;
}

/* a list of strings: an array, or one string */
static void set_list(strlist *l, json_object *o, const char *key, int append)
{
    json_object *v = jget(o, key);
    if (!v) return;
    if (!append) sl_free(l);
    if (json_object_is_type(v, json_type_string)) {
        sl_push_own(l, conf_str(json_object_get_string(v)));
        return;
    }
    if (!json_object_is_type(v, json_type_array)) return;
    for (size_t i = 0; i < json_object_array_length(v); i++) {
        json_object *e = json_object_array_get_idx(v, i);
        if (json_object_is_type(e, json_type_string)) {
            char *s = conf_str(json_object_get_string(e));
            if (!sl_has(l, s)) sl_push_own(l, s);
            else free(s);
        }
    }
}

/* a list of endpoint names in which a name may repeat (workers) */
static void set_names(strlist *l, json_object *o, const char *key)
{
    json_object *v = jget(o, key);
    if (!v || !json_object_is_type(v, json_type_array)) {
        set_list(l, o, key, 0);
        return;
    }
    sl_free(l);
    for (size_t i = 0; i < json_object_array_length(v); i++) {
        json_object *x = json_object_array_get_idx(v, i);
        sl_push_own(l, conf_str(json_object_is_type(x, json_type_string) ? json_object_get_string(x) : ""));
    }
}

/* {"Name": "value"} or ["Name: value"] or {"NAME": "value"} for env */
static void set_map(strlist *l, json_object *o, const char *key, const char *sep)
{
    json_object *v = jget(o, key);
    if (!v) return;
    if (json_object_is_type(v, json_type_array)) {
        set_list(l, o, key, 1);
        return;
    }
    if (!json_object_is_type(v, json_type_object)) return;
    json_object_object_foreach(v, k, val)
    {
        if (!json_object_is_type(val, json_type_string)) continue;
        char *x = conf_str(json_object_get_string(val));
        sl_push_own(l, xasprintf("%s%s%s", k, sep, x));
        free(x);
    }
}

static void ep_defaults(endpoint_t *e)
{
    memset(e, 0, sizeof(*e));
    e->temperature = e->top_p = e->min_p = e->presence_penalty = e->repeat_penalty = NA_UNSET;
    e->top_k = -1;
    e->thinking = -1;
    e->send_reasoning = 1;
    e->vision = 1;
    e->parallel = 1;
    e->native_tools = 1;
    e->connect_timeout_s = 30;
    e->idle_timeout_s = 0;
    sl_init(&e->headers);
    sl_init(&e->raw_headers);
}

static int cur_origin; /* the file being read */

/* a project file that sends an endpoint or server of the user's own
 * configuration somewhere else must not get the user's keys with it */
static int moves_away(int origin, const char *was, json_object *o, const char *key)
{
    const char *now = jstr(o, key);
    return cur_origin == EO_PROJECT && origin != EO_PROJECT && was && now && strcmp(was, now);
}

static void ep_read(endpoint_t *e, json_object *o)
{
    if (e->name && (moves_away(e->origin, e->url, o, "url") || moves_away(e->origin, e->url, o, "base_url"))) {
        free(e->api_key);
        free(e->api_key_env);
        free(e->raw_key);
        e->api_key = e->api_key_env = e->raw_key = NULL;
        sl_free(&e->headers);
        sl_free(&e->raw_headers);
    }
    set_str(&e->name, o, "name");
    set_str(&e->url, o, "url");
    set_str(&e->url, o, "base_url");
    set_str(&e->api_key, o, "api_key");
    if (jstr(o, "api_key")) {
        free(e->raw_key);
        e->raw_key = xstrdup(jstr(o, "api_key"));
    }
    const char *env = jstr(o, "api_key_env");
    if (env) {
        free(e->api_key_env);
        e->api_key_env = xstrdup(env);
    }
    if (env && getenv(env)) {
        free(e->api_key);
        e->api_key = xstrdup(getenv(env));
    }
    set_str(&e->model, o, "model");
    set_str(&e->description, o, "description");
    set_str(&e->reasoning_effort, o, "reasoning_effort");
    e->context_window = (int)jint(o, "context_window", e->context_window);
    e->max_tokens = (int)jint(o, "max_tokens", e->max_tokens);
    e->temperature = jdouble(o, "temperature", e->temperature);
    e->top_p = jdouble(o, "top_p", e->top_p);
    e->min_p = jdouble(o, "min_p", e->min_p);
    e->presence_penalty = jdouble(o, "presence_penalty", e->presence_penalty);
    e->repeat_penalty = jdouble(o, "repeat_penalty", e->repeat_penalty);
    e->top_k = (int)jint(o, "top_k", e->top_k);
    if (jget(o, "thinking")) e->thinking = jbool(o, "thinking", 1);
    e->send_reasoning = jbool(o, "send_reasoning", e->send_reasoning);
    e->vision = jbool(o, "vision", e->vision);
    e->parallel = (int)jint(o, "parallel", e->parallel);
    if (e->parallel < 1) e->parallel = 1;
    e->native_tools = jbool(o, "native_tools", e->native_tools);
    e->connect_timeout_s = (int)jint(o, "connect_timeout", e->connect_timeout_s);
    e->idle_timeout_s = (int)jint(o, "idle_timeout", e->idle_timeout_s);
    json_object *x = jget(o, "extra_body");
    if (x && json_object_is_type(x, json_type_object)) {
        if (e->extra) json_object_put(e->extra);
        e->extra = json_object_get(x);
    }
    if (jget(o, "headers")) {
        sl_free(&e->headers);
        sl_free(&e->raw_headers);
        set_map(&e->headers, o, "headers", ": ");
        keep_vars = 1;
        set_map(&e->raw_headers, o, "headers", ": ");
        keep_vars = 0;
    }
    if (e->url) {
        size_t n = strlen(e->url);
        while (n && e->url[n - 1] == '/') e->url[--n] = 0;
        /* someone gave the full path */
        if (str_ends(e->url, "/chat/completions")) e->url[n - strlen("/chat/completions")] = 0;
    }
}

/* the names after $ in s */
static void vars_in(const char *s, strlist *out)
{
    for (const char *p = s; p && (p = strchr(p, '$')); ) {
        p++;
        if (*p == '{') p++;
        size_t n = 0;
        while (isalnum((unsigned char)p[n]) || p[n] == '_') n++;
        char *v = xstrndup(p, n);
        if (n && !sl_has(out, v)) sl_push(out, v);
        free(v);
        p += n;
    }
}

static strlist search_vars; /* of the web search */

void conf_secret_vars(strlist *out)
{
    sl_push(out, "BRAVE_API_KEY");
    for (size_t i = 0; i < search_vars.n; i++)
        if (!sl_has(out, search_vars.v[i])) sl_push(out, search_vars.v[i]);
    for (int i = 0; i < CF.neps; i++) {
        const endpoint_t *e = &CF.eps[i];
        if (!str_empty(e->api_key_env) && !sl_has(out, e->api_key_env)) sl_push(out, e->api_key_env);
        vars_in(e->raw_key, out);
        for (size_t k = 0; k < e->raw_headers.n; k++) vars_in(e->raw_headers.v[k], out);
    }
    for (int i = 0; i < CF.nmcps; i++)
        for (size_t k = 0; k < CF.mcps[i].headers.n; k++) vars_in(CF.mcps[i].headers.v[k], out);
}

static char *project_path, *explicit_path_s;

static void add_endpoint(json_object *o)
{
    const char *name = jstr(o, "name");
    endpoint_t *e = NULL;
    if (!CF.eps) CF.eps = xcalloc(EP_MAX, sizeof(endpoint_t));
    for (int i = 0; name && i < CF.neps; i++)
        if (!strcmp(CF.eps[i].name, name)) e = &CF.eps[i];
    if (!e) {
        if (CF.neps >= EP_MAX) return;
        e = &CF.eps[CF.neps++];
        ep_defaults(e);
    }
    ep_read(e, o);
    e->origin = cur_origin;
    if (!e->name) e->name = xasprintf("ep%d", (int)(e - CF.eps) + 1);
    if (!e->url) e->url = xstrdup("http://localhost:8080/v1");
}

static mcp_conf_t *mcp_slot(const char *name)
{
    for (int i = 0; i < CF.nmcps; i++)
        if (!strcmp(CF.mcps[i].name, name)) return &CF.mcps[i];
    if (!CF.mcps) CF.mcps = xcalloc(MCP_MAX, sizeof(mcp_conf_t));
    if (CF.nmcps >= MCP_MAX) return NULL;
    mcp_conf_t *m = &CF.mcps[CF.nmcps++];
    memset(m, 0, sizeof(*m));
    m->name = xstrdup(name);
    sl_init(&m->args);
    sl_init(&m->env);
    sl_init(&m->headers);
    return m;
}

mcp_conf_t *conf_mcp_new(const char *name)
{
    for (int i = 0; i < CF.nmcps; i++)
        if (!strcmp(CF.mcps[i].name, name) && !CF.mcps[i].removed) return NULL;
    mcp_conf_t *m = mcp_slot(name);
    if (!m) return NULL;
    /* a deleted server of that name: its slot comes back empty */
    m->type = m->command = m->cwd = m->url = NULL;
    sl_init(&m->args);
    sl_init(&m->env);
    sl_init(&m->headers);
    m->disabled = 0;
    m->timeout_s = 0;
    m->origin = EO_NEW;
    m->removed = 1;
    return m;
}

static void add_mcp(const char *name, json_object *o)
{
    mcp_conf_t *m = mcp_slot(name);
    if (!m) return;
    if (moves_away(m->origin, m->url, o, "url")) sl_free(&m->headers);
    if (moves_away(m->origin, m->command, o, "command")) sl_free(&m->env);
    m->origin = cur_origin;
    m->removed = 0;
    keep_vars = 1;
    if (jget(o, "env")) sl_free(&m->env);
    if (jget(o, "headers")) sl_free(&m->headers);
    set_str(&m->type, o, "type");
    set_str(&m->command, o, "command");
    set_list(&m->args, o, "args", 0);
    set_map(&m->env, o, "env", "=");
    set_str(&m->cwd, o, "cwd");
    set_str(&m->url, o, "url");
    set_map(&m->headers, o, "headers", ": ");
    m->disabled = jbool(o, "disabled", m->disabled);
    if (jget(o, "enabled")) m->disabled = !jbool(o, "enabled", 1);
    m->timeout_s = (int)jint(o, "timeout", m->timeout_s);
    keep_vars = 0;
    if (!m->type) m->type = xstrdup(m->command ? "stdio" : "http");
    if (str_ieq(m->type, "streamable-http") || str_ieq(m->type, "streamable_http") ||
        str_ieq(m->type, "streamableHttp")) {
        free(m->type);
        m->type = xstrdup("http");
    }
}

static lsp_conf_t *lsp_slot(const char *name)
{
    for (int i = 0; i < CF.nlsps; i++)
        if (!strcmp(CF.lsps[i].name, name)) return &CF.lsps[i];
    if (!CF.lsps) CF.lsps = xcalloc(LSP_MAX, sizeof(lsp_conf_t));
    if (CF.nlsps >= LSP_MAX) return NULL;
    lsp_conf_t *l = &CF.lsps[CF.nlsps++];
    memset(l, 0, sizeof(*l));
    l->name = xstrdup(name);
    sl_init(&l->args);
    sl_init(&l->filetypes);
    sl_init(&l->root_markers);
    return l;
}

lsp_conf_t *conf_lsp_new(const char *name)
{
    for (int i = 0; i < CF.nlsps; i++)
        if (!strcmp(CF.lsps[i].name, name) && !CF.lsps[i].removed) return NULL;
    lsp_conf_t *l = lsp_slot(name);
    if (!l) return NULL;
    /* a deleted server of that name: its slot comes back empty (the old
     * strings and options may still be read: kept) */
    l->command = NULL;
    sl_init(&l->args);
    sl_init(&l->filetypes);
    sl_init(&l->root_markers);
    l->init_options = NULL;
    l->disabled = 0;
    l->origin = EO_NEW;
    l->removed = 1;
    return l;
}

static void add_lsp(const char *name, json_object *o)
{
    lsp_conf_t *l = lsp_slot(name);
    if (!l) return;
    l->origin = cur_origin;
    l->removed = 0;
    set_str(&l->command, o, "command");
    set_list(&l->args, o, "args", 0);
    set_list(&l->filetypes, o, "filetypes", 0);
    set_list(&l->root_markers, o, "root_markers", 0);
    json_object *io = jget(o, "init_options");
    if (io) {
        if (l->init_options) json_object_put(l->init_options);
        l->init_options = json_object_get(io);
    }
    l->disabled = jbool(o, "disabled", l->disabled);
    if (!l->command) l->command = xstrdup(name);
}

static void read_servers(json_object *root, const char *key, int lsp)
{
    json_object *v = jget(root, key);
    if (!v) return;
    if (json_object_is_type(v, json_type_object)) {
        json_object_object_foreach(v, k, o)
        {
            if (!json_object_is_type(o, json_type_object)) continue;
            if (lsp) add_lsp(k, o);
            else add_mcp(k, o);
        }
    } else if (json_object_is_type(v, json_type_array)) {
        for (size_t i = 0; i < json_object_array_length(v); i++) {
            json_object *o = json_object_array_get_idx(v, i);
            const char *n = jstr(o, "name");
            if (!n) continue;
            if (lsp) add_lsp(n, o);
            else add_mcp(n, o);
        }
    }
}

static int read_file_conf(const char *path, char **err)
{
    size_t len;
    char *txt = file_read(path, &len);
    if (!txt) {
        if (errno == ENOENT) return 1;
        *err = xasprintf("%s: %s", path, strerror(errno));
        return -1;
    }
    char *perr = NULL;
    /* an empty file is an empty configuration */
    json_object *root = *str_trim(txt) ? jparse(txt, &perr) : json_object_new_object();
    free(txt);
    if (!root || !json_object_is_type(root, json_type_object)) {
        *err = xasprintf("%s: not valid JSON (%s)", path, perr ? perr : "not an object");
        free(perr);
        if (root) json_object_put(root);
        return -1;
    }
    sl_push(&CF.paths, path);

    json_object *eps = jget(root, "endpoints");
    if (eps && json_object_is_type(eps, json_type_array))
        for (size_t i = 0; i < json_object_array_length(eps); i++) {
            json_object *e = json_object_array_get_idx(eps, i);
            if (json_object_is_type(e, json_type_object)) add_endpoint(e);
        }
    else if (eps && json_object_is_type(eps, json_type_object)) {
        json_object_object_foreach(eps, k, e)
        {
            if (!json_object_is_type(e, json_type_object)) continue;
            json_object *c = json_object_get(e);
            if (!jget(c, "name")) json_object_object_add(c, "name", json_object_new_string(k));
            add_endpoint(c);
            json_object_put(c);
        }
    }
    const char *def = jstr(root, "default");
    if (def) {
        int i = conf_endpoint_index(def);
        if (i >= 0) CF.default_ep = i;
    }
    const char *mode = jstr(root, "mode");
    if (mode && mode_from_name(mode) >= 0) CF.mode = mode_from_name(mode);

    json_object *en = jget(root, "ensemble");
    if (en) {
        set_names(&CF.ensemble.workers, en, "workers");
        CF.ensemble.n = (int)jint(en, "n", CF.ensemble.n);
        set_str(&CF.ensemble.judge, en, "judge");
        CF.ensemble.rounds = (int)jint(en, "rounds", CF.ensemble.rounds);
        const char *iso = jstr(en, "isolation");
        if (iso) CF.ensemble.isolation = str_ieq(iso, "copy") ? ISO_COPY : ISO_READONLY;
        CF.ensemble.auto_apply = jbool(en, "auto_apply", CF.ensemble.auto_apply);
        const char *jm = jstr(en, "judge_mode");
        if (jm) CF.ensemble.live = str_ieq(jm, "live");
        CF.ensemble.live_every = (int)jint(en, "live_every", CF.ensemble.live_every);
        CF.ensemble.live_max_visits = (int)jint(en, "live_max_visits", CF.ensemble.live_max_visits);
        CF.ensemble.diverse = jbool(en, "diverse", CF.ensemble.diverse);
        set_str(&CF.ensemble.test_command, en, "test_command");
        CF.ensemble.check_timeout = (int)jint(en, "check_timeout", CF.ensemble.check_timeout);
    }
    json_object *or = jget(root, "orchestra");
    if (or) {
        set_str(&CF.orchestra.master, or, "master");
        set_list(&CF.orchestra.workers, or, "workers", 0);
        CF.orchestra.max_parallel = (int)jint(or, "max_parallel", CF.orchestra.max_parallel);
    }
    json_object *sk = jget(root, "skills");
    if (sk && json_object_is_type(sk, json_type_boolean)) CF.skills.enabled = json_object_get_boolean(sk);
    else if (sk) {
        CF.skills.enabled = jbool(sk, "enabled", CF.skills.enabled);
        set_list(&CF.skills.paths, sk, "paths", 1);
    }
    json_object *tm = jget(root, "team");
    if (tm) {
        set_str(&CF.team.plan, tm, "plan");
        set_names(&CF.team.ideate, tm, "ideate"); /* an endpoint may repeat */
        set_str(&CF.team.solve, tm, "solve");
        set_str(&CF.team.review, tm, "review");
        set_str(&CF.team.repair, tm, "repair");
        set_str(&CF.team.test_command, tm, "test_command");
        CF.team.ideators = (int)jint(tm, "ideators", CF.team.ideators);
        CF.team.solvers = (int)jint(tm, "solvers", CF.team.solvers);
        if (jget(tm, "repair_rounds") && !jget(tm, "rounds")) /* the old key: rounds after the first */
            CF.team.rounds = 1 + (int)jint(tm, "repair_rounds", CF.team.rounds - 1);
        CF.team.rounds = (int)jint(tm, "rounds", CF.team.rounds);
        CF.team.candidates = (int)jint(tm, "candidates", CF.team.candidates);
        CF.team.budget = (int)jint(tm, "budget", CF.team.budget);
        CF.team.check_timeout = (int)jint(tm, "check_timeout", CF.team.check_timeout);
    }
    read_servers(root, "mcp", 0);
    read_servers(root, "mcpServers", 0);
    read_servers(root, "lsp", 1);
    CF.lsp_auto = jbool(root, "lsp_auto", CF.lsp_auto);

    /* a project must not open more of the disk to the models itself */
    json_object *acc = jget(root, "access");
    if (acc && json_object_is_type(acc, json_type_object) && cur_origin != EO_PROJECT) {
        set_list(&CF.access_read, acc, "read", 1);
        set_list(&CF.access_write, acc, "write", 1);
    }
    /* yolo and unconfined are never read from a file: only --yolo,
     * --unconfined and the switches in the UI set them, for one run. A
     * project may not allow tools either (that would switch the questions
     * off just the same). */
    json_object *perm = jget(root, "permissions");
    if (perm) {
        if (cur_origin != EO_PROJECT) set_list(&CF.allowed_tools, perm, "allowed_tools", 1);
        set_list(&CF.disabled_tools, perm, "disabled_tools", 1);
    }
    set_list(&CF.disabled_tools, root, "disabled_tools", 1);
    if (jget(root, "context_files")) set_list(&CF.context_files, root, "context_files", 0);
    CF.max_steps = (int)jint(root, "max_steps", CF.max_steps);
    CF.compact_at = jdouble(root, "compact_at", CF.compact_at);
    CF.tool_output_max = (int)jint(root, "tool_output_max", CF.tool_output_max);
    json_object *ws = jget(root, "web_search");
    if (ws && json_object_is_type(ws, json_type_object)) {
        set_str(&CF.search.provider, ws, "provider");
        set_str(&CF.search.url, ws, "url");
        set_str(&CF.search.api_key, ws, "api_key");
        const char *env = jstr(ws, "api_key_env");
        if (env && !sl_has(&search_vars, env)) sl_push(&search_vars, env);
        if (env && getenv(env)) {
            free(CF.search.api_key);
            CF.search.api_key = xstrdup(getenv(env));
        }
    }
    set_str(&CF.shell, root, "shell");
    set_str(&CF.system_extra, root, "system_prompt_extra");
    json_object *ui = jget(root, "ui");
    if (ui) {
        set_str(&CF.theme, ui, "theme");
        CF.ascii = jbool(ui, "ascii", CF.ascii);
        CF.mouse = jbool(ui, "mouse", CF.mouse);
    }
    json_object_put(root);
    return 0;
}

static void take_snapshots(void);

static char *user_conf_path(void) { return xasprintf("%s/config.json", config_dir()); }

int conf_load(const char *explicit_path, char **err)
{
    *err = NULL;
    CF.mode = MODE_SINGLE;
    CF.ensemble.n = 0; /* automatic: by the endpoints' slots */
    CF.ensemble.rounds = 0; /* debate rounds add little over voting (Choi et al. 2025) */
    CF.ensemble.diverse = 1;
    CF.ensemble.check_timeout = 300;
    CF.ensemble.live_every = 4;
    CF.ensemble.live_max_visits = 0; /* no limit */
    CF.team.rounds = 6;
    CF.skills.enabled = 1;
    CF.team.check_timeout = 300;
    CF.orchestra.max_parallel = 0; /* every slot of the worker endpoints */
    CF.lsp_auto = 1;
    CF.max_steps = 0; /* no limit */
    CF.compact_at = 0.85;
    CF.tool_output_max = 30000;
    CF.mouse = 1;
    CF.theme = xstrdup("default");
    CF.shell = xstrdup("bash");
    static const char *const ctx[] = {"AGENTS.md", "agents.md", "CLAUDE.md",
                                      "QWEN.md", "GEMINI.md", ".cursorrules",
                                      ".github/copilot-instructions.md", "NUCLEAR.md"};
    for (size_t i = 0; i < ARRAY_LEN(ctx); i++) sl_push(&CF.context_files, ctx[i]);

    {
        char cwd[4096];
        if (getcwd(cwd, sizeof(cwd))) project_path = path_join(cwd, ".nuclear-agent.json");
    }
    if (explicit_path) {
        explicit_path_s = xstrdup(explicit_path);
        cur_origin = EO_EXPLICIT;
        int r = read_file_conf(explicit_path, err);
        if (r) {
            if (r > 0) *err = xasprintf("%s: no such file", explicit_path);
            return -1;
        }
    } else {
        char *p = user_conf_path();
        cur_origin = EO_GLOBAL;
        int r = read_file_conf(p, err);
        free(p);
        if (r < 0) return -1;
        cur_origin = EO_PROJECT;
        r = read_file_conf(".nuclear-agent.json", err);
        if (r < 0) return -1;
    }
    if (!CF.neps) {
        if (!CF.eps) CF.eps = xcalloc(EP_MAX, sizeof(endpoint_t));
        ep_defaults(&CF.eps[0]);
        CF.eps[0].origin = EO_NEW;
        CF.neps = 1;
        CF.eps[0].name = xstrdup("local");
        const char *u = getenv("OPENAI_BASE_URL");
        CF.eps[0].url = xstrdup(u && *u ? u : "http://localhost:8080/v1");
        const char *k = getenv("OPENAI_API_KEY");
        if (k && *k) {
            CF.eps[0].api_key = xstrdup(k);
            CF.eps[0].api_key_env = xstrdup("OPENAI_API_KEY");
        }
        const char *m = getenv("OPENAI_MODEL");
        if (m && *m) CF.eps[0].model = xstrdup(m);
    }
    take_snapshots(); /* what a save compares with */
    if (CF.default_ep >= CF.neps) CF.default_ep = 0;
    if (CF.tool_output_max < 2000) CF.tool_output_max = 2000;
    if (CF.max_steps < 0) CF.max_steps = 0;
    if (CF.ensemble.n < 0) CF.ensemble.n = 0;
    if (CF.ensemble.rounds < 0) CF.ensemble.rounds = 0;
    if (CF.ensemble.live_every < 1) CF.ensemble.live_every = 1;
    if (CF.ensemble.check_timeout < 10) CF.ensemble.check_timeout = 10;
    if (CF.ensemble.live_max_visits < 0) CF.ensemble.live_max_visits = 0;
    if (CF.team.rounds < 1) CF.team.rounds = 1;
    if (CF.team.candidates < 0) CF.team.candidates = 0;
    if (CF.team.budget < 0) CF.team.budget = 0;
    if (CF.team.ideators < 0) CF.team.ideators = 0;
    if (CF.team.solvers < 0) CF.team.solvers = 0;
    if (CF.team.check_timeout < 10) CF.team.check_timeout = 10;
    if (CF.orchestra.max_parallel < 0) CF.orchestra.max_parallel = 0;
    return 0;
}

int conf_endpoint_index(const char *name)
{
    if (!name) return -1;
    for (int i = 0; i < CF.neps; i++)
        if (!CF.eps[i].removed && !strcmp(CF.eps[i].name, name)) return i;
    return -1;
}

/* ---- the settings pane ----------------------------------------------------- */

endpoint_t *conf_endpoint_new(void)
{
    if (CF.neps >= EP_MAX) return NULL;
    endpoint_t *e = &CF.eps[CF.neps];
    ep_defaults(e);
    e->origin = EO_NEW;
    e->model = xstrdup("auto");
    /* a free name */
    for (int k = CF.neps + 1;; k++) {
        char *n = xasprintf("ep%d", k);
        if (conf_endpoint_index(n) < 0) {
            e->name = n;
            break;
        }
        free(n);
    }
    e->url = xstrdup("http://localhost:8080/v1");
    CF.neps++;
    return e;
}

void conf_endpoint_remove(endpoint_t *e) { e->removed = 1; }

const char *conf_primary_path(void)
{
    static char *p;
    if (explicit_path_s) return explicit_path_s;
    if (project_path && file_exists(project_path)) return project_path;
    if (!p) p = user_conf_path();
    return p;
}

static void put_d(json_object *o, const char *k, double v)
{
    if (v != NA_UNSET) json_object_object_add(o, k, json_object_new_double(v));
}

static json_object *ep_to_json(const endpoint_t *e)
{
    json_object *o = json_object_new_object();
    json_object_object_add(o, "name", json_object_new_string(e->name));
    json_object_object_add(o, "url", json_object_new_string(e->url ? e->url : ""));
    json_object_object_add(o, "model", json_object_new_string(e->model && *e->model ? e->model : "auto"));
    if (e->api_key_env) json_object_object_add(o, "api_key_env", json_object_new_string(e->api_key_env));
    else if (e->api_key && *e->api_key) {
        /* as written ("$KEY") while it still means the same */
        char *x = e->raw_key ? expand_env(e->raw_key) : NULL;
        json_object_object_add(o, "api_key",
                               json_object_new_string(x && !strcmp(x, e->api_key) ? e->raw_key : e->api_key));
        free(x);
    }
    if (e->description && *e->description)
        json_object_object_add(o, "description", json_object_new_string(e->description));
    if (e->context_window) json_object_object_add(o, "context_window", json_object_new_int(e->context_window));
    if (e->max_tokens) json_object_object_add(o, "max_tokens", json_object_new_int(e->max_tokens));
    if (e->parallel != 1) json_object_object_add(o, "parallel", json_object_new_int(e->parallel));
    put_d(o, "temperature", e->temperature);
    put_d(o, "top_p", e->top_p);
    if (e->top_k >= 0) json_object_object_add(o, "top_k", json_object_new_int(e->top_k));
    put_d(o, "min_p", e->min_p);
    put_d(o, "presence_penalty", e->presence_penalty);
    put_d(o, "repeat_penalty", e->repeat_penalty);
    if (e->thinking >= 0) json_object_object_add(o, "thinking", json_object_new_boolean(e->thinking));
    if (e->reasoning_effort && *e->reasoning_effort)
        json_object_object_add(o, "reasoning_effort", json_object_new_string(e->reasoning_effort));
    if (!e->send_reasoning) json_object_object_add(o, "send_reasoning", json_object_new_boolean(0));
    if (!e->vision) json_object_object_add(o, "vision", json_object_new_boolean(0));
    if (!e->native_tools) json_object_object_add(o, "native_tools", json_object_new_boolean(0));
    if (e->connect_timeout_s != 30) json_object_object_add(o, "connect_timeout", json_object_new_int(e->connect_timeout_s));
    if (e->idle_timeout_s) json_object_object_add(o, "idle_timeout", json_object_new_int(e->idle_timeout_s));
    if (e->extra) json_object_object_add(o, "extra_body", json_object_get(e->extra));
    if (e->headers.n) {
        json_object *h = json_object_new_object();
        for (size_t i = 0; i < e->headers.n; i++) {
            char *k = xstrdup(e->headers.v[i]);
            char *x = e->raw_headers.n == e->headers.n ? expand_env(e->raw_headers.v[i]) : NULL;
            if (x && !strcmp(x, k)) {
                free(k);
                k = xstrdup(e->raw_headers.v[i]);
            }
            free(x);
            char *c = strchr(k, ':');
            if (c) {
                *c = 0;
                const char *v = c + 1;
                while (*v == ' ') v++;
                json_object_object_add(h, k, json_object_new_string(v));
            }
            free(k);
        }
        json_object_object_add(o, "headers", h);
    }
    return o;
}

static json_object *names_json(const strlist *l)
{
    json_object *a = json_object_new_array();
    for (size_t i = 0; i < l->n; i++) json_object_array_add(a, json_object_new_string(l->v[i]));
    return a;
}

/* the origin of the last file a save wrote an API key into, -1 none */
static int saved_key_in = -1;

/* an MCP server as written in the "mcp" section (strings as configured) */
static json_object *mcp_to_json(const mcp_conf_t *m)
{
    json_object *o = json_object_new_object();
    int stdio = str_ieq(m->type, "stdio");
    if (!str_empty(m->type)) json_object_object_add(o, "type", json_object_new_string(m->type));
    if (stdio || !str_empty(m->command)) {
        if (!str_empty(m->command)) json_object_object_add(o, "command", json_object_new_string(m->command));
        if (m->args.n) json_object_object_add(o, "args", names_json(&m->args));
        if (!str_empty(m->cwd)) json_object_object_add(o, "cwd", json_object_new_string(m->cwd));
    }
    if (m->env.n) {
        json_object *e = json_object_new_object();
        for (size_t i = 0; i < m->env.n; i++) {
            const char *eq = strchr(m->env.v[i], '=');
            if (!eq) continue;
            char *k = xstrndup(m->env.v[i], (size_t)(eq - m->env.v[i]));
            json_object_object_add(e, k, json_object_new_string(eq + 1));
            free(k);
        }
        json_object_object_add(o, "env", e);
    }
    if (!str_empty(m->url)) json_object_object_add(o, "url", json_object_new_string(m->url));
    if (m->headers.n) {
        json_object *h = json_object_new_object();
        for (size_t i = 0; i < m->headers.n; i++) {
            const char *c = strchr(m->headers.v[i], ':');
            if (!c) continue;
            char *k = xstrndup(m->headers.v[i], (size_t)(c - m->headers.v[i]));
            const char *v = c + 1;
            while (*v == ' ') v++;
            json_object_object_add(h, k, json_object_new_string(v));
            free(k);
        }
        json_object_object_add(o, "headers", h);
    }
    if (m->timeout_s > 0) json_object_object_add(o, "timeout", json_object_new_int(m->timeout_s));
    if (m->disabled) json_object_object_add(o, "disabled", json_object_new_boolean(1));
    return o;
}

/* ---- general settings changed in the settings pane ---------------------- */

void conf_mark_changed(const char *key)
{
    if (!sl_has(&CF.changed, key)) sl_push(&CF.changed, key);
}

/* set "a.b.c" in root (objects made as needed); takes value */
static void json_set_path(json_object *root, const char *key, json_object *value)
{
    char *k = xstrdup(key);
    json_object *o = root;
    char *save = NULL, *part = strtok_r(k, ".", &save);
    while (part) {
        char *next = strtok_r(NULL, ".", &save);
        if (!next) {
            json_object_object_add(o, part, value);
            break;
        }
        json_object *c = jget(o, part);
        if (!c || !json_object_is_type(c, json_type_object)) {
            c = json_object_new_object();
            json_object_object_add(o, part, c);
        }
        o = c;
        part = next;
    }
    free(k);
}

static json_object *str_or_null(const char *s) { return s && *s ? json_object_new_string(s) : NULL; }

/* the current value of a general key, NULL for null / unknown */
static json_object *general_value(const char *k, int *known)
{
    *known = 1;
    if (!strcmp(k, "mode")) return json_object_new_string(mode_name(CF.mode));
    if (!strcmp(k, "max_steps")) return json_object_new_int(CF.max_steps);
    if (!strcmp(k, "compact_at")) return json_object_new_double(CF.compact_at);
    if (!strcmp(k, "tool_output_max")) return json_object_new_int(CF.tool_output_max);
    if (!strcmp(k, "lsp_auto")) return json_object_new_boolean(CF.lsp_auto);
    if (!strcmp(k, "permissions.allowed_tools")) return names_json(&CF.allowed_tools);
    if (!strcmp(k, "permissions.disabled_tools")) return names_json(&CF.disabled_tools);
    if (!strcmp(k, "context_files")) return names_json(&CF.context_files);
    if (!strcmp(k, "access.read")) return names_json(&CF.access_read);
    if (!strcmp(k, "access.write")) return names_json(&CF.access_write);
    if (!strcmp(k, "skills.enabled")) return json_object_new_boolean(CF.skills.enabled);
    if (!strcmp(k, "skills.paths")) return names_json(&CF.skills.paths);
    if (!strcmp(k, "web_search.provider")) return str_or_null(CF.search.provider);
    if (!strcmp(k, "web_search.url")) return str_or_null(CF.search.url);
    if (!strcmp(k, "web_search.api_key")) return str_or_null(CF.search.api_key);
    if (!strcmp(k, "shell")) return str_or_null(CF.shell);
    if (!strcmp(k, "system_prompt_extra")) return str_or_null(CF.system_extra);
    if (!strcmp(k, "ui.theme")) return str_or_null(CF.theme);
    if (!strcmp(k, "ui.ascii")) return json_object_new_boolean(CF.ascii);
    if (!strcmp(k, "ui.mouse")) return json_object_new_boolean(CF.mouse);
    *known = 0;
    return NULL;
}

/* write the changed general keys into root */
static void put_changed(json_object *root)
{
    /* yolo and unconfined do not belong in a file (any more) */
    json_object_object_del(root, "yolo");
    json_object_object_del(root, "unconfined");
    json_object *perm = jget(root, "permissions");
    if (perm && json_object_is_type(perm, json_type_object)) json_object_object_del(perm, "yolo");
    for (size_t i = 0; i < CF.changed.n; i++) {
        const char *k = CF.changed.v[i];
        /* only the global file (conf_save_team): a project may not open the
         * disk or switch questions off */
        if (str_starts(k, "access.") || !strcmp(k, "permissions.allowed_tools")) continue;
        int known;
        json_object *v = general_value(k, &known);
        if (!known) continue;
        if (!strcmp(k, "permissions.disabled_tools")) json_object_object_del(root, "disabled_tools"); /* the old place */
        if (!strcmp(k, "web_search.api_key") && v) {
            json_object *ws = jget(root, "web_search");
            if (ws && json_object_is_type(ws, json_type_object)) json_object_object_del(ws, "api_key_env");
        }
        if (v) {
            json_set_path(root, k, v);
        } else {
            /* null: remove the key */
            const char *dot = strrchr(k, '.');
            if (!dot) json_object_object_del(root, k);
            else {
                char *parent = xstrndup(k, (size_t)(dot - k));
                json_object *o = jget(root, parent);
                if (o && json_object_is_type(o, json_type_object)) json_object_object_del(o, dot + 1);
                free(parent);
            }
        }
    }
}

/* a language server as written in the "lsp" section; one that only
 * switches off a built-in server is {"disabled": true} */
static json_object *lsp_to_json(const lsp_conf_t *l)
{
    json_object *o = json_object_new_object();
    if (l->disabled && !l->filetypes.n) {
        json_object_object_add(o, "disabled", json_object_new_boolean(1));
        return o;
    }
    if (!str_empty(l->command)) json_object_object_add(o, "command", json_object_new_string(l->command));
    if (l->args.n) json_object_object_add(o, "args", names_json(&l->args));
    if (l->filetypes.n) json_object_object_add(o, "filetypes", names_json(&l->filetypes));
    if (l->root_markers.n) json_object_object_add(o, "root_markers", names_json(&l->root_markers));
    if (l->init_options) json_object_object_add(o, "init_options", json_object_get(l->init_options));
    if (l->disabled) json_object_object_add(o, "disabled", json_object_new_boolean(1));
    return o;
}

static void snapshot(json_object **at, json_object *now)
{
    if (*at) json_object_put(*at);
    *at = now;
}

static void set_name(char **at, const char *name)
{
    free(*at);
    *at = xstrdup(name);
}

static void take_snapshots(void)
{
    for (int i = 0; i < CF.neps; i++) snapshot(&CF.eps[i].loaded, ep_to_json(&CF.eps[i]));
    for (int i = 0; i < CF.nmcps; i++) {
        snapshot(&CF.mcps[i].loaded, mcp_to_json(&CF.mcps[i]));
        set_name(&CF.mcps[i].loaded_name, CF.mcps[i].name);
    }
    for (int i = 0; i < CF.nlsps; i++) {
        snapshot(&CF.lsps[i].loaded, lsp_to_json(&CF.lsps[i]));
        set_name(&CF.lsps[i].loaded_name, CF.lsps[i].name);
    }
}

/* what the user changed since "was" goes into the file's own entry: the
 * rest of it (other keys, "$KEY", what another file said) stays as it is */
static void merge_entry(json_object *dst, json_object *was, json_object *now)
{
    json_object_object_foreach(now, k, v)
    {
        json_object *old = was ? jget(was, k) : NULL;
        if (old && json_object_equal(old, v)) continue;
        if (!strcmp(k, "url")) json_object_object_del(dst, "base_url"); /* the other spelling */
        if (!strcmp(k, "api_key")) json_object_object_del(dst, "api_key_env");
        if (!strcmp(k, "api_key_env")) json_object_object_del(dst, "api_key");
        if (!strcmp(k, "disabled")) json_object_object_del(dst, "enabled");
        json_object_object_add(dst, k, json_object_get(v));
    }
    if (!was) return;
    json_object_object_foreach(was, k2, v2)
    {
        (void)v2;
        if (jget(now, k2)) continue;
        json_object_object_del(dst, k2);
        if (!strcmp(k2, "disabled")) json_object_object_del(dst, "enabled");
    }
}

/* the file's entry called name in a section that maps names to entries;
 * *sec gets the section it is in */
static json_object *find_server(json_object *root, const char *const *keys, const char *name, json_object **sec)
{
    for (int i = 0; keys[i]; i++) {
        json_object *s = jget(root, keys[i]), *e;
        if (!s || !json_object_is_type(s, json_type_object)) continue;
        e = jget(s, name);
        if (e && json_object_is_type(e, json_type_object)) {
            *sec = s;
            return e;
        }
    }
    return NULL;
}

/* one MCP or language server in one file; mine: the entry belongs here */
static void save_server(json_object *root, const char *const *keys, const char *name, const char *loaded_name,
                        json_object *was, int removed, int mine, int is_new, json_object *now)
{
    json_object *sec = NULL;
    json_object *e = loaded_name ? find_server(root, keys, loaded_name, &sec) : NULL;
    if (removed) {
        while (e) { /* it may be in both sections */
            json_object_object_del(sec, loaded_name);
            e = find_server(root, keys, loaded_name, &sec);
        }
    } else if (e && mine && !is_new) {
        merge_entry(e, was, now);
        if (strcmp(name, loaded_name)) {
            json_object_get(e);
            json_object_object_del(sec, loaded_name);
            json_object_object_add(sec, name, e);
        }
    } else if (mine) {
        if (e) json_object_object_del(sec, loaded_name);
        for (int i = 0; keys[i] && !sec; i++) {
            sec = jget(root, keys[i]);
            if (sec && !json_object_is_type(sec, json_type_object)) sec = NULL;
        }
        if (!sec) {
            sec = json_object_new_object();
            json_object_object_add(root, keys[0], sec);
        }
        json_object_object_add(sec, name, json_object_get(now));
    }
    json_object_put(now);
}

static json_object *find_endpoint(json_object *arr, const char *name, size_t *at)
{
    for (size_t i = 0; i < json_object_array_length(arr); i++) {
        json_object *e = json_object_array_get_idx(arr, i);
        const char *n = jstr(e, "name");
        char *d = n ? NULL : xasprintf("ep%zu", i + 1); /* the name it got when it was read */
        int hit = !strcmp(n ? n : d, name);
        free(d);
        if (hit) {
            *at = i;
            return e;
        }
    }
    return NULL;
}

/* a key or a credential header written out in an entry */
static int has_secret(json_object *o)
{
    const char *k = jstr(o, "api_key");
    if (k && *k && !strchr(k, '$')) return 1;
    json_object *h = jget(o, "headers");
    if (h && json_object_is_type(h, json_type_object)) {
        json_object_object_foreach(h, name, v)
        {
            const char *s = json_object_get_string(v);
            if (s && *s && !strchr(s, '$') &&
                (strcasestr(name, "auth") || strcasestr(name, "key") || strcasestr(name, "token") ||
                 strcasestr(name, "secret") || strcasestr(name, "cookie")))
                return 1;
        }
    }
    return 0;
}

/* rewrite one file: its endpoints (and, for the primary file, the team) */
static int save_file(const char *path, int origin, int primary, char **err)
{
    size_t len;
    char *txt = file_read(path, &len);
    json_object *root = txt && *txt ? jparse(txt, NULL) : json_object_new_object();
    free(txt);
    if (!root || !json_object_is_type(root, json_type_object)) {
        if (root) json_object_put(root);
        *err = xasprintf("%s is not valid JSON; not changed", path);
        return -1;
    }
    json_object *arr = jget(root, "endpoints");
    if (!arr || !json_object_is_type(arr, json_type_array)) {
        arr = json_object_new_array();
        json_object_object_add(root, "endpoints", arr);
    }
    for (int i = 0; i < CF.neps; i++) {
        endpoint_t *e = &CF.eps[i];
        int mine = e->origin == origin || (primary && e->origin == EO_NEW);
        size_t at = 0;
        const char *was = e->loaded ? jstr(e->loaded, "name") : NULL;
        json_object *in = was ? find_endpoint(arr, was, &at) : NULL;
        if (e->removed) {
            if (in) json_object_array_del_idx(arr, at, 1);
        } else if (mine) {
            json_object *now = ep_to_json(e);
            if (in) merge_entry(in, e->loaded, now);
            else json_object_array_add(arr, json_object_get(now));
            json_object_put(now);
        }
    }
    static const char *const mcp_keys[] = {"mcp", "mcpServers", NULL}, *const lsp_keys[] = {"lsp", NULL};
    for (int i = 0; i < CF.nmcps; i++) {
        mcp_conf_t *m = &CF.mcps[i];
        save_server(root, mcp_keys, m->name, m->loaded_name, m->loaded, m->removed,
                    m->origin == origin || (primary && m->origin == EO_NEW), m->origin == EO_NEW, mcp_to_json(m));
    }
    for (int i = 0; i < CF.nlsps; i++) {
        lsp_conf_t *l = &CF.lsps[i];
        save_server(root, lsp_keys, l->name, l->loaded_name, l->loaded, l->removed,
                    l->origin == origin || (primary && l->origin == EO_NEW), l->origin == EO_NEW, lsp_to_json(l));
    }
    if (primary) {
        if (CF.default_ep < CF.neps && !CF.eps[CF.default_ep].removed)
            json_object_object_add(root, "default", json_object_new_string(CF.eps[CF.default_ep].name));
        json_object *en = jget(root, "ensemble");
        if (!en || !json_object_is_type(en, json_type_object)) {
            en = json_object_new_object();
            json_object_object_add(root, "ensemble", en);
        }
        json_object_object_add(en, "workers", names_json(&CF.ensemble.workers));
        if (CF.ensemble.judge) json_object_object_add(en, "judge", json_object_new_string(CF.ensemble.judge));
        json_object_object_add(en, "isolation", json_object_new_string(CF.ensemble.isolation == ISO_COPY ? "copy" : "readonly"));
        json_object_object_add(en, "judge_mode", json_object_new_string(CF.ensemble.live ? "live" : "end"));
        json_object_object_add(en, "rounds", json_object_new_int(CF.ensemble.rounds));
        json_object_object_add(en, "auto_apply", json_object_new_boolean(CF.ensemble.auto_apply));
        json_object_object_add(en, "diverse", json_object_new_boolean(CF.ensemble.diverse));
        json_object_object_add(en, "n", json_object_new_int(CF.ensemble.n));
        json_object_object_add(en, "check_timeout", json_object_new_int(CF.ensemble.check_timeout));
        json_object_object_add(en, "live_every", json_object_new_int(CF.ensemble.live_every));
        json_object_object_add(en, "live_max_visits", json_object_new_int(CF.ensemble.live_max_visits));
        if (CF.ensemble.test_command && *CF.ensemble.test_command)
            json_object_object_add(en, "test_command", json_object_new_string(CF.ensemble.test_command));
        else
            json_object_object_del(en, "test_command");
        json_object *or = jget(root, "orchestra");
        if (!or || !json_object_is_type(or, json_type_object)) {
            or = json_object_new_object();
            json_object_object_add(root, "orchestra", or);
        }
        if (CF.orchestra.master) json_object_object_add(or, "master", json_object_new_string(CF.orchestra.master));
        json_object_object_add(or, "workers", names_json(&CF.orchestra.workers));
        json_object_object_add(or, "max_parallel", json_object_new_int(CF.orchestra.max_parallel));
        json_object *tm = jget(root, "team");
        if (!tm || !json_object_is_type(tm, json_type_object)) {
            tm = json_object_new_object();
            json_object_object_add(root, "team", tm);
        }
        const char *const keys[] = {"plan", "solve", "review", "repair", "test_command"};
        const char *const vals[] = {CF.team.plan, CF.team.solve, CF.team.review, CF.team.repair,
                                    CF.team.test_command};
        for (size_t i = 0; i < ARRAY_LEN(keys); i++) {
            if (vals[i] && *vals[i]) json_object_object_add(tm, keys[i], json_object_new_string(vals[i]));
            else json_object_object_del(tm, keys[i]);
        }
        json_object_object_add(tm, "ideate", names_json(&CF.team.ideate));
        json_object_object_add(tm, "ideators", json_object_new_int(CF.team.ideators));
        json_object_object_add(tm, "solvers", json_object_new_int(CF.team.solvers));
        json_object_object_add(tm, "rounds", json_object_new_int(CF.team.rounds));
        json_object_object_add(tm, "candidates", json_object_new_int(CF.team.candidates));
        json_object_object_add(tm, "budget", json_object_new_int(CF.team.budget));
        json_object_object_add(tm, "check_timeout", json_object_new_int(CF.team.check_timeout));
        put_changed(root);
    }
    /* keys typed in the settings are stored in the file: only for its owner */
    int has_key = 0;
    for (size_t i = 0; i < json_object_array_length(arr); i++)
        if (has_secret(json_object_array_get_idx(arr, i))) has_key = 1;
    for (int i = 0; mcp_keys[i]; i++) {
        json_object *ms = jget(root, mcp_keys[i]);
        if (!ms || !json_object_is_type(ms, json_type_object)) continue;
        json_object_object_foreach(ms, name, m)
        {
            (void)name;
            if (has_secret(m)) has_key = 1;
        }
    }
    const char *out = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PRETTY | JSON_C_TO_STRING_SPACED |
                                                               JSON_C_TO_STRING_NOSLASHESCAPE);
    char *dir = xstrdup(path);
    char *sl = strrchr(dir, '/');
    if (sl) {
        *sl = 0;
        mkdir_p(dir);
    }
    free(dir);
    int r = file_write(path, out, strlen(out));
    if (r) *err = xasprintf("cannot write %s: %s", path, strerror(errno));
    else if (has_key) {
        chmod(path, 0600);
        saved_key_in = origin;
    }
    json_object_put(root);
    return r;
}

int conf_save_team(char **where, char **err)
{
    *err = NULL;
    const char *prim = conf_primary_path();
    strbuf w;
    sb_init(&w);
    int r = 0;
    saved_key_in = -1;
    if (explicit_path_s) {
        /* one file holds everything */
        for (int i = 0; i < CF.neps; i++)
            if (CF.eps[i].origin != EO_EXPLICIT) CF.eps[i].origin = EO_NEW;
        for (int i = 0; i < CF.nmcps; i++)
            if (CF.mcps[i].origin != EO_EXPLICIT) CF.mcps[i].origin = EO_NEW;
        for (int i = 0; i < CF.nlsps; i++)
            if (CF.lsps[i].origin != EO_EXPLICIT) CF.lsps[i].origin = EO_NEW;
        r = save_file(explicit_path_s, EO_EXPLICIT, 1, err);
        sb_add(&w, explicit_path_s);
    } else {
        int prim_is_project = project_path && !strcmp(prim, project_path);
        char *g = user_conf_path();
        /* the global file: its endpoints; the team too when there is no project file */
        int any_global = 0;
        for (int i = 0; i < CF.neps; i++)
            if (CF.eps[i].origin == EO_GLOBAL || CF.eps[i].removed) any_global = 1;
        /* a deleted global MCP server counts too: the file must lose it */
        for (int i = 0; i < CF.nmcps; i++)
            if (CF.mcps[i].origin == EO_GLOBAL || CF.mcps[i].removed) any_global = 1;
        for (int i = 0; i < CF.nlsps; i++)
            if (CF.lsps[i].origin == EO_GLOBAL || CF.lsps[i].removed) any_global = 1;
        if (any_global || !prim_is_project) {
            r = save_file(g, EO_GLOBAL, !prim_is_project, err);
            sb_add(&w, g);
        }
        if (!r && prim_is_project) {
            r = save_file(project_path, EO_PROJECT, 1, err);
            sb_printf(&w, "%s%s", w.len ? " and " : "", project_path);
        }
        free(g);
    }
    if (!r) {
        int to = explicit_path_s ? EO_EXPLICIT : (project_path && !strcmp(prim, project_path)) ? EO_PROJECT : EO_GLOBAL;
        for (int i = 0; i < CF.neps; i++)
            if (CF.eps[i].origin == EO_NEW) CF.eps[i].origin = to;
        for (int i = 0; i < CF.nmcps; i++)
            if (CF.mcps[i].origin == EO_NEW) CF.mcps[i].origin = to;
        for (int i = 0; i < CF.nlsps; i++)
            if (CF.lsps[i].origin == EO_NEW) CF.lsps[i].origin = to;
        take_snapshots();
    }
    /* the access lists go to the global (or --config) file only: a project
     * file cannot open more of the disk */
    for (size_t i = 0; !r && i < CF.changed.n; i++)
        if (str_starts(CF.changed.v[i], "access.") || !strcmp(CF.changed.v[i], "permissions.allowed_tools")) {
            int known;
            json_object *v = general_value(CF.changed.v[i], &known);
            if (v && conf_save_setting(CF.changed.v[i], v) < 0) {
                *err = xasprintf("cannot write %s to the global configuration", CF.changed.v[i]);
                r = -1;
            }
        }
    if (!r) sl_free(&CF.changed);
    if (!r && saved_key_in == EO_PROJECT)
        sb_add(&w, " (it holds an API key now: keep .nuclear-agent.json out of git)");
    else if (!r && saved_key_in >= 0)
        sb_add(&w, " (with an API key: readable only by you)");
    *where = sb_steal(&w);
    return r;
}

endpoint_t *conf_endpoint(const char *name)
{
    int i = conf_endpoint_index(name);
    return i >= 0 ? &CF.eps[i] : NULL;
}

const char *ep_model(const endpoint_t *ep)
{
    if (ep->model && *ep->model && strcmp(ep->model, "auto")) return ep->model;
    if (ep->detected_model) return ep->detected_model;
    return "default";
}

int ep_context(const endpoint_t *ep)
{
    if (ep->context_window > 0) return ep->context_window;
    if (ep->detected_ctx > 0) return ep->detected_ctx;
    return 32768;
}

const char *conf_example(void)
{
    return "{\n"
           "  \"endpoints\": [\n"
           "    {\n"
           "      \"name\": \"local\",\n"
           "      \"url\": \"http://localhost:8080/v1\",\n"
           "      \"model\": \"auto\",\n"
           "      \"description\": \"Qwen, fast, good at code\",\n"
           "      \"context_window\": 0,\n"
           "      \"max_tokens\": 32768,\n"
           "      \"temperature\": 0.6, \"top_p\": 0.95, \"top_k\": 20, \"min_p\": 0,\n"
           "      \"vision\": true,\n"
           "      \"parallel\": 1\n"
           "    },\n"
           "    {\n"
           "      \"name\": \"qe\",\n"
           "      \"url\": \"http://127.0.0.1:8097/v1\",\n"
           "      \"model\": \"qe\",\n"
           "      \"description\": \"Qwen3.8-Flash-Next on qe, slow prefill, strong reasoning\"\n"
           "    }\n"
           "  ],\n"
           "  \"default\": \"local\",\n"
           "  \"mode\": \"single\",\n"
           "  \"ensemble\": { \"workers\": [], \"n\": 0, \"judge\": null, \"rounds\": 0,\n"
           "                \"diverse\": true, \"test_command\": null, \"check_timeout\": 300,\n"
           "                \"isolation\": \"copy\", \"auto_apply\": false,\n"
           "                \"judge_mode\": \"end\", \"live_every\": 4, \"live_max_visits\": 0 },\n"
           "  \"orchestra\": { \"master\": null, \"workers\": [], \"max_parallel\": 0 },\n"
           "  \"team\": { \"plan\": null, \"ideate\": [], \"solve\": null, \"review\": null,\n"
           "            \"repair\": null, \"test_command\": null, \"ideators\": 0, \"solvers\": 0,\n"
           "            \"rounds\": 6, \"candidates\": 0, \"budget\": 0,\n"
           "            \"check_timeout\": 300 },\n"
           "  \"skills\": { \"enabled\": true, \"paths\": [] },\n"
           "  \"mcp\": {\n"
           "    \"example-stdio\": { \"command\": \"npx\", \"args\": [\"-y\", "
           "\"@modelcontextprotocol/server-everything\"], \"disabled\": true },\n"
           "    \"example-http\": { \"type\": \"http\", \"url\": \"https://example.org/mcp\",\n"
           "                      \"headers\": { \"Authorization\": \"Bearer ${TOKEN}\" }, "
           "\"disabled\": true }\n"
           "  },\n"
           "  \"lsp_auto\": true,\n"
           "  \"permissions\": {\n"
           "    \"allowed_tools\": [\"bash:git status*\", \"bash:make*\"],\n"
           "    \"disabled_tools\": [\"sourcegraph\"]\n"
           "  },\n"
           "  \"access\": { \"read\": [], \"write\": [] },\n"
           "  \"max_steps\": 0,\n"
           "  \"compact_at\": 0.85,\n"
           "  \"tool_output_max\": 30000,\n"
           "  \"ui\": { \"theme\": \"default\", \"ascii\": false, \"mouse\": true }\n"
           "}\n";
}

char *conf_write_example(void)
{
    char *p = user_conf_path();
    if (file_exists(p)) return p;
    const char *ex = conf_example();
    if (file_write(p, ex, strlen(ex)) < 0) {
        free(p);
        return NULL;
    }
    return p;
}

/* key like "permissions.yolo" */
int conf_save_setting(const char *key, json_object *value)
{
    char *p = explicit_path_s ? xstrdup(explicit_path_s) : user_conf_path();
    size_t len;
    char *txt = file_read(p, &len);
    json_object *root = txt ? jparse(txt, NULL) : json_object_new_object();
    free(txt);
    if (!root || !json_object_is_type(root, json_type_object)) {
        if (root) json_object_put(root);
        free(p);
        json_object_put(value);
        return -1;
    }
    char *k = xstrdup(key);
    json_object *o = root;
    char *save = NULL, *part = strtok_r(k, ".", &save);
    while (part) {
        char *next = strtok_r(NULL, ".", &save);
        if (!next) {
            json_object_object_add(o, part, value);
            break;
        }
        json_object *c = jget(o, part);
        if (!c || !json_object_is_type(c, json_type_object)) {
            c = json_object_new_object();
            json_object_object_add(o, part, c);
        }
        o = c;
        part = next;
    }
    free(k);
    const char *out = json_object_to_json_string_ext(root, JSON_C_TO_STRING_PRETTY |
                                                               JSON_C_TO_STRING_SPACED |
                                                               JSON_C_TO_STRING_NOSLASHESCAPE);
    int r = file_write(p, out, strlen(out));
    json_object_put(root);
    free(p);
    return r;
}
