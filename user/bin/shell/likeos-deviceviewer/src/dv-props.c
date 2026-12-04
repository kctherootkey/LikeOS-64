// LikeOS -- Device Viewer: the properties of one device.
//
// A window per device, its glyph and name at the top over four pages:
//   General    what kind of device it is, who made it, where it sits, and
//              its status in a sentence, with a word on what that means
//   Details    one property at a time, chosen from a list: the IDs the
//              hardware reports, its class, its bus address, firmware path
//              and directory in the kernel's tree, the driver, and whatever
//              else is known of it (interfaces, network interface, size ...)
//   Resources  the address ranges and the interrupts it uses
//   Driver     which driver runs it and what it is part of; LikeOS's
//              drivers are part of the kernel, so there is nothing to
//              install, update or roll back here
// Each open window follows the scans: the device as it is now, or a line
// saying that it is gone.
//
// Copyright (C) 2026 The LikeOS Project

#include <string.h>
#include <sys/utsname.h>

#include "dv-app.h"
#include "dv-glyphs.h"

typedef struct {
	char *id;
	DvScan *scan;
	GtkWidget *win, *glyph, *title, *subtitle;
	GtkWidget *type, *vendor, *location;
	GtkWidget *st_glyph, *st_text, *st_note;
	GtkWidget *chooser;
	GtkListStore *values;
	GtkListStore *res;
	GtkWidget *res_note;
	GtkWidget *drv_name, *drv_part, *drv_version, *drv_note;
	GPtrArray *labels;	/* the chooser's entries */
	char *chosen;		/* the property shown in Details */
	gboolean gone;
} Props;

static GHashTable *open_props;	/* id -> Props * */

static void props_free(Props *p)
{
	g_free(p->id);
	if (p->scan)
		dv_scan_unref(p->scan);
	g_ptr_array_unref(p->labels);
	g_free(p->chosen);
	g_free(p);
}

static const DvDevice *props_device(const Props *p)
{
	return dv_scan_find(p->scan, p->id);
}

/* ---- small builders ------------------------------------------------------- */

static GtkWidget *value_label(void)
{
	GtkWidget *v = gtk_label_new(NULL);

	gtk_label_set_xalign(GTK_LABEL(v), 0);
	gtk_label_set_selectable(GTK_LABEL(v), TRUE);
	gtk_label_set_line_wrap(GTK_LABEL(v), TRUE);
	gtk_label_set_line_wrap_mode(GTK_LABEL(v), PANGO_WRAP_WORD_CHAR);
	gtk_label_set_max_width_chars(GTK_LABEL(v), 48);
	gtk_widget_set_hexpand(v, TRUE);
	gtk_widget_set_can_focus(v, FALSE);
	return v;
}

static GtkWidget *grid_row(GtkGrid *g, int row, const char *name)
{
	GtkWidget *k = gtk_label_new(name);
	GtkWidget *v = value_label();

	gtk_widget_set_halign(k, GTK_ALIGN_START);
	gtk_widget_set_valign(k, GTK_ALIGN_START);
	gtk_style_context_add_class(gtk_widget_get_style_context(k),
				    "dim-label");
	gtk_grid_attach(g, k, 0, row, 1, 1);
	gtk_grid_attach(g, v, 1, row, 1, 1);
	return v;
}

static GtkWidget *new_grid(void)
{
	GtkWidget *g = gtk_grid_new();

	gtk_grid_set_row_spacing(GTK_GRID(g), 8);
	gtk_grid_set_column_spacing(GTK_GRID(g), 18);
	return g;
}

static GtkWidget *page_box(void)
{
	GtkWidget *b = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);

	gtk_container_set_border_width(GTK_CONTAINER(b), 16);
	return b;
}

static void set_text(GtkWidget *l, const char *s)
{
	gtk_label_set_text(GTK_LABEL(l), s && *s ? s : "\xe2\x80\x94");
}

/* ---- the pages ------------------------------------------------------------ */

