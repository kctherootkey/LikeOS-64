/* Host test of the Broadcom full-MAC driver: pcie.c included whole (see
 * brcmf_test.h) -- its tables, the firmware request of a probe, and a
 * simulated PCIe dongle: the TCM window with the shared area and ring
 * information a real dongle publishes after boot, over which the driver's
 * own code sets up the rings and the index buffer; the device side of the
 * rings works on what the driver set up.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "pcie.c"
#include "proto.h"
#include "brcmf_test.h"

/* ---- tables ---- */
int brcmft_pci_ids(void)
{
	int n = 0;

	while (brcmf_pcie_devid_table[n].vendor)
		n++;
	return n;
}

int brcmft_pci_id(int i, unsigned short *vendor, unsigned short *device,
		  unsigned short *subvendor, unsigned short *subdevice,
		  int *fwvid)
{
	const struct pci_device_id *id;

	if (i < 0 || i >= brcmft_pci_ids())
		return -ENOENT;
	id = &brcmf_pcie_devid_table[i];
	*vendor = id->vendor;
	*device = id->device;
	*subvendor = id->subvendor;
	*subdevice = id->subdevice;
	*fwvid = (int)id->driver_data;
	return 0;
}

int brcmft_fwmaps(void)
{
	return ARRAY_SIZE(brcmf_pcie_fwnames);
}

int brcmft_fwmap(int i, unsigned int *chip, unsigned int *revmask,
		 const char **fw_base)
{
	if (i < 0 || i >= (int)ARRAY_SIZE(brcmf_pcie_fwnames))
		return -ENOENT;
	*chip = brcmf_pcie_fwnames[i].chipid;
	*revmask = brcmf_pcie_fwnames[i].revmask;
	*fw_base = brcmf_pcie_fwnames[i].fw_base;
	return 0;
}

/* ---- the firmware request of a probe ---- */
struct fwprobe {
	struct pci_dev pdev;
	struct brcmf_pciedev_info devinfo;
	struct brcmf_chip ci;
	struct brcmf_mp_device settings;
};

static struct fwprobe *fwprobe_new(unsigned int chip, unsigned int rev,
				   const char *board)
{
	struct fwprobe *p = kzalloc(sizeof(*p), GFP_KERNEL);

	if (!p)
		return NULL;
	device_initialize(&p->pdev.dev);
	dev_set_name(&p->pdev.dev, "0000:03:00.0");
	p->pdev.bus = &p->pdev.wl_bus;
	p->pdev.wl_bus.number = 3;
	p->ci.chip = chip;
	p->ci.chiprev = rev;
	p->settings.board_type = board;
	p->devinfo.pdev = &p->pdev;
	p->devinfo.ci = &p->ci;
	p->devinfo.settings = &p->settings;
	return p;
}

int brcmft_fw_names(unsigned int chip, unsigned int rev, const char *board,
		    char names[4][BRCMFT_NAME_LEN], char *board_out,
		    unsigned int board_len)
{
	struct fwprobe *p = fwprobe_new(chip, rev, board);
	struct brcmf_fw_request *req;

	if (!p)
		return -ENOMEM;
	req = brcmf_pcie_prepare_fw_request(&p->devinfo);
	if (!req) {
		kfree(p);
		return -ENOENT;
	}
	for (int i = 0; i < 4; i++)
		strscpy(names[i], i < (int)req->n_items ? req->items[i].path : "",
			BRCMFT_NAME_LEN);
	strscpy(board_out, req->board_types[0] ? req->board_types[0] : "",
		board_len);
	kfree(req);
	kfree(p);
	return 0;
}

const char *brcmft_board_name(unsigned int chip, unsigned int rev)
{
	struct device dev;
	struct brcmf_mp_device *s;
	const char *b;

	memset(&dev, 0, sizeof(dev));
	device_initialize(&dev);
	s = brcmf_get_module_param(&dev, BRCMF_BUSTYPE_PCIE, chip, rev);
	if (IS_ERR_OR_NULL(s))
		return NULL;
	/* a quirk-table string or the identification's static buffer */
	b = s->board_type;
	brcmf_release_module_param(s);
	return b;
}

