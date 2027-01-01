/* tools_sh.c - the shell tools: bash (with a working directory that
 * persists between calls), background jobs (job_output, job_kill) */
#define _GNU_SOURCE
#include "tools.h"

#include "access.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <regex.h>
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

/* an assignment that cannot make a later program run something else:
 * PATH, LD_PRELOAD, LESSOPEN, PAGER, GIT_*, BASH_ENV ... can */
static int harmless_assignment(const char *w)
{
    static const char *const ok[] = {"LANG", "LANGUAGE", "TZ", "TERM", "COLUMNS", "LINES", "NO_COLOR",
                                     "CLICOLOR", "FORCE_COLOR", NULL};
    size_t n = strcspn(w, "=");
    if (n > 3 && !strncmp(w, "LC_", 3)) return 1;
    for (int i = 0; ok[i]; i++)
        if (strlen(ok[i]) == n && !strncmp(w, ok[i], n)) return 1;
    return 0;
}

static int word_in(const char *w, const char *const *set)
{
    for (int i = 0; set[i]; i++)
        if (!strcmp(w, set[i])) return 1;
    return 0;
}

static int seg_safe_words(const strlist *w);

/* the one-letter option c, alone or joined with others */
static int short_opt(const char *a, char c) { return a[0] == '-' && a[1] != '-' && strchr(a + 1, c) != NULL; }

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
    for (; i < w->n && is_assignment(w->v[i]); i++)
        if (!harmless_assignment(w->v[i])) return 0;
    if (i >= w->n) return 1; /* only harmless assignments */
    const char *cmd = w->v[i];
    const char *base = path_base(cmd);
    /* ./ls is the project's program, not the system's */
    if (strchr(cmd, '/') && !str_starts(cmd, "/usr/bin/") && !str_starts(cmd, "/bin/")) return 0;
    if (!strcmp(base, "uniq")) {
        /* a second file name is written to */
        int files = 0, rest = 0;
        for (size_t k = i + 1; k < w->n; k++) {
            const char *a = w->v[k];
            if (!rest && !strcmp(a, "--")) rest = 1;
            else if (!rest && (!strcmp(a, "-f") || !strcmp(a, "-s") || !strcmp(a, "-w"))) k++;
            else if (rest || a[0] != '-' || !a[1]) files++;
        }
        return files < 2;
    }
    if (!strcmp(base, "printf") || !strcmp(base, "test") || !strcmp(base, "[")) {
        /* -v takes a variable name, whose subscript the shell evaluates */
        for (size_t k = i + 1; k < w->n; k++)
            if (str_starts(w->v[k], "-v")) return 0;
        return 1;
    }
    if (!strcmp(base, "less") || !strcmp(base, "more")) {
        /* -o writes a log, + runs a command */
        for (size_t k = i + 1; k < w->n; k++)
            if (w->v[k][0] == '-' || w->v[k][0] == '+') return 0;
        return 1;
    }
    if (!strcmp(base, "rg")) {
        /* --pre runs a program on every file */
        for (size_t k = i + 1; k < w->n; k++)
            if (str_starts(w->v[k], "--hostname-bin")) return 0;
        for (size_t k = i + 1; k < w->n; k++)
            if (str_starts(w->v[k], "--pre") && !str_starts(w->v[k], "--pre-glob")) return 0;
        return 1;
    }
    if (!strcmp(base, "file")) {
        for (size_t k = i + 1; k < w->n; k++)
            if (short_opt(w->v[k], 'C') || str_starts(w->v[k], "--c")) return 0;
        return 1;
    }
    if (word_in(base, simple)) return 1;
    if (!strcmp(base, "env")) {
        /* env runs its arguments as a command unless they are assignments;
         * -S runs a whole command line */
        for (size_t k = i + 1; k < w->n; k++) {
            const char *a = w->v[k];
            if (!strcmp(a, "-S") || str_starts(a, "--split-string") || (a[0] == '-' && a[1] != '-' && strchr(a, 'S')))
                return 0;
            if (is_assignment(a) ? !harmless_assignment(a) : a[0] != '-') return 0;
        }
        return 1;
    }
    if (!strcmp(base, "sort") || !strcmp(base, "tree")) {
        for (size_t k = i + 1; k < w->n; k++)
            /* long options may be shortened, short ones joined (-uoF) */
            if (short_opt(w->v[k], 'o') || str_starts(w->v[k], "--o") || str_starts(w->v[k], "--co"))
                return 0;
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
    /* not make -n: $(shell ...) and lines with + run all the same */
    if (!strcmp(base, "git")) {
        size_t k = i + 1;
        /* git -C dir / --no-pager before the subcommand; -c, --config-env and
         * --exec-path can make any subcommand run a program (core.pager,
         * core.fsmonitor, ...) */
        while (k < w->n && w->v[k][0] == '-') {
            const char *o = w->v[k];
            if (!strcmp(o, "-c") || str_starts(o, "--config-env") || str_starts(o, "--exec-path")) return 0;
            if (!strcmp(o, "-C")) k++;
            k++;
        }
        if (k >= w->n) return 1;
        const char *sub = w->v[k];
        static const char *const ro[] = {"status", "log",  "diff",     "show", "blame",
                                         "rev-parse", "ls-files", "describe", "shortlog",
                                         "grep", NULL};
        if (word_in(sub, ro)) {
            for (size_t j = k + 1; j < w->n; j++) {
                const char *a = w->v[j];
                if (str_starts(a, "--ou") || str_starts(a, "--ex") || str_starts(a, "--op") ||
                    (!strcmp(sub, "grep") && short_opt(a, 'O')))
                    return 0;
            }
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

/* the simple commands of a command line (the text between ; | & newlines and
 * brackets) in segs; 0 when it holds something this does not follow:
 * substitutions, comments, $'...', output into a file */
static int split_command(const char *cmd, strlist *segs)
{
    if (str_empty(cmd)) return 0;
    size_t n = strlen(cmd);
    char q = 0;
    size_t seg_start = 0;
    for (size_t i = 0; i <= n; i++) {
        char ch = i < n ? cmd[i] : 0;
        char nx = i + 1 < n ? cmd[i + 1] : 0;
        if (q) {
            if (ch == q) q = 0;
            else if (q == '"' && ch == '\\' && nx) i++;
            else if (q == '"' && (ch == '`' || (ch == '$' && (nx == '(' || nx == '{' || nx == '[')))) return 0;
            if (!ch) return 0; /* no closing quote */
            continue;
        }
        if (ch == '\\' && nx) {
            i++;
            continue;
        }
        if (ch == '\'' || ch == '"') {
            q = ch;
            continue;
        }
        if (ch == '`') return 0;
        if (ch == '$' && nx && strchr("({['\"", nx)) return 0;
        /* a comment: quotes in it mean nothing */
        if (ch == '#' && (i == 0 || strchr(" \t\n;|&()", cmd[i - 1]))) return 0;
        if ((ch == '<' || ch == '>') && nx == '(') return 0;
        if (ch == '>') {
            /* allowed: 2>/dev/null, 2>&1, >/dev/null, &>/dev/null */
            static const char ends[] = " \t\n;|&)";
            const char *r = cmd + i + 1;
            if (*r == '>') r++;
            if (*r == '&' && isdigit((unsigned char)r[1]) && strchr(ends, r[2])) {
                i = (size_t)(r - cmd) + 1;
                continue;
            }
            while (*r == ' ') r++;
            if (str_starts(r, "/dev/null") && strchr(ends, r[9])) {
                i = (size_t)(r - cmd) + 8;
                continue;
            }
            return 0;
        }
        if (ch == 0 || strchr("|;&\n(){}", ch)) {
            char *s = xstrndup(cmd + seg_start, i - seg_start);
            str_trim(s);
            /* "&>/dev/null" leaves a redirection alone */
            if (*s && *s != '>') sl_push_own(segs, s);
            else free(s);
            seg_start = i + 1;
        }
    }
    return 1;
}

static int segment_is_safe(const char *s)
{
    strlist w;
    sl_init(&w);
    seg_words(s, strlen(s), &w);
    int ok = !w.n || seg_safe(&w);
    sl_free(&w);
    return ok;
}

/* 1 if the command clearly changes nothing */
static int command_is_safe(const char *cmd)
{
    strlist segs;
    sl_init(&segs);
    int safe = split_command(cmd, &segs);
    for (size_t i = 0; i < segs.n && safe; i++) safe = segment_is_safe(segs.v[i]);
    sl_free(&segs);
    return safe;
}

int command_allowed(const char *cmd, int (*match)(void *ud, const char *s), void *ud)
{
    strlist segs;
    sl_init(&segs);
    int ok = split_command(cmd, &segs) && segs.n;
    for (size_t i = 0; i < segs.n && ok; i++) ok = match(ud, segs.v[i]) || segment_is_safe(segs.v[i]);
    sl_free(&segs);
    return ok;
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
    /* far too long for seconds: milliseconds (3600 is an hour, cut below) */
    if (t >= 10000) t = (t + 999) / 1000;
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

/* argv: env VAR=... <shell> -c script; tmpenv ("TMPDIR=...") or NULL.
 * The X display: the private test display while it runs (see the display
 * tool); else confined commands get none, since the user's own cannot be
 * reached from the sandbox. The strings it adds are kept in keep. */
static const char **shell_argv_env(const char *script, const char *tmpenv, int confined, strlist *keep)
{
    /* variables that hold the keys of model and MCP servers: a command has
     * no use for them, and its output goes to a model */
    strlist secrets;
    sl_init(&secrets);
    conf_secret_vars(&secrets);
    size_t sec0 = keep->n;
    for (size_t i = 0; i < secrets.n; i++) sl_push(keep, secrets.v[i]);
    const char **argv = xcalloc(ARRAY_LEN(env_add) + 14 + 2 * secrets.n, sizeof(char *));
    int k = 0;
    argv[k++] = "env";
    char *disp = NULL, *xa = NULL;
    if (display_env(&disp, &xa)) {
        sl_push_own(keep, xasprintf("DISPLAY=%s", disp));
        sl_push_own(keep, xasprintf("XAUTHORITY=%s", xa));
        argv[k++] = "-u";
        argv[k++] = "WAYLAND_DISPLAY";
        argv[k++] = keep->v[keep->n - 2];
        argv[k++] = keep->v[keep->n - 1];
        free(disp);
        free(xa);
    } else if (confined) {
        static const char *const unset[] = {"DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY"};
        for (size_t i = 0; i < ARRAY_LEN(unset); i++) {
            argv[k++] = "-u";
            argv[k++] = unset[i];
        }
    }
    for (size_t i = 0; i < secrets.n; i++) {
        argv[k++] = "-u";
        argv[k++] = keep->v[sec0 + i];
    }
    for (int i = 0; env_add[i]; i++) argv[k++] = env_add[i];
    if (tmpenv) argv[k++] = tmpenv;
    argv[k++] = shell_name();
    argv[k++] = "-c";
    argv[k++] = script;
    argv[k] = NULL;
    sl_free(&secrets);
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

static int start_job(toolctx_t *c, const char *cmd, const sandbox_t *sb);
static void adopt_job(toolctx_t *c, const char *cmd, proc_result *r, const char *cwdfile);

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
    /* the sandbox keeps the command in the directories the model may use */
    sandbox_t *sb = access_sandbox(c->agent);
    if (!sb && !CF.unconfined) {
        /* none here: the user sees every command, yolo or not */
        const char *why = NULL;
        sandbox_available(&why);
        char *det = xasprintf("%s\n\n# NOT confined: %s; this command can read and change all your files",
                              cmd, why ? why : "the project directory is /");
        char *pat = command_pattern(cmd);
        int ok = tool_confirm_forced(c, "bash", cmd, det, DK_CODE, pat);
        free(pat);
        free(det);
        if (!ok) return -1;
    } else if (!command_is_safe(cmd)) {
        char *pat = command_pattern(cmd);
        int ok = tool_confirm(c, "bash", cmd, cmd, DK_CODE, pat);
        free(pat);
        if (!ok) {
            sandbox_free(sb);
            return -1;
        }
    }
    if (bg) {
        int r = start_job(c, cmd, sb);
        sandbox_free(sb);
        return r;
    }

    int timeout = timeout_arg(args);
    char cwdfile[] = "/tmp/na-cwd-XXXXXX";
    int fd = mkstemp(cwdfile);
    if (fd >= 0) close(fd);
    char *script = fd >= 0 ? xasprintf("%s\n\n__na_rc=$?\npwd -P >| '%s' 2>/dev/null\nexit $__na_rc\n",
                                       cmd, cwdfile)
                           : xstrdup(cmd);
    char *tmpenv = tmpenv_of(c);
    strlist keep;
    sl_init(&keep);
    const char **argv = shell_argv_env(script, tmpenv, sb != NULL, &keep);
    proc_result r;
    const char *cwd = c->cwd && dir_exists(c->cwd) ? c->cwd : NULL;
    agent_t *ag = c->agent;
    if (ag) __sync_add_and_fetch(&ag->bash_fg, 1);
    int rc = proc_run_setup(argv, cwd, NULL, timeout * 1000, 8u << 20, c->cancel, ag ? &ag->bash_detach : NULL,
                            live_cb, c, sb ? sandbox_enter : NULL, sb, &r);
    sandbox_free(sb);
    if (ag && __sync_sub_and_fetch(&ag->bash_fg, 1) == 0) ag->bash_detach = 0;
    free(argv);
    sl_free(&keep);
    free(tmpenv);
    free(script);
    if (rc == 0 && r.detached) {
        /* C-x &: it runs on as a job; the cwd file goes when it ends */
        adopt_job(c, cmd, &r, fd >= 0 ? cwdfile : NULL);
        proc_result_free(&r);
        return 0;
    }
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
        /* a directory per process: only its own is opened to the sandbox */
        char *dir = xasprintf("%s/outputs/%d", data_dir(), (int)getpid());
        mkdir_p(dir);
        char *f = xasprintf("%s/%d.log", dir, __sync_add_and_fetch(&seq, 1));
        if (file_write(f, r.out, strlen(r.out)) == 0)
            sb_printf(&o, "[the output was %zu bytes and %d lines; the middle was left out above. The whole "
                          "output is in %s: use grep or view with an offset on it]\n",
                      strlen(r.out), str_lines(r.out), f);
        free(f);
        free(dir);
    }
    if (r.left)
        sb_add(&o, "[a process the command left in the background still held its output: it was ended. Start "
                   "servers and other long-running programs with run_in_background]\n");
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
    agent_t *owner; /* the agent that started it (agents are never freed) */
    long long t0, t1;
    off_t off;  /* bytes already returned */
    int exited, code;
    int killed; /* 1 by the agent (job_kill), 2 by the user */
} job_t;

/* jobs_mu is taken after app_lock, never the other way round: nothing here
 * takes app_lock while holding it */
static pthread_mutex_t jobs_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t jobs_cv = PTHREAD_COND_INITIALIZER; /* a job exited */
static job_t *jobs;
static int njobs, next_job = 1;

/* under jobs_mu */
static int job_index(int id)
{
    for (int i = 0; i < njobs; i++)
        if (jobs[i].id == id) return i;
    return -1;
}

static int job_new_id(void)
{
    pthread_mutex_lock(&jobs_mu);
    int id = next_job++;
    pthread_mutex_unlock(&jobs_mu);
    return id;
}

static char *job_log_path(int id)
{
    char *dir = xasprintf("%s/jobs/%d", data_dir(), (int)getpid()); /* see the outputs */
    mkdir_p(dir);
    char *path = xasprintf("%s/job_%d.log", dir, id);
    free(dir);
    return path;
}

static void job_fmt_dur(char *b, size_t n, long long ms)
{
    if (ms < 0) ms = 0;
    if (ms < 60000) snprintf(b, n, "%lld s", ms / 1000);
    else if (ms < 3600000) snprintf(b, n, "%lldm %02llds", ms / 60000, (ms / 1000) % 60);
    else snprintf(b, n, "%lldh %02lldm", ms / 3600000, (ms / 60000) % 60);
}

/* the command on one line, shortened */
static char *job_cmd_line(const char *cmd, int max)
{
    char *s = xstrdup(cmd ? cmd : "");
    for (char *p = s; *p; p++)
        if (*p == '\n' || *p == '\t' || *p == '\r') *p = ' ';
    str_trim(s);
    if ((int)strlen(s) > max) {
        s[u8_fit(s, max - 3, NULL)] = 0;
        char *t = xasprintf("%s...", s);
        free(s);
        s = t;
    }
    return s;
}

/* the last lines of p[0, n): at most maxl lines and maxb bytes */
static char *tail_lines(const char *p, size_t n, int maxl, size_t maxb)
{
    while (n && p[n - 1] == '\n') n--;
    size_t start = n > maxb ? n - maxb : 0;
    while (start < n && start > 0 && ((unsigned char)p[start] & 0xc0) == 0x80) start++;
    int lines = 0;
    for (size_t i = n; i > start; i--)
        if (p[i - 1] == '\n' && ++lines >= maxl) {
            start = i;
            break;
        }
    return u8_sanitize(p + start, n - start);
}

/* tell the agent that started a job that it ended: a note before its next
 * request, and for the main agent, idle or about to be, a new turn (the UI
 * starts it; A.job_wake) */
static void job_notify(int id)
{
    pthread_mutex_lock(&jobs_mu);
    int i = job_index(id);
    if (i < 0 || jobs[i].killed == 1) {
        /* the agent stopped it itself and was told so */
        pthread_mutex_unlock(&jobs_mu);
        return;
    }
    agent_t *o = jobs[i].owner;
    char *cmd = job_cmd_line(jobs[i].cmd, 80);
    char *path = xstrdup(jobs[i].path);
    off_t off = jobs[i].off;
    int code = jobs[i].code, killed = jobs[i].killed;
    long long dur = jobs[i].t1 - jobs[i].t0;
    pthread_mutex_unlock(&jobs_mu);

    size_t len = 0;
    char *all = file_read(path, &len);
    size_t unread = all && (size_t)off < len ? len - (size_t)off : 0;
    strbuf b;
    sb_init(&b);
    char d[32];
    job_fmt_dur(d, sizeof(d), dur);
    if (killed == 2) sb_printf(&b, "Background job job_%d (%s) was stopped by the user after %s.", id, cmd, d);
    else sb_printf(&b, "Background job job_%d (%s) exited with code %d after %s.", id, cmd, code, d);
    if (unread) {
        char *t = tail_lines(all + off, unread, 12, 1500);
        sb_printf(&b, " It wrote %zu bytes you have not read; the last lines:\n%s\n(job_output with job_id=job_%d "
                      "reads all of it.)",
                  unread, t, id);
        free(t);
    } else {
        sb_add(&b, " It wrote nothing you have not read.");
    }
    free(all);
    free(path);
    free(cmd);

    app_lock();
    int listed = 0;
    for (int k = 0; k < A.nagents; k++)
        if (A.agents[k] == o) listed = 1;
    if (!A.quitting && listed && o) {
        if (o == A.main || o->running) {
            sl_push(&o->inbox, b.s);
            if (o == A.main) A.job_wake = 1;
        } else if (A.main) {
            /* a subagent that has finished: its parent conversation hears it */
            char *t = xasprintf("%s (It was started by %s, which has finished.)", b.s, o->name ? o->name : "a subagent");
            sl_push(&A.main->inbox, t);
            free(t);
        }
    }
    app_unlock();
    app_wake();
    sb_free(&b);
}

typedef struct {
    int id;
    pid_t pid;
    int fd;        /* output still to copy into the log, or -1 */
    char *path;
    char *cwdfile; /* removed when it ends */
} watch_arg;

/* the only place that waits for a job: it copies output (a command moved to
 * the background), reaps the process, and tells its agent */
static void *job_watch(void *p)
{
    watch_arg *w = p;
    if (w->fd >= 0) {
        int ofd = open(w->path, O_WRONLY | O_APPEND | O_CLOEXEC);
        char buf[16384];
        for (;;) {
            ssize_t n = read(w->fd, buf, sizeof(buf));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            if (ofd >= 0 && write(ofd, buf, (size_t)n) < 0) {
                close(ofd);
                ofd = -1;
            }
        }
        if (ofd >= 0) close(ofd);
        close(w->fd);
    }
    int st = 0;
    pid_t r;
    while ((r = waitpid(w->pid, &st, 0)) < 0 && errno == EINTR) {}
    int code = r == w->pid ? (WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1) : -1;
    if (w->cwdfile) unlink(w->cwdfile);
    pthread_mutex_lock(&jobs_mu);
    int i = job_index(w->id);
    if (i >= 0) {
        jobs[i].exited = 1;
        jobs[i].code = code;
        jobs[i].t1 = now_ms();
    }
    pthread_cond_broadcast(&jobs_cv);
    pthread_mutex_unlock(&jobs_mu);
    job_notify(w->id);
    free(w->cwdfile);
    free(w->path);
    free(w);
    return NULL;
}

/* a running process becomes job id; takes path and cwdfile */
static void job_add(int id, agent_t *owner, const char *cmd, pid_t pid, int fd, char *path, char *cwdfile,
                    off_t off)
{
    pthread_mutex_lock(&jobs_mu);
    jobs = xrealloc(jobs, (size_t)(njobs + 1) * sizeof(job_t));
    jobs[njobs++] = (job_t){.id = id, .pid = pid, .path = path, .cmd = xstrdup(cmd), .owner = owner,
                            .t0 = now_ms(), .off = off};
    pthread_mutex_unlock(&jobs_mu);
    watch_arg *w = xcalloc(1, sizeof(*w));
    *w = (watch_arg){id, pid, fd, xstrdup(path), cwdfile};
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_t th;
    if (pthread_create(&th, &at, job_watch, w) != 0) {
        /* no watcher: the job is never reaped, and the log says why */
        logmsg("job_%d: cannot start its watcher thread: %s", id, strerror(errno));
        if (fd >= 0) close(fd);
        free(w->cwdfile);
        free(w->path);
        free(w);
    }
    pthread_attr_destroy(&at);
}

static int start_job(toolctx_t *c, const char *cmd, const sandbox_t *sb)
{
    int id = job_new_id();
    char *path = job_log_path(id);
    int ofd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (ofd < 0) {
        tool_err(c, "cannot create the output file %s: %s", path, strerror(errno));
        free(path);
        return -1;
    }
    char *tmpenv = tmpenv_of(c);
    strlist keep;
    sl_init(&keep);
    const char **argv = shell_argv_env(cmd, tmpenv, sb != NULL, &keep);
    pid_t pid = fork();
    if (pid < 0) {
        tool_err(c, "fork: %s", strerror(errno));
        close(ofd);
        free(argv);
        sl_free(&keep);
        free(tmpenv);
        free(path);
        return -1;
    }
    if (pid == 0) {
        proc_detach_tty();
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
        if (sb) {
            int e = sandbox_enter(sb);
            if (e) {
                static const char m[] = "nuclear-agent: cannot set up the sandbox for this job\n";
                if (write(2, m, sizeof(m) - 1) < 0) {}
                _exit(126);
            }
        }
        if (c->cwd && chdir(c->cwd) < 0) _exit(127);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    setpgid(pid, pid);
    close(ofd);
    free(argv);
    sl_free(&keep);
    free(tmpenv);
    job_add(id, c->agent, cmd, pid, -1, path, NULL, 0);
    tool_out(c, "Started job job_%d (pid %d). You are told when it exits, so there is no need to poll; "
                "job_output with job_id=job_%d reads its output meanwhile.",
             id, (int)pid, id);
    free(c->display);
    c->display = xasprintf("background job job_%d (pid %d)", id, (int)pid);
    c->display_kind = DK_TEXT;
    return 0;
}

/* a foreground command the user moved to the background (proc_run_ex
 * handed it over in r): it becomes a job, its output so far already seen */
static void adopt_job(toolctx_t *c, const char *cmd, proc_result *r, const char *cwdfile)
{
    int id = job_new_id();
    char *path = job_log_path(id);
    int ofd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (ofd >= 0) {
        if (r->len && write(ofd, r->out, r->len) < 0) {}
        close(ofd);
    }
    job_add(id, c->agent, cmd, (pid_t)r->pid, r->fd, path, cwdfile ? xstrdup(cwdfile) : NULL, (off_t)r->len);
    r->fd = -1;
    char *body = str_truncate_middle(r->out ? r->out : "", out_max());
    strbuf o;
    sb_init(&o);
    sb_add(&o, body);
    if (o.len && o.s[o.len - 1] != '\n') sb_addc(&o, '\n');
    sb_printf(&o, "[the user moved this command to the background while it ran: it is job_%d now. You are told "
                  "when it exits; job_output with job_id=job_%d reads its new output meanwhile]",
              id, id);
    sb_add(&c->out, sb_str(&o));
    free(c->display);
    c->display = sb_steal(&o);
    c->display_kind = DK_TEXT;
    free(body);
}

/* the job named by the arguments: its index, -1 if unknown, -2 if none was
 * named (under jobs_mu) */
/* may agent a see and stop job i? its own, and those of its subagents
 * (the main agent is everyone's ancestor). jobs_mu held. */
static int job_mine(const agent_t *a, int i)
{
    const agent_t *o = jobs[i].owner;
    if (!a || !o) return 1;
    for (; o; o = o->parent)
        if (o == a) return 1;
    return 0;
}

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
        if (id < 0) return -2;
    }
    return job_index((int)id);
}

static char *job_sum(json_object *args, tool_t *t)
{
    (void)t;
    static const char *const k[] = {"job_id", "id", "job", "shell_id", NULL};
    const char *s = targ(args, k);
    if (!s && jint(args, "job_id", -1) < 0) return xstrdup("all jobs");
    return s ? xstrdup(s) : xasprintf("job_%lld", jint(args, "job_id", 0));
}

static off_t file_size(const char *p)
{
    struct stat st;
    return stat(p, &st) == 0 ? st.st_size : 0;
}

/* wait until job id has exited, at most ms; 1 if it has */
static int job_wait_exit(int id, int ms)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000;
    if (ts.tv_nsec >= 1000000000) {
        ts.tv_sec++;
        ts.tv_nsec -= 1000000000;
    }
    pthread_mutex_lock(&jobs_mu);
    int i, gone = 0;
    while ((i = job_index(id)) >= 0 && !(gone = jobs[i].exited))
        if (pthread_cond_timedwait(&jobs_cv, &jobs_mu, &ts) == ETIMEDOUT) break;
    if (i >= 0) gone = jobs[i].exited;
    pthread_mutex_unlock(&jobs_mu);
    return gone;
}

/* all jobs, one line each (job_output without a job id) */
static int job_list_run(toolctx_t *c)
{
    strbuf o;
    sb_init(&o);
    long long t = now_ms();
    pthread_mutex_lock(&jobs_mu);
    for (int i = 0; i < njobs; i++) {
        job_t *j = &jobs[i];
        if (!job_mine(c->agent, i)) continue;
        char d[32];
        job_fmt_dur(d, sizeof(d), (j->exited ? j->t1 : t) - j->t0);
        char *cmd = job_cmd_line(j->cmd, 100);
        off_t unread = file_size(j->path) - j->off;
        if (j->exited)
            sb_printf(&o, "job_%d  exited with code %d after %s", j->id, j->code, d);
        else
            sb_printf(&o, "job_%d  running for %s", j->id, d);
        if (unread > 0) sb_printf(&o, ", %lld bytes unread", (long long)unread);
        sb_printf(&o, "  %s", cmd);
        if (j->owner && j->owner != c->agent && j->owner->name) sb_printf(&o, "  (started by %s)", j->owner->name);
        sb_addc(&o, '\n');
        free(cmd);
    }
    pthread_mutex_unlock(&jobs_mu);
    if (!o.len) sb_add(&o, "No background jobs.\n");
    while (o.len && o.s[o.len - 1] == '\n') o.s[--o.len] = 0;
    sb_add(&c->out, sb_str(&o));
    free(c->display);
    c->display = sb_steal(&o);
    c->display_kind = DK_TEXT;
    return 0;
}

/* the lines of text that match re (all when re is NULL) */
static char *filter_lines(const char *text, regex_t *re)
{
    if (!re) return xstrdup(text);
    strbuf b;
    sb_init(&b);
    const char *p = text;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t n = e ? (size_t)(e - p) : strlen(p);
        char *line = xstrndup(p, n);
        if (regexec(re, line, 0, NULL, 0) == 0) sb_printf(&b, "%s\n", line);
        free(line);
        p += n + (e ? 1 : 0);
    }
    return sb_steal(&b);
}

