// libudev - devices described by /sys alone.
//
//   - The canonical path of a /sys path: /sys/class/sound/pcmC0D0p,
//     /sys/dev/block/8:1 and /sys/class/block/sda1 are links; a device is
//     named by the directory they lead to, so that two ways of reaching it
//     give one device with one parent chain.
//   - The subsystem of a directory that carries no "subsystem" link: a USB
//     device under /sys/bus/usb/devices is "usb" by its place.
//   - The identity properties of disks and USB devices, which a device
//     manager database would otherwise hold: ID_VENDOR, ID_MODEL,
//     ID_SERIAL_SHORT from the attribute files, ID_FS_UUID, ID_FS_LABEL,
//     ID_PATH, ID_BUS and DEVLINKS from the /dev/disk/by-* links the kernel
//     keeps for every disk and partition.
//
// Copyright (C) 2026 The LikeOS Project

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "ludev.h"

// Symbolic links followed for one path before giving up.
#define SYS_LINK_HOPS 40

bool ludev_sys_fs_path(const char *syspath, const char *rel, char *buf, size_t size)
{
	int n;

	if (strncmp(syspath, "/sys", 4) != 0 || (syspath[4] && syspath[4] != '/'))
		return false;
	n = snprintf(buf, size, "%s%s%s%s", ludev_paths.sys, syspath + 4,
		     rel ? "/" : "", rel ? rel : "");
	return n > 0 && (size_t)n < size;
}

int ludev_sys_canonical(const char *syspath, char *out, size_t size)
{
	char done[LUDEV_PATH_MAX], todo[2 * LUDEV_PATH_MAX], next[2 * LUDEV_PATH_MAX];
	const char *p;
	int hops = 0, n;

	if (strncmp(syspath, "/sys", 4) != 0 || (syspath[4] && syspath[4] != '/'))
		return -EINVAL;
	n = snprintf(todo, sizeof(todo), "%s", syspath + 4);
	if (n < 0 || (size_t)n >= sizeof(todo))
		return -ENAMETOOLONG;
	strcpy(done, "/sys");
	p = todo;
	for (;;) {
		char fs[LUDEV_PATH_MAX], target[LUDEV_PATH_MAX];
		const char *t;
		size_t len, dl;
		ssize_t r;

		while (*p == '/')
			p++;
		if (!*p)
			break;
		len = strcspn(p, "/");
		if (len == 1 && p[0] == '.') {
			p += len;
			continue;
		}
		if (len == 2 && p[0] == '.' && p[1] == '.') {
			char *s = strrchr(done, '/');

			// Nothing above /sys is a device.
			if (strcmp(done, "/sys") == 0)
				return -EINVAL;
			*s = '\0';
			p += len;
			continue;
		}
		dl = strlen(done);
		if (dl + 1 + len >= sizeof(done))
			return -ENAMETOOLONG;
		done[dl] = '/';
		memcpy(done + dl + 1, p, len);
		done[dl + 1 + len] = '\0';
		p += len;
		if (!ludev_sys_fs_path(done, NULL, fs, sizeof(fs)))
			return -ENAMETOOLONG;
		r = readlink(fs, target, sizeof(target) - 1);
		if (r < 0) {
			if (errno == EINVAL)
				continue; // a directory or file, not a link
			return -errno;
		}
		if (++hops > SYS_LINK_HOPS)
			return -ELOOP;
		target[r] = '\0';
		done[dl] = '\0'; // the link's own name goes
		t = target;
		if (t[0] == '/') {
			// Absolute targets name /sys paths; one that leaves
			// /sys names no device.
			if (strncmp(t, "/sys", 4) != 0 || (t[4] && t[4] != '/'))
				return -EXDEV;
			t += 4;
			strcpy(done, "/sys");
		}
		n = snprintf(next, sizeof(next), "%s/%s", t, p);
		if (n < 0 || (size_t)n >= sizeof(next))
			return -ENAMETOOLONG;
		memcpy(todo, next, (size_t)n + 1);
		p = todo;
	}
	n = snprintf(out, size, "%s", done);
	if (n < 0 || (size_t)n >= size)
		return -ENAMETOOLONG;
	return 0;
}

