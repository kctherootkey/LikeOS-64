/* Host tests of the Qualcomm Wi-Fi 6/6E/7 drivers and their buses
 * (host/test-wifi.sh ath1x): ath11k and ath12k (PCIe), the MHI host
 * stack, the in-kernel QRTR router with its name service and the QMI
 * helpers, over the real wireless core and net80211, under ASan/UBSan.
 *
 * Groups (all by default; names after "--" pick):
 *   tables     every PCI ID -> the hardware parameters of the chips behind
 *              it -> the firmware files the driver asks for (amss.bin,
 *              m3.bin, board-2.bin, regdb.bin, firmware-2.bin): listed in
 *              res/firmware/wifi.list and present (bundle or build host)
 *   fw_real    the board-2.bin parsers of both drivers over every real file
 *              (every board name is found with its data; the driver's own
 *              board name search), the ath12k firmware-2.bin parser
 *   fw_fuzz    the same parsers over mutated files (ATH_FUZZ_ITERS)
 *   qmi        every QMI message of both drivers round-trips through the
 *              encoder/decoder; 200000 hostile messages per driver
 *   qrtr       the router with a fake remote node: HELLO, the name service
 *              (NEW_SERVER -> a QMI client's lookup), a QMI request/response
 *              over the router, flow control (confirm_rx/RESUME_TX), BYE;
 *              hostile packets into qrtr_endpoint_post
 *   mhi        the MHI host stack over a fake device (register file and
 *              rings in memory): controller registration, contexts,
 *              hostile event ring pointers/lengths and command completions
 *   boot       ath11k's QMI conversation with a fake firmware service over
 *              the router: server arrival, host capabilities, indication
 *              registration, capabilities, memory request/response, board
 *              data and M3 download, firmware ready
 *   msgfuzz    hostile WMI events, HTC frames and HTT messages into both
 *              drivers (ATH_FUZZ_ITERS, default 100000 each)
 *   connect11  ath11k (WCN6855) over a WMI firmware model: a client
 *              connection end to end (host/wifi/conn_sim.c), the command
 *              stream checked
 *   connect12  the same for ath12k (WCN7850)
 *
 * Copyright (C) 2026 The LikeOS Project */
#define ATHT_HELPERS_ONLY 1
#include "test_ath.c"
#include <wl/soc/qcom/qmi.h>
#include "ath1x_test.h"

int wl_init_mhi_init(void);
int wl_init_qrtr_proto_init(void);
int wl_init_qcom_mhi_qrtr_driver(void);

/* ===========================================================================
 * Small helpers
 * ======================================================================== */

struct device *a1xt_device(const char *name)
{
	struct device *dev = kzalloc(sizeof(*dev), GFP_KERNEL);

	T_ASSERT(dev);
	device_initialize(dev);
	dev_set_name(dev, "%s", name);
	(void)dma_set_mask_and_coherent(dev, DMA_BIT_MASK(36));
	return dev;
}

unsigned long a1xt_mutate(unsigned char *d, unsigned long len)
{
	int n = 1 + (int)(atht_rand() % 8);

	if (!len)
		return 0;
	for (int i = 0; i < n; i++) {
		unsigned long at = atht_rand() % len;

		switch (atht_rand() % 6) {
		case 0:
			d[at] ^= (u8)(1u << (atht_rand() % 8));
			break;
		case 1:
			d[at] = (u8)atht_rand();
			break;
		case 2:
			/* a 32-bit length/id field */
			if (at + 4 <= len) {
				static const u32 v[] = { 0, 1, 3, 4, 0x7fffffff,
					0x80000000, 0xfffffffc, 0xffffffff,
					0x10000, 0xfff };
				u32 x = v[atht_rand() % ARRAY_SIZE(v)];

				memcpy(d + (at & ~3ul), &x,
				       (at & ~3ul) + 4 <= len ? 4 : 0);
			}
			break;
		case 3:
			/* a 16-bit length field */
			if (at + 2 <= len) {
				u16 x = (u16)atht_rand();

				memcpy(d + at, &x, 2);
			}
			break;
		case 4:
			memset(d + at, 0, min_t(unsigned long, len - at,
						1 + atht_rand() % 16));
			break;
		default:
			/* truncate */
			if (atht_rand() % 4 == 0)
				len = at;
			break;
		}
		if (!len)
			break;
	}
	return len;
}

