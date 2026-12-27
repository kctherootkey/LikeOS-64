// LikeOS -- the sysfs-style device attribute tree at /sys.
//
// What userspace device libraries read to find out what a descriptor is:
// given a character device's major:minor, /sys/dev/char/MAJ:MIN/ leads to
// the PCI device behind it (vendor, device, revision, config space) and to
// the driver's other nodes.  Built from the kernel's own PCI table at boot;
// drivers add their nodes as they register them.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef KERNEL_FS_SYSFS_H
#define KERNEL_FS_SYSFS_H

#include <kernel/uapi/types.h>
#include <kernel/hal/pci.h>
#include <kernel/fs/pseudofs.h>

void sysfs_init(void);
/* The per-processor directories under /sys/devices/system/cpu, once the
 * application processors are up. */
void sysfs_cpu_init(void);

/* Register a character device node `name' (e.g. "dri/card0", as it
 * appears under /dev) with major:minor, belonging to class `class'
 * ("drm", "input", ...) and, if it is a PCI function's, to that PCI
 * device.  Creates:
 *   /sys/dev/char/MAJ:MIN/           {uevent, device -> PCI dir, subsystem}
 *   /sys/class/<class>/<basename>    -> the same directory
 *   <PCI dir>/<class>/<basename>     -> the same directory
 */
int sysfs_add_char_device(const char *name, uint32_t major, uint32_t minor,
			  const char *class, const pci_device_t *pci);
/* The node went: what sysfs_add_char_device() made for it goes too.  The
 * arguments are those it was registered with. */
void sysfs_remove_char_device(const char *name, uint32_t major, uint32_t minor,
			      const char *class, const pci_device_t *pci);

/* A PCI function's directory /sys/bus/pci/devices/SSSS:BB:DD.F with its
 * attribute files: every function present at boot gets one from
 * sysfs_init; the PCI core calls this for functions found later (hot-plug,
 * VMD domains).  A function found again at the same address reuses its
 * directory.  No-op before sysfs_init. */
void sysfs_add_pci(const pci_device_t *d);

/* Record which driver bound a PCI function: the uevent's DRIVER= line,
 * a `driver' link in the device's directory and the device's entry under
 * /sys/bus/pci/drivers/<name>/.  `name' must outlive the call (a driver's
 * static name). */
int sysfs_pci_set_driver(const pci_device_t *dev, const char *name);
/* The binding of driver `name' to the function went (the driver let the
 * device go): its entry under /sys/bus/pci/drivers/<name>/ goes, and so do
 * the `driver' link and the uevent's DRIVER= value when they name `name'.
 * driver_error is left as it is.  A later sysfs_pci_set_driver() records
 * a binding again.  Any context that may take a spinlock. */
int sysfs_pci_clear_driver(const pci_device_t *dev, const char *name);

/* driver_error, the same one-line format on every bus:
 *   "<driver> <errno> <text>\n"
 * driver: the driver's short name (characters other than letters, digits,
 * '_', '-' and '.' become '_'); errno: negative decimal (a positive one is
 * negated, 0 becomes -EIO); text: plain ASCII, at most
 * SYSFS_DRIVER_ERROR_TEXT characters, control characters and anything
 * outside ASCII turned into blanks -- so never a newline inside. */
#define SYSFS_DRIVER_ERROR_LEN 176
#define SYSFS_DRIVER_ERROR_TEXT 120
/* Format the line into out (cap >= SYSFS_DRIVER_ERROR_LEN); returns its
 * length.  Any context. */
int sysfs_driver_error_line(char *out, size_t cap, const char *driver,
			    int err, const char *text);
/* Nonzero when `line' is one of `driver''s. */
int sysfs_driver_error_owned(const char *line, const char *driver);
/* Nonzero when `line' is one of `driver''s and its text starts with
 * `text' (as sysfs_driver_error_line() would have written it), whatever
 * the errno. */
int sysfs_driver_error_has_text(const char *line, const char *driver,
				const char *text);

/* A driver found PCI function `dev' and could not start it, or started it
 * only partly: /sys/bus/pci/devices/<slot>/driver_error.  `driver' is a
 * static name, `text' is copied.  Last call wins; err == 0 with text NULL
 * clears -- with a driver name only that driver's line, with driver NULL
 * whatever is there.  A later sysfs_pci_set_driver() does not clear it.
 * Any context that may take a spinlock (no allocation, no sleeping). */
int sysfs_pci_set_driver_error(const pci_device_t *dev, const char *driver,
			       int err, const char *text);
/* Clear the function's driver_error only when it is `driver''s and its
 * text starts with `text' -- for a step that succeeded after it had
 * failed, so that it takes back its own line and nothing else.  Same
 * contexts as above. */
int sysfs_pci_clear_driver_error_prefix(const pci_device_t *dev,
					const char *driver, const char *text);

/* Path of a PCI function's directory, "/sys/bus/pci/devices/0000:00:0f.0". */
void sysfs_pci_path(const pci_device_t *dev, char *out, size_t cap);

/* A device of a class without a device node (a backlight, a thermal
 * zone): its directory under the PCI parent (or /sys/devices/virtual),
 * the /sys/class/<class>/<name> link, `device' and `subsystem' links.
 * `base' receives the directory's path relative to /sys, for
 * sysfs_add_attr(). */
int sysfs_add_class_device(const char *class, const char *name,
			   const pci_device_t *pci, char *base, size_t cap);
/* /sys/class/hwmon/hwmon<N>: register a hardware monitor whose directory
 * is <parent>/hwmon<N> (`parent' an absolute /sys path; the caller serves
 * that directory under the name it is given).  Returns N (lowest free)
 * or a negative errno; unregister with N when the monitor goes.  Any
 * context. */
int sysfs_hwmon_register(const char *parent);
void sysfs_hwmon_unregister(int id);
/* A directory under /sys (created with its parents, or the existing
 * one), for a subsystem that makes it dynamic (pfs_set_dynamic) and lists
 * its own entries -- the block layer's /sys/block. */
struct pfs_node *sysfs_mkdir(const char *path);
/* An attribute file in such a directory; `store' NULL makes it read-only. */
struct pfs_node *sysfs_add_attr(const char *base, const char *name,
				pfs_show_t show, pfs_store_t store, void *arg,
				uint64_t arg2);
/* A node of `type' at `path' (relative to /sys) carrying the fields of
 * `tmpl' from the moment it is reachable (pfs_add_node): a dynamic
 * directory with its list/lookup/create callbacks, a file with a mode of
 * its own. */
struct pfs_node *sysfs_add_node(const char *path, enum pfs_type type,
				const struct pfs_node *tmpl);

#endif
