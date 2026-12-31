// LikeOS CPU P-state / HWP configuration
//
// Requests maximum-performance frequency behavior so the core does not linger
// in a low idle P-state.  On real hardware (measured on a Lenovo: core at 51%
// of base frequency even at boot) the firmware governor ramps erratically,
// producing "output starts slow then suddenly speeds up" and command timings
// that vary 3x run-to-run.  A balanced (idle-low) policy still leaves visible
// ramp gaps, so we pin the energy-performance preference to maximum.
// Hypervisors expose a fixed vCPU clock and never show this.
//
// Two mechanisms, newest first:
//   1. HWP (Skylake 2015+): enable IA32_PM_ENABLE, set IA32_HWP_REQUEST with
//      EPP=0 (max performance).  The hardware picks the frequency up to the
//      advertised highest, ramping hard under load.
//   2. Legacy Enhanced SpeedStep (Intel without HWP, or with HWP hidden by the
//      firmware): enable EIST in IA32_MISC_ENABLE and request the highest
//      ratio via IA32_PERF_CTL.  It has to be a ratio the processor has: one
//      beyond its range is not lowered to the maximum everywhere, a Tiger
//      Lake then stays at its base clock.  Where the ratio is found, and which
//      bits of the request it goes to, depends on the model: legacy_request().
//
// The legacy path is gated on GenuineIntel + EIST and on not running under a
// hypervisor, whose virtual processors may lack the MSRs of the model they
// claim to be and have no clock to set.  There is no #GP fixup handler in this
// kernel, so every rdmsr/wrmsr here must be one that CPUID guarantees exists.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/hal/cpu_pstate.h>
#include <kernel/io/console.h>
#include <kernel/ke/percpu.h> /* MAX_CPUS */

// Intel thermal/power MSRs
#define MSR_PLATFORM_INFO 0x0CE
#define MSR_IA32_MPERF 0x0E7
#define MSR_IA32_APERF 0x0E8
#define MSR_IA32_PERF_STATUS 0x198
#define MSR_IA32_MISC_ENABLE 0x1A0
#define MSR_IA32_PERF_CTL 0x199
#define MSR_TURBO_RATIO_LIMIT 0x1AD
#define MSR_ATOM_CORE_RATIOS 0x66A
#define MSR_ATOM_CORE_VIDS 0x66B
#define MSR_ATOM_CORE_TURBO_RATIOS 0x66C
#define MSR_ATOM_CORE_TURBO_VIDS 0x66D
#define MSR_IA32_ENERGY_PERF_BIAS 0x1B0
#define MSR_IA32_PM_ENABLE 0x770
#define MSR_IA32_HWP_CAPABILITIES 0x771
#define MSR_IA32_HWP_REQUEST 0x774

#define MISC_ENABLE_EIST (1ULL << 16) // IA32_MISC_ENABLE: Enhanced SpeedStep enable
#define MISC_ENABLE_TURBO_DISABLE (1ULL << 38) // set by the firmware: no turbo
#define PERF_CTL_TURBO_DISENGAGE (1ULL << 32) // IA32_PERF_CTL: 1 = disable turbo

#ifndef PSTATE_FAKE_CPU /* a host test brings its own processor */
static inline void pstate_cpuid(uint32_t leaf, uint32_t *a, uint32_t *b,
				uint32_t *c, uint32_t *d)
{
	__asm__ volatile("cpuid"
			 : "=a"(*a), "=b"(*b), "=c"(*c), "=d"(*d)
			 : "a"(leaf), "c"(0));
}

static inline uint64_t pstate_rdmsr(uint32_t msr)
{
	uint32_t lo, hi;
	__asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
	return ((uint64_t)hi << 32) | lo;
}

static inline void pstate_wrmsr(uint32_t msr, uint64_t val)
{
	__asm__ volatile("wrmsr" ::"c"(msr), "a"((uint32_t)val),
			 "d"((uint32_t)(val >> 32)));
}
#endif

