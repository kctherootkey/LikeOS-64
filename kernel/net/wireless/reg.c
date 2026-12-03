/* LikeOS wireless core -- regulatory domains.
 *
 * Where a radio may transmit, how wide and how strong, comes from the
 * regulatory database compiled into the kernel (regdb.h; wireless-regdb,
 * no user-space loader).  The global domain starts as the world domain
 * "00" and follows the last request:
 *   - USER:       a country set from user space (nl80211 REQ_SET_REG --
 *                 the network settings, wpa_supplicant's country=, iw);
 *   - DRIVER:     a country the hardware or its firmware carries
 *                 (regulatory_hint(): EEPROM country codes);
 *   - COUNTRY_IE: the country element of the AP a station joined;
 *                 on disconnect the setting falls back to the user's
 *                 country, or the world domain;
 *   - CORE:       the world domain.
 * A wiphy with REGULATORY_WIPHY_SELF_MANAGED (iwlwifi with location-aware
 * regulatory, LAR) ignores all of that and takes the domain its firmware
 * reports (regulatory_set_wiphy_regd[_sync]); one with
 * REGULATORY_CUSTOM_REG starts from the driver's own domain
 * (wiphy_apply_custom_regulatory); one with REGULATORY_STRICT_REG keeps
 * the domain of its own driver hint.
 *
 * Applying a domain sets every channel's flags (DISABLED without a rule;
 * NO_IR, RADAR, NO_OFDM, INDOOR_ONLY ... from the rule; NO_HT40+/-,
 * NO_80/160/320MHZ from the rule's bandwidth and the neighbouring
 * channels), its power limits and DFS CAC time, then calls the driver's
 * reg_notifier.  Beacon hints: a beacon heard on a channel that is NO_IR
 * only because of the world domain lifts NO_IR there (not on radar
 * channels, not for wiphys that disable beacon hints).
 *
 * Locking: every piece of global regulatory state (the current domain,
 * the last request, the user's country, the beacon hints) changes under
 * the rtnl lock; the domains are RCU objects (readers: rcu_read_lock or
 * rtnl).  Requests from drivers and the SME are queued under a spinlock
 * and processed by reg_work (rtnl, then each wiphy's lock where its
 * channels are rewritten for a self-managed domain).  Order: rtnl ->
 * wiphy->mtx -> reg_requests_lock (leaf).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "core.h"
#include "reg.h"
#include "regdb.h"
#include "nl80211_events.h"

/* Interfaces on channels a new domain no longer allows get this long to
 * move (user space may switch channels or disconnect in order) before
 * they are made to leave. */
#define REG_ENFORCE_GRACE_MS 60000

#define REG_ALPHA2_UNSET0 '9'
#define REG_ALPHA2_UNSET1 '7'

static const struct ieee80211_regdomain __rcu *cfg80211_regdomain;
static const struct ieee80211_regdomain *cfg80211_world_regdom;
static struct regulatory_request __rcu *last_request;
static char user_alpha2[2] = { REG_ALPHA2_UNSET0, REG_ALPHA2_UNSET1 };
static enum nl80211_user_reg_hint_type user_hint_type;
static bool reg_is_indoor;
static u32 reg_is_indoor_portid;

static LIST_HEAD(reg_requests_list);
static DEFINE_SPINLOCK(reg_requests_lock);

struct reg_beacon {
	struct list_head list;
	struct ieee80211_channel chan;
};
static LIST_HEAD(reg_pending_beacons);
static DEFINE_SPINLOCK(reg_pending_beacons_lock);
static LIST_HEAD(reg_beacon_list); /* rtnl */

struct reg_regdb_apply_request {
	struct list_head list;
	struct wiphy *wiphy;
	struct ieee80211_regdomain *regd;
};
static LIST_HEAD(reg_regd_list);
static DEFINE_SPINLOCK(reg_regd_lock);

static void reg_todo(struct work_struct *work);
static struct work_struct reg_work;
static void reg_check_chans_work(struct work_struct *work);
static struct delayed_work reg_check_chans;

const char *reg_db_version(void)
{
	return regdb_version;
}

/* ---- helpers on domains ---- */

bool is_world_regdom(const char *alpha2)
{
	return alpha2 && alpha2[0] == '0' && alpha2[1] == '0';
}

static bool is_unknown_alpha2(const char *alpha2)
{
	return alpha2 && alpha2[0] == '9' && alpha2[1] == '9';
}

static bool is_intersected_alpha2(const char *alpha2)
{
	return alpha2 && alpha2[0] == '9' && alpha2[1] == '8';
}

static bool is_an_alpha2(const char *alpha2)
{
	return alpha2 && isalpha(alpha2[0]) && isalpha(alpha2[1]);
}

static bool alpha2_equal(const char *a, const char *b)
{
	return a && b && a[0] == b[0] && a[1] == b[1];
}

bool reg_is_valid_request(const char *alpha2)
{
	struct regulatory_request *lr;
	bool ret;

	rcu_read_lock();
	lr = rcu_dereference(last_request);
	ret = lr && !lr->processed ? false : true;
	if (lr && ret)
		ret = alpha2_equal(lr->alpha2, alpha2);
	rcu_read_unlock();
	return ret;
}

const struct ieee80211_regdomain *get_cfg80211_regdom(void)
{
	return rcu_dereference_rtnl(cfg80211_regdomain);
}

const struct ieee80211_regdomain *get_wiphy_regdom(struct wiphy *wiphy)
{
	return rcu_dereference_rtnl(wiphy->regd);
}

void reg_get_last_request(struct regulatory_request *out)
{
	struct regulatory_request *lr;

	rcu_read_lock();
	lr = rcu_dereference(last_request);
	if (lr)
		*out = *lr;
	else
		memset(out, 0, sizeof(*out));
	rcu_read_unlock();
}

bool reg_last_request_cell_base(void)
{
	struct regulatory_request lr;

	reg_get_last_request(&lr);
	return lr.initiator == NL80211_REGDOM_SET_BY_USER &&
	       lr.user_reg_hint_type == NL80211_USER_REG_HINT_CELL_BASE;
}

const char *reg_initiator_name(enum nl80211_reg_initiator initiator)
{
	switch (initiator) {
	case NL80211_REGDOM_SET_BY_CORE:
		return "core";
	case NL80211_REGDOM_SET_BY_USER:
		return "user";
	case NL80211_REGDOM_SET_BY_DRIVER:
		return "driver";
	case NL80211_REGDOM_SET_BY_COUNTRY_IE:
		return "country element";
	default:
		WARN_ON(1);
		return "bug";
	}
}

static bool is_valid_reg_rule(const struct ieee80211_reg_rule *rule)
{
	const struct ieee80211_freq_range *fr = &rule->freq_range;
	u32 freq_diff;

	if (fr->start_freq_khz == 0 || fr->end_freq_khz == 0)
		return false;
	if (fr->start_freq_khz > fr->end_freq_khz)
		return false;
	freq_diff = fr->end_freq_khz - fr->start_freq_khz;
	/* A maximum bandwidth of 0 is valid: with NL80211_RRF_AUTO_BW the
	 * width comes from the adjacent rules (reg_get_max_bandwidth), and
	 * drivers build their rules that way (iwlwifi, one rule per channel). */
	if (fr->end_freq_khz <= fr->start_freq_khz ||
	    fr->max_bandwidth_khz > freq_diff)
		return false;
	return true;
}

bool reg_is_valid_rd(const struct ieee80211_regdomain *rd)
{
	if (!rd->n_reg_rules || rd->n_reg_rules > NL80211_MAX_SUPP_REG_RULES)
		return false;
	for (u32 i = 0; i < rd->n_reg_rules; i++)
		if (!is_valid_reg_rule(&rd->reg_rules[i]))
			return false;
	return true;
}

struct ieee80211_regdomain *reg_copy_regd(const struct ieee80211_regdomain *src)
{
	struct ieee80211_regdomain *regd;

	regd = kzalloc(struct_size(regd, reg_rules, src->n_reg_rules),
		       GFP_KERNEL);
	if (!regd)
		return NULL;
	memcpy(regd, src, struct_size(regd, reg_rules, src->n_reg_rules));
	return regd;
}

static void rcu_free_regdom(const struct ieee80211_regdomain *r)
{
	if (!r)
		return;
	kfree_rcu((struct ieee80211_regdomain *)r, rcu_head);
}

/* ---- the database ---- */

static const struct regdb_country *regdb_find(const char *alpha2)
{
	unsigned int lo = 0, hi = regdb_n_countries;

	while (lo < hi) {
		unsigned int mid = lo + (hi - lo) / 2;
		const struct regdb_country *c = &regdb_countries[mid];
		int d = (int)(u8)c->alpha2[0] - (int)(u8)alpha2[0];

		if (!d)
			d = (int)(u8)c->alpha2[1] - (int)(u8)alpha2[1];
		if (!d)
			return c;
		if (d < 0)
			lo = mid + 1;
		else
			hi = mid;
	}
	return NULL;
}

