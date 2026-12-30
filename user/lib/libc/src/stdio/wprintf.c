/*
 * wprintf.c - formatted output of wide characters.
 *
 * The narrow formatter writes the numbers; every character of them is ASCII.
 * Strings and characters are done here, because their width and precision
 * count wide characters, and so does what these functions return.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* The output so far, as long as it gets. */
struct text {
	wchar_t *s;
	size_t len, size;
};

static int text_room(struct text *t, size_t more)
{
	size_t size;
	wchar_t *s;

	if (more > INT_MAX - t->len) {
		errno = EOVERFLOW; /* more than can be returned */
		return -1;
	}
	if (t->len + more <= t->size)
		return 0;
	size = (t->len + more) * 2;
	s = realloc(t->s, size * sizeof(*s));
	if (!s)
		return -1;
	t->s = s;
	t->size = size;
	return 0;
}

static int text_fill(struct text *t, wchar_t c, size_t n)
{
	if (text_room(t, n) != 0)
		return -1;
	while (n--)
		t->s[t->len++] = c;
	return 0;
}

/* One conversion specification, taken apart. */
struct spec {
	char flags[8];
	int width;	/* 0: none */
	int precision;	/* -1: none */
	int length;	/* 'H' for hh, 'q' for ll, else the letter, or 0 */
	int conv;
};

static int digits(const wchar_t **f)
{
	int n = 0;

	for (; **f >= L'0' && **f <= L'9'; ++*f)
		if (__builtin_mul_overflow(n, 10, &n) ||
		    __builtin_add_overflow(n, (int)(**f - L'0'), &n))
			return -1;
	return n;
}

/* The n characters at s, or those of the multibyte string str, padded. */
static int put_string(struct text *t, const struct spec *spec,
		      const wchar_t *s, const char *str, size_t max)
{
	size_t start = t->len, n, pad = 0;
	int left = strchr(spec->flags, '-') != NULL;

	if (s) {
		if (text_room(t, max) != 0)
			return -1;
		wmemcpy(t->s + t->len, s, max);
		t->len += max;
	} else {
		mbstate_t state;

		memset(&state, 0, sizeof(state));
		for (n = 0; n < max; n++) {
			wchar_t c;
			size_t used = mbrtowc(&c, str, MB_LEN_MAX, &state);

			if (used == 0)
				break;
			if (used > MB_LEN_MAX) {
				errno = EILSEQ;
				return -1;
			}
			if (text_fill(t, c, 1) != 0)
				return -1;
			str += used;
		}
	}
	n = t->len - start;
	if ((size_t)spec->width > n)
		pad = (size_t)spec->width - n;
	if (text_fill(t, L' ', pad) != 0)
		return -1;
	if (!left && pad) {
		wmemmove(t->s + start + pad, t->s + start, n);
		wmemset(t->s + start, L' ', pad);
	}
	return 0;
}

/* A number, by the narrow formatter.  "length" is the one of the argument. */
#define PUT_NUMBER(t, spec, length, value)                                    \
	do {                                                                  \
		char format[24];                                              \
		char small[64];                                               \
		char *s = small;                                              \
		int n;                                                        \
									      \
		snprintf(format, sizeof(format), "%%%s*%s%s%c",               \
			 (spec)->flags, (spec)->precision < 0 ? "" : ".*",    \
			 length, (spec)->conv);                               \
		n = number(small, sizeof(small), format, spec, value);        \
		if (n >= (int)sizeof(small)) {                                \
			s = malloc((size_t)n + 1);                            \
			if (!s)                                               \
				return -1;                                    \
			number(s, (size_t)n + 1, format, spec, value);        \
		}                                                             \
		if (n < 0 || text_room(t, (size_t)n) != 0) {                  \
			if (s != small)                                       \
				free(s);                                      \
			return -1;                                            \
		}                                                             \
		for (int i = 0; i < n; i++)                                   \
			(t)->s[(t)->len++] = (unsigned char)s[i];             \
		if (s != small)                                               \
			free(s);                                              \
	} while (0)

#define number(s, size, format, spec, value)                                  \
	((spec)->precision < 0 ?                                              \
		 snprintf(s, size, format, (spec)->width, value) :            \
		 snprintf(s, size, format, (spec)->width, (spec)->precision,  \
			  value))

static int put_signed(struct text *t, const struct spec *spec, long long v)
{
	PUT_NUMBER(t, spec, "ll", v);
	return 0;
}

