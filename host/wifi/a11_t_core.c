/* Host test of ath11k (host/test-wifi.sh ath1x): PCI table -> hardware
 * parameters -> firmware files; the board-2.bin parser over every real
 * file and over mutated files.  ath11k/core.c is part of this unit for its
 * static tables and parsers.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/ath/ath11k/core.c"
#include "ath1x_test.h"

int wl_init_ath11k_pci_init(void);

/* The ath11k chips behind the PCI IDs (pci.c picks one by the device ID
 * and the SoC version register). */
static const struct {
	u16 device;
	enum ath11k_hw_rev rev;
} a11_pci_chips[] = {
	{ 0x1101, ATH11K_HW_QCA6390_HW20 },
	{ 0x1104, ATH11K_HW_QCN9074_HW10 },
	{ 0x1103, ATH11K_HW_WCN6855_HW20 },
	{ 0x1103, ATH11K_HW_WCN6855_HW21 },
	{ 0x1103, ATH11K_HW_QCA2066_HW21 },
	{ 0x1103, ATH11K_HW_QCA6698AQ_HW21 },
};

static const struct ath11k_hw_params *a11_hw(enum ath11k_hw_rev rev)
{
	for (size_t i = 0; i < ARRAY_SIZE(ath11k_hw_params); i++)
		if (ath11k_hw_params[i].hw_rev == rev)
			return &ath11k_hw_params[i];
	return NULL;
}

const void *a11t_hw_params(int rev)
{
	return a11_hw((enum ath11k_hw_rev)rev);
}

static void need_file(const char *dir, const char *file)
{
	char name[160];
	unsigned long len = 0;
	void *d;

	snprintf(name, sizeof(name), "%s/%s/%s", ATH11K_FW_DIR, dir, file);
	if (!atht_fw_listed(name))
		kprintf("ath11k: %s not in wifi.list\n", name);
	T_ASSERT(atht_fw_listed(name));
	d = atht_fw_read(name, &len);
	if (!d)
		kprintf("ath11k: %s neither bundled nor on the build host\n",
		       name);
	T_ASSERT(d && len > 0);
	atht_fw_free(d);
}

void a11t_tables(void)
{
	const struct wl_pci_driver *drv =
		atht_pci_driver(wl_init_ath11k_pci_init);
	const struct pci_device_id *id;
	int nid = 0, nchips = 0;

	T_ASSERT(drv->id_table);
	for (id = drv->id_table; id->vendor; id++) {
		bool any = false;

		T_EQ(id->vendor, PCI_VENDOR_ID_QCOM);
		nid++;
		for (size_t c = 0; c < ARRAY_SIZE(a11_pci_chips); c++) {
			const struct ath11k_hw_params *hw;

			if (a11_pci_chips[c].device != id->device)
				continue;
			any = true;
			hw = a11_hw(a11_pci_chips[c].rev);
			T_ASSERT(hw && hw->fw.dir);
			need_file(hw->fw.dir, ATH11K_AMSS_FILE);
			need_file(hw->fw.dir, ATH11K_M3_FILE);
			need_file(hw->fw.dir, ATH11K_BOARD_API2_FILE);
			/* regdb.bin is optional (the board-2.bin may carry the
			 * regulatory database); upstream ships it for WCN6855 */
			if (hw->supports_regdb &&
			    (a11_pci_chips[c].rev == ATH11K_HW_WCN6855_HW20 ||
			     a11_pci_chips[c].rev == ATH11K_HW_WCN6855_HW21))
				need_file(hw->fw.dir, ATH11K_REGDB_FILE_NAME);
			nchips++;
		}
		T_ASSERT(any);
	}
	T_EQ(nid, 3);
	T_EQ(nchips, (int)ARRAY_SIZE(a11_pci_chips));
	kprintf("ath11k: %d PCI IDs -> %d chips, firmware listed + present\n",
	       nid, nchips);
}

/* ===========================================================================
 * board-2.bin
 * ======================================================================== */

struct a11_bd_ctx {
	struct ath11k_base *ab;
	int found, checked;
	unsigned int ie;
};

