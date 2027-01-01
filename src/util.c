/* util.c - small helpers: memory, strings, UTF-8, files, paths, JSON,
 * child processes */
#define _GNU_SOURCE
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

static void oom(void)
{
    fputs("nuclear-agent: out of memory\n", stderr);
    abort();
}

void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (!p) oom();
    return p;
}

void *xcalloc(size_t n, size_t m)
{
    void *p = calloc(n ? n : 1, m ? m : 1);
    if (!p) oom();
    return p;
}

void *xrealloc(void *p, size_t n)
{
    p = realloc(p, n ? n : 1);
    if (!p) oom();
    return p;
}

char *xstrdup(const char *s) { return xstrndup(s ? s : "", strlen(s ? s : "")); }

char *xstrndup(const char *s, size_t n)
{
    char *p = xmalloc(n + 1);
    memcpy(p, s, n);
    p[n] = 0;
    return p;
}

char *xasprintf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    char *p = xmalloc((size_t)n + 1);
    va_start(ap, fmt);
    vsnprintf(p, (size_t)n + 1, fmt, ap);
    va_end(ap);
    return p;
}

/* ---- strbuf ------------------------------------------------------------ */

void sb_init(strbuf *b)
{
    b->s = NULL;
    b->len = b->cap = 0;
}

static void sb_grow(strbuf *b, size_t add)
{
    if (b->len + add + 1 <= b->cap) return;
    size_t c = b->cap ? b->cap : 64;
    while (c < b->len + add + 1) c *= 2;
    int fresh = !b->s;
    b->s = xrealloc(b->s, c);
    b->cap = c;
    if (fresh) b->s[0] = 0;
}

void sb_addn(strbuf *b, const char *s, size_t n)
{
    sb_grow(b, n);
    if (n) memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = 0;
}

void sb_add(strbuf *b, const char *s)
{
    if (s) sb_addn(b, s, strlen(s));
}
void sb_addc(strbuf *b, char c) { sb_addn(b, &c, 1); }

