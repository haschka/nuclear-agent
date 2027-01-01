/* render.c - text laid out into styled screen lines: Markdown (with code
 * highlighting and tables), plain text, code, diffs
 *
 * Everything here works on "flat" text: bytes with a colour slot and
 * effects per byte. Inline Markdown is parsed into flat text, which is then
 * wrapped into lines of spans. Block containers (lists, quotes) render
 * their content into temporary lines at a smaller width and put their
 * prefix (bullet, quote bar) in front of each line. */
#define _GNU_SOURCE
#include "render.h"
#include "ui.h"
#include "util.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

/* ======================================================================
 * lines
 * ====================================================================== */

void rl_init(rlines_t *r)
{
    r->v = NULL;
    r->n = r->cap = 0;
}

static void line_free(rline_t *l)
{
    free(l->text);
    free(l->sp);
}

void rl_clear(rlines_t *r)
{
    for (int i = 0; i < r->n; i++) line_free(&r->v[i]);
    r->n = 0;
}

void rl_free(rlines_t *r)
{
    rl_clear(r);
    free(r->v);
    rl_init(r);
}

rline_t *rl_add(rlines_t *r, int bg)
{
    if (r->n == r->cap) {
        r->cap = r->cap ? r->cap * 2 : 16;
        r->v = xrealloc(r->v, (size_t)r->cap * sizeof(rline_t));
    }
    rline_t *l = &r->v[r->n++];
    memset(l, 0, sizeof(*l));
    l->text = xstrdup("");
    l->bg = bg;
    return l;
}

static void span_push(rline_t *l, size_t off, size_t len, int slot, int fx)
{
    if (l->nsp) {
        span_t *last = &l->sp[l->nsp - 1];
        if (last->slot == slot && last->fx == fx && last->off + last->len == off) {
            last->len += len;
            return;
        }
    }
    if (l->nsp == l->capsp) {
        l->capsp = l->capsp ? l->capsp * 2 : 4;
        l->sp = xrealloc(l->sp, (size_t)l->capsp * sizeof(span_t));
    }
    l->sp[l->nsp++] = (span_t){off, len, (short)slot, (short)fx};
}

void rl_span(rline_t *l, const char *s, size_t n, int slot, int fx)
{
    if (!n) return;
    size_t old = strlen(l->text);
    l->text = xrealloc(l->text, old + n + 1);
    memcpy(l->text + old, s, n);
    l->text[old + n] = 0;
    span_push(l, old, n, slot, fx);
}

void rl_spans(rline_t *l, const char *s, int slot, int fx) { rl_span(l, s, strlen(s), slot, fx); }

int rl_width(const rline_t *l) { return u8_width(l->text); }

void rl_append(rlines_t *dst, rlines_t *src)
{
    for (int i = 0; i < src->n; i++) {
        if (dst->n == dst->cap) {
            dst->cap = dst->cap ? dst->cap * 2 : 16;
            while (dst->cap < dst->n + 1) dst->cap *= 2;
            dst->v = xrealloc(dst->v, (size_t)dst->cap * sizeof(rline_t));
        }
        dst->v[dst->n++] = src->v[i];
    }
    free(src->v);
    rl_init(src);
}

/* append the text and spans of src to dst */
static void rl_cat(rline_t *dst, const rline_t *src)
{
    size_t old = strlen(dst->text), n = strlen(src->text);
    if (!n) return;
    dst->text = xrealloc(dst->text, old + n + 1);
    memcpy(dst->text + old, src->text, n + 1);
    size_t covered = 0;
    for (int i = 0; i < src->nsp; i++) {
        const span_t *s = &src->sp[i];
        if (s->off > covered) span_push(dst, old + covered, s->off - covered, C_NORMAL, 0);
        span_push(dst, old + s->off, s->len, s->slot, s->fx);
        covered = s->off + s->len;
    }
    if (covered < n) span_push(dst, old + covered, n - covered, C_NORMAL, 0);
}

/* a line of n spaces in a slot */
static void rl_pad(rline_t *l, int n, int slot)
{
    static const char sp[] = "                                                                ";
    while (n > 0) {
        int k = n > 64 ? 64 : n;
        rl_span(l, sp, (size_t)k, slot, 0);
        n -= k;
    }
}

/* ======================================================================
 * flat text: bytes with a style each
 * ====================================================================== */

typedef struct {
    char *s;
    short *slot;
    short *fx;
    size_t n, cap;
} flat_t;

static void fl_init(flat_t *f) { memset(f, 0, sizeof(*f)); }

static void fl_free(flat_t *f)
{
    free(f->s);
    free(f->slot);
    free(f->fx);
    fl_init(f);
}

static void fl_add(flat_t *f, const char *s, size_t n, int slot, int fx)
{
    if (f->n + n + 1 > f->cap) {
        size_t c = f->cap ? f->cap : 64;
        while (c < f->n + n + 1) c *= 2;
        f->s = xrealloc(f->s, c);
        f->slot = xrealloc(f->slot, c * sizeof(short));
        f->fx = xrealloc(f->fx, c * sizeof(short));
        f->cap = c;
    }
    memcpy(f->s + f->n, s, n);
    for (size_t i = 0; i < n; i++) {
        f->slot[f->n + i] = (short)slot;
        f->fx[f->n + i] = (short)fx;
    }
    f->n += n;
    f->s[f->n] = 0;
}

/* one character at s (bounded by e): its byte length and display width */
static size_t ch_len(const char *s, const char *e)
{
    if ((unsigned char)*s < 0x80) return 1;
    size_t l = u8_len(s);
    if (!l) l = 1;
    if (s + l > e) l = (size_t)(e - s);
    return l ? l : 1;
}

static int ch_width(const char *s, size_t l)
{
    unsigned char c = (unsigned char)*s;
    if (c < 0x80) return c >= 0x20 && c != 0x7f;
    return u8_width_n(s, l);
}

/* one output line from f->s[a..b) */
static void fl_line(rlines_t *out, const flat_t *f, size_t a, size_t b, int bg, int cont)
{
    rline_t *l = rl_add(out, bg);
    l->cont = cont;
    size_t i = a;
    while (i < b) {
        size_t j = i + 1;
        while (j < b && f->slot[j] == f->slot[i] && f->fx[j] == f->fx[i]) j++;
        rl_span(l, f->s + i, j - i, f->slot[i], f->fx[i]);
        i = j;
    }
}

/* wrap flat text at width: soft breaks at spaces (leading spaces of
 * wrapped lines dropped), hard breaks elsewhere; '\n' always breaks */
static void fl_wrap(const flat_t *f, int width, int bg, int soft, rlines_t *out)
{
    if (width < 1) width = 1;
    const char *s = f->s, *e = f->s + f->n;
    size_t pos = 0, n = f->n;
    int cont = 0;
    while (pos < n) {
        size_t i = pos, last_sp = (size_t)-1, end;
        int w = 0;
        for (;;) {
            if (i >= n || s[i] == '\n') {
                end = i;
                break;
            }
            size_t cl = ch_len(s + i, e);
            int cw = ch_width(s + i, cl);
            if (cw > width) {
                /* a character wider than the whole line: leave it out */
                if (i == pos) {
                    pos += cl;
                    i = pos;
                    continue;
                }
                end = i;
                break;
            }
            if (w + cw > width) {
                if (soft && last_sp != (size_t)-1 && last_sp > pos) end = last_sp;
                else end = i;
                break;
            }
            if (s[i] == ' ') last_sp = i;
            w += cw;
            i += cl;
        }
        if (end == pos && end < n && s[end] != '\n') {
            /* nothing fit (only possible after dropping a wide character) */
            end = pos + ch_len(s + pos, e);
        }
        /* trailing spaces at a soft break are not shown */
        size_t vis = end;
        if (soft && end < n && s[end] != '\n')
            while (vis > pos && s[vis - 1] == ' ') vis--;
        fl_line(out, f, pos, vis, bg, cont);
        if (end < n && s[end] == '\n') {
            pos = end + 1;
            cont = 0;
        } else {
            pos = end;
            if (soft)
                while (pos < n && s[pos] == ' ') pos++;
            cont = 1;
        }
    }
}

/* ======================================================================
 * text cleanup: tabs, terminal escapes, control characters
 * ====================================================================== */

static char *clean_text(const char *s, size_t n, int tabw)
{
    strbuf b;
    sb_init(&b);
    int col = 0;
    const char *p = s, *e = s + n;
    while (p < e && *p) {
        unsigned char c = (unsigned char)*p;
        if (c == '\n') {
            sb_addc(&b, '\n');
            col = 0;
            p++;
        } else if (c == '\t') {
            int k = tabw - col % tabw;
            for (int i = 0; i < k; i++) sb_addc(&b, ' ');
            col += k;
            p++;
        } else if (c == 0x1b) {
            p++;
            if (p < e && *p == '[') {
                p++;
                while (p < e && !((unsigned char)*p >= 0x40 && (unsigned char)*p <= 0x7e)) p++;
                if (p < e) p++;
            } else if (p < e && *p == ']') {
                while (p < e && *p != '\a' && !(*p == 0x1b && p + 1 < e && p[1] == '\\')) p++;
                if (p < e) p += *p == '\a' ? 1 : 2;
            } else if (p < e) {
                p++;
            }
        } else if (c == '\r') {
            p++;
        } else if (c < 0x20 || c == 0x7f) {
            p++;
        } else {
            size_t l = ch_len(p, e);
            const unsigned char *u = (const unsigned char *)p;
            if (l == 2 && u[0] == 0xc2 && u[1] < 0xa0) {
                /* C1: control characters for a terminal */
            } else if (l == 3 && u[0] == 0xe2 &&
                       ((u[1] == 0x80 && u[2] >= 0xaa && u[2] <= 0xae) || (u[1] == 0x81 && u[2] >= 0xa6 && u[2] <= 0xa9))) {
                /* these reorder the text around them: what is shown would not be what is there */
                char t[16];
                int k = snprintf(t, sizeof(t), "<U+%04X>", 0x2000 | (u[1] & 0x3f) << 6 | (u[2] & 0x3f));
                sb_add(&b, t);
                col += k;
            } else {
                sb_addn(&b, p, l);
                col += ch_width(p, l);
            }
            p += l;
        }
    }
    return sb_steal(&b);
}

/* ======================================================================
 * syntax highlighting
 * ====================================================================== */

enum {
    L_PRE = 1,        /* C preprocessor lines */
    L_TRIPLE = 2,     /* python triple quoted strings */
    L_BACKTICK = 4,   /* `...` strings (may span lines) */
    L_RUSTQ = 8,      /* ' is a char only when short ('a', '\n'); else a lifetime */
    L_NOSQ = 16,      /* ' is not a string (lisp) */
    L_VARS = 32,      /* $VAR ${VAR} $(VAR) */
    L_LISP = 64,      /* identifiers with - ? ! * etc., (f ...) calls */
    L_UPTYPE = 128,   /* Capitalised identifiers are types */
    L_HASHWS = 256,   /* # starts a comment only at line start or after space */
    L_DIFF = 512,
    L_MARKUP = 1024,  /* html, xml */
    L_KEYVAL = 2048,  /* yaml, toml, ini */
    L_PLAIN = 4096,
    L_NOCASE = 8192,  /* keywords match without case (sql) */
    L_TSUF = 16384,   /* identifiers ending in _t are types (C) */
    L_MAKE = 32768,
    L_DECOR = 65536,  /* @decorator */
    L_MACRO = 131072, /* name! is a macro (rust) */
};

typedef struct {
    const char *names; /* " c h cpp " */
    const char *const *kw;
    const char *const *ty;
    const char *lc1, *lc2;
    const char *bo, *bc;
    int flags;
} lang_t;

