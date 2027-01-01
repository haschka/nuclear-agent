/* orchestra.c - the three modes of operation
 *
 * single     the main agent works on one endpoint.
 * orchestra  the main agent (the master, on its endpoint) has the agent
 *            tool with the other endpoints to choose from and launches
 *            subagents there, in parallel when it asks for several.
 * ensemble   N workers (on the configured endpoints) solve the same task
 *            independently; in consolidation rounds every worker sees the
 *            others' answers and revises its own; a judge then compares
 *            the candidates, votes for the best (a tool call, so the vote
 *            is reliable even with small models) and gives the final
 *            answer. Workers either only read (the judge carries out the
 *            winning solution) or each works in a private copy of the
 *            project (the winner's changes are copied back).
 *            With judge_mode "live" the judge does not wait for the end:
 *            it looks at the workers' progress every few steps and steers
 *            them (hints, also with another worker's diff; stop; fork a
 *            worker from a better one's copy); the workers never wait for
 *            it. It votes when all are done.
 *
 * The main agent's conversation is what the user sees in every mode; in
 * the ensemble mode it holds the user's messages and the final answers. */
#define _GNU_SOURCE
#include "access.h"
#include "lsp.h"
#include "agent.h"
#include "diff.h"
#include "tools.h"

#include <dirent.h>
#include <time.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { W_RUN = 0, W_DONE, W_STOPPED };

/* each copy-mode worker leaves a check of the task here; every candidate
 * is run against every check before the vote */
#define CHECK_SCRIPT ".na-check.sh" /* live: a worker's thread runs / ended / stopped */

typedef struct {
    int worker, from; /* 1-based */
    char *action, *message;
} steer_t;

typedef struct {
    int phase;       /* 0 idle, 1 workers, 2 consolidation, 3 judge, 4 applying, 5 live */
    int round;
    int nworkers, ndone;
    agent_t **workers;
    agent_t *judge;
    char *text;      /* the user's message */
    image_t *imgs;
    int nimgs;
    pthread_t th;
    /* judge_mode "live" */
    int live, steer_open, visits;
    int *wst;        /* W_* */
    int *stopping;   /* stop requested */
    int *seen;       /* messages the judge has seen */
    int *calls_seen; /* model calls at the judge's last look */
    int *restarts;
    char **lastdiff; /* the diff the judge saw last */
    steer_t *acts;
    int nacts;
    /* the project's files when the copies were made ("rel\tmtime\tsize",
     * sorted): a worker's changes are what differs from it */
    strlist base;
    int have_base;
    /* the checks before the vote */
    char *checks;    /* the table for the judge, NULL: none */
    int *passed, *nchecks; /* per candidate */
} ens_t;

static ens_t E;
static pthread_mutex_t sub_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t sub_cv = PTHREAD_COND_INITIALIZER;
static int sub_running;

/* ======================================================================
 * subagents
 * ====================================================================== */

static void sub_slot_release(void)
{
    pthread_mutex_lock(&sub_mu);
    sub_running--;
    pthread_cond_broadcast(&sub_cv);
    pthread_mutex_unlock(&sub_mu);
}

/* how well an absolute claim fits the tree: 2 the file exists, 1 the
 * directory before its first glob character exists (a new file), 0 neither */
static int claim_fit(const char *p)
{
    size_t g = strcspn(p, "*?[");
    if (!p[g] && file_exists(p)) return 2;
    char *d = xstrndup(p, g);
    char *s = strrchr(d, '/');
    if (s) *s = 0;
    int r = *d && dir_exists(d) ? 1 : 0;
    free(d);
    return r;
}

/* a file of a task as an absolute path. Masters name them relative to the
 * project, to their own working directory (which a cd in bash moves), or
 * with the project's directory in front; the reading that fits the tree
 * wins, else the one relative to the master's working directory */
static char *claim_path_tree(agent_t *parent, const char *f);

static char *claim_path(agent_t *parent, const char *f)
{
    char *p = claim_path_tree(parent, f);
    /* claims name project paths: an isolated master's copy maps back */
    const char *cr = parent->copy_root;
    size_t n = cr ? strlen(cr) : 0;
    if (n && parent->proj_root && !strncmp(p, cr, n) && (p[n] == '/' || !p[n])) {
        char *m = xasprintf("%s%s", parent->proj_root, p + n);
        free(p);
        p = m;
    }
    return p;
}

static char *claim_path_tree(agent_t *parent, const char *f)
{
    char *best = path_resolve(parent->cwd, f);
    if (f[0] == '/' || f[0] == '~') return best;
    int fit = claim_fit(best);
    const char *root = parent->proj_root ? parent->proj_root : A.cwd;
    const char *bases[2] = {root, NULL};
    char *strip = NULL;
    /* "proj/src/x.c" inside proj */
    const char *bn = path_base(parent->cwd);
    size_t bl = strlen(bn);
    if (bl && !strncmp(f, bn, bl) && f[bl] == '/') {
        strip = xstrdup(f + bl + 1);
        bases[1] = parent->cwd;
    }
    for (int i = 0; i < 2 && fit < 2; i++) {
        if (!bases[i]) continue;
        char *c = path_resolve(bases[i], i == 1 ? strip : f);
        int cf = claim_fit(c);
        if (cf > fit) {
            free(best);
            best = c;
            fit = cf;
        } else {
            free(c);
        }
    }
    free(strip);
    return best;
}

typedef struct sjob {
    int id;
    agent_t *a, *parent;
    char *desc;
    long long t0, t1;
    int done, collected;
    char *report;
} sjob_t;

static sjob_t **sjobs; /* under sub_mu; kept for the session */
static int nsjobs, sjob_seq;

static int team_gen = 1;
int orch_team_gen(void) { return team_gen; }

int orch_worker_ep(const endpoint_t *e)
{
    if (!e || e->removed) return 0;
    const strlist *w = &CF.orchestra.workers;
    if (!w->n) return 1;
    /* a list that names no live endpoint (typos, all deleted) would leave
     * the orchestra one subagent at a time on the master's endpoint: it
     * counts as no list, and the user is told once */
    int any = 0;
    for (int i = 0; i < CF.neps && !any; i++)
        if (!CF.eps[i].removed && sl_has(w, CF.eps[i].name)) any = 1;
    if (!any) {
        static int warned;
        if (!warned) {
            warned = 1;
            logmsg("orchestra.workers names no configured endpoint: every endpoint takes subagents");
            if (A.main) agent_note(A.main, 1, "orchestra.workers names no configured endpoint: every endpoint takes "
                                              "subagents (F3, Teams, to fix it).");
        }
        return 1;
    }
    return sl_has(w, e->name);
}

/* the free slots of ep for parent's next background subagent (sub_mu
 * held): its slots less the subagents on it (from their creation on, but
 * not those waiting for a place among max_parallel: they choose their
 * endpoint again when they start), less one for the parent's own requests
 * on its endpoint; skip: a subagent not to count (the one choosing) */
static int ep_free_ex(const agent_t *parent, const endpoint_t *ep, const agent_t *skip)
{
    int used = 0;
    for (int i = 0; i < nsjobs; i++)
        if (!sjobs[i]->done && sjobs[i]->a != skip && !sjobs[i]->a->sub_waiting && sjobs[i]->a->ep == ep) used++;
    if (ep == parent->ep) used++;
    return (ep->parallel > 0 ? ep->parallel : 1) - used;
}

static int ep_free_for(const agent_t *parent, const endpoint_t *ep) { return ep_free_ex(parent, ep, NULL); }

/* subagents that will hold a place among max_parallel: those holding one
 * and the background ones waiting for one (sub_mu held) */
static int places_wanted(void)
{
    int waiting = 0;
    for (int i = 0; i < nsjobs; i++)
        if (!sjobs[i]->done && !sjobs[i]->a->sub_place) waiting++;
    return sub_running + waiting;
}
static int sub_limit(void);

/* the free slots parent can still use: those of the endpoints, but no
 * more than max_parallel leaves (sub_mu held) */
static int usable(int total)
{
    int room = sub_limit() - places_wanted();
    if (room < 0) room = 0;
    return total < room ? total : room;
}

int orch_free_slots(agent_t *parent, char **names)
{
    strbuf b;
    sb_init(&b);
    int total = 0;
    pthread_mutex_lock(&sub_mu);
    for (int i = 0; i < CF.neps; i++) {
        endpoint_t *e = &CF.eps[i];
        if (e->removed) continue;
        if (!orch_worker_ep(e)) continue;
        int fr = ep_free_for(parent, e);
        if (fr <= 0) continue;
        total += fr;
        if (fr > 1) sb_printf(&b, "%s%s: %d", b.len ? ", " : "", e->name, fr);
        else sb_printf(&b, "%s%s", b.len ? ", " : "", e->name);
    }
    int use = usable(total);
    pthread_mutex_unlock(&sub_mu);
    if (use < total && use > 0) sb_printf(&b, "; max_parallel lets %d more run now", use);
    if (names) *names = sb_steal(&b);
    else sb_free(&b);
    return use;
}

endpoint_t *orch_better_ep(agent_t *a)
{
    if (A.mode != MODE_ORCHESTRA || a->kind != AK_SUB || !a->parent) return NULL;
    endpoint_t *best = NULL;
    pthread_mutex_lock(&sub_mu);
    for (int i = 0; i < CF.neps; i++) {
        endpoint_t *e = &CF.eps[i];
        if (e == a->ep || !orch_worker_ep(e) || ep_free_ex(a->parent, e, a) <= 0) continue;
        app_lock();
        /* only where the model is known: the probe ran for the old one */
        int known = (e->model && *e->model && strcmp(e->model, "auto")) || e->detected_model;
        int idle = known && e->busy < (e->parallel > 0 ? e->parallel : 1) && !e->waiting;
        app_unlock();
        if (idle) {
            best = e;
            break;
        }
    }
    pthread_mutex_unlock(&sub_mu);
    return best;
}

/* the orchestra worker endpoint with the most free slots for parent, NULL
 * when none has one (sub_mu held). Ties go to the later endpoint: masters
 * hand out a batch in the listed order, so a task moved off a full one
 * takes the slot the batch reaches last, and the others keep theirs. */
static endpoint_t *ep_freest_for(const agent_t *parent, const agent_t *skip, int *free_out)
{
    endpoint_t *best = NULL;
    int bf = 0;
    for (int i = 0; i < CF.neps; i++) {
        endpoint_t *e = &CF.eps[i];
        if (e->removed) continue;
        if (!orch_worker_ep(e)) continue;
        int fr = ep_free_ex(parent, e, skip);
        if (fr > 0 && fr >= bf) best = e, bf = fr;
    }
    if (free_out) *free_out = bf;
    return best;
}

/* a subagent, ready to run: its task pushed, its files claimed; NULL and
 * *err when the endpoint is unknown or a file is claimed by another */