/* ===========================================================================
 * board-2.bin walker (independent of the drivers)
 * ======================================================================== */

int a1xt_bd_walk(const unsigned char *d, unsigned long len,
		 const char *magic,
		 void (*fn)(void *ctx, unsigned int ie, const char *name,
			    const unsigned char *data, unsigned int dlen),
		 void *ctx)
{
	unsigned long ml = strlen(magic) + 1, off;
	int names = 0;

	if (len < ml || memcmp(d, magic, ml))
		return -1;
	off = ALIGN(ml, 4);
	while (off + 8 < len) {
		u32 id = get_unaligned_le32(d + off);
		u32 il = get_unaligned_le32(d + off + 4);
		unsigned long sub, end;
		char name[256] = "";

		off += 8;
		if (ALIGN((unsigned long)il, 4) > len - off)
			return -1;
		end = off + il;
		sub = off;
		while (sub + 8 < end) {
			u32 sid = get_unaligned_le32(d + sub);
			u32 sl = get_unaligned_le32(d + sub + 4);

			sub += 8;
			if (ALIGN((unsigned long)sl, 4) > end - sub)
				return -1;
			if (sid == 0) {
				unsigned int n = min_t(u32, sl, sizeof(name) - 1);

				memcpy(name, d + sub, n);
				name[n] = 0;
				names++;
			} else if (sid == 1 && name[0] && fn) {
				fn(ctx, id, name, d + sub, sl);
			}
			sub += ALIGN((unsigned long)sl, 4);
		}
		off += ALIGN((unsigned long)il, 4);
	}
	return names;
}

/* ===========================================================================
 * QMI messages: round trips and hostile input
 * ======================================================================== */

static const struct qmi_elem_info *ei_skip_tlv(const struct qmi_elem_info *ei)
{
	u8 t = ei->tlv_type;

	while (ei->data_type != QMI_EOTI && ei->tlv_type == t)
		ei++;
	return ei;
}

static int ei_supported(const struct qmi_elem_info *ei)
{
	for (; ei->data_type != QMI_EOTI; ei++) {
		switch (ei->data_type) {
		case QMI_OPT_FLAG:
		case QMI_DATA_LEN:
		case QMI_UNSIGNED_1_BYTE:
		case QMI_UNSIGNED_2_BYTE:
		case QMI_UNSIGNED_4_BYTE:
		case QMI_UNSIGNED_8_BYTE:
		case QMI_SIGNED_2_BYTE_ENUM:
		case QMI_SIGNED_4_BYTE_ENUM:
		case QMI_STRING:
			break;
		case QMI_STRUCT:
			if (!ei->ei_array || !ei_supported(ei->ei_array))
				return 0;
			break;
		default:
			kprintf("qmi: element type %d (tlv 0x%x) not modelled\n",
				ei->data_type, ei->tlv_type);
			return 0;
		}
	}
	return 1;
}

