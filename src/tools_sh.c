/* tools_sh.c - the shell tools: bash (with a working directory that
 * persists between calls), background jobs (job_output, job_kill) */
#define _GNU_SOURCE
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
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_TIMEOUT_S 120
#define MAX_TIMEOUT_S 1800

static const char *const env_add[] = {"TERM=dumb",       "PAGER=cat",   "GIT_PAGER=cat",
                                      "GIT_EDITOR=true", "EDITOR=true", "NO_COLOR=1",
                                      "NUCLEAR_AGENT=1", NULL};

static const char *shell_name(void) { return !str_empty(CF.shell) ? CF.shell : "bash"; }

static size_t out_max(void) { return CF.tool_output_max > 0 ? (size_t)CF.tool_output_max : 30000; }

/* ======================================================================
 * read-only command detection
 * ====================================================================== */

/* the words of one command segment, quotes removed (approximately) */
static void seg_words(const char *s, size_t n, strlist *w)
{
    strbuf cur;
    sb_init(&cur);
    int in = 0, have = 0;
    char q = 0;
    for (size_t i = 0; i < n; i++) {
        char ch = s[i];
        if (q) {
            if (ch == q) q = 0;
            else if (ch == '\\' && q == '"' && i + 1 < n) sb_addc(&cur, s[++i]);
            else sb_addc(&cur, ch);
            continue;
        }
        if (ch == '\'' || ch == '"') {
            q = ch;
            in = have = 1;
            continue;
        }
        if (ch == '\\' && i + 1 < n) {
            sb_addc(&cur, s[++i]);
            in = have = 1;
            continue;
        }
        if (isspace((unsigned char)ch)) {
            if (in) {
                sl_push(w, sb_str(&cur));
                sb_clear(&cur);
                in = have = 0;
            }
            continue;
        }
        sb_addc(&cur, ch);
        in = have = 1;
    }
    if (in || have) sl_push(w, sb_str(&cur));
    sb_free(&cur);
}

static int is_assignment(const char *w)
{
    if (!(isalpha((unsigned char)*w) || *w == '_')) return 0;
    for (const char *p = w; *p; p++) {
        if (*p == '=') return 1;
        if (!isalnum((unsigned char)*p) && *p != '_') return 0;
    }
    return 0;
}

static int word_in(const char *w, const char *const *set)
{
    for (int i = 0; set[i]; i++)
        if (!strcmp(w, set[i])) return 1;
    return 0;
}

static int seg_safe_words(const strlist *w);

/* drop redirections (already checked by the caller) before judging */
static int seg_safe(const strlist *in)
{
    strlist w;
    sl_init(&w);
    for (size_t i = 0; i < in->n; i++) {
        const char *s = in->v[i];
        const char *p = s;
        while (isdigit((unsigned char)*p)) p++;
        if (*p == '&' && p[1] == '>') p++;
        if (*p == '>' || *p == '<') {
            /* "<" or ">" alone: the next word is its file */
            if (!p[1] || (p[1] == '>' && !p[2])) i++;
            continue;
        }
        sl_push(&w, s);
    }
    int r = seg_safe_words(&w);
    sl_free(&w);
    return r;
}

