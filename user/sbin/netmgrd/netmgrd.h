/*
 * netmgrd - the LikeOS network manager daemon: shared declarations.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef NETMGRD_H
#define NETMGRD_H

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "dhcp.h"
#include "netmgr/netmgr.h"
#include "netmgr/proto.h"
#include "store.h"
#include "wpaparse.h"

/* ---- paths ---------------------------------------------------------------------- */
#define NETMGR_RUN_DIR "/var/run/netmgr"
#define NETMGR_WIFI_DIR "/etc/likeos/wifi"
#define NETMGR_NET_DIR NETMGR_WIFI_DIR "/networks"
#define NETMGR_STATE_NAME "state"
#define NETMGR_UNMANAGED NETMGR_WIFI_DIR "/unmanaged"
#define NETMGR_LIB_DIR "/var/lib/netmgr"
#define NETMGR_RESOLV "/etc/resolv.conf"
#define NETMGR_RESOLV_STATIC_NAME "resolv.conf.static"
#define WPA_RUN_DIR "/var/run/wpa_supplicant"
#define WPA_BIN "/usr/sbin/wpa_supplicant"

/* ---- policy constants ------------------------------------------------------------- */
#define METRIC_WIRED 100 /* the kernel's DHCP uses the same */
#define METRIC_WIFI 600
#define WIRED_GRACE_MS 6000 /* let the kernel's boot-time DHCP finish first */
#define CONNECT_TIMEOUT_MS 40000
#define DHCP_SLOW_MS 30000 /* "no address" event after this long */
#define SUPP_ATTACH_MS 10000 /* how long a new supplicant may take */
#define WPA_CMD_TIMEOUT_MS 3000
#define MAX_IFACES 32
#define MAX_BSS 512
#define MAX_CLIENTS 32
#define MAX_PER_UID 8
#define CLIENT_OUT_MAX (512 * 1024)

/* ---- logging and helpers (util.c) --------------------------------------------- */
#define LOG_ERR 0
#define LOG_WARN 1
#define LOG_INFO 2
#define LOG_DEBUG 3
extern int g_log_level;
void log_msg(int level, const char *fmt, ...)
	__attribute__((format(printf, 2, 3)));
#define log_err(...) log_msg(LOG_ERR, __VA_ARGS__)
#define log_warn(...) log_msg(LOG_WARN, __VA_ARGS__)
#define log_info(...) log_msg(LOG_INFO, __VA_ARGS__)
#define log_debug(...) log_msg(LOG_DEBUG, __VA_ARGS__)

uint64_t now_ms(void); /* monotonic */
int64_t wall_s(void); /* wall clock */
uint32_t rand32(void);
long read_file(const char *path, char *buf, size_t cap);
/* "a.b.c.d" of a host-order address into a static rotating buffer. */
const char *ipstr(uint32_t host);
/* Printable form of an SSID for logs (escaped, NUL-terminated). */
const char *ssidstr(const uint8_t *ssid, int len);

/* ---- the event loop (main.c) ---------------------------------------------------- */
struct watch {
	int fd;
	uint32_t events;
	void (*fn)(struct watch *w, uint32_t events);
	void *ctx;
	int added;
};
int ev_add(struct watch *w, uint32_t events);
void ev_mod(struct watch *w, uint32_t events);
void ev_del(struct watch *w);
/* Ask the main loop to recompute routes/DNS/state soon (coalesced). */
void schedule_policy(void);
/* free() after the current batch of events (objects holding a watch). */
void defer_free(void *p);
extern int g_test_mode; /* host tests: no system calls with effects */

/* ---- interfaces (iface.c) ---------------------------------------------------------- */
struct wifi;

struct iface {
	struct iface *next;
	int ifindex;
	char name[16];
	uint8_t mac[6];
	int kind; /* NM_KIND_WIRED / NM_KIND_WIFI */
	int kind_sure; /* nl80211 answered (else the name decided) */
	unsigned flags; /* IFF_* */
	int carrier;
	int operstate;
	int mtu;
	int seen; /* in the last dump */
	int brought_up; /* netmgrd set IFF_UP once */

	/* IPv4 on the interface now (host order) */
	uint32_t addr, mask;
	/* configured by somebody else (the kernel's DHCP, by hand) */
	int external;
	uint32_t ext_dns; /* the kernel lease's DNS server, host order */

