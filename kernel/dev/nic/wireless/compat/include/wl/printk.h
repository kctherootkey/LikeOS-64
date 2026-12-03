/* LikeOS wireless compat layer -- logging (printk.h, dev_printk.h,
 * ratelimit.h, netdev and hex dump helpers).
 *
 * Everything ends in kprintf.  A message's KERN_<level> prefix decides the
 * tag printed in front of it; debug messages (pr_debug, dev_dbg, ...) are
 * compiled to nothing unless WL_DEBUG is defined, but their arguments are
 * still type-checked.  The _ratelimited forms allow a burst of 10 messages
 * per 5 s per call site; the _once forms print once per call site.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_PRINTK_H
#define WL_PRINTK_H

#include <wl/types.h>
#include <wl/string.h>

struct device;
struct net_device;

#define KERN_SOH "\001"
#define KERN_SOH_ASCII '\001'
#define KERN_EMERG KERN_SOH "0"
#define KERN_ALERT KERN_SOH "1"
#define KERN_CRIT KERN_SOH "2"
#define KERN_ERR KERN_SOH "3"
#define KERN_WARNING KERN_SOH "4"
#define KERN_NOTICE KERN_SOH "5"
#define KERN_INFO KERN_SOH "6"
#define KERN_DEBUG KERN_SOH "7"
#define KERN_DEFAULT ""
#define KERN_CONT KERN_SOH "c"
#define LOGLEVEL_EMERG 0
#define LOGLEVEL_ALERT 1
#define LOGLEVEL_CRIT 2
#define LOGLEVEL_ERR 3
#define LOGLEVEL_WARNING 4
#define LOGLEVEL_NOTICE 5
#define LOGLEVEL_INFO 6
#define LOGLEVEL_DEBUG 7

#ifndef KBUILD_MODNAME
#define KBUILD_MODNAME "wifi"
#endif
#ifndef pr_fmt
#define pr_fmt(fmt) fmt
#endif

/* The printk of this layer: honours KERN_ levels and the %p extensions of
 * wl_vsnprintf.  Messages at KERN_DEBUG are dropped unless WL_DEBUG. */
int printk(const char *fmt, ...) __printf(1, 2);
int vprintk(const char *fmt, va_list args);
void wl_dev_printk(const char *level, const struct device *dev,
		   const char *fmt, ...) __printf(3, 4);
void wl_netdev_printk(const char *level, const struct net_device *dev,
		      const char *fmt, ...) __printf(3, 4);
void wl_dump_stack(void);
#define dump_stack() wl_dump_stack()

