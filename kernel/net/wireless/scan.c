/* LikeOS wireless core -- scanning and the BSS table.
 *
 * Every beacon and probe response a driver reports (cfg80211_inform_bss_*)
 * becomes or updates an entry of its wiphy's BSS table: BSSID, channel,
 * signal, capability, beacon interval, and two IE sets -- the beacon's and
 * the probe response's -- of which `ies' is the probe response's when
 * there is one.  An AP hiding its SSID beacons with an empty (or zeroed)
 * SSID; probe responses carry the real one: those entries are kept apart
 * but linked to the beacon entry (hidden_beacon_bss), share its beacon IEs
 * and get updated with them.  A Multiple-BSSID element (Wi-Fi 6 APs
 * announce several networks in one beacon) gives each non-transmitted
 * network its own entry, its IEs merged from the frame and its profile,
 * linked to the transmitting one.
 *
 * Entries live while they are seen: one not updated for 30 seconds goes
 * when a scan completes, unless an interface is connected (or
 * connecting) to it (`hold').  The table is capped at 1000 entries; when
 * full, the oldest unheld entry makes room.  Entries are refcounted under
 * rdev->bss_lock (the table's count is one of them); the IE sets are
 * RCU objects, replaced whole and freed after a grace period, so readers
 * use rcu_read_lock().
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "core.h"
#include <wl/crc32.h>
#include "reg.h"
#include "nl80211_events.h"

#define BSS_CMP_REGULAR 0
#define NL80211_BSS_USE_FOR_ALL \
	(NL80211_BSS_USE_FOR_NORMAL | NL80211_BSS_USE_FOR_MLD_LINK)
#define BSS_CMP_HIDE_ZLEN 1
#define BSS_CMP_HIDE_NUL 2

static unsigned int bss_entries_limit = CFG80211_MAX_BSS_ENTRIES;

/* ---- counts ---- */

static void bss_free(struct cfg80211_internal_bss *bss)
{
	const struct cfg80211_bss_ies *ies;

	ies = rcu_access_pointer(bss->pub.beacon_ies);
	if (ies && !bss->pub.hidden_beacon_bss)
		kfree_rcu((struct cfg80211_bss_ies *)ies, rcu_head);
	ies = rcu_access_pointer(bss->pub.proberesp_ies);
	if (ies)
		kfree_rcu((struct cfg80211_bss_ies *)ies, rcu_head);
	/* a hidden-SSID entry linked to the beacon entry, a non-transmitted
	 * entry to its transmitter: those were let go already */
	kfree(bss);
}

static void bss_ref_get(struct cfg80211_registered_device *rdev,
			struct cfg80211_internal_bss *bss)
{
	lockdep_assert_held(&rdev->bss_lock);
	bss->refcount++;
	if (bss->pub.hidden_beacon_bss)
		bss_from_pub(bss->pub.hidden_beacon_bss)->refcount++;
	if (bss->pub.transmitted_bss)
		bss_from_pub(bss->pub.transmitted_bss)->refcount++;
}

static void bss_ref_put(struct cfg80211_registered_device *rdev,
			struct cfg80211_internal_bss *bss)
{
	lockdep_assert_held(&rdev->bss_lock);
	if (bss->pub.hidden_beacon_bss) {
		struct cfg80211_internal_bss *hbss =
			bss_from_pub(bss->pub.hidden_beacon_bss);

		hbss->refcount--;
		if (hbss->refcount == 0)
			bss_free(hbss);
	}
	if (bss->pub.transmitted_bss) {
		struct cfg80211_internal_bss *tbss =
			bss_from_pub(bss->pub.transmitted_bss);

		tbss->refcount--;
		if (tbss->refcount == 0)
			bss_free(tbss);
	}
	bss->refcount--;
	if (bss->refcount == 0)
		bss_free(bss);
}

/* Off the table (bss_lock held).  True when it was on it.  A hidden-SSID
 * beacon entry stays while probe-response entries are linked to it (they
 * share its beacon IEs); a non-transmitted entry keeps its transmitter in
 * memory through its count on it. */
static bool __cfg80211_unlink_bss(struct cfg80211_registered_device *rdev,
				  struct cfg80211_internal_bss *bss)
{
	lockdep_assert_held(&rdev->bss_lock);
	if (list_empty(&bss->list))
		return false;
	if (!list_empty(&bss->hidden_list)) {
		if (!bss->pub.hidden_beacon_bss)
			return false;
		list_del_init(&bss->hidden_list);
	}
	list_del_init(&bss->list);
	list_del_init(&bss->pub.nontrans_list);
	rdev->bss_entries--;
	WARN_ONCE((rdev->bss_entries == 0) ^ list_empty(&rdev->bss_list),
		  "rdev bss entries[%u]/list[empty:%d] corruption\n",
		  rdev->bss_entries, list_empty(&rdev->bss_list));
	bss_ref_put(rdev, bss);
	return true;
}

void cfg80211_bss_init(struct cfg80211_registered_device *rdev)
{
	(void)rdev;
}

static void __cfg80211_bss_expire(struct cfg80211_registered_device *rdev,
				  unsigned long expire_time)
{
	struct cfg80211_internal_bss *bss, *tmp;
	bool expired = false;

	lockdep_assert_held(&rdev->bss_lock);
	list_for_each_entry_safe(bss, tmp, &rdev->bss_list, list) {
		if (atomic_read(&bss->hold))
			continue;
		if (!time_after(expire_time, bss->ts))
			continue;
		if (__cfg80211_unlink_bss(rdev, bss))
			expired = true;
	}
	if (expired)
		rdev->bss_generation++;
}

void cfg80211_bss_expire(struct cfg80211_registered_device *rdev)
{
	spin_lock_bh(&rdev->bss_lock);
	__cfg80211_bss_expire(rdev, jiffies - IEEE80211_SCAN_RESULT_EXPIRE);
	spin_unlock_bh(&rdev->bss_lock);
}

void cfg80211_bss_age(struct cfg80211_registered_device *rdev,
		      unsigned long age_secs)
{
	struct cfg80211_internal_bss *bss;
	unsigned long age_jiffies = msecs_to_jiffies(age_secs * MSEC_PER_SEC);

	spin_lock_bh(&rdev->bss_lock);
	list_for_each_entry(bss, &rdev->bss_list, list)
		bss->ts -= age_jiffies;
	spin_unlock_bh(&rdev->bss_lock);
}

/* Make room: the oldest entry nobody holds (bss_lock held). */
static bool cfg80211_bss_expire_oldest(struct cfg80211_registered_device *rdev)
{
	struct cfg80211_internal_bss *bss, *oldest = NULL;

	lockdep_assert_held(&rdev->bss_lock);
	list_for_each_entry(bss, &rdev->bss_list, list) {
		if (atomic_read(&bss->hold))
			continue;
		/* a hidden beacon entry with linked probe responses stays */
		if (!list_empty(&bss->hidden_list) && !bss->pub.hidden_beacon_bss)
			continue;
		/* the non-transmitted ones go with their transmitter */
		if (bss->pub.transmitted_bss)
			continue;
		if (oldest && time_before(oldest->ts, bss->ts))
			continue;
		oldest = bss;
	}
	if (WARN_ON(!oldest))
		return false;
	return __cfg80211_unlink_bss(rdev, oldest);
}

void cfg80211_bss_flush_all(struct cfg80211_registered_device *rdev)
{
	struct cfg80211_internal_bss *bss, *tmp;

	spin_lock_bh(&rdev->bss_lock);
	/* probe-response entries first, then the hidden beacon entries
	 * they were linked to; entries somebody still counts on stay in
	 * memory until the last put */
	list_for_each_entry_safe(bss, tmp, &rdev->bss_list, list)
		if (bss->pub.hidden_beacon_bss)
			__cfg80211_unlink_bss(rdev, bss);
	list_for_each_entry_safe(bss, tmp, &rdev->bss_list, list)
		__cfg80211_unlink_bss(rdev, bss);
	WARN_ON(!list_empty(&rdev->bss_list));
	rdev->bss_generation++;
	spin_unlock_bh(&rdev->bss_lock);
}

void cfg80211_bss_flush(struct wiphy *wiphy)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);

	spin_lock_bh(&rdev->bss_lock);
	__cfg80211_bss_expire(rdev, jiffies);
	spin_unlock_bh(&rdev->bss_lock);
}

void cfg80211_ref_bss(struct wiphy *wiphy, struct cfg80211_bss *pub)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);

	if (!pub)
		return;
	spin_lock_bh(&rdev->bss_lock);
	bss_ref_get(rdev, bss_from_pub(pub));
	spin_unlock_bh(&rdev->bss_lock);
}

void cfg80211_put_bss(struct wiphy *wiphy, struct cfg80211_bss *pub)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);

	if (!pub)
		return;
	spin_lock_bh(&rdev->bss_lock);
	bss_ref_put(rdev, bss_from_pub(pub));
	spin_unlock_bh(&rdev->bss_lock);
}