static int seg_safe_words(const strlist *w)
{
    static const char *const simple[] = {
        "ls",    "cat",      "head",    "tail",     "wc",       "pwd",    "echo",   "printf",
        "which", "file",     "stat",    "du",       "df",       "uname",  "date",   "printenv",
        "whoami", "id",      "grep",    "egrep",    "fgrep",    "rg",     "uniq",   "cut",
        "tr",    "diff",     "cmp",     "basename", "dirname",  "realpath", "readlink",
        "true",  "cd",       "type",    "nproc",    "hostname", "less",   "more",   "column",
        "md5sum", "sha1sum", "sha256sum", "test",   "[",        NULL};
    size_t i = 0;
    while (i < w->n && is_assignment(w->v[i])) i++;
    if (i >= w->n) return 1; /* only assignments: harmless */
    const char *cmd = w->v[i];
    const char *base = path_base(cmd);
    if (word_in(base, simple)) return 1;
    if (!strcmp(base, "env")) {
        /* env runs its arguments as a command unless they are assignments */
        for (size_t k = i + 1; k < w->n; k++)
            if (!is_assignment(w->v[k]) && w->v[k][0] != '-') return 0;
        return 1;
    }
    if (!strcmp(base, "sort") || !strcmp(base, "tree")) {
        for (size_t k = i + 1; k < w->n; k++)
            if (!strcmp(w->v[k], "-o") || str_starts(w->v[k], "--output")) return 0;
        return 1;
    }
    if (!strcmp(base, "find")) {
        for (size_t k = i + 1; k < w->n; k++)
            if (str_starts(w->v[k], "-exec") || !strcmp(w->v[k], "-delete") ||
                str_starts(w->v[k], "-ok") || str_starts(w->v[k], "-fprint") ||
                !strcmp(w->v[k], "-fls"))
                return 0;
        return 1;
    }
    if (!strcmp(base, "make")) {
        for (size_t k = i + 1; k < w->n; k++)
            if (!strcmp(w->v[k], "-n") || !strcmp(w->v[k], "--dry-run") ||
                !strcmp(w->v[k], "--just-print"))
                return 1;
        return 0;
    }
    if (!strcmp(base, "git")) {
        size_t k = i + 1;
        /* git -C dir / --no-pager before the subcommand */
        while (k < w->n && w->v[k][0] == '-') {
            if (!strcmp(w->v[k], "-C") || !strcmp(w->v[k], "-c")) k++;
            k++;
        }
        if (k >= w->n) return 1;
        const char *sub = w->v[k];
        static const char *const ro[] = {"status", "log",  "diff",     "show", "blame",
                                         "rev-parse", "ls-files", "describe", "shortlog",
                                         "grep", NULL};
        if (word_in(sub, ro)) {
            for (size_t j = k + 1; j < w->n; j++)
                if (str_starts(w->v[j], "--output")) return 0;
            return 1;
        }
        if (!strcmp(sub, "branch")) {
            for (size_t j = k + 1; j < w->n; j++) {
                const char *a = w->v[j];
                if (a[0] != '-') return 0; /* creating a branch */
                if (!strcmp(a, "-d") || !strcmp(a, "-D") || !strcmp(a, "-m") ||
                    !strcmp(a, "-M") || !strcmp(a, "-c") || !strcmp(a, "-C") ||
                    str_starts(a, "--delete") || str_starts(a, "--move") ||
                    str_starts(a, "--copy") || str_starts(a, "--set-upstream") ||
                    str_starts(a, "--unset-upstream") || str_starts(a, "--edit"))
                    return 0;
            }
            return 1;
        }
        if (!strcmp(sub, "remote")) {
            for (size_t j = k + 1; j < w->n; j++)
                if (strcmp(w->v[j], "-v") && strcmp(w->v[j], "--verbose")) return 0;
            return 1;
        }
        return 0;
    }
    return 0;
}

