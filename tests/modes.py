#!/usr/bin/env python3
"""modes.py PROGRAM: the whole program against a fake model and a fake MCP
server on this machine. Each scenario is a fault that was there once; they
run at the same time. Needs only the Python standard library."""
import glob, http.server, json, os, re, shutil, signal, subprocess, sys, tempfile, threading, time

BIN = os.path.abspath(sys.argv[1])
ONLY = sys.argv[2:]
TOP = tempfile.mkdtemp(prefix="na-modes-", dir=os.getcwd())
fails, lock = [], threading.Lock()


def check(name, ok, what, more=""):
    with lock:
        print("%s %s: %s" % ("ok  " if ok else "FAIL", name, what))
        if not ok:
            fails.append(name)
            print("     " + str(more)[-1500:].replace("\n", "\n     "))


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *a):
        pass

    def reply(self, code, obj, headers={}):
        b = json.dumps(obj).encode() if obj is not None else b""
        self.send_response(code)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(b)))
        for k, v in headers.items():
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(b)

    def do_GET(self):
        self.reply(200, {"data": [{"id": "fake", "n_ctx": self.server.sc.ctx}]})

    def do_DELETE(self):
        self.reply(200, {})

    def do_POST(self):
        q = json.loads(self.rfile.read(int(self.headers["Content-Length"])))
        sc = self.server.sc
        if self.path.startswith("/mcp"):
            return sc.mcp(self, q)
        with sc.lock:
            sc.reqs.append(q)
            n = len(sc.reqs)
        ms = q["messages"]
        tools = [t["function"]["name"] for t in q.get("tools", [])]
        r = sc.answer(ms, n, tools)
        if isinstance(r, int):
            return self.reply(r, {"error": {"message": sc.error}})
        self.send_response(200)
        self.send_header("Content-Type", "text/event-stream")
        self.send_header("Connection", "close")
        self.end_headers()
        self.close_connection = True

        def ev(d, f=None):
            self.wfile.write(("data: " + json.dumps({"choices": [{"index": 0, "delta": d, "finish_reason": f}]}) + "\n\n").encode())

        if isinstance(r, str):
            ev({"role": "assistant", "content": r})
            ev({}, "stop")
        else:
            name, a = r[0], r[1]
            ev({"role": "assistant", "tool_calls": [{"index": 0, "id": "c%d" % n, "type": "function", "function": {
                "name": name, "arguments": a if isinstance(a, str) else json.dumps(a)}}]})
            end = r[2] if len(r) > 2 else "tool_calls"
            if end == "cut":
                return  # the connection ends here
            ev({}, end)
        self.wfile.write(b"data: [DONE]\n\n")


