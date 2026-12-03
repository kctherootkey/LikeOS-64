// LikeOS -- likeos-network-settings, the Network settings window.
//
// Everything about the machine's network connections that a user can see or
// set: Wi-Fi on or off, the network it is connected to and the connection's
// properties (security, band and channel, signal, address, gateway, DNS
// servers, the adapter's hardware address), the saved Wi-Fi networks --
// forget one, let it connect by itself or not, put it before or after the
// others -- the wired connections, and airplane mode.
//
// It is a client of netmgrd, the network manager, through libnetmgr.  Every
// call to it runs on a worker thread (a GTask) and comes back to the main
// loop, so a daemon that is slow to answer never stops the window: the
// switches show the change asked for at once and settle on the state
// netmgrd reports.  netmgrd pushes its events down a connection of their
// own, watched by the main loop; after each the state is read again.  When
// netmgrd is not running the window says so and tries again, after one
// second, then two, four ... up to sixteen.
//
// Changes need root or the user signed in at the console (netmgrd decides,
// for every request); for anyone else the window shows the state and says
// why it cannot change it.
//
// Opened from the Settings window's Network card and from the Control
// Center (taskbar.c): the Wi-Fi page's Network settings and a network's
// Properties.
//
// Copyright (C) 2026 The LikeOS Project

#include <arpa/inet.h>
#include <errno.h>
#include <glib-unix.h>
#include <gtk/gtk.h>
#include <netmgr/netmgr.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TITLE "Network settings"
#define RETRY_MIN_MS 1000
#define RETRY_MAX_MS 16000
#define REFRESH_DELAY_MS 120

/* What one refresh read. */
struct snapshot {
	int err;		/* 0, or why netmgrd could not be asked */
	int may;		/* the daemon lets this user make changes */
	struct nm_status st;
	struct nm_known *known;
	int nknown;
};

/* One change, run on a worker. */
enum op_kind { OP_RADIO, OP_AIRPLANE, OP_FORGET, OP_AUTOCONNECT, OP_ORDER };

struct op {
	enum op_kind kind;
	int on;
	struct nm_ssid ssid;
	/* OP_ORDER: the saved networks in the order wanted, first first */
	struct nm_ssid *order;
	int norder;
	char err[200];		/* filled in by the worker */
};

static struct {
	GtkWidget *win, *banner, *status;
	GtkWidget *wifi_switch, *wifi_detail, *wifi_props, *props_head;
	GtkWidget *known_box, *wired_box, *air_switch;
	gboolean updating;	/* the code, not the user, is setting widgets */
	struct snapshot *snap;	/* the last one read */
	char *sig_props, *sig_known, *sig_wired; /* what the boxes show */
	gboolean refreshing, refresh_again;
	guint refresh_timer;
	nm_client *ev;		/* the event connection, or NULL */
	guint ev_watch, retry_timer;
	int retry_ms;
	gboolean opening_events;
	int pending_ops;
} S = { .retry_ms = RETRY_MIN_MS };

static void add_class(GtkWidget *w, const char *cls)
{
	gtk_style_context_add_class(gtk_widget_get_style_context(w), cls);
}

static GtkWidget *label_new(const char *text, const char *cls)
{
	GtkWidget *l = gtk_label_new(text);

	gtk_label_set_xalign(GTK_LABEL(l), 0);
	if (cls)
		add_class(l, cls);
	return l;
}

static void snapshot_free(struct snapshot *s)
{
	if (!s)
		return;
	nm_status_free(&s->st);
	nm_free(s->known);
	g_free(s);
}

static void set_status(const char *text, gboolean error)
{
	GtkStyleContext *c = gtk_widget_get_style_context(S.status);

	gtk_label_set_text(GTK_LABEL(S.status), text ? text : "");
	if (error)
		gtk_style_context_add_class(c, "st-status-error");
	else
		gtk_style_context_remove_class(c, "st-status-error");
}

/* ---- words for values ---- */

static void ssid_text(const struct nm_ssid *s, char *buf, size_t cap)
{
	nm_ssid_display(s, buf, cap);
}

static const char *sec_label(const char *s)
{
	if (!s[0] || !strcmp(s, "open"))
		return "Open";
	if (!strcmp(s, "owe"))
		return "Open, encrypted (OWE)";
	if (!strcmp(s, "wpa2"))
		return "WPA2 Personal";
	if (!strcmp(s, "wpa3"))
		return "WPA3 Personal";
	if (!strcmp(s, "wpa2-wpa3"))
		return "WPA2/WPA3 Personal";
	if (!strcmp(s, "wep"))
		return "WEP";
	if (!strcmp(s, "enterprise"))
		return "Enterprise (802.1X)";
	return s;
}

