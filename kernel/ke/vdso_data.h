/*
 * The page of kernel data the vDSO reads (the vvar page), and the
 * arithmetic both sides share.
 *
 * The page is mapped read-only into every process, directly below the vDSO
 * image.  The kernel publishes the clock's parameters there under a sequence
 * counter; the vDSO turns a TSC reading into the time with exactly the
 * functions below, which are also what the kernel's own clock uses
 * (kernel/ke/timer.c), so a time read either way is the same time.
 *
 * Self-contained: built into the kernel, into the vDSO and into the host
 * harness (host/vdso), so it uses nothing but compiler built-in types.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _KERNEL_KE_VDSO_DATA_H
#define _KERNEL_KE_VDSO_DATA_H

typedef __UINT32_TYPE__ vd_u32;
typedef __UINT64_TYPE__ vd_u64;
typedef __INT64_TYPE__ vd_s64;

/* Syscall numbers the vDSO falls back on (kernel/ke/syscall.h; the kernel
 * side checks they agree). */
#define VDSO_SYS_GETTIMEOFDAY 216
#define VDSO_SYS_TIME 215
#define VDSO_SYS_CLOCK_GETTIME 272
#define VDSO_SYS_CLOCK_GETRES 273
#define VDSO_SYS_GETCPU 446

/* Clock ids the vDSO answers itself; any other takes the syscall. */
#define VDSO_CLOCK_REALTIME 0
#define VDSO_CLOCK_MONOTONIC 1
#define VDSO_CLOCK_MONOTONIC_RAW 4
#define VDSO_CLOCK_REALTIME_COARSE 5
#define VDSO_CLOCK_MONOTONIC_COARSE 6
#define VDSO_CLOCK_BOOTTIME 7

/* How the vDSO learns the current processor (cpu_mode). */
#define VDSO_CPU_SYSCALL 0 /* neither instruction: ask the kernel */
#define VDSO_CPU_RDTSCP 1 /* RDTSCP's ECX: IA32_TSC_AUX */
#define VDSO_CPU_RDPID 2 /* RDPID: IA32_TSC_AUX */

/* The wall clock's slew rate: parts per million. */
#define VDSO_RT_SLEW_PPM 500ULL

/* The clock's parameters, as one published snapshot. */
struct vdso_time {
	/* Nonzero: the TSC is not the clock (or not yet), so every time
	 * query takes the syscall. */
	vd_u32 fallback;
	vd_u32 cpu_mode; /* VDSO_CPU_* */
	vd_u64 tsc_hz;
	vd_u64 base_cycles; /* TSC at base_us */
	vd_u64 base_us; /* monotonic microseconds at base_cycles */
	vd_u64 boot_epoch; /* wall-clock seconds at boot */
	vd_s64 rt_adj_ns; /* wall-clock correction */
	vd_s64 rt_slew_ns; /* still being slewed in, signed */
	vd_u64 rt_slew_start_ns; /* monotonic, when the slew began */
	vd_u64 res_ns; /* clock_getres() */
};

/* The vvar page: the snapshot under a sequence counter, odd while the
 * kernel is writing it. */
struct vdso_data {
	vd_u32 seq;
	vd_u32 pad;
	struct vdso_time t;
};

/* Writer side.  The caller serialises writers. */
static inline void vdso_write_begin(struct vdso_data *d)
{
	__atomic_store_n(&d->seq, d->seq + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
}

static inline void vdso_write_end(struct vdso_data *d)
{
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&d->seq, d->seq + 1, __ATOMIC_RELEASE);
}

/* Reader side: a consistent copy of the snapshot, whatever the writer is
 * doing meanwhile. */
static inline void vdso_read(const struct vdso_data *d, struct vdso_time *out)
{
	vd_u32 seq;

	for (;;) {
		seq = __atomic_load_n(&d->seq, __ATOMIC_ACQUIRE);
		if (seq & 1) {
			__asm__ volatile("pause" ::: "memory");
			continue;
		}
		/* Field by field through volatile: the copy must really be
		 * made between the two counter reads. */
		const volatile struct vdso_time *s = &d->t;

		out->fallback = s->fallback;
		out->cpu_mode = s->cpu_mode;
		out->tsc_hz = s->tsc_hz;
		out->base_cycles = s->base_cycles;
		out->base_us = s->base_us;
		out->boot_epoch = s->boot_epoch;
		out->rt_adj_ns = s->rt_adj_ns;
		out->rt_slew_ns = s->rt_slew_ns;
		out->rt_slew_start_ns = s->rt_slew_start_ns;
		out->res_ns = s->res_ns;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&d->seq, __ATOMIC_RELAXED) == seq)
			return;
	}
}

/* The monotonic clock in nanoseconds at TSC reading `tsc'.  `tsc_hz' is
 * never 0 here (a snapshot without it is a fallback one).  A reading from
 * before the base -- a processor whose counter trails the one the base was
 * taken on by a few cycles -- counts as the base itself. */
static inline vd_u64 vdso_tsc_mono_ns(vd_u64 base_us, vd_u64 base_cycles,
				      vd_u64 tsc_hz, vd_u64 tsc)
{
	vd_u64 delta = (vd_s64)(tsc - base_cycles) < 0 ? 0 : tsc - base_cycles;
	vd_u64 whole = delta / tsc_hz;
	vd_u64 rem = delta % tsc_hz;

	return base_us * 1000ULL + whole * 1000000000ULL +
	       rem * 1000000000ULL / tsc_hz;
}

/* How much of the pending slew is in effect at monotonic time `mono'. */
static inline vd_s64 vdso_rt_slewed(vd_s64 slew, vd_u64 start, vd_u64 mono)
{
	vd_u64 el, max, mag;

	if (!slew)
		return 0;
	el = mono > start ? mono - start : 0;
	max = el / 1000000ULL * VDSO_RT_SLEW_PPM +
	      (el % 1000000ULL) * VDSO_RT_SLEW_PPM / 1000000ULL;
	mag = slew < 0 ? (vd_u64)(-slew) : (vd_u64)slew;
	if (max >= mag)
		return slew;
	return slew < 0 ? -(vd_s64)max : (vd_s64)max;
}

/* CLOCK_REALTIME minus CLOCK_MONOTONIC, in ns, at monotonic time `mono'. */
static inline vd_u64 vdso_rt_offset_ns(vd_u64 boot_epoch, vd_s64 adj,
				       vd_s64 slew, vd_u64 start, vd_u64 mono)
{
	return (vd_u64)((vd_s64)(boot_epoch * 1000000000ULL) + adj +
			vdso_rt_slewed(slew, start, mono));
}

#endif /* _KERNEL_KE_VDSO_DATA_H */