// True if CPUID vendor string is "GenuineIntel".
static int cpu_is_intel(void)
{
	uint32_t a, b, c, d;
	pstate_cpuid(0, &a, &b, &c, &d);
	return b == 0x756E6547 /* "Genu" */ && d == 0x49656E69 /* "ineI" */ &&
	       c == 0x6C65746E /* "ntel" */;
}

/* How a processor without HWP is asked for its highest clock. */
enum legacy_kind {
	LEGACY_UNKNOWN, /* CPUID leaf 16h, if it has that, tells the maximum */
	LEGACY_CORE2, /* request = ratio and voltage, given by PERF_STATUS */
	LEGACY_NEHALEM, /* the ratio is in the low byte of the request */
	LEGACY_NEHALEM_EX, /* ... and there is no register of turbo limits */
	LEGACY_CORE, /* Sandy Bridge and later: ratio in bits 15:8 */
	LEGACY_SILVERMONT, /* ... with a voltage in the low byte */
	LEGACY_PHI, /* ... with another layout of the turbo limits */
};

static enum legacy_kind legacy_kind(uint32_t family, uint32_t model)
{
	if (family != 6)
		return LEGACY_UNKNOWN;
	switch (model) {
	case 0x0F: /* Core 2 */
	case 0x16:
	case 0x17:
	case 0x1D:
	case 0x1C: /* the first Atoms */
	case 0x26:
	case 0x27:
	case 0x35:
	case 0x36:
		return LEGACY_CORE2;
	case 0x1A: /* Nehalem, Westmere */
	case 0x1E:
	case 0x1F:
	case 0x25:
	case 0x2C:
		return LEGACY_NEHALEM;
	case 0x2E:
	case 0x2F:
		return LEGACY_NEHALEM_EX;
	case 0x2A: /* Sandy Bridge */
	case 0x2D:
	case 0x3A: /* Ivy Bridge */
	case 0x3E:
	case 0x3C: /* Haswell */
	case 0x3F:
	case 0x45:
	case 0x46:
	case 0x3D: /* Broadwell */
	case 0x47:
	case 0x4F:
	case 0x56:
	case 0x4E: /* Skylake */
	case 0x5E:
	case 0x55:
	case 0x8E: /* Kaby, Coffee, Whiskey, Amber Lake */
	case 0x9E:
	case 0xA5: /* Comet Lake */
	case 0xA6:
	case 0x7D: /* Ice Lake */
	case 0x7E:
	case 0x6A:
	case 0x6C:
	case 0x8C: /* Tiger Lake */
	case 0x8D:
	case 0xA7: /* Rocket Lake */
	case 0x8F: /* Sapphire, Emerald Rapids */
	case 0xCF:
	case 0x5C: /* Goldmont, Goldmont Plus */
	case 0x7A:
		return LEGACY_CORE;
	case 0x37: /* Silvermont, Airmont */
	case 0x4C:
		return LEGACY_SILVERMONT;
	case 0x57: /* Xeon Phi */
	case 0x85:
		return LEGACY_PHI;
	default:
		return LEGACY_UNKNOWN;
	}
}

/* For a processor nothing is known about: far more than it can do.  Many take
 * that as their maximum, and the others at least leave the lowest clocks. */
#define LEGACY_REQUEST_ANY 0xFF00

/* The value for the low 16 bits of IA32_PERF_CTL which requests the highest
 * clock, 0 when the registers do not tell it.  Without turbo that is the highest one below
 * it.  *ratio: the same as a multiple of the bus clock, for the log. */
