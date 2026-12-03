/*
 * libnetmgr - the LikeOS network manager client library.
 *
 * Programs (the wifi command, the desktop's network flyout and settings)
 * talk to netmgrd, the root daemon that runs the Wi-Fi supplicant, the DHCP
 * client, routes and DNS, through this library.  netmgrd listens on
 * /var/run/netmgr/socket; the wire format is in <netmgr/proto.h>.
 *
 * Two kinds of connection:
 *
 *   - A request connection (nm_open): synchronous calls.  Each call sends
 *     one request and waits for its reply (at most NM_TIMEOUT_MS).  Calls
 *     on one connection must not run concurrently (one thread at a time,
 *     or one connection per thread).
 *
 *   - An event connection (nm_open_events): netmgrd pushes events to it.
 *     nm_event_fd() is a non-blocking descriptor to watch for input
 *     (poll/epoll, or g_unix_fd_add(fd, G_IO_IN | G_IO_HUP | G_IO_ERR, ...)
 *     in a GTK program); when it is readable call nm_event_read() until it
 *     returns 0.  It never blocks.  Events say WHAT changed; fetch the new
 *     state with the request connection (nm_status, nm_wifi_networks, ...).
 *     When nm_event_read() returns a negative value the daemon went away
 *     (restart): close both connections and open them again (retry every
 *     second or so).
 *
 * Every function returns 0 (or a count) on success and a negative errno
 * value on failure: -ECONNREFUSED/-ENOENT (netmgrd not running), -EPERM (the
 * change needs root or the user logged in at the console), -EINVAL (bad
 * arguments), -ENOENT (no such network or interface), -EOPNOTSUPP (security
 * type not supported, e.g. WEP or Enterprise), -ETIMEDOUT, -EPROTO (a reply
 * that does not parse).  nm_last_error() gives the daemon's message for the
 * last failed call (English, for display), nm_strerror() a short text for a
 * code.
 *
 * Read-only calls (status, interfaces, scan results, saved networks) work
 * for every user.  Changes (connect, disconnect, forget, autoconnect, radio,
 * airplane mode, scan) need root or the console user; netmgrd decides that
 * for every request.
 *
 * Passwords are sent to netmgrd only, never stored by the library, and the
 * library clears its copies.  netmgrd never returns them.
 *
 * SSIDs are 0..32 arbitrary bytes (struct nm_ssid).  For display use
 * nm_ssid_display(), which keeps valid UTF-8 and escapes everything else.
 *
 * All IPv4 addresses are in network byte order (as in struct in_addr).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef NETMGR_NETMGR_H
#define NETMGR_NETMGR_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NM_VERSION_MAJOR 1
#define NM_VERSION_MINOR 0

#define NM_TIMEOUT_MS 10000 /* how long a synchronous call waits */
#define NM_IFNAME_MAX 16
#define NM_SSID_MAX 32
#define NM_SEC_MAX 16
#define NM_DNS_MAX 4

typedef struct nm_client nm_client;

struct nm_ssid {
	uint8_t len; /* 0..32 */
	uint8_t bytes[NM_SSID_MAX];
};

/* Interface kinds. */
#define NM_KIND_WIRED 1
#define NM_KIND_WIFI 2

/* Interface states. */
#define NM_STATE_UNAVAILABLE 0 /* no supplicant yet, radio off, admin down */
#define NM_STATE_DISCONNECTED 1 /* wired: no cable; Wi-Fi: not associated */
#define NM_STATE_CONNECTING 2 /* Wi-Fi: scanning for/associating with a network */
#define NM_STATE_CONFIGURING 3 /* link up, obtaining an address (DHCP) */
#define NM_STATE_CONNECTED 4 /* has an IPv4 address */

/* Radio (Wi-Fi switch) states. */
#define NM_RADIO_ON 1
#define NM_RADIO_OFF 0 /* switched off (by netmgrd, a hotkey or airplane mode) */
#define NM_RADIO_HARD_BLOCKED 2 /* a hardware switch blocks it */

