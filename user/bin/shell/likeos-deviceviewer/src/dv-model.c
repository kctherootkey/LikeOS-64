// LikeOS -- Device Viewer: devices, their categories and their status in
// words (dv-model.h).
//
// Copyright (C) 2026 The LikeOS Project

#include <stdarg.h>
#include <string.h>

#include "dv-priv.h"

static const char *const category_names[DV_CAT_COUNT] = {
	[DV_CAT_NONE] = "Devices",
	[DV_CAT_AUDIO_IO] = "Sound inputs and outputs",
	[DV_CAT_BATTERIES] = "Batteries and power supply",
	[DV_CAT_BLUETOOTH] = "Bluetooth radios",
	[DV_CAT_CAMERAS] = "Cameras and imaging",
	[DV_CAT_COMPUTER] = "This computer",
	[DV_CAT_DRIVES] = "Drives",
	[DV_CAT_FIRMWARE] = "Firmware",
	[DV_CAT_GRAPHICS] = "Graphics adapters",
	[DV_CAT_INPUT] = "Input devices",
	[DV_CAT_KEYBOARDS] = "Keyboards",
	[DV_CAT_POINTING] = "Mice and touchpads",
	[DV_CAT_MONITORS] = "Screens",
	[DV_CAT_NETWORK] = "Network adapters",
	[DV_CAT_OTHER] = "Unidentified devices",
	[DV_CAT_PORTS] = "Serial and parallel ports",
	[DV_CAT_PROCESSORS] = "Processors",
	[DV_CAT_SECURITY] = "Security chips",
	[DV_CAT_SOFTWARE] = "Software devices",
	[DV_CAT_SOUND] = "Sound and multimedia controllers",
	[DV_CAT_STORAGE] = "Storage controllers",
	[DV_CAT_SYSTEM] = "System devices",
	[DV_CAT_USB] = "USB controllers and hubs",
};

const char *dv_category_name(DvCategory c)
{
	if ((int)c < 0 || c >= DV_CAT_COUNT)
		c = DV_CAT_NONE;
	return category_names[c];
}

const char *dv_status_short(DvStatus s)
{
	switch (s) {
	case DV_ST_WORKING:
		return "Working";
	case DV_ST_NO_DRIVER:
		return "No driver";
	case DV_ST_SYSTEM:
		return "Managed by the system";
	case DV_ST_OFF:
		return "Switched off";
	case DV_ST_FAILED:
		return "Driver failed";
	case DV_ST_PROBLEM:
		return "Problem";
	}
	return "";
}

char *dv_status_sentence(const DvDevice *d)
{
	switch (d->status) {
	case DV_ST_WORKING:
		if (d->driver && *d->driver)
			return g_strdup_printf("Working \xe2\x80\x94 driven by %s",
					       d->driver);
		return g_strdup("Working");
	case DV_ST_NO_DRIVER:
		return g_strdup(
			"No driver: LikeOS does not support this device yet");
	case DV_ST_SYSTEM:
		return g_strdup("Managed by the system");
	case DV_ST_OFF:
		return g_strdup("Present in firmware tables, switched off");
	case DV_ST_FAILED:
		if (d->driver && *d->driver)
			return g_strdup_printf("Not working \xe2\x80\x94 the "
					       "driver %s could not start it",
					       d->driver);
		return g_strdup("Not working \xe2\x80\x94 its driver could "
				"not start it");
	case DV_ST_PROBLEM:
		if (d->driver && *d->driver)
			return g_strdup_printf("Working with a problem "
					       "\xe2\x80\x94 driven by %s",
					       d->driver);
		return g_strdup("Working with a problem");
	}
	return g_strdup("");
}

/* ---- devices -------------------------------------------------------------- */

static void prop_free(gpointer p)
{
	DvProp *pr = p;

	g_free(pr->label);
	g_ptr_array_unref(pr->values);
	g_free(pr);
}

static void res_free(gpointer p)
{
	DvResource *r = p;

	g_free(r->kind);
	g_free(r->text);
	g_free(r);
}

DvDevice *dv_device_new(const char *id, DvBus bus, DvCategory cat)
{
	DvDevice *d = g_new0(DvDevice, 1);

	d->id = g_strdup(id);
	d->bus = bus;
	d->category = cat;
	d->status = DV_ST_SYSTEM;
	d->props = g_ptr_array_new_with_free_func(prop_free);
	d->resources = g_ptr_array_new_with_free_func(res_free);
	return d;
}

void dv_device_free(DvDevice *d)
{
	if (!d)
		return;
	g_free(d->id);
	g_free(d->parent);
	g_free(d->name);
	g_free(d->vendor);
	g_free(d->type);
	g_free(d->location);
	g_free(d->driver);
	g_free(d->note);
	g_free(d->sysfs);
	g_ptr_array_unref(d->props);
	g_ptr_array_unref(d->resources);
	g_free(d);
}

void dv_set(char **field, const char *v)
{
	char *old = *field;

	*field = v ? g_strdup(v) : NULL;
	g_free(old);
}

void dv_setf(char **field, const char *fmt, ...)
{
	va_list ap;
	char *old = *field;

	va_start(ap, fmt);
	*field = g_strdup_vprintf(fmt, ap);
	va_end(ap);
	g_free(old);
}

