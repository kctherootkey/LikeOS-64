/* LikeOS wireless compat layer -- the smaller interfaces drivers touch:
 * CRCs, random numbers, UUIDs, sorting and searching, moving averages,
 * notifier chains, static keys, ACPI methods, DMI, firmware loading, and
 * the facilities this system does not have (debugfs, hwmon, thermal
 * zones, LEDs, device core dumps, relay channels, tracepoints) as no-op
 * but type-correct stand-ins.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_MISC_H
#define WL_MISC_H

#include <wl/types.h>
#include <wl/bitops.h>
#include <wl/byteorder.h>
#include <wl/string.h>
#include <wl/slab.h>
#include <wl/device.h>
#include <wl/jiffies.h>

/* ---- CRCs (wl_crc.c) ---- */
u32 crc32_le(u32 crc, const void *p, size_t len);
u32 crc32_be(u32 crc, const void *p, size_t len);
u32 __crc32c_le(u32 crc, const void *p, size_t len);
#define crc32(seed, data, len) crc32_le((seed), (data), (len))
#define crc32c(seed, data, len) __crc32c_le((seed), (data), (len))
#define ether_crc_le(len, data) crc32_le(~0U, (data), (len))
#define ether_crc(len, data) crc32_be(~0U, (data), (len))
u16 crc_ccitt(u16 crc, const u8 *buffer, size_t len);
u16 crc_ccitt_false(u16 crc, const u8 *buffer, size_t len);
u16 crc_itu_t(u16 crc, const u8 *buffer, size_t len);
u16 crc16(u16 crc, const u8 *buffer, size_t len);
u8 crc7_be(u8 crc, const u8 *buffer, size_t len);
#define CRC8_TABLE_SIZE 256
#define DECLARE_CRC8_TABLE(_table) static u8 _table[CRC8_TABLE_SIZE]
#define CRC8_INIT_VALUE 0xFF
#define CRC8_GOOD_VALUE(_table) (_table[0xFF])
void crc8_populate_msb(u8 table[CRC8_TABLE_SIZE], u8 polynomial);
void crc8_populate_lsb(u8 table[CRC8_TABLE_SIZE], u8 polynomial);
u8 crc8(const u8 table[CRC8_TABLE_SIZE], const u8 *pdata, size_t nbytes,
	u8 crc);
static inline u16 crc_itu_t_byte(u16 crc, const u8 data)
{
	return crc_itu_t(crc, &data, 1);
}

/* ---- random numbers (kernel/dev/rand) ---- */
static inline void get_random_bytes(void *buf, size_t len)
{
	random_get_bytes(buf, len, 0);
}
#define get_random_u32() random_u32()
#define get_random_u64() random_u64()
#define get_random_long() ((unsigned long)random_u64())
#define get_random_u16() ((u16)random_u32())
#define get_random_u8() ((u8)random_u32())
#define prandom_u32() random_u32()
#define get_random_int() random_u32()
static inline u32 get_random_u32_below(u32 ceil)
{
	return ceil ? (u32)(((u64)random_u32() * ceil) >> 32) : 0;
}
#define prandom_u32_max(ceil) get_random_u32_below(ceil)
static inline u32 get_random_u32_inclusive(u32 floor, u32 ceil)
{
	return floor + get_random_u32_below(ceil - floor + 1);
}
#define get_random_u32_above(floor) ((floor) + 1 + get_random_u32_below(~(u32)0 - (floor)))
#define prandom_bytes(buf, len) get_random_bytes(buf, len)
#define get_random_bytes_wait(buf, len) (get_random_bytes(buf, len), 0)
#define netdev_rss_key_fill(buf, len) get_random_bytes((buf), (len))

/* ---- UUID / GUID ---- */
typedef struct {
	u8 b[16];
} guid_t;
typedef struct {
	u8 b[16];
} uuid_t;
#define GUID_INIT(a, _b, c, d0, d1, d2, d3, d4, d5, d6, d7)              \
	((guid_t){ { (a) & 0xff, ((a) >> 8) & 0xff, ((a) >> 16) & 0xff, \
		     ((a) >> 24) & 0xff, (_b) & 0xff, ((_b) >> 8) & 0xff, \
		     (c) & 0xff, ((c) >> 8) & 0xff, (d0), (d1), (d2),   \
		     (d3), (d4), (d5), (d6), (d7) } })
