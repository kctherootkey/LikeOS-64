// LikeOS -- Intel integrated graphics: probe and the DRM backend.
//
// The device is found on the PCI bus, named from the table, and brought
// up in layers: registers and forcewake, the global GTT and stolen
// memory, the interrupt vector, then the DRM device node.  Every layer
// can refuse, and a refusal at any point tears down what came before and
// leaves the machine on the boot framebuffer -- the driver's presence
// must never cost a screen.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/dev/video/gpu/i915/display/intel_display_legacy.h>
#include <kernel/dev/video/gpu/i915/i915_drv.h>
#include <kernel/dev/video/gpu/i915/i915_reg.h>
#include <kernel/dev/video/gpu/i915/i915_xe2_reg.h>
#include <kernel/dev/video/gpu/i915/i915_lmem.h>
#include <kernel/dev/video/gpu/i915/display/intel_audio.h>
#include <kernel/dev/video/gpu/i915/i915_legacy.h>
#include <kernel/dev/video/fbdev.h>
#include <kernel/uapi/drm/i915_drm.h>
#include <kernel/uapi/ioctl.h>
#include <kernel/io/console.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/uaccess.h>
#include <kernel/mm/memory.h>

struct i915_device g_i915;

/* ---- PCH detection ------------------------------------------------------- */

struct pch_id {
	uint16_t base, mask;
	uint8_t pch;
	const char *name;
};

/* The ISA bridge's device id names the south bridge in its upper nine
 * bits: every entry is matched under 0xff80, so a type whose ids share
 * the upper byte with another's (Cannon Point LP after Sunrise Point LP,
 * Comet Point-V after Cannon Point, Wildcat Point after Lynx Point) is
 * told apart. */

static const struct pch_id pch_ids[] = {
	{ 0x3b00, 0xff80, I915_PCH_IBX, "Ibex Peak" },
	{ 0x1c00, 0xff80, I915_PCH_CPT, "Cougar Point" },
	{ 0x1e00, 0xff80, I915_PCH_PPT, "Panther Point" },
	{ 0x8c00, 0xff80, I915_PCH_LPT, "Lynx Point" },
	{ 0x9c00, 0xff80, I915_PCH_LPT, "Lynx Point LP" },
	{ 0x8c80, 0xff80, I915_PCH_WPT, "Wildcat Point" },
	{ 0x9c80, 0xff80, I915_PCH_WPT, "Wildcat Point LP" },
	{ 0xa100, 0xff80, I915_PCH_SPT, "Sunrise Point" },
	{ 0x9d00, 0xff80, I915_PCH_SPT, "Sunrise Point LP" },
	{ 0xa280, 0xff80, I915_PCH_KBP, "Kaby Point" },
	{ 0xa300, 0xff80, I915_PCH_CNP, "Cannon Point" },
	{ 0x9d80, 0xff80, I915_PCH_CNP, "Cannon Point LP" },
	{ 0x0280, 0xff80, I915_PCH_CMP, "Comet Point LP" },
	{ 0x0680, 0xff80, I915_PCH_CMP, "Comet Point" },
	/* Comet Point-V is a Kaby Point underneath */
	{ 0xa380, 0xff80, I915_PCH_KBP, "Comet Point V" },
	{ 0x3480, 0xff80, I915_PCH_ICP, "Ice Point" },
	{ 0x3880, 0xff80, I915_PCH_ICP, "Ice Point" },
	/* Elkhart Lake's south display: Jasper Point's ports and pins */
	{ 0x4b00, 0xff80, I915_PCH_JSP, "Mule Creek Canyon" },
	{ 0x4d80, 0xff80, I915_PCH_JSP, "Jasper Point" },
	{ 0xa080, 0xff80, I915_PCH_TGP, "Tiger Point" },
	{ 0x4380, 0xff80, I915_PCH_TGP, "Tiger Point" },
	{ 0x7a80, 0xff80, I915_PCH_ADP, "Alder Point" },
	{ 0x5180, 0xff80, I915_PCH_ADP, "Alder Point-P" },
	{ 0x7a00, 0xff80, I915_PCH_ADP, "Alder Point-S" },
	{ 0x5480, 0xff80, I915_PCH_ADP, "Alder Point-N" },
	{ 0x7e00, 0xff80, I915_PCH_MTP, "Meteor Point" },
	{ 0xae00, 0xff80, I915_PCH_MTP, "Meteor Point" },
	{ 0xa800, 0xff80, I915_PCH_LNL, "Lunar Lake" },
};