// Copy path component `index' (0 = the one after "/sys") of a canonical
// path into buf; false when there is none or it does not fit.
static bool component(const char *path, int index, char *buf, size_t size)
{
	const char *p = path + 4;

	for (int i = 0;; i++) {
		size_t len;

		while (*p == '/')
			p++;
		if (!*p)
			return false;
		len = strcspn(p, "/");
		if (i == index) {
			if (len >= size)
				return false;
			memcpy(buf, p, len);
			buf[len] = '\0';
			return true;
		}
		p += len;
	}
}

static int components(const char *path)
{
	int n = 0;

	for (const char *p = path + 4; *p;) {
		while (*p == '/')
			p++;
		if (!*p)
			break;
		n++;
		p += strcspn(p, "/");
	}
	return n;
}

bool ludev_sys_place_subsystem(const char *canon, char *buf, size_t size)
{
	char c0[64], c2[64];
	int n = components(canon);

	if (!component(canon, 0, c0, sizeof(c0)))
		return false;
	// /sys/bus/<bus>/devices/<name>
	if (strcmp(c0, "bus") == 0 && n == 4 && component(canon, 2, c2, sizeof(c2)) &&
	    strcmp(c2, "devices") == 0)
		return component(canon, 1, buf, size);
	// /sys/class/<class>/<name>, a directory of its own
	if (strcmp(c0, "class") == 0 && n == 3)
		return component(canon, 1, buf, size);
	// /sys/block/<disk>[/<partition>]
	if (strcmp(c0, "block") == 0 && (n == 2 || n == 3)) {
		if ((size_t)snprintf(buf, size, "block") >= size)
			return false;
		return true;
	}
	return false;
}

bool ludev_sys_is_bus_device(const char *canon)
{
	char c0[8], c2[16];

	return components(canon) == 4 && component(canon, 0, c0, sizeof(c0)) &&
	       strcmp(c0, "bus") == 0 && component(canon, 2, c2, sizeof(c2)) &&
	       strcmp(c2, "devices") == 0;
}

// ---------------------------------------------------------------------------
// Encodings of identity strings, as device managers publish them
// ---------------------------------------------------------------------------

static bool safe_char(unsigned char c)
{
	return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
	       (c >= 'a' && c <= 'z') || strchr("#+-.:=@_", c) != NULL || c >= 0x80;
}

static bool blank(unsigned char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' ||
	       c == '\f';
}

// The "safe" form (ID_VENDOR, ID_MODEL, ID_SERIAL_SHORT, ID_FS_LABEL): no
// blanks at either end, every run of blanks one '_', and any other byte
// outside letters, digits and "#+-.:=@_" a '_' too.  Bytes of UTF-8
// sequences are kept.
void ludev_safe_string(const char *src, char *dst, size_t size)
{
	size_t n = 0, len = strlen(src);

	if (!size)
		return;
	while (len > 0 && blank((unsigned char)src[len - 1]))
		len--;
	while (len > 0 && blank((unsigned char)*src)) {
		src++;
		len--;
	}
	for (size_t i = 0; i < len && n + 1 < size; i++) {
		unsigned char c = (unsigned char)src[i];

		if (blank(c)) {
			while (i + 1 < len && blank((unsigned char)src[i + 1]))
				i++;
			dst[n++] = '_';
		} else {
			dst[n++] = safe_char(c) ? (char)c : '_';
		}
	}
	dst[n] = '\0';
}

// The "_ENC" form: every byte outside letters, digits and "#+-.:=@_"
// (blanks and '/' included) as \xNN; UTF-8 sequences are kept.
void ludev_encode_string(const char *src, char *dst, size_t size)
{
	size_t n = 0;

	if (!size)
		return;
	for (; *src; src++) {
		unsigned char c = (unsigned char)*src;

		if (safe_char(c) && c != '\\') {
			if (n + 1 >= size)
				break;
			dst[n++] = (char)c;
		} else {
			if (n + 4 >= size)
				break;
			snprintf(dst + n, 5, "\\x%02x", c);
			n += 4;
		}
	}
	dst[n] = '\0';
}

// Undo \xNN escapes (the /dev/disk link names).  A malformed escape is
// kept as it stands.
void ludev_unescape(const char *src, char *dst, size_t size)
{
	size_t n = 0;

	if (!size)
		return;
	while (*src && n + 1 < size) {
		unsigned v;

		if (src[0] == '\\' && src[1] == 'x' && sscanf(src + 2, "%2x", &v) == 1 &&
		    src[2] && src[3] && strchr("0123456789abcdefABCDEF", src[2]) &&
		    strchr("0123456789abcdefABCDEF", src[3]) && v != 0) {
			dst[n++] = (char)v;
			src += 4;
		} else {
			dst[n++] = *src++;
		}
	}
	dst[n] = '\0';
}

