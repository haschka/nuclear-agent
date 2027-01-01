/* team.c - the team mode: one task, fresh-context agents that share their
 * work through files, spread over every endpoint slot
 *
 *   plan || write the check -> ideate x K (at once) -> lanes x N (at once):
 *   each lane runs candidates, a candidate is a manager loop in a private
 *   copy (work, test; while it fails: manager names one task, a worker does
 *   it, test) -> the first candidate that passes wins -> applied
 *
 * Taken from the "team solve" workflow (memdoor) and the GVS5H paper
 * (arXiv 2608.26480) it implements: fresh agents with narrow roles, a
 * ledger of files instead of a conversation (<project>/.nuclear-agent/team/
 * <run>/), parallel ideators from different angles (memdoor); a manager
 * loop with one task per round, curated notes.md, a failing test that
 * overrides "done", a no-progress guard and summaries of cut-off work
 * (GVS5H). Our own: many candidates at once, each in its own copy and
 * judged by a test as soon as it is ready, so that more hardware buys a
 * better result (best-of-N with verification) and no node idles; the
 * first pass stops the rest; a lane whose candidate gives up starts a new
 * one that reads the others' notes; round 1 implements a proposal without
 * a manager, so an easy task costs no extra call.
 *
 * Pass or fail is never a model's call: team.test_command decides, or,
 * without one, check.sh, written at the same time as the plan. Without
 * any check there is nothing to choose by: the candidates still run, each
 * in its own copy, until their managers declare them done, and candidate 1
 * is applied, reported as not verified.
 *
 * Endpoints: team.plan / ideate[] / solve / review (the manager) / repair
 * (later workers) when set; otherwise spread over the live endpoints and
 * their slots. Each step uses its endpoint's own sampling settings. */
#define _GNU_SOURCE
#include "access.h"
#include "agent.h"

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAX_CANDS 24
#define MAX_IDEAS 4

static struct {
    const char *step; /* NULL: idle */
    int round;
    char *text;
    image_t *imgs;
    int nimgs;
} T;

static void set_step(const char *step, int round)
{
    app_lock();
    T.step = step;
    T.round = round;
    app_unlock();
    app_wake();
}

char *team_status(void)
{
    app_lock();
    char *s = NULL;
    if (T.step) s = T.round ? xasprintf("team: %s %d", T.step, T.round) : xasprintf("team: %s", T.step);
    app_unlock();
    return s;
}

/* ---- endpoints --------------------------------------------------------- */

/* the live endpoints, the default first */
static int live_eps(int *v)
{
    int n = 0;
    if (CF.default_ep < CF.neps && !CF.eps[CF.default_ep].removed) v[n++] = CF.default_ep;
    for (int i = 0; i < CF.neps && n < EP_MAX; i++)
        if (i != CF.default_ep && !CF.eps[i].removed) v[n++] = i;
    if (!n) v[n++] = CF.default_ep;
    return n;
}

/* the configured endpoint of a role, else number rot of the live ones */
static endpoint_t *role_ep(const char *name, int rot)
{
    endpoint_t *e = name && *name ? conf_endpoint(name) : NULL;
    if (e && !e->removed) return e;
    int live[EP_MAX];
    int n = live_eps(live);
    return &CF.eps[live[rot % n]];
}

static int slots(const endpoint_t *e) { return e->parallel > 0 ? e->parallel : 1; }

/* ---- ledger ------------------------------------------------------------ */

static void file_put(const char *dir, const char *name, const char *text)
{
    char *p = path_join(dir, name);
    const char *t = text ? text : "";
    if (file_write(p, t, strlen(t)) < 0) logmsg("team: cannot write %s: %s", p, strerror(errno));
    free(p);
}

/* "file, file and file" in the ledger, for a prompt */
static char *ledger_list(const char *dir, const char *const *names, int n)
{
    strbuf b;
    sb_init(&b);
    for (int i = 0; i < n; i++) {
        char *p = path_join(dir, names[i]);
        sb_printf(&b, "%s%s", i == 0 ? "" : i == n - 1 ? " and " : ", ", p);
        free(p);
    }
    return sb_steal(&b);
}

/* ---- steps ------------------------------------------------------------- */

/* a step's agent; with copy, it works in that private copy */
static agent_t *step_new(const char *role, endpoint_t *ep, int readonly, const char *copy, const char *prompt,
                         int with_images)
{
    char *name = xasprintf("team %s (%s)", role, ep->name);
    /* the plan and the check go first at a busy endpoint: every lane
     * needs them, and the lanes fill all slots from the start */
    int prio = !strcmp(role, "plan") || !strcmp(role, "check") ? AF_PRIORITY : 0;
    agent_t *a = agent_new(AK_TEAM, name, ep,
                           (readonly ? AF_READONLY : 0) | (copy ? AF_ISOLATED : 0) | AF_NO_ASK | AF_NO_AGENT | prio, A.main,
                           A.cwd);
    free(name);
    if (copy) {
        a->copy_root = xstrdup(copy);
        free(a->cwd);
        a->cwd = xstrdup(copy);
    }
    agent_push(a, msg_user(prompt, with_images ? T.imgs : NULL, with_images ? T.nimgs : 0));
    app_lock();
    a->running = 1; /* so that C-g reaches it */
    a->cancel = A.main->cancel;
    app_unlock();
    return a;
}

static void step_finish(agent_t *a)
{
    app_lock();
    a->running = 0;
    pthread_cond_broadcast(&a->done_cv);
    app_unlock();
    app_wake();
}

static void *step_thread(void *p)
{
    agent_t *a = p;
    agent_run_turn(a);
    step_finish(a);
    return NULL;
}

/* its final message (malloc'd), or a line saying that there is none */
static char *step_result(agent_t *a)
{
    app_lock();
    char *r = a->result && *a->result ? xstrdup(a->result)
                                      : xasprintf("(%s gave no answer%s%s.)", a->name, a->error ? ": " : "",
                                                  a->error ? a->error : "");
    app_unlock();
    return r;
}

/* the step's notes (errors, cut-off answers) to <file>.notes and into the
 * main conversation; nothing a step hits stays hidden. Not for a step the
 * pipeline stopped itself. */
static void step_notes(const char *dir, const char *file, agent_t *a)
{
    strbuf b;
    sb_init(&b);
    app_lock();
    for (int i = 0; i < a->n; i++)
        if (a->m[i]->role == R_NOTE && strncmp(sb_str(&a->m[i]->content), "Files you have read changed", 27))
            sb_printf(&b, "%s\n", sb_str(&a->m[i]->content));
    if (a->error) sb_printf(&b, "error: %s\n", a->error);
    app_unlock();
    if (b.len) {
        char *n = xasprintf("%s.notes", file);
        file_put(dir, n, b.s);
        free(n);
        agent_note(A.main, 0, "%s: %s", a->name, str_trim(b.s));
    }
    sb_free(&b);
}

