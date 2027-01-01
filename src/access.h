/* access.h - where the models may read and write
 *
 * - Trust: at the start the user is asked whether the directory is
 *   trusted (its AGENTS.md, .nuclear-agent.json and skills steer the
 *   agent); the answer can be remembered in ~/.config/nuclear-agent/trusted.
 * - The file tools may read and write only in the project directory and in
 *   /tmp (files and directories owned by the user), plus directories the
 *   user granted: for the session or saved in the global configuration
 *   ("access": {"read": [...], "write": [...]}; never from a project file).
 * - The model asks for more with the request_access tool; the user always
 *   decides, also in yolo mode.
 * - Shell commands run in a sandbox (sandbox.h) with the same directories. */
#ifndef NA_ACCESS_H
#define NA_ACCESS_H

#include "agent.h"
#include "sandbox.h"

/* ask whether dir is trusted (on the terminal, before the configuration
 * of the directory is read); force: trusted for this run (--trust).
 * 1 trusted, 0 the user said no (the program ends) */
int trust_check(const char *dir, int force);
/* the trusted directories (each with everything below it) */
void trust_list(strlist *out);
int trust_save(const strlist *dirs); /* 0 ok */

/* after the configuration is loaded: the project directory */
void access_init(const char *project);
/* may agent a read (write = 0) or change (write = 1) abs? 0 yes, else
 * *why (malloc'd) tells the model what to do */
int access_check(agent_t *a, const char *abs, int write, char **why);
/* a grant for the session (save: also in the global configuration) */
void access_grant(const char *dir, int write, int save);
/* the sandbox for a's shell commands, NULL when none can be made (the
 * caller then asks before every command) */
sandbox_t *access_sandbox(agent_t *a);
/* run a program that a model wrote or chose (check scripts, test commands,
 * git in its directory) in dir, in a sandbox where only dir and /tmp can
 * be changed; like proc_run */
int access_run(const char *dir, const char *const argv[], int timeout_s, size_t max_out, volatile int *cancel,
               proc_result *r);
/* registers the request_access tool */
void access_register_tools(void);

#endif
