/* Host test of the Qualcomm IPC router (ath/qrtr) with its name service
 * and the QMI client helpers (ath/qmi), over the kernel-internal sockets
 * of the compat layer (wl_sock.c): a fake remote node behind a fake
 * endpoint (what the MHI "IPCR" channel is on the hardware) exchanges
 * router packets with the kernel side; the tests drive the name service,
 * a QMI client's lookup and a request/response, flow control and the
 * remote's departure, then hostile packets.  The helpers for a fake remote
 * QMI service (a11t_boot) are here too.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define KBUILD_MODNAME "a1xtest"
#include <wl/compat.h>
#include <wl/qrtr.h>
#include <wl/net-sock.h>
#include <wl/soc/qcom/qmi.h>
#include "kernel/dev/nic/wireless/ath/qrtr/qrtr.h"
#include "a1x_bus.h"
#include "ath1x_test.h"

/* ===========================================================================
 * The fake remote node
 * ======================================================================== */

#define QRTR_V1 1
#define QRTR_V2 3

struct a1x_remote {
	struct qrtr_endpoint ep;
	struct sk_buff_head txq; /* packets the kernel sent to the remote */
	u32 node;
	bool registered;
};

static struct a1x_remote g_rt;
/* answer every packet that asks for it (confirm_rx) with RESUME_TX, as a
 * firmware does (the flow test turns it off to drive the window itself) */
static bool g_rt_auto_resume;

void a1xt_rt_auto_resume(bool on)
{
	g_rt_auto_resume = on;
}

static int a1x_xmit(struct qrtr_endpoint *ep, struct sk_buff *skb)
{
	struct a1x_remote *r = container_of(ep, struct a1x_remote, ep);

	if (skb_queue_len(&r->txq) > 4096) {
		kfree_skb(skb);
		return -ENOBUFS;
	}
	skb_queue_tail(&r->txq, skb);
	return 0;
}

void a1xt_rt_open(u32 node)
{
	T_ASSERT(!g_rt.registered);
	memset(&g_rt, 0, sizeof(g_rt));
	skb_queue_head_init(&g_rt.txq);
	g_rt.ep.xmit = a1x_xmit;
	g_rt.node = node;
	T_EQ(qrtr_endpoint_register(&g_rt.ep, QRTR_EP_NID_AUTO), 0);
	g_rt.registered = true;
}

void a1xt_rt_close(void)
{
	if (!g_rt.registered)
		return;
	qrtr_endpoint_unregister(&g_rt.ep);
	g_rt.registered = false;
	skb_queue_purge(&g_rt.txq);
}

int a1xt_rt_post_raw(const void *data, size_t len)
{
	return qrtr_endpoint_post(&g_rt.ep, data, len);
}

/* One packet from the remote (v1 header). */
int a1xt_rt_post(u32 type, u32 src_port, u32 dst_node, u32 dst_port,
		 const void *payload, u32 len, bool confirm)
{
	u8 *b = kzalloc(32 + ALIGN(len, 4), GFP_KERNEL);
	int ret;

	T_ASSERT(b);
	put_unaligned_le32(QRTR_V1, b);
	put_unaligned_le32(type, b + 4);
	put_unaligned_le32(g_rt.node, b + 8);
	put_unaligned_le32(src_port, b + 12);
	put_unaligned_le32(confirm, b + 16);
	put_unaligned_le32(len, b + 20);
	put_unaligned_le32(dst_node, b + 24);
	put_unaligned_le32(dst_port, b + 28);
	if (len)
		memcpy(b + 32, payload, len);
	ret = qrtr_endpoint_post(&g_rt.ep, b, 32 + ALIGN(len, 4));
	kfree(b);
	return ret;
}

/* A control packet from the remote's control port. */
int a1xt_rt_ctrl(u32 cmd, u32 a, u32 b, u32 c, u32 d)
{
	struct qrtr_ctrl_pkt pkt = {};

	pkt.cmd = cpu_to_le32(cmd);
	pkt.server.service = cpu_to_le32(a);
	pkt.server.instance = cpu_to_le32(b);
	pkt.server.node = cpu_to_le32(c);
	pkt.server.port = cpu_to_le32(d);
	return a1xt_rt_post(cmd, QRTR_PORT_CTRL, QRTR_NODE_BCAST,
			    QRTR_PORT_CTRL, &pkt, sizeof(pkt), false);
}

