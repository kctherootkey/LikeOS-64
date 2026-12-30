/*
 * The whole scanf family: fscanf, scanf, sscanf, their v- forms, and the same
 * six for wide characters.
 *
 * ONE engine, four kinds of input: a stream or a string, of bytes or of wide
 * characters.  There used to be two engines -- one for streams and a second,
 * much smaller one in stdio.c for strings -- and they diverged exactly as you
 * would expect: the string one never grew float conversions, so
 * sscanf("1.5", "%g", &f) quietly returned 0 while fscanf did the right thing.
 * X.Org's xkbcomp scans its geometry files with sscanf and reported every
 * coordinate as "Malformed number", which stopped the display server from
 * compiling a keymap.
 *
 * A duplicate implementation of a wide interface always ends up being the
 * weaker one, so every source is just another `struct src', and the format is
 * read through `struct format', which knows how wide its characters are.
 *
 * Conversions: %d %i %u %o %x %X %p, %f %e %g %a and their capitals, %c %s
 * %[...] and with l (or as %C %S) their wide forms, %n and %%, with assignment
 * suppression (*), a maximum field width, and the h/hh/l/ll/L/z/j/t length
 * modifiers.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

enum { LEN_NONE, LEN_HH, LEN_H, LEN_L, LEN_LL, LEN_CAP_L, LEN_Z, LEN_J, LEN_T };

/* How a conversion ended.  Only the lack of input makes scanf return EOF. */
enum { DONE, NO_INPUT, NO_MATCH };

/*
 * One-character pull with one character of pushback, and a running count of
 * how much input has been consumed (which is what %n reports).
 *
 * A single character of look-ahead is all the standard needs: every conversion
 * stops at the first character it cannot use, and that character must be left
 * for the next one.
 *
 * Characters are ints: a byte or a wide character, or EOF, which as an int is
 * what WEOF is, too.
 */
struct src {
	FILE *fp;		/* stream source, or NULL for a string */
	const char *str;	/* string source */
	const wchar_t *wstr;	/* wide string source */
	int wide;		/* characters are wide */
	size_t pos;
	int nread;
};

static int src_get(struct src *s)
{
	int c;

	if (s->fp) {
		c = s->wide ? (int)fgetwc(s->fp) : fgetc(s->fp);
	} else {
		c = s->wide ? (int)s->wstr[s->pos] :
			      (unsigned char)s->str[s->pos];
		if (c == 0)
			c = EOF; /* end of string reads as end of input */
		else
			s->pos++;
	}
	if (c != EOF)
		s->nread++;
	return c;
}

static void src_unget(struct src *s, int c)
{
	if (c == EOF)
		return; /* nothing was consumed, so nothing to put back */
	if (!s->fp)
		s->pos--;
	else if (s->wide)
		ungetwc((wint_t)c, s->fp);
	else
		ungetc(c, s->fp);
	s->nread--;
}

/* The next character of a field that is at most *left characters long. */
static int field_get(struct src *s, int *left)
{
	if (*left == 0)
		return EOF;
	--*left;
	return src_get(s);
}

/* The format: bytes or wide characters. */
struct format {
	const char *str;
	const wchar_t *wstr;
};

static int at(const struct format *f, size_t i)
{
	return f->wstr ? (int)f->wstr[i] : (unsigned char)f->str[i];
}

static int is_space(int wide, int c)
{
	return wide ? iswspace((wint_t)c) : isspace(c);
}

/* Skips white space.  False at the end of the input. */
static int skip_space(struct src *s)
{
	int c;

	do {
		c = src_get(s);
	} while (c != EOF && is_space(s->wide, c));
	src_unget(s, c);
	return c != EOF;
}

static int digit_val(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return INT_MAX;
}

/* Store an integer into the correctly sized target for the length modifier. */
static void store_int(va_list *ap, int length, unsigned long long v)
{
	switch (length) {
	case LEN_HH: *va_arg(*ap, unsigned char *) = (unsigned char)v; break;
	case LEN_H:  *va_arg(*ap, unsigned short *) = (unsigned short)v; break;
	case LEN_L:
	case LEN_Z:
	case LEN_T:  *va_arg(*ap, unsigned long *) = (unsigned long)v; break;
	case LEN_CAP_L:
	case LEN_LL:
	case LEN_J:  *va_arg(*ap, unsigned long long *) = v; break;
	default:     *va_arg(*ap, unsigned int *) = (unsigned int)v; break;
	}
}

