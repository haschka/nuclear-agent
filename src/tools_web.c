/* tools_web.c - network tools: fetch (HTML as Markdown), download,
 * web_search (DuckDuckGo), sourcegraph (public code search) */
#define _GNU_SOURCE
#include "access.h"
#include "net.h"
#include "tools.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static size_t out_max(void) { return CF.tool_output_max > 0 ? (size_t)CF.tool_output_max : 30000; }

static int secs_arg(json_object *args, int def, int max)
{
    long long t = jint(args, "timeout", def);
    if (t > max * 10) t = (t + 999) / 1000; /* milliseconds */
    if (t <= 0) t = def;
    if (t > max) t = max;
    return (int)t;
}

/* keep the start of a long text, with a note about the rest */
static char *truncate_head(const char *s, size_t max)
{
    size_t n = strlen(s);
    if (n <= max) return xstrdup(s);
    size_t k = max;
    while (k > 0 && ((unsigned char)s[k] & 0xC0) == 0x80) k--;
    const char *nl = memrchr(s, '\n', k);
    if (nl && (size_t)(nl - s) > k / 2) k = (size_t)(nl - s) + 1;
    return xasprintf("%.*s\n\n[... truncated: %zu more bytes not shown ...]", (int)k, s, n - k);
}

/* ======================================================================
 * HTML to Markdown
 * ====================================================================== */

static void put_utf8(strbuf *b, unsigned long cp)
{
    char t[4];
    if (cp < 0x80) {
        sb_addc(b, (char)cp);
    } else if (cp < 0x800) {
        t[0] = (char)(0xC0 | (cp >> 6));
        t[1] = (char)(0x80 | (cp & 0x3F));
        sb_addn(b, t, 2);
    } else if (cp < 0x10000) {
        t[0] = (char)(0xE0 | (cp >> 12));
        t[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[2] = (char)(0x80 | (cp & 0x3F));
        sb_addn(b, t, 3);
    } else {
        t[0] = (char)(0xF0 | (cp >> 18));
        t[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        t[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        t[3] = (char)(0x80 | (cp & 0x3F));
        sb_addn(b, t, 4);
    }
}

/* decode the entity at s (s[0] == '&'); returns bytes consumed, 0 if it
 * is not one */
static size_t entity(const char *s, strbuf *b)
{
    static const struct {
        const char *n;
        unsigned long cp;
    } ents[] = {{"amp", '&'},       {"lt", '<'},         {"gt", '>'},        {"quot", '"'},
                {"apos", '\''},     {"nbsp", ' '},       {"ensp", ' '},      {"emsp", ' '},
                {"thinsp", ' '},    {"auml", 0xE4},      {"ouml", 0xF6},     {"uuml", 0xFC},
                {"Auml", 0xC4},     {"Ouml", 0xD6},      {"Uuml", 0xDC},     {"szlig", 0xDF},
                {"eacute", 0xE9},   {"egrave", 0xE8},    {"aacute", 0xE1},   {"agrave", 0xE0},
                {"ccedil", 0xE7},   {"ntilde", 0xF1},    {"oacute", 0xF3},   {"iacute", 0xED},
                {"uacute", 0xFA},   {"ndash", 0x2013},   {"mdash", 0x2014},  {"hellip", 0x2026},
                {"lsquo", 0x2018},  {"rsquo", 0x2019},   {"ldquo", 0x201C},  {"rdquo", 0x201D},
                {"bdquo", 0x201E},  {"laquo", 0xAB},     {"raquo", 0xBB},    {"euro", 0x20AC},
                {"pound", 0xA3},    {"yen", 0xA5},       {"cent", 0xA2},     {"copy", 0xA9},
                {"reg", 0xAE},      {"trade", 0x2122},   {"middot", 0xB7},   {"bull", 0x2022},
                {"deg", 0xB0},      {"plusmn", 0xB1},    {"times", 0xD7},    {"divide", 0xF7},
                {"rarr", 0x2192},   {"larr", 0x2190},    {"uarr", 0x2191},   {"darr", 0x2193},
                {"harr", 0x2194},   {"le", 0x2264},      {"ge", 0x2265},     {"ne", 0x2260},
                {"sect", 0xA7},     {"para", 0xB6},      {"shy", 0},         {"zwj", 0},
                {"zwnj", 0},        {"lrm", 0},          {"rlm", 0},         {"micro", 0xB5},
                {"frac12", 0xBD},   {"frac14", 0xBC},    {"alpha", 0x3B1},   {"beta", 0x3B2},
                {"lambda", 0x3BB},  {"mu", 0x3BC},       {"pi", 0x3C0},      {"sigma", 0x3C3},
                {"infin", 0x221E},  {"minus", 0x2212},   {"prime", 0x2032},  {"dagger", 0x2020},
                {"hearts", 0x2665}, {"check", 0x2713}};
    const char *semi = s + 1;
    while (*semi && *semi != ';' && semi - s <= 12 && (isalnum((unsigned char)*semi) || *semi == '#'))
        semi++;
    if (*semi != ';') return 0;
    size_t n = (size_t)(semi - s - 1);
    const char *name = s + 1;
    if (n > 1 && name[0] == '#') {
        unsigned long cp = (name[1] == 'x' || name[1] == 'X') ? strtoul(name + 2, NULL, 16)
                                                              : strtoul(name + 1, NULL, 10);
        if (cp == 0xA0) cp = ' ';
        if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF) || cp == 0) cp = 0xFFFD;
        if (cp >= 0x20 || cp == '\n' || cp == '\t') put_utf8(b, cp);
        return n + 2;
    }
    for (size_t i = 0; i < ARRAY_LEN(ents); i++)
        if (strlen(ents[i].n) == n && !strncmp(ents[i].n, name, n)) {
            if (ents[i].cp) put_utf8(b, ents[i].cp);
            return n + 2;
        }
    return 0;
}

static char *decode_entities(const char *s, size_t n)
{
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < n;) {
        if (s[i] == '&') {
            char *tmp = xstrndup(s + i, n - i < 16 ? n - i : 16);
            size_t k = entity(tmp, &b);
            free(tmp);
            if (k) {
                i += k;
                continue;
            }
        }
        sb_addc(&b, s[i++]);
    }
    return sb_steal(&b);
}

