/* skills.c - skills: discovery, the system prompt section, the skill tool
 *
 * Directories, later ones overriding a skill of the same name:
 *   ~/.config/nuclear-agent/skills/   ~/.claude/skills/
 *   <cwd>/.claude/skills/             <cwd>/.nuclear-agent/skills/
 *   the directories in CF.skills.paths
 * Each <dir>/<skill>/SKILL.md starts with a front matter:
 *   ---
 *   name: release
 *   description: How to make a release of this project: ...
 *   ---
 * (a missing name is the directory's; a missing description the first
 * line of the instructions). Skills are read once at the start: the list
 * is part of every agent's system prompt, which must stay the same. */
#define _GNU_SOURCE
#include "skills.h"
#include "tools.h"

#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static skill_t *skills;
static int nskills;

int skills_count(void) { return nskills; }
const skill_t *skill_at(int i) { return i >= 0 && i < nskills ? &skills[i] : NULL; }

const skill_t *skill_find(const char *name)
{
    if (!name) return NULL;
    for (int i = 0; i < nskills; i++)
        if (!strcmp(skills[i].name, name)) return &skills[i];
    for (int i = 0; i < nskills; i++)
        if (str_ieq(skills[i].name, name)) return &skills[i];
    return NULL;
}

/* ---- SKILL.md ---------------------------------------------------------- */

/* a front matter value without quotes */
static char *unquote(const char *v)
{
    char *s = xstrdup(v);
    str_trim(s);
    size_t n = strlen(s);
    if (n >= 2 && (s[0] == '"' || s[0] == '\'') && s[n - 1] == s[0]) {
        s[n - 1] = 0;
        memmove(s, s + 1, n - 1);
    }
    return s;
}

/* where the instructions start (after the front matter), and name and
 * description from it (malloc'd, NULL when missing). Values may continue
 * on indented lines, also after "key: >" or "key: |". */
static const char *front_matter(const char *txt, char **name, char **desc)
{
    *name = *desc = NULL;
    const char *p = txt;
    if (strncmp(p, "---", 3)) return txt;
    p = strchr(p, '\n');
    if (!p) return txt;
    p++;
    char **cur = NULL;
    while (*p) {
        const char *e = strchr(p, '\n');
        size_t len = e ? (size_t)(e - p) : strlen(p);
        char *line = xstrndup(p, len);
        p = e ? e + 1 : p + len;
        if (len && line[len - 1] == '\r') line[--len] = 0;
        if (!strcmp(line, "---") || !strcmp(line, "...")) {
            free(line);
            return p;
        }
        if ((line[0] == ' ' || line[0] == '\t') && cur) {
            /* a continuation */
            char *v = unquote(line);
            if (*v) {
                char *t = *cur && **cur ? xasprintf("%s %s", *cur, v) : xstrdup(v);
                free(*cur);
                *cur = t;
            }
            free(v);
        } else {
            cur = NULL;
            char *colon = strchr(line, ':');
            if (colon) {
                *colon = 0;
                char *k = line;
                str_trim(k);
                char *v = unquote(colon + 1);
                if (!strcmp(v, ">") || !strcmp(v, "|") || !strcmp(v, ">-") || !strcmp(v, "|-")) *v = 0;
                if (!strcmp(k, "name")) {
                    free(*name);
                    *name = v;
                    cur = name;
                } else if (!strcmp(k, "description")) {
                    free(*desc);
                    *desc = v;
                    cur = desc;
                } else {
                    free(v);
                }
            }
        }
        free(line);
    }
    /* no end of the front matter: all of it is the text */
    free(*name);
    free(*desc);
    *name = *desc = NULL;
    return txt;
}

char *skill_body(const skill_t *s)
{
    size_t len;
    char *txt = file_read(s->path, &len);
    if (!txt) return NULL;
    char *n, *d;
    const char *b = front_matter(txt, &n, &d);
    char *r = xstrdup(b);
    free(n);
    free(d);
    free(txt);
    str_trim(r);
    return r;
}

/* ---- discovery --------------------------------------------------------- */

static void add_skill(const char *dir, const char *dname)
{
    char *sdir = path_join(dir, dname);
    char *path = path_join(sdir, "SKILL.md");
    size_t len;
    char *txt = file_read(path, &len);
    if (!txt) {
        free(sdir);
        free(path);
        return;
    }
    char *name, *desc;
    const char *body = front_matter(txt, &name, &desc);
    if (!name || !*name) {
        free(name);
        name = xstrdup(dname);
    }
    if (!desc || !*desc) {
        /* the first line of text */
        free(desc);
        desc = NULL;
        for (const char *p = body; *p && !desc;) {
            const char *e = strchr(p, '\n');
            size_t l = e ? (size_t)(e - p) : strlen(p);
            char *ln = xstrndup(p, l);
            str_trim(ln);
            char *t = ln;
            while (*t == '#') t++;
            while (*t == ' ') t++;
            if (*t) desc = xstrdup(t);
            free(ln);
            p = e ? e + 1 : p + l;
        }
        if (!desc) desc = xstrdup("");
    }
    /* names become /commands and tool arguments: one word */
    for (char *c = name; *c; c++)
        if (*c == ' ' || *c == '/' || *c == '\t') *c = '-';
    skill_t *s = NULL;
    for (int i = 0; i < nskills; i++)
        if (!strcmp(skills[i].name, name)) s = &skills[i]; /* a later directory overrides */
    if (!s) {
        skills = xrealloc(skills, sizeof(skill_t) * (size_t)(nskills + 1));
        s = &skills[nskills++];
        memset(s, 0, sizeof(*s));
    } else {
        free(s->name);
        free(s->description);
        free(s->dir);
        free(s->path);
    }
    s->name = name;
    s->description = desc;
    s->dir = sdir;
    s->path = path;
    free(txt);
}

