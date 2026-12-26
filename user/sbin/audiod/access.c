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

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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

/* The texts are the kernel's: "<uid>\n", "<session> <uid>\n", "<session>". */
int capture_console_decide(uint32_t uid, const char *console_user,
			   const char *console_session,
			   const char *peer_session)
{
	size_t n = strspn(peer_session, "0123456789");
	char user[16], session[32];

	if (n == 0 || n > 10 ||
	    (peer_session[n] && strcmp(peer_session + n, "\n") != 0))
		return 0;
	snprintf(user, sizeof(user), "%u\n", uid);
	snprintf(session, sizeof(session), "%.*s %u\n", (int)n, peer_session,
		 uid);
	return !strcmp(console_user, user) && !strcmp(console_session, session);
}

static int slurp(const char *path, char *buf, size_t size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;

	buf[0] = '\0';
	if (fd < 0)
		return 0;
	n = read(fd, buf, size - 1);
	close(fd);
	if (n <= 0)
		return 0;
	buf[n] = '\0';
	return 1;
}

int capture_console_ok(uint32_t uid, int pid)
{
	char user[32], session[64], mine[32], path[48];

	if (pid <= 0)
		return 0;
	snprintf(path, sizeof(path), "/proc/%d/sessionid", pid);
	return slurp("/sys/kernel/console_user", user, sizeof(user)) &&
	       slurp("/sys/kernel/console_session", session, sizeof(session)) &&
	       slurp(path, mine, sizeof(mine)) &&
	       capture_console_decide(uid, user, session, mine);
}
