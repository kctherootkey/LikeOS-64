/* LikeOS wireless core (cfg80211) -- internal interfaces between the core's
 * files: the registered device behind every wiphy, the BSS table entry,
 * the SME state, the event queue of full-MAC drivers, the scan request
 * wrapper, frame registrations and the calls into the driver.
 *
 * Locking (see core.c for the whole order): rtnl -> wiphy->mtx ->
 * rdev->bss_lock / rdev->mgmt_registrations_lock / wdev->event_lock /
 * rdev->wiphy_work_lock (spinlocks, leaves).  BSS IEs are RCU.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef LIKEOS_NET_WIRELESS_CORE_H
#define LIKEOS_NET_WIRELESS_CORE_H

#include <kernel/net/netlink/netlink.h>
#include <kernel/net/netlink/genetlink.h>
#include <kernel/net/netdevice.h>
#include <wl/compat.h>
#include <wl/netlink.h>
#include <net/cfg80211.h>
#include <wl/rfkill.h>

#ifndef memzero_explicit
static inline void cfg80211_memzero_explicit(void *s, size_t n)
{
	memset(s, 0, n);
	__asm__ volatile("" : : "r"(s) : "memory");
}
#define memzero_explicit(s, n) cfg80211_memzero_explicit((s), (n))
#endif

#define WIPHY_IDX_INVALID -1
#define PHY_NAME "phy"
#ifndef rcu_dereference_rtnl
#define rcu_dereference_rtnl(p) rcu_dereference_check(p, rtnl_is_locked())
#endif

/* ---- the registered device ---- */

struct cfg80211_scan_request_int {
	struct cfg80211_scan_info info;
	bool notified;
	bool driver_owns; /* handed to the driver, not reported done yet */
	bool stale; /* over for the core: the driver's report frees it */
	/* must be last: the channel array follows */
	struct cfg80211_scan_request req;
};

struct cfg80211_registered_device {
	const struct cfg80211_ops *ops;
	struct list_head list; /* cfg80211_rdev_list, rtnl */

	/* rfkill */
	struct rfkill_ops rfkill_ops;
	struct work_struct rfkill_block;

	/* regulatory: what the driver asked for (self-managed), the country
	 * the APs we see advertise */
	const struct ieee80211_regdomain *requested_regd;
	char country_ie_alpha2[2];
	enum environment_cap env;

	int wiphy_idx;
	int devlist_generation; /* rtnl */
	u32 wdev_id; /* rtnl */
	int opencount; /* running interfaces, wiphy lock */
	int num_running_ifaces;
	int num_running_monitor_ifaces;
	u64 cookie_counter; /* wiphy lock */

	/* scanning and the BSS table */
	spinlock_t bss_lock;
	struct list_head bss_list;
	u32 bss_generation;
	u32 bss_entries;
	struct cfg80211_scan_request_int *scan_req; /* wiphy lock */
	/* the part of a split scan the driver works on (else NULL) */
	struct cfg80211_scan_request_int *int_scan_req;
	sk_buff_t *scan_msg;
	struct list_head sched_scan_req_list; /* wiphy lock */
	struct wiphy_work scan_done_wk;
	struct wiphy_work sched_scan_stop_wk;
	struct work_struct sched_scan_res_wk;

	/* the request being served (vendor/testmode replies) */
	struct genl_info *cur_cmd_info;

	struct work_struct conn_work; /* SME steps */
	struct work_struct event_work; /* full-MAC event queue */
	struct work_struct destroy_work; /* owned interfaces of dead sockets */
	struct wiphy_work reg_check_chans_wk; /* regulatory enforcement */
	struct work_struct reg_leave_nan_wk; /* ... of NAN (rtnl) */
	struct work_struct mgmt_registrations_update_wk;
	spinlock_t mgmt_registrations_lock;

	struct list_head beacon_registrations;
	spinlock_t beacon_registrations_lock;