/* The next packet the kernel sent to the remote, parsed; 0 or -ETIME
 * after `ms' milliseconds. */
int a1xt_rt_next(struct a1xt_pkt *p, int ms)
{
	for (int t = 0;; t += 2) {
		struct sk_buff *skb = skb_dequeue(&g_rt.txq);

		if (skb) {
			T_ASSERT(skb->len >= 32);
			T_EQ(get_unaligned_le32(skb->data), QRTR_V1);
			p->type = get_unaligned_le32(skb->data + 4);
			p->src_node = get_unaligned_le32(skb->data + 8);
			p->src_port = get_unaligned_le32(skb->data + 12);
			p->confirm_rx = get_unaligned_le32(skb->data + 16);
			p->len = get_unaligned_le32(skb->data + 20);
			p->dst_node = get_unaligned_le32(skb->data + 24);
			p->dst_port = get_unaligned_le32(skb->data + 28);
			T_ASSERT(p->len <= skb->len - 32);
			T_ASSERT(p->len <= sizeof(p->data));
			memcpy(p->data, skb->data + 32, p->len);
			consume_skb(skb);
			if (g_rt_auto_resume && p->confirm_rx &&
			    p->type == QRTR_TYPE_DATA) {
				struct qrtr_ctrl_pkt c = {
					.cmd = cpu_to_le32(QRTR_TYPE_RESUME_TX),
					.client.node = cpu_to_le32(g_rt.node),
					.client.port = cpu_to_le32(p->dst_port) };

				a1xt_rt_post(QRTR_TYPE_RESUME_TX, p->dst_port,
					     p->src_node, p->src_port, &c,
					     sizeof(c), false);
			}
			return 0;
		}
		if (t >= ms)
			return -ETIME;
		msleep(2);
	}
}

/* Skip packets until one of `type' (to a port other than the control
 * port when data); -ETIME when none comes. */
int a1xt_rt_expect(struct a1xt_pkt *p, u32 type, int ms)
{
	while (!a1xt_rt_next(p, ms))
		if (p->type == type)
			return 0;
	return -ETIME;
}

void a1xt_rt_drain(void)
{
	skb_queue_purge(&g_rt.txq);
}

/* ===========================================================================
 * A QMI client on the kernel side
 * ======================================================================== */

#define A1X_SVC 0x45
#define A1X_INST 0x12

struct a1x_client {
	struct qmi_handle qmi;
	struct sockaddr_qrtr sq;
	volatile int new_server, del_server, net_reset, msgs, ind;
};

static struct a1x_client g_cl;

static int cl_new_server(struct qmi_handle *qmi, struct qmi_service *svc)
{
	g_cl.sq.sq_family = AF_QIPCRTR;
	g_cl.sq.sq_node = svc->node;
	g_cl.sq.sq_port = svc->port;
	g_cl.new_server++;
	return 0;
}

static void cl_del_server(struct qmi_handle *qmi, struct qmi_service *svc)
{
	g_cl.del_server++;
}

static void cl_net_reset(struct qmi_handle *qmi)
{
	g_cl.net_reset++;
}

static const struct qmi_ops cl_ops = {
	.new_server = cl_new_server,
	.del_server = cl_del_server,
	.net_reset = cl_net_reset,
};

/* indication 0x30: one u32 TLV 0x10 */
struct a1x_ind {
	u8 v_valid;
	u32 v;
};

static const struct qmi_elem_info a1x_ind_ei[] = {
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8),
	  .array_type = NO_ARRAY, .tlv_type = 0x10,
	  .offset = offsetof(struct a1x_ind, v_valid) },
	{ .data_type = QMI_UNSIGNED_4_BYTE, .elem_len = 1,
	  .elem_size = sizeof(u32), .array_type = NO_ARRAY, .tlv_type = 0x10,
	  .offset = offsetof(struct a1x_ind, v) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE },
};

static u32 g_ind_value;

static void cl_ind(struct qmi_handle *qmi, struct sockaddr_qrtr *sq,
		   struct qmi_txn *txn, const void *decoded)
{
	const struct a1x_ind *ind = decoded;

	if (ind->v_valid)
		g_ind_value = ind->v;
	g_cl.ind++;
}

