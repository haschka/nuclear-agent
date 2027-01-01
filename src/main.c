/* main.c - nuclear-agent: a coding agent for the terminal
 *
 * It talks to OpenAI-compatible endpoints (llama.cpp, vLLM, qe, ...), has
 * the tools of a coding agent (files, shell, search, web, LSP, MCP
 * servers), and works in three modes: one model; an ensemble of workers
 * whose answers a judge votes on; an orchestrator that hands subtasks to
 * subagents on other endpoints. */
#define _GNU_SOURCE
#include "access.h"
#include "agent.h"
#include "skills.h"
#include "app.h"
#include "llm.h"
#include "lsp.h"
#include "mcp.h"
#include "net.h"
#include "tools.h"
#include "ui.h"

#include <getopt.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void usage(FILE *f)
{
    fprintf(f,
            "usage: nuclear-agent [options] [prompt]\n"
            "\n"
            "  -m, --mode MODE       single, ensemble, orchestra or team\n"
            "  -e, --endpoint NAME   the endpoint of the main agent\n"
            "  -c, --continue        continue the last session of this directory\n"
            "  -s, --session ID      continue a session\n"
            "  -p, --print           run the prompt without the UI, print the answer\n"
            "  -i, --image FILE      attach an image to the prompt (repeatable)\n"
            "  -y, --yolo            run tools without asking\n"
            "  -C, --cwd DIR         work in DIR\n"
            "      --trust           trust the directory for this run (no question)\n"
            "      --unconfined      no trust question, no access limits, no sandbox (only inside a\n"
            "                        sandboxed VM); tools still ask unless --yolo is given too\n"
            "      --meta-yolo       --unconfined and --yolo together\n"
            "      --allow-read DIR  let the models read DIR too (this run)\n"
            "      --allow-write DIR let the models read and change DIR too (this run)\n"
            "      --config FILE     use this configuration file only\n"
            "      --init            write an example configuration and exit\n"
            "      --ascii           ASCII frames and symbols\n"
            "      --no-mouse        leave the mouse to the terminal\n"
            "      --no-mcp          do not start MCP servers\n"
            "  -h, --help            this help\n"
            "  -V, --version         the version\n"
            "\n"
            "Configuration: ~/.config/nuclear-agent/config.json and ./.nuclear-agent.json\n"
            "(without one: $OPENAI_BASE_URL or http://localhost:8080/v1).\n");
}

/* ---- print mode -------------------------------------------------------- */

static volatile sig_atomic_t interrupted;
static void on_interrupt(int sig)
{
    interrupted = sig;
    signal(sig, SIG_DFL); /* the second one ends the program at once */
}

/* text of models, tools and servers for a terminal: no control characters */
static void put_clean(const char *s, FILE *f)
{
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == 0xc2 && (unsigned char)s[1] >= 0x80 && (unsigned char)s[1] < 0xa0) s++; /* C1 */
        else if (c >= 0x20 ? c != 0x7f : c == '\n' || c == '\t') fputc(c, f);
    }
}

/* the index of the message after m (0 for NULL) */
static int after(agent_t *a, const msg_t *m)
{
    int r = 0;
    app_lock();
    for (int i = a->n - 1; m && i >= 0 && !r; i--)
        if (a->m[i] == m) r = i + 1;
    app_unlock();
    return r;
}

static int print_mode(const char *prompt, const image_t *imgs, int nimgs)
{
    A.headless = 1;
    int color = isatty(2);
    agent_t *a = A.main;
    /* C-c: the agents stop, their commands end, the session is saved */
    signal(SIGINT, on_interrupt);
    signal(SIGTERM, on_interrupt);
    signal(SIGHUP, on_interrupt);
    /* a continued session: only what is new (the system prompt may still be
     * put in front, so an index would not do) */
    msg_t *before = a->n ? a->m[a->n - 1] : NULL;
    orch_submit(prompt, imgs, nimgs);
    int shown = after(a, before), told = 0;
    for (;;) {
        usleep(100 * 1000);
        if (interrupted && !told) {
            told = 1;
            orch_cancel();
        }
        app_lock();
        int busy = A.busy;
        /* report finished tool calls of every agent on stderr */
        for (int i = shown; i < a->n; i++) {
            msg_t *m = a->m[i];
            if (m->role == R_TOOL && m->status >= TS_OK) {
                fprintf(stderr, "%s%s ", color ? "\033[36m" : "", m->status == TS_OK ? "+" : "!");
                put_clean(m->tool_name, stderr);
                fprintf(stderr, "%s ", color ? "\033[0m" : "");
                put_clean(m->summary, stderr);
                fputc('\n', stderr);
                shown = i + 1;
            } else if (m->role == R_NOTE) {
                fputs(color ? "\033[2m" : "", stderr);
                put_clean(sb_str(&m->content), stderr);
                fprintf(stderr, "%s\n", color ? "\033[0m" : "");
                shown = i + 1;
            } else if (m->role == R_TOOL || m->streaming) {
                break;
            } else {
                shown = i + 1;
            }
        }
        app_unlock();
        if (!busy) break;
    }
    const char *ans = NULL;
    for (int i = a->n - 1, first = after(a, before); i >= first && !ans; i--)
        if (a->m[i]->role == R_ASSISTANT && a->m[i]->content.len) ans = sb_str(&a->m[i]->content);
    int err = a->state == AS_ERROR;
    if (ans) {
        if (isatty(1)) put_clean(ans, stdout);
        else fputs(ans, stdout);
        if (!str_ends(ans, "\n")) fputc('\n', stdout);
    }
    if (err) {
        fputs("nuclear-agent: ", stderr);
        put_clean(a->error ? a->error : "failed", stderr);
        fputc('\n', stderr);
    }
    return interrupted ? 128 + interrupted : err ? 1 : 0;
}

