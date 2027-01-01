/* agent.h - conversations, agents and the shared application state
 *
 * Threads: the UI runs on the main thread; every agent that works runs its
 * own thread (model requests and tools block there). All shared state
 * below is protected by ONE mutex, app_lock()/app_unlock(). An agent
 * thread changes its messages only under the lock and calls app_wake()
 * afterwards so the UI redraws. Message objects are never freed while an
 * agent exists, so pointers to them stay valid. */
#ifndef NA_AGENT_H
#define NA_AGENT_H

#include <pthread.h>
#include "conf.h"
#include "util.h"

/* ---- messages ---------------------------------------------------------- */

typedef struct {
    char *name;  /* file name shown */
    char *mime;
    char *b64;   /* base64 data */
    size_t bytes;
    int w, h;
} image_t;

typedef struct {
    char *id;
    char *name;
    strbuf args; /* JSON text (grows while it streams) */
    int ntok;    /* stream chunks received for it (hidden token counter) */
    int bad;    /* TC_*: must not run (set by llm_chat) */
} toolcall_t;
enum { TC_CUT = 1 /* cut off at the token limit */, TC_INVALID /* the arguments are no JSON object */ };

enum { R_SYSTEM = 0, R_USER, R_ASSISTANT, R_TOOL, R_NOTE /* UI only, never sent */ };

/* tool result status */
enum { TS_NONE = 0, TS_PENDING, TS_ASKING, TS_RUNNING, TS_OK, TS_ERROR, TS_DENIED, TS_CANCELLED };
/* how a tool result is shown */
enum { DK_TEXT = 0, DK_DIFF, DK_CODE, DK_MARKDOWN };

typedef struct msg {
    int role;
    strbuf content;    /* text (assistant: the answer as it streams) */
    strbuf reasoning;  /* assistant thinking */
    toolcall_t *calls; /* assistant tool requests */
    int ncalls;
    /* R_TOOL: the request it answers */
    char *call_id, *tool_name, *tool_args;
    char *summary;     /* R_TOOL: one line ("ls -la", a path) */
    int status;        /* R_TOOL: TS_* */
    char *display;     /* R_TOOL: shown instead of content (diff, ...) */
    int display_kind;  /* DK_* */
    char *display_lang;/* DK_CODE: language */
    strbuf live;       /* R_TOOL: output while it runs */
    image_t *images;   /* R_USER: attachments (also images a tool returned) */
    int nimages;
    char *model;       /* R_ASSISTANT: endpoint/model that wrote it */
    int note_slot;     /* R_NOTE: colour slot */
    int hidden;        /* sent but not shown (injected instructions) */
    int midturn;       /* R_USER: typed while the agent worked; sent with a note saying so */
    int archived;      /* shown but no longer sent (before a compaction) */
    int masked;        /* R_TOOL: sent as a short placeholder (compaction) */
    int prompt_tokens, completion_tokens;
    long long t_start, t_end; /* wall ms */
    int streaming;     /* still arriving */
    int expanded;      /* UI: folded content opened (thinking, tool output) */
    int folded;        /* UI: thinking folded explicitly */
    /* UI render cache, touched only by the UI thread */
    void *rcache;
    int rc_w;
    unsigned long rc_key;
} msg_t;

/* ---- agents ------------------------------------------------------------ */

enum agent_state {
    AS_IDLE = 0,  /* waiting for the user */
    AS_WAITING,   /* request sent, nothing back yet (the server reads the prompt) */
    AS_THINKING,  /* reasoning tokens arrive */
    AS_WRITING,   /* answer text arrives */
    AS_CALLING,   /* tool call arguments arrive (not shown: counted) */
    AS_TOOL,      /* a tool runs */
    AS_ASKING,    /* waiting for permission or an answer from the user */
    AS_DONE,      /* finished its task (subagents, workers) */
    AS_ERROR,
    AS_CANCELLED,
};

enum agent_kind { AK_MAIN = 0, AK_SUB, AK_WORKER, AK_JUDGE, AK_TEAM };

/* tool access */
#define AF_READONLY 1  /* only tools that change nothing */
#define AF_NO_AGENT 2  /* no subagent tool */
#define AF_VOTE 4      /* the judge's vote tool */
#define AF_NO_ASK 8    /* no question tool (nobody would answer) */
#define AF_ISOLATED 16 /* works in a private copy of the project (cwd) */
#define AF_STEER 32    /* the live judge's steer tool */
#define AF_PRIORITY 64 /* a coordinator (orchestra master, live judge, team plan
                          and check): gets a busy endpoint's next free slot
                          before the workers waiting for it */