/* 1 if the command clearly changes nothing */
static int command_is_safe(const char *cmd)
{
    if (str_empty(cmd)) return 0;
    size_t n = strlen(cmd);
    char q = 0;
    size_t seg_start = 0;
    int safe = 1;
    for (size_t i = 0; i <= n && safe; i++) {
        char ch = i < n ? cmd[i] : 0;
        if (q) {
            if (ch == q) q = 0;
            else if (q == '"' && ch == '\\' && i + 1 < n) i++;
            else if (q == '"' && (ch == '`' || (ch == '$' && cmd[i + 1] == '('))) return 0;
            continue;
        }
        if (ch == '\\' && i + 1 < n) {
            i++;
            continue;
        }
        if (ch == '\'' || ch == '"') {
            q = ch;
            continue;
        }
        if (ch == '`') return 0;
        if (ch == '$' && i + 1 < n && cmd[i + 1] == '(') return 0;
        if ((ch == '<' || ch == '>') && i + 1 < n && cmd[i + 1] == '(') return 0;
        if (ch == '>') {
            /* allowed: 2>/dev/null, 2>&1, >/dev/null, &>/dev/null */
            const char *r = cmd + i + 1;
            if (*r == '>') r++;
            if (*r == '&' && isdigit((unsigned char)r[1])) {
                i = (size_t)(r - cmd) + 1;
                continue;
            }
            while (*r == ' ') r++;
            if (str_starts(r, "/dev/null")) {
                i = (size_t)(r - cmd) + 8;
                continue;
            }
            return 0;
        }
        int sep = ch == 0 || ch == '|' || ch == ';' || ch == '&' || ch == '\n' || ch == '(' ||
                  ch == ')' || ch == '{' || ch == '}';
        if (sep) {
            strlist w;
            sl_init(&w);
            seg_words(cmd + seg_start, i - seg_start, &w);
            /* a trailing "2" of "2>/dev/null" is already skipped above, but a
             * digit word left before a redirection is harmless */
            if (w.n && !seg_safe(&w)) safe = 0;
            sl_free(&w);
            seg_start = i + 1;
        }
    }
    if (q) return 0;
    return safe;
}

/* "bash:git commit *", "bash:make *" */
static char *command_pattern(const char *cmd)
{
    static const char *const multi[] = {"git", "npm", "cargo", "go", "docker", "kubectl",
                                        "systemctl", "pip", "pip3", "uv", "apt", "apt-get",
                                        "emerge", "yarn", "pnpm", "podman", "nix", "brew",
                                        NULL};
    size_t n = strcspn(cmd, "|;&\n");
    strlist w;
    sl_init(&w);
    seg_words(cmd, n, &w);
    size_t i = 0;
    while (i < w.n && is_assignment(w.v[i])) i++;
    char *p;
    if (i >= w.n) p = xstrdup("bash");
    else if (word_in(w.v[i], multi) && i + 1 < w.n && w.v[i + 1][0] != '-')
        p = xasprintf("bash:%s %s *", w.v[i], w.v[i + 1]);
    else p = xasprintf("bash:%s *", w.v[i]);
    sl_free(&w);
    return p;
}

/* ======================================================================
 * bash
 * ====================================================================== */

static const char *const k_command[] = {"command", "cmd", "script", "shell_command", NULL};

static char *bash_summary(json_object *args, tool_t *t)
{
    (void)t;
    const char *cmd = targ(args, k_command);
    if (!cmd) return xstrdup("");
    size_t n = strcspn(cmd, "\n");
    char *s;
    if (n > 100) s = xasprintf("%.100s...", cmd);
    else if (cmd[n]) s = xasprintf("%.*s ...", (int)n, cmd);
    else s = xstrdup(cmd);
    return s;
}

static int timeout_arg(json_object *args)
{
    long long t = jint(args, "timeout", -1);
    if (t < 0) t = jint(args, "timeout_seconds", -1);
    if (t < 0) {
        long long ms = jint(args, "timeout_ms", -1);
        if (ms > 0) t = (ms + 999) / 1000;
    }
    if (t <= 0) return DEFAULT_TIMEOUT_S;
    if (t > MAX_TIMEOUT_S) t = (t + 999) / 1000; /* milliseconds */
    if (t > MAX_TIMEOUT_S) t = MAX_TIMEOUT_S;
    if (t < 1) t = 1;
    return (int)t;
}

static void live_cb(void *ud, const char *s, size_t n) { tool_live((toolctx_t *)ud, s, n); }

/* an isolated agent's own temporary directory (beside its copy, so it is
 * not part of its changes): other workers using /tmp cannot collide */
static char *agent_tmpdir(agent_t *a)
{
    if (!a || !(a->flags & AF_ISOLATED) || !a->copy_root) return NULL;
    char *d = xasprintf("%s-tmp", a->copy_root);
    mkdir_p(d);
    return d;
}

