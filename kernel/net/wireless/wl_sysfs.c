/* LikeOS wireless core -- /sys/class/ieee80211 and /sys/class/rfkill.
 *
 *   /sys/class/ieee80211/<phy>/   one directory per wiphy, by its current
 *       index         the wiphy index (the N of phyN; what iw reads to
 *                     turn a name into the index nl80211 takes)
 *       name          the current name
 *       macaddress    the permanent address
 *       addresses     every address of the device, one per line
 *       address_mask  the mask of its address range
 *       device        -> the PCI function (when it sits on one)
 *       subsystem     -> /sys/class/ieee80211
 *   /sys/class/rfkill/rfkill<N>/  one directory per registered switch
 *       name, type ("wlan", ...), index, persistent
 *       soft          1 blocked by software; written: 1 blocks, 0 unblocks
 *       hard          1 blocked by a hardware switch
 *       state         1 unblocked, 0 soft-blocked, 2 hard-blocked;
 *                     written: 0 blocks, 1 unblocks
 *       hard_block_reasons
 *       device        -> /sys/class/ieee80211/<phy> (a wiphy's switch)
 *       uevent        RFKILL_NAME, RFKILL_TYPE, RFKILL_INDEX, RFKILL_STATE
 *       subsystem     -> /sys/class/rfkill
 * The network interfaces' directories (/sys/class/net/<if>, with the
 * phy80211 link to the wiphy's directory) are kernel/net/net_sysfs.c's.
 * A switch's `device' and an interface's `phy80211' resolve to the same
 * directory -- how wpa_supplicant finds the switch of its radio.
 *
 * The directories are dynamic: every listing and lookup asks the core
 * (wl_sysfs.h) what exists now, so a wiphy or switch that comes, goes or
 * is renamed is shown as it is; a file names its object by index and
 * reads it afresh (an object gone meanwhile: ENODEV).  Process context.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <kernel/fs/sysfs.h>
#include <kernel/fs/pseudofs.h>
#include <kernel/ke/syscall.h>
#include <kernel/io/console.h>
#include <kernel/mm/memory.h>
#include <kernel/uapi/dirent.h>
#include "wl_sysfs.h"

/* ---- shared ---- */

struct wl_sysfs_entry {
	const char *name;
	enum pfs_type type;
	pfs_show_t show;
	pfs_store_t store;
};

static int wl_sysfs_list(const struct wl_sysfs_entry *tab, int n,
			 int (*present)(struct pfs_node *dir, int i),
			 struct pfs_node *dir, unsigned *cursor, char *name,
			 long cap, int *type)
{
	for (unsigned i = *cursor; i < (unsigned)n; i++) {
		if (present && !present(dir, (int)i))
			continue;
		ksnprintf(name, (size_t)cap, "%s", tab[i].name);
		*type = tab[i].type == PFS_DIR ? DT_DIR :
			tab[i].type == PFS_LINK ? DT_LNK :
						  DT_REG;
		*cursor = i + 1;
		return 1;
	}
	return 0;
}

static int wl_sysfs_find(const struct wl_sysfs_entry *tab, int n,
			 const char *name)
{
	for (int i = 0; i < n; i++)
		if (!kstrcmp(tab[i].name, name))
			return i;
	return -1;
}

static struct pfs_node *wl_sysfs_node(struct pfs_node *dir,
				      const struct wl_sysfs_entry *e)
{
	struct pfs_node *n = pfs_node_new(dir->fs, dir, e->name, e->type);

	if (!n)
		return NULL;
	n->arg2 = dir->arg2;
	n->show = e->show;
	n->store = e->store;
	if (e->store)
		n->mode = 0644;
	return n;
}

/* A written value: "0" or "1" (a trailing newline allowed). */
static int wl_sysfs_bool(const char *buf, long len)
{
	if (len < 1 || (len > 1 && buf[1] != '\n') || len > 2)
		return -EINVAL;
	if (buf[0] == '0')
		return 0;
	if (buf[0] == '1')
		return 1;
	return -EINVAL;
}

static long wl_sysfs_mac(char *buf, long cap, long pos, const uint8_t *a)
{
	return pfs_printf(buf, cap, pos, "%02x:%02x:%02x:%02x:%02x:%02x\n",
			  a[0], a[1], a[2], a[3], a[4], a[5]);
}

