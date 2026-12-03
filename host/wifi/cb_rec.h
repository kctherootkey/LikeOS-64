/* Host harness of net80211: a recorder of the driver calls one radio's
 * station interface gets (host/wifi/test_hwsim.c and test_wpa_k.c, both
 * with the hwsim radios).  The radio's ieee80211_ops are wrapped: every
 * call is recorded with what the stack had set up for the link at that
 * moment, then handed to the driver.  cb_check_connect() checks a
 * connection against the order the original SoftMAC stack calls the
 * driver in, with sane EDCA parameters (conf_tx) before the link gets
 * its channel and the BSSID, basic rates and beacon interval in the link
 * configuration when it does.  Include after ieee80211_i.h.
 *
 * Copyright (C) 2026 The LikeOS Project */
#ifndef HOST_WIFI_CB_REC_H
#define HOST_WIFI_CB_REC_H

enum cb_kind {
	CB_ADD_IF = 1, CB_CONF_TX, CB_ADD_CTX, CB_CHANGE_CTX, CB_LINK_INFO,
	CB_VIF_CFG, CB_STA_STATE, CB_PREP_TX, CB_COMPLETE_TX, CB_SET_KEY,
	CB_STA_ADD, CB_STA_REMOVE,
};
struct cb_rec {
	u8 kind;
	u64 changed; /* LINK_INFO/VIF_CFG flags; STA_STATE old<<8|new */
	u16 ac;
	struct ieee80211_tx_queue_params p;
	unsigned int missing; /* ADD_CTX: what the link lacks (cb_link_missing) */
};
static struct cb_rec g_cb[2048];
static int g_ncb;
static struct ieee80211_ops g_cl_ops;
static const struct ieee80211_ops *g_cl_orig;
static struct ieee80211_sub_if_data *g_cb_sdata; /* the client interface */
static u8 g_cb_ap[ETH_ALEN]; /* the AP it connects to */
static struct ieee80211_tx_queue_params g_cl_txq[IEEE80211_NUM_ACS];
static bool g_cl_txq_set[IEEE80211_NUM_ACS];

static struct cb_rec *cb_add(u8 kind)
{
	struct cb_rec *r = &g_cb[g_ncb < (int)ARRAY_SIZE(g_cb) ? g_ncb++ :
				 (int)ARRAY_SIZE(g_cb) - 1];

	memset(r, 0, sizeof(*r));
	r->kind = kind;
	return r;
}

static int cb_add_interface(struct ieee80211_hw *hw, struct ieee80211_vif *vif)
{
	cb_add(CB_ADD_IF);
	memset(g_cl_txq_set, 0, sizeof(g_cl_txq_set));
	return g_cl_orig->add_interface(hw, vif);
}

static int cb_conf_tx(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		      unsigned int link_id, u16 ac,
		      const struct ieee80211_tx_queue_params *params)
{
	struct cb_rec *r = cb_add(CB_CONF_TX);

	r->ac = ac;
	r->p = *params;
	if (ac < IEEE80211_NUM_ACS) {
		g_cl_txq[ac] = *params;
		g_cl_txq_set[ac] = true;
	}
	return g_cl_orig->conf_tx(hw, vif, link_id, ac, params);
}

/* What the link lacks when it is about to get its channel (0: nothing):
 * 1 EDCA parameters of every AC, 2 basic rates, 4 beacon interval, 8 the
 * AP's BSSID.  (The channel request is filled in after the context is
 * created, before it is assigned.) */
static unsigned int cb_link_missing(void)
{
	struct ieee80211_bss_conf *c = &g_cb_sdata->vif.bss_conf;
	unsigned int m = 0;

	for (int ac = 0; ac < IEEE80211_NUM_ACS; ac++)
		if (!g_cl_txq_set[ac] || !g_cl_txq[ac].cw_min ||
		    g_cl_txq[ac].cw_min > g_cl_txq[ac].cw_max ||
		    !g_cl_txq[ac].aifs)
			m |= 1;
	if (!c->basic_rates)
		m |= 2;
	if (!c->beacon_int)
		m |= 4;
	if (!c->bssid || !ether_addr_equal(c->bssid, g_cb_ap))
		m |= 8;
	return m;
}