/* argv: env VAR=... <shell> -c script; tmpenv ("TMPDIR=...") or NULL */
static const char **shell_argv_env(const char *script, const char *tmpenv)
{
    const char **argv = xcalloc(ARRAY_LEN(env_add) + 6, sizeof(char *));
    int k = 0;
    argv[k++] = "env";
    for (int i = 0; env_add[i]; i++) argv[k++] = env_add[i];
    if (tmpenv) argv[k++] = tmpenv;
    argv[k++] = shell_name();
    argv[k++] = "-c";
    argv[k++] = script;
    argv[k] = NULL;
    return argv;
}

static char *tmpenv_of(toolctx_t *c)
{
    char *d = agent_tmpdir(c->agent);
    if (!d) return NULL;
    char *e = xasprintf("TMPDIR=%s", d);
    free(d);
    return e;
}

static int start_job(toolctx_t *c, const char *cmd);

static int bash_run(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *cmd = targ(args, k_command);
    if (str_empty(cmd)) {
        tool_err(c, "missing required parameter: command");
        return -1;
    }
    int bg = jbool(args, "run_in_background", 0) || jbool(args, "background", 0) ||
             jbool(args, "is_background", 0);
    if (!command_is_safe(cmd)) {
        char *pat = command_pattern(cmd);
        int ok = tool_confirm(c, "bash", cmd, cmd, DK_CODE, pat);
        free(pat);
        if (!ok) return -1;
    }
    if (bg) return start_job(c, cmd);

    int timeout = timeout_arg(args);
    char cwdfile[] = "/tmp/na-cwd-XXXXXX";
    int fd = mkstemp(cwdfile);
    if (fd >= 0) close(fd);
    char *script = fd >= 0 ? xasprintf("%s\n__na_rc=$?\npwd -P >| '%s' 2>/dev/null\nexit $__na_rc\n",
                                       cmd, cwdfile)
                           : xstrdup(cmd);
    char *tmpenv = tmpenv_of(c);
    const char **argv = shell_argv_env(script, tmpenv);
    proc_result r;
    const char *cwd = c->cwd && dir_exists(c->cwd) ? c->cwd : NULL;
    int rc = proc_run(argv, cwd, NULL, timeout * 1000, 8u << 20, c->cancel, live_cb, c, &r);
    free(argv);
    free(script);
    if (rc < 0) {
        tool_err(c, "%s", r.out ? r.out : "cannot start the shell");
        proc_result_free(&r);
        if (fd >= 0) unlink(cwdfile);
        return -1;
    }

    /* the working directory after the command */
    char *newcwd = NULL;
    if (fd >= 0) {
        char *s = file_read(cwdfile, NULL);
        unlink(cwdfile);
        if (s) {
            str_trim(s);
            if (*s && dir_exists(s)) newcwd = s;
            else free(s);
        }
    }
    int cwd_changed = 0;
    if (newcwd && c->agent) {
        app_lock();
        if (!c->agent->cwd || strcmp(c->agent->cwd, newcwd)) {
            /* c->cwd may point at the old string: keep using our copy */
            char *old = c->agent->cwd;
            c->agent->cwd = xstrdup(newcwd);
            cwd_changed = 1;
            c->cwd = NULL;
            free(old);
        }
        app_unlock();
    }

    char *body = str_truncate_middle(r.out ? r.out : "", out_max());
    strbuf o;
    sb_init(&o);
    sb_add(&o, body);
    if (o.len && o.s[o.len - 1] != '\n') sb_addc(&o, '\n');
    if (r.out && strlen(r.out) > out_max()) {
        /* too long for the context: the whole output stays in a file the
         * model can grep or view */
        static int seq;
        char *dir = path_join(data_dir(), "outputs");
        mkdir_p(dir);
        char *f = xasprintf("%s/%d-%d.log", dir, (int)getpid(), __sync_add_and_fetch(&seq, 1));
        if (file_write(f, r.out, strlen(r.out)) == 0)
            sb_printf(&o, "[the output was %zu bytes and %d lines; the middle was left out above. The whole "
                          "output is in %s: use grep or view with an offset on it]\n",
                      strlen(r.out), str_lines(r.out), f);
        free(f);
        free(dir);
    }
    if (r.truncated) sb_add(&o, "[output too large: the end was discarded]\n");
    if (r.timed_out)
        sb_printf(&o, "[timed out after %d s; use run_in_background for long-running commands]\n",
                  timeout);
    else if (r.cancelled) sb_add(&o, "[cancelled]\n");
    else if (r.status) sb_printf(&o, "[exit code %d]\n", r.status);
    if (!r.len && !r.timed_out && !r.cancelled && !r.status) sb_add(&o, "(no output)\n");
    if (cwd_changed) sb_printf(&o, "[working directory is now %s]\n", newcwd);
    while (o.len && o.s[o.len - 1] == '\n') o.s[--o.len] = 0;
    sb_add(&c->out, sb_str(&o));
    if (r.timed_out) c->is_error = 1;
    free(c->display);
    c->display = sb_steal(&o);
    c->display_kind = DK_TEXT;
    free(body);
    free(newcwd);
    proc_result_free(&r);
    return r.timed_out ? -1 : 0;
}

