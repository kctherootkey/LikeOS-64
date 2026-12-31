/*
 * The kernel's string formatter (kernel/io/console.c) against the C
 * library's, and its pointers (kernel/io/pointer.c) against the symbols of
 * the linked kernel.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "../ksyms/kimage.h"

#include <limits.h>
#include <pthread.h>
#include <string.h>

#include <kernel/io/pointer.h>
#undef NGROUPS_MAX
#include <kernel/ke/cred.h>
#include <kernel/ke/preempt.h>

int ksnprintf(char *buffer, size_t size, const char *format, ...);
uint64_t siphash_2_4(const uint8_t key[16], const void *data, size_t len);

static long checks, bad;
static int random_calls;

/* the key of the hash is that of the published examples */
int random_get_bytes(void *buf, size_t len, int blocking)
{
	(void)blocking;
	random_calls++;
	for (size_t i = 0; i < len; i++)
		((uint8_t *)buf)[i] = (uint8_t)i;
	return 0;
}

static void same(int line, const char *format, const char *got, int n,
		 const char *want, int m)
{
	checks++;
	if ((n == m && !strcmp(got, want)) || bad++ > 20)
		return;
	printf("FAIL line %d: \"%s\": \"%s\" (%d) instead of \"%s\" (%d)\n",
	       line, format, got, n, want, m);
}
/* The kernel prints what the C library prints. */
#define BOTH(size, ...)                                              \
	do {                                                         \
		char got_[400], want_[400];                          \
		int n_ = ksnprintf(got_, size, __VA_ARGS__);         \
		int m_ = snprintf(want_, size, __VA_ARGS__);         \
		same(__LINE__, format, got_, n_, want_, m_);         \
	} while (0)
/* ... or what is given. */
#define IS(want, ...)                                                \
	do {                                                         \
		char got_[400];                                      \
		int n_ = ksnprintf(got_, sizeof(got_), __VA_ARGS__); \
		same(__LINE__, want, got_, n_, want,                 \
		     (int)strlen(want));                             \
	} while (0)

#pragma GCC diagnostic ignored "-Wformat-nonliteral"
#pragma GCC diagnostic ignored "-Wformat-security"
#pragma GCC diagnostic ignored "-Wformat-truncation"
#pragma GCC diagnostic ignored "-Wformat-extra-args"

static void numbers(void)
{
	static const char *const flags[] = { "", "-", "0", "+", " ", "#",
					     "-#", "0#", "+0", "- ", "-0" };
	static const char *const widths[] = { "", "1", "5", "12", "20" };
	static const char *const precisions[] = { "", ".", ".0", ".3", ".14" };
	static const char *const lengths[] = { "hh", "h", "", "l", "ll", "z",
					       "t", "j" };
	static const long long values[] = {
		0, 1, -1, 9, 10, 127, 128, 255, 256, 32767, 32768, 65535,
		INT_MAX, INT_MIN, UINT_MAX, 1234567890123456789LL, LLONG_MAX,
		LLONG_MIN,
	};
	char format[32];

	for (int f = 0; f < 11; f++)
		for (int w = 0; w < 5; w++)
			for (int p = 0; p < 5; p++)
				for (int l = 0; l < 8; l++)
					for (const char *c = "diuxXo"; *c;
					     c++) {
						snprintf(format, sizeof(format),
							 "%%%s%s%s%s%c",
							 flags[f], widths[w],
							 precisions[p],
							 lengths[l], *c);
						for (int v = 0; v < 18; v++)
							BOTH(sizeof(got_),
							     format,
							     values[v]);
					}
}

static void texts(void)
{
	static const char *const formats[] = {
		"%s", "%10s", "%-10s|", "%.3s", "%10.3s", "%-10.3s|", "%.0s|",
		"a%%b%s", "%1s",
	};
	static const char *const words[] = { "", "x", "hello",
					     "a longer text than ten" };
	const char *format;

	for (int f = 0; f < 9; f++)
		for (int w = 0; w < 4; w++) {
			format = formats[f];
			for (size_t size = 1; size < 40; size++)
				BOTH(size, format, words[w]);
		}
	format = "%c%5c%-5c|";
	BOTH(sizeof(got_), format, 'a', 'b', 'c');
	format = "%*d|%-*d|%.*s|%*s";
	BOTH(sizeof(got_), format, 7, 1, 7, 2, 2, "abc", -6, "x");
}

unsigned long long interrupted;
/* the process that asks %pK */
static cred_t *asking;
cred_t *current_cred(void)
{
	return asking;
}

