/*
 * The vDSO: the time and processor queries a process answers without
 * entering the kernel.
 *
 * Built position-independent into a small shared object (vdso.lds) that the
 * kernel embeds and maps into every process (kernel/ke/vdso.c).  It reads
 * the vvar page directly below its own image, and falls back on the system
 * call whenever the page says the fast path cannot be taken -- so every
 * answer is the one the system call would give.  Each function returns
 * what the system call returns: 0 or a negative errno (time(): the
 * seconds).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <kernel/ke/vdso_data.h>

/* The vvar page: the linker script places it one page below the image, at
 * a fixed distance from this code, so it is reached without a
 * relocation. */
extern const struct vdso_data vdso_vvar __attribute__((visibility("hidden")));

struct vd_timespec {
	vd_s64 tv_sec;
	vd_s64 tv_nsec;
};

struct vd_timeval {
	vd_s64 tv_sec;
	vd_s64 tv_usec;
};

static inline long vd_syscall2(long n, long a, long b)
{
	long r;

	__asm__ volatile("syscall"
			 : "=a"(r)
			 : "a"(n), "D"(a), "S"(b)
			 : "rcx", "r11", "memory");
	return r;
}

static inline long vd_syscall3(long n, long a, long b, long c)
{
	long r;

	__asm__ volatile("syscall"
			 : "=a"(r)
			 : "a"(n), "D"(a), "S"(b), "d"(c)
			 : "rcx", "r11", "memory");
	return r;
}

static inline vd_u64 vd_rdtsc(void)
{
	vd_u32 lo, hi;

	/* Ordered after the instructions before it, like the reads of the
	 * snapshot it is combined with. */
	__asm__ volatile("lfence\n\trdtsc" : "=a"(lo), "=d"(hi)::"memory");
	return ((vd_u64)hi << 32) | lo;
}

/* The monotonic and the wall-clock time now, in ns; 0 when the vDSO
 * cannot answer (the caller then takes the syscall). */
static int vd_now(vd_u64 *mono, vd_u64 *rt)
{
	struct vdso_time t;

	vdso_read(&vdso_vvar, &t);
	if (t.fallback || !t.tsc_hz)
		return 0;
	*mono = vdso_tsc_mono_ns(t.base_us, t.base_cycles, t.tsc_hz,
				 vd_rdtsc());
	if (rt)
		*rt = *mono + vdso_rt_offset_ns(t.boot_epoch, t.rt_adj_ns,
						t.rt_slew_ns,
						t.rt_slew_start_ns, *mono);
	return 1;
}

int __vdso_clock_gettime(long clk, struct vd_timespec *ts)
{
	vd_u64 mono, rt, ns;

	switch (clk) {
	case VDSO_CLOCK_REALTIME:
	case VDSO_CLOCK_REALTIME_COARSE:
		if (!vd_now(&mono, &rt))
			break;
		ns = rt;
		goto answer;
	case VDSO_CLOCK_MONOTONIC:
	case VDSO_CLOCK_MONOTONIC_RAW:
	case VDSO_CLOCK_MONOTONIC_COARSE:
	case VDSO_CLOCK_BOOTTIME:
		if (!vd_now(&mono, (vd_u64 *)0))
			break;
		ns = mono;
		goto answer;
	default:
		break;
	}
	return (int)vd_syscall2(VDSO_SYS_CLOCK_GETTIME, clk, (long)ts);

answer:
	ts->tv_sec = (vd_s64)(ns / 1000000000ULL);
	ts->tv_nsec = (vd_s64)(ns % 1000000000ULL);
	return 0;
}

int __vdso_gettimeofday(struct vd_timeval *tv, void *tz)
{
	vd_u64 mono, rt;

	/* The time zone argument is not filled in by the system call
	 * either. */
	if (!tv || !vd_now(&mono, &rt))
		return (int)vd_syscall2(VDSO_SYS_GETTIMEOFDAY, (long)tv,
					(long)tz);
	tv->tv_sec = (vd_s64)(rt / 1000000000ULL);
	tv->tv_usec = (vd_s64)((rt % 1000000000ULL) / 1000ULL);
	return 0;
}

long __vdso_time(long *t)
{
	vd_u64 mono, rt;
	long s;

	if (!vd_now(&mono, &rt))
		return vd_syscall2(VDSO_SYS_TIME, (long)t, 0);
	s = (long)(rt / 1000000000ULL);
	if (t)
		*t = s;
	return s;
}

int __vdso_getcpu(unsigned *cpu, unsigned *node, void *unused)
{
	struct vdso_time t;
	vd_u32 aux;

	vdso_read(&vdso_vvar, &t);
	if (t.cpu_mode == VDSO_CPU_RDPID) {
		vd_u64 v;

		__asm__ volatile("rdpid %0" : "=r"(v));
		aux = (vd_u32)v;
	} else if (t.cpu_mode == VDSO_CPU_RDTSCP) {
		vd_u32 lo, hi;

		__asm__ volatile("rdtscp" : "=a"(lo), "=d"(hi), "=c"(aux));
		(void)lo;
		(void)hi;
	} else {
		return (int)vd_syscall3(VDSO_SYS_GETCPU, (long)cpu,
					(long)node, (long)unused);
	}
	/* IA32_TSC_AUX holds the processor number; there is one node. */
	if (cpu)
		*cpu = aux & 0xFFF;
	if (node)
		*node = 0;
	return 0;
}

int __vdso_clock_getres(long clk, struct vd_timespec *res)
{
	struct vdso_time t;

	switch (clk) {
	case VDSO_CLOCK_REALTIME:
	case VDSO_CLOCK_MONOTONIC:
	case VDSO_CLOCK_MONOTONIC_RAW:
	case VDSO_CLOCK_REALTIME_COARSE:
	case VDSO_CLOCK_MONOTONIC_COARSE:
	case VDSO_CLOCK_BOOTTIME:
		vdso_read(&vdso_vvar, &t);
		if (!t.res_ns)
			break;
		if (res) {
			res->tv_sec = 0;
			res->tv_nsec = (vd_s64)t.res_ns;
		}
		return 0;
	default:
		break;
	}
	return (int)vd_syscall2(VDSO_SYS_CLOCK_GETRES, clk, (long)res);
}