static agent_t *sub_create(agent_t *parent, const char *task, const char *endpoint_name, int readonly,
                           json_object *files, const char *desc, char **err, char **note)
{
    endpoint_t *ep = endpoint_name && *endpoint_name ? conf_endpoint(endpoint_name) : NULL;
    if (endpoint_name && *endpoint_name && !ep) {
        strbuf b;
        sb_init(&b);
        for (int i = 0; i < CF.neps; i++)
            if (!CF.eps[i].removed) sb_printf(&b, "%s%s", b.len ? ", " : "", CF.eps[i].name);
        *err = xasprintf("unknown endpoint \"%s\" (known: %s)", endpoint_name, b.s);
        sb_free(&b);
        return NULL;
    }
    /* the orchestra master's background subagents: on an endpoint with a
     * free slot. One named that is full (its own, which it uses itself, or
     * one with running subagents) would make them queue behind each other
     * while other endpoints idle: the freest takes the task instead. */
    if (note && A.mode == MODE_ORCHESTRA && parent->kind == AK_MAIN) {
        pthread_mutex_lock(&sub_mu);
        if (!ep || ep_free_for(parent, ep) <= 0) {
            endpoint_t *alt = ep_freest_for(parent, NULL, NULL);
            if (alt && ep)
                *note = xasprintf("%s has no free slot (%s), so it runs on %s, which had one.", ep->name,
                                  ep == parent->ep ? "you, the lead, use it" : "its subagents use them all",
                                  alt->name);
            else if (ep && places_wanted() >= sub_limit())
                *note = xasprintf("max_parallel (%d) is reached: it starts when a subagent finishes, on the "
                                  "endpoint that is free then.", sub_limit());
            else if (ep)
                *note = xasprintf("Every endpoint is busy, so it waits for a free slot on %s (or moves to one "
                                  "that frees first); better start it after the next report of wait.", ep->name);
            if (alt) ep = alt;
        }
        pthread_mutex_unlock(&sub_mu);
    }
    /* no endpoint named: the one with the most free slots (in the orchestra
     * among its workers), so that idle nodes get the work */
    if (!ep && A.mode == MODE_ORCHESTRA) {
        /* the worker endpoint with the most free slots, the master's own last */
        pthread_mutex_lock(&sub_mu);
        ep = ep_freest_for(parent, NULL, NULL);
        pthread_mutex_unlock(&sub_mu);
        for (int i = 0; !ep && i < CF.neps; i++)
            if (orch_worker_ep(&CF.eps[i]) && &CF.eps[i] != parent->ep) ep = &CF.eps[i];
    }
    if (!ep) ep = ep_least_busy(NULL, parent->ep);
    char *line = xstrdup(desc && *desc ? desc : task);
    char *nl = strchr(line, '\n');
    if (nl) *nl = 0;
    if (u8_width(line) > 48) {
        size_t k = u8_fit(line, 47, NULL);
        line[k] = 0;
        char *t = xasprintf("%s%s", line, "...");
        free(line);
        line = t;
    }
    char *name = xasprintf("%s%s", readonly ? "research: " : "task: ", line);
    free(line);
    /* the files it may change, reserved for it while it runs */
    strlist pats;
    sl_init(&pats);
    if (!readonly && files && json_object_is_type(files, json_type_array)) {
        for (size_t i = 0; i < json_object_array_length(files); i++) {
            const char *f = json_object_get_string(json_object_array_get_idx(files, i));
            if (f && *f) sl_push_own(&pats, claim_path(parent, f));
        }
    }
    agent_t *a = agent_new(AK_SUB, name, ep, (readonly ? AF_READONLY : 0) | AF_NO_ASK | AF_NO_AGENT, parent,
                           parent->cwd);
    free(name);
    if (parent->flags & AF_ISOLATED) {
        a->flags |= AF_ISOLATED;
        a->copy_root = xstrdup(parent->copy_root);
    }
    if (pats.n) {
        char *cerr = NULL;
        if (claims_add(a, &pats, &cerr)) {
            app_lock();
            a->error = xstrdup(cerr);
            app_unlock();
            agent_set_state(a, AS_ERROR, "%s", cerr);
            *err = cerr;
            sl_free(&pats);
            app_wake();
            return NULL;
        }
        strbuf t;
        sb_init(&t);
        sb_add(&t, task);
        /* absolute: the subagent's working directory may differ from the
         * one the master named them in */
        sb_add(&t, "\n\nFiles you may change in the project (other agents work on other files at the same "
                   "time; scratch files outside the project are fine): ");
        for (size_t i = 0; i < pats.n; i++) sb_printf(&t, "%s%s", i ? ", " : "", pats.v[i]);
        agent_push(a, msg_user(t.s, NULL, 0));
        sb_free(&t);
    } else {
        agent_push(a, msg_user(task, NULL, 0));
    }
    sl_free(&pats);
    app_lock();
    a->running = 1; /* from now on: so that C-g reaches it while it waits */
    a->cancel = parent->cancel;
    app_unlock();
    return a;
}

/* subagents at once: orchestra.max_parallel, or with 0 every slot of the
 * endpoints subagents may use (the endpoints queue what is beyond their
 * slots themselves) */
static int sub_limit(void)
{
    if (CF.orchestra.max_parallel > 0) return CF.orchestra.max_parallel;
    int n = 0;
    for (int i = 0; i < CF.neps; i++) {
        endpoint_t *e = &CF.eps[i];
        if (!orch_worker_ep(e)) continue;
        n += e->parallel > 0 ? e->parallel : 1;
    }
    return n > 0 ? n : 1;
}

/* run a created subagent to its end (waiting for a place among
 * max_parallel); its report, or NULL and *err */
static char *sub_run(agent_t *a, char **err)
{
    pthread_mutex_lock(&sub_mu);
    int lim = sub_limit();
    if (sub_running >= lim) agent_set_state(a, AS_WAITING, "waiting for a place (%d at once)", lim);
    a->sub_waiting = sub_running >= lim;
    while (sub_running >= sub_limit() && !a->cancel) pthread_cond_wait(&sub_cv, &sub_mu);
    a->sub_waiting = 0;
    sub_running++;
    /* it chose its endpoint when it was created; by now that one may be
     * busy and another idle: it has made no request yet, so it moves */
    if (A.mode == MODE_ORCHESTRA && a->parent && !a->cancel) {
        endpoint_t *cur = a->ep;
        if (cur->removed || !orch_worker_ep(cur) || ep_free_ex(a->parent, cur, a) <= 0) {
            endpoint_t *alt = ep_freest_for(a->parent, a, NULL);
            if (alt && alt != cur) {
                app_lock();
                a->ep = alt;
                app_unlock();
            }
        }
    }
    a->sub_place = 1;
    pthread_mutex_unlock(&sub_mu);
    if (!a->cancel) agent_run_turn(a);
    else agent_set_state(a, AS_CANCELLED, NULL);
    pthread_mutex_lock(&sub_mu);
    a->sub_place = 0;
    pthread_mutex_unlock(&sub_mu);
    claims_release(a);
    app_lock();
    a->running = 0;
    pthread_cond_broadcast(&a->done_cv);
    char *res = a->result ? xstrdup(a->result) : NULL;
    int failed = a->state == AS_ERROR || a->state == AS_CANCELLED;
    if (!res && err) *err = xstrdup(a->error ? a->error : failed ? "it was stopped" : "it gave no answer");
    app_unlock();
    sub_slot_release();
    app_wake();
    if (res && failed) {
        char *t = xasprintf("%s\n\n(The subagent did not finish: %s.)", res, a->error ? a->error : "stopped");
        free(res);
        res = t;
    }
    return res;
}

char *orch_run_subagent(agent_t *parent, const char *task, const char *endpoint_name,
                        int readonly, json_object *files, char **err)
{
    agent_t *a = sub_create(parent, task, endpoint_name, readonly, files, NULL, err, NULL);
    return a ? sub_run(a, err) : NULL;
}

/* ---- subagents in the background (the orchestra master) ---------------- */


static void *sjob_thread(void *p)
{
    sjob_t *j = p;
    char *err = NULL;
    char *r = sub_run(j->a, &err);
    pthread_mutex_lock(&sub_mu);
    j->report = r ? r : xasprintf("(The subagent failed: %s.)", err ? err : "unknown error");
    j->done = 1;
    j->t1 = now_ms();
    pthread_cond_broadcast(&sub_cv);
    pthread_mutex_unlock(&sub_mu);
    free(err);
    app_wake();
    return NULL;
}

static void fmt_dur(char *buf, size_t n, long long ms)
{
    long long s = ms / 1000;
    if (s < 60) snprintf(buf, n, "%llds", s);
    else snprintf(buf, n, "%lldm%02llds", s / 60, s % 60);
}

/* running subagents and idle endpoints of parent, for the master */
static void sjob_status(agent_t *parent, strbuf *b)
{
    int any = 0;
    long long now = now_ms();
    pthread_mutex_lock(&sub_mu);
    for (int i = 0; i < nsjobs; i++) {
        sjob_t *j = sjobs[i];
        if (j->parent != parent || j->done) continue;
        char d[32];
        fmt_dur(d, sizeof(d), now - j->t0);
        int calls = 0;
        app_lock();
        for (int k = 0; k < j->a->n; k++)
            if (j->a->m[k]->role == R_ASSISTANT) calls++;
        const char *st = j->a->status ? j->a->status : "";
        sb_printf(b, "%s#%d \"%s\" on %s (%s, %d model calls%s%s)", any ? "; " : "Still running: ", j->id,
                  j->desc, j->a->ep->name, d, calls, *st ? ", now: " : "", st);
        app_unlock();
        any = 1;
    }
    if (!any) sb_add(b, "No subagents are running");
    /* endpoints with free slots: every free slot can take a subagent */
    strbuf idle;
    sb_init(&idle);
    int total = 0;
    for (int e = 0; e < CF.neps; e++) {
        endpoint_t *ep = &CF.eps[e];
        if (!orch_worker_ep(ep)) continue;
        int fr = ep_free_for(parent, ep);
        if (fr > 0) {
            sb_printf(&idle, "%s%s: %d free", idle.len ? ", " : "", ep->name, fr);
            total += fr;
        }
    }
    int use = usable(total), lim = sub_limit();
    pthread_mutex_unlock(&sub_mu);
    if (idle.len && use > 0 && use < total)
        sb_printf(b, ".\nIdle endpoints: %s; max_parallel (%d) lets %d more subagent%s run now.", idle.s, lim, use,
                  use == 1 ? "" : "s");
    else if (idle.len && use > 0)
        sb_printf(b, ".\nIdle endpoints (free slots, %d in all; each can run one more subagent now): %s.", total,
                  idle.s);
    else if (idle.len)
        sb_printf(b, ".\nIdle endpoints: none can take more now (max_parallel %d is reached).", lim);
    else sb_add(b, ".\nIdle endpoints: none.");
    sb_free(&idle);
}

int orch_start_subagent(agent_t *parent, const char *task, const char *endpoint_name, int readonly,
                        json_object *files, const char *desc, char **msg)
{
    char *err = NULL;
    char *note = NULL;
    agent_t *a = sub_create(parent, task, endpoint_name, readonly, files, desc, &err, &note);
    if (!a) {
        *msg = err;
        free(note);
        return -1;
    }
    sjob_t *j = xcalloc(1, sizeof(*j));
    j->a = a;
    j->parent = parent;
    j->t0 = now_ms();
    char *d = xstrdup(desc && *desc ? desc : task);
    char *nl = strchr(d, '\n');
    if (nl) *nl = 0;
    if (u8_width(d) > 60) d[u8_fit(d, 60, NULL)] = 0;
    j->desc = d;
    pthread_mutex_lock(&sub_mu);
    j->id = ++sjob_seq;
    sjobs = xrealloc(sjobs, sizeof(sjob_t *) * (size_t)(nsjobs + 1));
    sjobs[nsjobs++] = j;
    pthread_mutex_unlock(&sub_mu);
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, sjob_thread, j) != 0) {
        pthread_attr_destroy(&at);
        pthread_mutex_lock(&sub_mu);
        j->done = 1;
        j->report = xstrdup("(The subagent could not be started.)");
        pthread_mutex_unlock(&sub_mu);
        /* its files are free again, and it does not count as running */
        claims_release(a);
        app_lock();
        a->running = 0;
        app_unlock();
        agent_set_state(a, AS_ERROR, "cannot start a thread");
        *msg = xstrdup("cannot start a thread");
        return -1;
    }
    pthread_attr_destroy(&at);
    strbuf b;
    sb_init(&b);
    sb_printf(&b, "Started subagent #%d on %s. It works in the background; call wait to get its report "
                  "when it is done.\n", j->id, a->ep->name);
    if (note) sb_printf(&b, "%s\n", note);
    free(note);
    sjob_status(parent, &b);
    *msg = sb_steal(&b);
    return j->id;
}

