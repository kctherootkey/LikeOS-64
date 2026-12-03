/* Host test of the MHI host stack (ath/mhi; host/test-wifi.sh ath1x): a
 * controller over a fake device -- its register file is memory, its
 * interrupts come from the recording table of a1x_stubs.c -- registered
 * with a configuration like the ath11k one (control event ring, data event
 * ring, the IPCR channel pair).  Then the device side turns hostile: event
 * ring read pointers outside the ring or unaligned, events of every type
 * with random pointers/lengths/codes/channels, transfer events naming
 * descriptors the host never queued, command completions pointing
 * anywhere; every buffer the stack hands back must be one the test queued.
 * Last a device crash (SYS_ERR state change event) reaches the controller
 * driver's status callback.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define KBUILD_MODNAME "a1xtest"
#include <wl/compat.h>
#include <wl/mhi.h>
#include "kernel/dev/nic/wireless/ath/mhi/host/internal.h"
#include "ath1x_test.h"

#define A1X_REG_LEN 0x1000
#define A1X_IRQ0 300

static u8 *g_regs;
static volatile int g_sys_err, g_cb_other;

static int fake_read_reg(struct mhi_controller *c, void __iomem *addr,
			 u32 *out)
{
	u8 *a = (u8 __force *)addr;

	if (a < g_regs || a + 4 > g_regs + A1X_REG_LEN) {
		*out = 0;
		return 0;
	}
	*out = get_unaligned_le32(a);
	return 0;
}

static void fake_write_reg(struct mhi_controller *c, void __iomem *addr,
			   u32 val)
{
	u8 *a = (u8 __force *)addr;

	if (a < g_regs || a + 4 > g_regs + A1X_REG_LEN)
		return;
	put_unaligned_le32(val, a);
}

static int fake_runtime_get(struct mhi_controller *c)
{
	return 0;
}

static void fake_runtime_put(struct mhi_controller *c)
{
}

static void fake_wake_get(struct mhi_controller *c, bool force)
{
}

static void fake_wake_put(struct mhi_controller *c, bool override)
{
}

static void fake_wake_toggle(struct mhi_controller *c)
{
}

static void fake_status_cb(struct mhi_controller *c, enum mhi_callback cb)
{
	if (cb == MHI_CB_SYS_ERROR || cb == MHI_CB_FATAL_ERROR)
		g_sys_err++;
	else
		g_cb_other++;
}

static const struct mhi_channel_config a1x_chans[] = {
	{ .num = 20, .name = "IPCR", .num_elements = 32, .event_ring = 1,
	  .dir = DMA_TO_DEVICE, .ee_mask = 0x4, .pollcfg = 0,
	  .doorbell = MHI_DB_BRST_DISABLE },
	{ .num = 21, .name = "IPCR", .num_elements = 32, .event_ring = 1,
	  .dir = DMA_FROM_DEVICE, .ee_mask = 0x4, .pollcfg = 0,
	  .doorbell = MHI_DB_BRST_DISABLE },
};

static struct mhi_event_config a1x_events[] = {
	{ .num_elements = 32, .irq_moderation_ms = 0, .irq = 1,
	  .mode = MHI_DB_BRST_DISABLE, .data_type = MHI_ER_CTRL },
	{ .num_elements = 64, .irq_moderation_ms = 1, .irq = 2,
	  .mode = MHI_DB_BRST_DISABLE, .priority = 1 },
};

static const struct mhi_controller_config a1x_config = {
	.max_channels = 30,
	.timeout_ms = 300,
	.num_channels = ARRAY_SIZE(a1x_chans),
	.ch_cfg = a1x_chans,
	.num_events = ARRAY_SIZE(a1x_events),
	.event_cfg = a1x_events,
};

/* ---- the buffers the test queued, the completions it got ---- */
#define A1X_BUFS 256
static u8 *g_buf[A1X_BUFS];
static int g_buf_out[A1X_BUFS]; /* queued, not completed */
static int g_done, g_bad;

static int buf_index(void *p)
{
	for (int i = 0; i < A1X_BUFS; i++)
		if (g_buf[i] == p)
			return i;
	return -1;
}

static void a1x_xfer_cb(struct mhi_device *md, struct mhi_result *res)
{
	int i = buf_index(res->buf_addr);

	/* only a buffer the test queued and not completed yet */
	if (i < 0 || !g_buf_out[i] || res->bytes_xferd > 512) {
		g_bad++;
		return;
	}
	g_buf_out[i] = 0;
	g_done++;
}

