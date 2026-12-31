// LikeOS Timer Driver
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/vdso.h>
#include <kernel/ke/hrtimer.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/posix_timers.h>
#include <kernel/ke/interrupt.h>
#include <kernel/io/console.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/signal.h>
#include <kernel/ke/percpu.h>
#include <kernel/hal/serial.h>
#include <kernel/fs/pagecache.h>
#include <kernel/hal/acpi.h>
#include <kernel/hal/acpi_dev.h>
#include <kernel/ke/syscall.h> /* errno values */
#include <kernel/mm/memory.h>
#include <kernel/hal/lapic.h>
#include <kernel/hal/cpu_pstate.h>
#include <kernel/dev/rand/random.h>
#include <kernel/uapi/bug.h>

static volatile uint64_t g_ticks = 0;
/* Timer interrupts the boot CPU has taken.  Not g_ticks: that one is
 * resynchronised to the clock on every tick (see timer_irq_handler), so it
 * says how much time passed, not how often the timer fired -- and the
 * first tick after the timer starts jumps it over all the time since the
 * clock started.  Calibrating the tick rate needs the plain count. */
static volatile uint64_t g_tick_irqs = 0;
/* PM Timer-based wall-clock microsecond counter.
 * g_total_us accumulates real wall-clock microseconds by summing PM Timer
 * deltas between consecutive BSP ticks.  Unlike ticks*1e6/freq, this is
 * immune to virtual LAPIC timer jitter (non-uniform tick spacing on VMware).
 * g_pm_last is the PM Timer value at the last BSP tick.
 *
 * The ACPI PM Timer is a chipset-based 3.579545 MHz free-running counter
 * that returns the same value on ALL CPUs and always runs at the correct
 * rate regardless of VM scheduling.  We read it via inl() (IRQ-safe). */
static volatile uint64_t g_total_us = 0; // wall-clock µs since ticks started
static volatile uint32_t g_pm_last = 0; // PM Timer value at last BSP tick
static uint16_t g_pmtimer_port = 0; // ACPI PM Timer I/O port (from FADT)
static uint32_t g_pmtimer_mask =
	0x00FFFFFF; // 24-bit default; 0xFFFFFFFF for 32-bit
static volatile int g_pmtimer_available = 0;
static volatile uint64_t *g_hpet_regs = NULL;
static uint64_t g_hpet_start = 0;
static uint32_t g_hpet_period_fs = 0;
static volatile int g_hpet_available = 0;
static volatile int g_tsc_precise_available = 0;
static inline uint64_t rdtsc(void);
/* The TSC base is global, not per-CPU — see timer_get_precise_us(). */
/* Seqlock to ensure g_total_us and g_pm_last are read consistently. */
static volatile uint32_t g_tick_seq = 0;
static uint32_t g_frequency = 100; // Default 100 Hz
static uint64_t g_boot_epoch =
	0; // Unix epoch seconds at boot (from UEFI or CMOS RTC)

/* Flag to indicate boot_epoch was set from bootloader (UEFI GetTime) */
static int g_boot_epoch_from_uefi = 0;

/* Flag to indicate CMOS RTC failed (returned 0xFF, timeout, etc.) */
static int g_cmos_failed = 0;

/* ACPI FADT boot_arch_flags bits (IA-PC Boot Architecture Flags) */
#define ACPI_FADT_LEGACY_DEVICES \
	(1 << 0) /* System has LPC or ISA bus devices */
#define ACPI_FADT_8042 (1 << 1) /* System has 8042 controller on port 60/64 */
#define ACPI_FADT_NO_VGA (1 << 2) /* Not safe to probe for VGA hardware */
#define ACPI_FADT_NO_MSI (1 << 3) /* MSI must not be enabled */
#define ACPI_FADT_NO_ASPM (1 << 4) /* PCIe ASPM control must not be enabled */
#define ACPI_FADT_NO_CMOS_RTC (1 << 5) /* No CMOS real-time clock present */

/* ======================================================================
 * CMOS RTC access — mc146818 style
 * ======================================================================
 *
 * On x86 the standard CMOS RTC is accessed through I/O ports 0x70/0x71:
 *   - Write register index to port 0x70
 *   - Read/write data from/to port 0x71
 *
 * The NMI-disable bit (0x80) is NOT set on 64-bit kernels.
 * Alternate ports 0x74/0x75 are NOT used.
 * P2SB / PCR registers are NOT touched for CMOS access.
 *
 * The mc146818 chip has an Update-In-Progress (UIP) bit in register A
 * (bit 7).  When set, the time registers are being updated and reads
 * may return inconsistent data.  UIP is polled with a timeout.
 * ====================================================================== */

/* RTC register indices (mc146818 standard) */
#define RTC_SECONDS 0x00
#define RTC_MINUTES 0x02
#define RTC_HOURS 0x04
#define RTC_DAY_OF_MONTH 0x07
#define RTC_MONTH 0x08
#define RTC_YEAR 0x09
#define RTC_REG_A 0x0A /* Status Register A */
#define RTC_REG_B 0x0B /* Status Register B */
#define RTC_REG_C 0x0C /* Status Register C (read clears) */
#define RTC_REG_D 0x0D /* Status Register D */
#define RTC_CENTURY 0x32 /* Century register (ACPI) */

/* Register A bits */
#define RTC_UIP 0x80 /* Update In Progress */
#define RTC_DIV_RESET2 0x70 /* Divider reset (stops updates) */

/* Register B bits */
#define RTC_SET 0x80 /* Inhibit updates for clock setting */
#define RTC_DM_BINARY 0x04 /* Data mode: 1=binary, 0=BCD */
#define RTC_24H 0x02 /* 24-hour mode */
#define RTC_PIE 0x40 /* Periodic interrupt enable */
#define RTC_AIE 0x20 /* Alarm interrupt enable */
#define RTC_UIE 0x10 /* Update-ended interrupt enable */

/*
 * io_delay — small I/O delay for CMOS RTC timing.
 *
 * Writing to port 0x80 (POST diagnostic port) introduces a ~1-2µs delay.
 * This is required on modern Intel platforms (Alder Lake, etc.) where
 * eSPI timing may cause problems with back-to-back I/O.
 */
static inline void io_delay(void)
{
	outb(0x80, 0);
}

/* inl() is provided by <kernel/ke/interrupt.h>. */

/* Direct PM Timer read via I/O port — safe from IRQ context.
 * Mask to 24 or 32 bits depending on FADT flags. */
static inline uint32_t pmtimer_read(void)
{
	return inl(g_pmtimer_port) & g_pmtimer_mask;
}

/* ACPI HPET table (minimal subset used by the timer driver). */
typedef struct __attribute__((packed)) {
	acpi_sdt_header_t header;
	uint32_t event_timer_block_id;
	uint8_t base_addr_space_id;
	uint8_t base_reg_bit_width;
	uint8_t base_reg_bit_offset;
	uint8_t base_access_size;
	uint64_t base_address;
	uint8_t hpet_number;
	uint16_t min_tick;
	uint8_t page_protection;
} acpi_hpet_t;

#define HPET_GEN_CAP_ID_OFFSET 0x000
#define HPET_GEN_CONFIG_OFFSET 0x010
#define HPET_MAIN_COUNTER_OFFSET 0x0F0
#define HPET_GEN_CONFIG_ENABLE (1ULL << 0)
#define HPET_GEN_CONFIG_LEGACY (1ULL << 1)
#define HPET_TN_CONFIG_OFFSET(n) (0x100 + 0x20 * (n))
#define HPET_TN_CFG_LEVEL (1ULL << 1)
#define HPET_TN_CFG_INT_ENB (1ULL << 2)
#define HPET_TN_CFG_FSB_EN (1ULL << 14)

/* The HPET mapping, for the high-resolution timer layer that borrows one
 * of its comparators (kernel/ke/hrtimer.c). */
volatile uint64_t *timer_hpet_regs(void)
{
	return g_hpet_available ? g_hpet_regs : NULL;
}

uint32_t timer_hpet_period_fs(void)
{
	return g_hpet_period_fs;
}

static inline uint64_t hpet_read_reg(uint32_t offset)
{
	return g_hpet_regs[offset / 8];
}

static inline void hpet_write_reg(uint32_t offset, uint64_t value)
{
	g_hpet_regs[offset / 8] = value;
}

static inline uint64_t hpet_read_counter(void)
{
	return hpet_read_reg(HPET_MAIN_COUNTER_OFFSET);
}

static uint64_t tsc_cycles_to_us(uint64_t cycles)
{
	uint64_t tsc_hz = lapic_get_tsc_freq();
	if (tsc_hz == 0) {
		return 0;
	}

	uint64_t whole = cycles / tsc_hz;
	uint64_t rem = cycles % tsc_hz;
	return whole * 1000000ULL + (rem * 1000000ULL) / tsc_hz;
}