void orch_team_changed(void)
{
    team_gen++; /* the master's agent tool is built anew */
    agent_t *main = A.main;
    if (!main) return;
    endpoint_t *def = &CF.eps[CF.default_ep];
    /* the main agent: the master in the orchestra, else the default */
    endpoint_t *want = def;
    if (A.mode == MODE_ORCHESTRA && CF.orchestra.master && conf_endpoint(CF.orchestra.master))
        want = conf_endpoint(CF.orchestra.master);
    if (main->ep != want || main->ep->removed) agent_switch_endpoint(main, want);
    /* background subagents on deleted endpoints */
    pthread_mutex_lock(&sub_mu);
    for (int i = 0; i < nsjobs; i++)
        if (!sjobs[i]->done && sjobs[i]->a->ep->removed) sjobs[i]->a->cancel = 1;
    pthread_cond_broadcast(&sub_cv);
    pthread_mutex_unlock(&sub_mu);
    if (A.mode == MODE_ORCHESTRA && main->running) {
        strbuf b;
        sb_init(&b);
        sb_add(&b, "The user changed your team. Endpoints for subagents now:");
        for (int i = 0; i < CF.neps; i++) {
            endpoint_t *e = &CF.eps[i];
            if (!orch_worker_ep(e)) continue;
            sb_printf(&b, "\n- %s: %s", e->name, e->description ? e->description : ep_model(e));
        }
        sb_add(&b, "\nSubagents on removed endpoints were stopped; replan their work if needed.");
        agent_inbox(main, b.s);
        sb_free(&b);
    }
    /* a running ensemble: workers whose endpoint left the team stop; the judge moves */
    /* under the lock: the ensemble thread fills E.workers slot by slot
     * (copies take a while) and frees it at the end of the run */
    app_lock();
    int n = E.workers ? E.nworkers : 0;
    for (int i = 0; i < n; i++) {
        agent_t *w = E.workers[i];
        if (!w) continue;
        int out = w->ep->removed || (CF.ensemble.workers.n && !sl_has(&CF.ensemble.workers, w->ep->name));
        if (out && w->running) {
            if (E.stopping) E.stopping[i] = 1;
            w->cancel = 1;
            agent_note(main, 0, "Worker %d (%s) left the team and was stopped.", i + 1, w->ep->name);
        }
    }
    app_unlock();
    if (E.judge) {
        endpoint_t *j = CF.ensemble.judge ? conf_endpoint(CF.ensemble.judge) : &CF.eps[CF.default_ep];
        if (j && j != E.judge->ep && j != E.judge->ep_next) {
            agent_switch_endpoint(E.judge, j);
            if (E.judge->ep == j)
                agent_note(main, 0, "The judge now runs on %s.", j->name);
            else
                agent_note(main, 0, "The judge moves to %s at its next look (it looks when a worker makes "
                                    "progress or finishes).", j->name);
        }
    } else if (E.workers && !E.live) {
        static char *told;
        const char *jn = CF.ensemble.judge && conf_endpoint(CF.ensemble.judge) ? CF.ensemble.judge
                                                                              : CF.eps[CF.default_ep].name;
        if (!told || strcmp(told, jn)) {
            agent_note(main, 0, "The judge of this run will run on %s.", jn);
            free(told);
            told = xstrdup(jn);
        }
    }
    /* workers added to the team join with the next message */
    static size_t told_n;
    if (E.workers && CF.ensemble.workers.n > (size_t)n && CF.ensemble.workers.n != told_n) {
        agent_note(main, 0, "The team now has %zu workers; the added ones join with your next message.",
                   CF.ensemble.workers.n);
        told_n = CF.ensemble.workers.n;
    }
    app_wake();
}

int orch_needs_verify(agent_t *parent)
{
    long long last = 0;
    pthread_mutex_lock(&sub_mu);
    for (int i = 0; i < nsjobs; i++)
        if (sjobs[i]->parent == parent && sjobs[i]->done && !(sjobs[i]->a->flags & AF_READONLY) &&
            sjobs[i]->t0 >= parent->turn_t0 && sjobs[i]->t1 > last)
            last = sjobs[i]->t1;
    pthread_mutex_unlock(&sub_mu);
    return last && last > parent->last_exec_ms;
}

int orch_pending(agent_t *parent)
{
    int n = 0;
    pthread_mutex_lock(&sub_mu);
    for (int i = 0; i < nsjobs; i++)
        if (sjobs[i]->parent == parent && !sjobs[i]->collected) n++;
    pthread_mutex_unlock(&sub_mu);
    return n;
}

char *orch_wait(agent_t *parent, int timeout_s)
{
    long long t_end = timeout_s > 0 ? now_ms() + timeout_s * 1000LL : 0;
    agent_set_state(parent, AS_WAITING, "waiting for subagents");
    pthread_mutex_lock(&sub_mu);
    int ready = 0, running = 0;
    for (;;) {
        ready = running = 0;
        for (int i = 0; i < nsjobs; i++) {
            sjob_t *j = sjobs[i];
            if (j->parent != parent || j->collected) continue;
            if (j->done) ready++;
            else running++;
        }
        if (ready || !running || parent->cancel) break;
        if (t_end && now_ms() >= t_end) break;
        /* the user wrote: the master reads it now, its subagents go on */
        if (agent_steer_pending(parent)) break;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += 500 * 1000000L;
        if (ts.tv_nsec >= 1000000000L) {
            ts.tv_sec++;
            ts.tv_nsec -= 1000000000L;
        }
        pthread_cond_timedwait(&sub_cv, &sub_mu, &ts);
    }
    strbuf b;
    sb_init(&b);
    size_t each = ready ? (size_t)CF.tool_output_max / (size_t)ready : 0;
    for (int i = 0; i < nsjobs; i++) {
        sjob_t *j = sjobs[i];
        if (j->parent != parent || j->collected || !j->done) continue;
        char d[32];
        fmt_dur(d, sizeof(d), j->t1 - j->t0);
        char *rep = str_truncate_middle(j->report, each);
        sb_printf(&b, "## Report of subagent #%d \"%s\" (%s, %s)\n%s\n\n", j->id, j->desc, j->a->ep->name, d, rep);
        free(rep);
        j->collected = 1;
    }
    pthread_mutex_unlock(&sub_mu);
    if (!ready)
        sb_add(&b, parent->cancel ? "Cancelled.\n"
                   : running && agent_steer_pending(parent)
                       ? "Interrupted: the user sent you a message (it follows). The subagents keep working; "
                         "call wait again when you have dealt with it.\n"
                   : running ? "No subagent finished yet.\n" : "");
    sjob_status(parent, &b);
    if (ready)
        sb_add(&b, "\nProgress check: is each report complete and verified? Update the todos (done, "
                   "failed, new subtasks). Does the plan still fit what you now know? Give the idle "
                   "endpoints their next subtasks, or call wait.");
    return sb_steal(&b);
}

int orch_stop_subagent(agent_t *parent, int id, char **msg)
{
    int found = 0;
    pthread_mutex_lock(&sub_mu);
    for (int i = 0; i < nsjobs; i++) {
        sjob_t *j = sjobs[i];
        if (j->parent != parent || j->id != id) continue;
        found = j->done ? 2 : 1;
        if (!j->done) j->a->cancel = 1;
    }
    pthread_cond_broadcast(&sub_cv);
    pthread_mutex_unlock(&sub_mu);
    if (!found) {
        *msg = xasprintf("There is no subagent #%d.", id);
        return -1;
    }
    *msg = found == 2 ? xasprintf("Subagent #%d has already finished; get its report with wait.", id)
                      : xasprintf("Subagent #%d is being stopped; wait returns its partial report.", id);
    return 0;
}

/* ======================================================================
 * private copies of the project
 * ====================================================================== */

/* every line of cp's errors is about a file that may not be read */
static int only_unreadable(const char *out)
{
    int ok = 0;
    for (const char *p = out; p && *p;) {
        size_t n = strcspn(p, "\n");
        char *s = xstrndup(p, n);
        int hit = str_ends(s, "Permission denied") && (strstr(s, "for reading") || strstr(s, "cannot access"));
        free(s);
        if (n && !hit) return 0;
        ok |= hit;
        p += n + (p[n] != 0);
    }
    return ok;
}

static char *make_copy(const char *src, int k, char **err)
{
    app_lock();
    if (!A.session_id) {
        /* the session is saved later; its copies need their own folder now */
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        char ts[32];
        strftime(ts, sizeof(ts), "%Y%m%d-%H%M%S", &tm);
        char *r = rand_id("");
        A.session_id = xasprintf("%s-%.6s", ts, r);
        free(r);
    }
    char *dir = xasprintf("%s/work/%s/w%d", data_dir(), A.session_id, k);
    app_unlock();
    /* a fresh copy for every task */
    const char *rm[] = {"rm", "-rf", dir, NULL};
    proc_result r;
    proc_run(rm, NULL, NULL, 60000, 4096, NULL, NULL, NULL, &r);
    proc_result_free(&r);
    mkdir_p(dir);
    char *from = xasprintf("%s/.", src);
    const char *cp[] = {"env", "LC_ALL=C", "cp", "-a", "--reflink=auto", from, dir, NULL};
    int rc = proc_run(cp, NULL, NULL, 600000, 65536, NULL, NULL, NULL, &r);
    free(from);
    if (rc == 0 && r.status == 1 && only_unreadable(r.out)) {
        /* the agents could not read these in the project either */
        static int told;
        if (!told++ && A.main) agent_note(A.main, 0, "Not in the agents' copies (no permission to read): %s", r.out);
        r.status = 0;
    }
    if (rc < 0 || r.status) {
        *err = xasprintf("copying the project failed: %s", r.out ? r.out : "");
        proc_result_free(&r);
        free(dir);
        return NULL;
    }
    proc_result_free(&r);
    return dir;
}

static int same_file(const char *a, const char *b)
{
    struct stat sa, sb;
    if (stat(a, &sa) < 0 || stat(b, &sb) < 0) return 0;
    if (sa.st_size != sb.st_size) return 0;
    size_t la, lb;
    char *da = file_read(a, &la), *db = file_read(b, &lb);
    int same = da && db && la == lb && !memcmp(da, db, la);
    free(da);
    free(db);
    return same;
}

/* files that differ: "M rel", "A rel", "D rel" */
static void tree_walk(const char *root, const char *other, const char *rel, strlist *out, int deleted_pass)
{
    char *dir = rel[0] ? path_join(root, rel) : xstrdup(root);
    DIR *d = opendir(dir);
    if (!d) {
        free(dir);
        return;
    }
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char *r = rel[0] ? xasprintf("%s/%s", rel, e->d_name) : xstrdup(e->d_name);
        char *p = path_join(root, r), *q = path_join(other, r);
        struct stat st;
        if (lstat(p, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                if (!path_ignored_dir(e->d_name)) tree_walk(root, other, r, out, deleted_pass);
            } else if (S_ISREG(st.st_mode)) {
                if (deleted_pass) {
                    /* one that could not be copied was not deleted */
                    if (!file_exists(q) && access(p, R_OK) == 0) sl_push_own(out, xasprintf("D %s", r));
                } else if (!file_exists(q)) {
                    sl_push_own(out, xasprintf("A %s", r));
                } else if (!same_file(p, q)) {
                    sl_push_own(out, xasprintf("M %s", r));
                }
            }
        }
        free(p);
        free(q);
        free(r);
    }
    closedir(d);
    free(dir);
}