static const char *i915_pch_detect(struct i915_device *i915)
{
	const pci_device_t *isa = pci_find_bdf(0, 0x1f, 0);

	i915->pch = I915_PCH_NONE;
	i915->pch_devid = 0;
	/* Where the south display sits on the same die (or card) as the
	 * north one, the ISA bridge says nothing about it: the platform
	 * decides. */
	if (i915->info->display_ver >= 20) {
		i915->pch = I915_PCH_LNL;
		return "on the SoC (Lunar Lake kind)";
	}
	if (i915->info->platform == I915_PLATFORM_METEORLAKE ||
	    i915->info->platform == I915_PLATFORM_BATTLEMAGE) {
		i915->pch = I915_PCH_MTP;
		return "on the SoC (Meteor Point kind)";
	}
	if (i915->info->platform == I915_PLATFORM_DG2) {
		i915->pch = I915_PCH_DG2;
		return "on the card (DG2)";
	}
	if (i915->info->platform == I915_PLATFORM_DG1) {
		i915->pch = I915_PCH_DG1;
		return "on the card (DG1)";
	}
	if (!(i915->info->flags & I915_INFO_HAS_PCH))
		return "none";
	if (!isa || isa->vendor_id != 0x8086) {
		i915->pch = I915_PCH_UNKNOWN;
		return "unknown (no ISA bridge)";
	}
	i915->pch_devid = isa->device_id;
	for (unsigned i = 0; i < sizeof(pch_ids) / sizeof(pch_ids[0]); i++) {
		if ((isa->device_id & pch_ids[i].mask) == pch_ids[i].base) {
			i915->pch = pch_ids[i].pch;
			return pch_ids[i].name;
		}
	}
	i915->pch = I915_PCH_UNKNOWN;
	return "unknown";
}

/* ---- the DRM backend (grows with the driver) ----------------------------- */

static int i915_gem_init_obj(struct drm_gem_object *o)
{
	struct i915_bo *bo = kalloc(sizeof(*bo));
	if (!bo)
		return -ENOMEM;
	mm_memset(bo, 0, sizeof(*bo));
	bo->fence_id = -1;
	/* A new object's pages were cleared by the processor, through its
	 * cache: it starts in the CPU domain.  On a part without a shared
	 * last-level cache the first submission that uses it then writes
	 * those lines back (i915_gem_object_flush_for_gpu); left dirty, they
	 * are evicted later right over what an engine has written there --
	 * a decoder's freshly decoded frame turning into green blocks of
	 * zeros until the buffer pool has been through the cache once. */
	bo->read_domains = I915_GEM_DOMAIN_CPU;
	bo->write_domain = I915_GEM_DOMAIN_CPU;
	o->priv = bo;
	/* 965G/965GM: every page the GPU sees below 4 GB */
	if (i915_is_legacy(&g_i915) && i915_legacy_obj_fix_pages(&g_i915, o) != 0) {
		o->priv = NULL;
		kfree(bo);
		return -ENOMEM;
	}
	/* a discrete part's display reads only its local memory: a buffer
	 * made for scanout moves there before anything maps it */
	if (o->scanout && i915_lmem_present(&g_i915) && !o->pages_borrowed)
		(void)i915_lmem_migrate(&g_i915, o, I915_LMEM_ALLOC_CPU_ACCESS);
	return 0;
}

static void i915_gem_free_obj(struct drm_gem_object *o)
{
	i915_gem_object_free(o);
}

/* User mappings of buffers: write-combining by default, so a display
 * server's writes stream to memory the display engine reads without a
 * flush; the plain cache kinds when a client asks for them by name. */
/* A fence waiter asking whether anything has completed: the engines are
 * looked at directly, so a wait finishes within its poll interval even
 * when the completion interrupt was not seen. */
static void i915_fence_poll(struct drm_device *dev)
{
	struct i915_device *i915 = &g_i915;
	(void)dev;
	if (!i915->gt_ready)
		return;
	for (int i = 0; i < I915_NUM_ENGINES; i++) {
		struct i915_engine *e = &i915->engines[i];
		if (!e->present)
			continue;
		if (i915_is_legacy(i915)) {
			i915_legacy_engine_retire(e);
			continue;
		}
		if (!i915->guc.submission)
			i915_execlists_process_csb(e);
		i915_engine_retire(e);
	}
}

static void i915_fence_stuck(struct drm_device *dev, struct drm_fence *f)
{
	(void)dev;
	if (!g_i915.gt_ready || !f->context)
		return;
	i915_engine_report_stuck(&g_i915, f->context, f->seqno64);
}

