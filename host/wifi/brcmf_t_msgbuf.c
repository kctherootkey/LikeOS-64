/* Host test of the Broadcom full-MAC driver: msgbuf.c included whole (see
 * brcmf_test.h) and the simulated dongle on top of it.  The dongle runs as
 * one thread, like the firmware's message engine: it takes what the driver
 * submitted (ioctl requests, buffer posts, flow ring requests, transmit
 * posts), hands ioctls and frames to the firmware behaviour the test
 * supplies, delivers queued events, received frames and raw items through
 * the completion rings, and raises the "interrupt" (the driver's ring
 * processing) itself -- one interrupt source, as on the hardware.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "msgbuf.c"
#include "brcmf_test.h"

#define T_POOL 1024
#define T_MAX_IOCTL 8192u

struct t_post {
	u32 pktid;
	u64 addr;
	u32 len;
};

struct t_pool {
	struct t_post e[T_POOL];
	unsigned int head, n;
};

enum { Q_EVENT, Q_RX, Q_RAW };

struct t_pend {
	struct list_head node;
	int kind, ifidx, ring;
	unsigned long seq;
	u32 len;
	u8 data[];
};

static struct brcmft_dev *g_dev;
static struct brcmft_fw g_fw;
static struct task_struct *g_thread;
static spinlock_t g_qlock;
static LIST_HEAD(g_q);
static unsigned long g_queued, g_done;
static struct t_pool g_ioctl_bufs, g_event_bufs, g_rx_bufs;
static bool g_flow_open[256];
static u8 g_flow_ifidx[256];
static struct brcmft_stats g_stats;
static u8 g_iobuf[T_MAX_IOCTL];
static bool g_need_irq;

static void pool_put(struct t_pool *p, u32 pktid, u64 addr, u32 len)
{
	struct t_post *e;

	if (p->n == T_POOL)
		return;
	e = &p->e[(p->head + p->n) % T_POOL];
	e->pktid = pktid;
	e->addr = addr;
	e->len = len;
	p->n++;
}

static bool pool_get(struct t_pool *p, struct t_post *out)
{
	if (!p->n)
		return false;
	*out = p->e[p->head];
	p->head = (p->head + 1) % T_POOL;
	p->n--;
	return true;
}

static u64 baddr(const struct msgbuf_buf_addr *a)
{
	return ((u64)le32_to_cpu(a->high_addr) << 32) | le32_to_cpu(a->low_addr);
}

/* A host buffer the driver handed over by DMA address. */
static u8 *host_mem(u64 addr, u32 len)
{
	if (!len || !is_phys_in_direct_map(addr) ||
	    !is_phys_in_direct_map(addr + len - 1))
		return NULL;
	return phys_to_virt(addr);
}

static struct brcmf_msgbuf *t_msgbuf(void)
{
	struct brcmf_bus *bus = dev_get_drvdata(brcmft_dev_device(g_dev));

	if (!bus->drvr || !bus->drvr->proto)
		return NULL;
	return bus->drvr->proto->pd;
}

/* Put a completion; when the ring is full let the driver drain it. */
static int put(int ring, const void *item, unsigned int len)
{
	for (int tries = 0; tries < 200; tries++) {
		if (!brcmft_d2h_put(g_dev, ring, item, len)) {
			g_need_irq = true;
			return 0;
		}
		brcmft_irq(g_dev);
		g_need_irq = false;
		msleep(1);
	}
	return -EBUSY;
}

