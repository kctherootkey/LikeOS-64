/* The C library's scanf family against the build machine's, for bytes and for
 * wide characters, from strings and from streams: what is returned, what is
 * stored, errno where it matters, and what is left in the stream.
 *
 * Chosen texts and formats first, then random ones.  Where the two differ on
 * purpose, the C library's own answer is checked (see main()).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <dlfcn.h>
#include <errno.h>
#include <locale.h>
#include <string.h>

#include "rename.h"

#define ARGS 4
#define ROOM 512

struct result {
	int ret;
	int ilseq;
	char left[64];			/* the rest of the stream */
	_Alignas(16) char arg[ARGS][ROOM];
};

static int bad;
static const char *dir;

/* The build machine's sscanf() and fscanf() from its library itself: the
 * sanitizer's, which come before them, stop at formats they do not know. */
static int (*their_sscanf)(const char *, const char *, ...);
static int (*their_fscanf)(FILE *, const char *, ...);

static int find_theirs(void)
{
	void *libc = dlopen("libc.so.6", RTLD_LAZY);

	if (!libc)
		return 0;
	*(void **)&their_sscanf = dlsym(libc, "__isoc99_sscanf");
	*(void **)&their_fscanf = dlsym(libc, "__isoc99_fscanf");
	return their_sscanf && their_fscanf;
}

static void start(struct result *r)
{
	memset(r, 0, sizeof(*r));
	memset(r->arg, 0x5a, sizeof(r->arg));
	errno = 0;
}

#define OUT(r) (r)->arg[0], (r)->arg[1], (r)->arg[2], (r)->arg[3]

static void rest(struct result *r, FILE *f, int wide)
{
	size_t n = 0;

	int broken = errno == EILSEQ;

	r->ilseq = broken && r->ret == EOF;
	/* After an error the position inside of the bad character is open. */
	while (!broken && n < sizeof(r->left) - 4) {
		if (wide) {
			wint_t c = fgetwc(f);

			if (c == WEOF)
				break;
			memcpy(r->left + n, &c, 4);
			n += 4;
		} else {
			int c = fgetc(f);

			if (c == EOF)
				break;
			r->left[n++] = (char)c;
		}
	}
	fclose(f);
}

static void compare(const char *what, const char *text, const char *format,
		    const struct result *a, const struct result *b)
{
	if (!memcmp(a, b, sizeof(*a)))
		return;
	printf("FAIL %s \"%s\", \"%s\": %d, expected %d", what, text, format,
	       a->ret, b->ret);
	if (memcmp(a->left, b->left, sizeof(a->left)))
		printf("; left \"%s\", expected \"%s\"", a->left, b->left);
	if (a->ilseq != b->ilseq)
		printf("; EILSEQ %d, expected %d", a->ilseq, b->ilseq);
	for (int i = 0; i < ARGS; i++) {
		if (!memcmp(a->arg[i], b->arg[i], ROOM))
			continue;
		printf("\n  argument %d:", i + 1);
		for (int k = 0; k < 12; k++)
			printf(" %02x", (unsigned char)a->arg[i][k]);
		printf("\n  expected  :");
		for (int k = 0; k < 12; k++)
			printf(" %02x", (unsigned char)b->arg[i][k]);
	}
	putchar('\n');
	bad++;
}

static void widen(const char *s, wchar_t **out)
{
	size_t n = strlen(s) + 1;

	*out = malloc(n * sizeof(wchar_t));
	if (mbstowcs(*out, s, n) == (size_t)-1) {
		free(*out);
		*out = NULL;
	}
}

static FILE *stream(const char *text)
{
	/* Not over memory: the wide functions refuse such a stream. */
	static char path[512];
	FILE *f;

	if (!path[0])
		snprintf(path, sizeof(path), "%s/scanf.txt", dir);
	f = fopen(path, "w+");
	if (!f) {
		perror(path);
		exit(1);
	}
	fputs(text, f);
	fclose(f);
	return fopen(path, "r");
}