	/* netmgrd's DHCP client */
	struct dhcp_client dhcp;
	int dhcp_on;
	struct watch pkt; /* AF_PACKET socket */
	uint16_t ip_id;
	struct dhcp_lease applied; /* what is configured */
	int applied_on;
	int orig_mtu;
	uint64_t carrier_since;
	uint64_t dhcp_since;
	uint64_t dhcp_retry_at; /* the DHCP socket could not be opened */
	int slow_reported;
	char lease_name[96]; /* the remembered-lease file of this network */

	int state; /* NM_STATE_* as last reported */
	int primary;
	struct wifi *wifi; /* NULL for wired */

	/* left alone (unmanaged.c): listed, or a Wi-Fi interface in a mode
	 * that is not a station (access point, monitor, ...) */
	int foreign; /* its nl80211 interface type is such a mode */
	int left_alone; /* no supplicant, DHCP, routes, DNS, reports */
};

extern struct iface *g_ifaces;

struct link_info {
	int ifindex;
	char name[16];
	unsigned flags;
	int type; /* ARPHRD_* */
	uint8_t mac[6];
	int have_mac;
	int carrier; /* -1 = not given */
	int operstate; /* -1 = not given */
	int mtu;
};

struct iface *iface_by_index(int ifindex);
struct iface *iface_by_name(const char *name);
struct iface *iface_first_wifi(void);
void iface_link_update(const struct link_info *li);
void iface_link_removed(int ifindex);
void iface_addr_changed(int ifindex);
void iface_dump_begin(void);
void iface_dump_end(void);
void iface_tick(uint64_t now);
uint64_t iface_deadline(void);
/* Start/stop netmgrd's DHCP on an interface. */
void iface_dhcp_start(struct iface *i, const char *lease_name);
void iface_dhcp_stop(struct iface *i, int release);
int iface_metric(const struct iface *i);
int iface_usable(const struct iface *i);
void iface_recompute(void); /* states, primary, DNS (the policy pass) */
void iface_shutdown(void);
void iface_set_state(struct iface *i, int state);
void iface_owned_save(const struct iface *i);
void iface_owned_clear(const struct iface *i);
const char *iface_primary_name(void);
extern char g_static_resolv[4096];
extern size_t g_static_resolv_len;

/* ---- kernel network configuration (netcfg.c) -------------------------------------- */
int netcfg_init(void);
int netcfg_get_addr(const char *ifname, uint32_t *addr, uint32_t *mask);
int netcfg_set_addr(const char *ifname, uint32_t addr, uint32_t mask);
int netcfg_set_mtu(const char *ifname, int mtu);
int netcfg_get_mtu(const char *ifname);
int netcfg_up(const char *ifname);
int netcfg_route(int add, const char *ifname, uint32_t dst, uint32_t mask,
		 uint32_t gw, int metric);
/* Install / remove what a lease configures. */
void netcfg_apply_lease(struct iface *i, const struct dhcp_lease *l);
void netcfg_remove_lease(struct iface *i);
/* The kernel's DNS server for an interface (its own DHCP lease), host
 * order; 0 when none. */
uint32_t netcfg_kernel_dns(const char *ifname);
/* The kernel's own DNS server and gateway of an interface (host order). */
void netcfg_kernel_info(const char *ifname, uint32_t *dns, uint32_t *gw);
/* Program the kernel resolver (every interface) with one server. */
void netcfg_kernel_resolver(uint32_t host);

/* ---- rtnetlink (rtnl.c) ---------------------------------------------------------- */
int rtnl_open(void);
int rtnl_dump(void);
void rtnl_close(void);
/* Pure: parse one RTM_NEWLINK/DELLINK message body. 0 or -1. */
int rtnl_parse_link(const void *nlh, size_t len, struct link_info *li);
/* nl80211: 1 wireless, 0 not, -1 unknown (no nl80211 yet). */
int nl80211_is_wireless(int ifindex);
/* nl80211: the interface type of a wireless interface, -1 unknown. */
int nl80211_wifi_iftype(int ifindex);

/* ---- interfaces left alone (unmanaged.c) ---------------------------------------- */
#define UNMANAGED_MAX 32
/* Pure: interface names of the unmanaged list (one per line, '#'
 * comments, blanks trimmed, invalid names and duplicates skipped). */
int unmanaged_parse(const char *text, size_t len, char (*names)[16], int max);
/* (Re)load the list from path (missing file: empty list); the count. */
int unmanaged_load(const char *path);
int unmanaged_listed(const char *name);
/* Pure: an nl80211 interface type a station supplicant must not touch. */
int nl80211_iftype_foreign(int iftype);
/* Pure: what changes for an interface (left_alone is updated). */
#define MODE_KEEP 0
#define MODE_LEAVE 1 /* stop the supplicant and DHCP, stop reporting it */
#define MODE_TAKE 2 /* netmgrd's again: start a supplicant (Wi-Fi) */
int iface_mode_eval(int *left_alone, int listed, int foreign);
/* The list changed (SIGHUP): every interface re-evaluated. */
void iface_unmanaged_reload(void);