void cfg80211_unlink_bss(struct wiphy *wiphy, struct cfg80211_bss *pub)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct cfg80211_internal_bss *bss;

	if (WARN_ON(!pub))
		return;
	bss = bss_from_pub(pub);
	spin_lock_bh(&rdev->bss_lock);
	if (!list_empty(&bss->list)) {
		struct cfg80211_bss *nt, *tmp;

		list_for_each_entry_safe(nt, tmp, &bss->pub.nontrans_list,
					 nontrans_list)
			if (__cfg80211_unlink_bss(rdev, bss_from_pub(nt)))
				rdev->bss_generation++;
		if (__cfg80211_unlink_bss(rdev, bss))
			rdev->bss_generation++;
	}
	spin_unlock_bh(&rdev->bss_lock);
}

void cfg80211_bss_iter(struct wiphy *wiphy, struct cfg80211_chan_def *chandef,
		       void (*iter)(struct wiphy *wiphy, struct cfg80211_bss *bss,
				    void *data),
		       void *iter_data)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct cfg80211_internal_bss *bss;

	spin_lock_bh(&rdev->bss_lock);
	list_for_each_entry(bss, &rdev->bss_list, list) {
		if (!chandef || cfg80211_is_sub_chan(chandef, bss->pub.channel,
						     false))
			iter(wiphy, &bss->pub, iter_data);
	}
	spin_unlock_bh(&rdev->bss_lock);
}

int cfg80211_bss_dump_count(struct cfg80211_registered_device *rdev)
{
	int n;

	spin_lock_bh(&rdev->bss_lock);
	n = (int)rdev->bss_entries;
	spin_unlock_bh(&rdev->bss_lock);
	return n;
}

/* ---- element helpers ---- */

const struct element *ieee80211_bss_get_elem(struct cfg80211_bss *bss, u8 id)
{
	const struct cfg80211_bss_ies *ies;

	ies = rcu_dereference(bss->ies);
	if (!ies)
		return NULL;
	return cfg80211_find_elem(id, ies->data, ies->len);
}

int cfg80211_get_ies_channel_number(const u8 *ie, size_t ielen,
				    enum nl80211_band band)
{
	const struct element *tmp;

	if (band == NL80211_BAND_6GHZ) {
		const struct ieee80211_he_operation *he_oper;
		const struct ieee80211_he_6ghz_oper *he_6ghz_oper;

		tmp = cfg80211_find_ext_elem(WLAN_EID_EXT_HE_OPERATION, ie,
					     (int)ielen);
		if (tmp && tmp->datalen >= sizeof(*he_oper) + 1 &&
		    tmp->datalen >= ieee80211_he_oper_size(&tmp->data[1])) {
			he_oper = (const void *)&tmp->data[1];
			he_6ghz_oper = ieee80211_he_6ghz_oper(he_oper);
			if (!he_6ghz_oper)
				return -1;
			return he_6ghz_oper->primary;
		}
		return -1;
	}
	if (band == NL80211_BAND_S1GHZ)
		return -1;
	tmp = cfg80211_find_elem(WLAN_EID_DS_PARAMS, ie, (int)ielen);
	if (tmp && tmp->datalen == 1)
		return tmp->data[0];
	tmp = cfg80211_find_elem(WLAN_EID_HT_OPERATION, ie, (int)ielen);
	if (tmp && tmp->datalen >= sizeof(struct ieee80211_ht_operation)) {
		const struct ieee80211_ht_operation *htop = (const void *)tmp->data;

		return htop->primary_chan;
	}
	return -1;
}

/* The channel a frame really belongs to: the one its elements name (a
 * beacon may be heard on a neighbouring channel).  NULL: drop it (named
 * channel unknown or disabled). */
static struct ieee80211_channel *
cfg80211_get_bss_channel(struct wiphy *wiphy, const u8 *ie, size_t ielen,
			 struct ieee80211_channel *channel)
{
	struct ieee80211_channel *alt;
	int channel_number;
	u32 freq;

	if (channel->band == NL80211_BAND_S1GHZ)
		return channel;
	channel_number = cfg80211_get_ies_channel_number(ie, ielen,
							 channel->band);
	if (channel_number < 0)
		return channel; /* no information: where it was heard */
	freq = ieee80211_channel_to_freq_khz(channel_number, channel->band);
	if (freq == ieee80211_channel_to_khz(channel))
		return channel;
	alt = ieee80211_get_channel_khz(wiphy, freq);
	if (!alt) {
		/* a 2.4 GHz frame from a channel we do not know (another
		 * region): keep the receive channel; 5/6 GHz: drop */
		if (channel->band == NL80211_BAND_2GHZ)
			return channel;
		return NULL;
	}
	if (alt->flags & IEEE80211_CHAN_DISABLED)
		return NULL;
	return alt;
}

bool cfg80211_is_element_inherited(const struct element *elem,
				   const struct element *non_inherit_elem)
{
	u8 id_len, ext_id_len, i, loop_len, id;
	const u8 *list;

	if (elem->id == WLAN_EID_MULTIPLE_BSSID)
		return false;
	if (elem->id == WLAN_EID_EXTENSION && elem->datalen > 1 &&
	    elem->data[0] == WLAN_EID_EXT_EHT_MULTI_LINK)
		return false;
	if (!non_inherit_elem || non_inherit_elem->datalen < 2)
		return true;
	/* the element body (after its extension id): a list of element
	 * ids and a list of extension ids, each with its length first */
	id_len = non_inherit_elem->data[1];
	if (non_inherit_elem->datalen < 3 + id_len)
		return true;
	ext_id_len = non_inherit_elem->data[2 + id_len];
	if (non_inherit_elem->datalen < 3 + id_len + ext_id_len)
		return true;
	if (elem->id == WLAN_EID_EXTENSION) {
		if (!ext_id_len || elem->datalen < 1)
			return true;
		loop_len = ext_id_len;
		list = &non_inherit_elem->data[3 + id_len];
		id = elem->data[0];
	} else {
		if (!id_len)
			return true;
		loop_len = id_len;
		list = &non_inherit_elem->data[2];
		id = elem->id;
	}
	for (i = 0; i < loop_len; i++)
		if (list[i] == id)
			return false;
	return true;
}

/* Copy `src' to `dst' if it fits: the bytes written, 0 otherwise. */
static size_t copy_elem(u8 *dst, size_t pos, size_t max, const struct element *e)
{
	size_t n = sizeof(*e) + e->datalen;

	if (pos + n > max)
		return 0;
	memcpy(dst + pos, e, n);
	return n;
}

size_t cfg80211_merge_profile(const u8 *ie, size_t ielen,
			      const struct element *mbssid_elem,
			      const struct element *sub_elem,
			      u8 *merged_ie, size_t max_copy_len)
{
	size_t copied_len = 0;
	const struct element *elem, *sub, *non_inherit;
	const u8 *sub_data = sub_elem->data;
	size_t sub_len = sub_elem->datalen;

	(void)mbssid_elem;
	non_inherit = cfg80211_find_ext_elem(WLAN_EID_EXT_NON_INHERITANCE,
					     sub_data, (int)sub_len);
	/* the frame's elements, each replaced by the profile's own of the
	 * same id, minus the ones the profile does not inherit */
	for_each_element(elem, ie, ielen) {
		bool replaced = false;

		if (elem->id == WLAN_EID_SSID || elem->id == WLAN_EID_FRAGMENT)
			continue; /* the profile has its own SSID */
		for_each_element(sub, sub_data, sub_len) {
			if (sub->id != elem->id)
				continue;
			if (elem->id == WLAN_EID_EXTENSION &&
			    (!elem->datalen || !sub->datalen ||
			     elem->data[0] != sub->data[0]))
				continue;
			if (elem->id == WLAN_EID_VENDOR_SPECIFIC &&
			    (elem->datalen < 4 || sub->datalen < 4 ||
			     memcmp(elem->data, sub->data, 4)))
				continue;
			replaced = true;
			break;
		}
		if (replaced)
			continue; /* copied with the profile below */
		if (!cfg80211_is_element_inherited(elem, non_inherit))
			continue;
		copied_len += copy_elem(merged_ie, copied_len, max_copy_len, elem);
	}
	/* then the profile's own elements (not its bookkeeping ones) */
	for_each_element(sub, sub_data, sub_len) {
		if (sub->id == WLAN_EID_NON_TX_BSSID_CAP ||
		    sub->id == WLAN_EID_MULTI_BSSID_IDX)
			continue;
		if (sub->id == WLAN_EID_EXTENSION && sub->datalen &&
		    sub->data[0] == WLAN_EID_EXT_NON_INHERITANCE)
			continue;
		copied_len += copy_elem(merged_ie, copied_len, max_copy_len, sub);
	}
	return copied_len;
}