static void regdb_fill_rule(struct ieee80211_reg_rule *rrule,
			    const struct regdb_rule *r)
{
	memset(rrule, 0, sizeof(*rrule));
	rrule->freq_range.start_freq_khz = r->start_khz;
	rrule->freq_range.end_freq_khz = r->end_khz;
	rrule->freq_range.max_bandwidth_khz = r->max_bw_khz;
	rrule->power_rule.max_antenna_gain = 0;
	rrule->power_rule.max_eirp = r->max_eirp_mbm;
	rrule->flags = r->flags;
	rrule->dfs_cac_ms = 0;
	if (r->wmm >= 0 && (unsigned int)r->wmm < regdb_n_wmm_rules) {
		const struct regdb_wmm *w = &regdb_wmm_rules[r->wmm];

		for (int i = 0; i < IEEE80211_NUM_ACS; i++) {
			rrule->wmm_rule.client[i].cw_min = w->client[i].cw_min;
			rrule->wmm_rule.client[i].cw_max = w->client[i].cw_max;
			rrule->wmm_rule.client[i].aifsn = w->client[i].aifsn;
			rrule->wmm_rule.client[i].cot = w->client[i].cot;
			rrule->wmm_rule.ap[i].cw_min = w->ap[i].cw_min;
			rrule->wmm_rule.ap[i].cw_max = w->ap[i].cw_max;
			rrule->wmm_rule.ap[i].aifsn = w->ap[i].aifsn;
			rrule->wmm_rule.ap[i].cot = w->ap[i].cot;
		}
		rrule->has_wmm = true;
	}
}

/* A new domain for `alpha2' from the database: 0, -ENODATA (unknown
 * country), -ENOMEM. */
int reg_query_regdb_rules(const char *alpha2, struct ieee80211_regdomain **out)
{
	const struct regdb_country *c = regdb_find(alpha2);
	struct ieee80211_regdomain *rd;

	*out = NULL;
	if (!c || !c->n_rules)
		return -ENODATA;
	if (WARN_ON((unsigned int)c->first_rule + c->n_rules > regdb_n_rules))
		return -ENODATA;
	rd = kzalloc(struct_size(rd, reg_rules, c->n_rules), GFP_KERNEL);
	if (!rd)
		return -ENOMEM;
	rd->n_reg_rules = c->n_rules;
	rd->alpha2[0] = c->alpha2[0];
	rd->alpha2[1] = c->alpha2[1];
	rd->dfs_region = c->dfs_region;
	for (unsigned int i = 0; i < c->n_rules; i++)
		regdb_fill_rule(&rd->reg_rules[i],
				&regdb_rules[c->first_rule + i]);
	*out = rd;
	return 0;
}

int reg_query_regdb_wmm(char *alpha2, int freq, struct ieee80211_reg_rule *rule)
{
	const struct regdb_country *c;

	if (!alpha2 || !rule)
		return -EINVAL;
	c = regdb_find(alpha2);
	if (!c)
		return -ENODATA;
	for (unsigned int i = 0; i < c->n_rules; i++) {
		const struct regdb_rule *r = &regdb_rules[c->first_rule + i];
		u32 khz = MHZ_TO_KHZ((u32)freq);

		if (r->wmm < 0 || khz < r->start_khz || khz > r->end_khz)
			continue;
		regdb_fill_rule(rule, r);
		return 0;
	}
	return -ENODATA;
}

bool regulatory_pre_cac_allowed(struct wiphy *wiphy)
{
	const struct ieee80211_regdomain *regd;
	bool allowed = false;

	rcu_read_lock();
	regd = rcu_dereference(cfg80211_regdomain);
	/* only in an ETSI domain, as the design allows it */
	if (regd && regd->dfs_region == NL80211_DFS_ETSI) {
		const struct ieee80211_regdomain *wregd =
			rcu_dereference(wiphy->regd);

		allowed = !wregd || wregd->dfs_region == NL80211_DFS_ETSI;
	}
	rcu_read_unlock();
	return allowed;
}

/* ---- rules and channels ---- */

static bool freq_in_rule_band(const struct ieee80211_freq_range *freq_range,
			      u32 freq_khz)
{
	/* channels of one band: 2.4 GHz, 5/6 GHz and 60 GHz are distinct */
#define ONE_GHZ_IN_KHZ 1000000
	u32 limit = freq_khz > 45 * ONE_GHZ_IN_KHZ ? 20 * ONE_GHZ_IN_KHZ :
						     2 * ONE_GHZ_IN_KHZ;

	if (abs((int)freq_khz - (int)freq_range->start_freq_khz) <= (int)limit)
		return true;
	if (abs((int)freq_khz - (int)freq_range->end_freq_khz) <= (int)limit)
		return true;
	return false;
#undef ONE_GHZ_IN_KHZ
}

bool cfg80211_does_bw_fit_range(const struct ieee80211_freq_range *freq_range,
				u32 center_freq_khz, u32 bw_khz)
{
	u32 start_freq_khz, end_freq_khz;

	start_freq_khz = center_freq_khz - (bw_khz / 2);
	end_freq_khz = center_freq_khz + (bw_khz / 2);
	if (start_freq_khz >= freq_range->start_freq_khz &&
	    end_freq_khz <= freq_range->end_freq_khz)
		return true;
	return false;
}

const struct ieee80211_reg_rule *
freq_reg_info_regd(u32 center_freq, const struct ieee80211_regdomain *regd,
		   u32 bw)
{
	bool band_rule_found = false;
	bool bw_fits = false;

	if (!regd)
		return ERR_PTR(-EINVAL);
	for (u32 i = 0; i < regd->n_reg_rules; i++) {
		const struct ieee80211_reg_rule *rr = &regd->reg_rules[i];
		const struct ieee80211_freq_range *fr = &rr->freq_range;

		/* a rule of the band at all? then ERANGE becomes EINVAL */
		if (!band_rule_found)
			band_rule_found = freq_in_rule_band(fr, center_freq);
		bw_fits = cfg80211_does_bw_fit_range(fr, center_freq, bw);
		if (band_rule_found && bw_fits)
			return rr;
	}
	if (!band_rule_found)
		return ERR_PTR(-ERANGE);
	return ERR_PTR(-EINVAL);
}

static const struct ieee80211_regdomain *reg_get_regdomain(struct wiphy *wiphy)
{
	struct regulatory_request lr;

	reg_get_last_request(&lr);
	/* the driver's domain, unless a country element or the user said
	 * more */
	if (lr.initiator != NL80211_REGDOM_SET_BY_COUNTRY_IE &&
	    lr.initiator != NL80211_REGDOM_SET_BY_USER &&
	    rcu_access_pointer(wiphy->regd))
		return get_wiphy_regdom(wiphy);
	return get_cfg80211_regdom();
}

static const struct ieee80211_reg_rule *
__freq_reg_info(struct wiphy *wiphy, u32 center_freq, u32 min_bw)
{
	const struct ieee80211_regdomain *regd = reg_get_regdomain(wiphy);
	static const u32 bws[] = { 0, 1, 2, 4, 5, 8, 10, 16, 20 };
	const struct ieee80211_reg_rule *reg_rule = ERR_PTR(-ERANGE);
	int i = ARRAY_SIZE(bws) - 1;
	u32 bw;

	for (bw = MHZ_TO_KHZ(bws[i]); bw >= min_bw && i > 0;
	     bw = MHZ_TO_KHZ(bws[--i])) {
		reg_rule = freq_reg_info_regd(center_freq, regd, bw);
		if (!IS_ERR(reg_rule))
			return reg_rule;
	}
	return reg_rule;
}

const struct ieee80211_reg_rule *freq_reg_info(struct wiphy *wiphy,
					       u32 center_freq)
{
	u32 min_bw = center_freq < MHZ_TO_KHZ(1000) ? 1 : 20;

	return __freq_reg_info(wiphy, center_freq, MHZ_TO_KHZ(min_bw));
}

/* The widest bandwidth a rule allows; with AUTO_BW the adjacent rules
 * of the domain are joined. */
static u32 reg_get_max_bandwidth_from_range(const struct ieee80211_regdomain *rd,
					    const struct ieee80211_reg_rule *rule)
{
	const struct ieee80211_freq_range *freq_range = &rule->freq_range;
	const struct ieee80211_freq_range *freq_range_tmp;
	const struct ieee80211_reg_rule *tmp;
	u32 start_freq, end_freq, idx, no;

	for (idx = 0; idx < rd->n_reg_rules; idx++)
		if (rule == &rd->reg_rules[idx])
			break;
	if (idx == rd->n_reg_rules)
		return 0;
	/* down */
	for (no = idx; no; no--) {
		tmp = &rd->reg_rules[no - 1];
		freq_range_tmp = &tmp->freq_range;
		if (freq_range_tmp->end_freq_khz < freq_range->start_freq_khz)
			break;
		freq_range = freq_range_tmp;
	}
	start_freq = freq_range->start_freq_khz;
	/* up */
	freq_range = &rule->freq_range;
	for (no = idx; no < rd->n_reg_rules - 1; no++) {
		tmp = &rd->reg_rules[no + 1];
		freq_range_tmp = &tmp->freq_range;
		if (freq_range_tmp->start_freq_khz > freq_range->end_freq_khz)
			break;
		freq_range = freq_range_tmp;
	}
	end_freq = freq_range->end_freq_khz;
	return end_freq - start_freq;
}