static const char *const kw_c[] = {
    "auto", "break", "case", "const", "continue", "default", "do", "else", "enum", "extern",
    "for", "goto", "if", "inline", "register", "restrict", "return", "sizeof", "static",
    "struct", "switch", "typedef", "union", "volatile", "while", "_Alignas", "_Alignof",
    "_Atomic", "_Generic", "_Noreturn", "_Static_assert", "_Thread_local", "class", "namespace",
    "template", "typename", "public", "private", "protected", "virtual", "override", "new",
    "delete", "this", "throw", "try", "catch", "using", "operator", "friend", "constexpr",
    "nullptr", "true", "false", "NULL", "noexcept", "explicit", "mutable", "static_cast",
    "dynamic_cast", "reinterpret_cast", "const_cast", "co_await", "co_return", "co_yield",
    "decltype", "final", "alignas", "alignof", "thread_local", NULL};
static const char *const ty_c[] = {
    "void", "char", "short", "int", "long", "float", "double", "signed", "unsigned", "bool",
    "_Bool", "size_t", "ssize_t", "FILE", "wchar_t", "auto", "std", "string", "vector",
    "uint8_t", "int8_t", "uint16_t", "int16_t", "uint32_t", "int32_t", "uint64_t", "int64_t",
    "uintptr_t", "intptr_t", "ptrdiff_t", "off_t", "pid_t", NULL};
static const char *const kw_py[] = {
    "and", "as", "assert", "async", "await", "break", "class", "continue", "def", "del", "elif",
    "else", "except", "finally", "for", "from", "global", "if", "import", "in", "is", "lambda",
    "nonlocal", "not", "or", "pass", "raise", "return", "try", "while", "with", "yield", "match",
    "case", "True", "False", "None", "self", NULL};
static const char *const ty_py[] = {"int", "str", "float", "bool", "list", "dict", "set",
                                    "tuple", "bytes", "object", "type", "Exception", NULL};
static const char *const kw_sh[] = {
    "if", "then", "else", "elif", "fi", "case", "esac", "for", "while", "until", "do", "done",
    "in", "function", "return", "local", "export", "readonly", "declare", "set", "unset",
    "shift", "exit", "break", "continue", "source", "alias", "eval", "exec", "trap", "time",
    "select", NULL};
static const char *const ty_sh[] = {"echo", "printf", "cd", "test", "read", "true", "false",
                                    NULL};
static const char *const kw_js[] = {
    "break", "case", "catch", "class", "const", "continue", "debugger", "default", "delete",
    "do", "else", "export", "extends", "finally", "for", "function", "if", "import", "in",
    "instanceof", "let", "new", "return", "super", "switch", "this", "throw", "try", "typeof",
    "var", "void", "while", "with", "yield", "async", "await", "of", "static", "get", "set",
    "true", "false", "null", "undefined", "interface", "type", "implements", "enum", "public",
    "private", "protected", "readonly", "declare", "namespace", "abstract", "as", "from",
    NULL};
static const char *const ty_js[] = {"string", "number", "boolean", "any", "unknown", "never",
                                    "object", "symbol", "bigint", "void", NULL};
static const char *const kw_rs[] = {
    "as", "async", "await", "break", "const", "continue", "crate", "dyn", "else", "enum",
    "extern", "false", "fn", "for", "if", "impl", "in", "let", "loop", "match", "mod", "move",
    "mut", "pub", "ref", "return", "self", "Self", "static", "struct", "super", "trait", "true",
    "type", "unsafe", "use", "where", "while", "union", NULL};
static const char *const ty_rs[] = {
    "i8", "i16", "i32", "i64", "i128", "isize", "u8", "u16", "u32", "u64", "u128", "usize",
    "f32", "f64", "bool", "char", "str", "String", "Vec", "Option", "Result", "Box", NULL};
static const char *const kw_go[] = {
    "break", "case", "chan", "const", "continue", "default", "defer", "else", "fallthrough",
    "for", "func", "go", "goto", "if", "import", "interface", "map", "package", "range",
    "return", "select", "struct", "switch", "type", "var", "nil", "true", "false", "iota",
    NULL};
static const char *const ty_go[] = {
    "bool", "byte", "complex64", "complex128", "error", "float32", "float64", "int", "int8",
    "int16", "int32", "int64", "rune", "string", "uint", "uint8", "uint16", "uint32", "uint64",
    "uintptr", "any", NULL};
static const char *const kw_java[] = {
    "abstract", "assert", "break", "case", "catch", "class", "const", "continue", "default",
    "do", "else", "enum", "extends", "final", "finally", "for", "goto", "if", "implements",
    "import", "instanceof", "interface", "native", "new", "package", "private", "protected",
    "public", "return", "static", "strictfp", "super", "switch", "synchronized", "this",
    "throw", "throws", "transient", "try", "volatile", "while", "true", "false", "null", "var",
    "record", "yield", NULL};
static const char *const ty_java[] = {"boolean", "byte", "char", "double", "float", "int",
                                      "long", "short", "void", "String", NULL};
static const char *const kw_lua[] = {
    "and", "break", "do", "else", "elseif", "end", "false", "for", "function", "goto", "if",
    "in", "local", "nil", "not", "or", "repeat", "return", "then", "true", "until", "while",
    NULL};
static const char *const kw_make[] = {"ifeq", "ifneq", "ifdef", "ifndef", "else", "endif",
                                      "include", "define", "endef", "export", "override",
                                      "unexport", "vpath", NULL};
static const char *const kw_kv[] = {"true", "false", "null", "yes", "no", "on", "off", NULL};
static const char *const kw_sql[] = {
    "select", "from", "where", "insert", "into", "values", "update", "set", "delete", "create",
    "table", "drop", "alter", "add", "index", "on", "join", "left", "right", "inner", "outer",
    "group", "by", "order", "having", "limit", "offset", "as", "and", "or", "not", "null",
    "is", "in", "like", "between", "union", "all", "distinct", "primary", "key", "foreign",
    "references", "default", "case", "when", "then", "else", "end", "exists", "begin",
    "commit", "rollback", "view", "with", "returning", "asc", "desc", NULL};
static const char *const ty_sql[] = {"int", "integer", "bigint", "smallint", "text", "varchar",
                                     "char", "real", "float", "double", "boolean", "date",
                                     "timestamp", "blob", "numeric", "serial", NULL};
static const char *const kw_lisp[] = {
    "defun", "defmacro", "defvar", "defcustom", "defconst", "defface", "defgroup", "define",
    "lambda", "let", "let*", "if", "when", "unless", "cond", "progn", "setq", "setf", "and",
    "or", "not", "while", "dolist", "dotimes", "loop", "require", "provide", "interactive",
    "save-excursion", "with-current-buffer", "condition-case", "unwind-protect", "quote",
    "use-package", "nil", "t", "cl-defun", "pcase", NULL};
static const char *const kw_json[] = {"true", "false", "null", NULL};

static const lang_t langs[] = {
    {" c h cpp c++ cc cxx hpp hh hxx cu objc ", kw_c, ty_c, "//", NULL, "/*", "*/",
     L_PRE | L_TSUF},
    {" python py py3 python3 pyi ", kw_py, ty_py, "#", NULL, NULL, NULL, L_TRIPLE | L_DECOR},
    {" sh bash zsh shell console shellsession ksh fish ", kw_sh, ty_sh, "#", NULL, NULL, NULL,
     L_VARS | L_HASHWS},
    {" js javascript ts typescript jsx tsx mjs cjs ", kw_js, ty_js, "//", NULL, "/*", "*/",
     L_BACKTICK | L_UPTYPE | L_DECOR},
    {" json jsonc json5 ", kw_json, NULL, "//", NULL, "/*", "*/", 0},
    {" rust rs ", kw_rs, ty_rs, "//", NULL, "/*", "*/", L_RUSTQ | L_UPTYPE | L_MACRO},
    {" go golang ", kw_go, ty_go, "//", NULL, "/*", "*/", L_BACKTICK | L_UPTYPE},
    {" java kotlin kt scala groovy cs csharp c# swift dart ", kw_java, ty_java, "//", NULL,
     "/*", "*/", L_UPTYPE | L_DECOR},
    {" lua ", kw_lua, NULL, "--", NULL, "--[[", "]]", 0},
    {" make makefile mk gnumake ", kw_make, NULL, "#", NULL, NULL, NULL, L_MAKE | L_VARS},
    {" yaml yml toml ini conf cfg properties dosini ", kw_kv, NULL, "#", ";", NULL, NULL,
     L_KEYVAL},
    {" sql mysql postgresql psql sqlite plsql ", kw_sql, ty_sql, "--", NULL, "/*", "*/",
     L_NOCASE},
    {" html xml svg xhtml htm vue ", NULL, NULL, NULL, NULL, NULL, NULL, L_MARKUP},
    {" diff patch udiff ", NULL, NULL, NULL, NULL, NULL, NULL, L_DIFF},
    {" markdown md text txt plain plaintext output log ", NULL, NULL, NULL, NULL, NULL, NULL,
     L_PLAIN},
    {" elisp emacs-lisp lisp scheme clojure clj el racket common-lisp ", kw_lisp, NULL, ";",
     NULL, NULL, NULL, L_LISP | L_NOSQ},
};

static const lang_t *lang_find(const char *name)
{
    if (!name || !*name) return NULL;
    char key[64];
    size_t n = 0;
    key[n++] = ' ';
    for (const char *p = name; *p && n < sizeof(key) - 2; p++)
        key[n++] = (char)tolower((unsigned char)*p);
    key[n++] = ' ';
    key[n] = 0;
    for (size_t i = 0; i < ARRAY_LEN(langs); i++)
        if (strstr(langs[i].names, key)) return &langs[i];
    return NULL;
}

static int in_list(const char *const *l, const char *s, size_t n, int nocase)
{
    if (!l) return 0;
    for (int i = 0; l[i]; i++)
        if (strlen(l[i]) == n && (nocase ? !strncasecmp(l[i], s, n) : !strncmp(l[i], s, n)))
            return 1;
    return 0;
}

static int is_ident_start(const lang_t *L, unsigned char c)
{
    return isalpha(c) || c == '_' || c >= 0x80 || ((L->flags & L_LISP) && strchr("-*+!?<>=/:&%", c) && c);
}

static int is_ident_char(const lang_t *L, unsigned char c)
{
    return isalnum(c) || c == '_' || c >= 0x80 || ((L->flags & L_LISP) && c && strchr("-*+!?<>=/:&%.", c));
}

static int starts(const char *s, size_t n, size_t i, const char *t)
{
    size_t k = strlen(t);
    return i + k <= n && !memcmp(s + i, t, k);
}

static const char *find_str(const char *s, size_t n, size_t from, const char *t)
{
    size_t k = strlen(t);
    for (size_t i = from; i + k <= n; i++)
        if (!memcmp(s + i, t, k)) return s + i;
    return NULL;
}

/* states carried across lines */
enum { HS_NONE = 0, HS_BLOCK, HS_TRIPLE_D, HS_TRIPLE_S, HS_BACKTICK, HS_HTMLCOM, HS_TAG };

static void hl_generic(const lang_t *L, const char *s, size_t n, int *st, flat_t *f);

/* key = value / key: value lines */
static void hl_keyval(const lang_t *L, const char *s, size_t n, int *st, flat_t *f)
{
    size_t i = 0;
    while (i < n && s[i] == ' ') i++;
    fl_add(f, s, i, C_MD_CODEBLOCK, 0);
    if (i < n && (s[i] == '#' || s[i] == ';')) {
        fl_add(f, s + i, n - i, C_SYN_COM, 0);
        return;
    }
    if (i < n && s[i] == '[') {
        fl_add(f, s + i, n - i, C_SYN_TYPE, 0);
        return;
    }
    if (i + 1 < n && s[i] == '-' && s[i + 1] == ' ') {
        fl_add(f, s + i, 2, C_SYN_PUNCT, 0);
        i += 2;
    }
    size_t k = i;
    int q = 0;
    while (k < n) {
        if (s[k] == '"' || s[k] == '\'') q = !q;
        if (!q && (s[k] == ':' || s[k] == '=')) break;
        k++;
    }
    if (k < n && k > i) {
        fl_add(f, s + i, k - i, C_SYN_KW, 0);
        fl_add(f, s + k, 1, C_SYN_PUNCT, 0);
        i = k + 1;
    }
    hl_generic(L, s + i, n - i, st, f);
}

