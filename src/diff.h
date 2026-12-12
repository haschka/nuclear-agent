/* diff.h - line diffs (Myers) as unified diff text */
#ifndef NA_DIFF_H
#define NA_DIFF_H

/* unified diff from a to b with ctx lines of context, headers
 * "--- label_a" / "+++ label_b", hunks "@@ -l,n +l,n @@". Returns "" (not
 * NULL) when equal. *added / *removed (may be NULL) get the line counts.
 * Very large inputs fall back to a whole-file replacement. */
char *diff_unified(const char *a, const char *b, const char *label_a, const char *label_b,
                   int ctx, int *added, int *removed);

#endif
