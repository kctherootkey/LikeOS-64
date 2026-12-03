/*
 * netmgrd: saved networks, radio state and leases on disk (see store.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "netmgr/proto.h"
#include "psk.h"
#include "store.h"
#include "wpaparse.h"

#define FILE_MAX 4096

static int hexv(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* Hex text of exactly `vl' chars -> bytes; length or -1. */
static int unhex(const char *v, size_t vl, uint8_t *out, size_t cap)
{
	if (vl & 1 || vl / 2 > cap)
		return -1;
	for (size_t i = 0; i < vl; i += 2) {
		int h = hexv(v[i]), l = hexv(v[i + 1]);

		if (h < 0 || l < 0)
			return -1;
		out[i / 2] = (uint8_t)(h << 4 | l);
	}
	return (int)(vl / 2);
}

static int parse_num(const char *v, size_t vl, int64_t min, int64_t max,
		     int64_t *out)
{
	char b[24];

	if (vl == 0 || vl >= sizeof(b))
		return -1;
	memcpy(b, v, vl);
	b[vl] = '\0';
	return nmp_parse_i64(b, min, max, out);
}

static const char *const g_secs[] = { NMP_SEC_OPEN, NMP_SEC_OWE, NMP_SEC_WPA2,
				      NMP_SEC_WPA3, NMP_SEC_WPA2_WPA3 };

static const char *known_sec(const char *v, size_t vl)
{
	for (size_t i = 0; i < sizeof(g_secs) / sizeof(g_secs[0]); i++)
		if (strlen(g_secs[i]) == vl && !memcmp(g_secs[i], v, vl))
			return g_secs[i];
	return NULL;
}

int store_valid(const struct known_net *k)
{
	size_t pl = strlen(k->psk);

	if (k->ssid_len < 1 || k->ssid_len > 32)
		return 0;
	if (!known_sec(k->security, strlen(k->security)))
		return 0;
	if (pl != 0 && pl != 64)
		return 0;
	if (!strcmp(k->security, NMP_SEC_WPA2))
		return pl == 64;
	if (!strcmp(k->security, NMP_SEC_WPA3))
		return k->sae_len > 0;
	if (!strcmp(k->security, NMP_SEC_WPA2_WPA3))
		return pl == 64 && k->sae_len > 0;
	return 1;
}

int store_parse(const char *text, size_t len, struct known_net *k)
{
	size_t pos = 0;
	int have_ssid = 0;
	int64_t v;

	memset(k, 0, sizeof(*k));
	k->autoconnect = 1;
	if (len > FILE_MAX)
		return -1;
	while (pos < len) {
		size_t e = pos, eq;
		const char *l = text + pos;
		size_t ll;

		while (e < len && text[e] != '\n')
			e++;
		ll = e - pos;
		pos = e + 1;
		if (!ll || l[0] == '#')
			continue;
		for (eq = 0; eq < ll && l[eq] != '='; eq++)
			;
		if (eq == ll)
			goto bad;
		{
			const char *key = l, *val = l + eq + 1;
			size_t kl = eq, vl = ll - eq - 1;

#define KEY(s) (kl == sizeof(s) - 1 && !memcmp(key, s, kl))
			if (KEY("version")) {
				if (parse_num(val, vl, 1, 1, &v) < 0)
					goto bad;
			} else if (KEY("ssid")) {
				k->ssid_len = unhex(val, vl, k->ssid, 32);
				if (k->ssid_len < 1)
					goto bad;
				have_ssid = 1;
			} else if (KEY("security")) {
				const char *s = known_sec(val, vl);

				if (!s)
					goto bad;
				strcpy(k->security, s);
			} else if (KEY("psk")) {
				if (vl != 64)
					goto bad;
				for (size_t i = 0; i < 64; i++)
					if (hexv(val[i]) < 0)
						goto bad;
				memcpy(k->psk, val, 64);
				k->psk[64] = '\0';
			} else if (KEY("sae")) {
				k->sae_len = unhex(val, vl, k->sae,
						   STORE_SAE_MAX);
				if (k->sae_len < 1)
					goto bad;
			} else if (KEY("autoconnect")) {
				if (parse_num(val, vl, 0, 1, &v) < 0)
					goto bad;
				k->autoconnect = (int)v;
			} else if (KEY("priority")) {
				if (parse_num(val, vl, -1000, 1000, &v) < 0)
					goto bad;
				k->priority = (int)v;
			} else if (KEY("hidden")) {
				if (parse_num(val, vl, 0, 1, &v) < 0)
					goto bad;
				k->hidden = (int)v;
			} else if (KEY("last")) {
				if (parse_num(val, vl, 0, INT64_MAX, &v) < 0)
					goto bad;
				k->last_connected = v;
			}
			/* unknown keys: a newer version's, ignored */
#undef KEY
		}
	}
	if (!have_ssid || !store_valid(k))
		goto bad;
	return 0;
bad:
	psk_wipe(k, sizeof(*k));
	return -1;
}