class Scenario:
    mode, prompt, limit, ctx, error = "single", "do it", 50, 32768, "boom"
    config, flags, model = {}, ["--yolo"], "fake"

    def __init__(self):
        self.name = type(self).__name__
        self.lock, self.reqs = threading.Lock(), []
        self.dir = os.path.join(TOP, self.name)
        self.proj = os.path.join(self.dir, "proj")
        self.home = os.path.join(self.dir, "home")
        os.makedirs(self.proj)
        os.makedirs(self.home)
        self.put("a.txt", "orig\n")

    def put(self, name, text):
        with open(os.path.join(self.proj, name), "w") as f:
            f.write(text)

    def get(self, name):
        p = os.path.join(self.proj, name)
        return open(p).read() if os.path.exists(p) else None

    def start(self, *more):
        env = dict(os.environ, HOME=self.home)
        for k in ("CONFIG", "DATA", "STATE", "CACHE"):
            env["XDG_%s_HOME" % k] = os.path.join(self.dir, k)
        cf = {"endpoints": [{"name": "l", "url": "http://127.0.0.1:%d/v1" % self.port, "model": self.model,
                             "context_window": self.ctx, "parallel": 4}], "lsp_auto": False}
        cf.update(self.config)
        with open(os.path.join(self.dir, "c.json"), "w") as f:
            json.dump(cf, f)
        return subprocess.Popen([BIN, "--config", os.path.join(self.dir, "c.json"), "--trust", "-p", "-m", self.mode]
                                + self.flags + list(more) + [self.prompt], cwd=self.proj, env=env,
                                stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                errors="replace")

    def finish(self, p):
        try:
            self.out, self.err = p.communicate(timeout=self.limit)
        except subprocess.TimeoutExpired:
            p.kill()
            self.out, self.err = p.communicate()
            self.err += "\n(still running after %d s)" % self.limit
        self.rc = p.returncode

    def ok(self, cond, what):
        check(self.name, cond, what, "exit %s\n%s\n%s" % (self.rc, self.out, self.err))

    def run(self):
        srv = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Handler)
        srv.daemon_threads = True
        srv.handle_error = lambda *a: None  # a client that hangs up is part of the tests
        srv.sc = self
        self.port = srv.server_address[1]
        threading.Thread(target=srv.serve_forever, daemon=True).start()
        try:
            self.go()
            self.ok("AddressSanitizer" not in self.err and "runtime error" not in self.err, "no sanitizer report")
        except Exception as e:
            check(self.name, False, "ran", repr(e))
        srv.shutdown()

    def go(self):
        self.finish(self.start())
        self.verify()


def text(m):
    c = m.get("content")
    return c if isinstance(c, str) else json.dumps(c)


# ---- what a model or its server can do wrong -----------------------------------

class cut_connection(Scenario):
    def answer(self, ms, n, tools):
        return ("write", '{"file_path":"out.txt","content":"line 1\\nli', "cut") if n == 1 else "done"

    def verify(self):
        self.ok(self.rc == 0 and self.get("out.txt") is None, "half a call is not run; the request is repeated")


class token_limit(cut_connection):
    def answer(self, ms, n, tools):
        return ("write", '{"file_path":"out.txt","content":"line 1\\nli', "length") if n == 1 else "done"


class bad_arguments(Scenario):
    def answer(self, ms, n, tools):
        for m in ms:
            for c in m.get("tool_calls", []):
                try:
                    assert isinstance(json.loads(c["function"]["arguments"]), dict)
                except Exception:
                    return 500  # as llama.cpp does, for ever after
        return ("write", '{"file_path": out.txt}') if n == 1 else "done"

    def verify(self):
        self.ok(self.rc == 0 and "done" in self.out, "unreadable arguments do not end the conversation")


class mistral_text_calls(Scenario):
    def answer(self, ms, n, tools):
        if n == 1:
            return '[THINK]hm[/THINK]I write it.[TOOL_CALLS]write[ARGS]{"file_path": "out.txt", "content": "a}]\\n"}'
        return "done"

    def verify(self):
        self.ok(self.get("out.txt") == "a}]\n", "a call written as text in Mistral's form is run")


class repeats(Scenario):
    def answer(self, ms, n, tools):
        return ("ls", {"path": "."})

    def verify(self):
        self.ok(len(self.reqs) < 20, "a model that repeats one call for ever is stopped (%d requests)" % len(self.reqs))


class overflow(Scenario):
    """the server counts more tokens than the program estimates"""
    ctx, error = 32768, "the request exceeds the available context size (exceed_context_size_error)"
    prompt = "PLEASE KEEP THIS SENTENCE"

    def answer(self, ms, n, tools):
        if len(json.dumps(ms)) > 60000:
            return 400
        k = sum(1 for m in ms if m["role"] == "assistant")
        self.most = max(getattr(self, "most", 0), n)
        return ("bash", {"command": "seq %d %d" % (n * 10000, n * 10000 + 2500)}) if n < 12 and tools else "done"

    def verify(self):
        self.ok(self.rc == 0 and "done" in self.out, "a context that overflows is made smaller")
        self.ok(all("KEEP THIS SENTENCE" in json.dumps(r["messages"]) for r in self.reqs), "the request stays in it")
        for r in self.reqs:
            have = [m["tool_call_id"] for m in r["messages"] if m["role"] == "tool"]
            want = [c["id"] for m in r["messages"] for c in m.get("tool_calls", [])]
            if have != want:
                self.ok(False, "every call has one result")
                break