static uint64_t timer_get_fallback_precise_us(void)
{
	if (g_hpet_available) {
		uint64_t counter = hpet_read_counter() - g_hpet_start;
		uint64_t whole = counter / 1000000ULL;
		uint64_t rem = counter % 1000000ULL;
		return (whole * (uint64_t)g_hpet_period_fs) / 1000ULL +
		       (rem * (uint64_t)g_hpet_period_fs) / 1000000000ULL;
	}

	if (g_pmtimer_available) {
		uint64_t total_us_base;
		uint32_t pm_base;
		uint32_t seq;
		do {
			seq = g_tick_seq;
			__asm__ volatile("" ::: "memory");
			total_us_base = g_total_us;
			pm_base = g_pm_last;
			__asm__ volatile("" ::: "memory");
		} while (seq != g_tick_seq || (seq & 1));

		uint32_t pm_now = pmtimer_read();
		uint32_t delta = (pm_now - pm_base) & g_pmtimer_mask;
		uint64_t sub_us = (uint64_t)delta * 1000000ULL / 3579545ULL;
		if (sub_us > 1000000ULL)
			sub_us = 1000000ULL;

		return total_us_base + sub_us;
	}

	return g_ticks * 1000000ULL / g_frequency;
}

static void timer_host_time_sync(int announce);

static void timer_enable_reliable_tsc_precise_time(void)
{
	if (!lapic_tsc_is_reliable() || lapic_get_tsc_freq() == 0 ||
	    g_tsc_precise_available) {
		return;
	}

	g_tsc_precise_available = 1;
	timer_vvar_refresh();

	kprintf("Timer: using reliable TSC for precise timekeeping\n");
	timer_host_time_sync(1);
}

/* Public raw PM Timer read — returns masked counter value (0 if unavailable). */
uint32_t timer_pmtimer_read_raw(void)
{
	if (!g_pmtimer_available)
		return 0;
	return pmtimer_read();
}

/* Compute microseconds between two raw PM Timer snapshots.
 * Handles 24/32-bit wraparound correctly. */
uint64_t timer_pmtimer_delta_us(uint32_t t0, uint32_t t1)
{
	uint32_t delta = (t1 - t0) & g_pmtimer_mask;
	return (uint64_t)delta * 1000000ULL / 3579545ULL;
}

/*
 * cmos_read / cmos_write — standard mc146818 I/O port access with delays.
 *
 * Interrupts are disabled during the index-write + data-read/write sequence
 * to prevent any interrupt from corrupting the CMOS index register state.
 */
static uint8_t cmos_read(uint8_t addr)
{
	uint64_t flags = local_irq_save();

	outb(0x70, addr);
	io_delay();
	uint8_t val = inb(0x71);
	io_delay();

	local_irq_restore(flags);
	return val;
}

static void cmos_write(uint8_t addr, uint8_t val)
{
	uint64_t flags = local_irq_save();

	outb(0x70, addr);
	io_delay();
	outb(0x71, val);
	io_delay();

	local_irq_restore(flags);
}

/*
 * rtc_read_consistent — Read all RTC registers while UIP is not set.
 *
 * Polls the UIP bit in register A.  When UIP is clear, reads seconds,
 * then all other registers, then verifies UIP is still clear and
 * seconds haven't changed.  This guarantees a consistent snapshot.
 *
 * timeout_ms: maximum time to wait, in milliseconds.
 * Returns 1 on success, 0 on timeout.
 */
static int rtc_read_consistent(int timeout_ms, uint8_t *out_sec,
			       uint8_t *out_min, uint8_t *out_hour,
			       uint8_t *out_day, uint8_t *out_mon,
			       uint8_t *out_year, uint8_t *out_century,
			       uint8_t *out_ctrl)
{
	/*
     * Poll with a 100us delay between checks.
     * We approximate: each loop iteration does a few inb's plus
     * a short spin.  ~10 iterations ≈ 1ms.  For timeout_ms=1000
     * that's ~10000 iterations max.
     */
	int max_loops = timeout_ms * 10;
	for (int i = 0; i < max_loops; i++) {
		uint8_t seconds;

		/* Read seconds first, before checking UIP */
		seconds = cmos_read(RTC_SECONDS);

		/* Check UIP — if set, wait ~100us and retry */
		if (cmos_read(RTC_REG_A) & RTC_UIP) {
			/* Short delay: a few I/O port reads ≈ ~10us each */
			for (int d = 0; d < 10; d++)
				inb(0x80);
			continue;
		}

		/* Revalidate seconds */
		if (seconds != cmos_read(RTC_SECONDS))
			continue;

		/* UIP is clear, seconds stable — read all registers */
		uint8_t min = cmos_read(RTC_MINUTES);
		uint8_t hour = cmos_read(RTC_HOURS);
		uint8_t day = cmos_read(RTC_DAY_OF_MONTH);
		uint8_t mon = cmos_read(RTC_MONTH);
		uint8_t year = cmos_read(RTC_YEAR);
		uint8_t century = cmos_read(RTC_CENTURY);
		uint8_t ctrl = cmos_read(RTC_REG_B);

		/* Check UIP again — if set, the above values may be garbage */
		if (cmos_read(RTC_REG_A) & RTC_UIP)
			continue;

		/* Final seconds check — NMI might have interrupted us */
		if (seconds != cmos_read(RTC_SECONDS))
			continue;

		/* Success — consistent snapshot */
		*out_sec = seconds;
		*out_min = min;
		*out_hour = hour;
		*out_day = day;
		*out_mon = mon;
		*out_year = year;
		*out_century = century;
		*out_ctrl = ctrl;
		return 1;
	}
	return 0; /* timeout */
}

static uint8_t bcd_to_bin(uint8_t val)
{
	return (val & 0x0F) + ((val >> 4) * 10);
}

/* Days in each month (non-leap) */
static const uint16_t days_in_month[12] = { 31, 28, 31, 30, 31, 30,
					    31, 31, 30, 31, 30, 31 };

static int is_leap_year(int y)
{
	return (y % 4 == 0 && y % 100 != 0) || (y % 400 == 0);
}

/* Convert date/time to Unix epoch seconds */
static uint64_t datetime_to_epoch(int year, int month, int day, int hour,
				  int min, int sec)
{
	uint64_t total_days = 0;
	/* Days from 1970 to year-1 */
	for (int y = 1970; y < year; y++) {
		total_days += is_leap_year(y) ? 366 : 365;
	}
	/* Days in months of current year */
	for (int m = 1; m < month; m++) {
		total_days += days_in_month[m - 1];
		if (m == 2 && is_leap_year(year))
			total_days++;
	}
	total_days += (day - 1);
	return total_days * 86400ULL + hour * 3600ULL + min * 60ULL + sec;
}

/*
 * Read CMOS RTC and compute boot epoch.
 *
 * Strategy:
 *   1. First try to read from CMOS RTC (primary source)
 *   2. If CMOS fails (returns 0xFF, timeout, etc.), fall back to
 *      the bootloader's UEFI GetTime value (if available)
 */
/* The firmware's ids of the CMOS clock, the HPET and the PIT. */
static const char *const g_rtc_ids[] = { "PNP0B00", "PNP0B01", "PNP0B02",
					 NULL };
static const char *const g_hpet_ids[] = { "PNP0103", NULL };
static const char *const g_pit_ids[] = { "PNP0100", NULL };

static void rtc_read_boot_time(void)
{
	uint8_t sec, min, hour, day, month, year, century, ctrl;

	/* Check ACPI FADT for NO_CMOS_RTC flag */
	acpi_fadt_t *fadt = (acpi_fadt_t *)acpi_find_table(ACPI_SIG_FADT);
	if (fadt) {
		if (fadt->boot_arch_flags & ACPI_FADT_NO_CMOS_RTC) {
			kprintf("RTC: FADT indicates no CMOS RTC\n");
			goto try_uefi_fallback;
		}
	}

	/* Quick probe: if key registers return 0xFF, CMOS is not accessible */
	uint8_t reg_a = cmos_read(RTC_REG_A);
	uint8_t raw_sec = cmos_read(RTC_SECONDS);
	if (reg_a == 0xFF && raw_sec == 0xFF) {
		kprintf("RTC: CMOS not accessible (0xFF)\n");
		(void)acpi_dev_ids_set_driver_error(g_rtc_ids, "rtc_cmos", -ENODEV,
			"the CMOS clock does not answer; the time comes from the firmware");
		goto try_uefi_fallback;
	}

	/* Nothing here takes the RTC's interrupts: turn off the periodic,
	 * alarm and update-ended interrupts whatever the firmware left on,
	 * and read register C to drop a flag already raised.  Left on, the
	 * periodic one is a timer interrupting with nobody acknowledging it
	 * -- and a hypervisor that sees a timer programmed periodic has to
	 * assume the guest counts its interrupts as time. */
	{
		uint8_t b = cmos_read(RTC_REG_B);

		if (b & (RTC_PIE | RTC_AIE | RTC_UIE))
			cmos_write(RTC_REG_B,
				   b & (uint8_t)~(RTC_PIE | RTC_AIE | RTC_UIE));
		(void)cmos_read(RTC_REG_C);
	}

	/* Read all RTC registers with UIP-avoidance (1000ms timeout) */
	if (!rtc_read_consistent(1000, &sec, &min, &hour, &day, &month, &year,
				 &century, &ctrl)) {
		kprintf("RTC: timeout reading CMOS\n");
		(void)acpi_dev_ids_set_driver_error(g_rtc_ids, "rtc_cmos", -ETIMEDOUT,
			"the CMOS clock stayed busy; the time comes from the firmware");
		goto try_uefi_fallback;
	}

	/* Sanity check: if all time registers return 0xFF, RTC is not responding */
	if (sec == 0xFF && min == 0xFF && hour == 0xFF && day == 0xFF &&
	    month == 0xFF && year == 0xFF) {
		kprintf("RTC: CMOS time registers all 0xFF\n");
		(void)acpi_dev_ids_set_driver_error(g_rtc_ids, "rtc_cmos", -EIO,
			"the CMOS clock reads no valid time; the time comes from the firmware");
		goto try_uefi_fallback;
	}

	/* Convert BCD to binary if needed (check RTC_DM_BINARY in ctrl) */
	if (!(ctrl & RTC_DM_BINARY)) {
		sec = bcd_to_bin(sec);
		min = bcd_to_bin(min);
		hour = bcd_to_bin(hour & 0x7F); /* mask PM bit */
		day = bcd_to_bin(day);
		month = bcd_to_bin(month);
		year = bcd_to_bin(year);
		century = bcd_to_bin(century);
	}

	/* Handle 12-hour mode */
	if (!(ctrl & RTC_24H) && (hour & 0x80)) {
		hour = ((hour & 0x7F) + 12) % 24;
	}

	/* Compute full year (century from ACPI FADT) */
	int full_year;
	if (century > 19) {
		full_year = century * 100 + year;
	} else if (century > 0) {
		full_year = century * 100 + year;
	} else {
		full_year = (year < 70) ? (2000 + year) : (1900 + year);
	}

	g_boot_epoch = datetime_to_epoch(full_year, month, day, hour, min, sec);
	timer_vvar_refresh();
	kprintf("RTC: %d-%02d-%02d %02d:%02d:%02d UTC (epoch=%lu)\n", full_year,
		month, day, hour, min, sec, (unsigned long)g_boot_epoch);
	(void)acpi_dev_bind_ids(g_rtc_ids, 0, "rtc_cmos");
	return;

try_uefi_fallback:
	/* CMOS failed - set the global flag so calibration knows to skip */
	g_cmos_failed = 1;

	/* Try UEFI GetTime from bootloader as fallback */
	if (g_boot_epoch_from_uefi && g_boot_epoch != 0) {
		kprintf("RTC: Using UEFI GetTime from bootloader (epoch=%lu)\n",
			(unsigned long)g_boot_epoch);
		return;
	}

	/* No fallback available */
	kprintf("RTC: No time source available!\n");
}

