/*
 * wctype.h - wide character classification and case mapping.
 *
 * The answers come from the Unicode Character Database (see
 * host/gen-unicode-tables.py), so these classify every script, not just ASCII.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _WCTYPE_H
#define _WCTYPE_H

#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque tokens produced by wctype()/wctrans().  Small integers rather than
 * pointers, so that an invalid one is rejected instead of dereferenced. */
typedef unsigned long wctype_t;
typedef long wctrans_t;

int iswalpha(wint_t wc);
int iswdigit(wint_t wc);
int iswalnum(wint_t wc);
int iswspace(wint_t wc);
int iswblank(wint_t wc);
int iswprint(wint_t wc);
int iswgraph(wint_t wc);
int iswpunct(wint_t wc);
int iswupper(wint_t wc);
int iswlower(wint_t wc);
int iswcntrl(wint_t wc);
int iswxdigit(wint_t wc);

wint_t towupper(wint_t wc);
wint_t towlower(wint_t wc);

wctype_t wctype(const char *name);
int iswctype(wint_t wc, wctype_t type);
wctrans_t wctrans(const char *name);
wint_t towctrans(wint_t wc, wctrans_t trans);

/* The same in a given locale; there is one locale here. */
#include <bits/locale_t.h>
int iswalpha_l(wint_t wc, locale_t loc);
int iswdigit_l(wint_t wc, locale_t loc);
int iswalnum_l(wint_t wc, locale_t loc);
int iswspace_l(wint_t wc, locale_t loc);
int iswblank_l(wint_t wc, locale_t loc);
int iswprint_l(wint_t wc, locale_t loc);
int iswgraph_l(wint_t wc, locale_t loc);
int iswpunct_l(wint_t wc, locale_t loc);
int iswupper_l(wint_t wc, locale_t loc);
int iswlower_l(wint_t wc, locale_t loc);
int iswcntrl_l(wint_t wc, locale_t loc);
int iswxdigit_l(wint_t wc, locale_t loc);
wint_t towupper_l(wint_t wc, locale_t loc);
wint_t towlower_l(wint_t wc, locale_t loc);
wctype_t wctype_l(const char *name, locale_t loc);
int iswctype_l(wint_t wc, wctype_t type, locale_t loc);
wctrans_t wctrans_l(const char *name, locale_t loc);
wint_t towctrans_l(wint_t wc, wctrans_t trans, locale_t loc);

#ifdef __cplusplus
}
#endif

#endif /* _WCTYPE_H */
