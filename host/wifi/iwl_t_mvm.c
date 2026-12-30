/* Host test of the Intel wireless driver's mvm op mode (host/test-wifi.sh
 * iwl, program test-iwl-mvm): the AX201 (22000 family, QuZ MAC with the
 * HR radio) of the notebooks of 2020-2022, whose firmware
 * (iwlwifi-QuZ-a0-hr-b0-77) advertises the MLD API: the op mode runs its
 * link-based command set (MAC_CONFIG/LINK_CONFIG/STA_CONFIG/SEC_KEY) and
 * the gen2 transmit path (a queue per station and TID, TX_CMD and
 * BA_NOTIF).  The real op mode, the firmware loader and runtime,
 * net80211 and the wireless core run over a fake PCIe transport (gen2)
 * and a fake firmware that answers the host commands as the device does
 * (ALIVE, INIT_COMPLETE after the NVM access, NVM, MCC, scan completion,
 * session protection) and validates every MAC, link, PHY, station, key
 * and session protection command the way its own checks do: MACs, links
 * and PHY contexts exist before a command names them and are not
 * removed while in use; a link is bound and activated only with sane
 * EDCA parameters (CW 2^n - 1, CWmin <= CWmax, AIFSN 1..15), OFDM ACK
 * rates and, for a client, its beacon interval and BSSID (the link
 * configuration with all-zero EDCA or beacon interval 0 asserts, as the
 * device did); activated only with a PHY; peers live on bound links;
 * keys only for known stations; session protection only for a MAC with
 * an active link.  Frames from the air reach the stack only while the
 * device listens on their channel and are decrypted only with a key the
 * device was given; frames the driver hands the device go out only
 * through allocated queues of known stations, on the AP's channel,
 * encrypted when protected; the firmware runs the block ack sessions
 * itself (host/wifi/iwl_t_g2tx.h).
 *
 * The connection is host/wifi/conn_sim.c's (scan, authentication,
 * association, EAPOL, keys, data both ways, WPA2 and WPA3-Personal with
 * MFP, deauthentication, reconnection through nl80211, with the
 * driver-call order of the original SoftMAC stack checked); this unit
 * checks the firmware command stream of the connection and of the
 * disconnection against the order the driver makes for the original
 * stack, and the link state the firmware holds once associated.
 *
 * The firmware is the build host's iwlwifi-QuZ-a0-hr-b0-77.ucode; without
 * it the test is skipped.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>
#include <wl/efi.h>
#include "kernel/net/wireless/core.h"
#include "kernel/net/wireless/nl80211_int.h"
#include "kernel/net/net80211/ieee80211_i.h"
#include "iwl-drv.h"
#include "iwl-trans.h"
#include "iwl-op-mode.h"
#include "iwl-config.h"
#include "iwl-csr.h"
#include "iwl-prph.h"
#include "fw/api/alive.h"
#include "fw/api/commands.h"
#include "fw/api/mac-cfg.h"
#include "fw/api/phy-ctxt.h"
#include "fw/api/nvm-reg.h"
#include "fw/api/scan.h"
#include "fw/api/time-event.h"
#include "fw/api/datapath.h"
#include "fw/api/tx.h"
#include "pcie/gen1_2/internal.h"
#include "iwl-nvm-parse.h"
#include "mvm/mvm.h"
#include "hnet.h"
#include "conn_sim.h"

void skb_pool_init(void);
void genl_init(void);
int wl_init_cfg80211(void);
int wl_init_net80211(void);
int wl_init_iwl_mvm_init(void);
const struct iwl_mac_cfg *iwlt_pci_mac_cfg(u16 device, u16 subdevice);
const struct iwl_dev_info *iwlt_dev_info(const struct iwl_mac_cfg *mac,
					 u16 device, u16 subdevice, u32 rf_id);
unsigned char *iwlh_read_file(const char *path, size_t *len);
void iwlh_free(void *p);
const char *iwlh_getenv(const char *name);

static int g_argc;
static char **g_argv;

static bool want(const char *name)
{
	int n = 0;

	for (int i = 1; i < g_argc; i++) {
		if (!strncmp(g_argv[i], "card=", 5))
			continue;
		n++;
		if (!strcmp(g_argv[i], name))
			return true;
	}
	return n == 0;
}

/* ===========================================================================
 * The network core's side (what hnet.c does not fake)
 * ======================================================================== */

volatile int packet_sockets_active;

void packet_rcv_tap(struct sk_buff *skb, uint16_t ethertype)
{
	(void)skb;
	(void)ethertype;
}

static int g_netif_rx;

static int netif_count(void)
{
	return g_netif_rx;
}

int netif_receive_skb(sk_buff_t *skb)
{
	g_netif_rx++;
	kfree_skb(skb);
	return 0;
}

void napi_gro_receive(struct napi_struct *n, sk_buff_t *skb)
{
	(void)n;
	g_netif_rx++;
	kfree_skb(skb);
}

int (netif_rx)(sk_buff_t *skb)
{
	g_netif_rx++;
	kfree_skb(skb);
	return 0;
}

void netif_carrier_on(net_device_t *dev)
{
	dev->flags |= IFF_RUNNING;
}

void netif_carrier_off(net_device_t *dev)
{
	dev->flags &= ~IFF_RUNNING;
}

int netif_carrier_ok(const net_device_t *dev)
{
	return !!(dev->flags & IFF_RUNNING);
}

void netif_dormant_on(net_device_t *dev)
{
	dev->dormant = 1;
}

void netif_dormant_off(net_device_t *dev)
{
	dev->dormant = 0;
}

void netif_stop_queue(net_device_t *dev)
{
	(void)dev;
}

void netif_wake_queue(net_device_t *dev)
{
	(void)dev;
}

int netif_queue_stopped(const net_device_t *dev)
{
	(void)dev;
	return 0;
}

int dev_mc_snapshot(net_device_t *dev, uint8_t (*out)[6], int max, int *all)
{
	(void)dev;
	(void)out;
	(void)max;
	*all = 0;
	return 0;
}

/* The driver's module start (iwl_drv_init): the op mode under test is the
 * one registered; the PCI driver binds nothing here (the test makes its
 * device itself). */
int wl_init_iwl_drv_init(void);
void iwl_opmodes_init(void);
void iwl_opmodes_init(void)
{
	T_EQ(wl_init_iwl_mvm_init(), 0);
}

#include <wl/pci.h>
int wl_pci_register_driver(struct wl_pci_driver *drv)
{
	(void)drv;
	return 0;
}

void wl_pci_unregister_driver(struct wl_pci_driver *drv)
{
	(void)drv;
}

/* The platform: no ACPI tables, no DMI strings (the BIOS settings the
 * driver looks for are absent, as on a machine without them). */
acpi_status acpi_evaluate_object(acpi_handle handle, acpi_string pathname,
				 struct acpi_object_list *args,
				 struct acpi_buffer *ret)
{
	(void)handle;
	(void)pathname;
	(void)args;
	(void)ret;
	return AE_NOT_FOUND;
}

acpi_status acpi_get_handle(acpi_handle parent, acpi_string pathname,
			    acpi_handle *ret)
{
	(void)parent;
	(void)pathname;
	*ret = NULL;
	return AE_NOT_FOUND;
}

union acpi_object *wl_acpi_evaluate_dsm(acpi_handle handle, const guid_t *guid,
					u64 rev, u64 func,
					union acpi_object *argv4)
{
	(void)handle;
	(void)guid;
	(void)rev;
	(void)func;
	(void)argv4;
	return NULL;
}

const char *dmi_get_system_info(enum dmi_field field)
{
	(void)field;
	return NULL;
}

int dmi_matches(const struct dmi_system_id *dmi)
{
	(void)dmi;
	return 0;
}

static int g_released;
void device_release_driver(struct device *dev)
{
	(void)dev;
	g_released++;
}

int device_reprobe(struct device *dev)
{
	(void)dev;
	return 0;
}

void iwl_trans_pcie_fw_reset_handshake(struct iwl_trans *trans)
{
	(void)trans;
}

/* UEFI variables: none on the host */
int wl_efi_rt_supported(unsigned int mask)
{
	(void)mask;
	return 0;
}
const struct wl_efi_services wl_efi = { .get_variable = NULL };
/* ===========================================================================
 * The fake PCIe transport and the fake firmware
 * ======================================================================== */

static const u8 g_nic_mac[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };

static struct device g_dev;
static struct iwl_trans *g_trans;
static const struct iwl_fw *g_fwimg;
static bool g_trace; /* IWLT_TRACE=1: every command and notification */

#define FW_N_MAC 4
#define FW_N_LINK 4
#define FW_N_PHY 4
#define FW_N_STA IWL_STATION_COUNT_MAX
#define FW_N_KEY 16
#define FW_N_TXQ 512

struct fw_mac {
	bool used, assoc;
	u32 type;
};
struct fw_link {
	bool used, active;
	u32 mac_id, phy_id;
	struct iwl_link_config_cmd last; /* the last configuration */
};
struct fw_phy {
	bool used;
	u32 channel;
	u8 band, width;
};
struct fw_sta {
	bool used, mfp;
	u32 link_mask, type;
	u8 addr[ETH_ALEN];
};
struct fw_key {
	bool used;
	u32 sta_mask, key_id, flags;
};

#define FW_N_BAID 16
struct fw_baid {
	bool used;
	u32 sta_mask, tid;
};

/* One command as the log keeps it (what the order checks look at). */
enum {
	R_MAC = 1, R_LINK, R_PHY, R_STA, R_STA_RM, R_AUX_STA, R_PROT, R_KEY,
	R_SCAN, R_OTHER,
};
struct cmd_rec {
	u8 kind;
	u32 id; /* the wide command id */
	u32 action;
	u32 obj; /* context/link/station id */
	u32 mask; /* LINK: modify mask; STA: link mask; KEY: sta mask */
	u32 val; /* LINK: active; MAC: is_assoc; PHY: channel; STA: AID */
};

static struct {
	spinlock_t lock;
	struct fw_mac mac[FW_N_MAC];
	struct fw_link link[FW_N_LINK];
	struct fw_phy phy[FW_N_PHY];
	struct fw_sta sta[FW_N_STA];
	struct fw_key key[FW_N_KEY];
	struct fw_baid baid[FW_N_BAID]; /* block ack sessions received */
	u32 txq_sta[FW_N_TXQ]; /* station mask of an allocated queue */
	bool txq_used[FW_N_TXQ];
	int asserts;
	char assert_msg[256];
	struct cmd_rec log[4096];
	int nlog;
	int scans, scan_uid;
	int scan_ver, scan_channels; /* of the last scan command */
	bool scan_6ghz;
	bool scanning;
	bool init_done;
	/* notifications to deliver */
	u8 pend[256][1024];
	int pend_len[256];
	int npend;
	void *deliverer; /* the thread that hands them to the op mode */
	int session_prot;
	/* the link of the client once associated (MAC associated) */
	struct iwl_link_config_cmd assoc_link;
	bool assoc_seen;
} g_fw;


static void fw_assert(const char *fmt, ...) __printf(1, 2);
static void fw_assert(const char *fmt, ...)
{
	char msg[256];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	if (!g_fw.asserts)
		memcpy(g_fw.assert_msg, msg, sizeof(msg));
	g_fw.asserts++;
	kprintf("FAKE FIRMWARE ASSERT: %s\n", msg);
	if (g_fw.asserts == 1 && g_fw.nlog > 2) {
		kprintf("  last firmware commands:\n");
		for (int i = g_fw.nlog > 16 ? g_fw.nlog - 16 : 0; i < g_fw.nlog; i++)
			kprintf("    %3d kind %u action %u id %u mask 0x%x val %u\n", i,
				g_fw.log[i].kind, g_fw.log[i].action,
				g_fw.log[i].obj, g_fw.log[i].mask, g_fw.log[i].val);
	}
}

static void fw_log(u8 kind, u32 id, u32 action, u32 obj, u32 mask, u32 val)
{
	struct cmd_rec *r;

	if (g_fw.nlog >= (int)ARRAY_SIZE(g_fw.log))
		return;
	r = &g_fw.log[g_fw.nlog++];
	r->kind = kind;
	r->id = id;
	r->action = action;
	r->obj = obj;
	r->mask = mask;
	r->val = val;
}

static struct iwl_mvm *fw_mvm(void)
{
	return g_trans && g_trans->op_mode ?
		       IWL_OP_MODE_GET_MVM(g_trans->op_mode) : NULL;
}

/* the interface the driver bound to a MAC context (net80211's state at
 * the time of the command) */
static struct ieee80211_vif *fw_vif(u32 mac_id)
{
	struct iwl_mvm *mvm = fw_mvm();

	if (!mvm || mac_id >= NUM_MAC_INDEX_DRIVER)
		return NULL;
	return rcu_dereference_protected(mvm->vif_id_to_mac[mac_id], 1);
}