int main(int argc, char **argv)
{
    static const struct option opts[] = {
        {"mode", required_argument, 0, 'm'},  {"endpoint", required_argument, 0, 'e'},
        {"continue", no_argument, 0, 'c'},    {"session", required_argument, 0, 's'},
        {"print", no_argument, 0, 'p'},       {"image", required_argument, 0, 'i'},
        {"yolo", no_argument, 0, 'y'},        {"cwd", required_argument, 0, 'C'},
        {"config", required_argument, 0, 1},  {"init", no_argument, 0, 2},
        {"ascii", no_argument, 0, 3},         {"no-mouse", no_argument, 0, 4},
        {"no-mcp", no_argument, 0, 5},        {"help", no_argument, 0, 'h'},
        {"version", no_argument, 0, 'V'},     {"trust", no_argument, 0, 6},
        {"allow-read", required_argument, 0, 7}, {"allow-write", required_argument, 0, 8},
        {"unconfined", no_argument, 0, 9},    {"meta-yolo", no_argument, 0, 10},
        {0, 0, 0, 0}};
    ui_locale();
    const char *mode = NULL, *ep = NULL, *sess = NULL, *config = NULL, *cwd = NULL;
    int cont = 0, print = 0, yolo = 0, init = 0, ascii = 0, nomouse = 0, nomcp = 0, trust = 0, unconfined = 0;
    strlist allow_r, allow_w;
    sl_init(&allow_r);
    sl_init(&allow_w);
    strlist images;
    sl_init(&images);
    int c;
    while ((c = getopt_long(argc, argv, "m:e:cs:pi:yC:hV", opts, NULL)) != -1) {
        switch (c) {
        case 'm': mode = optarg; break;
        case 'e': ep = optarg; break;
        case 'c': cont = 1; break;
        case 's': sess = optarg; break;
        case 'p': print = 1; break;
        case 'i': sl_push(&images, optarg); break;
        case 'y': yolo = 1; break;
        case 'C': cwd = optarg; break;
        case 1: config = optarg; break;
        case 2: init = 1; break;
        case 3: ascii = 1; break;
        case 4: nomouse = 1; break;
        case 5: nomcp = 1; break;
        case 6: trust = 1; break;
        case 7: sl_push(&allow_r, optarg); break;
        case 8: sl_push(&allow_w, optarg); break;
        case 9: unconfined = 1; break;
        case 10: unconfined = yolo = 1; break;
        case 'h': usage(stdout); return 0;
        case 'V': printf("nuclear-agent %s\n", NA_VERSION); return 0;
        default: usage(stderr); return 2;
        }
    }
    if (cwd && chdir(cwd) < 0) {
        fprintf(stderr, "nuclear-agent: %s: cannot change to it\n", cwd);
        return 1;
    }
    if (init) {
        char *p = conf_write_example();
        if (!p) {
            fprintf(stderr, "nuclear-agent: cannot write the configuration\n");
            return 1;
        }
        printf("%s\n", p);
        free(p);
        return 0;
    }
    /* before anything of the directory is read: its configuration,
     * AGENTS.md and skills steer the agent */
    {
        char d[PATH_MAX];
        if (!getcwd(d, sizeof(d))) strcpy(d, ".");
        if (!trust_check(d, trust || unconfined)) return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    /* conversations, outputs and logs: nobody else's business */
    mkdir_p(data_dir());
    chmod(data_dir(), 0700);
    net_global_init();
    char *err = NULL;
    if (conf_load(config, &err) < 0) {
        fprintf(stderr, "nuclear-agent: %s\n", err);
        free(err);
        return 1;
    }
    if (ascii) CF.ascii = 1;
    if (nomouse) CF.mouse = 0;
    /* only the command line (and the UI later) sets these: never a file */
    CF.yolo = yolo;
    CF.unconfined = unconfined;
    if (mode) {
        int m = mode_from_name(mode);
        if (m < 0) {
            fprintf(stderr, "nuclear-agent: unknown mode %s (single, ensemble, orchestra, team)\n", mode);
            return 2;
        }
        CF.mode = m;
    }
    if (ep) {
        int i = conf_endpoint_index(ep);
        if (i < 0) {
            fprintf(stderr, "nuclear-agent: unknown endpoint %s\n", ep);
            return 2;
        }
        CF.default_ep = i;
    }
    char here[PATH_MAX];
    if (!getcwd(here, sizeof(here))) strcpy(here, "/");
    app_init(here);
    access_init(here);
    for (size_t i = 0; i < allow_r.n; i++) access_grant(allow_r.v[i], 0, 0);
    for (size_t i = 0; i < allow_w.n; i++) access_grant(allow_w.v[i], 1, 0);
    if (CF.unconfined)
        fprintf(stderr, "nuclear-agent: UNCONFINED: the models can read and change all your files%s\n",
                CF.yolo ? ", and nothing asks (YOLO)" : "; tools still ask (no --yolo)");
    else {
        const char *why = NULL;
        if (!sandbox_available(&why))
            fprintf(stderr, "nuclear-agent: shell commands cannot be confined here (%s): every command "
                            "will ask first\n", why);
    }
    tools_init();
    skills_init(here);
    lsp_init();
    if (!nomcp) mcp_start_all();
    A.main = agent_new(AK_MAIN, "main", &CF.eps[CF.default_ep], 0, NULL, here);

    if (cont || sess) {
        const char *id = sess;
        strlist ids, titles, dates;
        sl_init(&ids);
        sl_init(&titles);
        sl_init(&dates);
        if (!id) {
            session_list(&ids, &titles, &dates);
            id = ids.n ? ids.v[0] : NULL;
        }
        if (id && session_load(id, &err) < 0) {
            fprintf(stderr, "nuclear-agent: %s\n", err);
            return 1;
        }
        if (!id) fprintf(stderr, "nuclear-agent: no earlier session in this directory\n");
        sl_free(&ids);
        sl_free(&titles);
        sl_free(&dates);
    }

    /* the prompt from the arguments (or stdin when it is not a terminal) */
    strbuf prompt;
    sb_init(&prompt);
    for (int i = optind; i < argc; i++) {
        if (prompt.len) sb_addc(&prompt, ' ');
        sb_add(&prompt, argv[i]);
    }
    /* stdin is read when there is no prompt or the prompt is "-" */
    if (print && !isatty(0) && (!prompt.len || !strcmp(prompt.s, "-"))) {
        char buf[65536];
        size_t n;
        sb_clear(&prompt);
        while ((n = fread(buf, 1, sizeof(buf), stdin)) > 0) sb_addn(&prompt, buf, n);
    }
    image_t *imgs = images.n ? xcalloc(images.n, sizeof(image_t)) : NULL;
    int nimgs = 0;
    for (size_t i = 0; i < images.n; i++) {
        image_t *im = image_load(images.v[i], &err);
        if (!im) {
            fprintf(stderr, "nuclear-agent: %s\n", err);
            return 1;
        }
        imgs[nimgs++] = *im;
        free(im);
    }

    int rc;
    if (print) {
        if (!prompt.len) {
            fprintf(stderr, "nuclear-agent: -p needs a prompt\n");
            return 2;
        }
        rc = print_mode(prompt.s, imgs, nimgs);
    } else {
        if (!isatty(0) || !isatty(1)) {
            fprintf(stderr, "nuclear-agent: the interface needs a terminal (use -p for scripts)\n");
            return 1;
        }
        if (prompt.len) orch_submit(prompt.s, imgs, nimgs);
        rc = app_run();
    }
    sb_free(&prompt);
    for (int i = 0; i < nimgs; i++) image_free(&imgs[i]); /* the messages have copies */
    free(imgs);
    sl_free(&images);
    session_save();
    jobs_kill_all();
    display_stop();
    if (A.quit_unclean) {
        /* an agent thread did not stop in time: freeing what it may still
         * use (the servers, the exit handlers) could crash; the system
         * reclaims it all, and the servers end with their pipes */
        fprintf(stderr, "nuclear-agent: an agent did not stop in time; quitting without cleanup\n");
        fflush(NULL);
        _exit(rc);
    }
    mcp_stop_all();
    lsp_stop_all();
    return rc;
}
