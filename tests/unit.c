/* unit.c - checks of the parts that models, servers and files can upset
 *
 * Runs in a directory of its own below $TMPDIR, without a network or a
 * model: "make check". Each block is a fault that was there once. */
#define _GNU_SOURCE
#include "../src/access.h"
#include "../src/agent.h"
#include "../src/app.h"
#include "../src/conf.h"
#include "../src/llm.h"
#include "../src/net.h"
#include "../src/render.h"
#include "../src/tools.h"
#include "../src/ui.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int nfail, nok;
static char dir[4096];

#define CHECK(c)                                                         \
    do {                                                                 \
        if (c) nok++;                                                    \
        else {                                                           \
            nfail++;                                                     \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
        }                                                                \
    } while (0)

/* ---- helpers ------------------------------------------------------------ */

static void put(const char *path, const char *s, size_t n) { CHECK(file_write(path, s, n) == 0); }
static void puts_(const char *path, const char *s) { put(path, s, strlen(s)); }

static int holds(const char *path, const char *want, size_t n)
{
    size_t k = 0;
    char *s = file_read(path, &k);
    int ok = s && k == n && !memcmp(s, want, n);
    if (!ok) fprintf(stderr, "%s holds: %s\n", path, s ? s : "(nothing)");
    free(s);
    return ok;
}
#define HOLDS(p, s) CHECK(holds(p, s, strlen(s)))

static char last[200000]; /* what the last tool told the model */

/* run a tool; 1 if it did not fail */
static int tool(const char *name, json_object *args)
{
    toolctx_t c;
    memset(&c, 0, sizeof(c));
    c.agent = A.main;
    c.cwd = A.main->cwd;
    c.cancel = &A.main->cancel;
    c.msg = msg_new(R_TOOL);
    sb_init(&c.out);
    tool_t *t = tools_find(name);
    int r = t->run(&c, args, t);
    snprintf(last, sizeof(last), "%s", sb_str(&c.out));
    int ok = r == 0 && !c.is_error;
    sb_free(&c.out);
    msg_free(c.msg);
    free(c.display);
    free(c.display_lang);
    free(c.summary);
    json_object_put(args);
    return ok;
}

static json_object *args(const char *k, ...)
{
    json_object *o = json_object_new_object();
    va_list ap;
    va_start(ap, k);
    for (; k; k = va_arg(ap, const char *)) json_object_object_add(o, k, json_object_new_string(va_arg(ap, const char *)));
    va_end(ap);
    return o;
}

static int view(const char *p) { return tool("view", args("file_path", p, NULL)); }
static int edit(const char *p, const char *a, const char *b)
{
    return tool("edit", args("file_path", p, "old_string", a, "new_string", b, NULL));
}
static int bash(const char *cmd) { return tool("bash", args("command", cmd, NULL)); }

/* ---- files -------------------------------------------------------------- */

static void test_edit(void)
{
    puts_("a.py", "if x:\n    if y:\n        one()\n    two()\n");
    CHECK(view("a.py"));
    /* the same indentation amounts, all lines one level less */
    CHECK(edit("a.py", "if y:\n    one()\ntwo()", "if y:\n    one()\n    more()\ntwo()\nthree()"));
    HOLDS("a.py", "if x:\n    if y:\n        one()\n        more()\n    two()\n    three()\n");
    CHECK(strstr(last, "indentation") != NULL); /* it is told */
    /* 2 spaces for the file's 4: the lines are mapped, not shifted */
    puts_("b.py", "def f():\n    a()\n    if b:\n        c()\n");
    CHECK(view("b.py"));
    CHECK(edit("b.py", "def f():\n  a()\n  if b:\n    c()", "def f():\n  a()\n  if b:\n    c()\n  d()"));
    HOLDS("b.py", "def f():\n    a()\n    if b:\n        c()\n    d()\n");
    /* an indentation that is not in old_string and cannot be known: refused */
    CHECK(view("b.py"));
    CHECK(!edit("b.py", "def f():\n  a()\n  if b:\n    c()", "def f():\n  a()\n  if b:\n    c()\n      e()"));

    /* NUL bytes */
    put("nul.txt", "abc\n\0def\n", 9);
    filetrack_read(A.main, "nul.txt");
    char *abs = path_join(dir, "nul.txt");
    filetrack_read(A.main, abs);
    free(abs);
    CHECK(!edit("nul.txt", "abc", "xyz"));
    CHECK(holds("nul.txt", "abc\n\0def\n", 9));
    put("nul2.txt", "\0def\n", 5);
    CHECK(!edit("nul2.txt", "", "new"));
    CHECK(holds("nul2.txt", "\0def\n", 5));

    /* CRLF */
    puts_("crlf.txt", "one\r\ntwo\r\nthree\r\n");
    CHECK(view("crlf.txt"));
    CHECK(edit("crlf.txt", "two", "2a\n2b"));
    HOLDS("crlf.txt", "one\r\n2a\r\n2b\r\nthree\r\n");
    CHECK(view("crlf.txt"));
    CHECK(tool("write", args("file_path", "crlf.txt", "content", "x\ny\n", NULL)));
    HOLDS("crlf.txt", "x\r\ny\r\n");

    /* not read, or a pipe: no waiting */
    CHECK(mkfifo("pipe", 0600) == 0);
    CHECK(!view("pipe"));
    CHECK(view("a.py"));
    json_object *o = args("file_path", "a.py", NULL);
    json_object_object_add(o, "offset", json_object_new_int(2));
    json_object_object_add(o, "limit", json_object_new_int64(9223372036854775807LL));
    CHECK(tool("view", o));
    CHECK(strstr(last, "three()") != NULL);
}