unsigned int reg_get_max_bandwidth(const struct ieee80211_regdomain *rd,
				   const struct ieee80211_reg_rule *rule)
{
	unsigned int bw = reg_get_max_bandwidth_from_range(rd, rule);

	if (rule->flags & NL80211_RRF_NO_320MHZ)
		bw = min_t(unsigned int, bw, MHZ_TO_KHZ(160));
	if (rule->flags & NL80211_RRF_NO_160MHZ)
		bw = min_t(unsigned int, bw, MHZ_TO_KHZ(80));
	if (rule->flags & NL80211_RRF_NO_80MHZ)
		bw = min_t(unsigned int, bw, MHZ_TO_KHZ(40));
	/* HT40 in both directions forbidden: 20 MHz */
	if ((rule->flags & NL80211_RRF_NO_HT40MINUS) &&
	    (rule->flags & NL80211_RRF_NO_HT40PLUS))
		bw = min_t(unsigned int, bw, MHZ_TO_KHZ(20));
	return bw;
}

static u32 map_regdom_flags(u32 rd_flags)
{
	u32 channel_flags = 0;

	if (rd_flags & NL80211_RRF_NO_IR_ALL)
		channel_flags |= IEEE80211_CHAN_NO_IR;
	if (rd_flags & NL80211_RRF_DFS)
		channel_flags |= IEEE80211_CHAN_RADAR;
	if (rd_flags & NL80211_RRF_NO_OFDM)
		channel_flags |= IEEE80211_CHAN_NO_OFDM;
	if (rd_flags & NL80211_RRF_NO_OUTDOOR)
		channel_flags |= IEEE80211_CHAN_INDOOR_ONLY;
	if (rd_flags & NL80211_RRF_IR_CONCURRENT)
		channel_flags |= IEEE80211_CHAN_IR_CONCURRENT;
	if (rd_flags & NL80211_RRF_NO_HT40MINUS)
		channel_flags |= IEEE80211_CHAN_NO_HT40MINUS;
	if (rd_flags & NL80211_RRF_NO_HT40PLUS)
		channel_flags |= IEEE80211_CHAN_NO_HT40PLUS;
	if (rd_flags & NL80211_RRF_NO_80MHZ)
		channel_flags |= IEEE80211_CHAN_NO_80MHZ;
	if (rd_flags & NL80211_RRF_NO_160MHZ)
		channel_flags |= IEEE80211_CHAN_NO_160MHZ;
	if (rd_flags & NL80211_RRF_NO_HE)
		channel_flags |= IEEE80211_CHAN_NO_HE;
	if (rd_flags & NL80211_RRF_NO_320MHZ)
		channel_flags |= IEEE80211_CHAN_NO_320MHZ;
	if (rd_flags & NL80211_RRF_NO_EHT)
		channel_flags |= IEEE80211_CHAN_NO_EHT;
	if (rd_flags & NL80211_RRF_DFS_CONCURRENT)
		channel_flags |= IEEE80211_CHAN_DFS_CONCURRENT;
	if (rd_flags & NL80211_RRF_NO_6GHZ_VLP_CLIENT)
		channel_flags |= IEEE80211_CHAN_NO_6GHZ_VLP_CLIENT;
	if (rd_flags & NL80211_RRF_NO_6GHZ_AFC_CLIENT)
		channel_flags |= IEEE80211_CHAN_NO_6GHZ_AFC_CLIENT;
	if (rd_flags & NL80211_RRF_PSD)
		channel_flags |= IEEE80211_CHAN_PSD;
	if (rd_flags & NL80211_RRF_ALLOW_6GHZ_VLP_AP)
		channel_flags |= IEEE80211_CHAN_ALLOW_6GHZ_VLP_AP;
	if (rd_flags & NL80211_RRF_ALLOW_20MHZ_ACTIVITY)
		channel_flags |= IEEE80211_CHAN_ALLOW_20MHZ_ACTIVITY;
	if (rd_flags & NL80211_RRF_NO_UHR)
		channel_flags |= IEEE80211_CHAN_NO_UHR;
	return channel_flags;
}

static u32 reg_rule_to_chan_bw_flags(const struct ieee80211_regdomain *regd,
				     const struct ieee80211_reg_rule *reg_rule,
				     const struct ieee80211_channel *chan)
{
	const struct ieee80211_freq_range *freq_range = &reg_rule->freq_range;
	u32 max_bandwidth_khz = freq_range->max_bandwidth_khz;
	u32 center_freq_khz = ieee80211_channel_to_khz(chan);
	u32 bw_flags = 0;

	if (reg_rule->flags & NL80211_RRF_AUTO_BW)
		max_bandwidth_khz = reg_get_max_bandwidth(regd, reg_rule);
	/* sub-1 GHz channels: only the S1G widths */
	if (chan->band == NL80211_BAND_S1GHZ) {
		if (max_bandwidth_khz < MHZ_TO_KHZ(16))
			bw_flags |= IEEE80211_CHAN_NO_16MHZ;
		if (max_bandwidth_khz < MHZ_TO_KHZ(8))
			bw_flags |= IEEE80211_CHAN_NO_8MHZ;
		if (max_bandwidth_khz < MHZ_TO_KHZ(4))
			bw_flags |= IEEE80211_CHAN_NO_4MHZ;
		return bw_flags;
	}
	/* a rule means at least 5 MHz fit */
	if (!cfg80211_does_bw_fit_range(freq_range, center_freq_khz,
					MHZ_TO_KHZ(10)))
		bw_flags |= IEEE80211_CHAN_NO_10MHZ;
	if (!cfg80211_does_bw_fit_range(freq_range, center_freq_khz,
					MHZ_TO_KHZ(20)))
		bw_flags |= IEEE80211_CHAN_NO_20MHZ;
	if (max_bandwidth_khz < MHZ_TO_KHZ(10))
		bw_flags |= IEEE80211_CHAN_NO_10MHZ;
	if (max_bandwidth_khz < MHZ_TO_KHZ(20))
		bw_flags |= IEEE80211_CHAN_NO_20MHZ;
	if (max_bandwidth_khz < MHZ_TO_KHZ(40))
		bw_flags |= IEEE80211_CHAN_NO_HT40;
	if (max_bandwidth_khz < MHZ_TO_KHZ(80))
		bw_flags |= IEEE80211_CHAN_NO_80MHZ;
	if (max_bandwidth_khz < MHZ_TO_KHZ(160))
		bw_flags |= IEEE80211_CHAN_NO_160MHZ;
	if (max_bandwidth_khz < MHZ_TO_KHZ(320))
		bw_flags |= IEEE80211_CHAN_NO_320MHZ;
	return bw_flags;
}

static void handle_channel_single_rule(struct wiphy *wiphy,
				       enum nl80211_reg_initiator initiator,
				       struct ieee80211_channel *chan,
				       u32 flags,
				       const struct regulatory_request *lr,
				       struct wiphy *request_wiphy,
				       const struct ieee80211_reg_rule *reg_rule)
{
	const struct ieee80211_power_rule *power_rule = &reg_rule->power_rule;
	const struct ieee80211_regdomain *regd = reg_get_regdomain(wiphy);
	u32 bw_flags = reg_rule_to_chan_bw_flags(regd, reg_rule, chan);

	if (lr->initiator == NL80211_REGDOM_SET_BY_DRIVER && request_wiphy &&
	    request_wiphy == wiphy &&
	    request_wiphy->regulatory_flags & REGULATORY_STRICT_REG) {
		/* the driver's own hint is what it may use, for good */
		chan->flags = chan->orig_flags = map_regdom_flags(reg_rule->flags) |
						 bw_flags;
		chan->max_antenna_gain = chan->orig_mag =
			(int)MBI_TO_DBI(power_rule->max_antenna_gain);
		chan->max_reg_power = chan->max_power = chan->orig_mpwr =
			(int)MBM_TO_DBM(power_rule->max_eirp);
		if (chan->flags & IEEE80211_CHAN_RADAR) {
			chan->dfs_cac_ms = IEEE80211_DFS_MIN_CAC_TIME_MS;
			if (reg_rule->dfs_cac_ms)
				chan->dfs_cac_ms = reg_rule->dfs_cac_ms;
		}
		if (chan->flags & IEEE80211_CHAN_PSD)
			chan->psd = reg_rule->psd;
		return;
	}

	(void)initiator;
	chan->dfs_state = NL80211_DFS_USABLE;
	chan->dfs_state_entered = jiffies;
	chan->beacon_found = false;
	chan->flags = flags | bw_flags | map_regdom_flags(reg_rule->flags);
	chan->max_antenna_gain = min_t(int, chan->orig_mag,
				       MBI_TO_DBI(power_rule->max_antenna_gain));
	chan->max_reg_power = (int)MBM_TO_DBM(power_rule->max_eirp);
	if (chan->flags & IEEE80211_CHAN_RADAR) {
		if (reg_rule->dfs_cac_ms)
			chan->dfs_cac_ms = reg_rule->dfs_cac_ms;
		else
			chan->dfs_cac_ms = IEEE80211_DFS_MIN_CAC_TIME_MS;
	}
	if (chan->flags & IEEE80211_CHAN_PSD)
		chan->psd = reg_rule->psd;
	if (chan->orig_mpwr) {
		/* a device that follows the AP's power limit */
		if (wiphy->regulatory_flags & REGULATORY_COUNTRY_IE_FOLLOW_POWER &&
		    lr->initiator == NL80211_REGDOM_SET_BY_COUNTRY_IE)
			chan->max_power = chan->max_reg_power;
		else
			chan->max_power = min(chan->orig_mpwr,
					      chan->max_reg_power);
	} else {
		chan->max_power = chan->max_reg_power;
	}
}