static void do_ioctl(const struct msgbuf_ioctl_req_hdr *req)
{
	struct msgbuf_ioctl_resp_hdr resp;
	struct t_post buf;
	u32 inlen = le16_to_cpu(req->input_buf_len);
	u32 outlen = le16_to_cpu(req->output_buf_len);
	u32 n = max(inlen, outlen), retlen = 0;
	const u8 *in = host_mem(baddr(&req->req_buf_addr), inlen);
	u8 *dst;
	int status;

	pool_get(&g_ioctl_bufs, &buf); /* the caller made sure there is one */
	if (n > T_MAX_IOCTL)
		n = T_MAX_IOCTL;
	memset(g_iobuf, 0, n);
	if (in)
		memcpy(g_iobuf, in, min(inlen, n));
	status = g_fw.ioctl(g_fw.ctx, req->msg.ifidx, le32_to_cpu(req->cmd),
			    g_iobuf, min(inlen, n), min(outlen, n), &retlen);
	if (retlen > n)
		retlen = n;
	if (retlen > buf.len)
		retlen = buf.len;
	dst = host_mem(buf.addr, buf.len);
	if (dst && retlen)
		memcpy(dst, g_iobuf, retlen);
	memset(&resp, 0, sizeof(resp));
	resp.msg.msgtype = MSGBUF_TYPE_IOCTL_CMPLT;
	resp.msg.ifidx = req->msg.ifidx;
	resp.msg.request_id = cpu_to_le32(buf.pktid);
	resp.compl_hdr.status = cpu_to_le16((u16)(s16)status);
	resp.resp_len = cpu_to_le16(retlen);
	resp.trans_id = req->trans_id;
	resp.cmd = req->cmd;
	g_stats.ioctls++;
	put(BRCMF_D2H_MSGRING_CONTROL_COMPLETE, &resp, sizeof(resp));
}

static void flow_reply(u8 type, u16 id, u8 ifidx)
{
	struct msgbuf_flowring_create_resp r;

	memset(&r, 0, sizeof(r));
	r.msg.msgtype = type;
	r.msg.ifidx = ifidx;
	r.compl_hdr.flow_ring_id = cpu_to_le16(id);
	put(BRCMF_D2H_MSGRING_CONTROL_COMPLETE, &r, sizeof(r));
}

/* The control submission ring.  Returns whether it did something. */
static bool poll_control(void)
{
	void *item;
	unsigned int ilen;
	bool did = false;

	while (brcmft_h2d_peek(g_dev, BRCMF_H2D_MSGRING_CONTROL_SUBMIT, &item,
			       &ilen)) {
		const struct msgbuf_common_hdr *h = item;

		switch (h->msgtype) {
		case MSGBUF_TYPE_IOCTLRESP_BUF_POST:
		case MSGBUF_TYPE_EVENT_BUF_POST: {
			const struct msgbuf_rx_ioctl_resp_or_event *p = item;

			pool_put(h->msgtype == MSGBUF_TYPE_EVENT_BUF_POST ?
					 &g_event_bufs : &g_ioctl_bufs,
				 le32_to_cpu(h->request_id),
				 baddr(&p->host_buf_addr),
				 le16_to_cpu(p->host_buf_len));
			break;
		}
		case MSGBUF_TYPE_IOCTLPTR_REQ:
			if (!g_fw.ioctl)
				break; /* a dead firmware: never answers */
			if (!g_ioctl_bufs.n)
				return did; /* wait for a response buffer */
			do_ioctl(item);
			break;
		case MSGBUF_TYPE_FLOW_RING_CREATE: {
			const struct msgbuf_tx_flowring_create_req *c = item;
			u16 id = le16_to_cpu(c->flow_ring_id);
			int k = id - BRCMF_H2D_MSGRING_FLOWRING_IDSTART;

			if (k >= 0 && k < brcmft_max_flowrings(g_dev) &&
			    k < (int)ARRAY_SIZE(g_flow_open)) {
				brcmft_flowring_reset(g_dev, k);
				g_flow_open[k] = true;
				g_flow_ifidx[k] = h->ifidx;
			}
			g_stats.flow_creates++;
			flow_reply(MSGBUF_TYPE_FLOW_RING_CREATE_CMPLT, id,
				   h->ifidx);
			break;
		}
		case MSGBUF_TYPE_FLOW_RING_DELETE: {
			const struct msgbuf_tx_flowring_delete_req *c = item;
			u16 id = le16_to_cpu(c->flow_ring_id);
			int k = id - BRCMF_H2D_MSGRING_FLOWRING_IDSTART;

			if (k >= 0 && k < (int)ARRAY_SIZE(g_flow_open))
				g_flow_open[k] = false;
			g_stats.flow_deletes++;
			flow_reply(MSGBUF_TYPE_FLOW_RING_DELETE_CMPLT, id,
				   h->ifidx);
			break;
		}
		default:
			break;
		}
		brcmft_h2d_done(g_dev, BRCMF_H2D_MSGRING_CONTROL_SUBMIT);
		did = true;
	}
	return did;
}