static const struct qmi_msg_handler cl_handlers[] = {
	{ .type = QMI_INDICATION, .msg_id = 0x30, .ei = a1x_ind_ei,
	  .decoded_size = sizeof(struct a1x_ind), .fn = cl_ind },
	{}
};

struct a1x_resp {
	struct qmi_response_type_v01 resp;
};

static const struct qmi_elem_info a1x_resp_ei[] = {
	{ .data_type = QMI_STRUCT, .elem_len = 1,
	  .elem_size = sizeof(struct qmi_response_type_v01),
	  .array_type = NO_ARRAY, .tlv_type = 0x02,
	  .offset = offsetof(struct a1x_resp, resp),
	  .ei_array = qmi_response_type_v01_ei },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY,
	  .tlv_type = QMI_COMMON_TLV_TYPE },
};

static int wait_for(volatile int *v, int want, int ms)
{
	for (int t = 0; t < ms; t += 2) {
		if (*v >= want)
			return 0;
		msleep(2);
	}
	return *v >= want ? 0 : -ETIME;
}

/* A QMI message from the remote service port to the client. */
static void rt_qmi(u32 src_port, u32 dst_port, int type, u16 msg_id,
		   u16 txn_id, const struct qmi_elem_info *ei, const void *c,
		   bool confirm)
{
	size_t len = 512;
	void *m = qmi_encode_message(type, msg_id, &len, txn_id, ei, c);

	T_ASSERT(!IS_ERR(m));
	T_EQ(a1xt_rt_post(QRTR_TYPE_DATA, src_port, 1, dst_port, m, (u32)len,
			  confirm), 0);
	kfree(m);
}

static void qrtr_flow(u32 svc_port)
{
	struct a1xt_pkt p;
	int confirms = 0;
	u64 t0;

	/* start from an empty window: the remote's RESUME_TX */
	T_EQ(a1xt_rt_post(QRTR_TYPE_RESUME_TX, svc_port, 1, QRTR_PORT_CTRL,
			  &(struct qrtr_ctrl_pkt){
				  .cmd = cpu_to_le32(QRTR_TYPE_RESUME_TX),
				  .client.node = cpu_to_le32(g_rt.node),
				  .client.port = cpu_to_le32(svc_port) },
			  sizeof(struct qrtr_ctrl_pkt), false), 0);
	/* 9 messages: the 5th asks for a RESUME_TX (low watermark) */
	for (int i = 0; i < 9; i++) {
		struct a1x_ind ind = { .v_valid = 1, .v = (u32)i };
		ssize_t r = qmi_send_indication(&g_cl.qmi, &g_cl.sq, 0x31,
						64, a1x_ind_ei, &ind);

		T_ASSERT(r >= 0);
		T_EQ(a1xt_rt_expect(&p, QRTR_TYPE_DATA, 2000), 0);
		T_EQ(p.dst_port, svc_port);
		confirms += !!p.confirm_rx;
		if (i == 4)
			T_ASSERT(p.confirm_rx);
	}
	T_EQ(confirms, 1);
	/* the remote answers with RESUME_TX: the counter restarts */
	T_EQ(a1xt_rt_post(QRTR_TYPE_RESUME_TX, svc_port, 1, QRTR_PORT_CTRL,
			  &(struct qrtr_ctrl_pkt){
				  .cmd = cpu_to_le32(QRTR_TYPE_RESUME_TX),
				  .client.node = cpu_to_le32(g_rt.node),
				  .client.port = cpu_to_le32(svc_port) },
			  sizeof(struct qrtr_ctrl_pkt), false), 0);
	/* RESUME_TX names the remote client (node << 32 | port) */
	for (int i = 0; i < 10; i++) {
		struct a1x_ind ind = { .v_valid = 1, .v = 100 + (u32)i };

		T_ASSERT(qmi_send_indication(&g_cl.qmi, &g_cl.sq, 0x31, 64,
					     a1x_ind_ei, &ind) >= 0);
		T_EQ(a1xt_rt_expect(&p, QRTR_TYPE_DATA, 2000), 0);
	}
	/* pending is at the high watermark now: a remote that never sends
	 * RESUME_TX holds the next sender for the bounded wait only */
	t0 = ktime_get_ns();
	{
		struct a1x_ind ind = { .v_valid = 1, .v = 999 };

		T_ASSERT(qmi_send_indication(&g_cl.qmi, &g_cl.sq, 0x31, 64,
					     a1x_ind_ei, &ind) >= 0);
	}
	T_EQ(a1xt_rt_expect(&p, QRTR_TYPE_DATA, 2000), 0);
	T_ASSERT(p.confirm_rx);
	T_ASSERT(ktime_get_ns() - t0 >= 4000000000ull);
	T_ASSERT(ktime_get_ns() - t0 < 30000000000ull);
	kprintf("qrtr: flow control: confirm at the low watermark, RESUME_TX "
	       "restarts, a silent remote costs %llu ms then the send goes on\n",
	       (unsigned long long)((ktime_get_ns() - t0) / 1000000));
	/* the remote's RESUME_TX for that flow */
	T_EQ(a1xt_rt_post(QRTR_TYPE_RESUME_TX, svc_port, 1, QRTR_PORT_CTRL,
			  &(struct qrtr_ctrl_pkt){
				  .cmd = cpu_to_le32(QRTR_TYPE_RESUME_TX),
				  .client.node = cpu_to_le32(g_rt.node),
				  .client.port = cpu_to_le32(svc_port) },
			  sizeof(struct qrtr_ctrl_pkt), false), 0);
}

