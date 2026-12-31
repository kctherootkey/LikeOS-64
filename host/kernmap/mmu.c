/*
 * The processor's part of the test in kernel.c.
 *
 * Nothing is mapped at the kernel's addresses.  The first access to a page
 * faults; then the page tables the kernel's code has built are walked as the
 * processor would, and the page is mapped with exactly the rights they give.
 * It stays so until the kernel's code flushes it: a translation that should
 * have been flushed is found by mmu_check_stale().  Privileged instructions
 * fault as well and are carried out here.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define _GNU_SOURCE
#include <asm/prctl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <ucontext.h>
#include <unistd.h>
#include "mmu.h"

#define PG 4096ULL
#define BIG 0x200000ULL
#define ADDR 0x000FFFFFFFFFF000ULL
#define NX (1ULL << 63)
#define WP (1ULL << 16)
#define PGE (1ULL << 7)
#define PCIDE (1ULL << 17)
#define NO_FLUSH (1ULL << 63)
#define WINDOW 0x10000000000ULL /* all physical memory, for this file */

struct mmu_cpu mmu;
u64 mmu_mtrr_cap, mmu_mtrr_def, mmu_mtrr[32];
u64 mmu_arch_caps;
int mmu_has_arch_caps;
int mmu_other_cpu;
static const struct start_state *machine;
static u64 dev_start[16], dev_end[16];
static int n_dev;

void die(const char *fmt, ...)
{
	va_list ap;

	printf("FAIL: ");
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	fflush(stdout);
	_exit(1);
}

unsigned char *mmu_phys(u64 phys)
{
	if (phys >= PHYS_FILE_BYTES)
		die("physical address %#llx", phys);
	return (unsigned char *)WINDOW + phys;
}

/* May the kernel touch this memory at all?  [*start, *end): around it, the
 * same everywhere. */
static int touchable(u64 phys, u64 *start, u64 *end)
{
	unsigned lo = 0, hi = machine->n_pieces;

	for (int i = 0; i < n_dev; i++)
		if (phys >= dev_start[i] && phys < dev_end[i]) {
			*start = dev_start[i];
			*end = dev_end[i];
			return 1;
		}
	while (lo < hi) {
		unsigned mid = (lo + hi) / 2;
		const struct start_piece *p = &machine->pieces[mid];

		if (phys < p->start) {
			hi = mid;
		} else if (phys >= p->end) {
			lo = mid + 1;
		} else {
			*start = p->start;
			*end = p->end;
			/* loader, boot services, free */
			return !p->runtime &&
			       ((p->type >= 1 && p->type <= 4) || p->type == 7);
		}
	}
	return 0;
}

int mmu_walk(u64 cr3, u64 real, struct walk *w)
{
	u64 table = cr3 & ADDR;

	w->writable = w->user = 1;
	w->noexec = 0;
	for (int shift = 39;; shift -= 9) {
		u64 e = ((u64 *)mmu_phys(table))[real >> shift & 511];

		w->size = 1ULL << shift;
		w->base = real & ~(w->size - 1);
		if (!(e & 1))
			return 0;
		if ((e & NX) && !(mmu.efer >> 11 & 1))
			die("no-execute bit at %#llx before EFER.NXE", real);
		if (e >> 52 & 0x7ff)
			die("reserved bits in %#llx at %#llx", e, real);
		w->writable &= !!(e & 2);
		w->user &= !!(e & 4);
		w->noexec |= !!(e & NX);
		if (shift == 12 || (e & 0x80)) {
			if (shift > 21)
				die("page of %#llx bytes at %#llx", w->size,
				    real);
			if (shift == 21 && (e & 0x1FE000))
				die("large page %#llx at %#llx not aligned", e,
				    real);
			w->leaf = e;
			w->global = !!(e & 0x100);
			w->phys = e & ADDR & ~(w->size - 1);
			return 1;
		}
		table = e & ADDR;
	}
}

/* ---- translation buffers -------------------------------------------------- */

struct tlb {
	struct walk w;
	int live[2]; /* this processor, the other one */
	int pcid; /* of this one's, -1: it is global */
	int next; /* of the same bucket, or of the free list */
};
#define BUCKETS 65536
static struct tlb *tlb;
static int bucket[BUCKETS], n_tlb, max_tlb, tlb_free = -1;