/* Why a connection failed (event NM_EVENT_FAILED). */
#define NM_FAIL_OTHER 0 /* the connection could not be made (or was given up for another) */
#define NM_FAIL_WRONG_PASSWORD 1
#define NM_FAIL_NOT_FOUND 2 /* the network is not in range */
#define NM_FAIL_TIMEOUT 3
#define NM_FAIL_REJECTED 4 /* the access point refused authentication or association */
#define NM_FAIL_NO_ADDRESS 5 /* associated, but DHCP gave no address (still trying) */
#define NM_FAIL_SUPPLICANT 6 /* the Wi-Fi supplicant stopped during the attempt (it exited, or did not answer and was restarted) */

struct nm_iface {
	char name[NM_IFNAME_MAX];
	int kind; /* NM_KIND_* */
	int state; /* NM_STATE_* */
	int carrier; /* link (cable / association) present */
	int primary; /* this interface carries the default route and DNS */
	uint8_t mac[6];
	uint32_t addr, netmask, gateway; /* 0 when none */
	uint32_t dns[NM_DNS_MAX];
	int ndns;
	int metric; /* route metric: wired 100, Wi-Fi 600 */
	char source[12]; /* "dhcp" (netmgrd), "kernel" (boot-time or set by hand), "" */
	int64_t lease_expires; /* wall-clock seconds; 0 = no lease of netmgrd's */
	/* Wi-Fi only (zero otherwise): */
	struct nm_ssid ssid; /* the network associated with or being connected to */
	uint8_t bssid[6];
	int freq; /* MHz */
	int signal; /* dBm, 0 when unknown */
	char security[NM_SEC_MAX]; /* "open", "owe", "wpa2", "wpa3", "wpa2-wpa3", ... */
};

struct nm_status {
	int radio; /* NM_RADIO_* (the Wi-Fi switch) */
	int airplane; /* airplane mode on */
	int rfkill; /* 1: the kernel's radio switch (/dev/rfkill) is available */
	int wifi_present; /* at least one Wi-Fi interface */
	char primary[NM_IFNAME_MAX]; /* "" when not connected anywhere */
	struct nm_iface *ifaces;
	size_t n_ifaces;
};

/* One network from the scan results: an SSID with one security class, the
 * values of its strongest access point. */
struct nm_network {
	char iface[NM_IFNAME_MAX];
	struct nm_ssid ssid;
	char security[NM_SEC_MAX]; /* NMP_SEC_* strings of <netmgr/proto.h> */
	int signal; /* dBm */
	int bars; /* 0..4 */
	int freq; /* MHz, of the strongest access point */
	uint8_t bssid[6]; /* of the strongest access point */
	int bss_count; /* access points seen with this SSID/security */
	int known; /* saved */
	int current; /* connected (or connecting) to it */
	int autoconnect; /* when known */
};

/* A saved network (never with its password). */
struct nm_known {
	struct nm_ssid ssid;
	char security[NM_SEC_MAX];
	int autoconnect;
	int priority; /* higher first; then the most recently used */
	int hidden; /* probed for by name (does not broadcast its SSID) */
	int64_t last_connected; /* wall-clock seconds, 0 = never */
};

struct nm_connect_params {
	const char *iface; /* NULL: the first Wi-Fi interface */
	const uint8_t *ssid;
	size_t ssid_len; /* 1..32 */
	/* NULL for open/OWE networks or when a saved password is to be used.
	 * WPA2: 8..63 printable ASCII characters (or 64 hex digits);
	 * WPA3: 1..128 bytes. */
	const char *password;
	size_t password_len;
	/* NULL: from the scan results (or, for a network not in range, from
	 * whether a password was given).  Else one of NMP_SEC_*. */
	const char *security;
	int hidden; /* probe for the SSID (it does not broadcast it) */
	int autoconnect; /* -1: default (on), 0: off, 1: on */
};