static uint64_t i915_gem_mmap_pte(struct drm_gem_object *o, unsigned kind)
{
	/* local memory through BAR2: write-combining whatever was asked */
	if (i915_lmem_object(o))
		return PAGE_WRITE_THROUGH;
	switch (kind) {
	case 2: /* write-back */
		return 0;
	case 3: /* uncached */
		return PAGE_WRITE_THROUGH | PAGE_CACHE_DISABLE;
	default: /* write-combining */
		return PAGE_WRITE_THROUGH;
	}
}

static uint64_t i915_gem_page_phys(struct drm_gem_object *o, uint64_t index)
{
	/* 0 is "no page" to every mapper (mmap.c, the dma-buf file): -1 was
	 * taken for an address and mapped with every reserved bit set */
	if (!o->pages || index >= o->npages)
		return 0;
	if (i915_lmem_page(o->pages[index]))
		return i915_lmem_page_cpu_phys(&g_i915, o->pages[index]);
	return o->pages[index];
}

static int i915_render_allowed(unsigned nr)
{
	(void)nr;
	return 1;
}

/* The driver's ioctls, routed by number to their files. */
static long i915_ioctl(struct drm_device *dev, struct drm_file *fp,
		       unsigned nr, unsigned dir, void *kbuf, unsigned size,
		       int *handled)
{
	struct i915_device *i915 = to_i915(dev);
	(void)dir;

	*handled = 1;
	switch (nr) {
	case DRM_I915_GETPARAM:
		if (size < sizeof(struct drm_i915_getparam))
			return -EINVAL;
		return i915_getparam(i915, kbuf);
	case DRM_I915_SETPARAM:
		return -EINVAL;
	case DRM_I915_GEM_EXECBUFFER2:
		if (size < sizeof(struct drm_i915_gem_execbuffer2))
			return -EINVAL;
		return i915_gem_execbuffer2(i915, fp, kbuf, dir & _IOC_READ);
	case DRM_I915_QUERY:
		if (size < sizeof(struct drm_i915_query))
			return -EINVAL;
		return i915_query_ioctl(i915, fp, kbuf);
	case DRM_I915_GEM_CONTEXT_CREATE:
	case DRM_I915_GEM_CONTEXT_DESTROY:
	case DRM_I915_GEM_CONTEXT_GETPARAM:
	case DRM_I915_GEM_CONTEXT_SETPARAM:
	case DRM_I915_GEM_VM_CREATE:
	case DRM_I915_GEM_VM_DESTROY:
	case DRM_I915_GET_RESET_STATS:
	case DRM_I915_REG_READ:
		return i915_context_ioctl(i915, fp, nr, kbuf, size, handled);
	case DRM_I915_PERF_OPEN:
	case DRM_I915_PERF_ADD_CONFIG:
	case DRM_I915_PERF_REMOVE_CONFIG:
	case DRM_I915_GET_PIPE_FROM_CRTC_ID:
	case DRM_I915_OVERLAY_PUT_IMAGE:
	case DRM_I915_OVERLAY_ATTRS:
	case DRM_I915_SET_SPRITE_COLORKEY:
	case DRM_I915_GET_SPRITE_COLORKEY:
		return -ENODEV;
	default:
		return i915_gem_ioctl(i915, fp, nr, kbuf, size, handled);
	}
}

/* Once the root filesystem is there: the GT's worker thread (and, later,
 * firmware). */
/* A submission that cannot get memory is reported once and then in
 * silence: the userspace driver retries such a failure in a tight loop,
 * so the interesting thing is WHICH allocation failed, said once, with
 * what the machine had free at that moment. */
/* A binding that fails says where it was asked to put the object: the
 * address is the client's choice, and an address the space cannot hold
 * looks exactly like no memory from the call's return value. */
void i915_bind_failed_once(struct i915_device *i915, uint64_t addr, uint64_t size,
			   int pinned)
{
	if (i915->enomem_warned)
		return;
	i915->enomem_warned = 1;
	kprintf("[drm] i915: cannot bind %llu KB at %llx (%s, %llu MB of free pages)\n",
		(unsigned long long)(size / 1024), (unsigned long long)addr,
		pinned ? "the client chose the address" : "the driver chose it",
		(unsigned long long)(mm_get_free_pages() * 4096 / (1024 * 1024)));
}

void i915_enomem_once(struct i915_device *i915, const char *what)
{
	if (i915->enomem_warned)
		return;
	i915->enomem_warned = 1;
	kprintf("[drm] i915: out of memory: %s (%llu MB of free pages)\n", what,
		(unsigned long long)(mm_get_free_pages() * 4096 / (1024 * 1024)));
}

