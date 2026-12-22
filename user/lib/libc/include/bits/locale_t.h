/*
 * locale_t, for the headers that declare the *_l functions (<ctype.h>,
 * <wctype.h>, <string.h>, <strings.h>, <stdlib.h>, <time.h>, <wchar.h>,
 * <langinfo.h>) without pulling in all of <locale.h>.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _BITS_LOCALE_T_H
#define _BITS_LOCALE_T_H

struct __locale_struct;
typedef struct __locale_struct *locale_t;

#endif /* _BITS_LOCALE_T_H */