static uint32_t legacy_request(enum legacy_kind kind, int turbo,
			       uint32_t *ratio)
{
	uint32_t a, b, c, d, max, top;
	uint64_t v;

	*ratio = 0;
	switch (kind) {
	case LEGACY_CORE2:
		/* The highest state's own request value, in the upper half. */
		v = pstate_rdmsr(MSR_IA32_PERF_STATUS);
		*ratio = (uint32_t)(v >> 40) & 0x1F;
		return *ratio ? (uint32_t)(v >> 32) & 0xFFFF : 0;
	case LEGACY_NEHALEM:
	case LEGACY_NEHALEM_EX:
		/* The step above the highest normal ratio means "turbo". */
		max = (uint32_t)(pstate_rdmsr(MSR_PLATFORM_INFO) >> 8) & 0xFF;
		top = kind == LEGACY_NEHALEM_EX ?
			      0xFF :
			      (uint32_t)pstate_rdmsr(MSR_TURBO_RATIO_LIMIT) &
				      0xFF;
		*ratio = max && turbo && top > max ? max + 1 : max;
		return *ratio;
	case LEGACY_CORE:
	case LEGACY_PHI:
		max = (uint32_t)(pstate_rdmsr(MSR_PLATFORM_INFO) >> 8) & 0xFF;
		v = pstate_rdmsr(MSR_TURBO_RATIO_LIMIT);
		top = (uint32_t)(kind == LEGACY_PHI ? v >> 8 : v) & 0xFF;
		*ratio = turbo && top > max ? top : max;
		return *ratio << 8;
	case LEGACY_SILVERMONT:
		max = (uint32_t)(pstate_rdmsr(MSR_ATOM_CORE_RATIOS) >> 16) &
		      0x7F;
		top = (uint32_t)pstate_rdmsr(MSR_ATOM_CORE_TURBO_RATIOS) & 0x7F;
		if (turbo && top > max) {
			*ratio = top;
			v = pstate_rdmsr(MSR_ATOM_CORE_TURBO_VIDS);
		} else {
			*ratio = max;
			v = pstate_rdmsr(MSR_ATOM_CORE_VIDS) >> 16;
		}
		return *ratio ? *ratio << 8 | ((uint32_t)v & 0x7F) : 0;
	default:
		/* Base and maximum clock in MHz; the bus clock is 100. */
		pstate_cpuid(0, &a, &b, &c, &d);
		if (a < 0x16)
			return LEGACY_REQUEST_ANY;
		pstate_cpuid(0x16, &a, &b, &c, &d);
		max = (a & 0xFFFF) / 100;
		top = (b & 0xFFFF) / 100;
		*ratio = turbo && top > max ? top : max;
		if (!*ratio || *ratio > 0xFF) {
			*ratio = 0;
			return LEGACY_REQUEST_ANY;
		}
		return *ratio << 8;
	}
}

/* Two counters run while the processor is awake: MPERF at the rate of the time
 * stamp counter, APERF at the real clock.  What they gained since the last
 * timer interrupt gives the clock in between. */
#define CLOCK_SHIFT 20 /* fraction bits of the ratio APERF : MPERF */

static struct clock_sample {
	uint64_t aperf, mperf;
	uint32_t ratio; /* 0 = not measured yet */
	uint32_t max_khz; /* 0 = not known */
	int started;
	uint32_t ticks; /* until the turbo switch is looked at again */
	int no_turbo; /* how it was then, -1 = not looked at yet */
} __attribute__((aligned(64))) clock_samples[MAX_CPUS];

static int clock_counters; /* the processor has APERF and MPERF */
static int clock_no_turbo; /* switched off by the firmware */
static int clock_turbo_switch; /* the processor has that switch */
static uint32_t clock_legacy_khz; /* the ratio requested without HWP */

/* The highest clock of the processor this runs on.  They can differ. */
static uint32_t clock_read_max(void)
{
	uint32_t a, b, c, d;

	pstate_cpuid(0, &a, &b, &c, &d);
	if (a >= 0x16) {
		pstate_cpuid(0x16, &a, &b, &c, &d);
		a &= 0xFFFF; /* base clock in MHz */
		b &= 0xFFFF; /* maximum clock in MHz */
		if (clock_no_turbo && a)
			return a * 1000;
		if (b)
			return b * 1000;
	}
	return clock_legacy_khz;
}

/* Some firmware starts the system with turbo switched off and allows it later,
 * a minute after power-on or with the charger plugged in, without telling
 * anybody.  The highest clock is requested again then.  Reading the switch is
 * slow, once in this many timer interrupts is enough: about a second. */
#define TURBO_CHECK_TICKS 200

