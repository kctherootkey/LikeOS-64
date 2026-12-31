/*
 * Compares the symbol table inside the kernel (host/kallsyms.py) as the
 * kernel reads it (kernel/ke/kallsyms.c) with the output of nm.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kimage.h"

#include <ctype.h>
#include <string.h>

#include <kernel/ke/kallsyms.h>

struct sym {
	uint64_t addr;
	char type;
	char seen;
	char *name;
};
static struct sym *syms;
static size_t nsyms;
/* where the code, the constants and the data end */
static uint64_t edge[3];
static long checks, bad;

#define OK(c, ...)                                      \
	do {                                            \
		checks++;                               \
		if (!(c) && bad++ < 20) {               \
			printf("FAIL line %d: ", __LINE__); \
			printf(__VA_ARGS__);            \
			putchar('\n');                  \
		}                                       \
	} while (0)

/* The names host/kallsyms.py leaves out on purpose. */
static int left_out(const char *name)
{
	return !strcmp(name, "__func__") || !strncmp(name, "__func__.", 9) ||
	       !strcmp(name, "__FUNCTION__") ||
	       !strncmp(name, "__FUNCTION__.", 13) ||
	       !strncmp(name, "__PRETTY_FUNCTION__", 19);
}

static void read_nm(const char *file, uint64_t end)
{
	FILE *f = fopen(file, "r");
	char name[4096], type;
	unsigned long long addr;
	size_t room = 0;

	if (!f) {
		perror(file);
		exit(2);
	}
	while (fscanf(f, "%llx %c %4095s", &addr, &type, name) == 3) {
		if (addr < KIMAGE_LINKED || addr - KIMAGE_MOVE > end ||
		    tolower(type) == 'a' || left_out(name))
			continue;
		if (nsyms == room) {
			room = room ? room * 2 : 4096;
			syms = realloc(syms, room * sizeof(*syms));
			if (!syms)
				exit(2);
		}
		syms[nsyms++] = (struct sym){ addr - KIMAGE_MOVE, type, 0,
					      strdup(name) };
	}
	fclose(f);
	for (size_t i = 0; i < nsyms; i++) {
		if (!strcmp(syms[i].name, "kernel_text_end"))
			edge[0] = syms[i].addr;
		if (!strcmp(syms[i].name, "kernel_rodata_end"))
			edge[1] = syms[i].addr;
		if (!strcmp(syms[i].name, "kernel_data_end"))
			edge[2] = syms[i].addr;
	}
}

/* What the letter has to be, from the place.  Of nm's only the case counts:
 * in a file with nothing but the symbols it takes all data for .bss. */
static int same_type(uint64_t addr, char nm, char have)
{
	char want = addr < edge[0] ? 't' : addr < edge[1] ? 'r' :
		    addr < edge[2] ? 'd' : 'b';

	/* a symbol at the very end of a part belongs to that part */
	if (addr == edge[0] || addr == edge[1] || addr == edge[2])
		want = tolower((unsigned char)have);
	return tolower((unsigned char)have) == want &&
	       !isupper((unsigned char)have) == !isupper((unsigned char)nm);
}

/* kallsyms_read() against the entries, which main() has compared with nm's:
 * in one piece, in pieces of every size, from anywhere, and by two readers
 * who share one note of the place. */
static void check_text(int show)
{
	static char want[8 << 20], have[sizeof(want)];
	size_t len = 0;
	uint64_t addr, place = 0, other;
	char type, name[KSYM_NAME_LEN];
	long n;

	for (uint32_t i = 0; kallsyms_get(i, &addr, &type, name); i++)
		len += (size_t)snprintf(want + len, sizeof(want) - len,
					"%016llx %c %s\n",
					show ? (unsigned long long)addr : 0ULL,
					type, name);
	n = kallsyms_read(&place, 0, have, sizeof(have), show);
	OK(n == (long)len && !memcmp(have, want, len),
	   "the text has %ld bytes, not %zu", n, len);
	OK(kallsyms_read(&place, len, have, 100, show) == 0, "after the end");
	OK(kallsyms_read(&place, len + 5, have, 100, show) == 0, "far behind");
	OK(kallsyms_read(&place, 0, have, 0, show) == 0, "no room");

	srandom(1);
	for (int max = 1; max <= 5000; max = max * 3 + 1) {
		size_t at = 0;

		place = 0;
		while (at < len && (max > 30 || at < 20000)) {
			long cap = 1 + random() % max;
			long fit = (long)(len - at) < cap ? (long)(len - at) :
							    cap;

			have[cap] = '#';
			n = kallsyms_read(&place, at, have, cap, show);
			OK(n == fit && !memcmp(have, want + at, (size_t)n) &&
				   have[cap] == '#',
			   "%ld bytes at %zu, not %ld", n, at, fit);
			if (n <= 0)
				break;
			at += (size_t)n;
		}
	}
	place = other = 0;
	for (int i = 0; i < 3000; i++) {
		size_t at = (size_t)random() % (len + 100);
		long cap = 1 + random() % 700;
		long fit = at >= len ? 0 :
			   (long)(len - at) < cap ? (long)(len - at) : cap;
		uint64_t *w = random() % 4 ? &place : &other;

		n = kallsyms_read(w, at, have, cap, show);
		OK(n == fit && !memcmp(have, want + at, (size_t)n),
		   "%ld bytes at %zu, not %ld", n, at, fit);
		if (random() % 8 == 0)
			__atomic_store_n(w, 0, __ATOMIC_RELAXED);
	}
}

