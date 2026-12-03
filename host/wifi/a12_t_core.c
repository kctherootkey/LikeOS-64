/* Host test of ath12k (host/test-wifi.sh ath1x): the board-2.bin parser
 * over every real file and mutated files, the firmware-2.bin element
 * parser (QCN9274, QCC2072: amss + m3 + aux images in one file) over the
 * real files and mutated ones.  ath12k/core.c is part of this unit for its
 * static parsers.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/ath/ath12k/core.c"
#include "ath1x_test.h"

static const enum ath12k_hw_rev a12_chips[] = {
	ATH12K_HW_WCN7850_HW20, ATH12K_HW_QCN9274_HW20, ATH12K_HW_QCC2072_HW10,
};

static struct ath12k_base *a12_base(enum ath12k_hw_rev rev)
{
	static struct device *dev;
	struct ath12k_base *ab;

	if (!dev)
		dev = a1xt_device("0000:06:00.0");
	ab = ath12k_core_alloc(dev, 0, ATH12K_BUS_PCI);
	T_ASSERT(ab);
	ab->hw_params = a12t_hw_params(rev);
	T_ASSERT(ab->hw_params);
	ab->hw_rev = rev;
	return ab;
}

struct a12_bd_ctx {
	struct ath12k_base *ab;
	unsigned int ie;
	int found, checked;
};

static void a12_bd_check(void *ctx, unsigned int ie, const char *name,
			 const unsigned char *data, unsigned int dlen)
{
	struct a12_bd_ctx *c = ctx;
	struct ath12k_board_data bd = {};
	int ret;

	if (ie != c->ie)
		return;
	c->checked++;
	if (ie == ATH12K_BD_IE_BOARD)
		ret = ath12k_core_fetch_board_data_api_n(c->ab, &bd, name,
							 ATH12K_BD_IE_BOARD,
							 ATH12K_BD_IE_BOARD_NAME,
							 ATH12K_BD_IE_BOARD_DATA);
	else
		ret = ath12k_core_fetch_board_data_api_n(c->ab, &bd, name,
							 ATH12K_BD_IE_REGDB,
							 ATH12K_BD_IE_REGDB_NAME,
							 ATH12K_BD_IE_REGDB_DATA);
	T_EQ(ret, 0);
	if (bd.len == dlen && !memcmp(bd.data, data, dlen))
		c->found++;
	ath12k_core_free_bdf(c->ab, &bd);
}

void a12t_fw_real(void)
{
	int files = 0, names = 0, regdbs = 0, fw2 = 0;

	for (size_t c = 0; c < ARRAY_SIZE(a12_chips); c++) {
		struct ath12k_base *ab = a12_base(a12_chips[c]);
		struct a12_bd_ctx bc = { .ab = ab, .ie = ATH12K_BD_IE_BOARD };
		char name[160];
		unsigned long len = 0;
		unsigned char *d;

		snprintf(name, sizeof(name), "ath12k/%s/%s",
			 ab->hw_params->fw.dir, ATH12K_BOARD_API2_FILE);
		d = atht_fw_read(name, &len);
		T_ASSERT(d);
		T_EQ(atht_fw_set_file(name), 0);
		T_ASSERT(a1xt_bd_walk(d, len, ATH12K_BOARD_MAGIC, a12_bd_check,
				      &bc) > 0);
		T_EQ(bc.found, bc.checked);
		names += bc.checked;
		bc.ie = ATH12K_BD_IE_REGDB;
		bc.found = bc.checked = 0;
		a1xt_bd_walk(d, len, ATH12K_BOARD_MAGIC, a12_bd_check, &bc);
		T_EQ(bc.found, bc.checked);
		regdbs += bc.checked;
		/* an unknown board: the fallback or a clean failure */
		ab->id.bdf_search = ATH12K_BDF_SEARCH_BUS_AND_BOARD;
		ab->qmi.target.chip_id = 0x7777;
		ab->qmi.target.board_id = 0x7777;
		{
			struct ath12k_board_data bd = {};
			int ret = ath12k_core_fetch_bdf(ab, &bd);

			T_ASSERT(ret == 0 || ret == -ENOENT || ret == -ENODATA);
			if (!ret)
				ath12k_core_free_bdf(ab, &bd);
		}
		atht_fw_set(name, NULL, 0);
		atht_fw_free(d);
		files++;

		/* firmware-2.bin where the chip ships one */
		snprintf(name, sizeof(name), "ath12k/%s/%s",
			 ab->hw_params->fw.dir, ATH12K_FW_API2_FILE);
		if (!atht_fw_set_file(name)) {
			ath12k_fw_map(ab);
			T_EQ(ab->fw.api_version, 2);
			T_ASSERT(ab->fw.amss_data && ab->fw.amss_len > 65536);
			T_ASSERT(ab->fw.m3_data && ab->fw.m3_len > 4096);
			if (ab->hw_params->fw.download_aux_ucode)
				T_ASSERT(ab->fw.aux_uc_data && ab->fw.aux_uc_len);
			ath12k_fw_unmap(ab);
			atht_fw_set(name, NULL, 0);
			fw2++;
		}
		ath12k_core_free(ab);
	}
	T_EQ(fw2, 2);
	kprintf("ath12k: %d board-2.bin files, %d board names + %d regdb names "
	       "found with their data; %d firmware-2.bin files with amss + m3\n",
	       files, names, regdbs, fw2);
}