static int *bucket_of(u64 base)
{
	return &bucket[(base >> 12) * 0x9E3779B97F4A7C15ULL >> 48];
}

static void unmap_here(const struct walk *w)
{
	if (munmap((void *)to_alias(w->base), w->size))
		die("munmap");
}

/* Takes out of the buffers what `drop' says. */
static void flush(int cpu, int (*drop)(const struct walk *w, u64 arg), u64 arg)
{
	for (int b = 0; b < BUCKETS; b++)
		for (int *at = &bucket[b]; *at >= 0;) {
			struct tlb *t = &tlb[*at];
			int i = *at;

			if (t->live[cpu] && drop(&t->w, arg)) {
				t->live[cpu] = 0;
				if (!cpu)
					unmap_here(&t->w);
			}
			if (t->live[0] || t->live[1]) {
				at = &t->next;
				continue;
			}
			*at = t->next;
			t->next = tlb_free;
			tlb_free = i;
		}
}
/* The number the translations of now have (0 without CR4.PCIDE). */
static int pcid_now(void)
{
	return mmu.cr4 & PCIDE ? (int)(mmu.cr3 & 0xfff) : 0;
}
static int is_now(const struct tlb *t)
{
	return t->pcid < 0 || t->pcid == pcid_now();
}
/* As flush(0, ...), for those with one number. */
static void flush_pcid(int pcid)
{
	for (int b = 0; b < BUCKETS; b++)
		for (int i = bucket[b]; i >= 0; i = tlb[i].next)
			if (tlb[i].live[0] && tlb[i].pcid == pcid) {
				tlb[i].live[0] = 0;
				unmap_here(&tlb[i].w);
			}
}
/* Another number: what the process has mapped belongs to the old one.  It is
 * mapped again as it is in the buffer (page_fault). */
static void hide_all(void)
{
	for (int b = 0; b < BUCKETS; b++)
		for (int i = bucket[b]; i >= 0; i = tlb[i].next)
			if (tlb[i].live[0])
				unmap_here(&tlb[i].w);
}
static int drop_all(const struct walk *w, u64 arg)
{
	(void)w, (void)arg;
	return 1;
}
static int drop_not_global(const struct walk *w, u64 arg)
{
	(void)arg;
	return !(w->global && mmu.cr4 & PGE);
}
static int drop_user_half(const struct walk *w, u64 arg)
{
	(void)arg;
	return !(w->base >> 63);
}

static void invlpg(u64 real)
{
	static const u64 sizes[] = { PG, BIG };

	for (int s = 0; s < 2; s++)
		for (int i = *bucket_of(real & ~(sizes[s] - 1)); i >= 0;
		     i = tlb[i].next)
			if (tlb[i].live[0] && is_now(&tlb[i]) &&
			    real - tlb[i].w.base < tlb[i].w.size) {
				tlb[i].live[0] = 0;
				unmap_here(&tlb[i].w);
			}
}

void mmu_other_flush(int global_too)
{
	flush(1, global_too ? drop_all : drop_not_global, 0);
}

static struct tlb *tlb_get(u64 real)
{
	static const u64 sizes[] = { PG, BIG };

	for (int s = 0; s < 2; s++)
		for (int i = *bucket_of(real & ~(sizes[s] - 1)); i >= 0;
		     i = tlb[i].next)
			if (tlb[i].live[0] && is_now(&tlb[i]) &&
			    real - tlb[i].w.base < tlb[i].w.size)
				return &tlb[i];
	return NULL;
}

static struct tlb *tlb_add(const struct walk *w)
{
	int i = tlb_free, *b = bucket_of(w->base);

	if (i >= 0) {
		tlb_free = tlb[i].next;
	} else {
		if (n_tlb == max_tlb)
			die("too many translations for the test");
		i = n_tlb++;
	}
	tlb[i].w = *w;
	tlb[i].live[0] = 1;
	tlb[i].live[1] = mmu_other_cpu;
	tlb[i].pcid = w->global && mmu.cr4 & PGE ? -1 : pcid_now();
	tlb[i].next = *b;
	*b = i;
	return &tlb[i];
}