/* An integer; base 0 finds it out from the prefix.  One that is out of range
 * becomes the end of the range and sets ERANGE, as strtoll() does. */
static int scan_int(struct src *sp, int left, int base, int is_signed,
		    unsigned long long *value)
{
	unsigned long long v = 0;
	unsigned long long limit;
	int c = field_get(sp, &left);
	int negative = 0, any = 0, overflow = 0;

	if (c == '+' || c == '-') {
		negative = c == '-';
		c = field_get(sp, &left);
	}
	if (c == '0' && (base == 0 || base == 16)) {
		any = 1;
		c = field_get(sp, &left);
		if (c == 'x' || c == 'X') {
			/* Only a prefix so far: digits have to follow. */
			any = 0;
			base = 16;
			c = field_get(sp, &left);
		} else if (base == 0) {
			base = 8;
		}
	}
	if (base == 0)
		base = 10;
	for (; digit_val(c) < base; c = field_get(sp, &left)) {
		any = 1;
		if (__builtin_mul_overflow(v, (unsigned)base, &v) ||
		    __builtin_add_overflow(v, (unsigned)digit_val(c), &v))
			overflow = 1;
	}
	src_unget(sp, c);
	if (!any)
		return NO_MATCH;

	limit = is_signed ? (unsigned long long)LLONG_MAX + (unsigned)negative :
			    ULLONG_MAX;
	if (overflow || v > limit) {
		errno = ERANGE;
		v = limit;
		if (!is_signed)
			negative = 0;
	}
	*value = negative ? 0 - v : v;
	return DONE;
}

/* The text of a floating-point number, of any length. */
struct text {
	char *s;
	size_t len, size;
	char small[128];
};

/* Adds c, which is ASCII, and keeps the text terminated. */
static int text_add(struct text *t, int c)
{
	if (t->len + 1 == t->size) {
		char *s = malloc(t->size * 2);

		if (!s)
			return -1;
		memcpy(s, t->s, t->len);
		if (t->s != t->small)
			free(t->s);
		t->s = s;
		t->size *= 2;
	}
	t->s[t->len++] = (char)c;
	t->s[t->len] = '\0';
	return 0;
}

/* Matches the rest of a word, c being the character that is read; returns
 * the first character behind it, or -2 when the word is another one. */
static int scan_word(struct src *sp, int *left, struct text *t, int c,
		     const char *word)
{
	for (; *word; word++) {
		if ((c | 32) != *word || text_add(t, c) != 0) {
			src_unget(sp, c);
			return -2;
		}
		c = field_get(sp, left);
	}
	return c;
}

/* Reads what strtod() will take: a decimal or hexadecimal number, "inf",
 * "infinity", "nan" or "nan(...)".
 *
 * An exponent without digits ("1e+") is read and does not count, so "1em"
 * leaves "m": programs written for other C libraries expect that. */
