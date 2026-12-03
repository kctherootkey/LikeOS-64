/* Host tests of the Broadcom full-MAC driver (host/test-wifi.sh brcmf):
 *
 *   tables    every PCI ID of the driver's table resolves to a chip whose
 *             firmware names the firmware table gives for every revision;
 *             the build host's brcmfmac PCIe firmware is all in
 *             res/firmware/wifi.list and every list entry is a name the
 *             driver asks for
 *   board     the board name from the SMBIOS strings (quirk table and the
 *             "<vendor>-<product>" rule), the names a probe asks for, the
 *             asynchronous firmware request with board-specific, generic
 *             and missing files (a missing code file fails cleanly)
 *   nvram     the NVRAM parser over the build host's NVRAM files
 *             (BRCMF_FW_DIR) and 20000 mutated or random inputs
 *   attach    the driver brings a simulated dongle up over the real
 *             message-buffer protocol and PCIe ring code (brcmf_t_*.c),
 *             the fake firmware answering ioctls/iovars; also with a
 *             hostile shared area (ring information outside the TCM,
 *             too few completion rings, a runaway console)
 *   glue      over nl80211 (the wireless core's harness): scan results to the BSS
 *             table, connect -> connect done, keys, PMKSA, power save,
 *             transmit and receive frames, disconnect, SAE offload
 *   msgbuf    hostile completions (100000 random items through the
 *             completion rings) and out-of-range ring indices
 *   fweh      100000 mutated or random firmware events through the event
 *             parser and the handlers
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <kernel/net/netlink/netlink.h>
#include <kernel/net/netlink/genetlink.h>
#include <wl/compat.h>
#include <wl/efi.h>
#include <wl/netlink.h>
#include <net/cfg80211.h>
#include "core.h"
#include "bus.h"
#include "fwil.h"
#include "fwil_types.h"
#include "fweh.h"
#include "cfg80211.h"
#include "brcmu_d11.h"
#include "brcmu_wifi.h"
#include "defs.h"
#include "brcm_hw_ids.h"
#include "hnet.h"
#include "brcmf_test.h"

/* host/wifi/brcmf_t_net.c */
extern unsigned long brcmft_rx_frames, brcmft_rx_bad;
void skb_pool_init(void);
void genl_init(void);
int wl_init_cfg80211(void);
/* host/wifi/iwl_host.c */
unsigned char *iwlh_read_file(const char *path, size_t *len);
void iwlh_free(void *p);
int iwlh_list_dir(const char *dir, const char *prefix, char ***out);
void iwlh_free_names(char **names, int n);
const char *iwlh_getenv(const char *name);

static int g_argc;
static char **g_argv;
static const char *g_fw_dir;

static bool want(const char *name)
{
	if (g_argc < 2)
		return true;
	for (int i = 1; i < g_argc; i++)
		if (!kstrcmp(g_argv[i], name))
			return true;
	return false;
}

static u32 rng = 0x2545f491;
static unsigned int rnd(void)
{
	rng ^= rng << 13;
	rng ^= rng >> 17;
	rng ^= rng << 5;
	return rng;
}

/* ===========================================================================
 * Platform services the driver reaches
 * ======================================================================== */

/* UEFI: no runtime services on the host (NVRAM from a UEFI variable is
 * not there). */
int wl_efi_rt_supported(unsigned int mask)
{
	(void)mask;
	return 0;
}
const struct wl_efi_services wl_efi = { .get_variable = NULL };

/* The SMBIOS identification (kernel/hal/dmi.c semantics: a field the
 * firmware does not give reads "", a pair matches by substring or, exact,
 * by equality). */
static const char *g_dmi[DMI_STRING_MAX];

static void dmi_reset(void)
{
	memset(g_dmi, 0, sizeof(g_dmi));
}

const char *dmi_get_system_info(enum dmi_field f)
{
	return (f > DMI_NONE && f < DMI_STRING_MAX && g_dmi[f]) ? g_dmi[f] : "";
}

int dmi_field_present(enum dmi_field f)
{
	return f > DMI_NONE && f < DMI_STRING_MAX && g_dmi[f];
}

int dmi_matches(const struct dmi_system_id *id)
{
	for (int i = 0; i < DMI_MAX_MATCHES; i++) {
		const struct dmi_strmatch *m = &id->matches[i];
		const char *v;

		if (!m->slot)
			continue;
		if (!dmi_field_present(m->slot))
			return 0;
		v = g_dmi[m->slot];
		if (m->exact ? kstrcmp(v, m->substr) != 0 :
			       !strstr(v, m->substr))
			return 0;
	}
	return 1;
}

const struct dmi_system_id *dmi_first_match(const struct dmi_system_id *list)
{
	for (const struct dmi_system_id *d = list; d && d->matches[0].slot; d++)
		if (dmi_matches(d))
			return d;
	return NULL;
}

/* ===========================================================================
 * Group tables
 * ======================================================================== */

/* The chip behind each PCI device ID (the probe reads it from the chip;
 * the IDs name it). */
static const struct {
	u16 device;
	u32 chip;
} chip_of_dev[] = {
	{ BRCM_PCIE_4350_DEVICE_ID, BRCM_CC_4350_CHIP_ID },
	{ 0x4355, BRCM_CC_4355_CHIP_ID },
	{ BRCM_PCIE_4354_RAW_DEVICE_ID, BRCM_CC_4354_CHIP_ID },
	{ BRCM_PCIE_4355_DEVICE_ID, BRCM_CC_4355_CHIP_ID },
	{ BRCM_PCIE_4356_DEVICE_ID, BRCM_CC_4356_CHIP_ID },
	{ BRCM_PCIE_43567_DEVICE_ID, BRCM_CC_43567_CHIP_ID },
	{ BRCM_PCIE_43570_DEVICE_ID, BRCM_CC_43570_CHIP_ID },
	{ BRCM_PCIE_43570_RAW_DEVICE_ID, BRCM_CC_43570_CHIP_ID },
	{ BRCM_PCIE_4358_DEVICE_ID, BRCM_CC_4358_CHIP_ID },
	{ BRCM_PCIE_4359_DEVICE_ID, BRCM_CC_4359_CHIP_ID },
	{ BRCM_PCIE_43602_DEVICE_ID, BRCM_CC_43602_CHIP_ID },
	{ BRCM_PCIE_43602_2G_DEVICE_ID, BRCM_CC_43602_CHIP_ID },
	{ BRCM_PCIE_43602_5G_DEVICE_ID, BRCM_CC_43602_CHIP_ID },
	{ BRCM_PCIE_43602_RAW_DEVICE_ID, BRCM_CC_43602_CHIP_ID },
	{ BRCM_PCIE_4364_DEVICE_ID, BRCM_CC_4364_CHIP_ID },
	{ BRCM_PCIE_4365_DEVICE_ID, BRCM_CC_4365_CHIP_ID },
	{ BRCM_PCIE_4365_2G_DEVICE_ID, BRCM_CC_4365_CHIP_ID },
	{ BRCM_PCIE_4365_5G_DEVICE_ID, BRCM_CC_4365_CHIP_ID },
	{ 0x4365, BRCM_CC_4365_CHIP_ID },
	{ BRCM_PCIE_4366_DEVICE_ID, BRCM_CC_4366_CHIP_ID },
	{ BRCM_PCIE_4366_2G_DEVICE_ID, BRCM_CC_4366_CHIP_ID },
	{ BRCM_PCIE_4366_5G_DEVICE_ID, BRCM_CC_4366_CHIP_ID },
	{ BRCM_PCIE_4371_DEVICE_ID, BRCM_CC_4371_CHIP_ID },
	{ BRCM_PCIE_43596_DEVICE_ID, BRCM_CC_4359_CHIP_ID },
	{ BRCM_PCIE_4377_DEVICE_ID, BRCM_CC_4377_CHIP_ID },
	{ BRCM_PCIE_4378_DEVICE_ID, BRCM_CC_4378_CHIP_ID },
	{ BRCM_PCIE_4387_DEVICE_ID, BRCM_CC_4387_CHIP_ID },
	{ BRCM_PCIE_43752_DEVICE_ID, BRCM_CC_43752_CHIP_ID },
	{ CY_PCIE_54591_DEVICE_ID, BRCM_CC_4355_CHIP_ID },
};

static unsigned char *g_list;
static size_t g_list_len;

static bool in_wifi_list(const char *file)
{
	size_t fl = kstrlen(file);

	if (!g_list)
		g_list = iwlh_read_file("res/firmware/wifi.list", &g_list_len);
	T_ASSERT(g_list);
	for (size_t i = 0; i + fl <= g_list_len; i++) {
		if ((i == 0 || g_list[i - 1] == '\n') &&
		    !memcmp(g_list + i, file, fl) &&
		    (i + fl == g_list_len || g_list[i + fl] == '\n'))
			return true;
	}
	return false;
}

static bool host_has(const char *name)
{
	char path[512];
	size_t len;
	unsigned char *d;

	ksnprintf(path, sizeof(path), "%s/%s", g_fw_dir, name);
	d = iwlh_read_file(path, &len);
	if (!d)
		return false;
	iwlh_free(d);
	return true;
}

static const char *first_base(u32 chip, u32 rev)
{
	for (int m = 0; m < brcmft_fwmaps(); m++) {
		u32 c, mask;
		const char *base;

		brcmft_fwmap(m, &c, &mask, &base);
		if (c == chip && (mask & BIT(rev)))
			return base;
	}
	return NULL;
}

