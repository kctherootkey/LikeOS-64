/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _CTYPE_H
#define _CTYPE_H

#ifdef __cplusplus
extern "C" {
#endif

int isalpha(int c);
int isdigit(int c);
int isalnum(int c);
int isspace(int c);
int isupper(int c);
int islower(int c);
int isprint(int c);
int iscntrl(int c);
int isxdigit(int c);
int ispunct(int c);
int isgraph(int c);
int isblank(int c);
int isascii(int c);

int toupper(int c);
int tolower(int c);

/* The same in a given locale.  There is one locale here (the C locale with
 * UTF-8 as its character set), so these answer as the functions above. */
#include <bits/locale_t.h>
int isalpha_l(int c, locale_t loc);
int isdigit_l(int c, locale_t loc);
int isalnum_l(int c, locale_t loc);
int isspace_l(int c, locale_t loc);
int isupper_l(int c, locale_t loc);
int islower_l(int c, locale_t loc);
int isprint_l(int c, locale_t loc);
int iscntrl_l(int c, locale_t loc);
int isxdigit_l(int c, locale_t loc);
int ispunct_l(int c, locale_t loc);
int isgraph_l(int c, locale_t loc);
int isblank_l(int c, locale_t loc);
int toupper_l(int c, locale_t loc);
int tolower_l(int c, locale_t loc);

/* The classification and case tables behind the <ctype.h> functions, for
 * code compiled against them directly: the table is indexed by any value
 * from -128 to 255 (a signed or unsigned char, or EOF). */
enum {
	_ISupper = 0x100,
	_ISlower = 0x200,
	_ISalpha = 0x400,
	_ISdigit = 0x800,
	_ISxdigit = 0x1000,
	_ISspace = 0x2000,
	_ISprint = 0x4000,
	_ISgraph = 0x8000,
	_ISblank = 0x1,
	_IScntrl = 0x2,
	_ISpunct = 0x4,
	_ISalnum = 0x8
};
const unsigned short **__ctype_b_loc(void);
const int **__ctype_tolower_loc(void);
const int **__ctype_toupper_loc(void);

#ifdef __cplusplus
}
#endif

#endif /* _CTYPE_H */