static char *addr_text(uint32_t a)
{
	char buf[INET_ADDRSTRLEN];
	struct in_addr in = { .s_addr = a };

	if (!a)
		return g_strdup("\xe2\x80\x94");
	inet_ntop(AF_INET, &in, buf, sizeof(buf));
	return g_strdup(buf);
}

static char *dns_text(const struct nm_iface *f)
{
	GString *s = g_string_new(NULL);

	for (int i = 0; i < f->ndns && i < NM_DNS_MAX; i++) {
		char *a = addr_text(f->dns[i]);

		if (i)
			g_string_append(s, ", ");
		g_string_append(s, a);
		g_free(a);
	}
	if (!s->len)
		g_string_append(s, "\xe2\x80\x94");
	return g_string_free(s, FALSE);
}

static char *mac_text(const uint8_t m[6])
{
	return g_strdup_printf("%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2],
			       m[3], m[4], m[5]);
}

/* The band and channel of a frequency in MHz. */
static char *band_text(int f)
{
	if (f >= 2412 && f <= 2472)
		return g_strdup_printf("2.4 GHz, channel %d", (f - 2407) / 5);
	if (f == 2484)
		return g_strdup("2.4 GHz, channel 14");
	if (f >= 5150 && f <= 5895)
		return g_strdup_printf("5 GHz, channel %d", (f - 5000) / 5);
	if (f >= 5925 && f <= 7125)
		return g_strdup_printf("6 GHz, channel %d", (f - 5950) / 5);
	if (f > 0)
		return g_strdup_printf("%d MHz", f);
	return g_strdup("\xe2\x80\x94");
}

static const char *state_text(int st)
{
	switch (st) {
	case NM_STATE_CONNECTED:
		return "Connected";
	case NM_STATE_CONFIGURING:
		return "Obtaining address\xe2\x80\xa6";
	case NM_STATE_CONNECTING:
		return "Connecting\xe2\x80\xa6";
	case NM_STATE_DISCONNECTED:
		return "Not connected";
	default:
		return "Unavailable";
	}
}

static const char *err_text(int err)
{
	switch (err) {
	case -EPERM:
	case -EACCES:
		return "Only the user signed in at this computer can change "
		       "network settings.";
	case -ECONNREFUSED:
	case -ENOENT:
		return "The network service is not running.";
	case -ETIMEDOUT:
		return "The network service did not answer.";
	default:
		return nm_strerror(err);
	}
}

/* ---- reading the state (worker) ---- */

static void refresh_thread(GTask *t, gpointer src, gpointer data,
			   GCancellable *c)
{
	struct snapshot *s = g_new0(struct snapshot, 1);
	nm_client *nc = NULL;

	(void)src;
	(void)data;
	(void)c;
	s->err = nm_open(&nc);
	if (!s->err) {
		s->may = nm_may_modify(nc);
		s->err = nm_status(nc, &s->st);
		if (!s->err) {
			int n = nm_known_list(nc, &s->known);

			s->nknown = n < 0 ? 0 : n;
		}
		nm_close(nc);
	}
	g_task_return_pointer(t, s, (GDestroyNotify)snapshot_free);
}

static void show_snapshot(void);
static void refresh(void);

static void refresh_done(GObject *src, GAsyncResult *res, gpointer data)
{
	struct snapshot *s = g_task_propagate_pointer(G_TASK(res), NULL);

	(void)src;
	(void)data;
	S.refreshing = FALSE;
	if (s) {
		snapshot_free(S.snap);
		S.snap = s;
		show_snapshot();
	}
	if (S.refresh_again) {
		S.refresh_again = FALSE;
		refresh();
	}
}

static void refresh(void)
{
	GTask *t;

	if (S.refreshing) {
		S.refresh_again = TRUE;
		return;
	}
	S.refreshing = TRUE;
	t = g_task_new(NULL, NULL, refresh_done, NULL);
	g_task_run_in_thread(t, refresh_thread);
	g_object_unref(t);
}

static gboolean refresh_later_cb(gpointer data)
{
	(void)data;
	S.refresh_timer = 0;
	refresh();
	return G_SOURCE_REMOVE;
}

/* Events come in bursts: read the state once they have settled. */
static void refresh_later(void)
{
	if (!S.refresh_timer)
		S.refresh_timer = g_timeout_add(REFRESH_DELAY_MS,
						refresh_later_cb, NULL);
}

/* ---- changes (worker) ---- */

static void op_free(struct op *o)
{
	g_free(o->order);
	g_free(o);
}

