/* LikeOS net80211 -- the SoftMAC 802.11 stack: internal interfaces
 * between the stack's files.
 *
 * net80211 implements the SoftMAC driver interface (include/net/mac80211.h)
 * on top of the wireless core (kernel/net/wireless, the cfg80211 API).
 * The objects:
 *   ieee80211_local      one per radio (embeds struct ieee80211_hw, lives
 *                        in the wiphy's private area)
 *   ieee80211_sub_if_data  one per virtual interface (the net device's
 *                        private area; embeds wireless_dev and the vif)
 *   ieee80211_link_data  the link of an interface (link 0 only, the MLO
 *                        arrays exist for the drivers' sake)
 *   sta_info             one per peer (embeds struct ieee80211_sta)
 *   ieee80211_key        a key (embeds struct ieee80211_key_conf)
 *   txq_info             an intermediate transmit queue (embeds
 *                        struct ieee80211_txq)
 *   ieee80211_chanctx    a channel context (embeds the conf)
 * Locking: see main.c.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef LIKEOS_NET80211_I_H
#define LIKEOS_NET80211_I_H

#include <kernel/ke/list.h> /* before skb.h: skb->list (rx.c) */
#include <kernel/net/skb.h>
#include <kernel/net/net.h>
#include <kernel/net/netdevice.h>
#include <kernel/crypto/crypto80211.h>
#include <wl/compat.h>
#include <wl/average.h>
#include <net/mac80211.h>
#include <net/cfg80211.h>

/* ---- sizes and limits ---- */
#define N80211_STA_HASH_SIZE 256
#define NUM_DEFAULT_KEYS 4
#define NUM_DEFAULT_MGMT_KEYS 2
#define NUM_DEFAULT_BEACON_KEYS 2
#define N80211_NUM_GROUP_KEYS \
	(NUM_DEFAULT_KEYS + NUM_DEFAULT_MGMT_KEYS + NUM_DEFAULT_BEACON_KEYS)
#define NUM_RX_DATA_QUEUES 16 /* one per TID */
#define IEEE80211_NUM_RX_PN_QUEUES (NUM_RX_DATA_QUEUES + 1) /* + mgmt */
#define IEEE80211_FRAGMENT_MAX 4
#define IEEE80211_ENCRYPT_HEADROOM 8
#define IEEE80211_ENCRYPT_TAILROOM 26 /* the largest: a BIP-CMAC/GMAC-256 MME */
/* The transmit features of a driver (hw.netdev_features) an interface
 * takes over: page fragments (the transmit path then keeps frames
 * non-linear), checksum offloads, DMA above 4 GB, traffic classes. */
#define N80211_NETDEV_FEATURES                                              \
	(NETIF_F_SG | NETIF_F_IP_CSUM | NETIF_F_IPV6_CSUM | NETIF_F_HW_CSUM | \
	 NETIF_F_HIGHDMA | NETIF_F_HW_TC | NETIF_F_RXCSUM)
#define N80211_TXQ_LIMIT_FRAMES 512 /* per TXQ */
#define N80211_TX_BACKLOG_HIGH 1536 /* frames queued per interface */
#define N80211_TX_BACKLOG_LOW 768
#define AIRTIME_USE_AQL BIT(2) /* local->airtime_flags: queue limits on */
#define N80211_AIRTIME_QUANTUM 300 /* deficit round robin quantum (bytes) */
#define N80211_DEFRAG_TIMEOUT_MS 2000
#define N80211_REORDER_TIMEOUT_MS 100
#define N80211_MAX_AMSDU_SUBFRAMES 64

/* skb->protocol inside the wireless boundary is in network byte order (the
 * order SoftMAC drivers compare it in); the LikeOS network core keeps it in
 * host order.  n80211_proto_be()/n80211_proto_host() convert at the net
 * device boundary (TX entry, RX delivery). */
static inline u16 n80211_proto_be(u16 host)
{
	return (u16)((host >> 8) | (host << 8));
}
#define n80211_proto_host(be) n80211_proto_be(be)

#define IEEE80211_FAST_XMIT_MAX_IV 8
#define IEEE80211_DEAUTH_FRAME_LEN (24 /* hdr */ + 2 /* reason */)
#define IEEE80211_PROBE_FLAG_DIRECTED BIT(0)
#define IEEE80211_PROBE_FLAG_MIN_CONTENT BIT(1)
#define IEEE80211_PROBE_FLAG_RANDOM_SN BIT(2)
#define IEEE80211_UNSET_POWER_LEVEL INT_MIN
#define IEEE80211_DEFAULT_UAPSD_QUEUES                                         \
	(IEEE80211_WMM_IE_STA_QOSINFO_AC_BK | IEEE80211_WMM_IE_STA_QOSINFO_AC_BE | \
	 IEEE80211_WMM_IE_STA_QOSINFO_AC_VI | IEEE80211_WMM_IE_STA_QOSINFO_AC_VO)
#define IEEE80211_DEFAULT_MAX_SP_LEN IEEE80211_WMM_IE_STA_QOSINFO_SP_ALL
#define IEEE80211_MAX_NAN_INSTANCE_ID 255
#define IEEE80211_CONNECTION_IDLE_TIME (30 * HZ)
#define IEEE80211_AUTH_TIMEOUT (HZ / 5)
#define IEEE80211_AUTH_TIMEOUT_LONG (HZ / 2)
#define IEEE80211_AUTH_TIMEOUT_SAE (HZ * 2)
#define IEEE80211_AUTH_MAX_TRIES 3
#define IEEE80211_AUTH_WAIT_ASSOC (HZ * 5)
#define IEEE80211_AUTH_WAIT_SAE_RETRY (HZ * 2)
#define IEEE80211_ASSOC_TIMEOUT (HZ / 5)
#define IEEE80211_ASSOC_TIMEOUT_LONG (HZ / 2)
#define IEEE80211_ASSOC_MAX_TRIES 3
#define IEEE80211_BEACON_LOSS_COUNT 7
#define IEEE80211_MAX_PROBE_TRIES 5
#define IEEE80211_PROBE_WAIT (HZ / 2)
#ifndef NETDEV_TX_T_DEFINED
#define NETDEV_TX_T_DEFINED
typedef int netdev_tx_t;
#endif
extern const int ieee802_1d_to_ac[8];

enum ieee80211_agg_stop_reason {
	AGG_STOP_DECLINED,
	AGG_STOP_LOCAL_REQUEST,
	AGG_STOP_PEER_REQUEST,
	AGG_STOP_DESTROY_STA,
};

struct mac80211_qos_map {
	struct cfg80211_qos_map qos_map;
	struct rcu_head rcu_head;
};

struct ieee80211_local;
struct ieee80211_sub_if_data;
struct sta_info;
struct ieee80211_key;
struct txq_info;

/* ---- queue stop reasons (local->queue_stop_reasons bits) ---- */
enum queue_stop_reason {
	IEEE80211_QUEUE_STOP_REASON_DRIVER,
	IEEE80211_QUEUE_STOP_REASON_PS,
	IEEE80211_QUEUE_STOP_REASON_CSA,
	IEEE80211_QUEUE_STOP_REASON_AGGREGATION,
	IEEE80211_QUEUE_STOP_REASON_SUSPEND,
	IEEE80211_QUEUE_STOP_REASON_SKB_ADD,
	IEEE80211_QUEUE_STOP_REASON_OFFCHANNEL,
	IEEE80211_QUEUE_STOP_REASON_FLUSH,
	IEEE80211_QUEUE_STOP_REASON_TDLS_TEARDOWN,
	IEEE80211_QUEUE_STOP_REASON_RESERVE_TID,
	IEEE80211_QUEUE_STOP_REASON_IFTYPE_CHANGE,
	IEEE80211_QUEUE_STOP_REASONS,
};

/* ---- RX: result of a handler ---- */
typedef unsigned int ieee80211_rx_result;
#define RX_CONTINUE 0u
#define RX_DROP 1u
#define RX_QUEUED 2u

/* RX handler state flags (rx->flags) */
#define IEEE80211_RX_AMSDU BIT(3)
#define IEEE80211_RX_MALFORMED_ACTION_FRM BIT(4)
#define IEEE80211_RX_DEFERRED_RELEASE BIT(5)

/* Per received frame (rx->status->rx_flags, our own byte of the status) */
#define IEEE80211_RX_BEACON_REPORTED BIT(0)
#define IEEE80211_RX_AMSDU_HDR BIT(1)

struct ieee80211_rx_data {
	struct list_head *list;
	sk_buff_t *skb;
	struct ieee80211_local *local;
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_link_data *link;
	struct sta_info *sta;
	struct link_sta_info *link_sta;
	struct ieee80211_key *key;
	struct napi_struct *napi;
	unsigned int flags;
	int seqno_idx; /* TID or NUM_RX_DATA_QUEUES (non-QoS) */
	int security_idx; /* PN queue: TID, or NUM_RX_DATA_QUEUES (mgmt) */
	int link_id;
	union {
		struct {
			u32 iv32;
			u16 iv16;
		} tkip;
		struct {
			u8 pn[IEEE80211_CCMP_PN_LEN];
		} ccm_gcm;
	};
};

/* ---- TX ---- */
typedef unsigned int ieee80211_tx_result;
#define TX_CONTINUE 0u
#define TX_DROP 1u
#define TX_QUEUED 2u

#define IEEE80211_TX_UNICAST BIT(1)
#define IEEE80211_TX_PS_BUFFERED BIT(2)

struct ieee80211_tx_data {
	sk_buff_t *skb;
	struct ieee80211_local *local;
	struct ieee80211_sub_if_data *sdata;
	struct sta_info *sta;
	struct ieee80211_key *key;
	struct ieee80211_tx_rate rate;
	unsigned int flags;
};

/* the cached 802.11 header of a fast-xmit station (RCU) */
struct ieee80211_fast_tx {
	struct ieee80211_key *key;
	u8 hdr_len;
	u8 sa_offs, da_offs, pn_offs;
	u8 band;
	u8 hdr[30 + 2 + IEEE80211_FAST_XMIT_MAX_IV + sizeof(rfc1042_header) + 2];
	struct rcu_head rcu_head;
};

/* the RX fast path of a station (RCU) */
struct ieee80211_fast_rx {
	struct net_device *dev;
	enum nl80211_iftype vif_type;
	u8 vif_addr[ETH_ALEN] __aligned(2);
	u8 rfc1042_hdr[6] __aligned(2);
	__be16 control_port_protocol;
	__le16 expected_ds_bits;
	u8 icv_len;
	u8 key_cipher_ok; /* the station's PTK may use the fast path */
	u8 da_offs, sa_offs;
	bool uses_rss;
	struct rcu_head rcu_head;
};

/* ---- the intermediate TX queues ---- */
struct txq_info {
	spinlock_t lock; /* the queue below and the counters */
	struct sk_buff_head frags; /* fragments of one MSDU, sent first */
	struct sk_buff_head queue;
	u32 backlog_bytes;
	u32 backlog_packets;
	u32 drops;
	unsigned long flags; /* IEEE80211_TXQ_* below */
	/* scheduling (local->active_txq_lock[ac]) */
	struct list_head schedule_order;
	s32 deficit;
	u16 schedule_round;
	struct ieee80211_sub_if_data *sdata;
	/* must be last: drv_priv */
	struct ieee80211_txq txq;
};
#define IEEE80211_TXQ_STOP 0
#define IEEE80211_TXQ_AMPDU 1
#define IEEE80211_TXQ_NO_AMSDU 2
#define IEEE80211_TXQ_DIRTY 3
#define IEEE80211_TXQ_STOP_NETIF_TX 4

static inline struct txq_info *to_txq_info(struct ieee80211_txq *txq)
{
	return container_of(txq, struct txq_info, txq);
}

/* ---- keys ---- */
#define KEY_FLAG_UPLOADED_TO_HARDWARE BIT(0)
#define KEY_FLAG_TAINTED BIT(1)
#define KEY_FLAG_CIPHER_SCHEME_HW BIT(2) /* no software path */
#define KEY_FLAG_RX_ONLY BIT(3) /* extended key ID: not for TX yet */
#define INVALID_PTK_KEYIDX_INTERNAL 2 /* sta->ptk_idx: no TX key */

