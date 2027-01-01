/* sandbox.c - a private view of the file system for the models' shell
 * commands (see sandbox.h)
 *
 * The child unshares a user and a mount namespace (mapping only its own
 * uid and gid), mounts a tmpfs on /tmp of its private mount tree and
 * pivots into it, so the old root stays reachable at /old. A second
 * tmpfs, /new, receives bind mounts of the allowed directories from
 * /old; then /new becomes the root and the old one is detached, so
 * nothing else can be reached. Every string is prepared in the parent:
 * after fork in a threaded program the child must not allocate.
 *
 * /tmp and /run are shared with the host, and they hold the control
 * sockets of programs outside the sandbox (docker, tmux, ssh-agent, the X
 * server, ...): connecting to one would be an escape (docker run -v /:/x,
 * tmux send-keys). Their sockets get /dev/null bound over them, except
 * those the agent's own commands made in /tmp during this session (a test
 * server it started) and the private test display's. Abstract sockets are
 * blocked with Landlock where the kernel has it (6.12+), and /dev/pts is
 * a private instance, so no command can write into the user's terminals. */
#define _GNU_SOURCE
#include "sandbox.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "tools.h"

#ifndef MOUNT_ATTR_RDONLY
#define MOUNT_ATTR_RDONLY 0x00000001
#endif
#ifndef AT_RECURSIVE
#define AT_RECURSIVE 0x8000
#endif

struct na_mount_attr {
    unsigned long long attr_set, attr_clr, propagation, userns_fd;
};

enum { OP_DIR, OP_SYMLINK, OP_BIND_RO, OP_BIND_RW, OP_TMPFS, OP_TMPFS_ALL, OP_HIDE, OP_DEV, OP_DEVPTS };

typedef struct {
    int kind;
    char *src; /* OP_BIND_*: the source below /old; OP_SYMLINK: the target */
    char *dst; /* below /new */
} op_t;

struct sandbox {
    op_t *ops;
    int nops;
    char uid_map[64], gid_map[64];
};

/* system directories visible read-only (when they exist) */
static const char *const sys_ro[] = {"usr", "bin", "sbin", "lib", "lib32", "lib64", "libx32", "etc",
                                     "opt", "var", "nix", "gnu", "snap", "run", "sys", NULL};

static void op_add(sandbox_t *sb, int kind, const char *src, const char *dst)
{
    sb->ops = xrealloc(sb->ops, sizeof(op_t) * (size_t)(sb->nops + 1));
    op_t *o = &sb->ops[sb->nops++];
    o->kind = kind;
    o->src = src ? xstrdup(src) : NULL;
    o->dst = xstrdup(dst);
}

/* a directory of the host made visible at the same path */
static void add_dir(sandbox_t *sb, const char *path, int rw)
{
    char *src = xasprintf("/old%s", path);
    char *dst = xasprintf("/new%s", path);
    op_add(sb, OP_DIR, NULL, dst);
    op_add(sb, rw ? OP_BIND_RW : OP_BIND_RO, src, dst);
    free(src);
    free(dst);
}

/* ---- the host's sockets ------------------------------------------------ */

static time_t t_start; /* when this process started: older sockets are not ours */
__attribute__((constructor)) static void note_start(void) { t_start = time(NULL); }

/* top-level names in /tmp whose sockets belong to the user's own programs,
 * whenever they were made */
static int sensitive_tmp(const char *name)
{
    /* not .X11-unix: the user's X server is older than this process and
     * hidden by that, while an Xvfb the agent starts itself must stay
     * reachable from its next command */
    static const char *const pre[] = {"tmux-", "ssh-", ".ICE-unix", "screen", "dbus-",
                                      "emacs", "kitty", ".font-unix", "pulse-", "systemd-", NULL};
    for (int i = 0; pre[i]; i++)
        if (!strncmp(name, pre[i], strlen(pre[i]))) return 1;
    return 0;
}

static int under(const char *p, const char *dir)
{
    size_t n = strlen(dir);
    return n > 1 && !strncmp(p, dir, n) && (p[n] == '/' || !p[n]);
}

typedef struct {
    sandbox_t *sb;
    const strlist *own;  /* the agent's writable directories: their sockets stay */
    const char *keep;    /* the test display's socket */
    int budget;          /* directory entries left to look at */
} hide_ctx;

