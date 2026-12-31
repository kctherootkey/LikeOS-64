// LikeOS -- the kernel's own symbols
//
// The table is made by host/kallsyms.py, which describes its layout.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/kallsyms.h>

struct kallsyms_header {
	uint32_t magic;
	uint32_t count;
	/* where in the table the parts begin; the offsets of the symbols
	 * follow this header */
	uint32_t markers;
	uint32_t tokens;
	uint32_t token_index;
	uint32_t names;
};

#define KALLSYMS_MAGIC 0x53594C4Cu
#define KALLSYMS_STEP 256u

extern const uint8_t __kallsyms_start[], __kallsyms_end[];
extern const uint8_t kernel_text_start[], kernel_text_end[], kernel_end[];

int kernel_text_address(uint64_t addr)
{
	return addr >= (uint64_t)kernel_text_start &&
	       addr < (uint64_t)kernel_text_end;
}

/* NULL in a kernel that was linked without the table (the first pass, whose
 * output never runs, and the host tests). */
static const struct kallsyms_header *kallsyms_table(void)
{
	const struct kallsyms_header *h = (const void *)__kallsyms_start;

	if ((uint64_t)__kallsyms_end - (uint64_t)__kallsyms_start <
	    sizeof(*h))
		return NULL;
	return h->magic == KALLSYMS_MAGIC && h->count ? h : NULL;
}

static const uint32_t *kallsyms_offsets(const struct kallsyms_header *h)
{
	return (const uint32_t *)(h + 1);
}

/* Where the packed name of symbol i begins (its length byte). */
static const uint8_t *kallsyms_packed(const struct kallsyms_header *h,
				      uint32_t i)
{
	const uint8_t *base = (const uint8_t *)h;
	const uint32_t *markers = (const uint32_t *)(base + h->markers);
	const uint8_t *p = base + h->names + markers[i / KALLSYMS_STEP];

	for (uint32_t n = i % KALLSYMS_STEP; n; n--)
		p += *p + 1;
	return p;
}

/* Writes the name into name[KSYM_NAME_LEN] and returns the type. */
static char kallsyms_expand(const struct kallsyms_header *h, const uint8_t *p,
			    char *name)
{
	const uint8_t *base = (const uint8_t *)h;
	const char *tokens = (const char *)(base + h->tokens);
	const uint16_t *index = (const uint16_t *)(base + h->token_index);
	uint32_t len = *p++;
	uint32_t n = 0;
	char type = 0;

	while (len--) {
		const char *t = tokens + index[*p++];

		for (; *t; t++) {
			if (!type)
				type = *t;
			else if (n < KSYM_NAME_LEN - 1)
				name[n++] = *t;
		}
	}
	name[n] = '\0';
	return type;
}

const char *kallsyms_lookup(uint64_t addr, uint64_t *size, uint64_t *offset,
			    char *name)
{
	const struct kallsyms_header *h = kallsyms_table();
	uint64_t base = (uint64_t)kernel_text_start;
	const uint32_t *off;
	uint32_t lo, hi, at, next;

	name[0] = '\0';
	if (!h || addr < base || addr >= (uint64_t)kernel_end)
		return NULL;
	addr -= base;
	off = kallsyms_offsets(h);
	if (addr < off[0])
		return NULL;

	/* the last symbol that does not begin behind the address */
	lo = 0;
	hi = h->count;
	while (hi - lo > 1) {
		uint32_t mid = lo + (hi - lo) / 2;

		if (off[mid] <= addr)
			lo = mid;
		else
			hi = mid;
	}
	next = lo + 1 < h->count ?
		       off[lo + 1] :
		       (uint32_t)((uint64_t)kernel_end - base);
	/* the first of those with the same address is the one to show */
	at = off[lo];
	while (lo && off[lo - 1] == at)
		lo--;

	kallsyms_expand(h, kallsyms_packed(h, lo), name);
	if (offset)
		*offset = addr - at;
	if (size)
		*size = next - at;
	return name;
}