static void scan_dir(const char *dir)
{
    DIR *d = opendir(dir);
    if (!d) return;
    strlist names;
    sl_init(&names);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        sl_push(&names, de->d_name);
    }
    closedir(d);
    sl_sort(&names); /* a stable order: the system prompt lists them */
    for (size_t i = 0; i < names.n; i++) add_skill(dir, names.v[i]);
    sl_free(&names);
}

/* ---- the tool ---------------------------------------------------------- */

static void list_files(strbuf *b, const char *root, const char *rel, int depth, int *n)
{
    char *dir = rel ? path_join(root, rel) : xstrdup(root);
    DIR *d = opendir(dir);
    if (!d) {
        free(dir);
        return;
    }
    strlist names;
    sl_init(&names);
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.' || (!rel && !strcmp(de->d_name, "SKILL.md"))) continue;
        sl_push(&names, de->d_name);
    }
    closedir(d);
    sl_sort(&names);
    for (size_t i = 0; i < names.n && *n < 60; i++) {
        char *r = rel ? path_join(rel, names.v[i]) : xstrdup(names.v[i]);
        char *full = path_join(root, r);
        struct stat st;
        int is_dir = stat(full, &st) == 0 && S_ISDIR(st.st_mode);
        sb_printf(b, "- %s%s\n", r, is_dir ? "/" : "");
        (*n)++;
        if (is_dir && depth < 2) list_files(b, root, r, depth + 1, n);
        free(full);
        free(r);
    }
    sl_free(&names);
    free(dir);
}

static int run_skill(toolctx_t *c, json_object *args, tool_t *t)
{
    (void)t;
    static const char *const nk[] = {"name", "skill", NULL};
    const char *name = targ(args, nk);
    const skill_t *s = skill_find(name);
    if (!s) {
        strbuf b;
        sb_init(&b);
        for (int i = 0; i < nskills; i++) sb_printf(&b, "%s%s", i ? ", " : "", skills[i].name);
        tool_err(c, "There is no skill \"%s\". The skills are: %s.", name ? name : "", sb_str(&b));
        sb_free(&b);
        return 0;
    }
    char *body = skill_body(s);
    if (!body) {
        tool_err(c, "Cannot read %s.", s->path);
        return 0;
    }
    tool_out(c, "# Skill: %s\n\nIts directory: %s\n\n%s\n", s->name, s->dir, body);
    strbuf f;
    sb_init(&f);
    int n = 0;
    list_files(&f, s->dir, NULL, 0, &n);
    if (f.len)
        tool_out(c, "\nFiles of the skill (relative to its directory; read them with view when the "
                    "instructions refer to them, run its scripts with bash):\n%s",
                 f.s);
    sb_free(&f);
    c->summary = xstrdup(s->name);
    c->display = body;
    c->display_kind = DK_MARKDOWN;
    return 0;
}

static char *sum_skill(json_object *args, tool_t *t)
{
    (void)t;
    static const char *const nk[] = {"name", "skill", NULL};
    const char *n = targ(args, nk);
    return xstrdup(n ? n : "");
}

/* ---- start ------------------------------------------------------------- */

void skills_init(const char *cwd)
{
    if (!CF.skills.enabled) return;
    const char *home = getenv("HOME");
    char *dirs[4];
    dirs[0] = path_join(config_dir(), "skills");
    dirs[1] = home ? xasprintf("%s/.claude/skills", home) : NULL;
    dirs[2] = path_join(cwd, ".claude/skills");
    dirs[3] = path_join(cwd, ".nuclear-agent/skills");
    for (int i = 0; i < 4; i++) {
        if (dirs[i]) scan_dir(dirs[i]);
        free(dirs[i]);
    }
    for (size_t i = 0; i < CF.skills.paths.n; i++) {
        char *p = path_resolve(cwd, CF.skills.paths.v[i]);
        scan_dir(p);
        free(p);
    }
    if (!nskills) return;
    tools_register(tool_new(
        "skill",
        "Load a skill: the user's instructions for a particular kind of task (listed under Skills "
        "in the system prompt). Call it before you start a task that a skill describes, then "
        "follow the instructions it returns.",
        "{\"type\":\"object\",\"properties\":{"
        "\"name\":{\"type\":\"string\",\"description\":\"The skill's name\"}},"
        "\"required\":[\"name\"]}",
        T_READONLY, run_skill, sum_skill));
}

char *skills_prompt(void)
{
    if (!nskills || tools_disabled("skill")) return NULL;
    strbuf b;
    sb_init(&b);
    sb_add(&b, "\n\n# Skills\n\nSkills are the user's instructions for particular kinds of tasks. "
               "When a task matches a skill's description, load the skill with the skill tool "
               "before you start, and follow it.\n\n");
    for (int i = 0; i < nskills; i++) {
        char *d = xstrdup(skills[i].description);
        if (u8_width(d) > 400) d[u8_fit(d, 397, NULL)] = 0;
        sb_printf(&b, "- %s: %s\n", skills[i].name, d);
        free(d);
    }
    return sb_steal(&b);
}