static GtkWidget *build_general(Props *p)
{
	GtkWidget *box = page_box();
	GtkWidget *grid = new_grid();
	GtkWidget *frame = gtk_frame_new("Status");
	GtkWidget *sbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
	GtkWidget *scol = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);

	p->type = grid_row(GTK_GRID(grid), 0, "Device type");
	p->vendor = grid_row(GTK_GRID(grid), 1, "Manufacturer");
	p->location = grid_row(GTK_GRID(grid), 2, "Location");
	gtk_box_pack_start(GTK_BOX(box), grid, FALSE, FALSE, 0);

	gtk_style_context_add_class(gtk_widget_get_style_context(sbox),
				    "dv-props-status");
	p->st_glyph = dv_glyph_new(DV_GLYPH_NONE, DV_BADGE_NONE, 20);
	gtk_widget_set_valign(p->st_glyph, GTK_ALIGN_START);
	p->st_text = value_label();
	p->st_note = value_label();
	gtk_style_context_add_class(gtk_widget_get_style_context(p->st_note),
				    "dv-props-note");
	gtk_style_context_add_class(gtk_widget_get_style_context(p->st_note),
				    "dim-label");
	gtk_box_pack_start(GTK_BOX(scol), p->st_text, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(scol), p->st_note, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(sbox), p->st_glyph, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(sbox), scol, TRUE, TRUE, 0);
	gtk_container_add(GTK_CONTAINER(frame), sbox);
	gtk_box_pack_start(GTK_BOX(box), frame, FALSE, FALSE, 0);
	return box;
}

static void show_values(Props *p);

static void on_chosen(GtkComboBox *c, gpointer data)
{
	Props *p = data;
	int i = gtk_combo_box_get_active(c);

	if (i < 0 || (guint)i >= p->labels->len)
		return;
	g_free(p->chosen);
	p->chosen = g_strdup(g_ptr_array_index(p->labels, (guint)i));
	show_values(p);
}

/* Ctrl+C in the list of values: the selected value to the clipboard. */
static gboolean on_values_key(GtkWidget *w, GdkEventKey *e, gpointer data)
{
	GtkTreeSelection *sel;
	GtkTreeModel *m;
	GtkTreeIter it;
	char *v = NULL;

	if (!(e->state & GDK_CONTROL_MASK) ||
	    (e->keyval != GDK_KEY_c && e->keyval != GDK_KEY_C))
		return FALSE;
	sel = gtk_tree_view_get_selection(GTK_TREE_VIEW(w));
	if (!gtk_tree_selection_get_selected(sel, &m, &it))
		return FALSE;
	gtk_tree_model_get(m, &it, 0, &v, -1);
	if (v)
		gtk_clipboard_set_text(
			gtk_widget_get_clipboard(w, GDK_SELECTION_CLIPBOARD), v,
			-1);
	g_free(v);
	return TRUE;
}

static GtkWidget *build_details(Props *p)
{
	GtkWidget *box = page_box();
	GtkWidget *lab = gtk_label_new_with_mnemonic("_Property");
	GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
	GtkWidget *tv;
	GtkCellRenderer *r = gtk_cell_renderer_text_new();

	gtk_label_set_xalign(GTK_LABEL(lab), 0);
	p->chooser = gtk_combo_box_text_new();
	gtk_label_set_mnemonic_widget(GTK_LABEL(lab), p->chooser);
	g_signal_connect(p->chooser, "changed", G_CALLBACK(on_chosen), p);
	gtk_box_pack_start(GTK_BOX(box), lab, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(box), p->chooser, FALSE, FALSE, 0);

	p->values = gtk_list_store_new(1, G_TYPE_STRING);
	tv = gtk_tree_view_new_with_model(GTK_TREE_MODEL(p->values));
	g_object_unref(p->values);
	gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(tv), FALSE);
	g_object_set(r, "ellipsize", PANGO_ELLIPSIZE_NONE, NULL);
	gtk_tree_view_insert_column_with_attributes(GTK_TREE_VIEW(tv), -1,
						    "Value", r, "text", 0,
						    NULL);
	gtk_widget_set_tooltip_text(tv, "Ctrl+C copies the selected value");
	g_signal_connect(tv, "key-press-event", G_CALLBACK(on_values_key),
			 NULL);
	gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(sw),
					    GTK_SHADOW_IN);
	gtk_container_add(GTK_CONTAINER(sw), tv);
	gtk_box_pack_start(GTK_BOX(box), sw, TRUE, TRUE, 0);
	return box;
}