uint64_t timer_get_epoch(void)
{
	return timer_get_realtime_ns() / 1000000000ULL;
}

uint32_t timer_get_frequency(void)
{
	return g_frequency;
}

/*
 * Duration -> tick count, against the tick rate this machine ACTUALLY has.
 *
 * The rate is not 100Hz just because timer_init() asked for it.  LAPIC timer
 * calibration is approximate in a virtual machine, so timer_calibrate_frequency()
 * measures the real rate against the RTC and rewrites g_frequency -- it is
 * routinely around 200 on a VM.  Wall-clock time stays right because everything
 * that reports time divides by g_frequency; what breaks is the code that
 * converted a duration to ticks by assuming a 10ms tick, which then expires in
 * half the time asked for.  A 150ms futex timeout firing after 79ms is that bug,
 * and select() with a one-second timeout returning in half a second was the same
 * arithmetic in another place.
 *
 * Rounds UP: a timeout may fire late, never early.
 *
 * Note for callers arming a deadline as `timer_ticks() + n': the current tick is
 * already partly spent, so the wake can still land up to one tick early.  Add 1
 * to the result to cover that -- this returns the conversion, not the guard.
 */
uint64_t timer_ns_to_ticks(uint64_t ns)
{
	uint64_t freq = g_frequency ? g_frequency : 100;
	uint64_t secs = ns / 1000000000ULL;
	uint64_t frac = ns % 1000000000ULL;

	/* An absurd duration saturates rather than wrapping to a short one. */
	if (secs > (0xFFFFFFFFFFFFFFFFULL / freq) - 1)
		return 0xFFFFFFFFFFFFFFFFULL;

	return secs * freq + (frac * freq + 999999999ULL) / 1000000000ULL;
}

uint64_t timer_us_to_ticks(uint64_t us)
{
	uint64_t freq = g_frequency ? g_frequency : 100;
	uint64_t secs = us / 1000000ULL;
	uint64_t frac = us % 1000000ULL;

	if (secs > (0xFFFFFFFFFFFFFFFFULL / freq) - 1)
		return 0xFFFFFFFFFFFFFFFFULL;

	return secs * freq + (frac * freq + 999999ULL) / 1000000ULL;
}

uint64_t timer_ticks_to_user_hz(uint64_t ticks)
{
	uint64_t freq = g_frequency ? g_frequency : 100;

	if (freq == 100)
		return ticks;
	return ticks * 100ULL / freq;
}

uint64_t timer_ms_to_ticks(uint64_t ms)
{
	uint64_t freq = g_frequency ? g_frequency : 100;
	uint64_t secs = ms / 1000ULL;
	uint64_t frac = ms % 1000ULL;

	if (secs > (0xFFFFFFFFFFFFFFFFULL / freq) - 1)
		return 0xFFFFFFFFFFFFFFFFULL;

	return secs * freq + (frac * freq + 999ULL) / 1000ULL;
}

uint64_t timer_s_to_ticks(uint64_t secs)
{
	uint64_t freq = g_frequency ? g_frequency : 100;

	if (secs > 0xFFFFFFFFFFFFFFFFULL / freq)
		return 0xFFFFFFFFFFFFFFFFULL;

	return secs * freq;
}

/* The inverse, for reporting a stored tick count back as a duration.  Truncates:
 * a value that was rounded up on the way in reads back as what was asked for. */
uint64_t timer_ticks_to_s(uint64_t ticks)
{
	uint64_t freq = g_frequency ? g_frequency : 100;

	return ticks / freq;
}

/* Microseconds in one tick.  For code holding a duration already counted in
 * ticks -- a TCP timestamp option, whose unit IS the tick -- rather than one it
 * is about to convert. */
uint64_t timer_us_per_tick(void)
{
	uint64_t freq = g_frequency ? g_frequency : 100;

	return 1000000ULL / freq;
}

uint64_t timer_get_uptime(void)
{
	if (g_pmtimer_available)
		return timer_get_precise_us() / 1000000ULL;
	return g_ticks / g_frequency;
}

uint64_t timer_get_boot_epoch(void)
{
	return g_boot_epoch;
}

uint64_t timer_get_tsc_at_tick(void)
{
	/* No longer used for timekeeping (PM Timer replaced TSC interpolation)
     * but kept for ABI compatibility. Returns 0. */
	return 0;
}

uint64_t timer_get_ticks_at_cpu_tick(void)
{
	return g_ticks;
}

/* Return total microseconds since boot, using PM Timer delta accumulation.
 * BSP tick handler sums PM Timer deltas into g_total_us (real wall-clock µs).
 * Sub-tick interpolation adds the PM Timer delta since the last BSP tick.
 * Uses a seqlock so the (g_total_us, g_pm_last) pair is read consistently. */
/* ONE base for every CPU — deliberately not per-CPU.
 *
 * This used to keep a separate (base_us, base_cycles) pair per CPU, each
 * calibrated independently at whatever moment that CPU first read the clock.
 * Two CPUs' clocks then disagreed by (TSC frequency error x the gap between
 * their calibrations) — permanently, with nothing to reconcile them.  Since a
 * task migrates freely, code that read the clock, slept, and read it again
 * could sample two different clocks and get a meaningless difference: the
 * "timer accuracy under load" test reported a 100ms sleep as 0ms because it
 * started on one CPU and finished on another.  CLOCK_MONOTONIC must be
 * monotonic across migration, and per-CPU bases cannot provide that.
 *
 * One base is correct here: this path only runs when g_tsc_precise_available,
 * which is set solely from the hypervisor-reported TSC frequency (see
 * timer_enable_reliable_tsc_precise_time -> lapic_tsc_is_reliable), i.e. only
 * where the TSC is guaranteed invariant and synchronised across vCPUs.  Every
 * other machine falls through to the HPET/PM-timer path below, which is
 * already global.  It is also cheaper: no per-CPU lookup and no preempt
 * disable, because there is no per-CPU state left to protect. */
static uint64_t g_tsc_base_us = 0;
static uint64_t g_tsc_base_cycles = 0;
static volatile int g_tsc_base_ready = 0;
static spinlock_t g_tsc_base_lock = SPINLOCK_INIT("tsc_base");

/* The same clock in nanoseconds.  From the TSC when it is the clock, with
 * the sub-microsecond part kept: a deadline that is a few hundred
 * nanoseconds away must not read as "not yet" for up to a whole microsecond
 * after the timer that was armed for it has fired. */
uint64_t timer_get_precise_ns(void)
{
	if (g_tsc_precise_available &&
	    __atomic_load_n(&g_tsc_base_ready, __ATOMIC_ACQUIRE)) {
		uint64_t tsc_hz = lapic_get_tsc_freq();

		/* The arithmetic the vDSO does with the same figures. */
		if (tsc_hz)
			return vdso_tsc_mono_ns(g_tsc_base_us,
						g_tsc_base_cycles, tsc_hz,
						rdtsc());
	}
	return timer_get_precise_us() * 1000ULL;
}

