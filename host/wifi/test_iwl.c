/* Host tests of the Intel wireless driver (host/test-wifi.sh iwl): the PCI
 * device table and configuration lookup for the three test machines, the
 * firmware names and API ranges, the firmware loader over every real
 * iwlwifi image the build host has (IWL_FW_DIR: the script decompresses
 * them), the PNVM parser over the real PNVM files, a fuzzer over the TLV
 * parser and the PNVM parser, the NVM and MCC parsers with synthetic data,
 * and res/firmware/wifi.list against the driver's naming rules.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define KBUILD_MODNAME "iwlwifi"
#include <wl/compat.h>
#include <wl/efi.h>
#include "iwl-drv.h"
#include "iwl-trans.h"
#include "iwl-config.h"
#include "iwl-csr.h"
#include "fw/file.h"
#include "fw/dbg.h"
#include "iwl_test.h"

/* host/wifi/iwl_host.c */
unsigned char *iwlh_read_file(const char *path, size_t *len);
void iwlh_free(void *p);
int iwlh_list_dir(const char *dir, const char *prefix, char ***out);
void iwlh_free_names(char **names, int n);
const char *iwlh_getenv(const char *name);
/* host/wifi/iwl_t_nvm.c */
void iwlt_nvm_8000(struct iwl_trans *trans);
void iwlt_nvm_mcc(struct iwl_trans *trans);

static struct device g_dev;
static const char *g_fw_dir;
static int g_argc;
static char **g_argv;

static bool want(const char *name)
{
	if (g_argc < 2)
		return true;
	for (int i = 1; i < g_argc; i++)
		if (!kstrcmp(g_argv[i], name))
			return true;
	return false;
}

static u32 rng = 0x9e3779b9;
static u32 rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return rng;
}

/* ---- UEFI variables (compat wl_efi.c over kernel/hal/efi.c): no
 * runtime services on the host ---- */
int wl_efi_rt_supported(unsigned int mask)
{
	(void)mask;
	return 0;
}
const struct wl_efi_services wl_efi = { .get_variable = NULL };

/* ---- the device the firmware callback hands back ---- */
void device_release_driver(struct device *dev)
{
	T_ASSERT(dev == &g_dev);
	iwlt_release_snapshot();
}
int device_reprobe(struct device *dev)
{
	(void)dev;
	return 0;
}

/* A transport as the probe leaves it: configurations and HW revision. */
static struct iwl_trans *mk_trans(const struct iwl_mac_cfg *mac,
				  const struct iwl_rf_cfg *cfg, u32 hw_rev,
				  u32 rf_id)
{
	struct iwl_trans *t = kzalloc(sizeof(*t), GFP_KERNEL);
	struct iwl_trans_info info = { .hw_rev = hw_rev, .hw_rf_id = rf_id };

	T_ASSERT(t);
	t->mac_cfg = mac;
	t->cfg = cfg;
	t->dev = &g_dev;
	/* as the probe does (iwl_trans_pcie_alloc) */
	if (mac->device_family >= IWL_DEVICE_FAMILY_8000)
		info.hw_rev_step = hw_rev & 0xF;
	else
		info.hw_rev_step = (hw_rev & 0xC) >> 2;
	iwl_trans_set_info(t, &info);
	iwl_dbg_tlv_init(t);
	return t;
}

static void free_trans(struct iwl_trans *t)
{
	iwl_dbg_tlv_free(t);
	kfree(t);
}

static void fw_file_name(char *out, size_t n, const char *pre, int api)
{
	if (api >= API_IS_CORE_START)
		ksnprintf(out, n, "%s-c%d.ucode", pre, api - API_IS_CORE_START);
	else
		ksnprintf(out, n, "%s-%d.ucode", pre, api);
}

/* ---- the three test machines ---- */
struct testbed {
	const char *what;
	u16 device, subdevice;
	u32 hw_rev, rf_id;
	const char *name, *fw_pre, *ucode;
	unsigned int api_min, api_max;
};