/* run threads for agents, wait for all */
static void run_parallel(agent_t **as, int n)
{
    pthread_t th[MAX_CANDS];
    int ok[MAX_CANDS];
    for (int i = 0; i < n; i++) ok[i] = pthread_create(&th[i], NULL, step_thread, as[i]) == 0;
    for (int i = 0; i < n; i++) {
        if (ok[i]) pthread_join(th[i], NULL);
        else step_thread(as[i]);
    }
}

/* ---- the test ---------------------------------------------------------- */

enum { CHECK_PASS = 0, CHECK_FAIL = 1, CHECK_NONE = 2 };

static int have_check(const char *dir)
{
    if (CF.team.test_command && *CF.team.test_command) return 1;
    char *s = path_join(dir, "check.sh");
    int ex = file_exists(s);
    free(s);
    return ex;
}

/* the test command or check.sh, run in root (the project or a copy, whose
 * ledger at rel holds its own check.sh); the output to log in the ledger
 * dirs */
static int run_check(const char *root, const char *rel, const char *const *dirs, int ndirs, const char *log,
                     int *status)
{
    char *ldir = path_join(root, rel);
    char *script = path_join(ldir, "check.sh");
    free(ldir);
    int cmd = CF.team.test_command && *CF.team.test_command;
    if (!cmd && !file_exists(script)) {
        free(script);
        return CHECK_NONE;
    }
    const char *argv_cmd[] = {"sh", "-c", CF.team.test_command, NULL};
    const char *argv_sh[] = {"sh", script, NULL};
    proc_result r;
    int rc = access_run(root, cmd ? argv_cmd : argv_sh, CF.team.check_timeout, 1 << 18, &A.main->cancel, &r);
    *status = rc < 0 ? 127 : r.timed_out ? 124 : r.status;
    strbuf b;
    sb_init(&b);
    sb_printf(&b, "$ %s   (in %s)\n%s", cmd ? CF.team.test_command : script, root, r.out ? r.out : "");
    if (r.timed_out) sb_printf(&b, "\n(timed out after %d s)\n", CF.team.check_timeout);
    sb_printf(&b, "\nexit status: %d\n", *status);
    for (int i = 0; i < ndirs; i++) file_put(dirs[i], log, b.s);
    sb_free(&b);
    proc_result_free(&r);
    free(script);
    return *status == 0 ? CHECK_PASS : CHECK_FAIL;
}

/* what changed in root (git), for a reviewer: changes.diff in the dirs */
static void write_changes(const char *root, const char *const *dirs, int ndirs, const char *name)
{
    char *git = path_join(root, ".git");
    int is_git = file_exists(git);
    free(git);
    char *t;
    if (!is_git) {
        t = xstrdup("(Not a git repository: see the solver's decision for the files it changed.)\n");
    } else {
        const char *st[] = {"git", "status", "--short", NULL};
        const char *df[] = {"git", "diff", NULL};
        proc_result a, b;
        /* the directory's git configuration can name programs to run */
        access_run(root, st, 30, 1 << 16, &A.main->cancel, &a);
        access_run(root, df, 30, 1 << 20, &A.main->cancel, &b);
        t = xasprintf("# git status --short (it may include changes made before this run)\n%s\n# git diff\n%s",
                      a.out ? a.out : "", b.out ? b.out : "");
        proc_result_free(&a);
        proc_result_free(&b);
    }
    for (int i = 0; i < ndirs; i++) file_put(dirs[i], name, t);
    free(t);
}

/* ---- candidates -------------------------------------------------------- */

/* The candidates. Each is one manager loop in its own copy of the project
 * (after GVS5H): round 1 implements a proposal directly; while the test
 * fails, a manager (fresh, read-only) reads the task, the plan, the
 * candidate's notes.md, the last report and the captured test output, and
 * names the one next task (or DONE); a fresh worker does that task and
 * rewrites notes.md; the test runs again. A failing test overrides DONE;
 * a manager that repeats its last task ends the candidate (no progress);
 * a worker cut off at its token limit gets its partial work summarized
 * into the notes. A check a model wrote can itself be wrong, and no
 * candidate may change it: a manager reports it with CHECK, and a separate
 * agent compares it with the task (see check_review). Lanes (endpoint slots) run candidates at once; the first
 * that passes stops all others, and a lane whose candidate ended starts a
 * new one that reads what the earlier candidates learned. */

static const char *const idea_brief[MAX_IDEAS] = {
    "Propose the most direct approach that is provably correct",
    "Propose one concrete approach from a different family of techniques than the most obvious one, and "
    "compare it with the obvious approach",
    "Propose the simplest approach that is clearly correct and still meets every requirement, even if it "
    "is not the fastest; favour what is easy to verify",
    "Propose the approach that changes the least: reuse what the project (or the standard library) "
    "already has, and say exactly what to reuse",
};

#define NOTES_CAP 8000
#define MAX_REVIEWS 2 /* complaints about check.sh looked at in a run */

typedef struct {
    int k;            /* 1-based */
    endpoint_t *ep;   /* its lane's */
    int idea;         /* 0-based proposal it starts from */
    char *copy;       /* its private copy; NULL until its lane made it */
    char *cdir;       /* its folder in the ledger, as the agents see it */
    char *pdir;       /* the same folder in the project's ledger */
    agent_t *cur;     /* the agent working for it now (under the app lock) */
    int res, status, rounds, started, dirty; /* dirty: changed since its last test */
    int check_gen;    /* C.check_gen at its last test */
    char *ended;      /* why it stopped without passing */
} cand_t;

static struct {
    cand_t c[MAX_CANDS];
    int n, budget, nideas, winner; /* winner: index or -1 (under the app lock) */
    char *dir, *rel;               /* the project's ledger, and its path in the project */
    /* the preparation runs beside the first candidates (under the app lock) */
    int plan_done, check_done, ideas_done, expired;
    int check_gen, reviews, reviewing; /* corrections of check.sh, complaints, one is running */
    agent_t *prep[MAX_IDEAS + 2];
    int nprep;
    long long deadline; /* ms, 0: none */
} C;

static int run_finished; /* the lanes are done: the preparation is no longer needed */
static int over(void) { return C.winner >= 0 || A.main->cancel || C.expired || run_finished; }

/* stop the preparation's agents (a winner or the budget ends it) */
static void prep_cancel(void)
{
    for (int i = 0; i < C.nprep; i++)
        if (C.prep[i]) C.prep[i]->cancel = 1;
}