/* ---- wiphys ---- */

static long phy_show_index(struct pfs_node *n, char *buf, long cap)
{
	struct wl_sysfs_wiphy w;

	if (wl_sysfs_wiphy_by_idx((int)n->arg2, &w))
		return -ENODEV;
	return pfs_printf(buf, cap, 0, "%d\n", w.idx);
}

static long phy_show_name(struct pfs_node *n, char *buf, long cap)
{
	struct wl_sysfs_wiphy w;

	if (wl_sysfs_wiphy_by_idx((int)n->arg2, &w))
		return -ENODEV;
	return pfs_printf(buf, cap, 0, "%s\n", w.name);
}

static long phy_show_macaddress(struct pfs_node *n, char *buf, long cap)
{
	struct wl_sysfs_wiphy w;

	if (wl_sysfs_wiphy_by_idx((int)n->arg2, &w))
		return -ENODEV;
	return wl_sysfs_mac(buf, cap, 0, w.perm_addr);
}

static long phy_show_addresses(struct pfs_node *n, char *buf, long cap)
{
	struct wl_sysfs_wiphy w;
	long pos = 0;

	if (wl_sysfs_wiphy_by_idx((int)n->arg2, &w))
		return -ENODEV;
	/* a device without a list has its permanent address */
	if (!w.n_addresses)
		return wl_sysfs_mac(buf, cap, 0, w.perm_addr);
	for (int i = 0; i < w.n_addresses; i++)
		pos = wl_sysfs_mac(buf, cap, pos, w.addresses[i]);
	return pos;
}

static long phy_show_address_mask(struct pfs_node *n, char *buf, long cap)
{
	struct wl_sysfs_wiphy w;

	if (wl_sysfs_wiphy_by_idx((int)n->arg2, &w))
		return -ENODEV;
	return wl_sysfs_mac(buf, cap, 0, w.addr_mask);
}

enum { PHY_DEVICE = 5, PHY_SUBSYSTEM = 6, PHY_N = 7 };

static const struct wl_sysfs_entry phy_tab[PHY_N] = {
	{ "index", PFS_FILE, phy_show_index, NULL },
	{ "name", PFS_FILE, phy_show_name, NULL },
	{ "macaddress", PFS_FILE, phy_show_macaddress, NULL },
	{ "addresses", PFS_FILE, phy_show_addresses, NULL },
	{ "address_mask", PFS_FILE, phy_show_address_mask, NULL },
	{ "device", PFS_LINK, NULL, NULL },
	{ "subsystem", PFS_LINK, NULL, NULL },
};

static int phy_present(struct pfs_node *dir, int i)
{
	struct wl_sysfs_wiphy w;

	if (i != PHY_DEVICE)
		return 1;
	return !wl_sysfs_wiphy_by_idx((int)dir->arg2, &w) && w.pci;
}

static int phy_list(struct pfs_node *dir, unsigned *cursor, char *name,
		    long cap, int *type)
{
	return wl_sysfs_list(phy_tab, PHY_N, phy_present, dir, cursor, name,
			     cap, type);
}

static struct pfs_node *phy_lookup(struct pfs_node *dir, const char *name)
{
	int i = wl_sysfs_find(phy_tab, PHY_N, name);
	struct wl_sysfs_wiphy w;
	struct pfs_node *n;

	if (i < 0 || wl_sysfs_wiphy_by_idx((int)dir->arg2, &w))
		return NULL;
	if (i == PHY_DEVICE && !w.pci)
		return NULL;
	n = wl_sysfs_node(dir, &phy_tab[i]);
	if (!n)
		return NULL;
	if (i == PHY_DEVICE)
		sysfs_pci_path(w.pci, n->link, sizeof(n->link));
	else if (i == PHY_SUBSYSTEM)
		ksnprintf(n->link, sizeof(n->link), "/sys/class/ieee80211");
	return n;
}

static int class_phy_list(struct pfs_node *dir, unsigned *cursor, char *name,
			  long cap, int *type)
{
	struct wl_sysfs_wiphy w;

	(void)dir;
	/* the key: the wiphy index + 1 (0: from the start) */
	if (wl_sysfs_wiphy_next((int)*cursor - 1, &w))
		return 0;
	ksnprintf(name, (size_t)cap, "%s", w.name);
	*type = DT_DIR;
	*cursor = (unsigned)w.idx + 1;
	return 1;
}