void sb_printf(strbuf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    sb_grow(b, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(b->s + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

void sb_clear(strbuf *b)
{
    b->len = 0;
    if (b->s) b->s[0] = 0;
}

void sb_free(strbuf *b)
{
    free(b->s);
    sb_init(b);
}

char *sb_steal(strbuf *b)
{
    char *s = b->s ? b->s : xstrdup("");
    sb_init(b);
    return s;
}

const char *sb_str(const strbuf *b) { return b->s ? b->s : ""; }

/* ---- strlist ----------------------------------------------------------- */

void sl_init(strlist *l)
{
    l->v = NULL;
    l->n = l->cap = 0;
}

void sl_push_own(strlist *l, char *s)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->v = xrealloc(l->v, l->cap * sizeof(char *));
    }
    l->v[l->n++] = s;
}

void sl_push(strlist *l, const char *s) { sl_push_own(l, xstrdup(s)); }

int sl_has(const strlist *l, const char *s)
{
    for (size_t i = 0; i < l->n; i++)
        if (!strcmp(l->v[i], s)) return 1;
    return 0;
}

void sl_free(strlist *l)
{
    for (size_t i = 0; i < l->n; i++) free(l->v[i]);
    free(l->v);
    sl_init(l);
}

static int cmp_str(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

void sl_sort(strlist *l)
{
    if (l->n > 1) qsort(l->v, l->n, sizeof(char *), cmp_str);
}

/* ---- strings ----------------------------------------------------------- */

int str_empty(const char *s) { return !s || !*s; }
int str_ieq(const char *a, const char *b) { return a && b && !strcasecmp(a, b); }
int str_starts(const char *s, const char *p) { return s && p && !strncmp(s, p, strlen(p)); }

int str_ends(const char *s, const char *suf)
{
    if (!s || !suf) return 0;
    size_t a = strlen(s), b = strlen(suf);
    return a >= b && !strcmp(s + a - b, suf);
}

char *str_trim(char *s)
{
    if (!s) return s;
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    size_t n = strlen(p);
    while (n && isspace((unsigned char)p[n - 1])) n--;
    memmove(s, p, n);
    s[n] = 0;
    return s;
}

size_t str_count(const char *hay, const char *needle)
{
    size_t n = 0, nl = strlen(needle);
    if (!nl) return 0;
    for (const char *p = hay; (p = strstr(p, needle)); p += nl) n++;
    return n;
}

/* back up to the start of a UTF-8 character */
static size_t u8_floor(const char *s, size_t i)
{
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
    return i;
}

char *str_truncate_middle(const char *s, size_t max)
{
    size_t n = strlen(s);
    if (n <= max) return xstrdup(s);
    size_t head = max / 2, tail = max - head;
    /* prefer cutting at line ends */
    const char *h = memrchr(s, '\n', head);
    if (h && (size_t)(h - s) > head / 2) head = (size_t)(h - s) + 1;
    head = u8_floor(s, head);
    size_t ts = n - tail;
    const char *t = memchr(s + ts, '\n', tail);
    if (t && (size_t)(t - (s + ts)) < tail / 2) ts = (size_t)(t - s) + 1;
    ts = u8_floor(s, ts);
    int omitted = 0;
    for (size_t i = head; i < ts; i++)
        if (s[i] == '\n') omitted++;
    strbuf b;
    sb_init(&b);
    sb_addn(&b, s, head);
    sb_printf(&b, "\n[... %d lines (%zu bytes) omitted ...]\n", omitted, ts - head);
    sb_addn(&b, s + ts, n - ts);
    return sb_steal(&b);
}

int str_lines(const char *s)
{
    if (!s || !*s) return 0;
    int n = 0;
    const char *p = s;
    for (; *p; p++)
        if (*p == '\n') n++;
    if (p[-1] != '\n') n++;
    return n;
}

long long now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

long long wall_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void fmt_size(char *buf, size_t n, long long b)
{
    if (b < 1000) snprintf(buf, n, "%lld B", b);
    else if (b < 1000 * 1000) snprintf(buf, n, "%lld kB", (b + 500) / 1000);
    else snprintf(buf, n, "%.1f MB", b / 1e6);
}

void fmt_count(char *buf, size_t n, long long v)
{
    if (v < 1000) snprintf(buf, n, "%lld", v);
    else if (v < 10000) snprintf(buf, n, "%.1fk", v / 1000.0);
    else if (v < 1000000) snprintf(buf, n, "%lldk", (v + 500) / 1000);
    else snprintf(buf, n, "%.1fM", v / 1e6);
}

/* ---- UTF-8 ------------------------------------------------------------- */

/* decode one character; returns its byte length (>= 1) */
static size_t u8_dec(const char *s, wchar_t *wc)
{
    mbstate_t st;
    memset(&st, 0, sizeof(st));
    size_t n = mbrtowc(wc, s, MB_CUR_MAX, &st);
    if (n == (size_t)-1 || n == (size_t)-2) {
        *wc = 0xFFFD;
        return 1;
    }
    if (n == 0) return 1;
    return n;
}

static int wc_w(wchar_t wc)
{
    if (wc < 0x20) return 0;
    int w = wcwidth(wc);
    return w < 0 ? 1 : w;
}

int u8_width(const char *s)
{
    int w = 0;
    while (s && *s) {
        wchar_t wc;
        s += u8_dec(s, &wc);
        w += wc_w(wc);
    }
    return w;
}

int u8_width_n(const char *s, size_t n)
{
    int w = 0;
    const char *e = s + n;
    while (s < e && *s) {
        wchar_t wc;
        s += u8_dec(s, &wc);
        w += wc_w(wc);
    }
    return w;
}

size_t u8_fit(const char *s, int w, int *used)
{
    const char *p = s;
    int u = 0;
    while (*p) {
        wchar_t wc;
        size_t n = u8_dec(p, &wc);
        int cw = wc_w(wc);
        if (u + cw > w) break;
        u += cw;
        p += n;
    }
    if (used) *used = u;
    return (size_t)(p - s);
}

size_t u8_prev_len(const char *s, size_t len)
{
    if (!len) return 0;
    size_t i = len - 1;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
    return len - i;
}

size_t u8_len(const char *s)
{
    if (!*s) return 0;
    wchar_t wc;
    return u8_dec(s, &wc);
}

char *u8_sanitize(const char *s, size_t n)
{
    strbuf b;
    sb_init(&b);
    sb_grow(&b, n);
    const unsigned char *p = (const unsigned char *)s, *e = p + n;
    while (p < e) {
        unsigned c = *p;
        if (c < 0x80) {
            if (c >= 0x20 || c == '\n' || c == '\t') sb_addc(&b, (char)c);
            else if (c == '\r' && p + 1 < e && p[1] == '\n') {
            } else if (c == '\r') sb_addc(&b, '\n');
            p++;
            continue;
        }
        size_t len = c >= 0xF0 && c < 0xF5 ? 4 : c >= 0xE0 ? 3 : c >= 0xC2 && c < 0xE0 ? 2 : 0;
        if (c >= 0xF5) len = 0;
        int ok = len && p + len <= e;
        for (size_t i = 1; ok && i < len; i++)
            if ((p[i] & 0xC0) != 0x80) ok = 0;
        if (ok && len == 3) {
            unsigned cp = (c & 0x0F) << 12 | (p[1] & 0x3F) << 6 | (p[2] & 0x3F);
            if (cp < 0x800 || (cp >= 0xD800 && cp <= 0xDFFF)) ok = 0;
        } else if (ok && len == 4) {
            unsigned cp = (c & 0x07) << 18 | (p[1] & 0x3F) << 12 | (p[2] & 0x3F) << 6 | (p[3] & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) ok = 0;
        }
        if (ok) {
            sb_addn(&b, (const char *)p, len);
            p += len;
        } else {
            sb_add(&b, "\xEF\xBF\xBD");
            p++;
        }
    }
    return sb_steal(&b);
}

void wrap_text(const char *text, int w, strlist *out)
{
    if (w < 1) w = 1;
    const char *p = text ? text : "";
    do {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        char *line = xstrndup(p, len);
        char *q = line;
        if (!*q) sl_push(out, "");
        while (*q) {
            int used;
            size_t nb = u8_fit(q, w, &used);
            if (!q[nb]) {
                sl_push(out, q);
                break;
            }
            size_t brk = nb;
            while (brk > 0 && q[brk] != ' ') brk--;
            if (brk == 0) {
                brk = nb;
                if (!brk) brk = u8_len(q);
            }
            sl_push_own(out, xstrndup(q, brk));
            q += brk;
            while (*q == ' ') q++;
        }
        free(line);
        p = nl ? nl + 1 : NULL;
    } while (p);
}

/* ---- files and paths --------------------------------------------------- */

char *file_read(const char *path, size_t *len) { return file_read_max(path, len, 0); }

char *file_read_max(const char *path, size_t *len, size_t max)
{
    /* a path a model gave (max): opening a FIFO would wait for a writer */
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOCTTY | (max ? O_NONBLOCK : 0));
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) == 0 && (S_ISDIR(st.st_mode) || (max && !S_ISREG(st.st_mode)))) {
        close(fd);
        errno = S_ISDIR(st.st_mode) ? EISDIR : EINVAL;
        return NULL;
    }
    if (max && st.st_size > (off_t)max) {
        close(fd);
        errno = EFBIG;
        return NULL;
    }
    strbuf b;
    sb_init(&b);
    char buf[65536];
    for (;;) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            close(fd);
            sb_free(&b);
            errno = e;
            return NULL;
        }
        if (n == 0) break;
        sb_addn(&b, buf, (size_t)n);
        if (max && b.len > max) { /* it grew, or has no size (/proc) */
            close(fd);
            sb_free(&b);
            errno = EFBIG;
            return NULL;
        }
    }
    close(fd);
    if (len) *len = b.len;
    return sb_steal(&b);
}

