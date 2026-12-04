// LikeOS fbdev core - backend-neutral /dev/fb0 implementation
//
// Display servers (X.org fbdev/modesetting) drive the screen through this
// interface: FBIOGET_* for geometry discovery, mmap of the framebuffer for
// pixel access, FBIOPUT_VSCREENINFO for mode changes.  The display driver
// that owns the screen registers a backend (see fbdev.h) and mode changes
// route through it (console included); with no backend the boot framebuffer
// is what the node shows and its single mode is the only accepted one.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/dev/input/mouse.h>
#include <kernel/dev/video/fb.h>
#include <kernel/dev/video/fbdev.h>
#include <kernel/dev/video/console_owner.h>
#include <kernel/uapi/fb.h>
#include <kernel/uapi/bug.h>
#include <kernel/io/console.h>
#include <kernel/mm/memory.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/fs/sysfs.h>
#include <kernel/ke/uaccess_range.h>

// SMAP-aware user copies (argp/user_buf are raw user pointers); the whole
// range must be user memory.
static int fbdev_copy_to_user(void *user_dst, const void *src, size_t len)
{
	if (!user_dst || !user_range_ok((uint64_t)user_dst, len))
		return -EFAULT;
	smap_disable();
	kmemcpy(user_dst, src, len);
	smap_enable();
	return 0;
}

static int fbdev_copy_from_user(void *dst, const void *user_src, size_t len)
{
	if (!user_src || !user_range_ok((uint64_t)user_src, len))
		return -EFAULT;
	smap_disable();
	kmemcpy(dst, user_src, len);
	smap_enable();
	return 0;
}

static const struct fbdev_backend *g_backend;

void fbdev_register_backend(const struct fbdev_backend *b)
{
	if (b && (!b->get_info || !b->get_phys)) {
		WARN_ON_ONCE(1); /* an incomplete backend; keep the old one */
		return;
	}
	g_backend = b;
}

const struct fbdev_backend *fbdev_backend(void)
{
	return g_backend;
}

// Current scanout geometry from the active backend.  Returns 0 on success.
static int fbdev_current_info(framebuffer_info_t *fi)
{
	if (g_backend)
		return g_backend->get_info(fi);
	return console_get_framebuffer_info(fi);
}

uint64_t fbdev_get_phys(uint64_t *size_out)
{
	framebuffer_info_t fi;
	uint64_t phys;

	if (g_backend)
		return g_backend->get_phys(size_out);
	if (console_get_framebuffer_info(&fi) != 0 || !fi.framebuffer_base)
		return 0;
	if (size_out)
		*size_out = fi.framebuffer_size;
	if (is_direct_map_addr((uint64_t)fi.framebuffer_base))
		return virt_to_phys(fi.framebuffer_base);
	// The firmware framebuffer mapped above the direct map
	if (console_boot_fb_virt_to_phys((uint64_t)fi.framebuffer_base,
					 &phys) == 0)
		return phys;
	// Early identity-mapped address: VA == PA
	return (uint64_t)fi.framebuffer_base;
}

uint64_t fbdev_mmap_phys(uint64_t offset, uint64_t length)
{
	uint64_t size = 0;
	uint64_t phys = fbdev_get_phys(&size);

	if (!phys || length == 0)
		return 0;
	if (offset & (PAGE_SIZE - 1))
		return 0; // mmap offsets are page-granular
	if (offset >= size || length > size - offset)
		return 0;
	/* A mapping client (X.org fbdev style) scans out by storing straight
	 * to the framebuffer and sends no update commands; a driver that
	 * needs to know (the VMware one turns on its trace mode so the host
	 * snoops those writes) learns it here. */
	if (g_backend && g_backend->mapped)
		g_backend->mapped();
	return phys + offset;
}