/* the first passing candidate stops the others */
static void cand_done(cand_t *c)
{
    app_lock();
    if (c->res == CHECK_PASS && C.winner < 0) {
        C.winner = (int)(c - C.c);
        for (int i = 0; i < C.n; i++)
            if (&C.c[i] != c && C.c[i].cur) C.c[i].cur->cancel = 1;
        prep_cancel();
    }
    app_unlock();
    app_wake();
}

static int cand_stopped(const cand_t *c)
{
    app_lock();
    int s = (C.winner >= 0 && C.winner != (int)(c - C.c)) || A.main->cancel || C.expired;
    app_unlock();
    return s;
}

/* a step of a candidate: runs it, unless the run is over */
static void cand_step(cand_t *c, agent_t *a)
{
    app_lock();
    c->cur = a;
    if ((C.winner >= 0 && C.winner != (int)(c - C.c)) || A.main->cancel || C.expired) a->cancel = 1;
    app_unlock();
    agent_run_turn(a);
    step_finish(a);
    app_lock();
    c->cur = NULL;
    app_unlock();
}

/* a file of a candidate: into its folder in the copy and in the project */
static void cand_put(cand_t *c, const char *name, const char *text)
{
    file_put(c->cdir, name, text);
    if (strcmp(c->cdir, c->pdir)) file_put(c->pdir, name, text);
}

static char *cand_read(const cand_t *c, const char *name)
{
    char *p = path_join(c->cdir, name);
    size_t len;
    char *t = file_read(p, &len);
    free(p);
    return t;
}

/* notes.md: capped (the head goes), mirrored into the project's ledger */
static void cand_sync_notes(cand_t *c)
{
    char *t = cand_read(c, "notes.md");
    if (!t) return;
    size_t n = strlen(t);
    if (n > 2 * NOTES_CAP) {
        char *cut = xasprintf("(older notes cut)\n%s", t + n - NOTES_CAP);
        free(t);
        t = cut;
        file_put(c->cdir, "notes.md", t);
    }
    if (strcmp(c->cdir, c->pdir)) file_put(c->pdir, "notes.md", t);
    free(t);
}

/* the other candidates' notes, readable from this one's copy; the list of
 * them for a prompt (malloc'd, "" if none) */
static char *cand_share_notes(cand_t *c)
{
    strbuf b;
    sb_init(&b);
    app_lock();
    int n = C.n;
    app_unlock();
    for (int i = 0; i < n; i++) {
        cand_t *o = &C.c[i];
        if (o == c || !o->started) continue;
        char *src = path_join(o->pdir, "notes.md");
        size_t len;
        char *t = file_read(src, &len);
        free(src);
        if (!t) continue;
        char *rel = xasprintf("%s/cand-%d", C.rel, o->k);
        char *root = c->copy ? c->copy : A.cwd;
        char *d = path_join(root, rel);
        if (c->copy) {
            mkdir_p(d);
            file_put(d, "notes.md", t);
        }
        sb_printf(&b, "%s%s/notes.md%s", b.len ? ", " : "", d, o->ended ? " (it gave up)" : "");
        free(d);
        free(rel);
        free(t);
    }
    return sb_steal(&b);
}

/* the shared ledger files into the candidate's copy (they appear while it works) */
static void cand_sync_ledger(cand_t *c)
{
    if (!c->copy) return;
    char *cd = path_join(c->copy, C.rel);
    static const char *const fixed[] = {"task.md", "plan.md", "check.sh", "check.md"};
    for (int i = 0; i < 4 + MAX_IDEAS; i++) {
        char nb[32];
        const char *n = i < 4 ? fixed[i] : (snprintf(nb, sizeof(nb), "proposal-%c.md", 'a' + i - 4), nb);
        char *src = path_join(C.dir, n), *dst = path_join(cd, n);
        size_t ls, ld;
        char *a = file_read(src, &ls), *b = file_exists(dst) ? file_read(dst, &ld) : NULL;
        if (a && (!b || ls != ld || memcmp(a, b, ls))) {
            file_write(dst, a, ls);
            if (!strcmp(n, "check.sh")) chmod(dst, 0755);
        }
        free(a);
        free(b);
        free(src);
        free(dst);
    }
    free(cd);
}

static int flag(const int *f)
{
    app_lock();
    int v = *f;
    app_unlock();
    return v;
}

/* the candidate's test; final: the last one, after the run (also when the
 * budget is spent) */
static void cand_test(cand_t *c, int final)
{
    /* the check may still be in the making */
    while (!final && !flag(&C.check_done) && !cand_stopped(c)) usleep(500 * 1000);
    if (!final && cand_stopped(c)) return;
    c->check_gen = flag(&C.check_gen); /* before the copy: a newer check counts as not seen */
    cand_sync_ledger(c);
    c->dirty = 0;
    char *log = xasprintf("test-%d.log", c->rounds);
    const char *dirs[] = {c->cdir, c->pdir};
    c->res = run_check(c->copy ? c->copy : A.cwd, C.rel, dirs, strcmp(c->cdir, c->pdir) ? 2 : 1, log, &c->status);
    free(log);
}

/* the partial work of a worker cut off at its limit, summarized into the
 * notes so that the next round builds on it */
static void cand_summarize_cutoff(cand_t *c, agent_t *w)
{
    int cut = 0;
    strbuf part;
    sb_init(&part);
    app_lock();
    for (int i = 0; i < w->n; i++)
        if (w->m[i]->role == R_NOTE && strstr(sb_str(&w->m[i]->content), "cut off")) cut = 1;
    if (!w->result || !*w->result) cut = 1;
    for (int i = w->n - 1; i >= 0 && cut; i--) {
        msg_t *m = w->m[i];
        if (m->role != R_ASSISTANT || m->archived) continue;
        const char *r = sb_str(&m->reasoning), *t = sb_str(&m->content);
        size_t lr = strlen(r), lt = strlen(t);
        if (lr > 24000) r += lr - 24000;
        if (lt > 24000) t += lt - 24000;
        sb_printf(&part, "%s\n%s", r, t);
        break;
    }
    app_unlock();
    if (!cut || !part.len || cand_stopped(c)) {
        sb_free(&part);
        return;
    }
    char *pr = xasprintf("A worker on this task was cut off before it finished. Here is the end of its partial "
                         "work:\n\n<partial>\n%s\n</partial>\n\nSummarize in at most 25 lines what it found, "
                         "decided and changed, and what was left open, so that the next worker can go on "
                         "from there. Do not use tools; answer with the summary only.",
                         part.s);
    sb_free(&part);
    char *role = xasprintf("summary %d", c->k);
    agent_t *s = step_new(role, c->ep, 1, c->copy, pr, 0);
    free(role);
    free(pr);
    cand_step(c, s);
    char *r = step_result(s);
    char *old = cand_read(c, "notes.md");
    char *t = xasprintf("%s\n\n## Round %d was cut off; summary of its partial work\n\n%s\n", old ? old : "",
                        c->rounds, r);
    file_put(c->cdir, "notes.md", t);
    free(t);
    free(old);
    free(r);
}