int mkdir_p(const char *dir)
{
    char *d = xstrdup(dir);
    for (char *p = d + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(d, 0755) < 0 && errno != EEXIST) {
            int e = errno;
            free(d);
            errno = e;
            return -1;
        }
        *p = '/';
    }
    int r = mkdir(d, 0755) < 0 && errno != EEXIST ? -1 : 0;
    free(d);
    return r;
}

int file_write(const char *path, const char *data, size_t len)
{
    char *dir = xstrdup(path);
    char *sl = strrchr(dir, '/');
    if (sl && sl != dir) {
        *sl = 0;
        if (mkdir_p(dir) < 0) {
            int e = errno;
            free(dir);
            errno = e;
            return -1;
        }
    }
    free(dir);
    struct stat st;
    mode_t mode = 0644;
    int existed = stat(path, &st) == 0;
    if (existed) mode = st.st_mode & 07777;
    /* a symlink is written through, not replaced */
    char *real = existed ? realpath(path, NULL) : NULL;
    const char *target = real ? real : path;
    /* a name of its own per write: two agents may write one file at once */
    char *id = rand_id("");
    char *tmp = xasprintf("%s.na-tmp-%s", target, id);
    free(id);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) {
        int e = errno;
        free(tmp);
        free(real);
        errno = e;
        return -1;
    }
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            int e = errno;
            close(fd);
            unlink(tmp);
            free(tmp);
            free(real);
            errno = e;
            return -1;
        }
        off += (size_t)n;
    }
    if (existed) fchmod(fd, mode);
    if (close(fd) < 0 || rename(tmp, target) < 0) {
        int e = errno;
        unlink(tmp);
        free(tmp);
        free(real);
        errno = e;
        return -1;
    }
    free(tmp);
    free(real);
    return 0;
}

int file_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}

int dir_exists(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

char *path_join(const char *a, const char *b)
{
    if (!a || !*a) return xstrdup(b);
    if (b && b[0] == '/') return xstrdup(b);
    size_t n = strlen(a);
    return xasprintf("%s%s%s", a, n && a[n - 1] == '/' ? "" : "/", b ? b : "");
}

char *path_resolve(const char *cwd, const char *p)
{
    char *full;
    if (!p || !*p) p = ".";
    if (p[0] == '~' && (p[1] == '/' || !p[1])) {
        const char *h = getenv("HOME");
        full = xasprintf("%s%s", h ? h : "", p + 1);
    } else if (p[0] == '/') {
        full = xstrdup(p);
    } else {
        full = path_join(cwd ? cwd : "/", p);
    }
    /* normalise lexically */
    strlist parts;
    sl_init(&parts);
    char *save = NULL;
    for (char *s = strtok_r(full, "/", &save); s; s = strtok_r(NULL, "/", &save)) {
        if (!strcmp(s, ".")) continue;
        if (!strcmp(s, "..")) {
            if (parts.n) free(parts.v[--parts.n]);
            continue;
        }
        sl_push(&parts, s);
    }
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < parts.n; i++) {
        sb_addc(&b, '/');
        sb_add(&b, parts.v[i]);
    }
    if (!b.len) sb_addc(&b, '/');
    sl_free(&parts);
    free(full);
    return sb_steal(&b);
}

char *path_relative(const char *base, const char *p)
{
    size_t n = strlen(base);
    while (n > 1 && base[n - 1] == '/') n--;
    if (!strncmp(p, base, n) && (p[n] == '/' || !p[n])) {
        const char *r = p + n;
        while (*r == '/') r++;
        return xstrdup(*r ? r : ".");
    }
    return xstrdup(p);
}

char *path_pretty(const char *cwd, const char *p)
{
    if (cwd) {
        size_t n = strlen(cwd);
        if (!strncmp(p, cwd, n) && p[n] == '/') return xstrdup(p + n + 1);
        if (!strcmp(p, cwd)) return xstrdup(".");
    }
    const char *h = getenv("HOME");
    if (h && *h) {
        size_t n = strlen(h);
        if (!strncmp(p, h, n) && (p[n] == '/' || !p[n])) return xasprintf("~%s", p + n);
    }
    return xstrdup(p);
}