struct fwload {
	struct completion done;
	int err;
	int code, nvram, clm;
	unsigned int nvram_len;
};
static struct fwload *g_fwload;

static void fwload_cb(struct device *dev, int err, struct brcmf_fw_request *req)
{
	struct fwload *l = g_fwload;

	(void)dev;
	l->err = err;
	if (req) {
		l->code = req->items[BRCMF_PCIE_FW_CODE].binary != NULL;
		l->nvram = req->items[BRCMF_PCIE_FW_NVRAM].nv_data.data != NULL;
		l->nvram_len = req->items[BRCMF_PCIE_FW_NVRAM].nv_data.len;
		l->clm = req->items[BRCMF_PCIE_FW_CLM].binary != NULL;
		for (u32 i = 0; i < req->n_items; i++) {
			if (req->items[i].type == BRCMF_FW_TYPE_BINARY)
				release_firmware(req->items[i].binary);
			else
				brcmf_fw_nvram_free(req->items[i].nv_data.data);
		}
		kfree(req);
	}
	complete(&l->done);
}

int brcmft_fw_load(unsigned int chip, unsigned int rev, const char *board,
		   int *have_code, int *have_nvram, int *have_clm,
		   unsigned int *nvram_len)
{
	struct fwprobe *p = fwprobe_new(chip, rev, board);
	struct brcmf_fw_request *req;
	struct fwload l;
	int err;

	if (!p)
		return -ENOMEM;
	req = brcmf_pcie_prepare_fw_request(&p->devinfo);
	if (!req) {
		kfree(p);
		return -ENOENT;
	}
	memset(&l, 0, sizeof(l));
	init_completion(&l.done);
	g_fwload = &l;
	err = brcmf_fw_get_firmwares(&p->pdev.dev, req, fwload_cb);
	if (err) {
		kfree(req);
		kfree(p);
		return err;
	}
	if (!wait_for_completion_timeout(&l.done, 10000)) {
		kfree(p);
		return -ETIME;
	}
	g_fwload = NULL;
	*have_code = l.code;
	*have_nvram = l.nvram;
	*have_clm = l.clm;
	*nvram_len = l.nvram_len;
	kfree(p);
	return l.err;
}

/* ===========================================================================
 * The simulated dongle's PCIe side
 * ======================================================================== */
#define T_TCM_SIZE 0x10000u
#define T_SHARED 0x1000u
#define T_MB_DATA 0x1800u
#define T_RINGINFO 0x2000u
#define T_RINGMEM 0x3000u
#define T_IDX 0x4000u /* TCM index mode: 4 areas of 0x200 */
#define T_CONSOLE 0x6000u

struct brcmft_dev {
	struct pci_dev pdev;
	struct brcmf_bus_ops ops; /* the bus's, with a stop hook */
	struct brcmf_pciedev_info *devinfo;
	struct brcmf_pciedev *pcie_bus_dev;
	struct brcmf_bus *bus;
	struct brcmf_chip ci;
	u8 *tcm;
	u8 *regs;
	/* the device's own positions */
	u16 h2d_r[BRCMF_NROF_H2D_COMMON_MSGRINGS];
	u16 d2h_w[BRCMF_NROF_COMMON_MSGRINGS];
	u16 *flow_r;
	bool alloced, attached;
};

/* The driver stops the bus before it takes its protocol apart: the dongle
 * thread (the "interrupts") ends here. */
static void t_bus_stop(struct device *dev)
{
	brcmft_dongle_stop();
	brcmf_pcie_down(dev);
}

static void tcm32(struct brcmft_dev *d, u32 off, u32 v)
{
	put_unaligned_le32(v, d->tcm + off);
}