static void op_thread(GTask *t, gpointer src, gpointer data, GCancellable *c)
{
	struct op *o = data;
	nm_client *nc = NULL;
	int r;

	(void)src;
	(void)c;
	r = nm_open(&nc);
	if (r == 0) {
		switch (o->kind) {
		case OP_RADIO:
			r = nm_wifi_radio(nc, o->on);
			break;
		case OP_AIRPLANE:
			r = nm_airplane(nc, o->on);
			break;
		case OP_FORGET:
			r = nm_known_forget(nc, o->ssid.bytes, o->ssid.len);
			break;
		case OP_AUTOCONNECT:
			r = nm_known_autoconnect(nc, o->ssid.bytes, o->ssid.len,
						 o->on);
			break;
		case OP_ORDER:
			/* The first gets the highest priority. */
			for (int i = 0; i < o->norder && r == 0; i++)
				r = nm_known_priority(nc, o->order[i].bytes,
						      o->order[i].len,
						      o->norder - i);
			break;
		}
		if (r < 0 && nm_last_error(nc)[0] && r != -EPERM)
			g_snprintf(o->err, sizeof(o->err), "%s.",
				   nm_last_error(nc));
		nm_close(nc);
	}
	if (r < 0 && !o->err[0])
		g_strlcpy(o->err, err_text(r), sizeof(o->err));
	g_task_return_int(t, r);
}

static void op_done(GObject *src, GAsyncResult *res, gpointer data)
{
	struct op *o = g_task_get_task_data(G_TASK(res));
	gssize r = g_task_propagate_int(G_TASK(res), NULL);

	(void)src;
	(void)data;
	S.pending_ops--;
	if (r < 0)
		set_status(o->err, TRUE);
	else
		set_status("", FALSE);
	refresh();
}

/* Run a change; it takes `o'. */
static void run_op(struct op *o)
{
	GTask *t = g_task_new(NULL, NULL, op_done, NULL);

	S.pending_ops++;
	g_task_set_task_data(t, o, (GDestroyNotify)op_free);
	g_task_run_in_thread(t, op_thread);
	g_object_unref(t);
}

/* ---- events ---- */

static void events_retry(void);

static gboolean on_event(gint fd, GIOCondition cond, gpointer data)
{
	struct nm_event ev;
	gboolean changed = FALSE;
	int r;

	(void)fd;
	(void)cond;
	(void)data;
	while ((r = nm_event_read(S.ev, &ev)) > 0)
		if (ev.type != NM_EVENT_SCAN)
			changed = TRUE;
	if (changed)
		refresh_later();
	if (r < 0) {
		/* netmgrd went away or restarted. */
		S.ev_watch = 0;
		nm_close(S.ev);
		S.ev = NULL;
		S.retry_ms = RETRY_MIN_MS;
		events_retry();
		refresh();
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void events_open_thread(GTask *t, gpointer src, gpointer data,
			       GCancellable *c)
{
	nm_client *nc = NULL;
	int r;

	(void)src;
	(void)data;
	(void)c;
	r = nm_open_events(&nc);
	if (r < 0)
		g_task_return_new_error(t, G_IO_ERROR, G_IO_ERROR_FAILED, "%d",
					r);
	else
		g_task_return_pointer(t, nc, (GDestroyNotify)nm_close);
}

static void events_open(void);

static gboolean events_retry_cb(gpointer data)
{
	(void)data;
	S.retry_timer = 0;
	events_open();
	return G_SOURCE_REMOVE;
}

static void events_retry(void)
{
	if (S.retry_timer)
		return;
	S.retry_timer = g_timeout_add(S.retry_ms, events_retry_cb, NULL);
	S.retry_ms = MIN(S.retry_ms * 2, RETRY_MAX_MS);
}

static void events_opened(GObject *src, GAsyncResult *res, gpointer data)
{
	nm_client *nc = g_task_propagate_pointer(G_TASK(res), NULL);

	(void)src;
	(void)data;
	S.opening_events = FALSE;
	if (!nc) {
		events_retry();
		return;
	}
	S.ev = nc;
	S.retry_ms = RETRY_MIN_MS;
	S.ev_watch = g_unix_fd_add(nm_event_fd(nc),
				   G_IO_IN | G_IO_HUP | G_IO_ERR, on_event,
				   NULL);
	/* Anything that changed while there was no event connection. */
	refresh();
}

static void events_open(void)
{
	GTask *t;

	if (S.ev || S.opening_events)
		return;
	S.opening_events = TRUE;
	t = g_task_new(NULL, NULL, events_opened, NULL);
	g_task_run_in_thread(t, events_open_thread);
	g_object_unref(t);
}

/* ---- the user's changes ---- */

static gboolean on_wifi_state_set(GtkSwitch *sw, gboolean on, gpointer data)
{
	struct op *o;

	(void)data;
	if (S.updating)
		return FALSE;
	o = g_new0(struct op, 1);
	o->kind = OP_RADIO;
	o->on = on;
	run_op(o);
	(void)sw;
	return TRUE; /* the state follows when netmgrd reports it */
}

static gboolean on_air_state_set(GtkSwitch *sw, gboolean on, gpointer data)
{
	struct op *o;

	(void)data;
	if (S.updating)
		return FALSE;
	o = g_new0(struct op, 1);
	o->kind = OP_AIRPLANE;
	o->on = on;
	run_op(o);
	(void)sw;
	return TRUE;
}

static gboolean on_auto_state_set(GtkSwitch *sw, gboolean on, gpointer data)
{
	int i = GPOINTER_TO_INT(data);
	struct op *o;

	(void)sw;
	if (S.updating || !S.snap || i >= S.snap->nknown)
		return FALSE;
	o = g_new0(struct op, 1);
	o->kind = OP_AUTOCONNECT;
	o->on = on;
	o->ssid = S.snap->known[i].ssid;
	run_op(o);
	return TRUE;
}

static void on_forget(GtkButton *b, gpointer data)
{
	int i = GPOINTER_TO_INT(data);
	char name[NM_SSID_MAX * 4 + 1];
	GtkWidget *d;
	struct nm_ssid ssid;
	int resp;

	(void)b;
	if (!S.snap || i >= S.snap->nknown)
		return;
	ssid = S.snap->known[i].ssid;
	ssid_text(&ssid, name, sizeof(name));
	d = gtk_message_dialog_new(GTK_WINDOW(S.win), GTK_DIALOG_MODAL,
				   GTK_MESSAGE_QUESTION, GTK_BUTTONS_NONE,
				   "Forget \xe2\x80\x9c%s\xe2\x80\x9d?", name);
	gtk_message_dialog_format_secondary_text(
		GTK_MESSAGE_DIALOG(d),
		"Its saved password is deleted, and this computer no longer "
		"connects to it by itself.");
	gtk_dialog_add_buttons(GTK_DIALOG(d), "_Cancel", GTK_RESPONSE_CANCEL,
			       "_Forget", GTK_RESPONSE_ACCEPT, NULL);
	gtk_window_set_title(GTK_WINDOW(d), TITLE);
	resp = gtk_dialog_run(GTK_DIALOG(d));
	gtk_widget_destroy(d);
	if (resp != GTK_RESPONSE_ACCEPT)
		return;

	struct op *o = g_new0(struct op, 1);

	o->kind = OP_FORGET;
	o->ssid = ssid;
	run_op(o);
}

/* Up (-1) or down (+1) in the list of saved networks. */
static void on_move(GtkButton *b, gpointer data)
{
	int i = GPOINTER_TO_INT(data);
	int dir = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(b), "dir"));
	int j = i + dir;
	struct op *o;

	if (!S.snap || i < 0 || j < 0 || i >= S.snap->nknown ||
	    j >= S.snap->nknown)
		return;
	o = g_new0(struct op, 1);
	o->kind = OP_ORDER;
	o->norder = S.snap->nknown;
	o->order = g_new(struct nm_ssid, o->norder);
	for (int k = 0; k < o->norder; k++)
		o->order[k] = S.snap->known[k].ssid;
	o->order[i] = S.snap->known[j].ssid;
	o->order[j] = S.snap->known[i].ssid;
	run_op(o);
}