// ---------------------------------------------------------------------------
// Properties
// ---------------------------------------------------------------------------

static int set_prop(struct udev_device *d, const char *name, const char *value)
{
	return ludev_list_set(&d->properties, name, value, true);
}

static int set_prop_once(struct udev_device *d, const char *name, const char *value)
{
	if (ludev_list_find(&d->properties, name))
		return 0;
	return set_prop(d, name, value);
}

// NAME (safe form) and NAME_ENC from one attribute string.
static int set_ident(struct udev_device *d, const char *name, const char *value)
{
	char safe[LUDEV_VALUE_MAX], enc[LUDEV_VALUE_MAX], key[64];

	ludev_safe_string(value, safe, sizeof(safe));
	if (!*safe)
		return 0;
	snprintf(key, sizeof(key), "%s_ENC", name);
	// The encoded form keeps the blanks inside, without those at either
	// end.
	{
		char trimmed[LUDEV_VALUE_MAX];
		size_t len;

		while (blank((unsigned char)*value))
			value++;
		snprintf(trimmed, sizeof(trimmed), "%s", value);
		len = strlen(trimmed);
		while (len > 0 && blank((unsigned char)trimmed[len - 1]))
			trimmed[--len] = '\0';
		ludev_encode_string(trimmed, enc, sizeof(enc));
	}
	if (set_prop(d, name, safe) || set_prop(d, key, enc))
		return -ENOMEM;
	return 0;
}

// An attribute file of a /sys directory (relative path), NULL when it has
// none.  Freed by the caller.
static char *attr(const char *syspath, const char *rel)
{
	char *v = NULL;

	if (ludev_read_sys_value(syspath, rel, &v))
		return NULL;
	return v;
}

static unsigned long hexval(const char *s)
{
	return s ? strtoul(s, NULL, 16) : 0;
}

static unsigned long decval(const char *s)
{
	return s ? strtoul(s, NULL, 10) : 0;
}

// A USB device (/sys/bus/usb/devices/<bus>-<port>): what the attribute
// files say, in the properties a device manager gives it.
static int usb_props(struct udev_device *d)
{
	char *vid = attr(d->syspath, "idVendor"), *pid = attr(d->syspath, "idProduct");
	char *bcd = attr(d->syspath, "bcdDevice"), *cls = attr(d->syspath, "bDeviceClass");
	char *sub = attr(d->syspath, "bDeviceSubClass");
	char *proto = attr(d->syspath, "bDeviceProtocol");
	char *bus = attr(d->syspath, "busnum"), *dev = attr(d->syspath, "devnum");
	char *man = attr(d->syspath, "manufacturer"), *prod = attr(d->syspath, "product");
	char *serial = attr(d->syspath, "serial");
	// Identity strings are short (USB string descriptors hold at most
	// 126 characters).
	char buf[LUDEV_VALUE_MAX], vendor[512], model[512];
	int rc = 0;

	// A port whose device could not be set up has no descriptor.
	if (!vid || !pid)
		goto out;
	free(d->devtype);
	d->devtype = ludev_strdup_bounded("usb_device");
	if (!d->devtype) {
		rc = -ENOMEM;
		goto out;
	}
	snprintf(buf, sizeof(buf), "%lx/%lx/%lx", hexval(vid), hexval(pid), hexval(bcd));
	rc = set_prop(d, "DEVTYPE", "usb_device") || set_prop(d, "PRODUCT", buf);
	if (!rc && cls && sub && proto) {
		snprintf(buf, sizeof(buf), "%lu/%lu/%lu", hexval(cls), hexval(sub),
			 hexval(proto));
		rc = set_prop(d, "TYPE", buf);
	}
	if (!rc && bus && dev) {
		snprintf(buf, sizeof(buf), "%03lu", decval(bus));
		rc = set_prop(d, "BUSNUM", buf);
		snprintf(buf, sizeof(buf), "%03lu", decval(dev));
		rc = rc || set_prop(d, "DEVNUM", buf);
	}
	snprintf(buf, sizeof(buf), "%04lx", hexval(vid));
	rc = rc || set_prop(d, "ID_VENDOR_ID", buf) || set_prop(d, "ID_BUS", "usb");
	snprintf(buf, sizeof(buf), "%04lx", hexval(pid));
	rc = rc || set_prop(d, "ID_MODEL_ID", buf);
	if (bcd) {
		snprintf(buf, sizeof(buf), "%04lx", hexval(bcd));
		rc = rc || set_prop(d, "ID_REVISION", buf);
	}
	// Without the strings, the numbers stand for the names.
	rc = rc || set_ident(d, "ID_VENDOR", man && *man ? man : vid) ||
	     set_ident(d, "ID_MODEL", prod && *prod ? prod : pid);
	if (rc)
		goto out;
	ludev_safe_string(man && *man ? man : vid, vendor, sizeof(vendor));
	ludev_safe_string(prod && *prod ? prod : pid, model, sizeof(model));
	if (serial && *serial) {
		char s[512];

		ludev_safe_string(serial, s, sizeof(s));
		rc = set_prop(d, "ID_SERIAL_SHORT", s);
		snprintf(buf, sizeof(buf), "%s_%s_%s", vendor, model, s);
	} else {
		snprintf(buf, sizeof(buf), "%s_%s", vendor, model);
	}
	rc = rc || set_prop(d, "ID_SERIAL", buf);
out:
	free(vid);
	free(pid);
	free(bcd);
	free(cls);
	free(sub);
	free(proto);
	free(bus);
	free(dev);
	free(man);
	free(prod);
	free(serial);
	return rc ? -ENOMEM : 0;
}