#define UUID_INIT(a, _b, c, d0, d1, d2, d3, d4, d5, d6, d7)              \
	((uuid_t){ { ((a) >> 24) & 0xff, ((a) >> 16) & 0xff,             \
		     ((a) >> 8) & 0xff, (a) & 0xff, ((_b) >> 8) & 0xff,  \
		     (_b) & 0xff, ((c) >> 8) & 0xff, (c) & 0xff, (d0),   \
		     (d1), (d2), (d3), (d4), (d5), (d6), (d7) } })
#define UUID_SIZE 16
#define UUID_STRING_LEN 36
static inline bool guid_equal(const guid_t *a, const guid_t *b)
{
	return kmemcmp(a, b, sizeof(guid_t)) == 0;
}
static inline void guid_copy(guid_t *dst, const guid_t *src)
{
	kmemcpy(dst, src, sizeof(guid_t));
}
static inline bool uuid_equal(const uuid_t *a, const uuid_t *b)
{
	return kmemcmp(a, b, sizeof(uuid_t)) == 0;
}
static inline bool guid_is_null(const guid_t *g)
{
	static const guid_t z;

	return guid_equal(g, &z);
}
int guid_parse(const char *uuid, guid_t *u);
int uuid_parse(const char *uuid, uuid_t *u);

/* ---- sort, search ---- */
void wl_sort(void *base, size_t num, size_t size,
	     int (*cmp)(const void *, const void *),
	     void (*swap_fn)(void *, void *, int));
void wl_sort_r(void *base, size_t num, size_t size,
	       int (*cmp)(const void *, const void *, const void *),
	       void (*swap_fn)(void *, void *, int), const void *priv);
void *wl_bsearch(const void *key, const void *base, size_t num, size_t size,
		 int (*cmp)(const void *key, const void *elt));
#define sort(b, n, s, c, sw) wl_sort((b), (n), (s), (c), (sw))
#define sort_r(b, n, s, c, sw, p) wl_sort_r((b), (n), (s), (c), (sw), (p))
#define bsearch(k, b, n, s, c) wl_bsearch((k), (b), (n), (s), (c))

/* ---- exponentially weighted moving averages (average.h) ---- */
#define DECLARE_EWMA(name, _precision, _weight_rcp)                      \
	struct ewma_##name {                                             \
		unsigned long internal;                                  \
	};                                                               \
	static inline void ewma_##name##_init(struct ewma_##name *e)     \
	{                                                                \
		BUILD_BUG_ON(!__builtin_constant_p(_precision));         \
		BUILD_BUG_ON(!__builtin_constant_p(_weight_rcp));        \
		BUILD_BUG_ON((_precision) > 30);                         \
		BUILD_BUG_ON_NOT_POWER_OF_2(_weight_rcp);                \
		e->internal = 0;                                         \
	}                                                                \
	static inline unsigned long ewma_##name##_read(struct ewma_##name *e) \
	{                                                                \
		return e->internal >> (_precision);                      \
	}                                                                \
	static inline void ewma_##name##_add(struct ewma_##name *e,      \
					     unsigned long val)          \
	{                                                                \
		unsigned long internal = READ_ONCE(e->internal);         \
		unsigned long weight_rcp = ilog2(_weight_rcp);           \
		unsigned long precision = _precision;                    \
		WRITE_ONCE(e->internal,                                  \
			   internal ? (((internal << weight_rcp) - internal) + \
				       (val << precision)) >> weight_rcp : \
				      (val << precision));               \
	}

/* ---- CORDIC (cordic.h; wl_core.c) ---- */
#define CORDIC_ANGLE_GEN 39797
#define CORDIC_PRECISION_SHIFT 16
#define CORDIC_NUM_ITER (CORDIC_PRECISION_SHIFT + 2)
#define CORDIC_FIXED(X) ((s32)((X) << CORDIC_PRECISION_SHIFT))
#define CORDIC_FLOAT(X) (((X) >= 0) ? ((((X) >> (CORDIC_PRECISION_SHIFT - 1)) + 1) >> 1) : -((((-(X)) >> (CORDIC_PRECISION_SHIFT - 1)) + 1) >> 1))
struct cordic_iq {
	s32 i;
	s32 q;
};
struct cordic_iq cordic_calc_iq(s32 theta);