static void hl_markup(const char *s, size_t n, int *st, flat_t *f)
{
    size_t i = 0;
    while (i < n) {
        if (*st == HS_HTMLCOM) {
            const char *e = find_str(s, n, i, "-->");
            size_t end = e ? (size_t)(e - s) + 3 : n;
            fl_add(f, s + i, end - i, C_SYN_COM, 0);
            i = end;
            if (e) *st = HS_NONE;
            continue;
        }
        if (*st == HS_TAG) {
            if (s[i] == '>' || (s[i] == '/' && i + 1 < n && s[i + 1] == '>')) {
                size_t k = s[i] == '>' ? 1 : 2;
                fl_add(f, s + i, k, C_SYN_PUNCT, 0);
                i += k;
                *st = HS_NONE;
            } else if (s[i] == '"' || s[i] == '\'') {
                char q = s[i];
                size_t k = i + 1;
                while (k < n && s[k] != q) k++;
                if (k < n) k++;
                fl_add(f, s + i, k - i, C_SYN_STR, 0);
                i = k;
            } else if (isalpha((unsigned char)s[i])) {
                size_t k = i;
                while (k < n && (isalnum((unsigned char)s[k]) || strchr("-_:.", s[k]))) k++;
                fl_add(f, s + i, k - i, C_SYN_TYPE, 0);
                i = k;
            } else {
                fl_add(f, s + i, 1, C_SYN_PUNCT, 0);
                i++;
            }
            continue;
        }
        if (starts(s, n, i, "<!--")) {
            *st = HS_HTMLCOM;
            continue;
        }
        if (s[i] == '<' && i + 1 < n && (isalpha((unsigned char)s[i + 1]) || strchr("/!?", s[i + 1]))) {
            size_t k = i + 1;
            if (strchr("/!?", s[k])) k++;
            fl_add(f, s + i, k - i, C_SYN_PUNCT, 0);
            size_t t = k;
            while (t < n && (isalnum((unsigned char)s[t]) || strchr("-_:.", s[t]))) t++;
            fl_add(f, s + k, t - k, C_SYN_KW, 0);
            i = t;
            *st = HS_TAG;
            continue;
        }
        if (s[i] == '&') {
            size_t k = i + 1;
            while (k < n && k - i < 10 && (isalnum((unsigned char)s[k]) || s[k] == '#')) k++;
            if (k < n && s[k] == ';') {
                fl_add(f, s + i, k + 1 - i, C_SYN_NUM, 0);
                i = k + 1;
                continue;
            }
        }
        size_t l = ch_len(s + i, s + n);
        fl_add(f, s + i, l, C_MD_CODEBLOCK, 0);
        i += l;
    }
}

static void hl_generic(const lang_t *L, const char *s, size_t n, int *st, flat_t *f)
{
    size_t i = 0;
    int line_start = 1;
    int prev_paren = 0; /* lisp: the previous significant char was '(' */
    while (i < n) {
        /* states continued from earlier lines */
        if (*st == HS_BLOCK) {
            const char *e = L->bc ? find_str(s, n, i, L->bc) : NULL;
            size_t end = e ? (size_t)(e - s) + strlen(L->bc) : n;
            fl_add(f, s + i, end - i, C_SYN_COM, 0);
            i = end;
            if (e) *st = HS_NONE;
            continue;
        }
        if (*st == HS_TRIPLE_D || *st == HS_TRIPLE_S) {
            const char *e = find_str(s, n, i, *st == HS_TRIPLE_D ? "\"\"\"" : "'''");
            size_t end = e ? (size_t)(e - s) + 3 : n;
            fl_add(f, s + i, end - i, C_SYN_STR, 0);
            i = end;
            if (e) *st = HS_NONE;
            continue;
        }
        if (*st == HS_BACKTICK) {
            size_t k = i;
            while (k < n && s[k] != '`') {
                if (s[k] == '\\' && k + 1 < n) k++;
                k++;
            }
            int closed = k < n;
            if (closed) k++;
            fl_add(f, s + i, k - i, C_SYN_STR, 0);
            i = k;
            if (closed) *st = HS_NONE;
            continue;
        }
        unsigned char c = (unsigned char)s[i];
        if (c == ' ') {
            size_t k = i;
            while (k < n && s[k] == ' ') k++;
            fl_add(f, s + i, k - i, C_MD_CODEBLOCK, 0);
            i = k;
            continue;
        }
        if ((L->flags & L_PRE) && line_start && c == '#') {
            /* a comment at the end of the directive keeps its colour */
            const char *cm = find_str(s, n, i, "//");
            const char *bm = find_str(s, n, i, "/*");
            size_t end = n;
            if (cm) end = (size_t)(cm - s);
            if (bm && (size_t)(bm - s) < end) end = (size_t)(bm - s);
            fl_add(f, s + i, end - i, C_SYN_PRE, 0);
            i = end;
            line_start = 0;
            continue;
        }
        line_start = 0;
        /* comments */
        if (L->bo && starts(s, n, i, L->bo)) {
            size_t k = strlen(L->bo);
            fl_add(f, s + i, k, C_SYN_COM, 0);
            i += k;
            *st = HS_BLOCK;
            continue;
        }
        int lc = 0;
        if (L->lc1 && starts(s, n, i, L->lc1)) lc = 1;
        if (L->lc2 && starts(s, n, i, L->lc2)) lc = 1;
        if (lc && (L->flags & L_HASHWS) && c == '#' && i > 0 && s[i - 1] != ' ') lc = 0;
        if (lc && (L->flags & L_VARS) && i > 0 && s[i - 1] == '$') lc = 0;
        if (lc) {
            fl_add(f, s + i, n - i, C_SYN_COM, 0);
            return;
        }
        /* strings */
        if ((L->flags & L_TRIPLE) && (starts(s, n, i, "\"\"\"") || starts(s, n, i, "'''"))) {
            *st = s[i] == '"' ? HS_TRIPLE_D : HS_TRIPLE_S;
            fl_add(f, s + i, 3, C_SYN_STR, 0);
            i += 3;
            continue;
        }
        if ((L->flags & L_BACKTICK) && c == '`') {
            fl_add(f, s + i, 1, C_SYN_STR, 0);
            i++;
            *st = HS_BACKTICK;
            continue;
        }
        if (c == '"' || (c == '\'' && !(L->flags & L_NOSQ))) {
            if (c == '\'' && (L->flags & L_RUSTQ)) {
                /* 'a' or '\n' is a char; 'a (no closing quote soon) a lifetime */
                size_t k = i + 1;
                if (k < n && s[k] == '\\') k += 2;
                else if (k < n) k += ch_len(s + k, s + n);
                if (!(k < n && s[k] == '\'')) {
                    size_t t = i + 1;
                    while (t < n && is_ident_char(L, (unsigned char)s[t])) t++;
                    fl_add(f, s + i, t - i, C_SYN_TYPE, 0);
                    i = t;
                    continue;
                }
            }
            size_t k = i + 1;
            int sh_sq = c == '\'' && (L->flags & L_VARS);
            while (k < n && (unsigned char)s[k] != c) {
                if (s[k] == '\\' && !sh_sq && k + 1 < n) k++;
                k++;
            }
            if (k < n) k++;
            fl_add(f, s + i, k - i, C_SYN_STR, 0);
            i = k;
            continue;
        }
        /* variables */
        if ((L->flags & L_VARS) && c == '$' && i + 1 < n) {
            size_t k = i + 1;
            if (s[k] == '{' || s[k] == '(') {
                char close = s[k] == '{' ? '}' : ')';
                while (k < n && s[k] != close) k++;
                if (k < n) k++;
            } else if (isalpha((unsigned char)s[k]) || s[k] == '_') {
                while (k < n && (isalnum((unsigned char)s[k]) || s[k] == '_')) k++;
            } else {
                k++; /* $1 $? $@ $$ */
            }
            fl_add(f, s + i, k - i, C_SYN_PRE, 0);
            i = k;
            continue;
        }
        if ((L->flags & L_DECOR) && c == '@' && i + 1 < n && isalpha((unsigned char)s[i + 1])) {
            size_t k = i + 1;
            while (k < n && (isalnum((unsigned char)s[k]) || s[k] == '_' || s[k] == '.')) k++;
            fl_add(f, s + i, k - i, C_SYN_PRE, 0);
            i = k;
            continue;
        }
        /* numbers */
        if (isdigit(c) && (i == 0 || !is_ident_char(L, (unsigned char)s[i - 1]))) {
            size_t k = i;
            while (k < n && (isalnum((unsigned char)s[k]) || s[k] == '.' || s[k] == '_')) {
                if ((s[k] == 'e' || s[k] == 'E') && k + 1 < n && (s[k + 1] == '-' || s[k + 1] == '+') &&
                    !(k > i + 1 && (s[i + 1] == 'x' || s[i + 1] == 'X')))
                    k++;
                k++;
            }
            fl_add(f, s + i, k - i, C_SYN_NUM, 0);
            i = k;
            prev_paren = 0;
            continue;
        }
        /* identifiers */
        if (is_ident_start(L, c) && !((L->flags & L_LISP) && c == '-' && i + 1 < n && isdigit((unsigned char)s[i + 1]))) {
            size_t k = i;
            while (k < n && is_ident_char(L, (unsigned char)s[k])) {
                size_t l = ch_len(s + k, s + n);
                k += l;
            }
            size_t len = k - i;
            int nocase = (L->flags & L_NOCASE) != 0;
            int slot = C_MD_CODEBLOCK;
            if (in_list(L->kw, s + i, len, nocase)) slot = C_SYN_KW;
            else if (in_list(L->ty, s + i, len, nocase)) slot = C_SYN_TYPE;
            else if ((L->flags & L_TSUF) && len > 2 && s[k - 2] == '_' && s[k - 1] == 't') slot = C_SYN_TYPE;
            else if ((L->flags & L_UPTYPE) && isupper(c) && len > 1) slot = C_SYN_TYPE;
            else if ((L->flags & L_MACRO) && k < n && s[k] == '!') {
                slot = C_SYN_PRE;
                k++;
                len++;
            } else if ((L->flags & L_LISP) && prev_paren) slot = C_SYN_FN;
            else if ((L->flags & L_LISP) && c == ':') slot = C_SYN_TYPE;
            else {
                size_t t = k;
                while (t < n && s[t] == ' ') t++;
                if (t < n && s[t] == '(' && !(L->flags & L_LISP)) slot = C_SYN_FN;
            }
            fl_add(f, s + i, len, slot, 0);
            i = k;
            prev_paren = 0;
            continue;
        }
        if (c < 0x80 && strchr("{}()[];,.+-*/%=<>!&|^~?:", c)) {
            fl_add(f, s + i, 1, C_SYN_PUNCT, 0);
            prev_paren = c == '(';
            i++;
            continue;
        }
        size_t l = ch_len(s + i, s + n);
        fl_add(f, s + i, l, C_MD_CODEBLOCK, 0);
        i += l;
        prev_paren = 0;
    }
}

static void hl_make(const lang_t *L, const char *s, size_t n, int *st, flat_t *f)
{
    /* "target: deps" lines (not assignments) */
    if (n && s[0] != '\t' && s[0] != ' ' && s[0] != '#') {
        size_t k = 0;
        while (k < n && (isalnum((unsigned char)s[k]) || strchr("_./%-$(){} ", s[k]))) k++;
        if (k < n && s[k] == ':' && !(k + 1 < n && s[k + 1] == '=') && k > 0) {
            fl_add(f, s, k, C_SYN_FN, 0);
            fl_add(f, s + k, 1, C_SYN_PUNCT, 0);
            hl_generic(L, s + k + 1, n - k - 1, st, f);
            return;
        }
        size_t t = 0;
        while (t < n && (isalnum((unsigned char)s[t]) || s[t] == '_')) t++;
        size_t u = t;
        while (u < n && s[u] == ' ') u++;
        if (t > 0 && u < n && (s[u] == '=' || (u + 1 < n && strchr(":+?", s[u]) && s[u + 1] == '=')) &&
            !in_list(L->kw, s, t, 0)) {
            fl_add(f, s, t, C_SYN_TYPE, 0);
            hl_generic(L, s + t, n - t, st, f);
            return;
        }
    }
    hl_generic(L, s, n, st, f);
}

