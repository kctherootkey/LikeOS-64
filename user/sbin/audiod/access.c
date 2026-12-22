/*
 * Who may record.
 *
 * Playing is open to every local client; the microphone is not.  Recording
 * is for root and for members of the `audio' group -- the group that also
 * owns the sound devices -- the way the devices' own permissions decide it
 * for a program that opens them directly.  Accounts the installer and
 * adduser create join `audio' by default (/etc/adduser.conf).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include "audiod.h"

int capture_access_ok(uint32_t uid, uint32_t gid, uint32_t audio_gid,
		      const gid_t *groups, int ngroups)
{
	if (uid == 0)
		return 1;
	if (audio_gid == (uint32_t)-1)
		return 0; /* no such group: only root */
	if (gid == audio_gid)
		return 1;
	for (int i = 0; i < ngroups; i++)
		if ((uint32_t)groups[i] == audio_gid)
			return 1;
	return 0;
}