/* ======================================================================
 * background jobs
 * ====================================================================== */

typedef struct {
    int id;
    pid_t pid;
    char *path; /* output file */
    char *cmd;
    off_t off;  /* bytes already returned */
    int exited, code;
} job_t;

static pthread_mutex_t jobs_mu = PTHREAD_MUTEX_INITIALIZER;
static job_t *jobs;
static int njobs, next_job = 1;

static int start_job(toolctx_t *c, const char *cmd)
{
    char *dir = xasprintf("%s/jobs", data_dir());
    mkdir_p(dir);
    pthread_mutex_lock(&jobs_mu);
    int id = next_job++;
    pthread_mutex_unlock(&jobs_mu);
    char *path = xasprintf("%s/job_%d_%d.log", dir, (int)getpid(), id);
    free(dir);
    int ofd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (ofd < 0) {
        tool_err(c, "cannot create the output file %s: %s", path, strerror(errno));
        free(path);
        return -1;
    }
    char *tmpenv = tmpenv_of(c); /* kept for the child's argv; small */
    const char **argv = shell_argv_env(cmd, tmpenv);
    pid_t pid = fork();
    if (pid < 0) {
        tool_err(c, "fork: %s", strerror(errno));
        close(ofd);
        free(argv);
        free(path);
        return -1;
    }
    if (pid == 0) {
        setpgid(0, 0);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) dup2(dn, 0);
        dup2(ofd, 1);
        dup2(ofd, 2);
        if (c->cwd && chdir(c->cwd) < 0) _exit(127);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    setpgid(pid, pid);
    close(ofd);
    free(argv);
    pthread_mutex_lock(&jobs_mu);
    jobs = xrealloc(jobs, (size_t)(njobs + 1) * sizeof(job_t));
    jobs[njobs++] = (job_t){.id = id, .pid = pid, .path = path, .cmd = xstrdup(cmd)};
    pthread_mutex_unlock(&jobs_mu);
    tool_out(c, "Started job job_%d (pid %d). Use job_output with job_id=job_%d to read its output.",
             id, (int)pid, id);
    free(c->display);
    c->display = xasprintf("background job job_%d (pid %d)", id, (int)pid);
    c->display_kind = DK_TEXT;
    return 0;
}

/* under jobs_mu */
static void job_reap(job_t *j)
{
    if (j->exited) return;
    int st;
    pid_t r = waitpid(j->pid, &st, WNOHANG);
    if (r == j->pid) {
        j->exited = 1;
        j->code = WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1;
    } else if (r < 0 && errno == ECHILD) {
        j->exited = 1;
        j->code = -1;
    }
}

