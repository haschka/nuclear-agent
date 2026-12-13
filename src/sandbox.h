/* sandbox.h - a private view of the file system for the models' shell
 * commands
 *
 * A command runs in its own user and mount namespace (no root needed):
 * the system directories (/usr, /etc, /opt, /var, ...) are visible but
 * read-only, /tmp and the writable directories (the project, granted
 * ones) can be changed, readable directories are read-only, and nothing
 * else exists: home directories, /root, /mnt, /media, other projects. */
#ifndef NA_SANDBOX_H
#define NA_SANDBOX_H

#include "util.h"

typedef struct sandbox sandbox_t;

/* whether sandboxes work here (tested once in a child); *why (static)
 * says why not */
int sandbox_available(const char **why);
/* a sandbox with these absolute directories writable (rw) and readable
 * (ro); NULL when one of rw is "/" (nothing would be confined) */
sandbox_t *sandbox_new(const strlist *rw, const strlist *ro);
void sandbox_free(sandbox_t *sb);
/* enter it, in a freshly forked child before exec (system calls only);
 * 0 ok, else an errno */
int sandbox_enter(const void *sb);

#endif