	/* netlink port that started a critical protocol window (0: none) */
	u32 crit_proto_nlportid;

	/* wiphy work */
	struct work_struct wiphy_work;
	struct list_head wiphy_work_list;
	spinlock_t wiphy_work_lock;
	bool suspended;

	/* must be last: wiphy_priv() follows it */
	struct wiphy wiphy __aligned(NETDEV_ALIGN);
};

static inline struct cfg80211_registered_device *
wiphy_to_rdev(struct wiphy *wiphy)
{
	BUG_ON(!wiphy);
	return container_of(wiphy, struct cfg80211_registered_device, wiphy);
}

static inline bool cfg80211_has_monitors_only(struct cfg80211_registered_device *rdev)
{
	lockdep_assert_wiphy(&rdev->wiphy);
	return rdev->num_running_ifaces == rdev->num_running_monitor_ifaces &&
	       rdev->num_running_ifaces > 0;
}

extern struct list_head cfg80211_rdev_list;
extern int cfg80211_rdev_list_generation;
extern struct workqueue_struct *cfg80211_wq;

struct cfg80211_registered_device *cfg80211_rdev_by_wiphy_idx(int wiphy_idx);
int get_wiphy_idx(struct wiphy *wiphy);
struct wiphy *wiphy_idx_to_wiphy(int wiphy_idx);

static inline u64 cfg80211_assign_cookie(struct cfg80211_registered_device *rdev)
{
	u64 r = ++rdev->cookie_counter;

	if (WARN_ON(r == 0))
		r = ++rdev->cookie_counter;
	return r;
}

/* ---- BSS table entries ---- */

struct cfg80211_internal_bss {
	struct list_head list; /* rdev->bss_list */
	struct list_head hidden_list; /* hidden-SSID entries of one beacon */
	unsigned long ts; /* jiffies of the last update */
	unsigned long refcount; /* bss_lock */
	atomic_t hold; /* connected/connecting: never expires */
	u64 parent_tsf;
	u8 parent_bssid[ETH_ALEN] __aligned(2);
	u8 ts_set;
	/* must be last: the driver's bss_priv follows pub */
	struct cfg80211_bss pub;
};

static inline struct cfg80211_internal_bss *bss_from_pub(struct cfg80211_bss *pub)
{
	return container_of(pub, struct cfg80211_internal_bss, pub);
}

static inline void cfg80211_hold_bss(struct cfg80211_internal_bss *bss)
{
	atomic_inc(&bss->hold);
	if (bss->pub.transmitted_bss)
		atomic_inc(&bss_from_pub(bss->pub.transmitted_bss)->hold);
}

static inline void cfg80211_unhold_bss(struct cfg80211_internal_bss *bss)
{
	int r = atomic_dec_return(&bss->hold);

	WARN_ON(r < 0);
	if (bss->pub.transmitted_bss) {
		r = atomic_dec_return(&bss_from_pub(bss->pub.transmitted_bss)->hold);
		WARN_ON(r < 0);
	}
}

#define IEEE80211_SCAN_RESULT_EXPIRE (30 * HZ)
#define CFG80211_MAX_BSS_ENTRIES 1000

void cfg80211_bss_init(struct cfg80211_registered_device *rdev);
void cfg80211_set_mandatory_flags_band(struct ieee80211_supported_band *sband);
void cfg80211_bss_age(struct cfg80211_registered_device *rdev,
		      unsigned long age_secs);
void cfg80211_bss_expire(struct cfg80211_registered_device *rdev);
void cfg80211_bss_flush_all(struct cfg80211_registered_device *rdev);
void cfg80211_scan_done_wk(struct wiphy *wiphy, struct wiphy_work *wk);
void ___cfg80211_scan_done(struct cfg80211_registered_device *rdev, bool send);
/* Start rdev->scan_req; on an error it stays the caller's to free. */
int cfg80211_scan(struct cfg80211_registered_device *rdev);
void cfg80211_sched_scan_results_wk(struct work_struct *work);
void cfg80211_sched_scan_stop_wk(struct wiphy *wiphy, struct wiphy_work *wk);
int cfg80211_stop_sched_scan_req(struct cfg80211_registered_device *rdev,
				 struct cfg80211_sched_scan_request *req,
				 bool driver_initiated);