static bool cw_ok(u16 cw)
{
	return cw && cw <= 32767 && ((cw + 1) & cw) == 0;
}

/* The EDCA, rate and timing parameters a bound link runs with; when it
 * is bound to a channel or activated (`start') a client link also needs
 * its BSS: the beacon interval and the BSSID. */
static void fw_check_link_params(const struct iwl_link_config_cmd *c,
				 u32 link_id, const struct fw_link *l,
				 bool start)
{
	struct ieee80211_vif *vif = fw_vif(l->mac_id);

	for (int ac = 0; ac < AC_NUM; ac++) {
		const struct iwl_ac_qos *q = &c->ac[ac];
		u16 cmin = le16_to_cpu(q->cw_min), cmax = le16_to_cpu(q->cw_max);

		if (!cw_ok(cmin) || !cw_ok(cmax) || cmin > cmax || !q->aifsn ||
		    q->aifsn > 15) {
			fw_assert("LINK_CONFIG link %u: invalid EDCA for AC %d (cw %u/%u aifsn %u)",
				  link_id, ac, cmin, cmax, q->aifsn);
			return;
		}
	}
	if (!le32_to_cpu(c->ofdm_rates)) {
		fw_assert("LINK_CONFIG link %u: no OFDM ACK rates", link_id);
		return;
	}
	if (start && vif && vif->type == NL80211_IFTYPE_STATION) {
		if (!le32_to_cpu(c->bi)) {
			fw_assert("LINK_CONFIG link %u: client link bound with beacon interval 0",
				  link_id);
			return;
		}
		if (!vif->bss_conf.bssid ||
		    is_zero_ether_addr(vif->bss_conf.bssid)) {
			fw_assert("LINK_CONFIG link %u: client link bound without a BSSID",
				  link_id);
			return;
		}
	}
}

static void fw_link_cmd(const void *data, u16 len)
{
	const struct iwl_link_config_cmd *c = data;
	u32 action, id, mac_id, phy_id, mask;
	bool start = false;
	struct fw_link *l;

	if (len < offsetof(struct iwl_link_config_cmd, ibss_bssid_addr)) {
		fw_assert("LINK_CONFIG: short command (%u)", len);
		return;
	}
	action = le32_to_cpu(c->action);
	id = le32_to_cpu(c->link_id);
	mac_id = le32_to_cpu(c->mac_id);
	phy_id = le32_to_cpu(c->phy_id);
	if (phy_id == FW_CTXT_ID_INVALID) /* (this API's "no PHY") */
		phy_id = FW_CTXT_INVALID;
	mask = le32_to_cpu(c->modify_mask);
	fw_log(R_LINK, WIDE_ID(MAC_CONF_GROUP, LINK_CONFIG_CMD), action, id,
	       mask, le32_to_cpu(c->active));
	if (id >= FW_N_LINK) {
		fw_assert("LINK_CONFIG: link id %u out of range", id);
		return;
	}
	l = &g_fw.link[id];
	switch (action) {
	case FW_CTXT_ACTION_ADD:
		if (l->used) {
			fw_assert("LINK_CONFIG ADD: link %u exists", id);
			return;
		}
		if (mac_id >= FW_N_MAC || !g_fw.mac[mac_id].used) {
			fw_assert("LINK_CONFIG ADD: link %u on unknown MAC %u", id,
				  mac_id);
			return;
		}
		if (phy_id != FW_CTXT_INVALID || le32_to_cpu(c->active)) {
			fw_assert("LINK_CONFIG ADD: link %u added bound/active", id);
			return;
		}
		l->used = true;
		l->active = false;
		l->mac_id = mac_id;
		l->phy_id = FW_CTXT_INVALID;
		return;
	case FW_CTXT_ACTION_MODIFY:
		if (!l->used) {
			fw_assert("LINK_CONFIG MODIFY: no link %u", id);
			return;
		}
		if (mac_id != l->mac_id) {
			fw_assert("LINK_CONFIG MODIFY: link %u moved to MAC %u", id,
				  mac_id);
			return;
		}
		/* the PHY can change only while the link is inactive */
		if (!l->active) {
			if (phy_id != FW_CTXT_INVALID &&
			    (phy_id >= FW_N_PHY || !g_fw.phy[phy_id].used)) {
				fw_assert("LINK_CONFIG MODIFY: link %u bound to unknown PHY %u",
					  id, phy_id);
				return;
			}
			start = l->phy_id == FW_CTXT_INVALID &&
				phy_id != FW_CTXT_INVALID;
			l->phy_id = phy_id;
		}
		if ((mask & LINK_CONTEXT_MODIFY_ACTIVE) && le32_to_cpu(c->active) &&
		    !l->active)
			start = true;
		if (l->phy_id != FW_CTXT_INVALID)
			fw_check_link_params(c, id, l, start);
		if (mask & LINK_CONTEXT_MODIFY_ACTIVE) {
			bool act = le32_to_cpu(c->active);

			if (act && l->phy_id == FW_CTXT_INVALID) {
				fw_assert("LINK_CONFIG MODIFY: link %u activated without a PHY",
					  id);
				return;
			}
			l->active = act;
		}
		l->last = *c;
		/* the beacon timing of the associated link (given once
		 * after the association) */
		if ((mask & LINK_CONTEXT_MODIFY_BEACON_TIMING) &&
		    l->mac_id < FW_N_MAC && g_fw.mac[l->mac_id].assoc) {
			g_fw.assoc_link = *c;
			g_fw.assoc_seen = true;
		}
		return;
	case FW_CTXT_ACTION_REMOVE:
		if (!l->used) {
			fw_assert("LINK_CONFIG REMOVE: no link %u", id);
			return;
		}
		if (l->active) {
			fw_assert("LINK_CONFIG REMOVE: link %u still active", id);
			return;
		}
		for (int s = 0; s < FW_N_STA; s++)
			if (g_fw.sta[s].used && (g_fw.sta[s].link_mask & BIT(id))) {
				fw_assert("LINK_CONFIG REMOVE: station %d still on link %u",
					  s, id);
				return;
			}
		l->used = false;
		return;
	default:
		fw_assert("LINK_CONFIG: action %u", action);
	}
}

static void fw_mac_cmd(const void *data, u16 len)
{
	const struct iwl_mac_config_cmd *c = data;
	const struct iwl_mac_client_data *cl;
	u32 id, action, assoc;
	struct fw_mac *m;

	if (len >= sizeof(struct iwl_mac_config_cmd))
		cl = &c->client;
	else if (len >= sizeof(struct iwl_mac_config_cmd_v3))
		cl = &((const struct iwl_mac_config_cmd_v3 *)data)->client;
	else {
		fw_assert("MAC_CONFIG: short command (%u)", len);
		return;
	}
	id = le32_to_cpu(c->id_and_color) & FW_CTXT_ID_MSK;
	action = le32_to_cpu(c->action);
	assoc = cl->is_assoc;
	fw_log(R_MAC, WIDE_ID(MAC_CONF_GROUP, MAC_CONFIG_CMD), action, id, 0,
	       assoc);
	if (id >= FW_N_MAC) {
		fw_assert("MAC_CONFIG: id %u", id);
		return;
	}
	m = &g_fw.mac[id];
	switch (action) {
	case FW_CTXT_ACTION_ADD:
		if (m->used) {
			fw_assert("MAC_CONFIG ADD: MAC %u exists", id);
			return;
		}
		m->used = true;
		m->type = le32_to_cpu(c->mac_type);
		m->assoc = false;
		return;
	case FW_CTXT_ACTION_MODIFY:
		if (!m->used) {
			fw_assert("MAC_CONFIG MODIFY: no MAC %u", id);
			return;
		}
		if (assoc && !m->assoc) {
			/* associated: the AP's station is in the firmware on
			 * an active link of this MAC */
			bool ok = false;

			for (int s = 0; s < FW_N_STA; s++) {
				struct fw_sta *st = &g_fw.sta[s];

				if (!st->used || st->type != STATION_TYPE_PEER)
					continue;
				for (int k = 0; k < FW_N_LINK; k++)
					if ((st->link_mask & BIT(k)) &&
					    g_fw.link[k].used &&
					    g_fw.link[k].mac_id == id &&
					    g_fw.link[k].active)
						ok = true;
			}
			if (!ok) {
				fw_assert("MAC_CONFIG MODIFY: MAC %u associated without an AP station on an active link",
					  id);
				return;
			}
		}
		/* (this op mode configures the link fully before the MAC
		 * is associated: the link as it stands then) */
		if (assoc && !m->assoc)
			for (int k = 0; k < FW_N_LINK; k++)
				if (g_fw.link[k].used && g_fw.link[k].mac_id == id) {
					g_fw.assoc_link = g_fw.link[k].last;
					g_fw.assoc_seen = true;
				}
		m->assoc = assoc;
		return;
	case FW_CTXT_ACTION_REMOVE:
		if (!m->used) {
			fw_assert("MAC_CONFIG REMOVE: no MAC %u", id);
			return;
		}
		for (int k = 0; k < FW_N_LINK; k++)
			if (g_fw.link[k].used && g_fw.link[k].mac_id == id) {
				fw_assert("MAC_CONFIG REMOVE: MAC %u still has link %d",
					  id, k);
				return;
			}
		m->used = false;
		return;
	default:
		fw_assert("MAC_CONFIG: action %u", action);
	}
}

static void fw_phy_cmd(const void *data, u16 len)
{
	const struct iwl_phy_context_cmd *c = data;
	struct iwl_mvm *mvm = fw_mvm();
	u32 id, action, ch;
	u8 band, width;
	struct fw_phy *p;

	if (len < sizeof(struct iwl_phy_context_cmd_v1) - 8 || !mvm) {
		fw_assert("PHY_CONTEXT: short command (%u)", len);
		return;
	}
	id = le32_to_cpu(c->id_and_color) & FW_CTXT_ID_MSK;
	action = le32_to_cpu(c->action);
	if (iwl_mvm_has_ultra_hb_channel(mvm)) {
		ch = le32_to_cpu(c->ci.channel);
		band = c->ci.band;
		width = c->ci.width;
	} else {
		const struct iwl_fw_channel_info_v1 *v1 = (const void *)&c->ci;

		ch = v1->channel;
		band = v1->band;
		width = v1->width;
	}
	fw_log(R_PHY, PHY_CONTEXT_CMD, action, id, width, ch);
	if (id >= FW_N_PHY) {
		fw_assert("PHY_CONTEXT: id %u", id);
		return;
	}
	p = &g_fw.phy[id];
	if (action == FW_CTXT_ACTION_ADD || action == FW_CTXT_ACTION_MODIFY) {
		bool ok = band == PHY_BAND_24 ? ch >= 1 && ch <= 14 :
			  band == PHY_BAND_5 ? ch >= 36 && ch <= 177 :
			  band == PHY_BAND_6 ? ch >= 1 && ch <= 233 : false;

		if (!ok || width > IWL_PHY_CHANNEL_MODE160) {
			fw_assert("PHY_CONTEXT: invalid channel %u band %u width %u",
				  ch, band, width);
			return;
		}
	}
	switch (action) {
	case FW_CTXT_ACTION_ADD:
		if (p->used) {
			fw_assert("PHY_CONTEXT ADD: PHY %u exists", id);
			return;
		}
		p->used = true;
		break;
	case FW_CTXT_ACTION_MODIFY:
		if (!p->used) {
			fw_assert("PHY_CONTEXT MODIFY: no PHY %u", id);
			return;
		}
		break;
	case FW_CTXT_ACTION_REMOVE:
		if (!p->used) {
			fw_assert("PHY_CONTEXT REMOVE: no PHY %u", id);
			return;
		}
		for (int k = 0; k < FW_N_LINK; k++)
			if (g_fw.link[k].used && g_fw.link[k].phy_id == id) {
				fw_assert("PHY_CONTEXT REMOVE: PHY %u still bound to link %d",
					  id, k);
				return;
			}
		p->used = false;
		return;
	default:
		fw_assert("PHY_CONTEXT: action %u", action);
		return;
	}
	p->channel = ch;
	p->band = band;
	p->width = width;
}

/* STA_CONFIG_CMD with a link mask (this op mode) */
static void g2_sta_removed(int sta);

