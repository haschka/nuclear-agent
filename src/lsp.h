/* lsp.h - Language Server Protocol client and the lsp_* tools
 *
 * Servers are started lazily, when a tool needs one for a file: the
 * configured ones (CF.lsps) and, with CF.lsp_auto, known servers found in
 * PATH (clangd, pylsp / pyright-langserver, rust-analyzer, gopls,
 * typescript-language-server, ...). The root is the nearest directory
 * with a root marker, else the project directory. */
#ifndef NA_LSP_H
#define NA_LSP_H

#include "util.h"

void lsp_init(void);
void lsp_stop_all(void);
/* registers lsp_diagnostics, lsp_definition, lsp_references, lsp_hover,
 * lsp_symbols, lsp_rename, lsp_call_hierarchy, lsp_restart */
void lsp_register_tools(void);
/* a file changed on disk (by a tool): sync it with its server; returns
 * the server's diagnostics for it as text ("" when there are none or no
 * server handles it), waiting at most wait_ms for them (malloc'd) */
char *lsp_file_changed(const char *abs_path, int wait_ms);

/* status for the UI */
int lsp_count(void);
const char *lsp_name(int i);
int lsp_state(int i);            /* 0 off, 1 starting, 2 ready, 3 failed */
int lsp_diag_count(int i);       /* errors + warnings known */

/* the settings pane. The built-in servers (presets) used with lsp_auto: */
int lsp_preset_count(void);
const char *lsp_preset_name(int i);
const char *lsp_preset_command(int i);
const char *lsp_preset_filetypes(int i); /* "c h cpp ..." */
int lsp_preset_find(const char *name);   /* -1 if none */
/* preset i's command (malloc'd), arguments, file types and root markers
 * (appended) */
void lsp_preset(int i, char **command, strlist *args, strlist *exts, strlist *markers);
/* whether a server of that name is in use (configured and enabled, or
 * built-in and found in PATH) */
int lsp_defined(const char *name);
/* the best state (as lsp_state) over the started servers of that name,
 * how many run (*running) and the error of a failed one (*err, malloc'd) */
int lsp_status(const char *name, int *running, char **err);
/* stop the servers of that name (NULL: all); they start again when
 * needed. The number stopped */
int lsp_restart(const char *name);
/* stop the servers that were started for files below dir (a private copy
 * of the project that is done with) */
void lsp_stop_under(const char *dir);
/* CF.lsps or CF.lsp_auto changed: new definitions; running servers stop */
void lsp_reconfigure(void);

#endif