static void t_tables(void)
{
	int nids = brcmft_pci_ids(), nmaps = brcmft_fwmaps(), resolved = 0;
	int listed = 0, missing_host = 0;
	char names[4][BRCMFT_NAME_LEN], board[64];

	T_ASSERT(nids >= 29);
	/* every PCI ID: a known chip with firmware for every revision the
	 * table lists (the probe's request) */
	for (int i = 0; i < nids; i++) {
		unsigned short ven, dev, sv, sd;
		int fwvid;
		u32 chip = 0;

		T_EQ(brcmft_pci_id(i, &ven, &dev, &sv, &sd, &fwvid), 0);
		T_EQ(ven, BRCM_PCIE_VENDOR_ID_BROADCOM);
		for (size_t k = 0; k < ARRAY_SIZE(chip_of_dev); k++)
			if (chip_of_dev[k].device == dev)
				chip = chip_of_dev[k].chip;
		T_ASSERT(chip);
		for (int m = 0; m < nmaps; m++) {
			u32 c, mask;
			const char *base;

			T_EQ(brcmft_fwmap(m, &c, &mask, &base), 0);
			if (c != chip)
				continue;
			for (u32 rev = 0; rev < 32; rev++) {
				if (!(mask & BIT(rev)))
					continue;
				T_EQ(brcmft_fw_names(chip, rev, NULL, names, board,
						     sizeof(board)), 0);
				/* the first entry for chip/rev wins */
				base = first_base(chip, rev);
				T_ASSERT(base);
				T_ASSERT(!kstrncmp(names[0], base, kstrlen(base)));
				T_ASSERT(!kstrcmp(names[0] + kstrlen(base), ".bin"));
				T_ASSERT(!kstrcmp(names[1] + kstrlen(base), ".txt"));
				T_ASSERT(!kstrcmp(names[2] + kstrlen(base), ".clm_blob"));
				T_ASSERT(!kstrcmp(names[3] + kstrlen(base), ".txcap_blob"));
				T_EQ(board[0], 0);
				resolved++;
			}
		}
	}
	T_ASSERT(resolved > nids);
	/* an unknown chip: no request (the probe fails cleanly) */
	T_EQ(brcmft_fw_names(0x1234, 0, NULL, names, board, sizeof(board)),
	     -ENOENT);
	T_EQ(brcmft_fw_names(BRCM_CC_4356_CHIP_ID, 40, NULL, names, board,
			     sizeof(board)), -ENOENT);
	/* the build host's firmware for these names is all listed */
	for (int m = 0; m < nmaps; m++) {
		u32 c, mask;
		const char *base;
		char f[BRCMFT_NAME_LEN];

		brcmft_fwmap(m, &c, &mask, &base);
		ksnprintf(f, sizeof(f), "%s.bin", base);
		if (host_has(f)) {
			T_ASSERT(in_wifi_list(f));
			listed++;
		} else {
			T_ASSERT(!in_wifi_list(f));
			missing_host++;
		}
		ksnprintf(f, sizeof(f), "%s.clm_blob", base);
		if (host_has(f))
			T_ASSERT(in_wifi_list(f));
	}
	/* every brcm/ line of the list is a name the driver asks for */
	for (size_t i = 0; i < g_list_len;) {
		size_t e = i;
		bool ok = false;

		while (e < g_list_len && g_list[e] != '\n')
			e++;
		if (e - i > 5 && !memcmp(g_list + i, "brcm/", 5)) {
			for (int m = 0; m < nmaps && !ok; m++) {
				u32 c, mask;
				const char *base;
				size_t bl;

				brcmft_fwmap(m, &c, &mask, &base);
				bl = kstrlen(base);
				if (e - i > bl && !memcmp(g_list + i, base, bl) &&
				    g_list[i + bl] == '.')
					ok = true;
			}
			T_ASSERT(ok);
		}
		i = e + 1;
	}
	kprintf("  %d PCI IDs, %d chip/revision requests, %d firmware files "
		"listed, %d names without a file on the build host\n",
		nids, resolved, listed, missing_host);
}

/* ===========================================================================
 * Group board
 * ======================================================================== */
static void t_board(void)
{
	char names[4][BRCMFT_NAME_LEN], board[128];
	const char *b;
	int code, nvram, clm;
	unsigned int nvlen;
	static const char nv[] = "boardtype=0x0758\nboardrev=0x1101\n"
				 "# comment\nmacaddr=00:90:4c:0d:f4:3e\n"
				 "devid=0x43a3\nsromrev=11\n";

	/* no SMBIOS: no board name */
	dmi_reset();
	T_ASSERT(brcmft_board_name(BRCM_CC_4356_CHIP_ID, 2) == NULL);
	/* the generic rule */
	g_dmi[DMI_SYS_VENDOR] = "Intel Corporation";
	g_dmi[DMI_PRODUCT_NAME] = "CHERRYVIEW D1 PLATFORM";
	b = brcmft_board_name(BRCM_CC_4356_CHIP_ID, 2);
	T_ASSERT(b && !kstrcmp(b, "Intel Corporation-CHERRYVIEW D1 PLATFORM"));
	/* the quirk table (GPD Win Pocket: generic strings) */
	dmi_reset();
	g_dmi[DMI_BOARD_VENDOR] = "AMI Corporation";
	g_dmi[DMI_BOARD_NAME] = "Default string";
	g_dmi[DMI_BOARD_SERIAL] = "Default string";
	g_dmi[DMI_PRODUCT_NAME] = "Default string";
	g_dmi[DMI_SYS_VENDOR] = "Default string";
	b = brcmft_board_name(BRCM_CC_4356_CHIP_ID, 2);
	T_ASSERT(b && !kstrcmp(b, "gpd-win-pocket"));
	/* the same machine with another chip revision: the rule */
	b = brcmft_board_name(BRCM_CC_4356_CHIP_ID, 3);
	T_ASSERT(b && !kstrcmp(b, "Default string-Default string"));
	dmi_reset();

	T_EQ(brcmft_fw_names(BRCM_CC_4356_CHIP_ID, 2, "gpd-win-pocket", names,
			     board, sizeof(board)), 0);
	T_ASSERT(!kstrcmp(names[0], "brcm/brcmfmac4356-pcie.bin"));
	T_ASSERT(!kstrcmp(names[1], "brcm/brcmfmac4356-pcie.txt"));
	T_ASSERT(!kstrcmp(board, "gpd-win-pocket"));

	/* the asynchronous request: code + board NVRAM + CLM */
	wl_host_fw_set("brcm/brcmfmac4356-pcie.bin", "\x01\x02\x03\x04", 4);
	wl_host_fw_set("brcm/brcmfmac4356-pcie.gpd-win-pocket.txt", nv,
		       sizeof(nv) - 1);
	wl_host_fw_set("brcm/brcmfmac4356-pcie.clm_blob", "CLM", 3);
	T_EQ(brcmft_fw_load(BRCM_CC_4356_CHIP_ID, 2, "gpd-win-pocket", &code,
			    &nvram, &clm, &nvlen), 0);
	T_ASSERT(code && nvram && clm);
	T_ASSERT(nvlen >= sizeof(nv) - 1 - 20 && (nvlen & 3) == 0);
	/* another board: the board NVRAM is not there, no generic one
	 * either -- NVRAM is optional for PCIe (the chip's OTP has it) */
	T_EQ(brcmft_fw_load(BRCM_CC_4356_CHIP_ID, 2, "Some Vendor-Some Model",
			    &code, &nvram, &clm, &nvlen), 0);
	T_ASSERT(code && !nvram && clm);
	/* a generic NVRAM file is the fallback */
	wl_host_fw_set("brcm/brcmfmac4356-pcie.txt", nv, sizeof(nv) - 1);
	T_EQ(brcmft_fw_load(BRCM_CC_4356_CHIP_ID, 2, "Some Vendor-Some Model",
			    &code, &nvram, &clm, &nvlen), 0);
	T_ASSERT(code && nvram);
	/* a board-specific code file wins */
	wl_host_fw_set("brcm/brcmfmac4356-pcie.gpd-win-pocket.bin", "\x09", 1);
	T_EQ(brcmft_fw_load(BRCM_CC_4356_CHIP_ID, 2, "gpd-win-pocket", &code,
			    &nvram, &clm, &nvlen), 0);
	T_ASSERT(code);
	/* no code file at all: a clean failure, at once */
	T_EQ(brcmft_fw_load(BRCM_CC_4350_CHIP_ID, 8, NULL, &code, &nvram, &clm,
			    &nvlen), -ENOENT);
	wl_host_fw_set("brcm/brcmfmac4356-pcie.bin", NULL, 0);
	wl_host_fw_set("brcm/brcmfmac4356-pcie.gpd-win-pocket.txt", NULL, 0);
	wl_host_fw_set("brcm/brcmfmac4356-pcie.gpd-win-pocket.bin", NULL, 0);
	wl_host_fw_set("brcm/brcmfmac4356-pcie.clm_blob", NULL, 0);
	wl_host_fw_set("brcm/brcmfmac4356-pcie.txt", NULL, 0);
}

/* ===========================================================================
 * Group nvram
 * ======================================================================== */
static bool has_str(const unsigned char *b, size_t n, const char *s)
{
	size_t l = kstrlen(s);

	for (size_t i = 0; i + l <= n; i++)
		if (!memcmp(b + i, s, l))
			return true;
	return false;
}

static void nvram_check(const unsigned char *in, size_t len)
{
	unsigned int nl = 0;
	unsigned char *out = brcmft_nvram_strip(in, len, &nl, 1, 3);

	if (!out)
		return;
	/* text + NUL padding to 4 + the length token */
	T_ASSERT(nl >= 8 && (nl & 3) == 0);
	{
		u32 tok = get_unaligned_le32(out + nl - 4);
		u32 words = (nl - 4) / 4;

		T_EQ(tok & 0xffff, words & 0xffff);
		T_EQ(tok >> 16, (~words) & 0xffff);
	}
	brcmft_nvram_free(out);
}

static void t_nvram(void)
{
	char **names = NULL;
	int n = 0, real = 0, total = 0;
	static unsigned char seeds[8][4096];
	size_t seed_len[8];
	int nseeds = 0;

	char dir[400];

	ksnprintf(dir, sizeof(dir), "%s/brcm", g_fw_dir);
	n = iwlh_list_dir(dir, "brcmfmac", &names);
	for (int i = 0; i < n; i++) {
		char path[512];
		size_t len, l = kstrlen(names[i]);
		unsigned char *d;
		unsigned int nl = 0;
		unsigned char *out;

		if (l < 4 || kstrcmp(names[i] + l - 4, ".txt"))
			continue;
		ksnprintf(path, sizeof(path), "%s/%s", dir, names[i]);
		d = iwlh_read_file(path, &len);
		if (!d)
			continue;
		out = brcmft_nvram_strip(d, len, &nl, 1, 3);
		T_ASSERT(out);
		T_ASSERT(nl > 8 && (nl & 3) == 0);
		/* the defaults are added; comments are gone */
		T_ASSERT(has_str(out, nl, "boardrev="));
		T_ASSERT(!memchr(out, '#', nl - 4));
		brcmft_nvram_free(out);
		nvram_check(d, len);
		if (nseeds < 8 && len <= sizeof(seeds[0])) {
			memcpy(seeds[nseeds], d, len);
			seed_len[nseeds++] = len;
		}
		iwlh_free(d);
		real++;
	}
	iwlh_free_names(names, n);
	/* synthetic seeds: multi-device (devpath) files, both formats */
	{
		static const char *const syn[] = {
			"devpath0=pcie/1/3/\n0:boardtype=0x1\n0:boardrev=0x11\n"
			"devpath1=pcie/2/1/\n1:boardtype=0x2\nccode=DE\n",
			"pcie/1/3/boardtype=0x77\npcie/1/3/macaddr=00:11:22:33:44:55\n"
			"pcie/2/0/boardtype=1\nregrev=0\n",
			"a=1\r\nb=2\r\n# x\n\n  c = 3\nd=\"q\"\n",
		};
		for (size_t s = 0; s < ARRAY_SIZE(syn) && nseeds < 8; s++) {
			seed_len[nseeds] = kstrlen(syn[s]);
			memcpy(seeds[nseeds++], syn[s], kstrlen(syn[s]));
			nvram_check((const unsigned char *)syn[s],
				    kstrlen(syn[s]));
		}
	}
	for (int it = 0; it < 20000; it++) {
		unsigned char buf[4096 + 64];
		size_t len;

		if ((it & 7) == 0 || !nseeds) {
			len = rnd() % 600;
			for (size_t k = 0; k < len; k++) {
				static const char al[] = "ab=0x1\n:/#\r 9\"\0";

				buf[k] = (rnd() & 3) ? al[rnd() % (sizeof(al) - 1)] :
						       (u8)rnd();
			}
		} else {
			int s = rnd() % nseeds;

			len = seed_len[s];
			memcpy(buf, seeds[s], len);
			for (int m = rnd() % 8; m >= 0; m--) {
				switch (rnd() % 4) {
				case 0:
					buf[rnd() % len] = (u8)rnd();
					break;
				case 1:
					buf[rnd() % len] = "=\n:/#\0"[rnd() % 6];
					break;
				case 2:
					len = 1 + rnd() % len;
					break;
				default:
					if (len < sizeof(buf) - 16) {
						memmove(buf + 8, buf, len);
						memcpy(buf, "devpath0", 8);
						len += 8;
					}
					break;
				}
			}
		}
		nvram_check(buf, len);
		total++;
	}
	kprintf("  %d NVRAM files of the build host, %d mutated/random inputs\n",
		real, total);
}