static bool poll_rxpost(void)
{
	void *item;
	unsigned int ilen;
	bool did = false;

	while (brcmft_h2d_peek(g_dev, BRCMF_H2D_MSGRING_RXPOST_SUBMIT, &item,
			       &ilen)) {
		const struct msgbuf_rx_bufpost *p = item;

		if (p->msg.msgtype == MSGBUF_TYPE_RXBUF_POST)
			pool_put(&g_rx_bufs, le32_to_cpu(p->msg.request_id),
				 baddr(&p->data_buf_addr),
				 le16_to_cpu(p->data_buf_len));
		brcmft_h2d_done(g_dev, BRCMF_H2D_MSGRING_RXPOST_SUBMIT);
		did = true;
	}
	return did;
}

static bool poll_flowrings(void)
{
	static u8 frame[ETH_HLEN + 4096];
	bool did = false;
	int n = brcmft_max_flowrings(g_dev);

	for (int k = 0; k < n && k < (int)ARRAY_SIZE(g_flow_open); k++) {
		void *item;
		unsigned int ilen;

		if (!g_flow_open[k])
			continue;
		while (brcmft_h2d_peek(g_dev, BRCMFT_FLOWRING(k), &item, &ilen)) {
			const struct msgbuf_tx_msghdr *tx = item;
			struct msgbuf_tx_status st;
			u32 dlen = le16_to_cpu(tx->data_len);
			const u8 *data = host_mem(baddr(&tx->data_buf_addr), dlen);

			if (tx->msg.msgtype == MSGBUF_TYPE_TX_POST) {
				memcpy(frame, tx->txhdr, ETH_HLEN);
				if (data && dlen <= sizeof(frame) - ETH_HLEN)
					memcpy(frame + ETH_HLEN, data, dlen);
				else
					dlen = 0;
				g_stats.tx_frames++;
				if (g_fw.tx)
					g_fw.tx(g_fw.ctx, tx->msg.ifidx, frame,
						ETH_HLEN + dlen);
				memset(&st, 0, sizeof(st));
				st.msg.msgtype = MSGBUF_TYPE_TX_STATUS;
				st.msg.ifidx = tx->msg.ifidx;
				st.msg.request_id = tx->msg.request_id;
				st.compl_hdr.flow_ring_id = cpu_to_le16(
					k + BRCMF_H2D_MSGRING_FLOWRING_IDSTART);
				put(BRCMF_D2H_MSGRING_TX_COMPLETE, &st,
				    sizeof(st));
			}
			brcmft_h2d_done(g_dev, BRCMFT_FLOWRING(k));
			did = true;
		}
	}
	return did;
}