static GtkWidget *build_resources(Props *p)
{
	GtkWidget *box = page_box();
	GtkWidget *sw = gtk_scrolled_window_new(NULL, NULL);
	GtkWidget *tv;

	p->res = gtk_list_store_new(2, G_TYPE_STRING, G_TYPE_STRING);
	tv = gtk_tree_view_new_with_model(GTK_TREE_MODEL(p->res));
	g_object_unref(p->res);
	gtk_tree_view_insert_column_with_attributes(
		GTK_TREE_VIEW(tv), -1, "Kind", gtk_cell_renderer_text_new(),
		"text", 0, NULL);
	gtk_tree_view_insert_column_with_attributes(
		GTK_TREE_VIEW(tv), -1, "In use", gtk_cell_renderer_text_new(),
		"text", 1, NULL);
	gtk_scrolled_window_set_shadow_type(GTK_SCROLLED_WINDOW(sw),
					    GTK_SHADOW_IN);
	gtk_container_add(GTK_CONTAINER(sw), tv);
	gtk_box_pack_start(GTK_BOX(box), sw, TRUE, TRUE, 0);
	p->res_note = value_label();
	gtk_style_context_add_class(gtk_widget_get_style_context(p->res_note),
				    "dim-label");
	gtk_box_pack_start(GTK_BOX(box), p->res_note, FALSE, FALSE, 0);
	return box;
}

static GtkWidget *build_driver(Props *p)
{
	GtkWidget *box = page_box();
	GtkWidget *grid = new_grid();

	p->drv_name = grid_row(GTK_GRID(grid), 0, "Driver");
	p->drv_part = grid_row(GTK_GRID(grid), 1, "Part of");
	p->drv_version = grid_row(GTK_GRID(grid), 2, "System version");
	gtk_box_pack_start(GTK_BOX(box), grid, FALSE, FALSE, 0);
	p->drv_note = value_label();
	gtk_box_pack_start(GTK_BOX(box), p->drv_note, FALSE, FALSE, 0);
	return box;
}

/* ---- filling in ----------------------------------------------------------- */

static void add_label(Props *p, const char *label)
{
	g_ptr_array_add(p->labels, g_strdup(label));
	gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(p->chooser), label);
}

/* The values of property `label', the ones the window adds itself
 * included. */
static void values_of(const Props *p, const DvDevice *d, const char *label,
		      GPtrArray *out)
{
	if (!strcmp(label, "Device description")) {
		g_ptr_array_add(out, g_strdup(d->name));
	} else if (!strcmp(label, "Category")) {
		g_ptr_array_add(out, g_strdup(dv_category_name(d->category)));
	} else if (!strcmp(label, "Status")) {
		g_ptr_array_add(out, dv_status_sentence(d));
		if (d->note)
			g_ptr_array_add(out, g_strdup(d->note));
	} else if (!strcmp(label, "Device ID")) {
		g_ptr_array_add(out, g_strdup(d->id));
	} else if (!strcmp(label, "Connected to")) {
		const DvDevice *pd = dv_scan_find(p->scan, d->parent);

		if (pd) {
			g_ptr_array_add(out, g_strdup(pd->name));
			g_ptr_array_add(out, g_strdup(pd->id));
		}
	} else if (!strcmp(label, "Devices on it")) {
		for (guint i = 0; i < p->scan->devices->len; i++) {
			const DvDevice *c =
				g_ptr_array_index(p->scan->devices, i);

			if (!g_strcmp0(c->parent, d->id))
				g_ptr_array_add(out, g_strdup(c->name));
		}
	} else {
		for (guint i = 0; i < d->props->len; i++) {
			DvProp *pr = g_ptr_array_index(d->props, i);

			if (strcmp(pr->label, label))
				continue;
			for (guint k = 0; k < pr->values->len; k++)
				g_ptr_array_add(
					out,
					g_strdup(g_ptr_array_index(pr->values,
								   k)));
		}
	}
}

static void show_values(Props *p)
{
	const DvDevice *d = props_device(p);
	GPtrArray *v = g_ptr_array_new_with_free_func(g_free);

	gtk_list_store_clear(p->values);
	if (d && p->chosen)
		values_of(p, d, p->chosen, v);
	for (guint i = 0; i < v->len; i++)
		gtk_list_store_insert_with_values(p->values, NULL, -1, 0,
						  g_ptr_array_index(v, i), -1);
	g_ptr_array_unref(v);
}

