// LikeOS -- Device Viewer: noticing that devices came or went (dv-watch.h).
//
// Copyright (C) 2026 The LikeOS Project

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "dv-watch.h"

#define DEVD_SOCKET "/var/run/devd/socket"
#define FINGERPRINT_MS 2000
#define RECONNECT_MS 5000

struct DvWatch {
	gint ref;
	gint stopped;
	char *sysroot;
	DvWatchFunc func;
	gpointer data;
	GMainContext *ctx;
	GThread *thread;
	int wake[2];		/* the main thread writes to stop the thread */
	gint pending;		/* a call to func is queued */
};

/* ---- the fingerprint ------------------------------------------------------ */

static guint64 mix(guint64 h, const char *s, gsize n)
{
	for (gsize i = 0; i < n; i++) {
		h ^= (guchar)s[i];
		h *= 0x100000001b3ULL;
	}
	h ^= 0xff;
	return h * 0x100000001b3ULL;
}

static guint64 mix_str(guint64 h, const char *s)
{
	return s ? mix(h, s, strlen(s)) : mix(h, "", 0);
}

static guint64 mix_file(guint64 h, const char *path, gboolean ids_only)
{
	char buf[8192];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n;
	GString *s;

	if (fd < 0)
		return mix_str(h, "-");
	s = g_string_new(NULL);
	while ((n = read(fd, buf, sizeof(buf))) > 0 || (n < 0 && errno == EINTR))
		if (n > 0)
			g_string_append_len(s, buf, n);
	close(fd);
	if (ids_only) {
		/* /proc/bus/input/devices: who is there, not what they do. */
		char **lines = g_strsplit(s->str, "\n", -1);

		for (guint i = 0; lines[i]; i++)
			if (g_str_has_prefix(lines[i], "I:") ||
			    g_str_has_prefix(lines[i], "N:") ||
			    g_str_has_prefix(lines[i], "S:"))
				h = mix_str(h, lines[i]);
		g_strfreev(lines);
	} else {
		h = mix(h, s->str, s->len);
	}
	g_string_free(s, TRUE);
	return h;
}