static void tcm16(struct brcmft_dev *d, u32 off, u16 v)
{
	put_unaligned_le16(v, d->tcm + off);
}

void brcmft_tcm_write32(struct brcmft_dev *d, unsigned int off,
			unsigned int v)
{
	if (off + 4 <= T_TCM_SIZE)
		tcm32(d, off, v);
}

struct device *brcmft_dev_device(struct brcmft_dev *d)
{
	return &d->pdev.dev;
}

int brcmft_max_flowrings(struct brcmft_dev *d)
{
	return d->devinfo->shared.max_flowrings;
}

static void dev_teardown(struct brcmft_dev *d)
{
	if (d->devinfo) {
		brcmf_pcie_release_scratchbuffers(d->devinfo);
		brcmf_pcie_release_ringbuffers(d->devinfo);
		kfree(d->devinfo);
	}
	if (d->bus) {
		kfree(d->bus->msgbuf->flowrings);
		kfree(d->bus->msgbuf);
		kfree(d->bus);
	}
	kfree(d->pcie_bus_dev);
	kfree(d->flow_r);
	kfree(d->tcm);
	kfree(d->regs);
	kfree(d);
}

struct brcmft_dev *brcmft_dev_new(const struct brcmft_bus_cfg *cfg)
{
	struct brcmft_dev *d = kzalloc(sizeof(*d), GFP_KERNEL);
	struct brcmf_pciedev_info *devinfo;
	struct brcmf_commonring **flowrings;
	u32 flags, nsub, ncompl;
	int err;

	if (!d)
		return NULL;
	d->tcm = kzalloc(T_TCM_SIZE, GFP_KERNEL);
	d->regs = kzalloc(BRCMF_PCIE_REG_MAP_SIZE, GFP_KERNEL);
	devinfo = d->devinfo = kzalloc(sizeof(*devinfo), GFP_KERNEL);
	d->pcie_bus_dev = kzalloc(sizeof(*d->pcie_bus_dev), GFP_KERNEL);
	d->bus = kzalloc(sizeof(*d->bus), GFP_KERNEL);
	if (!d->tcm || !d->regs || !devinfo || !d->pcie_bus_dev || !d->bus) {
		dev_teardown(d);
		return NULL;
	}
	d->bus->msgbuf = kzalloc(sizeof(*d->bus->msgbuf), GFP_KERNEL);
	if (!d->bus->msgbuf) {
		dev_teardown(d);
		return NULL;
	}

	/* the PCI function */
	device_initialize(&d->pdev.dev);
	dev_set_name(&d->pdev.dev, "0000:03:00.0");
	d->pdev.bus = &d->pdev.wl_bus;
	d->pdev.wl_bus.number = 3;
	d->pdev.vendor = BRCM_PCIE_VENDOR_ID_BROADCOM;
	d->pdev.device = BRCM_PCIE_4356_DEVICE_ID;
	(void)dma_set_mask_and_coherent(&d->pdev.dev, DMA_BIT_MASK(64));
	d->ci.chip = cfg->chip;
	d->ci.chiprev = cfg->chiprev;
	d->ci.ramsize = 0x100000;

	/* the bus as brcmf_pcie_probe() leaves it */
	devinfo->pdev = &d->pdev;
	devinfo->ci = &d->ci;
	devinfo->reginfo = &brcmf_reginfo_default;
	devinfo->regs = (void __iomem *)d->regs;
	devinfo->tcm = (void __iomem *)d->tcm;
	devinfo->tcm_size = T_TCM_SIZE;
	d->pcie_bus_dev->devinfo = devinfo;
	d->pcie_bus_dev->bus = d->bus;
	d->bus->dev = &d->pdev.dev;
	d->bus->bus_priv.pcie = d->pcie_bus_dev;
	d->ops = brcmf_pcie_bus_ops;
	d->ops.stop = t_bus_stop;
	d->bus->ops = &d->ops;
	d->bus->proto_type = BRCMF_PROTO_MSGBUF;
	d->bus->chip = cfg->chip;
	d->bus->chiprev = cfg->chiprev;
	d->bus->fwvid = BRCMF_FWVENDOR_WCC;
	mutex_init(&d->bus->bus_reset_lock);
	dev_set_drvdata(&d->pdev.dev, d->bus);
	devinfo->settings = brcmf_get_module_param(&d->pdev.dev,
						   BRCMF_BUSTYPE_PCIE,
						   cfg->chip, cfg->chiprev);
	if (IS_ERR_OR_NULL(devinfo->settings)) {
		devinfo->settings = NULL;
		dev_teardown(d);
		return NULL;
	}