/* "TASK: ..." or "DONE" from a manager's answer; returns the task
 * (malloc'd), or NULL for DONE */
static char *parse_manager(const char *ans)
{
    const char *p = ans;
    int done = 0;
    while (*p) {
        while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '*' || *p == '#' || *p == '>' || *p == '`') p++;
        /* DONE alone on its line; "Done reading the log." says something else */
        if (!strncasecmp(p, "DONE", 4) && p[4 + strspn(p + 4, " \t.!*`")] == '\n') done = 1;
        if (!strncasecmp(p, "DONE", 4) && !p[4 + strspn(p + 4, " \t.!*`\r\n")]) done = 1;
        if (!strncasecmp(p, "TASK", 4)) {
            p += 4;
            while (*p == ':' || *p == '*' || *p == ' ') p++;
            return xstrdup(p);
        }
        const char *e = strchr(p, '\n');
        if (!e) break;
        p = e + 1;
    }
    if (done) return NULL; /* a TASK after it would count more */
    return xstrdup(ans); /* no marker: the whole answer is the task */
}

/* a task's words, for the no-progress guard */
static char *task_key(const char *t)
{
    strbuf b;
    sb_init(&b);
    for (const char *p = t; *p && b.len < 400; p++)
        if ((unsigned char)*p > ' ') sb_addc(&b, (char)tolower((unsigned char)*p));
    return sb_steal(&b);
}

/* the reason after "CHECK:" at the start of a manager's answer (it points
 * into ans), or NULL */
static const char *parse_check_complaint(const char *ans)
{
    ans += strspn(ans, " \t\r\n*#>`");
    if (strncmp(ans, "CHECK", 5)) return NULL;
    const char *p = ans + 5 + strspn(ans + 5, "* ");
    return *p == ':' ? p + 1 + strspn(p + 1, "* ") : NULL;
}

/* A manager says that check.sh contradicts the task. An agent that has no
 * part in any candidate decides, and corrects the script only then. Returns
 * 1 when there is a check the candidate was not tested with yet. */
static int check_review(cand_t *c, const char *why)
{
    int run = 0;
    for (;;) {
        app_lock();
        int newer = C.check_gen > c->check_gen, busy = C.reviewing;
        if (!newer && !busy && C.reviews < MAX_REVIEWS) {
            C.reviewing = run = 1;
            C.reviews++;
        }
        app_unlock();
        if (newer) return 1;
        if (run || !busy || cand_stopped(c)) break;
        usleep(300 * 1000);
    }
    if (!run) return 0;
    char *check = path_join(C.dir, "check.sh"), *task = path_join(C.dir, "task.md");
    size_t l0 = 0, l1 = 0;
    char *before = file_read(check, &l0);
    char *pr = xasprintf(
        "The script %s checks solutions of the task in %s. Someone whose solution fails it says that the "
        "script is wrong:\n\n<complaint>\n%s\n</complaint>\n\n"
        "Decide from the task and the project's documented interfaces alone; the complaint may be mistaken "
        "or self-serving. Only if the script demands something that contradicts them, correct exactly that "
        "in the script, so that it tests the right behaviour; otherwise leave it unchanged. Never remove a "
        "test or make one weaker to let a solution pass, and change no other file. Your final message: "
        "whether the script was wrong, and why.",
        check, task, why);
    agent_t *a = step_new("check review", c->ep, 0, NULL, pr, 0);
    free(pr);
    cand_step(c, a);
    char *r = step_result(a), *name = xasprintf("check-review-%d.md", flag(&C.reviews));
    file_put(C.dir, name, r);
    cand_put(c, name, r); /* for the candidate's next manager */
    free(name);
    free(r);
    char *after = file_read(check, &l1);
    if (before && (!after || !l1 || cand_stopped(c))) {
        file_write(check, before, l0); /* half done work does not count */
        free(after);
        after = NULL;
    }
    int changed = before && after && (l0 != l1 || memcmp(before, after, l0));
    if (before) chmod(check, 0755);
    app_lock();
    if (changed) C.check_gen++;
    C.reviewing = 0;
    app_unlock();
    free(before);
    free(after);
    free(check);
    free(task);
    return changed;
}