static void turbo_check(uint32_t cpu, struct clock_sample *s)
{
	uint32_t before = s->max_khz;
	int off;

	if (!clock_turbo_switch || ++s->ticks < TURBO_CHECK_TICKS)
		return;
	s->ticks = 0;
	off = !!(pstate_rdmsr(MSR_IA32_MISC_ENABLE) &
		 MISC_ENABLE_TURBO_DISABLE);
	if (off == s->no_turbo)
		return;
	s->no_turbo = off;
	cpu_pstate_init(0);
	__atomic_store_n(&s->max_khz, clock_read_max(), __ATOMIC_RELAXED);
	if (cpu == 0 && s->max_khz != before)
		kprintf("cpu_pstate: the firmware switched turbo %s, highest clock now %u MHz\n",
			off ? "off" : "on", s->max_khz / 1000);
}

void cpu_clock_tick(uint32_t cpu)
{
	struct clock_sample *s;
	uint64_t aperf, mperf, da, dm;

	if (cpu >= MAX_CPUS)
		return;
	s = &clock_samples[cpu];
	if (!s->started) {
		s->no_turbo = -1;
		__atomic_store_n(&s->max_khz, clock_read_max(),
				 __ATOMIC_RELAXED);
	}
	turbo_check(cpu, s);
	if (clock_counters) {
		aperf = pstate_rdmsr(MSR_IA32_APERF);
		mperf = pstate_rdmsr(MSR_IA32_MPERF);
		da = aperf - s->aperf;
		dm = mperf - s->mperf;
		s->aperf = aperf;
		s->mperf = mperf;
		/* Out of range after a counter was set back. */
		if (s->started && dm && !(da >> (63 - CLOCK_SHIFT)) &&
		    da >> 4 < dm)
			__atomic_store_n(&s->ratio,
					 (uint32_t)((da << CLOCK_SHIFT) / dm),
					 __ATOMIC_RELAXED);
	}
	s->started = 1;
}

uint64_t cpu_clock_khz(uint32_t cpu, uint64_t base_khz)
{
	uint32_t ratio = 0;

	if (cpu < MAX_CPUS)
		ratio = __atomic_load_n(&clock_samples[cpu].ratio,
					__ATOMIC_RELAXED);
	return ratio ? (base_khz * ratio) >> CLOCK_SHIFT : base_khz;
}

uint64_t cpu_clock_max_khz(uint32_t cpu, uint64_t base_khz)
{
	uint32_t max = 0;

	if (cpu < MAX_CPUS)
		max = __atomic_load_n(&clock_samples[cpu].max_khz,
				      __ATOMIC_RELAXED);
	return max ? max : base_khz;
}