static void check(const char *text, const char *format, int files)
{
	static struct result a, b;
	/* On the heap, so that reading past the end is noticed. */
	char *s = strdup(text), *f = strdup(format);
	wchar_t *ws, *wf;
	FILE *fp;

	widen(text, &ws);
	widen(format, &wf);

	start(&a);
	a.ret = lk_sscanf(s, f, OUT(&a));
	a.ilseq = errno == EILSEQ;
	start(&b);
	b.ret = their_sscanf(s, f, OUT(&b));
	b.ilseq = errno == EILSEQ;
	compare("sscanf", text, format, &a, &b);

	if (ws && wf) {
		start(&a);
		a.ret = lk_swscanf(ws, wf, OUT(&a));
		a.ilseq = errno == EILSEQ;
		start(&b);
		b.ret = swscanf(ws, wf, OUT(&b));
		b.ilseq = errno == EILSEQ;
		compare("swscanf", text, format, &a, &b);
	}
	if (files) {
		start(&a);
		fp = stream(text);
		a.ret = lk_fscanf(fp, f, OUT(&a));
		rest(&a, fp, 0);
		start(&b);
		fp = stream(text);
		b.ret = their_fscanf(fp, f, OUT(&b));
		rest(&b, fp, 0);
		compare("fscanf", text, format, &a, &b);
	}
	if (files && wf) {
		start(&a);
		fp = stream(text);
		a.ret = lk_fwscanf(fp, wf, OUT(&a));
		rest(&a, fp, 1);
		start(&b);
		fp = stream(text);
		b.ret = fwscanf(fp, wf, OUT(&b));
		rest(&b, fp, 1);
		compare("fwscanf", text, format, &a, &b);
	}
	free(s);
	free(f);
	free(ws);
	free(wf);
}

static void expect(int ok, const char *what)
{
	if (!ok) {
		printf("FAIL %s\n", what);
		bad++;
	}
}

static const char *const inputs[] = {
	"", " ", "\n\t ", "7", "-7", "+7", "-", "+", "+-7", " 42 43", "42abc",
	"abc", "0", "00", "010", "0x1F", "0x1fg", "-0x10", "x", "1.5", "-1.5e3",
	".5", "5.", ".", "-.", "1e5x", "1e", "1e+", "1em", "100ergs", "1.2.3",
	"0x1.8p3", "0x.8", "0x1p-2z", "inf", "-INFINITY", "infi", "in", "nan",
	"na", "NaN x", "a", "ab", "abc def", "abc,def", "a-b", "]x", "^a", "%5",
	" % 5", "100%", "12:34:56", "2147483648", "-2147483649", "4294967296",
	"9223372036854775807", "9223372036854775808", "-9223372036854775809",
	"18446744073709551615", "18446744073709551616", "999999999999999999999",
	"-999999999999999999999", "300", "70000",
	"0000000000000000000000000000000000000000000000000000000000000000000000"
	"0000000000000000000000000000000000000000000000000000000000000000001.5",
	"\xc3\xbc", "Gr\xc3\xbc\xc3\x9f" "e x", "\xe2\x82\xac 5",
	"\xf0\x9f\x98\x80z", "a\xe2\x80\x83" "b", "5\xc3\xbc", "\xff", "a\xff",
	"a\xc3", "\xc3\xbc\xe2\x82\xac\xf0\x9f\x98\x80 end",
};