int mmu_still_used(u64 phys, u64 direct, u64 direct_bytes)
{
	for (int b = 0; b < BUCKETS; b++)
		for (int i = bucket[b]; i >= 0; i = tlb[i].next)
			/* (what is kept under another number is flushed when
			 * that is used again: test-pti.sh) */
			if ((tlb[i].live[1] || is_now(&tlb[i])) &&
			    phys - tlb[i].w.phys < tlb[i].w.size &&
			    tlb[i].w.base - direct >= direct_bytes)
				return 1;
	return 0;
}

int mmu_any_global(void)
{
	for (int b = 0; b < BUCKETS; b++)
		for (int i = bucket[b]; i >= 0; i = tlb[i].next)
			if (tlb[i].live[0] && tlb[i].pcid < 0)
				return 1;
	return 0;
}

int (*mmu_may_stay)(u64 real, u64 phys);

void mmu_check_stale(const char *when)
{
	for (int b = 0; b < BUCKETS; b++)
		for (int i = bucket[b]; i >= 0; i = tlb[i].next) {
			const struct walk *t = &tlb[i].w;
			struct walk w;
			u64 step;

			if (!tlb[i].live[1] && !is_now(&tlb[i]))
				continue;
			/* A page that was cut up since is compared piece by
			 * piece; what is the same may stay. */
			for (u64 at = t->base; at - t->base < t->size;
			     at += step) {
				int there = mmu_walk(mmu.cr3, at, &w);

				step = w.size < t->size ? w.size : t->size;
				if (there &&
				    w.phys + (at - w.base) ==
					    t->phys + (at - t->base) &&
				    w.writable >= t->writable &&
				    w.noexec <= t->noexec &&
				    w.user >= t->user &&
				    !((w.leaf ^ t->leaf) & 0x18))
					continue;
				if (!there && mmu_may_stay &&
				    mmu_may_stay(at, t->phys + (at - t->base)))
					continue;
				if (there && w.noexec > t->noexec &&
				    w.writable >= t->writable)
					die("%s: %#llx still executable on processor %d",
					    when, at, !tlb[i].live[0]);
				die("%s: processor %d still has %#llx -> %#llx (%s)%s",
				    when, !tlb[i].live[0], at,
				    t->phys + (at - t->base),
				    t->writable ? "writable" : "read-only",
				    there ? ", which has changed" :
					    ", which is gone");
			}
		}
}

/* ---- faults ------------------------------------------------------------------ */

static void page_fault(u64 addr, int write, u64 rip)
{
	u64 real = to_real(addr), start = 0, end = 0, phys, at, bytes = PG;
	struct tlb *t = tlb_get(real);
	struct walk w;
	int open;

	mmu.faults++;
	if (!mmu_walk(mmu.cr3, real, &w))
		die("nothing is mapped at %#llx (code at %#llx)", real, rip);
	open = write && !w.writable && !(mmu.cr0 & WP);
	if (write && !w.writable && !open)
		die("write to read-only %#llx (code at %#llx)", real, rip);
	if (t && (t->w.phys != w.phys || t->w.size != w.size ||
		  t->w.writable != w.writable))
		die("%#llx used through a translation that has changed (code at %#llx)",
		    real, rip);
	if (!t)
		t = tlb_add(&w);
	phys = w.phys + (real - w.base);
	if (!touchable(phys, &start, &end))
		die("access to %#llx, physical %#llx, which is not ours (code at %#llx)",
		    real, phys, rip);
	at = w.base;
	if (w.phys >= start && w.phys + w.size <= end) {
		bytes = w.size;
	} else {
		at = real & ~(PG - 1);
		phys &= ~(PG - 1);
	}
	if (bytes == w.size)
		phys = w.phys;
	if (mmap((void *)to_alias(at), bytes,
		 PROT_READ | (w.writable || open ? PROT_WRITE : 0),
		 MAP_SHARED | MAP_FIXED | MAP_NORESERVE, phys_file(),
		 (long)phys) == MAP_FAILED)
		die("mmap of %#llx (code at %#llx)", real, rip);
}