/* %pK, by kptr_restrict and by who runs. */
static void restricted(uint64_t at)
{
	static cred_t root, user = { .uid = 1000, .euid = 1000,
				     .gid = 1000, .egid = 1000 },
			    set_uid = { .uid = 1000 }, set_gid = { .egid = 5 },
			    lowered = { .euid = 1000 };
	static const char zeros[] = "0000000000000000";
	cred_t *who[] = { &root, &user, &set_uid, &set_gid, &lowered, NULL };
	char hash[24], plain[24];

	ksnprintf(hash, sizeof(hash), "%p", (void *)at);
	snprintf(plain, sizeof(plain), "%016llx", (unsigned long long)at);
	for (int i = 0; i < 6; i++) {
		asking = who[i];
		g_kptr_restrict = 0;
		IS(hash, "%pK", (void *)at);
		g_kptr_restrict = 1;
		IS(i ? zeros : plain, "%pK", (void *)at);
		IS(zeros, "%pK", (void *)0);
		g_kptr_restrict = 2;
		IS(zeros, "%pK", (void *)at);
	}
	/* an interrupt has nothing to do with the process below it */
	asking = &root;
	interrupted = 1;
	g_kptr_restrict = 0;
	IS(hash, "%pK", (void *)at);
	g_kptr_restrict = 1;
	IS("<pK-error>", "<%pK>", (void *)at);
	g_kptr_restrict = 2;
	IS(zeros, "%pK", (void *)at);
	interrupted = 0;
	g_kptr_restrict = 0;
}

static void pointers(void)
{
	uint8_t key[16], data[15];
	char sym[KSYM_SYMBOL_LEN], want[KSYM_SYMBOL_LEN + 40];
	uint64_t at, p;

	at = kallsyms_lookup_name("kernel_main");
	if (!at) {
		bad++;
		printf("FAIL: no kernel_main\n");
		return;
	}

	IS("0000000000000000", "%pK", (void *)at); /* as it is at first */
	/* before there is a key, nothing is told */
	IS("(____ptrval____)", "%p", (void *)at);
	g_kptr_restrict = 0;
	IS("<(____ptrval____)>", "<%pK>", (void *)at);
	IS("(null)", "%p", (void *)0);
	pointer_hash_init();
	pointer_hash_init();
	if (random_calls != 1) {
		bad++;
		printf("FAIL: the key was made %d times\n", random_calls);
	}

	/* then a number that has nothing to do with the address */
	for (int i = 0; i < 16; i++)
		key[i] = (uint8_t)i;
	for (int i = 0; i < 15; i++)
		data[i] = (uint8_t)i;
	checks++;
	if (siphash_2_4(key, data, 15) != 0xa129ca6149be45e5ULL) {
		bad++;
		printf("FAIL: SipHash\n");
	}
	for (p = at; p < at + 64 * 4096; p += 4096) {
		snprintf(want, sizeof(want), "%016llx",
			 (unsigned long long)(uint32_t)siphash_2_4(key, &p, 8));
		IS(want, "%p", (void *)p);
		IS(want, "%pK", (void *)p);
		snprintf(want, sizeof(want), "%016llx",
			 (unsigned long long)p);
		IS(want, "%px", (void *)p);
	}
	restricted(at);
	IS("(null)", "%p", (void *)0);
	IS("    (null)|", "%10p|", (void *)0);
	IS("(null)    |", "%-10p|", (void *)0);
	IS("fffffffffffffff4", "%p", (void *)-12L); /* an error number */

	/* symbols */
	sprint_symbol(sym, at + 5);
	if (strncmp(sym, "kernel_main+0x5/0x", 18)) {
		bad++;
		printf("FAIL: %s\n", sym);
	}
	IS(sym, "%pS", (void *)(at + 5));
	snprintf(want, sizeof(want), "in %s!", sym);
	IS(want, "in %pS!", (void *)(at + 5));
	IS("kernel_main", "%ps", (void *)(at + 5));
	IS("     kernel_main", "%16ps", (void *)(at + 5));
	sprint_backtrace(sym, at + 5);
	IS(sym, "%pB", (void *)(at + 5));
	sprint_backtrace(sym, at);
	if (!strncmp(sym, "kernel_main", 11)) {
		bad++;
		printf("FAIL: a call that ends the function before: %s\n",
		       sym);
	}
	IS(sym, "%pB", (void *)at);
	/* an address that is none of the kernel's is shown as it is */
	IS("0x1234", "%pS", (void *)0x1234);
	/* text behind the conversion that is not part of it */
	IS("(null), (null)q (null)", "%p, %pq %p", (void *)0, (void *)0,
	   (void *)0);
}

int main(int argc, char **argv)
{
	if (argc != 2)
		return 2;
	kimage_map(argv[1]);
	numbers();
	texts();
	pointers();
	printf("%ld checks, %ld failed\n", checks, bad);
	return bad != 0;
}