struct tkip_ctx {
	u16 p1k[5]; /* phase 1 key for iv32 below */
	u32 p1k_iv32;
	bool initialized;
};

struct tkip_ctx_rx {
	struct tkip_ctx ctx;
	u32 iv32; /* last received */
	u16 iv16;
};

struct ieee80211_key {
	struct ieee80211_local *local;
	struct ieee80211_sub_if_data *sdata;
	struct sta_info *sta;
	struct list_head list; /* sdata->key_list, wiphy lock */
	unsigned int flags;
	unsigned int color; /* tells keys apart in the fragment cache */
	union {
		struct {
			spinlock_t txlock; /* tx p1k cache, iv */
			struct tkip_ctx tx;
			struct tkip_ctx_rx rx[NUM_RX_DATA_QUEUES];
			u32 mic_failures;
		} tkip;
		struct {
			u8 rx_pn[IEEE80211_NUM_RX_PN_QUEUES][IEEE80211_CCMP_PN_LEN];
			struct crypto_ccm_ctx tfm;
			u32 replays;
		} ccmp;
		struct {
			u8 rx_pn[IEEE80211_CMAC_PN_LEN];
			struct crypto_cmac_ctx tfm;
			u32 replays, icverrors;
		} aes_cmac;
		struct {
			u8 rx_pn[IEEE80211_GMAC_PN_LEN];
			struct crypto_gcm_ctx tfm;
			u32 replays, icverrors;
		} aes_gmac;
		struct {
			u8 rx_pn[IEEE80211_NUM_RX_PN_QUEUES][IEEE80211_GCMP_PN_LEN];
			struct crypto_gcm_ctx tfm;
			u32 replays;
		} gcmp;
		struct {
			u32 iv; /* next WEP IV (24 bits) */
		} wep;
		struct {
			u8 rx_pn[IEEE80211_NUM_RX_PN_QUEUES][IEEE80211_MAX_PN_LEN];
		} gen;
	} u;
	struct rcu_head rcu;
	/* must be last: key material follows (conf.key[]) */
	struct ieee80211_key_conf conf;
};

static inline struct ieee80211_key *key_conf_to_key(struct ieee80211_key_conf *c)
{
	return container_of(c, struct ieee80211_key, conf);
}

/* ---- channel contexts ---- */
enum ieee80211_chanctx_mode {
	IEEE80211_CHANCTX_SHARED,
	IEEE80211_CHANCTX_EXCLUSIVE,
};

struct ieee80211_chanctx {
	struct list_head list; /* local->chanctx_list, wiphy lock */
	struct rcu_head rcu_head;
	enum ieee80211_chanctx_mode mode;
	bool driver_present;
	int refcount; /* links assigned */
	struct ieee80211_chan_req req;
	/* must be last: drv_priv */
	struct ieee80211_chanctx_conf conf;
};

/* ---- fragment reassembly ---- */
struct ieee80211_fragment_entry {
	struct sk_buff_head skb_list;
	unsigned long first_frag_time;
	u16 seq;
	u16 last_frag;
	u32 extra_len; /* bytes of the fragments after the first, <= MSDU */
	u8 rx_queue;
	u8 check_sequential_pn:1, is_protected:1;
	u8 last_pn[6];
	unsigned int key_color;
};

struct ieee80211_fragment_cache {
	spinlock_t lock;
	struct ieee80211_fragment_entry entries[IEEE80211_FRAGMENT_MAX];
	unsigned int next;
};

/* ---- RX reorder (A-MPDU receive sessions) ---- */
struct tid_ampdu_rx {
	struct rcu_head rcu_head;
	spinlock_t reorder_lock;
	u64 reorder_buf_filtered;
	struct sk_buff_head *reorder_buf;
	unsigned long *reorder_time;
	struct sta_info *sta;
	struct timer_list session_timer;
	struct timer_list reorder_timer;
	unsigned long last_rx;
	u16 head_seq_num;
	u16 stored_mpdu_num;
	u16 ssn;
	u16 buf_size;
	u16 timeout;
	u8 tid;
	u8 auto_seq:1, removed:1, started:1;
};

/* ---- A-MPDU transmit sessions (agg_tx.c) ---- */
/* tid_ampdu_tx->state bits */
enum {
	HT_AGG_STATE_DRV_READY, /* the driver accepted the session */
	HT_AGG_STATE_RESPONSE_RECEIVED, /* the peer accepted it */
	HT_AGG_STATE_OPERATIONAL, /* frames go out as A-MPDU */
	HT_AGG_STATE_STOPPING, /* tear-down in progress */
	HT_AGG_STATE_WANT_START, /* queued for the session work */
	HT_AGG_STATE_WANT_STOP, /* stop requested (any context) */
	HT_AGG_STATE_START_CB, /* driver: ready (irqsafe callback) */
	HT_AGG_STATE_STOP_CB, /* driver: stopped (irqsafe callback) */
	HT_AGG_STATE_SENT_ADDBA, /* the ADDBA request went out */
};

struct tid_ampdu_tx {
	struct rcu_head rcu_head;
	struct timer_list session_timer; /* inactivity (peer's timeout) */
	struct timer_list addba_resp_timer; /* waiting for the response */
	struct sta_info *sta;
	unsigned long state; /* HT_AGG_STATE_* bits */
	unsigned long last_tx; /* jiffies of the last frame (timeout) */
	u16 timeout; /* TUs, 0 = none */
	u16 buf_size; /* the peer's reorder window */
	u16 ssn; /* starting sequence number */
	u8 dialog_token;
	u8 stop_initiator; /* WLAN_BACK_INITIATOR / _RECIPIENT */
	u8 tid;
	bool tx_stop; /* we stop: send DELBA once the driver is done */
	bool amsdu; /* the peer takes A-MSDUs inside the A-MPDU */
};

struct sta_ampdu_mlme {
	struct tid_ampdu_rx __rcu *tid_rx[IEEE80211_NUM_TIDS];
	/* TX: tid_tx[] is the live session (RCU for the transmit path,
	 * written under sta->lock with the wiphy lock held); a requested
	 * session waits in tid_start_tx[] (sta->lock) until the session
	 * work takes it over. */
	struct tid_ampdu_tx __rcu *tid_tx[IEEE80211_NUM_TIDS];
	struct tid_ampdu_tx *tid_start_tx[IEEE80211_NUM_TIDS];
	unsigned long last_addba_req_time[IEEE80211_NUM_TIDS];
	u8 addba_req_num[IEEE80211_NUM_TIDS];
	u8 tid_rx_token[IEEE80211_NUM_TIDS];
	unsigned long tid_rx_timer_expired[BITS_TO_LONGS(IEEE80211_NUM_TIDS)];
	unsigned long tid_rx_stop_requested[BITS_TO_LONGS(IEEE80211_NUM_TIDS)];
	unsigned long tid_rx_manage_offl[BITS_TO_LONGS(2 * IEEE80211_NUM_TIDS)];
	unsigned long agg_session_valid[BITS_TO_LONGS(IEEE80211_NUM_TIDS)];
	unsigned long unexpected_agg[BITS_TO_LONGS(IEEE80211_NUM_TIDS)];
	struct wiphy_work work;
	u8 dialog_token_allocator;
};

/* ---- stations ---- */
enum ieee80211_sta_info_flags {
	WLAN_STA_AUTH,
	WLAN_STA_ASSOC,
	WLAN_STA_PS_STA,
	WLAN_STA_AUTHORIZED,
	WLAN_STA_SHORT_PREAMBLE,
	WLAN_STA_WDS,
	WLAN_STA_CLEAR_PS_FILT,
	WLAN_STA_MFP,
	WLAN_STA_BLOCK_BA,
	WLAN_STA_PS_DRIVER,
	WLAN_STA_PSPOLL,
	WLAN_STA_TDLS_PEER,
	WLAN_STA_TDLS_PEER_AUTH,
	WLAN_STA_UAPSD,
	WLAN_STA_SP,
	WLAN_STA_4ADDR_EVENT,
	WLAN_STA_INSERTED,
	WLAN_STA_RATE_CONTROL,
	WLAN_STA_TOFFSET_KNOWN,
	WLAN_STA_MPSP_OWNER,
	WLAN_STA_MPSP_RECIPIENT,
	WLAN_STA_PS_DELIVER,
	WLAN_STA_USES_ENCRYPTION,
	WLAN_STA_DECAP_OFFLOAD,
	NUM_WLAN_STA_FLAGS,
};

DECLARE_EWMA(signal, 10, 8)
DECLARE_EWMA(avg_signal, 10, 8)

struct ieee80211_sta_rx_stats {
	unsigned long packets;
	unsigned long last_rx;
	unsigned long num_duplicates;
	unsigned long fragments;
	unsigned long dropped;
	int last_signal;
	u8 chains;
	s8 chain_signal_last[IEEE80211_MAX_CHAINS];
	u32 last_rate; /* packed (STA_STATS_*) */
	u64 bytes;
	u64 msdu[IEEE80211_NUM_TIDS + 1];
};

/* packed last RX rate */
#define STA_STATS_RATE_INVALID 0

struct link_sta_info {
	u8 addr[ETH_ALEN];
	u8 link_id;
	struct sta_info *sta;
	struct ieee80211_sta_rx_stats rx_stats;
	struct {
		struct ewma_signal signal;
		struct ewma_signal chain_signal[IEEE80211_MAX_CHAINS];
	} rx_stats_avg;
	struct {
		unsigned long filtered;
		unsigned long retry_failed, retry_count;
		unsigned int lost_packets;
		unsigned long last_tdls_pkt_time;
		u64 msdu_retries[IEEE80211_NUM_TIDS + 1];
		u64 msdu_failed[IEEE80211_NUM_TIDS + 1];
		unsigned long last_ack;
		s8 last_ack_signal;
		bool ack_signal_filled;
		struct ewma_avg_signal avg_ack_signal;
	} status_stats;
	struct {
		u64 packets[IEEE80211_NUM_ACS];
		u64 bytes[IEEE80211_NUM_ACS];
		struct ieee80211_tx_rate last_rate;
		struct rate_info last_rate_info;
		u64 msdu[IEEE80211_NUM_TIDS + 1];
	} tx_stats;
	enum ieee80211_sta_rx_bandwidth cur_max_bandwidth;
	struct ieee80211_link_sta *pub;
};

struct airtime_info {
	u64 rx_airtime;
	u64 tx_airtime;
	s32 deficit;
};

struct sta_info {
	struct list_head list; /* local->sta_list, wiphy lock + RCU */
	struct list_head free_list; /* __sta_info_flush, wiphy lock */
	struct hlist_node hash_node; /* local->sta_hash, wiphy lock + RCU */
	struct rcu_head rcu_head;
	u8 addr[ETH_ALEN];
	struct ieee80211_local *local;
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_key __rcu *gtk[N80211_NUM_GROUP_KEYS];
	struct ieee80211_key __rcu *ptk[NUM_DEFAULT_KEYS];
	u8 ptk_idx;
	struct rate_control_ref *rate_ctrl;
	void *rate_ctrl_priv;
	spinlock_t rate_ctrl_lock;
	spinlock_t lock;
	struct ieee80211_fast_tx __rcu *fast_tx;
	struct ieee80211_fast_rx __rcu *fast_rx;
	unsigned long _flags[BITS_TO_LONGS(NUM_WLAN_STA_FLAGS)];
	enum ieee80211_sta_state sta_state;
	bool uploaded;
	bool removed;
	u16 listen_interval;
	/* RX duplicate detection, one sequence control per TID + non-QoS */
	__le16 last_seq_ctrl[IEEE80211_NUM_TIDS + 1];
	/* RX TKIP Michael MIC: the last MSDU's TID for the report */
	u16 tid_seq[IEEE80211_QOS_CTL_TID_MASK + 1]; /* TX sequence numbers */
	struct sta_ampdu_mlme ampdu_mlme;
	struct airtime_info airtime[IEEE80211_NUM_ACS];
	u16 airtime_weight;
	struct ieee80211_fragment_cache frags;
	/* AP power save (ps.c): frames held while the station dozes that
	 * have no TXQ to wait in, the TIDs the driver holds frames for
	 * (ieee80211_sta_set_buffered), the service period of U-APSD */
	struct sk_buff_head ps_tx_buf[IEEE80211_NUM_ACS];
	unsigned long driver_buffered_tids;
	unsigned long txq_buffered_tids;
	unsigned long ps_start; /* jiffies: the station began to doze */
	unsigned long sp_start; /* jiffies: the U-APSD service period began */
	bool tim_set; /* our TIM bit for it, local->tim_lock */
	/* airtime queue limit: transmit airtime in flight (us) */
	atomic_t airtime_pending[IEEE80211_NUM_ACS];
	unsigned long assoc_at;
	u64 assoc_at_ns;
	struct link_sta_info deflink;
	struct link_sta_info __rcu *link[IEEE80211_MLD_MAX_NUM_LINKS];
	/* must be last: drv_priv */
	struct ieee80211_sta sta;
};