void dv_prop_add(DvDevice *d, const char *label, const char *value)
{
	DvProp *p = NULL;

	if (!value || !*value)
		return;
	for (guint i = 0; i < d->props->len && !p; i++) {
		DvProp *q = g_ptr_array_index(d->props, i);

		if (!strcmp(q->label, label))
			p = q;
	}
	if (!p) {
		p = g_new0(DvProp, 1);
		p->label = g_strdup(label);
		p->values = g_ptr_array_new_with_free_func(g_free);
		g_ptr_array_add(d->props, p);
	}
	for (guint i = 0; i < p->values->len; i++)
		if (!strcmp(g_ptr_array_index(p->values, i), value))
			return;
	g_ptr_array_add(p->values, g_strdup(value));
}

void dv_prop_addf(DvDevice *d, const char *label, const char *fmt, ...)
{
	va_list ap;
	char *v;

	va_start(ap, fmt);
	v = g_strdup_vprintf(fmt, ap);
	va_end(ap);
	dv_prop_add(d, label, v);
	g_free(v);
}

void dv_res_add(DvDevice *d, const char *kind, const char *fmt, ...)
{
	DvResource *r = g_new0(DvResource, 1);
	va_list ap;

	va_start(ap, fmt);
	r->text = g_strdup_vprintf(fmt, ap);
	va_end(ap);
	r->kind = g_strdup(kind);
	g_ptr_array_add(d->resources, r);
}

const char *dv_device_prop(const DvDevice *d, const char *label)
{
	for (guint i = 0; i < d->props->len; i++) {
		DvProp *p = g_ptr_array_index(d->props, i);

		if (!strcmp(p->label, label) && p->values->len)
			return g_ptr_array_index(p->values, 0);
	}
	return NULL;
}

/* ---- the scan --------------------------------------------------------------- */

static gint compare_devices(gconstpointer a, gconstpointer b)
{
	const DvDevice *x = *(DvDevice *const *)a;
	const DvDevice *y = *(DvDevice *const *)b;
	int r;

	if (x->category != y->category)
		return g_utf8_collate(dv_category_name(x->category),
				      dv_category_name(y->category));
	r = g_utf8_collate(x->name ? x->name : "", y->name ? y->name : "");
	if (r)
		return r;
	return strcmp(x->id, y->id);
}

void dv_scan_finish(DvScan *s)
{
	g_ptr_array_sort(s->devices, compare_devices);
	g_hash_table_remove_all(s->by_id);
	s->n_shown = s->n_hidden = s->n_no_driver = s->n_failed = 0;
	for (guint i = 0; i < s->devices->len; i++) {
		DvDevice *d = g_ptr_array_index(s->devices, i);

		g_hash_table_replace(s->by_id, d->id, d);
		if (d->status == DV_ST_OFF)
			d->hidden = TRUE;
		if (d->hidden) {
			s->n_hidden++;
			continue;
		}
		s->n_shown++;
		if (d->status == DV_ST_NO_DRIVER)
			s->n_no_driver++;
		if (d->status == DV_ST_FAILED || d->status == DV_ST_PROBLEM)
			s->n_failed++;
	}
}

DvScan *dv_scan_ref(DvScan *s)
{
	if (s)
		g_atomic_int_inc(&s->ref);
	return s;
}

void dv_scan_unref(DvScan *s)
{
	if (!s || !g_atomic_int_dec_and_test(&s->ref))
		return;
	g_hash_table_destroy(s->by_id);
	g_ptr_array_unref(s->devices);
	g_free(s->host_name);
	g_free(s);
}

DvDevice *dv_scan_find(const DvScan *s, const char *id)
{
	return s && id ? g_hash_table_lookup(s->by_id, id) : NULL;
}

char *dv_scan_dump(const DvScan *s, gboolean with_details)
{
	GString *out = g_string_new(NULL);
	DvCategory last = DV_CAT_COUNT;

	g_string_append_printf(out, "%s: %d devices, %d without a driver, "
			       "%d hidden, %d with a driver problem\n",
			       s->host_name, s->n_shown, s->n_no_driver,
			       s->n_hidden, s->n_failed);
	for (guint i = 0; i < s->devices->len; i++) {
		DvDevice *d = g_ptr_array_index(s->devices, i);
		char *st = dv_status_sentence(d);

		if (d->category != last) {
			g_string_append_printf(out, "\n%s\n",
					       dv_category_name(d->category));
			last = d->category;
		}
		g_string_append_printf(out, "  %s%s\n    %s\n",
				       d->status == DV_ST_NO_DRIVER ||
						       d->status == DV_ST_FAILED ||
						       d->status == DV_ST_PROBLEM ?
								      "! " :
				       d->hidden		    ? "- " :
								      "",
				       d->name, st);
		g_free(st);
		if (!with_details)
			continue;
		g_string_append_printf(out, "    id %s%s%s\n", d->id,
				       d->parent ? ", on " : "",
				       d->parent ? d->parent : "");
		if (d->vendor)
			g_string_append_printf(out, "    made by %s\n",
					       d->vendor);
		if (d->location)
			g_string_append_printf(out, "    at %s\n",
					       d->location);
		for (guint k = 0; k < d->props->len; k++) {
			DvProp *p = g_ptr_array_index(d->props, k);

			for (guint v = 0; v < p->values->len; v++)
				g_string_append_printf(
					out, "    %s: %s\n", p->label,
					(char *)g_ptr_array_index(p->values,
								  v));
		}
		for (guint k = 0; k < d->resources->len; k++) {
			DvResource *r = g_ptr_array_index(d->resources, k);

			g_string_append_printf(out, "    [%s] %s\n", r->kind,
					       r->text);
		}
	}
	return g_string_free(out, FALSE);
}

const char *dv_default_sysroot(void)
{
	const char *r = g_getenv("DV_SYSROOT");

	return r ? r : "";
}