/* ---- showing the state ---- */

static void box_clear(GtkWidget *box)
{
	GList *kids = gtk_container_get_children(GTK_CONTAINER(box));

	for (GList *l = kids; l; l = l->next)
		gtk_widget_destroy(l->data);
	g_list_free(kids);
}

/* Properties: one row of the card holding a grid, the names in the
 * secondary colour in the first column, the values (which can be selected
 * and copied) in the second.  `kv' is name, value, name, value ... */
static void prop_grid(GtkWidget *box, GPtrArray *kv)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
	GtkWidget *grid = gtk_grid_new();

	add_class(row, "st-row");
	gtk_grid_set_row_spacing(GTK_GRID(grid), 6);
	gtk_grid_set_column_spacing(GTK_GRID(grid), 24);
	for (guint i = 0; i + 1 < kv->len; i += 2) {
		GtkWidget *v = label_new(kv->pdata[i + 1], "st-row-title");

		gtk_grid_attach(GTK_GRID(grid),
				label_new(kv->pdata[i], "st-row-detail"), 0,
				(int)i / 2, 1, 1);
		gtk_label_set_selectable(GTK_LABEL(v), TRUE);
		gtk_label_set_ellipsize(GTK_LABEL(v), PANGO_ELLIPSIZE_END);
		gtk_widget_set_hexpand(v, TRUE);
		gtk_widget_set_can_focus(v, FALSE);
		gtk_grid_attach(GTK_GRID(grid), v, 1, (int)i / 2, 1, 1);
	}
	gtk_box_pack_start(GTK_BOX(row), grid, TRUE, TRUE, 0);
	gtk_container_add(GTK_CONTAINER(box), row);
}

static const struct nm_iface *wifi_iface(const struct snapshot *s)
{
	const struct nm_iface *best = NULL;

	for (size_t i = 0; i < s->st.n_ifaces; i++) {
		const struct nm_iface *f = &s->st.ifaces[i];

		if (f->kind == NM_KIND_WIFI && (!best || f->state > best->state))
			best = f;
	}
	return best;
}