static void fill_details(Props *p, const DvDevice *d)
{
	static const char *const own[] = { "Device description", "Category",
					   "Status", "Device ID",
					   "Connected to", "Devices on it" };
	char *keep = g_strdup(p->chosen);
	int active = 0;

	g_signal_handlers_block_by_func(p->chooser, on_chosen, p);
	gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(p->chooser));
	g_ptr_array_set_size(p->labels, 0);
	for (guint i = 0; i < G_N_ELEMENTS(own); i++) {
		GPtrArray *v = g_ptr_array_new_with_free_func(g_free);

		values_of(p, d, own[i], v);
		if (v->len)
			add_label(p, own[i]);
		g_ptr_array_unref(v);
		/* the IDs right after the description: what one looks for
		 * first */
		if (i == 0)
			for (guint k = 0; k < d->props->len; k++) {
				DvProp *pr = g_ptr_array_index(d->props, k);

				if (!strcmp(pr->label, "Hardware IDs") ||
				    !strcmp(pr->label, "Compatible IDs"))
					add_label(p, pr->label);
			}
	}
	for (guint k = 0; k < d->props->len; k++) {
		DvProp *pr = g_ptr_array_index(d->props, k);

		if (strcmp(pr->label, "Hardware IDs") &&
		    strcmp(pr->label, "Compatible IDs"))
			add_label(p, pr->label);
	}
	for (guint i = 0; keep && i < p->labels->len; i++)
		if (!strcmp(g_ptr_array_index(p->labels, i), keep))
			active = (int)i;
	g_signal_handlers_unblock_by_func(p->chooser, on_chosen, p);
	g_free(p->chosen);
	p->chosen = p->labels->len ?
			    g_strdup(g_ptr_array_index(p->labels, (guint)active)) :
			    NULL;
	gtk_combo_box_set_active(GTK_COMBO_BOX(p->chooser), active);
	show_values(p);
	g_free(keep);
}

static void fill_resources(Props *p, const DvDevice *d)
{
	gboolean partial = FALSE;

	gtk_list_store_clear(p->res);
	for (guint i = 0; i < d->resources->len; i++) {
		DvResource *r = g_ptr_array_index(d->resources, i);

		gtk_list_store_insert_with_values(p->res, NULL, -1, 0, r->kind,
						  1, r->text, -1);
		partial |= g_str_has_prefix(r->text, "From ");
	}
	if (!d->resources_known)
		set_text(p->res_note, "LikeOS does not report the resources of "
				      "this device.");
	else if (!d->resources->len)
		set_text(p->res_note, "This device uses no address ranges or "
				      "interrupts of its own.");
	else if (partial)
		set_text(p->res_note, "Where only the start of a range is "
				      "shown, the kernel does not record its "
				      "size.");
	else
		gtk_label_set_text(GTK_LABEL(p->res_note), "");
}

static void fill_driver(Props *p, const DvDevice *d)
{
	struct utsname u;
	char *ver = NULL;

	if (uname(&u) == 0)
		ver = g_strdup_printf("%s %s", u.release, u.version);
	switch (d->status) {
	case DV_ST_WORKING:
		set_text(p->drv_name, d->driver);
		set_text(p->drv_part, "The LikeOS kernel");
		set_text(p->drv_version, ver);
		set_text(p->drv_note,
			 "LikeOS's drivers are part of its kernel and are "
			 "updated with the system. There is nothing to install, "
			 "update or roll back for a single device.");
		break;
	case DV_ST_NO_DRIVER:
		set_text(p->drv_name, "None");
		set_text(p->drv_part, NULL);
		set_text(p->drv_version, ver);
		set_text(p->drv_note,
			 "LikeOS has no driver for this device yet, so it is "
			 "not used. The hardware IDs on the Details page "
			 "identify it exactly.");
		break;
	case DV_ST_SYSTEM:
		set_text(p->drv_name, d->driver ? d->driver : "None needed");
		set_text(p->drv_part, "The LikeOS kernel");
		set_text(p->drv_version, ver);
		set_text(p->drv_note, "The core of the system looks after this "
				      "device itself; it needs no driver of its "
				      "own.");
		break;
	case DV_ST_OFF:
		set_text(p->drv_name, "None");
		set_text(p->drv_part, NULL);
		set_text(p->drv_version, ver);
		set_text(p->drv_note, "The firmware has switched this device "
				      "off; LikeOS leaves it alone.");
		break;
	case DV_ST_FAILED:
	case DV_ST_PROBLEM:
		set_text(p->drv_name, d->driver);
		set_text(p->drv_part, "The LikeOS kernel");
		set_text(p->drv_version, ver);
		set_text(p->drv_note,
			 d->status == DV_ST_FAILED ?
				 "LikeOS has a driver for this device, but it "
				 "could not start it; the General page says "
				 "why. The system's log (dmesg) has the "
				 "driver's own messages." :
				 "The driver runs the device, but a part of it "
				 "did not start; the General page says which. "
				 "The system's log (dmesg) has the driver's own "
				 "messages.");
		break;
	}
	g_free(ver);
}