static void fbdev_fill_var(struct fb_var_screeninfo *var,
			   const framebuffer_info_t *fi)
{
	kmemset(var, 0, sizeof(*var));
	var->xres = fi->horizontal_resolution;
	var->yres = fi->vertical_resolution;
	var->xres_virtual = fi->pixels_per_scanline;
	var->yres_virtual = fi->vertical_resolution;
	var->bits_per_pixel = fi->bytes_per_pixel * 8;
	var->activate = FB_ACTIVATE_NOW;
	var->vmode = FB_VMODE_NONINTERLACED;
	// 60 Hz nominal pixel clock (informational on virtual hardware)
	if (var->xres && var->yres) {
		uint64_t px = (uint64_t)var->xres * var->yres * 60;
		var->pixclock = px ? (uint32_t)(1000000000000ULL / px) : 0;
	}
	if (var->bits_per_pixel == 16) {
		// RGB565
		var->red.offset = 11;
		var->red.length = 5;
		var->green.offset = 5;
		var->green.length = 6;
		var->blue.offset = 0;
		var->blue.length = 5;
	} else {
		// XRGB8888
		var->red.offset = 16;
		var->red.length = 8;
		var->green.offset = 8;
		var->green.length = 8;
		var->blue.offset = 0;
		var->blue.length = 8;
	}
}

static void fbdev_fill_fix(struct fb_fix_screeninfo *fix,
			   const framebuffer_info_t *fi)
{
	static const char id_gop[] = "gopfb";
	const char *id = (g_backend && g_backend->id) ? g_backend->id : id_gop;
	uint64_t size = 0;
	uint64_t phys = fbdev_get_phys(&size);
	int i;

	kmemset(fix, 0, sizeof(*fix));
	for (i = 0; id[i] && i < 15; i++)
		fix->id[i] = id[i];
	fix->smem_start = (unsigned long)phys;
	fix->smem_len = (uint32_t)size;
	fix->type = FB_TYPE_PACKED_PIXELS;
	fix->visual = FB_VISUAL_TRUECOLOR;
	fix->line_length = fi->pixels_per_scanline * fi->bytes_per_pixel;
	fix->accel = FB_ACCEL_NONE;
}

// FBIOPUT_VSCREENINFO: runtime mode change (SVGA backend only)
static int fbdev_put_var(const struct fb_var_screeninfo *var)
{
	framebuffer_info_t fi;

	if (fbdev_current_info(&fi) != 0)
		return -ENODEV;

	if (var->xres == 0 || var->yres == 0)
		return -EINVAL;
	if (var->bits_per_pixel != 32 && var->bits_per_pixel != 16)
		return -EINVAL;

	// No-op when the requested mode is already active.
	if (var->xres == fi.horizontal_resolution &&
	    var->yres == fi.vertical_resolution &&
	    var->bits_per_pixel == fi.bytes_per_pixel * 8)
		return 0;

	if (!g_backend || !g_backend->set_mode)
		return -EINVAL; // only the current mode exists

	if (var->activate & FB_ACTIVATE_TEST) {
		if (g_backend->test_mode)
			return g_backend->test_mode(var->xres, var->yres,
						    var->bits_per_pixel);
		return 0;
	}

	if (g_backend->set_mode(var->xres, var->yres, var->bits_per_pixel) != 0)
		return -EINVAL;
	if (WARN_ON_ONCE(g_backend->get_info(&fi) != 0))
		return -EIO;
	// Cascade the new geometry through fb/console/tty (SIGWINCH).
	if (console_reinit_framebuffer(&fi) != 0)
		return -EIO;
	if (g_backend->update_full)
		g_backend->update_full();
	return 0;
}

/*
 * How many handles are open on /dev/fb0.
 *
 * NOT who owns the display.  A program that opens the framebuffer draws
 * alongside the console, which goes on painting too -- exactly as the
 * framebuffer console does on other systems.  A program that wants the
 * screen to itself says so with KD_GRAPHICS (a display server does), and
 * that is the console's output gate (console_display_owned below).
 *
 * What the count is still for is the writes themselves: a mapping client
 * stores pixels straight into the buffer, and nothing marks them dirty.  On
 * a framebuffer in video memory the device notices by itself; the console's
 * buffer object on a display manager does not, so drm_console.c pushes the
 * whole screen on each tick while the count is nonzero (fbdev_has_clients).
 * And when the last handle closes, whatever the program left on the screen
 * is painted over with the console again -- unless the display is owned,
 * whose release repaints anyway.
 *
 * Counted rather than tracked per handle because a program has several (it
 * dup()s, and it survives fork).  Changed atomically: two processors can
 * open and close at once, and read from any context.
 */