/* The connection's properties: one string that says what the rows show,
 * so they are only rebuilt when something in them changed (and a focus or
 * a selection in them survives the refreshes that change nothing). */
static void show_wifi_props(const struct snapshot *s)
{
	const struct nm_iface *f = wifi_iface(s);
	GPtrArray *rows = g_ptr_array_new_with_free_func(g_free);
	char *sig;

	if (f && f->state >= NM_STATE_CONNECTING && f->ssid.len) {
		char name[NM_SSID_MAX * 4 + 1];

		ssid_text(&f->ssid, name, sizeof(name));
		g_ptr_array_add(rows, g_strdup("Network"));
		g_ptr_array_add(rows, g_strdup(name));
		g_ptr_array_add(rows, g_strdup("Status"));
		g_ptr_array_add(rows, g_strdup(state_text(f->state)));
		g_ptr_array_add(rows, g_strdup("Security"));
		g_ptr_array_add(rows, g_strdup(sec_label(f->security)));
		g_ptr_array_add(rows, g_strdup("Band"));
		g_ptr_array_add(rows, band_text(f->freq));
		if (f->signal < 0) {
			g_ptr_array_add(rows, g_strdup("Signal"));
			g_ptr_array_add(rows,
					g_strdup_printf("%d %% (%d dBm)",
							nm_signal_percent(f->signal),
							f->signal));
		}
		g_ptr_array_add(rows, g_strdup("IPv4 address"));
		g_ptr_array_add(rows, addr_text(f->addr));
		g_ptr_array_add(rows, g_strdup("Subnet mask"));
		g_ptr_array_add(rows, addr_text(f->netmask));
		g_ptr_array_add(rows, g_strdup("Gateway"));
		g_ptr_array_add(rows, addr_text(f->gateway));
		g_ptr_array_add(rows, g_strdup("DNS servers"));
		g_ptr_array_add(rows, dns_text(f));
	}
	if (f) {
		g_ptr_array_add(rows, g_strdup("Hardware address"));
		g_ptr_array_add(rows, mac_text(f->mac));
		g_ptr_array_add(rows, g_strdup("Adapter"));
		g_ptr_array_add(rows, g_strdup(f->name));
	}
	g_ptr_array_add(rows, NULL);
	sig = g_strjoinv("\n", (char **)rows->pdata);
	if (g_strcmp0(sig, S.sig_props) != 0) {
		GList *kids;

		box_clear(S.wifi_props);
		prop_grid(S.wifi_props, rows);
		kids = gtk_container_get_children(GTK_CONTAINER(S.wifi_props));
		for (GList *l = kids; l; l = l->next)
			gtk_widget_show_all(l->data);
		g_list_free(kids);
		/* The card and its heading only with something in it. */
		gtk_widget_set_visible(S.wifi_props, rows->len > 1);
		gtk_widget_set_visible(S.props_head, rows->len > 1);
		g_free(S.sig_props);
		S.sig_props = sig;
	} else {
		g_free(sig);
	}
	g_ptr_array_unref(rows);
}

static GtkWidget *icon_button(const char *icon, const char *tip,
			      gboolean sensitive, GCallback cb, int i)
{
	GtkWidget *b = gtk_button_new_from_icon_name(icon, GTK_ICON_SIZE_MENU);

	gtk_button_set_relief(GTK_BUTTON(b), GTK_RELIEF_NONE);
	gtk_widget_set_tooltip_text(b, tip);
	gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
	gtk_widget_set_sensitive(b, sensitive);
	add_class(b, "st-icon-button");
	g_signal_connect(b, "clicked", cb, GINT_TO_POINTER(i));
	return b;
}