/* ---- notifier chains ---- */
struct notifier_block {
	int (*notifier_call)(struct notifier_block *nb, unsigned long action,
			     void *data);
	struct notifier_block *next;
	int priority;
};
struct blocking_notifier_head {
	struct mutex lock;
	struct notifier_block *head;
};
struct atomic_notifier_head {
	spinlock_t lock;
	struct notifier_block *head;
};
#define NOTIFY_DONE 0x0000
#define NOTIFY_OK 0x0001
#define NOTIFY_STOP_MASK 0x8000
#define NOTIFY_BAD (NOTIFY_STOP_MASK | 0x0002)
#define NOTIFY_STOP (NOTIFY_OK | NOTIFY_STOP_MASK)
#define BLOCKING_NOTIFIER_INIT(name) { .lock = MUTEX_INITIALIZER(#name), .head = NULL }
#define BLOCKING_NOTIFIER_HEAD(name) struct blocking_notifier_head name = BLOCKING_NOTIFIER_INIT(name)
#define ATOMIC_NOTIFIER_HEAD(name) struct atomic_notifier_head name = { .lock = SPINLOCK_INIT(#name), .head = NULL }
int blocking_notifier_chain_register(struct blocking_notifier_head *nh,
				     struct notifier_block *nb);
int blocking_notifier_chain_unregister(struct blocking_notifier_head *nh,
				       struct notifier_block *nb);
int blocking_notifier_call_chain(struct blocking_notifier_head *nh,
				 unsigned long val, void *v);
int atomic_notifier_chain_register(struct atomic_notifier_head *nh,
				   struct notifier_block *nb);
int atomic_notifier_chain_unregister(struct atomic_notifier_head *nh,
				     struct notifier_block *nb);
int atomic_notifier_call_chain(struct atomic_notifier_head *nh,
			       unsigned long val, void *v);
static inline int notifier_from_errno(int err)
{
	return err ? (NOTIFY_STOP_MASK | (NOTIFY_OK - err)) : NOTIFY_OK;
}
static inline int notifier_to_errno(int ret)
{
	ret &= ~NOTIFY_STOP_MASK;
	return ret > NOTIFY_OK ? NOTIFY_OK - ret : 0;
}
#define register_reboot_notifier(nb) ((void)(nb), 0)
#define unregister_reboot_notifier(nb) ((void)(nb), 0)
#define register_pm_notifier(nb) ((void)(nb), 0)
#define unregister_pm_notifier(nb) ((void)(nb), 0)
/* IPv4 address notifiers (the kernel's, kernel/net/netdevice.h): a
 * driver's notifier gets NETDEV_UP/NETDEV_DOWN with a struct in_ifaddr
 * (address and mask in network byte order), in process context with the
 * rtnl lock held.  WL_INETADDR_NOTIFIER tells drivers that built this
 * only under CONFIG_INET that it exists. */
#define WL_INETADDR_NOTIFIER 1
struct in_device {
	struct net_device *dev;
};
struct in_ifaddr {
	struct in_device *ifa_dev;
	__be32 ifa_local;
	__be32 ifa_address;
	__be32 ifa_mask;
};
int wl_register_inetaddr_notifier(struct notifier_block *nb);
int wl_unregister_inetaddr_notifier(struct notifier_block *nb);
#define register_inetaddr_notifier(nb) wl_register_inetaddr_notifier(nb)
#define unregister_inetaddr_notifier(nb) wl_unregister_inetaddr_notifier(nb)
#define register_inet6addr_notifier(nb) ((void)(nb), 0)
#define unregister_inet6addr_notifier(nb) ((void)(nb), 0)
#define PM_HIBERNATION_PREPARE 0x0001
#define PM_POST_HIBERNATION 0x0002
#define PM_SUSPEND_PREPARE 0x0003
#define PM_POST_SUSPEND 0x0004
#define PM_RESTORE_PREPARE 0x0005
#define PM_POST_RESTORE 0x0006

/* ---- static keys: plain flags ---- */
struct static_key {
	atomic_t enabled;
};
struct static_key_true {
	struct static_key key;
};
struct static_key_false {
	struct static_key key;
};
#define DEFINE_STATIC_KEY_TRUE(name) struct static_key_true name = { { ATOMIC_INIT(1) } }
#define DEFINE_STATIC_KEY_FALSE(name) struct static_key_false name = { { ATOMIC_INIT(0) } }
#define DECLARE_STATIC_KEY_FALSE(name) extern struct static_key_false name
#define DECLARE_STATIC_KEY_TRUE(name) extern struct static_key_true name
#define static_branch_likely(x) (atomic_read(&(x)->key.enabled) > 0)
#define static_branch_unlikely(x) (atomic_read(&(x)->key.enabled) > 0)
#define static_branch_enable(x) atomic_set(&(x)->key.enabled, 1)
#define static_branch_disable(x) atomic_set(&(x)->key.enabled, 0)
#define static_branch_inc(x) atomic_inc(&(x)->key.enabled)
#define static_branch_dec(x) atomic_dec(&(x)->key.enabled)
#define static_key_enabled(x) (atomic_read(&(x)->key.enabled) > 0)