int __cfg80211_stop_sched_scan(struct cfg80211_registered_device *rdev,
			       u64 reqid, bool driver_initiated);
void cfg80211_add_sched_scan_req(struct cfg80211_registered_device *rdev,
				 struct cfg80211_sched_scan_request *req);
int cfg80211_sched_scan_req_possible(struct cfg80211_registered_device *rdev,
				     bool want_multi);
struct cfg80211_sched_scan_request *
cfg80211_find_sched_scan_req(struct cfg80211_registered_device *rdev, u64 reqid);
void cfg80211_scan_abort_wdev(struct cfg80211_registered_device *rdev,
			      struct wireless_dev *wdev);
/* Iterate the table under bss_lock (nl80211 dumps). */
int cfg80211_bss_dump_count(struct cfg80211_registered_device *rdev);

/* ---- SME / MLME ---- */

enum cfg80211_event_type {
	EVENT_CONNECT_RESULT,
	EVENT_ROAMED,
	EVENT_DISCONNECTED,
	EVENT_IBSS_JOINED,
	EVENT_STOPPED,
	EVENT_PORT_AUTHORIZED,
};

struct cfg80211_event {
	struct list_head list;
	enum cfg80211_event_type type;
	union {
		struct cfg80211_connect_resp_params cr;
		struct cfg80211_roam_info rm;
		struct {
			const u8 *ie;
			size_t ie_len;
			u16 reason;
			bool locally_generated;
		} dc;
		struct {
			u8 bssid[ETH_ALEN];
			struct ieee80211_channel *channel;
		} ij;
		struct {
			u8 peer_addr[ETH_ALEN];
			const u8 *td_bitmap;
			u8 td_bitmap_len;
		} pa;
	};
};

struct cfg80211_cached_keys {
	struct key_params params[4];
	u8 data[4][WLAN_KEY_LEN_WEP104];
	int def;
};

enum cfg80211_chan_mode {
	CHAN_MODE_UNDEFINED,
	CHAN_MODE_SHARED,
	CHAN_MODE_EXCLUSIVE,
};

struct cfg80211_beacon_registration {
	struct list_head list;
	u32 nlportid;
};

struct cfg80211_cqm_config {
	struct rcu_head rcu_head;
	u32 rssi_hyst;
	s32 last_rssi_event_value;
	enum nl80211_cqm_rssi_threshold_event last_rssi_event_type;
	bool use_range_api;
	int n_rssi_thresholds;
	s32 rssi_thresholds[] __counted_by(n_rssi_thresholds);
};

void cfg80211_cqm_rssi_notify_work(struct wiphy *wiphy, struct wiphy_work *work);
void cfg80211_cqm_config_free(struct wireless_dev *wdev);

void cfg80211_destroy_ifaces(struct cfg80211_registered_device *rdev);

/* mlme.c */
int cfg80211_mlme_auth(struct cfg80211_registered_device *rdev,
		       struct net_device *dev,
		       struct cfg80211_auth_request *req);
int cfg80211_mlme_assoc(struct cfg80211_registered_device *rdev,
			struct net_device *dev,
			struct cfg80211_assoc_request *req,
			struct netlink_ext_ack *extack);
int cfg80211_mlme_deauth(struct cfg80211_registered_device *rdev,
			 struct net_device *dev, const u8 *bssid,
			 const u8 *ie, int ie_len, u16 reason,
			 bool local_state_change);
int cfg80211_mlme_disassoc(struct cfg80211_registered_device *rdev,
			   struct net_device *dev, const u8 *ap_addr,
			   const u8 *ie, int ie_len, u16 reason,
			   bool local_state_change);
