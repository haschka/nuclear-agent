# nuclear-agent

[![build](https://github.com/haschka/nuclear-agent/actions/workflows/build.yml/badge.svg)](https://github.com/haschka/nuclear-agent/actions/workflows/build.yml)
[![license: MIT](https://img.shields.io/badge/license-MIT-66ccff.svg)](LICENSE)

**A coding agent for the terminal, written in C, for the models you run
yourself.** nuclear-agent talks to any OpenAI-compatible endpoint (llama.cpp,
vLLM, SGLang, strata, qe, ...), has the tools of a modern coding agent, and
can put several of your servers to work on one task: as an **ensemble** of
independent workers whose solutions are checked against each other and
judged, or as an **orchestra** in which a lead model plans, delegates to
subagents in parallel and integrates their work.

![nuclear-agent fixing a C program: thinking, tool calls and an edit with its diff](doc/screenshots/single-top.svg)

## Highlights

* **Four modes.** `single` (one model), `ensemble` (N workers with
  different approaches, cross-checked by each other's tests, a judge
  votes), `orchestra` (a master plans, runs subagents on other endpoints
  in the background, replans as their reports arrive), `team` (check,
  plan, proposals and many candidates at once on every slot, each a
  manager loop in its own copy; the first that passes the test wins).
  [Which one when](#choosing-a-mode-for-several-endpoints).
* **Built for local models.** Tuned for Qwen chat templates (tool calls in
  Qwen's XML and JSON forms are recovered from the text when a server's
  parser misses them), a byte-stable prompt prefix so prompt caches hit,
  and no timeouts while a slow engine reads a long prompt.
* **A full tool set.** Files with diffs and whitespace-tolerant edits,
  shell with live output and background jobs, grep/glob, web search and
  fetch, language servers (diagnostics after every edit), MCP servers
  (stdio, streamable HTTP, SSE), images.
* **Context engineering.** Hybrid compaction (old tool outputs become
  placeholders first, a summary only when needed), no duplicate file
  reads, oversized command output saved to a file the model can grep,
  notices when files change under an agent.
* **You stay in control.** Every change asks first, with the diff (or
  yolo mode), patterns to allow for a session, a filter of tools never
  offered to a model, and a settings pane to change endpoints and teams
  while a session runs. A directory must be trusted before the agent
  starts in it, and the models reach only the project and `/tmp`: shell
  commands run in a sandbox, and more is opened only when you allow it.
* **A calm interface.** Two framed panes on black with a `#66ccff` accent,
  Emacs keys, mouse selection into the X11 PRIMARY selection and
  middle-click paste, rendered Markdown, live token counters, no emojis.

## Screenshots

| | |
|---|---|
| ![permission dialog with a diff](doc/screenshots/perm.svg) | ![the finished answer with a rendered table](doc/screenshots/single.svg) |
| Every change asks first, with the whole diff. | Answers are rendered Markdown. |
| ![an ensemble with a live judge](doc/screenshots/ensemble-mid.svg) | ![the checks and the judge's vote](doc/screenshots/ensemble-vote.svg) |
| An ensemble: three workers, the judge watching. | Every candidate ran every worker's check; the judge voted. |
| ![the orchestra: a master with subagents](doc/screenshots/orchestra-mid.svg) | ![the settings pane](doc/screenshots/settings.svg) |
| The orchestra: plan, subagents, reports, change notices. | Endpoints and teams, editable while a session runs. |

## Quick start

```sh
./autogen.sh && ./configure && make      # see Build below
./nuclear-agent --init                   # writes ~/.config/nuclear-agent/config.json
cd your/project && nuclear-agent
```

The first start in a directory asks whether you trust it (see
[Trust and access](#trust-and-access)); the models then work only in it
and in `/tmp`.

Without a configuration it uses `$OPENAI_BASE_URL` (default
`http://localhost:8080/v1`), `$OPENAI_API_KEY` and `$OPENAI_MODEL`, so a
plain `llama-server --jinja` on port 8080 just works.

```sh
nuclear-agent -m ensemble                # start in a mode
nuclear-agent -c                         # continue the last session here
nuclear-agent -p "explain src/main.c"    # no interface: print the answer
nuclear-agent -p -i shot.png "what is wrong in this screenshot?"
git diff | nuclear-agent -p -            # the prompt from standard input
nuclear-agent --allow-read ~/notes       # let the models read one more directory
nuclear-agent --unconfined               # no confinement, only inside a sandboxed VM
```

## Build

Needs a C11 compiler, ncursesw, json-c, libcurl and pkg-config; from a git
checkout also autoconf and automake.

```sh
./autogen.sh                          # only in a git checkout
./configure --prefix=$HOME/.local
make
make install                          # binary, man page, docs
```

The manual is `man nuclear-agent` after installing, or
`man -l doc/nuclear-agent.1` in the source tree.

On Debian and Ubuntu: `apt install autoconf automake pkg-config
libncurses-dev libjson-c-dev libcurl4-openssl-dev`.

Optional at run time: `rg` (faster grep), `xclip`/`xsel`/`wl-copy` (selection),
language servers (`clangd`, `pylsp`, `rust-analyzer`, `gopls`, ...).

### The Markdown reader

`make install` also installs `nmd`, a small Markdown reader with the agent's
renderer and colours (it needs no configuration and no model):

```sh
nmd README.md          # printed when it fits on the screen, else in a pager
nmd                    # choose among the Markdown files below this directory
git show HEAD:README.md | nmd
nmd -w 72 notes.md     # a text width; -n never the pager, -p always
```

The pager has Emacs keys: `C-s` and `C-r` search while you type (again for the
next match, `RET` stays there, `C-g` goes back), `C-v` `M-v` `C-n` `C-p`
`M-<` `M->` move, `M-n` `M-p` jump between headings, `C-x C-c` quits. Short
ones work too: `space` / `b`, `]` / `[`, `/` `n` `N`, `q`; `t` lists the
headings. A file that changes
on disk is shown anew, which makes `nmd` a preview beside an editor. Selecting
with the mouse copies. See `nmd(1)`.

### Tests

`make check` needs no network and no model; the second half needs `python3`.

### Gentoo

`gentoo/app-misc/nuclear-agent/nuclear-agent-9999.ebuild` is a live ebuild
(it builds the newest commit from GitHub). Copy it into a local repository:

```sh
eselect repository create local       # once, if there is no local repository
mkdir -p /var/db/repos/local/app-misc
cp -r gentoo/app-misc/nuclear-agent /var/db/repos/local/app-misc/
echo "app-misc/nuclear-agent **" >> /etc/portage/package.accept_keywords/nuclear-agent
emerge -av app-misc/nuclear-agent
```

The repository's `metadata/layout.conf` needs `thin-manifests = true`
(the default for repositories made by `eselect repository create`);
otherwise run `ebuild nuclear-agent-9999.ebuild manifest` once.
`emerge @live-rebuild` or `emerge -1 nuclear-agent` updates it.

## Configuration

`~/.config/nuclear-agent/config.json`, extended and overridden by
`./.nuclear-agent.json` in the project. Everything can also be set in the
interface (`F3`, below). A complete example is in
[doc/config.example.json](doc/config.example.json). The essentials:

```json
{
  "endpoints": [
    { "name": "fast", "url": "http://gpu1:8080/v1", "model": "auto",
      "description": "Qwen 35B-A3B, fast", "parallel": 4,
      "temperature": 0.6, "top_p": 0.95, "top_k": 20 },
    { "name": "big", "url": "http://gpu2:8000/v1", "model": "auto",
      "description": "the large model: slower, stronger",
      "api_key_env": "BIG_API_KEY", "context_window": 262144 }
  ],
  "default": "fast",
  "ensemble": { "workers": ["fast", "fast", "big"], "judge": "big",
                "isolation": "copy", "judge_mode": "end", "auto_apply": false },
  "orchestra": { "master": "big", "workers": ["fast"], "max_parallel": 0 },
  "mcp": {
    "fs":     { "command": "npx", "args": ["-y", "@modelcontextprotocol/server-filesystem", "."] },
    "github": { "type": "http", "url": "https://api.githubcopilot.com/mcp/",
                "headers": { "Authorization": "Bearer ${GITHUB_TOKEN}" } }
  },
  "web_search": { "url": "https://searx.example.org/" },
  "permissions": {
    "allowed_tools": ["bash:git status*", "bash:make*"],
    "disabled_tools": ["sourcegraph"]
  },
  "access": { "read": ["~/notes"], "write": [] }
}
```

`access` and `permissions.allowed_tools` count only in the global file (or
`--config`): a project's `.nuclear-agent.json` cannot widen what the
models reach or what runs without asking (its `disabled_tools` still
count). Yolo and unconfined cannot be set in a configuration file at all:
only `--yolo`, `--unconfined` (or `--meta-yolo` for both) or the
interface switch them on, for the current run.

### The settings pane

![editing an endpoint](doc/screenshots/settings-ep.svg)

`F3` (or `/settings`, `M-x settings`, or "Edit endpoints" in `C-x e`)
opens the settings in the interface:

* **Endpoints**: each with its state (reachable or not), model, context,
  the file it comes from (global, project, new) and what it does now
  (main, master, judge, workers, subagents). `RET` edits all its keys in a
  form (URL, model, API key or the variable that holds it, context, slots, sampling,
  thinking, images, timeouts) with a connection test; `a` adds one, `d`
  deletes one, `t` tests one, `m` makes it the main agent's (the master's
  in the orchestra mode).
* **General**: start mode, model calls per turn (`max_steps`, 0: no
  limit), when to compact, tool output size, yolo and unconfined (for
  this run only, never saved; unconfined is confirmed in a dialog),
  allowed and disabled tools, the directories
  outside the project the models may read or change, the trusted
  directories (saved at once), context files, built-in language servers
  (applied at once), skills and their paths, web search (provider,
  SearXNG URL, Brave key), shell, extra system prompt, theme, ASCII, mouse
  (theme, ASCII, mouse and skills after a restart). Only the keys changed
  here are written on save; the access lists always go to the global
  file. Old `yolo` and `unconfined` keys are removed from a file when it
  is saved.
* **Ensemble team**: the workers (a count per endpoint, `+` and `-`), the
  judge, isolation, judge mode, rounds, approaches, test command, workers
  when none are listed, check timeout, how often and how many times a
  live judge looks (`live_max_visits`, 0: no limit).
* **Orchestra team**: the master, the endpoints subagents may use, how
  many run at once.
* **Team**: an endpoint per role of the team mode (planner, ideator A and
  B, solver, reviewer, repairer; "automatic" spreads them over the
  endpoints), the test command, repair rounds and test timeout.
* **MCP servers**: each with its state (connecting, ready with its number
  of tools, failed with the error, disabled). `RET` edits one in a form:
  name, type (stdio, http, sse), command, arguments (as in the shell),
  environment (`NAME=value ...`), working directory, URL, headers
  (`Name: value; Name: ${TOKEN}`), timeout per call, enabled. `a` adds
  one, `d` deletes one, `t` reconnects one. A changed server reconnects at
  once and its tools are replaced; `${VAR}` stays as written in the file
  and is expanded only when the server starts, so tokens are not saved.
  `e` switches a server on or off.
* **Language servers**: your own ones first, then the built-in ones
  (clangd, pylsp, pyright, rust-analyzer, gopls, ...), each with its file
  types and state: running, starting, failed with the error, ready to
  start when a tool needs it, switched off, or not installed (the program
  is not in PATH). `RET` edits one in a form: name, command, arguments,
  file types, root markers, init options (a JSON object, checked), enabled;
  the form's title says at once whether the command is installed, and
  words typed after the program in the command move to the arguments.
  Editing a built-in server makes it your own entry of that name.
  `a` adds one: your own, or one based on a built-in server. `e` switches
  one on or off (a built-in one is switched off with
  `"lsp": {"name": {"disabled": true}}`), `d` deletes your own (the
  built-in one of that name comes back), `t` restarts one. Changes apply
  at once: running servers stop and start again when next needed.
* `s` saves: every endpoint goes back to the file it came from; new ones
  and the team settings go to the project's `.nuclear-agent.json` when
  there is one, else to the global file. A key read from a variable is
  saved as `api_key_env`, never as the key. A key typed into the form
  (API key; `-` removes it) is saved as `api_key`, and the file is then
  made readable only by you (mode 600); when that file is the project's
  `.nuclear-agent.json`, keep it out of git. Naming a variable instead
  takes the key from the environment. Closing with changes asks
  whether to save them or keep them for this session only.

Changes apply in the running session. An agent that moves to another
endpoint (the main agent, the master, a live judge) does so before its
next request; if its conversation does not fit the new endpoint's
context, it is first compacted on the old one, which can still read all
of it. In the orchestra mode the master is told about its new team, and
subagents on a deleted endpoint are stopped. In a running ensemble,
workers whose endpoint leaves the team are stopped (they stay in the
vote, marked); added workers join with the next message.

### Endpoints

Every endpoint is one model on one server. `model: "auto"` takes the first
model the server lists. The context window is read from the server
(`/v1/models`: `n_ctx`, `max_model_len`, ...; llama.cpp's `/props`) unless
`context_window` is set. Other keys: `api_key` / `api_key_env`,
`max_tokens`, sampling (`temperature`, `top_p`, `top_k`, `min_p`,
`presence_penalty`, `repeat_penalty`), `thinking` (sends
`chat_template_kwargs.enable_thinking`), `reasoning_effort`,
`send_reasoning` (default true: thinking is sent back as
`reasoning_content`, which Qwen templates use for the current turn),
`vision`, `parallel` (requests the server takes at once: its slots),
`native_tools` (false: the tools are described in the system prompt in
Qwen's own format and calls are parsed from the text), `extra_body`,
`headers`, `connect_timeout`, `idle_timeout`.

**Slow servers.** There is no timeout on an answer by default
(`idle_timeout: 0`): a CPU engine that reads a long prompt may stay silent
for many minutes. The activity line shows how long it has been waiting and
whether the server is alive (SSE keep-alive comments count).

**Prompt caching.** The prompt prefix stays byte-identical between the
steps of a conversation (a deterministic system prompt, the same tool list,
the history never rewritten), so llama.cpp, vLLM and qe reuse their cache
instead of reading the whole conversation again.

**Context and compaction.** An endpoint's window is its `context_window`,
else what the server reports, else 32768. When a request fills more than
`compact_at` of it (top level, default 0.85; 0 switches it off), the
conversation is compacted in two steps:

1. The oldest tool outputs (most of an agent's context) are replaced by
   short placeholders, keeping the newest ones; the model can rerun a tool
   when it needs an output again. This needs no model call and, in
   Lindenbauer et al. 2025, solves as many tasks as summarizing at half the
   cost. It is done in one step, because every change of old context
   breaks the prompt cache once.
2. Only if that is not enough, the model writes a summary; the older
   messages stay on screen but are no longer sent. The summary request
   carries the same prefix, so the server reads only the new part.

A request the server rejects as too long compacts too; `C-x c` or
`/compact` compacts by hand. Two more things keep the context lean: a
`view` of the same lines of an unchanged file returns a short note instead
of a second copy (about a quarter of agents' reads are such duplicates,
CORVUS 2026), and command output over the limit is cut in the middle and
saved whole to a file whose path the model gets, so it can grep it.

### Qwen and tool calls

Tools are sent as `tools[]` and the server's template renders them (Qwen's
XML `<function=...><parameter=...>` form or the JSON `<tool_call>` form).
When a server's parser misses a call and it arrives as text in the content,
nuclear-agent recovers it (both forms, typed by the tool's schema). Thinking
arrives as `reasoning_content`/`reasoning`, or inline as `<think>...</think>`,
or as text that ends in a bare `</think>` when the template opened the block;
all three are shown as thinking. Tool names that models invent for the same
tools (`read_file`, `run_shell_command`, `str_replace`, `web_fetch`, ...)
are mapped to the real ones, and arguments are read leniently (`path` or
`file_path`, `"30"` for a number). Repeating the same call three times gets
a note to change the approach.

### How the modes work

The mode is chosen with `"mode"` in the configuration, `-m` on the command
line, `C-x m` or `/mode` in the interface. It applies to the next message you
send. All agents of a mode are listed in the side pane; click one (or `C-x
o`, `M-1`..`M-9`, in the order of the side pane) to watch its
conversation, thinking and tool calls live.

A message typed while a turn runs waits (`C-x Q` or `/queued` lists the
waiting messages). In the single and the orchestra mode it reaches the
agent at its next step; in the ensemble and team modes it goes to the
run's agents at their next step. A message with an attached image waits
until the run ends.

#### single

![single mode](doc/mode-single.svg)

One agent on one endpoint (`default`, or `-e`, `C-x e`, `/model`) runs the
usual agent loop:

1. The request goes to the model with the system prompt, the whole
   conversation and the tool list.
2. The answer streams in: thinking, text and tool calls.
3. If it called tools, nuclear-agent runs them. Reading tools run at once;
   tools that change something ask you first (unless yolo or an
   `allowed_tools` pattern allows them). Several calls in one answer run
   one after the other, except `agent` and `agentic_fetch`, which run in
   parallel. Every call gets exactly one result, also when denied or
   cancelled.
4. The results are appended and the loop goes back to 1, until the model
   answers without a tool call (or `max_steps` model calls if set, default 0:
   no limit, or you press `C-g`).

The model may start helpers itself: `agent` and `agentic_fetch` run a
research subagent (only reading, searching and web tools) on the endpoint
with the most free slots (so other nodes do the searching), which gets
only the task, works on its own and returns its final
report as the tool result. Subagents cannot start subagents.

#### ensemble

![ensemble mode](doc/mode-ensemble.svg)

Every message you send runs this pipeline (the top bar shows its phase):

1. **Workers.** One worker per entry in `ensemble.workers` (repeat a name
   for several workers on one endpoint). Empty means `n` workers spread
   round-robin over the endpoints; `n` 0 (the default) means up to two per
   endpoint as its slots (`parallel`) allow, at most 8 for the judge to
   compare, and 3 when there is only one endpoint. Each
   worker is a fresh agent that gets the same task: your message, its
   images, and the earlier conversation as text. Workers run at the same
   time, each with its own agent loop, without seeing each other. They
   cannot ask you questions or start subagents. With `diverse` (default)
   every worker but the first gets a different approach to start from:
   reproduce first, root cause first, smallest change, edge cases first,
   follow the project's patterns, compare two designs. Parallel attempts
   that all start the same way tend to fail the same way.
2. **Consolidation** (`rounds` times, default 0). Every worker gets the
   final answers (and, with `copy`, the diffs) of all the others, checks
   them against its own and revises. This is multi-agent debate; Choi et
   al. (NeurIPS 2025) found that voting explains most of its gains, so it
   is off by default.
3. **Checks** (`copy` only). Every worker also leaves a check script for
   the task (`.na-check.sh` in its copy: build, test the required
   behaviour, exit 0 or not; it is not applied to the project). Every
   candidate is then run, in a fresh scratch copy and in parallel, against
   every worker's check, plus `test_command` if set (for example
   `"make test"`), each run at most `check_timeout` seconds. This gives a
   table of pass/fail per candidate and check: code that was run, which
   no judge's reading can replace (CodeMonkeys; R2E-Gym's hybrid
   verifiers; Trae Agent's pruning).
4. **The judge** (`ensemble.judge`, else the default endpoint) gets the
   task, all final answers with their diffs and the check table. The
   candidates are listed in a random order (judges favour positions), and
   identical patches are merged and counted (independent agreement is a
   vote). It checks claims in the code with tools and must call the `vote`
   tool once with the number of the best candidate and a reason. An
   invalid or missing vote takes candidate 1.
5. **The result.** The judge's final answer (else the winner's) becomes
   the assistant answer in the main conversation. The next message starts
   a new ensemble with fresh workers.

`isolation` decides how the project is changed:

* `readonly` (default): workers have only reading and research tools;
  their answers describe the changes as exact edits. The judge has all
  tools: after voting it applies the chosen solution (improved with
  correct parts of the others) to the project, verifies it and answers.
  Its edits ask you like in single mode.
* `copy`: every worker gets a fresh private copy of the project
  (`cp -a --reflink=auto` to `~/.local/share/nuclear-agent/work/<session>/wN`);
  its file tools and `bash` work in that copy, so it can edit, build and
  test freely. Its edits and commands still ask you unless yolo is on.
  A worker's changes are what differs in its copy from the project as it
  was when the copies were made; this diff goes with its answer to the
  others and to the judge. The judge only
  reads and votes. The winner's changes are then applied to the project
  after one dialog with the whole diff (`y`/`n`), or directly with
  `auto_apply: true` or in yolo mode. Files git ignores and binary files
  (build products) are left out and listed; new files keep their mode.
  A file that the winner changed and that also changed in the project
  during the run (you edited it) is not applied but listed, with the path
  of the worker's version; your edits are never overwritten.

#### ensemble with a live judge

![ensemble with a live judge](doc/mode-ensemble-live.svg)

With `"judge_mode": "live"` the judge does not wait for the end. It runs
next to the workers from the start and keeps one conversation for the whole
task:

1. All workers start at once and never wait for the judge.
2. The judge takes a look whenever a worker has made `live_every` model
   calls (default 4) since the last look, and whenever a worker finishes.
   A look is a report of each worker's progress since the previous one:
   what it wrote, its tool calls (failed ones with the error), and with
   `copy` its current diff (or "the same as at your last look").
3. After reading it, the judge may steer with the `steer` tool, or leave
   the workers alone:
   * **hint**: a note to one worker; with `from` it also carries another
     worker's current diff (or latest answer with `readonly`), to pass on
     a good partial fix. A worker that already finished is restarted with
     the hint (at most three times).
   * **stop**: ends a worker that is clearly failing; it stays in the vote,
     marked as stopped.
   * **fork** (`copy` only): replaces a worker's copy with another
     worker's current copy and lets it continue from there.
   Notes reach a running worker before its next model call; they are
   appended to its conversation, so its prompt cache stays valid.
4. When all workers have finished or were stopped, the judge votes, with
   everything it has seen in its conversation, and the result is applied
   as above. The consolidation `rounds` are not used in this mode.

`live_max_visits` can bound the judge's cost (default 0: no limit). Every
look and every steer is shown as a note in the main conversation, and the
top bar shows `live: 2/3 working, look 4`. The judge's looks need a slot on
its endpoint: give it an endpoint of its own, or a server with one slot
more (`--parallel 2` and `"parallel": 2`), otherwise its looks wait for
the worker on the same endpoint.

#### orchestra

![orchestra mode](doc/mode-orchestra.svg)

The main agent runs on `orchestra.master` (else the default endpoint) with
the usual agent loop and all tools, plus an `agent` tool that describes the
worker endpoints (`orchestra.workers`, empty means all) with their
`description`, context size and whether they see images, and the `wait`
and `stop_agent` tools. Its system prompt makes it the team lead, which
plans, delegates, checks and integrates:

1. **Plan.** It reads what it needs and writes the subtasks with `todos`
   (the task list in the side pane).
2. **Start.** It starts a subtask on every idle endpoint with `agent`. The
   call returns at once with the subagent's number; the subagent works in
   the background, so the master can start more or work itself meanwhile.
3. **Wait.** `wait` returns as soon as one or more subagents finish, with
   their reports, the subagents still running (with their time and model
   calls) and the idle endpoints.
4. **Replan.** It checks the report, updates the plan and gives the idle
   endpoints the next subtasks, also new ones a report showed are needed.
   `stop_agent` ends a subagent that goes the wrong way.
5. **Finish.** When all subtasks are done and checked, it verifies the
   whole and answers. If it answers while subagents still work, it is
   handed their reports and continues instead. If subagents changed files
   after its last command, it is told once to build and test the
   integrated result before answering (missing verification is one of
   the main failure causes found in MAST, Cemri et al. 2025).

What the master is told, from Anthropic's multi-agent research system,
Magentic-One and Cognition's experience with parallel coding agents:

* **Effort.** A question or a change in one place needs no team. Reading,
  searching, research and reviews are spread out freely; they never
  conflict. Parallel changes conflict easily, because every writer makes
  its own hidden decisions: they are split only along independent files,
  and the master first writes the shared interfaces (headers, signatures,
  formats) itself and passes them on.
* **Briefs.** `agent` takes the objective (`prompt`), the `context` (facts
  found, decisions, interfaces to follow), the `deliverable` (what to
  report, how to verify) and the `files`. Subagents answer in a fixed
  form: Result, Details, Verification, Open.
* **Ledger.** After each report it updates the plan (done, failed, new
  subtasks) and replans when the plan no longer fits; a failed subtask is
  retried with another approach or brief, not unchanged.

* Each `agent` call starts a subagent on the chosen endpoint with
  `prompt` as its only input (it does not see the conversation).
  `readonly: true` (default) gives it reading and research tools only;
  `false` gives it all tools, so it can edit and run commands (asking you
  like the master does, unless yolo).
* **File claims.** With `files` (paths or globs, like `src/net/**`) a
  subagent may change only those files, and no other agent, the master
  included, may change them while it runs. An `agent` call whose files
  overlap a running subagent's fails with the name of that subagent, and
  an edit outside a subagent's files is refused with the list of its
  files. The file tools enforce this; `bash` is not checked.
* At most `max_parallel` subagents run at once; 0 (the default) means as
  many as the subagent endpoints have slots, so every slot can work. An
  endpoint serves as many requests at once as its `parallel` setting;
  more wait for a free slot. `wait` reports the free slots per endpoint
  (counted within `max_parallel`), and the master is told to keep every
  slot busy. A subagent started without an endpoint goes to the one with
  the most free slots. The master's own endpoint counts one slot for it.
* A task named for an endpoint without a free slot moves to one that has
  one, and the master is told. Subagents waiting for a place under
  `max_parallel` choose their endpoint when they start; one queued for a
  busy endpoint before its first request moves to an endpoint that frees
  up first. An `orchestra.workers` list that names no configured endpoint
  counts as no list (with a warning).
* A subagent runs its own agent loop until it answers without a tool call;
  that final report is the result of the `agent` call. Subagents cannot
  start subagents or ask you questions.
* `C-g` cancels the master and all its subagents.

Outside the orchestra mode `agent` is a research helper that blocks until
its report is back; it runs on the endpoint with the most free slots, so
in the single mode the other nodes do the searching.

#### Keeping the nodes busy

Every mode spreads its work over the endpoints and their slots. The side
pane lists each endpoint with its slots in use, queued requests and the
share of its slots it kept busy since the start (`n2 3/4+1 62%`): an
endpoint that stays low is idle hardware. Set `parallel` to what the
server really serves at once (llama.cpp `--parallel`, vLLM's batch);
decoding several requests at once costs a GPU little, so the modes use
the slots, not only the nodes.

#### team

![team mode](doc/mode-team.svg)

After the "team solve" workflow of
[memdoor](https://github.com/guregodevo/memdoor/tree/main/examples/workflows/team-solve):
small models do better as a team of narrow roles, each in a fresh
context, sharing their work through files instead of a conversation, with
the verdict left to a test instead of a model. Every message runs one
pipeline. It takes from memdoor's team-solve and from the GVS5H paper it
implements ([arXiv 2608.26480](https://arxiv.org/abs/2608.26480)) what
helps most, and adds parallel candidates so that every node works:

Nothing waits for anything else: from the first minute, every endpoint
works.

1. **At once:** **check** writes `check.sh` (unless `team.test_command`
   is set), a short script that exits 0 only when the task is solved;
   **plan** (read-only) writes the plan (requirements, approaches, how to
   verify); and the first **candidates** solve the task directly, each in
   its own copy of the project.
2. When the plan is ready, the **ideators** (read-only, at the same time,
   one per endpoint: 2 to 4, `team.ideators`) propose approaches: the most
   direct one that is provably correct; one from another family of
   techniques; the simplest one that is clearly correct; the one that
   changes the least. Candidates that start later begin from a proposal.
3. **Candidates** run in lanes: one lane per endpoint slot (up to two per
   endpoint, at most 8; `team.solvers`). Each candidate is a manager loop
   of up to `team.rounds` rounds (default 6):
   * round 1: a worker solves the task (directly, or from a proposal when
     there is one) and writes `notes.md` (what is known, tried, failed);
     the test runs as soon as the check exists;
   * while it fails: a **manager** (fresh, read-only) reads the task, the
     plan, the notes, the diff, the last report and the captured test
     output, and names **one** next task; a fresh worker does it and
     rewrites the notes; the test runs again.

   A check written by a model can be wrong itself. Candidates cannot change
   it, but a manager can report it with its reasons: an agent of its own
   then compares it with the task and corrects it only where it contradicts
   the task (at most twice a run; `check-review-<n>.md`; never with
   `team.test_command`).

   A failing test overrides a manager's "done"; a manager that repeats its
   last task ends the candidate (no progress); a worker cut off at its
   token limit gets its partial work summarized into the notes. **The
   first candidate that passes wins** and stops everything else. A lane
   whose candidate ended starts a new one (up to `team.candidates`,
   default twice the lanes) that reads the earlier candidates' notes.
   Managers also see the notes of the candidates running beside them.
4. The winner's changes are applied to the project (asking, unless yolo).
   With `team.budget` (minutes) the run stops when the budget is spent:
   the candidates' last work is tested, and the one that passes, else the
   one that passed the most tests, is applied.

A test, not a model, picks the winner, so more candidates cost only
compute: best-of-N with verification. Without a test command or a check
(when the check writer fails) the managers decide when a candidate is
done, and the result is marked not verified.

The answer in the conversation starts with the verdict: passed (which
candidate, in which round), FAILED, or not verified. Each run's files stay
in `.nuclear-agent/team/<run>/` in the project: `task.md`, `plan.md`,
`check.sh`, `proposal-a.md` ..., and per candidate `cand-<k>/` with
`worker-<r>.md`, `manager-<r>.md`, `notes.md`, `changes.diff`,
`test-<r>.log`; `<step>.notes` hold what a step ran into (errors, cut-off
answers), which also shows in the conversation. The copies are in
`~/.local/share/nuclear-agent/work/<session>/`.

Roles can be pinned to endpoints in the `team` section (`review` is the
manager, `repair` the workers after round 1); unset roles are spread:
plan on the default endpoint, check on the least busy other one, ideator
*i* on the *(i+1)*-th endpoint, lanes round-robin over all endpoints, a
candidate's manager and workers on its lane's endpoint (so a lane never
needs more than its slot). Each step uses its endpoint's own sampling
settings.

```json
"team": { "ideators": 4, "solvers": 8, "rounds": 6, "candidates": 16,
          "budget": 45, "test_command": "make check" }
```

### Choosing a mode for several endpoints

All four modes use every endpoint you configure, in different ways:

![which mode to choose](doc/modes-choice.svg)

| Mode | How it uses the endpoints | Wins when |
|---|---|---|
| single | one agent on one endpoint; its research helpers (`agent`, `agentic_fetch`) go to the least busy others | the model can do the task alone: it is the fastest by far, and you watch and steer it |
| ensemble | N agents solve the same task at once; a judge (optionally live) compares the answers and diffs and picks or merges | the task has no test, but answers can be compared: design questions, reviews, explanations, risky changes worth a second and third opinion |
| orchestra | a master splits the work and runs subagents on every free slot, each with its own files | the work is wide: many independent parts (modules, files, a migration, research over many sources) that one agent would do one after the other |
| team | a pipeline of fresh agents; many candidates in private copies; a test picks the winner | the task is hard for the model and a test can tell right from wrong: tricky algorithms, specifications full of edge cases, bugs with a reproducer |

What decides it:

* **Can a test judge the result?** Then team turns more hardware into a
  better result, because the test picks among many attempts (best-of-N
  with verification). Without a test, ensemble's judge is the next best
  thing; a model's judgement is weaker than a test.
* **Can the model do it alone?** Then single wins. Every multi-agent mode
  costs time first (a plan, a check, proposals, a judge) and only pays it
  back when a single attempt would fail. In our benchmark on four A40s
  (ten algorithm tasks with hidden tests, a model that solved all ten
  alone), the single agent took 1 to 18 minutes per task (median 2.6),
  while the team took 15 to 40 minutes and missed the time limit on two
  of them. Use single first; switch to team for what it fails.
* **Is the work wide or deep?** Wide work (many parts) parallelizes:
  orchestra. Deep work (one hard part) does not split; team runs many
  tries of the whole task instead.
* **How many slots are there?** Team and orchestra gain the most from
  many slots (`parallel` per endpoint); a single slow endpoint is better
  spent on one agent.

### When files change under an agent

Agents in one directory (orchestra subagents, the main agent and you in
your editor) are told when a file they have read changes. Before each
model call, nuclear-agent checks the files the agent viewed; for every one
that changed since it was last told, a note is added to its conversation
(and shown): "*src/parse.c was changed by task: fix the lexer*", or
"*changed outside the file tools (by a command, the user or another
program)*". It names the agent when the change came from another agent's
file tools. An agent also cannot edit a file that changed since it viewed
it: it must view it again first. Ensemble workers in `copy` mode each have
their own copy and see each other's work only through the judge or the
consolidation rounds.

### Trust and access

At the start nuclear-agent asks whether you trust the directory, before it
reads anything in it (its `AGENTS.md`, `.nuclear-agent.json` and skills
steer the agent): `y` trusts it and everything below it for good (saved in
`~/.config/nuclear-agent/trusted`), `o` only this time, `n` quits. Your home
directory and `/` get an extra warning. Print mode asks on the terminal too;
without one, an untrusted directory is refused unless you pass `--trust`.

The models can read and change files only in the project directory and in
`/tmp` (only your own files and directories there):

* The file tools (`view`, `write`, `edit`, `ls`, `glob`, `grep`, `download`,
  `lsp_*`) check the real path, symbolic links resolved, and tell the model
  why they refuse.
* Shell commands, also background jobs, run in a sandbox made of a user
  and a mount namespace (no root, no extra program): the system
  directories are visible read-only, `/tmp` and the project are writable,
  and nothing else exists, so no home directories, `/root`, `/mnt` or
  `/media`. Your uid stays the same, so files belong to you. Where the
  kernel does not allow these namespaces, every shell command asks first,
  yolo or not.
* The sandbox also hides the control sockets of programs outside it in
  `/run` and `/tmp` (docker, tmux, ssh-agent, the X server, D-Bus:
  `/dev/null` is bound over them); sockets the agent's own commands
  create in `/tmp` during the session stay usable, and so does the
  private test display's. Where the kernel supports it (Landlock, 6.12
  and later) abstract Unix sockets outside the sandbox are blocked too.
  Commands get their own `/dev/pts` instance and run without a
  controlling terminal, so they cannot open `/dev/tty` or inject keys
  into your terminal (TIOCSTI).
* Isolated workers (the ensemble's and the team's private copies) can
  change only their copy: the real project is read-only for them.
* For anything else the model calls `request_access` (it is told to, only
  when you asked for work there). You are always asked, yolo or not: allow
  for the session, allow always (saved in `"access": {"read": [...],
  "write": [...]}` of the global configuration; a project's
  `.nuclear-agent.json` cannot grant access), or deny.
* `--allow-read DIR` and `--allow-write DIR` open more for one run; the
  settings (`F3`, General) edit the allowed and the trusted directories.

Limits: in `/tmp` shell commands can still read other users' files that
are readable for everyone (the file tools refuse them), and MCP and
language servers are not confined: they are programs you configured.

Yolo mode does not change any of this: it stops the questions before
edits and commands, but a directory outside the project still needs your
answer. **Unconfined** drops the confinement instead: no trust question,
no access limits (the file tools can read and change anything you can),
no sandbox for shell commands, and `request_access` grants at once. It
does not switch yolo on: tools still ask unless yolo is on too. It is
meant for an agent that already runs in a sandboxed virtual machine.
Start it with `--unconfined` (`--meta-yolo` is `--unconfined` and
`--yolo` together) or switch it on in the settings (General,
"Unconfined (this run)", with a confirmation); it is never saved. The
top bar shows a pill for each that is on: `UNCONFINED`, `YOLO`, or both.

### Permissions and the filter

Tools that only read run without asking. Everything else asks: allow once
(`y`), always for this session (`a`, for a pattern like `bash:git commit *`
or `edit`), deny (`n`), deny and tell the model why (`e`), or switch to yolo
(`Y`: allows the waiting requests too, except those that always ask, such
as commands that cannot be sandboxed; their dialog offers only `y`, `n`
and `e`). Keys you were typing when a dialog appears go to the input until
you pause (about a second); the dialog says so. `C-x y`, `/yolo`, `Y` or
the settings (General) switch yolo mode for this run; `--yolo` (`-y`)
starts with it. It is never saved and cannot be set in a configuration
file. Yolo covers tools inside the project: access to other directories
still asks (see above, and unconfined for a VM). `allowed_tools` takes the
same patterns permanently (only from the global file or `--config`).

Shell commands that only read (`ls`, `git status`, `grep`, ...) run
without asking. They ask when they could run other programs, for example
`git -c ...`, `rg --pre`, environment assignments like `PATH=...` or
`LESSOPEN=...`, `sort --compress-program` or `env -S`.

`disabled_tools` is the filter: tools (glob patterns, also for MCP tools
like `mcp_github_*`) that are never offered to a model. `C-x t` switches
tools on and off for the session.

## Tools

| tool | |
|---|---|
| `view` | read a file with line numbers (images are shown to the model) |
| `write`, `edit`, `multiedit` | change files; a diff is shown for approval; whitespace-tolerant matching |
| `ls`, `glob`, `grep` | find files and code (ripgrep when installed) |
| `bash` | run commands; the working directory persists; live output; background jobs |
| `job_output`, `job_kill` | background jobs: read new output (optionally only lines matching a regex), list all jobs, stop one |
| `fetch`, `download`, `web_search`, `sourcegraph` | the web |
| `agent`, `agentic_fetch` | subagents (research; in orchestra mode on other endpoints) |
| `todos` | a task list shown in the side pane |
| `question` | ask you something |
| `request_access` | ask you to open a directory outside the project (read, or read and change); always asks, yolo or not |
| `lsp_diagnostics`, `lsp_definition`, `lsp_references`, `lsp_hover`, `lsp_symbols`, `lsp_call_hierarchy`, `lsp_rename`, `lsp_restart` | language servers; diagnostics are also appended after every edit |
| `mcp_<server>_<tool>` | tools of MCP servers (stdio, streamable HTTP, SSE) |

Project instructions are read from `AGENTS.md`, `CLAUDE.md`,
`QWEN.md`, ... in the project and `~/.config/nuclear-agent/AGENTS.md`.

### Skills

A skill is the user's instructions for a particular kind of task, loaded
only when a task needs it: a directory with a `SKILL.md` (and, if it
needs them, scripts or reference files next to it).

```markdown
---
name: release
description: How to make a release of this project: version bump,
  changelog, tarball, tag. Use it when the user asks for a release.
---
# Release

1. Run `make distcheck` ...
```

They are read at the start from `~/.config/nuclear-agent/skills/`,
`~/.claude/skills/`, the project's `.claude/skills/` and
`.nuclear-agent/skills/`, and the directories in `"skills": { "paths":
[...] }` (a later one replaces a skill of the same name; `"skills": false`
turns them off). Every agent's system prompt lists their names and
descriptions only, so a skill costs one line until it is used; the
read-only `skill` tool returns its instructions and the list of its files,
and the model calls it when a task matches the description. Write the
description for that: what the skill is for and when to use it.

`/skills` lists them; `/<name> request` sends the request with the
skill's instructions, without waiting for the model to choose it. A
missing `name` is the directory's, a missing `description` the first line
of the text.

### Web search

Web search is built in; no MCP server is needed. `web_search` tries, in
this order, what is configured:

* a **SearXNG** instance (`"web_search": {"url": "https://..."}`; your own
  or a public one with the JSON format enabled),
* the **Brave Search API** (`"web_search": {"api_key_env": "BRAVE_API_KEY"}`,
  or just `$BRAVE_API_KEY`),
* **DuckDuckGo**, its HTML and then its lite page, without any setup.

DuckDuckGo needs nothing but answers automated queries with a captcha
from time to time; for dependable search configure SearXNG or Brave
(`"provider"` forces one). `fetch` reads a page as Markdown,
`agentic_fetch` lets a subagent search, read several pages and report,
and `sourcegraph` searches public code. A search MCP server can be added
like any other.

## Keys

| keys | |
|---|---|
| `RET` / `M-RET`, `C-j` | send / new line (while a turn runs, `RET` queues the message) |
| `C-a C-e C-b C-f M-b M-f` | move |
| `C-d DEL M-d M-DEL C-k C-u C-w` | delete and kill |
| `C-y M-y`, `C-SPC M-w` | yank, yank-pop, mark, copy region |
| `C-/` `C-_` | undo |
| `C-Left C-Right` | word back / forward |
| `M-p M-n`, `C-Up C-Down` (or up/down at the edges) | input history |
| `TAB` | complete `/commands` and `@paths` |
| `C-g`, `ESC ESC` | cancel the running turn |
| `PgUp PgDn M-< M->` | scroll the conversation |
| `C-t` / `C-o` | fold or unfold all thinking / all tool output |
| `C-x i` | attach an image (pasting or dropping an image path attaches it too) |
| `C-x m` / `C-x e` | mode / endpoint |
| `F3` | settings: endpoints, general, ensemble, orchestra and team mode, MCP and language servers |
| `/skills`, `/<skill> ...` | list the skills, use one for a request |
| `C-x o`, `M-1`..`M-9` | view another agent (in the order of the side pane) |
| `C-x y` | yolo (directories outside the project still ask) |
| `C-x t` | tools on/off (the filter) |
| `C-x s` / `C-x n` | sessions / new session |
| `C-x c` | compact the conversation |
| `C-x j` | background jobs: list, live output, stop (`k`) |
| `C-x &` | move the running command to the background |
| `C-x Q`, `/queued` | the waiting messages: read (`RET`), inject an end-of-run one now (`i`), edit (`e`), delete (`d`) |
| `C-x q` | take the waiting messages back into the input |
| `C-x 1` | side pane |
| `M-PgUp M-PgDn` | scroll the side pane (the mouse wheel over it too) |
| `M-x` | all commands |
| `F1` | help, `F2` mouse on/off, `C-l` redraw, `C-x C-c` or `C-q` quit |

`SIGTERM` or a closed terminal (`SIGHUP`, a dropped SSH connection) ends
nuclear-agent cleanly, also with a dialog open; changes in an open
settings dialog are then not saved.

Mouse: drag selects text into PRIMARY (double click a word, triple click a
line), middle click pastes it into the input, right click copies a whole
message, clicking a tool or thinking header folds it, the wheel scrolls.

Slash commands: `/mode ensemble`, `/model qe`, `/image shot.png`, `/yolo`,
`/new`, `/sessions`, `/compact`, `/tools`, `/agents`, `/jobs`, `/queued`,
`/help`.

### Background jobs

`bash` with `run_in_background` starts a job; a command already running
in the foreground becomes one with `C-x &` (the model gets its output so
far). Running jobs and those that ended in the last two minutes are in
the side pane; `C-x j` lists them all, shows a job's output live and
stops one. When a job ends, the agent that started it is told (exit
code, run time, its last unread lines) before its next request; if that
is the main agent and it is idle, it continues on its own, as after a
message (not after you cancelled it). Jobs end with the program.

## Design notes and references

The modes follow what recent work found to matter:

* **Voting over debate.** Multi-agent debate gains mostly through voting:
  [Debate or Vote](https://arxiv.org/abs/2508.17536) (NeurIPS 2025). Debate
  rounds are therefore off by default.
* **Diverse candidates, then verification.** Parallel attempts that start
  alike fail alike ([DivInit](https://arxiv.org/pdf/2606.17209),
  [Scaling test-time compute for LLM agents](https://arxiv.org/pdf/2506.12928)).
  Execution-based checks and an LLM judge complement each other
  ([R2E-Gym](https://arxiv.org/pdf/2504.07164),
  [CodeMonkeys](https://arxiv.org/abs/2501.14723),
  [Trae Agent](https://arxiv.org/abs/2507.23370)). Judges favour list
  positions ([Judging the Judges](https://arxiv.org/abs/2406.07791)),
  hence the random order.
* **Orchestration.** An orchestrator with parallel workers, explicit
  effort rules and complete briefs
  ([Anthropic's multi-agent research system](https://www.anthropic.com/engineering/multi-agent-research-system));
  a plan and progress ledger with replanning
  ([Magentic-UI](https://arxiv.org/abs/2507.22358)); parallel writers
  conflict, so writes are split along files and interfaces are fixed
  first ([Cognition](https://cognition.ai/blog/dont-build-multi-agents));
  missing verification is a main failure cause
  ([MAST](https://arxiv.org/abs/2503.13657)).
* **Context.** Observation masking as the first step of compaction
  ([The Complexity Trap](https://arxiv.org/abs/2508.21433)), mindful of
  prompt caches ([Context Has a Price](https://arxiv.org/abs/2611.22238)),
  no duplicate reads ([CORVUS](https://arxiv.org/abs/2607.22711)),
  [context engineering](https://www.anthropic.com/engineering/effective-context-engineering-for-ai-agents)
  and [tools written for agents](https://www.anthropic.com/engineering/writing-tools-for-agents).

## Files

* `~/.config/nuclear-agent/config.json`, `./.nuclear-agent.json`
* `~/.config/nuclear-agent/trusted`: the trusted directories
* `~/.local/share/nuclear-agent/sessions/`: saved conversations
* `~/.local/share/nuclear-agent/work/`: the ensemble workers' copies
* `~/.local/share/nuclear-agent/outputs/<pid>/`: command output too long for the context
* `~/.local/state/nuclear-agent/nuclear-agent.log`: the log (`$NA_LOG`)

`NA_THEME=terminal` uses only the terminal's colours; `NA_DEPTH=256` or
`16` limits the colours.

## License

MIT, see [LICENSE](LICENSE).