static int job_output_run(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    regex_t re;
    int have_re = 0;
    const char *flt = jstr(args, "filter");
    if (!str_empty(flt)) {
        int e = regcomp(&re, flt, REG_EXTENDED | REG_NOSUB);
        if (e) {
            char msg[256];
            regerror(e, &re, msg, sizeof(msg));
            tool_err(c, "filter is not a valid regular expression: %s", msg);
            return -1;
        }
        have_re = 1;
    }
    pthread_mutex_lock(&jobs_mu);
    int i = job_find(args);
    if (i == -2) {
        pthread_mutex_unlock(&jobs_mu);
        if (have_re) regfree(&re);
        return job_list_run(c);
    }
    if (i < 0) {
        strbuf known;
        sb_init(&known);
        for (int k = 0; k < njobs; k++) sb_printf(&known, "%sjob_%d", k ? ", " : "", jobs[k].id);
        pthread_mutex_unlock(&jobs_mu);
        if (have_re) regfree(&re);
        tool_err(c, "unknown job id%s%s", known.len ? "; known jobs: " : " (no jobs started)", sb_str(&known));
        sb_free(&known);
        return -1;
    }
    if (!job_mine(c->agent, i)) {
        int id = jobs[i].id;
        pthread_mutex_unlock(&jobs_mu);
        if (have_re) regfree(&re);
        tool_err(c, "job_%d belongs to another agent", id);
        return -1;
    }
    char *path = xstrdup(jobs[i].path);
    off_t off = jobs[i].off;
    int id = jobs[i].id;
    int exited = jobs[i].exited;
    pthread_mutex_unlock(&jobs_mu);

    long long wait_s = jint(args, "wait", 0);
    if (wait_s > 600) wait_s = 600;
    long long until = now_ms() + wait_s * 1000;
    while (!exited && wait_s > 0 && now_ms() < until && !(c->cancel && *c->cancel) && file_size(path) <= off) {
        job_wait_exit(id, 200);
        pthread_mutex_lock(&jobs_mu);
        i = job_index(id);
        if (i >= 0) exited = jobs[i].exited;
        pthread_mutex_unlock(&jobs_mu);
    }

    size_t len = 0;
    char *all = file_read(path, &len);
    char *text = NULL;
    if (all && (size_t)off < len) text = u8_sanitize(all + off, len - (size_t)off);
    free(all);

    pthread_mutex_lock(&jobs_mu);
    i = job_index(id);
    int code = 0;
    if (i >= 0) {
        jobs[i].off = (off_t)len > off ? (off_t)len : off;
        exited = jobs[i].exited;
        code = jobs[i].code;
    }
    pthread_mutex_unlock(&jobs_mu);

    char *shown = text ? filter_lines(text, have_re ? &re : NULL) : NULL;
    if (have_re) regfree(&re);
    strbuf o;
    sb_init(&o);
    if (shown && *shown) {
        char *tr = str_truncate_middle(shown, out_max());
        sb_add(&o, tr);
        free(tr);
        if (o.s[o.len - 1] != '\n') sb_addc(&o, '\n');
        if (strlen(shown) > out_max())
            sb_printf(&o, "[the middle was left out; the job's whole output is in %s: use grep or view with an "
                          "offset on it]\n", path);
    } else {
        sb_add(&o, text && *text && have_re ? "(no new line matches the filter)\n" : "(no new output)\n");
    }
    if (exited) sb_printf(&o, "[job_%d exited with code %d]", id, code);
    else sb_printf(&o, "[job_%d running]", id);
    sb_add(&c->out, sb_str(&o));
    free(c->display);
    c->display = sb_steal(&o);
    c->display_kind = DK_TEXT;
    free(shown);
    free(text);
    free(path);
    return 0;
}