static void fw_sta_cmd(const void *data, u16 len)
{
	const struct iwl_sta_cfg_cmd *c = data;
	u32 id, mask, type;

	if (len < offsetof(struct iwl_sta_cfg_cmd, beamform_flags)) {
		fw_assert("STA_CONFIG: short command (%u)", len);
		return;
	}
	id = le32_to_cpu(c->sta_id);
	mask = le32_to_cpu(c->link_mask);
	/* (this op mode names the station's one link by its id: the
	 * command versions before the link mask) */
	mask = mask < 32 ? BIT(mask) : 0;
	type = le32_to_cpu(c->station_type);
	fw_log(R_STA, WIDE_ID(MAC_CONF_GROUP, STA_CONFIG_CMD),
	       id < FW_N_STA && g_fw.sta[id].used ? FW_CTXT_ACTION_MODIFY :
						      FW_CTXT_ACTION_ADD,
	       id, mask, le32_to_cpu(c->assoc_id));
	if (id >= FW_N_STA || !mask || (mask & ~(BIT(FW_N_LINK) - 1))) {
		fw_assert("STA_CONFIG: station %u, links 0x%x", id, mask);
		return;
	}
	for (int k = 0; k < FW_N_LINK; k++) {
		if (!(mask & BIT(k)))
			continue;
		if (!g_fw.link[k].used) {
			fw_assert("STA_CONFIG: station %u on unknown link %d", id, k);
			return;
		}
		/* a peer is added on a bound link (it has a channel) */
		if (type == STATION_TYPE_PEER &&
		    g_fw.link[k].phy_id == FW_CTXT_INVALID) {
			fw_assert("STA_CONFIG: peer %u on unbound link %d", id, k);
			return;
		}
	}
	g_fw.sta[id].used = true;
	g_fw.sta[id].link_mask = mask;
	g_fw.sta[id].type = type;
	g_fw.sta[id].mfp = !!le32_to_cpu(c->mfp);
	memcpy(g_fw.sta[id].addr, c->peer_link_address, ETH_ALEN);
}

static void fw_sta_remove(const void *data, u16 len)
{
	const struct iwl_remove_sta_cmd *c = data;
	u32 id;

	if (len < sizeof(*c)) {
		fw_assert("STA_REMOVE: short command");
		return;
	}
	id = le32_to_cpu(c->sta_id);
	fw_log(R_STA_RM, WIDE_ID(MAC_CONF_GROUP, STA_REMOVE_CMD), 0, id, 0, 0);
	if (id >= FW_N_STA || !g_fw.sta[id].used) {
		fw_assert("STA_REMOVE: no station %u", id);
		return;
	}
	g_fw.sta[id].used = false;
	g2_sta_removed((int)id);
	for (int k = 0; k < FW_N_BAID; k++)
		if (g_fw.baid[k].used && (g_fw.baid[k].sta_mask & BIT(id)))
			fw_assert("STA_REMOVE: station %u still has the block ack session %d", id, k);
	for (int k = 0; k < FW_N_KEY; k++)
		if (g_fw.key[k].used && g_fw.key[k].sta_mask == BIT(id))
			g_fw.key[k].used = false;
}

static void fw_aux_sta(const void *data, u16 len)
{
	const struct iwl_aux_sta_cmd *c = data;
	u32 id;

	if (len < sizeof(*c)) {
		fw_assert("AUX_STA: short command");
		return;
	}
	id = le32_to_cpu(c->sta_id);
	fw_log(R_AUX_STA, WIDE_ID(MAC_CONF_GROUP, AUX_STA_CMD), 0, id, 0, 0);
	if (id >= FW_N_STA) {
		fw_assert("AUX_STA: station %u", id);
		return;
	}
	g_fw.sta[id].used = true;
	g_fw.sta[id].type = STATION_TYPE_AUX;
	g_fw.sta[id].link_mask = 0;
}

static void fw_queue_notif(u8 grp, u8 cmd, const void *payload, int len);

/* version 2: the id is the link's */
static void fw_session_prot(const void *data, u16 len)
{
	const struct iwl_session_prot_cmd *c = data;
	struct iwl_session_prot_notif n = {};
	u32 id, action;
	bool active = false;

	if (len < sizeof(*c)) {
		fw_assert("SESSION_PROTECTION: short command");
		return;
	}
	id = le32_to_cpu(c->id_and_color);
	action = le32_to_cpu(c->action);
	fw_log(R_PROT, WIDE_ID(MAC_CONF_GROUP, SESSION_PROTECTION_CMD), action,
	       id, le32_to_cpu(c->conf_id), le32_to_cpu(c->duration_tu));
	if (action != FW_CTXT_ACTION_ADD)
		return;
	/* version 1 names the MAC: it must have an active link */
	if (id < FW_N_MAC && g_fw.mac[id].used)
		for (int k = 0; k < FW_N_LINK; k++)
			if (g_fw.link[k].used && g_fw.link[k].mac_id == id &&
			    g_fw.link[k].active)
				active = true;
	if (!active) {
		fw_assert("SESSION_PROTECTION: MAC %u has no active link", id);
		return;
	}
	g_fw.session_prot++;
	n.mac_link_id = c->id_and_color;
	n.status = cpu_to_le32(1);
	n.start = cpu_to_le32(1);
	n.conf_id = c->conf_id;
	fw_queue_notif(MAC_CONF_GROUP, SESSION_PROTECTION_NOTIF, &n, sizeof(n));
}

static void fw_key_cmd(const void *data, u16 len)
{
	const struct iwl_sec_key_cmd *c = data;
	u32 action, mask, kid;
	int k;

	if (len < offsetof(struct iwl_sec_key_cmd, u.remove) +
			  sizeof(c->u.remove)) {
		fw_assert("SEC_KEY: short command");
		return;
	}
	action = le32_to_cpu(c->action);
	mask = action == FW_CTXT_ACTION_MODIFY ?
		       le32_to_cpu(c->u.modify.new_sta_mask) :
		       le32_to_cpu(c->u.add.sta_mask);
	kid = action == FW_CTXT_ACTION_MODIFY ? le32_to_cpu(c->u.modify.key_id) :
						 le32_to_cpu(c->u.add.key_id);
	fw_log(R_KEY, WIDE_ID(DATA_PATH_GROUP, SEC_KEY_CMD), action, kid, mask, 0);
	switch (action) {
	case FW_CTXT_ACTION_ADD:
		if (!mask) {
			fw_assert("SEC_KEY ADD: no station");
			return;
		}
		for (int s = 0; s < FW_N_STA; s++)
			if ((mask & BIT(s)) && !g_fw.sta[s].used) {
				fw_assert("SEC_KEY ADD: unknown station %d", s);
				return;
			}
		for (k = 0; k < FW_N_KEY && g_fw.key[k].used; k++)
			;
		if (k == FW_N_KEY) {
			fw_assert("SEC_KEY ADD: key table full");
			return;
		}
		g_fw.key[k].used = true;
		g_fw.key[k].sta_mask = mask;
		g_fw.key[k].key_id = kid;
		g_fw.key[k].flags = le32_to_cpu(c->u.add.key_flags);
		return;
	case FW_CTXT_ACTION_REMOVE:
		for (k = 0; k < FW_N_KEY; k++)
			if (g_fw.key[k].used && g_fw.key[k].key_id == kid &&
			    g_fw.key[k].sta_mask == mask)
				break;
		if (k == FW_N_KEY) {
			fw_assert("SEC_KEY REMOVE: key %u of stations 0x%x unknown",
				  kid, mask);
			return;
		}
		g_fw.key[k].used = false;
		return;
	default:
		return;
	}
}

/* ---- notifications and responses ---- */

static void fw_queue_notif(u8 grp, u8 cmd, const void *payload, int len)
{
	struct iwl_rx_packet *pkt;

	if (g_fw.npend >= (int)ARRAY_SIZE(g_fw.pend) ||
	    len + (int)sizeof(*pkt) > (int)sizeof(g_fw.pend[0])) {
		fw_assert("notification queue overflow");
		return;
	}
	pkt = (void *)g_fw.pend[g_fw.npend];
	memset(pkt, 0, sizeof(*pkt));
	pkt->len_n_flags = cpu_to_le32((u32)(len + sizeof(pkt->hdr)));
	pkt->hdr.cmd = cmd;
	pkt->hdr.group_id = grp;
	pkt->hdr.sequence = 0;
	memcpy(pkt->data, payload, (size_t)len);
	g_fw.pend_len[g_fw.npend++] = len + (int)sizeof(*pkt);
}

/* One packet to the op mode, from a page as the RX ring hands it over. */
#define G2_N_STA FW_N_STA
#define G2_STA_USED(i) ((i) >= 0 && (i) < FW_N_STA && g_fw.sta[i].used)
#define G2_STA_ADDR(i) (g_fw.sta[i].addr)
#define G2_STA_MFP(i) ((i) >= 0 && (i) < FW_N_STA && g_fw.sta[i].mfp)
/* (the rate in the format of the image's TX_CMD notification: the v1
 * layout up to version 6) */
#define G2_RATE (iwl_fw_lookup_notif_ver(g_fwimg, LONG_GROUP, TX_CMD, 0) <= 6 ? \
		 (RATE_MCS_HT_MSK_V1 | 7 | RATE_MCS_ANT_A_MSK) :                \
		 (RATE_MCS_MOD_TYPE_HT | 7 | RATE_MCS_ANT_A_MSK))
#include "iwl_t_g2tx.h"

static void fw_rx_packet(const void *pkt, int len)
{
	struct iwl_rx_cmd_buffer rxb = {};
	struct page *pg = alloc_pages(GFP_ATOMIC, 0);

	T_ASSERT(pg && len <= (int)PAGE_SIZE);
	memcpy(page_address(pg), pkt, (size_t)len);
	if (g_trace)
		kprintf("  [fw] notif 0x%02x%02x len %d\n",
			((const struct iwl_rx_packet *)pkt)->hdr.group_id,
			((const struct iwl_rx_packet *)pkt)->hdr.cmd, len);
	rxb._page = pg;
	rxb._offset = 0;
	rxb._rx_page_order = 0;
	rxb.truesize = PAGE_SIZE;
	local_bh_disable();
	iwl_op_mode_rx(g_trans->op_mode, NULL, &rxb);
	local_bh_enable();
	__free_pages(pg, 0);
}

/* All that is in the receive ring to the op mode, in its order: one thread
 * at a time.  `wait': return when it is all delivered, by whom ever. */
static void fw_deliver_pending(bool wait)
{
	for (;;) {
		static u8 buf[1024];
		int len;

		spin_lock_bh(&g_fw.lock);
		if (g_fw.deliverer) {
			bool mine = g_fw.deliverer == __builtin_thread_pointer();

			spin_unlock_bh(&g_fw.lock);
			if (mine || !wait)
				return; /* (goes on after this one) */
			h_usleep(50);
			continue;
		}
		if (!g_fw.npend) {
			spin_unlock_bh(&g_fw.lock);
			break;
		}
		g_fw.deliverer = __builtin_thread_pointer();
		len = g_fw.pend_len[0];
		memcpy(buf, g_fw.pend[0], (size_t)len);
		g_fw.npend--;
		memmove(g_fw.pend[0], g_fw.pend[1],
			(size_t)g_fw.npend * sizeof(g_fw.pend[0]));
		memmove(g_fw.pend_len, g_fw.pend_len + 1,
			(size_t)g_fw.npend * sizeof(g_fw.pend_len[0]));
		spin_unlock_bh(&g_fw.lock);
		fw_rx_packet(buf, len);
		spin_lock_bh(&g_fw.lock);
		g_fw.deliverer = NULL;
		spin_unlock_bh(&g_fw.lock);
	}
}

/* The parts the op mode is run on: chosen with "card=" on the command
 * line. */
static const struct card {
	const char *arg, *name, *fw;
	u16 device, subdevice;
	u32 hw_rev, rf_id;
	int n_channels; /* of the firmware's channel tables */
	u32 alive_ver; /* the firmware release */
} cards[] = {
	{ "ax201", "AX201", "iwlwifi-QuZ-a0-hr-b0-77.ucode", 0xA0F0, 0x0074,
	  0x351, 0x10a100, 51, 77 },
	/* 2.4/5/6 GHz */
	{ "ax211", "AX211", "iwlwifi-bz-b0-gf-a0-100.ucode", 0x7740, 0x4090,
	  0x461, 0x2010d000, 110, 100 },
}, *g_card = &cards[0];

static u32 fw_chan_flags(void)
{
	return NVM_CHANNEL_VALID | NVM_CHANNEL_IBSS | NVM_CHANNEL_ACTIVE |
	       NVM_CHANNEL_40MHZ | NVM_CHANNEL_80MHZ | NVM_CHANNEL_160MHZ;
}

/* The NVM: three bands, two chains, 11n/ac/ax, LAR; the response in the
 * size of the version the image announces. */
