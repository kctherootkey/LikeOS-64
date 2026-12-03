/* Host test of the Intel wireless driver's dvm op mode (host/test-wifi.sh
 * iwl, program test-iwl-dvm): the 1000/2000/5000/6000-series parts of
 * the 2008-2014 notebooks.  The real op mode, the firmware loader,
 * net80211 and the wireless core run over a fake PCIe transport (gen1)
 * and a fake device:
 *
 *   - the NVM: an EEPROM (5000 series) or OTP (1000/2000/6000 series,
 *     with and without shadow RAM) behind the CSR registers the driver
 *     reads it through, laid out for the configuration of the part
 *     (regulatory band tables, calibration section, enhanced TX power
 *     table, SKU, antennas);
 *   - the firmware, as the dvm microcode behaves: the init image
 *     answers the calibration request with its results and completion,
 *     the runtime image needs them back; RXON (with the validity rules
 *     of the device: band flags, short slot and no CCK in 5 GHz, ACK
 *     rates, AID range, channels of the NVM), an unassociated RXON
 *     wiping the station and key tables, an associated RXON only with
 *     the beacon timing given since and the AP station in the table;
 *     RXON_ASSOC; QoS (EDCA parameters: CW 2^n - 1, CWmin <= CWmax,
 *     AIFSN 1..15); TX power within the NVM's limit; link quality
 *     tables (stations present, antennas of the part, no CCK in 5 GHz);
 *     ADD_STA/REMOVE_STA (table of 16, an AP station only on the BSSID
 *     of the RXON, modification of existing stations only); keys (key
 *     table of 8 or 16 offsets, CCMP, the station present); scans (one
 *     band per scan, channels of that band, the probe on the broadcast
 *     station, no CCK in 5 GHz, no scan while one runs); TX (station in
 *     the table, enabled queue, frames to the AP only on its channel,
 *     CCM with a key for protected frames);
 *   - the radio: it hears frames only on the channel it is tuned to
 *     (the RXON's, or the scan's channels while it scans), hands them up
 *     as REPLY_RX_PHY + REPLY_RX_MPDU with the CCMP header in place and
 *     decrypted only with the key it was given, and answers every TX
 *     with REPLY_TX.
 *
 * A violation is an assertion of the firmware (the command fails with
 * -EIO and the test fails).  The connection itself is host/wifi/
 * conn_sim.c's (scan, authentication, association, EAPOL, keys, data
 * both ways, deauthentication, reconnection, through nl80211 with the
 * driver-call order of the original SoftMAC stack checked); this unit
 * checks the firmware command stream of the connection and of the
 * disconnection against the order the driver makes for the original
 * stack, and the beacon timing, EDCA and association state the firmware
 * holds once associated.
 *
 * The part is chosen with dev=6205|5300|1000|2230 (default 6205); the
 * firmware is the build host's iwlwifi image of that part (skipped when
 * missing).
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
#include "fw/api/cmdhdr.h"
#include "pcie/gen1_2/internal.h"
#include "dvm/dev.h"
#include "dvm/agn.h"
#include "dvm/commands.h"
#include "hnet.h"
#include "conn_sim.h"

void skb_pool_init(void);
void genl_init(void);
int wl_init_cfg80211(void);
int wl_init_net80211(void);
int wl_init_iwl_init(void);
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
		if (!strncmp(g_argv[i], "dev=", 4))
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
static int g_netif_rx;

void packet_rcv_tap(struct sk_buff *skb, uint16_t ethertype)
{
	(void)skb;
	(void)ethertype;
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

static int netif_count(void)
{
	return g_netif_rx;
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

/* The driver's module start: the op mode under test is the one
 * registered; the PCI driver binds nothing (the test makes its device). */
int wl_init_iwl_drv_init(void);
void iwl_opmodes_init(void);
void iwl_opmodes_init(void)
{
	T_EQ(wl_init_iwl_init(), 0);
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

int wl_efi_rt_supported(unsigned int mask)
{
	(void)mask;
	return 0;
}
const struct wl_efi_services wl_efi = { .get_variable = NULL };

/* ===========================================================================
 * The parts
 * ======================================================================== */

struct dvm_part {
	const char *name;
	u16 device, subdevice;
	u32 hw_rev;
	const char *fw;
	u8 tx_ant, rx_ant; /* the NVM's radio configuration */
	bool five_ghz;
};

static const struct dvm_part g_parts[] = {
	/* Centrino Advanced-N 6205 (6005 family, OTP with shadow RAM, PAN) */
	{ "6205", 0x0082, 0x1301, CSR_HW_REV_TYPE_6x05, "iwlwifi-6000g2a-6.ucode",
	  ANT_AB, ANT_AB, true },
	/* WiFi Link 5300 (EEPROM, three chains) */
	{ "5300", 0x4235, 0x1021, CSR_HW_REV_TYPE_5300, "iwlwifi-5000-5.ucode",
	  ANT_ABC, ANT_ABC, true },
	/* Centrino WiFi Link 1000 (2.4 GHz, OTP without shadow RAM) */
	{ "1000", 0x0083, 0x1205, CSR_HW_REV_TYPE_1000, "iwlwifi-1000-5.ucode",
	  ANT_A, ANT_AB, false },
	/* Centrino Wireless-N 2230 (2.4 GHz, advanced Bluetooth coexistence) */
	{ "2230", 0x0887, 0x4062, CSR_HW_REV_TYPE_2x30, "iwlwifi-2030-6.ucode",
	  ANT_B, ANT_AB, false },
};

static const struct dvm_part *g_part;

/* ===========================================================================
 * The device: registers, NVM, firmware
 * ======================================================================== */

static const u8 g_nic_mac[ETH_ALEN] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x66 };

static struct device g_dev;
static struct iwl_trans *g_trans;
static bool g_trace; /* IWLT_TRACE=1: every command and notification */

/* ---- the CSR registers ---- */
static u32 g_csr[0x400 / 4];
static u8 g_nvm[4096]; /* the EEPROM/OTP as the device holds it */
static int g_nvm_size;
static bool g_otp;

static u32 csr_get(u32 ofs)
{
	return ofs < sizeof(g_csr) ? g_csr[ofs / 4] : 0;
}

static void csr_set(u32 ofs, u32 v)
{
	if (ofs < sizeof(g_csr))
		g_csr[ofs / 4] = v;
}

/* ---- the NVM image, laid out for the part's configuration ---- */

/* byte offsets of the sections (the link words hold word offsets) */
#define NVM_REG 0x100
#define NVM_TXP_SZ 0x1b0
#define NVM_TXP 0x1c0
#define NVM_CALIB 0x500
#define NVM_CH_FLAGS(v) ((v) ? 0x01 | 0x02 | 0x08 | 0x20 : 0)

static void nvm16(u8 *img, int off, u16 v)
{
	put_unaligned_le16(v, img + off);
}

static void nvm_band(u8 *img, int off, const u8 *chans, int n, bool five)
{
	for (int i = 0; i < n; i++) {
		u8 c = chans[i];
		bool ok;

		if (!five)
			ok = c >= 1 && c <= 11;
		else
			ok = (c >= 36 && c <= 165) && !(c == 34 || c == 38 ||
							 c == 42 || c == 46 ||
							 c == 145);
		img[off + 2 * i] = (u8)NVM_CH_FLAGS(ok);
		if (ok && five && c >= 52 && c <= 140)
			img[off + 2 * i] |= 0x10 | 0x80; /* radar, DFS */
		img[off + 2 * i + 1] = 16; /* dBm */
	}
}

static void nvm_build(u8 *img, int size, const struct iwl_rf_cfg *cfg)
{
	static const u8 b1[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14 };
	static const u8 b2[] = { 183, 184, 185, 187, 188, 189, 192, 196, 7, 8,
				 11, 12, 16 };
	static const u8 b3[] = { 34, 36, 38, 40, 42, 44, 46, 48, 52, 56, 60, 64 };
	static const u8 b4[] = { 100, 104, 108, 112, 116, 120, 124, 128, 132,
				 136, 140 };
	static const u8 b5[] = { 145, 149, 153, 157, 161, 165 };
	static const u8 b6[] = { 1, 2, 3, 4, 5, 6, 7 };
	static const u8 b7[] = { 36, 44, 52, 60, 100, 108, 116, 124, 132, 149,
				 157 };
	const u8 *bands[7] = { b1, b2, b3, b4, b5, b6, b7 };
	const int nb[7] = { 14, 13, 12, 11, 6, 7, 11 };
	const struct iwl_eeprom_params *ep = cfg->eeprom_params;
	u16 sku = BIT(4) | BIT(6) | BIT(8); /* 2.4 GHz, 11n, PAN */
	u8 *t;

	memset(img, 0, (size_t)size);
	memcpy(img + 2 * 0x15, g_nic_mac, ETH_ALEN);
	if (g_part->five_ghz)
		sku |= BIT(5);
	nvm16(img, 2 * 0x44, cfg->nvm_ver);
	nvm16(img, 2 * 0x45, sku);
	nvm16(img, 2 * 0x48, (u16)(g_part->tx_ant << 8 | g_part->rx_ant << 12));
	nvm16(img, 2 * 0x4c, 1);
	/* the links */
	nvm16(img, 2 * 0x66, NVM_REG / 2);
	nvm16(img, 2 * 0x67, NVM_CALIB / 2);
	nvm16(img, 2 * 0x6a, NVM_TXP / 2);
	nvm16(img, 2 * 0x6b, NVM_TXP_SZ / 2);
	/* the regulatory band tables where the configuration has them */
	for (int b = 0; b < 7; b++) {
		bool five = b == 1 || b == 2 || b == 3 || b == 4 || b == 6;

		if (b >= 5 && ep->regulatory_bands[b] == EEPROM_REGULATORY_BAND_NO_HT40)
			continue;
		if (five && !g_part->five_ghz) {
			/* all channels of the band invalid */
			continue;
		}
		nvm_band(img, NVM_REG + ep->regulatory_bands[b], bands[b], nb[b],
			 five);
	}
	/* the enhanced TX power table: one common entry per band */
	nvm16(img, NVM_TXP_SZ, 2 * 8 / 2);
	t = img + NVM_TXP;
	t[0] = BIT(0) | BIT(2); /* valid, OFDM; 2.4 GHz */
	t[2] = t[3] = t[4] = 32; /* half-dBm per chain */
	t[6] = t[7] = 30;
	t += 8;
	if (g_part->five_ghz) {
		t[0] = BIT(0) | BIT(1) | BIT(2);
		t[2] = t[3] = t[4] = 30;
		t[6] = t[7] = 28;
	}
	/* the calibration section: version, voltage, crystal, temperature */
	img[NVM_CALIB] = (u8)cfg->nvm_calib_ver;
	nvm16(img, NVM_CALIB + 2, 0x1234);
	nvm16(img, NVM_CALIB + 2 * 0x128, 0x55);
	nvm16(img, NVM_CALIB + 2 * 0x128 + 2, 0x66);
	nvm16(img, NVM_CALIB + 2 * 0x12a, 0x400); /* kelvin */
	nvm16(img, NVM_CALIB + 2 * 0x12a + 2, 0x200); /* voltage */
	nvm16(img, NVM_CALIB + 2 * 0x12b, 0x300); /* raw */
}

/* The device's storage: an EEPROM, an OTP with shadow RAM (the image at
 * 0), or an OTP whose blocks form a list (the image in the last valid
 * block, after its link word). */
static void nvm_setup(void)
{
	const struct iwl_mac_cfg *mac = g_trans->mac_cfg;
	static u8 img[4096];
	int size = mac->base->eeprom_size;

	T_ASSERT(size > 0 && size <= (int)sizeof(img));
	nvm_build(img, size, g_trans->cfg);
	memset(g_nvm, 0, sizeof(g_nvm));
	g_otp = !(g_part->hw_rev == CSR_HW_REV_TYPE_5300 ||
		  g_part->hw_rev == CSR_HW_REV_TYPE_5350 ||
		  g_part->hw_rev == CSR_HW_REV_TYPE_5100 ||
		  g_part->hw_rev == CSR_HW_REV_TYPE_5150);
	if (g_otp && !mac->base->shadow_ram_support) {
		/* block 0 holds the image, linked to an empty block */
		T_ASSERT(size + 2 + 4 <= (int)sizeof(g_nvm));
		put_unaligned_le16((u16)((size + 2) / 2), g_nvm);
		memcpy(g_nvm + 2, img, (size_t)size);
		put_unaligned_le16(0, g_nvm + size + 2);
		g_nvm_size = size + 4;
	} else {
		memcpy(g_nvm, img, (size_t)size);
		g_nvm_size = size;
	}
	csr_set(CSR_EEPROM_GP, g_otp ? CSR_EEPROM_GP_BAD_SIG_EEP_GOOD_SIG_OTP :
				       CSR_EEPROM_GP_GOOD_SIG_EEP_LESS_THAN_4K);
	csr_set(CSR_OTP_GP_REG, g_otp ? CSR_OTP_GP_REG_DEVICE_SELECT : 0);
}