static void show_known(const struct snapshot *s)
{
	GString *sig = g_string_new(NULL);

	g_string_append_printf(sig, "%d %d %d\n", s->err, s->may, s->nknown);
	for (int i = 0; i < s->nknown; i++) {
		char name[NM_SSID_MAX * 4 + 1];

		ssid_text(&s->known[i].ssid, name, sizeof(name));
		g_string_append_printf(sig, "%s %s %d %d %lld\n", name,
				       s->known[i].security,
				       s->known[i].autoconnect,
				       s->known[i].hidden,
				       (long long)s->known[i].last_connected);
	}
	if (g_strcmp0(sig->str, S.sig_known) == 0) {
		g_string_free(sig, TRUE);
		return;
	}
	g_free(S.sig_known);
	S.sig_known = g_string_free(sig, FALSE);

	box_clear(S.known_box);
	if (s->nknown == 0) {
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);

		add_class(row, "st-row");
		gtk_box_pack_start(GTK_BOX(row),
				   label_new(s->err ?
						     "The saved networks cannot "
						     "be read while the network "
						     "service is not running." :
						     "No saved networks. A network "
						     "is saved once a connection "
						     "to it works.",
					     "st-row-detail"),
				   TRUE, TRUE, 0);
		gtk_container_add(GTK_CONTAINER(S.known_box), row);
	}
	S.updating = TRUE;
	for (int i = 0; i < s->nknown; i++) {
		const struct nm_known *k = &s->known[i];
		char name[NM_SSID_MAX * 4 + 1], when[64] = "";
		GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
		GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
		GtkWidget *sw = gtk_switch_new();
		GtkWidget *up, *down, *detail;
		char *d;

		ssid_text(&k->ssid, name, sizeof(name));
		if (k->last_connected > 0) {
			time_t t = (time_t)k->last_connected;
			struct tm tm;

			if (localtime_r(&t, &tm))
				strftime(when, sizeof(when), "%d %b %Y", &tm);
		}
		d = g_strdup_printf("%s%s%s%s", sec_label(k->security),
				    k->hidden ? " \xc2\xb7 Hidden" : "",
				    when[0] ? " \xc2\xb7 Last connected " : "",
				    when);
		add_class(row, "st-row");
		gtk_box_pack_start(GTK_BOX(col), label_new(name, "st-row-title"),
				   FALSE, FALSE, 0);
		detail = label_new(d, "st-row-detail");
		gtk_label_set_ellipsize(GTK_LABEL(detail), PANGO_ELLIPSIZE_END);
		gtk_box_pack_start(GTK_BOX(col), detail, FALSE, FALSE, 0);
		g_free(d);
		gtk_widget_set_valign(col, GTK_ALIGN_CENTER);
		gtk_box_pack_start(GTK_BOX(row), col, TRUE, TRUE, 0);

		gtk_box_pack_end(GTK_BOX(row),
				 icon_button("edit-delete-symbolic", "Forget",
					     s->may, G_CALLBACK(on_forget), i),
				 FALSE, FALSE, 0);
		down = icon_button("go-down-symbolic",
				   "Try after the next one", s->may &&
				   i + 1 < s->nknown, G_CALLBACK(on_move), i);
		g_object_set_data(G_OBJECT(down), "dir", GINT_TO_POINTER(1));
		up = icon_button("go-up-symbolic", "Try before the one above",
				 s->may && i > 0, G_CALLBACK(on_move), i);
		g_object_set_data(G_OBJECT(up), "dir", GINT_TO_POINTER(-1));
		gtk_box_pack_end(GTK_BOX(row), down, FALSE, FALSE, 0);
		gtk_box_pack_end(GTK_BOX(row), up, FALSE, FALSE, 0);

		gtk_switch_set_active(GTK_SWITCH(sw), k->autoconnect);
		gtk_switch_set_state(GTK_SWITCH(sw), k->autoconnect);
		gtk_widget_set_valign(sw, GTK_ALIGN_CENTER);
		gtk_widget_set_sensitive(sw, s->may);
		gtk_widget_set_tooltip_text(sw, "Connect automatically");
		g_signal_connect(sw, "state-set", G_CALLBACK(on_auto_state_set),
				 GINT_TO_POINTER(i));
		gtk_box_pack_end(GTK_BOX(row), sw, FALSE, FALSE, 0);
		gtk_container_add(GTK_CONTAINER(S.known_box), row);
	}
	S.updating = FALSE;
	gtk_widget_show_all(S.known_box);
}

static void show_wired(const struct snapshot *s)
{
	GString *sig = g_string_new(NULL);
	GPtrArray *rows = g_ptr_array_new_with_free_func(g_free);

	for (size_t i = 0; i < s->st.n_ifaces; i++) {
		const struct nm_iface *f = &s->st.ifaces[i];

		if (f->kind != NM_KIND_WIRED)
			continue;
		g_ptr_array_add(rows, g_strdup("Status"));
		g_ptr_array_add(rows,
				g_strdup(f->state == NM_STATE_DISCONNECTED &&
							 !f->carrier ?
						 "Cable unplugged" :
						 state_text(f->state)));
		g_ptr_array_add(rows, g_strdup("Adapter"));
		g_ptr_array_add(rows, g_strdup(f->name));
		g_ptr_array_add(rows, g_strdup("IPv4 address"));
		g_ptr_array_add(rows, addr_text(f->addr));
		g_ptr_array_add(rows, g_strdup("Gateway"));
		g_ptr_array_add(rows, addr_text(f->gateway));
		g_ptr_array_add(rows, g_strdup("DNS servers"));
		g_ptr_array_add(rows, dns_text(f));
		g_ptr_array_add(rows, g_strdup("Hardware address"));
		g_ptr_array_add(rows, mac_text(f->mac));
	}
	for (guint i = 0; i < rows->len; i++) {
		g_string_append(sig, rows->pdata[i]);
		g_string_append_c(sig, '\n');
	}
	if (g_strcmp0(sig->str, S.sig_wired) != 0) {
		box_clear(S.wired_box);
		if (rows->len == 0) {
			GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL,
						     0);

			add_class(row, "st-row");
			gtk_box_pack_start(GTK_BOX(row),
					   label_new("No wired network adapter.",
						     "st-row-detail"),
					   TRUE, TRUE, 0);
			gtk_container_add(GTK_CONTAINER(S.wired_box), row);
		}
		if (rows->len)
			prop_grid(S.wired_box, rows);
		gtk_widget_show_all(S.wired_box);
		g_free(S.sig_wired);
		S.sig_wired = g_string_free(sig, FALSE);
	} else {
		g_string_free(sig, TRUE);
	}
	g_ptr_array_unref(rows);
}