static void a11_bd_check(void *ctx, unsigned int ie, const char *name,
			 const unsigned char *data, unsigned int dlen)
{
	struct a11_bd_ctx *c = ctx;
	struct ath11k_board_data bd = {};
	int ret;

	if (ie != c->ie)
		return;
	c->checked++;
	if (ie == ATH11K_BD_IE_BOARD)
		ret = ath11k_core_fetch_board_data_api_n(c->ab, &bd, name,
							 ATH11K_BD_IE_BOARD,
							 ATH11K_BD_IE_BOARD_NAME,
							 ATH11K_BD_IE_BOARD_DATA);
	else
		ret = ath11k_core_fetch_board_data_api_n(c->ab, &bd, name,
							 ATH11K_BD_IE_REGDB,
							 ATH11K_BD_IE_REGDB_NAME,
							 ATH11K_BD_IE_REGDB_DATA);
	T_EQ(ret, 0);
	/* the first element of that name (the walker's order): equal data */
	if (bd.len == dlen && !memcmp(bd.data, data, dlen))
		c->found++;
	ath11k_core_free_bdf(c->ab, &bd);
}

/* "bus=pci,vendor=17cb,device=1103,...,qmi-chip-id=N,qmi-board-id=M" ->
 * the base's fields, so that the driver's own search builds that name */
static long a1x_field(const char *name, const char *key, int base)
{
	const char *p = strstr(name, key);
	long v = 0;
	int any = 0;

	if (!p)
		return -1;
	for (p += strlen(key);; p++) {
		int dv;

		if (*p >= '0' && *p <= '9')
			dv = *p - '0';
		else if (base == 16 && *p >= 'a' && *p <= 'f')
			dv = *p - 'a' + 10;
		else
			break;
		v = v * base + dv;
		any = 1;
	}
	return any ? v : -1;
}

static int a11_parse_name(struct ath11k_base *ab, const char *name)
{
	long v = a1x_field(name, "vendor=", 16);
	long d = a1x_field(name, ",device=", 16);
	long sv = a1x_field(name, "subsystem-vendor=", 16);
	long sd = a1x_field(name, "subsystem-device=", 16);
	long chip = a1x_field(name, "qmi-chip-id=", 10);
	long board = a1x_field(name, "qmi-board-id=", 10);

	if (strncmp(name, "bus=pci,vendor=", 15) || v < 0 || d < 0 ||
	    sv < 0 || sd < 0 || chip < 0 || board < 0 ||
	    strstr(name, "variant="))
		return 0;
	ab->id.bdf_search = ATH11K_BDF_SEARCH_BUS_AND_BOARD;
	ab->id.vendor = (u32)v;
	ab->id.device = (u32)d;
	ab->id.subsystem_vendor = (u32)sv;
	ab->id.subsystem_device = (u32)sd;
	ab->qmi.target.chip_id = (u32)chip;
	ab->qmi.target.board_id = (u32)board;
	ab->qmi.target.bdf_ext[0] = 0;
	return 1;
}

struct a11_search_ctx {
	struct ath11k_base *ab;
	int tried, ok;
};

static void a11_search(void *ctx, unsigned int ie, const char *name,
		       const unsigned char *data, unsigned int dlen)
{
	struct a11_search_ctx *c = ctx;
	struct ath11k_board_data bd = {};

	if (ie != ATH11K_BD_IE_BOARD || c->tried >= 40 ||
	    !a11_parse_name(c->ab, name))
		return;
	c->tried++;
	if (!ath11k_core_fetch_bdf(c->ab, &bd)) {
		if (bd.len == dlen)
			c->ok++;
		ath11k_core_free_bdf(c->ab, &bd);
	}
}

static struct ath11k_base *a11_base(const struct ath11k_hw_params *hw)
{
	static struct device *dev;
	struct ath11k_base *ab;

	if (!dev)
		dev = a1xt_device("0000:05:00.0");
	ab = ath11k_core_alloc(dev, 0, ATH11K_BUS_PCI);
	T_ASSERT(ab);
	ab->hw_params = *hw;
	ab->hw_rev = hw->hw_rev;
	return ab;
}