static struct pfs_node *class_phy_lookup(struct pfs_node *dir,
					 const char *name)
{
	struct wl_sysfs_wiphy w;
	struct pfs_node *n;

	if (wl_sysfs_wiphy_by_name(name, &w))
		return NULL;
	n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
	if (!n)
		return NULL;
	n->arg2 = (uint64_t)w.idx;
	pfs_set_dynamic(n, phy_list, phy_lookup);
	return n;
}

/* ---- rfkill switches ---- */

static const char *const rfkill_type_names[] = {
	"all", "wlan", "bluetooth", "ultrawideband", "wimax", "wwan", "gps",
	"fm", "nfc",
};

static const char *rfkill_type_name(int type)
{
	if (type < 0 ||
	    type >= (int)(sizeof(rfkill_type_names) / sizeof(rfkill_type_names[0])))
		return "unknown";
	return rfkill_type_names[type];
}

/* the classic three-valued state: unblocked 1, soft-blocked 0,
 * hard-blocked 2 */
static int rfkill_state_of(const struct wl_sysfs_rfkill *r)
{
	return r->hard ? 2 : r->soft ? 0 : 1;
}

#define RFKILL_SHOW(fn, fmt, expr)                                         \
	static long fn(struct pfs_node *n, char *buf, long cap)            \
	{                                                                  \
		struct wl_sysfs_rfkill r;                                  \
                                                                           \
		if (wl_sysfs_rfkill_by_idx((uint32_t)n->arg2, &r))          \
			return -ENODEV;                                    \
		return pfs_printf(buf, cap, 0, fmt "\n", expr);            \
	}

RFKILL_SHOW(rf_show_name, "%s", r.name)
RFKILL_SHOW(rf_show_type, "%s", rfkill_type_name(r.type))
RFKILL_SHOW(rf_show_index, "%u", r.idx)
RFKILL_SHOW(rf_show_persistent, "%d", r.persistent)
RFKILL_SHOW(rf_show_soft, "%d", r.soft)
RFKILL_SHOW(rf_show_hard, "%d", r.hard)
RFKILL_SHOW(rf_show_state, "%d", rfkill_state_of(&r))
RFKILL_SHOW(rf_show_reasons, "0x%x", r.hard_block_reasons)

static long rf_show_uevent(struct pfs_node *n, char *buf, long cap)
{
	struct wl_sysfs_rfkill r;

	if (wl_sysfs_rfkill_by_idx((uint32_t)n->arg2, &r))
		return -ENODEV;
	return pfs_printf(buf, cap, 0,
			  "RFKILL_NAME=%s\nRFKILL_TYPE=%s\nRFKILL_INDEX=%u\n"
			  "RFKILL_STATE=%d\nRFKILL_HW_BLOCK_REASON=0x%x\n",
			  r.name, rfkill_type_name(r.type), r.idx,
			  rfkill_state_of(&r), r.hard_block_reasons);
}

static long rf_store_soft(struct pfs_node *n, const char *buf, long len)
{
	int v = wl_sysfs_bool(buf, len), r;

	if (v < 0)
		return v;
	r = wl_sysfs_rfkill_set_soft((uint32_t)n->arg2, v);
	return r < 0 ? r : len;
}

static long rf_store_state(struct pfs_node *n, const char *buf, long len)
{
	int v = wl_sysfs_bool(buf, len), r;

	if (v < 0)
		return v;
	/* 1 = unblocked, 0 = blocked: the opposite of `soft' */
	r = wl_sysfs_rfkill_set_soft((uint32_t)n->arg2, !v);
	return r < 0 ? r : len;
}

enum { RF_DEVICE = 9, RF_SUBSYSTEM = 10, RF_N = 11 };