static int cb_add_chanctx(struct ieee80211_hw *hw,
			  struct ieee80211_chanctx_conf *ctx)
{
	struct cb_rec *r = cb_add(CB_ADD_CTX);

	r->missing = cb_link_missing();
	return g_cl_orig->add_chanctx(hw, ctx);
}

static void cb_change_chanctx(struct ieee80211_hw *hw,
			      struct ieee80211_chanctx_conf *ctx, u32 changed)
{
	cb_add(CB_CHANGE_CTX)->changed = changed;
	g_cl_orig->change_chanctx(hw, ctx, changed);
}

static void cb_link_info_changed(struct ieee80211_hw *hw,
				 struct ieee80211_vif *vif,
				 struct ieee80211_bss_conf *info, u64 changed)
{
	cb_add(CB_LINK_INFO)->changed = changed;
	g_cl_orig->link_info_changed(hw, vif, info, changed);
}

static void cb_vif_cfg_changed(struct ieee80211_hw *hw,
			       struct ieee80211_vif *vif, u64 changed)
{
	cb_add(CB_VIF_CFG)->changed = changed;
	g_cl_orig->vif_cfg_changed(hw, vif, changed);
}

/* drivers without sta_state: the station is added at the association
 * and removed when it ends */
static int cb_sta_add(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
		      struct ieee80211_sta *sta)
{
	cb_add(CB_STA_ADD);
	return g_cl_orig->sta_add(hw, vif, sta);
}

static int cb_sta_remove(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			 struct ieee80211_sta *sta)
{
	cb_add(CB_STA_REMOVE);
	return g_cl_orig->sta_remove(hw, vif, sta);
}

static int cb_sta_state(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			struct ieee80211_sta *sta,
			enum ieee80211_sta_state old_state,
			enum ieee80211_sta_state new_state)
{
	cb_add(CB_STA_STATE)->changed = (u64)old_state << 8 | new_state;
	return g_cl_orig->sta_state(hw, vif, sta, old_state, new_state);
}

static void cb_mgd_prepare_tx(struct ieee80211_hw *hw, struct ieee80211_vif *vif,
			      struct ieee80211_prep_tx_info *info)
{
	cb_add(CB_PREP_TX)->changed = info->subtype;
	if (g_cl_orig->mgd_prepare_tx)
		g_cl_orig->mgd_prepare_tx(hw, vif, info);
}

static void cb_mgd_complete_tx(struct ieee80211_hw *hw,
			       struct ieee80211_vif *vif,
			       struct ieee80211_prep_tx_info *info)
{
	cb_add(CB_COMPLETE_TX)->changed = info->subtype;
	if (g_cl_orig->mgd_complete_tx)
		g_cl_orig->mgd_complete_tx(hw, vif, info);
}

static int cb_set_key(struct ieee80211_hw *hw, enum set_key_cmd cmd,
		      struct ieee80211_vif *vif, struct ieee80211_sta *sta,
		      struct ieee80211_key_conf *key)
{
	cb_add(CB_SET_KEY)->changed = cmd;
	return g_cl_orig->set_key(hw, cmd, vif, sta, key);
}

static void cb_install(struct ieee80211_local *local,
		       struct ieee80211_sub_if_data *sdata, const u8 *ap)
{
	g_cb_sdata = sdata;
	memcpy(g_cb_ap, ap, ETH_ALEN);
	g_cl_orig = local->ops;
	g_cl_ops = *g_cl_orig;
	g_cl_ops.add_interface = cb_add_interface;
	g_cl_ops.conf_tx = cb_conf_tx;
	g_cl_ops.add_chanctx = cb_add_chanctx;
	g_cl_ops.change_chanctx = cb_change_chanctx;
	g_cl_ops.link_info_changed = cb_link_info_changed;
	g_cl_ops.vif_cfg_changed = cb_vif_cfg_changed;
	if (g_cl_orig->sta_state) {
		g_cl_ops.sta_state = cb_sta_state;
	} else {
		g_cl_ops.sta_add = cb_sta_add;
		g_cl_ops.sta_remove = cb_sta_remove;
	}
	if (g_cl_orig->mgd_prepare_tx)
		g_cl_ops.mgd_prepare_tx = cb_mgd_prepare_tx;
	if (g_cl_orig->mgd_complete_tx)
		g_cl_ops.mgd_complete_tx = cb_mgd_complete_tx;
	g_cl_ops.set_key = cb_set_key;
	local->ops = &g_cl_ops;
}