/* highlight one line (already tab expanded) into f */
static void hl_line(const lang_t *L, const char *s, size_t n, int *st, flat_t *f)
{
    if (!L || (L->flags & L_PLAIN)) {
        fl_add(f, s, n, C_MD_CODEBLOCK, 0);
        return;
    }
    if (L->flags & L_DIFF) {
        int slot = C_MD_CODEBLOCK;
        if (n && s[0] == '+') slot = C_DIFF_ADD;
        else if (n && s[0] == '-') slot = C_DIFF_DEL;
        else if (n && s[0] == '@') slot = C_DIFF_HUNK;
        fl_add(f, s, n, slot, 0);
        return;
    }
    if (L->flags & L_MARKUP) hl_markup(s, n, st, f);
    else if (L->flags & L_KEYVAL) hl_keyval(L, s, n, st, f);
    else if (L->flags & L_MAKE) hl_make(L, s, n, st, f);
    else hl_generic(L, s, n, st, f);
}

/* ======================================================================
 * code blocks
 * ====================================================================== */

static int digits(int v)
{
    int d = 1;
    while (v >= 10) {
        v /= 10;
        d++;
    }
    return d;
}

/* code lines (clean text) into out: pad columns of padding on the left,
 * an optional number gutter, hard wrapped */
static void code_lines(char **ln, int n, const char *lang, int width, int pad, int numbers,
                       int first, rlines_t *out)
{
    const lang_t *L = lang_find(lang);
    int st = HS_NONE;
    int gw = numbers ? digits(first + n - 1) + 1 : 0;
    if (width < 2) pad = 0;
    if (pad + gw + 4 > width) gw = 0;
    int avail = width - pad - gw;
    if (avail < 1) avail = 1;
    for (int i = 0; i < n; i++) {
        flat_t f;
        fl_init(&f);
        hl_line(L, ln[i], strlen(ln[i]), &st, &f);
        rlines_t tmp;
        rl_init(&tmp);
        if (f.n) fl_wrap(&f, avail, C_MD_CODEBLOCK, 0, &tmp);
        else rl_add(&tmp, C_MD_CODEBLOCK);
        for (int k = 0; k < tmp.n; k++) {
            rline_t *l = rl_add(out, C_MD_CODEBLOCK);
            l->cont = k > 0;
            rl_pad(l, pad, C_MD_CODEBLOCK);
            if (gw) {
                char num[48];
                int dg = gw - 1 > 12 ? 12 : gw - 1;
                if (k == 0) snprintf(num, sizeof(num), "%*d ", dg, (first + i) % 1000000000);
                else snprintf(num, sizeof(num), "%*s ", dg, "");
                rl_spans(l, num, C_DIFF_LNO, 0);
            }
            rl_cat(l, &tmp.v[k]);
        }
        rl_free(&tmp);
        fl_free(&f);
    }
}

static void split_lines(const char *text, strlist *out)
{
    const char *p = text;
    for (;;) {
        const char *nl = strchr(p, '\n');
        if (!nl) {
            sl_push(out, p);
            break;
        }
        sl_push_own(out, xstrndup(p, (size_t)(nl - p)));
        p = nl + 1;
    }
}

void code_render(const char *code, const char *lang, int width, int numbers, int first_line,
                 rlines_t *out)
{
    char *c = clean_text(code ? code : "", strlen(code ? code : ""), 4);
    size_t len = strlen(c);
    if (len && c[len - 1] == '\n') c[len - 1] = 0;
    strlist l;
    sl_init(&l);
    split_lines(c, &l);
    code_lines(l.v, (int)l.n, lang, width, 1, numbers, first_line > 0 ? first_line : 1, out);
    sl_free(&l);
    free(c);
}

void text_render(const char *text, int width, int slot, int fx, rlines_t *out)
{
    char *c = clean_text(text ? text : "", strlen(text ? text : ""), 4);
    flat_t f;
    fl_init(&f);
    size_t n = strlen(c);
    if (n && c[n - 1] == '\n') n--;
    fl_add(&f, c, n, slot, fx);
    if (f.n) fl_wrap(&f, width, 0, 1, out);
    fl_free(&f);
    free(c);
}

/* ======================================================================
 * diffs
 * ====================================================================== */

static int line_no(int n) { return n < 0 ? 0 : n > 99999999 ? 99999999 : n; }

void diff_render(const char *diff, int width, rlines_t *out)
{
    if (width < 1) width = 1;
    char *c = clean_text(diff ? diff : "", strlen(diff ? diff : ""), 4);
    strlist l;
    sl_init(&l);
    split_lines(c, &l);
    if (l.n && !*l.v[l.n - 1]) free(l.v[--l.n]);
    /* gutter width from the largest line number */
    int maxno = 0;
    for (size_t i = 0; i < l.n; i++) {
        int a, b, cc = 0, d = 0;
        if (sscanf(l.v[i], "@@ -%d,%d +%d,%d", &a, &cc, &b, &d) >= 3 ||
            sscanf(l.v[i], "@@ -%d +%d", &a, &b) == 2) {
            a = line_no(a), b = line_no(b), cc = line_no(cc), d = line_no(d);
            if (a + cc > maxno) maxno = a + cc;
            if (b + d > maxno) maxno = b + d;
        }
    }
    int dw = NA_MAX(3, digits(maxno));
    int gw = 2 * dw + 2;
    if (gw + 6 > width) gw = 0;
    int avail = width - gw;
    int old_no = 0, new_no = 0, old_left = 0, new_left = 0;
    for (size_t i = 0; i < l.n; i++) {
        const char *s = l.v[i];
        if (!old_left && !new_left && (str_starts(s, "--- ") || str_starts(s, "+++ ") ||
                                       str_starts(s, "diff ") || str_starts(s, "index "))) {
            continue;
        }
        if (str_starts(s, "@@")) {
            int a = 0, b = 0, cc = 1, d = 1;
            if (sscanf(s, "@@ -%d,%d +%d,%d", &a, &cc, &b, &d) < 4) {
                cc = d = 1;
                if (sscanf(s, "@@ -%d,%d +%d", &a, &cc, &b) == 3) d = 1;
                else if (sscanf(s, "@@ -%d +%d,%d", &a, &b, &d) == 3) cc = 1;
                else sscanf(s, "@@ -%d +%d", &a, &b);
            }
            old_no = line_no(a);
            new_no = line_no(b);
            old_left = line_no(cc);
            new_left = line_no(d);
            flat_t f;
            fl_init(&f);
            fl_add(&f, s, strlen(s), C_DIFF_HUNK, 0);
            fl_wrap(&f, width, 0, 0, out);
            fl_free(&f);
            continue;
        }
        int kind = s[0];
        if (kind == '\\') {
            flat_t f;
            fl_init(&f);
            fl_add(&f, s, strlen(s), C_DIFF_HUNK, 0);
            fl_wrap(&f, width, 0, 1, out);
            fl_free(&f);
            continue;
        }
        int bg = 0, slot = C_DIFF_CTX;
        char g[64] = "";
        if (kind == '+') {
            bg = slot = C_DIFF_ADD;
            if (gw) snprintf(g, sizeof(g), "%*s %*d ", dw, "", dw, new_no);
            new_no++;
            if (new_left) new_left--;
        } else if (kind == '-') {
            bg = slot = C_DIFF_DEL;
            if (gw) snprintf(g, sizeof(g), "%*d %*s ", dw, old_no, dw, "");
            old_no++;
            if (old_left) old_left--;
        } else {
            if (gw) snprintf(g, sizeof(g), "%*d %*d ", dw, old_no, dw, new_no);
            old_no++;
            new_no++;
            if (old_left) old_left--;
            if (new_left) new_left--;
        }
        flat_t f;
        fl_init(&f);
        fl_add(&f, s, strlen(s), slot, 0);
        if (!f.n) fl_add(&f, " ", 1, slot, 0);
        rlines_t tmp;
        rl_init(&tmp);
        fl_wrap(&f, avail, bg, 0, &tmp);
        for (int k = 0; k < tmp.n; k++) {
            rline_t *ol = rl_add(out, bg);
            ol->cont = k > 0;
            if (gw) {
                if (k == 0) rl_spans(ol, g, C_DIFF_LNO, 0);
                else rl_pad(ol, gw, C_DIFF_LNO);
            }
            rl_cat(ol, &tmp.v[k]);
        }
        rl_free(&tmp);
        fl_free(&f);
    }
    sl_free(&l);
    free(c);
}

/* ======================================================================
 * inline Markdown
 * ====================================================================== */

/* emphasis marks on an item: which kind, for the colour slot */
#define EM_STRONG 0x100
#define EM_EMPH 0x200

enum { IT_TXT = 0, IT_DELIM };

typedef struct {
    int kind;
    size_t off, len; /* into the buffer (IT_TXT) */
    int slot, fx;
    char ch;         /* IT_DELIM */
    int cnt, orig, can_open, can_close;
} item_t;

typedef struct {
    strbuf buf;
    item_t *it;
    int n, cap;
} ilist_t;

static void il_init(ilist_t *l)
{
    sb_init(&l->buf);
    l->it = NULL;
    l->n = l->cap = 0;
}

static void il_free(ilist_t *l)
{
    sb_free(&l->buf);
    free(l->it);
    l->it = NULL;
    l->n = l->cap = 0;
}

static item_t *il_push(ilist_t *l)
{
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 16;
        l->it = xrealloc(l->it, (size_t)l->cap * sizeof(item_t));
    }
    item_t *t = &l->it[l->n++];
    memset(t, 0, sizeof(*t));
    return t;
}

static void il_txt(ilist_t *l, const char *s, size_t n, int slot, int fx)
{
    if (!n) return;
    if (l->n) {
        item_t *t = &l->it[l->n - 1];
        if (t->kind == IT_TXT && t->slot == slot && t->fx == fx && t->off + t->len == l->buf.len) {
            sb_addn(&l->buf, s, n);
            t->len += n;
            return;
        }
    }
    item_t *t = il_push(l);
    t->kind = IT_TXT;
    t->off = l->buf.len;
    t->len = n;
    t->slot = slot;
    t->fx = fx;
    sb_addn(&l->buf, s, n);
}

static int is_punct(int c) { return c > 0 && c < 0x80 && ispunct(c); }
static int is_ws(int c) { return c == 0 || c == ' ' || c == '\n' || c == '\t'; }

static const struct {
    const char *name;
    const char *rep;
} entities[] = {{"amp", "&"},      {"lt", "<"},       {"gt", ">"},       {"quot", "\""},
                {"apos", "'"},     {"nbsp", " "},     {"#39", "'"},      {"ndash", "\xe2\x80\x93"},
                {"mdash", "\xe2\x80\x94"}, {"hellip", "\xe2\x80\xa6"}, {"copy", "\xc2\xa9"},
                {"rarr", "\xe2\x86\x92"}, {"larr", "\xe2\x86\x90"}, {"times", "\xc3\x97"},
                {"le", "\xe2\x89\xa4"}, {"ge", "\xe2\x89\xa5"}, {"ne", "\xe2\x89\xa0"}};