	/* what the dongle publishes once its firmware runs */
	flags = cfg->version;
	if (cfg->dma_idx)
		flags |= BRCMF_PCIE_SHARED_DMA_INDEX |
			 BRCMF_PCIE_SHARED_DMA_2B_IDX;
	tcm32(d, T_SHARED, flags);
	tcm32(d, T_SHARED + BRCMF_SHARED_CONSOLE_ADDR_OFFSET,
	      cfg->hostile == 2 ? T_CONSOLE : 0);
	tcm16(d, T_SHARED + BRCMF_SHARED_MAX_RXBUFPOST_OFFSET,
	      cfg->max_rxbufpost);
	tcm32(d, T_SHARED + BRCMF_SHARED_RX_DATAOFFSET_OFFSET,
	      cfg->rx_dataoffset);
	tcm32(d, T_SHARED + BRCMF_SHARED_HTOD_MB_DATA_ADDR_OFFSET, T_MB_DATA);
	tcm32(d, T_SHARED + BRCMF_SHARED_DTOH_MB_DATA_ADDR_OFFSET,
	      T_MB_DATA + 4);
	tcm32(d, T_SHARED + BRCMF_SHARED_RING_INFO_ADDR_OFFSET,
	      cfg->hostile == 1 ? T_TCM_SIZE - 8 : T_RINGINFO);
	if (cfg->hostile == 2) {
		/* a console buffer of 64 bytes, write index far outside */
		tcm32(d, T_CONSOLE + BRCMF_CONSOLE_BUFADDR_OFFSET,
		      T_CONSOLE + 0x100);
		tcm32(d, T_CONSOLE + BRCMF_CONSOLE_BUFSIZE_OFFSET, 64);
		tcm32(d, T_CONSOLE + BRCMF_CONSOLE_WRITEIDX_OFFSET, 0x7fffffff);
	}
	nsub = BRCMF_NROF_H2D_COMMON_MSGRINGS + cfg->max_flowrings;
	ncompl = cfg->hostile == 3 ? 1 : BRCMF_NROF_D2H_COMMON_MSGRINGS;
	tcm32(d, T_RINGINFO + offsetof(struct brcmf_pcie_dhi_ringinfo, ringmem),
	      T_RINGMEM);
	tcm32(d, T_RINGINFO +
		 offsetof(struct brcmf_pcie_dhi_ringinfo, h2d_w_idx_ptr),
	      T_IDX);
	tcm32(d, T_RINGINFO +
		 offsetof(struct brcmf_pcie_dhi_ringinfo, h2d_r_idx_ptr),
	      T_IDX + 0x200);
	tcm32(d, T_RINGINFO +
		 offsetof(struct brcmf_pcie_dhi_ringinfo, d2h_w_idx_ptr),
	      T_IDX + 0x400);
	tcm32(d, T_RINGINFO +
		 offsetof(struct brcmf_pcie_dhi_ringinfo, d2h_r_idx_ptr),
	      T_IDX + 0x600);
	if (cfg->version >= 6) {
		tcm16(d, T_RINGINFO + offsetof(struct brcmf_pcie_dhi_ringinfo,
					       max_flowrings),
		      cfg->max_flowrings);
		tcm16(d, T_RINGINFO + offsetof(struct brcmf_pcie_dhi_ringinfo,
					       max_submissionrings),
		      nsub);
		tcm16(d, T_RINGINFO + offsetof(struct brcmf_pcie_dhi_ringinfo,
					       max_completionrings),
		      ncompl);
	} else {
		tcm16(d, T_RINGINFO + offsetof(struct brcmf_pcie_dhi_ringinfo,
					       max_flowrings),
		      nsub);
	}