static int put_unsigned(struct text *t, const struct spec *spec,
			unsigned long long v)
{
	PUT_NUMBER(t, spec, "ll", v);
	return 0;
}

static int put_double(struct text *t, const struct spec *spec, double v)
{
	PUT_NUMBER(t, spec, "", v);
	return 0;
}

static int put_long_double(struct text *t, const struct spec *spec,
			   long double v)
{
	PUT_NUMBER(t, spec, "L", v);
	return 0;
}

static int put_pointer(struct text *t, const struct spec *spec, void *v)
{
	PUT_NUMBER(t, spec, "", v);
	return 0;
}

/* Reads the specification behind a '%'.  Returns 0, or -1 for a bad one. */
static int parse(const wchar_t **format, struct spec *spec, va_list *ap)
{
	const wchar_t *f = *format;
	size_t n = 0;

	memset(spec, 0, sizeof(*spec));
	for (; *f && wcschr(L"-+ #0'", *f); f++)
		if (!strchr(spec->flags, (int)*f))
			spec->flags[n++] = (char)*f;
	if (*f == L'*') {
		f++;
		spec->width = va_arg(*ap, int);
		if (spec->width < 0) {
			if (!strchr(spec->flags, '-'))
				spec->flags[n++] = '-';
			spec->width = spec->width == INT_MIN ?
				      INT_MAX : -spec->width;
		}
	} else {
		spec->width = digits(&f);
	}
	spec->precision = -1;
	if (*f == L'.') {
		f++;
		if (*f == L'*') {
			f++;
			spec->precision = va_arg(*ap, int);
			if (spec->precision < 0)
				spec->precision = -1;
		} else {
			spec->precision = digits(&f);
			if (spec->precision < 0)
				spec->width = -1;
		}
	}
	if (spec->width < 0) {
		errno = EOVERFLOW;
		return -1;
	}
	if (*f && wcschr(L"hlLqjzt", *f)) {
		spec->length = (int)*f++;
		if (spec->length == 'h' && *f == L'h') {
			spec->length = 'H';
			f++;
		} else if (spec->length == 'l' && *f == L'l') {
			spec->length = 'q';
			f++;
		}
	}
	/* An upper-case character is the long form of the lower-case one. */
	spec->conv = (int)*f;
	if (spec->conv == 'S' || spec->conv == 'C') {
		spec->conv += 'a' - 'A';
		spec->length = 'l';
	}
	*format = f;
	return 0;
}

static long long signed_arg(int length, va_list *ap)
{
	switch (length) {
	case 'H': return (signed char)va_arg(*ap, int);
	case 'h': return (short)va_arg(*ap, int);
	case 'l': return va_arg(*ap, long);
	case 'L':
	case 'q': return va_arg(*ap, long long);
	case 'j': return va_arg(*ap, intmax_t);
	case 'z': return va_arg(*ap, ssize_t);
	case 't': return va_arg(*ap, ptrdiff_t);
	default:  return va_arg(*ap, int);
	}
}

static unsigned long long unsigned_arg(int length, va_list *ap)
{
	switch (length) {
	case 'H': return (unsigned char)va_arg(*ap, unsigned);
	case 'h': return (unsigned short)va_arg(*ap, unsigned);
	case 'l': return va_arg(*ap, unsigned long);
	case 'L':
	case 'q': return va_arg(*ap, unsigned long long);
	case 'j': return va_arg(*ap, uintmax_t);
	case 'z': return va_arg(*ap, size_t);
	case 't': return (unsigned long long)va_arg(*ap, ptrdiff_t);
	default:  return va_arg(*ap, unsigned);
	}
}

static void store_count(int length, va_list *ap, size_t n)
{
	switch (length) {
	case 'H': *va_arg(*ap, signed char *) = (signed char)n; break;
	case 'h': *va_arg(*ap, short *) = (short)n; break;
	case 'l':
	case 'z':
	case 't': *va_arg(*ap, long *) = (long)n; break;
	case 'L':
	case 'q':
	case 'j': *va_arg(*ap, long long *) = (long long)n; break;
	default:  *va_arg(*ap, int *) = (int)n; break;
	}
}