static int scan_float(struct src *sp, int left, struct text *t)
{
	int c = field_get(sp, &left);
	int hex = 0, digits = 0, point = 0;

	if (c == '+' || c == '-') {
		if (text_add(t, c) != 0)
			return NO_INPUT;
		c = field_get(sp, &left);
	}

	if (c == 'i' || c == 'I') {
		c = scan_word(sp, &left, t, c, "inf");
		if (c == 'i' || c == 'I')
			c = scan_word(sp, &left, t, c, "inity");
		if (c == -2)
			return NO_MATCH;
		src_unget(sp, c);
		return DONE;
	}
	if (c == 'n' || c == 'N') {
		c = scan_word(sp, &left, t, c, "nan");
		if (c == -2)
			return NO_MATCH;
		if (c == '(') {
			do {
				if (text_add(t, c) != 0)
					return NO_INPUT;
				c = field_get(sp, &left);
			} while (c < 0x80 && (isalnum(c) || c == '_'));
			if (c != ')') {
				src_unget(sp, c);
				return NO_MATCH;
			}
			return text_add(t, c) != 0 ? NO_INPUT : DONE;
		}
		src_unget(sp, c);
		return DONE;
	}

	if (c == '0') {
		digits = 1;
		if (text_add(t, c) != 0)
			return NO_INPUT;
		c = field_get(sp, &left);
		if (c == 'x' || c == 'X') {
			hex = 1;
			digits = 0;
			if (text_add(t, c) != 0)
				return NO_INPUT;
			c = field_get(sp, &left);
		}
	}
	for (;; c = field_get(sp, &left)) {
		if (digit_val(c) < (hex ? 16 : 10))
			digits = 1;
		else if (c == '.' && !point)
			point = 1;
		else
			break;
		if (text_add(t, c) != 0)
			return NO_INPUT;
	}
	if (!digits) {
		src_unget(sp, c);
		return NO_MATCH;
	}
	if (hex ? c == 'p' || c == 'P' : c == 'e' || c == 'E') {
		if (text_add(t, c) != 0)
			return NO_INPUT;
		c = field_get(sp, &left);
		if (c == '+' || c == '-') {
			if (text_add(t, c) != 0)
				return NO_INPUT;
			c = field_get(sp, &left);
		}
		for (; c >= '0' && c <= '9'; c = field_get(sp, &left))
			if (text_add(t, c) != 0)
				return NO_INPUT;
	}
	src_unget(sp, c);
	return DONE;
}

/* Where %c, %s and %[ put what they read: one of the two, or neither when the
 * assignment is suppressed. */
struct sink {
	char *str;
	wchar_t *wstr;
	int wide;	/* the target is wide */
	mbstate_t state;
};

/* Adds a character.  Returns 1, or 0 if it was a byte that needs others to
 * become a wide character, or -1 (EILSEQ) if it is none. */
static int sink_add(struct sink *out, const struct src *sp, int c)
{
	if (sp->wide && !out->wide) {
		char bytes[MB_LEN_MAX];
		size_t n = wcrtomb(bytes, (wchar_t)c, NULL);

		if (n == (size_t)-1)
			return -1;
		if (out->str) {
			memcpy(out->str, bytes, n);
			out->str += n;
		}
	} else if (!sp->wide && out->wide) {
		char byte = (char)c;
		wchar_t wc = 0;
		size_t n = mbrtowc(&wc, &byte, 1, &out->state);

		if (n == (size_t)-1)
			return -1;
		if (n == (size_t)-2)
			return 0;
		if (out->wstr)
			*out->wstr++ = wc;
	} else if (out->wide) {
		if (out->wstr)
			*out->wstr++ = (wchar_t)c;
	} else {
		if (out->str)
			*out->str++ = (char)c;
	}
	return 1;
}

/* The characters between "[" or "[^" and "]". */
struct set {
	const struct format *f;
	size_t from, to;
	int negate;
	unsigned char low[256];
};

/* Looks c up in the format itself. */
static int set_find(const struct set *set, int c)
{
	for (size_t i = set->from; i < set->to; i++) {
		int first = at(set->f, i);

		if (i + 2 < set->to && at(set->f, i + 1) == '-' &&
		    first <= at(set->f, i + 2)) {
			i += 2;
			if (c >= first && c <= at(set->f, i))
				return 1;
		} else if (c == first) {
			return 1;
		}
	}
	return 0;
}

/* The set at f, whose "[" is at i.  Returns where its "]" is, 0 without one. */
static size_t set_parse(struct set *set, const struct format *f, size_t i)
{
	set->f = f;
	set->negate = at(f, ++i) == '^';
	if (set->negate)
		i++;
	set->from = i;
	if (at(f, i) == ']') /* the first one is a member */
		i++;
	while (at(f, i) && at(f, i) != ']')
		i++;
	if (!at(f, i))
		return 0;
	set->to = i;
	for (int c = 0; c < 256; c++)
		set->low[c] = (unsigned char)set_find(set, c);
	return i;
}

static int set_has(const struct set *set, int c)
{
	return (c < 256 ? set->low[c] : set_find(set, c)) != set->negate;
}

