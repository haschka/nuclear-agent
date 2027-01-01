/* util.h - small helpers: memory, strings, UTF-8, files, paths, JSON,
 * child processes */
#ifndef NA_UTIL_H
#define NA_UTIL_H

#include <stddef.h>
#include <json-c/json.h>

#define ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))
#define NA_MIN(a, b) ((a) < (b) ? (a) : (b))
#define NA_MAX(a, b) ((a) > (b) ? (a) : (b))

#ifndef NA_VERSION
#define NA_VERSION "0.1.0"
#endif

/* ---- memory: these abort on failure, callers never check for NULL ---- */
void *xmalloc(size_t n);
void *xcalloc(size_t n, size_t m);
void *xrealloc(void *p, size_t n);
char *xstrdup(const char *s);            /* NULL gives "" */
char *xstrndup(const char *s, size_t n);
char *xasprintf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* ---- growable string --------------------------------------------------- */
typedef struct {
    char *s;
    size_t len, cap;
} strbuf;
void sb_init(strbuf *b);
void sb_addn(strbuf *b, const char *s, size_t n);
void sb_add(strbuf *b, const char *s);
void sb_addc(strbuf *b, char c);
void sb_printf(strbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_clear(strbuf *b);
void sb_free(strbuf *b);
char *sb_steal(strbuf *b); /* never NULL */
const char *sb_str(const strbuf *b); /* never NULL */

/* ---- string list ------------------------------------------------------- */
typedef struct {
    char **v;
    size_t n, cap;
} strlist;
void sl_init(strlist *l);
void sl_push(strlist *l, const char *s); /* copies s */
void sl_push_own(strlist *l, char *s);   /* takes s */
int sl_has(const strlist *l, const char *s);
void sl_free(strlist *l);
void sl_sort(strlist *l);

/* ---- strings ----------------------------------------------------------- */
int str_empty(const char *s);
int str_ieq(const char *a, const char *b);
int str_starts(const char *s, const char *prefix);
int str_ends(const char *s, const char *suffix);
char *str_trim(char *s); /* in place, returns s */
/* count occurrences of needle (non-overlapping) */
size_t str_count(const char *hay, const char *needle);
/* keep the head and the tail of s if it is longer than max bytes, with a
 * note about how much was left out in the middle (cut at line ends when
 * possible, never inside a UTF-8 character) */
char *str_truncate_middle(const char *s, size_t max);
/* number of lines (a final line without newline counts) */
int str_lines(const char *s);
long long now_ms(void);      /* monotonic */
long long wall_ms(void);     /* since the epoch */
/* human readable size: "31 kB" */
void fmt_size(char *buf, size_t n, long long bytes);
/* "1.2k", "34k", "1.1M" */
void fmt_count(char *buf, size_t n, long long v);

/* ---- UTF-8 ------------------------------------------------------------- */
int u8_width(const char *s);
int u8_width_n(const char *s, size_t n);
/* bytes of s that fit in w columns; *used receives the columns */
size_t u8_fit(const char *s, int w, int *used);
/* byte length of the last character of s[0..len) */
size_t u8_prev_len(const char *s, size_t len);
/* byte length of the character at s (>= 1 unless *s == 0) */
size_t u8_len(const char *s);
/* a copy of s[0..n) that is valid UTF-8 (bad bytes become U+FFFD) with
 * NUL bytes and other control characters except \n \t removed */
char *u8_sanitize(const char *s, size_t n);
/* break text into lines of at most w columns, at spaces when possible;
 * hard newlines are kept */
void wrap_text(const char *text, int w, strlist *out);

/* ---- files and paths --------------------------------------------------- */
/* whole file, NUL terminated; NULL with errno set on failure */
char *file_read(const char *path, size_t *len);
/* the same for regular files only, EFBIG when larger than max bytes (0: as
 * file_read) */
char *file_read_max(const char *path, size_t *len, size_t max);
/* write atomically (temporary file + rename), creating parent
 * directories, keeping the mode of an existing file; 0 or -1 (errno) */
int file_write(const char *path, const char *data, size_t len);
int mkdir_p(const char *dir);
int file_exists(const char *path);
int dir_exists(const char *path);
char *path_join(const char *a, const char *b);
/* absolute, normalised path ("." and ".." resolved lexically, ~ expanded)
 * of p relative to cwd */
char *path_resolve(const char *cwd, const char *p);
/* p relative to base if it is inside base, else a copy of p */
char *path_relative(const char *base, const char *p);
/* shorten for display: inside cwd relative, inside $HOME "~/..." */
char *path_pretty(const char *cwd, const char *p);
const char *path_base(const char *p);
/* the directory of the data files (~/.local/share/nuclear-agent), created */
const char *data_dir(void);
const char *config_dir(void); /* ~/.config/nuclear-agent (not created) */
int have_prog(const char *name);
/* a probably binary buffer (NUL bytes or many control characters) */
int is_binary(const char *data, size_t n);
/* image MIME type from the magic bytes, NULL if not an image we send */
const char *image_mime(const unsigned char *d, size_t n);
/* image dimensions from PNG/JPEG/GIF/WebP headers; 0 on failure */
int image_size(const unsigned char *d, size_t n, int *w, int *h);
/* glob: * ? [...] within a path segment, ** across segments; a pattern
 * without '/' matches the base name */
int glob_match(const char *pat, const char *path);
/* names that a directory walk skips (.git, node_modules, ...) */
int path_ignored_dir(const char *name);

/* ---- encoding ---------------------------------------------------------- */
char *base64_encode(const unsigned char *d, size_t n);
unsigned char *base64_decode(const char *s, size_t *n); /* NULL if invalid */
char *url_encode(const char *s);
/* a random id like "call_3f9a1c..." */
char *rand_id(const char *prefix);

/* ---- JSON (json-c) ----------------------------------------------------- */
json_object *jget(json_object *o, const char *key);
/* string member, NULL if missing or not a string (numbers are not
 * converted) */
const char *jstr(json_object *o, const char *key);
/* like jstr, but the first of several alternative keys that is present
 * (small models invent parameter names: "path", "file_path", "filepath") */
const char *jstr_any(json_object *o, const char *const *keys);
/* integer member; accepts numbers and numeric strings, def otherwise */
long long jint(json_object *o, const char *key, long long def);
/* boolean member; accepts true/false, 0/1, "true"/"yes"/"1"... */
int jbool(json_object *o, const char *key, int def);
/* parse JSON, NULL on error (error text in *err if given, malloc'd) */
json_object *jparse(const char *s, char **err);
/* parse the arguments of a tool call, repairing common mistakes of small
 * models (code fences, trailing text, a truncated object); NULL if it
 * cannot be read */
json_object *jparse_lenient(const char *s);
const char *jtext(json_object *o); /* compact serialisation, owned by o */

/* ---- child processes --------------------------------------------------- */
typedef struct {
    int status;    /* exit status, 128+signal if killed */
    int timed_out; /* killed after the timeout */
    int cancelled; /* killed because *cancel became set */
    int truncated; /* more output than max_out (the rest was discarded) */
    char *out;     /* stdout and stderr interleaved, NUL terminated */
    size_t len;
    /* proc_run_ex only: the child was left running when *detach became set;
     * the caller owns pid (to wait for) and fd (the rest of its output) */
    int detached;
    int pid;
    int fd;
    int left;       /* it ended, but processes it started held its output: they were ended */
} proc_result;
/* run argv (searched in PATH) in cwd with input on stdin (NULL: /dev/null),
 * in its own process group; kills the group on timeout (ms, 0 = none) or
 * when *cancel becomes non-zero. on_out (if set) sees output as it
 * arrives. Returns 0 if it ran, -1 if it could not be started (r->out
 * holds the reason). */
int proc_run(const char *const argv[], const char *cwd, const char *input, int timeout_ms,
             size_t max_out, volatile int *cancel,
             void (*on_out)(void *ud, const char *s, size_t n), void *ud, proc_result *r);
/* proc_run, and when *detach (if set) becomes non-zero the child is left
 * running and handed over in r (detached, pid, fd); r->out holds the output
 * so far */
int proc_run_ex(const char *const argv[], const char *cwd, const char *input, int timeout_ms,
                size_t max_out, volatile int *cancel, volatile int *detach,
                void (*on_out)(void *ud, const char *s, size_t n), void *ud, proc_result *r);
/* proc_run_ex with setup(ud) called in the child before it changes to
 * cwd and runs argv (system calls only: the child of a threaded
 * program); setup returns 0 or an errno, which fails the start */
int proc_run_setup(const char *const argv[], const char *cwd, const char *input, int timeout_ms,
                   size_t max_out, volatile int *cancel, volatile int *detach,
                   void (*on_out)(void *ud, const char *s, size_t n), void *ud,
                   int (*setup)(const void *), const void *setup_ud, proc_result *r);
void proc_result_free(proc_result *r);
/* write all of p to the O_NONBLOCK descriptor fd: a program that does not
 * read its input must not block us for ever. Fails (errno) after stall_ms
 * without progress (ETIMEDOUT) or when stop says so (ECANCELED); *done:
 * the bytes written */
int fd_write_all(int fd, const char *p, size_t n, int stall_ms, int (*stop)(void *), void *ud, size_t *done);
/* in a forked child: its own session and process group, without the
 * controlling terminal (so that /dev/tty cannot be opened and nothing can
 * push keys into the user's terminal with TIOCSTI). System calls only. */
void proc_detach_tty(void);

/* ---- log --------------------------------------------------------------- */
/* append to ~/.local/state/nuclear-agent/nuclear-agent.log (or $NA_LOG) */
void logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