/* stop job id: SIGTERM to its group, SIGKILL after grace_ms; by: 1 the
 * agent, 2 the user. 1 if it was running, 0 if it had ended, -1 unknown */
static int job_stop(int id, int by, int grace_ms)
{
    pthread_mutex_lock(&jobs_mu);
    int i = job_index(id);
    if (i < 0) {
        pthread_mutex_unlock(&jobs_mu);
        return -1;
    }
    if (jobs[i].exited) {
        pthread_mutex_unlock(&jobs_mu);
        return 0;
    }
    pid_t pid = jobs[i].pid;
    jobs[i].killed = by;
    pthread_mutex_unlock(&jobs_mu);
    if (kill(-pid, SIGTERM) < 0) kill(pid, SIGTERM);
    if (!job_wait_exit(id, grace_ms)) {
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        if (by == 1) job_wait_exit(id, 2000);
    }
    return 1;
}

static int job_kill_run(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    pthread_mutex_lock(&jobs_mu);
    int i = job_find(args);
    if (i >= 0 && !job_mine(c->agent, i)) {
        int id = jobs[i].id;
        pthread_mutex_unlock(&jobs_mu);
        tool_err(c, "job_%d belongs to another agent: you may stop only your own jobs", id);
        return -1;
    }
    int id = i >= 0 ? jobs[i].id : -1, code = i >= 0 ? jobs[i].code : 0;
    pthread_mutex_unlock(&jobs_mu);
    int r = id < 0 ? -1 : job_stop(id, 1, 2000);
    if (r < 0) {
        tool_err(c, "unknown job id");
        return -1;
    }
    if (r == 0) tool_out(c, "job_%d had already exited with code %d", id, code);
    else tool_out(c, "job_%d killed", id);
    return 0;
}

