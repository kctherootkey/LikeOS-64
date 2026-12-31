// LikeOS -- what happens at a BUG() or a WARN(): the handler of their UD2
//
// See kernel/uapi/bug.h for how a site is made.  A site can be anywhere: in
// an NMI, with interrupts off, inside the console's own code, before there
// is a console or a per-CPU area.  So nothing here may assume any of these,
// and nothing here may be needed to print except kprintf(), which gives up
// the screen when this processor is already using it.  kprintf() itself, like
// most functions, reads the stack protector's value through GS: the boot
// processor can do that from the start, with GS at 0 and low memory mapped,
// the others from where ap_entry() has given them something to read.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/hal/lapic.h>
#include <kernel/io/console.h>
#include <kernel/ke/kallsyms.h>
#include <kernel/ke/modmap.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/smp.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/unwind.h>
#include <kernel/uapi/bug.h>

extern struct bug_entry __bug_table_start[], __bug_table_end[];
extern const uint8_t kernel_text_start[];

#define FRAME_RIP 17
#define FRAME_CS 18
#define FRAME_RFLAGS 19
#define FRAME_RSP 20
#define FRAME_SS 21

/* Reports going on, for each processor.  A second one inside the first is
 * from an interrupt, or from the code that prints; a third is a loop. */
static uint8_t report_depth[MAX_CPUS];
#define REPORT_DEPTH_MAX 2

/* The processor whose report is being printed, + 1; 0: none. */
static volatile uint32_t report_owner;
/* How often each has called report_begin(). */
static uint8_t report_nesting[MAX_CPUS];
/* Nothing is printed any more, and which processors have stopped. */
static volatile uint8_t report_over;
static volatile uint64_t report_stopped;
_Static_assert(MAX_CPUS <= 64, "report_stopped has a bit for each processor");
/* What an interrupt, and then an NMI, gets to stop the others. */
#define REPORT_STOP_MS 10
/* A report is on the serial line for a third of a second. */
#define REPORT_WAIT_MS 3000
/* A warning is not worth that: a processor that waits for this one to answer
 * an interrupt gives up after a second.  With interrupts on, and off. */
#define REPORT_WARNING_WAIT_MS 50
#define REPORT_WARNING_WAIT_OFF_MS 5
/* Warnings with registers and trace in one second; the others are a line. */
#define REPORT_FULL_WARNINGS 5

/* There was a warning. */
static volatile uint8_t kernel_warned;

__no_stack_protector uint32_t report_cpu(void)
{
	uint32_t cpu = read_gs_base_msr() ? this_cpu_id() : 0;

	return cpu < MAX_CPUS ? cpu : 0;
}

static __no_stack_protector void *entry_pointer(const int32_t *field)
{
	return (uint8_t *)(uintptr_t)field + *field;
}

/* Not sorted: a site's place in the table follows the order of the object
 * files, its code may be in one of several sections. */
static __no_stack_protector struct bug_entry *find_bug(uint64_t ip)
{
	for (struct bug_entry *e = __bug_table_start; e < __bug_table_end; e++)
		if ((uint64_t)entry_pointer(&e->addr) == ip)
			return e;
	return NULL;
}

/* PAUSE for so many microseconds, or until *done has all bits of `want'.  By
 * the time stamp counter, and by a count where that stands still. */
static __no_stack_protector void report_wait(uint32_t us,
					     const volatile uint64_t *done,
					     uint64_t want)
{
	uint64_t mhz = lapic_get_tsc_freq() / 1000000;
	uint64_t from = timer_rdtsc();
	uint64_t turns = us * 1000ULL;

	if (!mhz)
		mhz = 1000;
	while (timer_rdtsc() - from < us * mhz && turns--) {
		if (done && (__atomic_load_n(done, __ATOMIC_ACQUIRE) & want) ==
				    want)
			return;
		__asm__ volatile("pause" ::: "memory");
	}
}