static void handle_channel(struct wiphy *wiphy,
			   enum nl80211_reg_initiator initiator,
			   struct ieee80211_channel *chan,
			   const struct regulatory_request *lr)
{
	const u32 orig_chan_freq = ieee80211_channel_to_khz(chan);
	const struct ieee80211_reg_rule *rule;
	struct wiphy *request_wiphy = NULL;
	u32 flags = chan->orig_flags;

	rule = freq_reg_info(wiphy, orig_chan_freq);
	if (lr->wiphy_idx >= 0)
		request_wiphy = wiphy_idx_to_wiphy(lr->wiphy_idx);
	if (IS_ERR(rule)) {
		/* no rule for the frequency at all: off.  A country
		 * element that says nothing about a band leaves the band
		 * as it is (-ERANGE). */
		if (initiator == NL80211_REGDOM_SET_BY_COUNTRY_IE &&
		    PTR_ERR(rule) == -ERANGE)
			return;
		if (lr->initiator == NL80211_REGDOM_SET_BY_DRIVER &&
		    request_wiphy && request_wiphy == wiphy &&
		    request_wiphy->regulatory_flags & REGULATORY_STRICT_REG) {
			chan->orig_flags |= IEEE80211_CHAN_DISABLED;
			chan->flags = chan->orig_flags;
			return;
		}
		chan->flags |= IEEE80211_CHAN_DISABLED;
		return;
	}
	handle_channel_single_rule(wiphy, initiator, chan, flags, lr,
				   request_wiphy, rule);
}

static void handle_band(struct wiphy *wiphy, enum nl80211_reg_initiator initiator,
			struct ieee80211_supported_band *sband,
			const struct regulatory_request *lr)
{
	for (int i = 0; i < sband->n_channels; i++)
		handle_channel(wiphy, initiator, &sband->channels[i], lr);
}

static bool is_ht40_allowed(struct ieee80211_channel *chan)
{
	if (!chan)
		return false;
	if (chan->flags & IEEE80211_CHAN_DISABLED)
		return false;
	/* the rules forbid HT40 completely */
	if ((chan->flags & IEEE80211_CHAN_NO_HT40) == IEEE80211_CHAN_NO_HT40)
		return false;
	return true;
}

static void reg_process_ht_flags_channel(struct wiphy *wiphy,
					 struct ieee80211_channel *channel)
{
	struct ieee80211_supported_band *sband = wiphy->bands[channel->band];
	struct ieee80211_channel *channel_before = NULL, *channel_after = NULL;
	const struct ieee80211_regdomain *regd;
	u32 flags = 0;

	if (!is_ht40_allowed(channel)) {
		channel->flags |= IEEE80211_CHAN_NO_HT40;
		return;
	}
	/* HT40- needs the channel 20 MHz below, HT40+ the one above */
	for (int i = 0; i < sband->n_channels; i++) {
		struct ieee80211_channel *c = &sband->channels[i];

		if (c->center_freq == (channel->center_freq - 20))
			channel_before = c;
		if (c->center_freq == (channel->center_freq + 20))
			channel_after = c;
	}
	regd = get_wiphy_regdom(wiphy);
	if (regd) {
		const struct ieee80211_reg_rule *reg_rule =
			freq_reg_info_regd(MHZ_TO_KHZ(channel->center_freq),
					   regd, MHZ_TO_KHZ(20));

		if (!IS_ERR(reg_rule))
			flags = reg_rule->flags;
	}
	if (!is_ht40_allowed(channel_before) ||
	    flags & NL80211_RRF_NO_HT40MINUS)
		channel->flags |= IEEE80211_CHAN_NO_HT40MINUS;
	else
		channel->flags &= ~IEEE80211_CHAN_NO_HT40MINUS;
	if (!is_ht40_allowed(channel_after) ||
	    flags & NL80211_RRF_NO_HT40PLUS)
		channel->flags |= IEEE80211_CHAN_NO_HT40PLUS;
	else
		channel->flags &= ~IEEE80211_CHAN_NO_HT40PLUS;
}

static void reg_process_ht_flags(struct wiphy *wiphy)
{
	for (int b = 0; b < NUM_NL80211_BANDS; b++) {
		struct ieee80211_supported_band *sband = wiphy->bands[b];

		if (!sband)
			continue;
		for (int i = 0; i < sband->n_channels; i++)
			reg_process_ht_flags_channel(wiphy, &sband->channels[i]);
	}
}

/* ---- beacon hints ---- */

static void handle_reg_beacon(struct wiphy *wiphy, unsigned int chan_idx,
			      struct reg_beacon *reg_beacon)
{
	struct ieee80211_supported_band *sband;
	struct ieee80211_channel *chan;
	struct ieee80211_channel chan_before;
	bool channel_changed = false;

	sband = wiphy->bands[reg_beacon->chan.band];
	chan = &sband->channels[chan_idx];
	if (likely(!ieee80211_channel_equal(chan, &reg_beacon->chan)))
		return;
	if (chan->beacon_found)
		return;
	chan->beacon_found = true;
	if (chan->flags & IEEE80211_CHAN_RADAR)
		return;
	if (wiphy->regulatory_flags & REGULATORY_DISABLE_BEACON_HINTS)
		return;
	chan_before = *chan;
	if (chan->flags & IEEE80211_CHAN_NO_IR) {
		chan->flags &= ~IEEE80211_CHAN_NO_IR;
		channel_changed = true;
	}
	if (channel_changed)
		nl80211_send_beacon_hint_event(wiphy, &chan_before, chan);
}

static void wiphy_update_new_beacon(struct wiphy *wiphy,
				    struct reg_beacon *reg_beacon)
{
	struct ieee80211_supported_band *sband;

	if (!wiphy->bands[reg_beacon->chan.band])
		return;
	sband = wiphy->bands[reg_beacon->chan.band];
	for (int i = 0; i < sband->n_channels; i++)
		handle_reg_beacon(wiphy, (unsigned int)i, reg_beacon);
}

static void wiphy_update_beacon_reg(struct wiphy *wiphy)
{
	struct reg_beacon *reg_beacon;

	list_for_each_entry(reg_beacon, &reg_beacon_list, list)
		wiphy_update_new_beacon(wiphy, reg_beacon);
}

static bool reg_is_world_roaming(struct wiphy *wiphy)
{
	const struct ieee80211_regdomain *cr = get_cfg80211_regdom();
	const struct ieee80211_regdomain *wr = get_wiphy_regdom(wiphy);
	struct regulatory_request lr;

	reg_get_last_request(&lr);
	if (cr && (is_world_regdom(cr->alpha2) || (wr && is_world_regdom(wr->alpha2))))
		return true;
	if (lr.initiator != NL80211_REGDOM_SET_BY_COUNTRY_IE &&
	    wiphy->regulatory_flags & REGULATORY_CUSTOM_REG)
		return true;
	return false;
}

static void reg_process_beacons(struct wiphy *wiphy)
{
	/* the hints matter only while world roaming */
	if (!reg_is_world_roaming(wiphy))
		return;
	wiphy_update_beacon_reg(wiphy);
}

static void reg_process_pending_beacon_hints(void)
{
	struct cfg80211_registered_device *rdev;
	struct reg_beacon *pending, *tmp;
	unsigned long flags;

	ASSERT_RTNL();
	spin_lock_irqsave(&reg_pending_beacons_lock, flags);
	list_for_each_entry_safe(pending, tmp, &reg_pending_beacons, list) {
		list_del_init(&pending->list);
		spin_unlock_irqrestore(&reg_pending_beacons_lock, flags);
		list_for_each_entry(rdev, &cfg80211_rdev_list, list)
			if (reg_is_world_roaming(&rdev->wiphy))
				wiphy_update_new_beacon(&rdev->wiphy, pending);
		list_add_tail(&pending->list, &reg_beacon_list);
		spin_lock_irqsave(&reg_pending_beacons_lock, flags);
	}
	spin_unlock_irqrestore(&reg_pending_beacons_lock, flags);
}

int regulatory_hint_found_beacon(struct wiphy *wiphy,
				 struct ieee80211_channel *beacon_chan,
				 gfp_t gfp)
{
	struct reg_beacon *reg_beacon;
	unsigned long flags;
	bool processing;

	if (beacon_chan->beacon_found ||
	    beacon_chan->flags & IEEE80211_CHAN_RADAR ||
	    (beacon_chan->band == NL80211_BAND_2GHZ &&
	     !(wiphy->regulatory_flags & REGULATORY_DISABLE_BEACON_HINTS) &&
	     !(beacon_chan->flags & IEEE80211_CHAN_NO_IR)))
		return 0;
	if (!(beacon_chan->flags & IEEE80211_CHAN_NO_IR))
		return 0;
	spin_lock_irqsave(&reg_pending_beacons_lock, flags);
	processing = false;
	{
		struct reg_beacon *rb;

		list_for_each_entry(rb, &reg_pending_beacons, list)
			if (ieee80211_channel_equal(beacon_chan, &rb->chan))
				processing = true;
	}
	spin_unlock_irqrestore(&reg_pending_beacons_lock, flags);
	if (processing)
		return 0;
	reg_beacon = kzalloc(sizeof(*reg_beacon), gfp);
	if (!reg_beacon)
		return -ENOMEM;
	memcpy(&reg_beacon->chan, beacon_chan, sizeof(struct ieee80211_channel));
	spin_lock_irqsave(&reg_pending_beacons_lock, flags);
	list_add_tail(&reg_beacon->list, &reg_pending_beacons);
	spin_unlock_irqrestore(&reg_pending_beacons_lock, flags);
	schedule_work(&reg_work);
	return 0;
}