static int convert(struct text *t, const struct spec *spec, va_list *ap,
		   int error)
{
	size_t max = spec->precision < 0 ? SIZE_MAX : (size_t)spec->precision;

	switch (spec->conv) {
	case '%':
		return text_fill(t, L'%', 1);
	case 'c': {
		wint_t c = spec->length == 'l' ? va_arg(*ap, wint_t) :
			   btowc((unsigned char)va_arg(*ap, int));
		wchar_t wc = (wchar_t)c;

		if (c == WEOF) {
			errno = EILSEQ;
			return -1;
		}
		return put_string(t, spec, &wc, NULL, 1);
	}
	case 's':
		if (spec->length == 'l') {
			const wchar_t *s = va_arg(*ap, const wchar_t *);

			if (!s)
				s = L"(null)";
			return put_string(t, spec, s, NULL, wcsnlen(s, max));
		} else {
			const char *s = va_arg(*ap, const char *);

			return put_string(t, spec, NULL, s ? s : "(null)", max);
		}
	case 'm':
		return put_string(t, spec, NULL, strerror(error), max);
	case 'd': case 'i':
		return put_signed(t, spec, signed_arg(spec->length, ap));
	case 'o': case 'u': case 'x': case 'X':
		return put_unsigned(t, spec, unsigned_arg(spec->length, ap));
	case 'a': case 'e': case 'f': case 'g':
	case 'A': case 'E': case 'F': case 'G':
		if (spec->length == 'L')
			return put_long_double(t, spec, va_arg(*ap, long double));
		return put_double(t, spec, va_arg(*ap, double));
	case 'p':
		return put_pointer(t, spec, va_arg(*ap, void *));
	case 'n':
		store_count(spec->length, ap, t->len);
		return 0;
	default:
		errno = EINVAL;
		return -1;
	}
}

/* The whole output in memory of its own, which the caller frees also after a
 * failure. */
static int format_text(struct text *t, const wchar_t *format, va_list ap_in)
{
	int error = errno;
	int r = 0;
	va_list ap;

	va_copy(ap, ap_in);
	for (; r == 0 && *format; format++) {
		struct spec spec;

		if (*format != L'%') {
			r = text_fill(t, *format, 1);
			continue;
		}
		format++;
		r = parse(&format, &spec, &ap);
		if (r == 0)
			r = convert(t, &spec, &ap, error);
	}
	va_end(ap);
	if (r == 0)
		errno = error;
	return r;
}

int vfwprintf(FILE *stream, const wchar_t *format, va_list ap)
{
	struct text t = { NULL, 0, 0 };
	char *bytes = NULL;
	size_t n = 0;
	int r = -1;

	if (fwide(stream, 1) <= 0)
		return -1;
	if (format_text(&t, format, ap) != 0)
		goto out;
	bytes = malloc(t.len * MB_LEN_MAX + 1);
	if (!bytes)
		goto out;
	for (size_t i = 0; i < t.len; i++) {
		size_t used = wcrtomb(bytes + n, t.s[i], NULL);

		if (used == (size_t)-1)
			goto out;
		n += used;
	}
	if (fwrite(bytes, 1, n, stream) == n)
		r = (int)t.len;
out:
	free(bytes);
	free(t.s);
	return r;
}

int vswprintf(wchar_t *s, size_t n, const wchar_t *format, va_list ap)
{
	struct text t = { NULL, 0, 0 };
	int r = -1;

	if (!s || n == 0)
		return -1;
	if (format_text(&t, format, ap) == 0) {
		size_t fits = t.len < n ? t.len : n - 1;

		if (fits)
			wmemcpy(s, t.s, fits);
		s[fits] = L'\0';
		/* Unlike with snprintf(), text that does not fit is an error:
		 * what it would have needed is not returned. */
		if (fits == t.len)
			r = (int)t.len;
		else
			errno = EOVERFLOW;
	}
	free(t.s);
	return r;
}

int fwprintf(FILE *stream, const wchar_t *format, ...)
{
	va_list ap;
	int r;

	va_start(ap, format);
	r = vfwprintf(stream, format, ap);
	va_end(ap);
	return r;
}

int vwprintf(const wchar_t *format, va_list ap)
{
	return vfwprintf(stdout, format, ap);
}

int wprintf(const wchar_t *format, ...)
{
	va_list ap;
	int r;

	va_start(ap, format);
	r = vfwprintf(stdout, format, ap);
	va_end(ap);
	return r;
}

int swprintf(wchar_t *s, size_t n, const wchar_t *format, ...)
{
	va_list ap;
	int r;

	va_start(ap, format);
	r = vswprintf(s, n, format, ap);
	va_end(ap);
	return r;
}