static void qrtr_fuzz(int iters, u32 client_port)
{
	u8 *b = kmalloc(2048 + 64, GFP_KERNEL);
	int accepted = 0;

	T_ASSERT(b);
	for (int i = 0; i < iters; i++) {
		u32 len, size;
		int ret;

		atht_fill(b, 256);
		switch (atht_rand() % 4) {
		case 0:
			/* anything */
			len = atht_rand() % 128;
			break;
		case 1:
			/* v1 header, random fields */
			size = atht_rand() % 3 ? atht_rand() % 64 : atht_rand();
			put_unaligned_le32(QRTR_V1, b);
			put_unaligned_le32(1 + atht_rand() % 12, b + 4);
			put_unaligned_le32(atht_rand() % 3 ? g_rt.node :
					   atht_rand(), b + 8);
			put_unaligned_le32(atht_rand() % 2 ? QRTR_PORT_CTRL :
					   atht_rand() % 8, b + 12);
			put_unaligned_le32(atht_rand() % 2, b + 16);
			put_unaligned_le32(size, b + 20);
			put_unaligned_le32(atht_rand() % 2 ? 1 : QRTR_NODE_BCAST,
					   b + 24);
			put_unaligned_le32(atht_rand() % 3 == 0 ? client_port :
					   atht_rand() % 2 ? QRTR_PORT_CTRL :
					   0xffff, b + 28);
			len = atht_rand() % 4 ? 32 + ALIGN(min_t(u32, size, 200), 4) :
			      atht_rand() % 256;
			break;
		case 2:
			/* v2 header with optional data */
			size = atht_rand() % 3 ? atht_rand() % 64 : atht_rand();
			b[0] = QRTR_V2;
			b[1] = (u8)(1 + atht_rand() % 12);
			b[2] = (u8)(atht_rand() % 2);
			b[3] = (u8)(atht_rand() % 4 ? 0 : atht_rand() % 64);
			put_unaligned_le32(size, b + 4);
			put_unaligned_le16((u16)(atht_rand() % 2 ? g_rt.node :
						 atht_rand()), b + 8);
			put_unaligned_le16((u16)(atht_rand() % 2 ? 0xfffe :
						 atht_rand()), b + 10);
			put_unaligned_le16(1, b + 12);
			put_unaligned_le16((u16)(atht_rand() % 2 ? 0xfffe :
						 client_port), b + 14);
			len = 16 + b[3] + ALIGN(min_t(u32, size, 200), 4);
			if (atht_rand() % 4 == 0)
				len = atht_rand() % 256;
			break;
		default: {
			/* a control packet with random contents */
			u32 cmd = 1 + atht_rand() % 12;

			put_unaligned_le32(QRTR_V1, b);
			put_unaligned_le32(cmd, b + 4);
			put_unaligned_le32(g_rt.node, b + 8);
			put_unaligned_le32(QRTR_PORT_CTRL, b + 12);
			put_unaligned_le32(0, b + 16);
			put_unaligned_le32(20, b + 20);
			put_unaligned_le32(QRTR_NODE_BCAST, b + 24);
			put_unaligned_le32(QRTR_PORT_CTRL, b + 28);
			put_unaligned_le32(cmd, b + 32);
			/* never claim our own node or the broadcast node */
			for (int k = 0; k < 4; k++)
				put_unaligned_le32(atht_rand() % 4 ?
						   atht_rand() % 64 :
						   atht_rand(), b + 36 + 4 * k);
			if (get_unaligned_le32(b + 44) <= 1 ||
			    get_unaligned_le32(b + 44) == QRTR_NODE_BCAST)
				put_unaligned_le32(g_rt.node, b + 44);
			if (get_unaligned_le32(b + 8) <= 1)
				put_unaligned_le32(g_rt.node, b + 8);
			len = 52;
			break;
		}
		}
		/* never impersonate the local node: the router would deliver
		 * a hostile packet as one of ours (the real remote cannot
		 * either: the header's node is the remote's) */
		if (b[0] == QRTR_V1 && len >= 12 &&
		    get_unaligned_le32(b + 8) == 1)
			put_unaligned_le32(g_rt.node, b + 8);
		if (b[0] == QRTR_V2 && len >= 10 &&
		    get_unaligned_le16(b + 8) == 1)
			put_unaligned_le16((u16)g_rt.node, b + 8);
		atht_poison(b + len, 2048 + 64 - len);
		ret = a1xt_rt_post_raw(b, len);
		atht_unpoison(b + len, 2048 + 64 - len);
		accepted += ret == 0;
		if (i % 64 == 0)
			a1xt_rt_drain();
	}
	kfree(b);
	msleep(50);
	a1xt_rt_drain();
	kprintf("qrtr: %d hostile packets (%d accepted by the router)\n",
	       iters, accepted);
}