/* ---- the project's state when the copies were made --------------------- */

static void manifest_walk(const char *root, const char *rel, strlist *out)
{
    char *dir = rel[0] ? path_join(root, rel) : xstrdup(root);
    DIR *d = opendir(dir);
    free(dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        char *r = rel[0] ? xasprintf("%s/%s", rel, e->d_name) : xstrdup(e->d_name);
        char *p = path_join(root, r);
        struct stat st;
        if (lstat(p, &st) == 0) {
            if (S_ISDIR(st.st_mode)) {
                if (!path_ignored_dir(e->d_name)) manifest_walk(root, r, out);
            } else if (S_ISREG(st.st_mode)) {
                sl_push_own(out, xasprintf("%s\t%lld\t%lld", r,
                                           (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec,
                                           (long long)st.st_size));
            }
        }
        free(p);
        free(r);
    }
    closedir(d);
}

static void manifest(const char *root, strlist *out)
{
    sl_init(out);
    manifest_walk(root, "", out);
    sl_sort(out); /* '\t' sorts before every name character: the order of the names */
}

/* the entry for rel, or NULL */
static const char *mf_find(const strlist *m, const char *rel)
{
    size_t lo = 0, hi = m->n, rl = strlen(rel);
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        const char *e = m->v[mid];
        int c = strncmp(e, rel, rl);
        if (c == 0) c = e[rl] == '\t' ? 0 : 1;
        if (c == 0) return e;
        if (c < 0) lo = mid + 1;
        else hi = mid;
    }
    return NULL;
}

static void mf_state(const char *e, long long *mt, long long *sz)
{
    const char *t = strchr(e, '\t');
    *mt = t ? strtoll(t + 1, NULL, 10) : -1;
    t = t ? strchr(t + 1, '\t') : NULL;
    *sz = t ? strtoll(t + 1, NULL, 10) : -1;
}

/* the file at root/rel differs from the entry (or exists without one) */
static int differs_from(const char *root, const char *rel, const char *e)
{
    char *p = path_join(root, rel);
    struct stat st;
    int ex = stat(p, &st) == 0 && S_ISREG(st.st_mode);
    free(p);
    if (!e) return ex;
    if (!ex) return 1;
    long long mt, sz;
    mf_state(e, &mt, &sz);
    return mt != (long long)st.st_mtim.tv_sec * 1000000000LL + st.st_mtim.tv_nsec || sz != (long long)st.st_size;
}

/* what the worker changed in its copy: against the state when the copies
 * were made, so that changes made in the project meanwhile are not taken
 * for the worker's ("A rel", "M rel", "D rel") */
static void copy_changes(const char *orig, const char *copy, strlist *all)
{
    strlist cm;
    manifest(copy, &cm);
    for (size_t i = 0; i < cm.n; i++) {
        const char *t = strchr(cm.v[i], '\t');
        char *rel = xstrndup(cm.v[i], (size_t)(t - cm.v[i]));
        const char *b = mf_find(&E.base, rel);
        if (!b) {
            sl_push_own(all, xasprintf("A %s", rel));
        } else if (strcmp(strchr(b, '\t'), t)) {
            /* touched; a change only if the content differs from the project's */
            char *po = path_join(orig, rel), *pc = path_join(copy, rel);
            if (differs_from(orig, rel, b) || !same_file(po, pc)) sl_push_own(all, xasprintf("M %s", rel));
            free(po);
            free(pc);
        }
        free(rel);
    }
    for (size_t i = 0; i < E.base.n; i++) {
        const char *t = strchr(E.base.v[i], '\t');
        char *rel = xstrndup(E.base.v[i], (size_t)(t - E.base.v[i]));
        char *op = path_join(orig, rel);
        /* one that could not be copied was not deleted */
        if (!mf_find(&cm, rel) && (!file_exists(op) || access(op, R_OK) == 0)) sl_push_own(all, xasprintf("D %s", rel));
        free(op);
        free(rel);
    }
    sl_free(&cm);
}

/* changes worth applying: not build products (binary files) and not
 * files git ignores; what was left out goes to *skipped; files that also
 * changed in the project since the copies were made go to *conflicts
 * (NULL: they stay in out) */
static void tree_changes_ex(const char *orig, const char *copy, strlist *out, strlist *skipped, strlist *conflicts)
{
    strlist all;
    sl_init(&all);
    if (E.have_base) {
        copy_changes(orig, copy, &all);
    } else {
        tree_walk(copy, orig, "", &all, 0);
        tree_walk(orig, copy, "", &all, 1);
    }
    sl_sort(&all);
    /* git check-ignore over all paths at once */
    strlist ignored;
    sl_init(&ignored);
    char *gd = path_join(orig, ".git");
    if (all.n && file_exists(gd) && have_prog("git")) {
        strbuf in;
        sb_init(&in);
        for (size_t i = 0; i < all.n; i++) sb_printf(&in, "%s\n", all.v[i] + 2);
        const char *argv[] = {"git", "-c", "core.fsmonitor=false", "check-ignore", "--stdin", NULL};
        proc_result r;
        if (proc_run(argv, orig, in.s, 30000, 1 << 20, NULL, NULL, NULL, &r) == 0 && r.out) {
            char *save = NULL;
            for (char *l = strtok_r(r.out, "\n", &save); l; l = strtok_r(NULL, "\n", &save)) sl_push(&ignored, l);
        }
        proc_result_free(&r);
        sb_free(&in);
    }
    free(gd);
    for (size_t i = 0; i < all.n; i++) {
        const char *rel = all.v[i] + 2;
        if (!strcmp(rel, CHECK_SCRIPT)) continue; /* the worker's check, not a change */
        int skip = sl_has(&ignored, rel);
        if (!skip && all.v[i][0] != 'D') {
            char *pc = path_join(copy, rel);
            size_t len = 0;
            char *data = file_read(pc, &len);
            if (data && is_binary(data, len)) skip = 1;
            free(data);
            free(pc);
        }
        if (skip) {
            if (skipped) sl_push(skipped, rel);
        } else if (conflicts && E.have_base && differs_from(orig, rel, mf_find(&E.base, rel))) {
            sl_push(conflicts, rel);
        } else {
            sl_push(out, all.v[i]);
        }
    }
    sl_free(&ignored);
    sl_free(&all);
}

static void tree_changes(const char *orig, const char *copy, strlist *out)
{
    tree_changes_ex(orig, copy, out, NULL, NULL);
}

static char *tree_diff(const char *orig, const char *copy, const strlist *ch, int *nadd, int *ndel)
{
    strbuf b;
    sb_init(&b);
    *nadd = *ndel = 0;
    for (size_t i = 0; i < ch->n; i++) {
        const char *rel = ch->v[i] + 2;
        char *po = path_join(orig, rel), *pc = path_join(copy, rel);
        size_t la = 0, lb = 0;
        char *a = ch->v[i][0] == 'A' ? xstrdup("") : file_read(po, &la);
        char *c = ch->v[i][0] == 'D' ? xstrdup("") : file_read(pc, &lb);
        if (a && c && (is_binary(a, la) || is_binary(c, lb))) {
            sb_printf(&b, "Binary file %s changed\n", rel);
        } else if (a && c) {
            char *la_ = xasprintf("a/%s", rel), *lb_ = xasprintf("b/%s", rel);
            int ad = 0, de = 0;
            char *d = diff_unified(a, c, la_, lb_, 3, &ad, &de);
            sb_add(&b, d);
            *nadd += ad;
            *ndel += de;
            free(d);
            free(la_);
            free(lb_);
        }
        free(a);
        free(c);
        free(po);
        free(pc);
    }
    return sb_steal(&b);
}

static int apply_copy(const char *orig, const char *copy, const strlist *ch, char **err)
{
    for (size_t i = 0; i < ch->n; i++) {
        const char *rel = ch->v[i] + 2;
        char *po = path_join(orig, rel), *pc = path_join(copy, rel);
        int rc = 0;
        if (ch->v[i][0] == 'D') {
            rc = unlink(po);
            if (rc == 0) app_file_changed(po, 0, 0);
        } else {
            size_t len;
            char *data = file_read(pc, &len);
            char *old = file_read(po, NULL);
            int existed = file_exists(po);
            rc = data ? file_write(po, data, len) : -1;
            struct stat st;
            /* a new file keeps the mode the worker gave it (scripts) */
            if (rc == 0 && !existed && stat(pc, &st) == 0) chmod(po, st.st_mode & 07777);
            if (rc == 0) {
                int ad = 0, de = 0;
                if (data && !is_binary(data, len)) {
                    char *d = diff_unified(old ? old : "", data, "a", "b", 0, &ad, &de);
                    free(d);
                }
                app_file_changed(po, ad, de);
            }
            free(data);
            free(old);
        }
        if (rc < 0) {
            *err = xasprintf("%s: %s", rel, strerror(errno));
            free(po);
            free(pc);
            return -1;
        }
        free(po);
        free(pc);
    }
    return 0;
}

/* copy the changes of a private copy into the project (asking first unless
 * auto_apply or yolo), with notes on what was skipped; 1 if applied */
int orch_apply_copy(agent_t *main, const char *copy_root, const char *what, int auto_apply)
{
    int applied = 0;
    strlist ch, skipped, conflicts;
    sl_init(&ch);
    sl_init(&skipped);
    sl_init(&conflicts);
    tree_changes_ex(A.cwd, copy_root, &ch, &skipped, &conflicts);
    int conflicts_seen = conflicts.n > 0;
    if (conflicts.n) {
        strbuf b;
        sb_init(&b);
        for (size_t i = 0; i < conflicts.n; i++) sb_printf(&b, "%s%s", i ? ", " : "", conflicts.v[i]);
        agent_note(main, 0, "Not applied, because they also changed in the project during the run (the "
                            "version of %s is in %s): %s", what, copy_root, b.s);
        sb_free(&b);
    }
    sl_free(&conflicts);
    if (skipped.n) {
        strbuf b;
        sb_init(&b);
        for (size_t i = 0; i < skipped.n && i < 8; i++) sb_printf(&b, "%s%s", i ? ", " : "", skipped.v[i]);
        agent_note(main, 0, "Not applied (build products or ignored by git): %s%s", b.s, skipped.n > 8 ? ", ..." : "");
        sb_free(&b);
    }
    sl_free(&skipped);
    if (ch.n) {
        int ad, de;
        char *d = tree_diff(A.cwd, copy_root, &ch, &ad, &de);
        char *sum = xasprintf("%zu file%s of %s (+%d -%d)", ch.n, ch.n == 1 ? "" : "s", what, ad, de);
        char *reply = NULL;
        if (auto_apply || perm_ask(main, "apply", sum, d, DK_DIFF, "apply", &reply)) {
            char *err = NULL;
            if (apply_copy(A.cwd, copy_root, &ch, &err) == 0) {
                agent_note(main, 0, "Applied the changes of %s: %s.", what, sum);
                applied = 1;
            } else {
                agent_note(main, 0, "Applying the changes failed: %s", err);
                free(err);
            }
        } else {
            agent_note(main, 0, "The changes of %s were not applied.", what);
        }
        free(reply);
        free(sum);
        free(d);
    }
    else if (!conflicts_seen) applied = 2;
    sl_free(&ch);
    return applied;
}