/* ---- enforcement: interfaces on channels no longer allowed ---- */

int cfg80211_get_unii(int freq)
{
	if (freq >= 5150 && freq <= 5250)
		return 0; /* UNII-1 */
	if (freq > 5250 && freq <= 5350)
		return 1; /* UNII-2A */
	if (freq > 5350 && freq <= 5470)
		return 2; /* UNII-2B */
	if (freq > 5470 && freq <= 5725)
		return 3; /* UNII-2C */
	if (freq > 5725 && freq <= 5825)
		return 4; /* UNII-3 */
	if (freq > 5925 && freq <= 6425)
		return 5; /* UNII-5 */
	if (freq > 6425 && freq <= 6525)
		return 6; /* UNII-6 */
	if (freq > 6525 && freq <= 6875)
		return 7; /* UNII-7 */
	if (freq > 6875 && freq <= 7125)
		return 8; /* UNII-8 */
	return -EINVAL;
}

/* May `wdev' stay where it operates (wiphy lock held)?  An interface
 * that is down, or not operating, may.  Beaconing interfaces (AP, GO,
 * IBSS, mesh) need a channel they may still beacon on (with the relaxed
 * rules where they apply); a station's link needs its current channel
 * definition (as the driver reports it, else the BSS's 20 MHz channel)
 * still enabled; NAN needs every channel it uses fit for beaconing.  An
 * OCB interface's channel is taken but not judged; monitors, AP_VLANs,
 * P2P devices and the rest have nothing to enforce. */
static bool reg_wdev_chan_valid(struct wiphy *wiphy, struct wireless_dev *wdev)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct cfg80211_chan_def chandef = {};
	enum nl80211_iftype iftype = wdev->iftype;
	unsigned int link;

	lockdep_assert_wiphy(wiphy);
	if (!wdev_running(wdev))
		return true;

	/* NAN has no links: every channel of its schedule */
	if (iftype == NL80211_IFTYPE_NAN) {
		for (int i = 0; i < wdev->u.nan.n_channels; i++)
			if (!cfg80211_reg_can_beacon(wiphy,
						     &wdev->u.nan.chandefs[i],
						     NL80211_IFTYPE_NAN))
				return false;
		return true;
	}

	for (link = 0; link < ARRAY_SIZE(wdev->links); link++) {
		struct ieee80211_channel *chan;

		if (!wdev->valid_links && link > 0)
			break;
		if (wdev->valid_links && !(wdev->valid_links & BIT(link)))
			continue;
		switch (iftype) {
		case NL80211_IFTYPE_AP:
		case NL80211_IFTYPE_P2P_GO:
			if (!wdev->links[link].ap.beacon_interval)
				continue;
			chandef = wdev->links[link].ap.chandef;
			break;
		case NL80211_IFTYPE_MESH_POINT:
			if (!wdev->u.mesh.beacon_interval)
				continue;
			chandef = wdev->u.mesh.chandef;
			break;
		case NL80211_IFTYPE_ADHOC:
			if (!wdev->u.ibss.ssid_len)
				continue;
			chandef = wdev->u.ibss.chandef;
			break;
		case NL80211_IFTYPE_STATION:
		case NL80211_IFTYPE_P2P_CLIENT:
			/* the whole connection goes, not just this link */
			if (!wdev->links[link].client.current_bss)
				continue;
			chan = wdev->links[link].client.current_bss->pub.channel;
			if (!chan)
				continue;
			if (!rdev->ops->get_channel ||
			    rdev->ops->get_channel(wiphy, wdev, link, &chandef))
				cfg80211_chandef_create(&chandef, chan,
							NL80211_CHAN_NO_HT);
			break;
		case NL80211_IFTYPE_MONITOR:
		case NL80211_IFTYPE_AP_VLAN:
		case NL80211_IFTYPE_P2P_DEVICE:
			/* nothing to enforce */
			break;
		case NL80211_IFTYPE_OCB:
			if (!wdev->u.ocb.chandef.chan)
				continue;
			chandef = wdev->u.ocb.chandef;
			break;
		case NL80211_IFTYPE_NAN_DATA:
			/* checked with its NAN interface */
			break;
		case NL80211_IFTYPE_PD:
			/* no channel known; usable nearly everywhere */
			continue;
		default:
			WARN_ON_ONCE(1);
			break;
		}

		switch (iftype) {
		case NL80211_IFTYPE_AP:
		case NL80211_IFTYPE_P2P_GO:
		case NL80211_IFTYPE_ADHOC:
		case NL80211_IFTYPE_MESH_POINT:
			if (!cfg80211_reg_can_beacon_relax(wiphy, &chandef,
							   iftype))
				return false;
			break;
		case NL80211_IFTYPE_STATION:
		case NL80211_IFTYPE_P2P_CLIENT:
			if (!cfg80211_chandef_usable(wiphy, &chandef,
						     IEEE80211_CHAN_DISABLED))
				return false;
			break;
		default:
			break;
		}
	}
	return true;
}

/* Stopping NAN closes its data interfaces, which needs the rtnl: from a
 * work of its own. */
void reg_leave_invalid_nan_wk(struct work_struct *work)
{
	struct cfg80211_registered_device *rdev =
		container_of(work, struct cfg80211_registered_device,
			     reg_leave_nan_wk);
	struct wireless_dev *wdev;

	rtnl_lock();
	wiphy_lock(&rdev->wiphy);
	list_for_each_entry(wdev, &rdev->wiphy.wdev_list, list) {
		if (wdev->iftype != NL80211_IFTYPE_NAN)
			continue;
		if (!reg_wdev_chan_valid(&rdev->wiphy, wdev))
			cfg80211_leave_locked(rdev, wdev, -1);
	}
	wiphy_unlock(&rdev->wiphy);
	rtnl_unlock();
}

void reg_leave_invalid_chans_wk(struct wiphy *wiphy, struct wiphy_work *work)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	struct wireless_dev *wdev;

	(void)work;
	lockdep_assert_wiphy(wiphy);
	list_for_each_entry(wdev, &wiphy->wdev_list, list) {
		if (reg_wdev_chan_valid(wiphy, wdev))
			continue;
		if (wdev->iftype == NL80211_IFTYPE_NAN)
			schedule_work(&rdev->reg_leave_nan_wk);
		else
			cfg80211_leave_locked(rdev, wdev, -1);
	}
}

/* The grace period is over: every registered wiphy checks its
 * interfaces, under its own lock. */
static void reg_check_chans_work(struct work_struct *work)
{
	struct cfg80211_registered_device *rdev;

	(void)work;
	rcu_read_lock();
	list_for_each_entry_rcu(rdev, &cfg80211_rdev_list, list)
		wiphy_work_queue(&rdev->wiphy, &rdev->reg_check_chans_wk);
	rcu_read_unlock();
}

void reg_check_channels(void)
{
	/* user space gets the chance to do something nicer first (move
	 * to another channel, disconnect in order); every new change
	 * restarts the period */
	mod_delayed_work(system_power_efficient_wq, &reg_check_chans,
			 msecs_to_jiffies(REG_ENFORCE_GRACE_MS));
}

/* ---- applying a domain to the wiphys ---- */

static bool ignore_reg_update(struct wiphy *wiphy,
			      enum nl80211_reg_initiator initiator,
			      const struct regulatory_request *lr)
{
	if (wiphy->regulatory_flags & REGULATORY_WIPHY_SELF_MANAGED)
		return true;
	if (initiator == NL80211_REGDOM_SET_BY_CORE &&
	    wiphy->regulatory_flags & REGULATORY_CUSTOM_REG)
		return true;
	/* A strict wiphy (not custom) waits for its own domain: until its
	 * driver hint set wiphy->regd, only the world domain or a country
	 * element applies.  Once it has one, every request is applied: the
	 * channels never go beyond the driver's own domain (orig_flags). */
	if (wiphy->regulatory_flags & REGULATORY_STRICT_REG &&
	    !(wiphy->regulatory_flags & REGULATORY_CUSTOM_REG) &&
	    !rcu_access_pointer(wiphy->regd) &&
	    initiator != NL80211_REGDOM_SET_BY_COUNTRY_IE &&
	    !is_world_regdom(lr->alpha2))
		return true;
	/* cell base station hints are not trusted by any device here */
	if (lr->initiator == NL80211_REGDOM_SET_BY_USER &&
	    lr->user_reg_hint_type == NL80211_USER_REG_HINT_CELL_BASE)
		return true;
	return false;
}

static void reg_call_notifier(struct wiphy *wiphy,
			      struct regulatory_request *request)
{
	if (wiphy->reg_notifier)
		wiphy->reg_notifier(wiphy, request);
}

static void wiphy_update_regulatory(struct wiphy *wiphy,
				    enum nl80211_reg_initiator initiator)
{
	struct regulatory_request lr;