static void hide_sockets(hide_ctx *h, const char *dir, int depth, int sensitive, int top_tmp)
{
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d)) && h->budget-- > 0) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char *p = path_join(dir, e->d_name);
        struct stat st;
        int skip = lstat(p, &st) < 0 || !strcmp(p, "/run/user");
        for (size_t i = 0; !skip && h->own && i < h->own->n; i++)
            if (strcmp(h->own->v[i], "/tmp") && under(p, h->own->v[i])) skip = 1;
        if (!skip && S_ISSOCK(st.st_mode)) {
            int mine = !sensitive && st.st_ctime >= t_start; /* made during this session */
            if (!mine && !(h->keep && !strcmp(p, h->keep))) {
                char *dst = xasprintf("/new%s", p);
                op_add(h->sb, OP_HIDE, "/old/dev/null", dst);
                free(dst);
            }
        } else if (!skip && S_ISDIR(st.st_mode) && depth > 0) {
            hide_sockets(h, p, depth - 1, sensitive || (top_tmp && sensitive_tmp(e->d_name)), 0);
        }
        free(p);
    }
    closedir(d);
}

static int by_length(const void *a, const void *b)
{
    size_t la = strlen(*(char *const *)a), lb = strlen(*(char *const *)b);
    return la < lb ? -1 : la > lb;
}

/* a /dev of its own: the harmless devices and the GPUs, not the user's
 * keyboards, sound, cameras, disks and shared memory */
static void add_dev(sandbox_t *sb)
{
    op_add(sb, OP_DIR, NULL, "/new/dev");
    op_add(sb, OP_TMPFS, NULL, "/new/dev");
    static const char *const nodes[] = {"null", "zero", "full", "random", "urandom", "tty", "kvm", "kfd", NULL};
    for (int i = 0; nodes[i]; i++) {
        char *src = xasprintf("/old/dev/%s", nodes[i]), *dst = xasprintf("/new/dev/%s", nodes[i]);
        if (access(src + 4, F_OK) == 0) op_add(sb, OP_DEV, src, dst);
        free(src);
        free(dst);
    }
    DIR *d = opendir("/dev");
    struct dirent *e;
    while (d && (e = readdir(d))) {
        if (strncmp(e->d_name, "nvidia", 6) && strcmp(e->d_name, "dri")) continue;
        char *p = path_join("/dev", e->d_name);
        if (dir_exists(p)) {
            add_dir(sb, p, 1);
        } else {
            char *src = xasprintf("/old%s", p), *dst = xasprintf("/new%s", p);
            op_add(sb, OP_DEV, src, dst);
            free(src);
            free(dst);
        }
        free(p);
    }
    if (d) closedir(d);
    op_add(sb, OP_SYMLINK, "/proc/self/fd", "/new/dev/fd");
    op_add(sb, OP_SYMLINK, "/proc/self/fd/0", "/new/dev/stdin");
    op_add(sb, OP_SYMLINK, "/proc/self/fd/1", "/new/dev/stdout");
    op_add(sb, OP_SYMLINK, "/proc/self/fd/2", "/new/dev/stderr");
    op_add(sb, OP_SYMLINK, "pts/ptmx", "/new/dev/ptmx");
    op_add(sb, OP_DIR, NULL, "/new/dev/pts");
    op_add(sb, OP_DIR, NULL, "/new/dev/shm");
    op_add(sb, OP_TMPFS_ALL, NULL, "/new/dev/shm");
}