typedef struct todo {
    char *content, *status, *active_form; /* pending | in_progress | completed */
} todo_t;

typedef struct agent {
    int id;
    int kind;            /* AK_* */
    char *name;          /* "main", "worker 2", "judge", "explore: find the parser" */
    endpoint_t *ep;
    msg_t **m;           /* the conversation (m[0] is the system prompt) */
    int n, cap;
    int flags;           /* AF_* */
    char *cwd;           /* where its tools work */
    char *proj_root;     /* the original project dir (paths in it are mapped to
                            copy_root for an isolated agent) */
    char *copy_root;     /* AF_ISOLATED: its private copy of proj_root */
    void *ftrack;        /* files it has read (tools.c) */
    struct agent *parent;
    int depth;
    /* state, for the UI */
    int state;           /* AS_* */
    long long state_ms;  /* when the state was entered (monotonic) */
    char *status;        /* a short line: "bash: make", "429 retry in 4 s" */
    char *error;
    /* statistics */
    long long tok_prompt, tok_completion; /* totals */
    int ctx_tokens;      /* prompt tokens of the last request */
    int stream_tok;      /* chunks in the current response */
    int hidden_tok;      /* of those, not shown (tool arguments) */
    long long stream_t0; /* first chunk of the current response (monotonic) */
    long long req_t0;    /* when the current request was sent (monotonic) */
    _Atomic long long alive_ms;  /* last byte from the server (monotonic) */
    double tps;          /* tokens per second of the last response */
    int steps;           /* model calls in the current turn */
    /* control */
    volatile int cancel; /* set by the UI: stop the current turn */
    volatile int bash_fg;     /* bash commands running in the foreground */
    int sub_place;            /* a subagent holding a place among max_parallel (under sub_mu) */
    int sub_waiting;          /* ... waiting for one: it does not use its endpoint yet and
                                 chooses it again when it starts */
    char *otool;              /* the orchestra master's agent tool, built once (prefix cache) */
    int otool_gen;
    volatile int bash_detach; /* set by the UI: move them to the background */
    int running;         /* a thread works for it */
    pthread_t th;
    pthread_cond_t done_cv; /* signalled when running drops to 0 */
    char *result;        /* final answer (subagents, workers, judge) */
    int vote;            /* AF_VOTE: the chosen candidate (1-based), 0 none */
    char *vote_reason;
    todo_t *todos;
    int ntodos;
    int unseen;          /* UI: new output since it was last shown */
    void *ud;            /* orchestration data */
    strlist inbox;       /* notes for the model, sent before its next request */
    strlist steer;       /* the user's messages for the running turn: sent before its next request */
    long long last_exec_ms; /* when it last ran a command (bash) */
    long long turn_t0;   /* when the current turn started */
    endpoint_t *ep_next; /* switch to it before the next request (settings) */
} agent_t;

/* ---- the application --------------------------------------------------- */

typedef struct changed_file {
    char *path;          /* absolute */
    int added, removed;  /* lines, summed over the session */
} changed_file_t;

typedef struct perm_req {
    agent_t *agent;
    char *tool;          /* tool name */
    char *summary;       /* one line: the command, the path */
    char *detail;        /* a diff, the full command, the arguments */
    int detail_kind;     /* DK_* */
    char *pattern;       /* what "always" allows: "bash:git status*", "edit" */
    /* a question from the model instead of a permission */
    int is_question;
    strlist options;
    int force;           /* asks even in yolo mode: Y (yolo) does not answer it */
    /* the answer */
    int answered;
    int allow;           /* 1 allow, 0 deny */
    char *reply;         /* the user's words with a denial / the answer */
    struct perm_req *next;
} perm_req_t;

typedef struct {
    agent_t **agents;    /* all agents of the session, in creation order */
    int nagents;
    agent_t *main;       /* the one the user talks to */
    int mode;            /* MODE_* */
    int yolo;
    char *cwd;           /* the project directory */
    char *session_id;
    char *title;
    changed_file_t *files;
    int nfiles;
    perm_req_t *perms;   /* pending questions, oldest first */
    perm_req_t *perms_dead; /* answered or abandoned, freed by the UI (perm_reap) */
    strlist session_allowed; /* patterns allowed for this session */
    _Atomic int busy;            /* a turn is running (any agent) */
    long long tok_total;
    int wake_fd[2];
    pthread_mutex_t lock;
    pthread_cond_t perm_cv;
    int quitting;
    int quit_unclean;     /* agent threads still ran when the UI ended: no teardown */
    int headless;        /* no UI: permissions are refused unless yolo */
    int job_wake;        /* a job of the main agent ended: continue it when idle */
    /* ensemble / orchestra bookkeeping (orchestra.c) */
    void *orch;
} app_t;

