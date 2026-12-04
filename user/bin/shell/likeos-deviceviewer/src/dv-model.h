// LikeOS -- Device Viewer: the list of devices and how it is gathered.
//
// The backend of the program, without any GTK: dv_scan_run() reads what the
// kernel tells about the hardware (/sys, /proc, /dev/disk) and returns one
// DvDevice per device -- its name, where it sits, its category and whether a
// driver runs it -- plus the parent it hangs from when the devices are shown
// by connection.  Everything is read below a root directory, "" on the
// running system and a fixture tree in the tests (the environment variable
// DV_SYSROOT sets it for the program, too).
//
// Names come from the shipped hardware databases (dv-ids.h) and from the
// program's own wording for firmware IDs and classes.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef DV_MODEL_H
#define DV_MODEL_H

#include <glib.h>

G_BEGIN_DECLS

typedef enum {
	DV_CAT_NONE = 0,
	DV_CAT_AUDIO_IO,	/* speakers, headphones, microphones */
	DV_CAT_BATTERIES,
	DV_CAT_BLUETOOTH,
	DV_CAT_CAMERAS,
	DV_CAT_COMPUTER,
	DV_CAT_DRIVES,
	DV_CAT_FIRMWARE,
	DV_CAT_GRAPHICS,
	DV_CAT_INPUT,		/* other input devices (HID) */
	DV_CAT_KEYBOARDS,
	DV_CAT_POINTING,
	DV_CAT_MONITORS,
	DV_CAT_NETWORK,
	DV_CAT_OTHER,		/* not identified */
	DV_CAT_PORTS,
	DV_CAT_PROCESSORS,
	DV_CAT_SECURITY,
	DV_CAT_SOFTWARE,
	DV_CAT_SOUND,		/* sound and multimedia controllers */
	DV_CAT_STORAGE,
	DV_CAT_SYSTEM,
	DV_CAT_USB,
	DV_CAT_COUNT
} DvCategory;

typedef enum {
	DV_ST_WORKING = 0,	/* a driver runs it */
	DV_ST_NO_DRIVER,	/* LikeOS has no driver for it */
	DV_ST_SYSTEM,		/* the system core looks after it */
	DV_ST_OFF,		/* in the firmware tables, switched off */
	DV_ST_FAILED,		/* its driver found it but could not start it */
	DV_ST_PROBLEM,		/* driven, but part of it did not start */
} DvStatus;

typedef enum {
	DV_BUS_NONE = 0,
	DV_BUS_PCI,
	DV_BUS_USB,
	DV_BUS_ACPI,
	DV_BUS_CPU,
	DV_BUS_INPUT,
	DV_BUS_BLOCK,
	DV_BUS_NET,
	DV_BUS_AUDIO,
	DV_BUS_DMI,
	DV_BUS_MONITOR,
} DvBus;

/* One named property of the Details tab: a label and its values. */
typedef struct {
	char *label;
	GPtrArray *values;	/* char * */
} DvProp;

/* One resource: "Memory", "I/O ports", "Interrupt" and its text. */
typedef struct {
	char *kind;
	char *text;
} DvResource;

typedef struct {
	char *id;		/* "pci:0000:00:14.3", "usb:1-3", ... */
	char *parent;		/* the id it hangs from by connection, or NULL */
	DvBus bus;
	DvCategory category;
	char *name;
	char *vendor;		/* the manufacturer, or NULL */
	char *type;		/* what kind of device, in words */
	char *location;		/* where it sits, in words */
	DvStatus status;
	char *driver;		/* DV_ST_WORKING: who drives it */
	char *note;		/* a further sentence on the status, or NULL */
	char *sysfs;		/* its directory, for the details, or NULL */
	GPtrArray *props;	/* DvProp *, in the order shown */
	GPtrArray *resources;	/* DvResource * */
	gboolean resources_known; /* FALSE: LikeOS does not tell */
	gboolean hidden;	/* only shown on request: switched off, or
				 * only a part of the firmware's description */
} DvDevice;

/* One screen, as the display server knows it (filled by the window, which
 * asks GDK; the scan itself never touches the display). */
typedef struct {
	char *manufacturer;	/* EDID code ("LEN") or a name, or NULL */
	char *model;		/* or NULL */
	char *connector;	/* "eDP-1", or NULL */
	char *serial;		/* or NULL */
	guint product;		/* the maker's product code, 0 = unknown */
	int year;		/* of manufacture, 0 = unknown */
	int width, height;	/* pixels */
	int width_mm, height_mm;
	int refresh_mhz;
	gboolean primary;
} DvMonitor;

/* What the sound driver says about one card (the endpoints of the Sound
 * inputs and outputs category). */
#define DV_AUDIO_MAX 16
typedef struct {
	char name[32];
	unsigned type;		/* AUDIO_OUT_* of <sys/audio.h>, 0 = general */
	gboolean present, active, built_in, jack_detect;
	char monitor[32];
} DvAudioPort;

typedef struct {
	char card_name[64];
	char driver[32];
	char codec[64];
	int n_out, n_in;
	DvAudioPort out[DV_AUDIO_MAX];
	DvAudioPort in[DV_AUDIO_MAX];
} DvAudioCard;

/* Asks the card behind device node `devnode' ("/dev/mixer") what it has.
 * TRUE and *card filled, or FALSE. */
typedef gboolean (*DvAudioProbe)(const char *devnode, DvAudioCard *card,
				 gpointer data);

typedef struct {
	const char *sysroot;	/* "" or NULL: the running system */
	const char *hwdata;	/* the databases' directory, NULL: default */
	const DvMonitor *monitors;
	int n_monitors;
	DvAudioProbe audio;	/* NULL: no endpoints */
	gpointer audio_data;
	const char *host_name;	/* NULL: asked from the system */
	gboolean cpu_brand;	/* ask the processor its name when /proc
				 * does not say */
} DvScanInput;

typedef struct {
	gint ref;
	GPtrArray *devices;	/* DvDevice *, sorted by category and name */
	GHashTable *by_id;	/* id -> DvDevice * (borrowed) */
	char *host_name;
	int n_shown;		/* devices not hidden */
	int n_hidden;		/* hidden ones */
	int n_no_driver;	/* of the shown ones */
	int n_failed;		/* ... DV_ST_FAILED or DV_ST_PROBLEM */
	gint64 when;		/* g_get_real_time() of the scan */
} DvScan;

DvScan *dv_scan_run(const DvScanInput *in);
DvScan *dv_scan_ref(DvScan *s);
void dv_scan_unref(DvScan *s);
DvDevice *dv_scan_find(const DvScan *s, const char *id);

/* A text listing of the scan (likeos-deviceviewer --list, the tests). */
char *dv_scan_dump(const DvScan *s, gboolean with_details);

/* The category's heading, singular-free and in LikeOS's words. */
const char *dv_category_name(DvCategory c);
/* The status as one sentence ("Working -- driven by e1000e"). */
char *dv_status_sentence(const DvDevice *d);
/* A short word or two for lists ("No driver"). */
const char *dv_status_short(DvStatus s);

/* The value of property `label' (the first one), or NULL. */
const char *dv_device_prop(const DvDevice *d, const char *label);

/* The root a program run reads below: $DV_SYSROOT, else "". */
const char *dv_default_sysroot(void);

/* The audio probe of the running system (ioctls on the sound node); NULL
 * where there is none (a build for another system). */
DvAudioProbe dv_audio_probe_default(void);

G_END_DECLS

#endif