/* ===========================================================================
 * The fake firmware
 * ======================================================================== */
#define FW_MAX_KV 160

struct fw_kv {
	char name[48];
	u32 len;
	u8 val[256];
};

struct fw_bss {
	u8 bssid[ETH_ALEN];
	const char *ssid;
	u8 channel;
	s16 rssi;
	bool rsn;
};

static const struct fw_bss g_air[] = {
	{ { 0x02, 0xbc, 0, 0, 0, 1 }, "likeos-ap", 6, -45, true },
	{ { 0x02, 0xbc, 0, 0, 0, 2 }, "likeos-5g", 36, -60, true },
	{ { 0x02, 0xbc, 0, 0, 0, 3 }, "open-cafe", 11, -80, false },
};

struct fakefw {
	spinlock_t lock;
	u8 mac[ETH_ALEN];
	struct fw_kv kv[FW_MAX_KV];
	int nkv;
	/* what the driver did */
	int n_up, n_down, n_escan, n_join, n_set_ssid, n_disassoc, n_key,
		n_pmkid, n_pm, pm, n_sae_pw, n_tx, n_unknown;
	u32 key_algo, key_len, key_index;
	u8 key[32];
	u8 key_ea[ETH_ALEN];
	u8 pmkid[16];
	char sae_pw[64];
	u8 last_tx[256];
	u32 last_tx_len;
	/* state */
	int connected; /* index into g_air + 1 */
	bool fwsup;
	bool garbage; /* random answers to every query */
	/* the ARP offload agent's host address table (network order) */
	__be32 arp_hostip[8];
	int n_arp_set, n_arp_clear;
	/* the join's validation: the security settings it consumes (the
	 * order they came in), refusals */
	int seq, seq_wsec, seq_wpa_auth, seq_auth, seq_join, seq_mfp, seq_sae;
	u32 wsec, wpa_auth, mfp;
	int fw_errors;
};

static struct fakefw g_ff;

static void ff_err(struct fakefw *f, const char *fmt, ...) __printf(2, 3);
static void ff_err(struct fakefw *f, const char *fmt, ...)
{
	va_list ap;
	char b[200];

	va_start(ap, fmt);
	vsnprintf(b, sizeof(b), fmt, ap);
	va_end(ap);
	kprintf("  FAKE FIRMWARE ASSERT: %s\n", b);
	f->fw_errors++;
}

/* What the firmware's join consumes (the settings of the bsscfg at that
 * moment): an RSN join needs WPA2 key management with AES in wsec, both
 * set before the join; a WPA3-Personal join (SAE in the firmware) also
 * management frame protection required and the SAE password; the SSID
 * 1..32 bytes; a BSSID given must be the
 * AP's; a channel list entries that are channels. */
static void ff_check_join(struct fakefw *f, const struct brcmf_ssid_le *ssid,
			  const struct brcmf_assoc_params_le *assoc,
			  u32 assoc_len)
{
	u32 sl = le32_to_cpu(ssid->SSID_len);

	f->seq_join = ++f->seq;
	if (!sl || sl > 32)
		ff_err(f, "join with SSID length %u", sl);
	if (f->wpa_auth & (WPA2_AUTH_PSK | WPA2_AUTH_UNSPECIFIED)) {
		if (!(f->wsec & AES_ENABLED))
			ff_err(f, "RSN join with wsec 0x%x", f->wsec);
		if (!f->seq_wsec || f->seq_wsec > f->seq_join ||
		    f->seq_wpa_auth > f->seq_join)
			ff_err(f, "join before its security settings");
	}
	if (f->wpa_auth & WPA3_AUTH_SAE_PSK) {
		if (!(f->wsec & AES_ENABLED))
			ff_err(f, "SAE join with wsec 0x%x", f->wsec);
		if (!f->seq_mfp || f->mfp != BRCMF_MFP_REQUIRED)
			ff_err(f, "SAE join with mfp %u", f->mfp);
		if (!f->seq_sae)
			ff_err(f, "SAE join without the password");
		if (!f->seq_wsec || f->seq_wpa_auth > f->seq_join)
			ff_err(f, "join before its security settings");
	}
	if (assoc && assoc_len >= offsetof(struct brcmf_assoc_params_le,
					   chanspec_list)) {
		u32 n = le32_to_cpu(assoc->chanspec_num);

		if (!is_zero_ether_addr(assoc->bssid) &&
		    !is_broadcast_ether_addr(assoc->bssid)) {
			bool known = false;

			for (size_t i = 0; i < ARRAY_SIZE(g_air); i++)
				known |= ether_addr_equal(assoc->bssid,
							  g_air[i].bssid);
			if (!known)
				ff_err(f, "join of unknown BSSID %pM", assoc->bssid);
		}
		for (u32 i = 0; i < n && offsetof(struct brcmf_assoc_params_le,
						  chanspec_list) + 2 * (i + 1) <= assoc_len;
		     i++)
			if (!(le16_to_cpu(assoc->chanspec_list[i]) & 0xff))
				ff_err(f, "join chanspec %u without channel", i);
	}
}

static struct fw_kv *kv_find(struct fakefw *f, const char *name)
{
	for (int i = 0; i < f->nkv; i++)
		if (!kstrcmp(f->kv[i].name, name))
			return &f->kv[i];
	return NULL;
}

static void kv_set(struct fakefw *f, const char *name, const void *v, u32 len)
{
	struct fw_kv *e = kv_find(f, name);

	if (!e) {
		if (f->nkv == FW_MAX_KV)
			return;
		e = &f->kv[f->nkv++];
		strscpy(e->name, name, sizeof(e->name));
	}
	e->len = min_t(u32, len, sizeof(e->val));
	memcpy(e->val, v, e->len);
}

static u16 chspec(u8 ch)
{
	return ch | BRCMU_CHSPEC_D11AC_BW_20 |
	       (ch <= 14 ? BRCMU_CHSPEC_D11AC_BND_2G : BRCMU_CHSPEC_D11AC_BND_5G);
}

/* A BSS record as the firmware reports it: fixed part + IEs. */
static u32 put_bss(u8 *out, const struct fw_bss *b)
{
	struct brcmf_bss_info_le *bi = (void *)out;
	u8 *ie = out + sizeof(*bi);
	u32 iel = 0;
	size_t sl = kstrlen(b->ssid);

	memset(bi, 0, sizeof(*bi));
	ie[iel++] = WLAN_EID_SSID;
	ie[iel++] = sl;
	memcpy(ie + iel, b->ssid, sl);
	iel += sl;
	ie[iel++] = WLAN_EID_SUPP_RATES;
	ie[iel++] = 4;
	memcpy(ie + iel, "\x82\x84\x8b\x96", 4);
	iel += 4;
	if (b->rsn) {
		static const u8 rsn[] = { WLAN_EID_RSN, 20, 1, 0, 0x00, 0x0f,
					  0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4,
					  1, 0, 0x00, 0x0f, 0xac, 2, 0, 0 };
		memcpy(ie + iel, rsn, sizeof(rsn));
		iel += sizeof(rsn);
	}
	bi->version = cpu_to_le32(BRCMF_BSS_INFO_VERSION);
	memcpy(bi->BSSID, b->bssid, ETH_ALEN);
	bi->beacon_period = cpu_to_le16(100);
	bi->capability = cpu_to_le16(WLAN_CAPABILITY_ESS |
				     (b->rsn ? WLAN_CAPABILITY_PRIVACY : 0));
	bi->SSID_len = sl;
	memcpy(bi->SSID, b->ssid, sl);
	bi->chanspec = cpu_to_le16(chspec(b->channel));
	bi->ctl_ch = b->channel;
	bi->RSSI = cpu_to_le16((u16)b->rssi);
	bi->phy_noise = -92;
	bi->ie_offset = cpu_to_le16(sizeof(*bi));
	bi->ie_length = cpu_to_le32(iel);
	bi->length = cpu_to_le32(sizeof(*bi) + iel);
	return sizeof(*bi) + iel;
}

/* An event frame (Ethernet + vendor header + message + data). */
static void fw_event(u32 code, u32 status, u32 reason, u16 flags,
		     const u8 *addr, const void *data, u32 dlen, u8 ifidx,
		     u8 bsscfgidx)
{
	static u8 frame[2048];
	struct brcmf_event *ev = (void *)frame;

	T_ASSERT(sizeof(*ev) + dlen <= sizeof(frame));
	memset(ev, 0, sizeof(*ev));
	memcpy(ev->eth.h_dest, g_ff.mac, ETH_ALEN);
	memcpy(ev->eth.h_source, g_ff.mac, ETH_ALEN);
	ev->eth.h_proto = cpu_to_be16(ETH_P_LINK_CTL);
	ev->hdr.subtype = cpu_to_be16(BCMILCP_SUBTYPE_VENDOR_LONG);
	ev->hdr.version = 1;
	memcpy(ev->hdr.oui, BRCM_OUI, 3);
	ev->hdr.usr_subtype = cpu_to_be16(BCMILCP_BCM_SUBTYPE_EVENT);
	ev->hdr.length = cpu_to_be16(sizeof(ev->hdr) + sizeof(ev->msg) + dlen);
	ev->msg.version = cpu_to_be16(2);
	ev->msg.flags = cpu_to_be16(flags);
	ev->msg.event_type = cpu_to_be32(code);
	ev->msg.status = cpu_to_be32(status);
	ev->msg.reason = cpu_to_be32(reason);
	ev->msg.datalen = cpu_to_be32(dlen);
	if (addr)
		memcpy(ev->msg.addr, addr, ETH_ALEN);
	strscpy(ev->msg.ifname, "wl0", sizeof(ev->msg.ifname));
	ev->msg.ifidx = ifidx;
	ev->msg.bsscfgidx = bsscfgidx;
	if (dlen)
		memcpy(frame + sizeof(*ev), data, dlen);
	T_EQ(brcmft_send_event(ifidx, frame, sizeof(*ev) + dlen), 0);
}

