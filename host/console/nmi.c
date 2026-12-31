/*
 * A message printed from an NMI: the console's locks (kernel/io/console.c)
 * with an interruption after every single instruction of a print.
 *
 * The processor's trap flag stops this program behind each instruction; at
 * the chosen one the handler prints a message of its own, as an NMI or a
 * machine check would.  It must come back, and its message must have reached
 * the screen or the log.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#define _GNU_SOURCE
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ucontext.h>

#define MAX_CPUS 64
#define KLOG_BUF_SIZE 4096
#define TF 0x100

static unsigned long checks, failures;
#define CHECK(c, ...)                                                       \
	do {                                                                \
		checks++;                                                   \
		if (!(c) && ++failures < 20) {                              \
			printf("FAIL line %d, step %ld: ", __LINE__, stop); \
			printf(__VA_ARGS__);                                \
			printf("\n");                                       \
		}                                                           \
	} while (0)

static long stop; /* the instruction to interrupt behind */

/* ---- what console.c needs ---------------------------------------------- */
typedef struct {
	volatile uint32_t locked;
} spinlock_t;
#define SPINLOCK_INIT(name) { 0 }
typedef struct {
	uint32_t cpu_id;
} percpu_t;
static percpu_t cpu_area = { 5 };
static int percpu_there;

static percpu_t *this_cpu_early(void)
{
	return percpu_there ? &cpu_area : NULL;
}
static int spin_trylock(spinlock_t *l)
{
	return !__atomic_exchange_n(&l->locked, 1, __ATOMIC_ACQUIRE);
}
static void spin_lock(spinlock_t *l)
{
	for (long n = 0; !spin_trylock(l); n++) {
		if (n < 200000)
			continue;
		printf("FAIL step %ld: waits for ever for its own lock\n", stop);
		exit(1);
	}
}
static void spin_unlock(spinlock_t *l)
{
	__atomic_store_n(&l->locked, 0, __ATOMIC_RELEASE);
}
static uint64_t local_irq_save(void)
{
	return 0;
}
static void local_irq_restore(uint64_t flags)
{
	(void)flags;
}
static __attribute__((unused)) void spin_lock_irqsave(spinlock_t *l,
						      uint64_t *flags)
{
	*flags = local_irq_save();
	spin_lock(l);
}
static __attribute__((unused)) void spin_unlock_irqrestore(spinlock_t *l,
							   uint64_t flags)
{
	spin_unlock(l);
	local_irq_restore(flags);
}

typedef struct {
	char *buffer;
	size_t size;
	size_t pos;
} string_buffer_t;

static int kvprintf_to_buffer(const char *format, va_list args,
			      string_buffer_t *sb)
{
	(void)args;
	while (*format && sb->pos + 1 < sb->size)
		sb->buffer[sb->pos++] = *format++;
	return (int)sb->pos;
}

/* The screen: it counts the messages, and must not be drawn on twice at a
 * time. */
static volatile int drawing, drawn_nmi, broken;
static int kvprintf(const char *format, va_list args)
{
	(void)args;
	CHECK(!drawing || broken, "drawn into a drawing");
	drawing++;
	if (*format == 'N')
		drawn_nmi++;
	drawing--;
	return 1;
}
static void fb_flush_dirty_regions(void)
{
}
static void usbserial_log_write(const char *s, uint32_t n)
{
	(void)s;
	(void)n;
}

#include "cut.h"

/* ---- the test ------------------------------------------------------------ */
static int print(const char *format, ...)
{
	va_list args;
	int r;

	va_start(args, format);
	r = kvprintf_log(format, args);
	va_end(args);
	return r;
}

static long step;
static int last_words, reached;
static sigjmp_buf halted;

static int logged_nmi(void)
{
	return memchr(g_klog_buffer, 'N', g_klog_head) != NULL;
}

static void on_step(int sig, siginfo_t *si, void *ctx)
{
	(void)sig;
	(void)si;
	if (step++ != stop)
		return;
	((ucontext_t *)ctx)->uc_mcontext.gregs[REG_EFL] &= ~TF;
	reached = 1;
	if (last_words) {
		/* A panic: it does not come back. */
		broken = 1;
		console_break_lock();
		print("NMI");
		CHECK(drawn_nmi == 1, "the last words are not on the screen");
		CHECK(logged_nmi(), "the last words are not in the log");
		siglongjmp(halted, 1);
	}
	print("NMI");
	CHECK(drawn_nmi == 1 || logged_nmi(), "the message is lost");
}

static void trap_on(void)
{
	__asm__ volatile("pushfq; orq $0x100, (%%rsp); popfq" ::: "cc", "memory");
}
static void trap_off(void)
{
	__asm__ volatile("pushfq; andq $~0x100, (%%rsp); popfq" ::: "cc",
			 "memory");
}

static void all_free(void)
{
	CHECK(!console_lock.locked && !g_klog_lock.locked, "a lock is left");
	CHECK(!console_lock_is_mine() && !klog_lock_is_mine(),
	      "still said to be in there");
}

/* A print, interrupted behind its instruction number `stop'. */
static void one(int taken_elsewhere)
{
	step = 0;
	reached = drawn_nmi = drawing = broken = 0;
	g_klog_head = g_klog_count = 0;
	console_lock.locked = taken_elsewhere;
	if (!sigsetjmp(halted, 1)) {
		trap_on();
		print("a line");
		trap_off();
	}
	all_free();
}

int main(void)
{
	struct sigaction sa = { .sa_sigaction = on_step, .sa_flags = SA_SIGINFO };
	long steps = 0;

	sigaction(SIGTRAP, &sa, NULL);
	for (percpu_there = 0; percpu_there < 2; percpu_there++) {
		for (last_words = 0; last_words < 2; last_words++) {
			for (stop = 0;; stop++) {
				one(0);
				if (!reached)
					break;
			}
			CHECK(stop > 100, "only %ld instructions", stop);
			steps += stop;
		}
		/* Another processor has the lock, and was stopped with it. */
		last_words = 1;
		stop = 2000;
		one(1);
		CHECK(reached, "the wait was not interrupted");
	}
	printf("console, NMI: %ld interruptions, %lu checks, %lu failed\n", steps,
	       checks, failures);
	return failures != 0;
}