/* ---- inserting ---- */

static bool is_bss(struct cfg80211_bss *a, const u8 *bssid, const u8 *ssid,
		   size_t ssid_len)
{
	const struct cfg80211_bss_ies *ies;
	const struct element *ssid_elem;

	if (bssid && !ether_addr_equal(a->bssid, bssid))
		return false;
	if (!ssid)
		return true;
	ies = rcu_access_pointer(a->ies);
	if (!ies)
		return false;
	ssid_elem = cfg80211_find_elem(WLAN_EID_SSID, ies->data, ies->len);
	if (!ssid_elem)
		return false;
	if (ssid_elem->datalen != ssid_len)
		return false;
	return memcmp(ssid_elem->data, ssid, ssid_len) == 0;
}

static int cmp_ies(u8 num, const u8 *ies1, int len1, const u8 *ies2, int len2)
{
	const struct element *ie1 = cfg80211_find_elem(num, ies1, len1);
	const struct element *ie2 = cfg80211_find_elem(num, ies2, len2);

	/* equal if both missing */
	if (!ie1 && !ie2)
		return 0;
	/* sort missing IE before (left of) present IE */
	if (!ie1)
		return -1;
	if (!ie2)
		return 1;
	/* sort by length first, then by contents */
	if (ie1->datalen != ie2->datalen)
		return ie2->datalen - ie1->datalen;
	return memcmp(ie1->data, ie2->data, ie1->datalen);
}

static int cmp_bss(struct cfg80211_bss *a, struct cfg80211_bss *b, int mode)
{
	const struct cfg80211_bss_ies *a_ies, *b_ies;
	const struct element *ie1, *ie2;
	int r, i;

	if (a->channel != b->channel)
		return (int)ieee80211_channel_to_khz(b->channel) -
		       (int)ieee80211_channel_to_khz(a->channel);
	a_ies = rcu_access_pointer(a->ies);
	if (!a_ies)
		return -1;
	b_ies = rcu_access_pointer(b->ies);
	if (!b_ies)
		return 1;
	if (WLAN_CAPABILITY_IS_STA_BSS(a->capability)) {
		r = cmp_ies(WLAN_EID_MESH_ID, a_ies->data, a_ies->len,
			    b_ies->data, b_ies->len);
		if (r)
			return r;
		r = cmp_ies(WLAN_EID_MESH_CONFIG, a_ies->data, a_ies->len,
			    b_ies->data, b_ies->len);
		if (r)
			return r;
	}
	r = memcmp(a->bssid, b->bssid, sizeof(a->bssid));
	if (r)
		return r;
	ie1 = cfg80211_find_elem(WLAN_EID_SSID, a_ies->data, a_ies->len);
	ie2 = cfg80211_find_elem(WLAN_EID_SSID, b_ies->data, b_ies->len);
	if (!ie1 && !ie2)
		return 0;
	/* "hidden" comparisons: `a' a beacon with an empty/zeroed SSID,
	 * `b' a probe response with the real one */
	if (!ie1 || !ie2)
		return (mode == BSS_CMP_REGULAR) ? (ie1 ? 1 : -1) :
		       (ie1 ? 1 : 0);
	if (mode == BSS_CMP_HIDE_ZLEN)
		return ie1->datalen == 0 ? 0 : 1;
	if (mode == BSS_CMP_HIDE_NUL) {
		if (ie1->datalen != ie2->datalen)
			return ie1->datalen - ie2->datalen;
		for (i = 0; i < ie1->datalen; i++)
			if (ie1->data[i])
				return 1;
		return 0;
	}
	if (ie1->datalen != ie2->datalen)
		return ie2->datalen - ie1->datalen;
	return memcmp(ie1->data, ie2->data, ie1->datalen);
}

static struct cfg80211_internal_bss *
cfg80211_find_bss_locked(struct cfg80211_registered_device *rdev,
			 struct cfg80211_internal_bss *res, int mode)
{
	struct cfg80211_internal_bss *bss;

	list_for_each_entry(bss, &rdev->bss_list, list) {
		if (bss == res)
			continue;
		if (cmp_bss(&bss->pub, &res->pub, mode) == 0)
			return bss;
	}
	return NULL;
}

static bool cfg80211_ssid_hidden(const struct cfg80211_bss_ies *ies)
{
	const struct element *ssid;

	if (!ies)
		return false;
	ssid = cfg80211_find_elem(WLAN_EID_SSID, ies->data, ies->len);
	if (!ssid || !ssid->datalen)
		return true;
	for (int i = 0; i < ssid->datalen; i++)
		if (ssid->data[i])
			return false;
	return true;
}

/* A hidden-SSID beacon arrived as a new entry: link the probe-response
 * entries of the same BSS to it (bss_lock held). */
static void cfg80211_combine_bsses(struct cfg80211_registered_device *rdev,
				   struct cfg80211_internal_bss *new)
{
	const struct cfg80211_bss_ies *ies = rcu_access_pointer(new->pub.beacon_ies);
	struct cfg80211_internal_bss *bss;

	if (!cfg80211_ssid_hidden(ies))
		return;
	list_for_each_entry(bss, &rdev->bss_list, list) {
		if (!ether_addr_equal(bss->pub.bssid, new->pub.bssid))
			continue;
		if (bss->pub.channel != new->pub.channel)
			continue;
		if (rcu_access_pointer(bss->pub.beacon_ies))
			continue;
		if (WARN_ON_ONCE(bss->pub.hidden_beacon_bss))
			continue;
		bss->pub.hidden_beacon_bss = &new->pub;
		new->refcount += bss->refcount;
		list_add(&bss->hidden_list, &new->hidden_list);
		rcu_assign_pointer(bss->pub.beacon_ies, new->pub.beacon_ies);
	}
}

static void cfg80211_update_hidden_bsses(struct cfg80211_internal_bss *known,
					 const struct cfg80211_bss_ies *new_ies,
					 const struct cfg80211_bss_ies *old_ies)
{
	struct cfg80211_internal_bss *bss;

	/* the linked probe-response entries share the beacon IEs */
	list_for_each_entry(bss, &known->hidden_list, hidden_list) {
		const struct cfg80211_bss_ies *ies;

		if (WARN_ON(bss->pub.hidden_beacon_bss != &known->pub))
			continue;
		ies = rcu_access_pointer(bss->pub.beacon_ies);
		WARN_ON(ies != old_ies);
		rcu_assign_pointer(bss->pub.beacon_ies, new_ies);
	}
}

static void cfg80211_update_known_bss(struct cfg80211_registered_device *rdev,
				      struct cfg80211_internal_bss *known,
				      struct cfg80211_internal_bss *new,
				      bool signal_valid)
{
	lockdep_assert_held(&rdev->bss_lock);

	if (rcu_access_pointer(new->pub.proberesp_ies)) {
		const struct cfg80211_bss_ies *old;

		old = rcu_access_pointer(known->pub.proberesp_ies);
		rcu_assign_pointer(known->pub.proberesp_ies,
				   new->pub.proberesp_ies);
		/* the probe response's IEs are the current ones */
		rcu_assign_pointer(known->pub.ies, new->pub.proberesp_ies);
		if (old)
			kfree_rcu((struct cfg80211_bss_ies *)old, rcu_head);
	}
	if (rcu_access_pointer(new->pub.beacon_ies)) {
		const struct cfg80211_bss_ies *old;

		if (known->pub.hidden_beacon_bss &&
		    !list_empty(&known->hidden_list)) {
			const struct cfg80211_bss_ies *f;

			/* a linked entry gets the beacon through its
			 * beacon entry: this copy is not needed */
			f = rcu_access_pointer(new->pub.beacon_ies);
			kfree_rcu((struct cfg80211_bss_ies *)f, rcu_head);
			goto update_rest;
		}
		old = rcu_access_pointer(known->pub.beacon_ies);
		rcu_assign_pointer(known->pub.beacon_ies, new->pub.beacon_ies);
		/* without a probe response the beacon's IEs are current */
		if (old == rcu_access_pointer(known->pub.ies) ||
		    !rcu_access_pointer(known->pub.ies))
			rcu_assign_pointer(known->pub.ies, new->pub.beacon_ies);
		cfg80211_update_hidden_bsses(known,
					     rcu_access_pointer(new->pub.beacon_ies),
					     old);
		if (old)
			kfree_rcu((struct cfg80211_bss_ies *)old, rcu_head);
	}
update_rest:
	known->pub.beacon_interval = new->pub.beacon_interval;
	/* the capability of a probe response wins over a beacon's */
	if (rcu_access_pointer(new->pub.proberesp_ies) ||
	    !rcu_access_pointer(known->pub.proberesp_ies))
		known->pub.capability = new->pub.capability;
	known->ts = new->ts;
	known->pub.ts_boottime = new->pub.ts_boottime;
	known->parent_tsf = new->parent_tsf;
	memcpy(known->parent_bssid, new->parent_bssid, ETH_ALEN);
	known->pub.chains = new->pub.chains;
	memcpy(known->pub.chain_signal, new->pub.chain_signal,
	       IEEE80211_MAX_CHAINS);
	known->pub.use_for = new->pub.use_for;
	known->pub.cannot_use_reasons = new->pub.cannot_use_reasons;
	known->pub.bssid_index = new->pub.bssid_index;
	known->pub.max_bssid_indicator = new->pub.max_bssid_indicator;
	if (signal_valid)
		known->pub.signal = new->pub.signal;
	else if (time_after(known->ts + 30 * HZ, new->ts))
		known->pub.signal = new->pub.signal;
}

