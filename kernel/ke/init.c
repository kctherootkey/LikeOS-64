// LikeOS Kernel Initialization
//
// Copyright (C) 2026 The LikeOS Project

void vmwgfx_init(void);
int i915_init(void);
void drm_console_start_worker(void);
#include <kernel/fs/sysfs.h>
#include <kernel/dev/rand/random.h>
#include <kernel/dev/sound/snd.h>
void procfs_init(void);
#include <kernel/fs/tmpfs.h>
#include <kernel/ke/hrtimer.h>
#include <kernel/ke/fpu.h>
#include <kernel/io/console.h>
#include <kernel/fs/vfs.h>
#include <kernel/ke/interrupt.h>
#include <kernel/dev/input/keyboard.h>
#include <kernel/dev/input/mouse.h>
#include <kernel/mm/memory.h>
#include <kernel/dev/video/fbdev.h>
#include <kernel/mm/pti.h>
#include <kernel/mm/slab.h>
#include <kernel/io/scrollbar.h>
#include <kernel/dev/video/fb.h>
#include <kernel/dev/video/vmsvga2.h>
#include <kernel/hal/pci.h>
#include <kernel/dev/hid/ps2.h>
#include <kernel/hal/ioapic.h>
#include <kernel/ke/cpu_area.h>
#include <kernel/ke/modmap.h>
#include <kernel/ke/xhci_boot.h>
#include <kernel/ke/storage.h>
#include <kernel/hal/serial.h>
#include <kernel/dev/ata/ahci.h>
#include <kernel/dev/nvme/nvme.h>
#include <kernel/dev/block/blkdev.h>
#include <kernel/ke/userinit.h>
#include <kernel/ke/vdso.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/sched.h>
#include <kernel/io/tty.h>
#include <kernel/fs/devfs.h>
#include <kernel/mm/shm.h>
#include <kernel/mm/vmscan.h>
#include <kernel/hal/acpi.h>
#include <kernel/ke/workqueue.h>
#include <kernel/dev/gpio/gpiolib.h>
#include <kernel/hal/dmi.h>
#include <kernel/dev/i2c/i2c.h>
#include <kernel/dev/hid/i2c-hid/i2c-hid.h>
#include <kernel/dev/input/mousedev.h>
#include <kernel/hal/efi.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/smp.h>
#include <kernel/hal/lapic.h>
#include <kernel/hal/cpu_pstate.h>
#include <kernel/dev/hid/usb_hid.h>
#include <kernel/dev/usb/usb_serial.h>
#include <kernel/net/net.h>
#include <kernel/dev/nic/wireless/wl_drivers.h>
#include <kernel/uapi/types.h>
#include <kernel/ke/futex.h>
#include <kernel/ke/rcu.h>
#include <kernel/uapi/bug.h>
#include <kernel/dev/md/dm.h>

void system_startup(boot_info_t *boot_info);
void kernel_main(boot_info_t *boot_info);

static xhci_boot_state_t g_xhci_boot;
static storage_fs_state_t g_storage_state;
static uint64_t
	g_rsdp_address; // Saved RSDP address (copied before identity unmap)
uint64_t g_boot_smbios_entry; // SMBIOS entry points from the bootloader
uint64_t g_boot_smbios3_entry;
static uint64_t
	g_smp_trampoline_address; // Saved SMP trampoline address from bootloader
static uint64_t g_boot_epoch_saved; // Saved boot epoch from UEFI GetTime

/* The boot information, copied out of the boot loader's memory: that is
 * ordinary free memory once mm_initialize_physical_memory() has run. */
static boot_info_t g_boot_info_copy;

/* The random numbers in it are for this kernel alone. */
static void boot_seed_wipe(boot_info_t *boot_info)
{
	mm_memset(boot_info->seed, 0, sizeof(boot_info->seed));
	__asm__ volatile("" : : "r"(boot_info->seed) : "memory");
}