/* value of attribute name in the tag text (between < and >), malloc'd */
static char *tag_attr(const char *tag, size_t len, const char *name)
{
    size_t nl = strlen(name);
    const char *e = tag + len;
    const char *p = tag;
    /* skip the tag name */
    while (p < e && !isspace((unsigned char)*p) && *p != '>') p++;
    while (p < e) {
        while (p < e && (isspace((unsigned char)*p) || *p == '/')) p++;
        const char *an = p;
        while (p < e && !isspace((unsigned char)*p) && *p != '=' && *p != '>' && *p != '/') p++;
        size_t al = (size_t)(p - an);
        while (p < e && isspace((unsigned char)*p)) p++;
        const char *v = NULL;
        size_t vl = 0;
        if (p < e && *p == '=') {
            p++;
            while (p < e && isspace((unsigned char)*p)) p++;
            if (p < e && (*p == '"' || *p == '\'')) {
                char q = *p++;
                v = p;
                while (p < e && *p != q) p++;
                vl = (size_t)(p - v);
                if (p < e) p++;
            } else {
                v = p;
                while (p < e && !isspace((unsigned char)*p) && *p != '>') p++;
                vl = (size_t)(p - v);
            }
        }
        if (al == nl && !strncasecmp(an, name, nl)) return v ? decode_entities(v, vl) : xstrdup("");
        if (!al) p++;
    }
    return NULL;
}

/* absolute URL for href on a page at base */
static char *abs_url(const char *base, const char *href)
{
    while (*href && isspace((unsigned char)*href)) href++;
    if (!*href || href[0] == '#') return NULL;
    if (!strncasecmp(href, "javascript:", 11) || !strncasecmp(href, "data:", 5)) return NULL;
    if (strstr(href, "://") || !strncasecmp(href, "mailto:", 7) || !strncasecmp(href, "tel:", 4))
        return xstrdup(href);
    if (!base || !strstr(base, "://")) return xstrdup(href);
    const char *hs = strstr(base, "://") + 3;
    const char *pathp = strchr(hs, '/');
    size_t origin = pathp ? (size_t)(pathp - base) : strlen(base);
    if (href[0] == '/' && href[1] == '/') {
        size_t sch = (size_t)(strstr(base, "://") - base);
        return xasprintf("%.*s:%s", (int)sch, base, href);
    }
    if (href[0] == '/') return xasprintf("%.*s%s", (int)origin, base, href);
    /* relative to the directory of base (without query) */
    size_t blen = strcspn(base, "?#");
    const char *last = NULL;
    for (const char *p = base + origin; p < base + blen; p++)
        if (*p == '/') last = p;
    if (!last) return xasprintf("%.*s/%s", (int)origin, base, href);
    return xasprintf("%.*s%s", (int)(last - base + 1), base, href);
}

typedef struct {
    strbuf o;
    int pre;          /* inside <pre> */
    int keep_urls;
    /* lists */
    int ltype[16], lcount[16], ldepth;
    /* links */
    char *href;
    size_t link_start;
    int in_link;
    /* tables */
    int in_table, row_cells, first_row_cols, rows, in_cell;
    int code_inline;
} h2m;

static int at_line_start(const strbuf *o) { return !o->len || o->s[o->len - 1] == '\n'; }

static void ensure_nl(h2m *h, int n)
{
    /* make the output end with n newlines (at least) */
    if (!h->o.len) return;
    int have = 0;
    for (size_t i = h->o.len; i > 0 && h->o.s[i - 1] == '\n' && have < n; i--) have++;
    /* drop trailing spaces of the line first */
    while (h->o.len && h->o.s[h->o.len - 1] == ' ') h->o.s[--h->o.len] = 0;
    have = 0;
    for (size_t i = h->o.len; i > 0 && h->o.s[i - 1] == '\n'; i--) have++;
    while (have++ < n) sb_addc(&h->o, '\n');
}

static void add_text(h2m *h, const char *s, size_t n)
{
    char *t = decode_entities(s, n);
    if (h->pre) {
        sb_add(&h->o, t);
        free(t);
        return;
    }
    for (char *p = t; *p; p++) {
        unsigned char ch = (unsigned char)*p;
        if (isspace(ch)) {
            if (at_line_start(&h->o)) continue;
            if (h->o.s[h->o.len - 1] == ' ') continue;
            sb_addc(&h->o, ' ');
        } else {
            if (h->in_table && ch == '|') sb_addc(&h->o, '\\');
            sb_addc(&h->o, (char)ch);
        }
    }
    free(t);
}

/* find the end of an element named name starting the search at p; returns
 * the position after its closing tag (or end of input) */
static const char *skip_element(const char *p, const char *name)
{
    size_t nl = strlen(name);
    for (const char *q = p; (q = strchr(q, '<')); q++) {
        if (q[1] == '/' && !strncasecmp(q + 2, name, nl) &&
            !isalnum((unsigned char)q[2 + nl])) {
            const char *gt = strchr(q, '>');
            return gt ? gt + 1 : q + strlen(q);
        }
    }
    return p + strlen(p);
}

