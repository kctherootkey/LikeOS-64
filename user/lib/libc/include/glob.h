/*
 * glob.h - pathname pattern matching for LikeOS
 *
 * Wildcards (*, ?, [...]) in any component of the pattern; the names found
 * are sorted unless GLOB_NOSORT.  A directory that cannot be read is
 * reported to errfunc and skipped (a missing one is no match), unless
 * errfunc returns non-zero or GLOB_ERR is given: then the call stops with
 * GLOB_ABORTED.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _GLOB_H
#define _GLOB_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    size_t   gl_pathc;   /* Count of paths matched so far */
    char   **gl_pathv;   /* List of matched pathnames */
    size_t   gl_offs;    /* Slots to reserve in gl_pathv */
} glob_t;

/* Flags */
#define GLOB_ERR        (1 << 0)
#define GLOB_MARK       (1 << 1)
#define GLOB_NOSORT     (1 << 2)
#define GLOB_DOOFFS     (1 << 3)
#define GLOB_NOCHECK    (1 << 4)
#define GLOB_APPEND     (1 << 5)
#define GLOB_NOESCAPE   (1 << 6)
#define GLOB_PERIOD     (1 << 7)
/* Only directories match (the last component; the others always are). */
#define GLOB_ONLYDIR     (1 << 13)
/* A leading ~ or ~user names the home directory: $HOME (or, without it,
 * the caller's password entry) for ~, the user's password entry for ~user.
 * An unknown user leaves the pattern as it is with GLOB_TILDE, and makes
 * the call GLOB_NOMATCH with GLOB_TILDE_CHECK. */
#define GLOB_TILDE       (1 << 12)
#define GLOB_TILDE_CHECK (1 << 14)

/* Error returns */
#define GLOB_NOSPACE    1
#define GLOB_ABORTED    2
#define GLOB_NOMATCH    3

int glob(const char *pattern, int flags,
         int (*errfunc)(const char *epath, int eerrno),
         glob_t *pglob);
void globfree(glob_t *pglob);

#ifdef __cplusplus
}
#endif

#endif /* _GLOB_H */