/* Poll the controllers that have no interrupt to announce themselves: USB
 * hotplug, the boot controllers, the input devices, and storage arrival.
 *
 * This used to be the tail of the boot sequence, run by the boot thread in a
 * loop that never ended.  That made the boot processor unavailable for
 * scheduling -- the boot thread cannot be preempted, so anything queued there
 * was served once per lap of this loop, after every poll below, instead of when
 * it became runnable.  As a task it is ordinary work: it runs where there is
 * room for it, it is preempted like anything else, and the processor it happens
 * to be on is still free to run everything else.
 *
 * Console input is handled here too, so the sleep is short: it bounds how long
 * a keystroke can wait.  When there was input, come straight back round --
 * somebody is typing, and more is likely already waiting. */
static uint8_t g_devpoll_stack[16384] __attribute__((aligned(16)));

static void devpoll_thread(void *arg)
{
	(void)arg;

	for (;;) {
		int handled_input = userinit_tick();

		xhci_boot_poll(&g_xhci_boot);
		xhci_hotplug_poll(&g_xhci);
		xhci_hotplug_poll(&g_xhci_hid);
		usbhid_poll();
		mouse_poll();
		storage_fs_poll(&g_storage_state);
		timer_host_time_sync_poll();

		if (!handled_input) {
			task_t *self = sched_current();

			if (self) {
				self->wait_channel = (void *)&g_devpoll_stack;
				self->wakeup_tick = timer_ticks() + 1;
				task_set_blocked(self);
				sched_schedule();
				self->wakeup_tick = 0;
				self->wait_channel = NULL;
				if (self->state != TASK_RUNNING)
					self->state = TASK_RUNNING;
			}
		}
	}
}

__no_stack_protector void kernel_main(boot_info_t *boot_info)
{
	/* The firmware may have left interrupts on, and the timer's comes as
	 * vector 8 until interrupts_init() has moved it: a double fault to
	 * the table loaded here. */
	__asm__ volatile("cli" ::: "memory");
	/* Before the first BUG_ON() and WARN_ON(): they are exceptions. */
	traps_init_early();
	BUG_ON(boot_info == NULL);

	/* Enforce CR0.WP on the boot processor before anything else runs.
	 *
	 * WP (bit 16) makes supervisor writes honour the read-only bit in a
	 * PTE; with it clear, ring 0 writes straight through read-only user
	 * mappings, and everything this kernel builds on them -- read-only
	 * program text, fork's copy-on-write -- silently stops holding.  The
	 * AP trampoline sets CR0 to 0x80010033 explicitly, WP included, but
	 * the BSP inherits whatever the firmware left, so pin it here rather
	 * than trust that every firmware agrees. */
	{
		uint64_t cr0;

		__asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
		if (!(cr0 & (1ULL << 16)))
			__asm__ volatile("mov %0, %%cr0" ::"r"(cr0 |
							       (1ULL << 16)));
	}

	mm_memcpy(&g_boot_info_copy, boot_info, sizeof(g_boot_info_copy));
	if (boot_info->kaslr_magic == BOOT_KASLR_MAGIC)
		boot_seed_wipe(boot_info);
	boot_info = &g_boot_info_copy;
	/* The direct map's real extent first: the console's framebuffer setup
	 * below already asks whether the framebuffer lies inside it. */
	mm_init_direct_map_limit(boot_info);
	console_init((framebuffer_info_t *)&boot_info->fb_info);
	console_init_fb_optimization();
	system_startup(boot_info);
}