static char *convert(const char *html, const char *base, int keep_urls)
{
    h2m h;
    memset(&h, 0, sizeof(h));
    sb_init(&h.o);
    h.keep_urls = keep_urls;
    char *title = NULL;
    const char *p = html;
    while (*p) {
        if (*p != '<') {
            const char *lt = strchr(p, '<');
            size_t n = lt ? (size_t)(lt - p) : strlen(p);
            add_text(&h, p, n);
            p += n;
            continue;
        }
        if (!strncmp(p, "<!--", 4)) {
            const char *e = strstr(p + 4, "-->");
            p = e ? e + 3 : p + strlen(p);
            continue;
        }
        if (p[1] == '!' || p[1] == '?') {
            const char *e = strchr(p, '>');
            p = e ? e + 1 : p + strlen(p);
            continue;
        }
        int closing = p[1] == '/';
        const char *nm = p + 1 + closing;
        if (!isalpha((unsigned char)*nm)) {
            add_text(&h, p, 1);
            p++;
            continue;
        }
        const char *ne = nm;
        while (isalnum((unsigned char)*ne)) ne++;
        char name[16];
        size_t nlen = (size_t)(ne - nm) < sizeof(name) - 1 ? (size_t)(ne - nm) : sizeof(name) - 1;
        for (size_t i = 0; i < nlen; i++) name[i] = (char)tolower((unsigned char)nm[i]);
        name[nlen] = 0;
        /* the end of the tag, quotes respected */
        const char *e = ne;
        char q = 0;
        while (*e && (q || *e != '>')) {
            if (q) {
                if (*e == q) q = 0;
            } else if (*e == '"' || *e == '\'') {
                q = *e;
            }
            e++;
        }
        const char *tag = p + 1;
        size_t taglen = (size_t)(e - tag);
        const char *after = *e ? e + 1 : e;
        int selfclose = taglen && tag[taglen - 1] == '/';

        /* elements dropped with their content */
        static const char *const drop[] = {"script", "style", "noscript", "svg", "nav",
                                           "footer", "template", "iframe", "select", "canvas",
                                           "object", "button", NULL};
        int dropped = 0;
        for (int i = 0; drop[i]; i++)
            if (!strcmp(name, drop[i])) dropped = 1;
        if (!closing && !selfclose && (dropped || !strcmp(name, "head") || !strcmp(name, "title"))) {
            const char *end = skip_element(after, name);
            if (!strcmp(name, "head") || !strcmp(name, "title")) {
                /* keep the title */
                const char *t = !strcmp(name, "title") ? after : NULL;
                if (!t) {
                    for (const char *s = after; s < end && (s = strchr(s, '<')) && s < end; s++)
                        if (!strncasecmp(s, "<title", 6)) {
                            const char *g = strchr(s, '>');
                            if (g && g < end) t = g + 1;
                            break;
                        }
                }
                if (t && !title) {
                    const char *te = t;
                    while (*te && strncasecmp(te, "</title", 7)) te++;
                    char *raw = decode_entities(t, (size_t)(te - t));
                    str_trim(raw);
                    for (char *c = raw; *c; c++)
                        if (isspace((unsigned char)*c)) *c = ' ';
                    if (*raw) title = raw;
                    else free(raw);
                }
            }
            p = end;
            continue;
        }
        if (dropped) {
            p = after;
            continue;
        }

        if (name[0] == 'h' && name[1] >= '1' && name[1] <= '6' && !name[2]) {
            ensure_nl(&h, 2);
            if (!closing) {
                for (int i = 0; i < name[1] - '0'; i++) sb_addc(&h.o, '#');
                sb_addc(&h.o, ' ');
            }
        } else if (!strcmp(name, "p") || !strcmp(name, "div") || !strcmp(name, "section") ||
                   !strcmp(name, "article") || !strcmp(name, "header") || !strcmp(name, "main") ||
                   !strcmp(name, "aside") || !strcmp(name, "figure") || !strcmp(name, "dl") ||
                   !strcmp(name, "address") || !strcmp(name, "form") || !strcmp(name, "details")) {
            if (h.in_table) {
                if (!at_line_start(&h.o) && h.o.s[h.o.len - 1] != ' ') sb_addc(&h.o, ' ');
            } else if (!strcmp(name, "div")) {
                ensure_nl(&h, 1);
            } else {
                ensure_nl(&h, 2);
            }
        } else if (!strcmp(name, "br")) {
            if (h.in_table) sb_addc(&h.o, ' ');
            else {
                while (h.o.len && h.o.s[h.o.len - 1] == ' ') h.o.s[--h.o.len] = 0;
                sb_addc(&h.o, '\n');
            }
        } else if (!strcmp(name, "hr")) {
            ensure_nl(&h, 2);
            sb_add(&h.o, "---\n\n");
        } else if (!strcmp(name, "dt") || !strcmp(name, "dd") || !strcmp(name, "summary") ||
                   !strcmp(name, "figcaption") || !strcmp(name, "caption")) {
            ensure_nl(&h, 1);
            if (!closing && !strcmp(name, "dd")) sb_add(&h.o, "  ");
        } else if (!strcmp(name, "blockquote")) {
            ensure_nl(&h, 2);
            if (!closing) sb_add(&h.o, "> ");
        } else if (!strcmp(name, "ul") || !strcmp(name, "ol") || !strcmp(name, "menu")) {
            if (!closing) {
                if (h.ldepth < 16) {
                    h.ltype[h.ldepth] = name[0] == 'o';
                    h.lcount[h.ldepth] = 0;
                }
                h.ldepth++;
                ensure_nl(&h, h.ldepth == 1 ? 2 : 1);
            } else {
                if (h.ldepth) h.ldepth--;
                ensure_nl(&h, h.ldepth ? 1 : 2);
            }
        } else if (!strcmp(name, "li")) {
            if (!closing) {
                ensure_nl(&h, 1);
                int d = h.ldepth ? h.ldepth - 1 : 0;
                for (int i = 0; i < d && i < 15; i++) sb_add(&h.o, "  ");
                if (h.ldepth && d < 16 && h.ltype[d]) sb_printf(&h.o, "%d. ", ++h.lcount[d]);
                else sb_add(&h.o, "- ");
            }
        } else if (!strcmp(name, "pre")) {
            if (!closing) {
                ensure_nl(&h, 2);
                sb_add(&h.o, "```\n");
                h.pre++;
            } else if (h.pre) {
                h.pre--;
                if (!at_line_start(&h.o)) sb_addc(&h.o, '\n');
                sb_add(&h.o, "```\n\n");
            }
        } else if (!strcmp(name, "code") || !strcmp(name, "kbd") || !strcmp(name, "samp") ||
                   !strcmp(name, "tt")) {
            if (!h.pre) sb_addc(&h.o, '`');
        } else if (!strcmp(name, "strong") || !strcmp(name, "b")) {
            if (!h.pre && keep_urls) sb_add(&h.o, "**");
        } else if (!strcmp(name, "em") || !strcmp(name, "i")) {
            if (!h.pre && keep_urls) sb_addc(&h.o, '*');
        } else if (!strcmp(name, "a")) {
            if (!closing) {
                free(h.href);
                char *href = tag_attr(tag, taglen, "href");
                h.href = href ? abs_url(base, href) : NULL;
                free(href);
                h.link_start = h.o.len;
                h.in_link = 1;
            } else if (h.in_link) {
                h.in_link = 0;
                char *text = xstrdup(h.o.s ? h.o.s + h.link_start : "");
                str_trim(text);
                if (*text && h.href && keep_urls && strcmp(text, h.href)) {
                    h.o.len = h.link_start;
                    if (h.o.s) h.o.s[h.o.len] = 0;
                    sb_printf(&h.o, "[%s](%s)", text, h.href);
                }
                free(text);
                free(h.href);
                h.href = NULL;
            }
        } else if (!strcmp(name, "img")) {
            char *alt = tag_attr(tag, taglen, "alt");
            if (alt) {
                str_trim(alt);
                if (*alt) sb_printf(&h.o, "[image: %s]", alt);
                free(alt);
            }
        } else if (!strcmp(name, "table")) {
            if (!closing) {
                ensure_nl(&h, 2);
                h.in_table++;
                h.rows = 0;
                h.first_row_cols = 0;
            } else if (h.in_table) {
                h.in_table--;
                ensure_nl(&h, 2);
            }
        } else if (!strcmp(name, "tr")) {
            if (!closing) {
                ensure_nl(&h, 1);
                h.row_cells = 0;
            } else {
                if (h.row_cells) {
                    while (h.o.len && h.o.s[h.o.len - 1] == ' ') h.o.s[--h.o.len] = 0;
                    sb_add(&h.o, " |\n");
                    if (h.rows == 0) {
                        h.first_row_cols = h.row_cells;
                        for (int i = 0; i < h.row_cells; i++) sb_add(&h.o, "|---");
                        sb_add(&h.o, "|\n");
                    }
                    h.rows++;
                }
                h.row_cells = 0;
            }
        } else if (!strcmp(name, "td") || !strcmp(name, "th")) {
            if (!closing) {
                while (h.o.len && h.o.s[h.o.len - 1] == ' ') h.o.s[--h.o.len] = 0;
                sb_add(&h.o, h.row_cells ? " | " : "| ");
                h.row_cells++;
            }
        }
        p = after;
    }

    /* tidy: trim lines, collapse blank runs */
    strbuf b;
    sb_init(&b);
    if (title) {
        sb_printf(&b, "# %s\n\n", title);
        free(title);
    }
    const char *s = sb_str(&h.o);
    int blank = 2, in_fence = 0;
    while (*s) {
        const char *nl = strchr(s, '\n');
        size_t len = nl ? (size_t)(nl - s) : strlen(s);
        size_t a = 0, z = len;
        if (!in_fence)
            while (z > a && isspace((unsigned char)s[z - 1])) z--;
        int is_blank = !in_fence && z == a;
        if (!strncmp(s, "```", 3)) in_fence = !in_fence;
        if (is_blank && !in_fence) {
            if (blank < 1) sb_addc(&b, '\n');
            blank++;
        } else {
            sb_addn(&b, s + a, z - a);
            sb_addc(&b, '\n');
            blank = 0;
        }
        if (!nl) break;
        s = nl + 1;
    }
    while (b.len && b.s[b.len - 1] == '\n') b.s[--b.len] = 0;
    free(h.href);
    sb_free(&h.o);
    return sb_steal(&b);
}