static int g_fb0_opens;

int fbdev_has_clients(void)
{
	return __atomic_load_n(&g_fb0_opens, __ATOMIC_ACQUIRE) > 0;
}

void fbdev_opened(void)
{
	__atomic_fetch_add(&g_fb0_opens, 1, __ATOMIC_ACQ_REL);
}

/* Put the console back on screen: the whole of it, and the pointer. */
static void fbdev_repaint_console(void)
{
	/* Every pixel is suspect, so mark the whole screen rather than any
	 * region the console thinks it dirtied -- it has no idea what was
	 * drawn over it.  Flushed directly rather than through
	 * console_flush(), which rate-limits and would drop this one.  The
	 * flush itself is gated (fb.c): if the display has been taken again
	 * meanwhile, nothing reaches the screen and the next release does
	 * this again. */
	fb_mark_full_dirty();
	fb_flush_dirty_regions();

	/* And the pointer, which was not drawn either while the display was
	 * owned.  It needs more than a redraw: the background it saved is from
	 * before the other program took over, so it is discarded first --
	 * otherwise the first movement stamps a rectangle of pre-session pixels
	 * onto the console that was just restored. */
	mouse_console_display_released();
}

void fbdev_console_redraw(void)
{
	if (console_display_owned())
		return; /* the release repaints */
	fbdev_repaint_console();
}

