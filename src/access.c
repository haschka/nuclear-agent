/* access.c - trust, the file tools' access check, grants, the
 * request_access tool and the shell sandbox's directories (see access.h) */
#define _GNU_SOURCE
#include "access.h"

#include "conf.h"
#include "skills.h"
#include "tools.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* ---- trust ------------------------------------------------------------- */

static char *trust_path(void) { return xasprintf("%s/trusted", config_dir()); }

void trust_list(strlist *out)
{
    sl_init(out);
    char *p = trust_path();
    char *txt = file_read(p, NULL);
    free(p);
    if (!txt) return;
    for (char *save = NULL, *l = strtok_r(txt, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) {
        str_trim(l);
        if (*l == '/' && !sl_has(out, l)) sl_push(out, l);
    }
    free(txt);
}

int trust_save(const strlist *dirs)
{
    strbuf b;
    sb_init(&b);
    sb_add(&b, "# directories trusted by nuclear-agent (each with everything below it)\n");
    for (size_t i = 0; i < dirs->n; i++) sb_printf(&b, "%s\n", dirs->v[i]);
    mkdir_p(config_dir());
    char *p = trust_path();
    int r = file_write(p, b.s ? b.s : "", b.len);
    free(p);
    sb_free(&b);
    return r;
}

/* p is d or below it (both real paths) */
static int path_under(const char *p, const char *d)
{
    if (!strcmp(d, "/")) return 1;
    size_t n = strlen(d);
    return !strncmp(p, d, n) && (p[n] == '/' || !p[n]);
}

int trust_check(const char *dir, int force)
{
    char *real = realpath(dir, NULL);
    if (!real) real = xstrdup(dir);
    if (force) {
        free(real);
        return 1;
    }
    strlist t;
    trust_list(&t);
    for (size_t i = 0; i < t.n; i++)
        if (path_under(real, t.v[i])) {
            sl_free(&t);
            free(real);
            return 1;
        }
    /* ask on the terminal, also when stdin is a pipe (-p with a prompt from stdin) */
    FILE *tty = fopen("/dev/tty", "r+");
    if (!tty) {
        fprintf(stderr,
                "nuclear-agent: %s is not a trusted directory, and there is no terminal to ask.\n"
                "Run nuclear-agent there once interactively, or pass --trust.\n",
                real);
        sl_free(&t);
        free(real);
        return 0;
    }
    const char *home = getenv("HOME");
    char *rhome = home ? realpath(home, NULL) : NULL;
    int broad = !strcmp(real, "/") || (rhome && !strcmp(real, rhome));
    fprintf(tty,
            "\nnuclear-agent: do you trust the files in this directory?\n\n"
            "  %s\n\n"
            "The agent follows the instructions and settings it finds here (AGENTS.md,\n"
            ".nuclear-agent.json, skills), may read and change every file below it, and\n"
            "runs its commands here. Outside it, only /tmp is open to the agent unless you\n"
            "allow more.\n",
            real);
    if (broad)
        fprintf(tty, "\nCareful: this is %s. Every file in it would be open to the agent;\n"
                     "start nuclear-agent in a project directory instead.\n",
                !strcmp(real, "/") ? "the root directory" : "your home directory");
    fprintf(tty, "\n  y  yes, and remember it\n"
                 "  o  only this time\n"
                 "  n  no: quit\n\n"
                 "Trust it? [y/o/N] ");
    fflush(tty);
    char line[64] = "";
    int ok = 0;
    if (fgets(line, sizeof(line), tty)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (*s == 'y' || *s == 'Y') {
            ok = 1;
            sl_push(&t, real);
            if (trust_save(&t) < 0)
                fprintf(tty, "nuclear-agent: cannot save it in %s/trusted: %s\n", config_dir(), strerror(errno));
        } else if (*s == 'o' || *s == 'O') {
            ok = 1;
        }
    }
    if (!ok) fprintf(tty, "Not trusted: nuclear-agent quits.\n");
    fclose(tty);
    free(rhome);
    sl_free(&t);
    free(real);
    return ok;
}

/* ---- grants and the access check ---------------------------------------- */

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static char *project;      /* real path */
static char *tmp_real;     /* real path of /tmp */
static strlist g_read, g_write; /* session grants (real paths); the saved ones are in CF */

/* the real path of p, also when it does not exist yet: the nearest
 * existing directory resolved, the rest appended (malloc'd) */
static char *real_of(const char *p)
{
    char *r = realpath(p, NULL);
    if (r) return r;
    char *d = xstrdup(p);
    for (;;) {
        char *sl = strrchr(d, '/');
        if (!sl) {
            free(d);
            return xstrdup(p);
        }
        if (sl == d) {
            d[1] = 0;
        } else {
            *sl = 0;
        }
        r = realpath(d, NULL);
        if (r) {
            const char *rest = p + strlen(d);
            while (*rest == '/') rest++;
            char *o = !strcmp(r, "/") ? xasprintf("/%s", rest) : *rest ? xasprintf("%s/%s", r, rest) : xstrdup(r);
            free(r);
            free(d);
            return o;
        }
        if (!strcmp(d, "/")) {
            free(d);
            return xstrdup(p);
        }
    }
}

static void add_real(strlist *l, const char *dir)
{
    char *r = real_of(dir);
    if (!sl_has(l, r)) sl_push(l, r);
    free(r);
}

void access_init(const char *proj)
{
    pthread_mutex_lock(&mu);
    project = real_of(proj);
    tmp_real = real_of("/tmp");
    pthread_mutex_unlock(&mu);
}

void access_grant(const char *dir, int write, int save)
{
    if (!save) {
        pthread_mutex_lock(&mu);
        add_real(write ? &g_write : &g_read, dir);
        pthread_mutex_unlock(&mu);
    } else {
        strlist *l = write ? &CF.access_write : &CF.access_read;
        char *r = real_of(dir);
        app_lock();
        if (!sl_has(l, r)) sl_push(l, r);
        json_object *a = json_object_new_array();
        for (size_t i = 0; i < l->n; i++) json_object_array_add(a, json_object_new_string(l->v[i]));
        app_unlock();
        conf_save_setting(write ? "access.write" : "access.read", a);
        free(r);
    }
}

/* the directories an agent may write (rw) and only read (ro), real paths */
static void agent_dirs(agent_t *a, strlist *rw, strlist *ro)
{
    sl_init(rw);
    sl_init(ro);
    pthread_mutex_lock(&mu);
    /* an isolated worker (ensemble, team) changes only its copy: the
     * project itself is read-only for it (shell and file tools alike) */
    if (project) sl_push(a && a->copy_root ? ro : rw, project);
    for (size_t i = 0; i < g_write.n; i++) sl_push(rw, g_write.v[i]);
    for (size_t i = 0; i < g_read.n; i++) sl_push(ro, g_read.v[i]);
    pthread_mutex_unlock(&mu);
    app_lock();
    strlist cw, cr;
    sl_init(&cw);
    sl_init(&cr);
    for (size_t i = 0; i < CF.access_write.n; i++) sl_push(&cw, CF.access_write.v[i]);
    for (size_t i = 0; i < CF.access_read.n; i++) sl_push(&cr, CF.access_read.v[i]);
    app_unlock();
    for (size_t i = 0; i < cw.n; i++) add_real(rw, cw.v[i]);
    for (size_t i = 0; i < cr.n; i++) add_real(ro, cr.v[i]);
    sl_free(&cw);
    sl_free(&cr);
    if (a && a->copy_root) {
        add_real(rw, a->copy_root);
        char *t = xasprintf("%s-tmp", a->copy_root);
        add_real(rw, t);
        free(t);
    }
    /* what the program shows the model: long outputs, job logs, skills */
    /* this process's own: other sessions' logs stay hidden */
    char *o = xasprintf("%s/outputs/%d", data_dir(), (int)getpid());
    add_real(ro, o);
    free(o);
    o = xasprintf("%s/jobs/%d", data_dir(), (int)getpid());
    add_real(ro, o);
    free(o);
    for (int i = 0; i < skills_count(); i++) {
        const skill_t *s = skill_at(i);
        if (s && s->dir) add_real(ro, s->dir);
    }
}

/* every existing component of p below /tmp is the user's */
static int tmp_owned(const char *p)
{
    size_t n = strlen(tmp_real);
    char *b = xstrdup(p);
    int ok = 1, any = 0;
    for (size_t i = n + 1; ok; i++) {
        if (b[i] != '/' && b[i] != 0) continue;
        char c = b[i];
        b[i] = 0;
        struct stat st;
        if (lstat(b, &st) < 0) {
            b[i] = c;
            break; /* the rest does not exist yet */
        }
        any = 1;
        if (st.st_uid != getuid()) ok = 0;
        b[i] = c;
        if (!c) break;
    }
    free(b);
    (void)any;
    return ok;
}

int access_check(agent_t *a, const char *abs, int write, char **why)
{
    *why = NULL;
    if (!project || CF.unconfined) return 0; /* not set up (tests), or unconfined */
    char *r = real_of(abs);
    strlist rw, ro;
    agent_dirs(a, &rw, &ro);
    int ok = 0;
    for (size_t i = 0; i < rw.n && !ok; i++) ok = path_under(r, rw.v[i]);
    for (size_t i = 0; !write && i < ro.n && !ok; i++) ok = path_under(r, ro.v[i]);
    if (!ok && path_under(r, tmp_real) && strcmp(r, tmp_real)) {
        ok = tmp_owned(r);
        if (!ok) {
            *why = xasprintf("%s belongs to another user: in /tmp only your own files and directories "
                             "can be read and changed.",
                             r);
            goto out;
        }
    }
    if (!ok && write) {
        int in_ro = 0;
        for (size_t i = 0; i < ro.n && !in_ro; i++) in_ro = path_under(r, ro.v[i]);
        if (in_ro) {
            *why = xasprintf("%s may only be read: the user allowed reading there, not changing. "
                             "Call request_access with write true if the user asked you to change it.",
                             r);
            goto out;
        }
    }
    if (!ok)
        *why = xasprintf("%s is outside the project (%s) and /tmp, so you cannot %s it. Do not try to "
                         "get around this (shell commands cannot reach it either). If the user asked "
                         "you to work there, call request_access with the directory; otherwise work "
                         "inside the project.",
                         r, project, write ? "change" : "read");
    else if (write) {
        int w = 0;
        for (size_t i = 0; i < rw.n && !w; i++) w = path_under(r, rw.v[i]);
        if (!w && !path_under(r, tmp_real)) {
            ok = 0;
            *why = xasprintf("%s may only be read: the user allowed reading there, not changing. "
                             "Call request_access with write true if the user asked you to change it.",
                             r);
        }
    }
out:
    sl_free(&rw);
    sl_free(&ro);
    free(r);
    return ok ? 0 : -1;
}

sandbox_t *access_sandbox(agent_t *a)
{
    if (CF.unconfined || !sandbox_available(NULL)) return NULL;
    strlist rw, ro;
    agent_dirs(a, &rw, &ro);
    sandbox_t *sb = sandbox_new(&rw, &ro);
    sl_free(&rw);
    sl_free(&ro);
    return sb;
}

int access_run(const char *dir, const char *const argv[], int timeout_s, size_t max_out, volatile int *cancel,
               proc_result *r)
{
    sandbox_t *sb = NULL;
    if (!CF.unconfined) {
        const char *why = NULL;
        if (!sandbox_available(&why)) {
            memset(r, 0, sizeof(*r));
            r->fd = -1;
            r->out = xasprintf("not run: commands cannot be confined here (%s); --unconfined allows it", why);
            return -1;
        }
        strlist rw, ro;
        agent_dirs(NULL, &ro, &rw); /* the order: all of it is only readable here */
        for (size_t i = 0; i < rw.n; i++) sl_push(&ro, rw.v[i]);
        sl_free(&rw);
        sl_init(&rw);
        add_real(&rw, dir);
        sb = sandbox_new(&rw, &ro);
        sl_free(&rw);
        sl_free(&ro);
        if (!sb) {
            memset(r, 0, sizeof(*r));
            r->fd = -1;
            r->out = xstrdup("not run: the directory is /, so nothing would be confined");
            return -1;
        }
    }
    int rc = proc_run_setup(argv, dir, NULL, timeout_s * 1000, max_out, cancel, NULL, NULL, NULL,
                            sb ? sandbox_enter : NULL, sb, r);
    sandbox_free(sb);
    return rc;
}

/* ---- the request_access tool ------------------------------------------- */

static int run_request_access(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    static const char *const kp[] = {"path", "directory", "dir", NULL};
    const char *p = targ(args, kp);
    const char *reason = jstr(args, "reason");
    int write = jbool(args, "write", 0);
    if (str_empty(p)) {
        tool_err(c, "request_access needs \"path\": the directory you need.");
        return 0;
    }
    if (str_empty(reason)) {
        tool_err(c, "request_access needs \"reason\": what the user asked for that needs this directory.");
        return 0;
    }
    if (write && c->agent && (c->agent->flags & AF_READONLY)) {
        tool_err(c, "You are a read-only agent: you can ask only to read (write false).");
        return 0;
    }
    char *abs = path_resolve(c->cwd ? c->cwd : A.cwd, p);
    /* a file stands for its directory */
    if (file_exists(abs) && !dir_exists(abs)) {
        char *sl = strrchr(abs, '/');
        if (sl && sl != abs) *sl = 0;
    }
    char *dir = real_of(abs);
    free(abs);
    char *why = NULL;
    if (access_check(c->agent, dir, write, &why) == 0) {
        tool_out(c, "You may already %s %s.", write ? "read and change files in" : "read", dir);
        free(dir);
        return 0;
    }
    free(why);
    if (!strcmp(dir, "/")) {
        tool_err(c, "Access to the whole file system cannot be granted; ask for the directory you need.");
        free(dir);
        return 0;
    }
    if (A.headless) {
        tool_err(c, "This is a non-interactive run: nobody can grant access to %s. Start nuclear-agent with "
                    "--allow-%s %s for it.",
                 dir, write ? "write" : "read", dir);
        free(dir);
        return 0;
    }
    char *q = xasprintf("The agent asks to %s files in\n  %s\n(and everything below it). Its reason: %s",
                        write ? "READ AND CHANGE" : "READ", dir, reason);
    strlist opts;
    sl_init(&opts);
    sl_push(&opts, "Allow for this session");
    sl_push(&opts, "Allow always (saved in the global configuration)");
    sl_push(&opts, "Deny");
    char *ans = ask_user(c->agent, q, &opts);
    free(q);
    sl_free(&opts);
    if (ans && (!strcmp(ans, "Allow for this session") || str_starts(ans, "Allow always"))) {
        int save = str_starts(ans, "Allow always");
        access_grant(dir, write, save);
        tool_out(c, "The user allowed you to %s %s%s. Shell commands can reach it from now on too.",
                 write ? "read and change files in" : "read", dir, save ? " (saved)" : " for this session");
        logmsg("access: %s granted for %s%s", write ? "write" : "read", dir, save ? " (saved)" : "");
    } else if (ans && strcmp(ans, "Deny")) {
        tool_err(c, "The user did not allow access to %s and said: %s", dir, ans);
    } else {
        tool_err(c, "The user did not allow access to %s. Do not try to reach it another way; continue "
                    "inside the project or ask the user what to do.",
                 dir);
    }
    free(ans);
    free(dir);
    return 0;
}

static char *sum_request_access(json_object *args, tool_t *t)
{
    (void)t;
    const char *p = jstr(args, "path");
    return xasprintf("%s %s", jbool(args, "write", 0) ? "read+write" : "read", p ? p : "");
}

void access_register_tools(void)
{
    tools_register(tool_new(
        "request_access",
        "Ask the user to open a directory outside the project to you. You can read and change files "
        "only in the project directory and in /tmp (your own files there); file tools and shell "
        "commands cannot see anything else. Call this ONLY when the user asked you to work with files "
        "outside the project (for example \"look at ~/notes\" or \"install into ~/.local\"), never to "
        "explore or look around. Ask for the smallest directory you need and say which request of the "
        "user needs it. The user decides; if they deny, do not try again.",
        "{\"type\":\"object\",\"properties\":{"
        "\"path\":{\"type\":\"string\",\"description\":\"The directory (absolute or ~/...)\"},"
        "\"write\":{\"type\":\"boolean\",\"description\":\"true to change files there too; false to "
        "only read (default)\"},"
        "\"reason\":{\"type\":\"string\",\"description\":\"What the user asked for that needs it\"}},"
        "\"required\":[\"path\",\"reason\"]}",
        T_READONLY, run_request_access, sum_request_access));
}