char *html_to_markdown(const char *html, const char *base_url)
{
    return convert(html ? html : "", base_url, 1);
}

/* ======================================================================
 * fetch
 * ====================================================================== */

static const char *const k_url[] = {"url", "uri", "link", "href", NULL};

static int url_ok(const char *u) { return str_starts(u, "http://") || str_starts(u, "https://"); }

/* the "always allow" pattern for a host: fetch:https://host/... */
static char *host_pattern(const char *tool, const char *url)
{
    const char *hs = strstr(url, "://");
    if (!hs) return xstrdup(tool);
    hs += 3;
    size_t hl = strcspn(hs, "/?#");
    return xasprintf("%s:%.*s%.*s/*", tool, (int)(hs - url), url, (int)hl, hs);
}

static char *url_summary(json_object *args, tool_t *t)
{
    (void)t;
    const char *u = targ(args, k_url);
    return xstrdup(u ? u : "");
}

static int is_text_type(const char *ct)
{
    if (!ct) return 0;
    return str_starts(ct, "text/") || strstr(ct, "json") || strstr(ct, "xml") ||
           strstr(ct, "javascript") || strstr(ct, "yaml") || strstr(ct, "toml") ||
           !strcmp(ct, "application/x-sh") || strstr(ct, "markdown");
}

/* GET, asking again when a redirect leads to another server; *url becomes
 * the last one. -1 failed, -2 not allowed */
static int get_moved(toolctx_t *c, const char *tool, const char **url, strlist *keep, const char *const *hdr,
                     int timeout_ms, size_t max, http_resp *r)
{
    for (int hops = 0;; hops++) {
        int rc = http_request("GET", *url, hdr, NULL, 0, timeout_ms, max, c->cancel, r);
        if (rc < 0 || !r->moved || hops >= 5) return rc;
        if (!url_ok(r->moved)) return rc;
        char *pat = !strcmp(tool, "fetch") ? host_pattern(tool, r->moved) : xstrdup(tool);
        char *det = xasprintf("%s\nredirects to another server:\n%s", *url, r->moved);
        int ok = tool_confirm(c, tool, r->moved, det, DK_TEXT, pat);
        free(det);
        free(pat);
        if (!ok) return -2;
        sl_push(keep, r->moved);
        *url = keep->v[keep->n - 1];
        http_resp_free(r);
    }
}

static int fetch_run(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *url = targ(args, k_url);
    if (str_empty(url)) {
        tool_err(c, "missing required parameter: url");
        return -1;
    }
    if (!url_ok(url)) {
        tool_err(c, "only http:// and https:// URLs can be fetched");
        return -1;
    }
    const char *format = jstr(args, "format");
    if (!format) format = "markdown";
    int fmt = str_ieq(format, "html") ? 2 : str_ieq(format, "text") ? 1 : 0;
    char *pat = host_pattern("fetch", url);
    int ok = tool_confirm(c, "fetch", url, url, DK_TEXT, pat);
    free(pat);
    if (!ok) return -1;
    int timeout = secs_arg(args, 60, 300);
    const char *hdr[] = {"Accept: text/html,application/xhtml+xml,application/json;q=0.9,"
                         "text/plain;q=0.9,*/*;q=0.8",
                         "Accept-Language: en,*;q=0.5", NULL};
    http_resp r;
    strlist urls; /* keeps the strings */
    sl_init(&urls);
    int rc = get_moved(c, "fetch", &url, &urls, hdr, timeout * 1000, 5u << 20, &r);
    if (rc == -2) { /* not allowed: said already */
        http_resp_free(&r);
        sl_free(&urls);
        return -1;
    }
    if (rc < 0 || (r.err && !r.truncated && !r.len) || (c->cancel && *c->cancel)) {
        if (c->cancel && *c->cancel) tool_err(c, "cancelled");
        else tool_err(c, "fetching %s failed: %s", url, r.err ? r.err : "unknown error");
        http_resp_free(&r);
        sl_free(&urls);
        return -1;
    }
    const char *ct = r.content_type;
    int html = ct ? (strstr(ct, "html") != NULL) : 0;
    if (!ct && r.len) {
        if (is_binary(r.body, r.len)) {
            ct = "application/octet-stream";
        } else {
            const char *s = r.body;
            while (*s && isspace((unsigned char)*s)) s++;
            html = !strncasecmp(s, "<!doctype html", 14) || !strncasecmp(s, "<html", 5);
        }
    }
    if (r.status >= 400) {
        char *body = u8_sanitize(r.body, r.len < 2000 ? r.len : 2000);
        char *md = html ? html_to_markdown(body, url) : xstrdup(body);
        char *short_md = truncate_head(md, 1500);
        tool_err(c, "HTTP status %ld for %s\n\n%s", r.status, url, short_md);
        free(short_md);
        free(md);
        free(body);
        http_resp_free(&r);
    sl_free(&urls);
        return -1;
    }
    if (!html && !is_text_type(ct) && (ct || is_binary(r.body, r.len))) {
        tool_err(c, "%s is not text (content type %s, %zu bytes); use the download tool to save it",
                 url, ct ? ct : "unknown", r.len);
        http_resp_free(&r);
    sl_free(&urls);
        return -1;
    }
    char *text = u8_sanitize(r.body, r.len);
    char *conv;
    if (html && fmt == 0) conv = html_to_markdown(text, url);
    else if (html && fmt == 1) conv = convert(text, url, 0);
    else conv = xstrdup(text);
    free(text);
    char *body = truncate_head(conv, 4 * out_max());
    strbuf o;
    sb_init(&o);
    sb_printf(&o, "URL: %s\nContent-Type: %s\n", url, ct ? ct : "unknown");
    if (r.err && !r.truncated) sb_printf(&o, "[the connection broke (%s): this is only the first part]\n", r.err);
    if (r.truncated) sb_add(&o, "[the response was larger than 5 MB: only the start was read]\n");
    sb_addc(&o, '\n');
    sb_add(&o, body);
    sb_add(&c->out, sb_str(&o));
    free(c->display);
    c->display = sb_steal(&o);
    c->display_kind = (html && fmt == 0) ? DK_MARKDOWN : DK_TEXT;
    free(body);
    free(conv);
    http_resp_free(&r);
    sl_free(&urls);
    return 0;
}