/* Insert or update (bss_lock NOT held).  `tmp' is a template on the
 * caller's stack whose IE sets are handed over.  The entry returned has a
 * count for the caller, NULL when it could not be stored. */
static struct cfg80211_internal_bss *
cfg80211_bss_update(struct cfg80211_registered_device *rdev,
		    struct cfg80211_internal_bss *tmp, bool signal_valid,
		    struct cfg80211_bss *transmitted)
{
	struct cfg80211_internal_bss *found = NULL, *new = NULL;

	if (WARN_ON(!tmp->pub.channel))
		goto drop_tmp;
	tmp->ts = jiffies;

	spin_lock_bh(&rdev->bss_lock);
	if (WARN_ON(!rcu_access_pointer(tmp->pub.ies))) {
		spin_unlock_bh(&rdev->bss_lock);
		goto drop_tmp;
	}
	found = cfg80211_find_bss_locked(rdev, tmp, BSS_CMP_REGULAR);
	if (found) {
		cfg80211_update_known_bss(rdev, found, tmp, signal_valid);
	} else {
		struct cfg80211_internal_bss *hidden;

		new = kzalloc(sizeof(*new) + (size_t)rdev->wiphy.bss_priv_size,
			      GFP_ATOMIC);
		if (!new) {
			spin_unlock_bh(&rdev->bss_lock);
			goto drop_tmp;
		}
		memcpy(new, tmp, sizeof(*new));
		new->refcount = 1;
		atomic_set(&new->hold, 0);
		INIT_LIST_HEAD(&new->list);
		INIT_LIST_HEAD(&new->hidden_list);
		INIT_LIST_HEAD(&new->pub.nontrans_list);
		new->pub.hidden_beacon_bss = NULL;
		new->pub.transmitted_bss = NULL;

		if (rcu_access_pointer(tmp->pub.proberesp_ies)) {
			/* a probe response: the hidden beacon entry of the
			 * same BSS, if any */
			hidden = cfg80211_find_bss_locked(rdev, tmp,
							  BSS_CMP_HIDE_ZLEN);
			if (!hidden)
				hidden = cfg80211_find_bss_locked(rdev, tmp,
								  BSS_CMP_HIDE_NUL);
			if (hidden && !hidden->pub.hidden_beacon_bss &&
			    !hidden->pub.transmitted_bss) {
				new->pub.hidden_beacon_bss = &hidden->pub;
				list_add(&new->hidden_list, &hidden->hidden_list);
				hidden->refcount++;
				/* its beacon IEs are the beacon entry's */
				if (rcu_access_pointer(new->pub.beacon_ies))
					kfree_rcu((struct cfg80211_bss_ies *)
							  rcu_access_pointer(new->pub.beacon_ies),
						  rcu_head);
				rcu_assign_pointer(new->pub.beacon_ies,
						   hidden->pub.beacon_ies);
			}
		} else {
			cfg80211_combine_bsses(rdev, new);
		}

		if (transmitted) {
			struct cfg80211_internal_bss *tbss = bss_from_pub(transmitted);

			if (list_empty(&tbss->list)) {
				/* the transmitter left the table meanwhile */
				bss_ref_put(rdev, new);
				spin_unlock_bh(&rdev->bss_lock);
				return NULL;
			}
			new->pub.transmitted_bss = transmitted;
			tbss->refcount++;
			list_add_tail(&new->pub.nontrans_list,
				      &transmitted->nontrans_list);
		}

		if (rdev->bss_entries >= bss_entries_limit &&
		    !cfg80211_bss_expire_oldest(rdev)) {
			bss_ref_put(rdev, new);
			spin_unlock_bh(&rdev->bss_lock);
			return NULL;
		}
		list_add_tail(&new->list, &rdev->bss_list);
		rdev->bss_entries++;
		found = new;
	}
	rdev->bss_generation++;
	bss_ref_get(rdev, found);
	spin_unlock_bh(&rdev->bss_lock);
	return found;

drop_tmp:
	{
		const struct cfg80211_bss_ies *ies;

		ies = rcu_access_pointer(tmp->pub.beacon_ies);
		if (ies)
			kfree_rcu((struct cfg80211_bss_ies *)ies, rcu_head);
		ies = rcu_access_pointer(tmp->pub.proberesp_ies);
		if (ies)
			kfree_rcu((struct cfg80211_bss_ies *)ies, rcu_head);
	}
	return NULL;
}

static struct cfg80211_bss_ies *cfg80211_alloc_ies(const u8 *ie, size_t ielen,
						   u64 tsf, bool from_beacon,
						   gfp_t gfp)
{
	struct cfg80211_bss_ies *ies;

	if (ielen > 4096)
		return NULL; /* larger than any frame */
	ies = kzalloc(sizeof(*ies) + ielen, gfp);
	if (!ies)
		return NULL;
	ies->len = (int)ielen;
	ies->tsf = tsf;
	ies->from_beacon = from_beacon;
	if (ielen)
		memcpy(ies->data, ie, ielen);
	return ies;
}

struct inform_bss_frame {
	enum cfg80211_bss_frame_type ftype;
	const u8 *bssid;
	u64 tsf;
	u16 capability;
	u16 beacon_interval;
	const u8 *ie;
	size_t ielen;
	u8 bssid_index;
	u8 max_bssid_indicator;
};

static struct cfg80211_bss *
cfg80211_inform_single_bss_data(struct wiphy *wiphy,
				struct cfg80211_inform_bss *data,
				const struct inform_bss_frame *f,
				struct cfg80211_bss *transmitted, gfp_t gfp)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct cfg80211_internal_bss tmp = {}, *res;
	struct ieee80211_channel *channel;
	struct cfg80211_bss_ies *ies;
	bool signal_valid;
	int bss_type;

	if (WARN_ON(!data->chan))
		return NULL;
	if (WARN_ON(wiphy->signal_type == CFG80211_SIGNAL_TYPE_UNSPEC &&
		    (data->signal < 0 || data->signal > 100)))
		return NULL;
	channel = cfg80211_get_bss_channel(wiphy, f->ie, f->ielen, data->chan);
	if (!channel)
		return NULL;

	memcpy(tmp.pub.bssid, f->bssid, ETH_ALEN);
	tmp.pub.channel = channel;
	tmp.pub.signal = data->signal;
	tmp.pub.beacon_interval = f->beacon_interval;
	tmp.pub.capability = f->capability;
	tmp.pub.ts_boottime = data->boottime_ns ? data->boottime_ns :
						  ktime_get_boottime_ns();
	tmp.parent_tsf = data->parent_tsf;
	memcpy(tmp.parent_bssid, data->parent_bssid, ETH_ALEN);
	tmp.pub.chains = data->chains;
	memcpy(tmp.pub.chain_signal, data->chain_signal, IEEE80211_MAX_CHAINS);
	tmp.pub.use_for = data->restrict_use ? data->use_for :
					      NL80211_BSS_USE_FOR_ALL;
	tmp.pub.cannot_use_reasons = data->cannot_use_reasons;
	tmp.pub.bssid_index = f->bssid_index;
	tmp.pub.max_bssid_indicator = f->max_bssid_indicator;

	ies = cfg80211_alloc_ies(f->ie, f->ielen, f->tsf,
				 f->ftype == CFG80211_BSS_FTYPE_BEACON ||
					 f->ftype == CFG80211_BSS_FTYPE_S1G_BEACON,
				 gfp);
	if (!ies)
		return NULL;
	switch (f->ftype) {
	case CFG80211_BSS_FTYPE_BEACON:
	case CFG80211_BSS_FTYPE_S1G_BEACON:
		rcu_assign_pointer(tmp.pub.beacon_ies, ies);
		break;
	case CFG80211_BSS_FTYPE_PRESP:
		rcu_assign_pointer(tmp.pub.proberesp_ies, ies);
		break;
	case CFG80211_BSS_FTYPE_UNKNOWN:
	default:
		/* the driver does not know: a probe response */
		rcu_assign_pointer(tmp.pub.proberesp_ies, ies);
		break;
	}
	rcu_assign_pointer(tmp.pub.ies, ies);

	signal_valid = data->chan == channel;
	res = cfg80211_bss_update(rdev, &tmp, signal_valid, transmitted);
	if (!res)
		return NULL;

	bss_type = f->capability & WLAN_CAPABILITY_ESS ? IEEE80211_BSS_TYPE_ESS :
		   (f->capability & WLAN_CAPABILITY_IBSS ? IEEE80211_BSS_TYPE_IBSS :
							    -1);
	if (channel->band == NL80211_BAND_60GHZ) {
		bss_type = res->pub.capability & WLAN_CAPABILITY_DMG_TYPE_MASK;
		if (bss_type == WLAN_CAPABILITY_DMG_TYPE_AP ||
		    bss_type == WLAN_CAPABILITY_DMG_TYPE_PBSS)
			regulatory_hint_found_beacon(wiphy, channel, gfp);
	} else if (bss_type == IEEE80211_BSS_TYPE_ESS &&
		   f->ftype == CFG80211_BSS_FTYPE_BEACON) {
		regulatory_hint_found_beacon(wiphy, channel, gfp);
	}

	if (rdev->ops->inform_bss) {
		rcu_read_lock();
		rdev->ops->inform_bss(wiphy, &res->pub,
				      rcu_dereference(res->pub.ies),
				      data->drv_data);
		rcu_read_unlock();
	}
	return &res->pub;
}