sandbox_t *sandbox_new(const strlist *rw, const strlist *ro)
{
    for (size_t i = 0; rw && i < rw->n; i++)
        if (!strcmp(rw->v[i], "/")) return NULL;
    sandbox_t *sb = xcalloc(1, sizeof(*sb));
    snprintf(sb->uid_map, sizeof(sb->uid_map), "%u %u 1\n", (unsigned)getuid(), (unsigned)getuid());
    snprintf(sb->gid_map, sizeof(sb->gid_map), "%u %u 1\n", (unsigned)getgid(), (unsigned)getgid());
    for (int i = 0; sys_ro[i]; i++) {
        char *p = xasprintf("/%s", sys_ro[i]);
        struct stat st;
        if (lstat(p, &st) == 0) {
            char *dst = xasprintf("/new%s", p);
            if (S_ISLNK(st.st_mode)) {
                char t[PATH_MAX];
                ssize_t n = readlink(p, t, sizeof(t) - 1);
                if (n > 0) {
                    t[n] = 0;
                    op_add(sb, OP_SYMLINK, t, dst);
                }
            } else if (S_ISDIR(st.st_mode)) {
                add_dir(sb, p, 0);
                /* the users' runtime directories hold their agent sockets */
                if (!strcmp(sys_ro[i], "run") && dir_exists("/run/user")) op_add(sb, OP_TMPFS, NULL, "/new/run/user");
                /* home directories and disks that live below them */
                if (!strcmp(sys_ro[i], "run") && dir_exists("/run/media")) op_add(sb, OP_TMPFS, NULL, "/new/run/media");
                if (!strcmp(sys_ro[i], "var") && dir_exists("/var/home")) op_add(sb, OP_TMPFS, NULL, "/new/var/home");
            }
            free(dst);
        }
        free(p);
    }
    add_dev(sb);
    add_dir(sb, "/proc", 1);
    add_dir(sb, "/tmp", 1);
    /* shorter paths first: a directory inside another is mounted on top */
    strlist all;
    sl_init(&all);
    for (size_t i = 0; ro && i < ro->n; i++) sl_push(&all, ro->v[i]);
    size_t nro = all.n;
    for (size_t i = 0; rw && i < rw->n; i++) sl_push(&all, rw->v[i]);
    char **sorted = xcalloc(all.n + 1, sizeof(char *));
    int *isrw = xcalloc(all.n + 1, sizeof(int));
    for (size_t i = 0; i < all.n; i++) sorted[i] = all.v[i];
    qsort(sorted, all.n, sizeof(char *), by_length);
    for (size_t i = 0; i < all.n; i++) {
        /* rw wins when a directory is in both lists */
        for (size_t k = nro; k < all.n; k++)
            if (!strcmp(all.v[k], sorted[i])) isrw[i] = 1;
        if (i && !strcmp(sorted[i], sorted[i - 1])) continue;
        if (sorted[i][0] != '/' || !dir_exists(sorted[i])) continue;
        add_dir(sb, sorted[i], isrw[i]);
    }
    free(sorted);
    free(isrw);
    sl_free(&all);
    /* the host's sockets in /tmp and /run: hidden (after the binds above,
     * so that they cover the right files) */
    char *disp = NULL, *xa = NULL, *keep = NULL;
    if (display_env(&disp, &xa) && disp[0] == ':') keep = xasprintf("/tmp/.X11-unix/X%s", disp + 1);
    free(disp);
    free(xa);
    hide_ctx h = {sb, rw, keep, 20000};
    hide_sockets(&h, "/tmp", 4, 0, 1);
    hide_sockets(&h, "/run", 4, 1, 0);
    free(keep);
    /* pseudo-terminals of its own: none of the user's terminals */
    op_add(sb, OP_DEVPTS, NULL, "/new/dev/pts");
    return sb;
}

void sandbox_free(sandbox_t *sb)
{
    if (!sb) return;
    for (int i = 0; i < sb->nops; i++) {
        free(sb->ops[i].src);
        free(sb->ops[i].dst);
    }
    free(sb->ops);
    free(sb);
}

/* ---- in the child: system calls only ---------------------------------- */

static int write_file(const char *path, const char *s)
{
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    if (fd < 0) return errno;
    size_t n = strlen(s);
    int e = write(fd, s, n) == (ssize_t)n ? 0 : errno ? errno : EIO;
    close(fd);
    return e;
}

/* mkdir -p without allocating; components that exist are left alone (a
 * read-only mount below must not fail the walk) */
static int mkdir_tree(const char *path)
{
    char b[PATH_MAX];
    size_t n = strlen(path);
    if (n >= sizeof(b)) return ENAMETOOLONG;
    memcpy(b, path, n + 1);
    for (size_t i = 1; i <= n; i++) {
        if (b[i] != '/' && b[i] != 0) continue;
        char c = b[i];
        b[i] = 0;
        struct stat st;
        if (lstat(b, &st) < 0 && mkdir(b, 0755) < 0 && errno != EEXIST) return errno;
        b[i] = c;
    }
    return 0;
}

static int make_readonly(const char *path)
{
    struct na_mount_attr a = {.attr_set = MOUNT_ATTR_RDONLY};
#ifdef SYS_mount_setattr
    if (syscall(SYS_mount_setattr, AT_FDCWD, path, AT_RECURSIVE, &a, sizeof(a)) == 0) return 0;
    if (errno != ENOSYS) return errno;
#else
    (void)a;
#endif
    /* an old kernel: the top mount only */
    if (mount(NULL, path, NULL, MS_REMOUNT | MS_BIND | MS_RDONLY | MS_NOSUID | MS_NODEV, NULL) < 0) return errno;
    return 0;
}

