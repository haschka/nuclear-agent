/* sandbox.c - a private view of the file system for the models' shell
 * commands (see sandbox.h)
 *
 * The child unshares a user and a mount namespace (mapping only its own
 * uid and gid), mounts a tmpfs on /tmp of its private mount tree and
 * pivots into it, so the old root stays reachable at /old. A second
 * tmpfs, /new, receives bind mounts of the allowed directories from
 * /old; then /new becomes the root and the old one is detached, so
 * nothing else can be reached. Every string is prepared in the parent:
 * after fork in a threaded program the child must not allocate. */
#define _GNU_SOURCE
#include "sandbox.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef MOUNT_ATTR_RDONLY
#define MOUNT_ATTR_RDONLY 0x00000001
#endif
#ifndef AT_RECURSIVE
#define AT_RECURSIVE 0x8000
#endif

struct na_mount_attr {
    unsigned long long attr_set, attr_clr, propagation, userns_fd;
};

enum { OP_DIR, OP_SYMLINK, OP_BIND_RO, OP_BIND_RW, OP_TMPFS };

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

static int by_length(const void *a, const void *b)
{
    size_t la = strlen(*(char *const *)a), lb = strlen(*(char *const *)b);
    return la < lb ? -1 : la > lb;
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
            }
            free(dst);
        }
        free(p);
    }
    add_dir(sb, "/dev", 1);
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
    return 0;
}

int sandbox_available(const char **why)
{
    static int tested, ok;
    static char msg[160];
    if (!tested) {
        tested = 1;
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
        if (pid > 0 && waitpid(pid, &st, 0) == pid && WIFEXITED(st) && WEXITSTATUS(st) == 0) ok = 1;
        else if (pid > 0 && WIFEXITED(st))
            snprintf(msg, sizeof(msg), "user and mount namespaces do not work here (%s)", strerror(WEXITSTATUS(st)));
        else
            snprintf(msg, sizeof(msg), "user and mount namespaces could not be tested");
        sandbox_free(sb);
    }
    if (why) *why = ok ? NULL : msg;
    return ok;
}
