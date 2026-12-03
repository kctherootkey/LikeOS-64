/* Host tests of the MediaTek drivers (host/test-wifi.sh mt76): mt76 core,
 * the connac/mt792x/mt76x02 libraries, mt76x0e, mt76x2e, mt7915e,
 * mt7921e (MT7921/MT7922/MT7920/MT7902) and mt7925e (MT7925/MT7927) over
 * the real wireless core and net80211, with a fake register bus and a
 * fake MCU (the chips' firmware side: it answers the driver's commands
 * in the chips' event format).
 *
 * Groups (all by default; names after "--" pick):
 *   tables     every PCI ID -> driver, firmware names; every name in
 *              res/firmware/wifi.list and present (host or bundled)
 *   fw_real    the firmware loaders over every real firmware file
 *              (MT76_FW_DIR): patch, RAM images, CLC, offload caps,
 *              the mt76x0/x2 images; downloads match their requests
 *   fw_fuzz    the same loaders over mutated images (MT76_FUZZ_ITERS)
 *   dma        RX/TX rings with a hostile device (lengths, done bits,
 *              chains, DMA indices)
 *   glue       MT7921 bring-up through the driver's own init (firmware
 *              download, capabilities, registration), interface up,
 *              nl80211 TRIGGER_SCAN -> hw_scan -> MCU, a beacon on the
 *              receive path, the scan-done event -> NEW_SCAN_RESULTS
 *   rx         hostile receive descriptors and events (mt7921, mt7925,
 *              mt7915/mt7916, mt76x0/mt76x2)
 *   mcu        hostile MCU events and responses (mt7921, mt7925)
 *   connect    a client connection end to end (host/wifi/conn_sim.c) over
 *              firmware/hardware models that check what reaches them:
 *              mt7921 (MT7961, MT7922), mt7925, mt7915/mt7916, mt76x0e
 *              (selectors connect7921, connect7925, connect7915,
 *              connect76x0)
 *
 * Copyright (C) 2026 The LikeOS Project */
#define KBUILD_MODNAME "mt76test"
#include "kernel/net/net80211/ieee80211_i.h"
#include "kernel/net/wireless/core.h"
#include "kernel/net/wireless/nl80211_int.h"
#include "hnet.h"
#include "mt76_test.h"

void skb_pool_init(void);
void genl_init(void);
int wl_init_cfg80211(void);
int wl_init_net80211(void);
unsigned char *iwlh_read_file(const char *path, size_t *len);
void iwlh_free(void *p);
const char *iwlh_getenv(const char *name);

static int g_argc;
static char **g_argv;
static const char *g_fw_dir;

static u32 g_seed = 20261130;
unsigned int mt76t_rand(void)
{
	g_seed = g_seed * 1103515245u + 12345u;
	return (g_seed >> 8) ^ (g_seed << 21);
}

int mt76t_iters(int def)
{
	const char *e = iwlh_getenv("MT76_FUZZ_ITERS");
	long v = 0;

	if (!e)
		return def;
	while (*e >= '0' && *e <= '9')
		v = v * 10 + (*e++ - '0');
	return v > 0 ? (int)v : def;
}

int mt76t_want(const char *group)
{
	int i, any = 0;

	for (i = 1; i < g_argc; i++) {
		if (!strcmp(g_argv[i], "--"))
			continue;
		any = 1;
		if (!strcmp(g_argv[i], group))
			return 1;
	}
	return !any;
}

/* ===========================================================================
 * Firmware files
 * ======================================================================== */

unsigned char *mt76t_fw_read(const char *name, unsigned long *len)
{
	char path[512];
	unsigned char *d = NULL;
	size_t n = 0;

	if (g_fw_dir) {
		snprintf(path, sizeof(path), "%s/%s", g_fw_dir, name);
		d = iwlh_read_file(path, &n);
	}
	if (!d) {
		snprintf(path, sizeof(path), "res/firmware/%s", name);
		d = iwlh_read_file(path, &n);
	}
	if (d && len)
		*len = (unsigned long)n;
	return d;
}

void mt76t_fw_free(void *p)
{
	iwlh_free(p);
}