const char *path_base(const char *p)
{
    const char *s = strrchr(p, '/');
    return s && s[1] ? s + 1 : p;
}

const char *data_dir(void)
{
    static char *d;
    if (d) return d;
    const char *x = getenv("XDG_DATA_HOME");
    const char *h = getenv("HOME");
    d = x && *x ? xasprintf("%s/nuclear-agent", x) : xasprintf("%s/.local/share/nuclear-agent", h ? h : "/tmp");
    mkdir_p(d);
    return d;
}

const char *config_dir(void)
{
    static char *d;
    if (d) return d;
    const char *x = getenv("XDG_CONFIG_HOME");
    const char *h = getenv("HOME");
    d = x && *x ? xasprintf("%s/nuclear-agent", x) : xasprintf("%s/.config/nuclear-agent", h ? h : "/tmp");
    return d;
}

int have_prog(const char *name)
{
    if (strchr(name, '/')) return access(name, X_OK) == 0;
    const char *path = getenv("PATH");
    if (!path) return 0;
    char *dup = xstrdup(path);
    int found = 0;
    for (char *save = NULL, *d = strtok_r(dup, ":", &save); d && !found; d = strtok_r(NULL, ":", &save)) {
        char *f = xasprintf("%s/%s", *d ? d : ".", name);
        found = access(f, X_OK) == 0;
        free(f);
    }
    free(dup);
    return found;
}

int is_binary(const char *data, size_t n)
{
    size_t lim = n < 8192 ? n : 8192, ctrl = 0;
    for (size_t i = 0; i < lim; i++) {
        unsigned char c = (unsigned char)data[i];
        if (!c) return 1;
        if (c < 0x20 && c != '\n' && c != '\r' && c != '\t' && c != '\f' && c != 0x1b) ctrl++;
    }
    return lim && ctrl * 10 > lim;
}

const char *image_mime(const unsigned char *d, size_t n)
{
    if (n >= 8 && !memcmp(d, "\x89PNG\r\n\x1a\n", 8)) return "image/png";
    if (n >= 3 && d[0] == 0xFF && d[1] == 0xD8 && d[2] == 0xFF) return "image/jpeg";
    if (n >= 6 && (!memcmp(d, "GIF87a", 6) || !memcmp(d, "GIF89a", 6))) return "image/gif";
    if (n >= 12 && !memcmp(d, "RIFF", 4) && !memcmp(d + 8, "WEBP", 4)) return "image/webp";
    return NULL;
}

static unsigned be16(const unsigned char *p) { return (unsigned)p[0] << 8 | p[1]; }
static unsigned be32(const unsigned char *p) { return (unsigned)p[0] << 24 | (unsigned)p[1] << 16 | (unsigned)p[2] << 8 | p[3]; }

int image_size(const unsigned char *d, size_t n, int *w, int *h)
{
    const char *m = image_mime(d, n);
    if (!m) return 0;
    if (!strcmp(m, "image/png") && n >= 24) {
        *w = (int)be32(d + 16);
        *h = (int)be32(d + 20);
        return 1;
    }
    if (!strcmp(m, "image/gif") && n >= 10) {
        *w = d[6] | d[7] << 8;
        *h = d[8] | d[9] << 8;
        return 1;
    }
    if (!strcmp(m, "image/jpeg")) {
        size_t i = 2;
        while (i + 9 < n) {
            if (d[i] != 0xFF) {
                i++;
                continue;
            }
            unsigned char mk = d[i + 1];
            if (mk >= 0xC0 && mk <= 0xCF && mk != 0xC4 && mk != 0xC8 && mk != 0xCC) {
                *h = (int)be16(d + i + 5);
                *w = (int)be16(d + i + 7);
                return 1;
            }
            if (mk == 0xD8 || mk == 0x01 || (mk >= 0xD0 && mk <= 0xD7)) {
                i += 2;
                continue;
            }
            i += 2 + be16(d + i + 2);
        }
        return 0;
    }
    if (!strcmp(m, "image/webp") && n >= 30) {
        if (!memcmp(d + 12, "VP8X", 4)) {
            *w = 1 + (d[24] | d[25] << 8 | d[26] << 16);
            *h = 1 + (d[27] | d[28] << 8 | d[29] << 16);
            return 1;
        }
        if (!memcmp(d + 12, "VP8 ", 4)) {
            *w = (d[26] | d[27] << 8) & 0x3fff;
            *h = (d[28] | d[29] << 8) & 0x3fff;
            return 1;
        }
        if (!memcmp(d + 12, "VP8L", 4) && n >= 25) {
            unsigned b = d[21] | d[22] << 8 | d[23] << 16 | (unsigned)d[24] << 24;
            *w = (int)(b & 0x3fff) + 1;
            *h = (int)((b >> 14) & 0x3fff) + 1;
            return 1;
        }
    }
    return 0;
}

/* match one segment list: pattern segments ps[0..np), path segments
 * xs[0..nx) where a "**" segment matches zero or more segments */