__no_stack_protector void system_startup(boot_info_t *boot_info)
{
	BUG_ON(boot_info == NULL);
	WARN_ON_ONCE(boot_info->fb_info.horizontal_resolution == 0 ||
		     boot_info->fb_info.vertical_resolution ==
			     0); /* UEFI framebuffer has zero resolution */
	console_set_color(10, 0);
	/* The version comes from the build (LIKEOS_VERSION in the Makefile, which
	 * KERNEL_CFLAGS passes in as a define), so the boot banner and what
	 * uname(2) reports cannot drift apart -- this line used to be a
	 * hardcoded "v0.2" while uname already reported the real one.  The
	 * fallback mirrors the one in sys_uname for a build without the define. */
#ifdef LIKEOS_VERSION
	kprintf("\nLikeOS Kernel v%s\n\n", LIKEOS_VERSION);
#else
	kprintf("\nLikeOS Kernel\n\n");
#endif
	console_set_color(15, 0);

	kprintf("64-bit Long Mode Active\n");
	kprintf("Framebuffer: %ux%u (%u bpp, pitch %u)\n",
		boot_info->fb_info.horizontal_resolution,
		boot_info->fb_info.vertical_resolution,
		boot_info->fb_info.bytes_per_pixel * 8,
		boot_info->fb_info.pixels_per_scanline);

	interrupts_init();

	uint64_t memory_size = boot_info->mem_info.total_memory;
	if (memory_size < 256 * 1024 * 1024) {
		memory_size = 256 * 1024 * 1024;
	}

	// Store UEFI memory map before initializing memory manager
	// This allows us to mark UEFI reserved regions as off-limits
	mm_initialize_from_boot_info(boot_info);

	mm_initialize_physical_memory(memory_size);
	mm_initialize_virtual_memory();
	mm_initialize_heap();

	// Initialize page table pool (needs heap ready, before SLAB)
	mm_init_pt_pool();

	// Initialize SLAB allocator (dynamic kernel heap)
	slab_init();

	/* A framebuffer too large for the static back buffer was drawn to
	 * directly until now: its back buffer comes from the heap, which
	 * exists from here on.  Does nothing when it is already set up. */
	fb_optimize_heap_ready();
	console_init_fb_optimization();

	mm_print_memory_stats();

	/* Do programs need page tables of their own?  Before the kernel's code
	 * becomes read-only, and before anything asks pti_on(). */
	boot_info->cmdline[sizeof(boot_info->cmdline) - 1] = '\0';
	pti_init(boot_info->rootid_magic == BOOT_ROOTID_MAGIC ?
			 boot_info->cmdline :
			 NULL,
		 boot_info->rsdp_address &&
				 boot_info->rsdp_address < 0xFFFFF000ULL ?
			 (const char *)boot_info->rsdp_address + 9 :
			 NULL);

	mm_enable_nx();
	mm_remap_kernel_with_nx();
	/* From here on the per-CPU area is there, but nobody may ask for it
	 * before percpu_init(). */
	BUG_ON(!cpu_area_create(0));
	cpu_area_load(0);
	BUG_ON(!pti_map_cpu(0));
	pti_init_cpu();
	mm_enable_smep_smap();
	/* Extended register state: pick XCR0 and size the per-task save
	 * image before the first task_t is built around it. */
	fpu_init_bsp();
	fpu_init_cpu();

	// Request max-performance CPU frequency behavior (enable HWP, EPP=0) so the
	// core does not linger in a low idle P-state.  Per-CPU MSR; APs do the same
	// in ap_entry().  BSP prints the one-line summary.
	cpu_pstate_init(1);

	// Before removing identity mapping, remap framebuffer pointers to direct map
	console_remap_to_direct_map();
	fb_optimize_remap_to_direct_map();

	// Save RSDP address before identity mapping is removed (boot_info is in low memory)
	g_rsdp_address = boot_info->rsdp_address;

	// The SMBIOS entry points, when the bootloader is new enough to report
	// them (the magic says the fields exist).
	if (boot_info->smbios_magic == BOOT_SMBIOS_MAGIC) {
		g_boot_smbios_entry = boot_info->smbios_address;
		g_boot_smbios3_entry = boot_info->smbios3_address;
	}

	// The saved display setting and the firmware's display modes.
	fbdev_boot_display_init(boot_info);

	// The boot partition's identity and the boot command line, by which
	// the storage bootstrap finds the root filesystem (BOOT_ROOTID_MAGIC).
	storage_boot_info_save(boot_info);

	// The UEFI runtime services the bootloader passed on (efi_init below).
	efi_boot_info_save(boot_info);

	// Save SMP trampoline address from bootloader
	g_smp_trampoline_address = boot_info->smp_trampoline_addr;

	// Save boot epoch from UEFI GetTime (before identity unmap)
	g_boot_epoch_saved = boot_info->boot_epoch;

	// Switch to a kernel stack in higher-half space before removing identity mapping
	// The current stack is in low memory (set up by bootloader)
	// This function does NOT return - it switches stacks and calls continue_system_startup
	mm_switch_to_kernel_stack();

	// Never reached - execution continues in continue_system_startup()
	for (;;)
		__asm__ volatile("hlt");
}