/* private copies outside the ensemble (the team mode; the two never run at
 * the same time): the project's state now is what changes are measured
 * against */
void orch_copies_begin(void)
{
    if (E.have_base) sl_free(&E.base);
    manifest(A.cwd, &E.base);
    E.have_base = 1;
}

void orch_copies_end(void)
{
    if (E.have_base) sl_free(&E.base);
    E.have_base = 0;
}

char *orch_copy_make(int k, char **err) { return make_copy(A.cwd, k, err); }

/* ======================================================================
 * the ensemble
 * ====================================================================== */

/* the conversation so far, as context for workers (text only) */
char *orch_history_text(void)
{
    agent_t *m = A.main;
    strbuf b;
    sb_init(&b);
    app_lock();
    /* everything but the newest user message (the task) */
    int last_user = -1;
    for (int i = m->n - 1; i >= 0; i--)
        if (m->m[i]->role == R_USER && !m->m[i]->hidden) {
            last_user = i;
            break;
        }
    for (int i = 0; i < last_user; i++) {
        msg_t *x = m->m[i];
        if (x->archived || x->hidden) continue;
        if (x->role == R_USER) sb_printf(&b, "\n## User\n%s\n", sb_str(&x->content));
        else if (x->role == R_ASSISTANT && x->content.len) sb_printf(&b, "\n## Assistant\n%s\n", x->content.s);
    }
    app_unlock();
    if (!b.len) {
        sb_free(&b);
        return NULL;
    }
    char *t = str_truncate_middle(b.s, 60000);
    sb_free(&b);
    return t;
}

static void *worker_thread(void *p)
{
    agent_t *a = p;
    agent_run_turn(a);
    app_lock();
    a->running = 0;
    E.ndone++;
    pthread_cond_broadcast(&a->done_cv);
    app_unlock();
    app_wake();
    return NULL;
}

static void run_workers(void)
{
    app_lock();
    E.ndone = 0;
    for (int i = 0; i < E.nworkers; i++) {
        E.workers[i]->running = 1;
        E.workers[i]->cancel = A.main->cancel;
    }
    app_unlock();
    for (int i = 0; i < E.nworkers; i++) {
        agent_t *w = E.workers[i];
        if (pthread_create(&w->th, NULL, worker_thread, w) != 0) {
            app_lock();
            w->running = 0;
            E.ndone++;
            app_unlock();
            w->th = 0;
        }
    }
    for (int i = 0; i < E.nworkers; i++)
        if (E.workers[i]->th) pthread_join(E.workers[i]->th, NULL);
}

/* the changes in a worker's copy against the project ("" none), at most
 * max bytes */
static char *copy_diff(agent_t *w, size_t max)
{
    strlist ch;
    sl_init(&ch);
    tree_changes(A.cwd, w->copy_root, &ch);
    int ad, de;
    char *d = tree_diff(A.cwd, w->copy_root, &ch, &ad, &de);
    sl_free(&ch);
    if (*d && strlen(d) > max) {
        char *t = str_truncate_middle(d, max);
        free(d);
        d = t;
    }
    return d;
}

static char *worker_answer(agent_t *w, int k, char **diff_out)
{
    char *ans = w->result ? xstrdup(w->result) : xstrdup("(no answer)");
    *diff_out = NULL;
    if (w->flags & AF_ISOLATED) *diff_out = copy_diff(w, 40000);
    if (E.wst && E.wst[k] == W_STOPPED) {
        char *t = xasprintf("(The judge stopped this worker before it finished.)\n%s", ans);
        free(ans);
        ans = t;
    }
    return ans;
}

static char *candidates_text(int except)
{
    strbuf b;
    sb_init(&b);
    int shown = 0;
    for (int i = 0; i < E.nworkers; i++) {
        if (i == except) continue;
        char *diff = NULL;
        char *ans = worker_answer(E.workers[i], i, &diff);
        int no = except >= 0 ? ++shown : i + 1;
        sb_printf(&b, "\n\n<candidate number=\"%d\">\n%s\n", no, ans);
        if (diff && *diff) sb_printf(&b, "\n<changes>\n```diff\n%s```\n</changes>\n", diff);
        else if (diff) sb_add(&b, "\n<changes>no files changed</changes>\n");
        sb_add(&b, "</candidate>");
        free(ans);
        free(diff);
    }
    return sb_steal(&b);
}

static void set_phase(int ph, int round)
{
    app_lock();
    E.phase = ph;
    E.round = round;
    app_unlock();
    app_wake();
}

static char *one_line(const char *s, size_t max);

/* different starting approaches: parallel attempts that all start the same
 * way tend to fail the same way */
static const char *const approaches[] = {
    "Your approach: first reproduce the problem or pin down the requirement with a small test or "
    "script, then change the code until it passes.",
    "Your approach: first understand the code thoroughly (read the relevant files, follow the call "
    "sites and the data flow) and find the root cause, then make the change.",
    "Your approach: make the smallest change that solves the task completely, touching as little "
    "code as possible, then check the edge cases carefully.",
    "Your approach: start from what can go wrong (edge cases, error paths, limits of the inputs), "
    "design the solution around it, then implement and test it.",
    "Your approach: find how the project already solves similar problems and follow its patterns "
    "and conventions closely.",
    "Your approach: sketch two different solutions, compare them briefly, and implement the more "
    "robust one.",
};

typedef struct {
    int i;               /* the candidate */
    char *dir;           /* its scratch copy */
    char **res;          /* per check: "pass", "FAIL", "timeout" */
    char **tail;         /* per check: the end of the output when it failed */
} crow_t;

static int nscripts;
static char **scripts;   /* absolute paths; the last may be "" for the test command */
static int with_cmd;

static void *check_thread(void *p)
{
    crow_t *c = p;
    int n = nscripts + with_cmd;
    for (int k = 0; k < n && !A.main->cancel; k++) {
        proc_result r;
        int rc;
        if (k < nscripts) {
            /* a copy of the script in the candidate's directory: scripts that cd to their
             * own directory must test this candidate, not their author's copy */
            char *name = xasprintf(".na-check-%d.sh", k + 1);
            char *dst = path_join(c->dir, name);
            size_t len = 0;
            char *src = file_read(scripts[k], &len);
            if (src) file_write(dst, src, len);
            free(src);
            const char *argv[] = {"sh", name, NULL};
            rc = access_run(c->dir, argv, CF.ensemble.check_timeout, 1 << 18, &A.main->cancel, &r);
            free(dst);
            free(name);
        } else {
            const char *argv[] = {"sh", "-c", CF.ensemble.test_command, NULL};
            rc = access_run(c->dir, argv, CF.ensemble.check_timeout, 1 << 18, &A.main->cancel, &r);
        }
        int ok = rc == 0 && r.status == 0 && !r.timed_out;
        c->res[k] = xstrdup(r.timed_out ? "timeout" : ok ? "pass" : "FAIL");
        if (!ok && r.out) {
            size_t len = strlen(r.out), from = len > 600 ? len - 600 : 0;
            c->tail[k] = one_line(r.out + from, 600);
        }
        proc_result_free(&r);
    }
    return NULL;
}

/* run every worker's check script (and the test command) on every
 * candidate, each in a scratch copy of it; the table for the judge */
static void run_checks(agent_t *main)
{
    int n = E.nworkers;
    nscripts = 0;
    scripts = xcalloc((size_t)n, sizeof(char *));
    int *owner = xcalloc((size_t)n, sizeof(int));
    for (int k = 0; k < n; k++) {
        if (!E.workers[k]->copy_root) continue;
        char *p = path_join(E.workers[k]->copy_root, CHECK_SCRIPT);
        if (file_exists(p)) {
            owner[nscripts] = k;
            scripts[nscripts++] = p;
        } else {
            free(p);
        }
    }
    with_cmd = CF.ensemble.test_command && *CF.ensemble.test_command;
    int ncols = nscripts + with_cmd;
    if (!ncols) {
        free(scripts);
        free(owner);
        return;
    }
    set_phase(6, 0);
    agent_note(main, 0, "Checking the candidates: %d check%s on %d candidates.", ncols, ncols == 1 ? "" : "s", n);
    crow_t *rows = xcalloc((size_t)n, sizeof(crow_t));
    pthread_t *th = xcalloc((size_t)n, sizeof(pthread_t));
    for (int i = 0; i < n; i++) {
        rows[i].i = i;
        rows[i].res = xcalloc((size_t)ncols, sizeof(char *));
        rows[i].tail = xcalloc((size_t)ncols, sizeof(char *));
        agent_t *w = E.workers[i];
        if (!w->copy_root) continue;
        rows[i].dir = xasprintf("%s-check", w->copy_root);
        const char *rm[] = {"rm", "-rf", rows[i].dir, NULL};
        proc_result r;
        proc_run(rm, NULL, NULL, 60000, 4096, NULL, NULL, NULL, &r);
        proc_result_free(&r);
        char *from = xasprintf("%s/.", w->copy_root);
        mkdir_p(rows[i].dir);
        const char *cp[] = {"cp", "-a", "--reflink=auto", from, rows[i].dir, NULL};
        proc_run(cp, NULL, NULL, 600000, 65536, NULL, NULL, NULL, &r);
        proc_result_free(&r);
        free(from);
        if (pthread_create(&th[i], NULL, check_thread, &rows[i]) != 0) th[i] = 0;
    }
    for (int i = 0; i < n; i++)
        if (th[i]) pthread_join(th[i], NULL);
    /* the table */
    strbuf b;
    sb_init(&b);
    sb_add(&b, "Every candidate was run, in a fresh copy, against the check script that each worker "
               "wrote for the task");
    if (with_cmd) sb_printf(&b, " and the project's test command (%s)", CF.ensemble.test_command);
    sb_add(&b, ":\n\n| candidate |");
    for (int k = 0; k < nscripts; k++) sb_printf(&b, " check of %d |", owner[k] + 1);
    if (with_cmd) sb_add(&b, " test command |");
    sb_add(&b, " passed |\n|---|");
    for (int k = 0; k < ncols; k++) sb_add(&b, "---|");
    sb_add(&b, "---|\n");
    E.passed = xcalloc((size_t)n, sizeof(int));
    E.nchecks = xcalloc((size_t)n, sizeof(int));
    for (int i = 0; i < n; i++) {
        sb_printf(&b, "| %d |", i + 1);
        for (int k = 0; k < ncols; k++) {
            const char *v = rows[i].res[k] ? rows[i].res[k] : "-";
            sb_printf(&b, " %s |", v);
            if (rows[i].res[k]) E.nchecks[i]++;
            if (rows[i].res[k] && !strcmp(v, "pass")) E.passed[i]++;
        }
        sb_printf(&b, " %d/%d |\n", E.passed[i], E.nchecks[i]);
    }
    int details = 0;
    for (int i = 0; i < n; i++)
        for (int k = 0; k < ncols; k++)
            if (rows[i].tail[k] && details < 12) {
                if (!details++) sb_add(&b, "\nEnd of the output of failed checks:\n");
                if (k < nscripts)
                    sb_printf(&b, "- candidate %d, check of %d: %s\n", i + 1, owner[k] + 1, rows[i].tail[k]);
                else
                    sb_printf(&b, "- candidate %d, test command: %s\n", i + 1, rows[i].tail[k]);
            }
    sb_add(&b, "\nA check that fails on most candidates may itself be wrong; one that passes on most "
               "but fails on one is strong evidence against that one.\n");
    E.checks = sb_steal(&b);
    for (int i = 0; i < n; i++) {
        for (int k = 0; k < ncols; k++) {
            free(rows[i].res[k]);
            free(rows[i].tail[k]);
        }
        free(rows[i].res);
        free(rows[i].tail);
        if (rows[i].dir) {
            const char *rm[] = {"rm", "-rf", rows[i].dir, NULL};
            proc_result r;
            proc_run(rm, NULL, NULL, 60000, 4096, NULL, NULL, NULL, &r);
            proc_result_free(&r);
            free(rows[i].dir);
        }
    }
    free(rows);
    free(th);
    for (int k = 0; k < nscripts; k++) free(scripts[k]);
    free(scripts);
    free(owner);
    scripts = NULL;
    strbuf sum;
    sb_init(&sum);
    for (int i = 0; i < n; i++) sb_printf(&sum, "%s%d: %d/%d", i ? ", " : "", i + 1, E.passed[i], E.nchecks[i]);
    agent_note(main, 0, "Checks passed per candidate: %s", sum.s);
    sb_free(&sum);
    app_wake();
}