/* Deliver one queued item: 1 done, 0 must wait for a buffer. */
static int deliver(struct t_pend *p)
{
	struct brcmf_msgbuf *m = t_msgbuf();
	u32 off = m ? m->rx_dataoffset : 0;
	struct t_post buf;
	u8 *dst;

	switch (p->kind) {
	case Q_RAW:
		g_stats.raw++;
		put(p->ring, p->data, p->len);
		return 1;
	case Q_EVENT: {
		struct msgbuf_rx_event ev;

		if (!pool_get(&g_event_bufs, &buf))
			return 0;
		dst = host_mem(buf.addr, buf.len);
		if (!dst || off + p->len > buf.len) {
			g_stats.dropped_no_buffer++;
			pool_put(&g_event_bufs, buf.pktid, buf.addr, buf.len);
			return 1;
		}
		memcpy(dst + off, p->data, p->len);
		memset(&ev, 0, sizeof(ev));
		ev.msg.msgtype = MSGBUF_TYPE_WL_EVENT;
		ev.msg.ifidx = p->ifidx;
		ev.msg.request_id = cpu_to_le32(buf.pktid);
		ev.event_data_len = cpu_to_le16(p->len);
		g_stats.events++;
		put(BRCMF_D2H_MSGRING_CONTROL_COMPLETE, &ev, sizeof(ev));
		return 1;
	}
	case Q_RX: {
		struct msgbuf_rx_complete rx;

		if (!pool_get(&g_rx_bufs, &buf))
			return 0;
		dst = host_mem(buf.addr, buf.len);
		if (!dst || off + p->len > buf.len) {
			g_stats.dropped_no_buffer++;
			pool_put(&g_rx_bufs, buf.pktid, buf.addr, buf.len);
			return 1;
		}
		memcpy(dst + off, p->data, p->len);
		memset(&rx, 0, sizeof(rx));
		rx.msg.msgtype = MSGBUF_TYPE_RX_CMPLT;
		rx.msg.ifidx = p->ifidx;
		rx.msg.request_id = cpu_to_le32(buf.pktid);
		rx.data_len = cpu_to_le16(p->len);
		rx.flags = cpu_to_le16(BRCMF_MSGBUF_PKT_FLAGS_FRAME_802_3);
		g_stats.rx_frames++;
		put(BRCMF_D2H_MSGRING_RX_COMPLETE, &rx, sizeof(rx));
		return 1;
	}
	}
	return 1;
}

static bool poll_queue(void)
{
	bool did = false;

	for (;;) {
		struct t_pend *p;
		unsigned long flags;

		spin_lock_irqsave(&g_qlock, flags);
		p = list_first_entry_or_null(&g_q, struct t_pend, node);
		spin_unlock_irqrestore(&g_qlock, flags);
		if (!p || !deliver(p))
			break;
		spin_lock_irqsave(&g_qlock, flags);
		list_del(&p->node);
		spin_unlock_irqrestore(&g_qlock, flags);
		/* the interrupt for it before it counts as delivered */
		if (g_need_irq) {
			brcmft_irq(g_dev);
			g_need_irq = false;
		}
		__atomic_store_n(&g_done, p->seq, __ATOMIC_RELEASE);
		kfree(p);
		did = true;
	}
	return did;
}

static int dongle_thread(void *arg)
{
	(void)arg;
	while (!kthread_should_stop()) {
		bool did;

		did = poll_control();
		did |= poll_rxpost();
		did |= poll_flowrings();
		if (g_need_irq) {
			brcmft_irq(g_dev);
			g_need_irq = false;
		}
		did |= poll_queue();
		if (!did)
			msleep(1);
	}
	return 0;
}

void brcmft_dongle_start(struct brcmft_dev *d, const struct brcmft_fw *fw)
{
	struct t_pend *p, *nx;

	list_for_each_entry_safe(p, nx, &g_q, node) {
		list_del(&p->node);
		kfree(p);
	}
	g_done = g_queued;
	g_dev = d;
	g_fw = *fw;
	spin_lock_init(&g_qlock);
	memset(&g_ioctl_bufs, 0, sizeof(g_ioctl_bufs));
	memset(&g_event_bufs, 0, sizeof(g_event_bufs));
	memset(&g_rx_bufs, 0, sizeof(g_rx_bufs));
	memset(g_flow_open, 0, sizeof(g_flow_open));
	memset(&g_stats, 0, sizeof(g_stats));
	g_need_irq = false;
	g_thread = kthread_run(dongle_thread, NULL, "t_dongle");
}

void brcmft_dongle_resume(struct brcmft_dev *d, const struct brcmft_fw *fw)
{
	if (g_thread)
		return;
	g_dev = d;
	g_fw = *fw;
	g_thread = kthread_run(dongle_thread, NULL, "t_dongle");
}

void brcmft_dongle_stop(void)
{
	if (!g_thread)
		return;
	kthread_stop(g_thread);
	g_thread = NULL;
}

/* What was never delivered (the device went away). */
static void __attribute__((destructor)) t_queue_free(void)
{
	struct t_pend *p, *n;

	list_for_each_entry_safe(p, n, &g_q, node) {
		list_del(&p->node);
		kfree(p);
	}
}

