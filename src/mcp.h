/* mcp.h - Model Context Protocol client: stdio servers (local processes),
 * streamable HTTP and legacy SSE servers (remote)
 *
 * Each configured server is connected on its own thread; when it is up,
 * its tools are registered as "mcp_<server>_<tool>" (origin
 * "mcp:<server>", flag T_MCP). Calling one blocks the agent thread until
 * the answer (or the agent's cancel flag, which sends
 * notifications/cancelled). */
#ifndef NA_MCP_H
#define NA_MCP_H

enum { MCP_OFF = 0, MCP_CONNECTING, MCP_READY, MCP_FAILED };

void mcp_start_all(void);  /* connect every enabled server in CF.mcps */
void mcp_stop_all(void);   /* at exit: end processes, close sessions */
void mcp_restart(const char *name);
/* by slot (the index into CF.mcps, also for slots added since the start):
 * stop it (its tools go away), or (re)connect it from its current
 * configuration; stop before changing a slot's name */
void mcp_server_stop(int i);
void mcp_server_start(int i);

/* status for the UI (thread safe) */
int mcp_count(void);
int mcp_removed(int i);         /* deleted in the settings: not shown */
const char *mcp_name(int i);
int mcp_state(int i);            /* MCP_* */
int mcp_tool_count(int i);
/* last error or NULL; the string stays valid until the next change of
 * that server's state: copy it under the app lock */
const char *mcp_error(int i);
/* calls blocked waiting for "all servers settled" use this */
int mcp_all_settled(void);

#endif