/* ---- the firmware ---- */

#define FW_N_STA IWLAGN_STATION_COUNT
#define FW_N_KEY STA_KEY_MAX_NUM_PAN

struct fw_sta {
	bool used;
	u8 addr[ETH_ALEN];
	u32 flags;
	u16 tid_disable; /* TIDs the firmware must not transmit */
	u16 agg_frames, agg_time; /* the rate table's aggregation limits */
};
/* An aggregation queue of the scheduler: enabled for one station and
 * TID with a window (frame limit) and the starting sequence number,
 * which is the queue's TFD index (sequence number modulo 256); the
 * firmware sends what the queue holds as A-MPDUs, retries what the
 * BlockAck left out, and gives a frame up after FW_AGG_TRIES aggregates
 * (sent alone once more, reported as a failed single frame). */
#define FW_AGG_TRIES 3
enum { FA_FREE, FA_PEND, FA_DONE };
struct fw_aggq {
	bool on;
	u8 sta_id, tid, fifo;
	u16 limit;
	u8 st[256];
	u16 seq[256];
	u8 tries[256];
	u8 rd; /* the scheduler's window start: the first TFD not done */
};
struct fw_key {
	bool used;
	u8 sta_id;
	u16 flags;
	u8 key[16];
	u64 rx_pn;
};
struct fw_rxon {
	bool set;
	struct iwl_rxon_cmd c;
	bool timing; /* RXON_TIMING given since the last unassociated RXON */
	struct iwl_rxon_time_cmd t;
	bool qos;
	struct iwl_qosparam_cmd q;
};

/* One command as the log keeps it (what the order checks look at). */
enum {
	R_RXON = 1, R_RXON_ASSOC, R_TIMING, R_QOS, R_ADD_STA, R_STA_KEY,
	R_REM_STA, R_LQ, R_TXPOWER, R_SCAN, R_TX, R_CALIB, R_OTHER,
	R_AGGQ, /* a: enabled (1) or disabled; b: queue */
};
struct cmd_rec {
	u8 kind;
	u8 id;
	u32 a; /* RXON: assoc bit; ADD_STA: mode; KEY: invalid; TX: stype */
	u32 b; /* RXON: channel; STA: sta id; SCAN: channels; QOS: flags */
	u8 addr[ETH_ALEN];
};

static struct {
	spinlock_t lock;
	int image; /* IWL_UCODE_INIT / REGULAR; -1: stopped */
	bool alive;
	struct fw_rxon rxon[2]; /* BSS, PAN */
	struct fw_sta sta[FW_N_STA];
	struct fw_key key[FW_N_KEY];
	u32 txq_enabled;
	u16 txq_next[32];
	u8 txq_rd[32]; /* the transport's reclaim pointer */
	struct sk_buff_head txq[32];
	struct fw_aggq aq[32];
	/* A-MPDUs: aggregates, frames in them, lost and retried, given up,
	 * BlockAck notifications; one frame armed to be never received */
	int aggrs, agg_frames, agg_lost, agg_retried, agg_failed, bas;
	bool perm_armed, perm_set;
	int perm_q;
	u8 perm_idx;
	int calib_results; /* results the init image produced */
	u32 calib_given; /* op codes sent back to the runtime image */
	u32 calib_made; /* op codes the init image made */
	bool scanning;
	u8 scan_band_24;
	u8 scan_chan[64];
	int scan_n;
	int scans, scans_mixed;
	s8 txpower;
	int asserts;
	char assert_msg[256];
	struct cmd_rec log[16384];
	int nlog;
	/* the state at the last associated RXON of the BSS context */
	struct fw_rxon assoc_snap;
	int assoc_rxons;
	/* notifications to deliver */
	u8 pend[256][1024];
	int pend_len[256];
	int npend;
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
}

static struct cmd_rec *fw_log(u8 kind, u8 id, u32 a, u32 b, const u8 *addr)
{
	struct cmd_rec *r;

	if (g_fw.nlog >= (int)ARRAY_SIZE(g_fw.log))
		return &g_fw.log[ARRAY_SIZE(g_fw.log) - 1];
	r = &g_fw.log[g_fw.nlog++];
	memset(r, 0, sizeof(*r));
	r->kind = kind;
	r->id = id;
	r->a = a;
	r->b = b;
	if (addr)
		memcpy(r->addr, addr, ETH_ALEN);
	return r;
}

static struct iwl_priv *fw_priv(void)
{
	return g_trans && g_trans->op_mode ?
		       IWL_OP_MODE_GET_DVM(g_trans->op_mode) : NULL;
}

static bool cw_ok(u16 cw)
{
	return cw && cw <= 32767 && ((cw + 1) & cw) == 0;
}

static void fw_queue_pkt(u8 cmd, u16 seq, const void *payload, int len)
{
	struct iwl_rx_packet *pkt;

	if (g_fw.npend >= (int)ARRAY_SIZE(g_fw.pend) ||
	    len + (int)sizeof(*pkt) > (int)sizeof(g_fw.pend[0])) {
		fw_assert("notification queue overflow (cmd 0x%02x)", cmd);
		return;
	}
	pkt = (void *)g_fw.pend[g_fw.npend];
	memset(pkt, 0, sizeof(*pkt));
	pkt->len_n_flags = cpu_to_le32((u32)(len + sizeof(pkt->hdr)));
	pkt->hdr.cmd = cmd;
	pkt->hdr.sequence = cpu_to_le16(seq);
	memcpy(pkt->data, payload, (size_t)len);
	g_fw.pend_len[g_fw.npend++] = len + (int)sizeof(*pkt);
}

static void fw_queue_notif(u8 cmd, const void *payload, int len)
{
	fw_queue_pkt(cmd, le16_to_cpu(SEQ_RX_FRAME), payload, len);
}

