/* render.h - text laid out into styled screen lines: Markdown (with code
 * highlighting, tables), plain text, diffs.
 *
 * A rendered line is UTF-8 text plus spans that give byte ranges a colour
 * slot (ui.h) and effects. The UI draws them and also uses the text for
 * mouse selection, so the text must be exactly what is shown (no hidden
 * markup). Lines never exceed the width they were rendered for. */
#ifndef NA_RENDER_H
#define NA_RENDER_H

#include <stddef.h>

enum { FX_BOLD = 1, FX_ITALIC = 2, FX_UNDERLINE = 4, FX_REVERSE = 8, FX_STRIKE = 16, FX_DIM = 32 };

typedef struct {
    size_t off, len; /* bytes of the line's text */
    short slot;      /* colour slot (ui.h C_*) */
    short fx;        /* FX_* */
} span_t;

typedef struct {
    char *text;
    span_t *sp;
    int nsp, capsp;
    int bg;     /* slot whose background fills the whole line (code blocks), 0 none */
    int cont;   /* a continuation of the previous line (wrapped), for copying */
} rline_t;

typedef struct {
    rline_t *v;
    int n, cap;
} rlines_t;

void rl_init(rlines_t *r);
void rl_free(rlines_t *r);
void rl_clear(rlines_t *r);
/* a new empty line at the end */
rline_t *rl_add(rlines_t *r, int bg);
/* append text to a line in a slot (text is copied) */
void rl_span(rline_t *l, const char *s, size_t n, int slot, int fx);
void rl_spans(rline_t *l, const char *s, int slot, int fx);
int rl_width(const rline_t *l);
/* move all lines of src to the end of dst (src is left empty) */
void rl_append(rlines_t *dst, rlines_t *src);

/* Markdown to lines at most width columns wide. Handles ATX/setext
 * headings, paragraphs (soft wrapped), **strong**, *emphasis*, _em_,
 * ~~strike~~, `code`, [links](url) (shown as text, url dimmed), <autolinks>,
 * bullet and numbered lists (nested), task lists, block quotes, fenced and
 * indented code blocks with syntax highlighting, tables (box drawing,
 * columns shrunk and wrapped to fit), horizontal rules. Unterminated
 * constructs (a stream cut mid-way) render sensibly: an open fence is a
 * code block to the end. base is the slot for normal text. */
void md_render(const char *md, int width, int base, rlines_t *out);

/* plain text wrapped to width in one style; tabs expand to 4 spaces */
void text_render(const char *text, int width, int slot, int fx, rlines_t *out);

/* text as a code block (highlighted for lang, may be NULL), lines hard
 * wrapped at width, background C_MD_CODEBLOCK; with numbers, a line number
 * gutter starting at first_line */
void code_render(const char *code, const char *lang, int width, int numbers, int first_line,
                 rlines_t *out);

/* a unified diff (as made by diff_unified) coloured: hunk headers, added
 * and removed lines with old/new line numbers in a gutter */
void diff_render(const char *diff, int width, rlines_t *out);

/* the language for a file name ("c", "python", ...) or NULL */
const char *lang_for_path(const char *path);

#endif