static void show_snapshot(void)
{
	const struct snapshot *s = S.snap;
	gboolean ok = s && s->err == 0;
	gboolean wifi = ok && s->st.wifi_present;
	const struct nm_iface *f = ok ? wifi_iface(s) : NULL;
	const char *detail;

	if (!s) {
		gtk_widget_hide(S.banner); /* the first answer is on its way */
	} else if (!ok) {
		gtk_label_set_text(GTK_LABEL(S.banner), err_text(s->err));
		gtk_widget_show(S.banner);
	} else if (!s->may) {
		gtk_label_set_text(GTK_LABEL(S.banner),
				   "Only the user signed in at this computer "
				   "(or root) can change these settings.");
		gtk_widget_show(S.banner);
	} else {
		gtk_widget_hide(S.banner);
	}

	S.updating = TRUE;
	/* Not while a change of the user's is on its way: the switch shows
	 * what was asked for until netmgrd has answered. */
	if (S.pending_ops == 0) {
		gboolean on = wifi && s->st.radio == NM_RADIO_ON;

		gtk_switch_set_active(GTK_SWITCH(S.wifi_switch), on);
		gtk_switch_set_state(GTK_SWITCH(S.wifi_switch), on);
		gtk_switch_set_active(GTK_SWITCH(S.air_switch),
				      ok && s->st.airplane);
		gtk_switch_set_state(GTK_SWITCH(S.air_switch),
				     ok && s->st.airplane);
	}
	S.updating = FALSE;
	gtk_widget_set_sensitive(S.wifi_switch, wifi && s->may &&
				 s->st.radio != NM_RADIO_HARD_BLOCKED);
	gtk_widget_set_sensitive(S.air_switch, ok && s->may);

	if (!s)
		detail = "\xe2\x80\xa6";
	else if (!ok)
		detail = "Unavailable";
	else if (!wifi)
		detail = "No Wi-Fi adapter was found";
	else if (s->st.radio == NM_RADIO_HARD_BLOCKED)
		detail = "Switched off by a hardware switch";
	else if (s->st.radio != NM_RADIO_ON)
		detail = s->st.airplane ? "Off (airplane mode)" : "Off";
	else if (f && f->state >= NM_STATE_CONNECTING)
		detail = state_text(f->state);
	else
		detail = "Not connected";
	gtk_label_set_text(GTK_LABEL(S.wifi_detail), detail);

	if (ok) {
		show_wifi_props(s);
		show_known(s);
		show_wired(s);
	} else {
		struct snapshot empty;

		memset(&empty, 0, sizeof(empty));
		empty.err = s ? s->err : 0;
		show_wifi_props(&empty);
		show_known(&empty);
		show_wired(&empty);
	}
}

/* ---- the window ---- */

static GtkWidget *section(GtkWidget *page, const char *title)
{
	GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);

	gtk_box_pack_start(GTK_BOX(page), label_new(title, "st-heading"),
			   FALSE, FALSE, 0);
	add_class(card, "st-card");
	gtk_box_pack_start(GTK_BOX(page), card, FALSE, FALSE, 0);
	return card;
}

/* A row with a title over a detail and a switch at its right. */
static GtkWidget *switch_row(GtkWidget *card, const char *title,
			     GtkWidget **detail, GtkWidget **sw,
			     GCallback cb)
{
	GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
	GtkWidget *col = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *t = gtk_label_new_with_mnemonic(title);

	gtk_label_set_xalign(GTK_LABEL(t), 0);
	add_class(t, "st-row-title");

	add_class(row, "st-row");
	gtk_box_pack_start(GTK_BOX(col), t, FALSE, FALSE, 0);
	*detail = label_new("", "st-row-detail");
	gtk_box_pack_start(GTK_BOX(col), *detail, FALSE, FALSE, 0);
	gtk_widget_set_valign(col, GTK_ALIGN_CENTER);
	gtk_box_pack_start(GTK_BOX(row), col, TRUE, TRUE, 0);
	*sw = gtk_switch_new();
	gtk_widget_set_valign(*sw, GTK_ALIGN_CENTER);
	gtk_label_set_mnemonic_widget(GTK_LABEL(t), *sw);
	g_signal_connect(*sw, "state-set", cb, NULL);
	gtk_box_pack_end(GTK_BOX(row), *sw, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(card), row, FALSE, FALSE, 0);
	return row;
}

