// LikeOS - device-mapper: kernel glue
//
//   /dev/mapper/control   misc character device 10:236, mode 0600: the
//                         control interface (dm_ioctl.c).  Each open has
//                         its own state (the global event it armed for);
//                         poll() is readable once a global event happened
//                         after the last DM_DEV_ARM_POLL.
//   block major 253       "device-mapper" in /proc/devices
//   misc minor 236        "device-mapper" in /proc/misc; the node's
//                         /sys/dev/char/10:236 (DEVNAME=mapper/control)
//   /dev/mapper           the directory of the control node and of the
//                         mapped devices' name nodes
//
// Copyright (C) 2026 The LikeOS Project

#include "dm_int.h"
#include "dm.h"
#include <kernel/fs/device.h>
#include <kernel/fs/chrdev.h>
#include <kernel/fs/sysfs.h>
#include <kernel/ke/sched.h>
#include <kernel/net/net.h> /* POLLIN */

static int dm_ctl_open(struct devfs_node *node, vfs_file_t *file, int flags,
		       struct task *cur)
{
	struct dm_ctl_file *f;

	(void)node;
	(void)flags;
	(void)cur;
	f = (struct dm_ctl_file *)kcalloc(1, sizeof(*f));
	if (!f)
		return -ENOMEM;
	f->armed_event = dm_global_event();
	device_file_set_priv(file, f);
	return 0;
}

static void dm_ctl_release(vfs_file_t *file)
{
	struct dm_ctl_file *f = (struct dm_ctl_file *)device_file_priv(file);

	device_file_set_priv(file, NULL);
	kfree(f);
}

static long dm_ctl_dev_ioctl(vfs_file_t *file, unsigned long req, void *argp,
			     struct task *cur)
{
	struct dm_ctl_file *f = (struct dm_ctl_file *)device_file_priv(file);

	(void)cur;
	if (!f)
		return -EBADF;
	return dm_ctl_ioctl(f, req, argp);
}

static short dm_ctl_poll(vfs_file_t *file, short events, struct poll_table *pt)
{
	struct dm_ctl_file *f = (struct dm_ctl_file *)device_file_priv(file);
	short mask = 0;

	(void)events;
	if (!f)
		return 0;
	poll_wait(pt, file, &g_dm_global_wq);
	if (dm_ctl_event_pending(f))
		mask |= POLLIN;
	return mask;
}

static const struct device_ops g_dm_ctl_ops = {
	.open = dm_ctl_open,
	.release = dm_ctl_release,
	.ioctl = dm_ctl_dev_ioctl,
	.poll = dm_ctl_poll,
};

static struct devfs_node g_dm_ctl_node = {
	.path = "/dev/" DM_DIR "/" DM_CONTROL_NODE,
	.mode = 0600,
	.uid = 0,
	.gid = 0,
	.major = DM_MISC_MAJOR,
	.minor = DM_CTL_MINOR,
	.ops = &g_dm_ctl_ops,
};

int dm_init(void)
{
	int rc;

	rc = blkdev_major_register(DM_MAJOR, "device-mapper");
	if (rc < 0)
		kprintf(DM_LOG "block major %u not registered (%d)\n",
			DM_MAJOR, rc);
	(void)chrdev_register(DM_MISC_MAJOR, "misc");
	rc = misc_minor_register(DM_CTL_MINOR, "device-mapper");
	if (rc)
		kprintf(DM_LOG "misc minor %u not registered (%d)\n",
			DM_CTL_MINOR, rc);
	blk_mutex_lock(&g_disk_registry_mutex);
	rc = blkdev_mapper_dir_ensure();
	blk_mutex_unlock(&g_disk_registry_mutex);
	if (rc) {
		kprintf(DM_LOG "/dev/" DM_DIR " not registered (%d)\n", rc);
		return rc;
	}
	rc = device_register(&g_dm_ctl_node);
	if (rc) {
		kprintf(DM_LOG "%s not registered (%d)\n", g_dm_ctl_node.path,
			rc);
		return rc;
	}
	(void)sysfs_add_char_device(DM_DIR "/" DM_CONTROL_NODE, DM_MISC_MAJOR,
				    DM_CTL_MINOR, "misc", NULL);
	kprintf(DM_LOG "%u.%u.%u%s initialised\n", DM_VERSION_MAJOR,
		DM_VERSION_MINOR, DM_VERSION_PATCHLEVEL, DM_VERSION_EXTRA);
	return 0;
}