	/* the driver's part of brcmf_pcie_setup() after the download */
	devinfo->state = BRCMFMAC_PCIE_STATE_UP;
	err = brcmf_pcie_init_share_ram_info(devinfo, T_SHARED);
	if (!err)
		err = brcmf_pcie_init_ringbuffers(devinfo);
	if (!err)
		err = brcmf_pcie_init_scratchbuffers(devinfo);
	if (err) {
		dev_teardown(d);
		return NULL;
	}
	for (int i = 0; i < BRCMF_NROF_COMMON_MSGRINGS; i++)
		d->bus->msgbuf->commonrings[i] =
			&devinfo->shared.commonrings[i]->commonring;
	flowrings = kcalloc(devinfo->shared.max_flowrings, sizeof(*flowrings),
			    GFP_KERNEL);
	d->flow_r = kcalloc(devinfo->shared.max_flowrings + 1, sizeof(u16),
			    GFP_KERNEL);
	if (!flowrings || !d->flow_r) {
		kfree(flowrings);
		dev_teardown(d);
		return NULL;
	}
	for (int i = 0; i < devinfo->shared.max_flowrings; i++)
		flowrings[i] = &devinfo->shared.flowrings[i].commonring;
	d->bus->msgbuf->flowrings = flowrings;
	d->bus->msgbuf->rx_dataoffset = devinfo->shared.rx_dataoffset;
	d->bus->msgbuf->max_rxbufpost = devinfo->shared.max_rxbufpost;
	d->bus->msgbuf->max_flowrings = devinfo->shared.max_flowrings;
	init_waitqueue_head(&devinfo->mbdata_resp_wait);
	return d;
}

int brcmft_dev_attach(struct brcmft_dev *d)
{
	int err = brcmf_alloc(&d->pdev.dev, d->devinfo->settings);

	if (err)
		return err;
	d->alloced = true;
	err = brcmf_attach(&d->pdev.dev);
	if (!err)
		d->attached = true;
	return err;
}

void brcmft_dev_free(struct brcmft_dev *d)
{
	if (d->alloced) {
		brcmf_detach(&d->pdev.dev);
		brcmf_free(&d->pdev.dev);
	}
	if (d->devinfo && d->devinfo->settings)
		brcmf_release_module_param(d->devinfo->settings);
	dev_teardown(d);
}

/* ---- the rings, device side ---- */
static struct brcmf_pcie_ringbuf *ring_of(struct brcmft_dev *d, int ring,
					  u16 **devpos)
{
	struct brcmf_pciedev_info *devinfo = d->devinfo;

	if (ring >= BRCMFT_FLOWRING(0)) {
		int k = ring - BRCMFT_FLOWRING(0);

		if (k >= devinfo->shared.max_flowrings)
			return NULL;
		*devpos = &d->flow_r[k];
		return &devinfo->shared.flowrings[k];
	}
	if (ring < 0 || ring >= BRCMF_NROF_COMMON_MSGRINGS)
		return NULL;
	*devpos = ring < BRCMF_NROF_H2D_COMMON_MSGRINGS ? &d->h2d_r[ring] :
							  &d->d2h_w[ring];
	return devinfo->shared.commonrings[ring];
}