/* Start a new window of records (the log is bounded): its first index. */
static int cb_mark(void)
{
	g_ncb = 0;
	return 0;
}

static int cb_find(int from, u8 kind, u64 changed_all, int ac)
{
	for (int i = from; i < g_ncb; i++) {
		const struct cb_rec *r = &g_cb[i];

		if (r->kind != kind)
			continue;
		if (kind == CB_STA_STATE ? r->changed != changed_all :
		    (r->changed & changed_all) != changed_all)
			continue;
		if (ac >= 0 && r->ac != ac)
			continue;
		return i;
	}
	return -1;
}

static const char *cb_name(u8 k)
{
	static const char *const n[] = {
		"?", "add_interface", "conf_tx", "add_chanctx", "change_chanctx",
		"link_info_changed", "vif_cfg_changed", "sta_state",
		"mgd_prepare_tx", "mgd_complete_tx", "set_key", "sta_add",
		"sta_remove",
	};

	return k < ARRAY_SIZE(n) ? n[k] : "?";
}

static void cb_dump(int from)
{
	for (int i = from; i < g_ncb; i++) {
		if (g_cb[i].kind == CB_ADD_CTX && g_cb[i].missing)
			kprintf("    %3d %-18s link lacks 0x%x (1 EDCA, 2 basic rates, 4 beacon interval, 8 BSSID)\n",
				i, cb_name(g_cb[i].kind), g_cb[i].missing);
		else
			kprintf("    %3d %-18s 0x%llx\n", i, cb_name(g_cb[i].kind),
				(unsigned long long)g_cb[i].changed);
	}
}

/* The driver calls of one connection (from `from' on), as the original
 * stack makes them: true when they are. */
static bool cb_check_connect(int from)
{
	int ctx, info, none, prep, auth, assoc, ac, vif;
	bool ok;

	ctx = cb_find(from, CB_ADD_CTX, 0, -1);
	info = ctx < 0 ? -1 : cb_find(ctx, CB_LINK_INFO,
				      BSS_CHANGED_BSSID | BSS_CHANGED_BASIC_RATES |
				      BSS_CHANGED_BEACON_INT, -1);
	if (g_cl_orig->sta_state) {
		none = info < 0 ? -1 :
		       cb_find(info, CB_STA_STATE,
			       IEEE80211_STA_NOTEXIST << 8 | IEEE80211_STA_NONE, -1);
		prep = none < 0 ? -1 : cb_find(none, CB_PREP_TX, 0, -1);
		auth = prep < 0 ? -1 :
		       cb_find(prep, CB_STA_STATE,
			       IEEE80211_STA_NONE << 8 | IEEE80211_STA_AUTH, -1);
	} else {
		/* the driver hears of the station only at the association
		 * (and has no mgd_prepare_tx: the steps are the info's) */
		none = prep = auth = info;
		if (g_cl_orig->mgd_prepare_tx)
			prep = auth = info < 0 ? -1 : cb_find(info, CB_PREP_TX, 0, -1);
	}
	/* the AP's EDCA parameters before the station is associated */
	ac = auth < 0 ? -1 : cb_find(auth, CB_CONF_TX, 0, IEEE80211_AC_VO);
	assoc = ac < 0 ? -1 :
		g_cl_orig->sta_state ?
			cb_find(ac, CB_STA_STATE,
				IEEE80211_STA_AUTH << 8 | IEEE80211_STA_ASSOC, -1) :
			cb_find(ac, CB_STA_ADD, 0, -1);
	vif = assoc < 0 ? -1 : cb_find(assoc, CB_VIF_CFG, BSS_CHANGED_ASSOC, -1);
	ok = ctx >= 0 && !g_cb[ctx].missing && info > ctx && none >= info &&
	     prep >= none && auth >= prep && ac > auth && assoc > ac &&
	     vif > assoc &&
	     cb_find(vif, CB_LINK_INFO, BSS_CHANGED_QOS, -1) > vif;
	if (!ok) {
		kprintf("  client driver calls out of order (ctx %d info %d none %d prep %d auth %d ac %d assoc %d vif %d):\n",
			ctx, info, none, prep, auth, ac, assoc, vif);
		cb_dump(from);
	}
	return ok;
}

#endif