static void fw_escan_results(u16 sync_id)
{
	static u8 buf[1600];

	for (size_t i = 0; i < ARRAY_SIZE(g_air); i++) {
		struct brcmf_escan_result_le *r = (void *)buf;
		u32 bl = put_bss((u8 *)&r->bss_info_le, &g_air[i]);
		u32 total = offsetof(struct brcmf_escan_result_le, bss_info_le) + bl;

		r->buflen = cpu_to_le32(total);
		r->version = cpu_to_le32(BRCMF_BSS_INFO_VERSION);
		r->sync_id = cpu_to_le16(sync_id);
		r->bss_count = cpu_to_le16(1);
		fw_event(BRCMF_E_ESCAN_RESULT, BRCMF_E_STATUS_PARTIAL, 0, 0, NULL,
			 buf, total, 0, 0);
	}
	{
		struct brcmf_escan_result_le *r = (void *)buf;

		memset(r, 0, sizeof(*r));
		r->buflen = cpu_to_le32(offsetof(struct brcmf_escan_result_le,
						 bss_info_le));
		r->version = cpu_to_le32(BRCMF_BSS_INFO_VERSION);
		r->sync_id = cpu_to_le16(sync_id);
		fw_event(BRCMF_E_ESCAN_RESULT, BRCMF_E_STATUS_SUCCESS, 0, 0, NULL,
			 buf, sizeof(*r), 0, 0);
	}
}

static int air_by_ssid(const u8 *ssid, u32 len)
{
	for (size_t i = 0; i < ARRAY_SIZE(g_air); i++)
		if (kstrlen(g_air[i].ssid) == len &&
		    !memcmp(g_air[i].ssid, ssid, len))
			return (int)i;
	return -1;
}

static void fw_join(const u8 *ssid, u32 len)
{
	int i = air_by_ssid(ssid, min_t(u32, len, 32));

	if (i < 0) {
		fw_event(BRCMF_E_SET_SSID, BRCMF_E_STATUS_NO_NETWORKS, 0, 0, NULL,
			 NULL, 0, 0, 0);
		return;
	}
	g_ff.connected = i + 1;
	fw_event(BRCMF_E_LINK, 0, 0, BRCMF_EVENT_MSG_LINK, g_air[i].bssid,
		 NULL, 0, 0, 0);
	if (g_ff.fwsup)
		fw_event(BRCMF_E_PSK_SUP, BRCMF_E_STATUS_FWSUP_COMPLETED, 0, 0,
			 g_air[i].bssid, NULL, 0, 0, 0);
	fw_event(BRCMF_E_SET_SSID, BRCMF_E_STATUS_SUCCESS, 0, 0, g_air[i].bssid,
		 NULL, 0, 0, 0);
}

/* iovar GET: the answer in buf (in place), its length; status. */
static int fw_get_var(struct fakefw *f, const char *name, u8 *buf, u32 outlen,
		      u32 *retlen)
{
	struct fw_kv *e;

	*retlen = outlen;
	if (!kstrcmp(name, "cur_etheraddr")) {
		memcpy(buf, f->mac, ETH_ALEN);
		return 0;
	}
	if (!kstrcmp(name, "ver")) {
		strscpy((char *)buf, "wl0: Nov 30 2026 12:00:00 version "
			"7.35.180.133 (r000000) FWID 01-00000000", outlen);
		return 0;
	}
	if (!kstrcmp(name, "clmver")) {
		strscpy((char *)buf, "API: 12.2 Data: likeos-test", outlen);
		return 0;
	}
	if (!kstrcmp(name, "cap")) {
		strscpy((char *)buf, "ap sta wme 802.11d 802.11h rm cqa cac "
			"dualband ampdu ampdu_tx ampdu_rx amsdurx tdls "
			"radio_pwrsave btamp p2p mchan wds dwds p2po anqpo "
			"vht-prop-rates dfrts txpwrcache stbc-tx stbc-rx-1ss "
			"epno pfnx wnm bsstrans mfp ndoe rssi_mon cptlv-4 "
			"idsup idauth sae ", outlen);
		return 0;
	}
	if (!kstrcmp(name, "chanspecs")) {
		static const u8 chans[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
					    36, 40, 44, 48, 149, 153, 157, 161 };
		struct brcmf_chanspec_list *l = (void *)buf;
		u16 want = get_unaligned_le16(buf); /* the query: band/width */

		if (outlen < 4 + sizeof(chans) * 4)
			return -14; /* BCME_BUFTOOSHORT */
		memset(buf, 0, outlen);
		if ((want & 0x3800) == BRCMU_CHSPEC_D11AC_BW_40 &&
		    (want & 0xc000) == BRCMU_CHSPEC_D11AC_BND_2G) {
			/* 40 MHz pairs: control 1..7 lower, 5..11 upper */
			u32 n = 0;

			for (u8 c = 1; c <= 7; c++)
				l->element[n++] = cpu_to_le32(
					(c + 2) | BRCMU_CHSPEC_D11AC_BW_40 |
					BRCMU_CHSPEC_D11AC_BND_2G |
					BRCMU_CHSPEC_D11AC_SB_L);
			for (u8 c = 5; c <= 11; c++)
				l->element[n++] = cpu_to_le32(
					(c - 2) | BRCMU_CHSPEC_D11AC_BW_40 |
					BRCMU_CHSPEC_D11AC_BND_2G |
					BRCMU_CHSPEC_D11AC_SB_U);
			l->count = cpu_to_le32(n);
			return 0;
		}
		l->count = cpu_to_le32(ARRAY_SIZE(chans));
		for (size_t i = 0; i < ARRAY_SIZE(chans); i++)
			l->element[i] = cpu_to_le32(chspec(chans[i]));
		return 0;
	}
	if (!kstrcmp(name, "bw_cap")) {
		u32 band = get_unaligned_le32(buf);

		put_unaligned_le32(band == WLC_BAND_2G ? 0x3 : 0x7, buf);
		*retlen = 4;
		return 0;
	}
	if (!kstrcmp(name, "sup_wpa") || !kstrcmp(name, "mfp") ||
	    !kstrcmp(name, "tdls_enable")) {
		/* supported, off until set */
		e = kv_find(f, name);
		put_unaligned_le32(e && e->len >= 4 ? get_unaligned_le32(e->val) : 0,
				   buf);
		*retlen = 4;
		return 0;
	}
	if (!kstrcmp(name, "chanspec")) {
		put_unaligned_le32(chspec(f->connected ?
					  g_air[f->connected - 1].channel : 1),
				   buf);
		*retlen = 4;
		return 0;
	}
	if (!kstrcmp(name, "per_chan_info")) {
		/* radar/passive flags of a channel: none in this lab */
		put_unaligned_le32(0, buf);
		*retlen = 4;
		return 0;
	}
	if (!kstrcmp(name, "nmode") || !kstrcmp(name, "vhtmode")) {
		put_unaligned_le32(1, buf);
		*retlen = 4;
		return 0;
	}
	if (!kstrcmp(name, "rxchain") || !kstrcmp(name, "txchain")) {
		put_unaligned_le32(3, buf);
		*retlen = 4;
		return 0;
	}
	if (!kstrcmp(name, "event_msgs")) {
		e = kv_find(f, name);
		memset(buf, 0, outlen);
		if (e)
			memcpy(buf, e->val, min(e->len, outlen));
		return 0;
	}
	if (!kstrcmp(name, "assoc_info")) {
		memset(buf, 0, min_t(u32, outlen, 12));
		return 0;
	}
	if (!kstrcmp(name, "arp_hostip")) {
		u32 n = min_t(u32, outlen, sizeof(f->arp_hostip));

		memcpy(buf, f->arp_hostip, n);
		*retlen = n;
		return 0;
	}
	if (!kstrcmp(name, "country")) {
		struct brcmf_fil_country_le *c = (void *)buf;

		memset(c, 0, sizeof(*c));
		memcpy(c->country_abbrev, "DE", 2);
		memcpy(c->ccode, "DE", 2);
		*retlen = sizeof(*c);
		return 0;
	}
	e = kv_find(f, name);
	if (e) {
		memcpy(buf, e->val, min(e->len, outlen));
		*retlen = min(e->len, outlen);
		return 0;
	}
	f->n_unknown++;
	if (f->n_unknown <= 40)
		kprintf("  fake firmware: unsupported iovar \"%s\"\n", name);
	*retlen = 0;
	return -23; /* BCME_UNSUPPORTED */
}

static int fw_set_var(struct fakefw *f, const char *name, const u8 *v,
		      u32 len, int bsscfg)
{
	(void)bsscfg;
	if (!kstrcmp(name, "escan")) {
		const struct brcmf_escan_params_le *p = (const void *)v;

		if (len < offsetof(struct brcmf_escan_params_le, params_le))
			return -2;
		f->n_escan++;
		if (le16_to_cpu(p->action) == WL_ESCAN_ACTION_START)
			fw_escan_results(le16_to_cpu(p->sync_id));
		return 0;
	}
	if (!kstrcmp(name, "join")) {
		const struct brcmf_ext_join_params_le *j = (const void *)v;

		if (len < sizeof(j->ssid_le))
			return -2;
		f->n_join++;
		ff_check_join(f, &j->ssid_le,
			      len >= offsetof(struct brcmf_ext_join_params_le,
					      assoc_le) ? &j->assoc_le : NULL,
			      len >= offsetof(struct brcmf_ext_join_params_le,
					      assoc_le) ?
				      len - offsetof(struct brcmf_ext_join_params_le,
						     assoc_le) : 0);
		fw_join(j->ssid_le.SSID, le32_to_cpu(j->ssid_le.SSID_len));
		return 0;
	}
	if (!kstrcmp(name, "wsec_key")) {
		const struct brcmf_wsec_key_le *k = (const void *)v;

		if (len < sizeof(*k))
			return -2;
		f->n_key++;
		/* a pairwise key only for the AP of the connection */
		if (le32_to_cpu(k->len) && !is_zero_ether_addr(k->ea) &&
		    (!f->connected ||
		     !ether_addr_equal(k->ea, g_air[f->connected - 1].bssid)))
			ff_err(f, "pairwise key for %pM, not the connected AP", k->ea);
		f->key_algo = le32_to_cpu(k->algo);
		f->key_len = le32_to_cpu(k->len);
		f->key_index = le32_to_cpu(k->index);
		memcpy(f->key, k->data, min_t(u32, f->key_len, 32));
		memcpy(f->key_ea, k->ea, ETH_ALEN);
		return 0;
	}
	if (!kstrcmp(name, "pmkid_info")) {
		f->n_pmkid++;
		kv_set(f, name, v, len);
		return 0;
	}
	if (!kstrcmp(name, "sae_password")) {
		const struct brcmf_wsec_sae_pwd_le *s = (const void *)v;

		if (len < sizeof(*s))
			return -2;
		f->n_sae_pw++;
		f->seq_sae = ++f->seq;
		memset(f->sae_pw, 0, sizeof(f->sae_pw));
		memcpy(f->sae_pw, s->key,
		       min_t(u32, le16_to_cpu(s->key_len), sizeof(f->sae_pw) - 1));
		f->fwsup = true;
		return 0;
	}
	if (!kstrcmp(name, "arp_hostip")) {
		if (len < 4)
			return -2;
		f->n_arp_set++;
		for (int i = 0; i < 8; i++)
			if (!f->arp_hostip[i]) {
				memcpy(&f->arp_hostip[i], v, 4);
				return 0;
			}
		return -27; /* table full */
	}
	if (!kstrcmp(name, "arp_hostip_clear")) {
		f->n_arp_clear++;
		memset(f->arp_hostip, 0, sizeof(f->arp_hostip));
		return 0;
	}
	if (!kstrcmp(name, "wsec") && len >= 4) {
		f->wsec = get_unaligned_le32(v);
		f->seq_wsec = ++f->seq;
	} else if (!kstrcmp(name, "wpa_auth") && len >= 4) {
		f->wpa_auth = get_unaligned_le32(v);
		f->seq_wpa_auth = ++f->seq;
	} else if (!kstrcmp(name, "auth") && len >= 4) {
		f->seq_auth = ++f->seq;
	} else if (!kstrcmp(name, "mfp") && len >= 4) {
		f->mfp = get_unaligned_le32(v);
		f->seq_mfp = ++f->seq;
	}
	if (!kstrcmp(name, "sup_wpa")) {
		f->fwsup = len >= 4 && get_unaligned_le32(v);
		kv_set(f, name, v, len);
		return 0;
	}
	kv_set(f, name, v, len);
	return 0;
}