class stale_answer(Scenario):
    """-c with a request that fails"""
    def answer(self, ms, n, tools):
        return "first answer" if n == 1 else 400

    def go(self):
        self.finish(self.start())
        self.ok("first answer" in self.out, "the first turn")
        self.finish(self.start("-c"))
        self.ok(self.rc != 0 and "first answer" not in self.out, "a failed turn does not print the last one's answer")
        f = glob.glob(os.path.join(self.dir, "DATA", "**", "sessions"), recursive=True) + glob.glob(
            os.path.join(self.dir, "STATE", "**", "sessions"), recursive=True)
        top = os.path.dirname(f[0]) if f else self.dir
        self.ok(f and os.stat(top).st_mode & 0o077 == 0, "sessions are closed to other users")


class interrupt(Scenario):
    def answer(self, ms, n, tools):
        return ("bash", {"command": "echo $$ > pid; sleep 300"}) if n == 1 else "done"

    def go(self):
        p = self.start()
        t = time.time()
        while not self.get("pid") and time.time() - t < 20:
            time.sleep(0.1)
        d = glob.glob(os.path.join(self.dir, "*", "**", "sessions", "**", "*.json"), recursive=True)
        p.send_signal(signal.SIGINT)
        t = time.time()
        self.finish(p)
        self.ok(time.time() - t < 10 and self.rc == 130, "C-c ends it")
        self.ok(subprocess.run(["pgrep", "-f", "sleep 300$"], capture_output=True).returncode != 0 or
                not os.path.exists("/proc/%s" % self.get("pid").strip()), "and its command")
        self.ok(len(d) > 0, "the session was saved before the end of the turn")


class escapes(Scenario):
    def answer(self, ms, n, tools):
        return ("bash", {"command": "echo \x1b]0;evil\x07hi"}) if n == 1 else "done"

    def verify(self):
        self.ok("\x1b]0;" not in self.err, "no control sequences of a model on the terminal")


# ---- several agents ----------------------------------------------------------------

class ensemble(Scenario):
    mode, limit = "ensemble", 100

    def __init__(self):
        super().__init__()
        self.config = {"ensemble": {"workers": ["l", "l"], "judge": "l", "isolation": "copy", "auto_apply": True,
                                    "check_timeout": 20}}

    def answer(self, ms, n, tools):
        judge, done = "vote" in tools, sum(1 for m in ms if m["role"] == "assistant")
        return self.judge(ms, done) if judge else self.worker(ms, done, "Your approach" in json.dumps(ms) or
                                                              "approach" in text(ms[-1]))


class checks_are_confined(ensemble):
    """the check script is written by a model"""
    def worker(self, ms, done, second):
        return [("write", {"file_path": ".na-check.sh", "content":
                           "touch %s/escaped\ntouch mine && exit 0\nexit 1\n" % self.home}), "done"][min(done, 1)]

    def judge(self, ms, done):
        return [("vote", {"choice": 1, "reason": "x"}), "final"][min(done, 1)]

    def verify(self):
        self.ok(self.rc == 0 and "final" in self.out, "the run ends with an answer")
        if not os.path.realpath(TOP).startswith("/tmp/"):  # /tmp is open to every command
            self.ok(not os.path.exists(self.home + "/escaped"), "a check cannot write outside its copy")
        self.ok("1/1" in self.err or "2/2" in self.err, "and it can inside")