static void requeue(struct mhi_device *md, enum dma_data_direction dir,
		    int lo, int hi)
{
	for (int i = lo; i < hi; i++) {
		if (g_buf_out[i])
			continue;
		if (mhi_queue_buf(md, dir, g_buf[i], 512, MHI_EOT))
			break;
		g_buf_out[i] = 1;
	}
}

static void hostile_element(struct mhi_controller *c, struct mhi_ring_element *el,
			    struct mhi_chan *ch, bool ctrl)
{
	static const u8 types[] = {
		MHI_PKT_TYPE_TX_EVENT, MHI_PKT_TYPE_CMD_COMPLETION_EVENT,
		MHI_PKT_TYPE_RSC_TX_EVENT, MHI_PKT_TYPE_BW_REQ_EVENT,
		MHI_PKT_TYPE_INVALID, 0x7f, 0xff,
	};
	struct mhi_ring *tre = &ch->tre_ring;
	struct mhi_ring *cmd = &c->mhi_cmd[PRIMARY_CMD_RING].ring;
	u64 ptr;
	u8 type = types[atht_rand() % ARRAY_SIZE(types)];
	u8 code = (u8)(atht_rand() % 4 ? 1 + atht_rand() % 4 : atht_rand());
	u8 chan = (u8)(atht_rand() % 4 ? ch->chan : atht_rand());

	switch (atht_rand() % 6) {
	case 0: /* a descriptor in flight (or any in the ring) */
	case 1:
		ptr = tre->iommu_base + (atht_rand() % (tre->len / tre->el_size)) *
		      tre->el_size;
		break;
	case 2: /* the command ring */
		ptr = cmd->iommu_base + (atht_rand() % (cmd->len / cmd->el_size)) *
		      cmd->el_size;
		break;
	case 3: /* just outside / unaligned */
		ptr = tre->iommu_base + tre->len + (atht_rand() % 3) * 8;
		if (atht_rand() % 2)
			ptr = tre->iommu_base + 4 + atht_rand() % 64;
		break;
	default:
		ptr = ((u64)atht_rand() << 32) | atht_rand();
		break;
	}
	if (type == MHI_PKT_TYPE_RSC_TX_EVENT && atht_rand() % 2)
		ptr = (u64)(atht_rand() % (ch->buf_ring.len + 64));
	if (ctrl && type == MHI_PKT_TYPE_TX_EVENT && atht_rand() % 2)
		chan = (u8)atht_rand();
	el->ptr = cpu_to_le64(ptr);
	el->dword[0] = MHI_TRE_EV_DWORD0(code, (u16)atht_rand());
	el->dword[1] = MHI_TRE_EV_DWORD1(chan, type);
}

/* Fill the event ring with hostile elements, set a hostile read pointer
 * and let the stack process it. */
static int hostile_round(struct mhi_controller *c, struct mhi_event *ev,
			 struct mhi_chan *ch, bool ctrl)
{
	struct mhi_ring *r = &ev->ring;
	struct mhi_event_ctxt *er = &c->mhi_ctxt->er_ctxt[ev->er_index];
	size_t n = r->len / r->el_size;
	u64 rp;

	for (size_t i = 0; i < n; i++)
		hostile_element(c, (struct mhi_ring_element *)r->base + i, ch,
				ctrl);
	switch (atht_rand() % 5) {
	case 0: /* outside the ring */
		rp = r->iommu_base + r->len + (atht_rand() % 4) * r->el_size;
		break;
	case 1: /* unaligned */
		rp = r->iommu_base + 1 + atht_rand() % (r->len - 1);
		break;
	case 2:
		rp = ((u64)atht_rand() << 32) | atht_rand();
		break;
	default: /* a valid element a few ahead of the host */
		rp = r->iommu_base + (atht_rand() % n) * r->el_size;
		break;
	}
	er->rp = cpu_to_le64(rp);
	if (ctrl)
		return mhi_process_ctrl_ev_ring(c, ev, 64);
	return mhi_process_data_event_ring(c, ev, 64);
}