static const char *const formats[] = {
	"", " ", "%d", "%i", "%u", "%o", "%x", "%X", "%hhd", "%hd", "%ld",
	"%lld", "%jd", "%zu", "%td", "%hhu", "%hu", "%lu", "%llu", "%llx",
	"%1d", "%2d", "%3i", "%2x", "%3x", "%*d", "%*d%d", "%d%d", "%d %d",
	"%d%n", "%n", "%n%d", " %n", "%d%hhn", "%d%ln", "%d,%d", "%d:%d:%d%n",
	"%f", "%lf", "%Lf", "%e", "%G", "%a", "%lE", "%LA", "%lF", "%2f", "%3lf",
	"%4lf%s", "%lf%s", "%*f%s", "%s", "%5s", "%2s%s", "%*s%s", "%s%n",
	"%1s", "%c", "%c%c", "%*c%c", "%*c%s", "%c%n", " %c", "%[a-z]",
	"%[^,]", "%[^,],%s", "%[]x]", "%[^]x]", "%[a-]%s", "%[-a]", "%[z-a]",
	"%3[a-c]%n", "%*[a-c]%s", "%[0-9]%[a-z]", "%[abc", "%%", "%%%d",
	"%d%%", "%d%%%n", "abc", "a%c", "ab %s", "x%d", "%", "%5",
	"%ls", "%2ls", "%2ls%s", "%ls%n", "%S", "%lc", "%lc%lc", "%*lc%s",
	"%C", "%l[a-z]", "%l[^ ]", "%3l[^ ]%n", "%l[^,]",
	"%[\xc3\xa0-\xc3\xbf]", "%l[\xc3\xa0-\xc3\xbf]", "%[^\xc3\xbc]",
	"\xc3\xbc%n", "Gr\xc3\xbc%s", "%0d", "%d %s %lf", "%s %s",
};

#define COUNT(a) (sizeof(a) / sizeof(*(a)))

/* The build machine takes "0x" without a digit behind it for a zero.  A field
 * width can cut the digit off. */
static int bare_prefix(const char *s, const char *format)
{
	int width = strpbrk(format, "12345") != NULL;

	for (; (s = strchr(s, '0')) != NULL; s++)
		if ((s[1] | 32) == 'x' &&
		    (width || !s[2] || !strchr("0123456789abcdefABCDEF", s[2])))
			return 1;
	return 0;
}

/* Two mistakes of the build machine: a word that turns out not to be "nan",
 * "inf" or "infinity" loses the character that shows it, and what is left of a
 * character after a conversion that took a part of it is taken for one. */
static int mistaken(const char *s, const char *format)
{
	const char *next = strchr(format, '%');

	if (strstr(s, "infi"))
		return 1;
	next = next ? strchr(next + 1, '%') : NULL;
	if (!next)
		return 0;
	if (strpbrk(s, "in") && strpbrk(next, "aAeEfFgG"))
		return 1;
	for (; *s; s++)
		if (*s & 0x80)
			return strchr(next, 'l') || strpbrk(next, "SC");
	return 0;
}

/* Bytes that are no character, for a conversion to wide characters: the build
 * machine takes them for a mismatch, or takes them. */
static int bad_bytes(const char *s, const char *format)
{
	return mbstowcs(NULL, s, 0) == (size_t)-1 &&
	       (strpbrk(format, "SC") || strstr(format, "ls") ||
		strstr(format, "lc") || strstr(format, "l["));
}

static void random_checks(void)
{
	static const char *const pieces[] = {
		"0", "1", "7", "-", "+", ".", "e", "E", "x", "p", "a", "f", " ",
		"\n", ",", "%", "]", "inf", "nan", "12", "0x1", "\xc3\xbc",
		"\xe2\x82\xac", "\xf0\x9f\x98\x80", "z",
	};
	char text[128], format[128];

	srand48(11);
	for (int i = 0; i < 60000 && bad < 20; i++) {
		int n = (int)(lrand48() % 9);

		text[0] = format[0] = 0;
		while (n--)
			strcat(text, pieces[lrand48() % (long)COUNT(pieces)]);
		n = 1 + (int)(lrand48() % 3);
		while (n--) {
			const char *f = formats[lrand48() % (long)COUNT(formats)];

			/* Incomplete ones mean nothing with others. */
			if (!strcmp(f, "%") || !strcmp(f, "%5") ||
			    !strcmp(f, "%[abc"))
				continue;
			strcat(format, f);
		}
		/* No more than four stored. */
		n = 0;
		for (const char *p = format; (p = strchr(p, '%')); p++)
			n++;
		if (n > ARGS || bare_prefix(text, format) ||
		    mistaken(text, format))
			continue;
		check(text, format, i % 16 == 0);
	}
}

