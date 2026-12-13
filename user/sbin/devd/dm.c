// devd: mapped devices (dm-N) -- LVM's logical volumes and the like.
//
// A mapped device is a disk of its own in /sys/block, without partitions;
// /sys/block/dm-N/dm/name and dm/uuid say what it is, slaves/ which block
// devices it is made of.  LVM names its devices "<vg>-<lv>[-<layer>]" with
// every '-' inside a part doubled, and gives them a uuid that starts with
// "LVM-"; the parts of a logical volume that are not volumes themselves
// (a layer, a RAID or mirror image, a pool's data, a pvmove) are told by
// their layer and by names LVM keeps for itself.
//
// Copyright (C) 2026 The LikeOS Project

#include <dirent.h>
#include <stdio.h>
#include <string.h>

#include "devd.h"

#define DM_DEPTH_MAX 8 /* mapped devices on mapped devices */

/* One part of the name, from `s' into `out' (at most cap - 1 bytes): up
 * to a single '-', a doubled one read as one.  A '-' at the very end is
 * part of the name.  Returns where the next part starts. */
static const char *dm_part(const char *s, char *out, size_t cap)
{
	size_t o = 0;

	while (*s) {
		if (s[0] == '-' && s[1]) {
			if (s[1] != '-')
				break;
			s++;
		}
		if (o + 1 < cap)
			out[o++] = *s;
		s++;
	}
	if (cap)
		out[o] = '\0';
	return *s ? s + 1 : s;
}

void dm_split_name(const char *name, char *vg, char *lv, char *layer,
		   size_t cap)
{
	const char *s = dm_part(name, vg, cap);

	s = dm_part(s, lv, cap);
	dm_part(s, layer, cap);
}

int dm_lv_internal(const char *lv, const char *layer)
{
	/* the parts LVM keeps for itself: no logical volume a person makes
	 * may have these in its name */
	static const char *const parts[] = {
		"_cdata", "_cmeta", "_corig", "_cpool", "_cvol", "_wcorig",
		"_mimage", "_mlog", "_rimage", "_rmeta", "_tdata", "_tmeta",
		"_vdata", "_imeta", "_iorig", "_vorigin", "_pmspare",
	};
	const char *u;

	if (layer[0])
		return 1;
	if (strncmp(lv, "pvmove", 6) == 0)
		return 1;
	u = strchr(lv, '_');
	if (!u)
		return 0;
	for (size_t i = 0; i < sizeof(parts) / sizeof(parts[0]); i++)
		if (strstr(u, parts[i]))
			return 1;
	return 0;
}

void dm_info_from(const char *name, const char *uuid, struct dm_info *out)
{
	memset(out, 0, sizeof(*out));
	strlcpy_d(out->name, name, sizeof(out->name));
	strlcpy_d(out->uuid, uuid, sizeof(out->uuid));
	out->lvm = strncmp(uuid, "LVM-", 4) == 0;
	if (!out->lvm)
		return;
	dm_split_name(name, out->vg, out->lv, out->layer, sizeof(out->vg));
	/* an LVM name without a volume group or a logical volume is not one
	 * LVM made: shown under its device-mapper name */
	if (!out->vg[0] || !out->lv[0]) {
		out->vg[0] = out->lv[0] = out->layer[0] = '\0';
		return;
	}
	out->hidden = dm_lv_internal(out->lv, out->layer);
}

/* <sysblock>/<dev>/<what> into `path'; -1 when it does not fit */
static int dm_path(char *path, size_t cap, const char *sysblock,
		   const char *dev, const char *what)
{
	int n = snprintf(path, cap, "%s/%s/%s", sysblock, dev, what);

	return n < 0 || (size_t)n >= cap ? -1 : 0;
}