uint64_t kallsyms_lookup_name(const char *want)
{
	const struct kallsyms_header *h = kallsyms_table();
	char name[KSYM_NAME_LEN];
	const uint8_t *p;

	if (!h)
		return 0;
	p = kallsyms_packed(h, 0);
	for (uint32_t i = 0; i < h->count; i++, p += *p + 1) {
		uint32_t n = 0;

		kallsyms_expand(h, p, name);
		while (name[n] && name[n] == want[n])
			n++;
		if (name[n] == want[n])
			return (uint64_t)kernel_text_start +
			       kallsyms_offsets(h)[i];
	}
	return 0;
}

int kallsyms_get(uint32_t index, uint64_t *addr, char *type, char *name)
{
	const struct kallsyms_header *h = kallsyms_table();

	if (!h || index >= h->count)
		return 0;
	*addr = (uint64_t)kernel_text_start + kallsyms_offsets(h)[index];
	*type = kallsyms_expand(h, kallsyms_packed(h, index), name);
	return 1;
}

long kallsyms_read(uint64_t *where, uint64_t off, char *buf, long cap, int show)
{
	const struct kallsyms_header *h = kallsyms_table();
	/* the number of a line, and above it the byte it begins at */
	uint64_t place = __atomic_load_n(where, __ATOMIC_RELAXED);
	uint32_t i = (uint32_t)place;
	uint64_t at = place >> 32;
	char line[19 + KSYM_NAME_LEN];
	const uint8_t *p;
	long done = 0;

	if (at > off)
		i = 0, at = 0;
	if (!h || i >= h->count)
		return 0;
	for (p = kallsyms_packed(h, i); done < cap && i < h->count;
	     i++, p += *p + 1) {
		uint64_t v = show ? (uint64_t)kernel_text_start +
					    kallsyms_offsets(h)[i] :
				    0;
		uint32_t len = 19;

		line[17] = kallsyms_expand(h, p, line + len);
		while (line[len])
			len++;
		line[len++] = '\n';
		if (at + len > off) {
			for (int d = 15; d >= 0; d--, v >>= 4)
				line[d] = "0123456789abcdef"[v & 15];
			line[16] = line[18] = ' ';
			while (done < cap && off < at + len)
				buf[done++] = line[off++ - at];
			if (off < at + len)
				break;
		}
		at += len;
	}
	__atomic_store_n(where, at << 32 | i, __ATOMIC_RELAXED);
	return done;
}

static char *put_hex(char *p, uint64_t v)
{
	int shift = 60;

	*p++ = '0';
	*p++ = 'x';
	while (shift && !(v >> shift & 15))
		shift -= 4;
	for (; shift >= 0; shift -= 4)
		*p++ = "0123456789abcdef"[v >> shift & 15];
	return p;
}

/* `back': look one byte before the address, and say where the address is. */
static int symbol_text(char *buf, uint64_t addr, int back, int with_offset)
{
	uint64_t size, offset;
	char *p = buf;

	/* the name is written where it is wanted: no second buffer on what
	 * may be a small stack */
	if (!kallsyms_lookup(addr - back, &size, &offset, buf)) {
		p = put_hex(p, addr);
	} else {
		while (*p)
			p++;
		if (with_offset) {
			*p++ = '+';
			p = put_hex(p, offset + back);
			*p++ = '/';
			p = put_hex(p, size);
		}
	}
	*p = '\0';
	return (int)(p - buf);
}

int sprint_symbol(char *buf, uint64_t addr)
{
	return symbol_text(buf, addr, 0, 1);
}

int sprint_symbol_no_offset(char *buf, uint64_t addr)
{
	return symbol_text(buf, addr, 0, 0);
}

int sprint_backtrace(char *buf, uint64_t addr)
{
	return symbol_text(buf, addr, 1, 1);
}
