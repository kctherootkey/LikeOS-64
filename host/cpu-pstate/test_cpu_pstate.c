/*
 * The request for the highest clock on made-up processors.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The kernel's console header brings types of its own. */
#define _KERNEL_CONSOLE_H_
#define _KERNEL_PERCPU_H_
#define _KERNEL_TYPES_H_
#define MAX_CPUS 64
static char log_line[256];
static int kprintf(const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(log_line, sizeof(log_line), fmt, ap);
	va_end(ap);
	return n;
}

struct msr {
	uint32_t nr;
	uint64_t val;
	int writable;
};

static struct cpu {
	const char *name;
	int intel, guest, hwp, eist, epb, counters;
	uint32_t family, model, max_leaf;
	uint32_t base_mhz, max_mhz; /* leaf 16h */
	struct msr msr[12];
} cpu;
static int writes;

#define PSTATE_FAKE_CPU
static void pstate_cpuid(uint32_t leaf, uint32_t *a, uint32_t *b, uint32_t *c,
			 uint32_t *d)
{
	*a = *b = *c = *d = 0;
	if (leaf == 0) {
		*a = cpu.max_leaf;
		*b = cpu.intel ? 0x756E6547 : 0x68747541;
		*d = cpu.intel ? 0x49656E69 : 0x69746E65;
		*c = cpu.intel ? 0x6C65746E : 0x444D4163;
	} else if (leaf == 1) {
		*a = (cpu.model & 0xF) << 4 | (cpu.model & 0xF0) << 12 |
		     (cpu.family & 0xF) << 8 | 3;
		*c = (uint32_t)cpu.eist << 7 | (uint32_t)cpu.guest << 31;
	} else if (leaf == 6) {
		*a = (uint32_t)cpu.hwp << 7 | (uint32_t)cpu.hwp << 10;
		*c = (uint32_t)cpu.epb << 3 | (uint32_t)cpu.counters;
	} else if (leaf == 0x16) {
		if (cpu.max_leaf < 0x16)
			abort();
		*a = cpu.base_mhz;
		*b = cpu.max_mhz;
	}
}

static struct msr *find(uint32_t nr)
{
	for (size_t i = 0; i < sizeof(cpu.msr) / sizeof(cpu.msr[0]); i++)
		if (cpu.msr[i].nr == nr)
			return &cpu.msr[i];
	printf("FAIL %s: there is no MSR %#x\n", cpu.name, nr);
	exit(1);
}

static uint64_t pstate_rdmsr(uint32_t nr)
{
	return find(nr)->val;
}

static void pstate_wrmsr(uint32_t nr, uint64_t val)
{
	struct msr *m = find(nr);

	if (!m->writable) {
		printf("FAIL %s: MSR %#x written\n", cpu.name, nr);
		exit(1);
	}
	m->val = val;
	writes++;
}

#include "../../kernel/hal/cpu_pstate.c"

static int failed, passed;

/* Runs the code on `c' and compares PERF_CTL (~0: must not be written). */
static void expect(struct cpu c, uint64_t perf_ctl, const char *in_log)
{
	uint64_t got = ~0ULL;
	int ok;

	for (int verbose = 1; verbose >= 0; verbose--) {
		cpu = c;
		writes = 0;
		if (verbose)
			log_line[0] = '\0';
		cpu_pstate_init(verbose);
	}
	for (size_t i = 0; i < sizeof(cpu.msr) / sizeof(cpu.msr[0]); i++)
		if (cpu.msr[i].nr == MSR_IA32_PERF_CTL)
			got = cpu.msr[i].val;
	ok = got == perf_ctl && (!in_log || strstr(log_line, in_log));
	printf("%s %-34s request %#llx, expected %#llx | %s", ok ? "ok  " : "FAIL",
	       c.name, (unsigned long long)got, (unsigned long long)perf_ctl,
	       log_line);
	ok ? passed++ : failed++;
}

static void clock_is(const char *what, uint64_t got, uint64_t want)
{
	int ok = got + 5 >= want && got <= want + 5;

	printf("%s %-34s %llu kHz, expected %llu\n", ok ? "ok  " : "FAIL", what,
	       (unsigned long long)got, (unsigned long long)want);
	ok ? passed++ : failed++;
}

static void is(const char *what, uint64_t got, uint64_t want)
{
	printf("%s %-34s %#llx, expected %#llx\n", got == want ? "ok  " : "FAIL",
	       what, (unsigned long long)got, (unsigned long long)want);
	got == want ? passed++ : failed++;
}

/* One timer interrupt of processor `n' after both counters went on. */
static void tick(uint32_t n, uint64_t aperf, uint64_t mperf)
{
	find(0xE8)->val += aperf;
	find(0xE7)->val += mperf;
	cpu_clock_tick(n);
}