static const struct testbed beds[] = {
	{ "ThinkPad P50", 0x24F3, 0x0130, 0x204, 0,
	  "Intel(R) Dual Band Wireless-AC 8260", "iwlwifi-8000C",
	  "iwlwifi-8000C-36.ucode", 22, 36 },
	{ "HP ProBook 650 G8", 0xA0F0, 0x0074, 0x351, 0x10a100,
	  "Intel(R) Wi-Fi 6 AX201 160MHz", "iwlwifi-QuZ-a0-hr-b0",
	  "iwlwifi-QuZ-a0-hr-b0-77.ucode", 77, 77 },
	{ "Dell Pro 16 Plus", 0x7740, 0x4090, 0x461, 0x2010d000,
	  "Intel(R) Wi-Fi 6E AX211 160MHz", "iwlwifi-bz-b0-gf-a0",
	  "iwlwifi-bz-b0-gf-a0-100.ucode", 100, 100 },
};

static bool in_wifi_list(const char *file)
{
	static unsigned char *list;
	static size_t len;
	size_t fl = kstrlen(file);

	if (!list)
		list = iwlh_read_file("res/firmware/wifi.list", &len);
	T_ASSERT(list);
	for (size_t i = 0; i + fl <= len; i++)
		if ((i == 0 || list[i - 1] == '\n') &&
		    !kmemcmp(list + i, file, fl) &&
		    (i + fl == len || list[i + fl] == '\n'))
			return true;
	return false;
}

static void t_testbeds(void)
{
	for (size_t b = 0; b < ARRAY_SIZE(beds); b++) {
		const struct testbed *tb = &beds[b];
		const struct iwl_mac_cfg *mac;
		const struct iwl_dev_info *di;
		struct iwl_trans *t;
		char pre[64], file[96];
		unsigned int lo, hi;

		mac = iwlt_pci_mac_cfg(tb->device, tb->subdevice);
		T_ASSERT(mac);
		di = iwlt_dev_info(mac, tb->device, tb->subdevice, tb->rf_id);
		T_ASSERT(di && di->cfg && di->name);
		kprintf("  %s: %04x/%04x -> %s\n", tb->what, tb->device,
			tb->subdevice, di->name);
		T_ASSERT(!kstrcmp(di->name, tb->name));
		t = mk_trans(mac, di->cfg, tb->hw_rev, tb->rf_id);
		iwlt_fwname(t, pre, sizeof(pre), &lo, &hi);
		T_ASSERT(!kstrcmp(pre, tb->fw_pre));
		T_EQ(lo, tb->api_min);
		T_EQ(hi, tb->api_max);
		fw_file_name(file, sizeof(file), pre, (int)hi);
		T_ASSERT(!kstrcmp(file, tb->ucode));
		T_ASSERT(in_wifi_list(file));
		/* every one of them is driven by the mvm op mode */
		T_ASSERT(!iwl_drv_is_wifi7_supported(t));
		free_trans(t);
	}
	/* the AX211 needs its PNVM, the list carries it */
	T_ASSERT(in_wifi_list("iwlwifi-bz-b0-gf-a0.pnvm"));
	/* every 8260 variant of the table is the same device */
	for (int i = 0, n = 0; i < iwlt_pci_ids(); i++) {
		unsigned short d, s;
		const struct iwl_mac_cfg *mac;
		const struct iwl_dev_info *di;

		iwlt_pci_id(i, &d, &s, &mac);
		if (d != 0x24F3)
			continue;
		di = iwlt_dev_info(mac, d, s, 0);
		T_ASSERT(di && di->cfg && di->cfg->fw_name_pre);
		T_ASSERT(!kstrcmp(di->cfg->fw_name_pre, "iwlwifi-8000C"));
		if (++n == 1)
			kprintf("  8086:24f3: every table subsystem -> %s\n",
				di->name);
	}
	/* an unknown device: no configuration (the probe fails cleanly) */
	T_ASSERT(!iwlt_pci_mac_cfg(0x1234, 0x0000));
}