int mt76t_fw_listed(const char *name)
{
	static unsigned char *list;
	static size_t list_len;
	size_t nl = strlen(name);

	if (!list)
		list = iwlh_read_file("res/firmware/wifi.list", &list_len);
	T_ASSERT(list);
	for (size_t i = 0; i + nl <= list_len; i++) {
		if ((i == 0 || list[i - 1] == '\n') &&
		    !memcmp(list + i, name, nl) &&
		    (i + nl == list_len || list[i + nl] == '\n'))
			return 1;
	}
	return 0;
}

void mt76t_fw_set(const char *name, const void *data, unsigned long len)
{
	wl_host_fw_set(name, data, (size_t)len);
}

/* ===========================================================================
 * The PCI core's side: drivers register, nothing probes here
 * ======================================================================== */

static const struct wl_pci_driver *g_last_pci;

int wl_pci_register_driver(struct wl_pci_driver *drv)
{
	g_last_pci = drv;
	return 0;
}

void wl_pci_unregister_driver(struct wl_pci_driver *drv)
{
	(void)drv;
}

const struct wl_pci_driver *mt76t_pci_driver(int (*init)(void))
{
	g_last_pci = NULL;
	T_EQ(init(), 0);
	T_ASSERT(g_last_pci);
	return g_last_pci;
}

/* ===========================================================================
 * The network core's side (what hnet.c does not fake)
 * ======================================================================== */

static int g_netif_count;
volatile int packet_sockets_active;

void packet_rcv_tap(struct sk_buff *skb, uint16_t ethertype)
{
	(void)skb;
	(void)ethertype;
}

int netif_receive_skb(sk_buff_t *skb)
{
	g_netif_count++;
	skb_free(skb);
	return 0;
}

int mt76t_netif_count(void)
{
	return g_netif_count;
}

void napi_gro_receive(struct napi_struct *n, sk_buff_t *skb)
{
	(void)n;
	netif_receive_skb(skb);
}

