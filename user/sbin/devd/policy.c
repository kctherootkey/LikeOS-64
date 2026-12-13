// devd: what may be done with which device.
//
// Three kinds of disk, told apart by what the kernel says about them:
//
//   USB drive      (the kernel or a usb-* link in /dev/disk/by-id says USB)
//                  mount, unmount, eject, format -- format not when the
//                  drive is write-protected
//   CD/DVD drive   (SCSI peripheral type 5 in /sys/block/<disk>/device/type)
//                  mount (always read-only), unmount, eject (the tray
//                  opens); never format
//   built-in disk  (neither of the two)
//                  mount and unmount only: never eject, never format, and
//                  the volume agent never mounts one by itself
//
// and above all three: a disk the running system uses -- anything on it
// mounted by someone other than devd (the root, /boot/efi, a swap file's
// filesystem, a mount root made by hand) -- is a system disk, and nothing
// at all is done with any of its volumes.  Neither are the firmware's and
// the installed systems' own partitions of a built-in disk (EFI system,
// reserved, recovery, BIOS boot): they hold boot code, not people's files.
//
// A mapped device (an LVM logical volume) is of the kind its disks are: a
// USB drive when it is made of USB drives only, else a built-in disk; it is
// a system device when it holds the root or another mount of the system's
// (and then so are the disks under it), or when a disk under it is the
// system's.  A physical volume of LVM and an encrypted volume are never
// mounted themselves.
//
// The same rules hold for every caller, root included; who may ask at all
// (root or the user at the console) is auth.c's question.  Also here: what
// a cancelled format leaves and who may cancel one.  Pure functions:
// tested on the build machine.
//
// Copyright (C) 2026 The LikeOS Project

#include <errno.h>
#include <string.h>
#include <sys/mount.h>

#include "devd.h"

void dev_classify(struct dev *d, int usb, int optical, int disk_ro,
		  int part_ro)
{
	d->usb = usb ? 1 : 0;
	d->optical = optical ? 1 : 0;
	d->internal = !d->usb && !d->optical;
	/* a disc is read-only whatever the drive could write */
	d->readonly = disk_ro || part_ro || d->optical;
}

static const struct dev *disk_entry(const struct dev *t, int n,
				    const char *name)
{
	for (int k = 0; k < n; k++)
		if (t[k].kind == DEV_DISK && strcmp(t[k].name, name) == 0)
			return &t[k];
	return NULL;
}

void dev_classify_mapped(struct dev *d, const struct dev *t, int n,
			 int dm_ro)
{
	/* a disk left out of d->lower may be a built-in one */
	int usb = d->nlower > 0 && !d->lower_more;
	int removable = usb, ro = dm_ro;

	for (int i = 0; i < d->nlower; i++) {
		const struct dev *l = disk_entry(t, n, d->lower[i]);

		if (!l) {
			usb = removable = 0;
			continue;
		}
		usb &= l->usb && !l->optical;
		removable &= l->removable;
		ro |= l->readonly;
	}
	/* on built-in disks, or on a built-in disk and a USB drive: a
	 * built-in disk, mounted and unmounted only */
	dev_classify(d, usb, 0, ro, 0);
	d->removable = usb && removable;
}

int dev_on_disk(const struct dev *d, const char *disk)
{
	if (strcmp(d->disk, disk) == 0)
		return 1;
	for (int i = 0; d->dm && i < d->nlower; i++)
		if (strcmp(d->lower[i], disk) == 0)
			return 1;
	return 0;
}

static int index_of_disk(const struct dev *t, int n, const char *name)
{
	const struct dev *e = disk_entry(t, n, name);

	return e ? (int)(e - t) : -1;
}

