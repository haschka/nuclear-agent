# AGENTS.md

Guidance for agents working in this repository.

## Project

`nuclear-agent` is a coding agent TUI in C11 (GNU dialect): OpenAI-compatible
chat endpoints, a full coding-agent tool set, MCP and LSP clients, four modes (single,
ensemble with a judge, orchestra with subagents, team). The interface follows the
author's hoopoe / iame / tissbook look and keys.

## Build and test

Autotools: `./autogen.sh && ./configure && make` (ncursesw, json-c, libcurl,
pthreads via pkg-config); new source files go into `Makefile.am`;
`make distcheck` checks the tarball. `make check` runs `tests/unit.c` (edits,
command rules, sandbox, configuration, sessions, rendering) and `tests/modes.py`
(the program against a fake model and MCP server; one scenario:
`tests/modes.py ./nuclear-agent overflow`). A fixed fault gets a check there.
With a real model, verify headless with print mode against a server:

```sh
OPENAI_BASE_URL=http://127.0.0.1:8080/v1 ./nuclear-agent --config /dev/null --trust -p --yolo --no-mcp "..."
```

A sanitizer build: `cc -std=gnu11 -O1 -g -fsanitize=address,undefined -pthread
$(pkg-config --cflags ncursesw json-c libcurl) src/*.c -o na-asan $(pkg-config
--libs ncursesw json-c libcurl)`.

## Architecture

| File | Role |
|---|---|
| `main.c` | options, start-up, print mode (`-p`) |
| `app.c` | the screen: top bar, side pane, conversation, composer, dialogs, keys, mouse, minibuffer, menus, commands |
| `ui.c/h` | curses core: palette (colour slots, never raw pairs), glyphs, drawing helpers, key/mouse/paste decoding, PRIMARY copy/paste |
| `render.c/h` | Markdown, code (syntax colours), diffs and text to styled lines (`rlines_t`) |
| `agent.c/h` | shared state `A` (one recursive mutex: `app_lock`), messages, the agent loop, the request JSON, compaction, permissions |
| `orchestra.c` | modes: `orch_submit`, the ensemble pipeline, subagents (`orch_run_subagent`) |
| `team.c` | the team mode: lanes of candidates in private copies, plan, check, ideators; a ledger of files |
| `llm.c/h` | streaming chat completions, reasoning/think handling, text-form (Qwen) tool call recovery, endpoint probing |
| `tools.c/h` | registry, aliases, filter, helpers (`tool_confirm`, `tool_path`, file tracking), agent/todos/question/vote tools |
| `tools_fs.c` `tools_sh.c` `tools_web.c` | the built-in tools |
| `tools_display.c` | the display tool: a nested X server (Xephyr) for GUI tests; the shell gets its DISPLAY |
| `mcp.c/h`, `lsp.c/h` | MCP client (stdio, streamable HTTP, SSE), LSP client and lsp_* tools |
| `conf.c/h` | configuration files |
| `skills.c/h` | skills |
| `access.c/h` | trust at the start, the file tools' access check, grants, `request_access` |
| `sandbox.c/h` | the shell commands' sandbox (user and mount namespaces, prepared before fork) |
| `session.c` | saved sessions |
| `net.c/h` | libcurl requests and streams, SSE parser |
| `diff.c/h` | Myers line diff |
| `reader/nmd.c` | `nmd`, the Markdown reader: a program of its own that links `render.c`, `ui.c` and `util.c` |
| `util.c/h` | `x*` allocators (abort on OOM, never check NULL), strbuf, strlist, UTF-8, files, paths, JSON helpers, `proc_run` |

### Threads

The UI runs on the main thread; each running agent has its own thread
(blocking HTTP and tools). Shared state is guarded by `app_lock()`; agent
threads call `app_wake()` after changes (a pipe the UI polls). Messages are
never freed while their agent exists (the UI keeps pointers); compaction
archives them (`msg->archived`) instead.

### Invariants

- The prompt prefix must stay byte-stable between requests of an agent
  (prefix caches): the system prompt is built once per agent, the tool list
  is in registry order, history is never rewritten.
- Every tool call in an assistant message gets exactly one tool result,
  also when cancelled.
- Tools resolve paths with `tool_path_access()` (access check; isolated
  ensemble workers map the project into their copy) and call
  `tool_confirm()` before changing anything. Commands the model runs go
  through `access_sandbox()`; programs it wrote that we run (check scripts, a
  test command in a candidate's copy) through `access_run()`.
- Text shown for approval goes through `reveal()`: nothing a terminal would
  swallow may be missing from it.
- Writes to a child's stdin use `fd_write_all()`: a server that does not read
  must not block the agent or the UI.
- A save of the configuration writes only what changed (`merge_entry`): values
  of one file, or of a `$VARIABLE`, never end up in another.
- No default timeouts on model requests: slow engines may be silent for
  minutes while they read a prompt.

## Conventions

- Include guards `NA_<NAME>_H`; `#define _GNU_SOURCE` first in every .c.
- Colours only through slots (`C_*` in ui.h) and `sty()` / `sty_on()`.
- `KMETA` / `CTRL()` as in hoopoe.
- UTF-8 by hand (`u8_*`); screen positions are display columns.
- English comments and messages; no em dashes; no emojis in the UI.