int (netif_rx)(sk_buff_t *skb)
{
	return netif_receive_skb(skb);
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

/* NAPI: contexts are polled by the tests themselves */
void (netif_napi_add)(net_device_t *dev, struct napi_struct *n,
		      int (*poll)(struct napi_struct *, int), int weight)
{
	n->dev = dev;
	n->poll = poll;
	n->weight = weight;
	hn_napi_link(dev, n);
}

void napi_enable(struct napi_struct *n)
{
	(void)n;
}

void napi_disable(struct napi_struct *n)
{
	(void)n;
}

int napi_schedule(struct napi_struct *n)
{
	(void)n;
	return 1;
}

int napi_complete_done(struct napi_struct *n, int work_done)
{
	(void)n;
	(void)work_done;
	return 1;
}

/* ===========================================================================
 * The nl80211 client
 * ======================================================================== */

struct nlb {
	u8 buf[8192];
	u32 len;
	struct nlmsghdr *cur;
};

static u32 g_seq = 1;
static u16 g_nl80211_id;
static u32 g_grp_scan;
static u32 g_port, g_events;
static u8 g_rx[65536 + 64];

static void nlb_start(struct nlb *b, u16 type, u16 flags, u8 cmd)
{
	struct genlmsghdr *g;

	memset(b->buf, 0, NLMSG_HDRLEN + GENL_HDRLEN);
	b->cur = (struct nlmsghdr *)b->buf;
	b->cur->nlmsg_type = type;
	b->cur->nlmsg_flags = NLM_F_REQUEST | flags;
	b->cur->nlmsg_seq = g_seq++;
	g = (struct genlmsghdr *)(b->buf + NLMSG_HDRLEN);
	g->cmd = cmd;
	g->version = 1;
	b->len = NLMSG_HDRLEN + GENL_HDRLEN;
	b->cur->nlmsg_len = b->len;
}

static struct nlattr *nlb_put(struct nlb *b, u16 type, const void *data, int len)
{
	struct nlattr *a = (struct nlattr *)(b->buf + b->len);
	int total = NLA_ALIGN(NLA_HDRLEN + len);

	T_ASSERT(b->len + (u32)total <= sizeof(b->buf));
	memset(a, 0, (size_t)total);
	a->nla_type = type;
	a->nla_len = (u16)(NLA_HDRLEN + len);
	if (len)
		memcpy((u8 *)a + NLA_HDRLEN, data, (size_t)len);
	b->len += (u32)total;
	b->cur->nlmsg_len = b->len;
	return a;
}

static void nlb_u32(struct nlb *b, u16 type, u32 v)
{
	nlb_put(b, type, &v, 4);
}

static struct nlattr *nlb_nest(struct nlb *b, u16 type)
{
	return nlb_put(b, type | NLA_F_NESTED, NULL, 0);
}

static void nlb_nest_end(struct nlb *b, struct nlattr *n)
{
	n->nla_len = (u16)(b->buf + b->len - (u8 *)n);
}

static const struct nlattr *gattr(const struct nlmsghdr *nlh, int type)
{
	return nlmsg_find_attr(nlh, GENL_HDRLEN, type);
}

static u8 gcmd(const struct nlmsghdr *nlh)
{
	return ((const struct genlmsghdr *)nlmsg_data(nlh))->cmd;
}

static int nl_req(u32 port, struct nlb *b,
		  void (*fn)(const struct nlmsghdr *nlh, void *ctx), void *ctx)
{
	u32 seq = b->cur->nlmsg_seq;
	int ret = 1;

	b->cur->nlmsg_flags |= NLM_F_ACK;
	T_EQ(hn_send(port, b->buf, b->len), 0);
	while (ret == 1) {
		int n = hn_recv(port, g_rx, sizeof(g_rx));
		int rem;
		const struct nlmsghdr *nlh;

		if (n == -EAGAIN)
			break;
		T_ASSERT(n > 0 && n <= (int)sizeof(g_rx));
		rem = n;
		for (nlh = (const void *)g_rx; nlmsg_ok(nlh, rem);
		     nlh = nlmsg_next(nlh, &rem)) {
			if (nlh->nlmsg_seq != seq)
				continue;
			if (nlh->nlmsg_type == NLMSG_ERROR) {
				ret = ((const struct nlmsgerr *)nlmsg_data(nlh))->error;
				break;
			}
			if (nlh->nlmsg_type == NLMSG_DONE) {
				ret = *(const int *)nlmsg_data(nlh);
				break;
			}
			if (fn)
				fn(nlh, ctx);
		}
	}
	return ret == 1 ? -ETIME : ret;
}

static void resolve_cb(const struct nlmsghdr *nlh, void *ctx)
{
	const struct nlattr *id = gattr(nlh, CTRL_ATTR_FAMILY_ID);
	const struct nlattr *grps = gattr(nlh, CTRL_ATTR_MCAST_GROUPS);
	const struct nlattr *g;
	int rem;

	(void)ctx;
	if (id)
		g_nl80211_id = nla_get_u16(id);
	if (!grps)
		return;
	nla_for_each_nested(g, grps, rem) {
		const struct nlattr *name = nla_find_nested(g, CTRL_ATTR_MCAST_GRP_NAME);
		const struct nlattr *gid = nla_find_nested(g, CTRL_ATTR_MCAST_GRP_ID);

		if (name && gid && !strcmp(nla_data(name), "scan"))
			g_grp_scan = nla_get_u32(gid);
	}
}

void mt76t_nl_open(void)
{
	struct nlb b;

	if (g_port)
		return;
	g_port = hn_open(1);
	g_events = hn_open(1);
	nlb_start(&b, GENL_ID_CTRL, 0, CTRL_CMD_GETFAMILY);
	nlb_put(&b, CTRL_ATTR_FAMILY_NAME, "nl80211", 8);
	T_EQ(nl_req(g_port, &b, resolve_cb, NULL), 0);
	T_ASSERT(g_nl80211_id >= GENL_MIN_ID && g_grp_scan);
	hn_join(g_events, g_grp_scan);
}

int mt76t_nl_scan(int ifindex, const unsigned int *freqs, int n_freqs)
{
	struct nlb b;
	struct nlattr *n;

	hn_drain(g_events);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_TRIGGER_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)ifindex);
	n = nlb_nest(&b, NL80211_ATTR_SCAN_SSIDS);
	nlb_put(&b, 1, "", 0);
	nlb_nest_end(&b, n);
	if (n_freqs) {
		n = nlb_nest(&b, NL80211_ATTR_SCAN_FREQUENCIES);
		for (int i = 0; i < n_freqs; i++)
			nlb_u32(&b, (u16)(i + 1), freqs[i]);
		nlb_nest_end(&b, n);
	}
	return nl_req(g_port, &b, NULL, NULL);
}