extern app_t A;

void app_init(const char *cwd);
void app_lock(void);
void app_unlock(void);
/* make the UI redraw soon (cheap, coalesced, callable with or without the
 * lock) */
void app_wake(void);
/* note a change of a file by a tool (for the sidebar and the session) */
void app_file_changed(const char *path, int added, int removed);

/* ---- agents ------------------------------------------------------------ */

/* a new agent (registered in A.agents); the system prompt is built from
 * the kind and flags; under no lock */
agent_t *agent_new(int kind, const char *name, endpoint_t *ep, int flags, agent_t *parent,
                   const char *cwd);
/* append a message (takes ownership), under the lock */
msg_t *agent_push(agent_t *a, msg_t *m);
/* a note for the model, added to its conversation before its next request */
void agent_inbox(agent_t *a, const char *text);
/* a message of the user for a's running turn: it reaches the model before
 * its next request, after the results of the current tool calls (as in
 * Claude Code), and the turn goes on with it */
void agent_steer(agent_t *a, const char *text);
int agent_steer_pending(agent_t *a);
/* the first pending one (malloc'd, for the UI) or NULL; *n gets the count */
char *agent_steer_peek(agent_t *a, int *n);
/* take the pending ones back, joined by blank lines (malloc'd), or NULL */
char *agent_steer_take(agent_t *a);
/* copies of the pending ones into l (for the UI) */
void agent_steer_list(agent_t *a, strlist *l);
/* remove the first pending one equal to text: 1, or 0 when it is gone
 * (delivered in the meantime) */
int agent_steer_remove(agent_t *a, const char *text);
/* move an agent to another endpoint: at its next request; a conversation
 * too long for the new context is compacted first, on the old endpoint */