/* ---- the tables: every entry usable, legacy firmware in the list ---- */
static void t_tables(void)
{
	int ids = iwlt_pci_ids(), infos = iwlt_dev_infos(), legacy = 0;

	kprintf("  %d PCI IDs, %d device descriptions\n", ids, infos);
	T_ASSERT(ids > 300 && infos > 100);
	for (int i = 0; i < ids; i++) {
		unsigned short d, s;
		const struct iwl_mac_cfg *mac;

		T_EQ(iwlt_pci_id(i, &d, &s, &mac), PCI_VENDOR_ID_INTEL);
		T_ASSERT(mac && mac->base);
		T_ASSERT(mac->device_family >= IWL_DEVICE_FAMILY_1000 &&
			 mac->device_family <= IWL_DEVICE_FAMILY_DR);
	}
	for (int i = 0; i < infos; i++) {
		const struct iwl_dev_info *di = iwlt_dev_info_at(i);

		T_ASSERT(di->cfg && di->name && di->name[0]);
		/* a fixed firmware name: its newest supported file ships */
		if (di->cfg->fw_name_pre) {
			bool found = false;

			for (int v = di->cfg->ucode_api_max;
			     v >= di->cfg->ucode_api_min && !found; v--) {
				char f[96];

				fw_file_name(f, sizeof(f), di->cfg->fw_name_pre, v);
				found = in_wifi_list(f);
			}
			if (!found)
				kprintf("  no firmware listed for %s (%s)\n",
					di->name, di->cfg->fw_name_pre);
			T_ASSERT(found);
			legacy++;
		}
	}
	kprintf("  %d descriptions with fixed firmware names: all listed\n",
		legacy);
}

/* ---- real firmware: name -> a transport that asks for it ---- */
struct mac_map {
	const char *name;
	const struct iwl_mac_cfg *cfg;
	u32 type;
};
struct rf_map {
	const char *name;
	const struct iwl_rf_cfg *cfg;
	u32 type;
	int cdb;
};

static const struct mac_map macs[] = {
	{ "9000-pu", &iwl9560_mac_cfg, IWL_CFG_MAC_TYPE_PU },
	{ "9260-th", &iwl9000_mac_cfg, IWL_CFG_MAC_TYPE_TH },
	{ "Qu", &iwl_qu_mac_cfg, IWL_CFG_MAC_TYPE_QU },
	{ "QuZ", &iwl_qu_mac_cfg, IWL_CFG_MAC_TYPE_QUZ },
	{ "so", &iwl_so_mac_cfg, IWL_CFG_MAC_TYPE_SO },
	{ "ty", &iwl_ty_mac_cfg, IWL_CFG_MAC_TYPE_TY },
	{ "ma", &iwl_ma_mac_cfg, IWL_CFG_MAC_TYPE_MA },
	{ "bz", &iwl_bz_mac_cfg, IWL_CFG_MAC_TYPE_BZ },
	{ "gl", &iwl_gl_mac_cfg, IWL_CFG_MAC_TYPE_GL },
	{ "sc", &iwl_sc_mac_cfg, IWL_CFG_MAC_TYPE_SC },
	{ "dr", &iwl_dr_mac_cfg, IWL_CFG_MAC_TYPE_DR },
};
static const struct rf_map rfs[] = {
	{ "jf", &iwl_rf_jf, IWL_CFG_RF_TYPE_JF2, 0 },
	{ "hr", &iwl_rf_hr, IWL_CFG_RF_TYPE_HR2, 0 },
	{ "gf", &iwl_rf_gf, IWL_CFG_RF_TYPE_GF, 0 },
	{ "gf4", &iwl_rf_gf, IWL_CFG_RF_TYPE_GF, 1 },
	{ "fm", &iwl_rf_fm, IWL_CFG_RF_TYPE_FM, 0 },
	{ "wh", &iwl_rf_wh, IWL_CFG_RF_TYPE_WH, 0 },
	{ "pe", &iwl_rf_pe, IWL_CFG_RF_TYPE_PE, 0 },
};

/* Split "iwlwifi-<pre>-<ver>.ucode" / "iwlwifi-<pre>.pnvm"; the API number
 * (core numbers encoded) or 0 for a PNVM. */
static int split_name(const char *f, char *pre, size_t n)
{
	size_t l = kstrlen(f);
	const char *dash;
	int v = 0;

	if (l > 5 && !kstrcmp(f + l - 5, ".pnvm")) {
		ksnprintf(pre, n, "%.*s", (int)(l - 5), f);
		return 0;
	}
	if (l < 7 || kstrcmp(f + l - 6, ".ucode"))
		return -1;
	dash = f + l - 6;
	while (dash > f && dash[-1] != '-')
		dash--;
	if (dash == f)
		return -1;
	ksnprintf(pre, n, "%.*s", (int)(dash - 1 - f), f);
	for (const char *p = dash[0] == 'c' ? dash + 1 : dash; p < f + l - 6; p++)
		v = v * 10 + (*p - '0');
	return dash[0] == 'c' ? v + API_IS_CORE_START : v;
}