static void clocks_reset(struct cpu c)
{
	memset(clock_samples, 0, sizeof(clock_samples));
	clock_counters = clock_no_turbo = clock_turbo_switch = 0;
	clock_legacy_khz = 0;
	cpu = c;
	cpu_pstate_init(0);
}

#define PLAT(max, min) ((uint64_t)(max) << 8 | (uint64_t)(min) << 40)
#define EIST_ON (1ULL << 16)
#define NO_TURBO (1ULL << 38)
#define COMMON(misc, ctl) { 0x1A0, misc, 1 }, { 0x199, ctl, 1 }, { 0x1B0, 6, 1 }
#define CPU(n, mod, leaf) .name = n, .intel = 1, .eist = 1, .epb = 1, \
	.family = 6, .model = mod, .max_leaf = leaf

int main(void)
{
	static const uint8_t core[] = {
		0x2A, 0x2D, 0x3A, 0x3E, 0x3C, 0x3F, 0x45, 0x46, 0x3D, 0x47,
		0x4F, 0x56, 0x4E, 0x5E, 0x55, 0x8E, 0x9E, 0xA5, 0xA6, 0x7D,
		0x7E, 0x6A, 0x6C, 0x8C, 0x8D, 0xA7, 0x8F, 0xCF, 0x5C, 0x7A
	};

	/* i5-1135G7 whose firmware hides HWP: 2.4 GHz, turbo 4.2 GHz. */
	expect((struct cpu){ CPU("Tiger Lake, HWP hidden", 0x8C, 0x1B),
			     .base_mhz = 2400, .max_mhz = 4200,
			     .msr = { COMMON(EIST_ON, 0x1800),
				      { 0xCE, PLAT(24, 4), 0 },
				      { 0x1AD, 0x26262A2A, 0 } } },
	       42 << 8, "ratio 42 requested (");
	/* EIST off, and turbo disengaged before: both are put right, the
	 * reserved bits stay. */
	expect((struct cpu){ CPU("Tiger Lake, EIST off", 0x8C, 0x1B),
			     .msr = { COMMON(0x1, 1ULL << 32 | 7ULL << 40 | 0x1800),
				      { 0xCE, PLAT(24, 4), 0 },
				      { 0x1AD, 0x26262A2A, 0 } } },
	       7ULL << 40 | 42 << 8, NULL);
	if (find(0x1A0)->val != (EIST_ON | 1) || find(0x1B0)->val != 0) {
		printf("FAIL EIST or the energy bias was not set\n");
		failed++;
	}
	expect((struct cpu){ CPU("Tiger Lake, firmware forbids turbo", 0x8C, 0x1B),
			     .msr = { COMMON(EIST_ON | NO_TURBO, 0x400),
				      { 0xCE, PLAT(24, 4), 0 },
				      { 0x1AD, 0x26262A2A, 0 } } },
	       24 << 8, "turbo disabled by the firmware");
	for (size_t i = 0; i < sizeof(core); i++) {
		expect((struct cpu){ CPU("a Core", core[i], 0x0D),
				     .msr = { COMMON(EIST_ON, 0x800),
					      { 0xCE, PLAT(26, 8), 0 },
					      { 0x1AD, 0x20202224, 0 } } },
		       0x24 << 8, NULL);
	}
	/* A Celeron: no turbo ratio above the normal one, or none at all. */
	expect((struct cpu){ CPU("Celeron", 0x3A, 0x0D),
			     .msr = { COMMON(EIST_ON, 0x800),
				      { 0xCE, PLAT(18, 8), 0 },
				      { 0x1AD, 0, 0 } } },
	       18 << 8, NULL);
	expect((struct cpu){ CPU("registers read as zero", 0x3A, 0x0D),
			     .msr = { COMMON(EIST_ON, 0x1100),
				      { 0xCE, 0, 0 }, { 0x1AD, 0, 0 } } },
	       0x1100, "ratio 0");
	/* i7-920: 20 x 133 MHz, turbo is requested as 21. */
	expect((struct cpu){ CPU("Nehalem", 0x1A, 0x0B),
			     .msr = { COMMON(EIST_ON, 12),
				      { 0xCE, PLAT(20, 12), 0 },
				      { 0x1AD, 0x15151516, 0 } } },
	       21, NULL);
	expect((struct cpu){ CPU("Westmere without turbo", 0x25, 0x0B),
			     .msr = { COMMON(EIST_ON | NO_TURBO, 9),
				      { 0xCE, PLAT(18, 9), 0 },
				      { 0x1AD, 0x15151516, 0 } } },
	       18, NULL);
	expect((struct cpu){ CPU("Nehalem-EX, no MSR 1ADh", 0x2E, 0x0B),
			     .msr = { COMMON(EIST_ON, 9),
				      { 0xCE, PLAT(17, 9), 0 } } },
	       18, NULL);
	/* T7300: ratio 10, voltage 0x23, the lowest state is 6 and 0x13. */
	expect((struct cpu){ CPU("Core 2", 0x0F, 0x0A),
			     .msr = { COMMON(EIST_ON, 0x613),
				      { 0x198, 0x06130A2300000613ULL, 0 } } },
	       0x0A23, "ratio 10");
	expect((struct cpu){ CPU("first Atom", 0x1C, 0x0A),
			     .msr = { COMMON(EIST_ON, 0x60F),
				      { 0x198, 0x060F0C1F0000060FULL, 0 } } },
	       0x0C1F, "ratio 12");
	/* Bay Trail: ratios 4..16, turbo 26; voltages 0x30..0x40, turbo 0x51. */
	expect((struct cpu){ CPU("Silvermont", 0x37, 0x0B),
			     .msr = { COMMON(EIST_ON, 0x430),
				      { 0x66A, 0x00100400, 0 },
				      { 0x66B, 0x00403000, 0 },
				      { 0x66C, 0x1A1A1A1A, 0 },
				      { 0x66D, 0x51515151, 0 } } },
	       26 << 8 | 0x51, NULL);
	expect((struct cpu){ CPU("Airmont without turbo", 0x4C, 0x0B),
			     .msr = { COMMON(EIST_ON | NO_TURBO, 0x430),
				      { 0x66A, 0x00100400, 0 },
				      { 0x66B, 0x00403000, 0 },
				      { 0x66C, 0x1A1A1A1A, 0 },
				      { 0x66D, 0x51515151, 0 } } },
	       16 << 8 | 0x40, NULL);
	expect((struct cpu){ CPU("Xeon Phi", 0x57, 0x0D),
			     .msr = { COMMON(EIST_ON, 0xA00),
				      { 0xCE, PLAT(13, 10), 0 },
				      { 0x1AD, 0x0F02, 0 } } },
	       15 << 8, NULL);
	/* Newer than the list: only CPUID may be asked. */
	expect((struct cpu){ CPU("unknown, new", 0x9A, 0x20),
			     .base_mhz = 2100, .max_mhz = 4700,
			     .msr = { COMMON(EIST_ON, 0x800) } },
	       47 << 8, "ratio 47");
	expect((struct cpu){ CPU("unknown, CPUID says nothing", 0x9A, 0x20),
			     .msr = { COMMON(EIST_ON, 0x800) } },
	       0xFF00, NULL);
	expect((struct cpu){ CPU("unknown, old", 0x4D, 0x0B),
			     .msr = { COMMON(EIST_ON, 0x800) } },
	       0xFF00, NULL);
	/* No MSR but the energy bias may be touched on these. */
	expect((struct cpu){ CPU("virtual machine with EIST", 0x8C, 0x1B),
			     .guest = 1, .msr = { { 0x1B0, 6, 1 } } },
	       ~0ULL, NULL);
	expect((struct cpu){ .name = "AMD", .family = 0xF, .model = 0x71,
			     .max_leaf = 0x10, .msr = { { 0, 0, 0 } } },
	       ~0ULL, "no HWP/EIST");
	/* HWP comes first, as before. */
	expect((struct cpu){ CPU("Skylake with HWP", 0x5E, 0x16), .hwp = 1,
			     .msr = { { 0x770, 0, 1 },
				      { 0x771, 0x0108181BULL << 0 | 0x24, 0 },
				      { 0x774, 0, 1 }, { 0x1A0, EIST_ON, 0 } } },
	       ~0ULL, "HWP enabled");

	/* The measured and the highest clock. */
	struct cpu tgl = { CPU("Tiger Lake", 0x8C, 0x1B), .counters = 1,
			   .base_mhz = 2400, .max_mhz = 4200,
			   .msr = { COMMON(EIST_ON, 0x1800),
				    { 0xCE, PLAT(24, 4), 0 },
				    { 0x1AD, 0x26262A2A, 0 },
				    { 0xE7, 1ULL << 50, 0 },
				    { 0xE8, 1ULL << 40, 0 } } };
	clocks_reset(tgl);
	clock_is("before the first interrupt", cpu_clock_khz(0, 2400000), 2400000);
	clock_is("highest, not known yet", cpu_clock_max_khz(0, 2400000), 2400000);
	tick(0, 0, 0);
	clock_is("after the first interrupt", cpu_clock_khz(0, 2400000), 2400000);
	clock_is("highest", cpu_clock_max_khz(0, 2400000), 4200000);
	tick(0, 38000000, 24000000);
	clock_is("turbo at 3.8 GHz", cpu_clock_khz(0, 2400000), 3800000);
	tick(0, 24000000, 24000000);
	clock_is("base clock", cpu_clock_khz(0, 2400000), 2400000);
	tick(0, 2000, 12000);
	clock_is("nearly idle at 400 MHz", cpu_clock_khz(0, 2400000), 400000);
	tick(0, 0, 0);
	clock_is("counters stood still", cpu_clock_khz(0, 2400000), 400000);
	find(0xE8)->val = 5;
	tick(0, 0, 24000000);
	clock_is("counter set back", cpu_clock_khz(0, 2400000), 400000);
	tick(0, 42000000, 24000000);
	clock_is("and running again", cpu_clock_khz(0, 2400000), 4200000);
	clock_is("another processor", cpu_clock_khz(63, 2400000), 2400000);
	cpu_clock_tick(64);
	clock_is("no such processor", cpu_clock_khz(64, 2400000), 2400000);
	clock_is("no such processor, highest", cpu_clock_max_khz(64, 1), 1);

	tgl.msr[0].val |= NO_TURBO;
	clocks_reset(tgl);
	tick(0, 0, 0);
	clock_is("highest, turbo forbidden", cpu_clock_max_khz(0, 1), 2400000);
	tgl.msr[0].val = EIST_ON;
	tgl.max_leaf = 0x0D;
	clocks_reset(tgl);
	tick(0, 0, 0);
	clock_is("highest, from the ratio", cpu_clock_max_khz(0, 1), 4200000);

	/* The firmware allows turbo only some time after the start, and takes
	 * it away again.  Every processor requests its own clock. */
	tgl.max_leaf = 0x1B;
	tgl.msr[0].val = EIST_ON | NO_TURBO;
	clocks_reset(tgl);
	for (int i = 0; i < 1000; i++)
		tick(0, 24, 24);
	is("request, turbo still off", find(0x199)->val, 24 << 8);
	clock_is("highest, turbo still off", cpu_clock_max_khz(0, 1), 2400000);
	find(0x1A0)->val = EIST_ON;
	log_line[0] = '\0';
	for (int i = 0; i < TURBO_CHECK_TICKS; i++)
		tick(0, 24, 24);
	is("request, turbo allowed", find(0x199)->val, 42 << 8);
	clock_is("highest, turbo allowed", cpu_clock_max_khz(0, 1), 4200000);
	is("logged", !!strstr(log_line, "turbo on, highest clock now 4200 MHz"), 1);
	find(0x199)->val = 24 << 8; /* the register of the next processor */
	for (int i = 0; i <= TURBO_CHECK_TICKS; i++)
		tick(1, 24, 24);
	is("request, second processor", find(0x199)->val, 42 << 8);
	writes = 0;
	for (int i = 0; i < 10 * TURBO_CHECK_TICKS; i++)
		tick(0, 24, 24);
	is("writes without a change", (uint64_t)writes, 0);
	find(0x1A0)->val = EIST_ON | NO_TURBO;
	for (int i = 0; i < TURBO_CHECK_TICKS; i++)
		tick(0, 24, 24);
	is("request, turbo off again", find(0x199)->val, 24 << 8);

	/* The same with HWP: the capabilities name the new maximum. */
	clocks_reset((struct cpu){ CPU("HWP", 0x8C, 0x1B), .hwp = 1,
				   .base_mhz = 2400, .max_mhz = 4200,
				   .msr = { { 0x770, 0, 1 }, { 0x774, 0, 1 },
					    { 0x771, 0x1818, 0 },
					    { 0x1A0, EIST_ON | NO_TURBO, 0 } } });
	for (int i = 0; i <= TURBO_CHECK_TICKS; i++)
		cpu_clock_tick(0);
	find(0x771)->val = 0x182A;
	find(0x1A0)->val = EIST_ON;
	for (int i = 0; i < TURBO_CHECK_TICKS; i++)
		cpu_clock_tick(0);
	is("HWP request, turbo allowed", find(0x774)->val, 0x2A18);
	clock_is("HWP highest", cpu_clock_max_khz(0, 1), 4200000);

	/* A virtual machine: the counters must not be read. */
	clocks_reset((struct cpu){ CPU("virtual machine", 0x8C, 0x0D),
				   .guest = 1, .counters = 1,
				   .msr = { { 0x1B0, 6, 1 } } });
	cpu_clock_tick(0);
	cpu_clock_tick(0);
	clock_is("virtual machine", cpu_clock_khz(0, 2400000), 2400000);
	clock_is("virtual machine, highest", cpu_clock_max_khz(0, 2400000), 2400000);

	printf("%d passed, %d failed\n", passed, failed);
	return failed != 0;
}