// Strip a "-partN" suffix (the partition's links carry the disk's name
// with it) into buf.
static void strip_part(const char *name, char *buf, size_t size)
{
	const char *s = strstr(name, "-part");

	snprintf(buf, size, "%s", name);
	while (s) {
		const char *q = s + 5;

		if (*q >= '0' && *q <= '9') {
			while (*q >= '0' && *q <= '9')
				q++;
			if (!*q) {
				if ((size_t)(s - name) < size)
					buf[s - name] = '\0';
				return;
			}
		}
		s = strstr(s + 1, "-part");
	}
}

static int link_props(struct udev_device *d, const char *kind, const char *name)
{
	char v[LUDEV_VALUE_MAX], w[LUDEV_VALUE_MAX];

	if (strcmp(kind, "by-uuid") == 0) {
		ludev_unescape(name, v, sizeof(v));
		return set_prop_once(d, "ID_FS_UUID", v) ||
		       set_prop_once(d, "ID_FS_UUID_ENC", name);
	}
	if (strcmp(kind, "by-label") == 0) {
		ludev_unescape(name, v, sizeof(v));
		ludev_safe_string(v, w, sizeof(w));
		return set_prop_once(d, "ID_FS_LABEL", w) ||
		       set_prop_once(d, "ID_FS_LABEL_ENC", name);
	}
	if (strcmp(kind, "by-partuuid") == 0) {
		ludev_unescape(name, v, sizeof(v));
		return set_prop_once(d, "ID_PART_ENTRY_UUID", v);
	}
	if (strcmp(kind, "by-partlabel") == 0) {
		ludev_unescape(name, v, sizeof(v));
		return set_prop_once(d, "ID_PART_ENTRY_NAME", v);
	}
	if (strcmp(kind, "by-path") == 0) {
		strip_part(name, v, sizeof(v));
		snprintf(w, sizeof(w), "%s", v);
		for (char *c = w; *c; c++)
			if (!((*c >= '0' && *c <= '9') || (*c >= 'A' && *c <= 'Z') ||
			      (*c >= 'a' && *c <= 'z') || *c == '-'))
				*c = '_';
		return set_prop_once(d, "ID_PATH", v) || set_prop_once(d, "ID_PATH_TAG", w);
	}
	if (strcmp(kind, "by-id") == 0) {
		const char *dash = strchr(name, '-');

		strip_part(name, v, sizeof(v));
		if (strncmp(v, "wwn-", 4) == 0)
			return set_prop_once(d, "ID_WWN", v + 4);
		if (!dash || dash == name)
			return 0;
		snprintf(w, sizeof(w), "%.*s", (int)(dash - name), name);
		return set_prop_once(d, "ID_BUS", w) ||
		       set_prop_once(d, "ID_SERIAL", v + (dash - name) + 1);
	}
	return 0;
}