static void build_window(void)
{
	GtkWidget *outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
	GtkWidget *htext = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	GtkWidget *scroll = gtk_scrolled_window_new(NULL, NULL);
	GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	GtkWidget *footer = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *card, *icon, *close, *air_detail;

	S.win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
	gtk_window_set_title(GTK_WINDOW(S.win), TITLE);
	gtk_window_set_icon_name(GTK_WINDOW(S.win), "network");
	gtk_window_set_position(GTK_WINDOW(S.win), GTK_WIN_POS_CENTER);
	gtk_window_set_default_size(GTK_WINDOW(S.win), 620, 720);
	add_class(S.win, "st-window");
	add_class(S.win, "st-network");

	add_class(header, "st-header");
	icon = gtk_image_new_from_icon_name("network", GTK_ICON_SIZE_DIALOG);
	gtk_image_set_pixel_size(GTK_IMAGE(icon), 48);
	gtk_widget_set_valign(icon, GTK_ALIGN_CENTER);
	gtk_box_pack_start(GTK_BOX(header), icon, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(htext), label_new("Network", "st-title"),
			   FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(htext),
			   label_new("Wi-Fi, wired connections and airplane "
				     "mode",
				     "st-subtitle"),
			   FALSE, FALSE, 0);
	gtk_widget_set_valign(htext, GTK_ALIGN_CENTER);
	gtk_box_pack_start(GTK_BOX(header), htext, TRUE, TRUE, 0);
	gtk_box_pack_start(GTK_BOX(outer), header, FALSE, FALSE, 0);

	add_class(page, "st-page");
	S.banner = label_new("", "st-note");
	gtk_label_set_line_wrap(GTK_LABEL(S.banner), TRUE);
	gtk_widget_set_no_show_all(S.banner, TRUE);
	gtk_box_pack_start(GTK_BOX(page), S.banner, FALSE, FALSE, 0);

	card = section(page, "Wi-Fi");
	switch_row(card, "_Wi-Fi", &S.wifi_detail, &S.wifi_switch,
		   G_CALLBACK(on_wifi_state_set));
	S.wifi_props = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	add_class(S.wifi_props, "st-card");
	S.props_head = label_new("Connection", "st-heading");
	gtk_widget_set_no_show_all(S.props_head, TRUE);
	gtk_widget_set_no_show_all(S.wifi_props, TRUE);
	gtk_box_pack_start(GTK_BOX(page), S.props_head, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(page), S.wifi_props, FALSE, FALSE, 0);

	card = section(page, "Saved networks");
	S.known_box = card;
	gtk_box_pack_start(GTK_BOX(page),
			   label_new("Saved networks are tried in this order; "
				     "the ones that connect automatically are "
				     "joined when they are in range.",
				     "st-note"),
			   FALSE, FALSE, 0);

	card = section(page, "Ethernet");
	S.wired_box = card;

	card = section(page, "Airplane mode");
	switch_row(card, "_Airplane mode", &air_detail, &S.air_switch,
		   G_CALLBACK(on_air_state_set));
	gtk_label_set_text(GTK_LABEL(air_detail),
			   "Turns off Wi-Fi and every other radio");

	gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll),
				       GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
	gtk_container_add(GTK_CONTAINER(scroll), page);
	gtk_box_pack_start(GTK_BOX(outer), scroll, TRUE, TRUE, 0);

	add_class(footer, "st-footer");
	S.status = label_new("", "st-status");
	gtk_label_set_ellipsize(GTK_LABEL(S.status), PANGO_ELLIPSIZE_END);
	gtk_box_pack_start(GTK_BOX(footer), S.status, TRUE, TRUE, 0);
	close = gtk_button_new_with_mnemonic("_Close");
	add_class(close, "st-footer-button");
	g_signal_connect_swapped(close, "clicked",
				 G_CALLBACK(gtk_widget_destroy), S.win);
	gtk_box_pack_end(GTK_BOX(footer), close, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(outer), footer, FALSE, FALSE, 0);

	gtk_container_add(GTK_CONTAINER(S.win), outer);
	g_signal_connect(S.win, "destroy", G_CALLBACK(gtk_main_quit), NULL);
}

int main(int argc, char **argv)
{
	gtk_init(&argc, &argv);
	build_window();
	show_snapshot();
	gtk_widget_show_all(S.win);
	gtk_window_set_focus(GTK_WINDOW(S.win), NULL);
	refresh();
	events_open();
	gtk_main();
	return 0;
}