void fbdev_closed(void)
{
	int n = __atomic_load_n(&g_fb0_opens, __ATOMIC_ACQUIRE);

	while (n > 0 &&
	       !__atomic_compare_exchange_n(&g_fb0_opens, &n, n - 1, 0,
					    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
		;
	if (n != 1)
		return; /* another handle is still drawing (or none was open) */

	fbdev_console_redraw();
}

/*
 * The console's output gate: is the display somebody else's?
 *
 * Owned while the console's display mode is KD_GRAPHICS or a DRM device has
 * a master (console_owner.h has the rules and the state machine).  While it
 * is, the console paints nothing -- the flush to the screen (fb.c) and the
 * pointer (mouse.c) stop -- and its back buffer keeps up, so the full
 * repaint on release shows everything that happened meanwhile.
 *
 * Whether the console's keyboard and pointer LISTEN is a separate question,
 * answered by the KD modes alone (keyboard.c, mouse.c).
 */
static unsigned g_display_owners;

int console_display_owned(void)
{
	return console_owner_is_owned(&g_display_owners);
}

int console_display_kd_note(int graphics)
{
	return (int)console_owner_set_kd(&g_display_owners, graphics);
}

void console_display_settle(int change)
{
	if (change == CONSOLE_OWNER_TAKEN) {
		/* Wait out a flush that looked at the gate before it closed:
		 * from here on nothing the console blits reaches the screen
		 * over the new owner's pixels. */
		fb_flush_barrier();
		/* The hardware cursor is composited by the device: it would
		 * sit on top of whatever the new owner draws until the pointer
		 * next moved.  Checks ownership again under its own lock. */
		mouse_console_display_taken();
	} else if (change == CONSOLE_OWNER_RELEASED) {
		/* Unless somebody has taken it again meanwhile: their release
		 * repaints. */
		fbdev_console_redraw();
	}
}

int console_display_master_note(int set)
{
	int underflow;
	enum console_owner_change c;

	if (set)
		return (int)console_owner_master_set(&g_display_owners);
	c = console_owner_master_drop(&g_display_owners, &underflow);
	WARN_ON(underflow); /* a master dropped that was never counted */
	return (int)c;
}

int fbdev_ioctl(unsigned long req, void *argp, struct task *cur)
{
	framebuffer_info_t fi;

	(void)cur;
	if (fbdev_current_info(&fi) != 0)
		return -ENODEV;
	if (!argp && req != FBIOBLANK)
		return -EFAULT;

	switch (req) {
	case FBIOGET_VSCREENINFO: {
		struct fb_var_screeninfo var;
		fbdev_fill_var(&var, &fi);
		return fbdev_copy_to_user(argp, &var, sizeof(var));
	}
	case FBIOGET_FSCREENINFO: {
		struct fb_fix_screeninfo fix;
		fbdev_fill_fix(&fix, &fi);
		return fbdev_copy_to_user(argp, &fix, sizeof(fix));
	}
	case FBIOPUT_VSCREENINFO: {
		struct fb_var_screeninfo var;
		int rc = fbdev_copy_from_user(&var, argp, sizeof(var));
		if (rc != 0)
			return rc;
		return fbdev_put_var(&var);
	}
	case FBIOBLANK: {
		long level = (long)(uint64_t)argp;
		if (g_backend && g_backend->blank)
			return g_backend->blank(level == FB_BLANK_UNBLANK) == 0 ?
				       0 :
				       -EIO;
		return 0; // blanking not supported, pretend success
	}
	case FBIOGETCMAP:
	case FBIOPUTCMAP:
	case FBIOPAN_DISPLAY:
		return -EINVAL; // truecolor visual, no panning
	default:
		return -ENOTTY;
	}
}

// read()/write() on /dev/fb0: linear access to the framebuffer.
long fbdev_read(uint64_t pos, void *user_buf, long bytes)
{
	framebuffer_info_t fi;
	uint8_t *base;

	if (fbdev_current_info(&fi) != 0)
		return -ENODEV;
	base = (uint8_t *)fi.framebuffer_base;
	if (!base || bytes < 0)
		return -EINVAL;
	if (pos >= fi.framebuffer_size)
		return 0;
	if ((uint64_t)bytes > fi.framebuffer_size - pos)
		bytes = (long)(fi.framebuffer_size - pos);
	smap_disable();
	kmemcpy(user_buf, base + pos, (size_t)bytes);
	smap_enable();
	return bytes;
}

long fbdev_write(uint64_t pos, const void *user_buf, long bytes)
{
	framebuffer_info_t fi;
	uint8_t *base;

	if (fbdev_current_info(&fi) != 0)
		return -ENODEV;
	base = (uint8_t *)fi.framebuffer_base;
	if (!base || bytes < 0)
		return -EINVAL;
	if (pos >= fi.framebuffer_size)
		return -EINVAL;
	if ((uint64_t)bytes > fi.framebuffer_size - pos)
		bytes = (long)(fi.framebuffer_size - pos);
	smap_disable();
	kmemcpy(base + pos, user_buf, (size_t)bytes);
	smap_enable();
	/* Announce the touched scanlines.  Through the flush hook rather than
	 * to the SVGA driver by name: where a display-manager driver has the
	 * screen, the console's framebuffer is a buffer object it scans out
	 * and the hook is what reaches it -- calling the framebuffer driver
	 * directly would update a display nobody is looking at. */
	if (bytes > 0 && fi.pixels_per_scanline) {
		uint32_t pitch = fi.pixels_per_scanline * fi.bytes_per_pixel;
		uint32_t y0 = (uint32_t)(pos / pitch);
		uint32_t y1 = (uint32_t)((pos + (uint64_t)bytes - 1) / pitch);
		fb_flush_rect(0, y0, fi.horizontal_resolution, y1 - y0 + 1);
	}
	return bytes;
}

// ---- The boot display: the saved setting and the firmware's modes ----

static uint32_t g_boot_saved_w, g_boot_saved_h;
static uint32_t g_boot_gop_count;
static struct {
	uint32_t width;
	uint32_t height;
} g_boot_gop[BOOT_GOP_MODES_MAX];

void fbdev_boot_display_init(const void *boot_info)
{
	const boot_info_t *bi = boot_info;
	uint32_t n;

	if (!bi || bi->display_magic != BOOT_DISPLAY_MAGIC)
		return; /* an older bootloader */
	g_boot_saved_w = bi->display_saved_width;
	g_boot_saved_h = bi->display_saved_height;
	n = bi->gop_mode_count;
	if (n > BOOT_GOP_MODES_MAX)
		n = BOOT_GOP_MODES_MAX;
	for (uint32_t i = 0; i < n; i++) {
		g_boot_gop[i].width = bi->gop_modes[i].width;
		g_boot_gop[i].height = bi->gop_modes[i].height;
	}
	g_boot_gop_count = n;
}

int fbdev_boot_saved_size(uint32_t *w, uint32_t *h)
{
	/* A word each, read without a lock: a reader that sees a width from
	 * one save and a height from the next gets a size the connector does
	 * not offer, which every caller treats as "none". */
	if (!g_boot_saved_w || !g_boot_saved_h)
		return 0;
	*w = g_boot_saved_w;
	*h = g_boot_saved_h;
	return 1;
}

static long fbdev_show_gop_modes(struct pfs_node *n, char *buf, long cap)
{
	long pos = 0;

	(void)n;
	for (uint32_t i = 0; i < g_boot_gop_count; i++)
		pos = pfs_printf(buf, cap, pos, "%ux%u\n", g_boot_gop[i].width,
				 g_boot_gop[i].height);
	return pos < cap ? pos : cap;
}

static long fbdev_show_saved_size(struct pfs_node *n, char *buf, long cap)
{
	long pos;

	(void)n;
	if (!g_boot_saved_w || !g_boot_saved_h)
		return 0;
	pos = pfs_printf(buf, cap, 0, "%ux%u\n", g_boot_saved_w,
			 g_boot_saved_h);
	return pos < cap ? pos : cap;
}

/* A new size saved while running ("WIDTHxHEIGHT", or "0x0" for none):
 * what the console changes to when it next sets its mode.  Root only (the
 * file is 0644), written by likeos-display-save. */
static long fbdev_store_saved_size(struct pfs_node *n, const char *buf,
				   long len)
{
	uint32_t v[2] = { 0, 0 };
	int part = 0, digits = 0;
	long i;

	(void)n;
	for (i = 0; i < len && buf[i] != '\n'; i++) {
		char c = buf[i];

		if (c >= '0' && c <= '9' && digits < 5) {
			v[part] = v[part] * 10 + (uint32_t)(c - '0');
			digits++;
		} else if ((c == 'x' || c == 'X') && part == 0 && digits) {
			part = 1;
			digits = 0;
		} else {
			return -EINVAL;
		}
	}
	if (part != 1 || !digits)
		return -EINVAL;
	if ((v[0] || v[1]) && (v[0] < 640 || v[1] < 480 || v[0] > 16384 ||
			       v[1] > 16384))
		return -EINVAL;
	g_boot_saved_w = v[0];
	g_boot_saved_h = v[1];
	return len;
}

/* Who puts the console on the screen now: the DRM driver it was moved
 * onto, else the framebuffer driver behind /dev/fb0 while it shows it,
 * else the boot framebuffer. */
static const char *fbdev_display_driver(const pci_device_t **pci)
{
	const struct fbdev_backend *b = __atomic_load_n(&g_backend,
							__ATOMIC_ACQUIRE);
	const char *name;

	*pci = NULL;
	name = drm_console_driver(pci);
	if (name)
		return name;
	if (b && b->owner) {
		name = b->owner(pci);
		if (name)
			return name;
	}
	*pci = NULL;
	return "firmware";
}

static long fbdev_show_backend(struct pfs_node *n, char *buf, long cap)
{
	const pci_device_t *pci;
	const char *name = fbdev_display_driver(&pci);

	if (!n->arg2)
		return pfs_printf(buf, cap, 0, "%s\n", name);
	if (!pci)
		return 0;
	return pfs_printf(buf, cap, 0, "%04x:%02x:%02x.%x\n", pci->segment,
			  pci->bus, pci->device, pci->function);
}

void fbdev_boot_display_sysfs(void)
{
	sysfs_add_attr("firmware/efi", "gop_modes", fbdev_show_gop_modes, NULL,
		       NULL, 0);
	sysfs_add_attr("kernel/display", "saved_size", fbdev_show_saved_size,
		       fbdev_store_saved_size, NULL, 0);
	sysfs_add_attr("kernel/display", "backend", fbdev_show_backend, NULL,
		       NULL, 0);
	sysfs_add_attr("kernel/display", "backend_pci", fbdev_show_backend,
		       NULL, NULL, 1);
}