/* one candidate: its manager loop */
static void cand_run(cand_t *c, int restart)
{
    char *dfiles = NULL, *idea = NULL;
    char *notes = path_join(c->cdir, "notes.md");
    char *last_key = NULL;
    int dones = 0, has = 1;
    for (c->rounds = 1; c->rounds <= CF.team.rounds && !cand_stopped(c); c->rounds++) {
        char *task = NULL;
        /* what the preparation has ready by now */
        cand_sync_ledger(c);
        app_lock();
        int plan = C.plan_done, ideas = C.ideas_done, nideas = C.nideas;
        if (C.check_done) has = have_check(C.dir);
        app_unlock();
        free(dfiles);
        free(idea);
        {
            const char *in[] = {"task.md", "plan.md"};
            dfiles = ledger_list(C.dir, in, plan ? 2 : 1);
        }
        if (ideas && nideas) {
            if (c->idea < 0) c->idea = (c->k - 1) % nideas;
            idea = xasprintf("%s/proposal-%c.md", C.dir, 'a' + c->idea);
        } else {
            idea = NULL;
        }
        if (c->rounds > 1) {
            /* the manager names the next task */
            char *others = cand_share_notes(c);
            {
                const char *dirs[] = {c->cdir, c->pdir};
                write_changes(c->copy ? c->copy : A.cwd, dirs, strcmp(c->cdir, c->pdir) ? 2 : 1, "changes.diff");
            }
            char *ans;
            /* only a check a model wrote, and not for ever */
            int may_complain = has && !(CF.team.test_command && *CF.team.test_command) &&
                               flag(&C.reviews) < MAX_REVIEWS;
            {
                char *pr = xasprintf(
                    "You are the manager of candidate %d, round %d of %d. Read %s%s%s, the "
                    "candidate's notes %s, its changes %s/changes.diff, its last report %s/worker-%d.md%s%s%s. Look at the code in your copy "
                    "of the project as far as needed.\n\n"
                    "%s\n\n"
                    "Decide the ONE next task for a fresh worker that sees only the ledger and your task: "
                    "small enough for one worker, concrete (which file, what to change, how to check it), "
                    "aimed at what the evidence shows is wrong; when the approach itself is the problem, the "
                    "task may be to replace it. Base it on the captured test output, not on what earlier "
                    "workers claim. Do not change anything yourself.\n\n"
                    "Answer with TASK: <the task> on the first line and the task's details after it%s.%s",
                    c->k, c->rounds, CF.team.rounds, dfiles, idea ? ", the proposal it started from " : "",
                    idea ? idea : "", notes, c->cdir, c->cdir, c->rounds - 1,
                    has ? ", and the test log " : "", has ? c->cdir : "", has ? "/test-N.log (the newest N)" : "",
                    has ? "The candidate's test fails: the work is not done." : "There is no test: judge the "
                    "work yourself, and run it on examples to be sure.",
                    has ? "" : ", or DONE on the first line when the task is fully solved",
                    may_complain ? "\n\nThe check script was written by a model and can be wrong. Workers cannot "
                    "change it (every test uses the original), so never make that a task. If a failing "
                    "test contradicts the task itself, answer instead with CHECK: on the first line, and "
                    "then which test is wrong, what it demands and which words of the task or of the "
                    "project's interfaces say otherwise; it is then reviewed. Earlier reviews are in "
                    "check-review-N.md in the candidate's folder." : "");
                if (*others) {
                    char *t = xasprintf("%s\n\nOther candidates work on the same task in other copies; their "
                                        "notes (findings, failures) are in %s. Use their facts, not their code.",
                                        pr, others);
                    free(pr);
                    pr = t;
                }
                char *role = xasprintf("manage %d", c->k);
                endpoint_t *ep = CF.team.review && *CF.team.review ? role_ep(CF.team.review, 0) : c->ep;
                agent_t *m = step_new(role, ep, 1, c->copy, pr, 0);
                free(role);
                free(pr);
                cand_step(c, m);
                if (cand_stopped(c)) {
                    free(others);
                    break;
                }
                ans = step_result(m);
                char *n = xasprintf("manager-%d.md", c->rounds);
                cand_put(c, n, ans);
                free(n);
                char *nn = xasprintf("cand-%d/manage-%d", c->k, c->rounds);
                step_notes(C.dir, nn, m);
                free(nn);
            }
            free(others);
            const char *why = may_complain ? parse_check_complaint(ans) : NULL;
            if (why) {
                int newer = check_review(c, why);
                free(ans);
                if (cand_stopped(c)) break;
                if (newer) {
                    cand_test(c, 0);
                    if (c->res == CHECK_PASS) {
                        cand_done(c);
                        break;
                    }
                }
                c->rounds--; /* no work was done: ask again (at most MAX_REVIEWS times a run) */
                continue;
            }
            task = parse_manager(ans);
            free(ans);
            if (!task) {
                if (!has) {
                    c->ended = xstrdup("the manager declared it done");
                    break;
                }
                if (++dones >= 2) {
                    c->ended = xstrdup("the manager declared it done twice while the test failed");
                    break;
                }
                c->rounds--; /* the test overrides DONE: ask again */
                continue;
            }
            char *key = task_key(task);
            if (last_key && !strcmp(key, last_key)) {
                free(key);
                free(task);
                c->ended = xstrdup("the manager repeated its last task (no progress)");
                break;
            }
            free(last_key);
            last_key = key;
        }
        /* the worker */
        char *pr;
        if (c->rounds == 1) {
            char *others = restart ? cand_share_notes(c) : xstrdup("");
            char *start = idea ? xasprintf("Read %s and the proposal %s (the other proposals are next to it; "
                                           "borrow from them where they are better). Implement the approach",
                                           dfiles, idea)
                               : xasprintf("Read %s. Solve the task directly: choose the approach you can "
                                           "make correct, and implement it",
                                           dfiles);
            pr = xasprintf(
                "You are the worker of candidate %d. %s in your copy of the project and run it on examples, "
                "edge cases included, to see that it works%s.%s%s%s\n\n"
                "At the end, write %s as a whole (at most %d characters): what is known, what you decided "
                "and why, what you tried, what failed and why, what is open. Do not change the tests or the "
                "check script. Your final message: what you did, a short correctness argument, and every "
                "file you changed.",
                c->k, start, " (the task's check is check.sh next to task.md once it exists; run it then)",
                *others ? " Earlier candidates did not get it to pass; their notes are in " : "", others,
                *others ? ": learn from their failures, but start fresh." : "", notes, NOTES_CAP);
            free(start);
            free(others);
        } else {
            pr = xasprintf(
                "You are a worker of candidate %d. Read %s and the candidate's notes %s, then do this one "
                "task in your copy of the project:\n\n<task>\n%s\n</task>\n\n"
                "Check your change by running it%s. Do only this task. At the end, rewrite %s as a whole "
                "(at most %d characters): keep what is still true, add what you found, tried and changed, "
                "and what failed and why. Do not change the tests or the check script. Your final message: "
                "what you changed and what you saw when you ran it.",
                c->k, dfiles, notes, task, has ? " (check.sh in the ledger runs the check)" : "", notes,
                NOTES_CAP);
        }
        free(task);
        char *role = xasprintf("work %d.%d", c->k, c->rounds);
        endpoint_t *ep = c->rounds > 1 && CF.team.repair && *CF.team.repair ? role_ep(CF.team.repair, 0) : c->ep;
        agent_t *w = step_new(role, ep, 0, c->copy, pr, c->rounds == 1);
        free(role);
        free(pr);
        c->dirty = 1;
        cand_step(c, w);
        if (cand_stopped(c)) break;
        char *r = step_result(w);
        char *n = xasprintf("worker-%d.md", c->rounds);
        cand_put(c, n, r);
        free(n);
        free(r);
        char *nn = xasprintf("cand-%d/work-%d", c->k, c->rounds);
        step_notes(C.dir, nn, w);
        free(nn);
        cand_summarize_cutoff(c, w);
        cand_sync_notes(c);
        if (cand_stopped(c)) break;
        cand_test(c, 0);
        if (c->res == CHECK_PASS) {
            cand_done(c);
            break;
        }
    }
    if (c->rounds > CF.team.rounds) c->rounds = CF.team.rounds;
    if (c->res != CHECK_PASS && !c->ended && !cand_stopped(c) && has)
        c->ended = xasprintf("no pass in %d rounds", CF.team.rounds);
    free(last_key);
    free(notes);
    free(idea);
    free(dfiles);
}

/* a lane: one endpoint slot that runs candidates, each in its own copy,
 * until one passes or the budget is spent */
typedef struct {
    endpoint_t *ep;
} lane_t;

static pthread_mutex_t lane_mu = PTHREAD_MUTEX_INITIALIZER;
static int lanes_total;

