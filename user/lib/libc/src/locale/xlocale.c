/*
 * The *_l functions: each takes an explicit locale_t instead of using the
 * calling thread's locale.  There is one locale here (the C locale with UTF-8
 * as its character set), so every one answers as its plain counterpart --
 * which is exactly the guarantee callers want from them: output that does
 * not depend on what setlocale() or uselocale() selected.
 *
 * Also the classification and case tables (__ctype_b_loc and friends) that
 * code compiled against them reads directly.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <ctype.h>
#include <wctype.h>
#include <wchar.h>
#include <string.h>
#include <strings.h>
#include <stdlib.h>
#include <time.h>
#include <langinfo.h>
#include <locale.h>
#include <stdint.h>

/* ---- <ctype.h> ----------------------------------------------------------- */

int isalpha_l(int c, locale_t l) { (void)l; return isalpha(c); }
int isdigit_l(int c, locale_t l) { (void)l; return isdigit(c); }
int isalnum_l(int c, locale_t l) { (void)l; return isalnum(c); }
int isspace_l(int c, locale_t l) { (void)l; return isspace(c); }
int isupper_l(int c, locale_t l) { (void)l; return isupper(c); }
int islower_l(int c, locale_t l) { (void)l; return islower(c); }
int isprint_l(int c, locale_t l) { (void)l; return isprint(c); }
int iscntrl_l(int c, locale_t l) { (void)l; return iscntrl(c); }
int isxdigit_l(int c, locale_t l) { (void)l; return isxdigit(c); }
int ispunct_l(int c, locale_t l) { (void)l; return ispunct(c); }
int isgraph_l(int c, locale_t l) { (void)l; return isgraph(c); }
int isblank_l(int c, locale_t l) { (void)l; return isblank(c); }
int toupper_l(int c, locale_t l) { (void)l; return toupper(c); }
int tolower_l(int c, locale_t l) { (void)l; return tolower(c); }

/* ---- <wctype.h> ---------------------------------------------------------- */

int iswalpha_l(wint_t c, locale_t l) { (void)l; return iswalpha(c); }
int iswdigit_l(wint_t c, locale_t l) { (void)l; return iswdigit(c); }
int iswalnum_l(wint_t c, locale_t l) { (void)l; return iswalnum(c); }
int iswspace_l(wint_t c, locale_t l) { (void)l; return iswspace(c); }
int iswblank_l(wint_t c, locale_t l) { (void)l; return iswblank(c); }
int iswprint_l(wint_t c, locale_t l) { (void)l; return iswprint(c); }
int iswgraph_l(wint_t c, locale_t l) { (void)l; return iswgraph(c); }
int iswpunct_l(wint_t c, locale_t l) { (void)l; return iswpunct(c); }
int iswupper_l(wint_t c, locale_t l) { (void)l; return iswupper(c); }
int iswlower_l(wint_t c, locale_t l) { (void)l; return iswlower(c); }
int iswcntrl_l(wint_t c, locale_t l) { (void)l; return iswcntrl(c); }
int iswxdigit_l(wint_t c, locale_t l) { (void)l; return iswxdigit(c); }
wint_t towupper_l(wint_t c, locale_t l) { (void)l; return towupper(c); }
wint_t towlower_l(wint_t c, locale_t l) { (void)l; return towlower(c); }

wctype_t wctype_l(const char *name, locale_t l)
{
	(void)l;
	return wctype(name);
}

int iswctype_l(wint_t c, wctype_t t, locale_t l)
{
	(void)l;
	return iswctype(c, t);
}

wctrans_t wctrans_l(const char *name, locale_t l)
{
	(void)l;
	return wctrans(name);
}

wint_t towctrans_l(wint_t c, wctrans_t t, locale_t l)
{
	(void)l;
	return towctrans(c, t);
}

/* ---- Strings, numbers, time ---------------------------------------------- */

int strcoll_l(const char *a, const char *b, locale_t l)
{
	(void)l;
	return strcoll(a, b);
}

size_t strxfrm_l(char *d, const char *s, size_t n, locale_t l)
{
	(void)l;
	return strxfrm(d, s, n);
}

char *strerror_l(int e, locale_t l)
{
	(void)l;
	return strerror(e);
}

int strcasecmp_l(const char *a, const char *b, locale_t l)
{
	(void)l;
	return strcasecmp(a, b);
}

int strncasecmp_l(const char *a, const char *b, size_t n, locale_t l)
{
	(void)l;
	return strncasecmp(a, b, n);
}

int wcscoll_l(const wchar_t *a, const wchar_t *b, locale_t l)
{
	(void)l;
	return wcscoll(a, b);
}

size_t wcsxfrm_l(wchar_t *d, const wchar_t *s, size_t n, locale_t l)
{
	(void)l;
	return wcsxfrm(d, s, n);
}

long strtol_l(const char *s, char **end, int base, locale_t l)
{
	(void)l;
	return strtol(s, end, base);
}