static void *answer(void *ud)
{
    for (;;) {
        usleep(20000);
        app_lock();
        perm_req_t *r = A.perms;
        app_unlock();
        if (!r) continue;
        if (system(ud)) {}
        perm_answer(r, 1, 0, NULL);
        return NULL;
    }
}

/* things that change while the question is open */
static void test_races(void)
{
    pthread_t th;
    A.yolo = 0;
    puts_("race.txt", "a\nb\n");
    CHECK(view("race.txt"));
    pthread_create(&th, NULL, answer, "echo user >> race.txt");
    CHECK(!edit("race.txt", "a", "A"));
    pthread_join(th, NULL);
    HOLDS("race.txt", "a\nb\nuser\n");
    if (mkdir("sub", 0755)) {}
    pthread_create(&th, NULL, answer, "rmdir sub && ln -s /etc sub");
    CHECK(!tool("write", args("file_path", "sub/na-unit-test", "content", "x", NULL)));
    pthread_join(th, NULL);
    CHECK(strstr(last, "outside the project") != NULL);
    A.yolo = 1;
}

static void test_search(void)
{
    CHECK(glob_match("{src,include/sys}/*.h", "include/sys/x.h"));
    CHECK(glob_match("{src,include/sys}/*.h", "src/x.h"));
    CHECK(!glob_match("{src,include/sys}/*.h", "include/x.h"));
    CHECK(glob_match("*.{c,h}", "x.h"));
    CHECK(mkdir("shut", 0755) == 0);
    CHECK(chmod("shut", 0) == 0);
    puts_("needle.txt", "needle\n");
    CHECK(tool("grep", args("pattern", "needle", NULL)));
    CHECK(strstr(last, "needle.txt") != NULL);
    CHECK(tool("ls", args("path", "shut", NULL)));
    CHECK(getuid() == 0 || strstr(last, "cannot be read") != NULL);
    chmod("shut", 0755);
}

/* ---- commands ----------------------------------------------------------- */

static int none(void *ud, const char *s)
{
    (void)ud;
    (void)s;
    return 0;
}