/* ---- memory totals (si_meminfo) ---- */
struct sysinfo {
	unsigned long totalram;
	unsigned long freeram;
	unsigned int mem_unit;
};
void si_meminfo(struct sysinfo *si); /* wl_core.c */

/* ---- ACPI (wl_acpi.c, over the LikeOS ACPI device layer) ---- */
typedef void *acpi_handle;
typedef u32 acpi_status;
typedef u64 acpi_size;
typedef char *acpi_string;
typedef u32 acpi_object_type;
#define AE_OK ((acpi_status)0x0000)
#define AE_ERROR ((acpi_status)0x0001)
#define AE_NO_MEMORY ((acpi_status)0x0004)
#define AE_NOT_FOUND ((acpi_status)0x0005)
#define AE_TYPE ((acpi_status)0x000D)
#define AE_BAD_PARAMETER ((acpi_status)0x1001)
#define AE_NOT_EXIST ((acpi_status)0x0006)
/* The ACPI headers' truth values (drivers use them in plain code too). */
#ifndef TRUE
#define TRUE (1 == 1)
#endif
#ifndef FALSE
#define FALSE (1 == 0)
#endif
#define ACPI_SUCCESS(s) ((s) == AE_OK)
#define ACPI_FAILURE(s) ((s) != AE_OK)
#define ACPI_ALLOCATE_BUFFER ((acpi_size)-1)
#define ACPI_TYPE_ANY 0x00
#define ACPI_TYPE_INTEGER 0x01
#define ACPI_TYPE_STRING 0x02
#define ACPI_TYPE_BUFFER 0x03
#define ACPI_TYPE_PACKAGE 0x04
#define ACPI_TYPE_LOCAL_REFERENCE 0x14
#define ACPI_FREE(p) wl_kfree(p)
union acpi_object {
	acpi_object_type type;
	struct {
		acpi_object_type type;
		u64 value;
	} integer;
	struct {
		acpi_object_type type;
		u32 length;
		char *pointer;
	} string;
	struct {
		acpi_object_type type;
		u32 length;
		u8 *pointer;
	} buffer;
	struct {
		acpi_object_type type;
		u32 count;
		union acpi_object *elements;
	} package;
	struct {
		acpi_object_type type;
		acpi_object_type actual_type;
		acpi_handle handle;
	} reference;
};
struct acpi_object_list {
	u32 count;
	union acpi_object *pointer;
};
struct acpi_buffer {
	acpi_size length;
	void *pointer;
};
struct acpi_device;
extern int acpi_disabled;
#define ACPI_HANDLE(dev) ((acpi_handle)((dev) ? (dev)->wl_acpi_handle : NULL))
#define has_acpi_companion(dev) (ACPI_HANDLE(dev) != NULL)
#define ACPI_COMPANION(dev) ((struct acpi_device *)NULL)
#define ACPI_PTR(p) (p)
/* Device notifications (Notify on the device's ACPI node) are not
 * delivered to drivers here: installing a handler succeeds and it is
 * never called (the driver keeps the values it read at start). */
#define ACPI_SYSTEM_NOTIFY 0x1
#define ACPI_DEVICE_NOTIFY 0x2
#define ACPI_ALL_NOTIFY (ACPI_SYSTEM_NOTIFY | ACPI_DEVICE_NOTIFY)
typedef void (*acpi_notify_handler)(acpi_handle handle, u32 event,
				    void *context);
static inline acpi_status acpi_install_notify_handler(acpi_handle handle,
						      u32 type,
						      acpi_notify_handler h,
						      void *context)
{
	(void)type;
	(void)h;
	(void)context;
	return handle ? AE_OK : AE_BAD_PARAMETER;
}
static inline acpi_status acpi_remove_notify_handler(acpi_handle handle,
						     u32 type,
						     acpi_notify_handler h)
{
	(void)handle;
	(void)type;
	(void)h;
	return AE_OK;
}
/* Evaluate `pathname' under `handle' (NULL handle: absolute path).  With
 * ret->length == ACPI_ALLOCATE_BUFFER the result is one allocation the
 * caller frees with ACPI_FREE (kfree). */