uint64_t timer_get_precise_us(void)
{
	if (g_tsc_precise_available) {
		if (!__atomic_load_n(&g_tsc_base_ready, __ATOMIC_ACQUIRE)) {
			/* Establish the single base once.  Under a lock so two
			 * CPUs racing here cannot install different bases — the
			 * very thing this replaced. */
			uint64_t flags;
			spin_lock_irqsave(&g_tsc_base_lock, &flags);
			if (!g_tsc_base_ready) {
				uint64_t t0 = rdtsc();
				uint64_t base_us =
					timer_get_fallback_precise_us();
				uint64_t t1 = rdtsc();
				g_tsc_base_cycles = t0 + ((t1 - t0) / 2);
				g_tsc_base_us = base_us;
				__atomic_store_n(&g_tsc_base_ready, 1,
						 __ATOMIC_RELEASE);
			}
			spin_unlock_irqrestore(&g_tsc_base_lock, flags);
			/* The vDSO can take over from here. */
			timer_vvar_refresh();
		}

		uint64_t delta = rdtsc() - g_tsc_base_cycles;
		return g_tsc_base_us + tsc_cycles_to_us(delta);
	}

	return timer_get_fallback_precise_us();
}

/* ---- the wall clock --------------------------------------------------------
 *
 * CLOCK_REALTIME is the monotonic clock plus an offset: the boot time read
 * from the firmware or the RTC (g_boot_epoch, which stays as read -- device
 * nodes are dated by it, see devfs) plus a correction (g_rt_adj_ns).
 *
 * The correction is what keeps the wall clock right where the monotonic
 * clock cannot be trusted to have kept real time.  On VMware the guest's
 * TSC is the hypervisor's "apparent time": while the machine is not run --
 * heavily, during boot -- it falls behind real time and never makes the
 * time up, and a wall clock computed from it ends up as far behind as all
 * those stalls together (a minute, measured).  So, the way the hypervisor's
 * guest tools keep a guest's clock, the host's own wall clock is read
 * through its backdoor (lapic_host_time_us) right after the clock is set
 * up and every minute after that (timer_host_time_sync_poll()):
 *
 *  - a difference of a second or more, or the first reading, is stepped;
 *  - anything smaller is slewed in at 500 parts per million, so the clock
 *    never jumps, never runs backwards, and a correction of a few
 *    milliseconds takes a few seconds.
 *
 * CLOCK_MONOTONIC is never touched.  Without a hypervisor clock the
 * correction stays zero, as before.  settimeofday() sets it too.
 *
 * The three values are published under a sequence counter: a reader takes
 * a consistent snapshot without a lock, from any context. */
#define RT_SYNC_INTERVAL_S 60ULL

static volatile uint32_t g_rt_seq;
static int64_t g_rt_adj_ns;
static int64_t g_rt_slew_ns; /* still being slewed in, signed */
static uint64_t g_rt_slew_start_ns; /* monotonic, when the slew began */
static int g_rt_synced;
static spinlock_t g_rt_lock = SPINLOCK_INIT("realtime");

/* How much of the pending slew is in effect at monotonic time `mono'
 * (vdso_data.h: the vDSO computes it the same way). */
static int64_t rt_slewed(int64_t slew, uint64_t start, uint64_t mono)
{
	return vdso_rt_slewed(slew, start, mono);
}

/* CLOCK_REALTIME minus CLOCK_MONOTONIC, in ns, at monotonic time `mono'. */
uint64_t timer_realtime_offset_ns(uint64_t mono)
{
	uint32_t seq;
	int64_t adj, slew;
	uint64_t start, boot;

	do {
		seq = __atomic_load_n(&g_rt_seq, __ATOMIC_ACQUIRE);
		boot = g_boot_epoch;
		adj = g_rt_adj_ns;
		slew = g_rt_slew_ns;
		start = g_rt_slew_start_ns;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
	} while ((seq & 1) || seq != __atomic_load_n(&g_rt_seq, __ATOMIC_ACQUIRE));
	return vdso_rt_offset_ns(boot, adj, slew, start, mono);
}

uint64_t timer_get_realtime_ns(void)
{
	uint64_t mono = timer_get_precise_ns();

	return mono + timer_realtime_offset_ns(mono);
}

/* The clock's parameters into the vvar page, for the vDSO.  Under
 * g_rt_lock, which serialises the publications: each one reads what is
 * current, so the last one written is the latest state. */
static void timer_vvar_publish_locked(void)
{
	struct vdso_time t;
	uint64_t hz = lapic_get_tsc_freq();
	int ready = g_tsc_precise_available &&
		    __atomic_load_n(&g_tsc_base_ready, __ATOMIC_ACQUIRE) && hz;
	uint32_t freq = timer_get_frequency();

	mm_memset(&t, 0, sizeof(t));
	/* Without the TSC as the clock the time comes from a counter only
	 * the kernel can read: every query takes the system call. */
	t.fallback = ready ? 0 : 1;
	t.tsc_hz = hz;
	t.base_cycles = g_tsc_base_cycles;
	t.base_us = g_tsc_base_us;
	t.boot_epoch = g_boot_epoch;
	t.rt_adj_ns = g_rt_adj_ns;
	t.rt_slew_ns = g_rt_slew_ns;
	t.rt_slew_start_ns = g_rt_slew_start_ns;
	t.res_ns = freq ? 1000000000ULL / freq : 0;
	vdso_publish_time(&t);
}

void timer_vvar_refresh(void)
{
	uint64_t fl;

	spin_lock_irqsave(&g_rt_lock, &fl);
	timer_vvar_publish_locked();
	spin_unlock_irqrestore(&g_rt_lock, fl);
}

/* Write side: `fn' runs with the sequence odd and the lock held. */
static void rt_update(int64_t new_adj, int64_t new_slew, uint64_t start)
{
	uint64_t fl;

	spin_lock_irqsave(&g_rt_lock, &fl);
	__atomic_add_fetch(&g_rt_seq, 1, __ATOMIC_ACQ_REL);
	g_rt_adj_ns = new_adj;
	g_rt_slew_ns = new_slew;
	g_rt_slew_start_ns = start;
	__atomic_add_fetch(&g_rt_seq, 1, __ATOMIC_ACQ_REL);
	timer_vvar_publish_locked();
	spin_unlock_irqrestore(&g_rt_lock, fl);
	posix_timers_clock_set();
}

/* Set the wall clock to `epoch_ns' now. */
static void rt_set_now(uint64_t epoch_ns)
{
	uint64_t mono = timer_get_precise_ns();
	int64_t adj = (int64_t)epoch_ns -
		      (int64_t)(g_boot_epoch * 1000000000ULL + mono);

	rt_update(adj, 0, mono);
}

/* Compare the wall clock with the host's and correct it (see above).
 * Any context; a no-op where no hypervisor states its time. */
static void timer_host_time_sync(int announce)
{
	uint64_t host_us = lapic_host_time_us();
	uint64_t mono, rt;
	int64_t diff, mag, adj, slew;

	if (!host_us || !g_tsc_precise_available)
		return;
	mono = timer_get_precise_ns();
	rt = mono + timer_realtime_offset_ns(mono);
	diff = (int64_t)(host_us * 1000ULL) - (int64_t)rt;
	mag = diff < 0 ? -diff : diff;
	if (mag > 86400LL * 1000000000LL)
		return; /* not a clock this one can be compared with */
	/* The host's clock is UTC (GETTIMEFULL is defined that way); the
	 * boot time is the firmware's real-time clock read as UTC, which it
	 * need not be: a virtual machine whose clock the hypervisor keeps in
	 * the host's local time -- what VMware does for some guest types --
	 * boots hours off.  So a large first difference is the firmware's
	 * zone, and the host's time is taken like any other. */
	/* Fold what has been slewed in so far into the fixed part. */
	adj = g_rt_adj_ns + rt_slewed(g_rt_slew_ns, g_rt_slew_start_ns, mono);
	if (!g_rt_synced || mag >= 1000000000LL) {
		rt_update(adj + diff, 0, mono);
		posix_timers_clock_set();
		/* The step has corrected the clock, including whatever part
		 * of the difference was the hypervisor holding the guest's
		 * time back for timer interrupts it still owes.  So that
		 * backlog is dropped now, the way the hypervisor's own guest
		 * tools do it after a step: kept, it goes on holding the
		 * guest's time back -- for a minute after boot, measured,
		 * until the hypervisor gave up on it by itself -- and a
		 * catch-up of it would run the clock ahead of the host. */
		lapic_host_stop_catchup();
		if (announce || g_rt_synced)
			kprintf("Timer: wall clock set from the hypervisor (was %s by %lld ms)\n",
				diff > 0 ? "behind" : "ahead",
				(long long)(mag / 1000000LL));
		g_rt_synced = 1;
		return;
	}
	slew = diff;
	rt_update(adj, slew, mono);
}

/* Once a minute, from a kernel thread with interrupts on (kdevpoll), never
 * from the timer interrupt: asking the host is a call into the hypervisor's
 * own process, which on VMware's own monitor can be busy -- with the 3D
 * renderer, for one -- and a processor held in that call with interrupts off
 * took no timer interrupt and no device interrupt meanwhile.  Every two
 * seconds that held the boot processor, which takes every device interrupt,
 * often enough to put typed characters on the screen late.  A minute is the
 * guest tools' own cadence; the slew corrects what drifts in between. */