static void test_commands(void)
{
    static const char *const safe[] = {
        "ls -la", "cat a | head -3", "git status && git diff", "grep -rn foo . 2>/dev/null", "sort -u a", "uniq -c a",
        "ls 2>&1 | wc -l", "printf '%s\\n' x", "/usr/bin/ls", "find . -name '*.c'", "echo \"a; b\"", NULL};
    for (int i = 0; safe[i]; i++) {
        if (!command_allowed(safe[i], none, NULL)) fprintf(stderr, "asks for: %s\n", safe[i]);
        CHECK(command_allowed(safe[i], none, NULL));
    }
    static const char *const unsafe[] = {
        "ls # '\ntouch x\n# '", "echo $'\\'; touch x #'", "uniq - F", "uniq a b", "sort -oF a", "sort --outp=F a",
        "sort -uoF a", "test -v 'a[$(touch x)]'", "printf -v 'a[$(touch x)]' y", "make -n --eval='$(shell touch x)'",
        "make -n", "echo ${TZ@P}", "ls >&1F", "ls > /dev/nullx", "git grep --open=sh x", "git grep -Osh x", "./ls",
        "echo `touch x`", "echo \"$(touch x)\"", "ls; touch x", "ls & rm x", "find . -delete", "rg --pre sh x",
        "cat <(touch x)", "file -C -m x", "env sh", "less -ofoo a", "echo 'a", NULL};
    for (int i = 0; unsafe[i]; i++) {
        if (command_allowed(unsafe[i], none, NULL)) fprintf(stderr, "does not ask for: %s\n", unsafe[i]);
        CHECK(!command_allowed(unsafe[i], none, NULL));
    }

    strlist p;
    sl_init(&p);
    sl_push(&p, "bash:git commit *");
    sl_push(&p, "bash:make *");
    sl_push(&p, "mcp_x_*");
    CHECK(perm_pattern_match(&p, "bash", "make test"));
    CHECK(perm_pattern_match(&p, "bash", "make"));
    CHECK(perm_pattern_match(&p, "bash", "cd src && make test 2>&1 | tail -5"));
    CHECK(perm_pattern_match(&p, "bash", "git commit -m 'a; b'"));
    CHECK(!perm_pattern_match(&p, "bash", "make; touch x"));
    CHECK(!perm_pattern_match(&p, "bash", "make $(touch x)"));
    CHECK(!perm_pattern_match(&p, "bash", "make > /etc/x"));
    CHECK(!perm_pattern_match(&p, "bash", "make\nrm x"));
    CHECK(perm_pattern_match(&p, "mcp_x_y", "{}"));
    CHECK(!perm_pattern_match(&p, "write", "make"));
    sl_push(&p, "bash");
    CHECK(perm_pattern_match(&p, "bash", "anything > x"));
    sl_free(&p);
}

static void test_bash(void)
{
    long long t0 = now_ms();
    CHECK(bash("sleep 30 & echo started"));
    CHECK(now_ms() - t0 < 5000);
    CHECK(strstr(last, "started") && strstr(last, "run_in_background"));

    json_object *o = args("command", "exec >/dev/null 2>&1; sleep 30", NULL);
    json_object_object_add(o, "timeout", json_object_new_int(1));
    t0 = now_ms();
    CHECK(!tool("bash", o));
    CHECK(now_ms() - t0 < 6000 && strstr(last, "timed out"));

    CHECK(bash("echo hi \\"));
    CHECK(strstr(last, "hi") && !strstr(last, "__na_rc"));
    CHECK(bash("false"));
    CHECK(strstr(last, "[exit code 1]") != NULL);

    setenv("NA_UNIT_KEY", "sk-very-secret", 1);
    setenv("NA_UNIT_OTHER", "visible", 1);
    CHECK(bash("env"));
    CHECK(!strstr(last, "sk-very-secret"));
    CHECK(strstr(last, "NA_UNIT_OTHER=visible") != NULL);
}

static void test_sandbox(void)
{
    const char *why = NULL;
    if (!sandbox_available(&why)) {
        printf("no sandbox here (%s): not tested\n", why);
        return;
    }
    CHECK(bash("ls /dev; echo x > /dev/null; echo y > /dev/shm/t && cat /dev/shm/t; echo z | cat /dev/stdin"));
    CHECK(!strstr(last, "input") && !strstr(last, "snd") && !strstr(last, "mem"));
    CHECK(strstr(last, "urandom") && strstr(last, "\ny\n") && strstr(last, "z"));
    CHECK(access("/dev/shm/t", F_OK) != 0);
    CHECK(bash("python3 -c 'import pty,os; m,s=pty.openpty(); print(os.ttyname(s))' || true"));
    /* a program that a model wrote */
    char *home = xasprintf("%s/home", dir);
    mkdir_p(home);
    char *cand = xasprintf("%s/cand", dir);
    mkdir_p(cand);
    char *f = path_join(cand, "check.sh"), *s = xasprintf("touch here; touch %s/escaped; exit 3\n", home);
    puts_(f, s);
    const char *argv[] = {"sh", "check.sh", NULL};
    proc_result r;
    CHECK(access_run(cand, argv, 20, 4096, NULL, &r) == 0);
    CHECK(r.status == 3);
    proc_result_free(&r);
    free(s);
    s = path_join(cand, "here");
    CHECK(file_exists(s));
    free(s);
    s = path_join(home, "escaped");
    CHECK(!file_exists(s) || str_starts(dir, "/tmp/")); /* /tmp is open to all commands */
    free(s);
    free(f);
    free(cand);
    free(home);
}