void a12t_fw_fuzz(void)
{
	int iters = atht_iters(20000), ok = 0, fw_ok = 0;
	struct ath12k_base *ab = a12_base(ATH12K_HW_WCN7850_HW20);
	char name[160], fw2[160];
	unsigned long len = 0, flen = 0;
	unsigned char *orig, *forig, *d;

	snprintf(name, sizeof(name), "ath12k/%s/%s", ab->hw_params->fw.dir,
		 ATH12K_BOARD_API2_FILE);
	/* a firmware-2.bin of another chip: the parser does not care */
	snprintf(fw2, sizeof(fw2), "ath12k/QCC2072/hw1.0/%s",
		 ATH12K_FW_API2_FILE);
	orig = atht_fw_read(name, &len);
	forig = atht_fw_read(fw2, &flen);
	T_ASSERT(orig && forig);
	d = kmalloc(max(len, flen), GFP_KERNEL);
	T_ASSERT(d);
	for (int i = 0; i < iters; i++) {
		struct ath12k_board_data bd = {};
		unsigned long l;

		memcpy(d, orig, len);
		/* the head of the file mostly (the parser walks it from
		 * the start; whole multi-MB files only now and then) */
		l = a1xt_mutate(d, atht_rand() % 256 ?
				min_t(unsigned long, len,
				      1024 + atht_rand() % 65536) : len);
		atht_fw_set(name, d, l);
		ab->id.bdf_search = ATH12K_BDF_SEARCH_BUS_AND_BOARD;
		ab->id.vendor = 0x17cb;
		ab->id.device = 0x1107;
		ab->id.subsystem_vendor = 0x17cb;
		ab->id.subsystem_device = 0x3378;
		ab->qmi.target.chip_id = atht_rand() % 2 ? 2 : atht_rand() % 4;
		ab->qmi.target.board_id = atht_rand() % 2 ? 260 :
					  atht_rand() % 512;
		if (!ath12k_core_fetch_bdf(ab, &bd)) {
			T_ASSERT(bd.data && bd.len);
			ok++;
			ath12k_core_free_bdf(ab, &bd);
		}
		if (!ath12k_core_fetch_regdb(ab, &bd))
			ath12k_core_free_bdf(ab, &bd);

		/* firmware-2.bin: the header part (the elements' heads) */
		l = min_t(unsigned long, flen, 4096);
		memcpy(d, forig, l);
		l = a1xt_mutate(d, l);
		atht_fw_set("ath12k/WCN7850/hw2.0/firmware-2.bin", d, l);
		ath12k_fw_map(ab);
		if (ab->fw.api_version == 2) {
			fw_ok++;
			if (ab->fw.amss_data)
				T_ASSERT(ab->fw.amss_data + ab->fw.amss_len <=
					 ab->fw.fw->data + ab->fw.fw->size);
			if (ab->fw.m3_data)
				T_ASSERT(ab->fw.m3_data + ab->fw.m3_len <=
					 ab->fw.fw->data + ab->fw.fw->size);
		}
		ath12k_fw_unmap(ab);
	}
	atht_fw_set(name, NULL, 0);
	atht_fw_set("ath12k/WCN7850/hw2.0/firmware-2.bin", NULL, 0);
	kfree(d);
	atht_fw_free(orig);
	atht_fw_free(forig);
	ath12k_core_free(ab);
	kprintf("ath12k: %d mutated board-2.bin files (%d gave board data), "
	       "%d mutated firmware-2.bin heads (%d parsed)\n", iters, ok,
	       iters, fw_ok);
}