/* The non-transmitted networks of a Multiple-BSSID element set. */
static void cfg80211_parse_mbssid_data(struct wiphy *wiphy,
				       struct cfg80211_inform_bss *data,
				       const struct inform_bss_frame *tx,
				       struct cfg80211_bss *trans_bss, gfp_t gfp)
{
	const struct element *elem, *sub;
	u8 *merged;
	size_t merged_max = 4096;

	if (!trans_bss || !wiphy->support_mbssid)
		return;
	if (wiphy->support_only_he_mbssid &&
	    !cfg80211_find_ext_elem(WLAN_EID_EXT_HE_CAPABILITY, tx->ie,
				    (int)tx->ielen))
		return;
	merged = kmalloc(merged_max, gfp);
	if (!merged)
		return;
	for_each_element_id(elem, WLAN_EID_MULTIPLE_BSSID, tx->ie, tx->ielen) {
		if (elem->datalen < 4)
			continue;
		if (elem->data[0] < 1 || elem->data[0] > 8)
			continue; /* MaxBSSID Indicator */
		for_each_element(sub, elem->data + 1, elem->datalen - 1u) {
			const struct element *idx_elem, *cap_elem;
			struct inform_bss_frame nf;
			u8 new_bssid[ETH_ALEN];
			size_t mlen;
			u8 index;

			if (sub->id != 0 || sub->datalen < 4)
				continue; /* not a non-transmitted profile */
			cap_elem = cfg80211_find_elem(WLAN_EID_NON_TX_BSSID_CAP,
						      sub->data, sub->datalen);
			if (!cap_elem || cap_elem->datalen < 2)
				continue;
			idx_elem = cfg80211_find_elem(WLAN_EID_MULTI_BSSID_IDX,
						      sub->data, sub->datalen);
			if (!idx_elem || idx_elem->datalen < 1)
				continue;
			index = idx_elem->data[0];
			if (index == 0 || index > ((1 << elem->data[0]) - 1))
				continue;
			cfg80211_gen_new_bssid(tx->bssid, elem->data[0], index,
					       new_bssid);
			mlen = cfg80211_merge_profile(tx->ie, tx->ielen, elem,
						      sub, merged, merged_max);
			/* the SSID of the profile first */
			{
				const struct element *ssid =
					cfg80211_find_elem(WLAN_EID_SSID,
							   sub->data, sub->datalen);

				if (!ssid)
					continue;
				if (mlen + 2 + ssid->datalen > merged_max)
					continue;
				memmove(merged + 2 + ssid->datalen, merged, mlen);
				memcpy(merged, ssid, 2 + ssid->datalen);
				mlen += 2 + ssid->datalen;
			}
			nf = *tx;
			nf.bssid = new_bssid;
			nf.capability = get_unaligned_le16(cap_elem->data);
			nf.ie = merged;
			nf.ielen = mlen;
			nf.bssid_index = index;
			nf.max_bssid_indicator = elem->data[0];
			{
				struct cfg80211_bss *bss =
					cfg80211_inform_single_bss_data(wiphy, data,
									&nf, trans_bss,
									gfp);

				if (bss)
					cfg80211_put_bss(wiphy, bss);
			}
		}
	}
	kfree(merged);
}

struct cfg80211_bss *
cfg80211_inform_bss_data(struct wiphy *wiphy, struct cfg80211_inform_bss *data,
			 enum cfg80211_bss_frame_type ftype, const u8 *bssid,
			 u64 tsf, u16 capability, u16 beacon_interval,
			 const u8 *ie, size_t ielen, gfp_t gfp)
{
	struct inform_bss_frame f = {
		.ftype = ftype,
		.bssid = bssid,
		.tsf = tsf,
		.capability = capability,
		.beacon_interval = beacon_interval,
		.ie = ie,
		.ielen = ielen,
	};
	struct cfg80211_bss *res;

	res = cfg80211_inform_single_bss_data(wiphy, data, &f, NULL, gfp);
	if (!res)
		return NULL;
	cfg80211_parse_mbssid_data(wiphy, data, &f, res, gfp);
	return res;
}

struct cfg80211_bss *
cfg80211_inform_bss_frame_data(struct wiphy *wiphy,
			       struct cfg80211_inform_bss *data,
			       struct ieee80211_mgmt *mgmt, size_t len,
			       gfp_t gfp)
{
	size_t min_hdr_len = offsetof(struct ieee80211_mgmt,
				      u.probe_resp.variable);
	enum cfg80211_bss_frame_type ftype;
	const u8 *bssid, *variable;
	u16 capability, beacon_int;
	size_t ielen;
	u64 tsf;

	if (WARN_ON(!mgmt) || len < 24)
		return NULL;
	if (ieee80211_is_s1g_beacon(mgmt->frame_control))
		return NULL; /* no S1G drivers here */
	if (WARN_ON(!ieee80211_is_beacon(mgmt->frame_control) &&
		    !ieee80211_is_probe_resp(mgmt->frame_control)))
		return NULL;
	BUILD_BUG_ON(offsetof(struct ieee80211_mgmt, u.probe_resp.variable) !=
		     offsetof(struct ieee80211_mgmt, u.beacon.variable));
	if (len < min_hdr_len)
		return NULL;
	ftype = ieee80211_is_beacon(mgmt->frame_control) ?
			CFG80211_BSS_FTYPE_BEACON : CFG80211_BSS_FTYPE_PRESP;
	bssid = mgmt->bssid;
	tsf = le64_to_cpu(mgmt->u.probe_resp.timestamp);
	capability = le16_to_cpu(mgmt->u.probe_resp.capab_info);
	beacon_int = le16_to_cpu(mgmt->u.probe_resp.beacon_int);
	variable = mgmt->u.probe_resp.variable;
	ielen = len - min_hdr_len;
	return cfg80211_inform_bss_data(wiphy, data, ftype, bssid, tsf,
					capability, beacon_int, variable, ielen,
					gfp);
}

/* ---- lookups ---- */

static bool cfg80211_bss_type_match(u16 capability, enum nl80211_band band,
				    enum ieee80211_bss_type bss_type)
{
	bool ret = true;
	u16 mask, val;

	if (bss_type == IEEE80211_BSS_TYPE_ANY)
		return ret;
	if (band == NL80211_BAND_60GHZ) {
		mask = WLAN_CAPABILITY_DMG_TYPE_MASK;
		switch (bss_type) {
		case IEEE80211_BSS_TYPE_ESS:
			val = WLAN_CAPABILITY_DMG_TYPE_AP;
			break;
		case IEEE80211_BSS_TYPE_PBSS:
			val = WLAN_CAPABILITY_DMG_TYPE_PBSS;
			break;
		case IEEE80211_BSS_TYPE_IBSS:
			val = WLAN_CAPABILITY_DMG_TYPE_IBSS;
			break;
		default:
			return false;
		}
	} else {
		mask = WLAN_CAPABILITY_ESS | WLAN_CAPABILITY_IBSS;
		switch (bss_type) {
		case IEEE80211_BSS_TYPE_ESS:
			val = WLAN_CAPABILITY_ESS;
			break;
		case IEEE80211_BSS_TYPE_IBSS:
			val = WLAN_CAPABILITY_IBSS;
			break;
		case IEEE80211_BSS_TYPE_MBSS:
			val = 0;
			break;
		default:
			return false;
		}
	}
	ret = ((capability & mask) == val);
	return ret;
}