void timer_host_time_sync_poll(void)
{
	static uint64_t next_sync_tick;

	if (!g_tsc_precise_available)
		return;
	if (g_ticks < next_sync_tick)
		return;
	next_sync_tick = g_ticks + RT_SYNC_INTERVAL_S * g_frequency;
	timer_host_time_sync(0);
}

void timer_init_hpet(void)
{
	acpi_hpet_t *hpet = (acpi_hpet_t *)acpi_find_table(ACPI_SIG_HPET);
	if (!hpet) {
		return;
	}

	if (hpet->base_addr_space_id != 0 || hpet->base_address == 0) {
		(void)acpi_dev_ids_set_driver_error(g_hpet_ids, "hpet", -ENODEV,
			"the firmware gives the event timer no usable address");
		return;
	}

	uint64_t virt = mm_map_device_mmio(hpet->base_address, 1);
	if (!virt) {
		(void)acpi_dev_ids_set_driver_error(g_hpet_ids, "hpet", -ENOMEM,
			"the event timer's registers could not be mapped");
		return;
	}

	g_hpet_regs = (volatile uint64_t *)virt;

	uint64_t cap = hpet_read_reg(HPET_GEN_CAP_ID_OFFSET);
	g_hpet_period_fs = (uint32_t)(cap >> 32);
	if (g_hpet_period_fs == 0) {
		g_hpet_regs = NULL;
		(void)acpi_dev_ids_set_driver_error(g_hpet_ids, "hpet", -EIO,
			"the event timer reports no tick period");
		return;
	}

	/* Take the block over in a known state rather than as the firmware
	 * left it: the counter stopped while the comparators are set up,
	 * legacy replacement off (it takes IRQ 0 and 8 away from the PIT and
	 * the RTC), and no comparator raising interrupts -- not level
	 * triggered, not delivered as a message either.  A comparator the
	 * firmware left running would go on interrupting, periodically
	 * perhaps, with nothing here expecting it; and a hypervisor that sees
	 * any timer programmed to interrupt periodically has to assume the
	 * guest counts those interrupts as time.  hrtimer_init_hw() enables
	 * the one comparator it takes. */
	uint64_t cfg = hpet_read_reg(HPET_GEN_CONFIG_OFFSET);
	int nchan = (int)((cap >> 8) & 0x1F) + 1;

	hpet_write_reg(HPET_GEN_CONFIG_OFFSET,
		       cfg & ~(HPET_GEN_CONFIG_ENABLE | HPET_GEN_CONFIG_LEGACY));
	for (int i = 0; i < nchan; i++) {
		uint64_t tcfg = hpet_read_reg(HPET_TN_CONFIG_OFFSET(i));

		tcfg &= ~(HPET_TN_CFG_INT_ENB | HPET_TN_CFG_LEVEL |
			  HPET_TN_CFG_FSB_EN);
		hpet_write_reg(HPET_TN_CONFIG_OFFSET(i), tcfg);
	}
	cfg &= ~HPET_GEN_CONFIG_LEGACY;
	hpet_write_reg(HPET_GEN_CONFIG_OFFSET, cfg | HPET_GEN_CONFIG_ENABLE);
	g_hpet_start = hpet_read_counter();
	g_hpet_available = 1;
	(void)acpi_dev_bind_ids(g_hpet_ids, 0, "hpet");

	kprintf("Timer: HPET at 0x%lx (period %u fs, precise timing enabled)\n",
		(unsigned long)hpet->base_address, g_hpet_period_fs);
}

/* Probe ACPI PM Timer and enable sub-tick interpolation if available.
 * Must be called after ACPICA initialization.
 * Reads the PM Timer I/O port from the FADT so we can use inl() directly
 * instead of going through ACPICA (which is not safe from IRQ context). */
void timer_init_pmtimer(void)
{
	/* Read PM Timer port from custom FADT struct */
	acpi_fadt_t *fadt = (acpi_fadt_t *)acpi_find_table(ACPI_SIG_FADT);
	if (!fadt || fadt->pm_timer_length == 0) {
		return; /* No PM Timer in FADT */
	}
	uint16_t port = (uint16_t)fadt->pm_timer_block;
	if (port == 0) {
		return; /* No valid port */
	}
	/* Determine PM Timer width from FADT flags (bit 8 = TMR_VAL_EXT) */
	if (fadt->flags & (1 << 8)) {
		g_pmtimer_mask = 0xFFFFFFFFU; /* 32-bit PM Timer */
	} else {
		g_pmtimer_mask = 0x00FFFFFFU; /* 24-bit PM Timer */
	}
	/* Test-read the port */
	g_pmtimer_port = port;
	uint32_t val1 = pmtimer_read();
	/* A second read should return a different value (3.58 MHz counter) */
	for (volatile int i = 0; i < 100; i++) {
	} /* tiny delay */
	uint32_t val2 = pmtimer_read();
	if (val1 == val2 && val1 == 0) {
		g_pmtimer_port = 0;
		return; /* PM Timer not responding */
	}
	g_pmtimer_available = 1;
	g_pm_last = pmtimer_read();
	kprintf("Timer: ACPI PM Timer at port 0x%x (%d-bit, sub-tick enabled)\n",
		port, (g_pmtimer_mask == 0xFFFFFFFFU) ? 32 : 24);
}

/* The calibration reference: a free-running counter whose rate the
 * platform states, independent of the CPU's own timers -- the HPET's main
 * counter, else the ACPI PM timer.  Stores the current count and the
 * counter's width mask, returns its rate in Hz; 0 when there is neither.
 * The PM timer wraps (every 4.7 s at 24 bits): a caller's window stays far
 * below that and takes differences under the mask. */
uint64_t timer_calib_ref_read(uint64_t *count, uint64_t *mask)
{
	if (g_hpet_available && g_hpet_period_fs) {
		*count = hpet_read_counter();
		/* a main counter without the 64-bit capability wraps at 32 */
		*mask = (hpet_read_reg(HPET_GEN_CAP_ID_OFFSET) & (1ULL << 13)) ?
				~0ULL :
				0xFFFFFFFFULL;
		return 1000000000000000ULL / g_hpet_period_fs;
	}
	if (g_pmtimer_available) {
		*count = pmtimer_read();
		*mask = g_pmtimer_mask;
		return 3579545ULL;
	}
	return 0;
}

/*
 * timer_set_boot_epoch - Set the boot epoch from bootloader.
 *
 * Called from init.c with the boot_epoch value from boot_info_t.
 * The bootloader reads the time using UEFI GetTime() before ExitBootServices.
 */
void timer_set_boot_epoch(uint64_t epoch)
{
	if (epoch > 0) {
		g_boot_epoch = epoch;
		g_boot_epoch_from_uefi = 1;
		timer_vvar_refresh();
		kprintf("Timer: boot epoch from UEFI = %lu\n",
			(unsigned long)epoch);
	}
}

/* ======================================================================
 * CMOS RTC writer — writes wall-clock time back to the hardware RTC
 * ====================================================================== */

static uint8_t bin_to_bcd(uint8_t val)
{
	return (uint8_t)(((val / 10) << 4) | (val % 10));
}

/*
 * Write wall-clock time to the CMOS RTC.
 *
 * Procedure:
 *   1. Read RTC_CONTROL (reg B) to determine BCD vs binary
 *   2. Set RTC_SET bit in reg B to inhibit updates
 *   3. Reset divider in reg A to stop time counting
 *   4. Write all time registers
 *   5. Restore reg A and reg B (clears SET, resumes counting)
 */
static void cmos_write_datetime(uint64_t epoch)
{
	/* Break epoch into date/time components */
	uint64_t rem = epoch;
	int sec = (int)(rem % 60);
	rem /= 60;
	int min = (int)(rem % 60);
	rem /= 60;
	int hour = (int)(rem % 24);
	rem /= 24;

	/* rem is now days since 1970-01-01 */
	int year = 1970;
	for (;;) {
		int ylen = is_leap_year(year) ? 366 : 365;
		if ((int)rem < ylen)
			break;
		rem -= ylen;
		year++;
	}

	int month = 1;
	for (int m = 0; m < 12; m++) {
		int mlen = days_in_month[m];
		if (m == 1 && is_leap_year(year))
			mlen++;
		if ((int)rem < mlen)
			break;
		rem -= mlen;
		month++;
	}
	int day = (int)rem + 1;

	int century_val = year / 100;
	int yrs = year % 100;

	/* Read control register to check BCD/binary mode */
	uint8_t save_control = cmos_read(RTC_REG_B);

	/* Convert values to BCD if needed (check RTC_DM_BINARY) */
	uint8_t w_sec = (uint8_t)sec;
	uint8_t w_min = (uint8_t)min;
	uint8_t w_hrs = (uint8_t)hour;
	uint8_t w_day = (uint8_t)day;
	uint8_t w_mon = (uint8_t)month;
	uint8_t w_yrs = (uint8_t)yrs;
	uint8_t w_cen = (uint8_t)century_val;

	if (!(save_control & RTC_DM_BINARY)) {
		w_sec = bin_to_bcd(w_sec);
		w_min = bin_to_bcd(w_min);
		w_hrs = bin_to_bcd(w_hrs);
		w_day = bin_to_bcd(w_day);
		w_mon = bin_to_bcd(w_mon);
		w_yrs = bin_to_bcd(w_yrs);
		w_cen = bin_to_bcd(w_cen);
	}

	/* 1. Set RTC_SET bit in control register (inhibit updates) */
	cmos_write(RTC_REG_B, save_control | RTC_SET);

	/* 2. Reset divider in freq_select register (stop time counting) */
	uint8_t save_freq_select = cmos_read(RTC_REG_A);
	cmos_write(RTC_REG_A, (save_freq_select | RTC_DIV_RESET2));

	/* 3. Write all time registers */
	cmos_write(RTC_YEAR, w_yrs);
	cmos_write(RTC_MONTH, w_mon);
	cmos_write(RTC_DAY_OF_MONTH, w_day);
	cmos_write(RTC_HOURS, w_hrs);
	cmos_write(RTC_MINUTES, w_min);
	cmos_write(RTC_SECONDS, w_sec);
	cmos_write(RTC_CENTURY, w_cen);

	/* 4. Restore registers (clears SET bit, resumes counting) */
	cmos_write(RTC_REG_B, save_control);
	cmos_write(RTC_REG_A, save_freq_select);

	kprintf("RTC: set to %d-%02d-%02d %02d:%02d:%02d UTC (epoch=%lu)\n",
		year, month, day, hour, min, sec, (unsigned long)epoch);
}