static void *lane_thread(void *p)
{
    lane_t *l = p;
    for (;;) {
        app_lock();
        int stop = over() || C.n >= C.budget;
        int i = stop ? -1 : C.n++;
        app_unlock();
        if (i < 0) break;
        cand_t *c = &C.c[i];
        c->k = i + 1;
        /* an endpoint deleted during the run: the lane goes on elsewhere */
        app_lock();
        if (l->ep->removed) l->ep = role_ep(NULL, i);
        app_unlock();
        c->ep = l->ep;
        c->idea = -1; /* chosen when the proposals exist */
        c->res = -1;
        char *rel = xasprintf("cand-%d", c->k);
        c->pdir = path_join(C.dir, rel);
        mkdir_p(c->pdir);
        char *err = NULL;
        pthread_mutex_lock(&lane_mu); /* one copy at a time: the disk, not the nodes, is the limit */
        c->copy = orch_copy_make(100 + i, &err);
        pthread_mutex_unlock(&lane_mu);
        if (!c->copy) {
            agent_note(A.main, 0, "Team: candidate %d: %s", c->k, err);
            free(err);
            c->ended = xstrdup("no copy");
            free(rel);
            break;
        }
        char *cr = path_join(C.rel, rel);
        c->cdir = path_join(c->copy, cr);
        free(cr);
        mkdir_p(c->cdir);
        free(rel);
        app_lock();
        c->started = 1;
        app_unlock();
        cand_run(c, i >= lanes_total);
        if (c->ended && !cand_stopped(c))
            agent_note(A.main, 0, "Team: candidate %d (%s) ended: %s.", c->k, c->ep->name, c->ended);
    }
    return NULL;
}

/* how far a failing candidate got: lines of its last test log that report a pass */
static int cand_score(const cand_t *c)
{
    if (!c->started || !c->rounds) return -1;
    char *n = xasprintf("test-%d.log", c->rounds);
    char *p = path_join(c->pdir, n);
    free(n);
    size_t len;
    char *t = file_read(p, &len);
    free(p);
    if (!t) return -1;
    int s = 0;
    for (char *l = t; l && *l;) {
        char *e = strchr(l, '\n');
        while (*l == ' ' || *l == '\t') l++;
        if (!strncasecmp(l, "ok", 2) || !strncasecmp(l, "pass", 4) || strstr(l, " PASS")) s++;
        l = e ? e + 1 : NULL;
    }
    free(t);
    return s;
}

static void *final_test_thread(void *p)
{
    cand_t *c = p;
    c->rounds = NA_MAX(1, c->rounds);
    cand_test(c, 1);
    return NULL;
}

/* ---- the preparation, beside the first candidates ---------------------- */

static void prep_add(agent_t *a)
{
    app_lock();
    if (C.nprep < (int)(sizeof(C.prep) / sizeof(C.prep[0]))) C.prep[C.nprep++] = a;
    if (over()) a->cancel = 1;
    app_unlock();
}

static void set_flag(int *f)
{
    app_lock();
    *f = 1;
    app_unlock();
    app_wake();
}

/* the check: a short script, written while the candidates work */
static void *check_thread(void *p)
{
    endpoint_t *ep = p;
    char *task = path_join(C.dir, "task.md");
    char *check = path_join(C.dir, "check.sh");
    char *pr = xasprintf(
        "You write the check for a task that other agents are solving right now; they wait for it, so be "
        "quick. Read the task in %s and look at the project as far as needed. Then write an executable "
        "shell script at %s that runs with the project's top directory (or a copy of it) as the current "
        "directory and uses relative paths only. It builds what is needed and tests the required "
        "behaviour: the examples of the task, the edge cases the task implies, random small inputs "
        "against a simple brute-force reference where one is easy to write, and a few inputs of the "
        "largest allowed size against the time limit. It prints one line per test, exits 0 only when "
        "everything passes, and runs in a few minutes. Keep it short (well under 300 lines): a precise "
        "check beats a long one. It must fail on the project as it is now if the task needs a change. "
        "Write only this file; do not solve the task. Your final message: what the check tests.",
        task, check);
    agent_t *a = step_new("check", ep, 0, NULL, pr, 1);
    free(pr);
    prep_add(a);
    agent_run_turn(a);
    step_finish(a);
    if (!file_exists(check) && !flag(&C.expired) && !over()) {
        /* one reminder in the same conversation */
        char *t = xasprintf("The check script %s does not exist yet. Write it now with the write tool "
                            "(only that file), then answer with one line saying that it is done.",
                            check);
        agent_push(a, msg_user(t, NULL, 0));
        free(t);
        app_lock();
        a->running = 1;
        app_unlock();
        step_thread(a);
    }
    if (file_exists(check)) chmod(check, 0755);
    char *r = step_result(a);
    file_put(C.dir, "check.md", r);
    free(r);
    step_notes(C.dir, "check", a);
    set_flag(&C.check_done);
    free(task);
    free(check);
    return NULL;
}

/* the plan, then the proposals; the check beside them */
static void *prep_thread(void *p)
{
    (void)p;
    int live[EP_MAX];
    int nl = live_eps(live);
    endpoint_t *e_plan = role_ep(CF.team.plan, 0);
    pthread_t cth;
    int cok = 0;
    if (!flag(&C.check_done))
        cok = pthread_create(&cth, NULL, check_thread, role_ep(NULL, nl > 1 ? 1 : 0)) == 0;
    char *task = path_join(C.dir, "task.md");
    char *pr = xasprintf(
        "You are the planner. Read the task in %s and look at the project as far as needed.\n\n"
        "Your final message becomes plan.md for the next agents: the decomposition of the task, the "
        "requirements a correct solution must meet (including edge cases), two to four candidate "
        "approaches with their trade-offs and costs, the files involved, and how the result can be "
        "verified. Be concise: the other agents are already working. Do not solve the task and do not "
        "change the project.",
        task);
    free(task);
    agent_t *a = step_new("plan", e_plan, 1, NULL, pr, 1);
    free(pr);
    prep_add(a);
    agent_run_turn(a);
    step_finish(a);
    if (!over()) {
        char *r = step_result(a);
        file_put(C.dir, "plan.md", r);
        free(r);
        step_notes(C.dir, "plan", a);
        set_flag(&C.plan_done);
    }
    /* the proposals, at once, on other endpoints than the plan's */
    if (!over()) {
        set_step("ideate", 0);
        int k = CF.team.ideators > 0 ? CF.team.ideators : NA_MAX(2, nl);
        if (k > MAX_IDEAS) k = MAX_IDEAS;
        agent_t *as[MAX_IDEAS];
        static const char *const in[] = {"task.md", "plan.md"};
        char *files = ledger_list(C.dir, in, 2);
        for (int i = 0; i < k; i++) {
            pr = xasprintf(
                "You are ideator %c. Read %s. %s: the algorithm or change in concrete steps (pseudocode or "
                "exact edits), why it is correct, its cost, and the pitfalls (off-by-one, overflow, empty "
                "input, error paths). Your final message is the proposal. Do not change anything.",
                'A' + i, files, idea_brief[i]);
            char *role = xasprintf("ideate %c", 'A' + i);
            endpoint_t *ep = (size_t)i < CF.team.ideate.n && *CF.team.ideate.v[i] ? role_ep(CF.team.ideate.v[i], 0)
                                                                                 : role_ep(NULL, 1 + i);
            as[i] = step_new(role, ep, 1, NULL, pr, 1);
            prep_add(as[i]);
            free(role);
            free(pr);
        }
        free(files);
        run_parallel(as, k);
        if (!over()) {
            for (int i = 0; i < k; i++) {
                char *n = xasprintf("proposal-%c.md", 'a' + i);
                char *r = step_result(as[i]);
                file_put(C.dir, n, r);
                free(r);
                free(n);
                n = xasprintf("ideate-%c", 'a' + i);
                step_notes(C.dir, n, as[i]);
                free(n);
            }
            app_lock();
            C.nideas = k;
            C.ideas_done = 1;
            app_unlock();
        }
        set_step("solve", 0);
    }
    if (cok) pthread_join(cth, NULL);
    else set_flag(&C.check_done);
    return NULL;
}