/* %s without a set, or %[ with one. */
static int scan_string(struct src *sp, int left, const struct set *set,
		       struct sink *out)
{
	int c = field_get(sp, &left);
	int any = 0;

	if (c == EOF)
		return NO_INPUT;
	for (; c != EOF; c = field_get(sp, &left)) {
		if (set ? !set_has(set, c) : is_space(sp->wide, c)) {
			src_unget(sp, c);
			break;
		}
		any = 1;
		switch (sink_add(out, sp, c)) {
		case -1:
			return NO_INPUT;
		case 0:
			left++; /* the width counts whole characters */
			break;
		}
	}
	if (!any)
		return NO_MATCH;
	if (!mbsinit(&out->state)) {
		errno = EILSEQ; /* it ended inside of a character */
		return NO_INPUT;
	}
	if (out->str)
		*out->str = '\0';
	if (out->wstr)
		*out->wstr = L'\0';
	return DONE;
}

/* %c: exactly count characters, white space among them, no terminator. */
static int scan_chars(struct src *sp, int count, struct sink *out)
{
	int any = 0;

	while (count > 0) {
		int c = src_get(sp);
		int added;

		if (c == EOF)
			return any ? NO_MATCH : NO_INPUT;
		any = 1;
		added = sink_add(out, sp, c);
		if (added < 0)
			return NO_INPUT;
		count -= added;
	}
	return DONE;
}

static int scan_engine(struct src *sp, struct format *f, va_list ap_in)
{
	int matched = 0;
	int result = DONE;
	size_t i;
	int c;
	va_list ap;

	va_copy(ap, ap_in);
	for (i = 0; at(f, i); i++) {
		int suppress = 0, width = 0, length = LEN_NONE;
		int conv, left;

		if (is_space(f->wstr != NULL, at(f, i))) {
			/* A whitespace directive matches any run of it. */
			skip_space(sp);
			continue;
		}
		if (at(f, i) != '%') {
			c = src_get(sp);
			if (c != at(f, i)) {
				src_unget(sp, c);
				result = c == EOF ? NO_INPUT : NO_MATCH;
				break;
			}
			continue;
		}

		/* --- a conversion specification --- */
		i++;
		if (at(f, i) == '*') {
			suppress = 1;
			i++;
		}
		for (; at(f, i) >= '0' && at(f, i) <= '9'; i++)
			if (__builtin_mul_overflow(width, 10, &width) ||
			    __builtin_add_overflow(width, at(f, i) - '0',
						   &width))
				width = INT_MAX / 10;
		left = width ? width : INT_MAX;

		switch (at(f, i)) {
		case 'h':
			length = LEN_H; i++;
			if (at(f, i) == 'h') { length = LEN_HH; i++; }
			break;
		case 'l':
			length = LEN_L; i++;
			if (at(f, i) == 'l') { length = LEN_LL; i++; }
			break;
		case 'L': length = LEN_CAP_L; i++; break;
		case 'j': length = LEN_J; i++; break;
		case 'z': length = LEN_Z; i++; break;
		case 't': length = LEN_T; i++; break;
		default: break;
		}

		conv = at(f, i);
		if (conv == 'S' || conv == 'C') {
			conv = conv == 'S' ? 's' : 'c';
			length = LEN_L;
		}

		/* All but %c, %[ and %n skip white space first. */
		if (conv > 0 && conv < 0x80 &&
		    strchr("%diuoxXpaefgAEFGs", conv) && !skip_space(sp)) {
			result = NO_INPUT;
			break;
		}

		switch (conv) {
		case '%':
			c = src_get(sp);
			if (c != '%') {
				src_unget(sp, c);
				result = NO_MATCH;
			}
			break;
		case 'd': case 'i': case 'u': case 'o': case 'x': case 'X':
		case 'p': {
			int base = conv == 'i' ? 0 : conv == 'o' ? 8 :
				   conv == 'd' || conv == 'u' ? 10 : 16;
			unsigned long long v;

			result = scan_int(sp, left, base,
					  conv == 'd' || conv == 'i', &v);
			if (result != DONE || suppress)
				break;
			if (conv == 'p')
				*va_arg(ap, void **) = (void *)(unsigned long)v;
			else
				store_int(&ap, length, v);
			matched++;
			break;
		}
		case 'a': case 'e': case 'f': case 'g':
		case 'A': case 'E': case 'F': case 'G': {
			struct text t;

			t.s = t.small;
			t.len = 0;
			t.size = sizeof(t.small);
			result = scan_float(sp, left, &t);
			if (result == DONE && !suppress) {
				if (length == LEN_L)
					*va_arg(ap, double *) = strtod(t.s, NULL);
				else if (length == LEN_CAP_L)
					*va_arg(ap, long double *) = strtold(t.s, NULL);
				else
					*va_arg(ap, float *) = strtof(t.s, NULL);
				matched++;
			}
			if (t.s != t.small)
				free(t.s);
			break;
		}
		case 'c': case 's': case '[': {
			struct sink out;
			struct set set;

			memset(&out, 0, sizeof(out));
			out.wide = length == LEN_L;
			if (conv == '[') {
				i = set_parse(&set, f, i);
				if (i == 0) {
					result = NO_MATCH;
					break;
				}
			}
			if (!suppress && out.wide)
				out.wstr = va_arg(ap, wchar_t *);
			else if (!suppress)
				out.str = va_arg(ap, char *);
			if (conv == 'c')
				result = scan_chars(sp, width ? width : 1, &out);
			else
				result = scan_string(sp, left,
						     conv == '[' ? &set : NULL,
						     &out);
			if (result == DONE && !suppress)
				matched++;
			break;
		}
		case 'n':
			if (!suppress)
				store_int(&ap, length,
					  (unsigned long long)sp->nread);
			break;
		default:
			/* An unknown conversion: stop. */
			result = NO_MATCH;
			break;
		}
		if (result != DONE)
			break;
	}
	va_end(ap);
	return result == NO_INPUT && matched == 0 ? EOF : matched;
}

