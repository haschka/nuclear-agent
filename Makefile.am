# nuclear-agent: a coding agent for the terminal
#
#   ./autogen.sh            (from a git checkout: generates ./configure)
#   ./configure [--prefix=DIR]
#   make && make install

ACLOCAL_AMFLAGS = -I m4

bin_PROGRAMS = nuclear-agent

nuclear_agent_SOURCES = \
	src/access.c src/access.h \
	src/agent.c src/agent.h \
	src/app.c src/app.h \
	src/conf.c src/conf.h \
	src/diff.c src/diff.h \
	src/llm.c src/llm.h \
	src/lsp.c src/lsp.h \
	src/main.c \
	src/mcp.c src/mcp.h \
	src/net.c src/net.h \
	src/orchestra.c \
	src/render.c src/render.h \
	src/session.c \
	src/skills.c src/skills.h \
	src/team.c \
	src/tools.c src/tools.h \
	src/tools_fs.c src/tools_sh.c src/tools_web.c src/tools_display.c \
	src/ui.c src/ui.h \
	src/sandbox.c src/sandbox.h \
	src/util.c src/util.h

nuclear_agent_CPPFLAGS = -DNA_VERSION='"$(PACKAGE_VERSION)"'
nuclear_agent_CFLAGS = -std=gnu11 -Wall -Wextra \
	$(PTHREAD_CFLAGS) $(NCURSES_CFLAGS) $(JSONC_CFLAGS) $(CURL_CFLAGS)
nuclear_agent_LDADD = $(NCURSES_LIBS) $(JSONC_LIBS) $(CURL_LIBS) $(PTHREAD_LIBS)

dist_man_MANS = doc/nuclear-agent.1

dist_doc_DATA = README.md doc/config.example.json \
	doc/mode-single.svg doc/mode-ensemble.svg doc/mode-ensemble-live.svg doc/mode-orchestra.svg \
	doc/mode-team.svg doc/modes-choice.svg \
	doc/screenshots/single.svg doc/screenshots/single-top.svg doc/screenshots/perm.svg \
	doc/screenshots/ensemble-mid.svg doc/screenshots/ensemble-vote.svg doc/screenshots/orchestra-mid.svg \
	doc/screenshots/settings.svg doc/screenshots/settings-ep.svg

EXTRA_DIST = autogen.sh AGENTS.md LICENSE tools/ansi2svg.py .github/workflows/build.yml \
	gentoo/app-misc/nuclear-agent/nuclear-agent-9999.ebuild \
	gentoo/app-misc/nuclear-agent/metadata.xml