static int fw_nvm_rsp(u8 *out)
{
	struct iwl_nvm_get_info_rsp_v4 *r = (void *)out;
	int n = g_card->n_channels;

	memset(r, 0, sizeof(*r));
	r->general.n_hw_addrs = 1;
	r->mac_sku.mac_sku_flags =
		cpu_to_le32(NVM_MAC_SKU_FLAGS_BAND_2_4_ENABLED |
			    NVM_MAC_SKU_FLAGS_BAND_5_2_ENABLED |
			    NVM_MAC_SKU_FLAGS_802_11N_ENABLED |
			    NVM_MAC_SKU_FLAGS_802_11AC_ENABLED |
			    NVM_MAC_SKU_FLAGS_802_11AX_ENABLED);
	r->phy_sku.tx_chains = cpu_to_le32(3);
	r->phy_sku.rx_chains = cpu_to_le32(3);
	r->regulatory.lar_enabled = cpu_to_le32(1);
	r->regulatory.n_channels = cpu_to_le32((u32)n);
	for (int i = 0; i < n; i++)
		r->regulatory.channel_profile[i] =
			cpu_to_le32(NVM_CHANNEL_VALID | NVM_CHANNEL_IBSS |
				    NVM_CHANNEL_ACTIVE | NVM_CHANNEL_40MHZ |
				    NVM_CHANNEL_80MHZ | NVM_CHANNEL_160MHZ);
	return sizeof(*r);
}

static u32 fw_mcc_cap(struct iwl_mvm *mvm)
{
	u8 v = iwl_fw_lookup_notif_ver(mvm->fw, IWL_ALWAYS_LONG_GROUP,
				       MCC_UPDATE_CMD, 0);

	if (v >= 8)
		return BIT(3) | BIT(4); /* V5: 160, 80 (40 always) */
	if (v >= 6)
		return BIT(3) | BIT(4) | BIT(8); /* V2: 160, 80, 40 */
	return BIT(2) | BIT(3); /* V1: 160, 80 (40 unless forbidden) */
}

static int fw_mcc_rsp(u8 *out, const void *cmd)
{
	const struct iwl_mcc_update_cmd *c = cmd;
	struct iwl_mvm *mvm = fw_mvm();
	int n = g_card->n_channels;
	u32 flags = NVM_CHANNEL_VALID | NVM_CHANNEL_IBSS | NVM_CHANNEL_ACTIVE |
		    NVM_CHANNEL_40MHZ | NVM_CHANNEL_80MHZ | NVM_CHANNEL_160MHZ;
	u32 cap = fw_mcc_cap(mvm);

	if (fw_has_capa(&mvm->fw->ucode_capa,
			IWL_UCODE_TLV_CAPA_MCC_UPDATE_11AX_SUPPORT)) {
		struct iwl_mcc_update_resp_v4 *r = (void *)out;

		memset(r, 0, sizeof(*r));
		r->cap = cpu_to_le16((u16)cap);
		r->mcc = c->mcc ? c->mcc : cpu_to_le16('Z' << 8 | 'Z');
		r->source_id = c->source_id;
		r->n_channels = cpu_to_le32((u32)n);
		for (int i = 0; i < n; i++)
			r->channels[i] = cpu_to_le32(flags);
		return (int)struct_size(r, channels, n);
	} else {
		struct iwl_mcc_update_resp_v3 *r = (void *)out;

		memset(r, 0, sizeof(*r));
		r->cap = (u8)cap;
		r->mcc = c->mcc ? c->mcc : cpu_to_le16('Z' << 8 | 'Z');
		r->source_id = c->source_id;
		r->n_channels = cpu_to_le32((u32)n);
		for (int i = 0; i < n; i++)
			r->channels[i] = cpu_to_le32(flags);
		return (int)struct_size(r, channels, n);
	}
}

#include "iwl_t_scan.h"

static void fw_scan_done(void)
{
	struct iwl_umac_scan_complete n = {};

	if (!g_fw.scanning)
		return;
	g_fw.scanning = false;
	n.uid = cpu_to_le32((u32)g_fw.scan_uid);
	n.last_schedule = 1;
	n.status = IWL_SCAN_OFFLOAD_COMPLETED;
	fw_queue_notif(LEGACY_GROUP, SCAN_COMPLETE_UMAC, &n, sizeof(n));
}

/* The firmware's handling of one host command: validation, state, the
 * response payload (returned length, -1: none) and notifications. */
/* RX_BAID_ALLOCATION_CONFIG: the block ack sessions the AP opens; the
 * response is the session's number */
static int fw_baid_cmd(const void *data, u16 len, u8 *rsp)
{
	const struct iwl_rx_baid_cfg_cmd *c = data;
	int baid = -1;

	if (len < sizeof(*c)) {
		fw_assert("RX_BAID: short command");
		return 4;
	}
	if (le32_to_cpu(c->action) == IWL_RX_BAID_ACTION_ADD) {
		u32 mask = le32_to_cpu(c->alloc.sta_id_mask);
		int sta = ffs((int)mask) - 1;

		if (sta < 0 || sta >= FW_N_STA || !g_fw.sta[sta].used)
			fw_assert("RX_BAID add: no station in 0x%x", mask);
		for (int k = 0; k < FW_N_BAID && baid < 0; k++)
			if (!g_fw.baid[k].used)
				baid = k;
		T_ASSERT(baid >= 0);
		g_fw.baid[baid].used = true;
		g_fw.baid[baid].sta_mask = mask;
		g_fw.baid[baid].tid = c->alloc.tid;
	} else {
		bool v1 = iwl_fw_lookup_cmd_ver(g_fwimg,
				WIDE_ID(DATA_PATH_GROUP,
					RX_BAID_ALLOCATION_CONFIG_CMD), 1) == 1;

		for (int k = 0; k < FW_N_BAID; k++)
			if (g_fw.baid[k].used &&
			    (v1 ? k == (int)le32_to_cpu(c->remove_v1.baid) :
				  g_fw.baid[k].sta_mask ==
						  le32_to_cpu(c->remove.sta_id_mask) &&
				  g_fw.baid[k].tid == le32_to_cpu(c->remove.tid)))
				baid = k;
		if (baid < 0) {
			fw_assert("RX_BAID remove: no such session");
			return 4;
		}
		g_fw.baid[baid].used = false;
	}
	put_unaligned_le32((u32)baid, rsp);
	return 4;
}

/* TRIGGER_RX_QUEUES_NOTIF: the payload comes back through the receive
 * queues, behind the frames they hold */
static void fw_rxq_sync(const void *data, u16 len)
{
	const struct iwl_rxq_sync_cmd *c = data;
	u8 buf[256];
	u32 n = le32_to_cpu(c->count);

	if (len < sizeof(*c) || n > sizeof(buf) - 4 || len < sizeof(*c) + n ||
	    c->rxq_mask != cpu_to_le32(1)) {
		fw_assert("TRIGGER_RX_QUEUES_NOTIF: %u bytes, count %u, queues 0x%x",
			  len, n, le32_to_cpu(c->rxq_mask));
		return;
	}
	put_unaligned_le32(n, buf);
	memcpy(buf + 4, c->payload, n);
	fw_queue_notif(DATA_PATH_GROUP, RX_QUEUES_NOTIFICATION, buf, (int)n + 4);
}

static int fw_handle(u32 id, const void *data, u16 len, u8 *rsp)
{
	u8 grp = iwl_cmd_groupid(id), op = iwl_cmd_opcode(id);

	switch (grp) {
	case MAC_CONF_GROUP:
		switch (op) {
		case MAC_CONFIG_CMD:
			fw_mac_cmd(data, len);
			return -1;
		case LINK_CONFIG_CMD:
			fw_link_cmd(data, len);
			return -1;
		case STA_CONFIG_CMD:
			fw_sta_cmd(data, len);
			return -1;
		case STA_REMOVE_CMD:
			fw_sta_remove(data, len);
			return -1;
		case AUX_STA_CMD:
			fw_aux_sta(data, len);
			return -1;
		case SESSION_PROTECTION_CMD:
			fw_session_prot(data, len);
			return -1;
		default:
			break;
		}
		break;
	case DATA_PATH_GROUP:
		if (op == SEC_KEY_CMD) {
			fw_key_cmd(data, len);
			return -1;
		}
		if (op == RX_BAID_ALLOCATION_CONFIG_CMD) {
			fw_log(R_OTHER, id, 0, 0, 0, 0);
			return fw_baid_cmd(data, len, rsp);
		}
		if (op == TRIGGER_RX_QUEUES_NOTIF_CMD) {
			fw_log(R_OTHER, id, 0, 0, 0, 0);
			fw_rxq_sync(data, len);
			return -1;
		}
		break;
	case REGULATORY_AND_NVM_GROUP:
		if (op == NVM_GET_INFO)
			return fw_nvm_rsp(rsp);
		if (op == NVM_ACCESS_COMPLETE) {
			/* the last step of the unified image's start */
			if (!g_fw.init_done) {
				g_fw.init_done = true;
				fw_queue_notif(LEGACY_GROUP, INIT_COMPLETE_NOTIF, NULL, 0);
			}
			return -1;
		}
		break;
	case SYSTEM_GROUP:
		if (op == INIT_EXTENDED_CFG_CMD) {
			fw_log(R_OTHER, id, 0, 0, 0, 0);
			return -1;
		}
		break;
	case LEGACY_GROUP:
	case LONG_GROUP:
		switch (op) {
		case PHY_CONTEXT_CMD:
			fw_phy_cmd(data, len);
			return -1;
		case MCC_UPDATE_CMD:
			return fw_mcc_rsp(rsp, data);
		case SCAN_REQ_UMAC:
			if (g_fw.scanning) {
				fw_assert("SCAN_REQ_UMAC while a scan runs");
				return 0;
			}
			fw_scan_cmd(data, len);
			g_fw.scans++;
			g_fw.scanning = true;
			fw_log(R_SCAN, id, 0, 0, 0, 0);
			g_fw.scan_uid = (int)le32_to_cpu(*(const __le32 *)data);
			return 0;
		case SCAN_ABORT_UMAC:
			if (g_fw.scanning)
				fw_scan_done();
			return 0;
		case TXPATH_FLUSH: {
			const struct iwl_tx_path_flush_cmd *f = data;

			if (len < sizeof(*f) || le32_to_cpu(f->sta_id) >= FW_N_STA) {
				fw_assert("TXPATH_FLUSH: station %u (length %u)",
					  len >= 4 ? le32_to_cpu(f->sta_id) : 0, len);
				return 0;
			}
			fw_log(R_OTHER, id, 0, le32_to_cpu(f->sta_id), 0, 0);
			g2_flush((int)le32_to_cpu(f->sta_id), le16_to_cpu(f->tid_mask),
				 (void *)rsp);
			return sizeof(struct iwl_tx_path_flush_cmd_rsp);
		}
		default:
			break;
		}
		break;
	default:
		break;
	}
	fw_log(R_OTHER, id, 0, 0, 0, 0);
	memset(rsp, 0, 1024);
	return -2;
}

/* sizes of the responses the op mode reads (beyond a status word) */
static int fw_rsp_len(u32 id)
{
	switch (id) {
	case WIDE_ID(SYSTEM_GROUP, SHARED_MEM_CFG_CMD):
		return sizeof(struct iwl_shared_mem_cfg);
	case WIDE_ID(LONG_GROUP, TXPATH_FLUSH):
	case WIDE_ID(LEGACY_GROUP, TXPATH_FLUSH):
		return sizeof(struct iwl_tx_path_flush_cmd_rsp);
	default:
		return sizeof(struct iwl_cmd_response);
	}
}

/* ---- the transport functions the core calls (iwl-trans.c) ---- */

int iwl_trans_pcie_send_hcmd(struct iwl_trans *trans, struct iwl_host_cmd *cmd)
{
	static u8 data[4096], rsp[4096];
	u16 len = 0;
	int rlen;
	u32 id = cmd->id;

	for (int i = 0; i < IWL_MAX_CMD_TBS_PER_TFD; i++) {
		if (!cmd->len[i])
			continue;
		T_ASSERT(len + cmd->len[i] <= sizeof(data));
		memcpy(data + len, cmd->data[i], cmd->len[i]);
		len += cmd->len[i];
	}
	if (id && !iwl_cmd_groupid(id) && trans->conf.wide_cmd_header)
		id = WIDE_ID(LEGACY_GROUP, id);
	if (g_trace)
		kprintf("  [fw] cmd 0x%04x len %u flags 0x%x\n", id, len,
			cmd->flags);
	/* (what the device sent before this command is ahead of its
	 * response in the receive ring: a flush's read pointers come
	 * after the TX responses of the frames that went out) */
	fw_deliver_pending(!(cmd->flags & CMD_ASYNC));
	spin_lock_bh(&g_fw.lock);
	rlen = fw_handle(iwl_cmd_groupid(id) ? id : WIDE_ID(LEGACY_GROUP, id),
			 data, len, rsp);
	spin_unlock_bh(&g_fw.lock);
	if (g_fw.asserts)
		return -EIO; /* the device asserted: the command never completes */
	if (cmd->flags & CMD_WANT_SKB) {
		struct page *pg = alloc_pages(GFP_ATOMIC, 1);
		struct iwl_rx_packet *pkt;

		T_ASSERT(pg);
		if (rlen < 0)
			rlen = rlen == -2 ? fw_rsp_len(id) : 4;
		pkt = page_address(pg);
		memset(pkt, 0, sizeof(*pkt));
		pkt->len_n_flags = cpu_to_le32((u32)(rlen + sizeof(pkt->hdr)));
		pkt->hdr.cmd = iwl_cmd_opcode(id);
		pkt->hdr.group_id = iwl_cmd_groupid(id);
		memcpy(pkt->data, rsp, (size_t)rlen);
		cmd->resp_pkt = pkt;
		cmd->_rx_page_addr = (unsigned long)pkt;
		cmd->_rx_page_order = 1;
	}
	if (!(cmd->flags & CMD_ASYNC))
		fw_deliver_pending(true);
	return 0;
}