/* ======================================================================
 * download
 * ====================================================================== */

static const char *const k_path[] = {"file_path", "path", "filepath", "filename", "output",
                                     "destination", "target", NULL};

static char *download_summary(json_object *args, tool_t *t)
{
    (void)t;
    const char *u = targ(args, k_url), *p = targ(args, k_path);
    return xasprintf("%s -> %s", u ? u : "?", p ? p : "?");
}

static int download_run(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    const char *url = targ(args, k_url);
    const char *fp = targ(args, k_path);
    if (str_empty(url) || str_empty(fp)) {
        tool_err(c, "missing required parameter: %s", str_empty(url) ? "url" : "file_path");
        return -1;
    }
    if (!url_ok(url)) {
        tool_err(c, "only http:// and https:// URLs can be downloaded");
        return -1;
    }
    char *path = tool_path_access(c, fp, 1);
    if (!path) return -1;
    char *why = NULL;
    if (claims_check(c->agent, path, &why)) {
        /* a file another subagent of the orchestra works on */
        tool_err(c, "%s", why);
        free(why);
        free(path);
        return -1;
    }
    if (dir_exists(path)) {
        tool_err(c, "%s is a directory: give a file name", path);
        free(path);
        return -1;
    }
    char *pretty = path_pretty(c->cwd, path);
    char *sum = xasprintf("%s -> %s%s", url, pretty, file_exists(path) ? " (replaces it)" : "");
    int ok = tool_confirm(c, "download", sum, sum, DK_TEXT, "download");
    free(sum);
    if (!ok) {
        free(pretty);
        free(path);
        return -1;
    }
    int timeout = secs_arg(args, 300, 3600);
    http_resp r;
    size_t max = 200u << 20;
    strlist urls;
    sl_init(&urls);
    int rc = get_moved(c, "download", &url, &urls, NULL, timeout * 1000, max + 1, &r);
    /* the questions may have been open for long */
    if (!rc && access_check(c->agent, path, 1, &why) < 0) {
        tool_err(c, "%s", why);
        free(why);
        rc = -2;
    }
    if (rc < 0 || (r.err && !r.truncated)) {
        if (rc != -2) tool_err(c, "downloading %s failed: %s", url, r.err ? r.err : "unknown error");
        sl_free(&urls);
        http_resp_free(&r);
        free(pretty);
        free(path);
        return -1;
    }
    if (r.status >= 400) {
        tool_err(c, "HTTP status %ld for %s", r.status, url);
    } else if (r.truncated) {
        tool_err(c, "%s is larger than 200 MB; not saved", url);
    } else if (file_write(path, r.body, r.len) < 0) {
        tool_err(c, "cannot write %s: %s", path, strerror(errno));
    } else {
        app_file_changed(path, 0, 0);
        char sz[32];
        fmt_size(sz, sizeof(sz), (long long)r.len);
        tool_out(c, "Downloaded %s (%zu bytes, %s) to %s", sz, r.len,
                 r.content_type ? r.content_type : "unknown type", path);
    }
    int err = c->is_error;
    sl_free(&urls);
    http_resp_free(&r);
    free(pretty);
    free(path);
    return err ? -1 : 0;
}

/* ======================================================================
 * web_search (DuckDuckGo HTML)
 * ====================================================================== */

static char *url_decode(const char *s, size_t n)
{
    strbuf b;
    sb_init(&b);
    for (size_t i = 0; i < n; i++) {
        if (s[i] == '%' && i + 2 < n && isxdigit((unsigned char)s[i + 1]) &&
            isxdigit((unsigned char)s[i + 2])) {
            char hex[3] = {s[i + 1], s[i + 2], 0};
            sb_addc(&b, (char)strtol(hex, NULL, 16));
            i += 2;
        } else if (s[i] == '+') {
            sb_addc(&b, ' ');
        } else {
            sb_addc(&b, s[i]);
        }
    }
    return sb_steal(&b);
}

/* text of an element starting at p (after its start tag) up to end tag
 * </name>, tags stripped, entities decoded, whitespace collapsed */
static char *inner_text(const char *p, const char *endtag)
{
    const char *e = strcasestr(p, endtag);
    if (!e) e = p + strlen(p);
    strbuf b;
    sb_init(&b);
    for (const char *s = p; s < e;) {
        if (*s == '<') {
            const char *g = memchr(s, '>', (size_t)(e - s));
            s = g ? g + 1 : e;
            continue;
        }
        const char *lt = memchr(s, '<', (size_t)(e - s));
        size_t n = lt ? (size_t)(lt - s) : (size_t)(e - s);
        char *d = decode_entities(s, n);
        for (char *c = d; *c; c++) {
            if (isspace((unsigned char)*c)) {
                if (b.len && b.s[b.len - 1] != ' ') sb_addc(&b, ' ');
            } else {
                sb_addc(&b, *c);
            }
        }
        free(d);
        s += n;
    }
    char *r = sb_steal(&b);
    return str_trim(r);
}