void cfg80211_mlme_down(struct cfg80211_registered_device *rdev,
			struct net_device *dev);
int cfg80211_mlme_register_mgmt(struct wireless_dev *wdev, u32 snd_pid,
				u16 frame_type, const u8 *match_data,
				int match_len, bool multicast_rx,
				struct netlink_ext_ack *extack);
void cfg80211_mgmt_registrations_update_wk(struct work_struct *wk);
void cfg80211_mlme_unregister_socket(struct wireless_dev *wdev, u32 nlpid);
void cfg80211_mlme_purge_registrations(struct wireless_dev *wdev);
int cfg80211_mlme_mgmt_tx(struct cfg80211_registered_device *rdev,
			  struct wireless_dev *wdev,
			  struct cfg80211_mgmt_tx_params *params, u64 *cookie);
void cfg80211_oper_and_ht_capa(struct ieee80211_ht_cap *ht_capa,
			       const struct ieee80211_ht_cap *ht_capa_mask);
void cfg80211_oper_and_vht_capa(struct ieee80211_vht_cap *vht_capa,
				const struct ieee80211_vht_cap *vht_capa_mask);

/* sme.c */
int cfg80211_connect(struct cfg80211_registered_device *rdev,
		     struct net_device *dev,
		     struct cfg80211_connect_params *connect,
		     struct cfg80211_cached_keys *connkeys,
		     const u8 *prev_bssid);
void __cfg80211_connect_result(struct net_device *dev,
			       struct cfg80211_connect_resp_params *params,
			       bool wextev);
void __cfg80211_disconnected(struct net_device *dev, const u8 *ie,
			     size_t ie_len, u16 reason, bool from_ap);
int cfg80211_disconnect(struct cfg80211_registered_device *rdev,
			struct net_device *dev, u16 reason, bool wextev);
void __cfg80211_roamed(struct wireless_dev *wdev,
		       struct cfg80211_roam_info *info);
void __cfg80211_port_authorized(struct wireless_dev *wdev, const u8 *peer_addr,
				const u8 *td_bitmap, u8 td_bitmap_len);
void cfg80211_conn_work(struct work_struct *work);
void cfg80211_sme_scan_done(struct net_device *dev);
bool cfg80211_sme_rx_assoc_resp(struct wireless_dev *wdev, u16 status);
void cfg80211_sme_rx_auth(struct wireless_dev *wdev, const u8 *buf, size_t len);
void cfg80211_sme_disassoc(struct wireless_dev *wdev);
void cfg80211_sme_deauth(struct wireless_dev *wdev);
void cfg80211_sme_auth_timeout(struct wireless_dev *wdev);
void cfg80211_sme_assoc_timeout(struct wireless_dev *wdev);
void cfg80211_sme_abandon_assoc(struct wireless_dev *wdev);
void cfg80211_autodisconnect_wk(struct wiphy *wiphy, struct wiphy_work *work);
void cfg80211_process_wdev_events(struct wireless_dev *wdev);
void cfg80211_process_rdev_events(struct cfg80211_registered_device *rdev);
void cfg80211_connect_keys_free(struct cfg80211_cached_keys *keys);
void cfg80211_upload_connect_keys(struct wireless_dev *wdev);

/* core.c */
void cfg80211_leave(struct cfg80211_registered_device *rdev,
		    struct wireless_dev *wdev);
void cfg80211_leave_locked(struct cfg80211_registered_device *rdev,
			   struct wireless_dev *wdev, int link_id);
void cfg80211_sme_init(void);
void cfg80211_stop_p2p_device(struct cfg80211_registered_device *rdev,
			      struct wireless_dev *wdev);
int cfg80211_switch_netns(struct cfg80211_registered_device *rdev, void *net);
int cfg80211_dev_rename(struct cfg80211_registered_device *rdev,
			const char *newname);
void cfg80211_update_iface_num(struct cfg80211_registered_device *rdev,
			       enum nl80211_iftype iftype, int num);