/* the language servers that looked at the private copies */
static void stop_copy_servers(void)
{
    app_lock();
    char *d = A.session_id ? xasprintf("%s/work/%s", data_dir(), A.session_id) : NULL;
    app_unlock();
    if (d) lsp_stop_under(d);
    free(d);
}

/* the candidates for the judge: in a random order (judges favour
 * positions), identical changes merged and counted (agreement is a vote),
 * with the results of the checks */
static char *judge_candidates_text(void)
{
    int n = E.nworkers;
    char **ans = xcalloc((size_t)n, sizeof(char *)), **diff = xcalloc((size_t)n, sizeof(char *));
    int *same = xcalloc((size_t)n, sizeof(int)), *agree = xcalloc((size_t)n, sizeof(int));
    /* all of it in about half of the judge's context */
    size_t room = E.judge ? (size_t)ep_context(E.judge->ep) * 3 / 2 / (size_t)(2 * n) : 20000;
    if (room < 2000) room = 2000;
    for (int i = 0; i < n; i++) {
        ans[i] = worker_answer(E.workers[i], i, &diff[i]);
        char *cut = str_truncate_middle(ans[i], room);
        free(ans[i]);
        ans[i] = cut;
        if (diff[i]) {
            cut = str_truncate_middle(diff[i], room);
            free(diff[i]);
            diff[i] = cut;
        }
        same[i] = -1;
    }
    for (int i = 0; i < n; i++) {
        agree[i] = 1;
        for (int k = 0; k < i; k++)
            if (same[k] < 0 && diff[i] && *diff[i] && diff[k] && !strcmp(diff[i], diff[k])) {
                same[i] = k;
                break;
            }
    }
    for (int i = 0; i < n; i++)
        if (same[i] >= 0) agree[same[i]]++;
    int *ord = xcalloc((size_t)n, sizeof(int));
    for (int i = 0; i < n; i++) ord[i] = i;
    unsigned seed = (unsigned)now_ms();
    for (int i = n - 1; i > 0; i--) {
        int k = (int)(rand_r(&seed) % (unsigned)(i + 1));
        int t = ord[i];
        ord[i] = ord[k];
        ord[k] = t;
    }
    strbuf b;
    sb_init(&b);
    for (int x = 0; x < n; x++) {
        int i = ord[x];
        sb_printf(&b, "\n\n<candidate number=\"%d\">\n", i + 1);
        if (E.passed && E.nchecks[i]) sb_printf(&b, "Checks passed: %d of %d.\n", E.passed[i], E.nchecks[i]);
        if (agree[i] > 1) sb_printf(&b, "%d workers produced exactly these changes.\n", agree[i]);
        sb_printf(&b, "%s\n", ans[i]);
        if (same[i] >= 0)
            sb_printf(&b, "\n<changes>identical to candidate %d</changes>\n", same[i] + 1);
        else if (diff[i] && *diff[i])
            sb_printf(&b, "\n<changes>\n```diff\n%s```\n</changes>\n", diff[i]);
        else if (diff[i])
            sb_add(&b, "\n<changes>no files changed</changes>\n");
        sb_add(&b, "</candidate>");
    }
    for (int i = 0; i < n; i++) {
        free(ans[i]);
        free(diff[i]);
    }
    free(ans);
    free(diff);
    free(same);
    free(agree);
    free(ord);
    return sb_steal(&b);
}

/* ======================================================================
 * the live judge
 * ====================================================================== */

int orch_steer(agent_t *judge, int worker, const char *action, const char *message, int from, char **err)
{
    app_lock();
    int n = E.nworkers;
    int ok = E.live && E.steer_open && judge == E.judge;
    app_unlock();
    if (!ok) {
        *err = xstrdup("Steering is only possible while the workers work; now vote.");
        return -1;
    }
    if (worker < 1 || worker > n) {
        *err = xasprintf("There is no worker %d (they are 1 to %d).", worker, n);
        return -1;
    }
    if (strcmp(action, "hint") && strcmp(action, "stop") && strcmp(action, "fork")) {
        *err = xasprintf("Unknown action \"%s\": hint, stop or fork.", action);
        return -1;
    }
    if (from && (from < 1 || from > n || from == worker)) {
        *err = xasprintf("from must be another worker (1 to %d).", n);
        return -1;
    }
    if (!strcmp(action, "fork") && !from) {
        *err = xstrdup("fork needs from: the worker whose state to copy.");
        return -1;
    }
    app_lock();
    E.acts = xrealloc(E.acts, sizeof(steer_t) * (size_t)(E.nacts + 1));
    E.acts[E.nacts++] = (steer_t){worker, from, xstrdup(action), xstrdup(message ? message : "")};
    app_unlock();
    return 0;
}

static int count_calls(agent_t *w)
{
    int c = 0;
    app_lock();
    for (int i = 0; i < w->n; i++)
        if (w->m[i]->role == R_ASSISTANT && !w->m[i]->archived) c++;
    app_unlock();
    return c;
}

static char *one_line(const char *s, size_t max)
{
    char *t = str_truncate_middle(s, max);
    for (char *q = t; *q; q++)
        if (*q == '\n' || *q == '\r') *q = ' ';
    return t;
}

/* what worker i did since the judge's last look */
static void worker_digest(strbuf *b, int i)
{
    agent_t *w = E.workers[i];
    int calls = count_calls(w);
    app_lock();
    const char *st = E.wst[i] == W_STOPPED ? "stopped" : E.wst[i] == W_DONE ? "finished" : "working";
    sb_printf(b, "\n## worker %d (%s): %s, %d model calls\n", i + 1, w->ep->name, st, calls);
    int from = E.seen[i], any = 0;
    for (int k = from; k < w->n; k++) {
        msg_t *m = w->m[k];
        if (m->role == R_ASSISTANT && m->content.len) {
            char *t = one_line(m->content.s, 700);
            sb_printf(b, "- wrote: %s\n", t);
            free(t);
            any = 1;
        } else if (m->role == R_TOOL && m->status >= TS_OK) {
            sb_printf(b, "- %s %s", m->tool_name ? m->tool_name : "tool", m->summary ? m->summary : "");
            if (m->status == TS_ERROR && m->content.len) {
                char *t = one_line(m->content.s, 240);
                sb_printf(b, " -> error: %s", t);
                free(t);
            } else if (m->status == TS_DENIED) {
                sb_add(b, " -> denied");
            }
            sb_add(b, "\n");
            any = 1;
        }
    }
    E.seen[i] = w->n;
    app_unlock();
    if (!any) sb_add(b, "- nothing new\n");
    if (w->flags & AF_ISOLATED) {
        char *d = copy_diff(w, 5000);
        if (!*d) {
            sb_add(b, "Changes in its copy: none yet\n");
        } else if (E.lastdiff[i] && !strcmp(E.lastdiff[i], d)) {
            sb_add(b, "Changes in its copy: the same as at your last look\n");
        } else {
            sb_printf(b, "Changes in its copy (%s):\n```diff\n%s%s```\n", w->copy_root, d,
                      d[strlen(d) - 1] == '\n' ? "" : "\n");
        }
        free(E.lastdiff[i]);
        E.lastdiff[i] = d;
    }
}

static void live_visit(agent_t *main, agent_t *j)
{
    strbuf b;
    sb_init(&b);
    if (E.visits == 0)
        sb_printf(&b,
                  "The task the workers solve:\n<task>\n%s\n</task>\n\n%d workers work on it "
                  "independently%s. You look at their progress from time to time.\n\n",
                  E.text, E.nworkers,
                  CF.ensemble.isolation == ISO_COPY
                      ? ", each in its own copy of the project (you can view and grep files there)"
                      : "; they can only read, and their answers describe the changes");
    sb_printf(&b, "Look %d: progress since your last look.\n", E.visits + 1);
    for (int i = 0; i < E.nworkers; i++) worker_digest(&b, i);
    sb_add(&b, "\nSteer with the steer tool only where it clearly helps; otherwise reply with a one-line "
               "summary. Do not vote yet.");
    agent_push(j, msg_user(b.s, NULL, 0));
    sb_free(&b);
    app_lock();
    E.steer_open = 1;
    j->running = 1;
    j->cancel = main->cancel;
    app_unlock();
    agent_run_turn(j);
    app_lock();
    E.steer_open = 0;
    j->running = 0;
    E.visits++;
    int nacts = E.nacts;
    char *sum = j->result ? one_line(j->result, 300) : NULL;
    app_unlock();
    agent_note(main, 0, "Judge, look %d%s%s%s", E.visits, nacts ? " (steers)" : "", sum && *sum ? ": " : "",
               sum ? sum : "");
    free(sum);
    app_wake();
}

static void start_worker(int i)
{
    agent_t *w = E.workers[i];
    app_lock();
    w->cancel = A.main->cancel;
    w->running = 1;
    E.wst[i] = W_RUN;
    E.stopping[i] = 0;
    app_unlock();
    if (pthread_create(&w->th, NULL, worker_thread, w) != 0) {
        app_lock();
        w->running = 0;
        E.wst[i] = W_DONE;
        app_unlock();
    }
}

/* end worker i's thread (cancelling it when asked) */
static void join_worker(int i, int cancel)
{
    agent_t *w = E.workers[i];
    if (E.wst[i] != W_RUN) return;
    if (cancel) w->cancel = 1;
    pthread_join(w->th, NULL);
    app_lock();
    E.wst[i] = (E.stopping[i] || (cancel && !A.main->cancel)) ? W_STOPPED : W_DONE;
    app_unlock();
}

/* what another worker has so far, to pass on */
static char *share_of(int k)
{
    agent_t *w = E.workers[k];
    if (w->flags & AF_ISOLATED) {
        char *d = copy_diff(w, 12000);
        char *r = *d ? xasprintf("Worker %d's current changes:\n```diff\n%s```", k + 1, d)
                     : xasprintf("(Worker %d has no changes yet.)", k + 1);
        free(d);
        return r;
    }
    char *t = agent_last_text(w);
    char *r = xasprintf("Worker %d's latest answer:\n%s", k + 1, t ? t : "(none yet)");
    free(t);
    return r;
}