/* ---- power ------------------------------------------------------------------- */

static int i915_suspend(struct drm_device *dev)
{
	struct i915_device *i915 = to_i915(dev);

	/* Submissions stop first; whatever is in flight is thrown away by
	 * the reset, its fences signalled with an error by the engine code. */
	if (i915->gt_ready) {
		i915->gt_ready = 0;
		for (int i = 0; i < I915_NUM_ENGINES; i++) {
			struct i915_engine *e = &i915->engines[i];
			if (e->present)
				(void)i915_engine_idle(e, 200);
		}
		i915_gt_reset_all(i915);
	}
	if (intel_legacy_display_active(i915)) {
		intel_legacy_display_suspend(i915);
	} else {
		intel_display_suspend(i915);
		intel_audio_suspend(i915); /* display audio (intel_audio.c) */
	}
	(void)i915_lmem_suspend(i915);
	i915_irq_suspend(i915);
	i915_uncore_fini(i915);
	return 0;
}

static int i915_resume(struct drm_device *dev)
{
	struct i915_device *i915 = to_i915(dev);
	int rc;

	rc = i915_uncore_init(i915);
	if (rc) {
		kprintf("[drm] i915: forcewake did not answer after resume\n");
		(void)sysfs_pci_set_driver_error(i915->pci, "i915", rc,
						 I915_TEXT_RESUME_NO_WAKE);
		return rc;
	}
	i915_lmem_resume(i915);
	i915_ggtt_program_pat(i915);
	i915_ggtt_rewrite_all(i915);
	i915_irq_resume(i915);
	rc = intel_legacy_display_active(i915) ? intel_legacy_display_resume(i915) :
						      intel_display_resume(i915);
	if (rc) {
		(void)sysfs_pci_set_driver_error(i915->pci, "i915", rc,
						 I915_TEXT_RESUME_NO_DISPLAY);
		return rc;
	}
	(void)pci_driver_error_clear_text(i915->pci, "i915",
					  I915_TEXT_RESUME_NO_WAKE);
	(void)pci_driver_error_clear_text(i915->pci, "i915",
					  I915_TEXT_RESUME_NO_DISPLAY);
	intel_audio_resume(i915); /* display audio's power references again */
	if (i915->nengines) {
		i915_engines_resume(i915);
		i915_fences_restore(i915);
		i915->gt_ready = 1;
	}
	return 0;
}

static int i915_late_init(struct drm_device *dev)
{
	struct i915_device *i915 = to_i915(dev);
	int legacy = intel_legacy_display_active(i915);
	if (i915->display.ready && !legacy)
		(void)intel_dmc_load(i915);
	if (i915->info->flags & I915_INFO_GT_UNSUPPORTED) {
		/* display only: no firmware for the GT */
	} else if (i915_guc_wants_load(i915)) {
		/* Where the GuC is the only way to submit, the engines come
		 * up after it and run their first batch through it.  The GT
		 * is reset and set up first: the firmware's own memory
		 * traffic goes through the tables, and a reset after the
		 * load would take it down. */
		if (i915->info->flags & I915_INFO_GUC_MANDATORY)
			i915_gt_init_hw(i915);
		if (i915_guc_init(i915) == 0 && (i915->info->flags & I915_INFO_GUC_MANDATORY) &&
		    i915_engines_init(i915) == 0) {
			i915_fences_init(i915);
			i915->gt_ready = 1;
			if (i915_guc_submission_enable(i915) != 0 || i915_gt_golden_init(i915) != 0) {
				kprintf("[drm] i915: no engine executed its first batch through the GuC; rendering disabled\n");
				(void)sysfs_pci_set_driver_error(i915->pci, "i915", -EIO,
					"the graphics engines did not run their first commands; 3D acceleration is off");
				i915->gt_ready = 0;
				i915_engines_fini(i915);
			} else {
				/* what the GuC restores an engine's context
				 * from after it resets one */
				i915_guc_ads_update_golden(i915);
				i915_gt_lmem_ready(i915);
			}
		} else if ((i915->info->flags & I915_INFO_GUC_MANDATORY) && i915->guc.loaded) {
			/* the firmware runs, the engines did not come up */
			(void)sysfs_pci_set_driver_error(i915->pci, "i915", -EIO,
				"the graphics engines could not be set up; 3D acceleration is off");
		}
	} else {
		i915_uc_firmware_describe(i915);
	}
	if (legacy)
		(void)intel_legacy_hpd_start(i915);
	else
		(void)intel_hpd_start(i915);
	return i915_gt_workers_start(i915);
}

