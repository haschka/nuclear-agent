# Copyright 2026 Gentoo Authors
# Distributed under the terms of the GNU General Public License v2

EAPI=8

inherit autotools git-r3 optfeature

DESCRIPTION="A coding agent for the terminal for OpenAI-compatible endpoints"
HOMEPAGE="https://github.com/haschka/nuclear-agent"
EGIT_REPO_URI="https://github.com/haschka/nuclear-agent.git"

LICENSE="MIT"
SLOT="0"
KEYWORDS=""

DEPEND="
	dev-libs/json-c:=
	net-misc/curl
	sys-libs/ncurses:=
"
RDEPEND="${DEPEND}"
BDEPEND="virtual/pkgconfig"

src_prepare() {
	default
	eautoreconf
}

src_install() {
	default
	# the README, the example configuration and the mode diagrams are in
	# /usr/share/doc/${PF} already (make install); keep them uncompressed
	docompress -x /usr/share/doc/${PF}
}

pkg_postinst() {
	optfeature "fast code search (grep tool)" sys-apps/ripgrep
	optfeature "copying into the X11 PRIMARY selection" x11-misc/xclip x11-misc/xsel
	optfeature "copying into the Wayland primary selection" gui-apps/wl-clipboard
	optfeature "C and C++ language server" llvm-core/clang
	optfeature "MCP servers started with npx" net-libs/nodejs
	optfeature "a test display for GUI programs in a window (display tool)" "x11-base/xorg-server[xephyr]"
	optfeature "a headless test display for GUI programs (display tool)" "x11-base/xorg-server[xvfb]"
	optfeature "screenshots of the test display" "media-gfx/imagemagick[X]"
	optfeature "driving GUI programs on the test display" x11-misc/xdotool
	elog "nmd(1) is the agent's Markdown renderer as a reader for the terminal."
	elog "Run 'nuclear-agent --init' to write an example configuration to"
	elog "~/.config/nuclear-agent/config.json, see nuclear-agent(1)."
}
