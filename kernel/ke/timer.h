// LikeOS PIT Timer Driver
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_TIMER_H_
#define _KERNEL_TIMER_H_

#include <kernel/uapi/types.h>

// PIT ports
#define PIT_CHANNEL0_DATA 0x40
#define PIT_CHANNEL1_DATA 0x41
#define PIT_CHANNEL2_DATA 0x42
#define PIT_CMD 0x43

// PIT frequency (1.193182 MHz base oscillator)
#define PIT_BASE_FREQ 1193182

// Timer API
void timer_init(uint32_t frequency_hz);
void timer_start(void);
void timer_stop(void);
uint64_t timer_ticks(void);
/* The wall clock against the hypervisor's, from a kernel thread. */
void timer_host_time_sync_poll(void);
uint64_t timer_get_epoch(void);
uint32_t timer_get_frequency(void);

/* Duration -> ticks at the measured tick rate, rounded up.  See timer.c: the
 * rate is calibrated at boot and is not necessarily the 100Hz that was asked
 * for, so a hardcoded 10ms tick expires in the wrong amount of time. */
uint64_t timer_ns_to_ticks(uint64_t ns);
uint64_t timer_us_to_ticks(uint64_t us);
uint64_t timer_ms_to_ticks(uint64_t ms);
uint64_t timer_s_to_ticks(uint64_t secs);
uint64_t timer_ticks_to_s(uint64_t ticks); /* inverse, truncating */
uint64_t timer_us_per_tick(void); /* for durations already counted in ticks */
void timer_calibrate_frequency(void);
/* `from_user' says what the tick interrupted: user mode (1) or the kernel
 * (0), read off the interrupt frame by the caller.  It decides whether the
 * tick is charged to the task's user or system time. */
void timer_irq_handler(int from_user);
/* Convert a count of the boot CPU's ticks -- whatever rate its timer was
 * calibrated to -- into the 100 Hz clock ticks userspace is told about
 * (sysconf(_SC_CLK_TCK)).  For start times, which are tick counts. */
uint64_t timer_ticks_to_user_hz(uint64_t ticks);
/* The same for a CPU time in microseconds (utime_us / stime_us). */
static inline uint64_t timer_us_to_user_hz(uint64_t us)
{
	return us / 10000ULL;
}
uint64_t timer_get_uptime(void); // seconds since boot
uint64_t timer_get_boot_epoch(void); // Unix epoch at boot time
void timer_set_boot_epoch(
			  uint64_t epoch); // Set boot epoch from UEFI bootloader
void timer_set_time(
		    uint64_t epoch); // Set wall-clock time (adjusts epoch, syncs CMOS)
/* Publish the clock's current parameters to the vDSO's page. */
void timer_vvar_refresh(void);
uint64_t timer_get_tsc_at_tick(void); // (legacy, returns 0)
uint64_t timer_get_ticks_at_cpu_tick(void); // Same as timer_ticks()
uint64_t
timer_get_precise_us(void); // Microseconds since boot (tick + PM Timer)
uint64_t timer_get_precise_ns(void); // The same clock in nanoseconds
/* The HPET's or the ACPI PM timer's count and width mask; returns its rate
 * in Hz, 0 when the platform has neither (TSC/APIC timer calibration). */
uint64_t timer_calib_ref_read(uint64_t *count, uint64_t *mask);
/* CLOCK_REALTIME in ns, and its offset from the monotonic clock at the
 * monotonic time `mono' (for converting absolute REALTIME deadlines). */
uint64_t timer_get_realtime_ns(void);
uint64_t timer_realtime_offset_ns(uint64_t mono);
void timer_init_hpet(void); // Probe and enable HPET for precise timing
void timer_init_pmtimer(void); // Probe and enable ACPI PM Timer
uint32_t timer_pmtimer_read_raw(void); // Raw PM Timer counter value
uint64_t timer_pmtimer_delta_us(
				uint32_t t0,
				uint32_t t1); // Microseconds between two raw PM Timer snapshots

// Inline rdtsc — nanosecond-resolution, works across CPUs on VMware
static inline uint64_t timer_rdtsc(void)
{
	uint32_t lo, hi;
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}

/* Shared with the syscall layer split out of ke/syscall.c. */
struct task;
void cputime_to_timeval(uint64_t us, int64_t *sec, int64_t *usec);

#endif // _KERNEL_TIMER_H_