/* an entity at s ("&amp;"): its replacement into rep and its length, 0 if none */
static size_t entity_at(const char *s, size_t n, char *rep)
{
    size_t k = 1;
    while (k < n && k < 12 && (isalnum((unsigned char)s[k]) || s[k] == '#')) k++;
    if (k >= n || s[k] != ';' || k == 1) return 0;
    for (size_t i = 0; i < ARRAY_LEN(entities); i++)
        if (strlen(entities[i].name) == k - 1 && !strncmp(entities[i].name, s + 1, k - 1)) {
            strcpy(rep, entities[i].rep);
            return k + 1;
        }
    if (s[1] == '#') {
        unsigned long cp = (s[2] == 'x' || s[2] == 'X') ? strtoul(s + 3, NULL, 16) : strtoul(s + 2, NULL, 10);
        if (cp < 0x20 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return 0;
        char *o = rep;
        if (cp < 0x80) *o++ = (char)cp;
        else if (cp < 0x800) {
            *o++ = (char)(0xC0 | (cp >> 6));
            *o++ = (char)(0x80 | (cp & 0x3F));
        } else if (cp < 0x10000) {
            *o++ = (char)(0xE0 | (cp >> 12));
            *o++ = (char)(0x80 | ((cp >> 6) & 0x3F));
            *o++ = (char)(0x80 | (cp & 0x3F));
        } else {
            *o++ = (char)(0xF0 | (cp >> 18));
            *o++ = (char)(0x80 | ((cp >> 12) & 0x3F));
            *o++ = (char)(0x80 | ((cp >> 6) & 0x3F));
            *o++ = (char)(0x80 | (cp & 0x3F));
        }
        *o = 0;
        return k + 1;
    }
    return 0;
}

/* the end of a bare URL starting at s[i] */
static size_t url_end(const char *s, size_t n, size_t i)
{
    size_t k = i;
    int depth = 0;
    while (k < n && !is_ws((unsigned char)s[k]) && s[k] != '<' && s[k] != '>' && s[k] != '"' && s[k] != '`') {
        if (s[k] == '(') depth++;
        else if (s[k] == ')') {
            if (!depth) break;
            depth--;
        }
        k++;
    }
    while (k > i && strchr(".,;:!?'*_", s[k - 1])) k--;
    return k;
}

static int url_start(const char *s, size_t n, size_t i)
{
    if (i > 0 && (isalnum((unsigned char)s[i - 1]) || s[i - 1] == '/')) return 0;
    return starts(s, n, i, "https://") || starts(s, n, i, "http://") ||
           starts(s, n, i, "ftp://") || starts(s, n, i, "file://") || starts(s, n, i, "www.");
}

/* the matching close bracket for s[i] == open, honouring escapes and code
 * spans; n if none */
static size_t match_bracket(const char *s, size_t n, size_t i, char open, char close)
{
    int depth = 0;
    for (size_t k = i; k < n; k++) {
        if (s[k] == '\\') {
            k++;
            continue;
        }
        if (s[k] == '`' && open == '[') {
            size_t r = k;
            while (r < n && s[r] == '`') r++;
            size_t run = r - k;
            const char *e = s + r;
            for (;;) {
                e = memchr(e, '`', (size_t)(s + n - e));
                if (!e) break;
                size_t rr = (size_t)(e - s);
                size_t t = rr;
                while (t < n && s[t] == '`') t++;
                if (t - rr == run) {
                    k = t - 1;
                    break;
                }
                e = s + t;
            }
            if (!e) k = r - 1;
            continue;
        }
        if (s[k] == open) depth++;
        else if (s[k] == close && --depth == 0) return k;
        if (s[k] == '\n' && k + 1 < n && s[k + 1] == '\n') return n;
    }
    return n;
}

static void inline_parse(const char *s, size_t n, int base, int bfx, ilist_t *out, int depth);

/* move the items of src (finalised text only) into dst */
static void il_move(ilist_t *dst, ilist_t *src)
{
    for (int i = 0; i < src->n; i++) {
        item_t *t = &src->it[i];
        il_txt(dst, src->buf.s + t->off, t->len, t->slot, t->fx);
    }
}

/* the matching emphasis pairs (CommonMark's delimiter run algorithm,
 * simplified); then everything becomes text items in out */
static void process_emphasis(ilist_t *l, int base, ilist_t *out)
{
    int *stack = xmalloc(sizeof(int) * (size_t)(l->n + 1));
    int sp = 0;
    for (int ci = 0; ci < l->n; ci++) {
        item_t *d = &l->it[ci];
        if (d->kind != IT_DELIM) continue;
        if (d->can_close) {
            while (d->cnt > 0) {
                int found = -1;
                for (int k = sp - 1; k >= 0; k--) {
                    item_t *o = &l->it[stack[k]];
                    if (o->ch != d->ch || o->cnt <= 0) continue;
                    if (d->ch == '~' && (o->cnt < 2 || d->cnt < 2)) continue;
                    if ((o->can_close || d->can_open) && (o->orig + d->orig) % 3 == 0 &&
                        !(o->orig % 3 == 0 && d->orig % 3 == 0) && d->ch != '~')
                        continue;
                    found = k;
                    break;
                }
                if (found < 0) break;
                item_t *o = &l->it[stack[found]];
                int use = d->ch == '~' ? 2 : (o->cnt >= 2 && d->cnt >= 2 ? 2 : 1);
                int fx = d->ch == '~' ? FX_STRIKE : use == 2 ? (FX_BOLD | EM_STRONG) : (FX_ITALIC | EM_EMPH);
                for (int k = stack[found] + 1; k < ci; k++) l->it[k].fx |= fx;
                o->cnt -= use;
                d->cnt -= use;
                /* delimiters between the pair can no longer match */
                sp = found + 1;
                if (o->cnt == 0) sp = found;
            }
        }
        if (d->cnt > 0 && d->can_open) stack[sp++] = ci;
    }
    free(stack);
    for (int i = 0; i < l->n; i++) {
        item_t *t = &l->it[i];
        int slot = t->slot, fx = t->fx;
        if (slot == base) {
            if (fx & EM_STRONG) slot = C_MD_STRONG;
            else if (fx & EM_EMPH) slot = C_MD_EMPH;
        }
        fx &= ~(EM_STRONG | EM_EMPH);
        if (t->kind == IT_TXT) {
            il_txt(out, l->buf.s + t->off, t->len, slot, fx);
        } else if (t->cnt > 0) {
            char run[64];
            int k = t->cnt < 63 ? t->cnt : 63;
            memset(run, t->ch, (size_t)k);
            il_txt(out, run, (size_t)k, slot, fx);
        }
    }
}

/* match_bracket for every [ of a paragraph in one pass (one search for
 * each of them would be quadratic): the index of its ], or n */
static size_t *bracket_map(const char *s, size_t n)
{
    size_t *m = xmalloc((n + 1) * sizeof(*m)), *st = xmalloc((n + 1) * sizeof(*st)), sp = 0;
    for (size_t k = 0; k < n; k++) {
        m[k] = n;
        if (s[k] == '\\') {
            if (++k < n) m[k] = n;
        } else if (s[k] == '`') {
            size_t r = k;
            while (r < n && s[r] == '`') r++;
            size_t run = r - k, t = r, end = r;
            while (t < n) {
                while (t < n && s[t] != '`') t++;
                size_t c = t;
                while (t < n && s[t] == '`') t++;
                if (c < n && t - c == run) {
                    end = t;
                    break;
                }
            }
            for (size_t j = k; j < end; j++) m[j] = n;
            k = end - 1;
        } else if (s[k] == '[') {
            st[sp++] = k;
        } else if (s[k] == ']') {
            if (sp) m[st[--sp]] = k;
        } else if (s[k] == '\n' && k + 1 < n && s[k + 1] == '\n') {
            sp = 0;
        }
    }
    free(st);
    return m;
}

/* a tag from s[i] == '<' as HTML writes it; 0 for "a<b && c>d",
 * "vector<int>" is for the caller to sort out by name */
static int tag_shape(const char *s, size_t i, size_t k)
{
    size_t p = i + 1;
    int close = s[p] == '/';
    p += (size_t)close;
    if (p >= k || !isalpha((unsigned char)s[p])) return 0;
    while (p < k && (isalnum((unsigned char)s[p]) || s[p] == '-')) p++;
    if (p == k) return 1;
    if (s[p] == '/') return !close && p + 1 == k;
    if (!isspace((unsigned char)s[p])) return 0;
    while (p < k && isspace((unsigned char)s[p])) p++;
    if (p == k) return 1;
    return !close && (isalpha((unsigned char)s[p]) || s[p] == '/' || s[p] == '_' || s[p] == ':');
}

static int known_tag(const char *name)
{
    static const char *const t[] = {
        "a",    "abbr",  "address", "article", "aside",   "b",       "bdo",    "big",    "blockquote", "br",
        "center", "cite", "code",   "col",     "colgroup", "dd",     "del",    "details", "dfn",   "div",
        "dl",   "dt",    "em",      "figcaption", "figure", "font",  "footer", "h1",     "h2",     "h3",
        "h4",   "h5",    "h6",      "header",  "hr",      "i",       "img",    "ins",    "kbd",    "li",
        "main", "mark",  "nav",     "ol",      "p",       "picture", "pre",    "q",      "s",      "samp",
        "section", "small", "source", "span",  "strike",  "strong",  "sub",    "summary", "sup",   "table",
        "tbody", "td",   "tfoot",   "th",      "thead",   "tr",      "tt",     "u",      "ul",     "var",
        "video", "wbr",  NULL};
    for (int i = 0; t[i]; i++)
        if (!strcmp(name, t[i])) return 1;
    return 0;
}

static void inline_parse(const char *s, size_t n, int base, int bfx, ilist_t *out, int depth)
{
    size_t *brackets = NULL;
    ilist_t l;
    il_init(&l);
    int hfx = 0;       /* <b> <i> from inline HTML */
    int hcode = 0;     /* inside <code> / <kbd> */
    size_t i = 0;
    while (i < n) {
        unsigned char c = (unsigned char)s[i];
        int fx = bfx | hfx;
        int slot = hcode ? C_MD_CODE : base;
        /* soft and hard line breaks */
        if (c == '\n') {
            int hard = 0;
            /* two spaces before the newline */
            if (i >= 2 && s[i - 1] == ' ' && s[i - 2] == ' ') hard = 1;
            if (hard) {
                /* drop the trailing spaces already added */
                if (l.n) {
                    item_t *t = &l.it[l.n - 1];
                    while (t->kind == IT_TXT && t->len && l.buf.s[t->off + t->len - 1] == ' ' &&
                           t->off + t->len == l.buf.len) {
                        t->len--;
                        l.buf.len--;
                        l.buf.s[l.buf.len] = 0;
                    }
                }
                il_txt(&l, "\n", 1, slot, fx);
            } else {
                il_txt(&l, " ", 1, slot, fx);
            }
            i++;
            while (i < n && s[i] == ' ') i++;
            continue;
        }
        if (c == '\\' && i + 1 < n) {
            if (s[i + 1] == '\n') {
                il_txt(&l, "\n", 1, slot, fx);
                i += 2;
                continue;
            }
            if (is_punct((unsigned char)s[i + 1])) {
                il_txt(&l, s + i + 1, 1, slot, fx);
                i += 2;
                continue;
            }
        }
        if (c == '`') {
            size_t r = i;
            while (r < n && s[r] == '`') r++;
            size_t run = r - i;
            size_t k = r, close = n;
            while (k < n) {
                if (s[k] == '`') {
                    size_t t = k;
                    while (t < n && s[t] == '`') t++;
                    if (t - k == run) {
                        close = k;
                        break;
                    }
                    k = t;
                } else {
                    k++;
                }
            }
            if (close < n) {
                const char *a = s + r, *b = s + close;
                if (b - a >= 2 && *a == ' ' && b[-1] == ' ') {
                    int all = 1;
                    for (const char *p = a; p < b; p++)
                        if (*p != ' ') all = 0;
                    if (!all) {
                        a++;
                        b--;
                    }
                }
                for (const char *p = a; p < b; p++) {
                    if (*p == '\n') il_txt(&l, " ", 1, C_MD_CODE, bfx);
                    else il_txt(&l, p, 1, C_MD_CODE, bfx);
                }
                i = close + run;
            } else {
                il_txt(&l, s + i, run, slot, fx);
                i = r;
            }
            continue;
        }
        if (c == '*' || c == '_' || c == '~') {
            size_t r = i;
            while (r < n && (unsigned char)s[r] == c) r++;
            int cnt = (int)(r - i);
            int prev = i ? (unsigned char)s[i - 1] : 0;
            int next = r < n ? (unsigned char)s[r] : 0;
            int lf = !is_ws(next) && (!is_punct(next) || is_ws(prev) || is_punct(prev));
            int rf = !is_ws(prev) && (!is_punct(prev) || is_ws(next) || is_punct(next));
            int co, cc;
            if (c == '_') {
                co = lf && (!rf || is_punct(prev));
                cc = rf && (!lf || is_punct(next));
            } else {
                co = lf;
                cc = rf;
            }
            /* 2*3*4 is arithmetic, not emphasis */
            if (c == '*' && isdigit(prev) && isdigit(next)) co = cc = 0;
            if (c == '~' && cnt != 2) co = cc = 0;
            if (hcode || (!co && !cc)) {
                il_txt(&l, s + i, (size_t)cnt, slot, fx);
            } else {
                item_t *t = il_push(&l);
                t->kind = IT_DELIM;
                t->ch = (char)c;
                t->cnt = t->orig = cnt;
                t->can_open = co;
                t->can_close = cc;
                t->slot = slot;
                t->fx = fx;
            }
            i = r;
            continue;
        }
        if ((c == '[' || (c == '!' && i + 1 < n && s[i + 1] == '[')) && depth < 4) {
            int img = c == '!';
            size_t ob = img ? i + 1 : i;
            if (!brackets) brackets = bracket_map(s, n);
            size_t cb = brackets[ob];
            if (cb < n && cb + 1 < n && s[cb + 1] == '(') {
                size_t cp = match_bracket(s, n, cb + 1, '(', ')');
                if (cp < n) {
                    /* the destination, without a title or <> */
                    const char *u = s + cb + 2, *ue = s + cp;
                    while (u < ue && *u == ' ') u++;
                    const char *sp = u;
                    if (*u == '<') {
                        const char *gt = memchr(u, '>', (size_t)(ue - u));
                        if (gt) {
                            u++;
                            sp = gt;
                        }
                    } else {
                        while (sp < ue && *sp != ' ') sp++;
                    }
                    char *url = xstrndup(u, (size_t)(sp - u));
                    const char *t = s + ob + 1;
                    size_t tn = cb - ob - 1;
                    if (img) il_txt(&l, "image: ", 7, C_DIM, bfx);
                    ilist_t sub;
                    il_init(&sub);
                    inline_parse(t, tn, C_MD_LINK, bfx | hfx | FX_UNDERLINE, &sub, depth + 1);
                    if (!sub.n && img) il_txt(&l, "(no description)", 16, C_MD_LINK, bfx);
                    il_move(&l, &sub);
                    int same = strlen(url) == tn && !strncmp(url, t, tn);
                    if (!same && strlen(url) > 7 && tn == strlen(url) - 7 && str_starts(url, "mailto:") &&
                        !strncmp(url + 7, t, tn))
                        same = 1;
                    if (*url && url[0] != '#' && !same) {
                        il_txt(&l, " (", 2, C_DIM, bfx);
                        il_txt(&l, url, strlen(url), C_DIM, bfx);
                        il_txt(&l, ")", 1, C_DIM, bfx);
                    }
                    il_free(&sub);
                    free(url);
                    i = cp + 1;
                    continue;
                }
            }
            il_txt(&l, s + i, 1, slot, fx);
            i++;
            continue;
        }
        if (c == '<') {
            /* autolink */
            size_t gt = i + 1;
            while (gt < n && s[gt] != '>' && s[gt] != ' ' && s[gt] != '\n' && s[gt] != '<') gt++;
            if (gt < n && s[gt] == '>' && gt > i + 1) {
                const char *u = s + i + 1;
                size_t un = gt - i - 1;
                if (memchr(u, ':', un) && (starts(u, un, 0, "http") || starts(u, un, 0, "ftp") ||
                                           starts(u, un, 0, "mailto:") || starts(u, un, 0, "file:"))) {
                    il_txt(&l, u, un, C_URL, bfx);
                    i = gt + 1;
                    continue;
                }
                if (memchr(u, '@', un) && !memchr(u, '/', un)) {
                    il_txt(&l, u, un, C_URL, bfx);
                    i = gt + 1;
                    continue;
                }
            }
            /* inline HTML tags */
            if (i + 1 < n && (isalpha((unsigned char)s[i + 1]) || s[i + 1] == '/' || s[i + 1] == '!')) {
                size_t k = i + 1;
                while (k < n && k - i < 200 && s[k] != '>' && s[k] != '<') k++;
                if (k < n && s[k] == '>') {
                    int close = s[i + 1] == '/';
                    const char *nm = s + i + 1 + close;
                    size_t nn = 0;
                    while (nm + nn < s + k && isalnum((unsigned char)nm[nn])) nn++;
                    char name[16] = "";
                    if (nn < sizeof(name)) {
                        for (size_t q = 0; q < nn; q++) name[q] = (char)tolower((unsigned char)nm[q]);
                        name[nn] = 0;
                    }
                    if (nn && nn < sizeof(name) && known_tag(name) && tag_shape(s, i, k)) {
                        if (!strcmp(name, "br")) il_txt(&l, "\n", 1, slot, fx);
                        else if (!strcmp(name, "b") || !strcmp(name, "strong"))
                            hfx = close ? hfx & ~FX_BOLD : hfx | FX_BOLD;
                        else if (!strcmp(name, "i") || !strcmp(name, "em"))
                            hfx = close ? hfx & ~FX_ITALIC : hfx | FX_ITALIC;
                        else if (!strcmp(name, "u") || !strcmp(name, "ins"))
                            hfx = close ? hfx & ~FX_UNDERLINE : hfx | FX_UNDERLINE;
                        else if (!strcmp(name, "s") || !strcmp(name, "del") || !strcmp(name, "strike"))
                            hfx = close ? hfx & ~FX_STRIKE : hfx | FX_STRIKE;
                        else if (!strcmp(name, "code") || !strcmp(name, "kbd") || !strcmp(name, "tt"))
                            hcode = !close;
                        else if (!strcmp(name, "p") && close) il_txt(&l, "\n", 1, slot, fx);
                        i = k + 1;
                        continue;
                    }
                    if (s[i + 1] == '!') {
                        i = k + 1;
                        continue;
                    }
                }
            }
            il_txt(&l, s + i, 1, slot, fx);
            i++;
            continue;
        }
        if (c == '&') {
            char rep[8];
            size_t k = entity_at(s + i, n - i, rep);
            if (k) {
                il_txt(&l, rep, strlen(rep), slot, fx);
                i += k;
                continue;
            }
        }
        if ((c == 'h' || c == 'w' || c == 'f') && !hcode && url_start(s, n, i)) {
            size_t e = url_end(s, n, i);
            if (e > i + 4) {
                il_txt(&l, s + i, e - i, C_URL, bfx);
                i = e;
                continue;
            }
        }
        /* a run of ordinary bytes */
        size_t k = i + 1;
        while (k < n && !strchr("\n\\`*_~[!<&hwf", s[k])) k++;
        il_txt(&l, s + i, k - i, slot, fx);
        i = k;
    }
    process_emphasis(&l, base, out);
    il_free(&l);
    free(brackets);
}

/* items to flat text */
static void il_flat(const ilist_t *l, flat_t *f)
{
    for (int i = 0; i < l->n; i++) {
        const item_t *t = &l->it[i];
        fl_add(f, l->buf.s + t->off, t->len, t->slot, t->fx);
    }
}

/* inline Markdown s[0..n) wrapped into out */
static void md_inline_lines(const char *s, size_t n, int width, int base, int bfx, rlines_t *out)
{
    ilist_t l;
    il_init(&l);
    inline_parse(s, n, base, bfx, &l, 0);
    flat_t f;
    fl_init(&f);
    il_flat(&l, &f);
    /* no leading spaces on the first line */
    if (f.n) fl_wrap(&f, width, 0, 1, out);
    fl_free(&f);
    il_free(&l);
}

/* ======================================================================
 * blocks
 * ====================================================================== */

static int lead_spaces(const char *s)
{
    int k = 0;
    while (s[k] == ' ') k++;
    return k;
}

static int is_blank(const char *s)
{
    while (*s == ' ') s++;
    return !*s;
}

static int is_think_tag(const char *s)
{
    while (*s == ' ') s++;
    if (strncmp(s, "<think>", 7) && strncmp(s, "</think>", 8)) return 0;
    s += s[1] == '/' ? 8 : 7;
    while (*s == ' ') s++;
    return !*s;
}

/* a fence opening: its char, length, indent and language */
static int fence_open(const char *s, char *ch, int *len, int *ind, char *lang, size_t lsz)
{
    int k = lead_spaces(s);
    if (k > 3) return 0;
    char c = s[k];
    if (c != '`' && c != '~') return 0;
    int r = k;
    while (s[r] == c) r++;
    if (r - k < 3) return 0;
    const char *info = s + r;
    if (c == '`' && strchr(info, '`')) return 0;
    while (*info == ' ') info++;
    size_t q = 0;
    while (info[q] && info[q] != ' ' && info[q] != '{' && q + 1 < lsz) {
        lang[q] = (char)tolower((unsigned char)info[q]);
        q++;
    }
    lang[q] = 0;
    *ch = c;
    *len = r - k;
    *ind = k;
    return 1;
}

static int fence_close(const char *s, char ch, int len)
{
    int k = lead_spaces(s);
    if (k > 3) return 0;
    int r = k;
    while (s[r] == ch) r++;
    if (r - k < len) return 0;
    while (s[r] == ' ') r++;
    return !s[r];
}

static int atx_level(const char *s)
{
    int k = lead_spaces(s);
    if (k > 3) return 0;
    int h = 0;
    while (s[k + h] == '#') h++;
    if (h < 1 || h > 6) return 0;
    char c = s[k + h];
    return c == ' ' || c == 0 ? h : 0;
}

static int is_hr(const char *s)
{
    int k = lead_spaces(s);
    if (k > 3) return 0;
    char c = s[k];
    if (c != '-' && c != '*' && c != '_') return 0;
    int cnt = 0;
    for (const char *p = s + k; *p; p++) {
        if (*p == c) cnt++;
        else if (*p != ' ') return 0;
    }
    return cnt >= 3;
}

static int setext_level(const char *s)
{
    int k = lead_spaces(s);
    if (k > 3) return 0;
    char c = s[k];
    if (c != '=' && c != '-') return 0;
    const char *p = s + k;
    while (*p == c) p++;
    while (*p == ' ') p++;
    if (*p) return 0;
    return c == '=' ? 1 : 2;
}

typedef struct {
    int ordered;
    long num;
    char delim;     /* '.' or ')' for ordered, the bullet char otherwise */
    int indent;     /* spaces before the marker */
    int content;    /* column where the content starts */
} marker_t;

static int list_marker(const char *s, marker_t *m)
{
    int k = lead_spaces(s);
    if (k > 3) return 0;
    const char *p = s + k;
    int mlen;
    if (*p == '-' || *p == '*' || *p == '+') {
        if (p[1] != ' ' && p[1] != 0) return 0;
        m->ordered = 0;
        m->delim = *p;
        mlen = 1;
    } else if (isdigit((unsigned char)*p)) {
        int d = 0;
        while (isdigit((unsigned char)p[d]) && d < 9) d++;
        if (p[d] != '.' && p[d] != ')') return 0;
        if (p[d + 1] != ' ' && p[d + 1] != 0) return 0;
        m->ordered = 1;
        m->num = strtol(p, NULL, 10);
        m->delim = p[d];
        mlen = d + 1;
    } else {
        return 0;
    }
    m->indent = k;
    int sp = 0;
    while (p[mlen + sp] == ' ') sp++;
    if (!p[mlen + sp]) sp = 1;       /* empty item */
    else if (sp > 4) sp = 1;         /* indented code inside the item */
    m->content = k + mlen + sp;
    return 1;
}

static int same_list(const marker_t *a, const marker_t *b)
{
    return a->ordered == b->ordered && (a->ordered ? a->delim == b->delim : 1);
}

static int table_sep(const char *s, int *ncols, char *align, int maxc)
{
    const char *p = s;
    while (*p == ' ') p++;
    if (!strchr(p, '-')) return 0;
    if (!strchr(p, '|') && !strchr(p, ':')) return 0;
    if (*p == '|') p++;
    int n = 0;
    for (;;) {
        while (*p == ' ') p++;
        if (!*p) break;
        int left = 0, right = 0, dashes = 0;
        if (*p == ':') {
            left = 1;
            p++;
        }
        while (*p == '-') {
            dashes++;
            p++;
        }
        if (*p == ':') {
            right = 1;
            p++;
        }
        while (*p == ' ') p++;
        if (!dashes) return 0;
        if (n < maxc) align[n] = left && right ? 'c' : right ? 'r' : 'l';
        n++;
        if (*p == '|') {
            p++;
            continue;
        }
        if (*p) return 0;
        break;
    }
    *ncols = n;
    return n > 0;
}

/* split a table row into cells (trimmed, pipes in code spans and escaped
 * pipes kept) */
static void table_cells(const char *s, strlist *cells)
{
    const char *p = s;
    while (*p == ' ') p++;
    if (*p == '|') p++;
    strbuf b;
    sb_init(&b);
    int code = 0;
    for (; *p; p++) {
        if (*p == '\\' && p[1] == '|') {
            sb_addc(&b, '|');
            p++;
            continue;
        }
        if (*p == '`') code = !code;
        if (*p == '|' && !code) {
            char *c = sb_steal(&b);
            sl_push_own(cells, str_trim(c));
            continue;
        }
        sb_addc(&b, *p);
    }
    char *c = sb_steal(&b);
    str_trim(c);
    if (*c || !cells->n) sl_push_own(cells, c);
    else free(c);
}

static int is_table_start(char **ln, int i, int n)
{
    if (i + 1 >= n || !strchr(ln[i], '|')) return 0;
    int nc;
    char al[64];
    return table_sep(ln[i + 1], &nc, al, 64);
}

static int starts_block(char **ln, int i, int n)
{
    const char *s = ln[i];
    char ch, lang[32];
    int len, ind;
    marker_t m;
    if (is_blank(s) || atx_level(s) || is_hr(s) || fence_open(s, &ch, &len, &ind, lang, sizeof(lang)))
        return 1;
    int k = lead_spaces(s);
    if (k <= 3 && s[k] == '>') return 1;
    if (list_marker(s, &m)) {
        /* an empty item does not interrupt a paragraph */
        return (size_t)m.content < strlen(s);
    }
    if (is_table_start(ln, i, n)) return 1;
    if (is_think_tag(s)) return 1;
    return 0;
}

#define MAX_NEST 32
static void md_blocks(char **ln, int n, int width, int base, rlines_t *out, int depth);

/* each line of src into out with a prefix in front (first line pfx1, the
 * others pfx2) */
static void prefix_lines(rlines_t *src, const rline_t *pfx1, const rline_t *pfx2, rlines_t *out)
{
    for (int i = 0; i < src->n; i++) {
        rline_t *l = rl_add(out, src->v[i].bg);
        l->cont = src->v[i].cont;
        rl_cat(l, i == 0 ? pfx1 : pfx2);
        rl_cat(l, &src->v[i]);
    }
}

static void render_table(char **ln, int start, int end, int width, int base, rlines_t *out)
{
    int nc = 0;
    int maxc = (int)strlen(ln[start + 1]) + 1;
    char *align = xcalloc((size_t)maxc, 1);
    table_sep(ln[start + 1], &nc, align, maxc);
    /* rows of cells: header, then the body */
    int nrows = end - start - 1;
    strlist *rows = xcalloc((size_t)nrows, sizeof(strlist));
    int r = 0;
    for (int i = start; i < end; i++) {
        if (i == start + 1) continue;
        sl_init(&rows[r]);
        table_cells(ln[i], &rows[r]);
        r++;
    }
    /* cell contents as flat text */
    int ncells = nrows * nc;
    flat_t *cell = xcalloc((size_t)ncells, sizeof(flat_t));
    int *natw = xcalloc((size_t)nc, sizeof(int));
    for (int y = 0; y < nrows; y++)
        for (int x = 0; x < nc; x++) {
            flat_t *f = &cell[y * nc + x];
            fl_init(f);
            if ((size_t)x >= rows[y].n) continue;
            const char *t = rows[y].v[x];
            ilist_t il;
            il_init(&il);
            inline_parse(t, strlen(t), base, y == 0 ? FX_BOLD : 0, &il, 0);
            il_flat(&il, f);
            il_free(&il);
            /* natural width: the widest hard line */
            int w = 0;
            size_t a = 0;
            for (size_t k = 0; k <= f->n; k++) {
                if (k == f->n || f->s[k] == '\n') {
                    int ww = u8_width_n(f->s + a, k - a);
                    if (ww > w) w = ww;
                    a = k + 1;
                }
            }
            if (w > natw[x]) natw[x] = w;
        }
    int frame = 3 * nc + 1;
    int avail = width - frame;
    if (avail < 6 * nc) {
        /* too narrow for a grid: "header: value" lines per row */
        for (int y = nrows > 1 ? 1 : 0; y < nrows; y++) {
            if (y > 1) rl_add(out, 0);
            for (int x = 0; x < nc; x++) {
                flat_t f;
                fl_init(&f);
                const flat_t *h = &cell[x];
                for (size_t k = 0; k < h->n; k++) fl_add(&f, h->s + k, 1, h->slot[k], h->fx[k]);
                if (y) fl_add(&f, ": ", 2, base, FX_BOLD);
                const flat_t *v = &cell[y * nc + x];
                for (size_t k = 0; y && k < v->n; k++) fl_add(&f, v->s + k, 1, v->slot[k], v->fx[k]);
                if (f.n) fl_wrap(&f, width, 0, 1, out);
                fl_free(&f);
            }
        }
    } else {
        int *cw = xcalloc((size_t)nc, sizeof(int));
        int sum = 0;
        for (int x = 0; x < nc; x++) {
            cw[x] = natw[x] < 1 ? 1 : natw[x];
            sum += cw[x];
        }
        while (sum > avail) {
            int wi = 0;
            for (int x = 1; x < nc; x++)
                if (cw[x] > cw[wi]) wi = x;
            if (cw[wi] <= 2) break;
            cw[wi]--;
            sum--;
        }
        const char *cross = !strcmp(G.h, "-") ? "+" : "\xe2\x94\xbc";
        /* a border line: left, fill, joint, right */
#define BORDER(lg, jg, rg)                                                         \
    do {                                                                           \
        rline_t *bl = rl_add(out, 0);                                              \
        rl_spans(bl, lg, C_MD_TABLE, 0);                                           \
        for (int x = 0; x < nc; x++) {                                             \
            for (int q = 0; q < cw[x] + 2; q++) rl_spans(bl, G.h, C_MD_TABLE, 0);  \
            rl_spans(bl, x + 1 < nc ? jg : rg, C_MD_TABLE, 0);                     \
        }                                                                          \
    } while (0)
        BORDER(G.tl, G.tt, G.tr);
        for (int y = 0; y < nrows; y++) {
            rlines_t *cl = xcalloc((size_t)nc, sizeof(rlines_t));
            int h = 1;
            for (int x = 0; x < nc; x++) {
                rl_init(&cl[x]);
                if (cell[y * nc + x].n) fl_wrap(&cell[y * nc + x], cw[x], 0, 1, &cl[x]);
                if (cl[x].n > h) h = cl[x].n;
            }
            for (int k = 0; k < h; k++) {
                rline_t *ol = rl_add(out, 0);
                ol->cont = k > 0;
                rl_spans(ol, G.v, C_MD_TABLE, 0);
                for (int x = 0; x < nc; x++) {
                    rl_pad(ol, 1, base);
                    int w = k < cl[x].n ? rl_width(&cl[x].v[k]) : 0;
                    int gap = cw[x] - w, lp = 0;
                    char a = x < 64 ? align[x] : 'l';
                    if (a == 'r') lp = gap;
                    else if (a == 'c') lp = gap / 2;
                    rl_pad(ol, lp, base);
                    if (k < cl[x].n) rl_cat(ol, &cl[x].v[k]);
                    rl_pad(ol, gap - lp + 1, base);
                    rl_spans(ol, G.v, C_MD_TABLE, 0);
                }
            }
            for (int x = 0; x < nc; x++) rl_free(&cl[x]);
            free(cl);
            if (y == 0 && nrows > 1) BORDER(G.lt, cross, G.rt);
        }
        BORDER(G.bl, G.bt, G.br);
#undef BORDER
        free(cw);
    }
    for (int i = 0; i < ncells; i++) fl_free(&cell[i]);
    free(cell);
    free(natw);
    for (int y = 0; y < nrows; y++) sl_free(&rows[y]);
    free(rows);
    free(align);
}

static void render_heading(const char *t, size_t tn, int level, int width, rlines_t *out)
{
    int slot = level == 1 ? C_MD_H1 : level == 2 ? C_MD_H2 : C_MD_H3;
    md_inline_lines(t, tn, width, slot, FX_BOLD, out);
}

static void md_blocks(char **ln, int n, int width, int base, rlines_t *out, int depth)
{
    if (depth > MAX_NEST) {
        /* nobody writes this; a model that repeats itself does, and the
         * recursion would use up the stack */
        flat_t f;
        fl_init(&f);
        for (int k = 0; k < n; k++) {
            if (k) fl_add(&f, "\n", 1, base, 0);
            fl_add(&f, ln[k], strlen(ln[k]), base, 0);
        }
        if (f.n) fl_wrap(&f, width, 0, 1, out);
        fl_free(&f);
        return;
    }
    if (width < 1) width = 1;
    int start_n = out->n;
    int need_blank = 0;
#define BLOCK_START()                                                      \
    do {                                                                   \
        if (need_blank && out->n > start_n) rl_add(out, 0);                \
        need_blank = 0;                                                    \
    } while (0)
    int i = 0;
    while (i < n) {
        const char *s = ln[i];
        if (is_blank(s)) {
            need_blank = 1;
            i++;
            continue;
        }
        if (is_think_tag(s)) {
            i++;
            continue;
        }
        /* fenced code */
        char fch, lang[32];
        int flen, find;
        if (fence_open(s, &fch, &flen, &find, lang, sizeof(lang))) {
            BLOCK_START();
            int j = i + 1;
            strlist code;
            sl_init(&code);
            while (j < n && !fence_close(ln[j], fch, flen)) {
                const char *c = ln[j];
                int k = 0;
                while (k < find && c[k] == ' ') k++;
                sl_push(&code, c + k);
                j++;
            }
            if (*lang && width >= 4) {
                rline_t *l = rl_add(out, C_MD_CODEBLOCK);
                rl_pad(l, 1, C_MD_CODEBLOCK);
                int lw = width - 1;
                size_t fit = u8_fit(lang, lw, NULL);
                rl_span(l, lang, fit, C_MD_CODELANG, 0);
            }
            if (code.n) code_lines(code.v, (int)code.n, lang, width, 1, 0, 1, out);
            else rl_add(out, C_MD_CODEBLOCK);
            sl_free(&code);
            i = j < n ? j + 1 : j;
            continue;
        }
        /* ATX heading */
        int h = atx_level(s);
        if (h) {
            BLOCK_START();
            const char *t = s + lead_spaces(s) + h;
            while (*t == ' ') t++;
            size_t tn = strlen(t);
            /* closing #s */
            size_t e = tn;
            while (e && t[e - 1] == ' ') e--;
            size_t q = e;
            while (q && t[q - 1] == '#') q--;
            if (q < e && (q == 0 || t[q - 1] == ' ')) e = q;
            while (e && t[e - 1] == ' ') e--;
            render_heading(t, e, h, width, out);
            i++;
            continue;
        }
        if (is_hr(s)) {
            BLOCK_START();
            rline_t *l = rl_add(out, 0);
            for (int k = 0; k < width; k++) rl_spans(l, G.hbar, C_MD_RULE, 0);
            i++;
            continue;
        }
        /* block quote */
        int ls = lead_spaces(s);
        if (ls <= 3 && s[ls] == '>') {
            BLOCK_START();
            strlist q;
            sl_init(&q);
            int j = i;
            while (j < n) {
                const char *c = ln[j];
                int k = lead_spaces(c);
                if (k <= 3 && c[k] == '>') {
                    k++;
                    if (c[k] == ' ') k++;
                    sl_push(&q, c + k);
                } else if (!is_blank(c) && q.n && !is_blank(q.v[q.n - 1]) && !starts_block(ln, j, n)) {
                    sl_push(&q, c); /* lazy continuation */
                } else {
                    break;
                }
                j++;
            }
            rline_t pfx;
            memset(&pfx, 0, sizeof(pfx));
            pfx.text = xstrdup("");
            int pw = u8_width(G.quote) + 1;
            if (width - pw >= 4) {
                rl_spans(&pfx, G.quote, C_MD_QUOTE, 0);
                rl_spans(&pfx, " ", C_MD_QUOTE, 0);
            } else {
                pw = 0;
            }
            rlines_t tmp;
            rl_init(&tmp);
            md_blocks(q.v, (int)q.n, width - pw, C_MD_QUOTE, &tmp, depth + 1);
            prefix_lines(&tmp, &pfx, &pfx, out);
            rl_free(&tmp);
            line_free(&pfx);
            sl_free(&q);
            i = j;
            continue;
        }
        /* lists */
        marker_t m;
        if (list_marker(s, &m)) {
            BLOCK_START();
            /* collect the items of this list */
            typedef struct {
                marker_t m;
                strlist body;
                int blank_before;
            } litem_t;
            litem_t *items = NULL;
            int nit = 0, capit = 0;
            int j = i;
            marker_t first = m;
            int loose_gap = 0;
            while (j < n) {
                marker_t cm;
                if (!list_marker(ln[j], &cm) || !same_list(&cm, &first)) break;
                if (nit == capit) {
                    capit = capit ? capit * 2 : 8;
                    items = xrealloc(items, (size_t)capit * sizeof(litem_t));
                }
                litem_t *it = &items[nit++];
                it->m = cm;
                it->blank_before = loose_gap;
                sl_init(&it->body);
                const char *c = ln[j];
                int cl = (int)strlen(c);
                sl_push(&it->body, cm.content <= cl ? c + cm.content : "");
                j++;
                int prev_blank = 0;
                while (j < n) {
                    const char *d = ln[j];
                    if (is_blank(d)) {
                        /* belongs to the item only if indented content follows */
                        int k = j;
                        while (k < n && is_blank(ln[k])) k++;
                        if (k < n && lead_spaces(ln[k]) >= cm.content) {
                            for (; j < k; j++) sl_push(&it->body, "");
                            prev_blank = 1;
                            continue;
                        }
                        break;
                    }
                    int ind = lead_spaces(d);
                    if (ind >= cm.content) {
                        sl_push(&it->body, d + cm.content);
                        prev_blank = 0;
                        j++;
                        continue;
                    }
                    marker_t dm;
                    if (prev_blank || list_marker(d, &dm) || starts_block(ln, j, n)) break;
                    /* lazy continuation of the item's paragraph */
                    sl_push(&it->body, d + ind);
                    j++;
                }
                /* blank lines between items */
                int k = j;
                while (k < n && is_blank(ln[k])) k++;
                marker_t nm;
                if (k > j && k < n && list_marker(ln[k], &nm) && same_list(&nm, &first) &&
                    nm.indent < cm.content) {
                    loose_gap = 1;
                    j = k;
                } else {
                    loose_gap = 0;
                }
            }
            /* markers: their width is the widest one */
            char (*mk)[32] = xcalloc((size_t)nit, 32);
            int *mslot = xcalloc((size_t)nit, sizeof(int));
            int mw = 0;
            for (int t = 0; t < nit; t++) {
                litem_t *it = &items[t];
                const char *b0 = it->body.v[0];
                mslot[t] = C_MD_BULLET;
                if (!strncmp(b0, "[ ] ", 4) || !strcmp(b0, "[ ]")) {
                    snprintf(mk[t], 32, "%s", G.ring);
                    memmove(it->body.v[0], b0 + (b0[3] ? 4 : 3), strlen(b0 + (b0[3] ? 4 : 3)) + 1);
                } else if (!strncasecmp(b0, "[x] ", 4) || !strcasecmp(b0, "[x]")) {
                    snprintf(mk[t], 32, "%s", G.check);
                    mslot[t] = C_OK;
                    memmove(it->body.v[0], b0 + (b0[3] ? 4 : 3), strlen(b0 + (b0[3] ? 4 : 3)) + 1);
                } else if (it->m.ordered) {
                    snprintf(mk[t], 32, "%ld%c", it->m.num, it->m.delim);
                } else {
                    snprintf(mk[t], 32, "%s", G.bullet);
                }
                int w = u8_width(mk[t]);
                if (w > mw) mw = w;
            }
            int pw = mw + 1;
            int drop = width - pw < 4;
            for (int t = 0; t < nit; t++) {
                litem_t *it = &items[t];
                if (it->blank_before) rl_add(out, 0);
                rlines_t tmp;
                rl_init(&tmp);
                md_blocks(it->body.v, (int)it->body.n, drop ? width : width - pw, base, &tmp, depth + 1);
                if (!tmp.n) rl_add(&tmp, 0);
                rline_t p1, p2;
                memset(&p1, 0, sizeof(p1));
                memset(&p2, 0, sizeof(p2));
                p1.text = xstrdup("");
                p2.text = xstrdup("");
                if (!drop) {
                    int w = u8_width(mk[t]);
                    if (it->m.ordered) rl_pad(&p1, mw - w, base);
                    rl_spans(&p1, mk[t], mslot[t], 0);
                    if (!it->m.ordered) rl_pad(&p1, mw - w, base);
                    rl_pad(&p1, 1, base);
                    rl_pad(&p2, pw, base);
                }
                prefix_lines(&tmp, &p1, &p2, out);
                line_free(&p1);
                line_free(&p2);
                rl_free(&tmp);
                sl_free(&it->body);
            }
            free(items);
            free(mk);
            free(mslot);
            i = j;
            continue;
        }
        /* tables */
        if (is_table_start(ln, i, n)) {
            BLOCK_START();
            int j = i + 2;
            while (j < n && !is_blank(ln[j]) && strchr(ln[j], '|')) j++;
            render_table(ln, i, j, width, base, out);
            i = j;
            continue;
        }
        /* indented code */
        if (ls >= 4) {
            BLOCK_START();
            strlist code;
            sl_init(&code);
            int j = i, last = i;
            while (j < n && (lead_spaces(ln[j]) >= 4 || is_blank(ln[j]))) {
                if (!is_blank(ln[j])) last = j;
                j++;
            }
            j = last + 1;
            for (int k = i; k < j; k++) sl_push(&code, is_blank(ln[k]) ? "" : ln[k] + 4);
            code_lines(code.v, (int)code.n, NULL, width, 1, 0, 1, out);
            sl_free(&code);
            i = j;
            continue;
        }
        /* a paragraph, maybe a setext heading */
        BLOCK_START();
        strbuf p;
        sb_init(&p);
        int j = i, level = 0;
        while (j < n) {
            const char *c = ln[j];
            if (j > i) {
                int sl = setext_level(c);
                if (sl) {
                    level = sl;
                    j++;
                    break;
                }
                if (starts_block(ln, j, n)) break;
                sb_addc(&p, '\n');
            }
            sb_add(&p, c + lead_spaces(c));
            j++;
        }
        /* trailing spaces of the last line are no hard break */
        while (p.len && p.s[p.len - 1] == ' ') p.s[--p.len] = 0;
        if (level) render_heading(p.s, p.len, level, width, out);
        else md_inline_lines(sb_str(&p), p.len, width, base, 0, out);
        sb_free(&p);
        i = j;
    }
#undef BLOCK_START
}

void md_render(const char *md, int width, int base, rlines_t *out)
{
    if (width < 1) width = 1;
    if (!md || !*md) return;
    char *c = clean_text(md, strlen(md), 4);
    strlist l;
    sl_init(&l);
    split_lines(c, &l);
    /* a trailing newline makes no extra line */
    while (l.n && is_blank(l.v[l.n - 1])) free(l.v[--l.n]);
    md_blocks(l.v, (int)l.n, width, base, out, 0);
    sl_free(&l);
    free(c);
}

/* ======================================================================
 * languages of files
 * ====================================================================== */

const char *lang_for_path(const char *path)
{
    if (!path) return NULL;
    const char *b = path_base(path);
    static const struct {
        const char *name, *lang;
    } names[] = {{"Makefile", "make"},       {"makefile", "make"},     {"GNUmakefile", "make"},
                 {"Dockerfile", "sh"},       {"CMakeLists.txt", "sh"}, {".bashrc", "sh"},
                 {".bash_profile", "sh"},    {".profile", "sh"},       {".zshrc", "sh"},
                 {"PKGBUILD", "sh"},         {".emacs", "elisp"},      {"Cargo.lock", "toml"},
                 {".gitconfig", "ini"},      {"Kconfig", "sh"}};
    for (size_t i = 0; i < ARRAY_LEN(names); i++)
        if (!strcmp(b, names[i].name)) return names[i].lang;
    if (str_starts(b, "Makefile.") || str_starts(b, "Dockerfile")) return !strncmp(b, "Make", 4) ? "make" : "sh";
    const char *dot = strrchr(b, '.');
    if (!dot || dot == b) return NULL;
    const char *e = dot + 1;
    static const struct {
        const char *ext, *lang;
    } exts[] = {
        {"c", "c"},       {"h", "c"},          {"cc", "cpp"},     {"cpp", "cpp"},    {"cxx", "cpp"},
        {"hpp", "cpp"},   {"hh", "cpp"},       {"hxx", "cpp"},    {"cu", "c"},       {"m", "c"},
        {"py", "python"}, {"pyi", "python"},   {"sh", "sh"},      {"bash", "sh"},    {"zsh", "sh"},
        {"ksh", "sh"},    {"ebuild", "sh"},    {"eclass", "sh"},  {"js", "js"},      {"mjs", "js"},
        {"cjs", "js"},    {"jsx", "js"},       {"ts", "ts"},      {"tsx", "ts"},     {"json", "json"},
        {"jsonc", "json"},{"rs", "rust"},      {"go", "go"},      {"java", "java"},  {"kt", "java"},
        {"scala", "java"},{"cs", "java"},      {"swift", "java"}, {"dart", "java"},  {"lua", "lua"},
        {"mk", "make"},   {"mak", "make"},     {"yaml", "yaml"},  {"yml", "yaml"},   {"toml", "toml"},
        {"ini", "ini"},   {"cfg", "ini"},      {"conf", "ini"},   {"sql", "sql"},    {"html", "html"},
        {"htm", "html"},  {"xml", "xml"},      {"svg", "xml"},    {"vue", "html"},   {"diff", "diff"},
        {"patch", "diff"},{"md", "markdown"},  {"markdown", "markdown"}, {"txt", "text"},
        {"el", "elisp"},  {"lisp", "lisp"},    {"scm", "scheme"}, {"clj", "clojure"},{"rkt", "lisp"},
        {"in", "make"},   {"am", "make"},      {"ac", "sh"},      {"properties", "ini"},
    };
    for (size_t i = 0; i < ARRAY_LEN(exts); i++)
        if (!strcasecmp(e, exts[i].ext)) return exts[i].lang;
    return NULL;
}