/* A transport whose firmware name is `pre' (NULL when the driver never
 * asks for that name). */
static struct iwl_trans *trans_for(const char *pre)
{
	char mac[16], ms, rf[8], rs;
	const char *p = pre + kstrlen("iwlwifi-");

	/* fixed names: the device description that uses it */
	for (int i = 0; i < iwlt_dev_infos(); i++) {
		const struct iwl_dev_info *di = iwlt_dev_info_at(i);

		if (!di->cfg->fw_name_pre || kstrcmp(di->cfg->fw_name_pre, pre))
			continue;
		for (int j = 0; j < iwlt_pci_ids(); j++) {
			unsigned short d, s;
			const struct iwl_mac_cfg *m;

			iwlt_pci_id(j, &d, &s, &m);
			if (d == di->device)
				return mk_trans(m, di->cfg, 0, 0);
		}
	}
	if (!kstrcmp(pre, "iwlwifi-7265D"))
		return mk_trans(&iwl7000_mac_cfg, &iwl7265d_cfg, 0, 0);
	/* AX200: a discrete part with one fixed RF, named by the MAC alone */
	if (!kstrcmp(pre, "iwlwifi-cc-a0"))
		return mk_trans(&iwl_ax200_mac_cfg, &iwl_rf_hr,
				IWL_CFG_MAC_TYPE_CC << 4,
				IWL_CFG_RF_TYPE_HR2 << 12 | 1 << 8);
	/* <mac>-<step>0-<rf>-<step>0 */
	{
		int n = 0, k;
		const char *q = p;

		/* the mac name may contain one '-' (9000-pu, 9260-th) */
		if (!kstrncmp(q, "9000-pu-", 8) || !kstrncmp(q, "9260-th-", 8))
			n = 7;
		else
			while (q[n] && q[n] != '-')
				n++;
		if (n >= (int)sizeof(mac) || q[n] != '-')
			return NULL;
		ksnprintf(mac, sizeof(mac), "%.*s", n, q);
		q += n + 1;
		ms = q[0];
		if (!ms || q[1] != '0' || q[2] != '-')
			return NULL;
		q += 3;
		for (k = 0; q[k] && q[k] != '-' && k < (int)sizeof(rf) - 1; k++)
			rf[k] = q[k];
		rf[k] = 0;
		if (q[k] != '-')
			return NULL;
		rs = q[k + 1];
		if (!rs || q[k + 2] != '0' || q[k + 3])
			return NULL;
	}
	for (size_t i = 0; i < ARRAY_SIZE(macs); i++) {
		if (kstrcmp(macs[i].name, mac))
			continue;
		for (size_t j = 0; j < ARRAY_SIZE(rfs); j++) {
			u32 hw_rev, rf_id;

			if (kstrcmp(rfs[j].name, rf))
				continue;
			hw_rev = macs[i].type << 4 | (u32)(ms - 'a');
			rf_id = rfs[j].type << 12 | (u32)(rs - 'a') << 8 |
				(u32)rfs[j].cdb << 28;
			return mk_trans(macs[i].cfg, rfs[j].cfg, hw_rev, rf_id);
		}
	}
	return NULL;
}

static unsigned char *read_fw(const char *name, size_t *len)
{
	char path[512];

	ksnprintf(path, sizeof(path), "%s/%s", g_fw_dir, name);
	return iwlh_read_file(path, len);
}