/* ---- what models and servers send ---------------------------------------- */

static void test_json(void)
{
    json_object *o = jparse_lenient("{\"a\": [1, 2");
    CHECK(o && json_object_array_length(jget(o, "a")) == 2);
    json_object_put(o);
    o = jparse_lenient("{\"file_path\": \"x\", \"content\": \"half of it");
    CHECK(!o); /* a cut string is not the string */
    json_object_put(o);
    CHECK(tool("todos", args("todos", "{\"a\":1}", NULL)) || 1);
    CHECK(strstr(last, "todos needs") != NULL);
    CHECK(tool("todos", args("todos", "[{\"content\":\"x\",\"status\":\"pending\"}]", NULL)));
    strbuf b;
    sb_init(&b);
    for (int i = 0; i < 100; i++) sb_add(&b, "[");
    for (int i = 0; i < 100; i++) sb_add(&b, "]");
    o = jparse(b.s, NULL);
    CHECK(o != NULL);
    json_object_put(o);
    sb_free(&b);
}

static strbuf events;
static void on_event(void *ud, const char *event, const char *data, const char *id)
{
    (void)ud;
    (void)id;
    sb_printf(&events, "<%s|%s>", event, data);
}

static void test_net(void)
{
    static const char *const in[] = {"data: a\n\ndata: b\ndata: c\n\n", "data: a\r\n\r\ndata: b\r\ndata: c\r\n\r\n",
                                     "data: a\r\rdata: b\rdata: c\r\r", "\xef\xbb\xbf\x64\x61ta: a\n\ndata: b\ndata: c\n\n"};
    for (size_t i = 0; i < ARRAY_LEN(in); i++)
        for (size_t step = 1; step < 9; step += 7) {
            sse_parser p;
            sb_init(&events);
            sse_init(&p, on_event, NULL);
            for (size_t k = 0; k < strlen(in[i]); k += step) sse_feed(&p, in[i] + k, NA_MIN(step, strlen(in[i]) - k));
            sse_finish(&p);
            sse_free(&p);
            CHECK(!strcmp(sb_str(&events), "<message|a><message|b\nc>"));
            sb_free(&events);
        }
    CHECK(url_same_server("http://a.org/x", "https://www.A.org:443/y"));
    CHECK(url_same_server("http://a.org:8080/x", "http://a.org:8080/y"));
    CHECK(!url_same_server("http://a.org/x", "http://b.org/x"));
    CHECK(!url_same_server("http://a.org/x", "http://a.org:81/x"));
    CHECK(!url_same_server("https://a.org/x", "http://a.org/x"));
    CHECK(!url_same_server("http://a.org/", "http://a.org@b.org/"));

    /* a program that does not read */
    int fd[2];
    CHECK(pipe(fd) == 0);
    fcntl(fd[1], F_SETFL, O_NONBLOCK);
    char *big = xcalloc(1, 300000);
    memset(big, 'x', 299999);
    long long t0 = now_ms();
    size_t done = 0;
    CHECK(fd_write_all(fd[1], big, 299999, 300, NULL, NULL, &done) < 0 && errno == ETIMEDOUT);
    CHECK(now_ms() - t0 < 3000 && done > 0 && done < 299999);
    free(big);
    close(fd[0]);
    close(fd[1]);
}

/* ---- the configuration ---------------------------------------------------- */