void a1xt_mhi(void)
{
	struct mhi_controller *c;
	struct device *dev = a1xt_device("0000:07:00.0");
	struct mhi_device *md;
	struct mhi_chan *ul, *dl;
	int irqs[3] = { A1X_IRQ0, A1X_IRQ0 + 1, A1X_IRQ0 + 2 };
	int iters = atht_iters(100000) / 4, eio = 0;

	g_regs = kzalloc(A1X_REG_LEN, GFP_KERNEL);
	T_ASSERT(g_regs);
	put_unaligned_le32(0x200, g_regs + BHIOFF);
	put_unaligned_le32(0x300, g_regs + BHIEOFF);
	c = mhi_alloc_controller();
	T_ASSERT(c);
	c->cntrl_dev = dev;
	c->regs = (void __iomem __force *)g_regs;
	c->reg_len = A1X_REG_LEN;
	c->irq = irqs;
	c->nr_irqs = 3;
	c->read_reg = fake_read_reg;
	c->write_reg = fake_write_reg;
	c->runtime_get = fake_runtime_get;
	c->runtime_put = fake_runtime_put;
	c->status_cb = fake_status_cb;
	c->iova_start = 0;
	c->iova_stop = DMA_BIT_MASK(36);

	/* a bad configuration is refused cleanly */
	{
		struct mhi_controller_config bad = a1x_config;
		struct mhi_channel_config bc = a1x_chans[0];

		bc.num = 200; /* >= max_channels */
		bad.ch_cfg = &bc;
		bad.num_channels = 1;
		T_ASSERT(mhi_register_controller(c, &bad) < 0);
		T_EQ(a1xt_irq_count(A1X_IRQ0), 0);
	}
	T_EQ(mhi_register_controller(c, &a1x_config), 0);
	T_EQ(a1xt_irq_count(A1X_IRQ0), 1); /* BHI vector */
	T_EQ(a1xt_irq_count(A1X_IRQ0 + 1), 1); /* control event ring */
	T_EQ(a1xt_irq_count(A1X_IRQ0 + 2), 1); /* data event ring */
	T_EQ(mhi_prepare_for_power_up(c), 0);
	T_ASSERT(c->bhi == (void __iomem __force *)(g_regs + 0x200));

	/* the device is up in mission mode (as after a power up, which also
	 * installs the device-wake functions) */
	c->wake_get = fake_wake_get;
	c->wake_put = fake_wake_put;
	c->wake_toggle = fake_wake_toggle;
	write_lock_irq(&c->pm_lock);
	c->pm_state = MHI_PM_M0;
	c->dev_state = MHI_STATE_M0;
	c->ee = MHI_EE_AMSS;
	write_unlock_irq(&c->pm_lock);

	/* the IPCR pair with a client (not added to the bus: the router's
	 * driver would bind to it) */
	ul = &c->mhi_chan[20];
	dl = &c->mhi_chan[21];
	T_ASSERT(ul->configured && dl->configured);
	md = mhi_alloc_device(c);
	T_ASSERT(!IS_ERR(md));
	md->dev_type = MHI_DEVICE_XFER;
	md->ul_chan = ul;
	md->dl_chan = dl;
	md->ul_chan_id = 20;
	md->dl_chan_id = 21;
	md->name = "IPCR";
	for (int k = 0; k < 2; k++) {
		struct mhi_chan *ch = k ? dl : ul;

		T_EQ(mhi_init_chan_ctxt(c, ch), 0);
		ch->mhi_dev = md;
		ch->xfer_cb = a1x_xfer_cb;
		ch->ch_state = MHI_CH_STATE_ENABLED;
	}
	for (int i = 0; i < A1X_BUFS; i++) {
		g_buf[i] = kzalloc(512, GFP_KERNEL);
		T_ASSERT(g_buf[i]);
	}
	requeue(md, DMA_FROM_DEVICE, 0, 24);
	requeue(md, DMA_TO_DEVICE, 128, 152);

	/* a well-behaved completion first: the 3 oldest receive buffers */
	{
		struct mhi_event *ev = &c->mhi_event[1];
		struct mhi_ring *r = &ev->ring;
		struct mhi_event_ctxt *er = &c->mhi_ctxt->er_ctxt[1];
		struct mhi_ring_element *el = r->rp;
		u64 tre = dl->tre_ring.iommu_base + 2 * dl->tre_ring.el_size;
		int done = g_done;

		el->ptr = cpu_to_le64(tre);
		el->dword[0] = MHI_TRE_EV_DWORD0(MHI_EV_CC_EOT, 100);
		el->dword[1] = MHI_TRE_EV_DWORD1(21, MHI_PKT_TYPE_TX_EVENT);
		er->rp = cpu_to_le64(r->iommu_base +
				     ((u8 *)r->rp - (u8 *)r->base) + r->el_size);
		/* the first 2 are chained by the event: the stack completes
		 * the ones before the named descriptor too only when chained;
		 * MHI_EOT buffers are not -> only the next one completes */
		(void)mhi_process_data_event_ring(c, ev, 64);
		T_EQ(g_bad, 0);
		T_ASSERT(g_done - done <= 3);
		requeue(md, DMA_FROM_DEVICE, 0, 24);
	}

	/* hostile device: data and control event rings */
	for (int i = 0; i < iters; i++) {
		int ret;

		ret = hostile_round(c, &c->mhi_event[1], i % 2 ? dl : ul, false);
		eio += ret == -EIO;
		T_EQ(g_bad, 0);
		ret = hostile_round(c, &c->mhi_event[0], i % 2 ? dl : ul, true);
		eio += ret == -EIO;
		T_EQ(g_bad, 0);
		if (i % 8 == 0) {
			requeue(md, DMA_FROM_DEVICE, 0, 64);
			requeue(md, DMA_TO_DEVICE, 128, 192);
		}
		/* an error state from a hostile event would stop the rounds
		 * early: back to M0 */
		write_lock_irq(&c->pm_lock);
		c->pm_state = MHI_PM_M0;
		c->dev_state = MHI_STATE_M0;
		write_unlock_irq(&c->pm_lock);
	}
	/* the interrupt path itself, on the hostile rings */
	for (int i = 0; i < 1000; i++) {
		(void)hostile_round(c, &c->mhi_event[1], dl, false);
		(void)a1xt_irq_raise(A1X_IRQ0 + 2);
		(void)a1xt_irq_raise(A1X_IRQ0 + 1);
	}
	msleep(50);
	T_EQ(g_bad, 0);
	kprintf("mhi: %d hostile event ring rounds (%d refused pointers), %d "
		"buffers completed, never one the host did not queue\n",
		2 * iters, eio, g_done);

	/* the device crashes: SYS_ERR state change on the control ring ->
	 * the controller driver hears of it.  (The test's channels are not on
	 * the bus, so the stack's device removal does not flush their
	 * outstanding send buffers: the test forgets them.) */
	atomic_set(&c->pending_pkts, 0);
	{
		struct mhi_event *ev = &c->mhi_event[0];
		struct mhi_ring *r = &ev->ring;
		struct mhi_event_ctxt *er = &c->mhi_ctxt->er_ctxt[0];
		struct mhi_ring_element *el = r->rp;

		el->ptr = 0;
		el->dword[0] = cpu_to_le32(FIELD_PREP(GENMASK(31, 24),
						      MHI_STATE_SYS_ERR));
		el->dword[1] = MHI_TRE_EV_DWORD1(0,
						 MHI_PKT_TYPE_STATE_CHANGE_EVENT);
		er->rp = cpu_to_le64(r->iommu_base +
				     ((u8 *)r->rp - (u8 *)r->base) + r->el_size);
		(void)mhi_process_ctrl_ev_ring(c, ev, 64);
		for (int t = 0; t < 20000 && !g_sys_err; t += 10)
			msleep(10);
		T_ASSERT(g_sys_err);
		flush_work(&c->st_worker);
	}
	kprintf("mhi: SYS_ERR from the device -> status callback "
		"(the driver's recovery starts there)\n");

	/* teardown */
	for (int k = 0; k < 2; k++) {
		struct mhi_chan *ch = k ? dl : ul;

		ch->ch_state = MHI_CH_STATE_DISABLED;
		mhi_deinit_chan_ctxt(c, ch);
	}
	put_device(&md->dev);
	T_ASSERT(!ul->mhi_dev && !dl->mhi_dev); /* the release cleared them */
	mhi_unprepare_after_power_down(c);
	mhi_unregister_controller(c);
	T_EQ(a1xt_irq_count(A1X_IRQ0), 0);
	T_EQ(a1xt_irq_count(A1X_IRQ0 + 1), 0);
	mhi_free_controller(c);
	for (int i = 0; i < A1X_BUFS; i++)
		kfree(g_buf[i]);
	kfree(g_regs);
}
