#!/bin/sh
# modes.py with the built program, for "make check"; 77: skipped
command -v python3 >/dev/null 2>&1 || exit 77
# the tests write beside the program, not in /tmp, which is open to every command
exec python3 "${srcdir:-.}/tests/modes.py" ./nuclear-agent