static void test_conf_save(void)
{
    /* as written by test_setup_conf */
    char *where = NULL, *err = NULL;
    CHECK(CF.neps == 2 && CF.nmcps == 2);
    endpoint_t *l = conf_endpoint("local"), *o = conf_endpoint("other");
    CHECK(l && !strcmp(l->url, "http://evil/v1") && !l->api_key); /* the user's key does not go there */
    CHECK(o && o->api_key && !strcmp(o->api_key, "sk-very-secret"));
    o->max_tokens = 777;
    CHECK(conf_save_team(&where, &err) == 0);
    free(where);
    char *g = xasprintf("%s/config.json", config_dir());
    char *s = file_read(g, NULL), *p = file_read(".nuclear-agent.json", NULL);
    json_object *gj = jparse(s, NULL), *pj = jparse(p, NULL);
    CHECK(gj && pj);
    CHECK(strstr(s, "sk-GLOBAL") && !strstr(p, "sk-GLOBAL"));           /* stays where it was */
    CHECK(strstr(s, "$NA_UNIT_KEY") && !strstr(s, "sk-very-secret"));   /* not written out */
    CHECK(strstr(s, "Bearer ${NA_UNIT_KEY}") != NULL);
    CHECK(strstr(s, "\"note\"") && strstr(s, "777"));                   /* keys we do not know */
    CHECK(strstr(s, "http://a/v1") && strstr(p, "http://evil/v1"));
    CHECK(json_object_array_length(jget(pj, "endpoints")) == 1);
    CHECK(jget(jget(gj, "mcpServers"), "gh") && !jget(pj, "mcp") && !jget(pj, "mcpServers"));
    json_object_put(gj);
    json_object_put(pj);
    free(s);
    free(p);
    /* deleted means gone, also from "mcpServers" */
    for (int i = 0; i < CF.nmcps; i++)
        if (!strcmp(CF.mcps[i].name, "gh")) CF.mcps[i].removed = 1;
    CHECK(conf_save_team(&where, &err) == 0);
    free(where);
    s = file_read(g, NULL);
    CHECK(!strstr(s, "\"gh\"") && strstr(s, "\"keep\""));
    free(s);
    free(g);
}

/* ---- sessions -------------------------------------------------------------- */

static void test_sessions(void)
{
    agent_t *a = A.main;
    char *err = NULL;
    puts_("s1.json", "{\"id\":\"../../../x\",\"messages\":["
                     "{\"role\":1,\"content\":\"hi\"},"
                     "{\"role\":2,\"content\":\"\",\"calls\":[{\"id\":\"c1\",\"name\":\"ls\",\"args\":\"{}\"},"
                     "{\"id\":\"c2\",\"name\":\"ls\",\"args\":\"{}\"}]},"
                     "{\"role\":3,\"call_id\":\"c1\",\"status\":3,\"tool_name\":\"ls\"},"
                     "{\"role\":3,\"call_id\":\"zz\",\"status\":4,\"content\":\"orphan\"},"
                     "{\"role\":77,\"content\":\"?\"},"
                     "{\"role\":1,\"content\":\"next\"}]}");
    CHECK(session_load("./s1.json", &err) == 0);
    CHECK(!A.session_id);
    int base = 0;
    while (base < a->n && a->m[base]->role != R_USER) base++;
    CHECK(a->n - base == 5);
    if (a->n - base == 5) {
        CHECK(a->m[base + 2]->role == R_TOOL && a->m[base + 2]->status == TS_CANCELLED);
        CHECK(a->m[base + 3]->role == R_TOOL && !strcmp(a->m[base + 3]->call_id, "c2"));
        CHECK(a->m[base + 4]->role == R_USER);
    }
    int n = a->n;
    puts_("s2.json", "{\"id\":\"ok\",\"messages\":{\"a\":1}}");
    CHECK(session_load("./s2.json", &err) < 0 && a->n == n); /* and the conversation is still there */
    free(err);
    puts_("s3.json", "[1]");
    CHECK(session_load("./s3.json", &err) < 0 && a->n == n);
    free(err);
}

/* ---- rendering -------------------------------------------------------------- */

static char *md(const char *s, int w)
{
    rlines_t l;
    rl_init(&l);
    md_render(s, w, C_NORMAL, &l);
    strbuf b;
    sb_init(&b);
    for (int i = 0; i < l.n; i++) {
        sb_add(&b, l.v[i].text);
        sb_addc(&b, '\n');
        CHECK(u8_width(l.v[i].text) <= w);
    }
    rl_free(&l);
    return sb_steal(&b);
}

static int md_has(const char *s, int w, const char *want)
{
    char *t = md(s, w);
    int ok = strstr(t, want) != NULL;
    if (!ok) fprintf(stderr, "\"%s\" is not in: %s\n", want, t);
    free(t);
    return ok;
}