static const int regs[16] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX,
			      REG_RSP, REG_RBP, REG_RSI, REG_RDI,
			      REG_R8,  REG_R9,  REG_R10, REG_R11,
			      REG_R12, REG_R13, REG_R14, REG_R15 };

static int privileged(greg_t *g)
{
	const unsigned char *p = (const unsigned char *)g[REG_RIP];
	int rex = 0;

	if ((p[0] & 0xf0) == 0x40)
		rex = *p++;
	if (p[0] == 0x0f && (p[1] == 0x20 || p[1] == 0x22)) {
		u64 *r = (u64 *)&g[regs[(p[2] & 7) | (rex & 1) << 3]];
		int cr = p[2] >> 3 & 7, set = p[1] == 0x22;

		if (cr == 0 && set) {
			/* what was written to in spite of its entry */
			if (*r & ~mmu.cr0 & WP)
				hide_all();
			mmu.cr0 = *r;
		} else if (cr == 0) {
			*r = mmu.cr0;
		} else if (cr == 3 && set) {
			int keep = !!(*r & NO_FLUSH);

			if (*r & ~(ADDR | (mmu.cr4 & PCIDE ? NO_FLUSH | 0xfff :
							     0)))
				die("CR3 %#llx (code at %#llx)", *r,
				    (u64)g[REG_RIP]);
			if (!(mmu.cr4 & PCIDE)) {
				mmu.cr3 = *r;
				flush(0, drop_not_global, 0);
			} else {
				hide_all();
				mmu.cr3 = *r & ~NO_FLUSH;
				if (!keep)
					flush_pcid(pcid_now());
			}
			flush(1, drop_user_half, 0);
		} else if (cr == 3) {
			*r = mmu.cr3;
		} else if (cr == 4 && set) {
			if (*r & ~mmu.cr4 & PCIDE && mmu.cr3 & 0xfff)
				die("CR4.PCIDE with CR3 %#llx", mmu.cr3);
			if ((*r ^ mmu.cr4) & PGE || mmu.cr4 & ~*r & PCIDE) {
				flush(0, drop_all, 0);
				mmu.full_flushes++;
			}
			mmu.cr4 = *r;
		} else if (cr == 4) {
			*r = mmu.cr4;
		} else {
			return 0;
		}
		g[REG_RIP] = (greg_t)(p + 3);
		return 1;
	}
	if (p[0] == 0x0f && p[1] == 0x01 && (p[2] >> 3 & 7) == 7) {
		int mod = p[2] >> 6, rm = p[2] & 7;

		/* invlpg (%reg) is all the kernel has: %rsp's number needs a
		 * byte more, %rbp's a distance of 0 */
		if (rm == 4 ? mod || p[3] != 0x24 : rm == 5 ? mod != 1 || p[3] :
							      mod)
			return 0;
		invlpg(to_real((u64)g[regs[rm | (rex & 1) << 3]]));
		g[REG_RIP] = (greg_t)(p + 3 + (rm == 4 || rm == 5));
		return 1;
	}
	if (*(const unsigned char *)g[REG_RIP] == 0x66) { /* invpcid */
		p = (const unsigned char *)g[REG_RIP] + 1;
		rex = (p[0] & 0xf0) == 0x40 ? *p++ : 0;
		if (p[0] != 0x0f || p[1] != 0x38 || p[2] != 0x82)
			return 0;
		{
			int rm = p[3] & 7, near = p[3] >> 6;
			u64 type = (u64)g[regs[(p[3] >> 3 & 7) | (rex & 4) << 1]];
			const u64 *d;

			if (near > 1 || (rm == 4 && p[4] != 0x24) ||
			    (rm == 5 && !near))
				return 0;
			d = (const u64 *)(g[regs[rm | (rex & 1) << 3]] +
					  (near ? (signed char)p[4 + (rm == 4)] :
						  0));
			if (type > 3 || (d[0] >> 12) ||
			    (d[0] && !(mmu.cr4 & PCIDE)))
				die("INVPCID %llu, number %#llx", type, d[0]);
			if (type == 2) {
				flush(0, drop_all, 0);
				mmu.full_flushes++;
			} else if (type == 0) {
				u64 cr3 = mmu.cr3;

				mmu.cr3 = (cr3 & ~0xfffULL) | d[0];
				invlpg(to_real(d[1]));
				mmu.cr3 = cr3;
			} else {
				return 0;
			}
			g[REG_RIP] = (greg_t)(p + 4 + near + (rm == 4));
			return 1;
		}
	}
	if (p[0] == 0x0f && p[1] == 0x09) { /* wbinvd */
		g[REG_RIP] = (greg_t)(p + 2);
		return 1;
	}
	if (p[0] == 0x0f && (p[1] == 0x30 || p[1] == 0x32)) {
		static u64 pat = 0x0007040600070406ULL;
		unsigned msr = (unsigned)g[REG_RCX];
		u64 *r = msr == 0xC0000080 ? &mmu.efer :
			 msr == 0x277	   ? &pat :
			 msr == 0xFE	   ? &mmu_mtrr_cap :
			 msr == 0x2FF	   ? &mmu_mtrr_def :
			 msr == 0x10A && mmu_has_arch_caps ? &mmu_arch_caps :
			 msr - 0x200 < 2 * (mmu_mtrr_cap & 0xff) ?
					     &mmu_mtrr[msr - 0x200] :
					     NULL;

		if (!r)
			return 0;
		if (p[1] == 0x30) {
			*r = (unsigned)g[REG_RAX] | (u64)g[REG_RDX] << 32;
		} else {
			g[REG_RAX] = (greg_t)(*r & 0xffffffff);
			g[REG_RDX] = (greg_t)(*r >> 32);
		}
		g[REG_RIP] = (greg_t)(p + 2);
		return 1;
	}
	return 0;
}