static void t_fw_real(void)
{
	char **names;
	int n = iwlh_list_dir(g_fw_dir, "iwlwifi-", &names);
	int loaded = 0, refused = 0, skipped = 0;

	T_ASSERT(n > 0);
	for (int i = 0; i < n; i++) {
		char pre[96], got[96];
		int v = split_name(names[i], pre, sizeof(pre));
		struct iwl_trans *t;
		unsigned int lo, hi;
		const struct firmware *fw;
		struct iwlt_load r = { 0 };
		unsigned char *data;
		size_t len;
		bool in_range;

		if (v <= 0)
			continue; /* PNVM: t_pnvm_real */
		t = trans_for(pre);
		if (!t) {
			/* 3945/4965 (another driver): not asked for here */
			kprintf("  %s: no device of this driver asks for it\n",
				names[i]);
			skipped++;
			continue;
		}
		iwlt_fwname(t, got, sizeof(got), &lo, &hi);
		T_ASSERT(!kstrcmp(got, pre));
		in_range = (unsigned int)v >= lo && (unsigned int)v <= hi;
		data = read_fw(names[i], &len);
		T_ASSERT(data);
		wl_host_fw_set(names[i], data, len);
		T_EQ(request_firmware(&fw, names[i], &g_dev), 0);
		T_EQ(iwlt_load_file(t, fw, v, names[i], &r), 0);
		T_EQ(r.released, 1);
		if (r.parsed != in_range)
			kprintf("  %s: parsed %d, API %d in %u..%u %d\n",
				names[i], r.parsed, v, lo, hi, in_range);
		T_EQ(r.parsed, in_range);
		if (in_range) {
			T_ASSERT(!kstrcmp(r.last_name, names[i]));
			T_ASSERT(r.fw_version[0]);
			loaded++;
			if (in_wifi_list(names[i]))
				kprintf("  %-38s %-8s %u sections, fw %s\n",
					names[i],
					r.fw_type == IWL_FW_DVM ? "dvm" : "mvm/mld",
					r.n_secs, r.fw_version);
		} else {
			refused++;
		}
		wl_host_fw_set(names[i], NULL, 0);
		iwlh_free(data);
		free_trans(t);
	}
	kprintf("  %d images: %d loaded, %d refused (API out of range), %d of other drivers\n",
		n, loaded, refused, skipped);
	T_ASSERT(loaded >= 40);
	iwlh_free_names(names, n);
}

/* The op mode the firmware callback starts for each test machine's real
 * firmware file (and for a 6000-series and a Wi-Fi 7 part), with the
 * firmware's API: the three machines run mvm; the 8260 does rate scaling
 * and A-MPDU set-up on the host (the stack's transmit sessions), the AX201
 * and AX211 in the firmware (TLC offload); a start failure hands the
 * device back. */
struct opmode_case {
	const char *what, *pre, *file;
	const char *opmode;
	int tlc_offload, gen2;
	unsigned int ucode_ver_min; /* the API the version string starts with */
};

static const struct opmode_case opcases[] = {
	{ "P50 AC 8260", "iwlwifi-8000C", "iwlwifi-8000C-36.ucode",
	  "iwlmvm", 0, 0, 36 },
	{ "HP AX201", "iwlwifi-QuZ-a0-hr-b0", "iwlwifi-QuZ-a0-hr-b0-77.ucode",
	  "iwlmvm", 1, 1, 77 },
	{ "Dell AX211", "iwlwifi-bz-b0-gf-a0", "iwlwifi-bz-b0-gf-a0-100.ucode",
	  "iwlmvm", 1, 1, 100 },
	{ "6205 (2012)", "iwlwifi-6000g2a", "iwlwifi-6000g2a-6.ucode",
	  "iwldvm", 0, 0, 0 },
	{ "BE200", "iwlwifi-gl-c0-fm-c0", "iwlwifi-gl-c0-fm-c0-c107.ucode",
	  "iwlmld", 1, 1, 0 },
	{ "BE201", "iwlwifi-sc-a0-wh-b0", "iwlwifi-sc-a0-wh-b0-c107.ucode",
	  "iwlmld", 1, 1, 0 },
};

static unsigned char *read_fw_any(const char *name, size_t *len)
{
	char path[512];
	unsigned char *d = read_fw(name, len);

	if (d)
		return d;
	/* the files the tree bundles */
	ksnprintf(path, sizeof(path), "res/firmware/%s", name);
	return iwlh_read_file(path, len);
}

