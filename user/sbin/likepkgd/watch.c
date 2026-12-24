/*
 * watch.c - notice that packages or the index changed (likepkgd)
 *
 * Whoever changed them: a job of this service, or root's likepkg command.
 * The kernel reports writes in the two directories; what has really changed
 * is then read from the files themselves.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

#include "likepkgd.h"

#define DB_DIR "/var/lib/likepkg/database"
#define INDEX_DIR "/var/lib/likepkg/cache/index"
#define EVENTS (IN_MODIFY | IN_CREATE | IN_DELETE | IN_MOVED_TO)

#define SETTLE_MS 150		/* a transaction writes more than once */
#define POLL_MS 2000		/* where the kernel does not report */

static int g_fd = -1, g_db = -1, g_index = -1;
static uint64_t g_check_at;	/* 0: nothing seen */
static uint64_t g_db_stamp, g_index_stamp;

static uint64_t mix(uint64_t h, const void *data, size_t n)
{
	const unsigned char *p = data;

	while (n--)
		h = (h ^ *p++) * 0x100000001b3ull;
	return h;
}

/* SQLite counts the transactions in the head of the database file. */
static uint64_t db_stamp(void)
{
	uint64_t h = 0xcbf29ce484222325ull;
	unsigned char count[4] = { 0 };
	char path[512];
	struct stat st;
	int fd;

	snprintf(path, sizeof(path), "%s" DB_DIR "/packages.db",
		 g_conf.root ? g_conf.root : "");
	fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
	if (fd < 0)
		return 0;
	if (!fstat(fd, &st))
		h = mix(h, &st.st_ino, sizeof(st.st_ino));
	if (pread(fd, count, 4, 24) != 4)
		memset(count, 0, sizeof(count));
	close(fd);
	return mix(h, count, sizeof(count));
}

/* An index is replaced by a new file with every refresh. */
static uint64_t index_stamp(void)
{
	uint64_t sum = 0;
	char path[512];
	struct dirent *e;
	DIR *d;

	snprintf(path, sizeof(path), "%s" INDEX_DIR,
		 g_conf.root ? g_conf.root : "");
	d = opendir(path);
	if (!d)
		return 0;
	while ((e = readdir(d))) {
		uint64_t h = 0xcbf29ce484222325ull;
		size_t n = strlen(e->d_name);
		struct stat st;

		if (n < 6 || strcmp(e->d_name + n - 6, ".index") ||
		    fstatat(dirfd(d), e->d_name, &st, AT_SYMLINK_NOFOLLOW))
			continue;
		h = mix(h, e->d_name, n);
		h = mix(h, &st.st_ino, sizeof(st.st_ino));
		h = mix(h, &st.st_size, sizeof(st.st_size));
		h = mix(h, &st.st_mtim.tv_sec, sizeof(st.st_mtim.tv_sec));
		h = mix(h, &st.st_mtim.tv_nsec, sizeof(st.st_mtim.tv_nsec));
		sum += h;	/* in any order */
	}
	closedir(d);
	return sum;
}

static int add(const char *dir)
{
	char path[512];

	snprintf(path, sizeof(path), "%s%s", g_conf.root ? g_conf.root : "",
		 dir);
	return inotify_add_watch(g_fd, path, EVENTS);
}

void watch_open(void)
{
	static int begun;

	if (!begun) {
		begun = 1;
		g_db_stamp = db_stamp();
		g_index_stamp = index_stamp();
		g_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
		if (g_fd < 0)
			log_msg(LOG_WARN, "changes are not reported (%s); "
				"looking for them", strerror(errno));
	}
	if (g_fd < 0 || (g_db >= 0 && g_index >= 0))
		return;
	/* The engine makes the directories when it is first used. */
	if (g_db < 0)
		g_db = add(DB_DIR);
	if (g_index < 0)
		g_index = add(INDEX_DIR);
	if (g_db >= 0 || g_index >= 0)
		g_check_at = now_ms() + SETTLE_MS;
}

int watch_fd(void)
{
	return g_fd;
}

void watch_read(void)
{
	char buf[4096]
		__attribute__((aligned(__alignof__(struct inotify_event))));
	ssize_t n;

	while ((n = read(g_fd, buf, sizeof(buf))) > 0) {
		for (ssize_t at = 0; at < n;) {
			struct inotify_event *e = (void *)(buf + at);

			/* The directory was removed: watch the next one. */
			if (e->mask & IN_IGNORED) {
				if (e->wd == g_db)
					g_db = -1;
				if (e->wd == g_index)
					g_index = -1;
			}
			at += (ssize_t)(sizeof(*e) + e->len);
		}
		if (!g_check_at)
			g_check_at = now_ms() + SETTLE_MS;
	}
}

static int anybody(void)
{
	for (struct client *c = g_clients; c; c = c->next)
		if (c->subscribed)
			return 1;
	return 0;
}

int watch_timeout(uint64_t now)
{
	if (!g_check_at && g_fd < 0 && anybody())
		g_check_at = now + POLL_MS;
	return !g_check_at ? -1 :
	       g_check_at > now ? (int)(g_check_at - now) : 0;
}

void watch_tick(uint64_t now)
{
	uint64_t db, index;

	if (!g_check_at || now < g_check_at)
		return;
	g_check_at = 0;
	db = db_stamp();
	index = index_stamp();
	if (db != g_db_stamp || index != g_index_stamp)
		clients_event(db != g_db_stamp, index != g_index_stamp);
	g_db_stamp = db;
	g_index_stamp = index;
}