/*
 * timer_set_time - Set the system time to a specific epoch value
 *
 * This adjusts g_boot_epoch so that timer_get_epoch() returns the
 * requested wall-clock time, and also syncs the hardware CMOS RTC.
 */
void timer_set_time(uint64_t epoch)
{
	/* Compute new boot_epoch such that timer_get_epoch() returns the
     * requested wall-clock time:
     *   epoch_now = boot_epoch + ticks/frequency
     *   => boot_epoch = epoch_now - ticks/frequency
     * But the caller gives us the desired epoch_now, so:
     */
	rt_set_now(epoch * 1000000000ULL);

	/* Sync the hardware CMOS RTC to the new wall-clock time */
	cmos_write_datetime(epoch);
}

/*
 * rdtsc — Read the Time Stamp Counter.
 */
static inline uint64_t rdtsc(void)
{
	uint32_t low, high;
	__asm__ volatile("rdtsc" : "=a"(low), "=d"(high));
	return ((uint64_t)high << 32) | low;
}

/*
 * timer_calibrate_tsc — TSC-based fallback calibration.
 *
 * Uses rdtsc to measure exactly 1 second (based on the known TSC frequency
 * from CPUID 0x15), then counts how many timer IRQ ticks occurred.
 * This works even when CMOS RTC is not accessible.
 *
 * Returns 1 on success, 0 if TSC frequency is unknown.
 */
static int timer_calibrate_tsc(void)
{
	uint64_t tsc_hz = lapic_get_tsc_freq();
	if (tsc_hz == 0) {
		kprintf("Timer: TSC frequency unknown, cannot calibrate via TSC\n");
		return 0;
	}

	kprintf("Timer: Calibrating via TSC (freq=%lu Hz)...\n",
		(unsigned long)tsc_hz);

	/* Measure timer ticks over exactly 1 second using TSC */
	uint64_t tsc_one_second = tsc_hz;

	uint64_t t0 = g_tick_irqs;
	uint64_t tsc_start = rdtsc();

	/* Spin until 1 second has elapsed according to TSC */
	while ((rdtsc() - tsc_start) < tsc_one_second)
		__asm__ volatile("pause");

	uint64_t t1 = g_tick_irqs;
	uint64_t measured = t1 - t0;

	/* Sanity bounds: must be within 0.5x..2x of the configured rate.
     * The TSC window is exactly 1 s of wall time, so a wildly different
     * tick count means the IRQ source is misbehaving (e.g. lost ticks). */
	uint32_t expected = g_frequency ? g_frequency : 100;
	uint32_t lo_bound = expected / 2;
	uint32_t hi_bound = expected * 2;
	if (measured >= lo_bound && measured <= hi_bound) {
		g_frequency = (uint32_t)measured;
		kprintf("Timer: TSC-calibrated frequency = %u Hz\n",
			g_frequency);
		timer_enable_reliable_tsc_precise_time();
		return 1;
	}

	kprintf("Timer: TSC calibration out of range (%lu ticks/sec, expected ~%u), keeping %u Hz\n",
		(unsigned long)measured, expected, g_frequency);
	return 0;
}

/*
 * timer_calibrate_hpet — HPET-based calibration.
 *
 * HPET is a memory-mapped monotonic counter with a known period
 * (g_hpet_period_fs). It is far more reliable than the CMOS RTC for
 * measuring a 1-second window, especially in VirtualBox where RTC
 * update-in-progress (UIP) transitions are frequently missed and the
 * "1 second" boundary detection ends up spanning many real seconds.
 *
 * Returns 1 on success, 0 if HPET is unavailable or out of range.
 */
static int timer_calibrate_hpet(void)
{
	if (!g_hpet_available || g_hpet_period_fs == 0) {
		return 0;
	}

	/* Counter increments every g_hpet_period_fs femtoseconds.
     * Ticks per second = 1e15 / period_fs. */
	uint64_t hpet_one_second =
		1000000000000000ULL / (uint64_t)g_hpet_period_fs;
	if (hpet_one_second == 0) {
		return 0;
	}

	uint64_t t0 = g_tick_irqs;
	uint64_t hpet_start = hpet_read_counter();
	uint64_t tsc_start = rdtsc();

	/* Spin until 1 second of HPET counts has elapsed. */
	while ((hpet_read_counter() - hpet_start) < hpet_one_second)
		__asm__ volatile("pause");

	uint64_t t1 = g_tick_irqs;
	uint64_t tsc_end = rdtsc();
	uint64_t measured = t1 - t0;

	uint32_t expected = g_frequency ? g_frequency : 100;
	uint32_t lo_bound = expected / 2;
	uint32_t hi_bound = expected * 2;
	if (measured >= lo_bound && measured <= hi_bound) {
		g_frequency = (uint32_t)measured;
		kprintf("Timer: HPET-calibrated frequency = %u Hz\n",
			g_frequency);

		/* Calibrate TSC frequency from the same 1-second HPET window. */
		uint64_t tsc_delta = tsc_end - tsc_start;
		if (!lapic_tsc_is_reliable() && tsc_delta > 100000000ULL &&
		    tsc_delta < 20000000000ULL) {
			lapic_set_tsc_freq(tsc_delta);
			kprintf("Timer: HPET-calibrated TSC freq = %lu Hz\n",
				(unsigned long)tsc_delta);
		}
		timer_enable_reliable_tsc_precise_time();
		return 1;
	}

	kprintf("Timer: HPET calibration out of range (%lu ticks/sec, expected ~%u)\n",
		(unsigned long)measured, expected);
	return 0;
}

/*
 * Calibrate the actual timer frequency by measuring ticks over a known
 * time interval.
 *
 * Method 1 (preferred): HPET counter (most reliable, ~1s)
 * Method 2:             CMOS RTC second boundaries (~2s, broken on VBox)
 * Method 3 (fallback):  TSC-timed 1-second measurement
 *
 * Must be called AFTER the timer interrupt is running (PIT or LAPIC).
 */
/* The TSC frequency from one HPET second, for a machine where neither the
 * hypervisor nor CPUID states it.  Returns 1 when it was set. */
static int timer_calibrate_tsc_hz_from_hpet(void)
{
	if (!g_hpet_available || !g_hpet_period_fs)
		return 0;
	uint64_t hpet_one_second =
		1000000000000000ULL / (uint64_t)g_hpet_period_fs;
	uint64_t hpet_start = hpet_read_counter();
	uint64_t tsc_start = rdtsc();

	while ((hpet_read_counter() - hpet_start) < hpet_one_second)
		__asm__ volatile("pause");

	uint64_t tsc_delta = rdtsc() - tsc_start;

	if (tsc_delta <= 100000000ULL || tsc_delta >= 20000000000ULL)
		return 0;
	lapic_set_tsc_freq(tsc_delta);
	kprintf("Timer: HPET-calibrated TSC freq = %lu Hz\n",
		(unsigned long)tsc_delta);
	return 1;
}