static char *ddg_target(const char *href)
{
    const char *u = strstr(href, "uddg=");
    if (!u) {
        if (str_starts(href, "//")) return xasprintf("https:%s", href);
        return xstrdup(href);
    }
    u += 5;
    size_t n = strcspn(u, "&");
    return url_decode(u, n);
}

/* ---- search backends: each appends "N. title\n   url\n   snippet\n\n" to o
 * and returns the number of results, -1 when blocked or failing (*why) */

static void add_result(strbuf *o, int *found, const char *title, const char *url, const char *snippet)
{
    (*found)++;
    sb_printf(o, "%d. %s\n   %s\n", *found, title, url);
    if (snippet && *snippet) sb_printf(o, "   %s\n", snippet);
    sb_addc(o, '\n');
}

static const char *const browser_hdr[] = {
    "User-Agent: Mozilla/5.0 (X11; Linux x86_64; rv:128.0) Gecko/20100101 Firefox/128.0",
    "Accept: text/html,application/xhtml+xml", "Accept-Language: en-US,en;q=0.5", NULL};

static int search_searxng(toolctx_t *c, const char *query, int maxr, strbuf *o, char **why)
{
    char *q = url_encode(query);
    size_t n = strlen(CF.search.url);
    char *url = xasprintf("%s%ssearch?q=%s&format=json", CF.search.url,
                          n && CF.search.url[n - 1] == '/' ? "" : "/", q);
    free(q);
    const char *hdr[] = {"Accept: application/json", NULL};
    http_resp r;
    int rc = http_request("GET", url, hdr, NULL, 0, 30000, 4u << 20, c->cancel, &r);
    free(url);
    int found = 0;
    json_object *j = rc == 0 && r.status == 200 && r.body ? jparse(r.body, NULL) : NULL;
    json_object *res = j ? jget(j, "results") : NULL;
    if (!res || !json_object_is_type(res, json_type_array)) {
        *why = xasprintf("SearXNG at %s: %s", CF.search.url,
                         r.err ? r.err : r.status ? "no JSON results (is format=json enabled?)" : "no answer");
        if (j) json_object_put(j);
        http_resp_free(&r);
        return -1;
    }
    for (size_t i = 0; i < json_object_array_length(res) && found < maxr; i++) {
        json_object *e = json_object_array_get_idx(res, i);
        const char *t = jstr(e, "title"), *u = jstr(e, "url");
        if (t && u) add_result(o, &found, t, u, jstr(e, "content"));
    }
    json_object_put(j);
    http_resp_free(&r);
    return found;
}

static int search_brave(toolctx_t *c, const char *query, const char *key, int maxr, strbuf *o, char **why)
{
    char *q = url_encode(query);
    char *url = xasprintf("https://api.search.brave.com/res/v1/web/search?q=%s&count=%d", q, maxr);
    free(q);
    char *auth = xasprintf("X-Subscription-Token: %s", key);
    const char *hdr[] = {"Accept: application/json", auth, NULL};
    http_resp r;
    int rc = http_request("GET", url, hdr, NULL, 0, 30000, 4u << 20, c->cancel, &r);
    free(url);
    free(auth);
    int found = 0;
    json_object *j = rc == 0 && r.status == 200 && r.body ? jparse(r.body, NULL) : NULL;
    json_object *web = j ? jget(j, "web") : NULL;
    json_object *res = web ? jget(web, "results") : NULL;
    if (!res || !json_object_is_type(res, json_type_array)) {
        *why = xasprintf("Brave Search: %s", r.err ? r.err : r.status == 401 || r.status == 403 ? "the API key was refused"
                                                          : r.status ? "no results in the answer" : "no answer");
        if (j) json_object_put(j);
        http_resp_free(&r);
        return -1;
    }
    for (size_t i = 0; i < json_object_array_length(res) && found < maxr; i++) {
        json_object *e = json_object_array_get_idx(res, i);
        const char *t = jstr(e, "title"), *u = jstr(e, "url");
        char *d = jstr(e, "description") ? inner_text(jstr(e, "description"), "\x01\x02") : NULL;
        if (t && u) add_result(o, &found, t, u, d);
        free(d);
    }
    json_object_put(j);
    http_resp_free(&r);
    return found;
}

static int ddg_blocked(const char *page)
{
    return strcasestr(page, "anomaly") || strcasestr(page, "challenge-form") || strcasestr(page, "captcha") ||
           strcasestr(page, "bots use DuckDuckGo");
}

/* DuckDuckGo's HTML page; lite: its lite page (a table, other markup) */
static int search_ddg(toolctx_t *c, const char *query, int maxr, int lite, strbuf *o, char **why)
{
    char *q = url_encode(query);
    char *body = xasprintf("q=%s&b=&kl=", q);
    free(q);
    const char *hdr[] = {"Content-Type: application/x-www-form-urlencoded", browser_hdr[0], browser_hdr[1],
                         browser_hdr[2],
                         lite ? "Referer: https://lite.duckduckgo.com/" : "Referer: https://html.duckduckgo.com/",
                         NULL};
    http_resp r;
    int rc = http_request("POST", lite ? "https://lite.duckduckgo.com/lite/" : "https://html.duckduckgo.com/html/",
                          hdr, body, strlen(body), 30000, 4u << 20, c->cancel, &r);
    free(body);
    if (rc < 0 || (r.err && !r.len) || (r.status >= 400 && r.status != 202)) {
        *why = r.err ? xasprintf("DuckDuckGo: %s", r.err) : xasprintf("DuckDuckGo: HTTP status %ld", r.status);
        http_resp_free(&r);
        return -1;
    }
    const char *page = r.body ? r.body : "";
    const char *mark = lite ? "result-link" : "result__a";
    const char *smark = lite ? "result-snippet" : "result__snippet";
    int found = 0;
    const char *p = page;
    while (found < maxr && (p = strstr(p, mark))) {
        const char *a = p;
        while (a > page && *a != '<') a--;
        const char *gt = strchr(p, '>');
        if (!gt || strncasecmp(a, "<a", 2)) {
            p += strlen(mark);
            continue;
        }
        char *href = tag_attr(a + 1, (size_t)(gt - a - 1), "href");
        char *title = inner_text(gt + 1, "</a>");
        const char *next = strstr(gt, mark);
        char *snippet = NULL;
        const char *sn = strstr(gt, smark);
        if (sn && (!next || sn < next)) {
            const char *sg = strchr(sn, '>');
            if (sg) {
                const char *tag_start = sn;
                while (tag_start > page && *tag_start != '<') tag_start--;
                char tname[8] = "";
                sscanf(tag_start + 1, "%7[a-zA-Z]", tname);
                char *endtag = xasprintf("</%s", tname[0] ? tname : "a");
                snippet = inner_text(sg + 1, endtag);
                free(endtag);
            }
        }
        int ad = href && (strstr(href, "duckduckgo.com/y.js") || strstr(href, "ad_domain"));
        if (href && !ad && title && *title) {
            char *target = ddg_target(href);
            add_result(o, &found, title, target, snippet);
            free(target);
        }
        free(href);
        free(title);
        free(snippet);
        p = next ? next : gt + 1;
        if (!next) break;
    }
    if (!found && ddg_blocked(page)) {
        *why = xstrdup(lite ? "DuckDuckGo lite asked for a captcha" : "DuckDuckGo asked for a captcha");
        found = -1;
    }
    http_resp_free(&r);
    return found;
}