/* The firmware's ioctl dispatch (runs on the dongle thread). */
static int ff_ioctl(void *ctx, int ifidx, unsigned int cmd, unsigned char *buf,
		    unsigned int inlen, unsigned int outlen,
		    unsigned int *retlen)
{
	struct fakefw *f = ctx;
	char name[48];
	u32 nl, off = 0;
	int bsscfg = 0;

	(void)ifidx;
	*retlen = 0;
	if (f->garbage && (rnd() & 1)) {
		for (u32 i = 0; i < outlen; i++)
			buf[i] = (u8)rnd();
		*retlen = rnd() % (outlen + 64);
		return (rnd() & 3) ? 0 : -(int)(rnd() % 60);
	}
	switch (cmd) {
	case BRCMF_C_GET_VERSION:
		put_unaligned_le32(BRCMU_D11AC_IOTYPE, buf);
		*retlen = 4;
		return 0;
	case BRCMF_C_UP:
		f->n_up++;
		return 0;
	case BRCMF_C_DOWN:
		f->n_down++;
		return 0;
	case BRCMF_C_GET_REVINFO: {
		struct brcmf_rev_info_le *r = (void *)buf;

		if (outlen < sizeof(*r))
			return -14;
		memset(r, 0, sizeof(*r));
		r->vendorid = cpu_to_le32(BRCM_PCIE_VENDOR_ID_BROADCOM);
		r->deviceid = cpu_to_le32(BRCM_PCIE_4356_DEVICE_ID);
		r->chipnum = cpu_to_le32(BRCM_CC_4356_CHIP_ID);
		r->chiprev = cpu_to_le32(2);
		r->corerev = cpu_to_le32(42);
		r->bus = cpu_to_le32(2);
		*retlen = sizeof(*r);
		return 0;
	}
	case BRCMF_C_GET_BANDLIST:
		put_unaligned_le32(2, buf);
		put_unaligned_le32(WLC_BAND_5G, buf + 4);
		put_unaligned_le32(WLC_BAND_2G, buf + 8);
		*retlen = 12;
		return 0;
	case BRCMF_C_SET_SSID: {
		const struct brcmf_join_params *j = (const void *)buf;

		f->n_set_ssid++;
		if (inlen >= sizeof(j->ssid_le)) {
			ff_check_join(f, &j->ssid_le,
				      inlen >= offsetof(struct brcmf_join_params,
							params_le) ?
					      &j->params_le : NULL,
				      inlen >= offsetof(struct brcmf_join_params,
							params_le) ?
					      inlen - offsetof(struct brcmf_join_params,
							       params_le) : 0);
			fw_join(j->ssid_le.SSID, le32_to_cpu(j->ssid_le.SSID_len));
		}
		return 0;
	}
	case BRCMF_C_DISASSOC:
		f->n_disassoc++;
		if (f->connected) {
			fw_event(BRCMF_E_LINK, 0, 0, 0,
				 g_air[f->connected - 1].bssid, NULL, 0, 0, 0);
			f->connected = 0;
		}
		return 0;
	case BRCMF_C_SET_WSEC_PMK: {
		/* the PSK or (passphrase flag) the SAE password */
		const struct brcmf_wsec_pmk_le *k = (const void *)buf;

		if (inlen < 4)
			return -2;
		if (le16_to_cpu(k->flags) & BRCMF_WSEC_PASSPHRASE) {
			f->n_sae_pw++;
			f->seq_sae = ++f->seq;
			memset(f->sae_pw, 0, sizeof(f->sae_pw));
			memcpy(f->sae_pw, k->key,
			       min_t(u32, le16_to_cpu(k->key_len),
				     sizeof(f->sae_pw) - 1));
			f->fwsup = true;
		}
		return 0;
	}
	case BRCMF_C_SET_PM:
		f->n_pm++;
		f->pm = (int)get_unaligned_le32(buf);
		return 0;
	case BRCMF_C_GET_BSSID:
		if (!f->connected)
			return -17; /* BCME_NOTASSOCIATED */
		memcpy(buf, g_air[f->connected - 1].bssid, ETH_ALEN);
		*retlen = ETH_ALEN;
		return 0;
	case BRCMF_C_GET_BSS_INFO:
		if (!f->connected || outlen < 4 + 400)
			return -17;
		*retlen = 4 + put_bss(buf + 4, &g_air[f->connected - 1]);
		put_unaligned_le32(*retlen - 4, buf);
		return 0;
	case BRCMF_C_GET_RSSI:
		put_unaligned_le32((u32)(f->connected ?
					 g_air[f->connected - 1].rssi : 0),
				   buf + 6);
		*retlen = 10;
		return 0;
	case BRCMF_C_GET_VAR:
	case BRCMF_C_SET_VAR:
		break;
	default:
		/* plain set/get commands: accepted, gets read zero */
		if (outlen)
			*retlen = outlen;
		return 0;
	}
	/* iovars: "name\0value" or "bsscfg:name\0<idx><value>" */
	nl = strnlen((const char *)buf, min_t(u32, inlen, sizeof(name) - 1));
	memcpy(name, buf, nl);
	name[nl] = 0;
	off = nl + 1;
	if (!kstrncmp(name, "bsscfg:", 7)) {
		memmove(name, name + 7, nl - 6);
		if (off + 4 <= inlen)
			bsscfg = (int)get_unaligned_le32(buf + off);
		off += 4;
	}
	if (cmd == BRCMF_C_GET_VAR) {
		/* the query parameters follow the name; the answer goes to the
		 * start of the buffer */
		if (off < inlen)
			memmove(buf, buf + off, inlen - off);
		return fw_get_var(f, name, buf, outlen, retlen);
	}
	return fw_set_var(f, name, buf + off, off < inlen ? inlen - off : 0,
			  bsscfg);
}

static void ff_tx(void *ctx, int ifidx, const unsigned char *frame,
		  unsigned int len)
{
	struct fakefw *f = ctx;

	(void)ifidx;
	f->last_tx_len = min_t(u32, len, sizeof(f->last_tx));
	memcpy(f->last_tx, frame, f->last_tx_len);
	/* counted last: a waiter that sees the count sees the frame */
	__atomic_store_n(&f->n_tx, f->n_tx + 1, __ATOMIC_RELEASE);
}

/* A dongle with the fake firmware, the driver attached to it. */
static struct brcmft_dev *bring_up(const struct brcmft_bus_cfg *cfg, int *err)
{
	struct brcmft_dev *d = brcmft_dev_new(cfg);
	struct brcmft_fw fw = { .ioctl = ff_ioctl, .tx = ff_tx, .ctx = &g_ff };

	if (!d) {
		*err = -ENODEV;
		return NULL;
	}
	memset(&g_ff, 0, sizeof(g_ff));
	spin_lock_init(&g_ff.lock);
	memcpy(g_ff.mac, "\x00\x90\x4c\x12\x34\x56", ETH_ALEN);
	brcmft_dongle_start(d, &fw);
	*err = brcmft_dev_attach(d);
	return d;
}

static void tear_down(struct brcmft_dev *d)
{
	brcmft_dev_free(d); /* stops the dongle on the way (bus stop) */
	brcmft_dongle_stop();
}

static const struct brcmft_bus_cfg g_cfg_std = {
	.chip = BRCM_CC_4356_CHIP_ID, .chiprev = 2, .version = 6,
	.max_flowrings = 8, .max_rxbufpost = 64, .rx_dataoffset = 0,
	.dma_idx = 1,
};

static struct brcmf_pub *drvr_of(struct brcmft_dev *d)
{
	struct brcmf_bus *bus = dev_get_drvdata(brcmft_dev_device(d));

	return bus->drvr;
}

static struct net_device *ndev_of(struct brcmft_dev *d)
{
	struct brcmf_pub *drvr = drvr_of(d);

	return drvr && drvr->iflist[0] ? drvr->iflist[0]->ndev : NULL;
}

/* ===========================================================================
 * Group attach
 * ======================================================================== */