static void t_opmode(void)
{
	iwlt_fake_opmodes(true);
	for (size_t i = 0; i < ARRAY_SIZE(opcases); i++) {
		const struct opmode_case *c = &opcases[i];
		struct iwlt_load r = { 0 };
		const struct firmware *fw;
		struct iwl_trans *t;
		unsigned char *data;
		char pre[96];
		size_t len;
		int v;

		data = read_fw_any(c->file, &len);
		if (!data) {
			kprintf("  %s: %s not available here, skipped\n",
				c->what, c->file);
			T_ASSERT(i >= 3); /* the test machines' files must be */
			continue;
		}
		T_ASSERT(in_wifi_list(c->file));
		v = split_name(c->file, pre, sizeof(pre));
		T_ASSERT(v > 0 && !kstrcmp(pre, c->pre));
		t = trans_for(pre);
		T_ASSERT(t);
		wl_host_fw_set(c->file, data, len);
		T_EQ(request_firmware(&fw, c->file, &g_dev), 0);
		T_EQ(iwlt_load_file(t, fw, v, c->file, &r), 0);
		T_EQ(r.released, 1);
		T_ASSERT(r.parsed);
		T_ASSERT(r.opmode && !kstrcmp(r.opmode, c->opmode));
		T_EQ(r.tlc_offload, c->tlc_offload);
		T_EQ(r.gen2, c->gen2);
		if (c->ucode_ver_min) {
			/* "<API>.<build>.<n>": the file's API */
			char api[16];

			ksnprintf(api, sizeof(api), "%u.", c->ucode_ver_min);
			T_ASSERT(!kstrncmp(r.fw_version, api, kstrlen(api)));
		}
		kprintf("  %-12s %-34s -> %s, fw %s%s\n", c->what, c->file,
			r.opmode, r.fw_version,
			r.tlc_offload ? ", rate scaling + A-MPDU in firmware" :
					", host rate scaling + A-MPDU sessions");
		wl_host_fw_set(c->file, NULL, 0);
		iwlh_free(data);
		free_trans(t);
	}
	iwlt_fake_opmodes(false);
}

static void t_pnvm_real(void)
{
	char **names;
	int n = iwlh_list_dir(g_fw_dir, "iwlwifi-", &names), files = 0;

	for (int i = 0; i < n; i++) {
		char pre[96];
		struct iwl_trans *t;
		unsigned char *data;
		size_t len;
		int skus, chunks;

		if (split_name(names[i], pre, sizeof(pre)) != 0)
			continue;
		t = trans_for(pre);
		T_ASSERT(t);
		data = read_fw(names[i], &len);
		T_ASSERT(data);
		skus = iwlt_pnvm_parse(t, data, len, &chunks);
		kprintf("  %-30s %d SKU(s) for this device, %d chunk(s)\n",
			names[i], skus, chunks);
		T_ASSERT(skus >= 1 && chunks >= 1);
		iwlh_free(data);
		free_trans(t);
		files++;
	}
	T_ASSERT(files >= 5);
	iwlh_free_names(names, n);
}

/* ---- fuzzing ---- */
/* A copy of a TLV image with the payload of every firmware section cut to
 * `cap' bytes: every metadata TLV of the real file, small enough to parse
 * 100000 times. */
static unsigned char *compact(const unsigned char *d, size_t len, size_t cap,
			      size_t *out_len)
{
	const struct iwl_tlv_ucode_header *h = (const void *)d;
	unsigned char *o;
	size_t off, w;

	if (len < sizeof(*h) || h->zero)
		return NULL;
	o = kmalloc(len, GFP_KERNEL);
	T_ASSERT(o);
	kmemcpy(o, d, sizeof(*h));
	w = sizeof(*h);
	off = sizeof(*h);
	while (len - off >= sizeof(struct iwl_ucode_tlv)) {
		const struct iwl_ucode_tlv *t = (const void *)(d + off);
		size_t tl = le32_to_cpu(t->length), nl = tl;
		u32 ty = le32_to_cpu(t->type);
		struct iwl_ucode_tlv *nt = (void *)(o + w);

		if (tl > len - off - sizeof(*t))
			break;
		if (ty == IWL_UCODE_TLV_SEC_RT || ty == IWL_UCODE_TLV_SEC_INIT ||
		    ty == IWL_UCODE_TLV_SEC_WOWLAN ||
		    ty == IWL_UCODE_TLV_SECURE_SEC_RT ||
		    ty == IWL_UCODE_TLV_SECURE_SEC_INIT ||
		    ty == IWL_UCODE_TLV_SECURE_SEC_WOWLAN ||
		    ty == IWL_UCODE_TLV_SEC_RT_USNIFFER)
			nl = tl < cap ? tl : cap;
		nt->type = t->type;
		nt->length = cpu_to_le32((u32)nl);
		kmemcpy(nt->data, t->data, nl);
		w += sizeof(*t) + ALIGN(nl, 4);
		if (len - off - sizeof(*t) < ALIGN(tl, 4))
			break;
		off += sizeof(*t) + ALIGN(tl, 4);
	}
	*out_len = w;
	return o;
}