/* index of the job named by the arguments, -1 if none (under jobs_mu) */
static int job_find(json_object *args)
{
    static const char *const k[] = {"job_id", "id", "job", "shell_id", "bash_id", NULL};
    const char *s = targ(args, k);
    long id = -1;
    if (s) {
        const char *p = s;
        while (*p && !isdigit((unsigned char)*p)) p++;
        if (*p) id = strtol(p, NULL, 10);
    } else {
        id = (long)jint(args, "job_id", -1);
    }
    for (int i = 0; i < njobs; i++)
        if (jobs[i].id == id) return i;
    return -1;
}

static char *job_sum(json_object *args, tool_t *t)
{
    (void)t;
    static const char *const k[] = {"job_id", "id", "job", "shell_id", NULL};
    const char *s = targ(args, k);
    return s ? xstrdup(s) : xasprintf("job_%lld", jint(args, "job_id", 0));
}

static off_t file_size(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 ? st.st_size : 0;
}

static int job_output_run(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    pthread_mutex_lock(&jobs_mu);
    int i = job_find(args);
    if (i < 0) {
        strbuf known;
        sb_init(&known);
        for (int k = 0; k < njobs; k++) sb_printf(&known, "%sjob_%d", k ? ", " : "", jobs[k].id);
        pthread_mutex_unlock(&jobs_mu);
        tool_err(c, "unknown job id%s%s", known.len ? "; known jobs: " : " (no jobs started)",
                 sb_str(&known));
        sb_free(&known);
        return -1;
    }
    job_reap(&jobs[i]);
    char *path = xstrdup(jobs[i].path);
    off_t off = jobs[i].off;
    int id = jobs[i].id;
    int exited = jobs[i].exited;
    pthread_mutex_unlock(&jobs_mu);

    long long wait_s = jint(args, "wait", 0);
    if (wait_s > 600) wait_s = 600;
    long long until = now_ms() + wait_s * 1000;
    while (!exited && wait_s > 0 && now_ms() < until && !(c->cancel && *c->cancel) &&
           file_size(path) <= off) {
        struct timespec ts = {0, 200 * 1000000};
        nanosleep(&ts, NULL);
        pthread_mutex_lock(&jobs_mu);
        i = job_find(args);
        if (i >= 0) {
            job_reap(&jobs[i]);
            exited = jobs[i].exited;
        }
        pthread_mutex_unlock(&jobs_mu);
    }

    size_t len = 0;
    char *all = file_read(path, &len);
    char *text = NULL;
    if (all && (size_t)off < len) text = u8_sanitize(all + off, len - (size_t)off);
    free(all);

    pthread_mutex_lock(&jobs_mu);
    i = job_find(args);
    int code = 0;
    if (i >= 0) {
        jobs[i].off = (off_t)len > off ? (off_t)len : off;
        job_reap(&jobs[i]);
        exited = jobs[i].exited;
        code = jobs[i].code;
    }
    pthread_mutex_unlock(&jobs_mu);

    strbuf o;
    sb_init(&o);
    if (text && *text) {
        char *tr = str_truncate_middle(text, out_max());
        sb_add(&o, tr);
        free(tr);
        if (o.s[o.len - 1] != '\n') sb_addc(&o, '\n');
    } else {
        sb_add(&o, "(no new output)\n");
    }
    if (exited) sb_printf(&o, "[job_%d exited with code %d]", id, code);
    else sb_printf(&o, "[job_%d running]", id);
    sb_add(&c->out, sb_str(&o));
    free(c->display);
    c->display = sb_steal(&o);
    c->display_kind = DK_TEXT;
    free(text);
    free(path);
    return 0;
}

static void kill_group(pid_t pid)
{
    if (kill(-pid, SIGTERM) < 0) kill(pid, SIGTERM);
}