/* The answers that are the C library's own. */
static void own_answers(void)
{
	char s[16] = "";
	wchar_t w[16];
	float f = 9;
	int n = 9;
	FILE *fp;

	/* "0x" needs a digit; both characters are gone. */
	expect(lk_sscanf("0xg", "%x", &n) == 0 && n == 9, "\"0xg\" as %x");
	expect(lk_sscanf("0x", "%i", &n) == 0 && n == 9, "\"0x\" as %i");
	expect(lk_swscanf(L"0xg", L"%x", &n) == 0 && n == 9, "L\"0xg\" as %x");
	expect(lk_sscanf("0x1F", "%2x", &n) == 0 && n == 9, "\"0x1F\" as %2x");
	/* %3c is three characters, not up to three. */
	expect(lk_sscanf("ab", "%3c", s) == 0, "\"ab\" as %3c");
	expect(lk_sscanf("abc", "%3c", s) == 1 && !memcmp(s, "abc", 4),
	       "\"abc\" as %3c");
	/* What is not a character is an input failure. */
	errno = 0;
	expect(lk_sscanf("\xff", "%ls", w) == EOF && errno == EILSEQ,
	       "a bad byte as %ls");
	errno = 0;
	expect(lk_sscanf("5a\xc3", "%d%l[^ ]", &n, w) == 1 && n == 5 &&
	       errno == EILSEQ, "half a character as %l[");
	expect(lk_sscanf(" 5", "%k", &n) == 0, "an unknown conversion");
	/* The first character that does not fit is not read. */
	expect(lk_sscanf("nfa", "%f%n", &f, &n) == 0 && f == 9 &&
	       lk_sscanf("inx", "%*[i]%*1s%1s", s) == 1 && !strcmp(s, "x"),
	       "a word that is no number");
	fp = stream("infx");
	expect(lk_fscanf(fp, "%*c%f", &f) == 0 && fgetc(fp) == 'f',
	       "a word that is no number, in a stream");
	fclose(fp);
	/* The parentheses belong to it. */
	expect(lk_sscanf("nan(12)x", "%f%s", &f, s) == 2 && f != f &&
	       !strcmp(s, "x"), "\"nan(12)x\" as %f%s");
	f = 9;
	expect(lk_sscanf("nan(12", "%f", &f) == 0 && f == 9,
	       "\"nan(12\" as %f");

	/* The forms without a stream of their own read stdin. */
	fp = stream("12 \xc3\xbc\n");
	stdin = fp;
	expect(lk_scanf("%d", &n) == 1 && n == 12, "scanf");
	fclose(fp);
	fp = stream("13 \xc3\xbc\n");
	stdin = fp;
	expect(lk_wscanf(L"%d%s", &n, s) == 2 && n == 13 &&
	       !strcmp(s, "\xc3\xbc"), "wscanf");
	fclose(fp);
}

int main(int argc, char **argv)
{
	dir = argc > 1 ? argv[1] : ".";
	if (!setlocale(LC_ALL, "C.UTF-8")) {
		puts("FAIL no C.UTF-8 locale");
		return 1;
	}
	if (!find_theirs()) {
		puts("FAIL no sscanf in libc.so.6");
		return 1;
	}
	for (size_t i = 0; i < COUNT(inputs); i++)
		for (size_t k = 0; k < COUNT(formats); k++)
			if (!bare_prefix(inputs[i], formats[k]) &&
			    !bad_bytes(inputs[i], formats[k]))
				check(inputs[i], formats[k], 1);
	random_checks();
	own_answers();
	printf("scanf, bytes and wide: %s\n", bad ? "FAIL" : "as expected");
	return bad != 0;
}