static int glob_segs(char **ps, int np, char **xs, int nx)
{
    if (np == 0) return nx == 0;
    if (!strcmp(ps[0], "**")) {
        for (int k = 0; k <= nx; k++)
            if (glob_segs(ps + 1, np - 1, xs + k, nx - k)) return 1;
        return 0;
    }
    if (nx == 0) return 0;
    /* braces: {a,b} expanded by trying each alternative */
    const char *ob = strchr(ps[0], '{');
    const char *cb = ob ? strchr(ob, '}') : NULL;
    if (ob && cb) {
        char *alts = xstrndup(ob + 1, (size_t)(cb - ob - 1));
        int ok = 0;
        for (char *save = NULL, *a = strtok_r(alts, ",", &save); a && !ok; a = strtok_r(NULL, ",", &save)) {
            char *seg = xasprintf("%.*s%s%s", (int)(ob - ps[0]), ps[0], a, cb + 1);
            char *keep = ps[0];
            ps[0] = seg;
            ok = glob_segs(ps, np, xs, nx);
            ps[0] = keep;
            free(seg);
        }
        free(alts);
        return ok;
    }
    if (fnmatch(ps[0], xs[0], FNM_PERIOD) != 0) return 0;
    return glob_segs(ps + 1, np - 1, xs + 1, nx - 1);
}

static int split_segs(char *s, char **out, int max)
{
    int n = 0;
    for (char *save = NULL, *t = strtok_r(s, "/", &save); t && n < max; t = strtok_r(NULL, "/", &save))
        out[n++] = t;
    return n;
}

static int glob_match1(const char *pat, const char *path);

int glob_match(const char *pat, const char *path)
{
    /* an alternative with a / spans segments: expand it first */
    const char *ob = strchr(pat, '{'), *cb = NULL;
    int depth = 0;
    for (const char *p = ob; p && *p && !cb; p++) {
        if (*p == '{') depth++;
        else if (*p == '}' && --depth == 0) cb = p;
    }
    if (!cb || !memchr(ob, '/', (size_t)(cb - ob))) return glob_match1(pat, path);
    const char *s = ob + 1;
    depth = 0;
    for (const char *p = s; p <= cb; p++) {
        if (*p == '{') depth++;
        else if (*p == '}' && p < cb) depth--;
        else if ((*p == ',' && !depth) || p == cb) {
            char *one = xasprintf("%.*s%.*s%s", (int)(ob - pat), pat, (int)(p - s), s, cb + 1);
            int ok = glob_match(one, path);
            free(one);
            if (ok) return 1;
            s = p + 1;
        }
    }
    return 0;
}

static int glob_match1(const char *pat, const char *path)
{
    if (!strchr(pat, '/') && strncmp(pat, "**", 2)) {
        /* base name only: "*.c", "{a,b}.h" */
        char *pp = xstrdup(pat), *xx = xstrdup(path_base(path));
        char *ps[1] = {pp}, *xs[1] = {xx};
        int r = glob_segs(ps, 1, xs, 1);
        free(pp);
        free(xx);
        return r;
    }
    char *pp = xstrdup(pat), *xx = xstrdup(path);
    char *ps[128], *xs[256];
    int np = split_segs(pp, ps, 128), nx = split_segs(xx, xs, 256);
    int r = glob_segs(ps, np, xs, nx);
    free(pp);
    free(xx);
    return r;
}

int path_ignored_dir(const char *name)
{
    static const char *const skip[] = {".git", ".hg", ".svn", "node_modules", "__pycache__",
                                       ".cache", ".venv", "venv", ".mypy_cache", ".pytest_cache",
                                       ".tox", ".idea", ".crush", ".nuclear-agent", "target",
                                       ".next", "dist-newstyle", ".gradle", ".cargo"};
    for (size_t i = 0; i < ARRAY_LEN(skip); i++)
        if (!strcmp(name, skip[i])) return 1;
    return 0;
}

/* ---- encoding ---------------------------------------------------------- */

static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

char *base64_encode(const unsigned char *d, size_t n)
{
    char *o = xmalloc((n + 2) / 3 * 4 + 1), *p = o;
    size_t i = 0;
    for (; i + 2 < n; i += 3) {
        unsigned v = (unsigned)d[i] << 16 | (unsigned)d[i + 1] << 8 | d[i + 2];
        *p++ = b64[v >> 18];
        *p++ = b64[(v >> 12) & 63];
        *p++ = b64[(v >> 6) & 63];
        *p++ = b64[v & 63];
    }
    if (i < n) {
        unsigned v = (unsigned)d[i] << 16 | (i + 1 < n ? (unsigned)d[i + 1] << 8 : 0);
        *p++ = b64[v >> 18];
        *p++ = b64[(v >> 12) & 63];
        *p++ = i + 1 < n ? b64[(v >> 6) & 63] : '=';
        *p++ = '=';
    }
    *p = 0;
    return o;
}

unsigned char *base64_decode(const char *s, size_t *n)
{
    size_t len = strlen(s);
    unsigned char *o = xmalloc(len / 4 * 3 + 3);
    size_t k = 0;
    unsigned v = 0;
    int bits = 0;
    for (const char *p = s; *p; p++) {
        if (*p == '=' || isspace((unsigned char)*p)) continue;
        const char *q = strchr(b64, *p);
        int c;
        if (q && *p) c = (int)(q - b64);
        else if (*p == '-') c = 62;
        else if (*p == '_') c = 63;
        else {
            free(o);
            return NULL;
        }
        v = v << 6 | (unsigned)c;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            o[k++] = (unsigned char)(v >> bits);
        }
    }
    if (n) *n = k;
    return o;
}