int job_stop_user(int id) { return job_stop(id, 2, 1000); }

int jobs_running(void)
{
    int n = 0;
    pthread_mutex_lock(&jobs_mu);
    for (int i = 0; i < njobs; i++) n += !jobs[i].exited;
    pthread_mutex_unlock(&jobs_mu);
    return n;
}

int jobs_list(job_info_t **out)
{
    pthread_mutex_lock(&jobs_mu);
    job_info_t *v = xcalloc((size_t)(njobs ? njobs : 1), sizeof(job_info_t));
    for (int i = 0; i < njobs; i++) {
        job_t *j = &jobs[i];
        v[i] = (job_info_t){.id = j->id, .pid = (int)j->pid, .running = !j->exited, .code = j->code,
                            .killed = j->killed, .t0 = j->t0, .t1 = j->t1, .bytes = (long long)file_size(j->path),
                            .cmd = xstrdup(j->cmd), .owner = xstrdup(j->owner && j->owner->name ? j->owner->name : ""),
                            .path = xstrdup(j->path)};
    }
    int n = njobs;
    pthread_mutex_unlock(&jobs_mu);
    *out = v;
    return n;
}

void jobs_list_free(job_info_t *v, int n)
{
    for (int i = 0; i < n; i++) {
        free(v[i].cmd);
        free(v[i].owner);
        free(v[i].path);
    }
    free(v);
}