void cfg80211_init_wdev(struct wireless_dev *wdev);
void cfg80211_register_wdev(struct cfg80211_registered_device *rdev,
			    struct wireless_dev *wdev);
int cfg80211_change_iface(struct cfg80211_registered_device *rdev,
			  struct net_device *dev, enum nl80211_iftype ntype,
			  struct vif_params *params);
void cfg80211_process_wiphy_works(struct cfg80211_registered_device *rdev,
				  struct wiphy_work *end);
void cfg80211_rdev_free_wowlan(struct cfg80211_registered_device *rdev);
int cfg80211_stop_ap(struct cfg80211_registered_device *rdev,
		     struct net_device *dev, int link_id, bool notify);
int cfg80211_leave_ibss(struct cfg80211_registered_device *rdev,
			struct net_device *dev, bool nowext);
void cfg80211_rfkill_block_work(struct work_struct *work);

/* util.c */
int cfg80211_validate_key_settings(struct cfg80211_registered_device *rdev,
				   struct key_params *params, int key_idx,
				   bool pairwise, const u8 *mac_addr);
int cfg80211_validate_beacon_int(struct cfg80211_registered_device *rdev,
				 enum nl80211_iftype iftype, u32 beacon_int);
int ieee80211_get_ratemask(struct ieee80211_supported_band *sband,
			   const u8 *rates, unsigned int n_rates,
			   u32 *mask);
bool cfg80211_does_bw_fit_range(const struct ieee80211_freq_range *freq_range,
				u32 center_freq_khz, u32 bw_khz);
int cfg80211_get_iftype_combinations_num(struct wiphy *wiphy);
bool cfg80211_wdev_on_sub_chan(struct wireless_dev *wdev,
			       struct ieee80211_channel *chan, bool primary_only);
void cfg80211_set_dfs_state(struct wiphy *wiphy,
			    const struct cfg80211_chan_def *chandef,
			    enum nl80211_dfs_state dfs_state);
bool cfg80211_is_sub_chan(struct cfg80211_chan_def *chandef,
			  struct ieee80211_channel *chan, bool primary_only);
bool cfg80211_beaconing_iface_active(struct wireless_dev *wdev);
bool cfg80211_any_wiphy_oper_chan(struct wiphy *wiphy,
				  struct ieee80211_channel *chan);
int cfg80211_chandef_dfs_required_full(struct wiphy *wiphy,
				       const struct cfg80211_chan_def *chandef,
				       enum nl80211_iftype iftype);
bool cfg80211_chandef_usable_internal(struct wiphy *wiphy,
				      const struct cfg80211_chan_def *chandef,
				      u32 prohibited_flags);

/* chan.c */
struct cfg80211_chan_check;
bool cfg80211_reg_can_beacon_int(struct wiphy *wiphy,
				 struct cfg80211_chan_def *chandef,
				 enum nl80211_iftype iftype, bool check_no_ir);
bool cfg80211_chandef_identical_or_compatible(const struct cfg80211_chan_def *a,
					      const struct cfg80211_chan_def *b);

/* rfkill.c */
void rfkill_core_init(void);
void cfg80211_rfkill_init_rdev(struct cfg80211_registered_device *rdev);

/* ---- driver calls (thin wrappers, the wiphy lock as the design says) ---- */

#define rdev_has_op(rdev, op) ((rdev)->ops->op != NULL)

static inline int rdev_set_wakeup(struct cfg80211_registered_device *rdev,
				  bool enabled)
{
	if (rdev->ops->set_wakeup)
		rdev->ops->set_wakeup(&rdev->wiphy, enabled);
	return 0;
}

static inline void rdev_rfkill_poll(struct cfg80211_registered_device *rdev)
{
	if (rdev->ops->rfkill_poll)
		rdev->ops->rfkill_poll(&rdev->wiphy);
}

#endif /* LIKEOS_NET_WIRELESS_CORE_H */