/* Fill a C structure with random contents the descriptors allow. */
static void qmi_fill(const struct qmi_elem_info *ei, u8 *cs, int level)
{
	u32 count = 1;

	while (ei->data_type != QMI_EOTI) {
		u8 *p = cs + ei->offset;

		switch (ei->data_type) {
		case QMI_OPT_FLAG:
			*p = atht_rand() % 3 != 0;
			if (!*p) {
				ei = ei_skip_tlv(ei);
				continue;
			}
			break;
		case QMI_DATA_LEN: {
			const struct qmi_elem_info *nx = ei + 1;
			u32 max = nx->elem_len;
			u32 v = atht_rand() % 4 == 0 ? max :
				(max ? atht_rand() % (max + 1) : 0);

			/* keep big messages inside the 16-bit QMI length */
			if ((u64)v * nx->elem_size > 4096 &&
			    nx->data_type != QMI_STRUCT)
				v = 4096 / max_t(u32, nx->elem_size, 1);
			if (nx->data_type == QMI_STRUCT && v > 8)
				v = 8;
			memset(p, 0, sizeof(u32));
			memcpy(p, &v, ei->elem_size <= 4 ? ei->elem_size : 4);
			count = v;
			break;
		}
		case QMI_STRING: {
			u32 n = ei->elem_len > 1 ?
				atht_rand() % min_t(u32, ei->elem_len, 200) : 0;

			for (u32 i = 0; i < n; i++)
				p[i] = (u8)('a' + atht_rand() % 26);
			p[n] = 0;
			break;
		}
		case QMI_STRUCT: {
			u32 c = ei->array_type == NO_ARRAY ? 1 :
				ei->array_type == STATIC_ARRAY ? ei->elem_len :
				count;

			for (u32 i = 0; i < c; i++)
				qmi_fill(ei->ei_array, p + i * ei->elem_size,
					 level + 1);
			break;
		}
		default: {
			u32 c = ei->array_type == NO_ARRAY ? 1 :
				ei->array_type == STATIC_ARRAY ? ei->elem_len :
				count;

			atht_fill(p, c * ei->elem_size);
			break;
		}
		}
		if (ei->data_type != QMI_DATA_LEN)
			count = 1;
		ei++;
	}
}

static int g_qmi_roundtrips;

static void qmi_roundtrip(const struct a1xt_qmi_msg *m)
{
	unsigned int sz = max_t(unsigned int, m->size, 8);
	u8 *s1 = kzalloc(sz, GFP_KERNEL), *s2 = kzalloc(sz, GFP_KERNEL);
	size_t l1 = 65535, l2 = 65535;
	void *b1, *b2;
	int rc;

	T_ASSERT(s1 && s2);
	qmi_fill(m->ei, s1, 1);
	b1 = qmi_encode_message(QMI_REQUEST, 0x20, &l1, 7, m->ei, s1);
	if (IS_ERR(b1)) {
		/* a random size combination over the message limit */
		T_EQ(PTR_ERR(b1), -ETOOSMALL);
		goto out;
	}
	rc = qmi_decode_message(b1, l1, m->ei, s2);
	if (rc < 0)
		kprintf("qmi: %s round trip decode %d (len %zu)\n", m->name,
		       rc, l1);
	T_ASSERT(rc >= 0);
	b2 = qmi_encode_message(QMI_REQUEST, 0x20, &l2, 7, m->ei, s2);
	T_ASSERT(!IS_ERR(b2));
	T_EQ(l1, l2);
	T_ASSERT(!memcmp(b1, b2, l1));
	kfree(b2);
	kfree(b1);
	g_qmi_roundtrips++;
out:
	kfree(s1);
	kfree(s2);
}

/* Decode `len' bytes with the bytes behind the input and behind the C
 * structure poisoned. */
static void qmi_hostile(const struct a1xt_qmi_msg *m, const u8 *msg,
			size_t len)
{
	unsigned int sz = max_t(unsigned int, m->size, 8);
	u8 *in = kmalloc(len + 64, GFP_KERNEL);
	u8 *cs = kzalloc(sz + 64, GFP_KERNEL);

	T_ASSERT(in && cs);
	memcpy(in, msg, len);
	atht_poison(in + len, 64);
	atht_poison(cs + sz, 64);
	(void)qmi_decode_message(in, len, m->ei, cs);
	atht_unpoison(cs + sz, 64);
	atht_unpoison(in + len, 64);
	kfree(cs);
	kfree(in);
}