void a1xt_qrtr(void)
{
	struct a1xt_pkt p;
	struct qmi_txn txn;
	struct a1x_resp resp = {};
	u32 client_port, svc_port = 0x4321;
	int iters = atht_iters(200000);

	memset(&g_cl, 0, sizeof(g_cl));
	a1xt_rt_open(7);
	/* the router says HELLO to the new node */
	T_EQ(a1xt_rt_expect(&p, QRTR_TYPE_HELLO, 2000), 0);
	T_EQ(p.dst_port, QRTR_PORT_CTRL);
	/* the remote answers; its node id is learned from the packet */
	T_EQ(a1xt_rt_ctrl(QRTR_TYPE_HELLO, 0, 0, 0, 0), 0);
	/* the remote announces its service */
	T_EQ(a1xt_rt_ctrl(QRTR_TYPE_NEW_SERVER, A1X_SVC, (1 | A1X_INST << 8),
			  7, svc_port), 0);

	/* a QMI client looks the service up */
	T_EQ(qmi_handle_init(&g_cl.qmi, 512, &cl_ops, cl_handlers), 0);
	T_EQ(qmi_add_lookup(&g_cl.qmi, A1X_SVC, 1, A1X_INST), 0);
	T_EQ(wait_for(&g_cl.new_server, 1, 3000), 0);
	T_EQ(g_cl.sq.sq_node, 7);
	T_EQ(g_cl.sq.sq_port, svc_port);

	/* a request: out to the remote, the response back */
	T_ASSERT(qmi_txn_init(&g_cl.qmi, &txn, a1x_resp_ei, &resp) >= 0);
	T_ASSERT(qmi_send_request(&g_cl.qmi, &g_cl.sq, &txn, 0x22, 64,
				  a1x_ind_ei,
				  &(struct a1x_ind){ .v_valid = 1, .v = 5 }) >= 0);
	T_EQ(a1xt_rt_expect(&p, QRTR_TYPE_DATA, 2000), 0);
	T_EQ(p.dst_node, 7);
	T_EQ(p.dst_port, svc_port);
	client_port = p.src_port;
	T_ASSERT(p.len >= 7);
	T_EQ(p.data[0], QMI_REQUEST);
	T_EQ(get_unaligned_le16(p.data + 3), 0x22);
	{
		struct a1x_resp r = {};

		r.resp.result = QMI_RESULT_SUCCESS_V01;
		rt_qmi(svc_port, client_port, QMI_RESPONSE, 0x22,
		       get_unaligned_le16(p.data + 1), a1x_resp_ei, &r, false);
	}
	T_ASSERT(qmi_txn_wait(&txn, msecs_to_jiffies(3000)) >= 0);
	T_EQ(resp.resp.result, QMI_RESULT_SUCCESS_V01);

	/* an indication with confirm_rx: decoded, and the router sends the
	 * remote a RESUME_TX after the client took it */
	rt_qmi(svc_port, client_port, QMI_INDICATION, 0x30, 0,
	       a1x_ind_ei, &(struct a1x_ind){ .v_valid = 1, .v = 0xabcd },
	       true);
	T_EQ(wait_for(&g_cl.ind, 1, 3000), 0);
	T_EQ(g_ind_value, 0xabcd);
	T_EQ(a1xt_rt_expect(&p, QRTR_TYPE_RESUME_TX, 3000), 0);
	T_EQ(p.dst_port, svc_port);

	/* a response nobody waits for, a hostile QMI header: dropped */
	rt_qmi(svc_port, client_port, QMI_RESPONSE, 0x22, 0x7777, a1x_resp_ei,
	       &resp, false);
	T_EQ(a1xt_rt_post(QRTR_TYPE_DATA, svc_port, 1, client_port, "ab", 2,
			  false), 0);
	msleep(20);

	qrtr_flow(svc_port);

	/* the service leaves, comes back */
	T_EQ(a1xt_rt_ctrl(QRTR_TYPE_DEL_SERVER, A1X_SVC, (1 | A1X_INST << 8),
			  7, svc_port), 0);
	T_EQ(wait_for(&g_cl.del_server, 1, 3000), 0);
	T_EQ(a1xt_rt_ctrl(QRTR_TYPE_NEW_SERVER, A1X_SVC, (1 | A1X_INST << 8),
			  7, svc_port), 0);
	T_EQ(wait_for(&g_cl.new_server, 2, 3000), 0);

	qrtr_fuzz(iters, client_port);

	/* still working after the fuzz: a fresh request/response */
	a1xt_rt_drain();
	T_EQ(a1xt_rt_ctrl(QRTR_TYPE_NEW_SERVER, A1X_SVC, (1 | A1X_INST << 8),
			  7, svc_port), 0);
	msleep(20);
	g_cl.sq.sq_node = 7;
	g_cl.sq.sq_port = svc_port;
	memset(&resp, 0, sizeof(resp));
	T_ASSERT(qmi_txn_init(&g_cl.qmi, &txn, a1x_resp_ei, &resp) >= 0);
	T_ASSERT(qmi_send_request(&g_cl.qmi, &g_cl.sq, &txn, 0x22, 64,
				  a1x_ind_ei,
				  &(struct a1x_ind){ .v_valid = 1, .v = 6 }) >= 0);
	T_EQ(a1xt_rt_expect(&p, QRTR_TYPE_DATA, 6000), 0);
	{
		struct a1x_resp r = {};

		r.resp.result = QMI_RESULT_SUCCESS_V01;
		rt_qmi(svc_port, p.src_port, QMI_RESPONSE, 0x22,
		       get_unaligned_le16(p.data + 1), a1x_resp_ei, &r, false);
	}
	T_ASSERT(qmi_txn_wait(&txn, msecs_to_jiffies(3000)) >= 0);

	/* the remote goes away: BYE to the name service, the client sees
	 * the server go */
	{
		int del = g_cl.del_server;

		a1xt_rt_close();
		T_EQ(wait_for(&g_cl.del_server, del + 1, 3000), 0);
	}
	/* a request to a node that is gone fails at once */
	T_ASSERT(qmi_txn_init(&g_cl.qmi, &txn, a1x_resp_ei, &resp) >= 0);
	T_ASSERT(qmi_send_request(&g_cl.qmi, &g_cl.sq, &txn, 0x22, 64,
				  a1x_ind_ei,
				  &(struct a1x_ind){ .v_valid = 1, .v = 7 }) < 0);
	qmi_txn_cancel(&txn);
	qmi_handle_release(&g_cl.qmi);
	kprintf("qrtr: HELLO, name service lookup, request/response, "
	       "indication + RESUME_TX, server leave/return, BYE: ok\n");
}