static inline struct sta_info *container_of_sta(struct ieee80211_sta *pub)
{
	return container_of(pub, struct sta_info, sta);
}

#define set_sta_flag(sta, f) set_bit((f), (sta)->_flags)
#define clear_sta_flag(sta, f) clear_bit((f), (sta)->_flags)
#define test_sta_flag(sta, f) test_bit((f), (sta)->_flags)
#define test_and_clear_sta_flag(sta, f) test_and_clear_bit((f), (sta)->_flags)
#define test_and_set_sta_flag(sta, f) test_and_set_bit((f), (sta)->_flags)

/* ---- AP mode (ap.c) and power save (ps.c) ---- */
#define N80211_PS_BC_BUF_MAX 128 /* multicast frames held for the DTIM */
#define STA_MAX_TX_BUFFER 64 /* frames per AC held for a dozing station */
#define TOTAL_MAX_TX_BUFFER 512 /* frames held for all dozing stations */
#define STA_TX_BUFFER_EXPIRE (10 * HZ)
#define STA_INFO_CLEANUP_INTERVAL (10 * HZ)

/* A beacon template (RCU; replaced as a whole, freed after a grace
 * period).  head: the frame up to the TIM element, tail: after it. */
struct beacon_data {
	u8 *head, *tail;
	int head_len, tail_len;
	u16 cntdwn_counter_offsets[IEEE80211_MAX_CNTDWN_COUNTERS_NUM];
	u8 cntdwn_current_counter;
	struct rcu_head rcu_head;
	/* head and tail follow */
};

/* A frame template user space gave (probe response, FILS discovery,
 * unsolicited broadcast probe response), RCU. */
struct n80211_tmpl {
	struct rcu_head rcu_head;
	int len;
	u32 interval; /* TUs (FILS/unsolicited probe response) */
	u8 data[];
};

/* Power save of the stations of an AP interface: the traffic indication
 * map (bit 0 = buffered group traffic, bit AID = the station's frames),
 * group frames held for the next DTIM beacon.  tim and the counters under
 * local->tim_lock (bh). */
struct ps_data {
	u8 tim[sizeof(unsigned long) * BITS_TO_LONGS(IEEE80211_MAX_AID + 1)]
		__aligned(sizeof(unsigned long));
	struct sk_buff_head bc_buf;
	atomic_t num_sta_ps; /* associated stations dozing */
	int dtim_count; /* beacons until the next DTIM */
	bool dtim_bc_mc; /* this beacon is a DTIM with group traffic */
};

struct ieee80211_if_ap {
	struct ps_data ps; /* shared with the AP's VLANs */
	/* the running AP VLAN interfaces of this AP (u.vlan.list; changed
	 * under the wiphy lock, walked under RCU on the data path) */
	struct list_head vlans;
	atomic_t num_mcast_sta; /* authorized stations (group traffic) */
	bool active; /* beaconing (START_AP .. STOP_AP) */
	bool isolate; /* no frames between stations of the BSS */
	bool multicast_to_unicast;
};

/* An AP VLAN: a net device of its own for some stations of an AP (dynamic
 * VLANs: the stations hostapd assigns; WDS: the one 4-address station).
 * Not an interface of the driver: it shares the AP's channel, beacon,
 * power save buffers and vif; driver calls go to the AP. */
struct ieee80211_if_vlan {
	struct list_head list; /* the AP's u.ap.vlans */
	/* the 4-address station of a WDS VLAN (RCU, wiphy lock) */
	struct sta_info __rcu *sta;
	atomic_t num_mcast_sta; /* authorized stations (group traffic) */
};

/* the AP side of a link: the templates (RCU, wiphy lock for writers) */
struct ieee80211_link_data_ap {
	struct beacon_data __rcu *beacon;
	struct n80211_tmpl __rcu *probe_resp;
	struct n80211_tmpl __rcu *fils_discovery;
	struct n80211_tmpl __rcu *unsol_bcast_probe_resp;
};

/* ---- the managed (client) interface ---- */
enum ieee80211_conn_mode {
	IEEE80211_CONN_MODE_S1G,
	IEEE80211_CONN_MODE_LEGACY,
	IEEE80211_CONN_MODE_HT,
	IEEE80211_CONN_MODE_VHT,
	IEEE80211_CONN_MODE_HE,
	IEEE80211_CONN_MODE_EHT,
};

enum ieee80211_conn_bw_limit {
	IEEE80211_CONN_BW_LIMIT_20,
	IEEE80211_CONN_BW_LIMIT_40,
	IEEE80211_CONN_BW_LIMIT_80,
	IEEE80211_CONN_BW_LIMIT_160,
	IEEE80211_CONN_BW_LIMIT_320,
};

struct ieee80211_conn_settings {
	enum ieee80211_conn_mode mode;
	enum ieee80211_conn_bw_limit bw_limit;
};

struct ieee80211_mgd_auth_data {
	struct cfg80211_bss *bss;
	unsigned long timeout;
	int tries;
	u16 algorithm, expected_transaction;
	unsigned long userspace_handles_dh:1, done:1, waiting:1, peer_confirmed:1,
		timeout_started:1;
	u16 sae_trans, sae_status;
	size_t data_len;
	u8 key[WLAN_KEY_LEN_WEP104];
	u8 key_len, key_idx;
	u8 ap_addr[ETH_ALEN] __aligned(2);
	u8 *data; /* SAE/FILS authentication body after the fixed fields */
	size_t ie_len;
	u8 ie[]; /* extra IEs (from user space) */
};

/* What net80211 keeps with each BSS of the wireless core's table
 * (cfg80211_bss priv, wiphy->bss_priv_size): the device's receive time
 * of the last beacon and probe response, for drivers that synchronise
 * their beacon timing to it (TIMING_BEACON_ONLY). */
struct ieee80211_bss {
	u32 device_ts_beacon, device_ts_presp;
	/* the legacy rate of the last beacon (NULL: none heard, or it came
	 * as HT/VHT) */
	struct ieee80211_rate *beacon_rate;
};

struct ieee80211_mgd_assoc_data {
	struct cfg80211_bss *bss;
	const u8 *supp_rates;
	u8 supp_rates_len;
	unsigned long timeout;
	int tries;
	u8 prev_ap_addr[ETH_ALEN];
	u8 ap_addr[ETH_ALEN] __aligned(2);
	u16 capability;
	bool wmm, uapsd;
	bool need_beacon;
	bool synced;
	bool timeout_started;
	bool comeback;
	bool s1g;
	bool spp_amsdu;
	bool use_mfp;
	struct ieee80211_conn_settings conn;
	struct cfg80211_chan_def chandef;
	u8 ssid[IEEE80211_MAX_SSID_LEN];
	u8 ssid_len;
	u16 ht_operation_mode;
	u8 *req_ies; /* the request's body after the fixed fields */
	size_t req_ies_len;
	size_t ie_len;
	u8 ie[]; /* user space IEs */
};

struct ieee80211_if_managed {
	struct timer_list timer;
	struct timer_list conn_mon_timer;
	struct timer_list bcn_mon_timer;
	struct wiphy_work monitor_work;
	struct wiphy_work beacon_connection_loss_work;
	struct wiphy_work csa_connection_drop_work;
	struct wiphy_delayed_work csa_work;
	struct wiphy_work work; /* the MLME timer's work */
	struct wiphy_work request_smps_work;
	unsigned long beacon_timeout;
	unsigned long probe_timeout;
	int probe_send_count;
	bool nullfunc_probe_acked;
	bool connection_loss;
	bool status_acked;
	bool status_received;
	__le16 status_fc;
	struct ieee80211_mgd_auth_data *auth_data;
	struct ieee80211_mgd_assoc_data *assoc_data;
	bool associated; /* from the association until set_disassoc */
	bool powersave; /* user space asked for power save */
	bool use_4addr; /* 4-address frames to and from the AP (WDS) */
	bool broken_ap;
	unsigned int flags; /* IEEE80211_STA_* */
	u8 dtim_period;
	u16 aid;
	bool have_beacon;
	u8 dialog_token_alloc;
	unsigned long last_beacon_signal_update;
	struct ewma_avg_signal ave_beacon_signal;
	unsigned int count_beacon_signal;
	int last_cqm_event_signal;
	s32 rssi_min_thold, rssi_max_thold;
	unsigned int beacon_loss_count;
	u8 *assoc_req_ies;
	size_t assoc_req_ies_len;
	u8 bssid[ETH_ALEN] __aligned(2); /* the connected AP */
	bool csa_waiting_bcn;
	bool csa_blocked_tx;
	struct cfg80211_chan_def csa_chandef;
	unsigned long sa_query_start;
	struct wiphy_delayed_work sa_query_work;
	u8 sa_query_trans_id[WLAN_SA_QUERY_TR_ID_LEN];
	int sa_query_count;
	struct ieee80211_sta_tx_tspec_dummy {
		u8 dummy;
	} tspec_dummy;
};

/* managed flags (mgd->flags) */
#define IEEE80211_STA_CONNECTION_POLL BIT(1)
#define IEEE80211_STA_CONTROL_PORT BIT(2)
#define IEEE80211_STA_MFP_ENABLED BIT(6)
#define IEEE80211_STA_UAPSD_ENABLED BIT(7)
#define IEEE80211_STA_NULLFUNC_ACKED BIT(8)
#define IEEE80211_STA_ENABLE_RRM BIT(15)
#define IEEE80211_STA_BEACON_POLL BIT(16)

struct ieee80211_if_mntr {
	u32 flags; /* MONITOR_FLAG_* */
	u8 mu_follow_addr[ETH_ALEN] __aligned(2);
	struct list_head list; /* local->mon_list */
};

/* ---- the link of an interface ---- */
struct ieee80211_link_data_managed {
	u8 bssid[ETH_ALEN] __aligned(2);
	u8 dtim_period;
	enum ieee80211_smps_mode req_smps, driver_smps_mode;
	struct ieee80211_conn_settings conn;
	s16 p2p_noa_index;
	bool tdls_chan_switch_prohibited;
	bool disable_wmm_tracking;
	bool have_beacon;
	bool tracking_signal_avg;
	int wmm_last_param_set;
	int mu_edca_last_param_set;
	u8 bss_param_ch_cnt;
	struct cfg80211_bss *bss;
	u32 beacon_crc;
	bool beacon_crc_valid;
	unsigned long beacon_loss_time;
};

struct ieee80211_link_data {
	struct ieee80211_sub_if_data *sdata;
	unsigned int link_id;
	struct list_head assigned_chanctx_list;
	struct list_head reserved_chanctx_list;
	struct ieee80211_key __rcu *gtk[N80211_NUM_GROUP_KEYS];
	struct ieee80211_key __rcu *default_multicast_key;
	struct ieee80211_key __rcu *default_mgmt_key;
	struct ieee80211_key __rcu *default_beacon_key;
	bool operating_11g_mode;
	struct ieee80211_chan_req csa_chanreq;
	bool csa_block_tx;
	struct wiphy_work csa_finalize_work;
	struct ieee80211_tx_queue_params tx_conf[IEEE80211_NUM_ACS];
	int user_power_level; /* in dBm */
	int ap_power_level; /* in dBm */
	bool radar_required;
	struct ieee80211_chan_req chanreq;
	struct ieee80211_chanctx *reserved;
	struct ieee80211_link_data_managed mgd;
	struct ieee80211_link_data_ap ap; /* AP templates (ap.c) */
	enum ieee80211_smps_mode smps_mode; /* our own (ps.c) */
	struct ieee80211_bss_conf *conf;
};