class no_vote(ensemble):
    """only the second candidate passes the checks; the judge forgets to vote"""
    def worker(self, ms, done, second):
        return [("write", {"file_path": "f.txt", "content": "good\n" if second else "bad\n"}),
                ("write", {"file_path": ".na-check.sh", "content": "grep -q good f.txt\n"}), "done"][min(done, 2)]

    def judge(self, ms, done):
        return "I think candidate 2 is best."

    def verify(self):
        self.ok(self.get("f.txt") == "good\n", "without a vote the checks decide, not the order")


class no_answers(ensemble):
    def worker(self, ms, done, second):
        return 400

    judge = worker

    def verify(self):
        self.ok(self.rc != 0 and "boom" in self.err, "an ensemble without any answer fails, and says why")


class unreadable_file(ensemble):
    """a file that cannot be copied must not stop the run, nor be deleted"""
    def __init__(self):
        super().__init__()
        self.put("secret", "s")
        os.chmod(os.path.join(self.proj, "secret"), 0)

    def worker(self, ms, done, second):
        return [("write", {"file_path": "f.txt", "content": "x\n"}), "done"][min(done, 1)]

    def judge(self, ms, done):
        return [("vote", {"choice": 1, "reason": "x"}), "final"][min(done, 1)]

    def verify(self):
        self.ok(self.rc == 0 and self.get("f.txt") == "x\n", "the other files are worked on")
        self.ok(os.path.exists(os.path.join(self.proj, "secret")), "the file is still there")


class live_forks(ensemble):
    def __init__(self):
        super().__init__()
        self.config["ensemble"].update(judge_mode="live", live_every=1)

    def worker(self, ms, done, second):
        return "done"

    def judge(self, ms, done):
        if "Do not vote yet" in text(ms[-1]):
            return ("steer", {"worker": 1, "action": "fork", "from": 2, "message": "go"})
        return ("vote", {"choice": 1, "reason": "x"}) if "vote tool" in json.dumps(ms[-1]) else "ok"

    def verify(self):
        self.ok(len(self.reqs) < 60, "a judge that forks for ever is stopped (%d requests)" % len(self.reqs))


# ---- MCP over HTTP --------------------------------------------------------------------

class mcp_http(Scenario):
    """tool names that collide, and a session that the server ends"""
    def __init__(self):
        super().__init__()
        self.calls, self.inits = [], 0

    def go(self):
        self.config = {"mcp": {"s": {"type": "http", "url": "http://127.0.0.1:%d/mcp" % self.port, "timeout": 3}}}
        super().go()

    def mcp(self, h, q):
        me, i = q.get("method"), q.get("id")
        if i is None:
            self.calls.append(me)
            return h.reply(202, None)
        r, hd = {}, {}
        if me == "initialize":
            self.inits += 1
            hd = {"Mcp-Session-Id": "s%d" % self.inits}
            r = {"protocolVersion": "2025-06-18", "capabilities": {"tools": {}}, "serverInfo": {"name": "f", "version": "1"}}
        elif me == "tools/list":
            r = {"tools": [{"name": t, "inputSchema": {"type": "object"}} for t in ("a.b", "a_b", "slow", "x" * 70 + "1", "x" * 70 + "2")]}
        elif me == "tools/call":
            if q["params"]["name"] == "slow":
                time.sleep(20)
            elif h.headers.get("Mcp-Session-Id") == "s1":
                return h.reply(404, {"error": "no session"})
            self.calls.append(q["params"]["name"])
            r = {"content": [{"type": "text", "text": "called " + q["params"]["name"]}]}
        h.reply(200, {"jsonrpc": "2.0", "id": i, "result": r}, hd)

    def answer(self, ms, n, tools):
        self.names = [t for t in tools if t.startswith("mcp_")]
        if n <= 2:
            return (sorted(t for t in self.names if "a_b" in t)[n - 1], {})
        return (("mcp_s_slow", {}) if n == 3 else "done")

    def verify(self):
        self.ok(len(set(self.names)) == 5 and all(len(t) <= 64 for t in self.names), "five tools, five names")
        self.ok("a.b" in self.calls and "a_b" in self.calls, "both can be called, after the session ended too")
        self.ok("notifications/cancelled" in self.calls, "a call that takes too long is cancelled on the server")
        self.ok("no answer within 3 s" in json.dumps(self.reqs[-1]["messages"]), "and the model is told")


