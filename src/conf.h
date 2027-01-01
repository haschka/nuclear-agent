/* conf.h - configuration: endpoints, modes, MCP and LSP servers,
 * permissions
 *
 * Read from ~/.config/nuclear-agent/config.json, then from
 * ./.nuclear-agent.json (project settings override and extend). */
#ifndef NA_CONF_H
#define NA_CONF_H

#include "util.h"

enum { MODE_SINGLE = 0, MODE_ENSEMBLE, MODE_ORCHESTRA, MODE_TEAM, MODE__COUNT };
enum { ISO_READONLY = 0, ISO_COPY }; /* ensemble worker isolation */

#define NA_UNSET (-1e30) /* a sampling value that is not sent */
#define EP_MAX 64        /* endpoint slots: allocated once, so pointers stay valid */
enum { EO_GLOBAL = 0, EO_PROJECT, EO_EXPLICIT, EO_NEW };

/* an OpenAI-compatible endpoint (one model on one server) */
typedef struct endpoint {
    char *name;         /* how it is referred to ("local", "big") */
    char *url;          /* base URL including /v1 */
    char *api_key;      /* or from api_key_env */
    char *model;        /* model id; NULL or "auto": the first of /models */
    char *description;  /* what this model is good at (shown to an orchestrator) */
    int context_window; /* 0: detect (/models meta n_ctx, /props), else 32768 */
    int max_tokens;     /* per response, 0: not sent */
    double temperature, top_p, min_p, presence_penalty, repeat_penalty; /* NA_UNSET */
    int top_k;          /* -1 unset */
    int thinking;       /* -1 unset, else chat_template_kwargs.enable_thinking */
    char *reasoning_effort; /* sent if set ("low", "high", ...) */
    int send_reasoning; /* send reasoning_content back on assistant turns (1) */
    int vision;         /* accepts images (1) */
    int parallel;       /* concurrent requests it takes (1) */
    int native_tools;   /* send tools[] (1); 0: tools described in the system
                           prompt and calls parsed from the text */
    int connect_timeout_s; /* 30 */
    int idle_timeout_s;    /* 0 = wait forever for the next byte (slow prefill) */
    json_object *extra;    /* merged into every request body */
    strlist headers;       /* extra HTTP headers "Name: value" */
    char *raw_key;         /* api_key and headers as the file has them ("$KEY"), */
    strlist raw_headers;   /* saved instead of their values */
    json_object *loaded;   /* as it was read or last saved: a save writes only the differences */
    char *api_key_env;   /* the variable the key came from (saved instead of the key) */
    int origin;          /* EO_*: the file it came from */
    int removed;         /* deleted in the settings (the slot stays: agents point here) */
    /* runtime (under the app lock) */
    int busy;            /* requests running */
    int waiting;         /* requests queued for a slot */
    int waiting_prio;    /* of them by coordinators (AF_PRIORITY): served first */
    long long busy_ms;   /* slot-milliseconds used, up to busy_t */
    long long busy_t;    /* when busy last changed (monotonic ms) */
    int detected_ctx;    /* from the server */
    char *detected_model;
    int probed;          /* 1 ok, -1 failed */
    char *probe_err;
} endpoint_t;

typedef struct {
    char *name;
    char *type;      /* "stdio", "http" (streamable HTTP), "sse" (legacy) */
    char *command;   /* stdio */
    strlist args;
    strlist env;     /* "NAME=value" added to the environment */
    char *cwd;
    char *url;       /* http / sse */
    strlist headers; /* "Name: value" ($VAR and ${VAR} expanded) */
    int disabled;
    int timeout_s;   /* per call, 0 = none */
    int origin;      /* EO_*: the file it came from */
    int removed;     /* deleted in the settings (the slot stays: mcp.c points here) */
    json_object *loaded; /* see endpoint_t; with its name then */
    char *loaded_name;
} mcp_conf_t;
/* Strings of an MCP server are kept as written ($VAR and ${VAR} are
 * expanded by mcp.c when it connects), so that saving keeps them. */
#define MCP_MAX 64       /* MCP server slots: allocated once, so pointers stay valid */

typedef struct {
    char *name;      /* "clangd" */
    char *command;
    strlist args;
    strlist filetypes;    /* extensions without dot: "c", "h", "cpp" */
    strlist root_markers; /* "compile_commands.json", ".git" */
    json_object *init_options;
    int disabled;    /* with no file types: only switches off the built-in server of that name */
    int origin;      /* EO_*: the file it came from */
    int removed;     /* deleted in the settings (the slot stays) */
    json_object *loaded;
    char *loaded_name;
} lsp_conf_t;
#define LSP_MAX 64       /* LSP server slots: allocated once, so pointers stay valid */