/* the time budget: when it is spent, every agent of the run stops */

static void *watch_thread(void *p)
{
    (void)p;
    while (!flag(&run_finished)) {
        if (now_ms() >= C.deadline) {
            app_lock();
            if (!over()) {
                C.expired = 1;
                for (int i = 0; i < C.n; i++)
                    if (C.c[i].cur) C.c[i].cur->cancel = 1;
                prep_cancel();
            }
            app_unlock();
            agent_note(A.main, 0, "Team: the time budget of %d minutes is spent; the best candidate so far is chosen.",
                       CF.team.budget);
            break;
        }
        usleep(500 * 1000);
    }
    return NULL;
}

/* ---- the pipeline ------------------------------------------------------ */

static void *team_thread(void *p)
{
    (void)p;
    agent_t *main = A.main;
    int live[EP_MAX];
    int nl = live_eps(live);
    int has_cmd = CF.team.test_command && *CF.team.test_command;

    char ts[32];
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(ts, sizeof(ts), "%Y%m%d-%H%M%S", &tm);
    char *rid = rand_id("");
    memset(&C, 0, sizeof(C));
    C.winner = -1;
    C.rel = xasprintf(".nuclear-agent/team/%s-%.4s", ts, rid);
    free(rid);
    C.dir = path_join(A.cwd, C.rel);
    char *final = NULL;
    int copies = 0;
    if (mkdir_p(C.dir) < 0) {
        agent_note(main, 0, "Team: cannot create the ledger %s: %s", C.dir, strerror(errno));
        goto out;
    }
    {
        char *hist = orch_history_text();
        strbuf t;
        sb_init(&t);
        sb_add(&t, "# Task\n\n");
        if (hist) sb_printf(&t, "## Earlier in the conversation\n%s\n\n## The current request\n\n", hist);
        sb_add(&t, T.text);
        sb_add(&t, "\n");
        file_put(C.dir, "task.md", t.s);
        sb_free(&t);
        free(hist);
    }
    char *task = path_join(C.dir, "task.md");
    char *check = path_join(C.dir, "check.sh");

    /* 1. at once: the check, the plan (then the proposals) and the first
     * candidates, which solve the task directly; candidates that start
     * later get the plan and the proposals. Every slot works from the
     * first minute. */
    run_finished = 0;
    C.deadline = CF.team.budget > 0 ? now_ms() + (long long)CF.team.budget * 60000 : 0;
    if (has_cmd) C.check_done = 1;
    set_step("solve", 0);
    pthread_t prep_th, watch_th;
    int prep_ok = pthread_create(&prep_th, NULL, prep_thread, NULL) == 0;
    if (!prep_ok) {
        app_lock();
        C.plan_done = C.check_done = 1;
        app_unlock();
    }
    int watch_ok = C.deadline && pthread_create(&watch_th, NULL, watch_thread, NULL) == 0;
    {
        endpoint_t *fixed = CF.team.solve && *CF.team.solve ? role_ep(CF.team.solve, 0) : NULL;
        lane_t lanes[MAX_CANDS];
        int nlanes = 0;
        int want = CF.team.solvers > 0 ? CF.team.solvers : 0;
        if (!want) {
            if (fixed) want = NA_MIN(slots(fixed), 2);
            else {
                for (int i = 0; i < nl; i++) want += NA_MIN(slots(&CF.eps[live[i]]), 2);
                want = NA_MIN(want, 8);
            }
        }
        want = NA_MAX(1, NA_MIN(want, MAX_CANDS));
        /* round-robin: every endpoint gets a lane before any gets a second */
        int given[EP_MAX] = {0};
        for (int r = 0; nlanes < want && r < MAX_CANDS; r++)
            for (int j = 0; j < (fixed ? 1 : nl) && nlanes < want; j++) {
                endpoint_t *e = fixed ? fixed : &CF.eps[live[j]];
                int cap = CF.team.solvers > 0 || fixed ? MAX_CANDS : NA_MIN(slots(e), 2);
                if (given[j] > r || given[j] >= cap) continue;
                given[j]++;
                lanes[nlanes++] = (lane_t){e};
            }
        if (!nlanes) lanes[nlanes++] = (lane_t){role_ep(NULL, 0)};
        orch_copies_begin();
        copies = 1;
        lanes_total = nlanes;
        C.budget = CF.team.candidates > 0 ? CF.team.candidates : 2 * nlanes;
        if (C.budget > MAX_CANDS) C.budget = MAX_CANDS;
        if (C.budget < nlanes) C.budget = nlanes;
        agent_note(main, 0,
                   "Team: %d lanes on %s, up to %d candidates of up to %d rounds, each in its own copy, "
                   "while the check and the plan are written; the first that passes the test wins.",
                   nlanes, fixed ? fixed->name : "all endpoints", C.budget, CF.team.rounds);
        pthread_t th[MAX_CANDS];
        int ok[MAX_CANDS];
        for (int i = 0; i < nlanes; i++) ok[i] = pthread_create(&th[i], NULL, lane_thread, &lanes[i]) == 0;
        for (int i = 0; i < nlanes; i++) {
            if (ok[i]) pthread_join(th[i], NULL);
            else lane_thread(&lanes[i]);
        }
        /* the run is over: the preparation and the watch end too */
        app_lock();
        prep_cancel();
        run_finished = 1;
        app_unlock();
        if (prep_ok) pthread_join(prep_th, NULL);
        if (watch_ok) pthread_join(watch_th, NULL);
        int has = have_check(C.dir);
        /* candidates whose last work was not tested (the budget cut it): tested now */
        if (C.winner < 0 && has && !main->cancel) {
            set_step("final tests", 0);
            pthread_t ft[MAX_CANDS];
            int fok[MAX_CANDS] = {0};
            for (int i = 0; i < C.n; i++)
                if (C.c[i].started && C.c[i].dirty)
                    fok[i] = pthread_create(&ft[i], NULL, final_test_thread, &C.c[i]) == 0;
            for (int i = 0; i < C.n; i++)
                if (fok[i]) pthread_join(ft[i], NULL);
            for (int i = 0; i < C.n && C.winner < 0; i++)
                if (C.c[i].started && C.c[i].res == CHECK_PASS) C.winner = i;
        }
        if (main->cancel) goto out_files;

        /* 4. the winner, else the candidate that got furthest, goes into the project */
        int w = C.winner, passed = w >= 0;
        if (!passed) {
            int best = -2;
            for (int i = 0; i < C.n; i++) {
                if (!C.c[i].started) continue;
                int s = cand_score(&C.c[i]);
                if (s > best) {
                    best = s;
                    w = i;
                }
            }
        }
        if (w < 0) {
            agent_note(main, 0, "No candidate could be started.");
            goto out_files;
        }
        cand_t *c = &C.c[w];
        int applied = 1;
        if (c->copy) {
            set_step("apply", 0);
            char *what = xasprintf("candidate %d", c->k);
            applied = orch_apply_copy(main, c->copy, what, 0);
            free(what);
        }
        strbuf b;
        sb_init(&b);
        if (!has)
            sb_printf(&b, "**Team result: not verified** (there is no test command and no check); %d round%s%s%s.\n\n",
                      c->rounds, c->rounds == 1 ? "" : "s", c->ended ? ", " : "", c->ended ? c->ended : "");
        else if (passed)
            sb_printf(&b, "**Team result: passed.** Candidate %d (on %s) passed the test in round %d; %d candidate%s "
                          "tried.\n\n",
                      c->k, c->ep->name, c->rounds, C.n, C.n == 1 ? "" : "s");
        else
            sb_printf(&b, "**Team result: FAILED.** None of %d candidates passed the test; candidate %d got "
                          "furthest (its last test exited with %d).\n\n",
                      C.n, c->k, c->status);
        if (applied == 2) sb_add(&b, "It changed no files.\n\n");
        if (!applied) sb_printf(&b, "Its changes were **not applied**; they are in `%s`.\n\n", c->copy);
        char *wn = xasprintf("worker-%d.md", c->rounds);
        char *d = cand_read(c, wn);
        if (!d) {
            free(wn);
            wn = xstrdup("worker-1.md");
            d = cand_read(c, wn);
        }
        if (d) sb_printf(&b, "%s\n\n", d);
        free(d);
        free(wn);
        char *nt = cand_read(c, "notes.md");
        if (nt && c->rounds > 1) sb_printf(&b, "## Notes\n\n%s\n\n", nt);
        free(nt);
        sb_printf(&b, "The plan, %d proposals and every candidate's rounds (manager tasks, reports, notes, test "
                      "logs) are in `%s/`.",
                  C.nideas, C.rel);
        final = sb_steal(&b);
    }
    if (final) {
        msg_t *m = msg_new(R_ASSISTANT);
        sb_add(&m->content, final);
        m->model = C.n ? xasprintf("team, %d candidates", C.n) : xstrdup("team");
        agent_push(main, m);
    }
out_files:
    free(task);
    free(check);
out:
    if (copies) orch_copies_end();
    set_step(NULL, 0);
    app_lock();
    main->running = 0;
    A.busy = 0;
    main->state = main->cancel ? AS_CANCELLED : AS_IDLE;
    pthread_cond_broadcast(&main->done_cv);
    free(T.text);
    T.text = NULL;
    for (int i = 0; i < T.nimgs; i++) image_free(&T.imgs[i]);
    free(T.imgs);
    T.imgs = NULL;
    T.nimgs = 0;
    for (int i = 0; i < C.n; i++) {
        free(C.c[i].copy);
        free(C.c[i].cdir);
        free(C.c[i].pdir);
        free(C.c[i].ended);
        C.c[i].cur = NULL;
    }
    app_unlock();
    if (main->cancel) agent_note(main, 0, "Cancelled.");
    free(final);
    app_lock();
    free(C.dir);
    free(C.rel);
    C.dir = C.rel = NULL; /* no run: team_user_message looks at it */
    app_unlock();
    session_save();
    app_wake();
    return NULL;
}