void iwl_pcie_gen1_2_op_mode_enter(struct iwl_trans *trans)
{
	(void)trans;
}

int iwl_trans_pcie_start_hw(struct iwl_trans *trans)
{
	(void)trans;
	return 0;
}

void iwl_trans_pcie_gen2_op_mode_leave(struct iwl_trans *trans)
{
	(void)trans;
}

void iwl_trans_pcie_op_mode_leave(struct iwl_trans *trans);
void iwl_trans_pcie_op_mode_leave(struct iwl_trans *trans)
{
	(void)trans;
}

void iwl_trans_pcie_write8(struct iwl_trans *trans, u32 ofs, u8 val)
{
	(void)trans;
	(void)ofs;
	(void)val;
}

void iwl_trans_pcie_write32(struct iwl_trans *trans, u32 ofs, u32 val)
{
	(void)trans;
	(void)ofs;
	(void)val;
}

u32 iwl_trans_pcie_read32(struct iwl_trans *trans, u32 ofs)
{
	if (ofs == CSR_MAC_ADDR0_STRAP(trans) || ofs == CSR_MAC_ADDR0_OTP(trans))
		return (u32)g_nic_mac[0] << 24 | (u32)g_nic_mac[1] << 16 |
		       (u32)g_nic_mac[2] << 8 | g_nic_mac[3];
	if (ofs == CSR_MAC_ADDR1_STRAP(trans) || ofs == CSR_MAC_ADDR1_OTP(trans))
		return (u32)g_nic_mac[4] << 8 | g_nic_mac[5];
	if (ofs == CSR_HW_REV)
		return trans->info.hw_rev;
	if (ofs == CSR_HW_RF_ID)
		return trans->info.hw_rf_id;
	return 0;
}

u32 iwl_trans_pcie_read_prph(struct iwl_trans *trans, u32 reg)
{
	(void)trans;
	(void)reg;
	return 0;
}

void iwl_trans_pcie_write_prph(struct iwl_trans *trans, u32 addr, u32 val)
{
	(void)trans;
	(void)addr;
	(void)val;
}

int iwl_trans_pcie_read_mem(struct iwl_trans *trans, u32 addr, void *buf,
			    int dwords)
{
	(void)trans;
	(void)addr;
	memset(buf, 0, (size_t)dwords * 4);
	return 0;
}

int iwl_trans_pcie_read_mem_no_grab(struct iwl_trans *trans, u32 addr,
				    void *buf, u32 dwords)
{
	return iwl_trans_pcie_read_mem(trans, addr, buf, (int)dwords);
}

int iwl_trans_pcie_sw_reset(struct iwl_trans *trans, bool retake_ownership)
{
	(void)trans;
	(void)retake_ownership;
	return 0;
}

void iwl_trans_pcie_sync_nmi(struct iwl_trans *trans)
{
	(void)trans;
}

void iwl_trans_pcie_set_bits_mask(struct iwl_trans *trans, u32 reg, u32 mask,
				  u32 value)
{
	(void)trans;
	(void)reg;
	(void)mask;
	(void)value;
}

int iwl_trans_pcie_read_config32(struct iwl_trans *trans, u32 ofs, u32 *val)
{
	(void)trans;
	(void)ofs;
	*val = 0;
	return 0;
}

bool iwl_trans_pcie_grab_nic_access(struct iwl_trans *trans)
{
	(void)trans;
	return true;
}

void iwl_trans_pcie_resched_with_nic_access(struct iwl_trans *trans)
{
	(void)trans;
}

void iwl_trans_pcie_release_nic_access(struct iwl_trans *trans)
{
	(void)trans;
}

void iwl_trans_pcie_gen2_fw_alive(struct iwl_trans *trans)
{
	(void)trans;
}

static void fw_reset_state(void)
{
	spin_lock_bh(&g_fw.lock);
	memset(g_fw.mac, 0, sizeof(g_fw.mac));
	memset(g_fw.link, 0, sizeof(g_fw.link));
	memset(g_fw.phy, 0, sizeof(g_fw.phy));
	memset(g_fw.sta, 0, sizeof(g_fw.sta));
	memset(g_fw.key, 0, sizeof(g_fw.key));
	memset(g_fw.baid, 0, sizeof(g_fw.baid));
	memset(g_fw.txq_used, 0, sizeof(g_fw.txq_used));
	g_fw.scanning = false;
	g_fw.init_done = false;
	g_fw.npend = 0;
	spin_unlock_bh(&g_fw.lock);
	g2_reset();
}

int iwl_trans_pcie_gen2_start_fw(struct iwl_trans *trans,
				 const struct iwl_fw *fw,
				 const struct fw_img *img, bool run_in_rfkill)
{
	struct iwl_alive_ntf_v7 alive = {};

	g_fwimg = fw;
	(void)img;
	(void)run_in_rfkill;
	fw_reset_state();
	alive.status = cpu_to_le16(IWL_ALIVE_STATUS_OK);
	alive.lmac_data[0].ucode_major = cpu_to_le32(g_card->alive_ver);
	/* the error log addresses the image's own tables name */
	alive.lmac_data[0].dbg_ptrs.error_event_table_ptr =
		cpu_to_le32(trans->dbg.lmac_error_event_table[0]);
	alive.umac_data.dbg_ptrs.error_info_addr =
		cpu_to_le32(trans->dbg.umac_error_event_table);
	alive.umac_data.umac_major = cpu_to_le32(g_card->alive_ver);
	spin_lock_bh(&g_fw.lock);
	fw_queue_notif(LEGACY_GROUP, UCODE_ALIVE_NTFY, &alive, sizeof(alive));
	spin_unlock_bh(&g_fw.lock);
	fw_deliver_pending(true);
	return 0;
}

void iwl_trans_pcie_gen2_stop_device(struct iwl_trans *trans)
{
	(void)trans;
	fw_reset_state();
}

/* A frame for the device: through an allocated queue of known stations,
 * to the AP only on its channel, encrypted with a key when protected. */
int iwl_txq_gen2_tx(struct iwl_trans *trans, struct sk_buff *skb,
		    struct iwl_device_tx_cmd *dev_cmd, int txq_id)
{
	const struct ieee80211_hdr *h = (const void *)skb->data;
	const struct cs_ap *aps[2] = { &cs_ap24, &cs_ap5 };
	u16 fc = le16_to_cpu(h->frame_control);

	(void)trans;
	(void)dev_cmd;
	spin_lock_bh(&g_fw.lock);
	if (txq_id < 0 || txq_id >= FW_N_TXQ || !g_fw.txq_used[txq_id]) {
		fw_assert("TX on queue %d that is not allocated", txq_id);
	} else {
		u32 m = g_fw.txq_sta[txq_id];

		for (int s = 0; s < FW_N_STA; s++)
			if ((m & BIT(s)) && !g_fw.sta[s].used)
				fw_assert("TX on queue %d of station %d that is not in the firmware",
					  txq_id, s);
		if (skb->len >= 24 && (fc & IEEE80211_FCTL_PROTECTED) &&
		    ieee80211_is_data(h->frame_control)) {
			bool key = false;

			for (int k = 0; k < FW_N_KEY; k++)
				if (g_fw.key[k].used && (g_fw.key[k].sta_mask & m))
					key = true;
			if (!key)
				fw_assert("protected frame on queue %d without a key of its station",
					  txq_id);
		}
	}
	if (skb->len >= 24) {
		for (int i = 0; i < 2; i++) {
			bool on = g_fw.scanning;

			if (!ether_addr_equal(h->addr1, aps[i]->addr))
				continue;
			for (int k = 0; k < FW_N_LINK; k++) {
				struct fw_link *l = &g_fw.link[k];

				if (l->used && l->active && l->phy_id < FW_N_PHY &&
				    g_fw.phy[l->phy_id].channel == aps[i]->chan)
					on = true;
			}
			if (!on)
				fw_assert("frame 0x%04x for %pM sent with no active link on channel %u",
					  fc, h->addr1, aps[i]->chan);
		}
	}
	if (txq_id >= 0 && txq_id < FW_N_TXQ && g_fw.txq_used[txq_id])
		g2_tx(txq_id, skb);
	spin_unlock_bh(&g_fw.lock);
	return 0;
}

void iwl_pcie_reclaim(struct iwl_trans *trans, int txq_id, int ssn,
		      struct sk_buff_head *skbs, bool is_flush)
{
	(void)trans;
	(void)is_flush;
	if (txq_id < 0 || txq_id >= FW_N_TXQ)
		return;
	spin_lock_bh(&g_fw.lock);
	g2_reclaim(txq_id, ssn, skbs);
	spin_unlock_bh(&g_fw.lock);
}

void iwl_trans_pcie_txq_disable(struct iwl_trans *trans, int queue,
				bool configure_scd)
{
	(void)trans;
	(void)queue;
	(void)configure_scd;
}

bool iwl_trans_pcie_txq_enable(struct iwl_trans *trans, int queue, u16 ssn,
			       const struct iwl_trans_txq_scd_cfg *cfg,
			       unsigned int wdg_timeout)
{
	(void)trans;
	(void)queue;
	(void)ssn;
	(void)cfg;
	(void)wdg_timeout;
	return false;
}

int iwl_trans_pcie_wait_txq_empty(struct iwl_trans *trans, int txq_idx)
{
	(void)trans;
	(void)txq_idx;
	return 0;
}

int iwl_trans_pcie_wait_txqs_empty(struct iwl_trans *trans, u32 txq_bm)
{
	(void)trans;
	(void)txq_bm;
	return 0;
}

void iwl_pcie_freeze_txq_timer(struct iwl_trans *trans, unsigned long txqs,
			       bool freeze)
{
	(void)trans;
	(void)txqs;
	(void)freeze;
}

void iwl_trans_pcie_txq_set_shared_mode(struct iwl_trans *trans, u32 txq_id,
					bool shared_mode)
{
	(void)trans;
	(void)txq_id;
	(void)shared_mode;
}

void iwl_pcie_set_q_ptrs(struct iwl_trans *trans, int txq_id, int ptr)
{
	(void)trans;
	(void)txq_id;
	(void)ptr;
}

/* (the queue allocation is the SCD_QUEUE_CONFIG command in the device;
 * the transport issues it) */
int iwl_txq_dyn_alloc(struct iwl_trans *trans, u32 flags, u32 sta_mask,
		      u8 tid, int size, unsigned int timeout)
{
	(void)trans;
	(void)flags;
	(void)tid;
	(void)size;
	(void)timeout;
	if (g_trace)
		kprintf("  [fw] queue for stations 0x%x tid %u\n", sta_mask, tid);
	spin_lock_bh(&g_fw.lock);
	for (int s = 0; s < FW_N_STA; s++)
		if ((sta_mask & BIT(s)) && !g_fw.sta[s].used)
			fw_assert("queue allocated for station %d that is not in the firmware",
				  s);
	{
		int q = g2_alloc(sta_mask, tid);

		if (q >= 0) {
			g_fw.txq_used[q] = true;
			g_fw.txq_sta[q] = sta_mask;
		}
		spin_unlock_bh(&g_fw.lock);
		return q;
	}
}

void iwl_txq_dyn_free(struct iwl_trans *trans, int queue)
{
	(void)trans;
	if (queue < 0 || queue >= FW_N_TXQ)
		return;
	g2_free(queue);
	g_fw.txq_used[queue] = false;
}

int iwl_trans_pcie_rxq_dma_data(struct iwl_trans *trans, int queue,
				struct iwl_trans_rxq_dma_data *data)
{
	(void)trans;
	(void)queue;
	memset(data, 0, sizeof(*data));
	return 0;
}

int iwl_pcie_gen1_2_activate_nic(struct iwl_trans *trans)
{
	(void)trans;
	return 0;
}

void iwl_trans_pcie_reset(struct iwl_trans *trans, enum iwl_reset_mode mode)
{
	(void)trans;
	fw_assert("transport reset requested (mode %d)", (int)mode);
}

void iwl_trans_pcie_debugfs_cleanup(struct iwl_trans *trans)
{
	(void)trans;
}

void iwl_trans_pci_interrupts(struct iwl_trans *trans, bool enable)
{
	(void)trans;
	(void)enable;
}