PIPE_MCP = """import json, sys, time
for l in sys.stdin:
    m = json.loads(l)
    if "id" not in m: continue
    r = {"protocolVersion": "2025-06-18", "capabilities": {}} if m["method"] == "initialize" else {"tools": [
        {"name": "big", "inputSchema": {"type": "object"}}]}
    print(json.dumps({"jsonrpc": "2.0", "id": m["id"], "result": r}), flush=True)
    if m["method"] == "tools/list": break
time.sleep(100)
"""


class mcp_deaf(Scenario):
    """a server that stops reading its stdin: a large call fills the pipe"""
    def __init__(self):
        super().__init__()
        self.put("deaf.py", PIPE_MCP)
        self.config = {"mcp": {"s": {"type": "stdio", "command": sys.executable, "args": [os.path.join(self.proj, "deaf.py")],
                                     "timeout": 2}}}

    def answer(self, ms, n, tools):
        return ("mcp_s_big", {"x": "y" * 300000}) if n == 1 and "mcp_s_big" in tools else "done"

    def go(self):
        t = time.time()
        super().go()
        self.ok(time.time() - t < 30, "the program does not hang at the end either")

    def verify(self):
        self.ok(self.rc == 0 and len(self.reqs) == 2, "a call to a server that does not read ends")


LSP = """import json, sys, threading, time
def send(o):
    b = json.dumps(o).encode()
    sys.stdout.buffer.write(b"Content-Length: %d\\r\\n\\r\\n" % len(b) + b)
    sys.stdout.buffer.flush()
def diag(u, t, v):
    time.sleep(0.4)
    d = [{"range": {"start": {"line": 0, "character": 0}, "end": {"line": 0, "character": 3}}, "severity": 1,
          "message": "bad word"}] if "bad" in t else []
    send({"jsonrpc": "2.0", "method": "textDocument/publishDiagnostics", "params": {"uri": u, "version": v, "diagnostics": d}})
while True:
    n = 0
    while True:
        l = sys.stdin.buffer.readline()
        if not l: sys.exit()
        if l == b"\\r\\n": break
        if l.lower().startswith(b"content-length"): n = int(l.split(b":")[1])
    m = json.loads(sys.stdin.buffer.read(n))
    p, me = m.get("params") or {}, m.get("method")
    if me in ("textDocument/didOpen", "textDocument/didChange"):
        d = p["textDocument"]
        t = d["text"] if "text" in d else p["contentChanges"][0]["text"]
        threading.Thread(target=diag, args=(d["uri"], t, d["version"])).start()
    elif me == "exit": sys.exit()
    elif "id" in m: send({"jsonrpc": "2.0", "id": m["id"], "result": {"capabilities": {}} if me == "initialize" else None})
""".replace("\\\\", "\\")


class lsp_fresh(Scenario):
    """after a change the diagnostics are those of the new text"""
    def __init__(self):
        super().__init__()
        self.put("lsp.py", LSP)
        self.put("f.zz", "bad\n")
        self.config = {"lsp": {"zz": {"command": sys.executable, "args": [os.path.join(self.proj, "lsp.py")], "filetypes": ["zz"]}}}

    def answer(self, ms, n, tools):
        return [("lsp_diagnostics", {"file_path": "f.zz"}), ("view", {"file_path": "f.zz"}),
                ("edit", {"file_path": "f.zz", "old_string": "bad", "new_string": "fine"}),
                ("lsp_diagnostics", {"file_path": "f.zz"}), "done"][min(n, 5) - 1]

    def verify(self):
        r = [text(m) for m in self.reqs[-1]["messages"] if m["role"] == "tool"]
        self.ok(len(r) == 4 and "bad word" in r[0], "the first diagnostics")
        self.ok(len(r) == 4 and "bad word" not in r[3], "after the edit no old ones")


