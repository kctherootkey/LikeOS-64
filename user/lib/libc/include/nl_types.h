/*
 * <nl_types.h> -- message catalogs.
 *
 * catopen() looks a catalog up by name along NLSPATH (absolute names are
 * opened as they are), catgets() returns message `msg' of set `set' from it,
 * or `dflt' when there is no such message, and catclose() releases it.  The
 * catalogs are the binary files gencat writes: a big-endian header with the
 * magic 0xff88ff89, a sorted table of sets, a sorted table of messages and
 * the string pool.  NLSPATH entries are separated by ':' and take %N (the
 * name), %L, %l, %t, %c (the locale, its language, territory and codeset),
 * and %% (a percent sign).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _NL_TYPES_H
#define _NL_TYPES_H

#ifdef __cplusplus
extern "C" {
#endif

#define NL_SETD        1  /* the set number for messages without a set */
#define NL_CAT_LOCALE  1  /* catopen(): take the locale from LC_MESSAGES */

typedef void *nl_catd;
#ifndef __nl_item_defined
#define __nl_item_defined
typedef int nl_item;
#endif

nl_catd catopen(const char *name, int oflag);
char *catgets(nl_catd catd, int set_id, int msg_id, const char *dflt);
int catclose(nl_catd catd);

#ifdef __cplusplus
}
#endif

#endif /* _NL_TYPES_H */
