/* tools.h - the tool registry and what a tool implementation gets
 *
 * A tool runs on the calling agent's thread with NO lock held. It writes
 * its result for the model into c->out (and sets c->is_error for a
 * failure), optionally a richer c->display for the UI. Tools that change
 * something (files, processes, the network) must call tool_confirm()
 * before they do, with a summary and a detail (a diff for an edit). */
#ifndef NA_TOOLS_H
#define NA_TOOLS_H

#include "agent.h"
#include "util.h"

/* flags */
#define T_READONLY 1  /* changes nothing: runs without asking, allowed for
                         read-only agents */
#define T_HIDDEN 2    /* not offered unless asked for by an agent flag */
#define T_MCP 4
#define T_LSP 8

typedef struct toolctx {
    agent_t *agent;
    const char *cwd;       /* the agent's working directory */
    volatile int *cancel;  /* the agent's cancel flag: stop when set */
    const char *call_id;
    msg_t *msg;            /* the R_TOOL message being produced (for live output) */
    strbuf out;            /* the result text for the model */
    int is_error;
    char *display;         /* optional: what the UI shows (malloc'd) */
    int display_kind;      /* DK_* */
    char *display_lang;    /* DK_CODE */
    char *summary;         /* optional: replaces the one-line summary */
    image_t *image;        /* optional: an image to show the model with the result */
} toolctx_t;

struct tool;
typedef int (*tool_run_fn)(toolctx_t *c, json_object *args, struct tool *t);
/* one line for the UI and the permission dialog (malloc'd) */
typedef char *(*tool_sum_fn)(json_object *args, struct tool *t);

typedef struct tool {
    char *name;
    char *description;
    json_object *schema;   /* JSON schema of the parameters (an object) */
    int flags;
    tool_run_fn run;
    tool_sum_fn summary;
    void *ud;              /* implementation data (MCP server, LSP, ...) */
    char *origin;          /* "builtin", "mcp:github", "lsp" */
} tool_t;

/* a new tool; schema_json is the "parameters" object as JSON text */
tool_t *tool_new(const char *name, const char *description, const char *schema_json, int flags,
                 tool_run_fn run, tool_sum_fn summary);
/* add to the registry (takes ownership; replaces a tool of the same name).
 * Thread safe. */
void tools_register(tool_t *t);
/* remove all tools of an origin ("mcp:github") */
void tools_unregister_origin(const char *origin);
/* by name, also accepting the names other agents use for the same tool
 * ("read_file" -> view, "run_shell_command" -> bash, "str_replace" ->
 * edit ...); NULL if none */
tool_t *tools_find(const char *name);
/* names of all tools (sorted, for the UI): fills l */
void tools_names(strlist *l);
/* is the tool filtered out by the configuration or the session? */
int tools_disabled(const char *name);
void tools_set_disabled(const char *name, int off); /* session toggle */
/* the tools an agent may use, in a stable order (the prompt prefix must
 * not change between requests): a JSON array for "tools" */
json_object *tools_for_agent(agent_t *a);
/* is the tool available to the agent? */
int tool_allowed_for(agent_t *a, tool_t *t);

/* registration of the built-in tools, one function per source file */
void tools_init(void);
void tools_fs_register(void);   /* view write edit multiedit ls glob grep */
void tools_sh_register(void);   /* bash job_output job_kill */
void tools_web_register(void);  /* fetch download web_search sourcegraph */
void tools_agent_register(void);/* agent todos question vote */