long store_format(const struct known_net *k, char *buf, size_t cap)
{
	char ssid[65], sae[2 * STORE_SAE_MAX + 1];
	int n;

	if (!store_valid(k))
		return -1;
	wpa_hex(k->ssid, (size_t)k->ssid_len, ssid);
	wpa_hex(k->sae, (size_t)k->sae_len, sae);
	n = snprintf(buf, cap,
		     "# Saved Wi-Fi network (written by netmgrd)\n"
		     "version=1\nssid=%s\nsecurity=%s\n%s%s%s%s%s%s"
		     "autoconnect=%d\npriority=%d\nhidden=%d\nlast=%lld\n",
		     ssid, k->security, k->psk[0] ? "psk=" : "", k->psk,
		     k->psk[0] ? "\n" : "", k->sae_len ? "sae=" : "",
		     k->sae_len ? sae : "", k->sae_len ? "\n" : "",
		     k->autoconnect ? 1 : 0, k->priority, k->hidden ? 1 : 0,
		     (long long)k->last_connected);
	psk_wipe(sae, sizeof(sae));
	if (n < 0 || (size_t)n >= cap)
		return -1;
	return n;
}

void store_name(const uint8_t *ssid, int len, char *out, size_t cap)
{
	char h[65];

	if (len < 0)
		len = 0;
	if (len > 32)
		len = 32;
	wpa_hex(ssid, (size_t)len, h);
	snprintf(out, cap, "%s.conf", h);
}

void store_free(struct known_net *k)
{
	if (!k)
		return;
	psk_wipe(k, sizeof(*k));
	free(k);
}

void store_free_all(struct known_net *l)
{
	while (l) {
		struct known_net *n = l->next;

		store_free(l);
		l = n;
	}
}

/* ---- files ------------------------------------------------------------------- */

int ensure_dir(const char *path, mode_t mode)
{
	char p[256];
	size_t n = strlen(path);
	struct stat st;

	if (n == 0 || n >= sizeof(p))
		return -ENAMETOOLONG;
	memcpy(p, path, n + 1);
	for (size_t i = 1; i < n; i++) {
		if (p[i] != '/')
			continue;
		p[i] = '\0';
		if (mkdir(p, 0755) < 0 && errno != EEXIST)
			return -errno;
		p[i] = '/';
	}
	if (mkdir(p, mode) < 0 && errno != EEXIST)
		return -errno;
	if (lstat(p, &st) < 0)
		return -errno;
	if (!S_ISDIR(st.st_mode))
		return -ENOTDIR;
	if (st.st_uid != (uid_t)geteuid())
		return -EPERM;
	if ((st.st_mode & 07777) != mode && chmod(p, mode) < 0)
		return -errno;
	return 0;
}

static int write_all(int fd, const void *data, size_t len)
{
	const char *p = data;

	while (len) {
		ssize_t w = write(fd, p, len);

		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -errno;
		}
		p += w;
		len -= (size_t)w;
	}
	return 0;
}

int file_write_atomic(const char *dir, const char *name, const void *data,
		      size_t len, mode_t mode)
{
	static unsigned g_seq;
	char path[512], tmp[512];
	int fd, e, dfd;

	if (strchr(name, '/') || name[0] == '.')
		return -EINVAL;
	if (snprintf(path, sizeof(path), "%s/%s", dir, name) >=
		    (int)sizeof(path) ||
	    snprintf(tmp, sizeof(tmp), "%s/.%s.%d.%u.tmp", dir, name,
		     (int)getpid(), ++g_seq) >= (int)sizeof(tmp))
		return -ENAMETOOLONG;
	(void)unlink(tmp); /* a leftover of a crashed earlier run */
	fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
		  mode);
	if (fd < 0)
		return -errno;
	e = fchmod(fd, mode) < 0 ? -errno : 0;
	if (!e)
		e = write_all(fd, data, len);
	if (!e && fsync(fd) < 0)
		e = -errno;
	if (close(fd) < 0 && !e)
		e = -errno;
	if (!e && rename(tmp, path) < 0)
		e = -errno;
	if (e) {
		unlink(tmp);
		return e;
	}
	dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dfd >= 0) {
		(void)fsync(dfd);
		close(dfd);
	}
	return 0;
}

/* Read a whole small file (no symlinks, regular, <= cap - 1). */
static long read_small(const char *path, char *buf, size_t cap,
		       mode_t *mode, uid_t *uid)
{
	struct stat st;
	size_t got = 0;
	int fd;

	fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
	if (fd < 0)
		return -errno;
	if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) ||
	    (size_t)st.st_size >= cap) {
		close(fd);
		return -EINVAL;
	}
	if (mode)
		*mode = st.st_mode;
	if (uid)
		*uid = st.st_uid;
	while (got + 1 < cap) {
		ssize_t n = read(fd, buf + got, cap - 1 - got);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			break;
		got += (size_t)n;
	}
	close(fd);
	buf[got] = '\0';
	return (long)got;
}