struct iwl_trans_dump_data *
iwl_trans_pcie_dump_data(struct iwl_trans *trans, u32 dump_mask,
			 const struct iwl_dump_sanitize_ops *sanitize_ops,
			 void *sanitize_ctx)
{
	(void)trans;
	(void)dump_mask;
	(void)sanitize_ops;
	(void)sanitize_ctx;
	return NULL;
}

/* ===========================================================================
 * The radio
 * ======================================================================== */

static struct ieee80211_hw *g_hw;

static bool fw_hears(u16 freq)
{
	int ch = ieee80211_frequency_to_channel(freq);

	if (g_fw.scanning)
		return true;
	for (int k = 0; k < FW_N_LINK; k++) {
		struct fw_link *l = &g_fw.link[k];

		if (l->used && l->active && l->phy_id < FW_N_PHY &&
		    g_fw.phy[l->phy_id].used && g_fw.phy[l->phy_id].channel == (u32)ch)
			return true;
	}
	return false;
}

/* A frame from the air: heard only on a channel the device listens on;
 * decrypted only with a key it has for the transmitter. */
static int mvm_rx(void *ctx, const unsigned char *frame, int len,
		  const struct ieee80211_rx_status *st)
{
	const struct ieee80211_hdr *h = (const void *)frame;
	struct ieee80211_rx_status s = *st;
	bool key = false;
	sk_buff_t *skb;
	int sta = -1;

	(void)ctx;
	if (g2_rx(frame, len, st))
		return 1;
	spin_lock_bh(&g_fw.lock);
	if (!fw_hears(st->freq)) {
		spin_unlock_bh(&g_fw.lock);
		return 1;
	}
	if (!(st->flag & RX_FLAG_DECRYPTED)) {
		spin_unlock_bh(&g_fw.lock);
		return 0;
	}
	for (int i = 0; i < FW_N_STA; i++)
		if (g_fw.sta[i].used && len >= 24 &&
		    ether_addr_equal(g_fw.sta[i].addr, h->addr2))
			sta = i;
	for (int k = 0; k < FW_N_KEY; k++)
		if (sta >= 0 && g_fw.key[k].used && (g_fw.key[k].sta_mask & BIT(sta)))
			key = true;
	spin_unlock_bh(&g_fw.lock);
	if (key)
		return 0;
	/* no key: the frame comes up as it was on the air, undecrypted */
	s.flag &= ~(RX_FLAG_DECRYPTED | RX_FLAG_IV_STRIPPED |
		    RX_FLAG_MIC_STRIPPED | RX_FLAG_PN_VALIDATED);
	skb = dev_alloc_skb((unsigned int)len + 64);
	T_ASSERT(skb);
	skb_put_data(skb, frame, (unsigned int)len);
	memcpy(IEEE80211_SKB_RXCB(skb), &s, sizeof(s));
	local_bh_disable();
	ieee80211_rx_napi(g_hw, NULL, skb, NULL);
	local_bh_enable();
	return 1;
}

static void mvm_pump(void *ctx)
{
	(void)ctx;
	spin_lock_bh(&g_fw.lock);
	g2_run();
	spin_unlock_bh(&g_fw.lock);
	fw_deliver_pending(true);
}

static void mvm_scan_done(void *ctx)
{
	(void)ctx;
	spin_lock_bh(&g_fw.lock);
	fw_scan_done();
	spin_unlock_bh(&g_fw.lock);
	fw_deliver_pending(true);
}

static void dump_log(int from);

static int mvm_fw_errors(void *ctx)
{
	static bool dumped;

	(void)ctx;
	if (g_fw.asserts && !dumped) {
		dumped = true;
		kprintf("  firmware commands up to the assertion:\n");
		dump_log(g_fw.nlog > 80 ? g_fw.nlog - 80 : 0);
	}
	return g_fw.asserts;
}

/* ===========================================================================
 * The device
 * ======================================================================== */

static net_device_t *g_ndev;
static bool g_skip;
static struct cs_dev g_cs;
static enum cs_addba g_mode = CS_ADDBA_ACCEPT;
static const struct cs_ap *g_cs_ap; /* the AP of the running connection */
static void mvm_connected(void *ctx);

static void t_bringup(void)
{
	const struct iwl_mac_cfg *mac;
	const struct iwl_dev_info *di;
	struct iwl_trans_info info = { .hw_rev = g_card->hw_rev,
				       .hw_rf_id = g_card->rf_id };
	struct iwl_trans_pcie *tp;
	const char *fwdir = iwlh_getenv("IWL_FW_DIR");
	char path[512];
	const char *name = g_card->fw;
	unsigned char *fw;
	size_t len;
	struct iwl_mvm *mvm;
	int spins = 0;

	g_trace = iwlh_getenv("IWLT_TRACE") != NULL;
	ksnprintf(path, sizeof(path), "%s/%s", fwdir ? fwdir : ".", name);
	fw = iwlh_read_file(path, &len);
	if (!fw) {
		kprintf("  %s not available: the mvm tests are skipped\n", name);
		g_skip = true;
		return;
	}
	wl_host_fw_set(name, fw, len);
	iwlh_free(fw);

	mac = iwlt_pci_mac_cfg(g_card->device, g_card->subdevice);
	T_ASSERT(mac);
	di = iwlt_dev_info(mac, g_card->device, g_card->subdevice, g_card->rf_id);
	T_ASSERT(di && di->cfg);
	g_trans = iwl_trans_alloc(sizeof(struct iwl_trans_pcie), &g_dev, mac);
	T_ASSERT(g_trans);
	g_trans->cfg = di->cfg;
	info.hw_rev_step = info.hw_rev & 0xF;
	info.name = di->name;
	info.num_rxqs = 1;
	info.max_skb_frags = 1;
	iwl_trans_set_info(g_trans, &info);
	/* as the probe does */
	iwl_dbg_tlv_init(g_trans);
	tp = IWL_TRANS_GET_PCIE_TRANS(g_trans);
	/* the TX command pool as the transport sizes it for this family:
	 * the command, its header and the largest 802.11 header */
	tp->dev_cmd_pool = kmem_cache_create("iwlt_dev_cmd",
					     sizeof(struct iwl_tx_cmd_v9) +
						     sizeof(struct iwl_cmd_header) + 36,
					     64, 0, NULL);
	T_ASSERT(tp->dev_cmd_pool);
	T_EQ(wl_init_iwl_drv_init(), 0);
	T_ASSERT(!IS_ERR_OR_NULL(iwl_drv_start(g_trans)));
	while (!g_trans->op_mode && spins++ < 20000) {
		firmware_flush_async();
		h_usleep(500);
	}
	T_ASSERT(g_trans->op_mode);
	T_EQ(g_released, 0);
	mvm = IWL_OP_MODE_GET_MVM(g_trans->op_mode);
	g_hw = mvm->hw;
	T_ASSERT(iwl_mvm_has_mld_api(mvm->fw));
	kprintf("  %s: MLD API -> link commands (MAC_CONFIG/LINK_CONFIG/STA_CONFIG)\n",
		name);
	T_EQ(g_fw.asserts, 0);
	{
		struct wireless_dev *wdev;

		list_for_each_entry(wdev, &g_hw->wiphy->wdev_list, list)
			if (wdev->netdev)
				g_ndev = wdev->netdev;
	}
	T_ASSERT(g_ndev);
	g_cs.name = g_card->name;
	g_cs.hw = g_hw;
	g_cs.ndev = g_ndev;
	g_cs.pump = mvm_pump;
	g_cs.scan_done = mvm_scan_done;
	g_cs.rx = mvm_rx;
	g_cs.fw_errors = mvm_fw_errors;
	g_cs.netif_count = netif_count;
	g_cs.connected = mvm_connected;
	cs_attach(&g_cs);
	T_EQ(g_fw.asserts, 0);
	T_ASSERT(g_fw.init_done);
}

/* ===========================================================================
 * The connections
 * ======================================================================== */

static const char *rec_name(const struct cmd_rec *r)
{
	static const char *const n[] = {
		"?", "MAC_CONFIG", "LINK_CONFIG", "PHY_CONTEXT", "STA_CONFIG",
		"STA_REMOVE", "AUX_STA", "SESSION_PROTECTION", "SEC_KEY",
		"SCAN_REQ_UMAC", "other",
	};

	return r->kind < ARRAY_SIZE(n) ? n[r->kind] : "?";
}

static const char *act_name(u32 a)
{
	return a == FW_CTXT_ACTION_ADD ? "ADD" :
	       a == FW_CTXT_ACTION_MODIFY ? "MODIFY" :
	       a == FW_CTXT_ACTION_REMOVE ? "REMOVE" : "?";
}

static void dump_log(int from)
{
	for (int i = from; i < g_fw.nlog; i++) {
		const struct cmd_rec *r = &g_fw.log[i];

		if (r->kind == R_OTHER)
			continue;
		kprintf("    %3d %-18s %-6s id %u mask 0x%x val %u\n", i,
			rec_name(r), act_name(r->action), r->obj, r->mask,
			r->val);
	}
}

struct step {
	u8 kind;
	u32 action;
	u32 mask_set; /* bits that must be set in mask */
	int val; /* -1: any */
	const char *what;
};

static void expect_order(int from, const struct step *s, int n)
{
	int i = from;

	for (int k = 0; k < n; k++) {
		bool found = false;

		for (; i < g_fw.nlog; i++) {
			const struct cmd_rec *r = &g_fw.log[i];

			if (r->kind != s[k].kind)
				continue;
			if (s[k].action != ~0u && r->action != s[k].action)
				continue;
			if ((r->mask & s[k].mask_set) != s[k].mask_set)
				continue;
			if (s[k].val >= 0 && r->val != (u32)s[k].val)
				continue;
			found = true;
			i++;
			break;
		}
		if (!found) {
			kprintf("  missing step %d (%s) in the command stream:\n",
				k, s[k].what);
			dump_log(from);
			T_ASSERT(found);
		}
	}
}

static int count_kind(int from, u8 kind, u32 action)
{
	int n = 0;

	for (int i = from; i < g_fw.nlog; i++)
		if (g_fw.log[i].kind == kind &&
		    (action == ~0u || g_fw.log[i].action == action))
			n++;
	return n;
}