/* sub_if_data state bits */
enum ieee80211_sdata_state_bits {
	SDATA_STATE_RUNNING,
	SDATA_STATE_OFFCHANNEL,
	SDATA_STATE_OFFCHANNEL_BEACON_STOPPED,
};

struct ieee80211_sub_if_data {
	struct list_head list; /* local->interfaces, wiphy lock + iflist + RCU */
	struct wireless_dev wdev;
	struct list_head key_list; /* wiphy lock */
	int crypto_tx_tailroom_needed_cnt;
	int crypto_tx_tailroom_pending_dec;
	struct net_device *dev;
	struct ieee80211_local *local;
	unsigned int flags; /* IEEE80211_SDATA_* */
	unsigned long state;
	char name[IFNAMSIZ];
	struct ieee80211_fragment_cache frags;
	u16 noack_map;
	u8 wmm_acm;
	struct ieee80211_key __rcu *keys[NUM_DEFAULT_KEYS]; /* WEP defaults */
	struct ieee80211_key __rcu *default_unicast_key;
	atomic_t sequence_number; /* non-QoS and management frames (<< 4) */
	u16 mld_mcast_seq;
	__be16 control_port_protocol;
	bool control_port_no_encrypt;
	bool control_port_no_preauth;
	bool control_port_over_nl80211;
	atomic_t num_tx_queued; /* frames waiting in this interface's TXQs */
	bool netif_stopped_backlog;
	struct mac80211_qos_map __rcu *qos_map;
	struct wiphy_work work; /* frames in skb_queue for the MLME */
	struct sk_buff_head skb_queue;
	struct sk_buff_head status_queue;
	struct wiphy_work reconf_filter_work;
	int user_txpower_level;
	u32 rc_rateidx_mask[NUM_NL80211_BANDS];
	bool rc_has_mcs_mask[NUM_NL80211_BANDS];
	u8 rc_rateidx_mcs_mask[NUM_NL80211_BANDS][IEEE80211_HT_MCS_MASK_LEN];
	struct ieee80211_link_data deflink;
	struct ieee80211_link_data __rcu *link[IEEE80211_MLD_MAX_NUM_LINKS];
	u32 desired_mcast_stypes; /* frame registrations */
	bool rx_mcast_action_reg;
	union {
		struct ieee80211_if_managed mgd;
		struct ieee80211_if_mntr mntr;
		struct ieee80211_if_ap ap;
		struct ieee80211_if_vlan vlan;
	} u;
	/* the AP an interface belongs to: &u.ap of an AP while it is up, the
	 * AP's &u.ap for an AP VLAN (set when the VLAN is created on the
	 * AP's address, kept while it runs), NULL otherwise */
	struct ieee80211_if_ap *bss;
	u64 rx_dropped, tx_dropped;
	/* must be last: vif.drv_priv */
	struct ieee80211_vif vif;
};

#define IEEE80211_SDATA_ALLMULTI BIT(0)
#define IEEE80211_SDATA_DONT_BRIDGE_PACKETS BIT(3)
#define IEEE80211_SDATA_DISCONNECT_RESUME BIT(4)
#define IEEE80211_SDATA_IN_DRIVER BIT(5)
#define IEEE80211_SDATA_DISCONNECT_HW_RESTART BIT(6)

static inline struct ieee80211_sub_if_data *
vif_to_sdata(struct ieee80211_vif *p)
{
	return container_of(p, struct ieee80211_sub_if_data, vif);
}

#define IEEE80211_DEV_TO_SUB_IF(dev) \
	((struct ieee80211_sub_if_data *)netdev_priv(dev))
#define IEEE80211_WDEV_TO_SUB_IF(wd) \
	container_of(wd, struct ieee80211_sub_if_data, wdev)

static inline bool ieee80211_sdata_running(struct ieee80211_sub_if_data *s)
{
	return test_bit(SDATA_STATE_RUNNING, &s->state);
}