__no_stack_protector void report_halt(void)
{
	__asm__ volatile("cli" ::: "memory");
	__atomic_fetch_or(&report_stopped, 1ULL << report_cpu(),
			  __ATOMIC_RELEASE);
	for (;;)
		__asm__ volatile("cli; hlt" ::: "memory");
}

__no_stack_protector int report_stopping(void)
{
	return report_over;
}

__no_stack_protector void report_stop_others(void)
{
	uint32_t online, me = report_cpu();
	uint64_t others = 0;

	report_over = 1;
	if (!read_gs_base_msr() || !sched_is_smp())
		return;
	online = percpu_get_online_count();
	for (uint32_t i = 0; i < online && i < MAX_CPUS; i++)
		if (i != me)
			others |= 1ULL << i;
	smp_halt_others();
	report_wait(REPORT_STOP_MS * 1000, &report_stopped, others);
	for (uint32_t i = 0; i < MAX_CPUS; i++) {
		percpu_t *cpu = (others & ~report_stopped) >> i & 1 ?
					percpu_get(i) :
					NULL;

		if (cpu)
			lapic_send_nmi(cpu->apic_id);
	}
	report_wait(REPORT_STOP_MS * 1000, &report_stopped, others);
}

/* 0: another processor's report did not come to an end in that time. */
static __no_stack_protector int report_acquire(uint32_t ms)
{
	uint32_t me = report_cpu() + 1;

	if (report_nesting[me - 1]++)
		return 1;
	/* (often enough to get in between two reports of the same one) */
	for (uint32_t i = 0; i < ms * 50; i++) {
		uint32_t none = 0;

		if (__atomic_compare_exchange_n(&report_owner, &none, me, 0,
						__ATOMIC_ACQUIRE,
						__ATOMIC_RELAXED) ||
		    none == me)
			return 1;
		if (report_over)
			report_halt();
		report_wait(20, NULL, 0);
	}
	return 0;
}

__no_stack_protector void report_begin(void)
{
	if (!report_acquire(REPORT_WAIT_MS))
		__atomic_store_n(&report_owner, report_cpu() + 1,
				 __ATOMIC_RELAXED);
}

__no_stack_protector void report_begin_warning(void)
{
	report_acquire(irqs_disabled() ? REPORT_WARNING_WAIT_OFF_MS :
					 REPORT_WARNING_WAIT_MS);
}

/* Is there still a full report in this second?  Then this is one. */
static __no_stack_protector int report_full(void)
{
	static uint64_t since;
	static uint32_t count;
	uint64_t hz = lapic_get_tsc_freq();
	uint64_t now = timer_rdtsc();

	if (now - since > (hz ? hz : 1000000000)) {
		since = now;
		count = 0;
	}
	if (count >= REPORT_FULL_WARNINGS)
		return 0;
	count++;
	return 1;
}

/* What __warn_printk() has decided for the rest of its report. */
static uint8_t report_begun_full[MAX_CPUS];

__no_stack_protector void report_end(void)
{
	uint32_t me = report_cpu() + 1;

	if (!report_nesting[me - 1] || --report_nesting[me - 1])
		return;
	__atomic_compare_exchange_n(&report_owner, &me, 0, 0, __ATOMIC_RELEASE,
				    __ATOMIC_RELAXED);
}

__no_stack_protector void report_who(void)
{
	task_t *cur = read_gs_base_msr() ? sched_current() : NULL;
	const char *taint = kernel_warned ? "Tainted: W" : "Not tainted";

	if (cur && cur->id != cur->tgid)
		kprintf("CPU: %u PID: %d TID: %d Comm: %s %s\n", report_cpu(),
			cur->tgid, cur->id, cur->comm[0] ? cur->comm : "(anon)",
			taint);
	else if (cur)
		kprintf("CPU: %u PID: %d Comm: %s %s\n", report_cpu(),
			cur->tgid, cur->comm[0] ? cur->comm : "(anon)", taint);
	else
		kprintf("CPU: %u, no task, %s\n", report_cpu(), taint);
}