void timer_calibrate_frequency(void)
{
	/* A one-shot local timer ticks at exactly the rate it was started
	 * with: each tick is armed one period after the last, on the timer's
	 * own clock or on the TSC (lapic.c).  The rate is a setting, not a
	 * measurement.  Measuring it against the HPET or the TSC -- which on a
	 * hypervisor run in the guest's apparent time, and that can lag real
	 * time -- put 356 here for a tick that runs at 200 a second, and every
	 * timeout counted in ticks came out 1.8 times too long.  Only the TSC
	 * frequency may still need the HPET, where nothing states it. */
	if (lapic_clockevent_ready(0)) {
		kprintf("Timer: tick at %u Hz (one-shot local timer, %s; set, not measured)\n",
			g_frequency, lapic_tick_mode_name());
		if (!lapic_tsc_is_reliable())
			(void)timer_calibrate_tsc_hz_from_hpet();
		timer_enable_reliable_tsc_precise_time();
		return;
	}

	/* Method 1: HPET — gold standard when present. */
	if (timer_calibrate_hpet()) {
		return;
	}

	/* If rtc_read_boot_time() already determined CMOS is broken,
     * go straight to TSC fallback — no point probing CMOS again. */
	if (g_cmos_failed) {
		kprintf("Timer: CMOS not available, trying TSC calibration\n");
		if (!timer_calibrate_tsc())
			kprintf("Timer: No calibration source available, keeping %u Hz\n",
				g_frequency);
		timer_enable_reliable_tsc_precise_time();
		return;
	}

	/* Quick probe: if CMOS seconds register returns 0xFF, fall back to TSC */
	uint8_t probe = cmos_read(RTC_SECONDS);
	uint8_t reg_a = cmos_read(RTC_REG_A);

	if (probe == 0xFF || reg_a == 0xFF) {
		kprintf("Timer: CMOS not responding, trying TSC calibration\n");
		if (!timer_calibrate_tsc())
			kprintf("Timer: No calibration source available, keeping %u Hz\n",
				g_frequency);
		timer_enable_reliable_tsc_precise_time();
		return;
	}

	/* ---- Method 1: CMOS RTC second boundaries ---- */

	/* Wait for the RTC to NOT be updating (tick-based timeout: 200 ticks = 2s) */
	uint64_t start_tick = g_ticks;
	while ((cmos_read(RTC_REG_A) & RTC_UIP) && (g_ticks - start_tick < 200))
		;
	if (g_ticks - start_tick >= 200) {
		kprintf("Timer: CMOS UIP timeout, trying TSC calibration\n");
		timer_calibrate_tsc();
		timer_enable_reliable_tsc_precise_time();
		return;
	}

	uint8_t prev_sec = cmos_read(RTC_SECONDS);

	/* Wait for the second to change (first boundary) — tick-based timeout ~3s */
	start_tick = g_ticks;
	for (;;) {
		while ((cmos_read(RTC_REG_A) & RTC_UIP) &&
		       (g_ticks - start_tick < 300))
			;
		uint8_t cur_sec = cmos_read(RTC_SECONDS);
		if (cur_sec != prev_sec)
			break;
		if (g_ticks - start_tick >= 300) {
			kprintf("Timer: calibration timeout waiting for first RTC second boundary\n");
			kprintf("Timer: Falling back to TSC calibration\n");
			timer_calibrate_tsc();
			timer_enable_reliable_tsc_precise_time();
			return;
		}
	}
	uint64_t t0 = g_ticks;
	uint64_t irq0 = g_tick_irqs;
	uint64_t tsc0 = rdtsc(); /* TSC at first RTC second boundary */

	/* Wait for the second to change again (second boundary = exactly 1s later) */
	uint8_t boundary_sec;
	while ((cmos_read(RTC_REG_A) & RTC_UIP) && (g_ticks - t0 < 200))
		;
	boundary_sec = cmos_read(RTC_SECONDS);
	start_tick = g_ticks;
	for (;;) {
		while ((cmos_read(RTC_REG_A) & RTC_UIP) &&
		       (g_ticks - start_tick < 300))
			;
		uint8_t cur_sec = cmos_read(RTC_SECONDS);
		if (cur_sec != boundary_sec)
			break;
		if (g_ticks - start_tick >= 300) {
			kprintf("Timer: calibration timeout waiting for second RTC second boundary\n");
			kprintf("Timer: Falling back to TSC calibration\n");
			timer_calibrate_tsc();
			timer_enable_reliable_tsc_precise_time();
			return;
		}
	}
	uint64_t tsc1 = rdtsc(); /* TSC at second RTC second boundary */

	uint64_t measured = g_tick_irqs - irq0;
	/* Sanity bounds: configured rate ± 50 %. Some virtualized RTCs
     * (notably VirtualBox) miss UIP transitions, so the "1 s" window
     * between two second-boundary detections can actually be many
     * seconds long. In that case the measured tick count is far higher
     * than the configured rate and we must reject it — otherwise sleep()
     * and every other tick→time conversion is scaled by the same bogus
     * factor. */
	uint32_t expected = g_frequency ? g_frequency : 100;
	uint32_t lo_bound = expected / 2;
	uint32_t hi_bound = expected * 2;
	if (measured >= lo_bound && measured <= hi_bound) {
		/* Sane range — accept the measurement */
		g_frequency = (uint32_t)measured;
		kprintf("Timer: CMOS-calibrated frequency = %u Hz\n",
			g_frequency);
	} else {
		kprintf("Timer: CMOS calibration out of range (%lu ticks/sec, expected ~%u), trying TSC\n",
			(unsigned long)measured, expected);
		timer_calibrate_tsc();
		timer_enable_reliable_tsc_precise_time();
		return;
	}

	/* Calibrate TSC frequency from the same 1-second RTC window.
     * Only trust this if the CMOS measurement itself was within the
     * sanity range above; otherwise the window wasn't really 1 s. */
	uint64_t tsc_delta = tsc1 - tsc0;
	if (!lapic_tsc_is_reliable() && tsc_delta > 100000000ULL &&
	    tsc_delta < 20000000000ULL) {
		lapic_set_tsc_freq(tsc_delta);
		kprintf("Timer: RTC-calibrated TSC freq = %lu Hz\n",
			(unsigned long)tsc_delta);
	}

	timer_enable_reliable_tsc_precise_time();
}

void timer_init(uint32_t frequency_hz)
{
	if (frequency_hz < 19 || frequency_hz > 1193182) {
		WARN_ON_ONCE(
			1); /* timer_init: requested frequency %u out of PIT range */
		frequency_hz = 100; // Clamp to safe default
	}
	g_frequency = frequency_hz;

	// Calculate divisor for desired frequency
	uint32_t divisor = PIT_BASE_FREQ / frequency_hz;
	if (divisor > 65535)
		divisor = 65535;
	if (divisor < 1)
		divisor = 1;

	// Channel 0, lobyte/hibyte, rate generator mode
	outb(PIT_CMD, 0x36);

	// Send divisor low/high bytes
	outb(PIT_CHANNEL0_DATA, (uint8_t)(divisor & 0xFF));
	outb(PIT_CHANNEL0_DATA, (uint8_t)((divisor >> 8) & 0xFF));

	kprintf("PIT timer initialized at %u Hz (divisor=%u)\n", frequency_hz,
		divisor);
	(void)acpi_dev_bind_ids(g_pit_ids, 0, "pit");

	// Read CMOS RTC (or UEFI fallback) to establish wall-clock boot time
	rtc_read_boot_time();
}

void timer_start(void)
{
	irq_enable(0); // Enable IRQ0
}

/* The PIT is not the tick any more (the LAPIC timer is): mask IRQ0 and stop
 * channel 0 counting.  Masking alone is not enough under a hypervisor: the
 * virtual PIT keeps generating its 200 interrupts a second whether the guest
 * takes them or not, and a hypervisor that keeps time by the interrupts it
 * delivered (VMware's catch-up) may run the machine's apparent time ahead
 * to make up for the "missed" ones, and every emulated device paced by that
 * time with it.
 *
 * Writing the mode register stops the counter by the datasheet, but some
 * emulations act on it only once a count is loaded, or at the next
 * interrupt.  So: mode 0, a count (which stops the interrupt on those), and
 * mode 0 AGAIN.  That last write is the one that matters everywhere: it
 * leaves the counter waiting for a count that never comes, with no
 * countdown running.  Without it, the count just loaded starts one: 65536
 * counts later (55 ms) the PIT raises IRQ0 once more -- with IRQ0 masked,
 * an interrupt the guest can never take.
 *
 * Stopped first, masked second, so an interrupt raised while the counter
 * was still running is taken as usual rather than left pending behind the
 * mask. */
void timer_stop(void)
{
	uint64_t flags = local_irq_save();

	outb(PIT_CMD, 0x30); /* channel 0, lobyte/hibyte, mode 0 */
	outb(PIT_CHANNEL0_DATA, 0);
	outb(PIT_CHANNEL0_DATA, 0);
	outb(PIT_CMD, 0x30); /* mode 0 again: no count, no countdown */
	local_irq_restore(flags);

	irq_disable(0); // Disable IRQ0
}

uint64_t timer_ticks(void)
{
	return g_ticks;
}