static gint cmp_str(gconstpointer a, gconstpointer b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* The sorted entries of a directory, each with what `extra' names in it
 * (a link's target or a file's text) when given. */
static guint64 mix_dir(guint64 h, const char *root, const char *dir,
		       const char *extra, gboolean extra_is_link)
{
	char *path = g_strconcat(root, dir, NULL);
	GDir *d = g_dir_open(path, 0, NULL);
	GPtrArray *names = g_ptr_array_new_with_free_func(g_free);
	const char *n;

	if (d) {
		while ((n = g_dir_read_name(d)))
			g_ptr_array_add(names, g_strdup(n));
		g_dir_close(d);
	}
	g_ptr_array_sort(names, cmp_str);
	h = mix_str(h, dir);
	for (guint i = 0; i < names->len; i++) {
		const char *name = g_ptr_array_index(names, i);

		h = mix_str(h, name);
		if (extra) {
			char *p = g_build_filename(path, name, extra, NULL);

			if (extra_is_link) {
				char buf[512];
				ssize_t k = readlink(p, buf, sizeof(buf) - 1);

				h = mix(h, buf, k > 0 ? (gsize)k : 0);
			} else {
				h = mix_file(h, p, FALSE);
			}
			g_free(p);
		}
	}
	g_ptr_array_unref(names);
	g_free(path);
	return h;
}

guint64 dv_watch_fingerprint(const char *sysroot)
{
	const char *r = sysroot ? sysroot : "";
	guint64 h = 0xcbf29ce484222325ULL;
	char *p;

	h = mix_dir(h, r, "/sys/bus/pci/devices", "driver", TRUE);
	h = mix_dir(h, r, "/sys/bus/usb/devices", "interfaces", FALSE);
	h = mix_dir(h, r, "/sys/block", NULL, FALSE);
	h = mix_dir(h, r, "/sys/class/net", NULL, FALSE);
	h = mix_dir(h, r, "/sys/class/sound", NULL, FALSE);
	h = mix_dir(h, r, "/sys/bus/acpi/devices", "driver", TRUE);
	p = g_strconcat(r, "/proc/bus/input/devices", NULL);
	h = mix_file(h, p, TRUE);
	g_free(p);
	return h;
}

gboolean dv_watch_is_event(const char *line)
{
	return line && g_str_has_prefix(line, "EVENT ");
}

/* ---- the thread ----------------------------------------------------------- */

static DvWatch *watch_ref(DvWatch *w)
{
	g_atomic_int_inc(&w->ref);
	return w;
}

static void watch_unref(DvWatch *w)
{
	if (!g_atomic_int_dec_and_test(&w->ref))
		return;
	if (w->wake[0] >= 0)
		close(w->wake[0]);
	if (w->wake[1] >= 0)
		close(w->wake[1]);
	g_main_context_unref(w->ctx);
	g_free(w->sysroot);
	g_free(w);
}

static gboolean deliver(gpointer data)
{
	DvWatch *w = data;

	g_atomic_int_set(&w->pending, 0);
	if (!g_atomic_int_get(&w->stopped))
		w->func(w->data);
	return G_SOURCE_REMOVE;
}

static void notify(DvWatch *w)
{
	GSource *s;

	if (!g_atomic_int_compare_and_exchange(&w->pending, 0, 1))
		return;
	s = g_idle_source_new();
	g_source_set_priority(s, G_PRIORITY_DEFAULT_IDLE);
	g_source_set_callback(s, deliver, watch_ref(w),
			      (GDestroyNotify)watch_unref);
	g_source_attach(s, w->ctx);
	g_source_unref(s);
}

static int devd_connect(const DvWatch *w)
{
	struct sockaddr_un sa;
	char *path = g_strconcat(w->sysroot, DEVD_SOCKET, NULL);
	static const char hello[] = "HELLO 1\nSUBSCRIBE\n";
	int fd;

	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	if (strlen(path) >= sizeof(sa.sun_path)) {
		g_free(path);
		return -1;
	}
	memcpy(sa.sun_path, path, strlen(path));
	g_free(path);
	fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 ||
	    send(fd, hello, sizeof(hello) - 1, MSG_NOSIGNAL) !=
		    (ssize_t)(sizeof(hello) - 1)) {
		close(fd);
		return -1;
	}
	fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
	return fd;
}

static gpointer watch_thread(gpointer data)
{
	DvWatch *w = data;
	guint64 last = dv_watch_fingerprint(w->sysroot);
	gint64 next_print = g_get_monotonic_time() + FINGERPRINT_MS * 1000;
	gint64 next_connect = 0;
	GString *in = g_string_new(NULL);
	int fd = -1;

	while (!g_atomic_int_get(&w->stopped)) {
		struct pollfd p[2];
		gint64 now = g_get_monotonic_time();
		int np = 1, timeout;

		if (fd < 0 && now >= next_connect) {
			fd = devd_connect(w);
			g_string_truncate(in, 0);
			if (fd < 0)
				next_connect = now + RECONNECT_MS * 1000;
		}
		p[0].fd = w->wake[0];
		p[0].events = POLLIN;
		p[0].revents = 0;
		if (fd >= 0) {
			p[1].fd = fd;
			p[1].events = POLLIN;
			p[1].revents = 0;
			np = 2;
		}
		timeout = (int)MAX(0, (next_print - now) / 1000);
		if (poll(p, (nfds_t)np, timeout) < 0 && errno != EINTR)
			break;
		if (p[0].revents)
			break;
		if (np == 2 && p[1].revents) {
			char buf[2048];
			ssize_t n = read(fd, buf, sizeof(buf));
			char *nl;

			if (n > 0) {
				g_string_append_len(in, buf, n);
				while ((nl = memchr(in->str, '\n', in->len))) {
					*nl = '\0';
					if (dv_watch_is_event(in->str))
						notify(w);
					g_string_erase(in, 0,
						       (gssize)(nl - in->str) + 1);
				}
				/* no line is that long: not devd */
				if (in->len > 8192) {
					close(fd);
					fd = -1;
				}
			} else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
				close(fd);
				fd = -1;
				next_connect = g_get_monotonic_time() +
					       RECONNECT_MS * 1000;
			}
		}
		if (g_get_monotonic_time() >= next_print) {
			guint64 h = dv_watch_fingerprint(w->sysroot);

			if (h != last) {
				last = h;
				notify(w);
			}
			next_print = g_get_monotonic_time() +
				     FINGERPRINT_MS * 1000;
		}
	}
	if (fd >= 0)
		close(fd);
	g_string_free(in, TRUE);
	watch_unref(w);
	return NULL;
}

DvWatch *dv_watch_start(const char *sysroot, DvWatchFunc func, gpointer data)
{
	DvWatch *w = g_new0(DvWatch, 1);

	w->ref = 1;
	w->sysroot = g_strdup(sysroot ? sysroot : "");
	w->func = func;
	w->data = data;
	w->ctx = g_main_context_ref_thread_default();
	w->wake[0] = w->wake[1] = -1;
	if (pipe(w->wake) < 0) {
		watch_unref(w);
		return NULL;
	}
	fcntl(w->wake[0], F_SETFD, FD_CLOEXEC);
	fcntl(w->wake[1], F_SETFD, FD_CLOEXEC);
	w->thread = g_thread_try_new("dv-watch", watch_thread, watch_ref(w),
				     NULL);
	if (!w->thread) {
		watch_unref(w);
		watch_unref(w);
		return NULL;
	}
	return w;
}

void dv_watch_stop(DvWatch *w)
{
	if (!w)
		return;
	g_atomic_int_set(&w->stopped, 1);
	if (write(w->wake[1], "x", 1) < 0) {
		/* the thread still sees `stopped' within two seconds */
	}
	g_thread_join(w->thread);
	watch_unref(w);
}