int main(int argc, char **argv)
{
	extern const uint8_t kernel_text_start[], kernel_end[];
	uint64_t begin = (uint64_t)kernel_text_start;
	uint64_t end = (uint64_t)kernel_end;
	char name[KSYM_NAME_LEN], text[KSYM_SYMBOL_LEN], want[KSYM_SYMBOL_LEN];
	uint64_t addr, size, offset, before = 0;
	uint32_t count = 0;
	size_t labels = 0;
	char type;

	if (argc != 3)
		return 2;
	kimage_map(argv[1]);
	read_nm(argv[2], end);
	OK(nsyms > 20000, "nm knows only %zu symbols", nsyms);

	/* every entry of the table is one of nm's ... */
	for (size_t i = 0; kallsyms_get(count, &addr, &type, name); count++) {
		int found = 0;

		OK(addr >= before, "%s is out of order", name);
		before = addr;
		while (i < nsyms && syms[i].addr < addr)
			i++;
		for (size_t k = i; k < nsyms && syms[k].addr == addr; k++)
			if (!strcmp(syms[k].name, name) &&
			    same_type(addr, syms[k].type, type)) {
				syms[k].seen = 1;
				found = 1;
			}
		OK(found, "nm has no %s of type %c at %llx", name, type,
		   (unsigned long long)addr);
	}
	/* ... and the other way round, but for the labels in assembly */
	for (size_t i = 0; i < nsyms; i++) {
		if (!syms[i].seen && strchr(syms[i].name, '.') &&
		    !(syms[i].type == 'T')) {
			int covered = kallsyms_lookup(syms[i].addr, NULL,
						      &offset, name) != NULL;

			/* A label lies inside of what the table names. */
			OK(covered, "nothing at %s", syms[i].name);
			labels++;
			continue;
		}
		OK(syms[i].seen, "%s is missing", syms[i].name);
	}
	OK(labels < 200, "%zu names are missing", labels);

	/* the way from an address to the name, at the first, second, middle
	 * and last byte of each */
	for (size_t i = 0; i < nsyms; i++) {
		size_t first, next = i + 1;

		if (!syms[i].seen || syms[i].addr >= end)
			continue;
		for (first = i; first && syms[first - 1].addr == syms[i].addr;)
			first--;
		while (next < nsyms && (syms[next].addr == syms[i].addr ||
					!syms[next].seen))
			next++;
		size = (next < nsyms ? syms[next].addr : end) - syms[i].addr;
		if (!size)
			continue;
		uint64_t at[] = { 0, 1, size / 2, size - 1 };

		for (int k = 0; k < 4; k++) {
			uint64_t s = 0, o = 0;
			int found = 0;

			if (at[k] >= size)
				continue;
			OK(kallsyms_lookup(syms[i].addr + at[k], &s, &o,
					   name) == name,
			   "no symbol at %s+%llu", syms[i].name,
			   (unsigned long long)at[k]);
			for (size_t n = first; n < nsyms &&
				    syms[n].addr == syms[i].addr; n++)
				found |= !strcmp(syms[n].name, name);
			OK(found && s == size && o == at[k],
			   "%s+%llu/%llu is called %s+%llu/%llu", syms[i].name,
			   (unsigned long long)at[k], (unsigned long long)size,
			   name, (unsigned long long)o, (unsigned long long)s);
			snprintf(want, sizeof(want), "%s+0x%llx/0x%llx", name,
				 (unsigned long long)o, (unsigned long long)s);
			OK(sprint_symbol(text, syms[i].addr + at[k]) ==
					   (int)strlen(want) &&
				   !strcmp(text, want),
			   "%s instead of %s", text, want);
			OK(sprint_backtrace(text, syms[i].addr + at[k] + 1) > 0,
			   "no text");
			snprintf(want, sizeof(want), "%s+0x%llx/0x%llx", name,
				 (unsigned long long)o + 1,
				 (unsigned long long)s);
			OK(!strcmp(text, want), "return address: %s instead of %s",
			   text, want);
		}
		/* from the name to the address: a walk through the table */
		if (i % 499 == 0) {
			int found = 0;

			addr = kallsyms_lookup_name(syms[i].name);
			for (size_t n = 0; n < nsyms; n++)
				found |= syms[n].addr == addr &&
					 !strcmp(syms[n].name, syms[i].name);
			OK(found, "%s is not at %llx", syms[i].name,
			   (unsigned long long)addr);
		}
	}

	OK(!kallsyms_lookup(begin - 1, NULL, NULL, name), "before the kernel");
	OK(!kallsyms_lookup(end, NULL, NULL, name), "behind the kernel");
	OK(!kallsyms_lookup(0, NULL, NULL, name), "at 0");
	OK(!kallsyms_lookup(~0ULL, NULL, NULL, name), "at the end of memory");
	OK(!kallsyms_lookup_name("no such symbol"), "a name nobody has");
	OK(!kallsyms_lookup_name(""), "no name");
	OK(kallsyms_lookup_name("kernel_main") != 0, "kernel_main");
	sprint_symbol(text, 0x1234);
	OK(!strcmp(text, "0x1234"), "a plain number: %s", text);
	sprint_symbol_no_offset(text, kallsyms_lookup_name("kernel_main") + 9);
	OK(!strcmp(text, "kernel_main"), "without the offset: %s", text);
	OK(kernel_text_address(begin) && !kernel_text_address(begin - 1) &&
		   !kernel_text_address(end),
	   "kernel_text_address");

	check_text(1);
	check_text(0);

	printf("%u symbols, %zu labels left out, %ld checks, %ld failed\n",
	       count, labels, checks, bad);
	return bad != 0;
}