static int job_kill_run(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    pthread_mutex_lock(&jobs_mu);
    int i = job_find(args);
    if (i < 0) {
        pthread_mutex_unlock(&jobs_mu);
        tool_err(c, "unknown job id");
        return -1;
    }
    job_reap(&jobs[i]);
    if (jobs[i].exited) {
        tool_out(c, "job_%d had already exited with code %d", jobs[i].id, jobs[i].code);
        pthread_mutex_unlock(&jobs_mu);
        return 0;
    }
    pid_t pid = jobs[i].pid;
    int id = jobs[i].id;
    pthread_mutex_unlock(&jobs_mu);
    kill_group(pid);
    long long until = now_ms() + 2000;
    int gone = 0;
    while (now_ms() < until) {
        pthread_mutex_lock(&jobs_mu);
        i = job_find(args);
        if (i >= 0) {
            job_reap(&jobs[i]);
            gone = jobs[i].exited;
        }
        pthread_mutex_unlock(&jobs_mu);
        if (gone) break;
        struct timespec ts = {0, 50 * 1000000};
        nanosleep(&ts, NULL);
    }
    if (!gone) {
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        pthread_mutex_lock(&jobs_mu);
        i = job_find(args);
        if (i >= 0) {
            int st;
            if (waitpid(pid, &st, 0) == pid) {
                jobs[i].exited = 1;
                jobs[i].code = 128 + SIGKILL;
            }
        }
        pthread_mutex_unlock(&jobs_mu);
    }
    tool_out(c, "job_%d killed", id);
    return 0;
}

void jobs_kill_all(void)
{
    pthread_mutex_lock(&jobs_mu);
    for (int i = 0; i < njobs; i++) {
        job_reap(&jobs[i]);
        if (!jobs[i].exited) {
            kill(-jobs[i].pid, SIGKILL);
            kill(jobs[i].pid, SIGKILL);
            waitpid(jobs[i].pid, NULL, 0);
            jobs[i].exited = 1;
        }
        unlink(jobs[i].path);
    }
    pthread_mutex_unlock(&jobs_mu);
}

/* ======================================================================
 * registration
 * ====================================================================== */

static const char bash_desc[] =
    "Run a shell command with bash and return its output (stdout and stderr together). "
    "The working directory persists between calls (cd works). stdin is closed, so "
    "interactive programs fail: pass flags like -y, avoid editors and pagers. "
    "Prefer the dedicated tools for files: view to read, edit/write to change, "
    "grep/glob/ls to search. Quote paths with spaces. Use run_in_background for servers "
    "and other long-running commands, then job_output to read their output.";

static const char bash_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"command\":{\"type\":\"string\",\"description\":\"The command to run.\"},"
    "\"description\":{\"type\":\"string\",\"description\":\"A few words on what the command does.\"},"
    "\"timeout\":{\"type\":\"integer\",\"description\":\"Timeout in seconds (default 120, max 1800).\"},"
    "\"run_in_background\":{\"type\":\"boolean\",\"description\":\"Start it as a background job and return at once.\"}"
    "},\"required\":[\"command\"]}";

static const char job_output_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"job_id\":{\"type\":\"string\",\"description\":\"The job id, e.g. job_1.\"},"
    "\"wait\":{\"type\":\"integer\",\"description\":\"Seconds to wait for new output or the end of the job (default 0).\"}"
    "},\"required\":[\"job_id\"]}";

static const char job_kill_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"job_id\":{\"type\":\"string\",\"description\":\"The job id, e.g. job_1.\"}"
    "},\"required\":[\"job_id\"]}";

void tools_sh_register(void)
{
    tools_register(tool_new("bash", bash_desc, bash_schema, 0, bash_run, bash_summary));
    tools_register(tool_new("job_output",
                            "Read the new output of a background job started with bash "
                            "run_in_background, and whether it is still running.",
                            job_output_schema, T_READONLY, job_output_run, job_sum));
    tools_register(tool_new("job_kill", "Stop a background job started with bash run_in_background.",
                            job_kill_schema, 0, job_kill_run, job_sum));
}

#ifdef NA_TEST_SH
int na_test_command_is_safe(const char *cmd) { return command_is_safe(cmd); }
char *na_test_command_pattern(const char *cmd) { return command_pattern(cmd); }
#endif