/* Events (nm_event_read). */
#define NM_EVENT_STATE 1 /* an interface changed state: iface, state */
#define NM_EVENT_SCAN 2 /* new scan results: iface */
#define NM_EVENT_FAILED 3 /* a connection attempt failed: iface, ssid, reason */
#define NM_EVENT_RADIO 4 /* radio/airplane mode changed: radio, airplane */
#define NM_EVENT_KNOWN 5 /* the saved networks changed */
#define NM_EVENT_PRIMARY 6 /* the primary connection changed: primary */
#define NM_EVENT_IFACES 7 /* an interface appeared or went away */
#define NM_EVENT_CONNECTED 8 /* a Wi-Fi interface got an address: iface, ssid */

struct nm_event {
	int type; /* NM_EVENT_* */
	char iface[NM_IFNAME_MAX];
	int state; /* NM_STATE_* */
	struct nm_ssid ssid;
	int reason; /* NM_FAIL_* */
	int radio; /* NM_RADIO_* */
	int airplane;
	char primary[NM_IFNAME_MAX];
};

/* ---- connections ---------------------------------------------------------- */

/* Open a request connection.  0 and *out, or -errno. */
int nm_open(nm_client **out);
/* Open an event connection (subscribed to every event). */
int nm_open_events(nm_client **out);
void nm_close(nm_client *c);
/* The daemon's message for the last failed call on `c' ("" when none). */
const char *nm_last_error(const nm_client *c);
/* A short English text for an error code (negative or positive errno). */
const char *nm_strerror(int err);
/* 1 when this connection may make changes (root or the console user, as
 * the daemon decided when the connection was opened; the daemon checks
 * again for every request). */
int nm_may_modify(const nm_client *c);

/* ---- events ----------------------------------------------------------------- */

/* The descriptor to watch (event connections; -1 otherwise). */
int nm_event_fd(const nm_client *c);
/* Read one event without blocking: 1 and *ev, 0 when none is pending,
 * -errno when the connection is gone or broken (reopen). */
int nm_event_read(nm_client *c, struct nm_event *ev);

/* ---- status --------------------------------------------------------------- */

int nm_status(nm_client *c, struct nm_status *st);
void nm_status_free(struct nm_status *st);

/* ---- Wi-Fi ---------------------------------------------------------------- */

/* Ask for a new scan (results arrive later: NM_EVENT_SCAN).  iface NULL:
 * every Wi-Fi interface. */
int nm_wifi_scan(nm_client *c, const char *iface);
/* The networks of the last scan results, strongest first.  *list is
 * allocated (free with nm_free); returns the count or -errno. */
int nm_wifi_networks(nm_client *c, const char *iface,
		     struct nm_network **list);
/* Connect (and save the network once the connection works).  Returns when
 * the attempt has started; the outcome arrives as events
 * (NM_EVENT_CONNECTED or NM_EVENT_FAILED). */
int nm_wifi_connect(nm_client *c, const struct nm_connect_params *p);
/* Disconnect; no automatic reconnection until the next connect, radio
 * on/off or reboot. */
int nm_wifi_disconnect(nm_client *c, const char *iface);
/* Switch the Wi-Fi radio on (1) or off (0). */
int nm_wifi_radio(nm_client *c, int on);
/* Airplane mode on (1: every radio off) or off (0). */
int nm_airplane(nm_client *c, int on);

/* ---- saved networks ------------------------------------------------------- */

int nm_known_list(nm_client *c, struct nm_known **list); /* count or -errno */
int nm_known_forget(nm_client *c, const uint8_t *ssid, size_t len);
int nm_known_autoconnect(nm_client *c, const uint8_t *ssid, size_t len,
			 int on);
int nm_known_priority(nm_client *c, const uint8_t *ssid, size_t len,
		      int priority); /* -1000..1000 */

/* ---- helpers -------------------------------------------------------------- */

void nm_free(void *p);
/* SSID for display: valid UTF-8 is kept, control characters and invalid
 * bytes become \xNN.  Returns `buf' (always NUL-terminated; cap >= 1). */
char *nm_ssid_display(const struct nm_ssid *s, char *buf, size_t cap);
/* 0..4 bars and 0..100 % for a signal in dBm. */
int nm_signal_bars(int dbm);
int nm_signal_percent(int dbm);
/* Names for display / logging. */
const char *nm_state_name(int state);
const char *nm_fail_name(int reason);

#ifdef __cplusplus
}
#endif

#endif
