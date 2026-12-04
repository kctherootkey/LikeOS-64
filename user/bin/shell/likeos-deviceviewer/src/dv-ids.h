// LikeOS -- Device Viewer: names from the hardware databases.
//
// pci.ids, usb.ids and pnp.ids (/usr/share/hwdata): vendor and device names
// for PCI and USB IDs, the class names both define, and the company names of
// the three-letter manufacturer codes of screens and firmware IDs.  Loaded
// once into one table; a database that is missing just answers nothing.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef DV_IDS_H
#define DV_IDS_H

#include <glib.h>

G_BEGIN_DECLS

typedef struct DvIds DvIds;

/* Reads pci.ids, usb.ids and pnp.ids from `dir'. */
DvIds *dv_ids_load(const char *dir);
void dv_ids_free(DvIds *ids);

/* How many names were read (all three files). */
guint dv_ids_count(const DvIds *ids);

const char *dv_ids_pci_vendor(const DvIds *ids, guint vendor);
const char *dv_ids_pci_device(const DvIds *ids, guint vendor, guint device);
const char *dv_ids_pci_subsystem(const DvIds *ids, guint vendor, guint device,
				 guint subvendor, guint subdevice);
/* The most specific class name known: prog_if < 0 for none. */
const char *dv_ids_pci_class(const DvIds *ids, guint cls, guint sub,
			     int prog_if);

const char *dv_ids_usb_vendor(const DvIds *ids, guint vendor);
const char *dv_ids_usb_product(const DvIds *ids, guint vendor, guint product);
const char *dv_ids_usb_class(const DvIds *ids, guint cls, guint sub,
			     int protocol);

/* "LEN" -> "Lenovo Group Limited"; case-insensitive. */
const char *dv_ids_pnp(const DvIds *ids, const char *code);

G_END_DECLS

#endif