acpi_status acpi_evaluate_object(acpi_handle handle, acpi_string pathname,
				 struct acpi_object_list *args,
				 struct acpi_buffer *ret);
acpi_status acpi_evaluate_object_typed(acpi_handle handle,
				       acpi_string pathname,
				       struct acpi_object_list *args,
				       struct acpi_buffer *ret,
				       acpi_object_type type);
acpi_status wl_acpi_evaluate_integer(acpi_handle handle, acpi_string pathname,
				     struct acpi_object_list *args,
				     unsigned long long *data);
#define acpi_evaluate_integer(h, p, a, d) wl_acpi_evaluate_integer((h), (p), (a), (d))
acpi_status acpi_get_handle(acpi_handle parent, acpi_string pathname,
			    acpi_handle *ret);
bool wl_acpi_has_method(acpi_handle handle, char *name);
#define acpi_has_method(h, n) wl_acpi_has_method((h), (n))
union acpi_object *wl_acpi_evaluate_dsm(acpi_handle handle,
					const guid_t *guid, u64 rev, u64 func,
					union acpi_object *argv4);
#define acpi_evaluate_dsm(h, g, r, f, a) wl_acpi_evaluate_dsm((h), (g), (r), (f), (a))
static inline union acpi_object *
wl_acpi_evaluate_dsm_typed(acpi_handle handle, const guid_t *guid, u64 rev,
			u64 func, union acpi_object *argv4,
			acpi_object_type type)
{
	union acpi_object *obj = wl_acpi_evaluate_dsm(handle, guid, rev, func,
						      argv4);

	if (obj && obj->type != type) {
		ACPI_FREE(obj);
		obj = NULL;
	}
	return obj;
}
#define acpi_evaluate_dsm_typed(h, g, r, f, a, t) wl_acpi_evaluate_dsm_typed((h), (g), (r), (f), (a), (t))
bool wl_acpi_check_dsm(acpi_handle handle, const guid_t *guid, u64 rev,
		       u64 funcs);
#define acpi_check_dsm(h, g, r, f) wl_acpi_check_dsm((h), (g), (r), (f))
#define acpi_handle_debug(h, fmt, ...) pr_debug(fmt, ##__VA_ARGS__)
#define acpi_handle_info(h, fmt, ...) pr_info(fmt, ##__VA_ARGS__)
#define acpi_handle_warn(h, fmt, ...) pr_warn(fmt, ##__VA_ARGS__)
#define acpi_handle_err(h, fmt, ...) pr_err(fmt, ##__VA_ARGS__)
#define acpi_format_exception(s) "ACPI error"

/* ---- DMI ---- */
static inline bool dmi_match(enum dmi_field f, const char *str)
{
	const char *info = dmi_get_system_info(f);

	return info && str && kstrcmp(info, str) == 0;
}
static inline int dmi_check_system(const struct dmi_system_id *list)
{
	int count = 0;

	for (const struct dmi_system_id *d = list; d && d->matches[0].slot;
	     d++)
		if (dmi_matches(d))
			count++;
	return count;
}
#define DMI_OEM_STRING DMI_NONE

/* ---- firmware (kernel/ke/firmware.h has the loader itself) ---- */
#define firmware_request_cache(dev, name) ((void)(dev), 0)
#define FW_ACTION_UEVENT 1
#define FW_ACTION_NOUEVENT 0

/* ---- facilities that do not exist here ---- */
/* debugfs: every create "fails" quietly with an error pointer the
 * conventional helpers accept. */
struct dentry;
/* Never instantiated (no debugfs file is ever created); handlers that
 * take one compile. */