	ASSERT_RTNL();
	reg_get_last_request(&lr);
	if (ignore_reg_update(wiphy, initiator, &lr)) {
		/* A core (world) update skips a custom domain, but its
		 * driver is told: drivers restore their own domain from the
		 * notifier then (self-managed devices are not told). */
		if (initiator == NL80211_REGDOM_SET_BY_CORE &&
		    wiphy->regulatory_flags & REGULATORY_CUSTOM_REG &&
		    !(wiphy->regulatory_flags & REGULATORY_WIPHY_SELF_MANAGED))
			reg_call_notifier(wiphy, &lr);
		return;
	}
	lr.dfs_region = get_cfg80211_regdom() ?
				get_cfg80211_regdom()->dfs_region :
				NL80211_DFS_UNSET;
	for (int b = 0; b < NUM_NL80211_BANDS; b++)
		if (wiphy->bands[b])
			handle_band(wiphy, initiator, wiphy->bands[b], &lr);
	reg_process_beacons(wiphy);
	reg_process_ht_flags(wiphy);
	reg_call_notifier(wiphy, &lr);
}

static void update_all_wiphy_regulatory(enum nl80211_reg_initiator initiator)
{
	struct cfg80211_registered_device *rdev;

	ASSERT_RTNL();
	list_for_each_entry(rdev, &cfg80211_rdev_list, list)
		wiphy_update_regulatory(&rdev->wiphy, initiator);
	reg_check_channels();
}

static void handle_channel_custom(struct wiphy *wiphy,
				  struct ieee80211_channel *chan,
				  const struct ieee80211_regdomain *regd,
				  u32 min_bw)
{
	const struct ieee80211_reg_rule *reg_rule = NULL;
	const struct ieee80211_power_rule *power_rule;
	u32 bw, center_freq_khz, bw_flags;

	center_freq_khz = ieee80211_channel_to_khz(chan);
	for (bw = MHZ_TO_KHZ(20); bw >= min_bw; bw = bw / 2) {
		reg_rule = freq_reg_info_regd(center_freq_khz, regd, bw);
		if (!IS_ERR(reg_rule))
			break;
	}
	if (IS_ERR_OR_NULL(reg_rule)) {
		if (wiphy->regulatory_flags & REGULATORY_WIPHY_SELF_MANAGED) {
			chan->flags |= IEEE80211_CHAN_DISABLED;
		} else {
			chan->orig_flags |= IEEE80211_CHAN_DISABLED;
			chan->flags = chan->orig_flags;
		}
		return;
	}
	power_rule = &reg_rule->power_rule;
	bw_flags = reg_rule_to_chan_bw_flags(regd, reg_rule, chan);
	chan->dfs_state_entered = jiffies;
	chan->dfs_state = NL80211_DFS_USABLE;
	chan->beacon_found = false;
	if (wiphy->regulatory_flags & REGULATORY_WIPHY_SELF_MANAGED)
		chan->flags = chan->orig_flags | bw_flags |
			      map_regdom_flags(reg_rule->flags);
	else
		chan->flags |= map_regdom_flags(reg_rule->flags) | bw_flags;
	chan->max_antenna_gain = (int)MBI_TO_DBI(power_rule->max_antenna_gain);
	chan->max_reg_power = chan->max_power =
		(int)MBM_TO_DBM(power_rule->max_eirp);
	if (chan->flags & IEEE80211_CHAN_RADAR) {
		if (reg_rule->dfs_cac_ms)
			chan->dfs_cac_ms = reg_rule->dfs_cac_ms;
		else
			chan->dfs_cac_ms = IEEE80211_DFS_MIN_CAC_TIME_MS;
	}
	if (chan->flags & IEEE80211_CHAN_PSD)
		chan->psd = reg_rule->psd;
	chan->max_power = chan->max_reg_power;
}

static void handle_band_custom(struct wiphy *wiphy,
			       struct ieee80211_supported_band *sband,
			       const struct ieee80211_regdomain *regd)
{
	if (!sband)
		return;
	/* 20 MHz must fit in one rule: a narrower fit would enable a band
	 * edge channel (channel 12 under a 2402-2472 MHz rule) */
	for (int i = 0; i < sband->n_channels; i++)
		handle_channel_custom(wiphy, &sband->channels[i], regd,
				      MHZ_TO_KHZ(20));
}

void wiphy_apply_custom_regulatory(struct wiphy *wiphy,
				   const struct ieee80211_regdomain *regd)
{
	const struct ieee80211_regdomain *tmp;
	struct ieee80211_regdomain *new_regd;
	unsigned int bands_set = 0;

	might_sleep();
	WARN(!(wiphy->regulatory_flags & REGULATORY_CUSTOM_REG),
	     "wiphy should have REGULATORY_CUSTOM_REG\n");
	wiphy->regulatory_flags |= REGULATORY_CUSTOM_REG;
	for (int b = 0; b < NUM_NL80211_BANDS; b++) {
		if (!wiphy->bands[b])
			continue;
		handle_band_custom(wiphy, wiphy->bands[b], regd);
		bands_set++;
	}
	/* a domain without one of the wiphy's bands is a driver bug */
	WARN_ON(!bands_set);
	new_regd = reg_copy_regd(regd);
	if (!new_regd)
		return;
	rtnl_lock();
	wiphy_lock(wiphy);
	tmp = get_wiphy_regdom(wiphy);
	rcu_assign_pointer(wiphy->regd, new_regd);
	rcu_free_regdom(tmp);
	wiphy_unlock(wiphy);
	rtnl_unlock();
}

/* ---- setting the global domain ---- */

static void reset_regdomains(const struct ieee80211_regdomain *new_regdom)
{
	const struct ieee80211_regdomain *r;

	ASSERT_RTNL();
	r = get_cfg80211_regdom();
	rcu_assign_pointer(cfg80211_regdomain, new_regdom);
	/* the world domain object is kept for good */
	if (r && r != cfg80211_world_regdom)
		rcu_free_regdom(r);
}

static void reg_set_request_processed(struct regulatory_request *lr)
{
	lr->processed = true;
}

static void reg_update_last_request(struct regulatory_request *request)
{
	struct regulatory_request *lr;

	ASSERT_RTNL();
	lr = rcu_dereference_rtnl(last_request);
	if (lr == request)
		return;
	rcu_assign_pointer(last_request, request);
	if (lr)
		kfree_rcu(lr, rcu_head);
}

/* Apply `rd' (consumed) for `request' (consumed): the global domain,
 * the last request, every wiphy, the event. */
static void reg_apply(struct regulatory_request *request,
		      struct ieee80211_regdomain *rd)
{
	ASSERT_RTNL();
	if (rd)
		reset_regdomains(rd);
	reg_set_request_processed(request);
	reg_update_last_request(request);
	update_all_wiphy_regulatory(request->initiator);
	nl80211_send_reg_change_event(request);
}

static void reg_process_hint(struct regulatory_request *request)
{
	struct ieee80211_regdomain *rd = NULL;
	struct regulatory_request lr;
	struct wiphy *wiphy = NULL;
	int err;

	ASSERT_RTNL();
	reg_get_last_request(&lr);
	if (request->wiphy_idx >= 0)
		wiphy = wiphy_idx_to_wiphy(request->wiphy_idx);

	switch (request->initiator) {
	case NL80211_REGDOM_SET_BY_CORE:
		rd = reg_copy_regd(cfg80211_world_regdom);
		if (!rd)
			goto drop;
		reg_apply(request, rd);
		return;
	case NL80211_REGDOM_SET_BY_USER:
		if (is_world_regdom(request->alpha2)) {
			rd = reg_copy_regd(cfg80211_world_regdom);
			err = rd ? 0 : -ENOMEM;
		} else {
			err = reg_query_regdb_rules(request->alpha2, &rd);
		}
		if (err)
			goto drop;
		user_alpha2[0] = request->alpha2[0];
		user_alpha2[1] = request->alpha2[1];
		user_hint_type = request->user_reg_hint_type;
		reg_apply(request, rd);
		return;
	case NL80211_REGDOM_SET_BY_DRIVER:
		if (!wiphy)
			goto drop;
		err = reg_query_regdb_rules(request->alpha2, &rd);
		if (err)
			goto drop;
		/* the wiphy keeps its own copy (strict devices live by it) */
		{
			struct ieee80211_regdomain *copy = reg_copy_regd(rd);
			const struct ieee80211_regdomain *old;

			if (copy) {
				wiphy_lock(wiphy);
				old = get_wiphy_regdom(wiphy);
				rcu_assign_pointer(wiphy->regd, copy);
				rcu_free_regdom(old);
				wiphy_unlock(wiphy);
			}
		}
		/* a country set by the user, or learned from the AP, stays
		 * the global one */
		if (lr.initiator == NL80211_REGDOM_SET_BY_USER ||
		    lr.initiator == NL80211_REGDOM_SET_BY_COUNTRY_IE) {
			kfree(rd);
			reg_set_request_processed(request);
			wiphy_update_regulatory(wiphy, request->initiator);
			reg_check_channels();
			nl80211_send_wiphy_reg_change_event(request);
			kfree(request);
			return;
		}
		reg_apply(request, rd);
		return;
	case NL80211_REGDOM_SET_BY_COUNTRY_IE:
		if (!wiphy ||
		    wiphy->regulatory_flags & REGULATORY_COUNTRY_IE_IGNORE)
			goto drop;
		if (lr.initiator == NL80211_REGDOM_SET_BY_COUNTRY_IE &&
		    alpha2_equal(lr.alpha2, request->alpha2))
			goto drop; /* already in effect */
		err = reg_query_regdb_rules(request->alpha2, &rd);
		if (err)
			goto drop;
		reg_apply(request, rd);
		return;
	default:
		break;
	}
drop:
	kfree(request);
}