void agent_switch_endpoint(agent_t *a, endpoint_t *e);
/* the settings changed endpoints or teams: move and stop agents to match */
void orch_team_changed(void);
msg_t *msg_new(int role);
void msg_free(msg_t *m);
void image_free(image_t *im);
/* a user message with text and images (copied) */
msg_t *msg_user(const char *text, const image_t *imgs, int nimgs);
/* a UI note in the conversation (not sent to the model) */
void agent_note(agent_t *a, int slot, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void agent_set_state(agent_t *a, int st, const char *status_fmt, ...);

/* run one turn: the model answers and uses tools until it stops. Blocks;
 * returns 0 when it finished, -1 on error or cancel. Called on the
 * agent's own thread. */
int agent_run_turn(agent_t *a);
/* start a turn on a new thread (the user's message is already pushed) */
void agent_start(agent_t *a);
/* ask the agent to stop (and every agent it started) */
void agent_cancel(agent_t *a);
/* wait until the agent's thread is done (not on the UI thread) */
void agent_join(agent_t *a);
/* the last assistant text of the conversation (malloc'd) */
char *agent_last_text(agent_t *a);
/* the JSON "messages" array for a request */
json_object *agent_messages_json(agent_t *a);
/* compact the conversation: summarise it with the model and start over
 * from the summary; 0 ok */
int agent_compact(agent_t *a);
/* load an image file into an image_t (NULL + *err if unusable) */
image_t *image_load(const char *path, char **err);

/* ---- permissions ------------------------------------------------------- */

/* ask the user (unless yolo, an allowed pattern or the session allows
 * it); blocks the calling agent thread. 1 allowed, 0 denied (*reply gets
 * what the user said, malloc'd, or NULL) */
int perm_ask(agent_t *a, const char *tool, const char *summary, const char *detail,
             int detail_kind, const char *pattern, char **reply);
/* perm_ask; with force set, yolo and the allowed patterns do not apply:
 * the user is always asked (refused without a UI) */
int perm_ask_ex(agent_t *a, const char *tool, const char *summary, const char *detail,
                int detail_kind, const char *pattern, int force, char **reply);
/* a question from the model to the user; the answer (malloc'd) or NULL
 * if cancelled */
char *ask_user(agent_t *a, const char *question, const strlist *options);
/* UI side: answer the oldest pending request; always: remember pattern */
void perm_answer(perm_req_t *r, int allow, int always, const char *reply);
/* free the requests the agents are done with (UI thread, holding none) */
void perm_reap(void);
/* does an allowed_tools pattern list allow tool with subject (the bash
 * command, ...)? */
int perm_pattern_match(const strlist *pats, const char *tool, const char *subject);

/* ---- sessions (session.c) ---------------------------------------------- */
int session_save(void);                 /* the main conversation, 0 ok */
void session_save_soon(void);           /* during a turn, unless it was saved a moment ago: a crash or
                                           power cut must not lose the turn */
int session_load(const char *id, char **err);
/* most recent first: ids and titles */
void session_list(strlist *ids, strlist *titles, strlist *dates);

/* ---- ensemble and orchestra (orchestra.c) ------------------------------- */
/* run the user's message in the current mode; returns immediately (the
 * work happens on threads) */
void orch_submit(const char *text, const image_t *imgs, int nimgs);
/* stop everything */
void orch_cancel(void);
/* the agent tool: run a subagent for a task, block until it is done,
 * return its answer (malloc'd); used by tools */
char *orch_run_subagent(agent_t *parent, const char *task, const char *endpoint_name,
                        int readonly, json_object *files, char **err);
/* the orchestra master's subagents in the background: start one (its id,
 * *msg the reply for the model; -1 and *msg the error), wait for reports
 * (blocks until one is ready, none runs, or timeout_s; the text for the
 * model), how many are not collected yet, stop one */
int orch_start_subagent(agent_t *parent, const char *task, const char *endpoint_name, int readonly,
                        json_object *files, const char *desc, char **msg);
char *orch_wait(agent_t *parent, int timeout_s);
int orch_pending(agent_t *parent);
/* the free subagent slots of the orchestra master: their number, and the
 * endpoints with them ("ep2, ep3: 2") in *names (malloc'd) */
int orch_free_slots(agent_t *parent, char **names);
/* may the orchestra give subagents to e? orchestra.workers when it names
 * live endpoints, else every live endpoint */
int orch_worker_ep(const endpoint_t *e);
/* a free worker endpoint for an orchestra subagent queued for a busy one
 * before its first request (it loses nothing by moving), or NULL. Takes
 * the orchestra lock: call without the app lock. */
endpoint_t *orch_better_ep(agent_t *a);
/* the generation of the orchestra's team: the master's agent tool is
 * rebuilt when it changes */
int orch_team_gen(void);
int orch_stop_subagent(agent_t *parent, int id, char **msg);
/* a subagent that changes files finished after the master last ran a
 * command: the integrated result is not verified yet */
int orch_needs_verify(agent_t *parent);
/* the live judge's steer tool: queue an action for a worker; 0 ok, else
 * *err says why */
int orch_steer(agent_t *judge, int worker, const char *action, const char *message, int from,
               char **err);
/* a line describing the mode's phase for the top bar ("workers 2/3") */
char *orch_status(void);
/* the endpoint with the most free slots (queued requests count as busy),
 * among the named ones (NULL or empty: every live endpoint); on a tie not
 * avoid, then the configured order. Under the app lock or not. */
endpoint_t *ep_least_busy(const strlist *names, const endpoint_t *avoid);
/* percent of its slots an endpoint kept busy since the start */
int ep_util(endpoint_t *e);
/* the main conversation before its newest user message, as text (NULL:
 * none); malloc'd */
char *orch_history_text(void);
/* private copies of the project (team mode): begin records the project's
 * state, make copies it to .../work/<session>/w<k>, apply copies a copy's
 * changes back (asking unless auto_apply or yolo; 1 if applied) */
void orch_copies_begin(void);
void orch_copies_end(void);
char *orch_copy_make(int k, char **err);
int orch_apply_copy(agent_t *main, const char *copy_root, const char *what, int auto_apply);
/* the team mode (team.c): run the pipeline on the newest user message;
 * the main agent is marked running until it ends */
void team_start(const char *text, const image_t *imgs, int nimgs);
/* "plan", "ideate", ... while the pipeline runs, else NULL; malloc'd */
char *team_status(void);
/* a message of the user during a run of ensemble or team: added to the
 * run's task (for the steps that start later) and given to every agent of
 * the run that works now, at its next step. 1 if a run took it. */
int orch_user_message(const char *text);
int team_user_message(const char *text);

#endif