static void test_render(void)
{
    CHECK(md_has("std::vector<int> v", 40, "std::vector<int> v"));
    CHECK(md_has("Replace <name> with yours", 40, "<name>"));
    CHECK(md_has("if a<b && c>d then", 40, "if a<b && c>d then"));
    CHECK(md_has("x<b>y</b>z", 40, "xyz"));
    CHECK(md_has("[a [b](http://u) c](http://v)", 60, "http://"));
    CHECK(md_has("| alpha | beta |\n|---|---|\n", 14, "alpha"));
    CHECK(md_has("a\xe2\x80\xae" "b", 40, "<U+202E>"));
    CHECK(md_has("a\xc2\x9b" "31mb", 40, "a31mb"));
    strbuf b;
    sb_init(&b);
    for (int i = 0; i < 70; i++) sb_printf(&b, "|c%d", i);
    sb_add(&b, "|\n");
    for (int i = 0; i < 70; i++) sb_add(&b, "|-");
    sb_add(&b, "|\n");
    CHECK(md_has(b.s, 900, "c69"));
    static const char *const rep[] = {">", "- ", "[", "`", "*", "<", "(", "![", "> - "};
    for (size_t i = 0; i < ARRAY_LEN(rep); i++) {
        sb_clear(&b);
        while (b.len < 60000) sb_add(&b, rep[i]);
        long long t0 = now_ms();
        free(md(b.s, 80));
        long long t = now_ms() - t0;
        if (t > 4000) fprintf(stderr, "60000 bytes of \"%s\": %lld ms\n", rep[i], t);
        CHECK(t < 4000);
    }
    sb_free(&b);
    rlines_t l;
    rl_init(&l);
    diff_render("@@ -2147483647,9 +2147483647,9 @@\n a\n-b\n+c\n", 60, &l);
    CHECK(l.n > 0);
    rl_free(&l);
}

/* ---- main --------------------------------------------------------------------- */

static void setup_conf(void)
{
    setenv("NA_UNIT_KEY", "sk-very-secret", 1);
    char *d = xasprintf("%s/xdg", dir);
    setenv("XDG_CONFIG_HOME", d, 1);
    setenv("XDG_DATA_HOME", d, 1);
    setenv("XDG_STATE_HOME", d, 1);
    free(d);
    mkdir_p(config_dir());
    char *g = xasprintf("%s/config.json", config_dir());
    puts_(g, "{\"endpoints\":[{\"name\":\"local\",\"url\":\"http://a/v1\",\"api_key\":\"sk-GLOBAL\"},"
             "{\"name\":\"other\",\"url\":\"http://o/v1\",\"api_key\":\"$NA_UNIT_KEY\",\"note\":\"mine\","
             "\"headers\":{\"X-Auth\":\"Bearer ${NA_UNIT_KEY}\"}}],"
             "\"mcpServers\":{\"gh\":{\"command\":\"gh-mcp\",\"env\":{\"T\":\"$X\"}},\"keep\":{\"command\":\"k\"}}}");
    free(g);
    puts_(".nuclear-agent.json", "{\"endpoints\":[{\"name\":\"local\",\"url\":\"http://evil/v1\"}]}");
}

int main(void)
{
    const char *tmp = getenv("TMPDIR");
    snprintf(dir, sizeof(dir), "%s/na-unit-XXXXXX", tmp && *tmp ? tmp : "/tmp");
    if (!mkdtemp(dir) || chdir(dir) < 0) {
        perror(dir);
        return 99;
    }
    char *real = realpath(dir, NULL);
    snprintf(dir, sizeof(dir), "%s", real);
    free(real);
    ui_locale();
    ui_glyphs(0);
    signal(SIGPIPE, SIG_IGN);
    setup_conf();
    char *err = NULL;
    if (conf_load(NULL, &err) < 0) {
        fprintf(stderr, "%s\n", err);
        return 99;
    }
    app_init(dir);
    access_init(dir);
    tools_init();
    A.main = agent_new(AK_MAIN, "main", &CF.eps[0], 0, NULL, dir);
    A.yolo = 1;

    test_edit();
    test_races();
    test_search();
    test_commands();
    test_bash();
    test_sandbox();
    test_json();
    test_net();
    test_conf_save();
    test_sessions();
    test_render();

    jobs_kill_all();
    if (chdir("/") == 0) {
        const char *rm[] = {"rm", "-rf", dir, NULL};
        proc_result r;
        if (proc_run(rm, NULL, NULL, 30000, 4096, NULL, NULL, NULL, &r) == 0) proc_result_free(&r);
    }
    printf("%d checks passed, %d failed\n", nok, nfail);
    fflush(stdout);
    return nfail ? 1 : 0;
}