static void reg_process_self_managed_hint(struct wiphy *wiphy)
{
	struct cfg80211_registered_device *rdev = wiphy_to_rdev(wiphy);
	const struct ieee80211_regdomain *tmp;
	const struct ieee80211_regdomain *regd;
	struct regulatory_request request = {};

	ASSERT_RTNL();
	lockdep_assert_wiphy(wiphy);
	spin_lock(&reg_regd_lock);
	regd = rdev->requested_regd;
	rdev->requested_regd = NULL;
	spin_unlock(&reg_regd_lock);
	if (!regd)
		return;
	tmp = get_wiphy_regdom(wiphy);
	rcu_assign_pointer(wiphy->regd, regd);
	rcu_free_regdom(tmp);
	for (int b = 0; b < NUM_NL80211_BANDS; b++)
		handle_band_custom(wiphy, wiphy->bands[b], regd);
	reg_process_ht_flags(wiphy);
	request.wiphy_idx = get_wiphy_idx(wiphy);
	request.alpha2[0] = regd->alpha2[0];
	request.alpha2[1] = regd->alpha2[1];
	request.initiator = NL80211_REGDOM_SET_BY_DRIVER;
	if (wiphy->flags & WIPHY_FLAG_NOTIFY_REGDOM_BY_DRIVER)
		reg_call_notifier(wiphy, &request);
	nl80211_send_wiphy_reg_change_event(&request);
}

static void reg_process_self_managed_hints(void)
{
	struct cfg80211_registered_device *rdev;

	ASSERT_RTNL();
	list_for_each_entry(rdev, &cfg80211_rdev_list, list) {
		wiphy_lock(&rdev->wiphy);
		reg_process_self_managed_hint(&rdev->wiphy);
		wiphy_unlock(&rdev->wiphy);
	}
	reg_check_channels();
}

static void reg_todo(struct work_struct *work)
{
	struct regulatory_request *req;
	unsigned long flags;

	(void)work;
	rtnl_lock();
	for (;;) {
		spin_lock_irqsave(&reg_requests_lock, flags);
		req = list_first_entry_or_null(&reg_requests_list,
					       struct regulatory_request, list);
		if (req)
			list_del_init(&req->list);
		spin_unlock_irqrestore(&reg_requests_lock, flags);
		if (!req)
			break;
		reg_process_hint(req);
	}
	reg_process_pending_beacon_hints();
	reg_process_self_managed_hints();
	rtnl_unlock();
}

static void queue_regulatory_request(struct regulatory_request *request)
{
	unsigned long flags;

	request->alpha2[0] = toupper(request->alpha2[0]);
	request->alpha2[1] = toupper(request->alpha2[1]);
	spin_lock_irqsave(&reg_requests_lock, flags);
	list_add_tail(&request->list, &reg_requests_list);
	spin_unlock_irqrestore(&reg_requests_lock, flags);
	schedule_work(&reg_work);
}

/* ---- the hints ---- */

static int regulatory_hint_core(const char *alpha2)
{
	struct regulatory_request *request;

	request = kzalloc(sizeof(*request), GFP_KERNEL);
	if (!request)
		return -ENOMEM;
	request->alpha2[0] = alpha2[0];
	request->alpha2[1] = alpha2[1];
	request->initiator = NL80211_REGDOM_SET_BY_CORE;
	request->wiphy_idx = WIPHY_IDX_INVALID;
	queue_regulatory_request(request);
	return 0;
}

int regulatory_hint_user(const char *alpha2,
			 enum nl80211_user_reg_hint_type user_reg_hint_type)
{
	struct regulatory_request *request;
	char a2[2];

	if (WARN_ON(!alpha2))
		return -EINVAL;
	if (!is_world_regdom(alpha2) && !is_an_alpha2(alpha2))
		return -EINVAL;
	if (user_reg_hint_type != NL80211_USER_REG_HINT_USER &&
	    user_reg_hint_type != NL80211_USER_REG_HINT_CELL_BASE)
		return -EINVAL;
	a2[0] = toupper(alpha2[0]);
	a2[1] = toupper(alpha2[1]);
	if (!is_world_regdom(a2) && !regdb_find(a2))
		return -EINVAL; /* no such country in the database */
	request = kzalloc(sizeof(*request), GFP_KERNEL);
	if (!request)
		return -ENOMEM;
	request->wiphy_idx = WIPHY_IDX_INVALID;
	request->alpha2[0] = a2[0];
	request->alpha2[1] = a2[1];
	request->initiator = NL80211_REGDOM_SET_BY_USER;
	request->user_reg_hint_type = user_reg_hint_type;
	queue_regulatory_request(request);
	return 0;
}

int regulatory_hint_indoor(bool is_indoor, u32 portid)
{
	ASSERT_RTNL();
	/* Several processes may set it: one that does not think the system
	 * is indoors clears it; the first one that sets it owns it (its
	 * socket closing clears it again). */
	reg_is_indoor = is_indoor;
	if (reg_is_indoor) {
		if (!reg_is_indoor_portid)
			reg_is_indoor_portid = portid;
	} else {
		reg_is_indoor_portid = 0;
	}
	/* indoor-only channels may no longer be allowed */
	if (!is_indoor)
		reg_check_channels();
	return 0;
}

void regulatory_netlink_notify(u32 portid)
{
	if (reg_is_indoor_portid != portid || !portid)
		return;
	reg_is_indoor = false;
	reg_is_indoor_portid = 0;
	reg_check_channels();
}

bool regulatory_indoor_allowed(void)
{
	return reg_is_indoor;
}

int regulatory_hint(struct wiphy *wiphy, const char *alpha2)
{
	struct regulatory_request *request;

	if (WARN_ON(!alpha2 || !wiphy))
		return -EINVAL;
	/* The code is not checked here: whatever the hardware carries
	 * (EEPROM/EFUSE bytes, maybe 0xff or digits) is queued, and a code
	 * the database does not know is dropped when the request is
	 * processed -- the wiphy follows the global domain then, its own
	 * domain no longer applies. */
	wiphy->regulatory_flags &= ~REGULATORY_CUSTOM_REG;
	request = kzalloc(sizeof(*request), GFP_KERNEL);
	if (!request)
		return -ENOMEM;
	request->wiphy_idx = get_wiphy_idx(wiphy);
	request->alpha2[0] = alpha2[0];
	request->alpha2[1] = alpha2[1];
	request->initiator = NL80211_REGDOM_SET_BY_DRIVER;
	/* the hardware's own country is not intersected with anything */
	queue_regulatory_request(request);
	return 0;
}

void regulatory_hint_country_ie(struct wiphy *wiphy, enum nl80211_band band,
				const u8 *country_ie, u8 country_ie_len)
{
	struct regulatory_request *request;
	enum environment_cap env = ENVIRON_ANY;
	char alpha2[2];

	(void)band;
	/* country string (2) + environment (1) + at least one triplet */
	if (country_ie_len < IEEE80211_COUNTRY_IE_MIN_LEN)
		return;
	if (country_ie_len & 0x01)
		return; /* padded to an even length, as the standard says */
	alpha2[0] = country_ie[0];
	alpha2[1] = country_ie[1];
	if (!is_an_alpha2(alpha2))
		return;
	if (country_ie[2] == 'I')
		env = ENVIRON_INDOOR;
	else if (country_ie[2] == 'O')
		env = ENVIRON_OUTDOOR;
	if (wiphy->regulatory_flags &
	    (REGULATORY_COUNTRY_IE_IGNORE | REGULATORY_WIPHY_SELF_MANAGED))
		return;
	request = kzalloc(sizeof(*request), GFP_KERNEL);
	if (!request)
		return;
	request->wiphy_idx = get_wiphy_idx(wiphy);
	request->alpha2[0] = alpha2[0];
	request->alpha2[1] = alpha2[1];
	request->initiator = NL80211_REGDOM_SET_BY_COUNTRY_IE;
	request->country_ie_env = env;
	queue_regulatory_request(request);
}

/* Every interface of every wiphy belongs to a wiphy that ignores
 * country elements (rtnl held). */
static bool reg_all_wdevs_ignore_country_ie(void)
{
	struct cfg80211_registered_device *rdev;
	struct wireless_dev *wdev;
	bool all = true;

	list_for_each_entry(rdev, &cfg80211_rdev_list, list) {
		wiphy_lock(&rdev->wiphy);
		list_for_each_entry(wdev, &rdev->wiphy.wdev_list, list)
			if (!(wdev->wiphy->regulatory_flags &
			      REGULATORY_COUNTRY_IE_IGNORE))
				all = false;
		wiphy_unlock(&rdev->wiphy);
		if (!all)
			break;
	}
	return all;
}

/* No station is connected anywhere any more: back to the user's country
 * (or the world domain), forgetting the beacon hints. */