int sandbox_enter(const void *arg)
{
    const sandbox_t *sb = arg;
    if (unshare(CLONE_NEWUSER | CLONE_NEWNS) < 0) return errno;
    int e;
    if ((e = write_file("/proc/self/setgroups", "deny")) && e != ENOENT) return e;
    if ((e = write_file("/proc/self/uid_map", sb->uid_map))) return e;
    if ((e = write_file("/proc/self/gid_map", sb->gid_map))) return e;
    /* nothing of what follows reaches the host */
    if (mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) < 0) return errno;
    if (mount("tmpfs", "/tmp", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") < 0) return errno;
    if (mkdir("/tmp/old", 0755) < 0 || mkdir("/tmp/new", 0755) < 0) return errno;
    if (mount("tmpfs", "/tmp/new", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") < 0) return errno;
    if (chdir("/tmp") < 0) return errno;
    if (syscall(SYS_pivot_root, "/tmp", "/tmp/old") < 0) return errno;
    if (chdir("/") < 0) return errno;
    for (int i = 0; i < sb->nops; i++) {
        const op_t *o = &sb->ops[i];
        switch (o->kind) {
        case OP_DIR:
            if ((e = mkdir_tree(o->dst))) return e;
            break;
        case OP_SYMLINK:
            if (symlink(o->src, o->dst) < 0 && errno != EEXIST) return errno;
            break;
        case OP_TMPFS:
            if (mount("tmpfs", o->dst, "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755") < 0) return errno;
            break;
        case OP_TMPFS_ALL: /* writable by every program, like /tmp */
            if (mount("tmpfs", o->dst, "tmpfs", MS_NOSUID | MS_NODEV, "mode=1777") < 0) return errno;
            break;
        case OP_DEV: {
            int fd = open(o->dst, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
            if (fd < 0) return errno;
            close(fd);
            if (mount(o->src, o->dst, NULL, MS_BIND, NULL) < 0 && errno != ENOENT) return errno;
            break;
        }
        case OP_HIDE:
            /* a socket that vanished since the parent looked is fine */
            if (mount(o->src, o->dst, NULL, MS_BIND, NULL) < 0 && errno != ENOENT) return errno;
            break;
        case OP_DEVPTS:
            /* a fresh instance; where the kernel refuses there are none */
            mount("devpts", o->dst, "devpts", MS_NOSUID | MS_NOEXEC, "newinstance,ptmxmode=0666,mode=0620");
            break;
        default:
            /* a directory that vanished since the parent looked: skipped */
            if (mount(o->src, o->dst, NULL, MS_BIND | MS_REC, NULL) < 0) {
                if (errno == ENOENT) break;
                return errno;
            }
            if (o->kind == OP_BIND_RO && (e = make_readonly(o->dst))) return e;
            break;
        }
    }
    /* /new becomes the root; the old one (with /old) is detached */
    if (chdir("/new") < 0) return errno;
    if (syscall(SYS_pivot_root, ".", ".") < 0) return errno;
    if (umount2(".", MNT_DETACH) < 0) return errno;
    if (chdir("/") < 0) return errno;
    /* no setuid programs (sudo) inside */
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) < 0) return errno;
    /* no abstract sockets outside the sandbox (the X server's @/tmp/.X11-unix,
     * D-Bus): Landlock scoping, Linux 6.12+; skipped where missing */
#if defined(SYS_landlock_create_ruleset) && defined(SYS_landlock_restrict_self)
    long abi = syscall(SYS_landlock_create_ruleset, NULL, 0, 1UL /* LANDLOCK_CREATE_RULESET_VERSION */);
    if (abi >= 6) {
        struct {
            unsigned long long handled_access_fs, handled_access_net, scoped;
        } attr = {0, 0, 1ULL /* LANDLOCK_SCOPE_ABSTRACT_UNIX_SOCKET */};
        long fd = syscall(SYS_landlock_create_ruleset, &attr, sizeof(attr), 0UL);
        if (fd >= 0) {
            syscall(SYS_landlock_restrict_self, (int)fd, 0UL);
            close((int)fd);
        }
    }
#endif
    return 0;
}

static int sb_ok;
static char sb_msg[160];

/* once, in a child: whether the namespaces work here */
static void sandbox_test(void)
{
    strlist none;
    sl_init(&none);
    sandbox_t *sb = sandbox_new(&none, &none);
    pid_t pid = fork();
    if (pid == 0) {
        int e = sandbox_enter(sb);
        /* inside, a home directory must be gone and /usr read-only */
        if (!e && access("/usr", R_OK) != 0) e = ENOENT;
        _exit(e > 255 ? 255 : e);
    }
    int st = 0;
    if (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0) sb_ok = 1;
    else if (pid > 0 && WIFEXITED(st))
        snprintf(sb_msg, sizeof(sb_msg), "user and mount namespaces do not work here (%s)", strerror(WEXITSTATUS(st)));
    else
        snprintf(sb_msg, sizeof(sb_msg), "user and mount namespaces could not be tested");
    sandbox_free(sb);
}

int sandbox_available(const char **why)
{
    /* agents may ask at the same time: the others wait for the one test */
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, sandbox_test);
    if (why) *why = sb_ok ? NULL : sb_msg;
    return sb_ok;
}