/* ---- DHCP I/O (dhcpio.c) ---------------------------------------------------------- */
int dhcpio_open(struct iface *i);
void dhcpio_close(struct iface *i);
extern const struct dhcp_ops g_dhcp_ops;

/* ---- Wi-Fi (wifi.c) -------------------------------------------------------------- */
struct wnet {
	struct wnet *next;
	uint8_t ssid[32];
	int ssid_len;
	int id; /* the supplicant's network id */
	int trial; /* credentials not saved yet */
};

struct wifi {
	struct iface *ifc;
	pid_t pid;
	int restarts;
	uint64_t restart_at; /* 0 = none */
	uint64_t attach_by; /* give up attaching then */
	uint64_t attach_next;
	int ctrl_fd;
	struct watch mon;
	int ready; /* attached and configured */
	int hung; /* a command timed out: killed, being restarted */
	struct wnet *nets;
	/* state */
	int wpa_completed;
	struct wpa_status st;
	int signal;
	char security[16];
	/* scan results */
	struct wpa_bss *bss;
	int nbss;
	int scan_pending;
	/* a connection attempt the user started */
	int attempt;
	uint8_t att_ssid[32];
	int att_len;
	uint64_t att_deadline;
	int att_notfound;
	int att_rejects;
	struct known_net *trial;
	int user_off; /* the user disconnected: no automatic reconnect */
	uint64_t signal_poll_at;
};

extern struct known_net *g_known;
extern struct radio_state g_radio;
extern int g_rfkill_present; /* /dev/rfkill opened */
extern int g_wifi_hard_blocked;

int wifi_create(struct iface *i);
void wifi_destroy(struct iface *i);
void wifi_tick(struct iface *i, uint64_t now);
uint64_t wifi_deadline(const struct iface *i);
void wifi_child_exited(pid_t pid, int status);
int wifi_scan(struct iface *i);
int wifi_connect(struct iface *i, const uint8_t *ssid, int ssid_len,
		 const char *password, size_t plen, const char *security,
		 int hidden, int autoconnect, const char **msg);
int wifi_disconnect(struct iface *i);
int wifi_forget(const uint8_t *ssid, int len);
int wifi_set_autoconnect(const uint8_t *ssid, int len, int on);
int wifi_set_priority(const uint8_t *ssid, int len, int prio);
void wifi_radio_changed(void); /* start/stop supplicants per g_radio */
int wifi_radio_on(void); /* the Wi-Fi radio is usable now */
struct known_net *known_find(const uint8_t *ssid, int len);
void wifi_load_known(void);
/* L2 is up (associated + authorized). */
int wifi_link_ready(const struct iface *i);
void wifi_shutdown(void);

/* ---- rfkill (rfkill.c) ---------------------------------------------------------- */
int rfkill_open(void);
/* Soft-block (1) or unblock (0) a type (1 = WLAN, 0 = all). */
int rfkill_set(int type, int block);
void rfkill_apply(void); /* make the switches match g_radio */

/* ---- clients (clients.c) --------------------------------------------------------- */
int clients_listen(const char *path);
void clients_close_all(void);
/* Push an event (payload text, lines ending in '\n'; tag 0). */
void clients_event(const char *payload, size_t len);
void event_state(const struct iface *i);
void event_simple(const char *kind, const char *iface);
void event_failed(const struct iface *i, const uint8_t *ssid, int len,
		  int reason);
void event_connected(const struct iface *i);
void event_radio(void);
void event_primary(const char *iface);
const char *radio_word(void); /* "on", "off", "hard" */

/* ---- authorization (auth.c, devd's rule) ------------------------------------------ */
int auth_console_decide(uint32_t uid, const char *console_user,
			const char *console_session, const char *peer_session);
int auth_may_modify(uint32_t uid, int32_t pid);

/* ---- requests (requests.c) ---------------------------------------------------------- */
struct client;
/* Handle one request line; the reply is written into `m' (which already
 * holds nothing).  `may' says whether changes are allowed. */
void request_handle(char *line, uint32_t uid, int32_t pid, int *subscribe,
		    struct nmp_msg *m);
/* Request parsing alone (host tests): the verb index or -1. */
int request_verb(const char *verb, int *needs_modify);

#endif