int dm_read(const char *sysblock, const char *dev, struct dm_info *out)
{
	char path[DEVD_PATH_MAX], name[DEVD_DM_NAME_MAX];
	char uuid[DEVD_DM_UUID_MAX];

	memset(out, 0, sizeof(*out));
	if (!devname_ok(dev))
		return -1;
	if (dm_path(path, sizeof(path), sysblock, dev, "dm/name") < 0 ||
	    read_attr(path, name, sizeof(name)) <= 0 ||
	    !utf8_text_ok(name, strlen(name)))
		return -1;
	if (dm_path(path, sizeof(path), sysblock, dev, "dm/uuid") < 0 ||
	    read_attr(path, uuid, sizeof(uuid)) < 0 ||
	    !utf8_text_ok(uuid, strlen(uuid)))
		uuid[0] = '\0';
	dm_info_from(name, uuid, out);
	return 0;
}

static int leaf_add(char out[][DEVD_NAME_MAX], int n, int max,
		    const char *name)
{
	for (int i = 0; i < n; i++)
		if (strcmp(out[i], name) == 0)
			return n;
	if (n >= max)
		return n;
	strlcpy_d(out[n], name, DEVD_NAME_MAX);
	return n + 1;
}

static int is_mapped(const char *sysblock, const char *dev)
{
	char path[DEVD_PATH_MAX], buf[8];

	return dm_path(path, sizeof(path), sysblock, dev, "dm/name") == 0 &&
	       read_attr(path, buf, sizeof(buf)) >= 0;
}

static int leaves_of(const char *sysblock, const char *dev, int depth,
		     char out[][DEVD_NAME_MAX], int n, int max)
{
	char path[DEVD_PATH_MAX];
	DIR *dir;
	struct dirent *e;

	if (depth >= DM_DEPTH_MAX)
		return n;
	if (dm_path(path, sizeof(path), sysblock, dev, "slaves") < 0)
		return n;
	dir = opendir(path);
	if (!dir)
		return n;
	while ((e = readdir(dir))) {
		if (e->d_name[0] == '.' || !devname_ok(e->d_name) ||
		    strlen(e->d_name) >= DEVD_NAME_MAX)
			continue;
		if (is_mapped(sysblock, e->d_name))
			n = leaves_of(sysblock, e->d_name, depth + 1, out, n,
				      max);
		else
			n = leaf_add(out, n, max, e->d_name);
	}
	closedir(dir);
	return n;
}

int dm_leaves(const char *sysblock, const char *dev,
	      char out[][DEVD_NAME_MAX], int max)
{
	if (!devname_ok(dev))
		return 0;
	return leaves_of(sysblock, dev, 0, out, 0, max);
}

int dm_held(const char *sysblock, const char *disk, const char *part)
{
	char path[DEVD_PATH_MAX];
	DIR *dir;
	struct dirent *e;
	int n, held = 0;

	if (!devname_ok(disk) || (part && !devname_ok(part)))
		return 1;
	n = part ? snprintf(path, sizeof(path), "%s/%s/%s/holders", sysblock,
			    disk, part) :
		   snprintf(path, sizeof(path), "%s/%s/holders", sysblock,
			    disk);
	if (n < 0 || (size_t)n >= sizeof(path))
		return 1;
	dir = opendir(path);
	if (!dir)
		return 1;
	while (!held && (e = readdir(dir)))
		held = strcmp(e->d_name, ".") != 0 &&
		       strcmp(e->d_name, "..") != 0;
	closedir(dir);
	return held;
}

void dm_lower_disks(struct dev *d, const struct dev *t, int n,
		    char leaf[][DEVD_NAME_MAX], int nleaf)
{
	d->nlower = 0;
	d->lower_more = 0;
	for (int i = 0; i < nleaf; i++) {
		const char *disk = NULL;

		for (int k = 0; k < n && !disk; k++)
			if (!t[k].dm && strcmp(t[k].name, leaf[i]) == 0)
				disk = t[k].disk;
		if (!disk)
			continue;
		{
			int dup = 0;

			for (int j = 0; j < d->nlower; j++)
				dup |= strcmp(d->lower[j], disk) == 0;
			if (!dup && d->nlower < DEVD_LOWER_MAX)
				strlcpy_d(d->lower[d->nlower++], disk,
					  DEVD_NAME_MAX);
			else if (!dup)
				d->lower_more = 1;
		}
	}
}