static void live_apply(agent_t *main)
{
    app_lock();
    steer_t *acts = E.acts;
    int n = E.nacts;
    E.acts = NULL;
    E.nacts = 0;
    app_unlock();
    for (int a = 0; a < n; a++) {
        steer_t *s = &acts[a];
        int i = s->worker - 1, f = s->from - 1;
        agent_t *w = E.workers[i];
        if (!strcmp(s->action, "stop")) {
            agent_note(main, 0, "The judge stopped worker %d: %s", i + 1, s->message);
            app_lock();
            E.stopping[i] = 1;
            int run = E.wst[i] == W_RUN;
            if (!run) E.wst[i] = W_STOPPED;
            app_unlock();
            if (run) w->cancel = 1;
        } else if (!strcmp(s->action, "fork") && CF.ensemble.isolation == ISO_COPY && f >= 0) {
            agent_note(main, 0, "The judge forks worker %d from worker %d: %s", i + 1, f + 1, s->message);
            if (E.restarts[i] >= 3) {
                agent_note(main, 0, "Worker %d was restarted three times already; it is not forked again.", i + 1);
                continue;
            }
            E.restarts[i]++;
            join_worker(i, 1);
            char *cerr = NULL;
            char *dir = make_copy(E.workers[f]->copy_root, i + 1, &cerr);
            if (!dir) {
                agent_note(main, 0, "Forking failed: %s", cerr ? cerr : "?");
                free(cerr);
                continue;
            }
            free(dir);
            filetrack_clear(w);
            char *d = copy_diff(w, 12000);
            char *t = xasprintf("Note from the judge, who watches all workers: %s\n\nYour copy of the "
                                "project was replaced with worker %d's current state. Its changes "
                                "compared with the original project:\n```diff\n%s```\nContinue from this "
                                "state; files you read before have changed, view them again.",
                                s->message, f + 1, d);
            free(d);
            agent_inbox(w, t);
            free(t);
            start_worker(i);
        } else {
            /* a hint (also a fork without copies) */
            app_lock();
            int st = E.wst[i];
            app_unlock();
            if (st == W_STOPPED) {
                agent_note(main, 0, "The judge's hint for worker %d was dropped: it is stopped.", i + 1);
                continue;
            }
            char *sh = f >= 0 ? share_of(f) : NULL;
            char *t = xasprintf("Note from the judge, who watches all workers: %s%s%s", s->message,
                                sh ? "\n\n" : "", sh ? sh : "");
            free(sh);
            agent_inbox(w, t);
            free(t);
            if (f >= 0)
                agent_note(main, 0, "The judge to worker %d (with worker %d's work): %s", i + 1, f + 1, s->message);
            else
                agent_note(main, 0, "The judge to worker %d: %s", i + 1, s->message);
            if (st == W_DONE) {
                if (E.restarts[i] < 3) {
                    E.restarts[i]++;
                    start_worker(i);
                } else {
                    agent_note(main, 0, "Worker %d was restarted three times already; it stays finished.", i + 1);
                }
            }
        }
    }
    for (int a = 0; a < n; a++) {
        free(acts[a].action);
        free(acts[a].message);
    }
    free(acts);
}

/* the workers run freely; the judge looks every live_every model calls of
 * a worker, and when one finishes */
static void run_live(agent_t *main, agent_t *j)
{
    int n = E.nworkers;
    for (int i = 0; i < n; i++) start_worker(i);
    int prev_ended = 0;
    for (;;) {
        if (main->cancel) {
            for (int i = 0; i < n; i++) join_worker(i, 1);
            return;
        }
        int running = 0, due = 0, news = 0;
        for (int i = 0; i < n; i++) {
            app_lock();
            int reap = E.wst[i] == W_RUN && !E.workers[i]->running;
            app_unlock();
            if (reap) join_worker(i, 0);
            app_lock();
            if (E.wst[i] == W_RUN) running++;
            app_unlock();
            int c = count_calls(E.workers[i]);
            if (c != E.calls_seen[i]) news = 1;
            if (c - E.calls_seen[i] >= CF.ensemble.live_every) due = 1;
        }
        int ended = n - running;
        if (ended != prev_ended) due = news = 1;
        if (news && (due || !running) && (CF.ensemble.live_max_visits <= 0 || E.visits < CF.ensemble.live_max_visits)) {
            for (int i = 0; i < n; i++) E.calls_seen[i] = count_calls(E.workers[i]);
            prev_ended = ended;
            live_visit(main, j);
            if (main->cancel) continue;
            live_apply(main);
            continue;
        }
        if (!running) return;
        usleep(250 * 1000);
    }
}

static void *ensemble_thread(void *p)
{
    const char *fail = NULL; /* why there is no answer */
    (void)p;
    agent_t *main = A.main;
    int iso = CF.ensemble.isolation;
    /* the workers' endpoints */
    strlist eps;
    sl_init(&eps);
    for (size_t i = 0; i < CF.ensemble.workers.n; i++)
        if (conf_endpoint(CF.ensemble.workers.v[i])) sl_push(&eps, CF.ensemble.workers.v[i]);
    if (!eps.n) {
        /* no list: n workers (0: up to two per endpoint as its slots allow,
         * at most 8 for the judge to compare; 3 on a single endpoint),
         * round-robin so that every endpoint gets one before any gets two */
        int live[EP_MAX], nl = 0, cap = 0;
        /* a live judge works beside the workers: its endpoint keeps a slot
         * for it when the others have room */
        endpoint_t *lj = NULL;
        if (E.live) {
            lj = CF.ensemble.judge ? conf_endpoint(CF.ensemble.judge) : NULL;
            if (!lj) lj = &CF.eps[CF.default_ep];
        }
        for (int i = 0; i < CF.neps; i++)
            if (!CF.eps[i].removed) {
                live[nl++] = i;
                cap += NA_MIN(CF.eps[i].parallel > 0 ? CF.eps[i].parallel : 1, 2);
            }
        if (lj && nl > 1 && !lj->removed) cap--;
        int n = CF.ensemble.n > 0 ? CF.ensemble.n : nl > 1 ? NA_MIN(cap, 8) : 3;
        if (!nl) live[nl++] = CF.default_ep;
        int *given = xcalloc((size_t)nl, sizeof(int));
        for (int k = 0, r = 0; k < n; r++) {
            int added = 0;
            for (int j = 0; j < nl && k < n; j++) {
                endpoint_t *e = &CF.eps[live[j]];
                int lim = CF.ensemble.n > 0 || nl == 1 ? 1 << 20 : NA_MIN(e->parallel > 0 ? e->parallel : 1, 2);
                if (e == lj && nl > 1 && CF.ensemble.n <= 0) lim--;
                if (given[j] > r || given[j] >= lim) continue;
                sl_push_own(&eps, xstrdup(e->name));
                given[j]++;
                k++;
                added = 1;
            }
            if (!added) break;
        }
        free(given);
    }
    app_lock();
    E.nworkers = (int)eps.n;
    E.workers = xcalloc(eps.n, sizeof(agent_t *));
    app_unlock();
    char *hist = orch_history_text();
    strbuf task;
    sb_init(&task);
    if (hist) sb_printf(&task, "Earlier in this conversation:\n%s\n\n## The current request\n", hist);
    sb_add(&task, E.text);
    free(hist);
    int failed = 0;
    if (iso == ISO_COPY) {
        manifest(A.cwd, &E.base);
        E.have_base = 1;
    }
    int want = E.nworkers;
    for (int e = 0; e < want; e++) {
        int i = e - failed; /* workers without a copy are left out */
        char *name = xasprintf("worker %d (%s)", i + 1, eps.v[e]);
        agent_t *w = agent_new(AK_WORKER, name, conf_endpoint(eps.v[e]),
                               (iso == ISO_COPY ? AF_ISOLATED : AF_READONLY) | AF_NO_ASK | AF_NO_AGENT, main, A.cwd);
        free(name);
        if (iso == ISO_COPY) {
            char *err = NULL;
            agent_set_state(w, AS_WAITING, "copying the project");
            w->copy_root = make_copy(A.cwd, i + 1, &err);
            if (!w->copy_root) {
                agent_note(main, 0, "Worker on %s left out: %s", eps.v[e], err);
                agent_set_state(w, AS_ERROR, "no copy of the project");
                free(err);
                failed++;
                continue;
            }
            free(w->cwd);
            w->cwd = xstrdup(w->copy_root);
        }
        strbuf wt;
        sb_init(&wt);
        sb_add(&wt, task.s);
        if (CF.ensemble.diverse && i > 0)
            sb_printf(&wt, "\n\n%s", approaches[(size_t)(i - 1) % (sizeof(approaches) / sizeof(*approaches))]);
        if (iso == ISO_COPY)
            sb_printf(&wt, "\n\nOther agents work on the same task at the same time: keep every file you "
                           "make inside your copy, or in $TMPDIR (%s-tmp), never in /tmp directly.",
                      w->copy_root ? w->copy_root : "");
        if (iso == ISO_COPY)
            sb_add(&wt, "\n\nBefore you finish, write an executable shell script " CHECK_SCRIPT
                        " in the top directory of your copy that checks whether the task is solved: it "
                        "builds what is needed, tests the required behaviour (including edge cases), "
                        "exits 0 when everything is right and non-zero otherwise, uses relative paths "
                        "only and runs in a few minutes. It will also be run on the other agents' "
                        "solutions, so test what the task requires, not details of your own "
                        "implementation. It is not part of your changes.");
        agent_push(w, msg_user(wt.s, E.imgs, E.nimgs));
        sb_free(&wt);
        app_lock();
        E.workers[i] = w;
        app_unlock();
    }
    app_lock();
    E.nworkers = want - failed;
    app_unlock();
    sb_free(&task);
    sl_free(&eps);
    if (!E.nworkers) {
        fail = "no worker could get a copy of the project";
        goto out;
    }

    endpoint_t *jep = CF.ensemble.judge ? conf_endpoint(CF.ensemble.judge) : NULL;
    if (!jep) jep = &CF.eps[CF.default_ep];
    agent_t *j = NULL;
    if (E.live) {
        /* the judge watches from the start; it keeps its conversation for the vote */
        j = agent_new(AK_JUDGE, "judge (live)", jep,
                      AF_VOTE | AF_STEER | AF_NO_AGENT | AF_NO_ASK | AF_PRIORITY | (iso == ISO_COPY ? AF_READONLY : 0), main,
                      A.cwd);
        app_lock();
        E.judge = j;
        int n = E.nworkers;
        E.wst = xcalloc((size_t)n, sizeof(int));
        E.stopping = xcalloc((size_t)n, sizeof(int));
        E.seen = xcalloc((size_t)n, sizeof(int));
        E.calls_seen = xcalloc((size_t)n, sizeof(int));
        E.restarts = xcalloc((size_t)n, sizeof(int));
        E.lastdiff = xcalloc((size_t)n, sizeof(char *));
        app_unlock();
        set_phase(5, 0);
        agent_note(main, 0, "Ensemble: %d workers are solving the task; the judge (%s) watches and steers "
                            "them.", E.nworkers, jep->name);
        run_live(main, j);
        if (main->cancel) goto out;
    } else {
    set_phase(1, 0);
    agent_note(main, 0, "Ensemble: %d workers are solving the task.", E.nworkers);
    run_workers();
    if (main->cancel) goto out;
    }

    for (int r = 1; !E.live && r <= CF.ensemble.rounds && E.nworkers > 1; r++) {
        set_phase(2, r);
        agent_note(main, 0, "Consolidation round %d: every worker reviews the others' answers.", r);
        for (int i = 0; i < E.nworkers; i++) {
            char *others = candidates_text(i);
            char *msg = xasprintf(
                "The other agents answered the same task as follows.%s\n\nReview their answers "
                "critically against yours. Where they found something you missed, or you made a "
                "mistake, correct your solution (check with tools where needed). Do not copy blindly: "
                "keep what you verified. Then give your final, complete answer to the original task%s.",
                others, (E.workers[i]->flags & AF_ISOLATED) ? " and make sure your copy of the project "
                                                              "contains your final changes"
                                                            : "");
            msg_t *m = msg_user(msg, NULL, 0);
            agent_push(E.workers[i], m);
            free(msg);
            free(others);
        }
        run_workers();
        if (main->cancel) goto out;
    }

    {
        int any = 0;
        for (int i = 0; i < E.nworkers; i++) any |= E.workers[i]->result && *E.workers[i]->result;
        if (!any) {
            fail = "no worker got an answer from its model (see the notes of the workers)";
            for (int i = 0; i < E.nworkers; i++)
                if (E.workers[i]->error) agent_note(main, 0, "Worker %d: %s", i + 1, E.workers[i]->error);
            goto out;
        }
    }
    /* execution-based evidence for the judge */
    if (iso == ISO_COPY) run_checks(main);
    if (main->cancel) goto out;

    /* the judge */
    set_phase(3, 0);
    if (!j) {
        /* the judge's endpoint as it is now: the user may have changed it
         * while the workers ran (and was told it takes effect) */
        endpoint_t *now = CF.ensemble.judge ? conf_endpoint(CF.ensemble.judge) : NULL;
        if (!now || now->removed) now = &CF.eps[CF.default_ep];
        if (!now->removed) jep = now;
        j = agent_new(AK_JUDGE, "judge", jep, AF_VOTE | AF_NO_AGENT | AF_NO_ASK | (iso == ISO_COPY ? AF_READONLY : 0),
                      main, A.cwd);
        E.judge = j;
    }
    char *cands = judge_candidates_text();
    char *jt = xasprintf(
        "%s%s%s%d agents solved it independently. Their final answers, in random order:%s\n\n%s%s"
        "1. Compare the candidates for correctness, completeness and quality. Weigh the evidence: "
        "the checks (code that was run beats claims), whether several workers arrived at the same "
        "changes independently, and what you verify yourself in the code with the tools. The order "
        "in which the candidates are listed means nothing.\n"
        "2. Call the vote tool exactly once with the number of the best candidate and your reason.\n"
        "3. Then %s\n",
        E.live ? "All workers have finished or were stopped. " : "The task:\n<task>\n",
        E.live ? "" : E.text, E.live ? "" : "\n</task>\n\n", E.nworkers, cands,
        E.checks ? E.checks : "", E.checks ? "\n" : "",
        iso == ISO_COPY
            ? "write the final answer for the user: the chosen solution, improved with anything "
              "correct and important from the others. The chosen candidate's file changes will be "
              "applied to the project automatically; do not repeat the diff."
            : "carry out the chosen solution: apply its changes to the project with the edit and write "
              "tools (improved with anything correct from the others), verify them, and finish with "
              "the final answer for the user.");
    free(cands);
    agent_push(j, msg_user(jt, E.imgs, E.nimgs));
    free(jt);
    app_lock();
    j->running = 1;
    j->cancel = main->cancel;
    app_unlock();
    agent_run_turn(j);
    app_lock();
    j->running = 0;
    app_unlock();
    if (main->cancel) goto out;
    if (j->vote < 1 || j->vote > E.nworkers) {
        /* some models only write it */
        agent_push(j, msg_user("You have not voted: your choice counts only through the vote tool. Call it now with "
                               "the number of the best candidate and your reason, then repeat your final answer.",
                               NULL, 0));
        app_lock();
        j->running = 1;
        app_unlock();
        agent_run_turn(j);
        app_lock();
        j->running = 0;
        app_unlock();
        if (main->cancel) goto out;
    }
    int vote = j->vote, sure = 1;
    if (vote < 1 || vote > E.nworkers) {
        /* the evidence decides, else the first that answered; the user looks at it first */
        sure = 0;
        vote = 0;
        for (int i = 0; i < E.nworkers; i++) {
            if (!E.workers[i]->result || !*E.workers[i]->result) continue;
            if (!vote || (E.passed && E.passed[i] > E.passed[vote - 1])) vote = i + 1;
        }
        agent_note(main, 0, "The judge did not vote for a valid candidate: candidate %d is taken%s.", vote,
                   E.passed && E.passed[vote - 1] ? ", which passed the most checks" : "");
        sure = E.passed && E.nchecks[vote - 1] && E.passed[vote - 1] == E.nchecks[vote - 1];
    }
    agent_t *win = E.workers[vote - 1];
    if (vote == j->vote) agent_note(main, 0, "The judge voted for candidate %d (%s)%s%s", vote, win->name,
               j->vote_reason && *j->vote_reason ? ": " : ".", j->vote_reason ? j->vote_reason : "");
    if (iso == ISO_COPY && win->copy_root) {
        set_phase(4, 0);
        char *what = xasprintf("candidate %d", vote);
        orch_apply_copy(main, win->copy_root, what, CF.ensemble.auto_apply && sure);
        free(what);
    }
    char *final = j->result ? xstrdup(j->result) : (win->result ? xstrdup(win->result) : NULL);
    if (final) {
        msg_t *m = msg_new(R_ASSISTANT);
        sb_add(&m->content, final);
        m->model = xasprintf("ensemble, judge on %s", jep->name);
        agent_push(main, m);
        free(final);
    }
out:
    set_phase(0, 0);
    app_lock();
    main->running = 0;
    A.busy = 0;
    main->state = main->cancel ? AS_CANCELLED : fail ? AS_ERROR : AS_IDLE;
    if (fail && !main->cancel) {
        free(main->error);
        main->error = xstrdup(fail);
    }
    pthread_cond_broadcast(&main->done_cv);
    free(E.text);
    E.text = NULL;
    for (int i = 0; i < E.nimgs; i++) image_free(&E.imgs[i]);
    free(E.imgs);
    E.imgs = NULL;
    E.nimgs = 0;
    free(E.workers);
    E.workers = NULL;
    if (E.lastdiff)
        for (int i = 0; i < E.nworkers; i++) free(E.lastdiff[i]);
    free(E.lastdiff);
    free(E.wst);
    free(E.stopping);
    free(E.seen);
    free(E.calls_seen);
    free(E.restarts);
    E.lastdiff = NULL;
    E.wst = E.stopping = E.seen = E.calls_seen = E.restarts = NULL;
    for (int i = 0; i < E.nacts; i++) {
        free(E.acts[i].action);
        free(E.acts[i].message);
    }
    free(E.acts);
    E.acts = NULL;
    E.nacts = 0;
    E.visits = 0;
    E.live = 0;
    free(E.checks);
    free(E.passed);
    free(E.nchecks);
    E.checks = NULL;
    E.passed = E.nchecks = NULL;
    if (E.have_base) sl_free(&E.base);
    E.have_base = 0;
    E.nworkers = 0;
    E.judge = NULL;
    app_unlock();
    if (main->cancel) agent_note(main, 0, "Cancelled.");
    else if (fail) agent_note(main, 0, "The ensemble failed: %s", fail);
    session_save();
    stop_copy_servers();
    app_wake();
    return NULL;
}