char *url_encode(const char *s)
{
    strbuf b;
    sb_init(&b);
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (isalnum(*p) || strchr("-_.~", *p)) sb_addc(&b, (char)*p);
        else sb_printf(&b, "%%%02X", *p);
    }
    return sb_steal(&b);
}

char *rand_id(const char *prefix)
{
    static unsigned long long state;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if (!state) {
        state = (unsigned long long)wall_ms() ^ ((unsigned long long)getpid() << 32);
        int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            if (read(fd, &state, sizeof(state)) < 0) state ^= 0x9E3779B97F4A7C15ULL;
            close(fd);
        }
    }
    state = state * 6364136223846793005ULL + 1442695040888963407ULL;
    unsigned long long v = state;
    pthread_mutex_unlock(&mu);
    return xasprintf("%s%012llx", prefix ? prefix : "", v >> 16);
}

/* ---- JSON -------------------------------------------------------------- */

json_object *jget(json_object *o, const char *key)
{
    json_object *v = NULL;
    if (!o || !json_object_is_type(o, json_type_object)) return NULL;
    if (!json_object_object_get_ex(o, key, &v)) return NULL;
    return v;
}

const char *jstr(json_object *o, const char *key)
{
    json_object *v = jget(o, key);
    return v && json_object_is_type(v, json_type_string) ? json_object_get_string(v) : NULL;
}

const char *jstr_any(json_object *o, const char *const *keys)
{
    for (int i = 0; keys[i]; i++) {
        const char *s = jstr(o, keys[i]);
        if (s) return s;
    }
    return NULL;
}

long long jint(json_object *o, const char *key, long long def)
{
    json_object *v = jget(o, key);
    if (!v) return def;
    if (json_object_is_type(v, json_type_int)) return json_object_get_int64(v);
    if (json_object_is_type(v, json_type_double)) return (long long)json_object_get_double(v);
    if (json_object_is_type(v, json_type_string)) {
        const char *s = json_object_get_string(v);
        char *end;
        long long r = strtoll(s, &end, 10);
        if (end != s) return r;
    }
    return def;
}

int jbool(json_object *o, const char *key, int def)
{
    json_object *v = jget(o, key);
    if (!v) return def;
    if (json_object_is_type(v, json_type_boolean)) return json_object_get_boolean(v);
    if (json_object_is_type(v, json_type_int)) return json_object_get_int64(v) != 0;
    if (json_object_is_type(v, json_type_string)) {
        const char *s = json_object_get_string(v);
        if (str_ieq(s, "true") || str_ieq(s, "yes") || !strcmp(s, "1")) return 1;
        if (str_ieq(s, "false") || str_ieq(s, "no") || !strcmp(s, "0") || !*s) return 0;
    }
    return def;
}

json_object *jparse(const char *s, char **err)
{
    json_tokener *tok = json_tokener_new_ex(200);
    /* with the NUL: a bare number at the end is complete */
    json_object *o = json_tokener_parse_ex(tok, s, (int)strlen(s) + 1);
    enum json_tokener_error e = json_tokener_get_error(tok);
    if (o && e == json_tokener_success) {
        /* trailing garbage after the value? */
        size_t off = json_tokener_get_parse_end(tok);
        const char *rest = off <= strlen(s) ? s + off : "";
        while (*rest && isspace((unsigned char)*rest)) rest++;
        if (*rest) {
            json_object_put(o);
            o = NULL;
            if (err) *err = xasprintf("unexpected text after the JSON value at offset %zu", off);
        }
    } else {
        if (o) json_object_put(o);
        o = NULL;
        if (err)
            *err = xasprintf("%s", e == json_tokener_continue ? "the JSON ends too early"
                                                              : json_tokener_error_desc(e));
    }
    json_tokener_free(tok);
    return o;
}

json_object *jparse_lenient(const char *s)
{
    if (!s) return NULL;
    while (*s && isspace((unsigned char)*s)) s++;
    if (!*s) return json_object_new_object();
    json_object *o = jparse(s, NULL);
    if (o) return o;
    char *t = xstrdup(s);
    /* code fences */
    if (str_starts(t, "```")) {
        char *nl = strchr(t, '\n');
        if (nl) memmove(t, nl + 1, strlen(nl + 1) + 1);
        char *f = strstr(t, "```");
        if (f) *f = 0;
    }
    /* the first complete value, ignoring what follows */
    char *start = strchr(t, '{');
    if (start) {
        json_tokener *tok = json_tokener_new_ex(200);
        o = json_tokener_parse_ex(tok, start, (int)strlen(start));
        if (json_tokener_get_error(tok) != json_tokener_success) {
            if (o) json_object_put(o);
            o = NULL;
        }
        json_tokener_free(tok);
        if (!o) {
            /* truncated: close open strings, arrays and objects */
            strbuf b;
            sb_init(&b);
            sb_add(&b, start);
            char stack[256];
            int sp = 0, in_str = 0, esc = 0;
            for (const char *p = start; *p; p++) {
                if (in_str) {
                    if (esc) esc = 0;
                    else if (*p == '\\') esc = 1;
                    else if (*p == '"') in_str = 0;
                    continue;
                }
                if (*p == '"') in_str = 1;
                else if ((*p == '{' || *p == '[') && sp < 255) stack[sp++] = *p;
                else if ((*p == '}' || *p == ']') && sp) sp--;
            }
            /* only brackets are closed: a string cut in the middle is lost
             * text (half a file for write), never a value */
            if (!in_str) {
                while (sp) sb_addc(&b, stack[--sp] == '{' ? '}' : ']');
                o = jparse(b.s, NULL);
            }
            sb_free(&b);
        }
    }
    free(t);
    if (o && !json_object_is_type(o, json_type_object)) {
        json_object_put(o);
        o = NULL;
    }
    return o;
}