static int web_search_run(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    static const char *const kq[] = {"query", "q", "search", "search_query", "keywords", NULL};
    const char *query = targ(args, kq);
    if (str_empty(query)) {
        tool_err(c, "missing required parameter: query");
        return -1;
    }
    int maxr = (int)jint(args, "max_results", 8);
    if (maxr <= 0) maxr = 8;
    if (maxr > 20) maxr = 20;
    const char *prov = CF.search.provider && *CF.search.provider ? CF.search.provider : "auto";
    const char *key = CF.search.api_key && *CF.search.api_key ? CF.search.api_key : getenv("BRAVE_API_KEY");
    int any = !strcmp(prov, "auto");
    strbuf o, why;
    sb_init(&o);
    sb_init(&why);
    int found = -1;
    const char *used = NULL;
    /* the configured backends first, then DuckDuckGo (also in its lite form) */
    for (int step = 0; step < 4 && found <= 0; step++) {
        char *w = NULL;
        int got = -2;
        if (step == 0 && CF.search.url && *CF.search.url && (any || !strcmp(prov, "searxng"))) {
            got = search_searxng(c, query, maxr, &o, &w);
            used = "SearXNG";
        } else if (step == 1 && key && *key && (any || !strcmp(prov, "brave"))) {
            got = search_brave(c, query, key, maxr, &o, &w);
            used = "Brave";
        } else if (step == 2 && (any || !strcmp(prov, "duckduckgo"))) {
            got = search_ddg(c, query, maxr, 0, &o, &w);
            used = "DuckDuckGo";
        } else if (step == 3 && (any || !strcmp(prov, "duckduckgo"))) {
            got = search_ddg(c, query, maxr, 1, &o, &w);
            used = "DuckDuckGo lite";
        }
        if (got == -2) continue;
        if (w) {
            sb_printf(&why, "%s%s", why.len ? "; " : "", w);
            free(w);
        }
        if (got >= 0) found = got;
        if (got == 0 && found == 0 && step >= 2) break; /* a real "no results" */
    }
    if (found < 0) {
        tool_err(c, "web search failed: %s. A SearXNG instance (\"web_search\": {\"url\": ...}) or a Brave "
                    "Search API key ($BRAVE_API_KEY) makes it reliable; meanwhile fetch known URLs directly.",
                 why.len ? why.s : "no search backend answered");
        sb_free(&o);
        sb_free(&why);
        return -1;
    }
    if (!found) {
        tool_out(c, "No results for \"%s\".", query);
        sb_free(&o);
        sb_free(&why);
        return 0;
    }
    while (o.len && o.s[o.len - 1] == '\n') o.s[--o.len] = 0;
    sb_add(&c->out, sb_str(&o));
    free(c->display);
    c->display = sb_steal(&o);
    c->display_kind = DK_TEXT;
    free(c->summary);
    c->summary = xasprintf("%s (%s)", query, used ? used : "web");
    sb_free(&why);
    return 0;
}

static char *query_summary(json_object *args, tool_t *t)
{
    (void)t;
    static const char *const kq[] = {"query", "q", "search", "search_query", "keywords", NULL};
    const char *q = targ(args, kq);
    return xstrdup(q ? q : "");
}

/* ======================================================================
 * sourcegraph
 * ====================================================================== */

static const char sg_query[] =
    "query Search($query: String!) { search(query: $query, version: V3, patternType: standard) "
    "{ results { matchCount limitHit results { __typename ... on FileMatch { repository { name } "
    "file { path url content } lineMatches { preview lineNumber offsetAndLengths } } } } } }";