void regulatory_hint_disconnect(void)
{
	struct cfg80211_registered_device *rdev;
	struct regulatory_request lr;
	struct reg_beacon *rb, *tmp;

	ASSERT_RTNL();
	list_for_each_entry(rdev, &cfg80211_rdev_list, list) {
		struct wireless_dev *wdev;

		list_for_each_entry(wdev, &rdev->wiphy.wdev_list, list)
			if ((wdev->iftype == NL80211_IFTYPE_STATION ||
			     wdev->iftype == NL80211_IFTYPE_P2P_CLIENT) &&
			    wdev->connected)
				return;
	}
	/* Restoring the settings only matters for wiphys that follow
	 * country elements.  The indoor setting, unless a process owns it,
	 * is cleared then: nothing says the system is still indoors. */
	if (!reg_all_wdevs_ignore_country_ie() &&
	    reg_is_indoor && !reg_is_indoor_portid) {
		reg_is_indoor = false;
		reg_check_channels();
	}
	reg_get_last_request(&lr);
	if (lr.initiator != NL80211_REGDOM_SET_BY_COUNTRY_IE)
		return;
	list_for_each_entry_safe(rb, tmp, &reg_beacon_list, list) {
		list_del(&rb->list);
		kfree(rb);
	}
	if (user_alpha2[0] != REG_ALPHA2_UNSET0 ||
	    user_alpha2[1] != REG_ALPHA2_UNSET1)
		(void)regulatory_hint_user(user_alpha2, user_hint_type);
	else
		(void)regulatory_hint_core("00");
}

static int __regulatory_set_wiphy_regd(struct wiphy *wiphy,
				       struct ieee80211_regdomain *rd)
{
	const struct ieee80211_regdomain *regd;
	struct cfg80211_registered_device *rdev;

	if (WARN_ON(!wiphy || !rd))
		return -EINVAL;
	if (WARN(!(wiphy->regulatory_flags & REGULATORY_WIPHY_SELF_MANAGED),
		 "wiphy should have REGULATORY_WIPHY_SELF_MANAGED\n"))
		return -EPERM;
	if (WARN(!reg_is_valid_rd(rd), "invalid regulatory domain %c%c\n",
		 rd->alpha2[0], rd->alpha2[1]))
		return -EINVAL;
	regd = reg_copy_regd(rd);
	if (!regd)
		return -ENOMEM;
	rdev = wiphy_to_rdev(wiphy);
	spin_lock(&reg_regd_lock);
	if (rdev->requested_regd)
		kfree(rdev->requested_regd);
	rdev->requested_regd = regd;
	spin_unlock(&reg_regd_lock);
	return 0;
}

int regulatory_set_wiphy_regd(struct wiphy *wiphy,
			      struct ieee80211_regdomain *rd)
{
	int ret = __regulatory_set_wiphy_regd(wiphy, rd);

	if (ret)
		return ret;
	schedule_work(&reg_work);
	return 0;
}

int regulatory_set_wiphy_regd_sync(struct wiphy *wiphy,
				   struct ieee80211_regdomain *rd)
{
	int ret;

	ASSERT_RTNL();
	ret = __regulatory_set_wiphy_regd(wiphy, rd);
	if (ret)
		return ret;
	/* the wiphy lock is held by the caller, as the design says */
	reg_process_self_managed_hint(wiphy);
	reg_check_channels();
	return 0;
}

int reg_reload_regdb(void)
{
	struct regulatory_request lr;

	ASSERT_RTNL();
	/* the database is compiled in: re-apply what is in effect */
	reg_get_last_request(&lr);
	if (lr.initiator == NL80211_REGDOM_SET_BY_USER)
		return regulatory_hint_user(lr.alpha2, lr.user_reg_hint_type);
	update_all_wiphy_regulatory(lr.initiator);
	return 0;
}

/* NL80211_CMD_SET_REG: user space hands over a whole domain (as a
 * database loader would).  It becomes the global domain. */
int reg_set_rd_user(const struct ieee80211_regdomain *rd)
{
	struct regulatory_request *request;
	struct ieee80211_regdomain *copy;

	ASSERT_RTNL();
	if (!reg_is_valid_rd(rd))
		return -EINVAL;
	if (!is_world_regdom(rd->alpha2) && !is_an_alpha2(rd->alpha2) &&
	    !is_unknown_alpha2(rd->alpha2) && !is_intersected_alpha2(rd->alpha2))
		return -EINVAL;
	copy = reg_copy_regd(rd);
	request = kzalloc(sizeof(*request), GFP_KERNEL);
	if (!copy || !request) {
		kfree(copy);
		kfree(request);
		return -ENOMEM;
	}
	request->wiphy_idx = WIPHY_IDX_INVALID;
	request->alpha2[0] = rd->alpha2[0];
	request->alpha2[1] = rd->alpha2[1];
	request->initiator = NL80211_REGDOM_SET_BY_USER;
	request->user_reg_hint_type = NL80211_USER_REG_HINT_USER;
	user_alpha2[0] = rd->alpha2[0];
	user_alpha2[1] = rd->alpha2[1];
	reg_apply(request, copy);
	return 0;
}

enum nl80211_dfs_regions reg_get_dfs_region(struct wiphy *wiphy)
{
	const struct ieee80211_regdomain *regd = NULL;
	const struct ieee80211_regdomain *wiphy_regd = NULL;
	enum nl80211_dfs_regions dfs_region;

	rcu_read_lock();
	regd = rcu_dereference(cfg80211_regdomain);
	dfs_region = regd ? regd->dfs_region : NL80211_DFS_UNSET;
	if (wiphy) {
		wiphy_regd = rcu_dereference(wiphy->regd);
		if (wiphy_regd)
			dfs_region = wiphy_regd->dfs_region;
	}
	rcu_read_unlock();
	return dfs_region;
}

bool reg_dfs_domain_same(struct wiphy *wiphy1, struct wiphy *wiphy2)
{
	return reg_get_dfs_region(wiphy1) == reg_get_dfs_region(wiphy2);
}

/* ---- wiphys arriving and leaving ---- */

void wiphy_regulatory_register(struct wiphy *wiphy)
{
	struct regulatory_request lr;

	ASSERT_RTNL();
	reg_get_last_request(&lr);
	/* A self-managed wiphy keeps the channels its driver set up and the
	 * domain its firmware reported (regulatory_set_wiphy_regd_sync may
	 * have run before registration); it ignores beacon hints and
	 * country elements.  Its driver learns of a user's country that
	 * was set before it arrived. */
	if (wiphy->regulatory_flags & REGULATORY_WIPHY_SELF_MANAGED) {
		wiphy->regulatory_flags |= REGULATORY_DISABLE_BEACON_HINTS |
					   REGULATORY_COUNTRY_IE_IGNORE;
		if (lr.initiator == NL80211_REGDOM_SET_BY_USER)
			reg_call_notifier(wiphy, &lr);
	}
	wiphy_update_regulatory(wiphy, lr.initiator);
}

void wiphy_regulatory_post_register(struct wiphy *wiphy)
{
	ASSERT_RTNL();
	lockdep_assert_wiphy(wiphy);
	reg_process_self_managed_hint(wiphy);
}

void wiphy_regulatory_deregister(struct wiphy *wiphy)
{
	struct regulatory_request lr;

	ASSERT_RTNL();
	reg_get_last_request(&lr);
	if (lr.wiphy_idx == get_wiphy_idx(wiphy)) {
		/* the request named a wiphy that is gone: keep the domain,
		 * forget the wiphy */
		struct regulatory_request *cur = rcu_dereference_rtnl(last_request);

		if (cur)
			cur->wiphy_idx = WIPHY_IDX_INVALID;
	}
}

/* ---- start ---- */

int regulatory_init(void)
{
	struct ieee80211_regdomain *world;
	struct regulatory_request *request;
	int err;

	err = reg_query_regdb_rules("00", &world);
	if (err) {
		pr_err("cfg80211: no world regulatory domain in the database (%d)\n",
		       err);
		return err;
	}
	cfg80211_world_regdom = world;
	INIT_WORK(&reg_work, reg_todo);
	INIT_DELAYED_WORK(&reg_check_chans, reg_check_chans_work);
	request = kzalloc(sizeof(*request), GFP_KERNEL);
	if (!request)
		return -ENOMEM;
	request->wiphy_idx = WIPHY_IDX_INVALID;
	request->alpha2[0] = '0';
	request->alpha2[1] = '0';
	request->initiator = NL80211_REGDOM_SET_BY_CORE;
	request->processed = true;
	rtnl_lock();
	rcu_assign_pointer(cfg80211_regdomain, cfg80211_world_regdom);
	rcu_assign_pointer(last_request, request);
	rtnl_unlock();
	return 0;
}

/* Test hooks (host harness): is the enforcement waiting for its grace
 * period; end the grace period now (the wiphys' checks are queued as
 * their wiphy works). */
bool cfg80211_reg_check_pending(void);
bool cfg80211_reg_check_pending(void)
{
	return delayed_work_pending(&reg_check_chans);
}

void cfg80211_reg_check_expire(void);
void cfg80211_reg_check_expire(void)
{
	flush_delayed_work(&reg_check_chans);
}

/* Test hook (host harness): run what reg_work would run, now. */
void cfg80211_reg_run_pending(void);
void cfg80211_reg_run_pending(void)
{
	flush_work(&reg_work);
	reg_todo(NULL);
}