int brcmft_h2d_peek(struct brcmft_dev *d, int ring, void **item,
		    unsigned int *item_len)
{
	struct brcmf_pciedev_info *devinfo = d->devinfo;
	u16 *pos;
	struct brcmf_pcie_ringbuf *r = ring_of(d, ring, &pos);
	struct brcmf_commonring *cr;
	u16 w;

	if (!r)
		return 0;
	cr = &r->commonring;
	if (!cr->depth || !cr->buf_addr)
		return 0;
	w = devinfo->read_ptr(devinfo, r->w_idx_addr);
	if (w >= cr->depth || w == *pos)
		return 0;
	*item = (u8 *)cr->buf_addr + (u32)*pos * cr->item_len;
	*item_len = cr->item_len;
	return 1;
}

void brcmft_h2d_done(struct brcmft_dev *d, int ring)
{
	struct brcmf_pciedev_info *devinfo = d->devinfo;
	u16 *pos;
	struct brcmf_pcie_ringbuf *r = ring_of(d, ring, &pos);

	if (!r || !r->commonring.depth)
		return;
	*pos = (*pos + 1) % r->commonring.depth;
	devinfo->write_ptr(devinfo, r->r_idx_addr, *pos);
}

void brcmft_flowring_reset(struct brcmft_dev *d, int k)
{
	if (k >= 0 && k < d->devinfo->shared.max_flowrings)
		d->flow_r[k] = 0;
}

int brcmft_d2h_put(struct brcmft_dev *d, int ring, const void *item,
		   unsigned int len)
{
	struct brcmf_pciedev_info *devinfo = d->devinfo;
	u16 *pos;
	struct brcmf_pcie_ringbuf *r;
	struct brcmf_commonring *cr;
	u16 rd;
	u8 *slot;

	if (ring < BRCMF_NROF_H2D_COMMON_MSGRINGS)
		return -EINVAL;
	r = ring_of(d, ring, &pos);
	if (!r)
		return -EINVAL;
	cr = &r->commonring;
	rd = devinfo->read_ptr(devinfo, r->r_idx_addr);
	if ((u16)((*pos + 1) % cr->depth) == rd)
		return -EBUSY;
	/* the message starts rx_dataoffset into its item (the driver reads
	 * it there); the ring has slack behind it for that */
	slot = (u8 *)cr->buf_addr + (u32)*pos * cr->item_len;
	memset(slot, 0, cr->item_len);
	memcpy(slot + devinfo->shared.rx_dataoffset, item,
	       min_t(unsigned int, len, BRCMF_PCIE_D2H_SLACK));
	*pos = (*pos + 1) % cr->depth;
	devinfo->write_ptr(devinfo, r->w_idx_addr, *pos);
	return 0;
}

void brcmft_d2h_set_widx(struct brcmft_dev *d, int ring, unsigned short w)
{
	u16 *pos;
	struct brcmf_pcie_ringbuf *r = ring_of(d, ring, &pos);

	if (r)
		d->devinfo->write_ptr(d->devinfo, r->w_idx_addr, w);
}

void brcmft_d2h_restore_widx(struct brcmft_dev *d, int ring)
{
	u16 *pos;
	struct brcmf_pcie_ringbuf *r = ring_of(d, ring, &pos);

	if (r)
		d->devinfo->write_ptr(d->devinfo, r->w_idx_addr, *pos);
}

void brcmft_h2d_set_ridx(struct brcmft_dev *d, int ring, unsigned short v)
{
	u16 *pos;
	struct brcmf_pcie_ringbuf *r = ring_of(d, ring, &pos);

	if (r)
		d->devinfo->write_ptr(d->devinfo, r->r_idx_addr, v);
}

void brcmft_h2d_restore_ridx(struct brcmft_dev *d, int ring)
{
	u16 *pos;
	struct brcmf_pcie_ringbuf *r = ring_of(d, ring, &pos);

	if (r)
		d->devinfo->write_ptr(d->devinfo, r->r_idx_addr, *pos);
}

void brcmft_irq(struct brcmft_dev *d)
{
	if (d->bus->drvr && d->bus->drvr->proto && d->bus->drvr->proto->pd)
		brcmf_proto_msgbuf_rx_trigger(&d->pdev.dev);
}