static const struct drm_driver i915_driver = {
	.name = "i915",
	.desc = "Intel Graphics",
	.date = "20260912",
	.major = 1,
	.minor = 6,
	.patch = 0,
	.cursor_w = 256,
	.cursor_h = 256,
	.open = i915_gem_open,
	.postclose = i915_gem_postclose,
	.late_init = i915_late_init,
	.gem_init = i915_gem_init_obj,
	.gem_free = i915_gem_free_obj,
	.gem_release_pages = i915_gem_release_pages,
	.gem_busy_fence = i915_gem_busy_fence,
	.gem_attach_fence = i915_gem_attach_fence,
	.gem_page_phys = i915_gem_page_phys,
	.gem_mmap_pte_extra = PAGE_WRITE_THROUGH,
	.gem_mmap_pte = i915_gem_mmap_pte,
	.gem_mmap_kind = i915_gem_mmap_kind,
	.atomic_check = intel_atomic_check,
	.atomic_commit = intel_atomic_commit,
	.gamma_size = 256,
	.suspend = i915_suspend,
	.resume = i915_resume,
	.fb_dirty = intel_fb_dirty,
	.fb_formats = intel_fb_formats,
	.nfb_formats = 7,
	.fb_modifiers = intel_fb_modifiers,
	.nfb_modifiers = 3,
	.fb_check = intel_fb_check,
	.detect = intel_detect,
	.get_modes = intel_get_modes,
	.hw_vblank = 1,
	.vblank_report = intel_display_vblank_report,
	.fence_poll = i915_fence_poll,
	.fence_stuck = i915_fence_stuck,
	.display_verify = intel_display_verify,
	.display_fallback = intel_display_fallback,
	.ioctl = i915_ioctl,
	.render_allowed = i915_render_allowed,
};

/* The device's own copy of the table, completed for its platform by the
 * display (intel_display_driver_setup(): feature bits, hooks, sizes, and
 * the older displays' formats and cursors).  The core keeps the pointer
 * for as long as the device is registered; there is one device. */
/* An Intel GPU always renders 3D itself. */
static int i915_has_3d(struct drm_device *dev)
{
	(void)dev;
	return 1;
}

static const struct drm_driver *i915_driver_for(struct i915_device *i915)
{
	static struct drm_driver drv;
	drv = i915_driver;
	drv.has_3d = i915_has_3d;
	intel_display_driver_setup(i915, &drv);
	return &drv;
}

/* ---- probe ---------------------------------------------------------------- */

/* A memory window of a bridge (base and limit registers at `off', the
 * prefetchable one with its upper halves when it is 64-bit) forwards
 * `addr' to the bus below.  A window whose base lies above its limit is
 * off, and one at 0 is taken as unassigned. */
static int bridge_window_has(const pci_device_t *br, unsigned char off, int pref, uint64_t addr)
{
	uint16_t b = pci_cfg_read16(br, off), l = pci_cfg_read16(br, (unsigned char)(off + 2));
	uint64_t base = (uint64_t)(b & 0xfff0u) << 16;
	uint64_t limit = ((uint64_t)(l & 0xfff0u) << 16) | 0xfffffu;

	if (pref && (b & 0xfu) == 1) {
		base |= (uint64_t)pci_cfg_read32_dev(br, 0x28) << 32;
		limit |= (uint64_t)pci_cfg_read32_dev(br, 0x2c) << 32;
	}
	return base && base <= limit && addr >= base && addr <= limit;
}

/* Whether the firmware's framebuffer at `fb' provably lies in display
 * device `d': inside a memory BAR the PCI core has already sized, or
 * forwarded by the bridge right above `d' when nothing but `d''s own
 * functions sits below that bridge.  A BAR at 0 is unassigned and
 * proves nothing.  Nothing is sized here: the device may be scanning
 * that framebuffer out. */
static int fb_in_device(const pci_device_t *d, const pci_device_t *devs, int count, uint64_t fb)
{
	const pci_device_t *br = d->bus_self;

	for (int b = 0; b < 6; b++) {
		uint64_t start = pci_resource_start(d, b), len = pci_resource_len(d, b);
		if (start && len && !(pci_resource_flags(d, b) & PCI_BAR_IO) && fb >= start &&
		    fb - start < len)
			return 1;
	}
	if (!br || br->hdr_type != 1)
		return 0;
	for (int i = 0; i < count; i++) {
		const pci_device_t *o = &devs[i];
		if (o->bus_self == br && (o->bus != d->bus || o->device != d->device))
			return 0;
	}
	return bridge_window_has(br, 0x20, 0, fb) || bridge_window_has(br, 0x24, 1, fb);
}