int store_load_all(const char *dir, struct known_net **list)
{
	DIR *d = opendir(dir);
	struct dirent *de;
	struct known_net *head = NULL;
	char buf[FILE_MAX + 1];
	int count = 0;

	*list = NULL;
	if (!d)
		return -errno;
	while ((de = readdir(d)) != NULL) {
		char path[512];
		size_t nl = strlen(de->d_name);
		struct known_net *k;
		mode_t mode = 0;
		uid_t uid = 0;
		long n;

		if (de->d_name[0] == '.' || nl < 6 || nl > 69 ||
		    strcmp(de->d_name + nl - 5, ".conf"))
			continue;
		snprintf(path, sizeof(path), "%s/%s", dir, de->d_name);
		n = read_small(path, buf, sizeof(buf), &mode, &uid);
		if (n < 0)
			continue;
		k = calloc(1, sizeof(*k));
		if (!k)
			break;
		if (store_parse(buf, (size_t)n, k) < 0 || count >= 256) {
			free(k);
			psk_wipe(buf, sizeof(buf));
			continue;
		}
		psk_wipe(buf, sizeof(buf));
		/* a file another program made readable: fix it */
		if (uid != (uid_t)geteuid() || (mode & 077))
			(void)chmod(path, 0600);
		{
			/* the file name must be the SSID's: else a second
			 * file for the same network could exist */
			char want[80];

			store_name(k->ssid, k->ssid_len, want, sizeof(want));
			if (strcmp(want, de->d_name)) {
				store_free(k);
				continue;
			}
		}
		k->next = head;
		head = k;
		count++;
	}
	closedir(d);
	*list = head;
	return count;
}

int store_save(const char *dir, const struct known_net *k)
{
	char buf[FILE_MAX], name[80];
	long n = store_format(k, buf, sizeof(buf));
	int r;

	if (n < 0)
		return -EINVAL;
	store_name(k->ssid, k->ssid_len, name, sizeof(name));
	r = file_write_atomic(dir, name, buf, (size_t)n, 0600);
	psk_wipe(buf, sizeof(buf));
	return r;
}

int store_remove(const char *dir, const uint8_t *ssid, int len)
{
	char name[80], path[512];

	store_name(ssid, len, name, sizeof(name));
	snprintf(path, sizeof(path), "%s/%s", dir, name);
	if (unlink(path) < 0 && errno != ENOENT)
		return -errno;
	return 0;
}

int state_load(const char *path, struct radio_state *st)
{
	char buf[256];
	long n;

	st->wifi_enabled = 1;
	st->airplane = 0;
	n = read_small(path, buf, sizeof(buf), NULL, NULL);
	if (n < 0)
		return (int)n;
	for (char *l = buf; l && *l;) {
		char *e = strchr(l, '\n');

		if (e)
			*e = '\0';
		if (!strcmp(l, "wifi=0"))
			st->wifi_enabled = 0;
		else if (!strcmp(l, "wifi=1"))
			st->wifi_enabled = 1;
		else if (!strcmp(l, "airplane=1"))
			st->airplane = 1;
		else if (!strcmp(l, "airplane=0"))
			st->airplane = 0;
		l = e ? e + 1 : NULL;
	}
	return 0;
}

int state_save(const char *dir, const char *name, const struct radio_state *st)
{
	char buf[64];
	int n = snprintf(buf, sizeof(buf), "wifi=%d\nairplane=%d\n",
			 st->wifi_enabled ? 1 : 0, st->airplane ? 1 : 0);

	return file_write_atomic(dir, name, buf, (size_t)n, 0600);
}

int lease_save(const char *dir, const char *name, uint32_t addr,
	       int64_t expires_wall)
{
	char buf[96];
	int n = snprintf(buf, sizeof(buf), "addr=%u.%u.%u.%u\nexpires=%lld\n",
			 addr >> 24, (addr >> 16) & 255, (addr >> 8) & 255,
			 addr & 255, (long long)expires_wall);

	return file_write_atomic(dir, name, buf, (size_t)n, 0600);
}

int lease_load(const char *dir, const char *name, int64_t now_wall,
	       uint32_t *addr)
{
	char path[512], buf[256];
	unsigned a, b, c, d;
	long long exp = 0;
	long n;
	char *p;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	n = read_small(path, buf, sizeof(buf), NULL, NULL);
	if (n < 0)
		return -1;
	if (sscanf(buf, "addr=%u.%u.%u.%u", &a, &b, &c, &d) != 4 || a > 255 ||
	    b > 255 || c > 255 || d > 255 || a == 0)
		return -1;
	p = strstr(buf, "\nexpires=");
	if (!p || sscanf(p + 9, "%lld", &exp) != 1)
		return -1;
	if (exp <= now_wall)
		return -1;
	*addr = a << 24 | b << 16 | c << 8 | d;
	return 0;
}