// This function continues system startup after switching to the kernel stack
// and removing identity mapping. Called from mm_switch_to_kernel_stack()
__no_stack_protector void continue_system_startup(void)
{
	// Establish per-CPU GS base and stack canary FIRST, before any
	// stack-protected callee runs (compiler emits gs:104 canary loads).
	percpu_init();
	mm_initialize_syscall();

	/* An interrupt finds its per-CPU data from here on. */
	__asm__ volatile("sti");

	/* Random numbers, before anything asks for them: what differs from
	 * boot to boot and from machine to machine first. */
	{
		uint64_t boot[] = { g_boot_epoch_saved, g_rsdp_address,
				    g_boot_smbios_entry, g_boot_smbios3_entry,
				    g_smp_trampoline_address };

		random_add_seed(boot, sizeof(boot), 0);
		/* What the boot loader drew for us. */
		if (g_boot_info_copy.kaslr_magic == BOOT_KASLR_MAGIC) {
			random_add_seed(g_boot_info_copy.seed,
					sizeof(g_boot_info_copy.seed),
					(g_boot_info_copy.kaslr_flags &
					 BOOT_KASLR_ENTROPY) ?
						256 :
						0);
			boot_seed_wipe(&g_boot_info_copy);
		}
		random_init();
	}
	modmap_init();

	pci_init();
	pci_enumerate();
	pci_assign_unassigned_bars();

	vfs_init();
	/* Before devfs, which exposes the shared memory namespace as /dev/shm.
	 * Initialising it here rather than lazily on first use avoids two CPUs
	 * racing to set up the table. */
	shm_init();
	devfs_init();
	vfs_register_devfs(devfs_get_ops());
	/* The sysfs-style device tree and /proc: read-only views of the
	 * PCI table and the task list. */
	sysfs_init();
	/* The firmware's runtime services and, when they work, its
	 * variables under /sys/firmware/efi. */
	efi_init();
	efivars_init();
	procfs_init();
	fbdev_boot_display_sysfs();
	tty_sysfs_init();
	/* The filesystem that lives in memory, for mount(2). */
	tmpfs_init();
	tty_init();

	static scrollbar_t system_scrollbar;
	if (scrollbar_init_system_default(&system_scrollbar) == 0) {
		scrollbar_render(&system_scrollbar);
		fb_flush_dirty_regions();
	}

	irq_enable(0);
	irq_enable(2);

	// ACPI must be ready before PS/2 PNP detection
	// so targeted firmware discovery can inspect the controller and HID
	// device nodes.
	WARN_ON_ONCE(
		g_rsdp_address ==
		0); /* RSDP not provided by bootloader: ACPI, xHCI, HPET, and timers will all fail */
	acpi_init(g_rsdp_address);
	acpi_pm_init();
	/* Extended configuration space (MCFG, every segment): the devices'
	 * capabilities above 0x100 (AER, DSN, L1 substates ...) become
	 * visible, and segments other than 0 are scanned. */
	pci_ecam_init();
	timer_init_hpet(); // Prefer HPET for precise wall-clock timing if available
	timer_init_pmtimer(); // Probe ACPI PM Timer for sub-tick interpolation
	hrtimer_init_hw(); // One HPET comparator for nanosecond deadlines

	// Detect x2APIC mode early so lapic_eoi() works for all drivers.
	// Without this, MMIO-based EOI is a no-op in x2APIC mode and
	// interrupts get stuck in the LAPIC ISR (blocking same-priority vectors).
	lapic_early_detect();

	// VMware SVGA II display adapter (QEMU -vga vmware, VMware,
	// VirtualBox VMSVGA).  On failure or absence the GOP framebuffer
	// path set up above keeps running unchanged.
	if (vmsvga2_init() == 0) {
		vmsvga2_setup_boot_mode();
		/* The display-manager interface on the same device. */
		vmwgfx_init();
	} else {
		/* Intel integrated graphics on real hardware.  A refusal at
		 * any point leaves the GOP framebuffer path as it is. */
		(void)i915_init();
	}

	/* Sound cards (HD Audio, AC'97, AudioPCI, the audio DSP): after the
	 * display drivers, so an HDMI codec finds the display side already
	 * registered.  Probing only; firmware and the worker thread come with
	 * snd_late_init() once the root filesystem is mounted. */
	snd_init();

	/* The storage stack's completion framework -- the block softirq's
	 * per-CPU done lists, its IPI and the cache topology that routes
	 * completions, and kblockd's per-CPU lists -- before the first
	 * storage driver (USB mass storage below, AHCI after it) can
	 * register a disk or complete a request.  There are no threads
	 * yet: until blk_softirq_start() completions requested from process
	 * context run in the caller. */
	blk_softirq_init();

	xhci_boot_init(&g_xhci_boot);
	usbhid_init();
	usbserial_init();

	ps2_init();
	keyboard_init();
	mouse_init();

	/* SATA disks behind AHCI controllers.  Here, with interrupts still
	 * off and no scheduler, the driver works entirely by polling: it
	 * resets each controller, brings the links up, identifies the drives
	 * and registers their disks and partitions, so that every disk is a
	 * registered block device before the storage bootstrap below starts
	 * looking for the root filesystem.  Interrupts and the per-controller
	 * worker thread come later, with ahci_late_init(). */
	/* Intel VMD domains: the NVMe drives (and root ports) the firmware
	 * hid behind a VMD are enumerated before the storage drivers look
	 * for their devices. */
	pci_vmd_init();
	ahci_init();
	/* NVMe controllers: the PCI driver registers and probe() sets each
	 * controller up (BAR, quirks, the core's objects) WITHOUT enabling
	 * it -- there are no interrupts and no scheduler yet.  The
	 * controllers come up asynchronously from nvme_late_init(). */
	nvme_init();

	storage_fs_init(&g_storage_state);
	/* A display driver's late bring-up -- firmware from the root
	 * filesystem, a thread of its own -- cannot happen here: this only
	 * sets the storage state up, the root is mounted several steps
	 * later by the polling loop, and the scheduler does not exist yet.
	 * storage.c calls drm_late_init() at the point the root is chosen. */

	// Initialize networking (E1000 NIC driver, protocol stack, DHCP)
	net_init();
	/* /sys/class/net: the interfaces, as they come and go */
	net_sysfs_init();

	futex_init();
	sched_init();
	/* The console's display-manager client can have a thread now: it went
	 * onto KMS back with the display driver, before there was a scheduler
	 * to give it one, and has been pushing its updates inline since. */
	drm_console_start_worker();
	/* The shared work queues (kernel/ke/workqueue.c): their worker
	 * threads exist from here on and start running with the scheduler;
	 * items queued before that wait for them. */
	workqueue_init();
	/* The device-mapper (kernel/dev/md): its I/O work queue, major 253,
	 * /dev/mapper/control.  Mapped devices appear when userland asks. */
	(void)dm_init();
	/* The ACPI work queues: from here on the methods the SCI handler
	 * defers and the EC's queries run in them, never in interrupt
	 * context (whatever acpi_init deferred is queued first). */
	acpi_late_init();

	/* The primordial task established by sched_init() is the sole root origin
	 * of the credential system (real/effective/saved uid/gid all 0).  Every
	 * other task inherits its credentials from a spawning task, so none is
	 * silently born privileged.  Assert that initial security context here so a
	 * regression in the "init is root" invariant is caught at boot. */
	BUG_ON(!current_is_root());

	// Mask ACPI SCI permanently — level-triggered EC GPE 0x66 fires
	// continuously on this platform, causing an interrupt storm that
	// blocks init progress.  We don't need EC events (battery/thermal)
	// for PS/2 keyboard/mouse operation.  (Should a device sharing the
	// SCI's line unmask it, the SCI handler runs no AML: GPE methods and
	// EC queries go to the ACPI work queues, and the EC's GPE stays off
	// until its events are queried, so a held level cannot storm.)
	uint32_t sci_gsi = acpi_get_sci_gsi();
	if (sci_gsi)
		ioapic_mask_gsi((uint8_t)sci_gsi);

	// Initialize SMP support
	smp_init(g_smp_trampoline_address);

	// Boot Application Processors (APs)
	smp_boot_aps();
	kprintf("SMP: %u CPU(s) online\n", smp_get_cpu_count());
	sysfs_cpu_init();

	timer_set_boot_epoch(g_boot_epoch_saved);

	// Spawn one ksoftirqd kernel thread per CPU before enabling interrupts.
	// These threads sleep until softirq_raise() bumps a pending vector for
	// their CPU; the IRQ-tail drain handles the common case but ksoftirqd
	// catches sustained load and any vectors raised from non-IRQ context.
	{
		extern void ksoftirqd_start_all(void);
		ksoftirqd_start_all();
	}
	/* RCU's grace-period threads, one pinned to each CPU that is online
	 * now (kernel/ke/rcu.c).  Until here synchronize_rcu() returned at
	 * once (nothing reads before the APs run) and call_rcu() callbacks
	 * waited.  Without them no grace period could ever be detected. */
	BUG_ON(rcu_init() != 0);

	// Enable interrupts (SCI stays masked — no EC event storm).
	WARN_ON_ONCE(smp_get_cpu_count() <
		     1); /* at least BSP must be online before STI */
	__asm__ volatile("sti");
	{
		/* From here on a might_sleep() with interrupts off is a bug
		 * (ke/stack_guard.c). */
		extern volatile int g_might_sleep_armed;
		__atomic_store_n(&g_might_sleep_armed, 1, __ATOMIC_RELAXED);
	}

	// Send DHCP DISCOVER now that interrupts are enabled and the E1000
	// can actually receive the OFFER response.
	net_start_dhcp();

	/* The boot CPU's tick: 200 Hz.  That is the rate the system has in fact
	 * been running at -- the PIT and the LAPIC timer used to fire 100 Hz
	 * each, on the same vector -- and what everything timed has been tuned
	 * against; now one source produces it, evenly spaced. */
	timer_init(200);

	// Use LAPIC timer when available — it was already calibrated in smp_init()
	// and is 100% reliable on all platforms (QEMU, VMware, bare metal).
	// PIT delivery via virtual wire (ExtINT→LINT0) is unreliable: VMware
	// may deliver it sporadically (just enough to pass a tick-detection test,
	// then nearly stop), causing g_ticks to crawl and all sleeps to hang.
	//
	// The PIT is MASKED once the LAPIC timer runs.  Its IRQ0 was unmasked
	// early in boot and never masked again, and it arrives on the LAPIC
	// timer's own vector (0x20), so both drove the tick: twice the rate
	// the timer was set to, from two sources that drift apart.  VMware
	// measured exactly 200 and the calibration accepted it; a ThinkPad
	// measured 201, every calibration (HPET, CMOS, TSC) rejected it as
	// more than twice the expected 100 Hz, and the kernel kept counting
	// 201 interrupts a second as if they were 100.
	if (lapic_is_available()) {
		/* PIT first: once this CPU's local timer runs one-shot, every
		 * interrupt on the shared vector is taken for the local
		 * timer's, and only the local APIC is acknowledged
		 * (interrupt.c). */
		timer_stop();
		lapic_timer_start(200);
		kprintf("Timer: using LAPIC timer at 200 Hz\n");
	} else {
		// No LAPIC — legacy PIT IRQ0 (old hardware / single-CPU)
		timer_start();
		kprintf("Timer: using PIT at 200 Hz\n");
	}

	// Measure the actual tick rate against the CMOS RTC second boundary.
	// LAPIC timer calibration (via PIT ch2) can be inaccurate in virtual
	// machines, leading to g_frequency diverging from the real tick rate.
	// This takes ~2 seconds but keeps wall-clock time accurate.
	timer_calibrate_frequency();

	/* GPIO / pin controllers (Intel PCH and SoC, AMD FCH) from the ACPI
	 * namespace: probing maps their registers, masks every pad
	 * interrupt and requests the controllers' shared interrupt lines,
	 * so it needs interrupts on and the interrupt core; it comes before
	 * the drivers whose devices signal through GPIO pads. */
	gpio_pinctrl_init();
	/* The platform identification (SMBIOS) for user space: /sys/
	 * devices/virtual/dmi/id, which input and hardware quirk tables key
	 * on. */
	dmi_sysfs_init();

	/* I2C: the core (and /dev/i2c-N), then the DesignWare controllers
	 * (Intel LPSS PCI functions, ACPI-described Intel/AMD controllers).
	 * Each adapter creates the clients firmware lists for it (touchpads)
	 * as it registers; a client whose interrupt line's GPIO controller
	 * is missing is retried at the end.  After the GPIO controllers,
	 * whose interrupts the clients use. */
	i2c_core_init();
	i2c_designware_init();
	/* The console pointer bridge first, so it attaches to the input
	 * devices of the touchpads the I2C-HID driver brings up next (it
	 * feeds them to the console and /dev/input/event1 until user space
	 * opens them).  Then the I2C-HID transport -- and the HID core's
	 * drivers with it -- binding to the clients the adapters created;
	 * deferred ones are retried by the late init. */
	mousedev_init();
	i2c_hid_acpi_init();
	i2c_core_late_init();

	/* The storage stack's threads -- kblksoftirqd/N, which takes over
	 * the block softirq of CPU N when a run at an interrupt tail exceeds
	 * its bounds or work is raised outside an interrupt, and kblockd/N,
	 * the per-CPU workers for queue runs, timeouts and requeues.  Started
	 * before the disk controllers leave polled mode, so the first
	 * completion an AHCI interrupt hands on finds them running. */
	blk_softirq_start();
	/* AHCI controllers leave polled mode here.  This is the first point
	 * where everything the switch needs exists: interrupts are on (an
	 * MSI or INTx handler can actually be called), the scheduler runs
	 * (the per-controller "kahci" error-handling thread can be created
	 * with sched_add_task), the local timer ticks at its calibrated rate
	 * (command timeouts on hrtimers and tick deadlines measure real
	 * time).  And it is still before storage_fs_set_ready() below, so the
	 * root filesystem is mounted -- and every later disk access made --
	 * with interrupt-driven I/O and error handling in place, not by the
	 * boot-time polling path.  Runs on the boot thread and does not
	 * sleep; anything long is handed to the kahci threads. */
	ahci_late_init();
	/* NVMe controllers come up here, each in its own reset work on
	 * kblockd (enable, I/O queues on per-CPU interrupt vectors, namespace
	 * scan); their disks register as they appear, and the storage
	 * bootstrap accepts a root disk that registers late.  Does not
	 * wait. */
	nvme_late_init();
#ifdef SERIAL_ENABLED
	/* The serial log leaves through its own thread from now on: the
	 * console never waits for the UART (a hypervisor's virtual port can
	 * be slow for seconds while the host is busy). */
	serial_start_thread();
#endif

	// Wait for DHCP to complete before starting the shell so that DNS
	// and routing are ready for the very first user command.
	{
		uint64_t dhcp_deadline =
			timer_ticks() + timer_s_to_ticks(5);
		while (!dhcp_configured() && timer_ticks() < dhcp_deadline) {
			__asm__ volatile("hlt"); // sleep until next interrupt
		}
	}

	/* The vDSO, before the first process: the clock is set up. */
	vdso_init();
	userinit_start();
	storage_fs_set_ready(&g_storage_state);
	keyboard_activate();

	/* Gives memory back from the caches when free memory runs low. */
	vm_reclaim_start();

	/* Wireless: the drivers probe from their own thread once the root
	 * filesystem (their firmware) is mounted. */
	wl_late_init();

	{
		task_t *t = sched_add_task(devpoll_thread, 0, g_devpoll_stack,
					   sizeof(g_devpoll_stack));
		const char *nm = "kdevpoll";
		unsigned i = 0;

		BUG_ON(t == NULL);
		for (; nm[i] && i < sizeof(t->comm) - 1; i++)
			t->comm[i] = nm[i];
		t->comm[i] = '\0';
	}

	/* The boot thread's work is done, and it must not stay as what this
	 * processor runs when nothing else is ready -- see sched_bsp_park(). */
	sched_bsp_park();
}