void jobs_kill_all(void)
{
    pthread_mutex_lock(&jobs_mu);
    for (int i = 0; i < njobs; i++)
        if (!jobs[i].exited) {
            jobs[i].killed = 1;
            kill(-jobs[i].pid, SIGKILL);
            kill(jobs[i].pid, SIGKILL);
        }
    pthread_mutex_unlock(&jobs_mu);
    /* the watchers reap them; give them a moment */
    long long until = now_ms() + 1000;
    for (;;) {
        pthread_mutex_lock(&jobs_mu);
        int left = 0;
        for (int i = 0; i < njobs; i++) left += !jobs[i].exited;
        pthread_mutex_unlock(&jobs_mu);
        if (!left || now_ms() > until) break;
        struct timespec ts = {0, 20 * 1000000};
        nanosleep(&ts, NULL);
    }
    /* a watcher still finishing finds no job and leaves */
    pthread_mutex_lock(&jobs_mu);
    for (int i = 0; i < njobs; i++) {
        unlink(jobs[i].path);
        free(jobs[i].path);
        free(jobs[i].cmd);
    }
    free(jobs);
    jobs = NULL;
    njobs = 0;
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
    "grep/glob/ls to search. Quote paths with spaces. Use run_in_background for servers, "
    "watchers and other long-running commands: you are told when a background job exits, "
    "and job_output reads its output meanwhile.";

static const char bash_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"command\":{\"type\":\"string\",\"description\":\"The command to run.\"},"
    "\"description\":{\"type\":\"string\",\"description\":\"A few words on what the command does.\"},"
    "\"timeout\":{\"type\":\"integer\",\"description\":\"Timeout in seconds (default 120, max 1800).\"},"
    "\"run_in_background\":{\"type\":\"boolean\",\"description\":\"Start it as a background job and return at once.\"}"
    "},\"required\":[\"command\"]}";

static const char job_output_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"job_id\":{\"type\":\"string\",\"description\":\"The job id, e.g. job_1. Leave it out to list all jobs.\"},"
    "\"wait\":{\"type\":\"integer\",\"description\":\"Seconds to wait for new output or the end of the job (default 0).\"},"
    "\"filter\":{\"type\":\"string\",\"description\":\"Only the new lines that match this regular expression (POSIX extended); the others are skipped too.\"}"
    "}}";

static const char job_kill_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"job_id\":{\"type\":\"string\",\"description\":\"The job id, e.g. job_1.\"}"
    "},\"required\":[\"job_id\"]}";

void tools_sh_register(void)
{
    tools_register(tool_new("bash", bash_desc, bash_schema, 0, bash_run, bash_summary));
    tools_register(tool_new("job_output",
                            "Read the new output of a background job (bash run_in_background, or a "
                            "command the user moved to the background), and whether it is still "
                            "running; without job_id, list all jobs. You are told when a job exits.",
                            job_output_schema, T_READONLY, job_output_run, job_sum));
    tools_register(tool_new("job_kill", "Stop a background job started with bash run_in_background.",
                            job_kill_schema, 0, job_kill_run, job_sum));
}

#ifdef NA_TEST_SH
int na_test_command_is_safe(const char *cmd) { return command_is_safe(cmd); }
char *na_test_command_pattern(const char *cmd) { return command_pattern(cmd); }
#endif