static void t_attach(void)
{
	static const struct brcmft_bus_cfg variants[] = {
		/* version 7, 2-byte DMA indices, a data offset */
		{ BRCM_CC_4356_CHIP_ID, 2, 7, 16, 255, 8, 1, 0 },
		/* version 5, indices in TCM */
		{ BRCM_CC_4350_CHIP_ID, 8, 5, 4, 0, 0, 0, 0 },
	};
	struct brcmft_bus_cfg bad;
	struct brcmft_dev *d;
	struct net_device *nd;
	struct wiphy *wiphy;
	int err;

	d = bring_up(&g_cfg_std, &err);
	T_ASSERT(d);
	T_EQ(err, 0);
	nd = ndev_of(d);
	T_ASSERT(nd);
	T_ASSERT(nd->ieee80211_ptr);
	wiphy = nd->ieee80211_ptr->wiphy;
	T_ASSERT(wiphy->registered);
	T_ASSERT(!kstrncmp(nd->name, "wlan", 4));
	T_ASSERT(!memcmp(nd->dev_addr, g_ff.mac, ETH_ALEN));
	T_ASSERT(wiphy->bands[NL80211_BAND_2GHZ]);
	T_ASSERT(wiphy->bands[NL80211_BAND_5GHZ]);
	{
		int en = 0;
		struct ieee80211_supported_band *b = wiphy->bands[NL80211_BAND_2GHZ];

		for (int i = 0; i < b->n_channels; i++)
			if (!(b->channels[i].flags & IEEE80211_CHAN_DISABLED))
				en++;
		T_ASSERT(en >= 11);
	}
	/* full-MAC: the CONNECT command, SAE offload advertised */
	T_ASSERT(wiphy->flags & WIPHY_FLAG_HAVE_AP_SME);
	T_ASSERT(wiphy_ext_feature_isset(wiphy,
					 NL80211_EXT_FEATURE_SAE_OFFLOAD));
	/* up and down */
	rtnl_lock();
	T_EQ(dev_change_flags(nd, IFF_UP), 0);
	rtnl_unlock();
	T_ASSERT(g_ff.n_up >= 1);
	rtnl_lock();
	T_EQ(dev_change_flags(nd, 0), 0);
	rtnl_unlock();
	tear_down(d);

	for (size_t v = 0; v < ARRAY_SIZE(variants); v++) {
		d = bring_up(&variants[v], &err);
		T_ASSERT(d);
		T_EQ(err, 0);
		T_ASSERT(ndev_of(d));
		tear_down(d);
	}

	/* a hostile dongle: refused cleanly, no access outside the TCM, no
	 * endless console loop */
	for (int h = 1; h <= 3; h++) {
		bad = g_cfg_std;
		bad.hostile = h;
		d = brcmft_dev_new(&bad);
		if (h == 2) {
			/* the console is only read on errors: the bring-up
			 * works, the error-path read returns at once */
			T_ASSERT(d);
			brcmft_dev_free(d);
		} else {
			T_ASSERT(d == NULL);
		}
	}
	/* firmware that never answers: attach fails (ioctl timeout), no hang */
	{
		struct brcmft_fw mute = { .ioctl = NULL, .ctx = NULL };
		unsigned long long t0 = h_now_ns();

		d = brcmft_dev_new(&g_cfg_std);
		T_ASSERT(d);
		brcmft_dongle_start(d, &mute);
		T_ASSERT(brcmft_dev_attach(d) != 0);
		tear_down(d);
		T_ASSERT(h_now_ns() - t0 < 30ULL * 1000000000ULL);
	}
}

/* ===========================================================================
 * nl80211 helpers (the user-space side, over the wireless core's harness)
 * ======================================================================== */
struct nlb {
	u8 buf[8192];
	u32 len;
	struct nlmsghdr *cur;
};

static u32 g_seq = 1;
static u16 g_nl80211_id;
static u32 g_grp_scan, g_grp_mlme;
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

static void nlb_u16(struct nlb *b, u16 type, u16 v)
{
	nlb_put(b, type, &v, 2);
}

static void nlb_u8(struct nlb *b, u16 type, u8 v)
{
	nlb_put(b, type, &v, 1);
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

static const struct nlattr *gattr(const struct nlmsghdr *nlh, int type)
{
	return nlmsg_find_attr(nlh, GENL_HDRLEN, type);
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

		if (!name || !gid)
			continue;
		if (!kstrcmp(nla_data(name), "scan"))
			g_grp_scan = nla_get_u32(gid);
		else if (!kstrcmp(nla_data(name), "mlme"))
			g_grp_mlme = nla_get_u32(gid);
	}
}

static void resolve_family(u32 port)
{
	struct nlb b;

	nlb_start(&b, GENL_ID_CTRL, 0, CTRL_CMD_GETFAMILY);
	nlb_put(&b, CTRL_ATTR_FAMILY_NAME, "nl80211", 8);
	T_EQ(nl_req(port, &b, resolve_cb, NULL), 0);
	T_ASSERT(g_nl80211_id >= GENL_MIN_ID && g_grp_scan && g_grp_mlme);
}

/* Wait for an event of `cmd'; copy it to out.  0 or -ETIME. */
static int nl_wait_cmd(u32 port, u8 cmd, int ms, u8 *out, size_t outlen)
{
	static u8 ev[65536];
	unsigned long long dl = h_now_ns() + (unsigned long long)ms * 1000000ULL;

	for (;;) {
		int n = hn_recv(port, ev, sizeof(ev));

		if (n > 0) {
			const struct nlmsghdr *nlh = (const void *)ev;
			int rem = n;

			for (; nlmsg_ok(nlh, rem); nlh = nlmsg_next(nlh, &rem)) {
				if (nlh->nlmsg_type != g_nl80211_id)
					continue;
				if (((const struct genlmsghdr *)nlmsg_data(nlh))->cmd != cmd)
					continue;
				if (out)
					memcpy(out, nlh, min_t(size_t, nlh->nlmsg_len,
							       outlen));
				return 0;
			}
			continue;
		}
		if (h_now_ns() > dl)
			return -ETIME;
		msleep(2);
	}
}

struct scan_seen {
	int n;
	bool seen[ARRAY_SIZE(g_air)];
	int freq[ARRAY_SIZE(g_air)];
	int signal[ARRAY_SIZE(g_air)];
};

static void scan_cb(const struct nlmsghdr *nlh, void *ctx)
{
	struct scan_seen *s = ctx;
	const struct nlattr *bss = gattr(nlh, NL80211_ATTR_BSS);
	const struct nlattr *a;

	if (!bss)
		return;
	a = nla_find_nested(bss, NL80211_BSS_BSSID);
	if (!a || nla_len(a) != ETH_ALEN)
		return;
	for (size_t i = 0; i < ARRAY_SIZE(g_air); i++) {
		if (memcmp(nla_data(a), g_air[i].bssid, ETH_ALEN))
			continue;
		s->seen[i] = true;
		s->n++;
		a = nla_find_nested(bss, NL80211_BSS_FREQUENCY);
		s->freq[i] = a ? (int)nla_get_u32(a) : 0;
		a = nla_find_nested(bss, NL80211_BSS_SIGNAL_MBM);
		s->signal[i] = a ? (int)nla_get_u32(a) : 0;
	}
}

static int wait_until(volatile int *v, int want_min, int ms)
{
	for (int i = 0; i < ms; i++) {
		if (*v >= want_min)
			return 0;
		msleep(1);
	}
	return -ETIME;
}

/* ===========================================================================
 * Group glue
 * ======================================================================== */
static void glue_connect_wpa2(u32 port, u32 events, struct net_device *nd)
{
	static const u8 rsn_ie[] = { WLAN_EID_RSN, 20, 1, 0, 0x00, 0x0f, 0xac,
				     4, 1, 0, 0x00, 0x0f, 0xac, 4, 1, 0, 0x00,
				     0x0f, 0xac, 2, 0, 0 };
	u32 ccmp = WLAN_CIPHER_SUITE_CCMP, akm = WLAN_AKM_SUITE_PSK;
	static u8 ev[4096];
	const struct nlattr *st;
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_CONNECT);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)nd->ifindex);
	nlb_put(&b, NL80211_ATTR_SSID, "likeos-ap", 9);
	nlb_put(&b, NL80211_ATTR_MAC, g_air[0].bssid, ETH_ALEN);
	nlb_u32(&b, NL80211_ATTR_WIPHY_FREQ, 2437);
	nlb_u32(&b, NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_OPEN_SYSTEM);
	nlb_put(&b, NL80211_ATTR_PRIVACY, NULL, 0);
	nlb_u32(&b, NL80211_ATTR_WPA_VERSIONS, NL80211_WPA_VERSION_2);
	nlb_put(&b, NL80211_ATTR_CIPHER_SUITES_PAIRWISE, &ccmp, 4);
	nlb_u32(&b, NL80211_ATTR_CIPHER_SUITE_GROUP, ccmp);
	nlb_put(&b, NL80211_ATTR_AKM_SUITES, &akm, 4);
	nlb_put(&b, NL80211_ATTR_IE, rsn_ie, sizeof(rsn_ie));
	T_EQ(nl_req(port, &b, NULL, NULL), 0);
	T_EQ(nl_wait_cmd(events, NL80211_CMD_CONNECT, 3000, ev, sizeof(ev)), 0);
	st = gattr((const struct nlmsghdr *)ev, NL80211_ATTR_STATUS_CODE);
	T_ASSERT(st && nla_get_u16(st) == WLAN_STATUS_SUCCESS);
	T_ASSERT(g_ff.n_join + g_ff.n_set_ssid >= 1);
	/* the carrier comes on in the event worker right after the state */
	for (int i = 0; i < 1000 && (!nd->ieee80211_ptr->connected ||
				     !netif_carrier_ok(nd)); i++)
		msleep(1);
	T_ASSERT(nd->ieee80211_ptr->connected);
	T_ASSERT(netif_carrier_ok(nd));
	/* the security settings reached the firmware before the join it
	 * consumed them in */
	T_ASSERT(g_ff.wsec & AES_ENABLED);
	T_ASSERT(g_ff.wpa_auth & WPA2_AUTH_PSK);
	T_ASSERT(g_ff.seq_wsec && g_ff.seq_wsec < g_ff.seq_join);
	T_ASSERT(g_ff.seq_wpa_auth && g_ff.seq_wpa_auth < g_ff.seq_join);
	T_ASSERT(g_ff.seq_auth && g_ff.seq_auth < g_ff.seq_join);
	T_EQ(g_ff.fw_errors, 0);
}

static void glue_disconnect(u32 port, u32 events, struct net_device *nd)
{
	struct nlb b;

	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_DISCONNECT);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)nd->ifindex);
	nlb_u16(&b, NL80211_ATTR_REASON_CODE, WLAN_REASON_DEAUTH_LEAVING);
	T_EQ(nl_req(port, &b, NULL, NULL), 0);
	T_EQ(nl_wait_cmd(events, NL80211_CMD_DISCONNECT, 3000, NULL, 0), 0);
	for (int i = 0; i < 2000 && nd->ieee80211_ptr->connected; i++)
		msleep(1);
	T_ASSERT(!nd->ieee80211_ptr->connected);
	T_ASSERT(g_ff.n_disassoc >= 1);
}