/* Gone: what was known stays, the status says so. */
static void show_gone(Props *p)
{
	p->gone = TRUE;
	dv_glyph_set(p->st_glyph, DV_GLYPH_NONE, DV_BADGE_OFF);
	gtk_widget_show(p->st_glyph);
	set_text(p->st_text, "This device is no longer there.");
	set_text(p->st_note, "It was unplugged or switched off since this "
			     "window was opened.");
	gtk_widget_show(p->st_note);
}

static void fill(Props *p)
{
	const DvDevice *d = props_device(p);
	char *st, *title;

	if (!d) {
		show_gone(p);
		return;
	}
	p->gone = FALSE;
	title = g_strdup_printf("%s \xe2\x80\x94 Properties", d->name);
	gtk_window_set_title(GTK_WINDOW(p->win), title);
	g_free(title);
	dv_glyph_set(p->glyph, dv_glyph_for_category(d->category),
		     dv_badge_for_status(d->status));
	gtk_label_set_text(GTK_LABEL(p->title), d->name);
	gtk_label_set_text(GTK_LABEL(p->subtitle),
			   dv_category_name(d->category));
	set_text(p->type, d->type);
	set_text(p->vendor, d->vendor);
	set_text(p->location, d->location);
	dv_glyph_set(p->st_glyph, DV_GLYPH_NONE,
		     dv_badge_for_status(d->status));
	gtk_widget_set_visible(p->st_glyph, dv_badge_for_status(d->status) !=
						    DV_BADGE_NONE);
	st = dv_status_sentence(d);
	set_text(p->st_text, st);
	g_free(st);
	if (d->note)
		gtk_label_set_text(GTK_LABEL(p->st_note), d->note);
	else if (d->status == DV_ST_NO_DRIVER)
		gtk_label_set_text(GTK_LABEL(p->st_note),
				   "The device is there, but nothing in the "
				   "system can use it.");
	else
		gtk_label_set_text(GTK_LABEL(p->st_note), "");
	gtk_widget_set_visible(p->st_note,
			       *gtk_label_get_text(GTK_LABEL(p->st_note)));
	fill_details(p, d);
	fill_resources(p, d);
	fill_driver(p, d);
}

/* ---- the window ----------------------------------------------------------- */

static void on_destroy(GtkWidget *w, gpointer data)
{
	Props *p = data;

	if (open_props)
		g_hash_table_remove(open_props, p->id);
	props_free(p);
}

static gboolean on_key(GtkWidget *w, GdkEventKey *e, gpointer data)
{
	if (e->keyval == GDK_KEY_Escape) {
		gtk_widget_destroy(w);
		return TRUE;
	}
	return FALSE;
}