/* Never printed, always type-checked. */
#define no_printk(fmt, ...)                                              \
	({                                                               \
		if (0)                                                   \
			printk(fmt, ##__VA_ARGS__);                      \
		0;                                                       \
	})

/* ---- rate limiting ---- */
struct ratelimit_state {
	spinlock_t lock;
	int interval; /* jiffies */
	int burst;
	int printed;
	int missed;
	unsigned long begin;
	unsigned int flags;
};
#define DEFAULT_RATELIMIT_INTERVAL (5 * 1000)
#define DEFAULT_RATELIMIT_BURST 10
#define RATELIMIT_STATE_INIT(name, interval_init, burst_init)            \
	{                                                                \
		.lock = SPINLOCK_INIT(#name), .interval = (interval_init), \
		.burst = (burst_init)                                    \
	}
#define DEFINE_RATELIMIT_STATE(name, interval_init, burst_init)          \
	struct ratelimit_state name =                                    \
		RATELIMIT_STATE_INIT(name, interval_init, burst_init)
static inline void ratelimit_state_init(struct ratelimit_state *rs,
					int interval, int burst)
{
	kmemset(rs, 0, sizeof(*rs));
	spinlock_init(&rs->lock, "ratelimit");
	rs->interval = interval;
	rs->burst = burst;
}
/* 1: go ahead and print; 0: suppressed.  Any context. */
int ___ratelimit(struct ratelimit_state *rs, const char *func);
#define __ratelimit(state) ___ratelimit(state, __func__)
int net_ratelimit(void);
#define printk_ratelimit() net_ratelimit()

#define printk_once(fmt, ...)                                            \
	({                                                               \
		static bool __print_once;                                \
		if (!__print_once) {                                     \
			__print_once = 1;                                \
			printk(fmt, ##__VA_ARGS__);                      \
		}                                                        \
	})
#define printk_ratelimited(fmt, ...)                                     \
	({                                                               \
		static DEFINE_RATELIMIT_STATE(_rs, DEFAULT_RATELIMIT_INTERVAL, \
					      DEFAULT_RATELIMIT_BURST);  \
		if (__ratelimit(&_rs))                                   \
			printk(fmt, ##__VA_ARGS__);                      \
	})

#define pr_emerg(fmt, ...) printk(KERN_EMERG pr_fmt(fmt), ##__VA_ARGS__)
#define pr_alert(fmt, ...) printk(KERN_ALERT pr_fmt(fmt), ##__VA_ARGS__)
#define pr_crit(fmt, ...) printk(KERN_CRIT pr_fmt(fmt), ##__VA_ARGS__)
#define pr_err(fmt, ...) printk(KERN_ERR pr_fmt(fmt), ##__VA_ARGS__)
#define pr_warn(fmt, ...) printk(KERN_WARNING pr_fmt(fmt), ##__VA_ARGS__)
#define pr_warning pr_warn
#define pr_notice(fmt, ...) printk(KERN_NOTICE pr_fmt(fmt), ##__VA_ARGS__)
#define pr_info(fmt, ...) printk(KERN_INFO pr_fmt(fmt), ##__VA_ARGS__)
#define pr_cont(fmt, ...) printk(KERN_CONT fmt, ##__VA_ARGS__)
#ifdef WL_DEBUG
#define pr_debug(fmt, ...) printk(KERN_DEBUG pr_fmt(fmt), ##__VA_ARGS__)
#define pr_devel pr_debug
#else
#define pr_debug(fmt, ...) no_printk(KERN_DEBUG pr_fmt(fmt), ##__VA_ARGS__)
#define pr_devel pr_debug
#endif
#define pr_err_once(fmt, ...) printk_once(KERN_ERR pr_fmt(fmt), ##__VA_ARGS__)
#define pr_warn_once(fmt, ...) printk_once(KERN_WARNING pr_fmt(fmt), ##__VA_ARGS__)
#define pr_info_once(fmt, ...) printk_once(KERN_INFO pr_fmt(fmt), ##__VA_ARGS__)
#define pr_notice_once(fmt, ...) printk_once(KERN_NOTICE pr_fmt(fmt), ##__VA_ARGS__)
#define pr_debug_once(fmt, ...) pr_debug(fmt, ##__VA_ARGS__)
#define pr_err_ratelimited(fmt, ...) printk_ratelimited(KERN_ERR pr_fmt(fmt), ##__VA_ARGS__)
#define pr_warn_ratelimited(fmt, ...) printk_ratelimited(KERN_WARNING pr_fmt(fmt), ##__VA_ARGS__)
#define pr_info_ratelimited(fmt, ...) printk_ratelimited(KERN_INFO pr_fmt(fmt), ##__VA_ARGS__)
#define pr_notice_ratelimited(fmt, ...) printk_ratelimited(KERN_NOTICE pr_fmt(fmt), ##__VA_ARGS__)
#define pr_debug_ratelimited(fmt, ...) pr_debug(fmt, ##__VA_ARGS__)

/* ---- device messages ---- */
#define dev_printk(level, dev, fmt, ...)                                 \
	wl_dev_printk(level, dev, fmt, ##__VA_ARGS__)
#define dev_emerg(dev, fmt, ...) wl_dev_printk(KERN_EMERG, dev, fmt, ##__VA_ARGS__)
#define dev_alert(dev, fmt, ...) wl_dev_printk(KERN_ALERT, dev, fmt, ##__VA_ARGS__)
#define dev_crit(dev, fmt, ...) wl_dev_printk(KERN_CRIT, dev, fmt, ##__VA_ARGS__)
#define dev_err(dev, fmt, ...) wl_dev_printk(KERN_ERR, dev, fmt, ##__VA_ARGS__)
#define dev_warn(dev, fmt, ...) wl_dev_printk(KERN_WARNING, dev, fmt, ##__VA_ARGS__)
#define dev_notice(dev, fmt, ...) wl_dev_printk(KERN_NOTICE, dev, fmt, ##__VA_ARGS__)
#define dev_info(dev, fmt, ...) wl_dev_printk(KERN_INFO, dev, fmt, ##__VA_ARGS__)
#ifdef WL_DEBUG
#define dev_dbg(dev, fmt, ...) wl_dev_printk(KERN_DEBUG, dev, fmt, ##__VA_ARGS__)
#else
#define dev_dbg(dev, fmt, ...)                                           \
	({                                                               \
		if (0)                                                   \
			wl_dev_printk(KERN_DEBUG, dev, fmt, ##__VA_ARGS__); \
	})
#endif
#define dev_vdbg dev_dbg
#define __wl_dev_once(lvl, dev, fmt, ...)                                \
	({                                                               \
		static bool __print_once;                                \
		if (!__print_once) {                                     \
			__print_once = 1;                                \
			wl_dev_printk(lvl, dev, fmt, ##__VA_ARGS__);     \
		}                                                        \
	})
#define __wl_dev_rl(lvl, dev, fmt, ...)                                  \
	({                                                               \
		static DEFINE_RATELIMIT_STATE(_rs, DEFAULT_RATELIMIT_INTERVAL, \
					      DEFAULT_RATELIMIT_BURST);  \
		if (__ratelimit(&_rs))                                   \
			wl_dev_printk(lvl, dev, fmt, ##__VA_ARGS__);     \
	})
#define dev_err_once(dev, fmt, ...) __wl_dev_once(KERN_ERR, dev, fmt, ##__VA_ARGS__)
#define dev_warn_once(dev, fmt, ...) __wl_dev_once(KERN_WARNING, dev, fmt, ##__VA_ARGS__)
#define dev_info_once(dev, fmt, ...) __wl_dev_once(KERN_INFO, dev, fmt, ##__VA_ARGS__)
#define dev_notice_once(dev, fmt, ...) __wl_dev_once(KERN_NOTICE, dev, fmt, ##__VA_ARGS__)
#define dev_dbg_once(dev, fmt, ...) dev_dbg(dev, fmt, ##__VA_ARGS__)
#define dev_err_ratelimited(dev, fmt, ...) __wl_dev_rl(KERN_ERR, dev, fmt, ##__VA_ARGS__)
#define dev_warn_ratelimited(dev, fmt, ...) __wl_dev_rl(KERN_WARNING, dev, fmt, ##__VA_ARGS__)
#define dev_info_ratelimited(dev, fmt, ...) __wl_dev_rl(KERN_INFO, dev, fmt, ##__VA_ARGS__)
#define dev_notice_ratelimited(dev, fmt, ...) __wl_dev_rl(KERN_NOTICE, dev, fmt, ##__VA_ARGS__)
#define dev_dbg_ratelimited(dev, fmt, ...) dev_dbg(dev, fmt, ##__VA_ARGS__)
/* Log the probe error (unless it is a deferral) and return it. */
#define dev_err_probe(dev, err, fmt, ...)                                \
	({                                                               \
		int __e = (err);                                         \
		if (__e != -EPROBE_DEFER)                                \
			wl_dev_printk(KERN_ERR, dev, "error %d: " fmt, __e, \
				      ##__VA_ARGS__);                    \
		__e;                                                     \
	})
#define dev_warn_probe(dev, err, fmt, ...)                               \
	({                                                               \
		int __e = (err);                                         \
		wl_dev_printk(KERN_WARNING, dev, "error %d: " fmt, __e,  \
			      ##__VA_ARGS__);                            \
		__e;                                                     \
	})
#define dev_WARN(dev, fmt, ...) WARN(1, fmt, ##__VA_ARGS__)
#define dev_WARN_ONCE(dev, cond, fmt, ...) WARN_ONCE(cond, fmt, ##__VA_ARGS__)

/* ---- net device messages ---- */
#define netdev_printk(level, dev, fmt, ...)                              \
	wl_netdev_printk(level, dev, fmt, ##__VA_ARGS__)
#define netdev_emerg(dev, fmt, ...) wl_netdev_printk(KERN_EMERG, dev, fmt, ##__VA_ARGS__)
#define netdev_crit(dev, fmt, ...) wl_netdev_printk(KERN_CRIT, dev, fmt, ##__VA_ARGS__)
#define netdev_err(dev, fmt, ...) wl_netdev_printk(KERN_ERR, dev, fmt, ##__VA_ARGS__)
#define netdev_warn(dev, fmt, ...) wl_netdev_printk(KERN_WARNING, dev, fmt, ##__VA_ARGS__)
#define netdev_notice(dev, fmt, ...) wl_netdev_printk(KERN_NOTICE, dev, fmt, ##__VA_ARGS__)
#define netdev_info(dev, fmt, ...) wl_netdev_printk(KERN_INFO, dev, fmt, ##__VA_ARGS__)
#ifdef WL_DEBUG
#define netdev_dbg(dev, fmt, ...) wl_netdev_printk(KERN_DEBUG, dev, fmt, ##__VA_ARGS__)
#else
#define netdev_dbg(dev, fmt, ...)                                        \
	({                                                               \
		if (0)                                                   \
			wl_netdev_printk(KERN_DEBUG, dev, fmt, ##__VA_ARGS__); \
	})
#endif
#define netif_err(priv, type, dev, fmt, ...) netdev_err(dev, fmt, ##__VA_ARGS__)
#define netif_warn(priv, type, dev, fmt, ...) netdev_warn(dev, fmt, ##__VA_ARGS__)
#define netif_info(priv, type, dev, fmt, ...) netdev_info(dev, fmt, ##__VA_ARGS__)
#define netif_dbg(priv, type, dev, fmt, ...) netdev_dbg(dev, fmt, ##__VA_ARGS__)
#define net_err_ratelimited(fmt, ...) pr_err_ratelimited(fmt, ##__VA_ARGS__)
#define net_warn_ratelimited(fmt, ...) pr_warn_ratelimited(fmt, ##__VA_ARGS__)
#define net_info_ratelimited(fmt, ...) pr_info_ratelimited(fmt, ##__VA_ARGS__)
#define net_dbg_ratelimited(fmt, ...) pr_debug(fmt, ##__VA_ARGS__)

/* ---- warnings with a message (bug.h has WARN, WARN_ON, WARN_ON_ONCE) ---- */
#define WARN_ONCE(cond, fmt, ...)                                        \
	({                                                               \
		static bool __warned;                                    \
		int __ret_wo = !!(cond);                                 \
		if (unlikely(__ret_wo && !__warned)) {                   \
			__warned = 1;                                    \
			WARN(1, fmt, ##__VA_ARGS__);                     \
		}                                                        \
		__ret_wo;                                                \
	})
#define WARN_ON_SMP(x) WARN_ON(x)
#define WARN_TAINT(cond, taint, fmt, ...) WARN(cond, fmt, ##__VA_ARGS__)
#define WARN_TAINT_ONCE(cond, taint, fmt, ...) WARN_ONCE(cond, fmt, ##__VA_ARGS__)
#define TAINT_FIRMWARE_WORKAROUND 11
#define add_taint(flag, lockdep) ((void)0)
#define LOCKDEP_STILL_OK 0

/* ---- hex dumps ---- */
enum {
	DUMP_PREFIX_NONE,
	DUMP_PREFIX_ADDRESS,
	DUMP_PREFIX_OFFSET
};
int hex_dump_to_buffer(const void *buf, size_t len, int rowsize,
		       int groupsize, char *linebuf, size_t linebuflen,
		       bool ascii);
void print_hex_dump(const char *level, const char *prefix_str,
		    int prefix_type, int rowsize, int groupsize,
		    const void *buf, size_t len, bool ascii);
#define print_hex_dump_bytes(prefix_str, prefix_type, buf, len)          \
	print_hex_dump(KERN_DEBUG, prefix_str, prefix_type, 16, 1, buf, len, 1)
#ifdef WL_DEBUG
#define print_hex_dump_debug(prefix_str, prefix_type, rowsize, groupsize, buf, len, ascii) \
	print_hex_dump(KERN_DEBUG, prefix_str, prefix_type, rowsize,     \
		       groupsize, buf, len, ascii)
#else
#define print_hex_dump_debug(prefix_str, prefix_type, rowsize, groupsize, buf, len, ascii) \
	do {                                                             \
		(void)(prefix_str);                                      \
		(void)(buf);                                             \
		(void)(len);                                             \
	} while (0)
#endif

#endif /* WL_PRINTK_H */