static void mutate(unsigned char *d, size_t len, size_t *nlen)
{
	int k = 1 + (int)(rnd() % 6);

	*nlen = len;
	for (int i = 0; i < k && len; i++) {
		size_t at = rnd() % len;

		switch (rnd() % 6) {
		case 0: /* bit flip */
			d[at] ^= (unsigned char)(1u << (rnd() % 8));
			break;
		case 1: /* random byte */
			d[at] = (unsigned char)rnd();
			break;
		case 2: /* a TLV length field gone wild (aligned word) */
			at &= ~(size_t)3;
			if (at + 4 <= len) {
				u32 v = rnd() % 4 == 0 ? 0xffffffffu - (rnd() % 8) :
							 rnd() % 0x400;
				kmemcpy(d + at, &v, 4);
			}
			break;
		case 3: /* truncate */
			*nlen = at;
			break;
		case 4: /* interesting numbers */
			if (at + 4 <= len) {
				static const u32 vals[] = { 0, 1, 3, 4, 0x80,
							    0xffff, 0x10000,
							    0x7fffffff };
				kmemcpy(d + at, &vals[rnd() % ARRAY_SIZE(vals)],
					4);
			}
			break;
		default: /* zero a run */
			kmemset(d + at, 0, (len - at) < 16 ? len - at : 16);
			break;
		}
	}
}

static void t_fw_fuzz(void)
{
	static const char *const seeds[] = {
		"iwlwifi-8000C-36.ucode", "iwlwifi-QuZ-a0-hr-b0-77.ucode",
		"iwlwifi-bz-b0-gf-a0-100.ucode", "iwlwifi-so-a0-gf-a0-89.ucode",
		"iwlwifi-7265D-29.ucode", "iwlwifi-6000g2a-6.ucode",
		"iwlwifi-9260-th-b0-jf-b0-46.ucode",
		"iwlwifi-sc-a0-fm-c0-c103.ucode",
	};
	unsigned char *img[ARRAY_SIZE(seeds)], *full[ARRAY_SIZE(seeds)];
	size_t img_len[ARRAY_SIZE(seeds)], full_len[ARRAY_SIZE(seeds)];
	struct iwl_trans *tr[ARRAY_SIZE(seeds)];
	int ok = 0, total = 0, nseeds = 0;
	const char *env = iwlh_getenv("IWL_FUZZ_ITERS");
	long iters = 100000;

	if (env) {
		iters = 0;
		for (const char *p = env; *p >= '0' && *p <= '9'; p++)
			iters = iters * 10 + (*p - '0');
	}
	for (size_t s = 0; s < ARRAY_SIZE(seeds); s++) {
		char pre[96];
		int v = split_name(seeds[s], pre, sizeof(pre));

		T_ASSERT(v > 0);
		full[s] = read_fw(seeds[s], &full_len[s]);
		tr[s] = full[s] ? trans_for(pre) : NULL;
		img[s] = full[s] ? compact(full[s], full_len[s], 64, &img_len[s]) :
				   NULL;
		if (!full[s] || !tr[s] || !img[s]) {
			kprintf("  seed %s not available\n", seeds[s]);
			continue;
		}
		/* the unmutated compact image parses */
		T_EQ(iwlt_parse_only(tr[s], img[s], img_len[s]), 0);
		nseeds++;
	}
	T_ASSERT(nseeds >= 4);
	for (long it = 0; it < iters; it++) {
		size_t s = rnd() % ARRAY_SIZE(seeds), nl;
		unsigned char *m;

		if (!img[s])
			continue;
		m = kmalloc(img_len[s], GFP_KERNEL);
		T_ASSERT(m);
		kmemcpy(m, img[s], img_len[s]);
		mutate(m, img_len[s], &nl);
		if (!iwlt_parse_only(tr[s], m, nl))
			ok++;
		total++;
		kfree(m);
	}
	/* a few whole images mutated (the section copies included) */
	for (int it = 0; it < 300; it++) {
		size_t s = rnd() % ARRAY_SIZE(seeds), nl;
		unsigned char *m;

		if (!full[s])
			continue;
		m = kmalloc(full_len[s], GFP_KERNEL);
		T_ASSERT(m);
		kmemcpy(m, full[s], full_len[s]);
		mutate(m, full_len[s], &nl);
		if (!iwlt_parse_only(tr[s], m, nl))
			ok++;
		total++;
		kfree(m);
	}
	kprintf("  %d mutated images from %d seeds: %d still parsed, the rest refused\n",
		total, nseeds, ok);
	for (size_t s = 0; s < ARRAY_SIZE(seeds); s++) {
		kfree(img[s]);
		if (full[s])
			iwlh_free(full[s]);
		if (tr[s])
			free_trans(tr[s]);
	}
}