int a1xt_qmi_messages(const struct a1xt_qmi_msg *msgs, int n, int fuzz)
{
	int i, k, supported = 0;
	u8 *buf = kmalloc(70000, GFP_KERNEL);

	T_ASSERT(buf);
	g_qmi_roundtrips = 0;
	for (i = 0; i < n; i++) {
		if (!ei_supported(msgs[i].ei)) {
			kprintf("qmi: %s uses a type the helpers lack\n",
			       msgs[i].name);
			T_ASSERT(0);
		}
		supported++;
		for (k = 0; k < 400; k++)
			qmi_roundtrip(&msgs[i]);
	}
	T_ASSERT(g_qmi_roundtrips > supported * 300);
	for (k = 0; k < fuzz; k++) {
		const struct a1xt_qmi_msg *m = &msgs[atht_rand() % (u32)n];
		size_t len;

		switch (k % 3) {
		case 0:
			/* random bytes */
			len = atht_rand() % 1200;
			atht_fill(buf, (unsigned int)len);
			break;
		case 1: {
			/* random TLVs with the message's own types */
			const struct qmi_elem_info *ei = m->ei;
			int ne = 0;

			while (ei[ne].data_type != QMI_EOTI)
				ne++;
			len = sizeof(struct qmi_header);
			atht_fill(buf, (unsigned int)len);
			for (int t = atht_rand() % 8; t > 0 && len < 60000; t--) {
				u16 tl = (u16)(atht_rand() % 4 ? atht_rand() % 64 :
					      atht_rand());

				buf[len] = ne ? ei[atht_rand() % (u32)ne].tlv_type :
					   (u8)atht_rand();
				put_unaligned_le16(tl, buf + len + 1);
				len += 3;
				{
					u32 room = len < 60000 ? 60000 - (u32)len : 0;

					if (atht_rand() % 3)
						tl = (u16)min_t(u32, tl, room);
					else
						tl = (u16)min_t(u32, atht_rand() % 32,
								room);
				}
				atht_fill(buf + len, tl);
				len += tl;
			}
			break;
		}
		default: {
			/* a valid message, mutated */
			unsigned int sz = max_t(unsigned int, m->size, 8);
			u8 *s = kzalloc(sz, GFP_KERNEL);
			size_t l = 65535;
			void *b;

			T_ASSERT(s);
			qmi_fill(m->ei, s, 1);
			b = qmi_encode_message(QMI_RESPONSE, 0x20, &l, 9, m->ei, s);
			kfree(s);
			if (IS_ERR(b)) {
				len = 0;
				break;
			}
			memcpy(buf, b, min_t(size_t, l, 70000));
			kfree(b);
			len = a1xt_mutate(buf, l);
			break;
		}
		}
		if (!len)
			continue;
		qmi_hostile(m, buf, len);
	}
	kfree(buf);
	return g_qmi_roundtrips;
}

/* ===========================================================================
 * main
 * ======================================================================== */

static void qmi_group(void)
{
	a11t_qmi();
	a12t_qmi();
}

static void tables_group(void)
{
	a11t_tables();
	a12t_tables();
}

static void fw_real_group(void)
{
	a11t_fw_real();
	a12t_fw_real();
}

static void fw_fuzz_group(void)
{
	a11t_fw_fuzz();
	a12t_fw_fuzz();
}

static void msgfuzz_group(void)
{
	a11t_msgfuzz();
	a12t_msgfuzz();
}

int main(int argc, char **argv);
int main(int argc, char **argv)
{
	g_argc = argc;
	g_argv = argv;
	g_fw_dir = iwlh_getenv("ATH_FW_DIR");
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
	/* the bus stack as the driver table brings it up */
	T_EQ(wl_init_mhi_init(), 0);
	T_EQ(wl_init_qrtr_proto_init(), 0);
	T_EQ(wl_init_qcom_mhi_qrtr_driver(), 0);
	if (atht_want("tables"))
		test_case("tables", tables_group);
	if (atht_want("fw_real"))
		test_case("fw_real", fw_real_group);
	if (atht_want("fw_fuzz"))
		test_case("fw_fuzz", fw_fuzz_group);
	if (atht_want("qmi"))
		test_case("qmi", qmi_group);
	if (atht_want("qrtr"))
		test_case("qrtr", a1xt_qrtr);
	if (atht_want("mhi"))
		test_case("mhi", a1xt_mhi);
	if (atht_want("boot"))
		test_case("boot", a11t_boot);
	if (atht_want("msgfuzz"))
		test_case("msgfuzz", msgfuzz_group);
	if (atht_want("connect11"))
		test_case("connect11", a11t_connect);
	if (atht_want("connect12"))
		test_case("connect12", a12t_connect);
	test_summary_and_exit();
	return 0;
}