struct cfg80211_bss *__cfg80211_get_bss(struct wiphy *wiphy,
					struct ieee80211_channel *channel,
					const u8 *bssid, const u8 *ssid,
					size_t ssid_len,
					enum ieee80211_bss_type bss_type,
					enum ieee80211_privacy privacy,
					u32 use_for, struct netlink_ext_ack *extack)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct cfg80211_internal_bss *bss, *res = NULL;
	unsigned long now = jiffies;
	int bss_privacy;

	(void)extack;
	spin_lock_bh(&rdev->bss_lock);
	list_for_each_entry(bss, &rdev->bss_list, list) {
		if (!cfg80211_bss_type_match(bss->pub.capability,
					     bss->pub.channel->band, bss_type))
			continue;
		bss_privacy = (bss->pub.capability & WLAN_CAPABILITY_PRIVACY);
		if ((privacy == IEEE80211_PRIVACY_ON && !bss_privacy) ||
		    (privacy == IEEE80211_PRIVACY_OFF && bss_privacy))
			continue;
		if (channel && bss->pub.channel != channel)
			continue;
		if (!is_valid_ether_addr(bss->pub.bssid))
			continue;
		if ((bss->pub.use_for & use_for) != use_for)
			continue;
		/* don't get expired BSS structs */
		if (time_after(now, bss->ts + IEEE80211_SCAN_RESULT_EXPIRE) &&
		    !atomic_read(&bss->hold))
			continue;
		if (is_bss(&bss->pub, bssid, ssid, ssid_len)) {
			res = bss;
			bss_ref_get(rdev, res);
			break;
		}
	}
	spin_unlock_bh(&rdev->bss_lock);
	if (!res)
		return NULL;
	return &res->pub;
}

/* ---- starting a scan ----
 *
 * A driver with WIPHY_FLAG_SPLIT_SCAN_6GHZ takes the 6 GHz channels only
 * in a request of their own: its firmware is told apart by scan_6ghz what
 * the channel list means, and it has no room for the channels of all
 * bands in one command.  rdev->scan_req stays what user space asked for;
 * the driver gets copies of it (rdev->int_scan_req): first the 2.4 and
 * 5 GHz channels, and when those are done the 6 GHz ones.
 *
 * The 6 GHz band is searched by what the first part found: access points
 * announce their 6 GHz radio in the reduced neighbor report of their
 * 2.4/5 GHz beacons.  With NL80211_SCAN_FLAG_COLOCATED_6GHZ only the
 * channels named there are visited, and the preferred scanning channels
 * (every fourth one), where all other 6 GHz networks have to be. */

/* a 6 GHz access point to look for */
struct coloc_ap {
	struct list_head list;
	u8 bssid[ETH_ALEN];
	u8 ssid[IEEE80211_MAX_SSID_LEN];
	size_t ssid_len; /* 0: not known */
	u32 short_ssid;
	u32 center_freq;
	u8 params; /* the report's BSS parameters */
	bool short_ssid_valid;
	s8 psd_20;
};

struct coloc_ctx {
	struct list_head *aps;
	unsigned int n;
	const struct element *ssid; /* of the reporting network */
};

static u32 short_ssid_of(const u8 *ssid, size_t len)
{
	return ~crc32_le(~0U, ssid, len);
}

static bool coloc_known(const struct coloc_ctx *c, const u8 *bssid, u32 freq)
{
	const struct coloc_ap *ap;

	list_for_each_entry(ap, c->aps, list)
		if (ap->center_freq == freq && ether_addr_equal(ap->bssid, bssid))
			return true;
	return false;
}

static void coloc_set_ssid(struct coloc_ap *ap, const struct element *ssid)
{
	memcpy(ap->ssid, ssid->data, ssid->datalen);
	ap->ssid_len = ssid->datalen;
	ap->short_ssid = short_ssid_of(ssid->data, ssid->datalen);
	ap->short_ssid_valid = true;
}

/* One entry of a neighbor report (cfg80211_iter_rnr() checked that `len'
 * bytes are there). */
static enum cfg80211_rnr_iter_ret
coloc_report(void *data, u8 type, const struct ieee80211_neighbor_ap_info *info,
	     const u8 *tbtt, u8 len)
{
	struct coloc_ctx *c = data;
	enum nl80211_band band;
	struct coloc_ap found = {
		.psd_20 = IEEE80211_RNR_TBTT_PARAMS_PSD_RESERVED,
	};
	struct coloc_ap *ap;

	if (type != IEEE80211_TBTT_INFO_TYPE_TBTT ||
	    !ieee80211_operating_class_to_band(info->op_class, &band) ||
	    band != NL80211_BAND_6GHZ)
		return RNR_ITER_CONTINUE;
	/* the lengths that carry a BSSID and the BSS parameters */
	if (len >= offsetofend(struct ieee80211_tbtt_info_ge_11, bss_params)) {
		const struct ieee80211_tbtt_info_ge_11 *t = (const void *)tbtt;

		if (len >= offsetofend(struct ieee80211_tbtt_info_ge_11,
				       mld_params) &&
		    le16_get_bits(t->mld_params.params,
				  IEEE80211_RNR_MLD_PARAMS_DISABLED_LINK))
			return RNR_ITER_CONTINUE;
		memcpy(found.bssid, t->bssid, ETH_ALEN);
		found.short_ssid = le32_to_cpu(t->short_ssid);
		found.short_ssid_valid = true;
		found.params = t->bss_params;
		if (len >= offsetofend(struct ieee80211_tbtt_info_ge_11, psd_20))
			found.psd_20 = t->psd_20;
	} else if (len == offsetofend(struct ieee80211_tbtt_info_7_8_9,
				      bss_params) ||
		   len == sizeof(struct ieee80211_tbtt_info_7_8_9)) {
		const struct ieee80211_tbtt_info_7_8_9 *t = (const void *)tbtt;

		memcpy(found.bssid, t->bssid, ETH_ALEN);
		found.params = t->bss_params;
		if (len == sizeof(*t))
			found.psd_20 = t->psd_20;
	} else {
		return RNR_ITER_CONTINUE;
	}
	if (!is_valid_ether_addr(found.bssid) ||
	    !(found.params & IEEE80211_RNR_TBTT_PARAMS_COLOC_AP))
		return RNR_ITER_CONTINUE;
	found.center_freq =
		(u32)ieee80211_channel_to_frequency(info->channel, band);
	if (coloc_known(c, found.bssid, found.center_freq))
		return RNR_ITER_CONTINUE;
	if (found.params & IEEE80211_RNR_TBTT_PARAMS_SAME_SSID)
		coloc_set_ssid(&found, c->ssid);
	ap = kmalloc(sizeof(*ap), GFP_ATOMIC);
	if (!ap)
		return RNR_ITER_BREAK;
	*ap = found;
	list_add_tail(&ap->list, c->aps);
	c->n++;
	return RNR_ITER_CONTINUE;
}

static void coloc_free(struct list_head *aps)
{
	struct coloc_ap *ap, *tmp;

	list_for_each_entry_safe(ap, tmp, aps, list) {
		list_del(&ap->list);
		kfree(ap);
	}
}

/* The 6 GHz access points the table's networks tell of; and the one the
 * scan is for, when it is there on 6 GHz.  Returns their number. */
static unsigned int coloc_collect(struct cfg80211_registered_device *rdev,
				  const struct cfg80211_scan_request *req,
				  struct list_head *aps)
{
	struct coloc_ctx c = { .aps = aps };
	struct cfg80211_internal_bss *bss;

	spin_lock_bh(&rdev->bss_lock);
	list_for_each_entry(bss, &rdev->bss_list, list) {
		const struct cfg80211_bss_ies *ies =
			rcu_dereference_protected(bss->pub.ies, 1);
		struct coloc_ap *ap;

		if (!ies)
			continue;
		c.ssid = cfg80211_find_elem(WLAN_EID_SSID, ies->data, (int)ies->len);
		if (!c.ssid || c.ssid->datalen > IEEE80211_MAX_SSID_LEN)
			continue;
		cfg80211_iter_rnr(ies->data, ies->len, coloc_report, &c);
		if (bss->pub.channel->band != NL80211_BAND_6GHZ ||
		    is_broadcast_ether_addr(req->bssid) ||
		    !ether_addr_equal(req->bssid, bss->pub.bssid) ||
		    coloc_known(&c, bss->pub.bssid, bss->pub.channel->center_freq))
			continue;
		ap = kzalloc(sizeof(*ap), GFP_ATOMIC);
		if (!ap)
			continue;
		memcpy(ap->bssid, bss->pub.bssid, ETH_ALEN);
		ap->center_freq = bss->pub.channel->center_freq;
		ap->psd_20 = IEEE80211_RNR_TBTT_PARAMS_PSD_RESERVED;
		coloc_set_ssid(ap, c.ssid);
		list_add_tail(&ap->list, aps);
		c.n++;
	}
	spin_unlock_bh(&rdev->bss_lock);
	return c.n;
}