static const pci_device_t *i915_find_device(void)
{
	int count = 0;
	const pci_device_t *devs = pci_get_devices(&count);
	const pci_device_t *found = NULL;
	uint64_t fb;

	for (int i = 0; i < count; i++) {
		const pci_device_t *d = &devs[i];
		if (d->vendor_id != 0x8086 || d->class_code != 0x03)
			continue;
		/* The integrated device is function 0 of device 2 on bus
		 * 0; take it over any other Intel display device (a
		 * discrete card is not driven by this driver's display
		 * path in a hybrid machine). */
		if (d->bus == 0 && d->device == 2 && d->function == 0) {
			found = d;
			break;
		}
		if (!found)
			found = d;
	}
	if (!found)
		return NULL;

	/* The screen the firmware lit is the one the user looks at.  When
	 * its framebuffer provably belongs to another display device, that
	 * device carries the display: an Intel one this driver knows is
	 * driven instead; anything else keeps the boot framebuffer, and the
	 * Intel device is left alone.  Without such proof (the framebuffer
	 * in the Intel device's own aperture or in its stolen memory, or no
	 * framebuffer at all) the choice above stands. */
	fb = fbdev_get_phys(NULL);
	if (fb < 0x100000)
		return found;
	for (int i = 0; i < count; i++) {
		const pci_device_t *d = &devs[i];
		if (d == found || d->class_code != 0x03 || !fb_in_device(d, devs, count, fb))
			continue;
		if (d->vendor_id == 0x8086) {
			const struct i915_pci_id *id = i915_pci_lookup(d->device_id);
			if (id && !(id->info->flags & I915_INFO_NAME_ONLY)) {
				kprintf("[drm] i915: the firmware display is on %02x:%02x.%u; driving that device\n",
					d->bus, d->device, d->function);
				return d;
			}
		}
		kprintf("[drm] i915: the firmware display is on another GPU (%04x:%04x at %02x:%02x.%u); keeping the boot framebuffer\n",
			d->vendor_id, d->device_id, d->bus, d->device, d->function);
		return NULL;
	}
	return found;
}

static void i915_teardown(struct i915_device *i915)
{
	if (i915->gt_ready) {
		i915->gt_ready = 0;
		i915_engines_fini(i915);
	}
	if (intel_legacy_display_active(i915)) {
		intel_legacy_display_fini(i915);
	} else if (i915->display.ready) {
		intel_audio_fini(i915);
		intel_display_fini(i915);
	}
	i915_irq_fini(i915);
	i915_lmem_fini(i915);
	i915_gtt_fini(i915);
	i915_uncore_fini(i915);
	if (i915->mmio_virt) {
		mm_unmap_mmio(i915->mmio_virt, i915->mmio_size / 4096);
		i915->mmio_virt = 0;
	}
}