static void t_glue(void)
{
	struct brcmft_dev *d;
	struct net_device *nd;
	struct scan_seen seen;
	struct brcmft_stats st;
	struct nlb b;
	u32 port, events;
	int err;

	d = bring_up(&g_cfg_std, &err);
	T_ASSERT(d);
	T_EQ(err, 0);
	nd = ndev_of(d);
	T_ASSERT(nd);
	port = hn_open(1);
	events = hn_open(1);
	resolve_family(port);
	hn_join(events, g_grp_scan);
	hn_join(events, g_grp_mlme);
	rtnl_lock();
	T_EQ(dev_change_flags(nd, IFF_UP), 0);
	rtnl_unlock();

	/* ---- the interface's IPv4 addresses into the firmware's ARP
	 * offload table (the address notifier) ---- */
	{
		static const u32 a1 = 0xc0a8000a, a2 = 0xc0a80014;
		u32 two[2] = { a1, a2 };

		hn_set_inet_addrs(nd, &a1, 1);
		T_EQ(g_ff.n_arp_set, 1);
		T_EQ(g_ff.arp_hostip[0], cpu_to_be32(a1));
		/* a second: added; the first going: cleared, the rest back */
		hn_set_inet_addrs(nd, two, 2);
		T_EQ(g_ff.arp_hostip[1], cpu_to_be32(a2));
		hn_set_inet_addrs(nd, &a2, 1);
		T_EQ(g_ff.n_arp_clear, 1);
		T_EQ(g_ff.arp_hostip[0], cpu_to_be32(a2));
		T_EQ(g_ff.arp_hostip[1], 0);
		hn_set_inet_addrs(nd, NULL, 0);
		T_EQ(g_ff.n_arp_clear, 2);
		T_EQ(g_ff.arp_hostip[0], 0);
	}

	/* ---- scan: escan -> results -> the BSS table ---- */
	hn_drain(events);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_TRIGGER_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)nd->ifindex);
	T_EQ(nl_req(port, &b, NULL, NULL), 0);
	T_EQ(nl_wait_cmd(events, NL80211_CMD_NEW_SCAN_RESULTS, 3000, NULL, 0), 0);
	T_ASSERT(g_ff.n_escan >= 1);
	memset(&seen, 0, sizeof(seen));
	nlb_start(&b, g_nl80211_id, NLM_F_DUMP, NL80211_CMD_GET_SCAN);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)nd->ifindex);
	T_EQ(nl_req(port, &b, scan_cb, &seen), 0);
	T_EQ(seen.n, (int)ARRAY_SIZE(g_air));
	T_EQ(seen.freq[0], 2437);
	T_EQ(seen.freq[1], 5180);
	T_EQ(seen.freq[2], 2462);
	T_EQ(seen.signal[0], -4500);

	/* ---- connect (WPA2, the supplicant does the handshake) ---- */
	hn_drain(events);
	glue_connect_wpa2(port, events, nd);

	/* ---- the pairwise key ---- */
	{
		static const u8 tk[16] = { 0x10, 0x11, 0x12, 0x13, 0x14, 0x15,
					   0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b,
					   0x1c, 0x1d, 0x1e, 0x1f };

		nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_NEW_KEY);
		nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)nd->ifindex);
		nlb_put(&b, NL80211_ATTR_MAC, g_air[0].bssid, ETH_ALEN);
		nlb_put(&b, NL80211_ATTR_KEY_DATA, tk, sizeof(tk));
		nlb_u8(&b, NL80211_ATTR_KEY_IDX, 0);
		nlb_u32(&b, NL80211_ATTR_KEY_CIPHER, WLAN_CIPHER_SUITE_CCMP);
		T_EQ(nl_req(port, &b, NULL, NULL), 0);
		T_EQ(wait_until(&g_ff.n_key, 1, 2000), 0);
		T_EQ(g_ff.key_len, 16);
		T_ASSERT(!memcmp(g_ff.key, tk, 16));
		T_EQ(g_ff.key_algo, CRYPTO_ALGO_AES_CCM);
		T_ASSERT(!memcmp(g_ff.key_ea, g_air[0].bssid, ETH_ALEN));
	}

	/* ---- PMKSA ---- */
	{
		static const u8 pmkid[16] = { 0xaa, 0xbb, 0xcc, 0xdd, 1, 2, 3, 4,
					      5, 6, 7, 8, 9, 10, 11, 12 };

		nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_PMKSA);
		nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)nd->ifindex);
		nlb_put(&b, NL80211_ATTR_MAC, g_air[0].bssid, ETH_ALEN);
		nlb_put(&b, NL80211_ATTR_PMKID, pmkid, sizeof(pmkid));
		T_EQ(nl_req(port, &b, NULL, NULL), 0);
		T_ASSERT(g_ff.n_pmkid >= 1);
		nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_FLUSH_PMKSA);
		nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)nd->ifindex);
		T_EQ(nl_req(port, &b, NULL, NULL), 0);
	}

	/* ---- power save ---- */
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_POWER_SAVE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)nd->ifindex);
	nlb_u32(&b, NL80211_ATTR_PS_STATE, NL80211_PS_DISABLED);
	T_EQ(nl_req(port, &b, NULL, NULL), 0);
	T_EQ(g_ff.pm, PM_OFF);
	nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_SET_POWER_SAVE);
	nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)nd->ifindex);
	nlb_u32(&b, NL80211_ATTR_PS_STATE, NL80211_PS_ENABLED);
	T_EQ(nl_req(port, &b, NULL, NULL), 0);
	T_EQ(g_ff.pm, PM_FAST);

	/* ---- transmit: a frame through a flow ring ---- */
	{
		sk_buff_t *skb = skb_alloc(256);
		u8 *p;
		int tx0 = g_ff.n_tx;

		T_ASSERT(skb);
		skb_reserve(skb, 64);
		p = skb_append(skb, 60);
		memcpy(p, g_air[0].bssid, ETH_ALEN);
		memcpy(p + 6, g_ff.mac, ETH_ALEN);
		put_unaligned_be16(ETH_P_IP, p + 12);
		memset(p + 14, 0x5a, 46);
		skb_reset_mac_header(skb);
		skb->dev = nd;
		skb->protocol = ETH_P_IP;
		T_EQ(nd->xmit(skb, nd), NETDEV_TX_OK);
		T_EQ(wait_until(&g_ff.n_tx, tx0 + 1, 3000), 0);
		T_EQ(g_ff.last_tx_len, 60);
		T_ASSERT(!memcmp(g_ff.last_tx, g_air[0].bssid, ETH_ALEN));
		T_ASSERT(g_ff.last_tx[14] == 0x5a && g_ff.last_tx[59] == 0x5a);
	}

	/* ---- receive: data and EAPOL reach the network core ---- */
	{
		u8 f[100];
		u64 rx0 = nd->rx_packets;
		unsigned long good0 = brcmft_rx_frames;

		memcpy(f, g_ff.mac, ETH_ALEN);
		memcpy(f + 6, g_air[0].bssid, ETH_ALEN);
		put_unaligned_be16(ETH_P_PAE, f + 12);
		memset(f + 14, 0x03, sizeof(f) - 14);
		T_EQ(brcmft_send_rx(0, f, sizeof(f)), 0);
		put_unaligned_be16(ETH_P_IP, f + 12);
		T_EQ(brcmft_send_rx(0, f, sizeof(f)), 0);
		T_EQ(brcmft_dongle_flush(3000), 0);
		T_EQ(nd->rx_packets, rx0 + 2);
		/* handed to the core at the Ethernet header, host-order
		 * protocol (eth_type_trans + the compat netif_rx) */
		T_EQ(brcmft_rx_frames, good0 + 2);
		T_EQ(brcmft_rx_bad, 0);
	}

	/* ---- disconnect ---- */
	hn_drain(events);
	glue_disconnect(port, events, nd);
	/* a local disconnect takes the carrier down at once (the firmware's
	 * link-down that follows finds the interface no longer connected) */
	T_ASSERT(!netif_carrier_ok(nd));

	/* ---- the access point drops us ---- */
	hn_drain(events);
	glue_connect_wpa2(port, events, nd);
	fw_event(BRCMF_E_DEAUTH_IND, 0, WLAN_REASON_PREV_AUTH_NOT_VALID, 0,
		 g_air[0].bssid, NULL, 0, 0, 0);
	T_EQ(nl_wait_cmd(events, NL80211_CMD_DISCONNECT, 3000, NULL, 0), 0);
	for (int i = 0; i < 2000 && nd->ieee80211_ptr->connected; i++)
		msleep(1);
	T_ASSERT(!nd->ieee80211_ptr->connected);
	g_ff.connected = 0;

	/* ---- a network that is not there ---- */
	hn_drain(events);
	{
		static u8 ev[4096];
		const struct nlattr *sc;

		nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_CONNECT);
		nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)nd->ifindex);
		nlb_put(&b, NL80211_ATTR_SSID, "nowhere", 7);
		nlb_u32(&b, NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_OPEN_SYSTEM);
		T_EQ(nl_req(port, &b, NULL, NULL), 0);
		T_EQ(nl_wait_cmd(events, NL80211_CMD_CONNECT, 3000, ev,
				 sizeof(ev)), 0);
		sc = gattr((const struct nlmsghdr *)ev, NL80211_ATTR_STATUS_CODE);
		T_ASSERT(sc && nla_get_u16(sc) != WLAN_STATUS_SUCCESS);
		T_ASSERT(!nd->ieee80211_ptr->connected);
	}

	/* ---- WPA3-SAE with the firmware doing SAE (offload) ---- */
	hn_drain(events);
	{
		static const u8 rsn_sae[] = { WLAN_EID_RSN, 20, 1, 0, 0x00, 0x0f,
					      0xac, 4, 1, 0, 0x00, 0x0f, 0xac, 4,
					      1, 0, 0x00, 0x0f, 0xac, 8, 0xc0, 0 };
		u32 ccmp = WLAN_CIPHER_SUITE_CCMP, akm = WLAN_AKM_SUITE_SAE;
		static u8 ev[4096];
		const struct nlattr *sc;

		nlb_start(&b, g_nl80211_id, 0, NL80211_CMD_CONNECT);
		nlb_u32(&b, NL80211_ATTR_IFINDEX, (u32)nd->ifindex);
		nlb_put(&b, NL80211_ATTR_SSID, "likeos-5g", 9);
		nlb_u32(&b, NL80211_ATTR_AUTH_TYPE, NL80211_AUTHTYPE_SAE);
		nlb_put(&b, NL80211_ATTR_PRIVACY, NULL, 0);
		nlb_u32(&b, NL80211_ATTR_WPA_VERSIONS, NL80211_WPA_VERSION_3);
		nlb_put(&b, NL80211_ATTR_CIPHER_SUITES_PAIRWISE, &ccmp, 4);
		nlb_u32(&b, NL80211_ATTR_CIPHER_SUITE_GROUP, ccmp);
		nlb_put(&b, NL80211_ATTR_AKM_SUITES, &akm, 4);
		nlb_put(&b, NL80211_ATTR_IE, rsn_sae, sizeof(rsn_sae));
		nlb_u32(&b, NL80211_ATTR_USE_MFP, NL80211_MFP_REQUIRED);
		nlb_put(&b, NL80211_ATTR_SAE_PASSWORD, "correct horse", 13);
		T_EQ(nl_req(port, &b, NULL, NULL), 0);
		T_EQ(nl_wait_cmd(events, NL80211_CMD_CONNECT, 3000, ev,
				 sizeof(ev)), 0);
		sc = gattr((const struct nlmsghdr *)ev, NL80211_ATTR_STATUS_CODE);
		T_ASSERT(sc && nla_get_u16(sc) == WLAN_STATUS_SUCCESS);
		T_EQ(g_ff.n_sae_pw, 1);
		T_ASSERT(!kstrcmp(g_ff.sae_pw, "correct horse"));
		/* the port is authorized by the firmware */
		T_EQ(nl_wait_cmd(events, NL80211_CMD_PORT_AUTHORIZED, 3000, NULL,
				 0), 0);
		/* the join had SAE, AES, MFP required and the password */
		T_EQ(g_ff.mfp, BRCMF_MFP_REQUIRED);
		T_ASSERT(g_ff.wpa_auth & WPA3_AUTH_SAE_PSK);
		T_EQ(g_ff.fw_errors, 0);
		glue_disconnect(port, events, nd);
	}

	brcmft_dongle_stats(&st);
	kprintf("  dongle: %lu ioctls, %lu events, %lu tx, %lu rx, %lu flow "
		"rings created, %d unknown iovars answered 'unsupported'\n",
		st.ioctls, st.events, st.tx_frames, st.rx_frames,
		st.flow_creates, g_ff.n_unknown);
	rtnl_lock();
	T_EQ(dev_change_flags(nd, 0), 0);
	rtnl_unlock();
	hn_close(port);
	hn_close(events);
	tear_down(d);
}