static const struct wl_sysfs_entry rf_tab[RF_N] = {
	{ "name", PFS_FILE, rf_show_name, NULL },
	{ "type", PFS_FILE, rf_show_type, NULL },
	{ "index", PFS_FILE, rf_show_index, NULL },
	{ "persistent", PFS_FILE, rf_show_persistent, NULL },
	{ "soft", PFS_FILE, rf_show_soft, rf_store_soft },
	{ "hard", PFS_FILE, rf_show_hard, NULL },
	{ "state", PFS_FILE, rf_show_state, rf_store_state },
	{ "hard_block_reasons", PFS_FILE, rf_show_reasons, NULL },
	{ "uevent", PFS_FILE, rf_show_uevent, NULL },
	{ "device", PFS_LINK, NULL, NULL },
	{ "subsystem", PFS_LINK, NULL, NULL },
};

/* The wiphy a switch belongs to: its name, or -ENOENT. */
static int rf_wiphy(uint32_t idx, char *name, size_t cap)
{
	struct wl_sysfs_rfkill r;

	/* snapshot first, then the wiphys: never both locks at once */
	if (wl_sysfs_rfkill_by_idx(idx, &r) || !r.parent)
		return -ENOENT;
	return wl_sysfs_wiphy_of_device(r.parent, name, cap);
}

static int rf_present(struct pfs_node *dir, int i)
{
	char phy[WL_SYSFS_NAME];

	if (i != RF_DEVICE)
		return 1;
	return !rf_wiphy((uint32_t)dir->arg2, phy, sizeof(phy));
}

static int rf_list(struct pfs_node *dir, unsigned *cursor, char *name,
		   long cap, int *type)
{
	return wl_sysfs_list(rf_tab, RF_N, rf_present, dir, cursor, name, cap,
			     type);
}

static struct pfs_node *rf_lookup(struct pfs_node *dir, const char *name)
{
	int i = wl_sysfs_find(rf_tab, RF_N, name);
	struct wl_sysfs_rfkill r;
	char phy[WL_SYSFS_NAME];
	struct pfs_node *n;

	if (i < 0 || wl_sysfs_rfkill_by_idx((uint32_t)dir->arg2, &r))
		return NULL;
	if (i == RF_DEVICE && rf_wiphy((uint32_t)dir->arg2, phy, sizeof(phy)))
		return NULL;
	n = wl_sysfs_node(dir, &rf_tab[i]);
	if (!n)
		return NULL;
	if (i == RF_DEVICE)
		ksnprintf(n->link, sizeof(n->link), "/sys/class/ieee80211/%s",
			  phy);
	else if (i == RF_SUBSYSTEM)
		ksnprintf(n->link, sizeof(n->link), "/sys/class/rfkill");
	return n;
}

static int class_rf_list(struct pfs_node *dir, unsigned *cursor, char *name,
			 long cap, int *type)
{
	struct wl_sysfs_rfkill r;

	(void)dir;
	if (wl_sysfs_rfkill_next(*cursor, &r))
		return 0;
	ksnprintf(name, (size_t)cap, "rfkill%u", r.idx);
	*type = DT_DIR;
	*cursor = r.idx + 1;
	return 1;
}

static struct pfs_node *class_rf_lookup(struct pfs_node *dir, const char *name)
{
	struct wl_sysfs_rfkill r;
	struct pfs_node *n;
	uint32_t idx = 0;
	const char *p = name + 6;

	if (kstrncmp(name, "rfkill", 6) || !*p || (*p == '0' && p[1]))
		return NULL;
	for (; *p; p++) {
		if (*p < '0' || *p > '9' || idx > 0x0FFFFFFF)
			return NULL;
		idx = idx * 10 + (uint32_t)(*p - '0');
	}
	if (wl_sysfs_rfkill_by_idx(idx, &r))
		return NULL;
	n = pfs_node_new(dir->fs, dir, name, PFS_DIR);
	if (!n)
		return NULL;
	n->arg2 = idx;
	pfs_set_dynamic(n, rf_list, rf_lookup);
	return n;
}

void wl_sysfs_init(void)
{
	struct pfs_node t;

	mm_memset(&t, 0, sizeof(t));
	t.list = class_phy_list;
	t.lookup = class_phy_lookup;
	if (!sysfs_add_node("class/ieee80211", PFS_DIR, &t))
		kprintf("cfg80211: no /sys/class/ieee80211\n");
	mm_memset(&t, 0, sizeof(t));
	t.list = class_rf_list;
	t.lookup = class_rf_lookup;
	if (!sysfs_add_node("class/rfkill", PFS_DIR, &t))
		kprintf("rfkill: no /sys/class/rfkill\n");
}