static void connection(struct cs_ap *ap)
{
	/* the order the driver produces for the original SoftMAC stack
	 * (net80211's calls: add_chanctx, change_chanctx(MIN_DEF),
	 * assign_vif_chanctx, link_info_changed(TXPOWER),
	 * change_chanctx(RX_CHAINS), link_info_changed(BSSID, BASIC_RATES,
	 * BEACON_INT), sta_state NOTEXIST->NONE, mgd_prepare_tx; at the
	 * association conf_tx, sta_state AUTH->ASSOC, vif_cfg_changed(ASSOC),
	 * link_info_changed(QOS, ...)): the PHY context, the link given its
	 * PHY and activated, the BSS configuration on the MAC, the AP's
	 * station, the session protection of the authentication (it lasts
	 * through the association); at the association the link with all
	 * of its parameters, the station's association, the MAC associated,
	 * the link's EDCA parameters; then the keys */
	static const struct step conn[] = {
		{ R_PHY, FW_CTXT_ACTION_ADD, 0, -1, "PHY context added" },
		{ R_LINK, FW_CTXT_ACTION_MODIFY, 0, 0, "link given its PHY" },
		{ R_LINK, FW_CTXT_ACTION_MODIFY, LINK_CONTEXT_MODIFY_ACTIVE |
		  LINK_CONTEXT_MODIFY_RATES_INFO, 1, "link activated" },
		{ R_MAC, FW_CTXT_ACTION_MODIFY, 0, 0, "BSSID/rates/beacon interval" },
		{ R_STA, FW_CTXT_ACTION_ADD, 0, 0, "AP station" },
		{ R_PROT, FW_CTXT_ACTION_ADD, 0, -1, "session protection" },
		{ R_LINK, FW_CTXT_ACTION_MODIFY, LINK_CONTEXT_MODIFY_QOS_PARAMS |
		  LINK_CONTEXT_MODIFY_RATES_INFO | LINK_CONTEXT_MODIFY_PROTECT_FLAGS |
		  LINK_CONTEXT_MODIFY_BEACON_TIMING, 1, "link parameters (station associated)" },
		{ R_STA, FW_CTXT_ACTION_MODIFY, 0, 0xc001 & 0x7ff, "AP station associated" },
		{ R_MAC, FW_CTXT_ACTION_MODIFY, 0, 1, "MAC associated" },
		{ R_LINK, FW_CTXT_ACTION_MODIFY, LINK_CONTEXT_MODIFY_QOS_PARAMS,
		  1, "link EDCA parameters (BSS_CHANGED_QOS)" },
		{ R_KEY, FW_CTXT_ACTION_ADD, 0, -1, "pairwise key" },
		{ R_KEY, FW_CTXT_ACTION_ADD, 0, -1, "group key" },
	};
	static const struct step disc[] = {
		{ R_MAC, FW_CTXT_ACTION_MODIFY, 0, 0, "MAC disassociated" },
		{ R_STA_RM, ~0u, 0, -1, "AP station removed" },
		{ R_LINK, FW_CTXT_ACTION_MODIFY, LINK_CONTEXT_MODIFY_ACTIVE, 0,
		  "link deactivated" },
		{ R_LINK, FW_CTXT_ACTION_REMOVE, 0, -1, "link removed" },
		{ R_PHY, FW_CTXT_ACTION_REMOVE, 0, -1, "PHY context removed" },
	};

	const struct iwl_link_config_cmd *l = &g_fw.assoc_link;
	int from, mid;

	if (g_skip)
		return;
	from = g_fw.nlog;
	g_fw.assoc_seen = false;
	g_cs_ap = ap;
	cs_connection(ap);
	T_EQ(g_fw.asserts, 0);
	mid = from;
	for (int i = from; i < g_fw.nlog; i++)
		if (g_fw.log[i].kind == R_MAC && g_fw.log[i].action ==
		    FW_CTXT_ACTION_MODIFY && !g_fw.log[i].val && i > from + 3)
			mid = i;
	kprintf("  AX201: firmware commands of the connection to %s:\n", ap->ssid);
	dump_log(from);
	expect_order(from, conn, (int)ARRAY_SIZE(conn));
	if (ap->five_ghz) {
		/* the context added at 20 MHz and widened to the link's
		 * 80 MHz before the binding; the HE parameters of the link
		 * once associated */
		static const struct step he[] = {
			{ R_PHY, FW_CTXT_ACTION_ADD, 0, 36, "PHY context added (20 MHz)" },
			{ R_PHY, FW_CTXT_ACTION_MODIFY, IWL_PHY_CHANNEL_MODE80, 36,
			  "PHY context widened to 80 MHz" },
			{ R_LINK, FW_CTXT_ACTION_MODIFY, 0, 0, "link given its PHY" },
			{ R_MAC, FW_CTXT_ACTION_MODIFY, 0, 1, "MAC associated" },
			{ R_LINK, FW_CTXT_ACTION_MODIFY, LINK_CONTEXT_MODIFY_HE_PARAMS,
			  1, "link HE parameters" },
		};

		expect_order(from, he, (int)ARRAY_SIZE(he));
	} else {
		static const struct step ht[] = {
			{ R_PHY, FW_CTXT_ACTION_ADD, 0, 1, "PHY context (channel 1)" },
		};

		expect_order(from, ht, (int)ARRAY_SIZE(ht));
	}
	T_EQ(count_kind(from, R_PHY, FW_CTXT_ACTION_ADD), 1);
	/* the associated link: the AP's beacon interval, DTIM period
	 * (DTIM interval in TU), EDCA parameters and ACK rates */
	T_ASSERT(g_fw.assoc_seen);
	T_EQ(le32_to_cpu(l->bi), 100);
	/* (DTIM period 2 when a beacon was heard before the association,
	 * 1 until the first beacon otherwise: the BSS's probe response has
	 * no TIM) */
	T_ASSERT(le32_to_cpu(l->dtim_interval) == 200 ||
		 le32_to_cpu(l->dtim_interval) == 100);
	/* (the device's AC order: BK, BE, VI, VO) */
	T_EQ(le16_to_cpu(l->ac[3].cw_min), 3);
	T_EQ(le16_to_cpu(l->ac[3].cw_max), 7);
	T_EQ(l->ac[3].aifsn, 2);
	T_EQ(le16_to_cpu(l->ac[1].cw_min), 15);
	T_EQ(le16_to_cpu(l->ac[1].cw_max), 1023);
	T_EQ(l->ac[1].aifsn, 3);
	if (ap->five_ghz)
		T_EQ(le32_to_cpu(l->ofdm_rates), 0x15);
	expect_order(mid, disc, (int)ARRAY_SIZE(disc));
	for (int k = 0; k < FW_N_KEY; k++)
		T_ASSERT(!g_fw.key[k].used);
	kprintf("  AX201: firmware commands of the connection to %s in order\n",
		ap->ssid);
}

/* Connected: the firmware runs the block ack session of TID 0 (it sent
 * the ADDBA request with the first protected data; the device sets
 * TX_AMPDU_SETUP_IN_HW): with the AP accepting, a burst of 64 frames
 * goes out as A-MPDUs within the agreement, completed by BA_NOTIF, the
 * lost frames sent again, the one never received given up with a
 * BlockAckReq; declined or unanswered, the frames go one by one. */

static struct ieee80211_vif *g_vif_of_hw(void)
{
	struct ieee80211_vif *vif = NULL;

	for (u32 i = 0; i < FW_N_MAC && !vif; i++)
		vif = fw_vif(i);
	T_ASSERT(vif);
	return vif;
}

/* A frame of the AP as the driver hands it to the stack. */
static sk_buff_t *ap_skb(const void *frame, int len, u32 flags)
{
	sk_buff_t *skb = dev_alloc_skb((unsigned int)len + 64);
	struct ieee80211_rx_status *st;

	T_ASSERT(skb);
	skb_put_data(skb, frame, (unsigned int)len);
	st = IEEE80211_SKB_RXCB(skb);
	memset(st, 0, sizeof(*st));
	st->freq = g_cs_ap->freq;
	st->band = g_cs_ap->five_ghz ? NL80211_BAND_5GHZ : NL80211_BAND_2GHZ;
	st->signal = -40;
	st->flag = flags;
	return skb;
}

/* The AP opens a block ack session towards the station, and one of its
 * frames waits in the driver's reorder buffer for the one before it:
 * the connection ends like that. */
static bool g_rx_ba;
static int g_rx_ba_netif; /* frames the network layer had by then */

static void rx_ba_open(void)
{
	static const u8 host[ETH_ALEN] = { 0x02, 0x00, 0x00, 0x00, 0x77, 0x01 };
	struct iwl_mvm_baid_data *bd = NULL;
	struct iwl_mvm_reorder_buffer *rb;
	struct ieee80211_hdr *h;
	u8 f[160];
	u64 t0;
	int n = 24;

	memset(f, 0, sizeof(f));
	h = (void *)f;
	h->frame_control = cpu_to_le16(IEEE80211_FTYPE_MGMT |
				       IEEE80211_STYPE_ACTION);
	memcpy(h->addr1, cs_sta_addr(), ETH_ALEN);
	memcpy(h->addr2, g_cs_ap->addr, ETH_ALEN);
	memcpy(h->addr3, g_cs_ap->addr, ETH_ALEN);
	h->seq_ctrl = cpu_to_le16(3000 << 4);
	f[n] = WLAN_CATEGORY_BACK;
	f[n + 1] = WLAN_ACTION_ADDBA_REQ;
	f[n + 2] = 9; /* token */
	put_unaligned_le16(1 << 1 | 5 << 2 | 64 << 6, f + n + 3); /* TID 5 */
	put_unaligned_le16(0, f + n + 5);
	put_unaligned_le16(200 << 4, f + n + 7);
	local_bh_disable();
	ieee80211_rx_napi(g_hw, NULL, ap_skb(f, n + 9, 0), NULL);
	local_bh_enable();
	/* On the real clock: the stack's worker may wait for its turn on a
	 * busy machine while the simulated one runs ahead. */
	t0 = hrtimer_now_ns();
	while (!bd && hrtimer_now_ns() - t0 < 10000000000ull) {
		cs_run_ms(5);
		for (int k = 0; k < FW_N_BAID && !bd; k++)
			if (g_fw.baid[k].used)
				bd = rcu_access_pointer(fw_mvm()->baid_map[k]);
	}
	t0 = hrtimer_now_ns() - t0;
	kprintf("  AX201: block ack session of the AP opened after %llu ms\n",
		(unsigned long long)(t0 / 1000000));
	T_ASSERT(bd);
	T_EQ(bd->tid, 5);
	T_EQ(bd->buf_size, 64);

	memset(f, 0, sizeof(f));
	h->frame_control = cpu_to_le16(IEEE80211_FTYPE_DATA |
				       IEEE80211_STYPE_QOS_DATA |
				       IEEE80211_FCTL_FROMDS |
				       IEEE80211_FCTL_PROTECTED);
	memcpy(h->addr1, cs_sta_addr(), ETH_ALEN);
	memcpy(h->addr2, g_cs_ap->addr, ETH_ALEN);
	memcpy(h->addr3, host, ETH_ALEN);
	h->seq_ctrl = cpu_to_le16(201 << 4); /* (200 never came) */
	f[n] = 5;
	n += 2;
	f[n] = f[n + 1] = 0xaa;
	f[n + 2] = 0x03;
	f[n + 6] = 0x08;
	n += 8;
	f[n] = 0x45;
	put_unaligned_be16(64, f + n + 2);
	f[n + 8] = 64;
	f[n + 9] = 17;
	n += 64;
	cs_run_ms(20);
	g_rx_ba_netif = netif_count();
	rb = &bd->reorder_buf[0];
	spin_lock_bh(&rb->lock);
	T_EQ(rb->head_sn, 200);
	__skb_queue_tail(&bd->entries[201 % bd->buf_size].frames,
			 ap_skb(f, n, RX_FLAG_DECRYPTED | RX_FLAG_IV_STRIPPED |
				RX_FLAG_MIC_STRIPPED | RX_FLAG_PN_VALIDATED));
	rb->num_stored++;
	spin_unlock_bh(&rb->lock);
}

static void mvm_connected(void *ctx)
{
	int a0 = g2.aggrs, f0 = g2.frames, b0 = g2.bas, s0 = g2.singles;
	int rx0 = cs_ba(0)->ampdu_rx, sta = -1, t;
	u64 t0;

	(void)ctx;
	/* (the firmware runs the sessions: the stack starts none) */
	T_ASSERT(ieee80211_hw_check(g_hw, TX_AMPDU_SETUP_IN_HW));
	for (int i = 0; i < FW_N_STA; i++)
		if (g_fw.sta[i].used && g_fw.sta[i].type == STATION_TYPE_PEER)
			sta = i;
	T_ASSERT(sta >= 0);
	if (g_mode == CS_ADDBA_SILENT)
		for (t = 0; t < 2000 && g2.s[sta][0].state == G2S_PENDING; t += 5)
			cs_run_ms(5);
	if (g2.s[sta][0].state != (g_mode == CS_ADDBA_ACCEPT ? G2S_ON : G2S_REFUSED)) {
		kprintf("  session of station %d TID 0: state %u, requested at tick %llu, now %llu, ADDBA %d (%d accepted, %d refused, %d timed out)\n",
			sta, g2.s[sta][0].state, (unsigned long long)g2.s[sta][0].t_req,
			(unsigned long long)timer_ticks(),
			g2.addba, g2.addba_ok, g2.addba_refused, g2.addba_timeout);
		for (int q = 0; q < G2_NQ; q++)
			if (g2.q[q].used)
				kprintf("  queue %d: stations 0x%x TID %u\n", q,
					g2.q[q].sta_mask, g2.q[q].tid);
	}
	T_EQ(g2.s[sta][0].state, g_mode == CS_ADDBA_ACCEPT ? G2S_ON : G2S_REFUSED);
	cs_send_ip(64);
	t0 = hrtimer_now_ns();
	while (hrtimer_now_ns() - t0 < 2000000000ull) {
		bool busy = g2.perm_set;

		for (int q = 0; q < G2_NQ; q++)
			if (g2.q[q].used && g2.q[q].trd != g2.q[q].wr)
				busy = true;
		if (!busy)
			break;
		cs_run_ms(5);
	}
	for (int q = 0; q < G2_NQ; q++)
		T_ASSERT(!g2.q[q].used || g2.q[q].trd == g2.q[q].wr);
	T_ASSERT(!g2.perm_set);
	T_EQ(g_fw.asserts, 0);
	T_EQ(cs_ba_errors(), 0);
	if (g_mode != CS_ADDBA_ACCEPT) {
		T_EQ(g2.aggrs, a0);
		T_ASSERT(g2.singles - s0 >= 64);
		kprintf("  AX201: ADDBA %s: 64 frames one by one\n",
			g_mode == CS_ADDBA_DECLINE ? "declined" : "unanswered");
		return;
	}
	T_ASSERT(cs_ba(0)->active);
	T_ASSERT(g2.aggrs > a0 && g2.bas > b0);
	/* every frame of the burst in an A-MPDU on its first try */
	T_ASSERT(g2.frames - f0 >= 64);
	T_ASSERT(cs_ba(0)->ampdu_rx - rx0 == g2.frames - f0);
	kprintf("  AX201: A-MPDU: %d aggregates, %d subframes, %d BA notifications (totals: %d lost, %d retried, %d given up, %d BARs)\n",
		g2.aggrs - a0, g2.frames - f0, g2.bas - b0, g2.lost, g2.retried,
		g2.failed, g2.bars);
	if (g_rx_ba)
		rx_ba_open();
	if (g2.pass_up) {
		/* the AP's answer went up too: the stack has no session of
		 * its own and sent nothing; the AP's DELBA ends the
		 * firmware's session, the stack answers nothing and keeps
		 * the TID's queue running */
		struct sta_info *si;
		int d0 = cs_delba_rx();

		rcu_read_lock();
		si = sta_info_get(vif_to_sdata(g_vif_of_hw()), g_cs_ap->addr);
		rcu_read_unlock();
		T_ASSERT(si);
		T_ASSERT(!rcu_access_pointer(si->ampdu_mlme.tid_tx[0]));
		g2_ap_delba(g_cs_ap, 0, g_hw, mvm_rx);
		cs_run_ms(20);
		T_EQ(g2.s[sta][0].state, G2S_REFUSED);
		T_ASSERT(!rcu_access_pointer(si->ampdu_mlme.tid_tx[0]));
		T_ASSERT(!test_bit(IEEE80211_TXQ_STOP,
				   &to_txq_info(si->sta.txq[0])->flags));
		T_EQ(cs_delba_rx(), d0);
		T_EQ(g_fw.asserts, 0);
	}
}