void dv_props_show(GtkWindow *parent, DvScan *s, const char *id)
{
	Props *p;
	GtkWidget *outer, *head, *htext, *nb, *buttons, *close;

	if (!s || !id || !dv_scan_find(s, id))
		return;
	if (!open_props)
		open_props = g_hash_table_new(g_str_hash, g_str_equal);
	p = g_hash_table_lookup(open_props, id);
	if (p) {
		gtk_window_present(GTK_WINDOW(p->win));
		return;
	}
	p = g_new0(Props, 1);
	p->id = g_strdup(id);
	p->scan = dv_scan_ref(s);
	p->labels = g_ptr_array_new_with_free_func(g_free);
	g_hash_table_insert(open_props, p->id, p);

	p->win = gtk_window_new(GTK_WINDOW_TOPLEVEL);
	gtk_window_set_transient_for(GTK_WINDOW(p->win), parent);
	gtk_window_set_icon_name(GTK_WINDOW(p->win), "likeos-deviceviewer");
	gtk_window_set_default_size(GTK_WINDOW(p->win), 520, 560);
	gtk_window_set_type_hint(GTK_WINDOW(p->win),
				 GDK_WINDOW_TYPE_HINT_DIALOG);

	outer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
	head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
	gtk_container_set_border_width(GTK_CONTAINER(head), 16);
	p->glyph = dv_glyph_new(DV_GLYPH_NONE, DV_BADGE_NONE, 40);
	htext = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
	p->title = value_label();
	gtk_style_context_add_class(gtk_widget_get_style_context(p->title),
				    "dv-props-title");
	p->subtitle = gtk_label_new(NULL);
	gtk_label_set_xalign(GTK_LABEL(p->subtitle), 0);
	gtk_style_context_add_class(gtk_widget_get_style_context(p->subtitle),
				    "dim-label");
	gtk_box_pack_start(GTK_BOX(htext), p->title, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(htext), p->subtitle, FALSE, FALSE, 0);
	gtk_widget_set_valign(htext, GTK_ALIGN_CENTER);
	gtk_box_pack_start(GTK_BOX(head), p->glyph, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(head), htext, TRUE, TRUE, 0);
	gtk_box_pack_start(GTK_BOX(outer), head, FALSE, FALSE, 0);

	nb = gtk_notebook_new();
	gtk_notebook_append_page(GTK_NOTEBOOK(nb), build_general(p),
				 gtk_label_new_with_mnemonic("_General"));
	gtk_notebook_append_page(GTK_NOTEBOOK(nb), build_details(p),
				 gtk_label_new_with_mnemonic("_Details"));
	gtk_notebook_append_page(GTK_NOTEBOOK(nb), build_resources(p),
				 gtk_label_new_with_mnemonic("_Resources"));
	gtk_notebook_append_page(GTK_NOTEBOOK(nb), build_driver(p),
				 gtk_label_new_with_mnemonic("D_river"));
	gtk_container_set_border_width(GTK_CONTAINER(nb), 0);
	gtk_box_pack_start(GTK_BOX(outer), nb, TRUE, TRUE, 0);

	buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	gtk_container_set_border_width(GTK_CONTAINER(buttons), 12);
	close = gtk_button_new_with_mnemonic("_Close");
	g_signal_connect_swapped(close, "clicked",
				 G_CALLBACK(gtk_widget_destroy), p->win);
	gtk_box_pack_end(GTK_BOX(buttons), close, FALSE, FALSE, 0);
	gtk_box_pack_start(GTK_BOX(outer), buttons, FALSE, FALSE, 0);
	gtk_container_add(GTK_CONTAINER(p->win), outer);

	g_signal_connect(p->win, "destroy", G_CALLBACK(on_destroy), p);
	g_signal_connect(p->win, "key-press-event", G_CALLBACK(on_key), p);
	gtk_widget_show_all(p->win);
	fill(p);
	gtk_widget_grab_focus(close);
}

void dv_props_rescan(DvScan *s)
{
	GHashTableIter it;
	gpointer key, val;

	if (!open_props)
		return;
	g_hash_table_iter_init(&it, open_props);
	while (g_hash_table_iter_next(&it, &key, &val)) {
		Props *p = val;

		/* Gone: the old scan keeps what is shown valid. */
		if (!dv_scan_find(s, p->id)) {
			if (!p->gone)
				show_gone(p);
			continue;
		}
		dv_scan_unref(p->scan);
		p->scan = dv_scan_ref(s);
		fill(p);
	}
}

void dv_props_close_all(void)
{
	GList *all;

	if (!open_props)
		return;
	all = g_hash_table_get_values(open_props);
	for (GList *l = all; l; l = l->next)
		gtk_widget_destroy(((Props *)l->data)->win);
	g_list_free(all);
	g_clear_pointer(&open_props, g_hash_table_unref);
}