/* ------------------------------------------------------------------ */
/* Entry points: the same engine over different sources.               */
/* ------------------------------------------------------------------ */

int vfscanf(FILE *stream, const char *format, va_list ap)
{
	struct src s = { .fp = stream };
	struct format f = { .str = format };

	return scan_engine(&s, &f, ap);
}

int vsscanf(const char *str, const char *format, va_list ap)
{
	struct src s = { .str = str };
	struct format f = { .str = format };

	if (!str)
		return EOF;
	return scan_engine(&s, &f, ap);
}

int vfwscanf(FILE *stream, const wchar_t *format, va_list ap)
{
	struct src s = { .fp = stream, .wide = 1 };
	struct format f = { .wstr = format };

	return scan_engine(&s, &f, ap);
}

int vswscanf(const wchar_t *str, const wchar_t *format, va_list ap)
{
	struct src s = { .wstr = str, .wide = 1 };
	struct format f = { .wstr = format };

	return scan_engine(&s, &f, ap);
}

int fscanf(FILE *stream, const char *format, ...)
{
	va_list ap;
	va_start(ap, format);
	int r = vfscanf(stream, format, ap);
	va_end(ap);
	return r;
}

int scanf(const char *format, ...)
{
	va_list ap;
	va_start(ap, format);
	int r = vfscanf(stdin, format, ap);
	va_end(ap);
	return r;
}

int vscanf(const char *format, va_list ap)
{
	return vfscanf(stdin, format, ap);
}

int sscanf(const char *str, const char *format, ...)
{
	va_list ap;
	va_start(ap, format);
	int r = vsscanf(str, format, ap);
	va_end(ap);
	return r;
}

int fwscanf(FILE *stream, const wchar_t *format, ...)
{
	va_list ap;
	va_start(ap, format);
	int r = vfwscanf(stream, format, ap);
	va_end(ap);
	return r;
}

int wscanf(const wchar_t *format, ...)
{
	va_list ap;
	va_start(ap, format);
	int r = vfwscanf(stdin, format, ap);
	va_end(ap);
	return r;
}

int vwscanf(const wchar_t *format, va_list ap)
{
	return vfwscanf(stdin, format, ap);
}

int swscanf(const wchar_t *str, const wchar_t *format, ...)
{
	va_list ap;
	va_start(ap, format);
	int r = vswscanf(str, format, ap);
	va_end(ap);
	return r;
}