void a11t_fw_real(void)
{
	int files = 0, names = 0, regdbs = 0, searched = 0;

	for (size_t c = 0; c < ARRAY_SIZE(a11_pci_chips); c++) {
		const struct ath11k_hw_params *hw = a11_hw(a11_pci_chips[c].rev);
		struct ath11k_base *ab = a11_base(hw);
		struct a11_bd_ctx bc = { .ab = ab, .ie = ATH11K_BD_IE_BOARD };
		struct a11_search_ctx sc = { .ab = ab };
		char name[160];
		unsigned long len = 0;
		unsigned char *d;
		int n;

		snprintf(name, sizeof(name), "%s/%s/%s", ATH11K_FW_DIR,
			 hw->fw.dir, ATH11K_BOARD_API2_FILE);
		d = atht_fw_read(name, &len);
		T_ASSERT(d);
		T_EQ(atht_fw_set_file(name), 0);
		n = a1xt_bd_walk(d, len, ATH11K_BOARD_MAGIC, a11_bd_check, &bc);
		T_ASSERT(n > 0);
		T_EQ(bc.found, bc.checked);
		names += bc.checked;
		bc.ie = ATH11K_BD_IE_REGDB;
		bc.found = bc.checked = 0;
		a1xt_bd_walk(d, len, ATH11K_BOARD_MAGIC, a11_bd_check, &bc);
		T_EQ(bc.found, bc.checked);
		regdbs += bc.checked;
		/* the driver's own search: name built from the ids */
		a1xt_bd_walk(d, len, ATH11K_BOARD_MAGIC, a11_search, &sc);
		T_EQ(sc.ok, sc.tried);
		searched += sc.tried;
		/* an unknown board falls back to the chip-id entry or fails
		 * cleanly, never anything else */
		ab->id.bdf_search = ATH11K_BDF_SEARCH_BUS_AND_BOARD;
		ab->qmi.target.chip_id = 0x7777;
		ab->qmi.target.board_id = 0x7777;
		{
			struct ath11k_board_data bd = {};
			int ret = ath11k_core_fetch_bdf(ab, &bd);

			T_ASSERT(ret == 0 || ret == -ENOENT || ret == -ENODATA);
			if (!ret)
				ath11k_core_free_bdf(ab, &bd);
		}
		atht_fw_set(name, NULL, 0);
		atht_fw_free(d);
		ath11k_core_free(ab);
		files++;
	}
	kprintf("ath11k: %d board-2.bin files, %d board names + %d regdb "
	       "names found with their data, %d driver searches\n",
	       files, names, regdbs, searched);
}

void a11t_fw_fuzz(void)
{
	int iters = atht_iters(20000), ok = 0;
	const struct ath11k_hw_params *hw = a11_hw(ATH11K_HW_WCN6855_HW20);
	struct ath11k_base *ab = a11_base(hw);
	char name[160];
	unsigned long len = 0;
	unsigned char *orig, *d;

	snprintf(name, sizeof(name), "%s/%s/%s", ATH11K_FW_DIR, hw->fw.dir,
		 ATH11K_BOARD_API2_FILE);
	orig = atht_fw_read(name, &len);
	T_ASSERT(orig);
	d = kmalloc(len, GFP_KERNEL);
	T_ASSERT(d);
	/* boards near the file's start and end are the ones searched */
	for (int i = 0; i < iters; i++) {
		struct ath11k_board_data bd = {};
		unsigned long l;

		memcpy(d, orig, len);
		/* the head of the file mostly (the parser walks it from
		 * the start; whole multi-MB files only now and then) */
		l = a1xt_mutate(d, atht_rand() % 256 ?
				min_t(unsigned long, len,
				      1024 + atht_rand() % 65536) : len);
		atht_fw_set(name, d, l);
		/* the file's first board (its data is in the head) half of
		 * the time, else a random one */
		ab->id.bdf_search = ATH11K_BDF_SEARCH_BUS_AND_BOARD;
		ab->id.vendor = 0x17cb;
		ab->id.device = 0x1103;
		ab->id.subsystem_vendor = 0x17cb;
		ab->id.subsystem_device = 0x3374;
		ab->qmi.target.chip_id = atht_rand() % 2 ? 2 : atht_rand() % 4;
		ab->qmi.target.board_id = atht_rand() % 2 ? 262 :
					  atht_rand() % 512;
		if (!ath11k_core_fetch_bdf(ab, &bd)) {
			T_ASSERT(bd.data && bd.len);
			ok++;
			ath11k_core_free_bdf(ab, &bd);
		}
		if (!ath11k_core_fetch_regdb(ab, &bd))
			ath11k_core_free_bdf(ab, &bd);
	}
	atht_fw_set(name, NULL, 0);
	kfree(d);
	atht_fw_free(orig);
	ath11k_core_free(ab);
	kprintf("ath11k: %d mutated board-2.bin files (%d gave board data)\n",
	       iters, ok);
}