#define sdata_info(sdata, fmt, ...) \
	pr_info("%s: " fmt, (sdata)->name, ##__VA_ARGS__)
#define sdata_dbg(sdata, fmt, ...) \
	pr_debug("%s: " fmt, (sdata)->name, ##__VA_ARGS__)
#define sdata_err(sdata, fmt, ...) \
	pr_err("%s: " fmt, (sdata)->name, ##__VA_ARGS__)

/* ---- the radio ---- */
enum {
	SCAN_SW_SCANNING,
	SCAN_HW_SCANNING,
	SCAN_ONCHANNEL_SCANNING,
	SCAN_COMPLETED,
	SCAN_ABORTED,
	SCAN_HW_CANCELLED,
	SCAN_BEACON_WAIT,
	SCAN_BEACON_DONE,
};

enum mac80211_scan_state {
	SCAN_DECISION,
	SCAN_SET_CHANNEL,
	SCAN_SEND_PROBE,
	SCAN_SUSPEND,
	SCAN_RESUME,
	SCAN_ABORT,
};

struct ieee80211_roc_work {
	struct list_head list;
	struct ieee80211_sub_if_data *sdata;
	struct ieee80211_channel *chan;
	bool started, abort, hw_begun, notified;
	bool on_channel;
	unsigned long start_time;
	u32 duration, req_duration;
	sk_buff_t *frame;
	u64 cookie, mgmt_tx_cookie;
	enum ieee80211_roc_type type;
};

struct rate_control_ref {
	const struct rate_control_ops *ops;
	void *priv;
};

#define N80211_ACK_STATUS_MAX 64

struct ieee80211_local {
	/* must be first: hw_to_local() */
	struct ieee80211_hw hw;
	const struct ieee80211_ops *ops;
	struct workqueue_struct *workqueue;
	unsigned long queue_stop_reasons[IEEE80211_MAX_QUEUES];
	int q_stop_reasons[IEEE80211_MAX_QUEUES][IEEE80211_QUEUE_STOP_REASONS];
	spinlock_t queue_stop_reason_lock; /* irqsave */
	int open_count;
	int monitors, virt_monitors, tx_mntrs;
	unsigned int filter_flags; /* FIF_* */
	unsigned int tx_headroom; /* driver needs + status + IV room */
	int hw_scan_ies_room;
	bool wiphy_ciphers_allocated;
	bool use_chanctx; /* always true here (emulated or real) */
	bool emulate_chanctx;
	bool started;
	bool in_reconfig;
	bool reconfig_failure;
	bool suspended;
	bool suspending;
	bool resuming;
	bool quiescing;
	bool registered;
	/* IPv4 address changes of the interfaces (ARP filter list) */
	struct inetaddr_notifier ifa_notifier;
	bool rx_mcast_action_reg;
	int fif_fcsfail, fif_plcpfail, fif_control, fif_other_bss, fif_pspoll,
		fif_probe_req;
	bool probe_req_reg;
	struct wiphy_work reconfig_filter;
	/* interfaces */
	struct list_head interfaces;
	struct mutex iflist_mtx; /* non-atomic iterators */
	struct list_head mon_list; /* monitor interfaces, RCU */
	struct ieee80211_sub_if_data __rcu *monitor_sdata;
	struct ieee80211_chan_req monitor_chanreq;
	/* stations */
	struct hlist_head sta_hash[N80211_STA_HASH_SIZE];
	struct list_head sta_list;
	int num_sta;
	int sta_generation;
	/* TX */
	struct tasklet_struct tx_pending_tasklet;
	struct tasklet_struct wake_txqs_tasklet;
	struct sk_buff_head pending[IEEE80211_MAX_QUEUES];
	spinlock_t active_txq_lock[IEEE80211_NUM_ACS];
	struct list_head active_txqs[IEEE80211_NUM_ACS];
	u16 schedule_round[IEEE80211_NUM_ACS];
	u16 airtime_flags;
	u32 aql_threshold;
	/* frames held in every station's ps_tx_buf (ps.c), at most
	 * TOTAL_MAX_TX_BUFFER */
	atomic_t total_ps_buffered;
	/* TX status of frames whose sender waits for it (ack_status) */
	spinlock_t ack_status_lock;
	struct {
		sk_buff_t *skb; /* a private copy of the frame as user space
				 * gave it (802.3 for the control port) */
		struct ieee80211_sub_if_data *sdata;
		u64 cookie;
		unsigned long time;
		bool used;
		bool ctrl_port;
		bool probe; /* PROBE_CLIENT null frame (ap.c) */
	} ack_status[N80211_ACK_STATUS_MAX];
	u64 roc_cookie_counter;
	/* RX / TX status from interrupt context */
	struct tasklet_struct tasklet;
	struct sk_buff_head skb_queue; /* ieee80211_rx_irqsafe */
	struct sk_buff_head skb_queue_unreliable; /* tx status irqsafe */
	/* rate control */
	struct rate_control_ref *rate_ctrl;
	/* channel */
	struct list_head chanctx_list;
	struct cfg80211_chan_def dflt_chandef;
	struct cfg80211_chan_def scan_chandef;
	struct ieee80211_channel *tmp_channel;
	struct ieee80211_channel *hw_scan_chan_dummy;
	/* scanning */
	unsigned long scanning;
	struct cfg80211_ssid scan_ssid;
	struct cfg80211_scan_request *int_scan_req;
	struct cfg80211_scan_request __rcu *scan_req;
	struct ieee80211_scan_request *hw_scan_req;
	struct ieee80211_sub_if_data __rcu *scan_sdata;
	int scan_channel_idx;
	int scan_ies_len;
	int hw_scan_ies_bufsize;
	struct cfg80211_scan_info scan_info;
	enum mac80211_scan_state next_scan_state;
	struct wiphy_delayed_work scan_work;
	unsigned long leave_oper_channel_time;
	enum nl80211_band hw_scan_band;
	struct cfg80211_sched_scan_request __rcu *sched_scan_req;
	struct ieee80211_sub_if_data __rcu *sched_scan_sdata;
	/* the driver's "scheduled scan stopped", under the wiphy lock */
	struct wiphy_work sched_scan_stopped_work;
	u8 scan_addr[ETH_ALEN];
	/* off-channel */
	struct list_head roc_list;
	struct wiphy_work hw_roc_start, hw_roc_done;
	struct wiphy_delayed_work roc_work;
	unsigned long hw_roc_start_time;
	/* restart */
	struct work_struct restart_work;
	struct wiphy_work radar_detected_work;
	struct wiphy_delayed_work dynamic_ps_enable_work;
	/* client power save driven by the stack (ps.c) */
	struct ieee80211_sub_if_data *ps_sdata; /* the one PS interface */
	struct timer_list dynamic_ps_timer;
	struct wiphy_work dynamic_ps_disable_work;
	bool pspolling; /* PS-Poll answered with more data */
	unsigned long dynamic_ps_last_tx; /* jiffies of the last data frame */
	/* AP power save */
	spinlock_t tim_lock; /* ps_data tim and counters, bh */
	struct timer_list sta_cleanup; /* expiry of held frames */
	/* airtime queue limit (AQL): per-AC transmit airtime in flight */
	atomic_t aql_total_pending_airtime;
	atomic_t aql_ac_pending_airtime[IEEE80211_NUM_ACS];
	u32 aql_txq_limit_low[IEEE80211_NUM_ACS];
	u32 aql_txq_limit_high[IEEE80211_NUM_ACS];
	/* power / configuration */
	int user_power_level;
	u8 rx_chains;
	u8 sband_allocated;
	int dynamic_ps_forced_timeout;
	u16 wifi_wme_noack_test;
	/* frames for the MLME etc. */
	struct sk_buff_head rx_skb_queue;
	/* statistics */
	unsigned long tx_handlers_drop, tx_handlers_queued;
	unsigned long tx_handlers_drop_wep, tx_handlers_drop_not_assoc;
	unsigned long tx_handlers_drop_unauth_port;
	unsigned long rx_handlers_drop, rx_handlers_queued;
	unsigned long rx_handlers_drop_nullfunc, rx_handlers_drop_defrag;
	unsigned long tx_expand_skb_head, tx_expand_skb_head_cloned;
	unsigned long rx_expand_skb_head_defrag, rx_handlers_fragments;
	unsigned long tx_status_drop;
	unsigned long dot11TransmittedFragmentCount;
	unsigned long dot11MulticastTransmittedFrameCount;
	unsigned long dot11FailedCount;
	unsigned long dot11RetryCount;
	unsigned long dot11MultipleRetryCount;
	unsigned long dot11FrameDuplicateCount;
	unsigned long dot11ReceivedFragmentCount;
	unsigned long dot11MulticastReceivedFrameCount;
	unsigned long dot11TransmittedFrameCount;
	unsigned long dot11RTSSuccessCount;
	unsigned long dot11RTSFailureCount;
	unsigned long dot11FCSErrorCount;
	/* bands we built for scan IEs */
	struct ieee80211_supported_band *sband_copy[NUM_NL80211_BANDS];
	/* the extended capabilities the radio offers (the wiphy's, unless
	 * the driver set its own before registering) */
	u8 ext_capa[8];
	/* must be last-ish: driver private data follows at hw.priv */
};

static inline struct ieee80211_local *hw_to_local(struct ieee80211_hw *hw)
{
	return container_of(hw, struct ieee80211_local, hw);
}

static inline bool ieee80211_hw_check_local(struct ieee80211_local *l,
					    enum ieee80211_hw_flags f)
{
	return test_bit(f, l->hw.flags);
}
#define n80211_hw_check(local, flg) \
	ieee80211_hw_check_local((local), IEEE80211_HW_##flg)

static inline struct ieee80211_local *wdev_to_local(struct wireless_dev *wdev)
{
	return wiphy_priv(wdev->wiphy);
}

/* ---- element parsing (parse.c) ---- */
struct ieee802_11_elems {
	const u8 *ie_start;
	size_t total_len;
	u32 crc;
	const u8 *ssid;
	const u8 *supp_rates;
	const u8 *ds_params;
	const struct ieee80211_tim_ie *tim;
	const u8 *rsn;
	const u8 *rsnx;
	const u8 *erp_info;
	const u8 *ext_supp_rates;
	const u8 *wmm_info;
	const u8 *wmm_param;
	const struct ieee80211_ht_cap *ht_cap_elem;
	const struct ieee80211_ht_operation *ht_operation;
	const struct ieee80211_vht_cap *vht_cap_elem;
	const struct ieee80211_vht_operation *vht_operation;
	const u8 *opmode_notif;
	const u8 *he_cap;
	const struct ieee80211_he_operation *he_operation;
	const struct ieee80211_he_6ghz_capa *he_6ghz_capa;
	const struct ieee80211_mu_edca_param_set *mu_edca_param_set;
	const struct ieee80211_he_spr *he_spr;
	const u8 *uora_element;
	const struct ieee80211_bss_max_idle_period_ie *max_idle_period_ie;
	const u8 *eht_cap;
	const struct ieee80211_eht_operation *eht_operation;
	const u8 *mic; /* MME */
	const struct ieee80211_timeout_interval_ie *timeout_int;
	const u8 *country_elem;
	const u8 *pwr_constr_elem;
	const u8 *cisco_dtpc_elem;
	const struct ieee80211_channel_sw_ie *ch_switch_ie;
	const struct ieee80211_ext_chansw_ie *ext_chansw_ie;
	const struct ieee80211_wide_bw_chansw_ie *wide_bw_chansw_ie;
	const u8 *max_channel_switch_time;
	const u8 *sec_chan_offs;
	const u8 *ext_capab;
	const struct ieee80211_addba_ext_ie *addba_ext_ie;
	const u8 *aid_resp;
	u8 ssid_len;
	u8 supp_rates_len;
	u8 tim_len;
	u8 rsn_len;
	u8 rsnx_len;
	u8 ext_supp_rates_len;
	u8 wmm_info_len;
	u8 wmm_param_len;
	u8 he_cap_len;
	u8 eht_cap_len;
	u8 mic_len;
	u8 country_elem_len;
	u8 ext_capab_len;
	u8 dtim_count;
	u8 dtim_period;
	/* whether a parse error occurred while retrieving these elements */
	bool parse_error;
};

struct ieee80211_elems_parse_params {
	const u8 *start;
	size_t len;
	bool action;
	u64 filter;
	u32 crc;
	struct cfg80211_bss *bss;
	int link_id;
	bool from_ap;
	u8 type; /* frame type and subtype (IEEE80211_FTYPE_|STYPE_) */
	enum ieee80211_conn_mode mode;
};

struct ieee802_11_elems *
ieee802_11_parse_elems_full(struct ieee80211_elems_parse_params *params);
static inline struct ieee802_11_elems *
ieee802_11_parse_elems(const u8 *start, size_t len, bool action,
		       struct cfg80211_bss *bss)
{
	struct ieee80211_elems_parse_params p = {
		.start = start, .len = len, .action = action, .bss = bss,
		.link_id = -1,
	};

	return ieee802_11_parse_elems_full(&p);
}

/* ---- capability conversion (caps.c) ---- */
bool ieee80211_ht_cap_ie_to_sta_ht_cap(struct ieee80211_sub_if_data *sdata,
				       struct ieee80211_supported_band *sband,
				       const struct ieee80211_ht_cap *ht_cap_ie,
				       struct link_sta_info *link_sta);
void ieee80211_vht_cap_ie_to_sta_vht_cap(struct ieee80211_sub_if_data *sdata,
					 struct ieee80211_supported_band *sband,
					 const struct ieee80211_vht_cap *vht_cap_ie,
					 struct link_sta_info *link_sta);
void ieee80211_he_cap_ie_to_sta_he_cap(struct ieee80211_sub_if_data *sdata,
				       struct ieee80211_supported_band *sband,
				       const u8 *he_cap_ie, u8 he_cap_len,
				       const struct ieee80211_he_6ghz_capa *he_6ghz,
				       struct link_sta_info *link_sta);
void ieee80211_eht_cap_ie_to_sta_eht_cap(struct ieee80211_sub_if_data *sdata,
					 struct ieee80211_supported_band *sband,
					 const u8 *he_cap_ie, u8 he_cap_len,
					 const u8 *eht_cap_ie, u8 eht_cap_len,
					 struct link_sta_info *link_sta);
enum ieee80211_sta_rx_bandwidth
ieee80211_sta_cap_rx_bw(struct link_sta_info *link_sta);
void ieee80211_sta_init_bandwidth(struct link_sta_info *link_sta,
				  const struct cfg80211_chan_def *chandef);
void ieee80211_sta_init_nss(struct link_sta_info *link_sta);
u8 *ieee80211_ie_build_ht_cap(u8 *pos, struct ieee80211_sta_ht_cap *ht_cap,
			      u16 cap);
u8 *ieee80211_ie_build_vht_cap(u8 *pos, struct ieee80211_sta_vht_cap *vht_cap,
			       u32 cap);
u8 *ieee80211_ie_build_he_cap(u8 *pos, const struct ieee80211_sta_he_cap *he,
			      u8 *end, enum ieee80211_sta_rx_bandwidth bw);
u8 *ieee80211_ie_build_he_6ghz_cap(u8 *pos, u16 capa);
u8 *ieee80211_ie_build_eht_cap(u8 *pos, const struct ieee80211_sta_he_cap *he,
			       const struct ieee80211_sta_eht_cap *eht,
			       u8 *end);
u8 ieee80211_ie_len_he_cap(const struct ieee80211_sta_he_cap *he);
u8 ieee80211_ie_len_eht_cap(const struct ieee80211_sta_he_cap *he,
			    const struct ieee80211_sta_eht_cap *eht);
int ieee80211_chandef_from_elems(struct ieee80211_local *local,
				 struct ieee80211_channel *chan,
				 const struct ieee802_11_elems *elems,
				 struct ieee80211_conn_settings *conn,
				 struct cfg80211_chan_def *out);
void ieee80211_chandef_downgrade_n80211(struct cfg80211_chan_def *c,
					struct ieee80211_conn_settings *conn);
int ieee80211_chandef_from_elems_sdata(struct ieee80211_sub_if_data *sdata,
				       struct ieee80211_local *local,
				       struct ieee80211_channel *chan,
				       const struct ieee802_11_elems *elems,
				       struct ieee80211_conn_settings *conn,
				       struct cfg80211_chan_def *out);
u32 ieee80211_sta_get_rates(struct ieee80211_sub_if_data *sdata,
			    const struct ieee802_11_elems *elems,
			    enum nl80211_band band, u32 *basic_rates);

/* ---- main.c / util.c ---- */
extern const struct cfg80211_ops n80211_config_ops;
void ieee80211_configure_filter(struct ieee80211_local *local);
u32 ieee80211_reset_erp_info(struct ieee80211_sub_if_data *sdata);
int ieee80211_hw_config(struct ieee80211_local *local, u32 changed);
void ieee80211_hw_conf_init(struct ieee80211_local *local);
void ieee80211_link_info_change_notify(struct ieee80211_sub_if_data *sdata,
				       struct ieee80211_link_data *link,
				       u64 changed);
void ieee80211_vif_cfg_change_notify(struct ieee80211_sub_if_data *sdata,
				     u64 changed);
void ieee80211_bss_info_change_notify(struct ieee80211_sub_if_data *sdata,
				      u64 changed);
void ieee80211_set_wmm_default(struct ieee80211_link_data *link,
			       bool bss_notify, bool enable_qos);
void ieee80211_regulatory_limit_wmm_params(struct ieee80211_sub_if_data *s,
					   struct ieee80211_tx_queue_params *q,
					   int ac);
void ieee80211_stop_queue_by_reason(struct ieee80211_hw *hw, int queue,
				    enum queue_stop_reason reason,
				    bool refcounted);
void ieee80211_wake_queue_by_reason(struct ieee80211_hw *hw, int queue,
				    enum queue_stop_reason reason,
				    bool refcounted);
void ieee80211_stop_queues_by_reason(struct ieee80211_hw *hw,
				     unsigned long queues,
				     enum queue_stop_reason reason,
				     bool refcounted);
void ieee80211_wake_queues_by_reason(struct ieee80211_hw *hw,
				     unsigned long queues,
				     enum queue_stop_reason reason,
				     bool refcounted);
void ieee80211_stop_vif_queues(struct ieee80211_local *local,
			       struct ieee80211_sub_if_data *sdata,
			       enum queue_stop_reason reason);
void ieee80211_wake_vif_queues(struct ieee80211_local *local,
			       struct ieee80211_sub_if_data *sdata,
			       enum queue_stop_reason reason);
void ieee80211_flush_queues(struct ieee80211_local *local,
			    struct ieee80211_sub_if_data *sdata, bool drop);
unsigned long ieee80211_get_vif_queues(struct ieee80211_local *local,
				       struct ieee80211_sub_if_data *sdata);
void ieee80211_add_pending_skb(struct ieee80211_local *local, sk_buff_t *skb);
int ieee80211_reconfig(struct ieee80211_local *local);
/* What /sys says about the radio's start when an interface comes up and
 * about a restart after a firmware error: a failure is recorded on the
 * adapter's PCI function, a later success takes the line back (util.c). */
void n80211_report_start(struct ieee80211_local *local, int res);
void n80211_report_restart(struct ieee80211_local *local, int res);
void ieee80211_stop_device(struct ieee80211_local *local, bool suspend);
void ieee80211_restart_work(struct work_struct *work);
void ieee80211_tasklet_handler(struct tasklet_struct *t);
int ieee80211_frame_duration(enum nl80211_band band, size_t len, int rate,
			     int erp, int short_preamble);
int ieee80211_ave_rssi_internal(struct ieee80211_sub_if_data *sdata);
void ieee80211_send_nullfunc(struct ieee80211_local *local,
			     struct ieee80211_sub_if_data *sdata,
			     bool powersave);
sk_buff_t *ieee80211_build_probe_req(struct ieee80211_sub_if_data *sdata,
				     const u8 *src, const u8 *dst,
				     u32 ratemask, struct ieee80211_channel *chan,
				     const u8 *ssid, size_t ssid_len,
				     const u8 *ie, size_t ie_len, u32 flags);
int ieee80211_build_preq_ies(struct ieee80211_sub_if_data *sdata, u8 *buffer,
			     size_t buffer_len,
			     struct ieee80211_scan_ies *ie_desc,
			     const u8 *ie, size_t ie_len, u8 bands_used,
			     u32 *rate_masks, struct cfg80211_chan_def *chandef,
			     u32 flags);
void ieee80211_send_auth(struct ieee80211_sub_if_data *sdata, u16 transaction,
			 u16 auth_alg, u16 status, const u8 *extra,
			 size_t extra_len, const u8 *da, const u8 *bssid,
			 const u8 *key, u8 key_len, u8 key_idx, u32 tx_flags);
void ieee80211_send_deauth_disassoc(struct ieee80211_sub_if_data *sdata,
				    const u8 *da, const u8 *bssid, u16 stype,
				    u16 reason, bool send_frame, u8 *frame_buf);
u8 *ieee80211_add_srates_ie(struct ieee80211_sub_if_data *sdata, u8 *pos,
			    u8 *end, bool need_basic,
			    enum nl80211_band band, u32 basic_rates);
u8 *ieee80211_add_ext_srates_ie(struct ieee80211_sub_if_data *sdata, u8 *pos,
				u8 *end, bool need_basic,
				enum nl80211_band band, u32 basic_rates);
u8 *ieee80211_add_wmm_info_ie(u8 *buf, u8 qosinfo);
void ieee80211_set_qos_hdr(struct ieee80211_sub_if_data *sdata, sk_buff_t *skb);
u16 ieee80211_select_queue_80211(struct ieee80211_sub_if_data *sdata,
				 sk_buff_t *skb, struct ieee80211_hdr *hdr);
u16 ieee80211_select_queue(struct ieee80211_sub_if_data *sdata,
			   struct sta_info *sta, sk_buff_t *skb);
u16 ieee80211_downgrade_queue(struct ieee80211_sub_if_data *sdata,
			      struct sta_info *sta, sk_buff_t *skb);
void ieee80211_iterate_active_ifaces_internal(struct ieee80211_local *local,
					      void (*fn)(struct ieee80211_sub_if_data *));
u32 ieee80211_sta_get_lowest_rate(struct ieee80211_supported_band *sband);
struct ieee80211_supported_band *
ieee80211_get_link_sband(struct ieee80211_link_data *link);
struct ieee80211_supported_band *
ieee80211_get_sband(struct ieee80211_sub_if_data *sdata);
void ieee80211_recalc_idle(struct ieee80211_local *local);
u32 ieee80211_idle_off(struct ieee80211_local *local);
void ieee80211_recalc_txpower(struct ieee80211_link_data *link,
			      bool update_bss);
void ieee80211_recalc_ps(struct ieee80211_local *local);
void ieee80211_recalc_ps_vif(struct ieee80211_sub_if_data *sdata);
void ieee80211_queue_skb_to_iface(struct ieee80211_sub_if_data *sdata,
				  int link_id, struct sta_info *sta,
				  sk_buff_t *skb);

/* ---- iface.c ---- */
int ieee80211_if_add(struct ieee80211_local *local, const char *name,
		     unsigned char name_assign_type,
		     struct wireless_dev **new_wdev, enum nl80211_iftype type,
		     struct vif_params *params);
void ieee80211_if_remove(struct ieee80211_sub_if_data *sdata);
void ieee80211_remove_interfaces(struct ieee80211_local *local);
int ieee80211_if_change_type(struct ieee80211_sub_if_data *sdata,
			     enum nl80211_iftype type);
int ieee80211_do_open(struct wireless_dev *wdev, bool coming_up);
void ieee80211_do_stop(struct ieee80211_sub_if_data *sdata, bool going_down);
void ieee80211_sdata_stop(struct ieee80211_sub_if_data *sdata);
int ieee80211_add_virtual_monitor(struct ieee80211_local *local);
void ieee80211_del_virtual_monitor(struct ieee80211_local *local);
void ieee80211_txq_init(struct ieee80211_sub_if_data *sdata,
			struct sta_info *sta, struct txq_info *txqi, int tid);
void ieee80211_txq_purge(struct ieee80211_local *local, struct txq_info *txqi);
void ieee80211_link_init(struct ieee80211_sub_if_data *sdata, int link_id,
			 struct ieee80211_link_data *link,
			 struct ieee80211_bss_conf *link_conf);
void ieee80211_link_stop(struct ieee80211_link_data *link);
bool ieee80211_sdata_is_up(struct ieee80211_local *local);
void ieee80211_link_copy_chanctx_to_vlans(struct ieee80211_link_data *link,
					  bool clear);
void ieee80211_stop_vlans(struct ieee80211_sub_if_data *sdata);
void ieee80211_vif_inc_num_mcast(struct ieee80211_sub_if_data *sdata);
void ieee80211_vif_dec_num_mcast(struct ieee80211_sub_if_data *sdata);

/* ---- chan.c ---- */
int ieee80211_link_use_channel(struct ieee80211_link_data *link,
			       const struct ieee80211_chan_req *chanreq,
			       enum ieee80211_chanctx_mode mode);
void ieee80211_link_release_channel(struct ieee80211_link_data *link);
int ieee80211_link_change_chanreq(struct ieee80211_link_data *link,
				  const struct ieee80211_chan_req *chanreq,
				  u64 *changed);
struct ieee80211_chanctx *
ieee80211_link_get_chanctx(struct ieee80211_link_data *link);
void ieee80211_recalc_chanctx_chantype(struct ieee80211_local *local,
				       struct ieee80211_chanctx *ctx);
void ieee80211_recalc_chanctx_min_def(struct ieee80211_local *local,
				      struct ieee80211_chanctx *ctx);
void ieee80211_recalc_min_chandef(struct ieee80211_sub_if_data *sdata);
int ieee80211_hw_config_channel(struct ieee80211_local *local);
u32 ieee80211_calc_hw_conf_chan(struct ieee80211_local *local,
				struct ieee80211_chanctx_conf *ctx);
void ieee80211_reconfig_chanctxs(struct ieee80211_local *local);
static inline void ieee80211_chanreq_from_chandef(struct ieee80211_chan_req *r,
						  const struct cfg80211_chan_def *c)
{
	memset(r, 0, sizeof(*r));
	r->oper = *c;
}

/* ---- sta_info.c ---- */
void sta_info_init(struct ieee80211_local *local);
void sta_info_stop(struct ieee80211_local *local);
struct sta_info *sta_info_get(struct ieee80211_sub_if_data *sdata,
			      const u8 *addr);
struct sta_info *sta_info_get_bss(struct ieee80211_sub_if_data *sdata,
				  const u8 *addr);
struct sta_info *sta_info_get_by_idx(struct ieee80211_sub_if_data *sdata,
				     int idx);
struct sta_info *sta_info_alloc(struct ieee80211_sub_if_data *sdata,
				const u8 *addr, gfp_t gfp);
void sta_info_free(struct ieee80211_local *local, struct sta_info *sta);
int sta_info_insert(struct sta_info *sta);
int sta_info_insert_rcu(struct sta_info *sta);
int sta_info_destroy_addr(struct ieee80211_sub_if_data *sdata, const u8 *addr);
int sta_info_destroy_addr_bss(struct ieee80211_sub_if_data *sdata,
			      const u8 *addr);
int __sta_info_flush(struct ieee80211_sub_if_data *sdata, bool vlans,
		     int link_id, struct sta_info *do_not_flush_sta);
static inline int sta_info_flush(struct ieee80211_sub_if_data *sdata)
{
	return __sta_info_flush(sdata, false, -1, NULL);
}
int sta_info_move_state(struct sta_info *sta,
			enum ieee80211_sta_state new_state);
static inline void sta_info_pre_move_state(struct sta_info *sta,
					   enum ieee80211_sta_state s)
{
	int ret;

	WARN_ON_ONCE(test_sta_flag(sta, WLAN_STA_INSERTED));
	ret = sta_info_move_state(sta, s);
	WARN_ON_ONCE(ret);
}
void ieee80211_sta_set_rx_nss(struct link_sta_info *link_sta);
void sta_set_sinfo(struct sta_info *sta, struct station_info *sinfo,
		   bool tidstats);
void ieee80211_sta_expire(struct ieee80211_sub_if_data *sdata,
			  unsigned long exp_time);
struct hlist_head *sta_hash_bucket(struct ieee80211_local *local,
				   const u8 *addr);
void ieee80211_sta_update_pending_airtime(struct ieee80211_local *local,
					  struct sta_info *sta, u8 ac,
					  u16 tx_airtime, bool tx_completed);
void sta_info_recalc_tim(struct sta_info *sta);

#define for_each_sta_info_rcu(local, _addr, _sta)                          \
	hlist_for_each_entry_rcu(_sta, sta_hash_bucket(local, _addr),      \
				 hash_node)                                 \
		if (!ether_addr_equal((_sta)->addr, (_addr))) {} else

/* ---- key.c ---- */
struct ieee80211_key *ieee80211_key_alloc(u32 cipher, int idx, size_t key_len,
					  const u8 *key_data, size_t seq_len,
					  const u8 *seq);
int ieee80211_key_link(struct ieee80211_key *key,
		       struct ieee80211_link_data *link,
		       struct sta_info *sta);
int ieee80211_set_tx_key(struct ieee80211_key *key);
void ieee80211_key_free(struct ieee80211_key *key, bool delay_tailroom);
void ieee80211_key_free_unused(struct ieee80211_key *key);
void ieee80211_set_default_key(struct ieee80211_link_data *link, int idx,
			       bool uni, bool multi);
void ieee80211_set_default_mgmt_key(struct ieee80211_link_data *link, int idx);
void ieee80211_set_default_beacon_key(struct ieee80211_link_data *link,
				      int idx);
void ieee80211_remove_link_keys(struct ieee80211_link_data *link,
				struct list_head *keys);
void ieee80211_free_keys(struct ieee80211_sub_if_data *sdata,
			 bool force_synchronize);
void ieee80211_free_sta_keys(struct ieee80211_local *local,
			     struct sta_info *sta);
void ieee80211_reenable_keys(struct ieee80211_sub_if_data *sdata);
void ieee80211_enable_keys(struct ieee80211_sub_if_data *sdata);
void ieee80211_disable_keys(struct ieee80211_sub_if_data *sdata);
int ieee80211_key_switch_links(struct ieee80211_sub_if_data *sdata,
			       unsigned long del_links_mask,
			       unsigned long add_links_mask);
void ieee80211_delayed_tailroom_dec(struct ieee80211_sub_if_data *sdata);
bool n80211_key_is_bip(const struct ieee80211_key *key);
void ieee80211_key_get_seq(struct ieee80211_key *key, struct key_params *p,
			   u8 *seq);

/* ---- wpa.c (software crypto on frames) ---- */
ieee80211_rx_result ieee80211_crypto_wep_decrypt(struct ieee80211_rx_data *rx);
ieee80211_rx_result ieee80211_crypto_tkip_decrypt(struct ieee80211_rx_data *rx);
ieee80211_rx_result ieee80211_crypto_ccmp_decrypt(struct ieee80211_rx_data *rx,
						  unsigned int mic_len);
ieee80211_rx_result ieee80211_crypto_gcmp_decrypt(struct ieee80211_rx_data *rx);
ieee80211_rx_result ieee80211_crypto_aes_cmac_decrypt(struct ieee80211_rx_data *rx,
						      unsigned int mic_len);
ieee80211_rx_result ieee80211_crypto_aes_gmac_decrypt(struct ieee80211_rx_data *rx);
ieee80211_rx_result ieee80211_rx_h_michael_mic_verify(struct ieee80211_rx_data *rx);
int ieee80211_tx_michael_mic_add(struct ieee80211_key *key, sk_buff_t *skb,
				 struct ieee80211_tx_info *info);
int ieee80211_crypto_encrypt_skb(struct ieee80211_local *local,
				 struct ieee80211_key *key, sk_buff_t *skb);
void ieee80211_tkip_add_iv_internal(u8 *pos, struct ieee80211_key_conf *kc,
				    u64 pn);
int ieee80211_wep_init_iv(struct ieee80211_key *key, u8 *iv);

/* ---- rx.c ---- */
void ieee80211_release_reorder_timeout(struct sta_info *sta, int tid);
void ieee80211_rx_napi_internal(struct ieee80211_hw *hw,
				struct ieee80211_sta *pubsta,
				sk_buff_t *skb, struct napi_struct *napi);
void ieee80211_rx_handlers_after_dup(struct ieee80211_rx_data *rx,
				     struct sk_buff_head *frames);
u8 *ieee80211_get_bssid(struct ieee80211_hdr *hdr, size_t len,
			enum nl80211_iftype type);
void ieee80211_deliver_skb_to_local_stack(sk_buff_t *skb,
					  struct ieee80211_rx_data *rx);
void ieee80211_fragment_cache_init(struct ieee80211_fragment_cache *cache);
void ieee80211_destroy_frag_cache(struct ieee80211_fragment_cache *cache);
void ieee80211_check_fast_rx(struct sta_info *sta);
void ieee80211_clear_fast_rx(struct sta_info *sta);
void ieee80211_check_fast_rx_iface(struct ieee80211_sub_if_data *sdata);

/* ---- agg_rx.c ---- */
void ___ieee80211_start_rx_ba_session(struct sta_info *sta, u8 dialog_token,
				      u16 timeout, u16 start_seq_num,
				      u16 ba_policy, u16 tid, u16 buf_size,
				      bool tx, bool auto_seq,
				      const u8 addba_ext_data);
void __ieee80211_stop_rx_ba_session(struct sta_info *sta, u16 tid,
				    u16 initiator, u16 reason, bool stop);
void ieee80211_sta_tear_down_BA_sessions(struct sta_info *sta,
					 enum ieee80211_agg_stop_reason r);
void ieee80211_send_delba(struct ieee80211_sub_if_data *sdata,
			  const u8 *da, u16 tid, u16 initiator,
			  u16 reason_code);
void ieee80211_ba_session_work(struct wiphy *wiphy, struct wiphy_work *work);
void ieee80211_process_addba_request(struct ieee80211_local *local,
				     struct sta_info *sta,
				     struct ieee80211_mgmt *mgmt, size_t len);
void ieee80211_process_delba(struct ieee80211_sub_if_data *sdata,
			     struct sta_info *sta,
			     struct ieee80211_mgmt *mgmt, size_t len);
bool ieee80211_rx_reorder_ampdu(struct ieee80211_rx_data *rx,
				struct sk_buff_head *frames);
void ieee80211_release_reorder_frames_to(struct ieee80211_sub_if_data *sdata,
					 struct tid_ampdu_rx *tid_agg_rx,
					 u16 head_seq_num,
					 struct sk_buff_head *frames);
void ieee80211_sta_reorder_release(struct ieee80211_sub_if_data *sdata,
				   struct tid_ampdu_rx *tid_agg_rx,
				   struct sk_buff_head *frames);
void ieee80211_rx_bar(struct ieee80211_rx_data *rx, sk_buff_t *skb,
		      struct sk_buff_head *frames);

/* ---- agg_tx.c ---- */
void ieee80211_tx_ba_session_handle_start(struct sta_info *sta, int tid);
void ieee80211_start_tx_ba_cb(struct sta_info *sta, int tid,
			      struct tid_ampdu_tx *tid_tx);
void ieee80211_stop_tx_ba_cb(struct sta_info *sta, int tid,
			     struct tid_ampdu_tx *tid_tx);
int __ieee80211_stop_tx_ba_session(struct sta_info *sta, u16 tid,
				   enum ieee80211_agg_stop_reason reason);
void ieee80211_process_addba_resp(struct ieee80211_local *local,
				  struct sta_info *sta,
				  struct ieee80211_mgmt *mgmt, size_t len);
void ieee80211_agg_tx_session_work(struct sta_info *sta, int tid,
				   bool blocked);
void ieee80211_agg_tx_free_sta(struct sta_info *sta);
void ieee80211_agg_tx_mark(struct txq_info *txqi, sk_buff_t *skb);
void ieee80211_aggr_check(struct ieee80211_sub_if_data *sdata,
			  struct sta_info *sta, sk_buff_t *skb);

/* ---- tx.c ---- */
netdev_tx_t ieee80211_subif_start_xmit(sk_buff_t *skb, struct net_device *dev);
netdev_tx_t ieee80211_monitor_start_xmit(sk_buff_t *skb,
					 struct net_device *dev);
void __ieee80211_subif_start_xmit(sk_buff_t *skb, struct net_device *dev,
				  u32 info_flags, u32 ctrl_flags, u64 *cookie);
void ieee80211_tx_skb_tid(struct ieee80211_sub_if_data *sdata, sk_buff_t *skb,
			  int tid, int link_id);
static inline void ieee80211_tx_skb(struct ieee80211_sub_if_data *sdata,
				    sk_buff_t *skb)
{
	ieee80211_tx_skb_tid(sdata, skb, 7, -1);
}
bool ieee80211_tx_prepare_skb(struct ieee80211_hw *hw,
			      struct ieee80211_vif *vif, sk_buff_t *skb,
			      int band, struct ieee80211_sta **sta);
void ieee80211_tx_pending(struct tasklet_struct *t);
void ieee80211_clear_tx_pending(struct ieee80211_local *local);
void ieee80211_wake_txqs(struct tasklet_struct *t);
void ieee80211_check_fast_xmit(struct sta_info *sta);
void ieee80211_check_fast_xmit_all(struct ieee80211_local *local);
void ieee80211_check_fast_xmit_iface(struct ieee80211_sub_if_data *sdata);
void ieee80211_clear_fast_xmit(struct sta_info *sta);
int ieee80211_tx_control_port(struct wiphy *wiphy, struct net_device *dev,
			      const u8 *buf, size_t len, const u8 *dest,
			      __be16 proto, bool unencrypted, int link_id,
			      u64 *cookie);
bool ieee80211_use_mfp(__le16 fc, struct sta_info *sta, sk_buff_t *skb);
int ieee80211_lookup_ra_sta(struct ieee80211_sub_if_data *sdata,
			    sk_buff_t *skb, struct sta_info **sta_out);
void ieee80211_txq_set_params(struct ieee80211_local *local, int radio_idx);
void ieee80211_txq_remove_vlan(struct ieee80211_local *local,
			       struct ieee80211_sub_if_data *sdata);
void ieee80211_purge_tx_queue_internal(struct ieee80211_hw *hw,
				       struct sk_buff_head *skbs);
void ieee80211_txq_backlog_dec(struct ieee80211_sub_if_data *sdata,
			       unsigned int n);
void ieee80211_txq_flush_sta(struct ieee80211_local *local,
			     struct sta_info *sta);
void ieee80211_txq_flush_vif(struct ieee80211_sub_if_data *sdata);
sk_buff_t *ieee80211_build_hdr_8023(struct ieee80211_sub_if_data *sdata,
				    sk_buff_t *skb, u32 info_flags,
				    struct sta_info *sta, u32 ctrl_flags,
				    u64 *cookie);
void ieee80211_xmit_frame(struct ieee80211_sub_if_data *sdata,
			  struct sta_info *sta, sk_buff_t *skb);

/* ---- status.c ---- */
void ieee80211_tx_monitor(struct ieee80211_local *local, sk_buff_t *skb,
			  int retry_count, struct ieee80211_tx_status *status);
int ieee80211_store_ack_skb(struct ieee80211_sub_if_data *sdata,
			    const sk_buff_t *frame, u64 cookie, bool ctrl_port);
void ieee80211_ack_skb_to_info(sk_buff_t *skb, int ack_id);
void ieee80211_ack_status_purge_sdata(struct ieee80211_sub_if_data *sdata);
void ieee80211_report_used_skb(struct ieee80211_local *local, sk_buff_t *skb,
			       bool dropped, ktime_t ack_hwtstamp);
void ieee80211_ack_status_purge(struct ieee80211_local *local);

/* ---- mlme.c (client) ---- */
void ieee80211_sta_setup_sdata(struct ieee80211_sub_if_data *sdata);
void ieee80211_mgd_stop(struct ieee80211_sub_if_data *sdata);
void ieee80211_mgd_quiesce(struct ieee80211_sub_if_data *sdata);
int ieee80211_mgd_auth(struct ieee80211_sub_if_data *sdata,
		       struct cfg80211_auth_request *req);
int ieee80211_mgd_assoc(struct ieee80211_sub_if_data *sdata,
			struct cfg80211_assoc_request *req);
int ieee80211_mgd_deauth(struct ieee80211_sub_if_data *sdata,
			 struct cfg80211_deauth_request *req);
int ieee80211_mgd_disassoc(struct ieee80211_sub_if_data *sdata,
			   struct cfg80211_disassoc_request *req);
void ieee80211_sta_rx_queued_mgmt(struct ieee80211_sub_if_data *sdata,
				  sk_buff_t *skb);
void ieee80211_sta_rx_queued_ext(struct ieee80211_sub_if_data *sdata,
				 sk_buff_t *skb);
void ieee80211_sta_work(struct ieee80211_sub_if_data *sdata);
void ieee80211_sta_reset_beacon_monitor(struct ieee80211_sub_if_data *sdata);
void ieee80211_sta_reset_conn_monitor(struct ieee80211_sub_if_data *sdata);
void ieee80211_sta_tx_notify(struct ieee80211_sub_if_data *sdata,
			     struct ieee80211_hdr *hdr, bool ack, u16 tx_time);
void ieee80211_mlme_notify_scan_completed(struct ieee80211_local *local);
void ieee80211_sta_restart(struct ieee80211_sub_if_data *sdata);
void ieee80211_sta_connection_lost(struct ieee80211_sub_if_data *sdata,
				   u8 reason, bool tx);
int ieee80211_mgd_set_cqm(struct ieee80211_sub_if_data *sdata);
void ieee80211_cqm_rssi_check(struct ieee80211_sub_if_data *sdata, s8 signal);
void ieee80211_mgd_set_link_qos_params(struct ieee80211_link_data *link);
void ieee80211_sta_handle_tspec_ac_params(struct ieee80211_sub_if_data *s);
void ieee80211_process_sa_query_req(struct ieee80211_sub_if_data *sdata,
				    struct ieee80211_mgmt *mgmt, size_t len);
void ieee80211_set_disassoc_internal(struct ieee80211_sub_if_data *sdata,
				     u16 stype, u16 reason, bool tx,
				     u8 *frame_buf);
void ieee80211_sta_beacon_rx(struct ieee80211_link_data *link,
			     struct ieee80211_hdr *hdr, size_t len,
			     struct ieee80211_rx_status *rx_status);
void ieee80211_mgd_conn_tx(struct ieee80211_sub_if_data *sdata);
void ieee80211_send_4addr_nullfunc(struct ieee80211_local *local,
				   struct ieee80211_sub_if_data *sdata);

/* ---- scan.c ---- */
int ieee80211_request_scan(struct ieee80211_sub_if_data *sdata,
			   struct cfg80211_scan_request *req);
void ieee80211_scan_cancel(struct ieee80211_local *local);
void ieee80211_scan_work(struct wiphy *wiphy, struct wiphy_work *work);
void ieee80211_scan_rx(struct ieee80211_local *local, sk_buff_t *skb);
struct cfg80211_bss *ieee80211_bss_info_update(struct ieee80211_local *local,
					       struct ieee80211_rx_status *rx_status,
					       struct ieee80211_mgmt *mgmt,
					       size_t len,
					       struct ieee80211_channel *channel);
int ieee80211_request_ibss_scan(struct ieee80211_sub_if_data *sdata,
				const u8 *ssid, u8 ssid_len,
				struct ieee80211_channel **channels,
				unsigned int n_channels);
void ieee80211_run_deferred_scan(struct ieee80211_local *local);
int ieee80211_request_sched_scan_start(struct ieee80211_sub_if_data *sdata,
				       struct cfg80211_sched_scan_request *req);
int ieee80211_request_sched_scan_stop(struct ieee80211_local *local);
void ieee80211_sched_scan_end(struct ieee80211_local *local);
void ieee80211_sched_scan_stopped_work(struct wiphy *wiphy,
				       struct wiphy_work *work);

/* ---- offchannel.c ---- */
void ieee80211_roc_setup(struct ieee80211_local *local);
void ieee80211_start_next_roc(struct ieee80211_local *local);
void ieee80211_roc_purge(struct ieee80211_local *local,
			 struct ieee80211_sub_if_data *sdata);
int ieee80211_remain_on_channel(struct wiphy *wiphy, struct wireless_dev *wdev,
				struct ieee80211_channel *chan,
				unsigned int duration, u64 *cookie);
int ieee80211_cancel_remain_on_channel(struct wiphy *wiphy,
				       struct wireless_dev *wdev, u64 cookie);
int ieee80211_mgmt_tx(struct wiphy *wiphy, struct wireless_dev *wdev,
		      struct cfg80211_mgmt_tx_params *params, u64 *cookie);
int ieee80211_mgmt_tx_cancel_wait(struct wiphy *wiphy,
				  struct wireless_dev *wdev, u64 cookie);
void ieee80211_offchannel_stop_vifs(struct ieee80211_local *local);
void ieee80211_offchannel_return(struct ieee80211_local *local);

/* ---- rate.c ---- */
int ieee80211_init_rate_ctrl_alg(struct ieee80211_local *local,
				 const char *name);
void rate_control_deinitialize(struct ieee80211_local *local);
void rate_control_rate_init(struct link_sta_info *link_sta);
void rate_control_rate_update(struct ieee80211_local *local,
			      struct ieee80211_supported_band *sband,
			      struct link_sta_info *link_sta, u32 changed);
void rate_control_get_rate(struct ieee80211_sub_if_data *sdata,
			   struct sta_info *sta,
			   struct ieee80211_tx_rate_control *txrc);
void rate_control_tx_status(struct ieee80211_local *local,
			    struct ieee80211_tx_status *st);
int rate_control_alloc_sta(struct sta_info *sta);
void sta_set_rate_info_tx(struct sta_info *sta,
			  const struct ieee80211_tx_rate *rate,
			  struct rate_info *rinfo);
void rate_control_free_sta(struct sta_info *sta);
static inline bool rate_control_send_low_internal(struct sta_info *sta)
{
	return !sta || !sta->rate_ctrl_priv;
}
int rc80211_minstrel_init(void);
int n80211_minstrel_best(struct ieee80211_sta *pubsta,
			 struct ieee80211_tx_rate *out);
void rc80211_minstrel_exit(void);
bool rate_control_send_low(struct ieee80211_sta *pubsta,
			   struct ieee80211_tx_rate_control *txrc);

/* ---- radiotap.c ---- */
int ieee80211_rx_radiotap_hdrlen(struct ieee80211_local *local,
				 struct ieee80211_rx_status *status,
				 sk_buff_t *skb);
void ieee80211_add_rx_radiotap_header(struct ieee80211_local *local,
				      sk_buff_t *skb,
				      struct ieee80211_rate *rate,
				      int rtap_len, bool has_fcs);

/* ---- cfg.c ---- */
void ieee80211_cfg_init_wiphy(struct ieee80211_local *local);

/* ---- ap.c (AP mode) ---- */
static inline bool n80211_is_ap(const struct ieee80211_sub_if_data *sdata)
{
	return sdata->vif.type == NL80211_IFTYPE_AP;
}
static inline bool
n80211_is_ap_or_vlan(const struct ieee80211_sub_if_data *sdata)
{
	return sdata->vif.type == NL80211_IFTYPE_AP ||
	       sdata->vif.type == NL80211_IFTYPE_AP_VLAN;
}
/* the authorized stations group frames of the AP or VLAN go to */
static inline int
ieee80211_vif_get_num_mcast_if(struct ieee80211_sub_if_data *sdata)
{
	if (sdata->vif.type == NL80211_IFTYPE_AP)
		return atomic_read(&sdata->u.ap.num_mcast_sta);
	if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN)
		return atomic_read(&sdata->u.vlan.num_mcast_sta);
	return -1;
}
int ieee80211_set_sta_4addr(struct ieee80211_local *local,
			    struct ieee80211_sub_if_data *sdata,
			    struct sta_info *sta);
/* the AP of an AP VLAN (the AP itself for an AP) */
static inline struct ieee80211_sub_if_data *
n80211_vlan_ap(struct ieee80211_sub_if_data *sdata)
{
	if (sdata->vif.type == NL80211_IFTYPE_AP_VLAN && sdata->bss)
		return container_of(sdata->bss, struct ieee80211_sub_if_data,
				    u.ap);
	return sdata;
}
int ieee80211_ap_start(struct wiphy *wiphy, struct net_device *dev,
		       struct cfg80211_ap_settings *params);
int ieee80211_ap_change_beacon(struct wiphy *wiphy, struct net_device *dev,
			       struct cfg80211_ap_update *params);
int ieee80211_ap_stop(struct wiphy *wiphy, struct net_device *dev,
		      unsigned int link_id);
int ieee80211_ap_add_station(struct wiphy *wiphy, struct wireless_dev *wdev,
			     const u8 *mac, struct station_parameters *params);
int ieee80211_ap_del_station(struct wiphy *wiphy, struct wireless_dev *wdev,
			     struct station_del_parameters *params);
int ieee80211_ap_change_station(struct ieee80211_sub_if_data *sdata,
				struct sta_info *sta,
				struct station_parameters *params);
int ieee80211_ap_set_txq_params(struct wiphy *wiphy, struct net_device *dev,
				struct ieee80211_txq_params *params);
int ieee80211_ap_change_bss(struct wiphy *wiphy, struct net_device *dev,
			    struct bss_parameters *params);
int ieee80211_ap_probe_client(struct wiphy *wiphy, struct net_device *dev,
			      const u8 *peer, u64 cookie);
int ieee80211_ap_set_mcast_rate(struct wiphy *wiphy, struct net_device *dev,
				int rate[NUM_NL80211_BANDS]);
void ieee80211_ap_setup_sdata(struct ieee80211_sub_if_data *sdata);
void ieee80211_ap_stop_iface(struct ieee80211_sub_if_data *sdata);
void ieee80211_ap_free_templates(struct ieee80211_link_data *link);
bool ieee80211_ap_accept_frame(struct ieee80211_rx_data *rx);
bool ieee80211_ap_rx_forward(struct ieee80211_rx_data *rx);
ieee80211_rx_result ieee80211_ap_rx_check_spurious(struct ieee80211_rx_data *rx);
int ieee80211_store_ack_probe(struct ieee80211_sub_if_data *sdata,
			      const sk_buff_t *frame, u64 cookie);

/* ---- ps.c (power save, SMPS) ---- */
void ieee80211_ps_init(struct ieee80211_local *local);
void ieee80211_ps_stop(struct ieee80211_local *local);
void ieee80211_ps_init_ps_data(struct ps_data *ps);
void ieee80211_ps_purge_ps_data(struct ieee80211_local *local,
				struct ps_data *ps);
void ieee80211_ps_sta_init(struct sta_info *sta);
void ieee80211_ps_sta_purge(struct sta_info *sta);
void ieee80211_ps_rx_sta(struct ieee80211_rx_data *rx);
bool ieee80211_ps_rx_pspoll(struct ieee80211_rx_data *rx);
bool ieee80211_ps_tx_gate(struct sta_info *sta, sk_buff_t *skb);
bool ieee80211_ps_buffer_frame(struct ieee80211_sub_if_data *sdata,
			       struct sta_info *sta, sk_buff_t *skb);
bool ieee80211_ps_txq_blocked(struct sta_info *sta);
void ieee80211_ps_mc_buffer_or_flag(struct ieee80211_sub_if_data *sdata,
				    sk_buff_t *skb, bool *consumed);
void ieee80211_ps_eosp_status(struct sta_info *sta, sk_buff_t *skb);
void ieee80211_ps_beacon_tim(struct ieee80211_sub_if_data *sdata,
			     struct ps_data *ps, sk_buff_t *skb,
			     bool is_template);
void ieee80211_ps_client_tx(struct ieee80211_sub_if_data *sdata);
void ieee80211_ps_client_beacon(struct ieee80211_sub_if_data *sdata,
				const struct ieee802_11_elems *elems);
void ieee80211_ps_client_rx_data(struct ieee80211_sub_if_data *sdata,
				 struct ieee80211_hdr *hdr);
void ieee80211_ps_nullfunc_status(struct ieee80211_sub_if_data *sdata,
				  struct ieee80211_hdr *hdr, bool acked);
void ieee80211_request_smps_mgd_work(struct wiphy *wiphy,
				     struct wiphy_work *work);
void ieee80211_recalc_smps_chanctx(struct ieee80211_local *local,
				   struct ieee80211_chanctx *ctx);
u8 ieee80211_local_rx_chains(struct ieee80211_local *local);

/* ---- tx.c: frames past the TXQs, fragmentation, airtime ---- */
int ieee80211_tx_prepare_for_driver(struct ieee80211_sub_if_data *sdata,
				    struct sta_info *sta, sk_buff_t *skb);
void ieee80211_tx_to_driver(struct ieee80211_local *local,
			    struct sta_info *sta, sk_buff_t *skb);
sk_buff_t *ieee80211_tx_dequeue_ps(struct ieee80211_hw *hw,
				   struct ieee80211_txq *txq);
int ieee80211_tx_fragment(struct ieee80211_sub_if_data *sdata,
			  struct txq_info *txqi, sk_buff_t *skb);
void ieee80211_aql_init(struct ieee80211_local *local);
u16 ieee80211_aql_estimate(struct ieee80211_local *local,
			   struct ieee80211_sub_if_data *sdata,
			   struct sta_info *sta, sk_buff_t *skb);

/* ---- driver-ops.h ---- */
#include "driver-ops.h"

/* ---- helpers ---- */
static inline int ieee80211_bssid_match(const u8 *raddr, const u8 *addr)
{
	return ether_addr_equal(raddr, addr) || is_broadcast_ether_addr(raddr);
}

static inline bool ieee80211_have_rx_timestamp(struct ieee80211_rx_status *s)
{
	return s->flag & (RX_FLAG_MACTIME_START | RX_FLAG_MACTIME_END |
			  RX_FLAG_MACTIME_PLCP_START);
}

static inline int ieee80211_ac_from_tid(int tid)
{
	return ieee802_1d_to_ac[tid & 7];
}

static inline struct ieee80211_sub_if_data *
ieee80211_sdata_from_skb(struct ieee80211_local *local, sk_buff_t *skb)
{
	(void)local;
	if (!skb->dev)
		return NULL;
	return IEEE80211_DEV_TO_SUB_IF(skb->dev);
}

/* the current operating channel of a link (wiphy lock or RCU) */
static inline struct ieee80211_channel *
n80211_link_channel(struct ieee80211_link_data *link)
{
	struct ieee80211_chanctx_conf *c;

	c = rcu_dereference_check(link->conf->chanctx_conf, 1);
	return c ? c->def.chan : NULL;
}

/* ---- the stack's own bring-up (main.c) ---- */
int wl_init_net80211(void);

/* ---- counters (main.c) ---- */
struct n80211_stats {
	atomic64_t rx_frames, rx_delivered, rx_dropped, rx_dup, rx_replay,
		rx_decrypt_fail, rx_mic_fail, rx_defrag, rx_amsdu, rx_fast;
	/* frames the drivers handed over in pieces (page fragments) */
	atomic64_t rx_paged;
	atomic64_t tx_frames, tx_fast, tx_dropped, tx_status;
};
extern struct n80211_stats n80211_stats;
#define N80211_STAT_INC(f) atomic64_inc(&n80211_stats.f)

#endif /* LIKEOS_NET80211_I_H */
