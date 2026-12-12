/* lsp.h - Language Server Protocol client and the lsp_* tools
 *
 * Servers are started lazily, when a tool needs one for a file: the
 * configured ones (CF.lsps) and, with CF.lsp_auto, known servers found in
 * PATH (clangd, pylsp / pyright-langserver, rust-analyzer, gopls,
 * typescript-language-server, ...). The root is the nearest directory
 * with a root marker, else the project directory. */
#ifndef NA_LSP_H
#define NA_LSP_H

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

#endif
