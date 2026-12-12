#                                               -*- Autoconf -*-
# nuclear-agent: a coding agent for the terminal
#
# ./autogen.sh && ./configure && make && make install

AC_PREREQ([2.69])
AC_INIT([nuclear-agent], [0.1.0], [https://github.com/haschka/nuclear-agent/issues],
        [nuclear-agent], [https://github.com/haschka/nuclear-agent])
AC_CONFIG_SRCDIR([src/main.c])
AC_CONFIG_AUX_DIR([build-aux])
AC_CONFIG_MACRO_DIR([m4])
AM_INIT_AUTOMAKE([1.15 foreign subdir-objects -Wall -Werror dist-xz no-dist-gzip])
AM_SILENT_RULES([yes])

AC_PROG_CC
AS_IF([test "x$ac_cv_prog_cc_c11" = xno],
      [AC_MSG_ERROR([a C11 compiler is needed])])

PKG_PROG_PKG_CONFIG

# POSIX threads
AC_MSG_CHECKING([whether $CC accepts -pthread])
saved_CFLAGS=$CFLAGS
CFLAGS="$CFLAGS -pthread"
AC_LINK_IFELSE([AC_LANG_PROGRAM([[#include <pthread.h>]],
                                [[pthread_t t; pthread_create(&t, 0, 0, 0);]])],
               [AC_MSG_RESULT([yes]); PTHREAD_CFLAGS=-pthread; PTHREAD_LIBS=-pthread],
               [AC_MSG_RESULT([no]); PTHREAD_CFLAGS=; PTHREAD_LIBS=])
CFLAGS=$saved_CFLAGS
AS_IF([test -z "$PTHREAD_LIBS"],
      [AC_SEARCH_LIBS([pthread_create], [pthread], [],
                      [AC_MSG_ERROR([POSIX threads are needed])])])
AC_SUBST([PTHREAD_CFLAGS])
AC_SUBST([PTHREAD_LIBS])

# libraries
PKG_CHECK_MODULES([NCURSES], [ncursesw], [],
                  [AC_MSG_ERROR([ncursesw (ncurses with wide character support) is needed])])
PKG_CHECK_MODULES([JSONC], [json-c], [],
                  [AC_MSG_ERROR([json-c is needed])])
PKG_CHECK_MODULES([CURL], [libcurl], [],
                  [AC_MSG_ERROR([libcurl is needed])])

AC_CHECK_HEADERS([pthread.h poll.h sys/wait.h termios.h], [],
                 [AC_MSG_ERROR([a POSIX system is needed])])

# programs used at run time (optional)
AC_CHECK_PROGS([RG], [rg])
AC_CHECK_PROGS([CLIP], [wl-copy xclip xsel])

AC_CONFIG_FILES([Makefile])
AC_OUTPUT

AC_MSG_NOTICE([
  nuclear-agent $PACKAGE_VERSION
  prefix:    $prefix
  compiler:  $CC $CFLAGS
  ripgrep:   ${RG:-not found (grep uses its own search)}
  selection: ${CLIP:-not found (copying uses OSC 52)}
])
