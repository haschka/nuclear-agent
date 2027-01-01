/* tools_display.c - a private X11 display for testing graphical programs
 *
 * The models' shell commands run confined and cannot reach the user's X
 * server: its cookie is in the home directory, and a client holding it
 * could read the keyboard and type into every window (XTEST), the
 * terminal outside the sandbox included. The display tool starts an X
 * server of its own instead, outside the sandbox: a nested one (Xephyr,
 * with the user's cookie) in a window on the user's desktop, or a
 * headless one (Xvfb) when there is no desktop, Xephyr is missing or the
 * model asks for it. Its own cookie is a wildcard entry in
 * /tmp/na-display-XXXXXX/auth, which the sandbox sees; from then on the
 * shell commands get DISPLAY and XAUTHORITY of that server only. Clients
 * there cannot reach the host display. */
#define _GNU_SOURCE
#include "tools.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define DEFAULT_SIZE "1280x800"
#define START_TIMEOUT_MS 15000

static pthread_mutex_t dmu = PTHREAD_MUTEX_INITIALIZER;
static pid_t dpid;          /* Xephyr, 0 when none */
static int dnum = -1;       /* its display number */
static char *ddir, *dauth;  /* its directory and cookie file */
static int nshots;
static int dheadless;       /* Xvfb rather than Xephyr */

/* ---- the server (dmu held) -------------------------------------------- */

static void forget(void)
{
    if (dauth) unlink(dauth);
    if (ddir) {
        /* the screenshots, the log, the directory */
        char *cmd[] = {"rm", "-rf", ddir, NULL};
        proc_result r = {0};
        proc_run((const char *const *)cmd, NULL, NULL, 5000, 4096, NULL, NULL, NULL, &r);
        proc_result_free(&r);
    }
    free(ddir);
    free(dauth);
    ddir = dauth = NULL;
    dpid = 0;
    dnum = -1;
}

/* whether the server still runs (the user may have closed its window) */
static int alive(void)
{
    if (dpid <= 0) return 0;
    int st;
    if (waitpid(dpid, &st, WNOHANG) == 0) return 1;
    forget();
    return 0;
}

static void kill_server(void)
{
    if (dpid > 0) {
        kill(dpid, SIGTERM);
        for (int i = 0; i < 50; i++) {
            if (waitpid(dpid, NULL, WNOHANG) != 0) break;
            struct timespec ts = {0, 20 * 1000000};
            nanosleep(&ts, NULL);
            if (i == 49) {
                kill(dpid, SIGKILL);
                waitpid(dpid, NULL, 0);
            }
        }
    }
    forget();
}

static void put16(FILE *f, unsigned v)
{
    fputc((v >> 8) & 0xff, f);
    fputc(v & 0xff, f);
}

/* an Xauthority file with one wildcard MIT-MAGIC-COOKIE-1 entry: any
 * address, any display number (the number is known only once it runs) */
static int write_cookie(const char *path)
{
    unsigned char key[16];
    if (getrandom(key, sizeof(key), 0) != (ssize_t)sizeof(key)) return -1;
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    FILE *f = fdopen(fd, "wb");
    if (!f) {
        close(fd);
        return -1;
    }
    static const char name[] = "MIT-MAGIC-COOKIE-1";
    put16(f, 0xffff); /* FamilyWild */
    put16(f, 0);      /* address */
    put16(f, 0);      /* display number */
    put16(f, sizeof(name) - 1);
    fwrite(name, 1, sizeof(name) - 1, f);
    put16(f, sizeof(key));
    fwrite(key, 1, sizeof(key), f);
    return fclose(f) == 0 ? 0 : -1;
}

static int in_path(const char *prog)
{
    const char *p = getenv("PATH");
    if (!p) p = "/usr/bin:/bin";
    char *s = xstrdup(p), *save = NULL;
    int found = 0;
    for (char *d = strtok_r(s, ":", &save); d && !found; d = strtok_r(NULL, ":", &save)) {
        char *f = path_join(d, prog);
        found = access(f, X_OK) == 0;
        free(f);
    }
    free(s);
    return found;
}

/* the last lines of the server's log, for an error */
static char *log_tail(void)
{
    if (!ddir) return xstrdup("");
    char *p = path_join(ddir, "server.log");
    size_t n = 0;
    char *s = file_read(p, &n);
    free(p);
    if (!s) return xstrdup("");
    char *t = s + (n > 600 ? n - 600 : 0);
    char *r = xstrdup(t);
    free(s);
    return r;
}

/* start it, in a window (Xephyr) or headless (Xvfb: when asked, without
 * a desktop or without Xephyr); 0, or -1 with *err */