static void t_scan(void)
{
	int s0 = g_fw.scans;

	if (g_skip)
		return;
	T_EQ(cs_scan(), 0);
	T_EQ(g_fw.asserts, 0);
	/* one scan for every band */
	T_EQ(g_fw.scans - s0, 1);
}

/* Every channel, as wpa_supplicant scans: with one name, with none and a
 * name, and passively; a card with 6 GHz gets that band in a second
 * command. */
static void t_scan_all(void)
{
	bool has6 = g_skip ? false :
		g_hw->wiphy->bands[NL80211_BAND_6GHZ] != NULL;
	static const struct {
		int n_ssids;
		u32 flags;
	} v[] = {
		{ 1, NL80211_SCAN_FLAG_COLOCATED_6GHZ },
		{ 2, NL80211_SCAN_FLAG_COLOCATED_6GHZ },
		{ 0, NL80211_SCAN_FLAG_COLOCATED_6GHZ },
		{ 1, 0 },
	};

	if (g_skip)
		return;
	T_EQ(has6, g_card->n_channels > 51);
	for (unsigned int i = 0; i < ARRAY_SIZE(v); i++) {
		int s0 = g_fw.scans;

		T_EQ(cs_scan_all(v[i].n_ssids, v[i].flags), 0);
		T_EQ(g_fw.asserts, 0);
		T_EQ(g_fw.scans - s0, has6 ? 2 : 1);
		if (has6)
			T_ASSERT(g_fw.scan_6ghz);
		if (i == 0)
			kprintf("  scan command version %d, %d channels in the last\n",
				g_fw.scan_ver, g_fw.scan_channels);
	}
}

static void t_connect_24(void)
{
	int r0 = g2.retried, f0 = g2.failed, b0 = g2.bars;

	g2.perm_armed = true;
	connection(&cs_ap24);
	g2.perm_armed = false;
	if (g_skip)
		return;
	T_ASSERT(g2.retried > r0);
	T_EQ(g2.failed, f0 + 1);
	T_EQ(g2.bars, b0 + 1);
}

/* A firmware that passes the AP's ADDBA response and DELBA up to the
 * host: the session still runs in the firmware, the stack keeps out. */
static void t_connect_passup(void)
{
	int d0 = cs_delba_rx(), a0 = g2.aggrs;

	if (g_skip)
		return;
	g2.pass_up = true;
	connection(&cs_ap24);
	g2.pass_up = false;
	T_ASSERT(g2.aggrs > a0);
	/* (no DELBA from the station: the firmware's sessions end with
	 * the station, the stack had none) */
	T_EQ(cs_delba_rx(), d0);
}

/* the AP declines the firmware's ADDBA request, then leaves it
 * unanswered */
static void t_connect_noba(void)
{
	static const enum cs_addba modes[] = { CS_ADDBA_DECLINE, CS_ADDBA_SILENT };

	if (g_skip)
		return;
	for (unsigned int i = 0; i < ARRAY_SIZE(modes); i++) {
		int r0 = g2.addba_refused, t0 = g2.addba_timeout;

		g_mode = modes[i];
		cs_set_addba(modes[i]);
		g_cs_ap = &cs_ap24;
		cs_connection(&cs_ap24);
		T_EQ(g_fw.asserts, 0);
		if (modes[i] == CS_ADDBA_DECLINE)
			T_EQ(g2.addba_refused, r0 + 1);
		else
			T_EQ(g2.addba_timeout, t0 + 1);
	}
	g_mode = CS_ADDBA_ACCEPT;
	cs_set_addba(CS_ADDBA_ACCEPT);
}

/* The connection ends while the AP's block ack session is open: the
 * driver closes it before the station is gone (any WARN of the driver
 * fails the test) and the frame it held reaches the network layer. */
static void t_connect_rx_ba(void)
{
	struct cs_ap *aps[] = { &cs_ap24, &cs_ap5 };

	if (g_skip)
		return;
	for (unsigned int i = 0; i < ARRAY_SIZE(aps); i++) {
		g_rx_ba = true;
		connection(aps[i]);
		g_rx_ba = false;
		for (int k = 0; k < FW_N_BAID; k++)
			T_ASSERT(!g_fw.baid[k].used);
		T_EQ(netif_count(), g_rx_ba_netif + 1);
		kprintf("  AX201: block ack session of the AP ended with the connection, the held frame arrived\n");
	}
}

static void t_connect_5(void)
{
	connection(&cs_ap5);
}

/* WPA3-Personal (SAE, MFP) */
static void t_connect_sae(void)
{
	if (g_skip)
		return;
	int from = g_fw.nlog;

	T_ASSERT(cs_can_sae());
	cs_connection_sae(&cs_ap5);
	T_EQ(g_fw.asserts, 0);
	/* the integrity group key went to the firmware too (MFP in the
	 * device): pairwise, group and integrity group keys */
	T_EQ(count_kind(from, R_KEY, FW_CTXT_ACTION_ADD), 3);
}

static void t_reconnect(void)
{
	if (g_skip)
		return;
	connection(&cs_ap5);
	connection(&cs_ap24);
}

/* The firmware's checks themselves: what makes it assert. */
static struct fw_mac g_save_mac[FW_N_MAC];
static struct fw_link g_save_link[FW_N_LINK];
static struct fw_phy g_save_phy[FW_N_PHY];
static struct fw_sta g_save_sta[FW_N_STA];

static void t_fw_checks(void)
{
	struct iwl_link_config_cmd c = {};
	int a, nlog = g_fw.nlog;

	/* the driver's contexts aside: a MAC and link of no interface */
	memcpy(g_save_mac, g_fw.mac, sizeof(g_save_mac));
	memcpy(g_save_link, g_fw.link, sizeof(g_save_link));
	memcpy(g_save_phy, g_fw.phy, sizeof(g_save_phy));
	memcpy(g_save_sta, g_fw.sta, sizeof(g_save_sta));
	memset(g_fw.mac, 0, sizeof(g_fw.mac));
	memset(g_fw.link, 0, sizeof(g_fw.link));
	memset(g_fw.phy, 0, sizeof(g_fw.phy));
	memset(g_fw.sta, 0, sizeof(g_fw.sta));
	g_fw.asserts = 0;
	g_fw.mac[3].used = true;
	g_fw.phy[0].used = true;
	c.action = cpu_to_le32(FW_CTXT_ACTION_ADD);
	c.link_id = cpu_to_le32(0);
	c.mac_id = cpu_to_le32(3);
	c.phy_id = cpu_to_le32(FW_CTXT_INVALID);
	fw_link_cmd(&c, sizeof(c));
	T_EQ(g_fw.asserts, 0);
	/* bound without EDCA parameters: assert */
	c.action = cpu_to_le32(FW_CTXT_ACTION_MODIFY);
	c.phy_id = cpu_to_le32(0);
	c.ofdm_rates = cpu_to_le32(0x15);
	c.bi = cpu_to_le32(100);
	fw_link_cmd(&c, sizeof(c));
	T_EQ(g_fw.asserts, 1);
	/* with them: fine */
	for (a = 0; a < AC_NUM; a++) {
		c.ac[a].cw_min = cpu_to_le16(15);
		c.ac[a].cw_max = cpu_to_le16(1023);
		c.ac[a].aifsn = 2;
	}
	fw_link_cmd(&c, sizeof(c));
	T_EQ(g_fw.asserts, 1);
	/* no rates: assert */
	c.ofdm_rates = 0;
	fw_link_cmd(&c, sizeof(c));
	T_EQ(g_fw.asserts, 2);
	c.ofdm_rates = cpu_to_le32(0x15);
	/* a CW that is no power of two minus one: assert */
	c.ac[1].cw_min = cpu_to_le16(10);
	fw_link_cmd(&c, sizeof(c));
	T_EQ(g_fw.asserts, 3);
	c.ac[1].cw_min = cpu_to_le16(15);
	/* activated on a link whose PHY went: assert */
	g_fw.link[0].phy_id = FW_CTXT_INVALID;
	c.phy_id = cpu_to_le32(FW_CTXT_INVALID);
	c.modify_mask = cpu_to_le32(LINK_CONTEXT_MODIFY_ACTIVE);
	c.active = cpu_to_le32(1);
	fw_link_cmd(&c, sizeof(c));
	T_EQ(g_fw.asserts, 4);
	/* activated with it: fine; the PHY may not go while bound */
	c.phy_id = cpu_to_le32(0);
	fw_link_cmd(&c, sizeof(c));
	T_EQ(g_fw.asserts, 4);
	T_ASSERT(g_fw.link[0].active);
	{
		struct iwl_phy_context_cmd p = {};

		p.id_and_color = cpu_to_le32(0);
		p.action = cpu_to_le32(FW_CTXT_ACTION_REMOVE);
		g_fw.asserts = 0;
		/* (the parser needs the driver for the channel layout;
		 * removal reads no channel) */
		if (fw_mvm()) {
			fw_phy_cmd(&p, sizeof(p));
			T_EQ(g_fw.asserts, 1);
		}
	}
	/* an active link is not removed */
	g_fw.asserts = 0;
	c.action = cpu_to_le32(FW_CTXT_ACTION_REMOVE);
	fw_link_cmd(&c, sizeof(c));
	T_EQ(g_fw.asserts, 1);
	/* the driver's contexts back */
	memcpy(g_fw.mac, g_save_mac, sizeof(g_save_mac));
	memcpy(g_fw.link, g_save_link, sizeof(g_save_link));
	memcpy(g_fw.phy, g_save_phy, sizeof(g_save_phy));
	memcpy(g_fw.sta, g_save_sta, sizeof(g_save_sta));
	g_fw.nlog = nlog;
	g_fw.asserts = 0;
	g_fw.assert_msg[0] = 0;
}

int main(int argc, char **argv);
int main(int argc, char **argv)
{
	g_argc = argc;
	g_argv = argv;
	kshim_init_main();
	h_set_sim_cpu(0);
	workqueue_init();
	T_EQ(wl_alloc_init(), 0);
	T_EQ(wl_sched_init(), 0);
	T_EQ(wl_rcu_init(), 0);
	skb_pool_init();
	genl_init();
	T_EQ(wl_init_cfg80211(), 0);
	T_EQ(wl_init_net80211(), 0);
	spin_lock_init(&g_fw.lock);
	for (int i = 1; i < argc; i++)
		for (unsigned int k = 0; k < ARRAY_SIZE(cards); k++)
			if (!strncmp(argv[i], "card=", 5) &&
			    !strcmp(argv[i] + 5, cards[k].arg))
				g_card = &cards[k];
	test_case("mvm_bringup", t_bringup);
	if (want("mvm_fw_checks"))
		test_case("mvm_fw_checks", t_fw_checks);
	if (want("mvm_scan"))
		test_case("mvm_scan", t_scan);
	if (want("mvm_scan_all"))
		test_case("mvm_scan_all", t_scan_all);
	if (want("mvm_connect_24"))
		test_case("mvm_connect_24", t_connect_24);
	if (want("mvm_connect_5"))
		test_case("mvm_connect_5", t_connect_5);
	if (want("mvm_connect_sae"))
		test_case("mvm_connect_sae", t_connect_sae);
	if (want("mvm_connect_noba"))
		test_case("mvm_connect_noba", t_connect_noba);
	if (want("mvm_connect_passup"))
		test_case("mvm_connect_passup", t_connect_passup);
	if (want("mvm_connect_rx_ba"))
		test_case("mvm_connect_rx_ba", t_connect_rx_ba);
	if (want("mvm_reconnect"))
		test_case("mvm_reconnect", t_reconnect);
	cs_detach();
	test_summary_and_exit();
	return 0;
}