static int i915_init_device(void)
{
	struct i915_device *i915 = &g_i915;
	const pci_device_t *pci = i915_find_device();
	const struct i915_pci_id *id;
	int rc;

	if (!pci)
		return -ENODEV;
	id = i915_pci_lookup(pci->device_id);
	if (!id) {
		kprintf("[drm] i915: unknown Intel display device %04x; keeping the boot framebuffer\n",
			pci->device_id);
		(void)sysfs_pci_set_driver_error(pci, "i915", -ENODEV,
			"unknown Intel graphics device; the screen stays on the firmware framebuffer");
		return -ENODEV;
	}
	mm_memset(i915, 0, sizeof(*i915));
	mm_rwsem_init(&i915->submit_lock, "i915_submit");
	mm_rwsem_init(&i915->clear_lock, "i915_clear");
	spinlock_init(&i915->sync_lock, "i915_sync");
	spinlock_init(&i915->ggtt_lock, "i915_ggtt");
	i915->pci = pci;
	i915->id = id;
	i915->info = id->info;
	i915->devid = pci->device_id;
	i915->revid = pci_cfg_read8(pci, 0x08);
	i915->irq_vector = -1;

	if (i915->info->flags & I915_INFO_NAME_ONLY) {
		kprintf("[drm] i915: %s (%s, generation %u, %04x) is not driven; keeping the boot framebuffer\n",
			id->name, i915->info->name, i915->info->gen,
			pci->device_id);
		(void)sysfs_pci_set_driver_error(pci, "i915", -ENODEV,
			"this graphics generation is not supported; the screen stays on the firmware framebuffer");
		return -ENODEV;
	}
	kprintf("[drm] i915: %s (%s GT%u, generation %u.%u, %04x rev %02x)\n",
		id->name, i915->info->name, id->gt ? id->gt : i915->info->gt,
		i915->info->gen_x10 / 10, i915->info->gen_x10 % 10,
		pci->device_id, i915->revid);

	/* The register window and the aperture: where they are depends
	 * on the generation before Broadwell. */
	if (i915_is_legacy(i915)) {
		rc = i915_legacy_mmio_map(i915);
		if (rc) {
			(void)sysfs_pci_set_driver_error(pci, "i915", rc,
				"the register window could not be mapped; the screen stays on the firmware framebuffer");
			return rc;
		}
	} else {
		if (pci_bar_decode(pci, 0, &i915->bar_mmio) != 0 ||
		    (i915->bar_mmio.flags & PCI_BAR_IO)) {
			kprintf("[drm] i915: no register window (BAR0)\n");
			(void)sysfs_pci_set_driver_error(pci, "i915", -ENODEV,
				"the device has no register window; the screen stays on the firmware framebuffer");
			return -ENODEV;
		}
		if (pci_bar_decode(pci, 2, &i915->bar_aperture) != 0)
			i915->bar_aperture.size = 0;
		if (pci_bar_decode(pci, 4, &i915->bar_io) != 0)
			i915->bar_io.size = 0;
		i915_dbg("[drm] i915: registers at %llx (%llu MB), aperture at %llx (%llu MB)\n",
			(unsigned long long)i915->bar_mmio.base,
			(unsigned long long)(i915->bar_mmio.size >> 20),
			(unsigned long long)i915->bar_aperture.base,
			(unsigned long long)(i915->bar_aperture.size >> 20));

		pci_enable_busmaster_mem(pci);

		/* Registers are the lower half of BAR0 on every part driven here;
		 * the upper half is the GTT (i915_gtt.c). */
		i915->mmio_size = i915->bar_mmio.size / 2;
		if (i915->mmio_size < (2u << 20)) {
			kprintf("[drm] i915: register window too small\n");
			(void)sysfs_pci_set_driver_error(pci, "i915", -ENODEV,
				"the register window is too small; the screen stays on the firmware framebuffer");
			return -ENODEV;
		}
		i915->mmio_virt = mm_map_mmio_flags(i915->bar_mmio.base,
						    i915->mmio_size / 4096, MM_MMIO_UC);
		if (!i915->mmio_virt) {
			kprintf("[drm] i915: cannot map the registers\n");
			(void)sysfs_pci_set_driver_error(pci, "i915", -ENOMEM,
				"the registers could not be mapped; the screen stays on the firmware framebuffer");
			return -ENOMEM;
		}
	}
	/* from here to the end of the bring-up every access is checked */
	i915->unclaimed_check_all = 1;

	const char *pch = i915_pch_detect(i915);
	i915_dbg("[drm] i915: PCH %s (%04x)\n", pch, i915->pch_devid);

	/* which variant and stepping, and whether the media engines are a
	 * GT of their own: the forcewake domains depend on it */
	i915_step_init(i915);
	rc = i915_uncore_init(i915);
	if (rc) {
		kprintf("[drm] i915: forcewake did not answer; keeping the boot framebuffer\n");
		(void)sysfs_pci_set_driver_error(pci, "i915", rc,
			"the graphics core did not wake up; the screen stays on the firmware framebuffer");
		i915_teardown(i915);
		return rc;
	}
	i915_read_topology(i915);
	i915_mcr_init(i915);
	/* Xe2 on: the firmware may have switched the flat compression
	 * metadata off */
	if (i915->gt_ip >= I915_IP(20, 0))
		i915->has_flat_ccs = !!(i915_mcr_read(i915, XE2_FLAT_CCS_BASE_RANGE_LOWER) &
					XE2_FLAT_CCS_ENABLE);
	i915->cs_timestamp_hz = i915_timestamp_hz(i915);
	if (i915->info->gen_x10 >= 120)
		kprintf("[drm] i915: slices %x, subslices %x, %u EUs, timestamp %u Hz\n",
			i915->slice_mask, i915->subslice_mask[0], i915->eu_total,
			i915->cs_timestamp_hz);
	else
		i915_dbg("[drm] i915: slices %x, subslices %x, %u EUs, timestamp %u Hz\n",
			 i915->slice_mask, i915->subslice_mask[0], i915->eu_total,
			 i915->cs_timestamp_hz);

	rc = i915_gtt_probe(i915);
	if (rc) {
		(void)sysfs_pci_set_driver_error(pci, "i915", rc,
			"the graphics memory table could not be set up; the screen stays on the firmware framebuffer");
		i915_teardown(i915);
		return rc;
	}
	rc = i915_lmem_probe(i915);
	if (rc) {
		kprintf("[drm] i915: local memory not usable (%d); keeping the boot framebuffer\n", rc);
		(void)sysfs_pci_set_driver_error(pci, "i915", rc,
			"the card's own memory is not usable; the screen stays on the firmware framebuffer");
		i915_teardown(i915);
		return rc;
	}
	(void)i915_irq_init(i915); /* without one the driver still works */

	rc = drm_dev_register(&i915->drm, i915_driver_for(i915), pci, i915);
	if (rc) {
		kprintf("[drm] i915: device registration failed (%d)\n", rc);
		(void)sysfs_pci_set_driver_error(pci, "i915", rc,
			"the device could not be registered; the screen stays on the firmware framebuffer");
		i915_teardown(i915);
		return rc;
	}

	/* The display: outputs, the panel, its modes.  Failure here leaves
	 * the node registered (the render side does not need a screen) and
	 * the console on the boot framebuffer. */
	/* The parts before the DDI display (and Valleyview/Cherryview)
	 * have a display backend of their own. */
	rc = intel_legacy_display_init(i915);
	if (rc == -ENODEV)
		rc = intel_display_init(i915);
	if (rc) {
		kprintf("[drm] i915: display not brought up (%d); console stays on the boot framebuffer\n",
			rc);
		(void)sysfs_pci_set_driver_error(pci, "i915", rc,
			"the display did not come up; the screen stays on the firmware framebuffer");
		return 0;
	}
	/* Display audio (HDMI/DP through the HD Audio display codec): the
	 * hooks the sound core uses, before the first mode set lights a
	 * port (intel_audio.c; nothing on the legacy displays). */
	intel_audio_init(i915);
	/* The console onto the panel's own mode.  The core refuses when the
	 * first connector has no modes; a refusal or a verify failure puts
	 * the boot framebuffer back (drm_console.c). */
	if (i915->drm.nconn && i915->drm.conn[0].nmodes) {
		rc = drm_console_takeover(&i915->drm);
		if (rc)
			(void)sysfs_pci_set_driver_error(pci, "i915", rc,
				"the console could not be moved onto the display; the screen stays on the firmware framebuffer");
	} else {
		kprintf("[drm] i915: no modes on the first connector; console stays on the boot framebuffer\n");
		(void)sysfs_pci_set_driver_error(pci, "i915", -ENODEV,
			"no screen modes on the first output; the screen stays on the firmware framebuffer");
	}

	/* The GT: engines up, one batch each.  Failure leaves the device a
	 * display-only one (the render node answers ENODEV). */
	{
		memory_stats_t st;
		mm_get_memory_stats(&st);
		i915->total_ram_bytes = st.total_memory;
	}
	if (i915->info->flags & I915_INFO_GT_UNSUPPORTED) {
		/* the display is driven; the GT is not (rendering off) */
		kprintf("[drm] i915: %s: graphics IP %u.%02u is not driven; display only, rendering disabled\n",
			i915->info->name, i915->gt_ip / 100, i915->gt_ip % 100);
		(void)sysfs_pci_set_driver_error(pci, "i915", -EOPNOTSUPP,
			"3D acceleration is not supported on this graphics model; display only");
	} else if (i915->info->flags & I915_INFO_GUC_MANDATORY) {
		/* the GT waits for the firmware, which needs the root
		 * filesystem: the late-init hook brings it up */
		kprintf("[drm] i915: %s submits through the GuC; the GT comes up after the firmware loads\n",
			i915->info->name);
	} else if (i915_engines_init(i915) == 0) {
		i915_fences_init(i915);
		i915->gt_ready = 1;
		if (i915_gt_golden_init(i915) != 0) {
			kprintf("[drm] i915: no engine executed its first batch; rendering disabled\n");
			(void)sysfs_pci_set_driver_error(pci, "i915", -EIO,
				"the graphics engines did not run their first commands; 3D acceleration is off");
			i915->gt_ready = 0;
			i915_engines_fini(i915);
		} else {
			i915_gt_lmem_ready(i915);
		}
	} else {
		(void)sysfs_pci_set_driver_error(pci, "i915", -EIO,
			"the graphics engines could not be set up; 3D acceleration is off");
	}
	return 0;
}

int i915_init(void)
{
	int rc = i915_init_device();

	/* the bring-up is over, whichever way it ended: back to checking
	 * only the writes that take forcewake */
	g_i915.unclaimed_check_all = 0;
	return rc;
}
