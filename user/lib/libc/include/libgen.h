/*
 * libgen.h - pathname manipulation for LikeOS
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIBGEN_H
#define _LIBGEN_H

#ifdef __cplusplus
extern "C" {
#endif

/* Returns the directory component of a pathname.
 * NOTE: may modify the input string. */
static __inline char *dirname(char *path)
{
    static char dot[] = ".";
    static char root[] = "/";
    char *end;

    if (!path || !*path)
        return dot;

    end = path + __builtin_strlen(path);
    /* The slashes at the end, the last component, the slashes before it. */
    while (end > path && end[-1] == '/')
        end--;
    while (end > path && end[-1] != '/')
        end--;
    if (end == path)
        return *path == '/' ? root : dot;
    while (end > path && end[-1] == '/')
        end--;
    if (end == path)
        return root;
    *end = '\0';
    return path;
}

/* Returns the filename component of a pathname.
 * NOTE: may modify the input string. */
static __inline char *basename(char *path)
{
    static char dot[] = ".";
    if (!path || !*path)
        return dot;

    /* Remove trailing slashes */
    char *end = path + __builtin_strlen(path) - 1;
    while (end > path && *end == '/')
        *end-- = '\0';

    /* Find last slash */
    char *last_slash = (char *)0;
    char *p;
    for (p = path; *p; p++) {
        if (*p == '/')
            last_slash = p;
    }

    if (last_slash) {
        /* If nothing after the slash, entire path was "/" (or "///") */
        if (*(last_slash + 1) == '\0')
            return last_slash;   /* last_slash still points to '/' */
        return last_slash + 1;
    }
    return path;
}

#ifdef __cplusplus
}
#endif

#endif /* _LIBGEN_H */