int team_user_message(const char *text)
{
    app_lock();
    if (!C.dir || !A.busy) {
        app_unlock();
        return 0;
    }
    /* the ledger's task: the steps that start later read it, and the
     * candidates' copies get it with the other ledger files */
    char *p = path_join(C.dir, "task.md");
    char *old = file_read(p, NULL);
    char *t = xasprintf("%s\n\n## Added by the user during the run\n\n%s\n", old ? old : "", text);
    file_write(p, t, strlen(t));
    free(t);
    free(old);
    free(p);
    /* the steps that work now: at their next request */
    for (int i = 0; i < A.nagents; i++) {
        agent_t *a = A.agents[i];
        if (a->kind == AK_TEAM && a->running) agent_steer(a, text);
    }
    app_unlock();
    return 1;
}

void team_start(const char *text, const image_t *imgs, int nimgs)
{
    agent_t *main = A.main;
    app_lock();
    main->cancel = 0;
    main->running = 1;
    main->state = AS_WAITING;
    A.busy = 1;
    T.text = xstrdup(text);
    T.nimgs = nimgs;
    T.imgs = nimgs ? xcalloc((size_t)nimgs, sizeof(image_t)) : NULL;
    for (int i = 0; i < nimgs; i++) {
        T.imgs[i].name = xstrdup(imgs[i].name);
        T.imgs[i].mime = xstrdup(imgs[i].mime);
        T.imgs[i].b64 = xstrdup(imgs[i].b64);
        T.imgs[i].bytes = imgs[i].bytes;
        T.imgs[i].w = imgs[i].w;
        T.imgs[i].h = imgs[i].h;
    }
    app_unlock();
    pthread_t th;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    if (pthread_create(&th, &at, team_thread, NULL) != 0) {
        app_lock();
        main->running = 0;
        A.busy = 0;
        app_unlock();
        agent_note(main, 0, "cannot start the team: %s", strerror(errno));
    }
    pthread_attr_destroy(&at);
}