__no_stack_protector void report_kernel(int moved)
{
	char id[MODMAP_ID_TEXT];
	struct modmap m;

	modmap_find(NULL, (uint64_t)kernel_text_start, &m);
	if (moved)
		kprintf("Kernel Offset: 0x%llx from 0x%llx (relocation range: 0x%llx-0x%llx)\n",
			(unsigned long long)m.bias, KERNEL_LINK_BASE,
			KERNEL_LINK_BASE,
			KERNEL_LINK_BASE + KERNEL_RANGE_BYTES - 1);
	kprintf("Build ID: %s\n", modmap_id_text(id, &m, 0));
}

__no_stack_protector void report_registers(const uint64_t *regs)
{
	static const struct {
		char name[4];
		uint8_t slot;
	} order[] = {
		{ "RAX", 14 }, { "RBX", 13 }, { "RCX", 12 }, { "RDX", 11 },
		{ "RSI", 10 }, { "RDI", 9 },  { "RBP", 8 },  { "R8 ", 7 },
		{ "R9 ", 6 },  { "R10", 5 },  { "R11", 4 },  { "R12", 3 },
		{ "R13", 2 },  { "R14", 1 },  { "R15", 0 },
	};
	uint64_t cr2, cr3, cr4;

	__asm__ volatile("mov %%cr2, %0" : "=r"(cr2));
	__asm__ volatile("mov %%cr3, %0" : "=r"(cr3));
	__asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
	kprintf("RSP: %04llx:%016llx EFLAGS: %08llx\n",
		(unsigned long long)regs[FRAME_SS],
		(unsigned long long)regs[FRAME_RSP],
		(unsigned long long)regs[FRAME_RFLAGS]);
	for (unsigned int i = 0; i < 15; i += 3)
		kprintf("%s: %016llx %s: %016llx %s: %016llx\n",
			order[i].name,
			(unsigned long long)regs[order[i].slot],
			order[i + 1].name,
			(unsigned long long)regs[order[i + 1].slot],
			order[i + 2].name,
			(unsigned long long)regs[order[i + 2].slot]);
	kprintf("CR2: %016llx CR3: %016llx CR4: %016llx\n",
		(unsigned long long)cr2, (unsigned long long)cr3,
		(unsigned long long)cr4);
}

__no_stack_protector void report_bug(const uint64_t *regs)
{
	const struct bug_entry *e = find_bug(regs[FRAME_RIP]);
	const char *cond = e ? entry_pointer(&e->cond) : "";

	if (e)
		kprintf("kernel BUG at %s:%u%s%s\n",
			(const char *)entry_pointer(&e->file), e->line,
			*cond ? ": " : "", cond);
}

static __no_stack_protector void report_warning(const struct bug_entry *e,
						uint32_t flags,
						const uint64_t *regs)
{
	const char *cond = entry_pointer(&e->cond);
	int full = flags & BUGFLAG_PRINTED ? report_begun_full[report_cpu()] :
					     report_full();

	/* With a message, __warn_printk() has drawn the line already. */
	if (full && !(flags & BUGFLAG_PRINTED))
		kprintf("------------[ cut here ]------------\n");
	kprintf("WARNING: %s:%u at %pS%s%s\n",
		(const char *)entry_pointer(&e->file), e->line,
		(void *)regs[FRAME_RIP], *cond ? ": " : "", cond);
	if (!full) {
		kernel_warned = 1;
		return;
	}
	report_who();
	kernel_warned = 1;
	kprintf("RIP: %04llx:%pS\n", (unsigned long long)regs[FRAME_CS],
		(void *)regs[FRAME_RIP]);
	report_registers(regs);
	show_trace_regs(regs);
	report_kernel(0);
	kprintf("---[ end trace ]---\n");
}