/* a network of a multiple-BSSID set that does not beacon itself: found
 * with the one that does */
static bool coloc_nontransmitted(const struct coloc_ap *ap)
{
	return (ap->params & IEEE80211_RNR_TBTT_PARAMS_MULTI_BSSID) &&
	       !(ap->params & IEEE80211_RNR_TBTT_PARAMS_TRANSMITTED_BSSID);
}

/* does the request look for this one's network? */
static bool coloc_wanted(const struct coloc_ap *ap,
			 const struct cfg80211_scan_request *req)
{
	for (int i = 0; i < req->n_ssids; i++) {
		const struct cfg80211_ssid *s = &req->ssids[i];

		if (!s->ssid_len) {
			if (!coloc_nontransmitted(ap))
				return true;
		} else if (ap->ssid_len == s->ssid_len) {
			if (!memcmp(ap->ssid, s->ssid, s->ssid_len))
				return true;
		} else if (ap->short_ssid_valid &&
			   ap->short_ssid == short_ssid_of(s->ssid, s->ssid_len)) {
			return true;
		}
	}
	return false;
}

static bool scan_has_channel(const struct cfg80211_scan_request *req,
			     const struct ieee80211_channel *chan, u32 *idx)
{
	for (u32 i = 0; i < req->n_channels; i++) {
		if (req->channels[i] == chan) {
			*idx = i;
			return true;
		}
	}
	return false;
}

/* A copy of the request with room for `n_channels' channels (none set) and
 * `n_params' 6 GHz access points. */
static struct cfg80211_scan_request_int *
scan_part_alloc(const struct cfg80211_scan_request_int *whole, u32 n_channels,
		unsigned int n_params)
{
	const struct cfg80211_scan_request *req = &whole->req;
	struct cfg80211_scan_request_int *part;
	size_t ssids, params, ie, size;

	/* the largest alignment first */
	size = sizeof(*part) + n_channels * sizeof(req->channels[0]);
	params = size;
	size += n_params * sizeof(*req->scan_6ghz_params);
	ssids = size;
	size += (size_t)req->n_ssids * sizeof(*req->ssids);
	ie = size;
	size += req->ie_len;
	part = kzalloc(size, GFP_KERNEL);
	if (!part)
		return NULL;
	part->info = whole->info;
	part->req = *req;
	part->req.n_channels = 0;
	part->req.n_6ghz_params = 0;
	part->req.scan_6ghz_params = n_params ? (void *)((u8 *)part + params) : NULL;
	part->req.ssids = NULL;
	if (req->n_ssids) {
		part->req.ssids = (void *)((u8 *)part + ssids);
		memcpy(part->req.ssids, req->ssids,
		       (size_t)req->n_ssids * sizeof(*req->ssids));
	}
	part->req.ie = NULL;
	if (req->ie_len) {
		memcpy((u8 *)part + ie, req->ie, req->ie_len);
		part->req.ie = (u8 *)part + ie;
	}
	return part;
}

static int scan_to_driver(struct cfg80211_registered_device *rdev,
			  struct cfg80211_scan_request_int *request)
{
	int err;

	request->driver_owns = true;
	err = rdev->ops->scan(&rdev->wiphy, &request->req);
	if (err)
		request->driver_owns = false;
	return err;
}

/* the core is done with it; the driver may still be cancelling it */
static void scan_put(struct cfg80211_scan_request_int *request)
{
	if (!request)
		return;
	if (request->driver_owns)
		request->stale = true;
	else
		kfree(request);
}

/* The 6 GHz part, alone or after the other bands.  An error means there is
 * nothing (more) to scan. */
static int cfg80211_scan_6ghz(struct cfg80211_registered_device *rdev,
			      bool first_part)
{
	struct ieee80211_supported_band *sband =
		rdev->wiphy.bands[NL80211_BAND_6GHZ];
	struct cfg80211_scan_request_int *whole = rdev->scan_req, *part;
	const struct ieee80211_sband_iftype_data *iftd;
	const struct cfg80211_scan_request *req = &whole->req;
	bool coloc_only = req->flags & NL80211_SCAN_FLAG_COLOCATED_6GHZ;
	bool all_psc = true;
	unsigned int n_aps = 0;
	struct coloc_ap *ap;
	LIST_HEAD(aps);
	u32 idx;
	int err;

	whole->req.scan_6ghz = true;
	whole->req.first_part = first_part;
	if (!sband)
		return -EOPNOTSUPP;
	iftd = ieee80211_get_sband_iftype_data(sband, req->wdev->iftype);
	if (!iftd || !iftd->he_cap.has_he)
		return -EOPNOTSUPP;

	if (coloc_only)
		n_aps = coloc_collect(rdev, req, &aps);
	part = scan_part_alloc(whole, req->n_channels, n_aps);
	if (!part) {
		coloc_free(&aps);
		return -ENOMEM;
	}

	/* One network is looked for, and an access point of it reports all
	 * of its kind: those reported are all there are. */
	if (req->n_ssids == 1 && req->ssids[0].ssid_len) {
		list_for_each_entry(ap, &aps, list) {
			if ((ap->params & IEEE80211_RNR_TBTT_PARAMS_COLOC_ESS) &&
			    coloc_wanted(ap, req)) {
				all_psc = false;
				break;
			}
		}
	}
	for (u32 i = 0; i < req->n_channels; i++) {
		struct ieee80211_channel *chan = req->channels[i];

		if (chan->band != NL80211_BAND_6GHZ ||
		    scan_has_channel(&part->req, chan, &idx))
			continue;
		if (!coloc_only || (all_psc && cfg80211_channel_is_psc(chan)))
			part->req.channels[part->req.n_channels++] = chan;
	}
	list_for_each_entry(ap, &aps, list) {
		struct ieee80211_channel *chan =
			ieee80211_get_channel(&rdev->wiphy, (int)ap->center_freq);
		struct cfg80211_scan_6ghz_params *p;

		if (!chan || (chan->flags & IEEE80211_CHAN_DISABLED) ||
		    !cfg80211_wdev_channel_allowed(req->wdev, chan) ||
		    !scan_has_channel(req, chan, &idx))
			continue;
		if (req->n_ssids ? !coloc_wanted(ap, req) :
				   coloc_nontransmitted(ap))
			continue;
		if (!is_broadcast_ether_addr(req->bssid) &&
		    !ether_addr_equal(req->bssid, ap->bssid))
			continue;
		if (!scan_has_channel(&part->req, chan, &idx)) {
			idx = part->req.n_channels++;
			part->req.channels[idx] = chan;
		}
		p = &part->req.scan_6ghz_params[part->req.n_6ghz_params++];
		p->channel_idx = idx;
		memcpy(p->bssid, ap->bssid, ETH_ALEN);
		p->short_ssid = ap->short_ssid;
		p->short_ssid_valid = ap->short_ssid_valid;
		p->unsolicited_probe =
			ap->params & IEEE80211_RNR_TBTT_PARAMS_PROBE_ACTIVE;
		p->psd_20 = ap->psd_20;
		/* everything of interest there is known: no need to listen
		 * before the first probe request */
		p->psc_no_listen = !all_psc && cfg80211_channel_is_psc(chan);
	}
	coloc_free(&aps);

	err = -EINVAL;
	if (part->req.n_channels) {
		struct cfg80211_scan_request_int *old = rdev->int_scan_req;

		/* the scan began with its first part */
		if (!first_part && !WARN_ON(!old))
			part->info = old->info;
		rdev->int_scan_req = part;
		err = scan_to_driver(rdev, part);
		if (!err) {
			scan_put(old);
			return 0;
		}
		rdev->int_scan_req = old;
	}
	kfree(part);
	return err;
}

int cfg80211_scan(struct cfg80211_registered_device *rdev)
{
	struct cfg80211_scan_request_int *whole = rdev->scan_req, *part;
	struct cfg80211_scan_request *req = &whole->req;
	u32 n = 0;
	int err;

	lockdep_assert_held(&rdev->wiphy.mtx);
	req->scan_6ghz = false;
	req->first_part = true;
	if (!(rdev->wiphy.flags & WIPHY_FLAG_SPLIT_SCAN_6GHZ))
		return scan_to_driver(rdev, whole);

	for (u32 i = 0; i < req->n_channels; i++)
		n += req->channels[i]->band != NL80211_BAND_6GHZ;
	if (!n)
		return cfg80211_scan_6ghz(rdev, true);
	part = scan_part_alloc(whole, n, 0);
	if (!part)
		return -ENOMEM;
	for (u32 i = 0; i < req->n_channels; i++)
		if (req->channels[i]->band != NL80211_BAND_6GHZ)
			part->req.channels[part->req.n_channels++] =
				req->channels[i];
	/* the driver may report it done before it returns */
	rdev->int_scan_req = part;
	err = scan_to_driver(rdev, part);
	if (err) {
		rdev->int_scan_req = NULL;
		kfree(part);
	}
	return err;
}