/* ---- helpers for tool implementations ----------------------------------- */
void tool_err(toolctx_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void tool_out(toolctx_t *c, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
/* permission: 1 go ahead, 0 denied (c->out / c->is_error are set to tell
 * the model, including what the user said) */
int tool_confirm(toolctx_t *c, const char *tool, const char *summary, const char *detail,
                 int detail_kind, const char *pattern);
/* tool_confirm that always asks the user (yolo and allowed patterns do
 * not apply) */
int tool_confirm_forced(toolctx_t *c, const char *tool, const char *summary, const char *detail,
                        int detail_kind, const char *pattern);
/* resolve a path argument (tool_path) and check that the agent may read
 * (write = 0) or change it: NULL with the tool error set when not */
char *tool_path_access(toolctx_t *c, const char *p, int write);
/* output while running (shown live in the UI) */
void tool_live(toolctx_t *c, const char *s, size_t n);
/* resolve a path argument: relative to the agent's cwd; for an isolated
 * agent, paths inside the project are mapped into its copy (malloc'd) */
char *tool_path(toolctx_t *c, const char *p);
/* a string argument under any of several names; NULL if none */
/* whether every simple command of cmd is matched by match or only reads;
 * never with substitutions or output into files */
int command_allowed(const char *cmd, int (*match)(void *ud, const char *s), void *ud);
/* a file for a tool: regular files up to TOOL_FILE_MAX only, NULL with
 * errno set; tool_read_error says it for the model */
#define TOOL_FILE_MAX ((size_t)64 << 20)
char *tool_read(const char *path, size_t *len);
const char *tool_read_error(int e);
const char *targ(json_object *args, const char *const *names);
/* when the model read a file (for the "read it before you edit it"
 * check): the agent's record, keyed by absolute path */
void filetrack_read(agent_t *a, const char *abs_path);
/* 0 ok; -1 never read; -2 changed on disk since it was read (with a
 * message in *why) */
int filetrack_check(agent_t *a, const char *abs_path, char **why);
/* after a write by the agent itself */
void filetrack_wrote(agent_t *a, const char *abs_path);
/* the files the agent viewed that changed since it was last told, as a
 * note for the model (malloc'd), or NULL */
char *filetrack_changes(agent_t *a);
/* forget what the agent read (its files were replaced) */
void filetrack_clear(agent_t *a);
/* view deduplication: the earlier result of a view of the same lines of an
 * unchanged file, still in the model's context, or NULL; and recording a view */
struct msg *filetrack_same_view(agent_t *a, const char *abs_path, long long off, long long lim);
void filetrack_viewed(agent_t *a, const char *abs_path, long long off, long long lim, struct msg *m);

/* file claims (orchestra): a subagent may change only the files it
 * claimed, and nobody else may change them while it runs. Patterns are
 * absolute paths or globs. 0 ok, else *err says which agent holds one */
int claims_add(agent_t *owner, const strlist *pats, char **err);
void claims_release(agent_t *owner);
/* 0 if a may change abs, else *why says why not */
int claims_check(agent_t *a, const char *abs_path, char **why);

/* end the background jobs of the bash tool (at exit) */
void jobs_kill_all(void);

/* the private test display (tools_display.c): while it runs, 1 and its
 * DISPLAY and XAUTHORITY (malloc'd) for the shell commands */
int display_env(char **display, char **xauth);
/* close it (at exit) */
void display_stop(void);
void tools_display_register(void); /* display */

/* background jobs, for the UI */
typedef struct {
    int id, pid, running, code;
    int killed; /* 1 by the agent, 2 by the user */
    long long t0, t1, bytes;
    char *cmd, *owner, *path;
} job_info_t;
int jobs_list(job_info_t **out); /* all jobs, oldest first; free with jobs_list_free */
void jobs_list_free(job_info_t *v, int n);
int jobs_running(void);
/* stop a job for the user (SIGTERM, then SIGKILL after a second): 1 if it
 * was running, 0 if it had ended, -1 if there is no such job */
int job_stop_user(int id);
/* HTML to Markdown-ish text for the fetch tool (tools_web.c) */
char *html_to_markdown(const char *html, const char *base_url);

/* LSP hook for file tools: diagnostics of a file after a change, as text
 * to append to the tool result ("" if none or no server); see lsp.h */
char *tool_lsp_after_write(const char *abs_path);

#endif