static int enqueue(int kind, int ifidx, int ring, const void *data,
		   unsigned int len)
{
	struct t_pend *p = kmalloc(sizeof(*p) + len, GFP_KERNEL);
	unsigned long flags;

	if (!p)
		return -ENOMEM;
	p->kind = kind;
	p->ifidx = ifidx;
	p->ring = ring;
	p->len = len;
	memcpy(p->data, data, len);
	spin_lock_irqsave(&g_qlock, flags);
	p->seq = ++g_queued;
	list_add_tail(&p->node, &g_q);
	spin_unlock_irqrestore(&g_qlock, flags);
	return 0;
}

int brcmft_send_event(int ifidx, const void *frame, unsigned int len)
{
	return enqueue(Q_EVENT, ifidx, 0, frame, len);
}

int brcmft_send_rx(int ifidx, const void *frame, unsigned int len)
{
	return enqueue(Q_RX, ifidx, 0, frame, len);
}

int brcmft_send_raw(int ring, const void *item, unsigned int len)
{
	return enqueue(Q_RAW, 0, ring, item, len);
}

int brcmft_dongle_flush(int ms)
{
	for (int i = 0; i < ms; i++) {
		unsigned long q;

		spin_lock(&g_qlock);
		q = g_queued;
		spin_unlock(&g_qlock);
		if (__atomic_load_n(&g_done, __ATOMIC_ACQUIRE) >= q)
			return 0;
		msleep(1);
	}
	return -ETIME;
}

void brcmft_dongle_stats(struct brcmft_stats *s)
{
	*s = g_stats;
}

int brcmft_random_completion(unsigned int (*rnd)(void), void *item,
			     unsigned int len)
{
	static const u8 types[] = {
		MSGBUF_TYPE_GEN_STATUS, MSGBUF_TYPE_RING_STATUS,
		MSGBUF_TYPE_FLOW_RING_CREATE_CMPLT,
		MSGBUF_TYPE_FLOW_RING_DELETE_CMPLT,
		MSGBUF_TYPE_FLOW_RING_FLUSH_CMPLT, MSGBUF_TYPE_IOCTLPTR_REQ_ACK,
		MSGBUF_TYPE_IOCTL_CMPLT, MSGBUF_TYPE_WL_EVENT,
		MSGBUF_TYPE_TX_STATUS, MSGBUF_TYPE_RX_CMPLT,
		MSGBUF_TYPE_LPBK_DMAXFER_CMPLT,
	};
	struct msgbuf_common_hdr *h = item;
	u8 *b = item;
	unsigned int r = rnd();

	for (unsigned int i = 0; i < len; i++)
		b[i] = (u8)rnd();
	if (len < sizeof(struct msgbuf_rx_complete))
		return BRCMF_D2H_MSGRING_CONTROL_COMPLETE;
	h->msgtype = (r & 15) == 0 ? (u8)rnd() : types[r % ARRAY_SIZE(types)];
	/* request ids near the real ones most of the time */
	switch ((r >> 8) & 3) {
	case 0:
		h->request_id = cpu_to_le32(rnd() % (NR_RX_PKTIDS + 8));
		break;
	case 1:
		h->request_id = cpu_to_le32(rnd() % (NR_TX_PKTIDS + 8));
		break;
	default:
		break;
	}
	if ((r >> 10) & 1) {
		struct msgbuf_completion_hdr *c = (void *)(h + 1);

		c->flow_ring_id = cpu_to_le16(rnd() % 48);
	}
	if (h->msgtype == MSGBUF_TYPE_TX_STATUS && ((r >> 12) & 3))
		return BRCMF_D2H_MSGRING_TX_COMPLETE;
	if (h->msgtype == MSGBUF_TYPE_RX_CMPLT && ((r >> 12) & 3))
		return BRCMF_D2H_MSGRING_RX_COMPLETE;
	return BRCMF_D2H_MSGRING_CONTROL_COMPLETE + (r >> 14) % 3;
}