/* ---- scan completion ---- */

void ___cfg80211_scan_done(struct cfg80211_registered_device *rdev, bool send)
{
	struct cfg80211_scan_request_int *whole, *last;
	struct wireless_dev *wdev;
	sk_buff_t *msg;
	bool aborted;

	lockdep_assert_held(&rdev->wiphy.mtx);
	(void)send;
	if (rdev->scan_msg) {
		nl80211_send_scan_msg(rdev, rdev->scan_msg);
		rdev->scan_msg = NULL;
		return;
	}
	whole = rdev->scan_req;
	if (!whole)
		return;
	wdev = whole->req.wdev;
	last = rdev->int_scan_req ? rdev->int_scan_req : whole;
	aborted = whole->info.aborted || last->info.aborted;

	/* the other bands are done: now 6 GHz */
	if ((rdev->wiphy.flags & WIPHY_FLAG_SPLIT_SCAN_6GHZ) &&
	    !whole->req.scan_6ghz && !aborted && wdev_running(wdev) &&
	    !cfg80211_scan_6ghz(rdev, false))
		return;

	/* results older than this scan go (unless held); before the
	 * event, so that a dump after it sees the clean table */
	if (!aborted) {
		spin_lock_bh(&rdev->bss_lock);
		__cfg80211_bss_expire(rdev, whole->req.scan_start -
						    IEEE80211_SCAN_RESULT_EXPIRE);
		if (whole->req.flags & NL80211_SCAN_FLAG_FLUSH)
			__cfg80211_bss_expire(rdev, whole->req.scan_start);
		spin_unlock_bh(&rdev->bss_lock);
	}

	msg = nl80211_build_scan_msg(rdev, wdev, aborted);
	if (wdev->netdev)
		cfg80211_sme_scan_done(wdev->netdev);
	if (wdev->netdev)
		dev_put(wdev->netdev);
	scan_put(rdev->int_scan_req);
	rdev->int_scan_req = NULL;
	scan_put(whole);
	rdev->scan_req = NULL;
	if (msg)
		nl80211_send_scan_msg(rdev, msg);
}

void cfg80211_scan_done_wk(struct wiphy *wiphy, struct wiphy_work *wk)
{
	(void)wk;
	___cfg80211_scan_done(wiphy_to_rdev(wiphy), true);
}

void cfg80211_scan_done(struct cfg80211_scan_request *request,
			struct cfg80211_scan_info *info)
{
	struct cfg80211_scan_request_int *intreq =
		container_of(request, struct cfg80211_scan_request_int, req);
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(request->wiphy);

	struct cfg80211_scan_info first = intreq->info;

	intreq->driver_owns = false;
	if (intreq->stale) {
		/* reported long ago (the interface went down) */
		kfree(intreq);
		return;
	}
	WARN_ON(intreq != rdev->scan_req && intreq != rdev->int_scan_req);
	intreq->info = *info;
	/* of a split scan, the time its first part started */
	if (request->scan_6ghz && first.scan_start_tsf) {
		intreq->info.scan_start_tsf = first.scan_start_tsf;
		memcpy(intreq->info.tsf_bssid, first.tsf_bssid, ETH_ALEN);
	}
	intreq->notified = true;
	wiphy_work_queue(request->wiphy, &rdev->scan_done_wk);
}

void cfg80211_scan_abort_wdev(struct cfg80211_registered_device *rdev,
			      struct wireless_dev *wdev)
{
	lockdep_assert_held(&rdev->wiphy.mtx);
	if (!rdev->scan_req || rdev->scan_req->req.wdev != wdev)
		return;
	if (rdev->ops->abort_scan)
		rdev->ops->abort_scan(&rdev->wiphy, wdev);
}

/* ---- scheduled scans ---- */

void cfg80211_add_sched_scan_req(struct cfg80211_registered_device *rdev,
				 struct cfg80211_sched_scan_request *req)
{
	lockdep_assert_held(&rdev->wiphy.mtx);
	list_add_rcu(&req->list, &rdev->sched_scan_req_list);
}

static void cfg80211_del_sched_scan_req(struct cfg80211_registered_device *rdev,
					struct cfg80211_sched_scan_request *req)
{
	lockdep_assert_held(&rdev->wiphy.mtx);
	list_del_rcu(&req->list);
	kfree_rcu(req, rcu_head);
}

struct cfg80211_sched_scan_request *
cfg80211_find_sched_scan_req(struct cfg80211_registered_device *rdev, u64 reqid)
{
	struct cfg80211_sched_scan_request *pos;

	list_for_each_entry_rcu(pos, &rdev->sched_scan_req_list, list) {
		if (pos->reqid == reqid)
			return pos;
	}
	return NULL;
}

int cfg80211_sched_scan_req_possible(struct cfg80211_registered_device *rdev,
				     bool want_multi)
{
	struct cfg80211_sched_scan_request *pos;
	int i = 0;

	list_for_each_entry(pos, &rdev->sched_scan_req_list, list) {
		/* request id zero means legacy in progress */
		if (!i && !pos->reqid)
			return -EINPROGRESS;
		i++;
	}
	if (i) {
		/* no legacy allowed when multi request(s) are active */
		if (!want_multi)
			return -EINPROGRESS;
		/* resource limit reached */
		if (i == rdev->wiphy.max_sched_scan_reqs)
			return -ENOSPC;
	}
	return 0;
}

void cfg80211_sched_scan_results_wk(struct work_struct *work)
{
	struct cfg80211_registered_device *rdev =
		container_of(work, struct cfg80211_registered_device,
			     sched_scan_res_wk);
	struct cfg80211_sched_scan_request *req, *tmp;

	wiphy_lock(&rdev->wiphy);
	list_for_each_entry_safe(req, tmp, &rdev->sched_scan_req_list, list) {
		if (req->report_results) {
			req->report_results = false;
			if (req->flags & NL80211_SCAN_FLAG_FLUSH) {
				/* flush entries from previous scans */
				spin_lock_bh(&rdev->bss_lock);
				__cfg80211_bss_expire(rdev, req->scan_start);
				spin_unlock_bh(&rdev->bss_lock);
				req->scan_start = jiffies;
			}
			nl80211_send_sched_scan(req,
						NL80211_CMD_SCHED_SCAN_RESULTS);
		}
	}
	wiphy_unlock(&rdev->wiphy);
}

void cfg80211_sched_scan_results(struct wiphy *wiphy, u64 reqid)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct cfg80211_sched_scan_request *request;

	rcu_read_lock();
	request = cfg80211_find_sched_scan_req(rdev, reqid);
	if (request) {
		request->report_results = true;
		queue_work(cfg80211_wq, &rdev->sched_scan_res_wk);
	}
	rcu_read_unlock();
}

int cfg80211_stop_sched_scan_req(struct cfg80211_registered_device *rdev,
				 struct cfg80211_sched_scan_request *req,
				 bool driver_initiated)
{
	lockdep_assert_held(&rdev->wiphy.mtx);
	if (!driver_initiated && rdev->ops->sched_scan_stop) {
		int err = rdev->ops->sched_scan_stop(&rdev->wiphy, req->dev,
						     req->reqid);

		if (err)
			return err;
	}
	nl80211_send_sched_scan(req, NL80211_CMD_SCHED_SCAN_STOPPED);
	cfg80211_del_sched_scan_req(rdev, req);
	return 0;
}

int __cfg80211_stop_sched_scan(struct cfg80211_registered_device *rdev,
			       u64 reqid, bool driver_initiated)
{
	struct cfg80211_sched_scan_request *sched_scan_req;

	lockdep_assert_held(&rdev->wiphy.mtx);
	sched_scan_req = cfg80211_find_sched_scan_req(rdev, reqid);
	if (!sched_scan_req)
		return -ENOENT;
	return cfg80211_stop_sched_scan_req(rdev, sched_scan_req,
					    driver_initiated);
}

void cfg80211_sched_scan_stopped_locked(struct wiphy *wiphy, u64 reqid)
{
	lockdep_assert_held(&wiphy->mtx);
	__cfg80211_stop_sched_scan(wiphy_to_rdev(wiphy), reqid, true);
}

void cfg80211_sched_scan_stopped(struct wiphy *wiphy, u64 reqid)
{
	wiphy_lock(wiphy);
	cfg80211_sched_scan_stopped_locked(wiphy, reqid);
	wiphy_unlock(wiphy);
}

void cfg80211_sched_scan_stop_wk(struct wiphy *wiphy, struct wiphy_work *wk)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct cfg80211_sched_scan_request *req, *tmp;

	(void)wk;
	list_for_each_entry_safe(req, tmp, &rdev->sched_scan_req_list, list) {
		if (req->nl_owner_dead)
			cfg80211_stop_sched_scan_req(rdev, req, false);
	}
}