void timer_irq_handler(int from_user)
{
	// Determine if we're on BSP or AP
	// Only BSP (CPU 0) manages global tick counter and task wakeups.
	// APs receive this via LAPIC timer at the same vector but only
	// manage their own per-CPU time slice tracking.
	int is_bsp = 1;
	if (sched_is_smp()) {
		is_bsp = (this_cpu_id() == 0);
	}
	/* The clock, read once per interrupt: the boot CPU resynchronises the
	 * tick counter to it, and every CPU charges CPU time from it.  Read
	 * before the boot CPU's seqlock write window below opens -- the
	 * PM-timer arm of this reads that seqlock. */
	uint64_t now_us = timer_get_precise_us();

#ifdef SERIAL_ENABLED
	/* The serial console's queued output leaves as the UART takes it
	 * (the console itself never waits for the port). */
	if (is_bsp)
		serial_poll();
#endif

	if (is_bsp) {
		/* What the tick counter SHOULD read, from the free-running
		 * hardware clock.
		 *
		 * Computed before the seqlock write window opens, because the
		 * PM-timer arm of timer_get_precise_us() reads that seqlock
		 * and would spin on its own CPU forever inside it.
		 *
		 * Why it exists at all: every timed wait in this kernel --
		 * nanosleep, select, poll, the futex deadlines -- counts
		 * g_ticks, and a plain increment makes that a count of
		 * INTERRUPT DELIVERIES, not of time.  Under a busy hypervisor
		 * host the two come apart in both directions: the boot CPU is
		 * descheduled for hundreds of milliseconds (no deliveries, the
		 * counter stalls, sleeps oversleep), and on resume the missed
		 * periods are injected back to back (a burst of deliveries in
		 * microseconds, and every armed timeout expires at once --
		 * observed as a 200 ms nanosleep taking 1095 ms and the four
		 * timed waits after it all returning in 0 ms).  Durations must
		 * come from a clock; the interrupt is only the sampling event.
		 * So each tick RESYNCHRONISES the counter to the clock: a
		 * burst collapses into one forward correction that matches
		 * real elapsed time, and an early expiry becomes impossible.
		 * The increment remains as the floor so the counter still
		 * advances on machines where the clock cannot say (very early
		 * boot, when the fallback is itself derived from g_ticks and
		 * the resync is an exact no-op). */
		uint64_t want_ticks = now_us * (uint64_t)g_frequency / 1000000ULL;

		/* Seqlock write: odd = updating, even = stable */
		WARN_ON_ONCE(
			g_tick_seq &
			1); /* seqlock is odd on BSP tick entry: previous tick never closed the write window — readers will spin forever */
		g_tick_seq++;
		__asm__ volatile("" ::: "memory");

		if (want_ticks > g_ticks)
			g_ticks = want_ticks;
		else
			g_ticks++;
		g_tick_irqs++;

		/* Accumulate real wall-clock microseconds from PM Timer deltas.
         * Each delta represents actual elapsed time since last BSP tick,
         * immune to virtual LAPIC timer jitter on VMware.  Only the PM
         * timer arm of the fallback clock reads the sum: not with an
         * HPET, and not once the TSC is the clock.  A hypervisor traps
         * every read of the port, a hundred thousand cycles and more
         * under Hyper-V, and this one was on every tick. */
		if (g_pmtimer_available && !g_hpet_available &&
		    !__atomic_load_n(&g_tsc_base_ready, __ATOMIC_ACQUIRE)) {
			uint32_t pm_now = pmtimer_read();
			uint32_t delta = (pm_now - g_pm_last) & g_pmtimer_mask;
			g_total_us += (uint64_t)delta * 1000000ULL / 3579545ULL;
			g_pm_last = pm_now;
		}

		__asm__ volatile("" ::: "memory");
		g_tick_seq++;

		// Feed entropy from timer jitter
		entropy_add_timer_jitter();

		/* Sample the load average BEFORE waking expired sleepers.
		 *
		 * Order matters, and getting it wrong made the load average
		 * meaningless.  sched_calc_load() counts tasks in READY or
		 * RUNNING; sched_wake_expired_sleepers() marks every sleeper
		 * whose timer has expired READY.  Sampling right after that
		 * pass, in the same tick, caught every one of them still
		 * queued -- none had run yet.
		 *
		 * That is not a rare coincidence: poll/select park with a
		 * one-tick timeout (poll_sleep_until_next_tick), so every task
		 * waiting in poll expires on EVERY tick.  With an X session up
		 * -- server, window manager, terminal, clock, xload -- that
		 * pinned the count at the number of polling clients while the
		 * CPUs sat 98% idle, because each one wakes, looks at its fds
		 * for microseconds and parks again.
		 *
		 * Sampling first counts a task only if it was runnable at the
		 * END of the previous tick, which is what the average is meant
		 * to measure.  Tasks that stay runnable across ticks (the real
		 * load) are still counted every time; tasks woken by I/O and
		 * not yet run are still READY and still counted.
		 *
		 * The interval is 501 ticks rather than 500: a period that
		 * shares a factor with other periodic work samples the system
		 * in lockstep with it, measuring the phase instead of the
		 * load. */
		if ((g_ticks % 501) == 0) {
			sched_calc_load();
		}

		// Wake any tasks whose sleep timer has expired and check signal timers
		// This handles alarm(), itimer, and wakes sleeping tasks
		sched_wake_expired_sleepers(g_ticks);
		/* High-resolution timers: the only expiry path without an HPET
		 * comparator, and the safety net with one. */
		hrtimer_tick();

		// Page cache: signal periodic dirty writeback
		pagecache_timer_tick(g_ticks);
	}

	// Per-CPU: manage this CPU's current task time slice
	task_t *cur = sched_current();
	if (cur) {
		// Accounting: charge a tick to user or system time.
		// Skip idle tasks and the bootstrap task (PID 0) — their CPU time
		// should not be counted.
		// Guard: this_cpu() reads %gs:0 which faults before percpu_init(),
		// so only attempt the idle-task check after SMP is initialized.
		int skip = (cur->id == 0);
		if (!skip && sched_is_smp()) {
			percpu_t *cpu = this_cpu();
			if (cur == cpu->idle_task)
				skip = 1;
		}
		/* Charge the REAL time since this CPU's previous interrupt,
		 * not "one tick".  The boot CPU runs at the rate its timer was
		 * calibrated to and the others at whatever their LAPIC timers
		 * were programmed for, and the two differ by an integer
		 * factor on a virtual machine -- counted as ticks and divided
		 * by one rate, a busy process on the other CPUs showed twenty
		 * times its real share (12000% on six processors).  Measured,
		 * the rates cancel out.
		 *
		 * The interval is bounded: after a long stall (the hypervisor
		 * descheduling this CPU, or the first interrupt after boot)
		 * the whole gap would otherwise be charged to whoever happens
		 * to be running now. */
		static uint64_t boot_last_us; /* before the per-CPU area exists */
		uint64_t *last_us = sched_is_smp() ? &this_cpu()->acct_last_us :
						     &boot_last_us;
		uint64_t delta_us = *last_us ? now_us - *last_us : 0;

		*last_us = now_us;
		if (delta_us > 1000000ULL)
			delta_us = 1000000ULL;
		/* Only a task on THIS processor consumes its time.  The
		 * current-task pointer can still name one that was pulled to
		 * another processor and runs there now; charging it here as
		 * well would count the same interval twice.  A task that has
		 * marked itself blocked but not been switched away from yet
		 * is still executing here -- in the scheduler, or spinning in
		 * a wait -- and that is its system time. */
		if (!skip && sched_is_smp() && cur->on_cpu != this_cpu_id())
			skip = 1;
		/* The same interval in this CPU's own totals. */
		if (sched_is_smp()) {
			percpu_t *cpu = this_cpu();
			uint64_t *total =
				skip ? &cpu->acct_idle_us :
				cur->privilege == TASK_USER && from_user ?
				       &cpu->acct_user_us :
				       &cpu->acct_system_us;

			__atomic_store_n(total, *total + delta_us,
					 __ATOMIC_RELAXED);
			/* When exactly the tick came nobody can tell. */
			cpu->syscall_stack_random += rdtsc();
		}
		if (!skip && delta_us) {
			/* What the interrupt landed in is on the interrupt
			 * frame the caller read for us.  The task's
			 * preempt_frame cannot answer this: it is published on
			 * the way OUT of an interrupt and cleared on resume, so
			 * here it is NULL for a task running in user mode --
			 * which charged every user tick to system time and
			 * left `us' at zero in top for as long as it existed. */
			if (cur->privilege == TASK_USER && from_user)
				cur->utime_us += delta_us;
			else
				cur->stime_us += delta_us;
			/* The same time counts down the process's
			 * ITIMER_VIRTUAL (user time) and ITIMER_PROF (all
			 * of it). */
			signal_cputime_tick(cur, delta_us,
					    cur->privilege == TASK_USER &&
						    from_user);
			posix_timers_cpu_tick(cur);
		}

		sched_tick_account(cur);
		if (cur->remaining_ticks > 0) {
			cur->remaining_ticks--;
		}
		// Always request preemption when the timeslice expires, regardless
		// of task state.  In particular, a ZOMBIE task (killed by signal
		// while running) sits in an `sti; hlt` loop waiting to be preempted
		// off this CPU.  If we only checked RUNNING/READY here, the ZOMBIE
		// would never get need_resched set, sched_preempt would never be
		// called, and sched_remove_task on another CPU would spin forever
		// waiting for this CPU to context-switch away.
		if (cur->remaining_ticks == 0) {
			sched_set_need_resched(cur);
		}
	}

	// Per-CPU load balancing: periodically pull tasks from busiest CPU
	// Use per-CPU timer_ticks (incremented in percpu) to avoid depending
	// on g_ticks which is only updated by BSP.  When g_ticks==0
	// (BSP hasn't started yet), (0 % 50)==0 would fire load balance on
	// EVERY AP timer interrupt, causing massive spinlock contention.
	if (sched_is_smp()) {
		percpu_t *cpu = this_cpu();
		cpu->timer_ticks++;
		cpu_clock_tick(cpu->cpu_id);
		if ((cpu->timer_ticks % 50) == 0) {
			sched_load_balance();
		}
	}

	// Only BSP calls sched_tick for global statistics
	if (is_bsp) {
		sched_tick();
		console_cursor_update(); /* cursor blink: called once per tick on BSP */
		drm_console_tick(); /* a console wake a print had to defer */
	}
}
