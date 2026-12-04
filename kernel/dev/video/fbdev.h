// LikeOS fbdev core - backend-neutral /dev/fb0 implementation
//
// Bridges the framebuffer device node to whichever display backend owns the
// screen: the VMware SVGA II driver when active, otherwise the boot GOP
// framebuffer.  Exposes the standard fbdev ioctl surface (see uapi/fb.h) and
// the physical range for user mmap of the framebuffer.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_DEV_VIDEO_FBDEV_H_
#define _KERNEL_DEV_VIDEO_FBDEV_H_

#include <kernel/uapi/types.h>
#include <kernel/dev/video/fb.h>

struct task;
struct pci_device;

/* The display driver behind /dev/fb0.
 *
 * Whichever driver owns the screen registers one of these; /dev/fb0 then
 * reports that driver's geometry, maps that driver's memory and routes mode
 * changes and blanking to it.  With none registered the boot framebuffer
 * (the console's own) is what the node shows, with its single mode.  Only
 * get_info and get_phys are required; a NULL optional entry answers the
 * conventional way (no mode changes, blanking pretended, nothing to do on
 * map). */
struct fbdev_backend {
	const char *id; /* fb_fix_screeninfo.id, at most 15 characters */
	int (*get_info)(framebuffer_info_t *out); /* current scanout geometry */
	uint64_t (*get_phys)(uint64_t *size_out); /* base + size for mmap */
	void (*mapped)(void); /* a client mapped the framebuffer */
	/* 0 when the mode can be set, negative errno otherwise. */
	int (*test_mode)(uint32_t w, uint32_t h, uint32_t bpp);
	int (*set_mode)(uint32_t w, uint32_t h, uint32_t bpp);
	int (*blank)(int unblank); /* 1 = display on */
	void (*update_full)(void); /* whole screen changed */
	/* The driver showing the console through this backend, and its PCI
	 * function; NULL when it is registered but not on the screen. */
	const char *(*owner)(const struct pci_device **pci);
};
/* Register (or, with NULL, withdraw) the backend. */
void fbdev_register_backend(const struct fbdev_backend *b);
const struct fbdev_backend *fbdev_backend(void);

// ioctl entry for /dev/fb0 (FBIOGET_VSCREENINFO, FBIOGET_FSCREENINFO,
// FBIOPUT_VSCREENINFO, FBIOBLANK).  argp is a raw user pointer.
/* Open/close accounting for /dev/fb0.  Not ownership: a program with the
 * framebuffer open draws alongside the console.  The count says only that
 * somebody may be writing pixels behind the console's back (fbdev.c). */
void fbdev_opened(void);
void fbdev_closed(void);
/* Nonzero while /dev/fb0 is open anywhere.  Any context. */
int fbdev_has_clients(void);

/* Repaint the whole console and its pointer -- unless another program owns
 * the display (console_display_owned), whose release repaints.  Process
 * context. */
void fbdev_console_redraw(void);

/* ---- the console's output gate (console_owner.h) ----
 *
 * Owned while the console is in KD_GRAPHICS or a DRM device has a master.
 * While it is, the console paints nothing on the screen (its back buffer
 * keeps up) and draws no pointer; the change that ends it repaints. */
int console_display_owned(void); /* any context */

/* The console's display mode changed: call with the console's own lock held,
 * at the moment the mode is stored, so the gate follows the modes in the
 * order they were set.  Atomic only; returns the enum console_owner_change,
 * which the caller passes to console_display_settle() once it has dropped
 * that lock. */
int console_display_kd_note(int graphics);
/* Act on a change: TAKEN takes the hardware cursor down, RELEASED repaints
 * the console and its pointer.  Each re-checks the state first, so a change
 * that a later one on another processor has already undone does nothing.
 * Process context. */
void console_display_settle(int change);

/* A DRM device got a master (set != 0) or lost it: drm_master_set and
 * drm_master_drop, under the device's lock that changes its master.  Atomic
 * only; the result goes to console_display_settle() after that lock. */
int console_display_master_note(int set);

int fbdev_ioctl(unsigned long req, void *argp, struct task *cur);

// Physical base of the visible framebuffer and its mappable size.
// Returns 0 when no framebuffer exists.
uint64_t fbdev_get_phys(uint64_t *size_out);

// Validate an mmap request against the framebuffer: returns the physical
// address backing file-offset `offset`, or 0 when [offset, offset+length)
// does not fit the framebuffer.
uint64_t fbdev_mmap_phys(uint64_t offset, uint64_t length);

// pread/pwrite-style access for read()/write() on /dev/fb0.
long fbdev_read(uint64_t pos, void *user_buf, long bytes);
long fbdev_write(uint64_t pos, const void *user_buf, long bytes);

// What the bootloader found out about the display: the size saved in
// Display settings and the boot firmware's mode list.  Kept from boot_info
// before the low mappings go away (boot_info is a `const boot_info_t *').
void fbdev_boot_display_init(const void *boot_info);
// The saved display size; 0 when none was saved.  Set at boot from the
// bootloader's, and while running through /sys/kernel/display/saved_size.
int fbdev_boot_saved_size(uint32_t *w, uint32_t *h);
// /sys/firmware/efi/gop_modes: the sizes the bootloader can set, one
// "WIDTHxHEIGHT" a line; /sys/kernel/display/saved_size: the saved size,
// writable by root.  After sysfs_init().
// /sys/kernel/display/backend: what puts the console on the screen now --
// "firmware" (the boot framebuffer), a DRM driver's name, "vmsvga2"; and
// backend_pci: that driver's PCI function, empty for "firmware".
void fbdev_boot_display_sysfs(void);

// The DRM driver the console is drawn through now and its PCI function,
// NULL when the console is not on a DRM device (drm_console.c).  Any
// context.
const char *drm_console_driver(const struct pci_device **pci);

#endif // _KERNEL_DEV_VIDEO_FBDEV_H_