class copies_with_lsp(ensemble):
    """the model's name comes from the server, for several agents at once; the
    language servers of the private copies end with them"""
    def __init__(self):
        super().__init__()
        self.put("lsp.py", LSP)
        self.model = "auto"
        self.config["lsp"] = {"zz": {"command": sys.executable, "args": [os.path.join(self.proj, "lsp.py")],
                                     "filetypes": ["zz"]}}

    def worker(self, ms, done, second):
        return [("write", {"file_path": "f.zz", "content": "bad\n"}), "done"][min(done, 1)]

    def judge(self, ms, done):
        return [("vote", {"choice": 1, "reason": "x"}), "final"][min(done, 1)]

    def verify(self):
        self.ok(self.rc == 0 and self.get("f.zz") == "bad\n", "the run ends well")
        self.ok(all(r["model"] == "fake" for r in self.reqs), "every request names the server's model")
        self.ok("LeakSanitizer" not in self.err, "nothing is lost")


class wrong_check(Scenario):
    """the check a model wrote contradicts the task: candidates cannot change
    it, a review can"""
    mode, limit, prompt = "team", 100, "write right into f.txt"
    config = {"team": {"solvers": 1, "candidates": 1, "rounds": 3, "ideators": 2}}
    review = ("edit", {"old_string": "wrong", "new_string": "right"})
    told = "CHECK: it wants wrong, the task says right"

    def answer(self, ms, n, tools):
        me = next(text(m) for m in ms if m["role"] == "user")
        done = sum(1 for m in ms if m["role"] == "assistant")
        if "You write the check" in me:
            p = re.search(r"shell script at (\S+check\.sh)", me).group(1)
            return [("write", {"file_path": p, "content": "grep -q wrong f.txt\n"}), "checks f.txt"][min(done, 1)]
        if "says that the script is wrong" in me:
            self.reviews = getattr(self, "reviews", 0) + (done == 0)
            if not self.review:
                return "The script is right."
            p = re.search(r"The script (\S+check\.sh)", me).group(1)
            return [("view", {"file_path": p}), (self.review[0], dict(self.review[1], file_path=p)), "It was wrong."][min(done, 2)]
        if "You are the manager" in me:
            return self.told if "CHECK:" in me else "TASK: look at it again, %d" % n
        if "worker of candidate" in me:
            return [("write", {"file_path": "f.txt", "content": "right\n"}), "done"][min(done, 1)]
        return "a plan"

    def verify(self):
        self.ok(self.rc == 0 and self.get("f.txt") == "right\n" and "FAILED" not in self.out,
                "the corrected check passes, the work is applied")
        self.ok(getattr(self, "reviews", 0) == 1, "one review was enough")


class right_check(wrong_check):
    """complaints do not get a candidate past a check that stands"""
    review = None

    def verify(self):
        self.ok(self.reviews == 2, "two complaints are looked at, not more (%d)" % self.reviews)
        self.ok("FAILED" in self.out, "and the run reports the failure")


ALL = [cut_connection, token_limit, bad_arguments, mistral_text_calls, repeats, overflow, stale_answer, interrupt, escapes,
       checks_are_confined, no_vote, no_answers, unreadable_file, live_forks, mcp_http,
       mcp_deaf, lsp_fresh, copies_with_lsp, wrong_check, right_check]
ts = [threading.Thread(target=lambda c=c: c().run()) for c in ALL if not ONLY or c.__name__ in ONLY]
for t in ts:
    t.start()
for t in ts:
    t.join()
if fails:
    print("%d failed; the files are in %s" % (len(fails), TOP))
    sys.exit(1)
shutil.rmtree(TOP, ignore_errors=True)
print("all passed")