__no_stack_protector int handle_bug_trap(uint64_t *regs)
{
	uint64_t ip = regs[FRAME_RIP];
	struct bug_entry *e;
	uint32_t cpu, flags;
	int irqs_on, gs;

	/* UD2, read as the bytes 0F 0B: the address was just executed. */
	if (!kernel_text_address(ip) || !kernel_text_address(ip + 1) ||
	    *(const volatile uint16_t *)ip != 0x0b0f)
		return 0;
	e = find_bug(ip);
	if (!e)
		return 0;
	flags = e->flags;
	if (!(flags & BUGFLAG_WARNING)) {
		const char *cond = entry_pointer(&e->cond);

		/* The registers and the trace follow from the oops, and this
		 * line again, where it stays on the screen. */
		console_break_lock();
		report_begin();
		kprintf("------------[ cut here ]------------\n"
			"kernel BUG at %s:%u in %pS%s%s\n",
			(const char *)entry_pointer(&e->file), e->line,
			(void *)ip, *cond ? ": " : "", cond);
		return 0;
	}

	regs[FRAME_RIP] = ip + 2;
	if ((flags & BUGFLAG_ONCE) &&
	    ((flags & BUGFLAG_DONE) ||
	     (__atomic_fetch_or(&e->flags, BUGFLAG_DONE, __ATOMIC_RELAXED) &
	      BUGFLAG_DONE)))
		return 1;

	/* A report takes milliseconds.  If the warning came from code with
	 * interrupts on they are let in again meanwhile; the counter keeps
	 * this task on this processor. */
	gs = read_gs_base_msr() != 0;
	cpu = report_cpu();
	irqs_on = (regs[FRAME_RFLAGS] & (1ULL << 9)) && gs && !in_nmi();
	if (gs)
		percpu_preempt_disable();
	if (report_depth[cpu] < REPORT_DEPTH_MAX) {
		report_depth[cpu]++;
		if (irqs_on)
			__asm__ volatile("sti" ::: "memory");
		regs[FRAME_RIP] = ip;
		report_begin_warning();
		if (!(flags & BUGFLAG_PRINTED))
			console_hold_flush();
		report_warning(e, flags, regs);
		report_end();
		/* (here, where interrupts may be on) */
		console_release_flush();
		regs[FRAME_RIP] = ip + 2;
		if (irqs_on)
			__asm__ volatile("cli" ::: "memory");
		report_depth[cpu]--;
	} else if (flags & BUGFLAG_PRINTED) {
		console_release_flush();
	}
	/* what __warn_printk() has begun */
	if (flags & BUGFLAG_PRINTED) {
		report_end();
		if (gs)
			percpu_preempt_enable();
	}
	if (gs)
		percpu_preempt_enable();
	return 1;
}

__no_stack_protector void __warn_printk(const char *fmt, ...)
{
	va_list args;
	char line[200];
	size_t n = 0;
	int open;

	/* The rest of the report comes from the UD2 behind this call, with
	 * nothing of another processor's in between. */
	if (read_gs_base_msr())
		percpu_preempt_disable();
	report_begin_warning();
	console_hold_flush();
	report_begun_full[report_cpu()] = (uint8_t)report_full();
	if (report_begun_full[report_cpu()])
		kprintf("------------[ cut here ]------------\n");
	while (fmt[n])
		n++;
	open = !n || fmt[n - 1] != '\n';
	/* With its newline in one piece: somebody else may be printing. */
	if (open && n < sizeof(line) - 1) {
		for (size_t i = 0; i < n; i++)
			line[i] = fmt[i];
		line[n] = '\n';
		line[n + 1] = '\0';
		fmt = line;
		open = 0;
	}
	__builtin_va_start(args, fmt);
	kvprintf_log(fmt, args);
	__builtin_va_end(args);
	if (open)
		kprintf("\n");
}

int __warn_ratelimit(int *count)
{
	int n;

	if (__atomic_load_n(count, __ATOMIC_RELAXED) >= 10)
		return 0;
	n = __atomic_fetch_add(count, 1, __ATOMIC_RELAXED);
	if (n == 9)
		kprintf("The next warning is the last one shown from this place\n");
	return n < 10;
}