struct file {
	void *private_data;
	unsigned int f_flags;
	loff_t f_pos;
};
struct inode;
struct seq_file {
	char *buf;
	size_t size;
	size_t count;
	void *private;
};
struct file_operations {
	struct module *owner;
	int (*open)(struct inode *, struct file *);
	ssize_t (*read)(struct file *, char __user *, size_t, loff_t *);
	ssize_t (*write)(struct file *, const char __user *, size_t, loff_t *);
	int (*release)(struct inode *, struct file *);
	loff_t (*llseek)(struct file *, loff_t, int);
	unsigned int (*poll)(struct file *, void *);
	long (*unlocked_ioctl)(struct file *, unsigned int, unsigned long);
	int (*mmap)(struct file *, void *);
};
struct debugfs_blob_wrapper {
	void *data;
	unsigned long size;
};
struct debugfs_regset32;
#define WL_NO_DENTRY ((struct dentry *)ERR_PTR(-ENODEV))
#define debugfs_create_dir(name, parent) WL_NO_DENTRY
#define debugfs_create_file(name, mode, parent, data, fops) ((void)(fops), WL_NO_DENTRY)
#define debugfs_create_file_unsafe(name, mode, parent, data, fops) WL_NO_DENTRY
#define debugfs_create_file_size(name, mode, parent, data, fops, sz) WL_NO_DENTRY
#define debugfs_create_symlink(name, parent, target) WL_NO_DENTRY
#define debugfs_create_blob(name, mode, parent, blob) WL_NO_DENTRY
#define debugfs_lookup(name, parent) ((struct dentry *)NULL)
#define debugfs_create_u8(n, m, p, v) do { (void)(v); } while (0)
#define debugfs_create_u16(n, m, p, v) do { (void)(v); } while (0)
#define debugfs_create_u32(n, m, p, v) do { (void)(v); } while (0)
#define debugfs_create_u64(n, m, p, v) do { (void)(v); } while (0)
#define debugfs_create_x8(n, m, p, v) do { (void)(v); } while (0)
#define debugfs_create_x16(n, m, p, v) do { (void)(v); } while (0)
#define debugfs_create_x32(n, m, p, v) do { (void)(v); } while (0)
#define debugfs_create_x64(n, m, p, v) do { (void)(v); } while (0)
#define debugfs_create_bool(n, m, p, v) do { (void)(v); } while (0)
#define debugfs_create_atomic_t(n, m, p, v) do { (void)(v); } while (0)
#define debugfs_create_ulong(n, m, p, v) do { (void)(v); } while (0)
#define debugfs_create_size_t(n, m, p, v) do { (void)(v); } while (0)
#define debugfs_create_regset32(n, m, p, r) do { (void)(r); } while (0)
#define debugfs_create_devm_seqfile(dev, n, p, f) do { (void)(f); } while (0)
#define debugfs_remove(d) do { (void)(d); } while (0)
#define debugfs_remove_recursive(d) do { (void)(d); } while (0)
#define debugfs_lookup_and_remove(n, p) do { (void)(n); } while (0)
#define debugfs_initialized() 0
#define DEFINE_SHOW_ATTRIBUTE(name)                                      \
	static const struct file_operations name##_fops __maybe_unused = { .owner = NULL }