/* ======================================================================
 * entry points
 * ====================================================================== */

void orch_submit(const char *text, const image_t *imgs, int nimgs)
{
    agent_t *main = A.main;
    if (A.mode == MODE_ORCHESTRA && CF.orchestra.master) {
        endpoint_t *m = conf_endpoint(CF.orchestra.master);
        if (m && m != main->ep) agent_switch_endpoint(main, m);
    }
    agent_push(main, msg_user(text, imgs, nimgs));
    if (!A.title) {
        app_lock();
        char *t = xstrdup(text);
        char *nl = strchr(t, '\n');
        if (nl) *nl = 0;
        if (strlen(t) > 80) t[u8_fit(t, 80, NULL)] = 0;
        A.title = t;
        app_unlock();
    }
    session_save_soon();
    if (A.mode == MODE_TEAM) {
        team_start(text, imgs, nimgs);
        return;
    }
    if (A.mode == MODE_ORCHESTRA) {
        /* every request is planned, follow-ups too: the master tends to
         * work alone after the first one, while the endpoints idle */
        char *names = NULL;
        int nf = orch_free_slots(main, &names);
        if (nf > 0) {
            char *t = xasprintf("Orchestra: %d subagent slot%s free (%s). Plan this request as the Orchestration "
                                "section says, also when it is a follow-up, feedback or a bug report: hand what "
                                "is independent to subagents (reproducing and narrowing a bug, testing, separate "
                                "files or areas, research) and keep the integration and small fixes.",
                                nf, nf == 1 ? " is" : "s are", names);
            agent_inbox(main, t);
            free(t);
        }
        free(names);
    }
    if (A.mode != MODE_ENSEMBLE) {
        agent_start(main);
        return;
    }
    app_lock();
    main->cancel = 0;
    main->running = 1;
    main->state = AS_WAITING;
    A.busy = 1;
    E.text = xstrdup(text);
    E.live = CF.ensemble.live;
    E.nimgs = nimgs;
    E.imgs = nimgs ? xcalloc((size_t)nimgs, sizeof(image_t)) : NULL;
    for (int i = 0; i < nimgs; i++) {
        E.imgs[i].name = xstrdup(imgs[i].name);
        E.imgs[i].mime = xstrdup(imgs[i].mime);
        E.imgs[i].b64 = xstrdup(imgs[i].b64);
        E.imgs[i].bytes = imgs[i].bytes;
        E.imgs[i].w = imgs[i].w;
        E.imgs[i].h = imgs[i].h;
    }
    app_unlock();
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&E.th, &at, ensemble_thread, NULL) != 0) {
        app_lock();
        main->running = 0;
        A.busy = 0;
        app_unlock();
        agent_note(main, 0, "cannot start the ensemble: %s", strerror(errno));
    }
    pthread_attr_destroy(&at);
}

void orch_cancel(void)
{
    agent_cancel(A.main);
    app_lock();
    for (int i = 0; i < A.nagents; i++)
        if (A.agents[i]->running) A.agents[i]->cancel = 1;
    app_unlock();
    pthread_mutex_lock(&sub_mu);
    pthread_cond_broadcast(&sub_cv);
    pthread_mutex_unlock(&sub_mu);
}

int orch_user_message(const char *text)
{
    if (A.mode == MODE_TEAM) return team_user_message(text);
    if (A.mode != MODE_ENSEMBLE) return 0;
    app_lock();
    if (!E.text || !A.busy) {
        app_unlock();
        return 0;
    }
    /* the task: a judge that starts later reads it */
    char *t = xasprintf("%s\n\n## Added by the user during the run\n\n%s", E.text, text);
    free(E.text);
    E.text = t;
    /* the workers and the judge that work now: at their next request */
    for (int i = 0; E.workers && i < E.nworkers; i++)
        if (E.workers[i] && E.workers[i]->running) agent_steer(E.workers[i], text);
    if (E.judge && E.judge->running) agent_steer(E.judge, text);
    app_unlock();
    return 1;
}

char *orch_status(void)
{
    app_lock();
    char *s = NULL;
    switch (E.phase) {
    case 1: s = xasprintf("workers %d/%d", E.ndone, E.nworkers); break;
    case 2: s = xasprintf("round %d: %d/%d", E.round, E.ndone, E.nworkers); break;
    case 3: s = xstrdup("judge"); break;
    case 4: s = xstrdup("applying"); break;
    case 6: s = xstrdup("checking"); break;
    case 5: {
        int run = 0;
        for (int i = 0; E.wst && i < E.nworkers; i++)
            if (E.wst[i] == W_RUN) run++;
        s = xasprintf("live: %d/%d working, look %d", run, E.nworkers, E.visits);
        break;
    }
    default: break;
    }
    app_unlock();
    return s ? s : team_status();
}