const char *jtext(json_object *o)
{
    return json_object_to_json_string_ext(o, JSON_C_TO_STRING_PLAIN | JSON_C_TO_STRING_NOSLASHESCAPE);
}

/* ---- child processes --------------------------------------------------- */

int proc_run(const char *const argv[], const char *cwd, const char *input, int timeout_ms,
             size_t max_out, volatile int *cancel,
             void (*on_out)(void *ud, const char *s, size_t n), void *ud, proc_result *r)
{
    return proc_run_ex(argv, cwd, input, timeout_ms, max_out, cancel, NULL, on_out, ud, r);
}

int proc_run_ex(const char *const argv[], const char *cwd, const char *input, int timeout_ms,
                size_t max_out, volatile int *cancel, volatile int *detach,
                void (*on_out)(void *ud, const char *s, size_t n), void *ud, proc_result *r)
{
    return proc_run_setup(argv, cwd, input, timeout_ms, max_out, cancel, detach, on_out, ud, NULL, NULL, r);
}

#define SETUP_FAILED 0x40000000 /* in the errno the child reports: from setup */

int proc_run_setup(const char *const argv[], const char *cwd, const char *input, int timeout_ms,
                   size_t max_out, volatile int *cancel, volatile int *detach,
                   void (*on_out)(void *ud, const char *s, size_t n), void *ud,
                   int (*setup)(const void *), const void *setup_ud, proc_result *r)
{
    memset(r, 0, sizeof(*r));
    r->fd = -1;
    int out[2], in[2] = {-1, -1};
    if (pipe2(out, O_CLOEXEC) < 0) {
        r->out = xasprintf("pipe: %s", strerror(errno));
        return -1;
    }
    if (input && pipe2(in, O_CLOEXEC) < 0) {
        close(out[0]);
        close(out[1]);
        r->out = xasprintf("pipe: %s", strerror(errno));
        return -1;
    }
    int errp[2];
    if (pipe2(errp, O_CLOEXEC) < 0) {
        close(out[0]);
        close(out[1]);
        if (input) {
            close(in[0]);
            close(in[1]);
        }
        r->out = xasprintf("pipe: %s", strerror(errno));
        return -1;
    }
    pid_t pid = fork();
    if (pid < 0) {
        r->out = xasprintf("fork: %s", strerror(errno));
        close(out[0]);
        close(out[1]);
        close(errp[0]);
        close(errp[1]);
        if (input) {
            close(in[0]);
            close(in[1]);
        }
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
        if (input) dup2(in[0], 0);
        else {
            int dn = open("/dev/null", O_RDONLY);
            if (dn >= 0) dup2(dn, 0);
        }
        dup2(out[1], 1);
        dup2(out[1], 2);
        if (setup) {
            int e = setup(setup_ud);
            if (e) {
                e |= SETUP_FAILED;
                if (write(errp[1], &e, sizeof(e)) < 0) _exit(127);
                _exit(127);
            }
        }
        if (cwd && chdir(cwd) < 0) {
            int e = errno;
            if (write(errp[1], &e, sizeof(e)) < 0) _exit(127);
            _exit(127);
        }
        execvp(argv[0], (char *const *)argv);
        int e = errno;
        if (write(errp[1], &e, sizeof(e)) < 0) _exit(127);
        _exit(127);
    }
    setpgid(pid, pid);
    close(out[1]);
    close(errp[1]);
    if (input) close(in[0]);
    int e = 0;
    ssize_t en = read(errp[0], &e, sizeof(e));
    close(errp[0]);
    if (en == (ssize_t)sizeof(e)) {
        waitpid(pid, NULL, 0);
        close(out[0]);
        if (input) close(in[1]);
        if (e & SETUP_FAILED) r->out = xasprintf("cannot set up the sandbox for %s: %s", argv[0], strerror(e & ~SETUP_FAILED));
        else r->out = xasprintf("cannot run %s: %s", argv[0], strerror(e));
        return -1;
    }
    strbuf b;
    sb_init(&b);
    size_t in_off = 0, in_len = input ? strlen(input) : 0;
    if (input) fcntl(in[1], F_SETFL, O_NONBLOCK);
    if (input && !in_len) {
        close(in[1]);
        input = NULL;
    }
    long long start = now_ms();
    int killed = 0, eof = 0, reaped = 0, st = 0;
    long long kill_t = 0, end_t = 0;
    for (;;) {
        /* its end is looked for here, where timeout, cancel and detach work:
         * it may close its output and run on ("exec >/dev/null"), or end
         * while a child it left behind ("server &") keeps the pipe open */
        if (!reaped) {
            pid_t w = waitpid(pid, &st, WNOHANG);
            if (w == pid || (w < 0 && errno != EINTR)) {
                reaped = 1;
                end_t = now_ms();
            }
        }
        if (reaped && eof) break;
        if (reaped && now_ms() - end_t > (killed ? 2000 : 300)) { /* what it wrote has arrived */
            r->left = 1;
            break;
        }
        struct pollfd pf[2] = {{eof ? -1 : out[0], POLLIN, 0}, {input ? in[1] : -1, POLLOUT, 0}};
        int pr = poll(pf, 2, eof || reaped ? 20 : 100);
        if (pr < 0 && errno != EINTR) break;
        if (pf[1].revents & (POLLOUT | POLLERR | POLLHUP)) {
            ssize_t n = write(in[1], input + in_off, in_len - in_off);
            if (n > 0) in_off += (size_t)n;
            if (n < 0 && errno != EAGAIN) in_off = in_len;
            if (in_off >= in_len) {
                close(in[1]);
                input = NULL;
            }
        }
        if (pf[0].revents & (POLLIN | POLLHUP | POLLERR)) {
            char buf[16384];
            ssize_t n = read(out[0], buf, sizeof(buf));
            if (n == 0) {
                eof = 1;
                continue;
            }
            if (n > 0) {
                if (on_out) on_out(ud, buf, (size_t)n);
                if (!max_out || b.len < max_out) {
                    size_t take = (size_t)n;
                    if (max_out && b.len + take > max_out) {
                        take = max_out - b.len;
                        r->truncated = 1;
                    }
                    sb_addn(&b, buf, take);
                } else {
                    r->truncated = 1;
                }
            }
        }
        if (!killed && !reaped && detach && *detach) {
            /* handed over running: no wait, the group lives on */
            if (input) close(in[1]);
            r->detached = 1;
            r->pid = pid;
            r->fd = out[0];
            char *clean = u8_sanitize(b.s ? b.s : "", b.len);
            sb_free(&b);
            r->out = clean;
            r->len = strlen(clean);
            return 0;
        }
        if (!killed && !reaped && cancel && *cancel) {
            r->cancelled = 1;
            kill(-pid, SIGTERM);
            killed = 1;
            start = now_ms() - (timeout_ms > 0 ? timeout_ms : 0);
        } else if (!killed && !reaped && timeout_ms > 0 && now_ms() - start > timeout_ms) {
            r->timed_out = 1;
            kill(-pid, SIGTERM);
            killed = 1;
            start = now_ms();
        } else if (killed == 1 && now_ms() - start > 2000) {
            kill(-pid, SIGKILL);
            killed = 2;
            kill_t = now_ms();
        } else if (killed == 2 && now_ms() - kill_t > 1000) {
            /* the group is dead, but a process that left it (setsid, a
             * daemon) still holds the pipe: stop waiting for its EOF, or a
             * timeout or C-g would wait for that process to end */
            break;
        }
    }
    if (input) close(in[1]);
    close(out[0]);
    while (!reaped && waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    /* children that are left in the group (a background job of a shell
     * command) would keep running: end them */
    kill(-pid, SIGKILL);
    r->status = WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : 1;
    char *clean = u8_sanitize(b.s ? b.s : "", b.len);
    sb_free(&b);
    r->out = clean;
    r->len = strlen(clean);
    return 0;
}

int fd_write_all(int fd, const char *p, size_t n, int stall_ms, int (*stop)(void *), void *ud, size_t *done)
{
    size_t off = 0;
    long long last = now_ms();
    int e = 0;
    while (off < n && !e) {
        ssize_t w = write(fd, p + off, n - off);
        if (w > 0) {
            off += (size_t)w;
            last = now_ms();
        } else if (w < 0 && errno == EINTR) {
            continue;
        } else if (w < 0 && errno != EAGAIN) {
            e = errno;
        } else if (stop && stop(ud)) {
            e = ECANCELED;
        } else if (now_ms() - last > stall_ms) {
            e = ETIMEDOUT;
        } else {
            struct pollfd pf = {fd, POLLOUT, 0};
            poll(&pf, 1, 100);
        }
    }
    if (done) *done = off;
    errno = e;
    return e ? -1 : 0;
}

void proc_detach_tty(void)
{
    if (setsid() >= 0) return;
    /* the parent made it a group leader first: setsid is refused, so leave
     * the terminal by hand */
    setpgid(0, 0);
    int t = open("/dev/tty", O_RDWR | O_NOCTTY | O_CLOEXEC);
    if (t >= 0) {
        ioctl(t, TIOCNOTTY);
        close(t);
    }
}

void proc_result_free(proc_result *r)
{
    free(r->out);
    r->out = NULL;
    r->len = 0;
}

/* ---- log --------------------------------------------------------------- */

void logmsg(const char *fmt, ...)
{
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    static char *path;
    pthread_mutex_lock(&mu);
    if (!path) {
        const char *e = getenv("NA_LOG");
        if (e && *e) path = xstrdup(e);
        else {
            const char *x = getenv("XDG_STATE_HOME");
            const char *h = getenv("HOME");
            char *dir = x && *x ? xasprintf("%s/nuclear-agent", x)
                                : xasprintf("%s/.local/state/nuclear-agent", h ? h : "/tmp");
            mkdir_p(dir);
            path = xasprintf("%s/nuclear-agent.log", dir);
            free(dir);
        }
    }
    FILE *f = fopen(path, "a");
    if (f) {
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        char ts[32];
        strftime(ts, sizeof(ts), "%F %T", &tm);
        fprintf(f, "%s ", ts);
        va_list ap;
        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        fputc('\n', f);
        fclose(f);
    }
    pthread_mutex_unlock(&mu);
}