int mt76t_nl_wait_scan_done(int ms)
{
	static u8 ev[65536];

	for (int t = 0; t < ms; t += 5) {
		int n;

		while ((n = hn_recv(g_events, ev, sizeof(ev))) > 0) {
			const struct nlmsghdr *nlh = (const void *)ev;
			int rem = n;

			for (; nlmsg_ok(nlh, rem); nlh = nlmsg_next(nlh, &rem))
				if (nlh->nlmsg_type == g_nl80211_id &&
				    gcmd(nlh) == NL80211_CMD_NEW_SCAN_RESULTS)
					return 0;
		}
		msleep(5);
		wl_host_tick(1);
	}
	return -ETIME;
}

static const u8 *g_want_bssid;
static int g_bss_found;

static void bss_cb(const struct nlmsghdr *nlh, void *ctx)
{
	struct nlattr *bss[NL80211_BSS_MAX + 1];
	const struct nlattr *a = gattr(nlh, NL80211_ATTR_BSS);

	(void)ctx;
	if (!a)
		return;
	T_EQ(nla_parse_nested_deprecated(bss, NL80211_BSS_MAX, a, NULL, NULL), 0);
	if (bss[NL80211_BSS_BSSID] &&
	    ether_addr_equal(nla_data(bss[NL80211_BSS_BSSID]), g_want_bssid))
		g_bss_found++;
}

int mt76t_nl_count_bss(int ifindex, const unsigned char *bssid)
{
	struct nlb b;

	nlb_start(&b, g_nl80211_id, NLM_F_DUMP, NL80211_CMD_GET_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)ifindex);
	g_want_bssid = bssid;
	g_bss_found = 0;
	T_EQ(nl_req(g_port, &b, bss_cb, NULL), 0);
	return g_bss_found;
}

net_device_t *mt76t_first_netdev(struct ieee80211_hw *hw)
{
	struct ieee80211_local *local = hw_to_local(hw);
	struct ieee80211_sub_if_data *sdata;

	if (!local->registered || list_empty(&local->interfaces))
		return NULL;
	sdata = list_first_entry(&local->interfaces,
				 struct ieee80211_sub_if_data, list);
	return sdata->dev;
}

/* ===========================================================================
 * Groups
 * ======================================================================== */

static void t_tables(void)
{
	mt7921t_tables();
	mt7925t_tables();
	mt7915t_tables();
	mt76x02t_tables();
}

static void t_fw_real(void)
{
	mt7921t_fw_real();
	mt7925t_fw_real();
	mt7915t_fw_real();
	mt76x02t_fw_real();
}

static void t_fw_fuzz(void)
{
	mt7921t_fw_fuzz();
	mt7925t_fw_fuzz();
	mt76x02t_fw_fuzz();
}

static void t_rx(void)
{
	mt7921t_rx_fuzz();
	mt7925t_rx_fuzz();
	mt7915t_rx_fuzz();
	mt76x02t_rx_fuzz();
}

static void t_mcu(void)
{
	mt7921t_mcu_fuzz();
	mt7925t_mcu_fuzz();
}

static void t_connect(void)
{
	if (mt76t_want("connect") || mt76t_want("connect7921"))
		mt7921t_connect();
	if (mt76t_want("connect") || mt76t_want("connect7925"))
		mt7925t_connect();
	if (mt76t_want("connect") || mt76t_want("connect7915"))
		mt7915t_connect();
	if (mt76t_want("connect") || mt76t_want("connect76x0"))
		mt76x0t_connect();
}

int main(int argc, char **argv);
int main(int argc, char **argv)
{
	g_argc = argc;
	g_argv = argv;
	g_fw_dir = iwlh_getenv("MT76_FW_DIR");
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
	if (mt76t_want("tables"))
		test_case("tables", t_tables);
	if (mt76t_want("fw_real"))
		test_case("fw_real", t_fw_real);
	if (mt76t_want("fw_fuzz"))
		test_case("fw_fuzz", t_fw_fuzz);
	if (mt76t_want("dma"))
		test_case("dma", mt76t_dma_tests);
	if (mt76t_want("glue"))
		test_case("glue", mt7921t_glue);
	if (mt76t_want("rx"))
		test_case("rx", t_rx);
	if (mt76t_want("mcu"))
		test_case("mcu", t_mcu);
	if (mt76t_want("connect") || mt76t_want("connect7921") ||
	    mt76t_want("connect7925") || mt76t_want("connect7915") ||
	    mt76t_want("connect76x0"))
		test_case("connect", t_connect);
	test_summary_and_exit();
	return 0;
}