void cpu_pstate_init(int verbose)
{
	uint32_t a, b, c, d;

	// What a hypervisor says about clocks is not to be relied on.
	pstate_cpuid(1, &a, &b, &c, &d);
	int is_guest = (c >> 31) & 1;

	// CPUID leaf 6 (thermal and power management)
	pstate_cpuid(6, &a, &b, &c, &d);
	(void)b;
	(void)d;
	int has_hwp = (a >> 7) & 1; // EAX[7]  = HWP
	int has_epp = (a >> 10) & 1; // EAX[10] = HWP Energy-Performance Preference
	int has_epb = (c >> 3) & 1; // ECX[3]  = IA32_ENERGY_PERF_BIAS

	clock_counters = (c & 1) && !is_guest; // ECX[0] = APERF and MPERF

	// -- Modern path: Hardware-managed P-states ------------------------------
	if (has_hwp) {
		// Enable HWP for this logical processor (a one-way latch on real HW).
		pstate_wrmsr(MSR_IA32_PM_ENABLE, 1);

		uint64_t cap = pstate_rdmsr(MSR_IA32_HWP_CAPABILITIES);
		uint8_t highest = (uint8_t)(cap & 0xFF); // max (turbo) perf level
		uint8_t guaranteed =
			(uint8_t)((cap >> 8) & 0xFF); // base (P1) perf level

		// IA32_HWP_REQUEST: [7:0]=Minimum [15:8]=Maximum [23:16]=Desired
		// [31:24]=EPP.  Minimum=guaranteed keeps a high floor, Maximum=highest
		// allows turbo, Desired=0 lets the HW pick up to Maximum, EPP=0 (bits
		// stay clear) biases hard toward performance -> immediate ramp.
		uint64_t req = (uint64_t)guaranteed | ((uint64_t)highest << 8);
		pstate_wrmsr(MSR_IA32_HWP_REQUEST, req);

		// If EPP isn't wired into HWP_REQUEST, the legacy EPB knob sets bias.
		if (!has_epp && has_epb)
			pstate_wrmsr(MSR_IA32_ENERGY_PERF_BIAS, 0);

		if (verbose)
			kprintf("cpu_pstate: HWP enabled, EPP=0 max-perf (perf %u..%u, EPP %s)\n",
				guaranteed, highest, has_epp ? "native" : "via EPB");
		if (!is_guest && cpu_is_intel()) {
			clock_no_turbo = !!(pstate_rdmsr(MSR_IA32_MISC_ENABLE) &
					    MISC_ENABLE_TURBO_DISABLE);
			clock_turbo_switch = 1;
		}
		return;
	}

	// -- Legacy path: Enhanced SpeedStep on GenuineIntel ---------------------
	// CPUID.01H:ECX[7] = EIST.  Gate on Intel + EIST so we only touch
	// IA32_MISC_ENABLE / IA32_PERF_CTL where they are guaranteed to exist.
	pstate_cpuid(1, &a, &b, &c, &d);
	int has_eist = (c >> 7) & 1;

	if (cpu_is_intel() && has_eist && !is_guest) {
		uint32_t family = (a >> 8) & 0xF;
		uint32_t model = ((a >> 4) & 0xF) | ((a >> 12) & 0xF0);

		// Enable EIST if the firmware left it off (may be locked; then this
		// write is silently ignored, which is fine).
		uint64_t misc = pstate_rdmsr(MSR_IA32_MISC_ENABLE);
		if (!(misc & MISC_ENABLE_EIST))
			pstate_wrmsr(MSR_IA32_MISC_ENABLE,
				     misc | MISC_ENABLE_EIST);

		// Request the highest ratio; how many cores are awake and how warm
		// it is still decide what the hardware gives.  The turbo-disengage
		// bit is cleared so turbo stays available.  When the registers name no
		// ratio at all the firmware's choice stays.
		int turbo = !(misc & MISC_ENABLE_TURBO_DISABLE);
		uint32_t ratio;
		enum legacy_kind kind = legacy_kind(family, model);
		uint32_t request = legacy_request(kind, turbo, &ratio);

		clock_no_turbo = !turbo;
		clock_turbo_switch = 1;
		if (kind == LEGACY_CORE) // the others count in other steps
			clock_legacy_khz = ratio * 100000;

		if (request) {
			uint64_t pctl = pstate_rdmsr(MSR_IA32_PERF_CTL);

			pctl = (pctl & ~0xFFFFULL &
				~PERF_CTL_TURBO_DISENGAGE) |
			       request;
			pstate_wrmsr(MSR_IA32_PERF_CTL, pctl);
		}

		if (has_epb)
			pstate_wrmsr(MSR_IA32_ENERGY_PERF_BIAS, 0);

		if (verbose)
			kprintf("cpu_pstate: EIST, model %#x, ratio %u requested%s%s\n",
				model, ratio,
				turbo ? "" : ", turbo disabled by the firmware",
				has_epb ? " (EPB=performance)" : "");
		return;
	}

	// -- No controllable P-states (hypervisor fixed clock, AMD, or older) ----
	// Bias to performance via EPB when available; otherwise nothing to do.
	if (has_epb)
		pstate_wrmsr(MSR_IA32_ENERGY_PERF_BIAS, 0);
	if (verbose)
		kprintf("cpu_pstate: no HWP/EIST%s\n",
			has_epb ? " (EPB set to performance)" :
				  " (nothing to tune)");
}