/* ===========================================================================
 * Group msgbuf: a hostile device
 * ======================================================================== */
static void t_msgbuf(void)
{
	struct brcmft_dev *d;
	struct net_device *nd;
	struct brcmft_stats st;
	int err, total = 0;
	u8 item[64];

	d = bring_up(&g_cfg_std, &err);
	T_ASSERT(d);
	T_EQ(err, 0);
	nd = ndev_of(d);
	rtnl_lock();
	T_EQ(dev_change_flags(nd, IFF_UP), 0);
	rtnl_unlock();
	for (int it = 0; it < 100000; it++) {
		int ring = brcmft_random_completion(rnd, item, sizeof(item));

		T_EQ(brcmft_send_raw(ring, item, sizeof(item)), 0);
		total++;
		if ((it & 255) == 255)
			T_EQ(brcmft_dongle_flush(5000), 0);
		/* out-of-range ring indices now and then */
		if ((it % 5000) == 0) {
			T_EQ(brcmft_dongle_flush(5000), 0);
			brcmft_dongle_stop();
			brcmft_d2h_set_widx(d, 2 + rnd() % 3, 0x8000 | rnd());
			brcmft_irq(d);
			brcmft_d2h_restore_widx(d, 2);
			brcmft_d2h_restore_widx(d, 3);
			brcmft_d2h_restore_widx(d, 4);
			brcmft_h2d_set_ridx(d, rnd() % 2, 0x7000 + rnd() % 64);
			brcmft_irq(d);
			brcmft_h2d_restore_ridx(d, 0);
			brcmft_h2d_restore_ridx(d, 1);
			{
				struct brcmft_fw fw = { .ioctl = ff_ioctl,
							.tx = ff_tx,
							.ctx = &g_ff };

				brcmft_dongle_resume(d, &fw);
			}
		}
	}
	T_EQ(brcmft_dongle_flush(10000), 0);
	brcmft_dongle_stats(&st);
	kprintf("  %d hostile completions delivered (%lu raw)\n", total, st.raw);
	/* the dongle's view of the posted buffers is stale now (hostile
	 * completions released some): commands still return (answer or
	 * time out), nothing hangs */
	{
		u32 v = 0;
		struct brcmf_if *ifp = drvr_of(d)->iflist[0];
		unsigned long long t0 = h_now_ns();

		(void)brcmf_fil_cmd_int_get(ifp, BRCMF_C_GET_VERSION, &v);
		T_ASSERT(h_now_ns() - t0 < 5ULL * 1000000000ULL);
	}
	/* garbage answers to every query: no crash, errors only */
	g_ff.garbage = true;
	for (int i = 0; i < 300; i++) {
		struct brcmf_if *ifp = drvr_of(d)->iflist[0];
		u8 buf[512];
		u32 v;

		(void)brcmf_fil_iovar_data_get(ifp, "cap", buf, sizeof(buf));
		(void)brcmf_fil_cmd_int_get(ifp, BRCMF_C_GET_VERSION, &v);
		(void)brcmf_fil_iovar_int_get(ifp, "bw_cap", &v);
	}
	g_ff.garbage = false;
	rtnl_lock();
	(void)dev_change_flags(nd, 0);
	rtnl_unlock();
	tear_down(d);
	/* a new probe of the device works normally */
	d = bring_up(&g_cfg_std, &err);
	T_ASSERT(d);
	T_EQ(err, 0);
	{
		u32 v = 0;

		T_EQ(brcmf_fil_cmd_int_get(drvr_of(d)->iflist[0],
					   BRCMF_C_GET_VERSION, &v), 0);
		T_EQ(v, BRCMU_D11AC_IOTYPE);
	}
	tear_down(d);
}

/* ===========================================================================
 * Group fweh: hostile firmware events
 * ======================================================================== */
static void t_fweh(void)
{
	struct brcmft_dev *d;
	struct net_device *nd;
	struct brcmf_pub *drvr;
	static u8 frame[2048];
	int err, total = 0, w0, warns;

	d = bring_up(&g_cfg_std, &err);
	T_ASSERT(d);
	T_EQ(err, 0);
	nd = ndev_of(d);
	drvr = drvr_of(d);
	rtnl_lock();
	T_EQ(dev_change_flags(nd, IFF_UP), 0);
	rtnl_unlock();
	/* The driver WARNs on some malformed firmware data (an unknown PNO
	 * result version, a chanspec it cannot decode): diagnostics of the
	 * driver's design, counted here, not failures.  Everything after the
	 * fuzz loop counts again. */
	w0 = g_test_warnings;
	for (int it = 0; it < 100000; it++) {
		struct brcmf_event *ev = (void *)frame;
		u32 len, dlen = rnd() % 700;
		u32 code;

		/* a well-formed header most of the time, then mutate */
		memset(ev, 0, sizeof(*ev));
		memcpy(ev->eth.h_dest, g_ff.mac, ETH_ALEN);
		ev->eth.h_proto = cpu_to_be16(ETH_P_LINK_CTL);
		ev->hdr.subtype = cpu_to_be16(BCMILCP_SUBTYPE_VENDOR_LONG);
		memcpy(ev->hdr.oui, BRCM_OUI, 3);
		ev->hdr.usr_subtype = cpu_to_be16(BCMILCP_BCM_SUBTYPE_EVENT);
		switch (rnd() % 4) {
		case 0: /* the scan path with a structured result */
			code = BRCMF_E_ESCAN_RESULT;
			break;
		case 1: /* connection events */
			code = (u32[]){ BRCMF_E_SET_SSID, BRCMF_E_LINK,
					BRCMF_E_DEAUTH_IND, BRCMF_E_DISASSOC_IND,
					BRCMF_E_PSK_SUP, BRCMF_E_ROAM,
					BRCMF_E_MIC_ERROR }[rnd() % 7];
			break;
		default:
			code = rnd() % 200; /* past the last known code too */
			break;
		}
		/* interface events would add interfaces each time: they are
		 * exercised, but rarely */
		if (code == BRCMF_E_IF && (rnd() % 64))
			code = BRCMF_E_RSSI;
		ev->msg.version = cpu_to_be16(2);
		ev->msg.event_type = cpu_to_be32(code);
		ev->msg.status = cpu_to_be32(rnd() % 12);
		ev->msg.reason = cpu_to_be32(rnd() % 64);
		ev->msg.flags = cpu_to_be16(rnd() & 7);
		ev->msg.ifidx = (rnd() & 7) ? 0 : (u8)rnd();
		ev->msg.bsscfgidx = (rnd() & 7) ? 0 : (u8)rnd();
		memcpy(ev->msg.addr, g_air[rnd() % ARRAY_SIZE(g_air)].bssid,
		       ETH_ALEN);
		for (u32 k = 0; k < dlen; k++)
			frame[sizeof(*ev) + k] = (u8)rnd();
		if (code == BRCMF_E_ESCAN_RESULT && dlen > 200) {
			struct brcmf_escan_result_le *r =
				(void *)(frame + sizeof(*ev));
			u32 bl = put_bss((u8 *)&r->bss_info_le,
					 &g_air[rnd() % ARRAY_SIZE(g_air)]);

			r->buflen = cpu_to_le32((rnd() & 3) ? 12 + bl : rnd());
			r->version = cpu_to_le32((rnd() & 7) ?
						 BRCMF_BSS_INFO_VERSION : rnd());
			r->bss_count = cpu_to_le16((rnd() & 3) ? 1 : rnd());
			if (rnd() & 1)
				put_unaligned_le32(rnd() % 1000,
						   &r->bss_info_le.length);
			if (rnd() & 1)
				put_unaligned_le16(rnd() % 600,
						   &r->bss_info_le.ie_offset);
			if (rnd() & 1)
				put_unaligned_le32(rnd() % 800,
						   &r->bss_info_le.ie_length);
			dlen = max_t(u32, dlen, 12 + bl);
		}
		ev->msg.datalen = cpu_to_be32((rnd() % 8) ? dlen : rnd());
		len = sizeof(*ev) + dlen;
		/* header mutations: length, OUI, subtype, truncation */
		switch (rnd() % 16) {
		case 0:
			len = rnd() % len;
			break;
		case 1:
			frame[rnd() % sizeof(*ev)] ^= 1u << (rnd() % 8);
			break;
		default:
			break;
		}
		brcmf_fweh_process_event(drvr, ev, len, GFP_KERNEL);
		total++;
		if ((it & 1023) == 1023)
			flush_work(&drvr->fweh->event_work);
	}
	flush_work(&drvr->fweh->event_work);
	warns = g_test_warnings - w0;
	g_test_warnings = w0;
	kprintf("  %d hostile events through the parser and handlers (%d "
		"firmware-data warnings)\n", total, warns);
	/* the driver still answers */
	{
		u32 v = 0;

		T_EQ(brcmf_fil_cmd_int_get(drvr->iflist[0], BRCMF_C_GET_VERSION,
					   &v), 0);
	}
	rtnl_lock();
	(void)dev_change_flags(nd, 0);
	rtnl_unlock();
	tear_down(d);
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
	skb_pool_init();
	genl_init();
	T_EQ(wl_init_cfg80211(), 0);
	g_fw_dir = iwlh_getenv("BRCMF_FW_DIR");
	T_ASSERT(g_fw_dir);
	if (want("tables"))
		test_case("brcmf_tables", t_tables);
	if (want("board"))
		test_case("brcmf_board", t_board);
	if (want("nvram"))
		test_case("brcmf_nvram", t_nvram);
	if (want("attach"))
		test_case("brcmf_attach", t_attach);
	if (want("glue"))
		test_case("brcmf_glue", t_glue);
	if (want("msgbuf"))
		test_case("brcmf_msgbuf", t_msgbuf);
	if (want("fweh"))
		test_case("brcmf_fweh", t_fweh);
	test_summary_and_exit();
	return 0;
}