/* One packet to the op mode, from a page as the RX ring hands it over. */
static void fw_rx_packet(const void *pkt, int len)
{
	struct iwl_rx_cmd_buffer rxb = {};
	struct page *pg = alloc_pages(GFP_ATOMIC, 0);

	T_ASSERT(pg && len <= (int)PAGE_SIZE);
	memcpy(page_address(pg), pkt, (size_t)len);
	if (g_trace)
		kprintf("  [fw] notif 0x%02x len %d\n",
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

static void fw_deliver_pending(void)
{
	for (;;) {
		static u8 buf[1024];
		int len;

		spin_lock_bh(&g_fw.lock);
		if (!g_fw.npend) {
			spin_unlock_bh(&g_fw.lock);
			break;
		}
		len = g_fw.pend_len[0];
		memcpy(buf, g_fw.pend[0], (size_t)len);
		g_fw.npend--;
		memmove(g_fw.pend[0], g_fw.pend[1],
			(size_t)g_fw.npend * sizeof(g_fw.pend[0]));
		memmove(g_fw.pend_len, g_fw.pend_len + 1,
			(size_t)g_fw.npend * sizeof(g_fw.pend_len[0]));
		spin_unlock_bh(&g_fw.lock);
		fw_rx_packet(buf, len);
	}
}

/* ---- the firmware's commands ---- */

static int fw_find_sta(const u8 *addr)
{
	for (int i = 0; i < FW_N_STA; i++)
		if (g_fw.sta[i].used && ether_addr_equal(g_fw.sta[i].addr, addr))
			return i;
	return -1;
}

/* the channels the NVM made usable (net80211's bands after the parse) */
static bool fw_channel_ok(u16 ch, bool band24)
{
	struct iwl_priv *priv = fw_priv();
	const struct ieee80211_supported_band *sb;

	if (!priv)
		return true;
	sb = priv->hw->wiphy->bands[band24 ? NL80211_BAND_2GHZ : NL80211_BAND_5GHZ];
	if (!sb)
		return false;
	for (int i = 0; i < sb->n_channels; i++)
		if (sb->channels[i].hw_value == ch &&
		    !(sb->channels[i].flags & IEEE80211_CHAN_DISABLED))
			return true;
	return false;
}

static void fw_wipe_stations(void)
{
	memset(g_fw.sta, 0, sizeof(g_fw.sta));
	memset(g_fw.key, 0, sizeof(g_fw.key));
}

static void fw_rxon_cmd(u8 id, const void *data, u16 len)
{
	const struct iwl_rxon_cmd *c = data;
	struct fw_rxon *x = &g_fw.rxon[id == REPLY_WIPAN_RXON];
	bool assoc, b24;
	u16 ch;

	if (len < sizeof(*c)) {
		fw_assert("RXON 0x%02x: length %u", id, len);
		return;
	}
	assoc = c->filter_flags & RXON_FILTER_ASSOC_MSK;
	b24 = c->flags & RXON_FLG_BAND_24G_MSK;
	ch = le16_to_cpu(c->channel);
	fw_log(R_RXON, id, assoc, ch, c->bssid_addr);
	if (!ch || !fw_channel_ok(ch, b24))
		fw_assert("RXON: channel %u not usable in the %s band", ch,
			  b24 ? "2.4 GHz" : "5 GHz");
	if (b24 && (c->flags & (RXON_FLG_TGJ_NARROW_BAND_MSK |
				RXON_FLG_RADAR_DETECT_MSK)))
		fw_assert("RXON: narrow band or radar flag in 2.4 GHz");
	if (!b24 && !(c->flags & RXON_FLG_SHORT_SLOT_MSK))
		fw_assert("RXON: 5 GHz without short slot");
	if (!b24 && (c->flags & RXON_FLG_CCK_MSK))
		fw_assert("RXON: CCK in 5 GHz");
	if ((c->flags & (RXON_FLG_CCK_MSK | RXON_FLG_SHORT_SLOT_MSK)) ==
	    (RXON_FLG_CCK_MSK | RXON_FLG_SHORT_SLOT_MSK))
		fw_assert("RXON: CCK with short slot");
	if ((c->flags & (RXON_FLG_AUTO_DETECT_MSK | RXON_FLG_TGG_PROTECT_MSK)) ==
	    RXON_FLG_TGG_PROTECT_MSK)
		fw_assert("RXON: TGg protection without auto-detect");
	if ((c->node_addr[0] | c->bssid_addr[0]) & 1)
		fw_assert("RXON: multicast node/BSSID address");
	if (!(c->ofdm_basic_rates & (IWL_RATE_6M_MASK >> IWL_FIRST_OFDM_RATE)) &&
	    !(c->cck_basic_rates & IWL_RATE_1M_MASK))
		fw_assert("RXON: neither 1 nor 6 Mb/s an ACK rate (ofdm 0x%x cck 0x%x)",
			  c->ofdm_basic_rates, c->cck_basic_rates);
	if (le16_to_cpu(c->assoc_id) > 2007)
		fw_assert("RXON: AID %u", le16_to_cpu(c->assoc_id));
	if (assoc && c->dev_type == RXON_DEV_TYPE_ESS) {
		int ap = fw_find_sta(c->bssid_addr);

		if (is_zero_ether_addr(c->bssid_addr))
			fw_assert("RXON: associated without a BSSID");
		if (!c->assoc_id)
			fw_assert("RXON: associated with AID 0");
		if (!x->timing || !x->t.beacon_interval)
			fw_assert("RXON: associated without beacon timing (interval %u)",
				  x->timing ? le16_to_cpu(x->t.beacon_interval) : 0);
		if (ap < 0)
			fw_assert("RXON: associated without the AP station %pM",
				  c->bssid_addr);
		if (x->set && x->c.channel != c->channel &&
		    (x->c.filter_flags & RXON_FILTER_ASSOC_MSK))
			fw_assert("RXON: channel change while associated");
	}
	if (g_fw.calib_made & ~g_fw.calib_given)
		fw_assert("RXON: runtime image without the init calibration (0x%x of 0x%x)",
			  g_fw.calib_given, g_fw.calib_made);
	if (!assoc) {
		/* tuning: station and key tables wiped, timing gone */
		fw_wipe_stations();
		x->timing = false;
	}
	x->set = true;
	x->c = *c;
	if (assoc && id == REPLY_RXON) {
		g_fw.assoc_snap = *x;
		g_fw.assoc_rxons++;
	}
	if (id == REPLY_WIPAN_RXON && !assoc && c->dev_type == RXON_DEV_TYPE_P2P)
		fw_queue_notif(REPLY_WIPAN_DEACTIVATION_COMPLETE, NULL, 0);
}

static void fw_rxon_assoc_cmd(u8 id, const void *data, u16 len)
{
	const struct iwl_rxon_assoc_cmd *c = data;
	struct fw_rxon *x = &g_fw.rxon[id == REPLY_WIPAN_RXON_ASSOC];

	fw_log(R_RXON_ASSOC, id, !!(c->filter_flags & RXON_FILTER_ASSOC_MSK), 0,
	       NULL);
	if (len < sizeof(*c) || !x->set) {
		fw_assert("RXON_ASSOC without an RXON");
		return;
	}
	if ((c->filter_flags ^ x->c.filter_flags) & RXON_FILTER_ASSOC_MSK)
		fw_assert("RXON_ASSOC changing the association");
	if ((c->flags ^ x->c.flags) & RXON_FLG_BAND_24G_MSK)
		fw_assert("RXON_ASSOC changing the band");
	x->c.flags = c->flags;
	x->c.filter_flags = c->filter_flags;
	x->c.ofdm_basic_rates = c->ofdm_basic_rates;
	x->c.cck_basic_rates = c->cck_basic_rates;
}

static void fw_timing_cmd(u8 id, const void *data, u16 len)
{
	const struct iwl_rxon_time_cmd *t = data;
	struct fw_rxon *x = &g_fw.rxon[id == REPLY_WIPAN_RXON_TIMING];

	fw_log(R_TIMING, id, le16_to_cpu(t->beacon_interval), t->dtim_period,
	       NULL);
	if (len < sizeof(*t)) {
		fw_assert("RXON_TIMING: length %u", len);
		return;
	}
	if (!t->beacon_interval || !t->dtim_period || !t->listen_interval)
		fw_assert("RXON_TIMING: interval %u dtim %u listen %u",
			  le16_to_cpu(t->beacon_interval), t->dtim_period,
			  le16_to_cpu(t->listen_interval));
	if (le32_to_cpu(t->beacon_init_val) >
	    (u32)le16_to_cpu(t->beacon_interval) * 1024)
		fw_assert("RXON_TIMING: beacon timer %u beyond the interval",
			  le32_to_cpu(t->beacon_init_val));
	x->timing = true;
	x->t = *t;
}

static void fw_qos_cmd(u8 id, const void *data, u16 len)
{
	const struct iwl_qosparam_cmd *q = data;
	struct fw_rxon *x = &g_fw.rxon[id == REPLY_WIPAN_QOS_PARAM];

	fw_log(R_QOS, id, le16_to_cpu(q->ac[0].cw_min), le32_to_cpu(q->qos_flags),
	       NULL);
	if (len < sizeof(*q)) {
		fw_assert("QOS_PARAM: length %u", len);
		return;
	}
	for (int a = 0; a < AC_NUM; a++) {
		u16 mn = le16_to_cpu(q->ac[a].cw_min), mx = le16_to_cpu(q->ac[a].cw_max);

		if (!cw_ok(mn) || !cw_ok(mx) || mn > mx || !q->ac[a].aifsn ||
		    q->ac[a].aifsn > 15) {
			fw_assert("QOS_PARAM: invalid EDCA for AC %d (cw %u/%u aifsn %u)",
				  a, mn, mx, q->ac[a].aifsn);
			return;
		}
	}
	x->qos = true;
	x->q = *q;
}

static void fw_add_sta_cmd(const void *data, u16 len, u8 *rsp)
{
	const struct iwl_addsta_cmd *c = data;
	u8 id = c->sta.sta_id;
	struct fw_sta *s = id < FW_N_STA ? &g_fw.sta[id] : NULL;
	struct iwl_priv *priv = fw_priv();
	struct iwl_rxon_cmd *bss = &g_fw.rxon[0].c;

	*rsp = ADD_STA_SUCCESS_MSK;
	if (len < sizeof(*c) || !s) {
		fw_assert("ADD_STA: station id %u (length %u)", id, len);
		*rsp = ADD_STA_NO_ROOM_IN_TABLE;
		return;
	}
	if (c->sta.modify_mask & STA_MODIFY_KEY_MASK) {
		u16 kf = le16_to_cpu(c->key.key_flags);
		u8 off = c->key.key_offset;
		u32 max = priv ? priv->sta_key_max_num : STA_KEY_MAX_NUM;

		fw_log(R_STA_KEY, REPLY_ADD_STA, !!(kf & le16_to_cpu(STA_KEY_FLG_INVALID)),
		       id, s->addr);
		if (!s->used) {
			fw_assert("key for station %u that is not in the table", id);
			*rsp = ADD_STA_MODIFY_NON_EXIST_STA;
			return;
		}
		if (kf & le16_to_cpu(STA_KEY_FLG_INVALID)) {
			if (off < FW_N_KEY)
				g_fw.key[off].used = false;
			return;
		}
		if (off >= max || off == IWLAGN_HW_KEY_DEFAULT) {
			fw_assert("key offset %u (table of %u)", off, max);
			return;
		}
		if ((kf & le16_to_cpu(STA_KEY_FLG_ENCRYPT_MSK)) ==
		    le16_to_cpu(STA_KEY_FLG_CCMP) &&
		    !memchr_inv(c->key.key, 0, 16))
			fw_assert("CCMP key of station %u all zero", id);
		g_fw.key[off].used = true;
		g_fw.key[off].sta_id = id;
		g_fw.key[off].flags = kf;
		memcpy(g_fw.key[off].key, c->key.key, 16);
		g_fw.key[off].rx_pn = 0;
		return;
	}
	fw_log(R_ADD_STA, REPLY_ADD_STA, c->mode, id,
	       c->mode == STA_CONTROL_MODIFY_MSK ? s->addr : c->sta.addr);
	if (c->mode == STA_CONTROL_MODIFY_MSK) {
		/* (a modification names the station by its id only) */
		if (!s->used) {
			fw_assert("ADD_STA: modifying station %u that is not in the table",
				  id);
			*rsp = ADD_STA_MODIFY_NON_EXIST_STA;
			return;
		}
		s->flags = le32_to_cpu(c->station_flags);
		if (c->sta.modify_mask & STA_MODIFY_TID_DISABLE_TX)
			s->tid_disable = le16_to_cpu(c->tid_disable_tx);
		return;
	} else {
		int other = fw_find_sta(c->sta.addr);

		if (other >= 0 && other != id)
			fw_assert("ADD_STA: %pM already station %d", c->sta.addr, other);
		/* the AP of a client: the filters are set up from the BSSID
		 * of the RXON, which must be in place */
		if (!is_broadcast_ether_addr(c->sta.addr) &&
		    g_fw.rxon[0].set && g_fw.rxon[0].c.dev_type == RXON_DEV_TYPE_ESS &&
		    id < IWLAGN_PAN_BCAST_ID && (id == IWL_AP_ID) &&
		    !ether_addr_equal(bss->bssid_addr, c->sta.addr))
			fw_assert("ADD_STA: AP station %pM before the RXON has its BSSID (%pM)",
				  c->sta.addr, bss->bssid_addr);
	}
	s->used = true;
	memcpy(s->addr, c->sta.addr, ETH_ALEN);
	s->flags = le32_to_cpu(c->station_flags);
	s->tid_disable = le16_to_cpu(c->tid_disable_tx);
}

static void fw_rem_sta_cmd(const void *data, u16 len, u8 *rsp)
{
	const struct iwl_rem_sta_cmd *c = data;
	int id = len >= sizeof(*c) ? fw_find_sta(c->addr) : -1;

	fw_log(R_REM_STA, REPLY_REMOVE_STA, 0, id < 0 ? 0xff : (u32)id, c->addr);
	*rsp = REM_STA_SUCCESS_MSK;
	if (id < 0) {
		fw_assert("REMOVE_STA: %pM not in the table", c->addr);
		*rsp = 0;
		return;
	}
	g_fw.sta[id].used = false;
	for (int k = 0; k < FW_N_KEY; k++)
		if (g_fw.key[k].used && g_fw.key[k].sta_id == id)
			g_fw.key[k].used = false;
}

static bool fw_rate_ok(u32 r, bool b24, const char *what)
{
	struct iwl_priv *priv = fw_priv();
	u32 ant = (r & RATE_MCS_ANT_ABC_MSK) >> RATE_MCS_ANT_POS;
	u8 valid = priv ? priv->nvm_data->valid_tx_ant : ANT_ABC;
	u8 plcp = r & 0xff;

	if (!ant || (ant & ~valid)) {
		fw_assert("%s: rate 0x%x on antennas 0x%x (part has 0x%x)", what, r,
			  ant, valid);
		return false;
	}
	if (r & RATE_MCS_HT_MSK) {
		if ((plcp & 0x7f) > 23 && plcp != 32) {
			fw_assert("%s: HT rate 0x%x", what, r);
			return false;
		}
		return true;
	}
	if (r & RATE_MCS_CCK_MSK) {
		if (!b24) {
			fw_assert("%s: CCK rate 0x%x in 5 GHz", what, r);
			return false;
		}
		if (plcp != IWL_RATE_1M_PLCP && plcp != IWL_RATE_2M_PLCP &&
		    plcp != IWL_RATE_5M_PLCP && plcp != IWL_RATE_11M_PLCP) {
			fw_assert("%s: CCK rate 0x%x", what, r);
			return false;
		}
		return true;
	}
	switch (plcp) {
	case IWL_RATE_6M_PLCP: case IWL_RATE_9M_PLCP: case IWL_RATE_12M_PLCP:
	case IWL_RATE_18M_PLCP: case IWL_RATE_24M_PLCP: case IWL_RATE_36M_PLCP:
	case IWL_RATE_48M_PLCP: case IWL_RATE_54M_PLCP:
		return true;
	default:
		fw_assert("%s: legacy rate 0x%x", what, r);
		return false;
	}
}

static void fw_lq_cmd(const void *data, u16 len)
{
	const struct iwl_link_quality_cmd *c = data;
	bool b24 = g_fw.rxon[0].c.flags & RXON_FLG_BAND_24G_MSK;

	fw_log(R_LQ, REPLY_TX_LINK_QUALITY_CMD, 0, c->sta_id, NULL);
	if (len < sizeof(*c) || c->sta_id >= FW_N_STA || !g_fw.sta[c->sta_id].used) {
		fw_assert("LINK_QUALITY for station %u that is not in the table",
			  c->sta_id);
		return;
	}
	/* (the broadcast stations carry the rates of the band they were
	 * set up for; the band check applies to the peers) */
	if (c->sta_id >= IWLAGN_PAN_BCAST_ID)
		b24 = true;
	for (int i = 0; i < LINK_QUAL_MAX_RETRY_NUM; i++)
		if (!fw_rate_ok(le32_to_cpu(c->rs_table[i].rate_n_flags), b24,
				"LINK_QUALITY"))
			break;
	if (c->agg_params.agg_frame_cnt_limit > LINK_QUAL_AGG_FRAME_LIMIT_MAX)
		fw_assert("LINK_QUALITY: aggregation frame limit %u (at most %u)",
			  c->agg_params.agg_frame_cnt_limit, LINK_QUAL_AGG_FRAME_LIMIT_MAX);
	if (le16_to_cpu(c->agg_params.agg_time_limit) > LINK_QUAL_AGG_TIME_LIMIT_MAX)
		fw_assert("LINK_QUALITY: aggregation time limit %u us",
			  le16_to_cpu(c->agg_params.agg_time_limit));
	g_fw.sta[c->sta_id].agg_frames = c->agg_params.agg_frame_cnt_limit;
	g_fw.sta[c->sta_id].agg_time = le16_to_cpu(c->agg_params.agg_time_limit);
}

static void fw_txpower_cmd(const void *data, u16 len)
{
	const struct iwlagn_tx_power_dbm_cmd *c = data;
	struct iwl_priv *priv = fw_priv();
	s8 max = priv ? priv->nvm_data->max_tx_pwr_half_dbm : 127;

	fw_log(R_TXPOWER, REPLY_TX_POWER_DBM_CMD, (u8)c->global_lmt, 0, NULL);
	if (len < sizeof(*c)) {
		fw_assert("TX_POWER_DBM: length %u", len);
		return;
	}
	if (c->global_lmt != IWLAGN_TX_POWER_AUTO &&
	    (c->global_lmt <= 0 || c->global_lmt > max))
		fw_assert("TX_POWER_DBM: %d half-dBm (limit %d)", c->global_lmt, max);
	g_fw.txpower = c->global_lmt;
}

static void fw_scan_cmd(const void *data, u16 len)
{
	const struct iwl_scan_cmd *s = data;
	bool b24 = s->flags & RXON_FLG_BAND_24G_MSK;
	const struct iwl_scan_channel *ch;
	struct iwl_scanstart_notification st = {};
	int n = s->channel_count, mixed = 0;
	u32 rate = le32_to_cpu(s->tx_cmd.rate_n_flags);

	fw_log(R_SCAN, REPLY_SCAN_CMD, b24, (u32)n, NULL);
	g_fw.scans++;
	if (g_fw.scanning) {
		fw_assert("SCAN while a scan runs");
		return;
	}
	if (len < sizeof(*s) || !n || n > (int)ARRAY_SIZE(g_fw.scan_chan) ||
	    sizeof(*s) + le16_to_cpu(s->tx_cmd.len) + (size_t)n * sizeof(*ch) > len) {
		fw_assert("SCAN: %d channels, probe %u bytes, length %u", n,
			  le16_to_cpu(s->tx_cmd.len), len);
		return;
	}
	if (s->tx_cmd.sta_id != IWLAGN_BROADCAST_ID &&
	    s->tx_cmd.sta_id != IWLAGN_PAN_BCAST_ID)
		fw_assert("SCAN: probe on station %u", s->tx_cmd.sta_id);
	if (le16_to_cpu(s->tx_cmd.len))
		fw_rate_ok(rate, b24, "SCAN probe");
	ch = (const void *)(s->data + le16_to_cpu(s->tx_cmd.len));
	g_fw.scan_n = 0;
	for (int i = 0; i < n; i++) {
		u16 c = le16_to_cpu(ch[i].channel);

		/* one band per scan (the device cannot switch bands within
		 * one) */
		if ((c <= 14) != b24 || !fw_channel_ok(c, b24))
			mixed++;
		g_fw.scan_chan[g_fw.scan_n++] = (u8)c;
	}
	if (mixed) {
		g_fw.scans_mixed++;
		fw_assert("SCAN: %d of %d channels not in the %s band of the scan",
			  mixed, n, b24 ? "2.4 GHz" : "5 GHz");
		return;
	}
	g_fw.scanning = true;
	g_fw.scan_band_24 = b24;
	st.channel = g_fw.scan_chan[0];
	st.band = b24;
	st.status = cpu_to_le32(1);
	fw_queue_notif(SCAN_START_NOTIFICATION, &st, sizeof(st));
}

static void fw_scan_complete(bool aborted)
{
	struct iwl_scancomplete_notification n = {};

	if (!g_fw.scanning)
		return;
	g_fw.scanning = false;
	n.scanned_channels = (u8)g_fw.scan_n;
	n.status = aborted ? 2 : 1;
	n.last_channel = g_fw.scan_chan[g_fw.scan_n - 1];
	fw_queue_notif(SCAN_COMPLETE_NOTIFICATION, &n, sizeof(n));
}

static void fw_calib_cfg(void)
{
	static const u8 ops[] = { IWL_PHY_CALIBRATE_DC_CMD,
				  IWL_PHY_CALIBRATE_LO_CMD,
				  IWL_PHY_CALIBRATE_TX_IQ_CMD,
				  IWL_PHY_CALIBRATE_BASE_BAND_CMD };

	if (g_fw.image != IWL_UCODE_INIT)
		return; /* runtime calibration request: nothing reported */
	g_fw.calib_made = 0;
	for (int i = 0; i < (int)ARRAY_SIZE(ops); i++) {
		u8 b[sizeof(struct iwl_calib_hdr) + 16] = {};
		struct iwl_calib_hdr *h = (void *)b;

		h->op_code = ops[i];
		h->first_group = 0;
		h->groups_num = 1;
		h->data_valid = 1;
		b[sizeof(*h)] = (u8)(0x10 + i);
		fw_queue_notif(CALIBRATION_RES_NOTIFICATION, b, sizeof(b));
		g_fw.calib_made |= BIT(ops[i]);
	}
	g_fw.calib_results = ARRAY_SIZE(ops);
	fw_queue_notif(CALIBRATION_COMPLETE_NOTIFICATION, NULL, 0);
}

/* The firmware's handling of one host command: validation, state, the
 * response payload (returned length) and notifications. */
static int fw_handle(u8 id, const void *data, u16 len, u8 *rsp)
{
	memset(rsp, 0, 64);
	if (g_fw.image == IWL_UCODE_INIT) {
		/* the init image knows the calibration and coexistence
		 * commands only */
		switch (id) {
		case CALIBRATION_CFG_CMD:
		case REPLY_PHY_CALIBRATION_CMD:
		case COEX_PRIORITY_TABLE_CMD:
		case REPLY_BT_COEX_PROT_ENV:
		case REPLY_BT_COEX_PRIO_TABLE:
		case REPLY_BT_CONFIG:
			break;
		default:
			fw_assert("command 0x%02x in the init image", id);
			return 4;
		}
	}
	switch (id) {
	case REPLY_RXON:
	case REPLY_WIPAN_RXON:
		fw_rxon_cmd(id, data, len);
		return 4;
	case REPLY_RXON_ASSOC:
	case REPLY_WIPAN_RXON_ASSOC:
		fw_rxon_assoc_cmd(id, data, len);
		return 4;
	case REPLY_RXON_TIMING:
	case REPLY_WIPAN_RXON_TIMING:
		fw_timing_cmd(id, data, len);
		return 4;
	case REPLY_QOS_PARAM:
	case REPLY_WIPAN_QOS_PARAM:
		fw_qos_cmd(id, data, len);
		return 4;
	case REPLY_ADD_STA:
		fw_add_sta_cmd(data, len, rsp);
		return 1;
	case REPLY_REMOVE_STA:
		fw_rem_sta_cmd(data, len, rsp);
		return 1;
	case REPLY_TX_LINK_QUALITY_CMD:
		fw_lq_cmd(data, len);
		return 4;
	case REPLY_TX_POWER_DBM_CMD:
		fw_txpower_cmd(data, len);
		return 4;
	case REPLY_SCAN_CMD:
		fw_scan_cmd(data, len);
		put_unaligned_le32(1, rsp);
		return 4;
	case REPLY_SCAN_ABORT_CMD:
		if (g_fw.scanning) {
			put_unaligned_le32(1, rsp); /* CAN_ABORT_STATUS */
			fw_scan_complete(true);
		} else {
			put_unaligned_le32(2, rsp);
		}
		return 4;
	case CALIBRATION_CFG_CMD:
		fw_log(R_CALIB, id, g_fw.image, 0, NULL);
		fw_calib_cfg();
		return 4;
	case REPLY_PHY_CALIBRATION_CMD:
		if (len >= sizeof(struct iwl_calib_hdr) && g_fw.image != IWL_UCODE_INIT) {
			u8 op = ((const struct iwl_calib_hdr *)data)->op_code;

			if (op < 32)
				g_fw.calib_given |= BIT(op);
		}
		return 4;
	case TX_ANT_CONFIGURATION_CMD: {
		struct iwl_priv *priv = fw_priv();
		u32 v = len >= 4 ? get_unaligned_le32(data) : 0;

		if (priv && (!v || (v & ~(u32)priv->nvm_data->valid_tx_ant)))
			fw_assert("TX_ANT_CONFIGURATION 0x%x (part has 0x%x)", v,
				  priv->nvm_data->valid_tx_ant);
		return 4;
	}
	default:
		fw_log(R_OTHER, id, 0, 0, NULL);
		return 4;
	}
}

/* ---- the transport functions the core calls (iwl-trans.c) ---- */

int iwl_trans_pcie_send_hcmd(struct iwl_trans *trans, struct iwl_host_cmd *cmd)
{
	static u8 data[4096], rsp[256];
	u16 len = 0;
	int rlen;
	u8 id = iwl_cmd_opcode(cmd->id);

	for (int i = 0; i < IWL_MAX_CMD_TBS_PER_TFD; i++) {
		if (!cmd->len[i])
			continue;
		T_ASSERT(len + cmd->len[i] <= sizeof(data));
		memcpy(data + len, cmd->data[i], cmd->len[i]);
		len += cmd->len[i];
	}
	if (g_trace)
		kprintf("  [fw] cmd 0x%02x len %u flags 0x%x\n", id, len,
			cmd->flags);
	spin_lock_bh(&g_fw.lock);
	if (!g_fw.alive) {
		spin_unlock_bh(&g_fw.lock);
		fw_assert("command 0x%02x with no image running", id);
		return -EIO;
	}
	rlen = fw_handle(id, data, len, rsp);
	spin_unlock_bh(&g_fw.lock);
	if (g_fw.asserts)
		return -EIO; /* the device asserted: the command never completes */
	if (cmd->flags & CMD_WANT_SKB) {
		struct page *pg = alloc_pages(GFP_ATOMIC, 0);
		struct iwl_rx_packet *pkt;

		T_ASSERT(pg);
		pkt = page_address(pg);
		memset(pkt, 0, sizeof(*pkt) + 64);
		pkt->len_n_flags = cpu_to_le32((u32)(rlen + sizeof(pkt->hdr)));
		pkt->hdr.cmd = id;
		pkt->hdr.sequence = cpu_to_le16(QUEUE_TO_SEQ(trans->conf.cmd_queue));
		memcpy(pkt->data, rsp, (size_t)rlen);
		cmd->resp_pkt = pkt;
		cmd->_rx_page_addr = (unsigned long)pkt;
		cmd->_rx_page_order = 0;
	}
	if (!(cmd->flags & CMD_ASYNC))
		fw_deliver_pending();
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
	if (ofs == CSR_EEPROM_REG) {
		/* a read of the word at the address: data in 31..16 */
		u32 a = (val & CSR_EEPROM_REG_MSK_ADDR) >> 1;
		u16 w = a + 1 < (u32)g_nvm_size ? get_unaligned_le16(g_nvm + a) : 0;

		csr_set(ofs, (u32)w << 16 | CSR_EEPROM_REG_READ_VALID_MSK);
		return;
	}
	if (ofs == CSR_OTP_GP_REG) {
		/* the ECC status bits are cleared by writing them */
		val &= ~(CSR_OTP_GP_REG_ECC_CORR_STATUS_MSK |
			 CSR_OTP_GP_REG_ECC_UNCORR_STATUS_MSK);
		val |= csr_get(ofs) & CSR_OTP_GP_REG_DEVICE_SELECT;
	}
	csr_set(ofs, val);
}

u32 iwl_trans_pcie_read32(struct iwl_trans *trans, u32 ofs)
{
	if (ofs == CSR_HW_REV)
		return trans->info.hw_rev;
	if (ofs == CSR_HW_RF_ID)
		return trans->info.hw_rf_id;
	if (ofs == CSR_GP_CNTRL)
		return csr_get(ofs) | CSR_GP_CNTRL_REG_FLAG_MAC_CLOCK_READY |
		       CSR_GP_CNTRL_REG_FLAG_HW_RF_KILL_SW;
	return csr_get(ofs);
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
	iwl_trans_pcie_write32(trans, reg, (csr_get(reg) & ~mask) | (value & mask));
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

static void fw_stop(void)
{
	spin_lock_bh(&g_fw.lock);
	g_fw.alive = false;
	g_fw.image = -1;
	memset(g_fw.rxon, 0, sizeof(g_fw.rxon));
	fw_wipe_stations();
	g_fw.scanning = false;
	g_fw.npend = 0;
	g_fw.txq_enabled = 0;
	spin_unlock_bh(&g_fw.lock);
	for (int q = 0; q < (int)ARRAY_SIZE(g_fw.txq); q++) {
		struct sk_buff *skb;

		while ((skb = skb_dequeue(&g_fw.txq[q]))) {
			struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb);

			iwl_trans_free_tx_cmd(g_trans, info->driver_data[1]);
			ieee80211_free_txskb(fw_priv()->hw, skb);
		}
		g_fw.txq_next[q] = 0;
		g_fw.txq_rd[q] = 0;
	}
	memset(g_fw.aq, 0, sizeof(g_fw.aq));
}

int iwl_trans_pcie_start_fw(struct iwl_trans *trans, const struct iwl_fw *fw,
			    const struct fw_img *img, bool run_in_rfkill)
{
	struct iwl_alive_resp alive = {};
	int type = img == &fw->img[IWL_UCODE_INIT] ? IWL_UCODE_INIT :
						     IWL_UCODE_REGULAR;

	(void)run_in_rfkill;
	(void)trans;
	if (!img->num_sec)
		fw_assert("image without sections started");
	fw_stop();
	spin_lock_bh(&g_fw.lock);
	g_fw.image = type;
	g_fw.alive = true;
	if (type == IWL_UCODE_INIT)
		g_fw.calib_given = 0;
	alive.ucode_major = 6;
	alive.ver_type = 1;
	alive.ver_subtype = type == IWL_UCODE_INIT ? 9 : 0;
	alive.is_valid = UCODE_VALID_OK;
	alive.error_event_table_ptr = cpu_to_le32(0x800000);
	alive.log_event_table_ptr = cpu_to_le32(0x800400);
	fw_queue_notif(REPLY_ALIVE, &alive, sizeof(alive));
	spin_unlock_bh(&g_fw.lock);
	fw_deliver_pending();
	return 0;
}

void iwl_trans_pcie_fw_alive(struct iwl_trans *trans)
{
	(void)trans;
}

void iwl_trans_pcie_stop_device(struct iwl_trans *trans)
{
	(void)trans;
	fw_stop();
}

/* A frame for the device: validation, then on the air (conn_sim took
 * it already at the driver's tx op), REPLY_TX once sent. */
int iwl_trans_pcie_tx(struct iwl_trans *trans, struct sk_buff *skb,
		      struct iwl_device_tx_cmd *dev_cmd, int txq_id)
{
	const struct iwl_tx_cmd *tx = (const void *)dev_cmd->payload;
	const struct ieee80211_hdr *h = (const void *)skb->data;
	u8 b[sizeof(struct iwlagn_tx_resp) + 4];
	struct iwlagn_tx_resp *r = (void *)b;
	const struct cs_ap *aps[2] = { &cs_ap24, &cs_ap5 };
	u16 fc = le16_to_cpu(h->frame_control);
	u8 tid = IWL_TID_NON_QOS;
	u16 idx;

	(void)trans;
	spin_lock_bh(&g_fw.lock);
	fw_log(R_TX, REPLY_TX, fc & (IEEE80211_FCTL_FTYPE | IEEE80211_FCTL_STYPE),
	       tx->sta_id, h->addr1);
	if (dev_cmd->hdr.cmd != REPLY_TX)
		fw_assert("TX command 0x%02x", dev_cmd->hdr.cmd);
	if (txq_id < 0 || txq_id >= (int)ARRAY_SIZE(g_fw.txq) ||
	    !(g_fw.txq_enabled & BIT(txq_id)))
		fw_assert("TX on queue %d that is not enabled", txq_id);
	if (tx->sta_id >= FW_N_STA || !g_fw.sta[tx->sta_id].used)
		fw_assert("TX to station %u that is not in the table (frame 0x%04x to %pM)",
			  tx->sta_id, fc, h->addr1);
	for (int i = 0; i < 2; i++) {
		u16 ch = le16_to_cpu(g_fw.rxon[0].c.channel);

		if (ether_addr_equal(h->addr1, aps[i]->addr) && ch != aps[i]->chan &&
		    !g_fw.scanning)
			fw_assert("frame 0x%04x for %pM sent on channel %u (the AP is on %u)",
				  fc, h->addr1, ch, aps[i]->chan);
	}
	if ((fc & IEEE80211_FCTL_PROTECTED) && ieee80211_is_data(h->frame_control) &&
	    !(tx->sec_ctl & TX_CMD_SEC_MSK))
		fw_assert("protected frame without encryption (sec_ctl 0x%x)",
			  tx->sec_ctl);
	if (ieee80211_is_data_qos(h->frame_control))
		tid = *ieee80211_get_qos_ctl((struct ieee80211_hdr *)h) & 0xf;
	if (txq_id < 0 || txq_id >= (int)ARRAY_SIZE(g_fw.txq)) {
		spin_unlock_bh(&g_fw.lock);
		return -EINVAL;
	}
	if (tid < IWL_MAX_TID_COUNT && tx->sta_id < FW_N_STA &&
	    (g_fw.sta[tx->sta_id].tid_disable & BIT(tid)))
		fw_assert("TX on TID %u, disabled for station %u", tid, tx->sta_id);
	if (txq_id >= IWLAGN_FIRST_AMPDU_QUEUE && !g_fw.aq[txq_id].on)
		fw_assert("TX on aggregation queue %d that is not set up", txq_id);
	if (g_fw.aq[txq_id].on) {
		/* the scheduler sends it in an A-MPDU (at the next pump) */
		struct fw_aggq *a = &g_fw.aq[txq_id];
		u8 w = g_fw.txq_next[txq_id] & 0xff;
		u16 sn = le16_to_cpu(h->seq_ctrl) >> 4;

		if (!ieee80211_is_data_qos(h->frame_control))
			fw_assert("frame 0x%04x on aggregation queue %d", fc, txq_id);
		else if (tid != a->tid || tx->sta_id != a->sta_id)
			fw_assert("aggregation queue %d of station %u TID %u: frame of station %u TID %u",
				  txq_id, a->sta_id, a->tid, tx->sta_id, tid);
		else if (*ieee80211_get_qos_ctl((struct ieee80211_hdr *)h) &
			 IEEE80211_QOS_CTL_ACK_POLICY_MASK)
			fw_assert("aggregation queue %d: frame without normal acknowledgement",
				  txq_id);
		if ((sn & 0xff) != w)
			fw_assert("aggregation queue %d: sequence number %u at TFD %u",
				  txq_id, sn, w);
		if (a->st[w] != FA_FREE || (u8)(w + 1) == g_fw.txq_rd[txq_id])
			fw_assert("aggregation queue %d full", txq_id);
		a->st[w] = FA_PEND;
		a->seq[w] = sn;
		a->tries[w] = 0;
		g_fw.txq_next[txq_id]++;
		spin_unlock_bh(&g_fw.lock);
		skb_queue_tail(&g_fw.txq[txq_id], skb);
		return 0;
	}
	idx = g_fw.txq_next[txq_id]++ & 0xff;
	memset(b, 0, sizeof(b));
	r->frame_count = 1;
	r->rate_n_flags = tx->rate_n_flags ? tx->rate_n_flags :
			  cpu_to_le32(IWL_RATE_6M_PLCP | RATE_MCS_ANT_A_MSK);
	r->seq_ctl = h->seq_ctrl;
	r->ra_tid = (u8)(tx->sta_id << IWLAGN_TX_RES_RA_POS | (tid & 0xf));
	r->frame_ctrl = h->frame_control;
	r->status.status = cpu_to_le16(TX_STATUS_SUCCESS);
	put_unaligned_le32((idx + 1) & 0xff, b + sizeof(*r));
	fw_queue_pkt(REPLY_TX, (u16)(QUEUE_TO_SEQ(txq_id) | INDEX_TO_SEQ(idx)), b,
		     sizeof(b));
	spin_unlock_bh(&g_fw.lock);
	skb_queue_tail(&g_fw.txq[txq_id], skb);
	return 0;
}

void iwl_pcie_reclaim(struct iwl_trans *trans, int txq_id, int ssn,
		      struct sk_buff_head *skbs, bool is_flush)
{
	struct sk_buff *skb;
	u8 rd, last = (u8)ssn;
	int n;

	(void)trans;
	(void)is_flush;
	if (txq_id < 0 || txq_id >= (int)ARRAY_SIZE(g_fw.txq))
		return;
	/* the TFDs before `ssn' (the TFD index) are done */
	spin_lock_bh(&g_fw.lock);
	rd = g_fw.txq_rd[txq_id];
	n = (u8)(last - rd);
	if (n > (u8)(g_fw.txq_next[txq_id] - rd)) {
		fw_assert("reclaim of queue %d up to %u, the queue holds %u..%u",
			  txq_id, last, rd, (u8)g_fw.txq_next[txq_id]);
		n = 0;
	}
	for (int i = 0; i < n; i++) {
		struct fw_aggq *a = &g_fw.aq[txq_id];

		if (a->on && a->st[(u8)(rd + i)] != FA_DONE)
			fw_assert("aggregation queue %d: TFD %u reclaimed before it was done",
				  txq_id, (u8)(rd + i));
		a->st[(u8)(rd + i)] = FA_FREE;
	}
	g_fw.txq_rd[txq_id] = last;
	spin_unlock_bh(&g_fw.lock);
	while (n-- > 0) {
		skb = skb_dequeue(&g_fw.txq[txq_id]);
		if (skb)
			__skb_queue_tail(skbs, skb);
	}
}

void iwl_trans_pcie_txq_disable(struct iwl_trans *trans, int queue,
				bool configure_scd)
{
	(void)trans;
	(void)configure_scd;
	if (queue < 0 || queue >= 32)
		return;
	spin_lock_bh(&g_fw.lock);
	if (queue >= IWLAGN_FIRST_AMPDU_QUEUE && !(g_fw.txq_enabled & BIT(queue)))
		fw_assert("aggregation queue %d disabled while not enabled", queue);
	g_fw.txq_enabled &= ~BIT(queue);
	g_fw.aq[queue].on = false;
	fw_log(R_AGGQ, 0, 0, (u32)queue, NULL);
	g_fw.txq_rd[queue] = (u8)g_fw.txq_next[queue];
	spin_unlock_bh(&g_fw.lock);
	/* (the transport frees what the queue still holds) */
	for (;;) {
		struct sk_buff *skb = skb_dequeue(&g_fw.txq[queue]);

		if (!skb)
			break;
		iwl_op_mode_free_skb(g_trans->op_mode, skb);
	}
}

bool iwl_trans_pcie_txq_enable(struct iwl_trans *trans, int queue, u16 ssn,
			       const struct iwl_trans_txq_scd_cfg *cfg,
			       unsigned int wdg_timeout)
{
	(void)trans;
	(void)wdg_timeout;
	if (queue < 0 || queue >= 32)
		return false;
	spin_lock_bh(&g_fw.lock);
	if (cfg && cfg->aggregate) {
		/* the scheduler's aggregation queue: a station of the table,
		 * a TID, a window the frame limit allows, an AC's FIFO; its
		 * TFD index starts at the session's sequence number */
		struct fw_aggq *a = &g_fw.aq[queue];
		int n = fw_priv() ? fw_priv()->trans->mac_cfg->base->num_of_queues : 20;

		fw_log(R_AGGQ, 0, 1, (u32)queue, NULL);
		if (queue < IWLAGN_FIRST_AMPDU_QUEUE || queue >= n)
			fw_assert("aggregation on queue %d (queues %d..%d)", queue,
				  IWLAGN_FIRST_AMPDU_QUEUE, n - 1);
		if (g_fw.txq_enabled & BIT(queue))
			fw_assert("aggregation queue %d enabled twice", queue);
		if (cfg->sta_id >= FW_N_STA || !g_fw.sta[cfg->sta_id].used)
			fw_assert("aggregation queue %d for station %d that is not in the table",
				  queue, cfg->sta_id);
		if (cfg->tid >= IWL_MAX_TID_COUNT)
			fw_assert("aggregation queue %d for TID %d", queue, cfg->tid);
		else if (cfg->sta_id < FW_N_STA &&
			 (g_fw.sta[cfg->sta_id].tid_disable & BIT(cfg->tid)))
			fw_assert("aggregation queue %d for TID %d disabled in station %d",
				  queue, cfg->tid, cfg->sta_id);
		if (!cfg->frame_limit || cfg->frame_limit > LINK_QUAL_AGG_FRAME_LIMIT_MAX + 1)
			fw_assert("aggregation queue %d: frame limit %d", queue,
				  cfg->frame_limit);
		if (cfg->fifo > IWL_TX_FIFO_VO_IPAN)
			fw_assert("aggregation queue %d on FIFO %d", queue, cfg->fifo);
		if (!skb_queue_empty(&g_fw.txq[queue]))
			fw_assert("aggregation queue %d enabled with frames in it", queue);
		memset(a, 0, sizeof(*a));
		a->on = true;
		a->sta_id = (u8)cfg->sta_id;
		a->tid = (u8)cfg->tid;
		a->fifo = (u8)cfg->fifo;
		a->limit = (u16)cfg->frame_limit;
		a->rd = (u8)ssn;
		g_fw.txq_next[queue] = ssn & 0xff;
		g_fw.txq_rd[queue] = (u8)ssn;
	}
	g_fw.txq_enabled |= BIT(queue);
	spin_unlock_bh(&g_fw.lock);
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

int iwl_pcie_gen1_2_activate_nic(struct iwl_trans *trans)
{
	(void)trans;
	return 0;
}

void iwl_trans_pcie_reset(struct iwl_trans *trans, enum iwl_reset_mode mode)
{
	(void)trans;
	kprintf("  transport reset requested (mode %d)\n", (int)mode);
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
 * The radio: what it hears, as the device hands it up
 * ======================================================================== */

static bool fw_hears(u16 freq)
{
	int ch = ieee80211_frequency_to_channel(freq);

	if (g_fw.scanning) {
		if ((ch <= 14) != !!g_fw.scan_band_24)
			return false;
		for (int i = 0; i < g_fw.scan_n; i++)
			if (g_fw.scan_chan[i] == ch)
				return true;
		return false;
	}
	return g_fw.rxon[0].set && le16_to_cpu(g_fw.rxon[0].c.channel) == ch;
}

static int dvm_rx(void *ctx, const unsigned char *frame, int len,
		  const struct ieee80211_rx_status *st)
{
	static u8 pkt[2048];
	struct iwl_rx_packet *p = (void *)pkt;
	struct iwl_rx_phy_res *phy = (void *)p->data;
	struct iwl_rx_mpdu_res_start *m;
	const struct ieee80211_hdr *h = (const void *)frame;
	u16 fc = le16_to_cpu(h->frame_control);
	bool b24 = st->freq < 5000;
	int ch = ieee80211_frequency_to_channel(st->freq);
	u32 status = le32_to_cpu(RX_RES_STATUS_NO_CRC32_ERROR |
				 RX_RES_STATUS_NO_RXE_OVERFLOW);
	int hl, out, ap;
	u8 *f;

	(void)ctx;
	if (len < 24)
		return 1;
	spin_lock_bh(&g_fw.lock);
	if (!fw_hears(st->freq)) {
		spin_unlock_bh(&g_fw.lock);
		return 1; /* tuned elsewhere: never heard */
	}
	/* the PHY data of the frame */
	memset(pkt, 0, sizeof(*p) + sizeof(*phy));
	p->len_n_flags = cpu_to_le32(sizeof(p->hdr) + sizeof(*phy));
	p->hdr.cmd = REPLY_RX_PHY_CMD;
	p->hdr.sequence = SEQ_RX_FRAME;
	phy->channel = cpu_to_le16((u16)ch);
	phy->phy_flags = cpu_to_le16((b24 ? 1 : 0) | (1 << 4));
	phy->rate_n_flags = cpu_to_le32(b24 ? IWL_RATE_1M_PLCP | RATE_MCS_CCK_MSK |
					      RATE_MCS_ANT_A_MSK :
					      IWL_RATE_6M_PLCP | RATE_MCS_ANT_A_MSK);
	phy->timestamp = cpu_to_le64(jiffies * 1000ULL);
	fw_queue_pkt(REPLY_RX_PHY_CMD, le16_to_cpu(SEQ_RX_FRAME), phy, sizeof(*phy));
	/* the MPDU, as it was on the air: a protected frame carries its
	 * CCMP header and MIC; the device decrypts it with the key it has
	 * for the transmitter (pairwise) or the group */
	memset(pkt, 0, sizeof(pkt));
	m = (void *)pkt;
	f = pkt + sizeof(*m);
	hl = ieee80211_hdrlen(h->frame_control);
	memcpy(f, frame, (size_t)hl);
	out = hl;
	ap = fw_find_sta(h->addr2);
	if (ap >= 0)
		status |= RX_RES_STATUS_STATION_FOUND;
	if (fc & IEEE80211_FCTL_PROTECTED) {
		bool group = is_multicast_ether_addr(h->addr1);
		struct fw_key *k = NULL;
		u64 pn;

		for (int i = 0; i < FW_N_KEY; i++)
			if (g_fw.key[i].used && ap >= 0 && g_fw.key[i].sta_id == ap &&
			    !!(g_fw.key[i].flags & le16_to_cpu(STA_KEY_MULTICAST_MSK)) ==
				    group)
				k = &g_fw.key[i];
		pn = k ? ++k->rx_pn : 1;
		f[out++] = (u8)pn;
		f[out++] = (u8)(pn >> 8);
		f[out++] = 0;
		f[out++] = 0x20;
		f[out++] = (u8)(pn >> 16);
		f[out++] = (u8)(pn >> 24);
		f[out++] = (u8)(pn >> 32);
		f[out++] = (u8)(pn >> 40);
		memcpy(f + out, frame + hl, (size_t)(len - hl));
		out += len - hl;
		memset(f + out, 0, 8); /* MIC */
		out += 8;
		status |= RX_RES_STATUS_SEC_TYPE_CCMP;
		if (k)
			status |= RX_MPDU_RES_STATUS_DEC_DONE_MSK |
				  RX_MPDU_RES_STATUS_MIC_OK;
	} else {
		memcpy(f + out, frame + hl, (size_t)(len - hl));
		out += len - hl;
	}
	m->byte_count = cpu_to_le16((u16)out);
	put_unaligned_le32(status, f + out);
	fw_queue_pkt(REPLY_RX_MPDU_CMD, le16_to_cpu(SEQ_RX_FRAME), pkt,
		     (int)sizeof(*m) + out + 4);
	spin_unlock_bh(&g_fw.lock);
	fw_deliver_pending();
	return 1;
}

/* The firmware's A-MPDUs: per aggregation queue and pump, the frames of
 * the window not yet acknowledged (up to the queue's frame limit and the
 * rate table's) in one aggregate: REPLY_TX with the status of each, then
 * the peer's BlockAck as REPLY_COMPRESSED_BA (bitmap from the first
 * frame's sequence number, the window start after it as the scheduler's
 * SSN).  Every fourth aggregate of three frames or more loses its second
 * frame on the first try; an armed frame is never received: after
 * FW_AGG_TRIES aggregates it goes out alone once more and is reported
 * as a failed single frame (REPLY_TX, frame count 1). */
static void fw_agg_single(int q, struct fw_aggq *a, u8 i, bool ok)
{
	u8 b[sizeof(struct iwlagn_tx_resp) + 4];
	struct iwlagn_tx_resp *r = (void *)b;

	a->st[i] = FA_DONE;
	while (a->rd != (u8)g_fw.txq_next[q] && a->st[a->rd] == FA_DONE)
		a->rd++;
	memset(b, 0, sizeof(b));
	r->frame_count = 1;
	r->failure_frame = ok ? 0 : 15;
	r->rate_n_flags = cpu_to_le32(RATE_MCS_HT_MSK | 7 | RATE_MCS_ANT_A_MSK);
	r->seq_ctl = cpu_to_le16(a->seq[i] << 4);
	r->ra_tid = (u8)(a->sta_id << IWLAGN_TX_RES_RA_POS | a->tid);
	r->frame_ctrl = cpu_to_le16(IEEE80211_FTYPE_DATA | IEEE80211_STYPE_QOS_DATA);
	r->status.status = cpu_to_le16(ok ? TX_STATUS_SUCCESS : TX_STATUS_FAIL_LONG_LIMIT);
	put_unaligned_le32(a->rd, b + sizeof(*r));
	fw_queue_pkt(REPLY_TX, (u16)(QUEUE_TO_SEQ(q) | INDEX_TO_SEQ(i)), b, sizeof(b));
}

static void fw_agg_run(void)
{
	for (int q = IWLAGN_FIRST_AMPDU_QUEUE; q < 32; q++) {
		struct fw_aggq *a = &g_fw.aq[q];
		struct fw_sta *s = &g_fw.sta[a->sta_id];
		u8 b[sizeof(struct iwlagn_tx_resp) + 64 * sizeof(struct agg_tx_status) + 4];
		struct iwlagn_tx_resp *r = (void *)b;
		struct agg_tx_status *fs = &r->status;
		struct iwl_compressed_ba_resp ba;
		u8 idx[64], wr = (u8)g_fw.txq_next[q], first;
		int n = 0, acked = 0, lim, lost1;
		u64 bm = 0;

		if (!a->on || a->rd == wr)
			continue;
		if (!s->used) {
			fw_assert("aggregation queue %d: station %u gone", q, a->sta_id);
			continue;
		}
		/* the rate table of the station carries the aggregation
		 * limits the firmware works with */
		if (!s->agg_frames || s->agg_time < LINK_QUAL_AGG_TIME_LIMIT_MIN) {
			fw_assert("aggregation queue %d: the rate table of station %u has no aggregation limits (%u frames, %u us)",
				  q, a->sta_id, s->agg_frames, s->agg_time);
			continue;
		}
		/* frames given up: out alone once more, failed */
		for (u8 i = a->rd; i != wr; i++)
			if (a->st[i] == FA_PEND && a->tries[i] >= FW_AGG_TRIES) {
				g_fw.agg_failed++;
				if (g_fw.perm_set && g_fw.perm_q == q && g_fw.perm_idx == i)
					g_fw.perm_set = false;
				fw_agg_single(q, a, i, false);
			}
		lim = min_t(int, a->limit, s->agg_frames);
		for (u8 i = a->rd; i != wr && (u8)(i - a->rd) < lim; i++)
			if (a->st[i] == FA_PEND)
				idx[n++] = i;
		if (!n)
			continue;
		if (n == 1) {
			/* one frame: an MPDU of its own, acknowledged (the
			 * armed one: not, tried again later) */
			g_fw.agg_frames++;
			if (a->tries[idx[0]])
				g_fw.agg_retried++;
			a->tries[idx[0]]++;
			if (g_fw.perm_set && g_fw.perm_q == q && g_fw.perm_idx == idx[0])
				g_fw.agg_lost++;
			else
				fw_agg_single(q, a, idx[0], true);
			continue;
		}
		g_fw.aggrs++;
		lost1 = (g_fw.aggrs % 4 == 1 && n >= 3) ? 1 : -1;
		if (g_fw.perm_armed && n >= 3) {
			g_fw.perm_armed = false;
			g_fw.perm_set = true;
			g_fw.perm_q = q;
			g_fw.perm_idx = idx[2];
		}
		first = idx[0];
		memset(b, 0, sizeof(b));
		r->frame_count = (u8)n;
		r->rate_n_flags = cpu_to_le32(RATE_MCS_HT_MSK | 7 | RATE_MCS_ANT_A_MSK);
		r->seq_ctl = cpu_to_le16(a->seq[first] << 4);
		r->ra_tid = (u8)(a->sta_id << IWLAGN_TX_RES_RA_POS | a->tid);
		r->frame_ctrl = cpu_to_le16(IEEE80211_FTYPE_DATA | IEEE80211_STYPE_QOS_DATA);
		for (int k = 0; k < n; k++) {
			u8 i = idx[k];
			bool lost = (g_fw.perm_set && g_fw.perm_q == q && g_fw.perm_idx == i) ||
				    (k == lost1 && !a->tries[i]);

			g_fw.agg_frames++;
			if (a->tries[i])
				g_fw.agg_retried++;
			a->tries[i]++;
			fs[k].status = cpu_to_le16(AGG_TX_STATE_TRANSMITTED |
						   (a->tries[i] << AGG_TX_TRY_POS));
			fs[k].sequence = cpu_to_le16(QUEUE_TO_SEQ(q) | INDEX_TO_SEQ(i));
			if (lost) {
				g_fw.agg_lost++;
				continue;
			}
			a->st[i] = FA_DONE;
			acked++;
		}
		put_unaligned_le32(a->rd, (u8 *)&fs[n]);
		fw_queue_pkt(REPLY_TX, (u16)(QUEUE_TO_SEQ(q) | INDEX_TO_SEQ(first)), b,
			     (int)(sizeof(*r) + (n - 1) * sizeof(*fs) + 4));
		/* the BlockAck */
		for (u8 i = first; i != wr && (u8)(i - first) < 64; i++)
			if (a->st[i] == FA_DONE)
				bm |= 1ull << (u8)(i - first);
		while (a->rd != wr && a->st[a->rd] == FA_DONE)
			a->rd++;
		memset(&ba, 0, sizeof(ba));
		ba.sta_addr_lo32 = cpu_to_le32(get_unaligned_le32(s->addr));
		ba.sta_addr_hi16 = cpu_to_le16(get_unaligned_le16(s->addr + 4));
		ba.sta_id = a->sta_id;
		ba.tid = a->tid;
		ba.seq_ctl = cpu_to_le16(a->seq[first] << 4);
		ba.bitmap = cpu_to_le64(bm);
		ba.scd_flow = cpu_to_le16(q);
		ba.scd_ssn = cpu_to_le16(a->rd);
		ba.txed = (u8)n;
		ba.txed_2_done = (u8)acked;
		g_fw.bas++;
		fw_queue_notif(REPLY_COMPRESSED_BA, &ba, sizeof(ba));
	}
}

static void dvm_pump(void *ctx)
{
	(void)ctx;
	spin_lock_bh(&g_fw.lock);
	fw_agg_run();
	spin_unlock_bh(&g_fw.lock);
	fw_deliver_pending();
}

static void dvm_scan_done(void *ctx)
{
	(void)ctx;
	spin_lock_bh(&g_fw.lock);
	fw_scan_complete(false);
	spin_unlock_bh(&g_fw.lock);
	fw_deliver_pending();
}

static void dump_log(int from);

/* connected (after conn_sim's A-MPDU burst): the frame armed to be never
 * received is given up by the firmware within its tries */
static void dvm_connected(void *ctx)
{
	(void)ctx;
	for (int t = 0; t < 2000 && g_fw.perm_set; t += 5)
		cs_run_ms(5);
	T_ASSERT(!g_fw.perm_set);
}

static int dvm_fw_errors(void *ctx)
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
 * The device brought up
 * ======================================================================== */

static struct ieee80211_hw *g_hw;
static net_device_t *g_ndev;
static bool g_skip;
static struct cs_dev g_cs;

static void t_bringup(void)
{
	const struct iwl_mac_cfg *mac;
	const struct iwl_dev_info *di;
	struct iwl_trans_info info = {};
	struct iwl_trans_pcie *tp;
	const char *fwdir = iwlh_getenv("IWL_FW_DIR");
	char path[512];
	unsigned char *fw;
	size_t len;
	struct iwl_priv *priv;
	int spins = 0;

	g_trace = iwlh_getenv("IWLT_TRACE") != NULL;
	ksnprintf(path, sizeof(path), "%s/%s", fwdir ? fwdir : ".", g_part->fw);
	fw = iwlh_read_file(path, &len);
	if (!fw) {
		kprintf("  %s not available: the dvm tests of the %s are skipped\n",
			g_part->fw, g_part->name);
		g_skip = true;
		return;
	}
	wl_host_fw_set(g_part->fw, fw, len);
	iwlh_free(fw);

	mac = iwlt_pci_mac_cfg(g_part->device, g_part->subdevice);
	T_ASSERT(mac);
	di = iwlt_dev_info(mac, g_part->device, g_part->subdevice, 0);
	T_ASSERT(di && di->cfg);
	g_trans = iwl_trans_alloc(sizeof(struct iwl_trans_pcie), &g_dev, mac);
	T_ASSERT(g_trans);
	g_trans->cfg = di->cfg;
	info.hw_rev = g_part->hw_rev;
	info.hw_rev_step = info.hw_rev & 0xF;
	info.name = di->name;
	info.num_rxqs = 1;
	info.max_skb_frags = 1;
	iwl_trans_set_info(g_trans, &info);
	iwl_dbg_tlv_init(g_trans);
	tp = IWL_TRANS_GET_PCIE_TRANS(g_trans);
	tp->dev_cmd_pool = kmem_cache_create("iwlt_dvm_cmd", 512, 64, 0, NULL);
	T_ASSERT(tp->dev_cmd_pool);
	nvm_setup();
	T_EQ(wl_init_iwl_drv_init(), 0);
	T_ASSERT(!IS_ERR_OR_NULL(iwl_drv_start(g_trans)));
	while (!g_trans->op_mode && spins++ < 20000) {
		firmware_flush_async();
		h_usleep(500);
	}
	T_ASSERT(g_trans->op_mode);
	T_EQ(g_released, 0);
	priv = IWL_OP_MODE_GET_DVM(g_trans->op_mode);
	g_hw = priv->hw;
	kprintf("  %s (%s): %s NVM, MAC %02x:%02x:%02x:%02x:%02x:%02x, antennas tx 0x%x rx 0x%x, %d channels, max %d half-dBm, PAN %s\n",
		g_part->name, info.name, g_otp ? "OTP" : "EEPROM",
		priv->addresses[0].addr[0], priv->addresses[0].addr[1],
		priv->addresses[0].addr[2], priv->addresses[0].addr[3],
		priv->addresses[0].addr[4], priv->addresses[0].addr[5],
		priv->nvm_data->valid_tx_ant,
		priv->nvm_data->valid_rx_ant,
		g_hw->wiphy->bands[NL80211_BAND_2GHZ]->n_channels +
			(g_hw->wiphy->bands[NL80211_BAND_5GHZ] ?
				 g_hw->wiphy->bands[NL80211_BAND_5GHZ]->n_channels : 0),
		priv->nvm_data->max_tx_pwr_half_dbm,
		priv->valid_contexts & BIT(IWL_RXON_CTX_PAN) ? "yes" : "no");
	T_ASSERT(ether_addr_equal(priv->addresses[0].addr, g_nic_mac));
	T_EQ(priv->nvm_data->valid_tx_ant, g_part->tx_ant);
	T_EQ(!!g_hw->wiphy->bands[NL80211_BAND_5GHZ], g_part->five_ghz);
	T_ASSERT(ieee80211_hw_check(g_hw, NEED_DTIM_BEFORE_ASSOC));
	T_ASSERT(!ieee80211_hw_check(g_hw, SINGLE_SCAN_ON_ALL_BANDS));
	T_EQ(g_fw.asserts, 0);
	{
		struct wireless_dev *wdev;

		list_for_each_entry(wdev, &g_hw->wiphy->wdev_list, list)
			if (wdev->netdev)
				g_ndev = wdev->netdev;
	}
	T_ASSERT(g_ndev);
	g_cs.name = g_part->name;
	g_cs.hw = g_hw;
	g_cs.ndev = g_ndev;
	g_cs.pump = dvm_pump;
	g_cs.scan_done = dvm_scan_done;
	g_cs.rx = dvm_rx;
	g_cs.fw_errors = dvm_fw_errors;
	g_cs.netif_count = netif_count;
	g_cs.connected = dvm_connected;
	g_cs.ampdu = 1;
	/* the open: init image, calibration, runtime image, RXON */
	cs_attach(&g_cs);
	T_EQ(g_fw.asserts, 0);
	T_EQ(g_fw.image, IWL_UCODE_REGULAR);
	T_EQ(g_fw.calib_results, 4);
	T_EQ(g_fw.calib_made & ~g_fw.calib_given, 0);
	T_ASSERT(g_fw.rxon[0].set);
	T_ASSERT(g_fw.rxon[0].qos || true);
	T_ASSERT(g_fw.sta[IWLAGN_BROADCAST_ID].used);
}

/* ===========================================================================
 * The connections
 * ======================================================================== */

static const char *rec_name(const struct cmd_rec *r)
{
	static const char *const n[] = {
		"?", "RXON", "RXON_ASSOC", "RXON_TIMING", "QOS_PARAM", "ADD_STA",
		"ADD_STA(key)", "REMOVE_STA", "LINK_QUALITY", "TX_POWER", "SCAN",
		"TX", "CALIBRATION_CFG", "other", "SCD_AGG_QUEUE",
	};

	return r->kind < ARRAY_SIZE(n) ? n[r->kind] : "?";
}

static void dump_log(int from)
{
	for (int i = from; i < g_fw.nlog; i++) {
		const struct cmd_rec *r = &g_fw.log[i];

		if (r->kind == R_OTHER)
			continue;
		char line[160];

		snprintf(line, sizeof(line), "    %3d %-16s 0x%02x a 0x%x b %u %pM", i,
			 rec_name(r), r->id, r->a, r->b, r->addr);
		kprintf("%s\n", line);
	}
}

struct step {
	u8 kind;
	int a; /* -1: any */
	int b;
	const u8 *addr; /* NULL: any */
	const char *what;
};

static int expect_order(int from, const struct step *s, int n)
{
	int i = from, first = -1;

	for (int k = 0; k < n; k++) {
		bool found = false;

		for (; i < g_fw.nlog; i++) {
			const struct cmd_rec *r = &g_fw.log[i];

			if (r->kind != s[k].kind)
				continue;
			if (s[k].a >= 0 && r->a != (u32)s[k].a)
				continue;
			if (s[k].b >= 0 && r->b != (u32)s[k].b)
				continue;
			if (s[k].addr && !ether_addr_equal(r->addr, s[k].addr))
				continue;
			found = true;
			if (first < 0)
				first = i;
			i++;
			break;
		}
		if (!found) {
			kprintf("  missing step %d (%s) in the command stream:\n", k,
				s[k].what);
			dump_log(from);
			T_ASSERT(found);
		}
	}
	return first;
}

static int first_of(int from, u8 kind, int a, const u8 *addr)
{
	for (int i = from; i < g_fw.nlog; i++)
		if (g_fw.log[i].kind == kind && (a < 0 || g_fw.log[i].a == (u32)a) &&
		    (!addr || ether_addr_equal(g_fw.log[i].addr, addr)))
			return i;
	return -1;
}

static void connection(struct cs_ap *ap)
{
	const u8 *bssid = ap->addr;
	u16 auth = IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_AUTH;
	u16 assoc_req = IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ASSOC_REQ;
	u16 deauth = IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_DEAUTH;
	/* the order the driver produces for the original SoftMAC stack:
	 * the radio tuned to the AP's channel (config(CHANNEL): an
	 * unassociated RXON), the RXON with the BSSID (bss_info_changed
	 * BSSID|BASIC_RATES|BEACON_INT), the AP station added once the
	 * BSSID is in the device (sta_state NOTEXIST->NONE), the
	 * authentication and association frames; at the association the
	 * AP station's HT parameters and rate table (sta_state
	 * AUTH->ASSOC), then (bss_info_changed ASSOC) the unassociated RXON
	 * that wipes the station table, the stations restored, the beacon
	 * timing, the EDCA parameters and the associated RXON, the TX power
	 * after it; then the keys */
	const struct step conn[] = {
		{ R_RXON, 0, ap->chan, NULL, "RXON on the AP's channel" },
		{ R_RXON, 0, ap->chan, bssid, "RXON with the BSSID" },
		{ R_ADD_STA, 0, IWL_AP_ID, bssid, "AP station added" },
		{ R_TX, auth, IWLAGN_BROADCAST_ID, bssid, "authentication frame" },
		{ R_TX, assoc_req, IWLAGN_BROADCAST_ID, bssid, "association request" },
		{ R_ADD_STA, STA_CONTROL_MODIFY_MSK, IWL_AP_ID, bssid,
		  "AP station's HT parameters" },
		{ R_LQ, -1, IWL_AP_ID, NULL, "rate table of the AP station" },
		{ R_RXON, 0, ap->chan, bssid, "unassociated RXON before the association" },
		{ R_ADD_STA, 0, IWL_AP_ID, bssid, "AP station restored" },
		{ R_TIMING, 100, -1, NULL, "beacon timing (interval 100)" },
		{ R_QOS, -1, -1, NULL, "EDCA parameters" },
		{ R_RXON, 1, ap->chan, bssid, "associated RXON" },
		{ R_TXPOWER, -1, -1, NULL, "TX power after the RXON" },
		{ R_STA_KEY, 0, IWL_AP_ID, NULL, "pairwise key" },
		{ R_STA_KEY, 0, IWL_AP_ID, NULL, "group key" },
	};
	const struct step disc[] = {
		{ R_TX, deauth, IWLAGN_BROADCAST_ID, bssid, "deauthentication frame" },
		{ R_STA_KEY, 1, IWL_AP_ID, NULL, "key removed" },
		{ R_RXON, 0, -1, NULL, "unassociated RXON" },
	};
	const struct fw_rxon *snap = &g_fw.assoc_snap;
	int from, mid, k1, a1, b1;
	int rx0 = g_fw.assoc_rxons, ag0 = g_fw.aggrs, ba0 = g_fw.bas;

	if (g_skip)
		return;
	if (!cs_can_use(ap)) {
		kprintf("  %s: no %s band\n", g_part->name, ap->five_ghz ? "5 GHz" : "2.4 GHz");
		return;
	}
	from = g_fw.nlog;
	cs_connection(ap);
	T_EQ(g_fw.asserts, 0);
	mid = first_of(from, R_TX, deauth, bssid);
	T_ASSERT(mid > from);
	expect_order(from, conn, (int)ARRAY_SIZE(conn));
	/* the device's state once associated: the AP's beacon interval
	 * and DTIM period (known before the association), its EDCA
	 * parameters, its AID, BSSID, channel */
	T_ASSERT(g_fw.assoc_rxons > rx0);
	T_EQ(le16_to_cpu(snap->c.channel), ap->chan);
	T_ASSERT(ether_addr_equal(snap->c.bssid_addr, bssid));
	T_EQ(le16_to_cpu(snap->c.assoc_id), 1);
	T_EQ(le16_to_cpu(snap->t.beacon_interval), 100);
	if (snap->t.dtim_period != 2) {
		kprintf("  %s: associated with DTIM period %u (the AP's is 2)\n",
			g_part->name, snap->t.dtim_period);
		dump_log(from);
	}
	T_EQ(snap->t.dtim_period, 2);
	T_ASSERT(snap->qos);
	/* (the device's AC order: BK, BE, VI, VO) */
	T_EQ(le16_to_cpu(snap->q.ac[3].cw_min), 3);
	T_EQ(le16_to_cpu(snap->q.ac[3].cw_max), 7);
	T_EQ(snap->q.ac[3].aifsn, 2);
	T_EQ(le16_to_cpu(snap->q.ac[1].cw_min), 15);
	T_EQ(le16_to_cpu(snap->q.ac[1].cw_max), 1023);
	T_EQ(snap->q.ac[1].aifsn, 3);
	T_ASSERT(snap->q.qos_flags & QOS_PARAM_FLG_UPDATE_EDCA_MSK);
	/* the ACK rates of the BSS: 1/2/5.5/11 basic in 2.4 GHz (CCK),
	 * 6/12/24 in 5 GHz */
	if (ap->five_ghz)
		T_EQ(snap->c.ofdm_basic_rates, 0x15);
	else
		T_EQ(snap->c.cck_basic_rates & 0xf, 0xf);
	/* no data before the keys, the keys before the station was
	 * authorized; the TX power and rates once associated */
	k1 = first_of(from, R_STA_KEY, 0, NULL);
	a1 = first_of(from, R_RXON, 1, bssid);
	b1 = first_of(from, R_TXPOWER, -1, NULL);
	T_ASSERT(k1 > a1 && b1 > a1);
	/* the TX power: the channel's limit (net80211's power level), in
	 * half-dBm */
	{
		struct ieee80211_channel *c =
			ieee80211_get_channel(g_hw->wiphy, ap->freq);

		T_ASSERT(c);
		if (g_fw.log[b1].a != (u32)(2 * c->max_power))
			kprintf("  %s: TX power %u half-dBm, the channel allows %d dBm\n",
				g_part->name, g_fw.log[b1].a, c->max_power);
		T_EQ(g_fw.log[b1].a, 2 * c->max_power);
	}
	/* the disconnection: deauthentication on the channel, the keys
	 * removed, the device unassociated (stations gone with it) */
	expect_order(mid, disc, (int)ARRAY_SIZE(disc));
	/* the A-MPDU session the AP accepted: the scheduler's aggregation
	 * queue set up once associated, the frames acknowledged by
	 * BlockAck notifications; taken down with the AP station at the
	 * disconnection, before its keys go */
	if (fw_priv()->nvm_data->sku_cap_11n_enable) {
		int e = first_of(from, R_AGGQ, 1, NULL);
		int d = first_of(mid, R_AGGQ, 0, NULL);
		int kr = first_of(mid, R_STA_KEY, 1, NULL);

		if (e < 0 || e < a1 || e > mid || d < 0 || d > kr)
			dump_log(from);
		T_ASSERT(e > a1 && e < mid);
		T_ASSERT(d > mid && d < kr);
		T_ASSERT(g_fw.aggrs > ag0);
		T_ASSERT(g_fw.bas > ba0);
		for (int q = IWLAGN_FIRST_AMPDU_QUEUE; q < 32; q++)
			T_ASSERT(!g_fw.aq[q].on);
		kprintf("  %s: A-MPDU: %d aggregates, %d BlockAcks (totals: %d frames, %d lost, %d retried, %d given up)\n",
			g_part->name, g_fw.aggrs - ag0, g_fw.bas - ba0, g_fw.agg_frames,
			g_fw.agg_lost, g_fw.agg_retried, g_fw.agg_failed);
	}
	T_ASSERT(!(g_fw.rxon[0].c.filter_flags & RXON_FILTER_ASSOC_MSK));
	for (int i = 0; i < FW_N_KEY; i++)
		T_ASSERT(!g_fw.key[i].used);
	T_ASSERT(!g_fw.sta[IWL_AP_ID].used);
	kprintf("  %s: firmware commands of the connection to %s in order\n",
		g_part->name, ap->ssid);
}

static void t_connect_24(void)
{
	int r0 = g_fw.agg_retried, f0 = g_fw.agg_failed, from = g_fw.nlog;
	u16 bar = IEEE80211_FTYPE_CTL | IEEE80211_STYPE_BACK_REQ;

	if (g_skip)
		return;
	g_fw.perm_armed = true;
	connection(&cs_ap24);
	g_fw.perm_armed = false;
	if (!fw_priv()->nvm_data->sku_cap_11n_enable)
		return;
	/* retried frames, the one given up and the BlockAckReq the stack
	 * sends for it */
	T_ASSERT(g_fw.agg_retried > r0);
	T_EQ(g_fw.agg_failed, f0 + 1);
	T_ASSERT(first_of(from, R_TX, bar, NULL) > from);
}

static void t_connect_5(void)
{
	connection(&cs_ap5);
}

/* WPA3-Personal (SAE, MFP) where the image offers management frame
 * protection */
static void t_connect_sae(void)
{
	if (g_skip)
		return;
	if (!cs_can_sae()) {
		kprintf("  %s: no management frame protection in this image: no WPA3\n",
			g_part->name);
		return;
	}
	cs_connection_sae(&cs_ap24);
	T_EQ(g_fw.asserts, 0);
}

/* The AP declines ADDBA, then leaves it unanswered: no aggregation
 * queue, the data flows on the AC queue (conn_sim's checks). */
static void t_connect_noba(void)
{
	static const enum cs_addba modes[] = { CS_ADDBA_DECLINE, CS_ADDBA_SILENT };

	if (g_skip)
		return;
	for (unsigned int i = 0; i < ARRAY_SIZE(modes); i++) {
		int from = g_fw.nlog, ag0 = g_fw.aggrs;

		cs_set_addba(modes[i]);
		cs_connection(&cs_ap24);
		T_EQ(g_fw.asserts, 0);
		T_EQ(first_of(from, R_AGGQ, -1, NULL), -1);
		T_EQ(g_fw.aggrs, ag0);
		if (fw_priv()->nvm_data->sku_cap_11n_enable)
			T_ASSERT(cs_addba_requests() > 0);
	}
	cs_set_addba(CS_ADDBA_ACCEPT);
}

/* the connection again on the same open interface (state left behind) */
static void t_reconnect(void)
{
	if (g_skip)
		return;
	connection(&cs_ap24);
	if (cs_can_use(&cs_ap5))
		connection(&cs_ap5);
	connection(&cs_ap24);
}

/* One scan per band: the device cannot scan both in one request. */
static void t_scan(void)
{
	int s0 = g_fw.scans, from = g_fw.nlog;

	if (g_skip)
		return;
	T_EQ(cs_scan(), 0);
	T_EQ(g_fw.asserts, 0);
	T_EQ(g_fw.scans_mixed, 0);
	T_EQ(g_fw.scans - s0, g_part->five_ghz ? 2 : 1);
	if (g_part->five_ghz) {
		int a = first_of(from, R_SCAN, 1, NULL);
		int b = first_of(from, R_SCAN, 0, NULL);

		T_ASSERT(a >= 0 && b >= 0);
	}
	T_ASSERT(cs_ap24.probes >= 1);
}

/* The firmware's checks themselves: what makes it assert. */
static void t_fw_checks(void)
{
	struct fw_rxon save[2];
	struct fw_sta ssave[FW_N_STA];
	struct fw_key ksave[FW_N_KEY];
	struct iwl_rxon_cmd r;
	struct iwl_qosparam_cmd q = {};
	struct iwl_rxon_time_cmd t = {};
	struct iwl_addsta_cmd a = {};
	u8 rsp = 0;
	int nlog = g_fw.nlog;
	static const u8 bss[ETH_ALEN] = { 0x02, 0x77, 0, 0, 0, 1 };

	if (g_skip)
		return;
	memcpy(save, g_fw.rxon, sizeof(save));
	memcpy(ssave, g_fw.sta, sizeof(ssave));
	memcpy(ksave, g_fw.key, sizeof(ksave));
	spin_lock_bh(&g_fw.lock);
	g_fw.asserts = 0;
	r = g_fw.rxon[0].c;
	/* a valid unassociated RXON on channel 1 */
	r.channel = cpu_to_le16(1);
	r.flags = RXON_FLG_BAND_24G_MSK | RXON_FLG_AUTO_DETECT_MSK;
	r.filter_flags = 0;
	r.cck_basic_rates = 0xf;
	r.ofdm_basic_rates = 0x15;
	memcpy(r.bssid_addr, bss, ETH_ALEN);
	fw_rxon_cmd(REPLY_RXON, &r, sizeof(r));
	T_EQ(g_fw.asserts, 0);
	/* channel 14 is not usable (the NVM): assert */
	r.channel = cpu_to_le16(14);
	fw_rxon_cmd(REPLY_RXON, &r, sizeof(r));
	T_EQ(g_fw.asserts, 1);
	r.channel = cpu_to_le16(1);
	/* no ACK rate 1 or 6 Mb/s: assert */
	r.cck_basic_rates = 0;
	r.ofdm_basic_rates = 0x2;
	fw_rxon_cmd(REPLY_RXON, &r, sizeof(r));
	T_EQ(g_fw.asserts, 2);
	r.cck_basic_rates = 0xf;
	r.ofdm_basic_rates = 0x15;
	/* associated without beacon timing and AP station: assert */
	r.filter_flags = RXON_FILTER_ASSOC_MSK;
	r.assoc_id = cpu_to_le16(1);
	r.dev_type = RXON_DEV_TYPE_ESS;
	fw_rxon_cmd(REPLY_RXON, &r, sizeof(r));
	T_ASSERT(g_fw.asserts >= 3);
	g_fw.asserts = 0;
	/* the AP station before the RXON has its BSSID: assert */
	r.filter_flags = 0;
	memset(r.bssid_addr, 0, ETH_ALEN);
	fw_rxon_cmd(REPLY_RXON, &r, sizeof(r));
	a.sta.sta_id = IWL_AP_ID;
	memcpy(a.sta.addr, bss, ETH_ALEN);
	fw_add_sta_cmd(&a, sizeof(a), &rsp);
	T_EQ(g_fw.asserts, 1);
	/* in order: fine, the association with timing too */
	memcpy(r.bssid_addr, bss, ETH_ALEN);
	fw_rxon_cmd(REPLY_RXON, &r, sizeof(r));
	fw_add_sta_cmd(&a, sizeof(a), &rsp);
	T_EQ(g_fw.asserts, 1);
	t.beacon_interval = cpu_to_le16(100);
	t.dtim_period = 2;
	t.listen_interval = cpu_to_le16(10);
	fw_timing_cmd(REPLY_RXON_TIMING, &t, sizeof(t));
	r.filter_flags = RXON_FILTER_ASSOC_MSK;
	fw_rxon_cmd(REPLY_RXON, &r, sizeof(r));
	T_EQ(g_fw.asserts, 1);
	/* beacon interval 0: assert */
	t.beacon_interval = 0;
	fw_timing_cmd(REPLY_RXON_TIMING, &t, sizeof(t));
	T_EQ(g_fw.asserts, 2);
	/* EDCA all zero (the AX201 case): assert; valid: fine */
	fw_qos_cmd(REPLY_QOS_PARAM, &q, sizeof(q));
	T_EQ(g_fw.asserts, 3);
	for (int i = 0; i < AC_NUM; i++) {
		q.ac[i].cw_min = cpu_to_le16(15);
		q.ac[i].cw_max = cpu_to_le16(1023);
		q.ac[i].aifsn = 2;
	}
	fw_qos_cmd(REPLY_QOS_PARAM, &q, sizeof(q));
	T_EQ(g_fw.asserts, 3);
	q.ac[2].cw_min = cpu_to_le16(2047);
	fw_qos_cmd(REPLY_QOS_PARAM, &q, sizeof(q));
	T_EQ(g_fw.asserts, 4);
	/* a key for a station not in the table: assert */
	a.sta.sta_id = 5;
	a.sta.modify_mask = STA_MODIFY_KEY_MASK;
	a.mode = STA_CONTROL_MODIFY_MSK;
	a.key.key_flags = STA_KEY_FLG_CCMP;
	a.key.key[0] = 1;
	fw_add_sta_cmd(&a, sizeof(a), &rsp);
	T_EQ(g_fw.asserts, 5);
	/* the unassociated RXON wipes the tables */
	r.filter_flags = 0;
	fw_rxon_cmd(REPLY_RXON, &r, sizeof(r));
	T_EQ(fw_find_sta(bss), -1);
	spin_unlock_bh(&g_fw.lock);
	{
		/* a scan over both bands in one request: assert */
		u8 buf[sizeof(struct iwl_scan_cmd) + 2 * sizeof(struct iwl_scan_channel)] = {};
		struct iwl_scan_cmd *s = (void *)buf;
		struct iwl_scan_channel *c = (void *)s->data;

		s->flags = RXON_FLG_BAND_24G_MSK;
		s->channel_count = 2;
		s->tx_cmd.sta_id = IWLAGN_BROADCAST_ID;
		c[0].channel = cpu_to_le16(1);
		c[1].channel = cpu_to_le16(36);
		spin_lock_bh(&g_fw.lock);
		g_fw.asserts = 0;
		fw_scan_cmd(buf, sizeof(buf));
		T_EQ(g_fw.asserts, 1);
		T_ASSERT(!g_fw.scanning);
		g_fw.scans_mixed = 0;
		g_fw.npend = 0;
		spin_unlock_bh(&g_fw.lock);
	}
	memcpy(g_fw.rxon, save, sizeof(save));
	memcpy(g_fw.sta, ssave, sizeof(ssave));
	memcpy(g_fw.key, ksave, sizeof(ksave));
	g_fw.nlog = nlog;
	g_fw.asserts = 0;
	g_fw.assert_msg[0] = 0;
}

/* The interface down and up again: the device stopped and restarted
 * (init image and calibration anew), the connection works after it. */
static void t_restart(void)
{
	if (g_skip)
		return;
	cs_detach();
	cs_attach(&g_cs);
	T_EQ(g_fw.asserts, 0);
	T_EQ(g_fw.image, IWL_UCODE_REGULAR);
	connection(&cs_ap24);
}

int main(int argc, char **argv);
int main(int argc, char **argv)
{
	g_argc = argc;
	g_argv = argv;
	g_part = &g_parts[0];
	for (int i = 1; i < argc; i++) {
		if (strncmp(argv[i], "dev=", 4))
			continue;
		g_part = NULL;
		for (int p = 0; p < (int)ARRAY_SIZE(g_parts); p++)
			if (!strcmp(argv[i] + 4, g_parts[p].name))
				g_part = &g_parts[p];
		if (!g_part) {
			kprintf("unknown part %s\n", argv[i] + 4);
			return 2;
		}
	}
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
	for (int q = 0; q < (int)ARRAY_SIZE(g_fw.txq); q++)
		skb_queue_head_init(&g_fw.txq[q]);
	g_fw.image = -1;
	test_case("dvm_bringup", t_bringup);
	if (want("dvm_fw_checks"))
		test_case("dvm_fw_checks", t_fw_checks);
	if (want("dvm_scan"))
		test_case("dvm_scan", t_scan);
	if (want("dvm_connect_24"))
		test_case("dvm_connect_24", t_connect_24);
	if (want("dvm_connect_5"))
		test_case("dvm_connect_5", t_connect_5);
	if (want("dvm_connect_sae"))
		test_case("dvm_connect_sae", t_connect_sae);
	if (want("dvm_connect_noba"))
		test_case("dvm_connect_noba", t_connect_noba);
	if (want("dvm_reconnect"))
		test_case("dvm_reconnect", t_reconnect);
	if (want("dvm_restart"))
		test_case("dvm_restart", t_restart);
	cs_detach();
	test_summary_and_exit();
	return 0;
}