static void on_signal(int sig, siginfo_t *si, void *ctx)
{
	greg_t *g = ((ucontext_t *)ctx)->uc_mcontext.gregs;
	u64 addr = (u64)si->si_addr, rip = (u64)g[REG_RIP];

	if (sig == SIGILL)
		die("BUG at %#llx", rip);
	if (rip < PG)
		die("a function the test does not have, called before %#llx",
		    *(u64 *)g[REG_RSP]);
	if (sig == SIGSEGV && g[REG_TRAPNO] == 13 && privileged(g))
		return;
	if (sig == SIGSEGV && g[REG_TRAPNO] == 14 &&
	    (addr >= ALIAS_FIRST || addr < WINDOW)) {
		page_fault(addr, !!(g[REG_ERR] & 2), rip);
		return;
	}
	die("signal %d, trap %d, at %#llx, address %#llx", sig,
	    (int)g[REG_TRAPNO], rip, addr);
}

void mmu_device(u64 start, u64 bytes)
{
	dev_start[n_dev] = start;
	dev_end[n_dev++] = start + bytes;
}

void mmu_set_gs(void *base)
{
	syscall(SYS_arch_prctl, ARCH_SET_GS, base);
}

void mmu_start(const struct start_state *s)
{
	static unsigned char stack[65536];
	stack_t ss = { .ss_sp = stack, .ss_size = sizeof(stack) };
	struct sigaction sa = { .sa_sigaction = on_signal,
				.sa_flags = SA_SIGINFO | SA_ONSTACK };

	machine = s;
	mmu.cr0 = 0x80010033;
	mmu.cr3 = s->cr3;
	mmu.cr4 = s->cr4;
	mmu.efer = s->efer;
	max_tlb = 600000;
	tlb = mmap(NULL, max_tlb * sizeof(*tlb), PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
	memset(bucket, 0xff, sizeof(bucket));
	if (tlb == MAP_FAILED ||
	    mmap((void *)WINDOW, PHYS_FILE_BYTES, PROT_READ | PROT_WRITE,
		 MAP_SHARED | MAP_FIXED | MAP_NORESERVE, phys_file(),
		 0) == MAP_FAILED)
		die("no room for the machine's memory");
	/* Low addresses go through the page tables as well, but for this
	 * program's own at 0x60000000. */
	munmap((void *)0x10000, 0x60000000 - 0x10000);
	munmap((void *)0x68000000, 0x200000000 - 0x68000000);
	if (s->fb)
		mmu_device(s->fb, s->fb_size);
	sigaltstack(&ss, NULL);
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	sigaction(SIGILL, &sa, NULL);
}