/* the accessors stay in use (no unused-function warnings) */
#define DEFINE_DEBUGFS_ATTRIBUTE(fops, get, set, fmt)                    \
	static int (*const fops##_wl_get)(void *, u64 *) __maybe_unused = (get); \
	static int (*const fops##_wl_set)(void *, u64) __maybe_unused = (set); \
	static const struct file_operations fops __maybe_unused = { .owner = NULL }
#define DEFINE_SIMPLE_ATTRIBUTE(fops, get, set, fmt)                     \
	DEFINE_DEBUGFS_ATTRIBUTE(fops, get, set, fmt)
#define simple_open NULL
#define simple_read_from_buffer(to, count, ppos, from, avail) ((ssize_t)0)
#define simple_write_to_buffer(to, avail, ppos, from, count) ((ssize_t)-EINVAL)
#define default_llseek NULL
#define no_llseek NULL
#define noop_llseek NULL
/* Never reached (no debugfs file exists); the arguments count as used. */
static inline void wl_seq_printf(const void *m, const char *fmt, ...)
{
	(void)m;
	(void)fmt;
}
#define seq_printf(m, fmt, ...) wl_seq_printf((m), (fmt), ##__VA_ARGS__)
#define seq_puts(m, s) do { (void)(m); } while (0)
#define seq_putc(m, c) do { (void)(m); } while (0)
#define seq_write(m, d, l) ((void)(m), 0)
#define seq_lseek NULL
#define seq_read NULL
#define single_open(f, show, data) ((void)(f), -ENODEV)
#define single_release NULL
#define file_inode(f) ((struct inode *)NULL)

/* PTP hardware clocks: no clock subsystem here; registering one gives
 * NULL ("not available"), which drivers handle as optional. */
struct ptp_clock;
#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME 0
#endif
struct system_device_crosststamp {
	ktime_t device;
	ktime_t sys_realtime;
	ktime_t sys_monoraw;
	ktime_t sys_systime;
	int clock_id;
};
struct ptp_clock_info {
	struct module *owner;
	char name[32];
	s32 max_adj;
	int (*adjfine)(struct ptp_clock_info *, long);
	int (*adjtime)(struct ptp_clock_info *, s64);
	int (*gettime64)(struct ptp_clock_info *, struct timespec64 *);
	int (*settime64)(struct ptp_clock_info *, const struct timespec64 *);
	int (*getcrosststamp)(struct ptp_clock_info *,
			      struct system_device_crosststamp *);
};
static inline struct ptp_clock *ptp_clock_register(struct ptp_clock_info *info,
						   struct device *parent)
{
	(void)info;
	(void)parent;
	return NULL;
}
static inline int ptp_clock_unregister(struct ptp_clock *ptp)
{
	(void)ptp;
	return 0;
}
static inline int ptp_clock_index(struct ptp_clock *ptp)
{
	(void)ptp;
	return -1;
}

/* hwmon / thermal: not registered. */
enum hwmon_sensor_types {
	hwmon_chip,
	hwmon_temp,
	hwmon_in,
	hwmon_curr,
	hwmon_power,
	hwmon_energy,
	hwmon_humidity,
	hwmon_fan,
	hwmon_pwm,
};
#define hwmon_temp_input 0
#define HWMON_T_INPUT 0x1
#define HWMON_T_CRIT 0x2
#define HWMON_CHANNEL_INFO(stype, ...) NULL
struct hwmon_ops {
	int visible;
	void *is_visible, *read, *write;
};
struct hwmon_channel_info;
struct hwmon_chip_info {
	const struct hwmon_ops *ops;
	const struct hwmon_channel_info *const *info;
};
#define devm_hwmon_device_register_with_groups(dev, n, d, g)             \
	((void)(g), (struct device *)ERR_PTR(-ENODEV))
#define devm_hwmon_device_register_with_info(dev, n, d, c, g)            \
	((void)(c), (void)(g), (struct device *)ERR_PTR(-ENODEV))
#define hwmon_device_register_with_groups(dev, n, d, g)                  \
	((void)(g), (struct device *)ERR_PTR(-ENODEV))
#define hwmon_device_unregister(d) do { (void)(d); } while (0)
/* hwmon sysfs attributes: the structures exist (drivers fill attribute
 * groups), nothing registers them. */
struct sensor_device_attribute {
	struct device_attribute dev_attr;
	int index;
};
#define to_sensor_dev_attr(_dev_attr)                                    \
	container_of(_dev_attr, struct sensor_device_attribute, dev_attr)
#define SENSOR_ATTR(_name, _mode, _show, _store, _index)                 \
	{ .dev_attr = __ATTR(_name, _mode, _show, _store), .index = _index }
#define SENSOR_DEVICE_ATTR(_name, _mode, _show, _store, _index)          \
	struct sensor_device_attribute __maybe_unused sensor_dev_attr_##_name = \
		SENSOR_ATTR(_name, _mode, _show, _store, _index)
#define SENSOR_DEVICE_ATTR_RO(_name, _func, _index)                      \
	SENSOR_DEVICE_ATTR(_name, 0444, _func##_show, NULL, _index)
#define SENSOR_DEVICE_ATTR_RW(_name, _func, _index)                      \
	SENSOR_DEVICE_ATTR(_name, 0644, _func##_show, _func##_store, _index)
#define SENSOR_DEVICE_ATTR_WO(_name, _func, _index)                      \
	SENSOR_DEVICE_ATTR(_name, 0200, NULL, _func##_store, _index)
struct thermal_zone_device;
struct thermal_cooling_device {
	int id;
	void *devdata;
	struct device device;
};
struct thermal_trip {
	int temperature;
	int hysteresis;
	int type;
	u8 flags;
	void *priv;
};
struct thermal_zone_device_ops {
	int (*get_temp)(struct thermal_zone_device *, int *);
	int (*set_trip_temp)(struct thermal_zone_device *, const struct thermal_trip *, int);
	int (*change_mode)(struct thermal_zone_device *, int);
};
struct thermal_cooling_device_ops {
	int (*get_max_state)(struct thermal_cooling_device *, unsigned long *);
	int (*get_cur_state)(struct thermal_cooling_device *, unsigned long *);
	int (*set_cur_state)(struct thermal_cooling_device *, unsigned long);
};
#define THERMAL_TRIP_PASSIVE 2
#define THERMAL_TRIP_FLAG_RW_TEMP 1
#define THERMAL_TEMP_INVALID (-274000)
#define THERMAL_DEVICE_ENABLED 1
#define THERMAL_DEVICE_DISABLED 0
#define thermal_zone_device_register_with_trips(...) ERR_PTR(-ENODEV)
#define thermal_zone_device_unregister(t) do { (void)(t); } while (0)
#define thermal_zone_device_enable(t) ((void)(t), 0)
#define thermal_zone_device_disable(t) ((void)(t), 0)
#define thermal_zone_device_update(t, e) do { (void)(t); } while (0)
#define thermal_zone_device_priv(t) ((void *)NULL)
#define thermal_cooling_device_register(n, d, o)                         \
	((void)(o), (struct thermal_cooling_device *)ERR_PTR(-ENODEV))
#define thermal_cooling_device_unregister(c) do { (void)(c); } while (0)
#define devm_thermal_of_zone_register(dev, id, data, ops)                \
	((void)(ops), (struct thermal_zone_device *)ERR_PTR(-ENODEV))
#define devm_thermal_of_zone_unregister(dev, tz)                         \
	do { (void)(dev); (void)(tz); } while (0)
#define THERMAL_EVENT_UNSPECIFIED 0
#define THERMAL_MAX_TRIPS 12

/* LEDs: registered nowhere; the trigger calls do nothing. */
enum led_brightness {
	LED_OFF = 0,
	LED_ON = 1,
	LED_HALF = 127,
	LED_FULL = 255,
};
struct led_classdev {
	const char *name;
	unsigned int brightness;
	unsigned int max_brightness;
	int flags;
	void (*brightness_set)(struct led_classdev *, enum led_brightness);
	int (*brightness_set_blocking)(struct led_classdev *, enum led_brightness);
	enum led_brightness (*brightness_get)(struct led_classdev *);
	int (*blink_set)(struct led_classdev *, unsigned long *, unsigned long *);
	const char *default_trigger;
	struct device *dev;
};
struct led_trigger {
	const char *name;
};
#define led_classdev_register(parent, led) ((void)(led), 0)
#define devm_led_classdev_register(parent, led) ((void)(led), 0)
#define led_classdev_unregister(led) do { (void)(led); } while (0)
#define led_trigger_event(t, b) do { (void)(t); } while (0)
#define led_trigger_blink(t, on, off) do { (void)(t); } while (0)
#define led_trigger_blink_oneshot(t, on, off, inv) do { (void)(t); } while (0)
#define led_trigger_register_simple(name, tp) do { *(tp) = NULL; } while (0)
#define led_trigger_unregister_simple(t) do { (void)(t); } while (0)
#define led_set_brightness(led, b) do { (void)(led); } while (0)
#define LED_CORE_SUSPENDRESUME 0

/* Device core dumps: dropped (the memory is freed as the API promises);
 * the scatter-list form logs the size (wl/scatterlist.h). */
#define dev_coredumpv(dev, data, len, gfp) wl_kfree(data)
#define dev_coredumpm(dev, owner, data, datalen, gfp, read, free) ((free)(data))
#define dev_coredumpsg(dev, table, datalen, gfp)                         \
	wl_dev_coredumpsg((dev), (table), (datalen))

/* Relay channels and trace points: none. */
struct rchan;
#define relay_open(...) ((struct rchan *)NULL)
#define relay_close(c) do { (void)(c); } while (0)
#define relay_write(c, d, l) do { (void)(c); } while (0)
#define relay_flush(c) do { (void)(c); } while (0)
#define trace_printk(fmt, ...) no_printk(fmt, ##__VA_ARGS__)

/* ---- small helpers drivers expect from kernel.h ---- */
#define system_state 1
#define SYSTEM_RUNNING 1
#define SYSTEM_BOOTING 0
#define SYSTEM_POWER_OFF 4
#define SYSTEM_RESTART 5
#define oops_in_progress 0
#define add_device_randomness(buf, len) random_add_entropy((buf), (len))
#define capable(cap) 1
#define ns_capable(ns, cap) 1
#define CAP_NET_ADMIN 12
#define CAP_SYS_ADMIN 21
#define CAP_NET_RAW 13
#define utsname() (&wl_utsname)
struct new_utsname {
	char sysname[65];
	char release[65];
	char version[65];
	char machine[65];
};
extern struct new_utsname wl_utsname;
#define fips_enabled 0
#define nospec_array_ptr(arr, idx, sz) (&(arr)[idx])
#define array_index_nospec(index, size) (index)
#define prefetch(x) __builtin_prefetch(x)
#define prefetchw(x) __builtin_prefetch(x, 1)

#endif /* WL_MISC_H */