unsigned long strtoul_l(const char *s, char **end, int base, locale_t l)
{
	(void)l;
	return strtoul(s, end, base);
}

long long strtoll_l(const char *s, char **end, int base, locale_t l)
{
	(void)l;
	return strtoll(s, end, base);
}

unsigned long long strtoull_l(const char *s, char **end, int base, locale_t l)
{
	(void)l;
	return strtoull(s, end, base);
}

size_t strftime_l(char *s, size_t max, const char *fmt, const struct tm *tm,
		  locale_t l)
{
	(void)l;
	return strftime(s, max, fmt, tm);
}

size_t wcsftime_l(wchar_t *s, size_t n, const wchar_t *fmt,
		  const struct tm *tm, locale_t l)
{
	(void)l;
	return wcsftime(s, n, fmt, tm);
}

char *nl_langinfo_l(nl_item item, locale_t l)
{
	(void)l;
	return nl_langinfo(item);
}

/* ---- The tables ---------------------------------------------------------
 *
 * Indexed from -128 to 255, so that a plain char -- signed here -- and EOF
 * (-1) are valid indices; the pointers handed out point at entry 0.  The C
 * locale classifies only ASCII: everything outside 0..127 is nothing, and
 * case mapping leaves it alone (CASE_REST). */

#define B_UP (_ISupper | _ISalpha | _ISprint | _ISgraph | _ISalnum)
#define B_LO (_ISlower | _ISalpha | _ISprint | _ISgraph | _ISalnum)
#define B_DIG (_ISdigit | _ISxdigit | _ISprint | _ISgraph | _ISalnum)
#define B_PUN (_ISpunct | _ISprint | _ISgraph)
#define O 128 /* offset of entry 0 */

static const unsigned short ctype_b[384] = {
	[O + 0 ... O + 8] = _IScntrl,
	[O + '\t'] = _IScntrl | _ISspace | _ISblank,
	[O + '\n' ... O + '\r'] = _IScntrl | _ISspace,
	[O + 14 ... O + 31] = _IScntrl,
	[O + ' '] = _ISspace | _ISprint | _ISblank,
	[O + '!' ... O + '/'] = B_PUN,
	[O + '0' ... O + '9'] = B_DIG,
	[O + ':' ... O + '@'] = B_PUN,
	[O + 'A' ... O + 'F'] = B_UP | _ISxdigit,
	[O + 'G' ... O + 'Z'] = B_UP,
	[O + '[' ... O + '`'] = B_PUN,
	[O + 'a' ... O + 'f'] = B_LO | _ISxdigit,
	[O + 'g' ... O + 'z'] = B_LO,
	[O + '{' ... O + '~'] = B_PUN,
	[O + 127] = _IScntrl,
};

/* Sixteen consecutive entries for the values b .. b+15, mapped by F. */
#define R16(F, b)                                                         \
	F(b), F(b + 1), F(b + 2), F(b + 3), F(b + 4), F(b + 5), F(b + 6),    \
		F(b + 7), F(b + 8), F(b + 9), F(b + 10), F(b + 11), F(b + 12), \
		F(b + 13), F(b + 14), F(b + 15)
#define R384(F)                                                             \
	R16(F, -128), R16(F, -112), R16(F, -96), R16(F, -80), R16(F, -64),  \
		R16(F, -48), R16(F, -32), R16(F, -16), R16(F, 0), R16(F, 16), \
		R16(F, 32), R16(F, 48), R16(F, 64), R16(F, 80), R16(F, 96),   \
		R16(F, 112), R16(F, 128), R16(F, 144), R16(F, 160),           \
		R16(F, 176), R16(F, 192), R16(F, 208), R16(F, 224),           \
		R16(F, 240)
/* A negative index other than EOF is a byte read through a signed char: it
 * maps to that byte's unsigned value, as the tables of the established C
 * library ABI do, so that the result is the same whichever way the byte was
 * read.  EOF maps to itself. */
#define CASE_REST(x) ((x) < -1 ? (x) + 256 : (x))
#define LOWER_OF(x) ((x) >= 'A' && (x) <= 'Z' ? (x) + 32 : CASE_REST(x))
#define UPPER_OF(x) ((x) >= 'a' && (x) <= 'z' ? (x) - 32 : CASE_REST(x))

static const int ctype_tolower[384] = { R384(LOWER_OF) };
static const int ctype_toupper[384] = { R384(UPPER_OF) };

static const unsigned short *const ctype_b_ptr = ctype_b + O;
static const int *const ctype_tolower_ptr = ctype_tolower + O;
static const int *const ctype_toupper_ptr = ctype_toupper + O;

const unsigned short **__ctype_b_loc(void)
{
	return (const unsigned short **)&ctype_b_ptr;
}

const int **__ctype_tolower_loc(void)
{
	return (const int **)&ctype_tolower_ptr;
}

const int **__ctype_toupper_loc(void)
{
	return (const int **)&ctype_toupper_ptr;
}