static int sourcegraph_run(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    static const char *const kq[] = {"query", "q", "search", NULL};
    const char *query = targ(args, kq);
    if (str_empty(query)) {
        tool_err(c, "missing required parameter: query");
        return -1;
    }
    int count = (int)jint(args, "count", 10);
    if (count <= 0) count = 10;
    if (count > 20) count = 20;
    int ctxw = (int)jint(args, "context_window", 10);
    if (ctxw < 0) ctxw = 0;
    if (ctxw > 50) ctxw = 50;
    int timeout = secs_arg(args, 30, 120);
    char *full = strstr(query, "count:") ? xstrdup(query) : xasprintf("%s count:%d", query, count);
    json_object *req = json_object_new_object();
    json_object_object_add(req, "query", json_object_new_string(sg_query));
    json_object *vars = json_object_new_object();
    json_object_object_add(vars, "query", json_object_new_string(full));
    json_object_object_add(req, "variables", vars);
    const char *body = jtext(req);
    const char *hdr[] = {"Content-Type: application/json", "Accept: application/json", NULL};
    http_resp r;
    int rc = http_request("POST", "https://sourcegraph.com/.api/graphql", hdr, body, strlen(body),
                          timeout * 1000, 8u << 20, c->cancel, &r);
    json_object_put(req);
    free(full);
    if (rc < 0 || (r.err && !r.len)) {
        tool_err(c, "sourcegraph search failed: %s", r.err ? r.err : "unknown error");
        http_resp_free(&r);
        return -1;
    }
    if (r.status >= 400) {
        tool_err(c, "sourcegraph search failed: HTTP status %ld: %.300s", r.status,
                 r.body ? r.body : "");
        http_resp_free(&r);
        return -1;
    }
    json_object *root = jparse(r.body ? r.body : "", NULL);
    http_resp_free(&r);
    if (!root) {
        tool_err(c, "sourcegraph returned an unreadable answer");
        return -1;
    }
    json_object *errs = jget(root, "errors");
    if (errs && json_object_is_type(errs, json_type_array) && json_object_array_length(errs)) {
        json_object *e0 = json_object_array_get_idx(errs, 0);
        tool_err(c, "sourcegraph: %s", jstr(e0, "message") ? jstr(e0, "message") : jtext(errs));
        json_object_put(root);
        return -1;
    }
    json_object *res = jget(jget(jget(jget(root, "data"), "search"), "results"), "results");
    json_object *meta = jget(jget(jget(root, "data"), "search"), "results");
    strbuf o;
    sb_init(&o);
    long long total = jint(meta, "matchCount", 0);
    int shown = 0;
    size_t n = res && json_object_is_type(res, json_type_array) ? json_object_array_length(res) : 0;
    sb_printf(&o, "%lld matches%s\n\n", total, jbool(meta, "limitHit", 0) ? " (limit hit)" : "");
    for (size_t i = 0; i < n && shown < count; i++) {
        json_object *fm = json_object_array_get_idx(res, i);
        if (!jstr(fm, "__typename") || strcmp(jstr(fm, "__typename"), "FileMatch")) continue;
        shown++;
        const char *repo = jstr(jget(fm, "repository"), "name");
        json_object *file = jget(fm, "file");
        const char *path = jstr(file, "path");
        const char *url = jstr(file, "url");
        const char *content = jstr(file, "content");
        sb_printf(&o, "## %s/%s\n", repo ? repo : "?", path ? path : "?");
        if (url) sb_printf(&o, "https://sourcegraph.com%s\n", url);
        /* the file's lines, for context */
        strlist lines;
        sl_init(&lines);
        if (content) {
            const char *s = content;
            while (*s) {
                const char *nl = strchr(s, '\n');
                size_t len = nl ? (size_t)(nl - s) : strlen(s);
                sl_push_own(&lines, xstrndup(s, len));
                if (!nl) break;
                s = nl + 1;
            }
        }
        json_object *lm = jget(fm, "lineMatches");
        size_t nm = lm && json_object_is_type(lm, json_type_array) ? json_object_array_length(lm) : 0;
        int last_end = -1;
        for (size_t k = 0; k < nm && k < 10; k++) {
            json_object *m = json_object_array_get_idx(lm, k);
            int ln = (int)jint(m, "lineNumber", 0); /* 0-based */
            if (lines.n) {
                int a = ln - ctxw < 0 ? 0 : ln - ctxw;
                int z = ln + ctxw >= (int)lines.n ? (int)lines.n - 1 : ln + ctxw;
                if (a <= last_end) a = last_end + 1;
                else if (last_end >= 0) sb_add(&o, "...\n");
                for (int L = a; L <= z; L++) {
                    char *line = lines.v[L];
                    sb_printf(&o, "%c%5d| %.300s\n", L == ln ? '>' : ' ', L + 1, line);
                }
                if (z > last_end) last_end = z;
            } else {
                const char *pv = jstr(m, "preview");
                sb_printf(&o, ">%5d| %.300s\n", ln + 1, pv ? pv : "");
            }
        }
        sl_free(&lines);
        sb_addc(&o, '\n');
    }
    if (!shown) sb_add(&o, "No file matches.\n");
    json_object_put(root);
    char *tr = truncate_head(sb_str(&o), 2 * out_max());
    sb_free(&o);
    sb_add(&c->out, tr);
    free(c->display);
    c->display = tr;
    c->display_kind = DK_TEXT;
    return 0;
}

/* ======================================================================
 * registration
 * ====================================================================== */

static const char fetch_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"url\":{\"type\":\"string\",\"description\":\"The http or https URL.\"},"
    "\"format\":{\"type\":\"string\",\"enum\":[\"markdown\",\"text\",\"html\"],"
    "\"description\":\"markdown (default): the page converted to Markdown; text: without links; html: the raw HTML.\"},"
    "\"timeout\":{\"type\":\"integer\",\"description\":\"Timeout in seconds (default 60, max 300).\"}"
    "},\"required\":[\"url\"]}";

static const char download_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"url\":{\"type\":\"string\",\"description\":\"The http or https URL.\"},"
    "\"file_path\":{\"type\":\"string\",\"description\":\"Where to save the file.\"},"
    "\"timeout\":{\"type\":\"integer\",\"description\":\"Timeout in seconds (default 300).\"}"
    "},\"required\":[\"url\",\"file_path\"]}";

static const char search_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"query\":{\"type\":\"string\",\"description\":\"The search terms.\"},"
    "\"max_results\":{\"type\":\"integer\",\"description\":\"Number of results (default 8, max 20).\"}"
    "},\"required\":[\"query\"]}";

static const char sg_schema[] =
    "{\"type\":\"object\",\"properties\":{"
    "\"query\":{\"type\":\"string\",\"description\":\"The Sourcegraph search query.\"},"
    "\"count\":{\"type\":\"integer\",\"description\":\"Number of file matches (default 10, max 20).\"},"
    "\"context_window\":{\"type\":\"integer\",\"description\":\"Lines of context around each match (default 10).\"},"
    "\"timeout\":{\"type\":\"integer\",\"description\":\"Timeout in seconds (default 30).\"}"
    "},\"required\":[\"query\"]}";

void tools_web_register(void)
{
    tools_register(tool_new(
        "fetch",
        "Fetch a web page or other text resource by URL and return its content, HTML converted "
        "to Markdown. Use it to read documentation, issues, API references. For binary files "
        "use download.",
        fetch_schema, T_READONLY, fetch_run, url_summary));
    tools_register(tool_new("download",
                            "Download a URL and save it to a file (binary files too, up to 200 MB).",
                            download_schema, 0, download_run, download_summary));
    tools_register(tool_new(
        "web_search",
        "Search the web. Returns titles, URLs and snippets; read a result with "
        "fetch.",
        search_schema, T_READONLY, web_search_run, query_summary));
    tools_register(tool_new(
        "sourcegraph",
        "Search public source code on GitHub and other hosts with Sourcegraph. Query syntax: "
        "plain words match literally; repo:owner/name limits to a repository (regex), "
        "file:\\.c$ to file paths, lang:go to a language, type:symbol finds definitions, "
        "/regex/ for a regular expression, \"exact phrase\" quoted, -file:test excludes. "
        "Example: repo:^github\\.com/curl/curl$ lang:c CURLOPT_TIMEOUT",
        sg_schema, T_READONLY, sourcegraph_run, query_summary));
}

#ifdef NA_TEST_WEB
char *na_test_html_text(const char *html, const char *base) { return convert(html, base, 0); }
char *na_test_abs_url(const char *base, const char *href) { return abs_url(base, href); }
#endif