void dev_system_compute(struct dev *t, int n, const struct sys_view *sv)
{
	unsigned char sys[DEVD_MAX_DEVS];

	if (n > DEVD_MAX_DEVS)
		n = DEVD_MAX_DEVS;
	memset(sys, 0, sizeof(sys));
	/* the disks something of the system's is on */
	for (int i = 0; i < n; i++) {
		const struct dev *disk = &t[i];

		if (disk->kind != DEV_DISK)
			continue;
		for (int k = 0; k < n; k++) {
			const struct dev *e = &t[k];

			if (strcmp(e->disk, disk->name) != 0)
				continue;
			if (e->foreign_mount)
				sys[i] = 1;
			if ((sv->root_major || sv->root_minor) &&
			    e->major == sv->root_major &&
			    e->minor == sv->root_minor)
				sys[i] = 1;
		}
		if (!sv->mounts_known && disk->internal)
			sys[i] = 1;
	}
	/* a mapped device the system uses: the disks it is made of too --
	 * when they are not all listed, every disk something is stacked on
	 * (none of those is known not to be under it) */
	for (int i = 0; i < n; i++) {
		if (!t[i].dm || t[i].kind != DEV_DISK || !sys[i])
			continue;
		for (int l = 0; l < t[i].nlower; l++) {
			int j = index_of_disk(t, n, t[i].lower[l]);

			if (j >= 0)
				sys[j] = 1;
		}
		for (int j = 0; t[i].lower_more && j < n; j++)
			if (!t[j].dm && t[j].kind == DEV_DISK && t[j].held)
				sys[j] = 1;
	}
	/* and every mapped device on a system disk (one not listed: any
	 * system disk something is stacked on) */
	for (int i = 0; i < n; i++) {
		if (!t[i].dm || t[i].kind != DEV_DISK)
			continue;
		for (int l = 0; l < t[i].nlower; l++) {
			int j = index_of_disk(t, n, t[i].lower[l]);

			if (j >= 0 && sys[j])
				sys[i] = 1;
		}
		for (int j = 0; t[i].lower_more && j < n; j++)
			if (!t[j].dm && t[j].kind == DEV_DISK && t[j].held &&
			    sys[j])
				sys[i] = 1;
	}
	for (int k = 0; k < n; k++) {
		int j = index_of_disk(t, n, t[k].disk);

		/* a firmware or recovery partition is reported as the
		 * system's: nobody is offered it */
		t[k].system = (j >= 0 && sys[j]) || t[k].reserved;
	}
}

const char *dev_member_reason(const struct probe_result *pr)
{
	if (strcmp(pr->fstype, "LVM2_member") == 0)
		return "this is a physical volume of an LVM volume group; "
		       "its logical volumes are mounted instead";
	if (strcmp(pr->fstype, "crypto_LUKS") == 0 ||
	    strcmp(pr->fstype, "BitLocker") == 0)
		return "the volume is encrypted";
	return NULL;
}

int dev_policy_check(const struct dev *d, enum dev_op op, const char **why)
{
	if (d->system || d->reserved) {
		*why = d->reserved ? "this partition belongs to the firmware "
				     "or to an installed system" :
				     "this is a system drive";
		return -EPERM;
	}
	if (d->optical) {
		if (op == OP_FORMAT) {
			*why = "a CD or DVD cannot be formatted";
			return -EPERM;
		}
		return 0;
	}
	if (d->usb && d->removable && !d->internal) {
		if (op == OP_FORMAT && d->readonly) {
			*why = "the drive is write-protected";
			return -EPERM;
		}
		return 0;
	}
	if (d->internal) {
		if (op == OP_MOUNT || op == OP_UNMOUNT)
			return 0;
		*why = op == OP_FORMAT ? "a built-in disk is not formatted "
					 "here" :
					 "a built-in disk cannot be ejected";
		return -EPERM;
	}
	/* a USB device that is not removable: nothing is known about it */
	*why = "not a removable drive";
	return -EPERM;
}

unsigned long dev_mount_flags(const struct dev *d, const struct fs_type *t)
{
	unsigned long fl = MS_NOSUID | MS_NODEV;

	if (d->readonly || d->optical || (t && t->always_ro))
		fl |= MS_RDONLY;
	return fl;
}

int dev_medium_changed(const struct dev *old, const struct dev *cur)
{
	/* The disk sequence number changes with every new medium, and
	 * otherwise only when a partition table is read again -- which the
	 * kernel refuses while anything on the disk is mounted.  So under a
	 * mount, a new number is a new medium. */
	if (cur->size == 0)
		return 1;
	/* a mapped device whose disks are all gone (the USB drive under a
	 * logical volume was unplugged): nothing is left under the mount */
	if (cur->dm && old->nlower > 0 && cur->nlower == 0)
		return 1;
	return old->diskseq != cur->diskseq;
}

/* ---- cancelling a format ------------------------------------------------- */

int format_mark_parse(const char *line, int *pct)
{
	uint64_t v;

	if (line[0] == 'P' && devp_parse_u64(line + 1, 99, &v) == 0) {
		*pct = (int)v;
		return FMARK_PROGRESS;
	}
	if (strcmp(line, "W") == 0)
		return FMARK_WRITE;
	if (strcmp(line, "M") == 0)
		return FMARK_MKFS;
	return FMARK_NONE;
}

int format_mark_writes(int mark)
{
	/* The child says so before it writes, so a job stopped in between
	 * counts as written: the safe side. */
	return mark == FMARK_WRITE || mark == FMARK_MKFS;
}

int format_cancel_allowed(uint32_t uid, uint32_t owner)
{
	return uid == 0 || uid == owner;
}

const char *format_cancel_message(int written, int cleared)
{
	if (!written)
		return "Formatting was cancelled. The drive was not changed.";
	if (cleared)
		return "Formatting was cancelled. The drive must be formatted "
		       "before it can be used.";
	return "Formatting was cancelled. The drive could not be cleared; it "
	       "must be formatted before it can be used.";
}