static int start_server(const char *size, int headless, char **err)
{
    const char *host = getenv("DISPLAY");
    int xephyr = in_path("Xephyr"), xvfb = in_path("Xvfb");
    if (!headless && (str_empty(host) || !xephyr)) headless = 1;
    if (headless && !xvfb) {
        if (!str_empty(host) && xephyr)
            *err = xstrdup("Xvfb is not installed, so there is no headless display; start without headless "
                           "for a display in a window.");
        else
            *err = xasprintf("No private display can be started: %s, and Xvfb (headless) is not installed "
                             "either. The user can install one (Debian xserver-xephyr or xvfb, Fedora "
                             "xorg-x11-server-Xephyr or xorg-x11-server-Xvfb, Gentoo "
                             "x11-base/xorg-server[xephyr] or [xvfb]).",
                             str_empty(host) ? "there is no desktop to open a window on (DISPLAY is not set)"
                                             : "Xephyr is not installed");
        return -1;
    }
    char tmpl[] = "/tmp/na-display-XXXXXX";
    if (!mkdtemp(tmpl)) {
        *err = xasprintf("cannot create a directory in /tmp: %s", strerror(errno));
        return -1;
    }
    ddir = xstrdup(tmpl);
    dauth = path_join(ddir, "auth");
    if (write_cookie(dauth) < 0) {
        *err = xasprintf("cannot write the display's cookie: %s", strerror(errno));
        forget();
        return -1;
    }
    char *logp = path_join(ddir, "server.log");
    int lfd = open(logp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    free(logp);
    int pfd[2];
    if (pipe2(pfd, O_CLOEXEC) < 0) {
        *err = xasprintf("pipe: %s", strerror(errno));
        if (lfd >= 0) close(lfd);
        forget();
        return -1;
    }
    char *title = xasprintf("nuclear-agent test display (%s)", size);
    char *geom = xasprintf("%sx24", size);
    const char *argv_nested[] = {"Xephyr", "-displayfd", "3", "-auth", dauth, "-screen", size, "-nolisten",
                                 "tcp", "-title", title, "-resizeable", "-no-host-grab", NULL};
    const char *argv_headless[] = {"Xvfb", "-displayfd", "3", "-auth", dauth, "-screen", "0", geom,
                                   "-nolisten", "tcp", NULL};
    const char *const *argv = headless ? argv_headless : argv_nested;
    pid_t pid = fork();
    if (pid == 0) {
        /* its own session: C-g and the shell's job control leave it alone */
        setsid();
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) dup2(dn, 0);
        if (lfd >= 0) {
            dup2(lfd, 1);
            dup2(lfd, 2);
        }
        /* dup2 onto itself would keep close-on-exec */
        if (pfd[1] == 3 ? fcntl(3, F_SETFD, 0) < 0 : dup2(pfd[1], 3) < 0) _exit(127);
#ifdef SYS_close_range
        if (syscall(SYS_close_range, 4, ~0U, 0) < 0)
#endif
            for (int fd = 4; fd < 1024; fd++) close(fd);
        sigset_t none;
        sigemptyset(&none);
        sigprocmask(SIG_SETMASK, &none, NULL);
        execvp(argv[0], (char *const *)argv);
        _exit(127);
    }
    free(title);
    free(geom);
    if (lfd >= 0) close(lfd);
    close(pfd[1]);
    if (pid < 0) {
        *err = xasprintf("fork: %s", strerror(errno));
        close(pfd[0]);
        forget();
        return -1;
    }
    dpid = pid;
    /* the display number, once it accepts connections */
    char buf[32];
    size_t got = 0;
    long long until = now_ms() + START_TIMEOUT_MS;
    while (got < sizeof(buf) - 1 && !memchr(buf, '\n', got)) {
        long long left = until - now_ms();
        if (left <= 0) break;
        struct pollfd p = {pfd[0], POLLIN, 0};
        int n = poll(&p, 1, (int)left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        ssize_t k = read(pfd[0], buf + got, sizeof(buf) - 1 - got);
        if (k <= 0) break;
        got += (size_t)k;
    }
    close(pfd[0]);
    buf[got] = 0;
    char *end = NULL;
    long num = strtol(buf, &end, 10);
    if (!got || end == buf || num < 0) {
        char *t = log_tail();
        *err = xasprintf("%s did not start%s%s", headless ? "Xvfb" : "Xephyr", *t ? ":\n" : "", t);
        free(t);
        kill_server();
        return -1;
    }
    dnum = (int)num;
    dheadless = headless;
    return 0;
}

/* ---- for the shell ----------------------------------------------------- */

int display_env(char **display, char **xauth)
{
    pthread_mutex_lock(&dmu);
    int on = alive();
    if (on) {
        *display = xasprintf(":%d", dnum);
        *xauth = xstrdup(dauth);
    }
    pthread_mutex_unlock(&dmu);
    return on;
}

void display_stop(void)
{
    pthread_mutex_lock(&dmu);
    kill_server();
    pthread_mutex_unlock(&dmu);
}

/* ---- the tool ---------------------------------------------------------- */

static int valid_size(const char *s)
{
    int w = 0, h = 0;
    char c = 0;
    return sscanf(s, "%dx%d%c", &w, &h, &c) == 2 && w >= 200 && h >= 150 && w <= 7680 && h <= 4320;
}

static int display_run(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *action = jstr(args, "action");
    if (str_empty(action)) action = "start";
    const char *size = jstr(args, "size");
    if (str_empty(size)) size = DEFAULT_SIZE;
    int headless = jbool(args, "headless", 0);

    if (!strcmp(action, "stop")) {
        pthread_mutex_lock(&dmu);
        int was = alive();
        kill_server();
        pthread_mutex_unlock(&dmu);
        tool_out(c, "%s", was ? "The display is closed. Programs on it have lost their connection."
                              : "No display was running.");
        return 0;
    }

    if (!strcmp(action, "screenshot")) {
        pthread_mutex_lock(&dmu);
        if (!alive()) {
            pthread_mutex_unlock(&dmu);
            tool_err(c, "No display is running: start it with action start first.");
            return -1;
        }
        char *disp = xasprintf(":%d", dnum);
        /* not in /tmp: a command could put a link there first */
        char *sdir = xasprintf("%s/outputs/%d", data_dir(), (int)getpid());
        mkdir_p(sdir);
        char *shot = xasprintf("%s/shot-%d.png", sdir, ++nshots);
        free(sdir);
        char *xa = xasprintf("XAUTHORITY=%s", dauth);
        pthread_mutex_unlock(&dmu);
        const char *argv[] = {"env", xa, "import", "-display", disp, "-window", "root", shot, NULL};
        proc_result r = {0};
        int rc = proc_run(argv, NULL, NULL, 20000, 1 << 16, c->cancel, NULL, NULL, &r);
        if (rc != 0 || r.status != 0 || !file_exists(shot)) {
            tool_err(c, "The screenshot failed (it needs ImageMagick's import): %s", r.out ? r.out : "");
        } else {
            char *ierr = NULL;
            image_t *im = image_load(shot, &ierr);
            if (!im) {
                tool_err(c, "The screenshot %s cannot be shown to you: %s", shot, ierr ? ierr : "unknown error");
            } else {
                c->image = im;
                c->summary = xasprintf("screenshot of %s", disp);
                tool_out(c, "Screenshot of display %s (saved as %s).", disp, shot);
            }
            free(ierr);
        }
        proc_result_free(&r);
        free(disp);
        free(shot);
        free(xa);
        return c->is_error ? -1 : 0;
    }

    if (strcmp(action, "start")) {
        tool_err(c, "Unknown action \"%s\": use start, screenshot or stop.", action);
        return -1;
    }
    if (!valid_size(size)) {
        tool_err(c, "The size must look like 1280x800.");
        return -1;
    }
    pthread_mutex_lock(&dmu);
    int on = alive();
    int num = dnum;
    pthread_mutex_unlock(&dmu);
    if (!on) {
        char *sum = xasprintf("open a test display (%s)%s", size, headless ? ", headless" : "");
        int ok = tool_confirm(c, "display", sum, sum, DK_TEXT, "display");
        free(sum);
        if (!ok) return -1;
        char *err = NULL;
        pthread_mutex_lock(&dmu);
        int rc = alive() ? 0 : start_server(size, headless, &err);
        num = dnum;
        pthread_mutex_unlock(&dmu);
        if (rc < 0) {
            tool_err(c, "%s", err);
            free(err);
            return -1;
        }
    }
    pthread_mutex_lock(&dmu);
    int hl = dheadless;
    pthread_mutex_unlock(&dmu);
    c->summary = xasprintf("display :%d%s", num, hl ? " (headless)" : "");
    tool_out(c,
             "%s %s display :%d. Your shell commands now have DISPLAY=:%d and its XAUTHORITY set: start the "
             "program with bash run_in_background (it keeps running), then use action screenshot to see it; "
             "xdotool or xwininfo work there too when installed. %s Only this display is reachable, not the "
             "user's desktop.",
             on ? "Already running:" : "Started", hl ? "the headless (Xvfb)" : "the nested (Xephyr)", num, num,
             hl ? "Nobody sees it: screenshots are the only way to look at it."
                : "The user watches its window.");
    return 0;
}

static char *display_sum(json_object *args, tool_t *t)
{
    (void)t;
    const char *a = jstr(args, "action");
    return xstrdup(str_empty(a) ? "start" : a);
}

static const char display_desc[] =
    "A private X11 display for testing graphical programs. The shell has no display of its own "
    "(the user's desktop is not reachable from it). action start (the default) opens an X server "
    "in a window the user sees, or a headless one (when asked, or when there is no desktop); "
    "afterwards every shell command has DISPLAY set to it. Start the program with bash "
    "run_in_background, then action screenshot returns an image of the display. action stop "
    "closes it.";

static const char display_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"action\":{\"type\":\"string\",\"enum\":[\"start\",\"screenshot\",\"stop\"],\"description\":\"Default start.\"},"
    "\"size\":{\"type\":\"string\",\"description\":\"start: the screen size, e.g. 1280x800 (the default).\"},"
    "\"headless\":{\"type\":\"boolean\",\"description\":\"start: no window for the user (Xvfb); default false.\"}"
    "}}";

void tools_display_register(void)
{
    tools_register(tool_new("display", display_desc, display_schema, 0, display_run, display_sum));
}
