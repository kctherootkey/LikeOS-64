// LikeOS -- Device Viewer tests: noticing that devices came or went.
//
// Copyright (C) 2026 The LikeOS Project

#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include "../src/dv-watch.h"
#include "fixture.h"

static void test_fingerprint(void)
{
	char *root = fx_new_root();
	guint64 a, b;

	fx_notebook(root);
	a = dv_watch_fingerprint(root);
	g_assert_cmpuint(a, ==, dv_watch_fingerprint(root));

	/* A USB device plugged in. */
	fx_file(root, "/sys/bus/usb/devices/1-4/interfaces",
		"0 03 01 02 usbhid\n");
	b = dv_watch_fingerprint(root);
	g_assert_cmpuint(a, !=, b);

	/* A driver claiming an interface. */
	fx_file(root, "/sys/bus/usb/devices/1-10/interfaces",
		"0 e0 01 01 btusb\n1 e0 01 01 btusb\n");
	a = dv_watch_fingerprint(root);
	g_assert_cmpuint(a, !=, b);

	/* A PCI driver bound. */
	fx_link(root, "/sys/bus/pci/devices/0000:00:16.0/driver",
		"../../drivers/mei");
	b = dv_watch_fingerprint(root);
	g_assert_cmpuint(a, !=, b);

	/* A drive removed. */
	fx_unlink(root, "/sys/block/sdb");
	a = dv_watch_fingerprint(root);
	g_assert_cmpuint(a, !=, b);

	/* What an input device reports is not who it is. */
	{
		char *path = g_strconcat(root, "/proc/bus/input/devices", NULL);
		char *text = NULL;
		GString *s;

		g_assert_true(g_file_get_contents(path, &text, NULL, NULL));
		s = g_string_new(text);
		g_string_replace(s, "B: LED=7", "B: LED=3", 0);
		g_assert_true(g_file_set_contents(path, s->str, -1, NULL));
		g_assert_cmpuint(a, ==, dv_watch_fingerprint(root));
		g_string_free(s, TRUE);
		g_free(text);
		g_free(path);
	}
	fx_remove(root);
}

static void test_event_lines(void)
{
	g_assert_true(dv_watch_is_event("EVENT ADDED name=sdb1 disk=sdb"));
	g_assert_true(dv_watch_is_event("EVENT REMOVED name=sdb"));
	g_assert_false(dv_watch_is_event("OK SUBSCRIBE"));
	g_assert_false(dv_watch_is_event("DEV name=sda"));
	g_assert_false(dv_watch_is_event("EVENTS"));
	g_assert_false(dv_watch_is_event(NULL));
}

static void on_change(gpointer data)
{
	int *n = data;

	(*n)++;
}

static gboolean give_up(gpointer data)
{
	*(gboolean *)data = TRUE;
	return G_SOURCE_REMOVE;
}

static void wait_for(int *calls, int want, int seconds)
{
	gboolean late = FALSE;
	guint t = g_timeout_add_seconds((guint)seconds, give_up, &late);

	while (*calls < want && !late)
		g_main_context_iteration(NULL, TRUE);
	if (!late)
		g_source_remove(t);
	g_assert_cmpint(*calls, >=, want);
}

/* The thread: a devd that sends an event, and a change in /sys. */
static void test_thread(void)
{
	char *root = fx_new_root();
	char *sock;
	struct sockaddr_un sa;
	int srv, cl, calls = 0;
	DvWatch *w;
	char buf[256];
	ssize_t n;

	fx_notebook(root);
	fx_dir(root, "/var/run/devd");
	sock = g_strconcat(root, "/var/run/devd/socket", NULL);
	g_assert_cmpuint(strlen(sock), <, sizeof(sa.sun_path));
	memset(&sa, 0, sizeof(sa));
	sa.sun_family = AF_UNIX;
	memcpy(sa.sun_path, sock, strlen(sock));
	srv = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	g_assert_cmpint(srv, >=, 0);
	g_assert_cmpint(bind(srv, (struct sockaddr *)&sa, sizeof(sa)), ==, 0);
	g_assert_cmpint(listen(srv, 1), ==, 0);

	w = dv_watch_start(root, on_change, &calls);
	g_assert_nonnull(w);
	cl = accept(srv, NULL, NULL);
	g_assert_cmpint(cl, >=, 0);
	n = read(cl, buf, sizeof(buf) - 1);
	g_assert_cmpint(n, >, 0);
	buf[n] = '\0';
	g_assert_true(g_str_has_prefix(buf, "HELLO 1\n"));

	/* Not an event, then an event split over two writes. */
	g_assert_cmpint(write(cl, "OK HELLO 1\n", 11), ==, 11);
	g_assert_cmpint(write(cl, "EVENT ADD", 9), ==, 9);
	g_usleep(50000);
	g_assert_cmpint(write(cl, "ED name=sdb\n", 12), ==, 12);
	wait_for(&calls, 1, 5);

	/* A USB device appears: the fingerprint notices it. */
	fx_file(root, "/sys/bus/usb/devices/1-4/interfaces",
		"0 03 01 02 usbhid\n");
	wait_for(&calls, 2, 8);

	dv_watch_stop(w);
	close(cl);
	close(srv);
	g_free(sock);
	fx_remove(root);
}

int main(int argc, char **argv)
{
	g_test_init(&argc, &argv, NULL);
	g_test_add_func("/watch/fingerprint", test_fingerprint);
	g_test_add_func("/watch/event-lines", test_event_lines);
	g_test_add_func("/watch/thread", test_thread);
	return g_test_run();
}