static void t_pnvm_fuzz(void)
{
	static const char *const seeds[] = {
		"iwlwifi-bz-b0-gf-a0.pnvm", "iwlwifi-so-a0-gf-a0.pnvm",
		"iwlwifi-ty-a0-gf-a0.pnvm", "iwlwifi-gl-c0-fm-c0.pnvm",
	};
	int total = 0;

	for (size_t s = 0; s < ARRAY_SIZE(seeds); s++) {
		char pre[96];
		size_t len;
		unsigned char *d = read_fw(seeds[s], &len);
		struct iwl_trans *t;

		if (!d)
			continue;
		split_name(seeds[s], pre, sizeof(pre));
		t = trans_for(pre);
		T_ASSERT(t);
		for (int it = 0; it < 5000; it++) {
			unsigned char *m = kmalloc(len, GFP_KERNEL);
			size_t nl;
			int chunks;

			T_ASSERT(m);
			kmemcpy(m, d, len);
			mutate(m, len, &nl);
			(void)iwlt_pnvm_parse(t, m, nl, &chunks);
			kfree(m);
			total++;
		}
		iwlh_free(d);
		free_trans(t);
	}
	kprintf("  %d mutated PNVM files parsed without a fault\n", total);
	T_ASSERT(total >= 10000);
}

static void t_nvm(void)
{
	struct iwl_trans *t = mk_trans(&iwl8000_mac_cfg, &iwl8260_cfg, 0x204, 0);

	iwlt_nvm_8000(t);
	iwlt_nvm_mcc(t);
	free_trans(t);
	/* the AX211 (6 GHz channel table) */
	t = mk_trans(&iwl_bz_mac_cfg, &iwl_rf_gf, 0x461, 0x2010d000);
	iwlt_nvm_mcc(t);
	free_trans(t);
}

int main(int argc, char **argv);
int main(int argc, char **argv)
{
	g_argc = argc;
	g_argv = argv;
	kshim_init_main();
	h_set_sim_cpu(0);
	workqueue_init();
	T_EQ(wl_alloc_init(), 0);
	T_EQ(wl_sched_init(), 0);
	T_EQ(wl_rcu_init(), 0);
	device_initialize(&g_dev);
	dev_set_name(&g_dev, "0000:00:14.3");
	iwlt_drv_init_tables();
	g_fw_dir = iwlh_getenv("IWL_FW_DIR");
	T_ASSERT(g_fw_dir);
	if (want("testbeds"))
		test_case("iwl_testbeds", t_testbeds);
	if (want("tables"))
		test_case("iwl_tables", t_tables);
	if (want("fw_real"))
		test_case("iwl_fw_real", t_fw_real);
	if (want("pnvm_real"))
		test_case("iwl_pnvm_real", t_pnvm_real);
	if (want("opmode"))
		test_case("iwl_opmode", t_opmode);
	if (want("fw_fuzz"))
		test_case("iwl_fw_fuzz", t_fw_fuzz);
	if (want("pnvm_fuzz"))
		test_case("iwl_pnvm_fuzz", t_pnvm_fuzz);
	if (want("nvm"))
		test_case("iwl_nvm", t_nvm);
	test_summary_and_exit();
	return 0;
}