// The /dev/disk links that lead to this device's node, and what their
// names say about it.
static int disk_links(struct udev_device *d)
{
	static const char *const kinds[] = { "by-id",	     "by-path",	 "by-uuid",
					     "by-label",     "by-partuuid", "by-partlabel",
					     "by-diskseq" };
	char all[LUDEV_VALUE_MAX];
	size_t used = 0;

	all[0] = '\0';
	for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); k++) {
		char dir[LUDEV_PATH_MAX];
		DIR *dp;
		struct dirent *de;
		int n = snprintf(dir, sizeof(dir), "%s/disk/%s", ludev_paths.dev, kinds[k]);

		if (n < 0 || (size_t)n >= sizeof(dir))
			continue;
		dp = opendir(dir);
		if (!dp)
			continue;
		while ((de = readdir(dp)) != NULL) {
			char lp[LUDEV_PATH_MAX], target[LUDEV_PATH_MAX], name[LUDEV_PATH_MAX];
			const char *b;
			ssize_t r;

			if (de->d_name[0] == '.')
				continue;
			n = snprintf(lp, sizeof(lp), "%s/%s", dir, de->d_name);
			if (n < 0 || (size_t)n >= sizeof(lp))
				continue;
			r = readlink(lp, target, sizeof(target) - 1);
			if (r <= 0)
				continue;
			target[r] = '\0';
			b = strrchr(target, '/');
			b = b ? b + 1 : target;
			if (strcmp(b, d->sysname) != 0)
				continue;
			n = snprintf(name, sizeof(name), "/dev/disk/%s/%s", kinds[k],
				     de->d_name);
			if (n < 0 || (size_t)n >= sizeof(name))
				continue;
			if (ludev_list_set(&d->devlinks, name, NULL, true) ||
			    link_props(d, kinds[k], de->d_name)) {
				closedir(dp);
				return -ENOMEM;
			}
			if (used + (size_t)n + 2 < sizeof(all)) {
				used += (size_t)snprintf(all + used, sizeof(all) - used,
							 "%s%s", used ? " " : "", name);
			}
		}
		closedir(dp);
	}
	if (used && set_prop(d, "DEVLINKS", all))
		return -ENOMEM;
	return 0;
}

// A disk or partition (/sys/block/<disk>[/<partition>]).
static int block_props(struct udev_device *d)
{
	char disk[LUDEV_PATH_MAX];
	char *v;
	int rc = 0;

	// The identity attributes are the disk's (a partition's directory is
	// inside it).
	snprintf(disk, sizeof(disk), "%s", d->syspath);
	if (d->devtype && strcmp(d->devtype, "partition") == 0) {
		char *s = strrchr(disk, '/');

		if (s)
			*s = '\0';
	}
	if ((v = attr(disk, "device/vendor")) != NULL) {
		rc = set_ident(d, "ID_VENDOR", v);
		free(v);
	}
	if (!rc && (v = attr(disk, "device/model")) != NULL) {
		rc = set_ident(d, "ID_MODEL", v);
		free(v);
	}
	if (!rc && (v = attr(disk, "device/rev")) != NULL) {
		char s[LUDEV_VALUE_MAX];

		ludev_safe_string(v, s, sizeof(s));
		rc = *s ? set_prop(d, "ID_REVISION", s) : 0;
		free(v);
	}
	if (!rc && (v = attr(disk, "device/serial")) != NULL) {
		char s[LUDEV_VALUE_MAX];

		ludev_safe_string(v, s, sizeof(s));
		rc = *s ? set_prop(d, "ID_SERIAL_SHORT", s) : 0;
		free(v);
	}
	if (rc)
		return -ENOMEM;
	if (d->devtype && strcmp(d->devtype, "partition") == 0) {
		const char *pn = udev_device_get_property_value(d, "PARTN");

		if (pn && set_prop(d, "ID_PART_ENTRY_NUMBER", pn))
			return -ENOMEM;
	}
	return disk_links(d);
}

int ludev_sysdev_enrich(struct udev_device *d)
{
	if (!d->subsystem)
		return 0;
	if (strcmp(d->subsystem, "usb") == 0 && !d->devtype &&
	    ludev_sys_is_bus_device(d->syspath))
		return usb_props(d);
	if (strcmp(d->subsystem, "block") == 0 && d->sysname)
		return block_props(d);
	return 0;
}