typedef struct {
    endpoint_t *eps;
    int neps;
    int default_ep;        /* index into eps for the single mode */

    mcp_conf_t *mcps;
    int nmcps;
    lsp_conf_t *lsps;
    int nlsps;
    int lsp_auto;          /* start known servers found in PATH (1) */

    int yolo;              /* --yolo: no permission questions (never from a file) */
    strlist allowed_tools; /* run without asking: "view", "bash:git status*",
                              "mcp_github_*" */
    strlist disabled_tools;/* the filter: never offered to a model (globs) */
    strlist context_files; /* AGENTS.md, CRUSH.md, ... read into the prompt */
    strlist access_read;   /* directories outside the project the models may read */
    strlist access_write;  /* ... and change; both only from the global (or --config) file */
    int unconfined;        /* --unconfined: no trust question, no access checks, no sandbox,
                              no directory questions (for an agent that already runs in a
                              sandboxed VM). Independent of yolo; never from a file. */

    int mode;              /* start mode */
    struct {
        strlist workers;   /* endpoint names, may repeat; empty: every endpoint */
        int n;             /* workers if the list is empty and there is only one endpoint (3) */
        char *judge;       /* endpoint name, NULL: the default one */
        int rounds;        /* consolidation rounds where workers see each other (0) */
        int isolation;     /* ISO_READONLY or ISO_COPY */
        int auto_apply;    /* ISO_COPY: apply the winner's changes without asking */
        int live;          /* judge_mode "live": the judge watches and steers the workers */
        int live_every;    /* worker model calls between the judge's looks (4) */
        int live_max_visits; /* looks at most (0: no limit) */
        int diverse;       /* every worker gets another approach (1) */
        char *test_command; /* run in every candidate's copy before the vote, NULL: none */
        int check_timeout; /* seconds per check run (300) */
    } ensemble;
    struct {
        char *master;      /* endpoint name, NULL: the default one */
        strlist workers;   /* endpoints subagents may run on; empty: all */
        int max_parallel;  /* subagents at once (4) */
    } orchestra;
    struct {
        /* endpoint names per role; NULL or unknown: spread over the
         * endpoints (team.c) */
        char *plan, *solve, *review, *repair;
        strlist ideate;    /* ideator A and B */
        char *test_command; /* decides pass/fail; NULL: the planner writes a check */
        int ideators;      /* proposals at once (0: one per endpoint, 2 to 4) */
        int solvers;       /* candidate solutions at once, each in a private copy
                              (0: up to two per endpoint as slots allow, at most 8) */
        int rounds;        /* manager rounds per candidate, the first included (6) */
        int candidates;    /* candidates in all (0: twice the solvers) */
        int budget;        /* minutes for a run, then the best so far is applied (0: no limit) */
        int check_timeout; /* seconds per test run (300) */
    } team;
    struct {
        int enabled;       /* look for skills at the start (1) */
        strlist paths;     /* more directories with <skill>/SKILL.md */
    } skills;

    int max_steps;         /* model calls per turn before asking to continue (0: no limit) */
    double compact_at;     /* summarise when the context is this full (0.85), 0 off */
    int tool_output_max;   /* bytes of tool output passed to the model (30000) */
    struct {
        char *provider;    /* "auto", "searxng", "brave", "duckduckgo" */
        char *url;         /* a SearXNG instance */
        char *api_key;     /* Brave Search API (or $BRAVE_API_KEY) */
    } search;
    char *theme;           /* "default" or "terminal" */
    int ascii;
    int mouse;
    char *shell;           /* for the bash tool: "bash" */
    char *system_extra;    /* appended to the system prompt */
    strlist paths;         /* config files that were read */
    strlist changed;       /* general keys ("max_steps", "ui.theme", ...) changed in the
                              settings pane: conf_save_team writes them */
} conf_t;

extern conf_t CF;

/* load the configuration (defaults when there is no file); 0 ok, -1 with
 * *err set (malloc'd) for an unreadable or invalid file */
int conf_load(const char *explicit_path, char **err);
endpoint_t *conf_endpoint(const char *name); /* NULL if unknown */
int conf_endpoint_index(const char *name);   /* -1 if unknown */
/* the model id actually sent for ep */
const char *ep_model(const endpoint_t *ep);
int ep_context(const endpoint_t *ep);
/* a commented example configuration */
const char *conf_example(void);
/* write a sample config to the default path if none exists; the path */
char *conf_write_example(void);
/* set and save "mode" or a tool filter change back to the user
 * config file (keeps other content) */
int conf_save_setting(const char *key, json_object *value);
/* the settings pane: a new MCP server (origin EO_NEW, removed until the
 * caller clears it), NULL when all MCP_MAX slots are used */
mcp_conf_t *conf_mcp_new(const char *name);
/* the settings pane: a new endpoint (defaults, origin EO_NEW), deleting one
 * (marked; agents are moved by the caller), and writing endpoints and the
 * team settings back; *where gets the files written. 0 ok */
endpoint_t *conf_endpoint_new(void);
/* the settings pane: a new language server like conf_mcp_new (origin
 * EO_NEW, removed until the caller clears it); NULL when the name is taken
 * or all LSP_MAX slots are used */
lsp_conf_t *conf_lsp_new(const char *name);
/* the environment variables that hold keys of the configured servers
 * (appended to out): not for the models' commands */
void conf_secret_vars(strlist *out);
void conf_endpoint_remove(endpoint_t *e);
int conf_save_team(char **where, char **err);
/* the settings pane changed a general key (as in the file: "max_steps",
 * "permissions.yolo", "ui.theme", ...): saved with the endpoints */
void conf_mark_changed(const char *key);
/* the file new endpoints and team settings are saved to */
const char *conf_primary_path(void);
#define EP_LIVE(e) (!(e)->removed)
const char *mode_name(int mode);
int mode_from_name(const char *s);

#endif
