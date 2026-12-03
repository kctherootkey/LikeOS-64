/* LikeOS wireless compat layer -- base types, compiler attributes and the
 * general helpers the drivers expect from the conventional kernel headers
 * (types, compiler, kernel, math, err, minmax, overflow, stddef).
 *
 * Include order matters: the LikeOS headers this layer builds on are all
 * included HERE, first, before `bool' becomes _Bool below -- so their
 * structures and prototypes keep the layout and types the rest of the
 * kernel was compiled with.  Wi-Fi code that needs a LikeOS header not
 * listed here includes it BEFORE its first wl/ header, for the same
 * reason (a `bool' member or parameter would otherwise change size).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_TYPES_H
#define WL_TYPES_H

/* ---- the LikeOS headers, before anything is redefined ---- */
#include <kernel/uapi/types.h>
#include <kernel/uapi/bug.h>
#include <kernel/io/console.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/list.h>
#include <kernel/ke/byteorder.h>
#include <kernel/ke/io.h>
#include <kernel/ke/waitq.h>
#include <kernel/ke/completion.h>
#include <kernel/ke/mutex.h>
#include <kernel/ke/delay.h>
#include <kernel/ke/hrtimer.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/workqueue.h>
#include <kernel/ke/ida.h>
#include <kernel/ke/irq.h>
#include <kernel/ke/cpumask.h>
#include <kernel/ke/firmware.h>
#include <kernel/mm/memory.h>
#include <kernel/hal/pci.h>
#include <kernel/hal/dma.h>
#include <kernel/hal/dmi.h>
#include <kernel/net/net_timer.h>
#ifndef WL_HOST_NO_NET /* the host harness tests the layer without the net core */
#include <kernel/net/skb.h>
#include <kernel/net/net.h>
#include <kernel/net/netdevice.h>
#endif
#include <kernel/dev/rand/random.h>

/* ---- bool is a real boolean in this code ---- */
#undef bool
#define bool _Bool

/* ---- fixed-width types ---- */
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef signed char s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
typedef u8 __u8;
typedef u16 __u16;
typedef u32 __u32;
typedef u64 __u64;
typedef s8 __s8;
typedef s16 __s16;
typedef s32 __s32;
typedef s64 __s64;
typedef u16 __sum16;
typedef u32 __wsum;
typedef u32 __bitwise_u32;
typedef long ssize_t;
typedef long long loff_t;
typedef long off_t;
typedef unsigned long uintptr_t;
typedef long intptr_t;
typedef long ptrdiff_t;
typedef u64 phys_addr_t;
typedef u64 resource_size_t;
typedef unsigned int gfp_t;
typedef unsigned short umode_t;
typedef unsigned long kernel_ulong_t;
typedef int pid_t;
typedef unsigned int uint;
typedef unsigned long ulong;
typedef unsigned char u_char;
typedef unsigned int u_int;
typedef unsigned long u_long;
typedef u8 u_int8_t;
typedef u16 u_int16_t;
typedef u32 u_int32_t;
typedef u64 u_int64_t;
typedef char *caddr_t;
typedef unsigned short ushort;
typedef u32 compat_uptr_t;
typedef int __kernel_ssize_t;
typedef s64 time64_t;

#define S8_MAX 127
#define S8_MIN (-128)
#define U8_MAX 0xffu
#define S16_MAX 32767
#define S16_MIN (-32768)
#define U16_MAX 0xffffu
#define S32_MAX 0x7fffffff
#define S32_MIN (-S32_MAX - 1)
#define U32_MAX 0xffffffffu
#define S64_MAX 0x7fffffffffffffffLL
#define S64_MIN (-S64_MAX - 1)
#define U64_MAX 0xffffffffffffffffULL
#define INT_MAX 0x7fffffff
#define INT_MIN (-INT_MAX - 1)
#define UINT_MAX 0xffffffffu
#define LONG_MAX 0x7fffffffffffffffL
#define LONG_MIN (-LONG_MAX - 1)
#define ULONG_MAX (~0UL)
#define LLONG_MAX S64_MAX
#define ULLONG_MAX U64_MAX
#define SIZE_MAX (~(size_t)0)
#define SHRT_MAX 32767
#define USHRT_MAX 0xffff
#define BITS_PER_BYTE 8
#define BITS_PER_LONG 64
#define BITS_PER_LONG_LONG 64
#define BITS_PER_TYPE(t) (sizeof(t) * BITS_PER_BYTE)

/* ---- sparse annotations and attributes ---- */
#define __iomem
#define __user
#define __kernel
#define __force
#define __bitwise
#define __rcu
#define __percpu
#define __must_hold(x)
#define __acquires(x)
#define __releases(x)
#define __acquire(x) (void)0
#define __release(x) (void)0
#define __cond_lock(x, c) (c)
#define __private
#define __init
#define __exit
#define __initdata
#define __initconst
#define __exitdata
#define __ref
#define __devinit
#define __devexit
#define __read_mostly
#define __ro_after_init
#define __cold __attribute__((cold))
#define __hot __attribute__((hot))
#define __pure __attribute__((pure))
#define __packed __attribute__((packed))
#define __aligned(x) __attribute__((aligned(x)))
#define ____cacheline_aligned __attribute__((aligned(64)))
#define ____cacheline_aligned_in_smp __attribute__((aligned(64)))
#define __cacheline_aligned __attribute__((aligned(64)))
#define __cacheline_aligned_in_smp __attribute__((aligned(64)))
#define L1_CACHE_BYTES 64
#define SMP_CACHE_BYTES 64
#define L1_CACHE_ALIGN(x) ALIGN((x), L1_CACHE_BYTES)
#define __maybe_unused __attribute__((unused))
#define __always_unused __attribute__((unused))
#define __used __attribute__((used))
#define __always_inline inline __attribute__((always_inline))
#define noinline __attribute__((noinline))
#define noinline_for_stack noinline
#define __noreturn __attribute__((noreturn))
#define __must_check __attribute__((warn_unused_result))
#define __weak __attribute__((weak))
#define __printf(a, b) __attribute__((format(printf, a, b)))
#define __scanf(a, b) __attribute__((format(scanf, a, b)))
#define __nonstring __attribute__((nonstring))
#define __counted_by(m)
#define __counted_by_le(m)
#define __sized_by(m)
#define __randomize_layout
#define __no_randomize_layout
#define __malloc __attribute__((malloc))
#define __alloc_size(...)
#define __realloc_size(...)
#define __assume_aligned(...)
#define __section(s) __attribute__((section(s)))
#define __visible
#define __flatten __attribute__((flatten))
#define __nocfi
#define __no_sanitize_address
#define __designated_init
#define __diag_push()
#define __diag_pop()
#define __diag_ignore_all(a, b)
#define __is_constexpr(x) __builtin_constant_p(x)
#ifndef fallthrough
#define fallthrough __attribute__((__fallthrough__))
#endif
#define unreachable() __builtin_unreachable()
#define barrier_data(p) __asm__ volatile("" : : "r"(p) : "memory")
#define OPTIMIZER_HIDE_VAR(var) __asm__("" : "=r"(var) : "0"(var))
#define __same_type(a, b) __builtin_types_compatible_p(typeof(a), typeof(b))
#define __must_be_array(a) BUILD_BUG_ON_ZERO(__same_type((a), &(a)[0]))
#define typeof_member(T, m) typeof(((T *)0)->m)
#define __stringify_1(x...) #x
#define __stringify(x...) __stringify_1(x)
#define ___PASTE(a, b) a##b
#define __PASTE(a, b) ___PASTE(a, b)
#define __UNIQUE_ID(prefix) __PASTE(__PASTE(__wl_uniq_, prefix), __COUNTER__)
#define CONCATENATE(a, b) __PASTE(a, b)

/* Feature switches: CONFIG_FOO is "on" when it is defined to 1 (the build
 * passes the ones a driver is built with as -DCONFIG_FOO=1).  The test works
 * by pasting the value onto a placeholder name that only exists for 1, which
 * turns into an extra macro argument and shifts the answer into place. */
#define __WL_ARG_PLACEHOLDER_1 0,
#define __wl_second_arg(__ignored, val, ...) val
#define __wl_is_defined(x) __wl_is_defined1(x)
#define __wl_is_defined1(val) __wl_is_defined2(__WL_ARG_PLACEHOLDER_##val)
#define __wl_is_defined2(arg1_or_junk) __wl_second_arg(arg1_or_junk 1, 0)
#define __wl_or(x, y) __wl_or1(x, y)
#define __wl_or1(x, y) __wl_or2(__WL_ARG_PLACEHOLDER_##x, y)
#define __wl_or2(arg1_or_junk, y) __wl_second_arg(arg1_or_junk 1, y)
#define IS_BUILTIN(option) __wl_is_defined(option)
#define IS_MODULE(option) __wl_is_defined(option##_MODULE)
#define IS_ENABLED(option) __wl_or(IS_BUILTIN(option), IS_MODULE(option))
#define IS_REACHABLE(option) IS_ENABLED(option)

/* ---- build-time checks ---- */
#define BUILD_BUG_ON_ZERO(e) ((int)(sizeof(struct { int : (-!!(e)); })))
#define BUILD_BUG_ON_MSG(cond, msg) _Static_assert(!(cond), msg)
#define BUILD_BUG_ON_NOT_POWER_OF_2(n) \
	BUILD_BUG_ON((n) == 0 || (((n) & ((n) - 1)) != 0))
#define BUILD_BUG() BUILD_BUG_ON(1)
#define static_assert(expr, ...) _Static_assert(expr, #expr)
#define compiletime_assert(cond, msg) _Static_assert(cond, msg)
/* BUILD_BUG_ON above is a declaration (_Static_assert): it needs an
 * integer constant expression and cannot follow a label.  BUILD_BUG_ON_FOLDED
 * is the conventional statement form instead: the condition only has to
 * fold at -O2 (sizeof of a string literal's last character, an inline
 * function's result), and it may follow a label.  Function scope only; a
 * condition that does not fold to false fails the build with the message. */
#define __wl_folded_assert2(c, msg, n)                                   \
	do {                                                             \
		extern void __wl_build_bug_##n(void)                     \
			__attribute__((__error__(msg)));                 \
		if (!(c))                                                \
			__wl_build_bug_##n();                            \
	} while (0)
#define __wl_folded_assert(c, msg, n) __wl_folded_assert2(c, msg, n)
#define BUILD_BUG_ON_FOLDED(cond)                                        \
	__wl_folded_assert(!(cond), "BUILD_BUG_ON failed: " #cond, __COUNTER__)
/* Ported drivers written for an unsigned long PAGE_SIZE (printk formats,
 * arithmetic width) define WL_CONVENTIONAL_DRIVER before their first
 * header. */

/* ---- likely / unlikely (bug.h has them) ---- */
#ifndef likely
#define likely(x) __builtin_expect(!!(x), 1)
#define unlikely(x) __builtin_expect(!!(x), 0)
#endif
#define likely_notrace(x) likely(x)
#define unlikely_notrace(x) unlikely(x)

/* ---- stddef ---- */
#ifndef offsetof
#define offsetof(TYPE, MEMBER) __builtin_offsetof(TYPE, MEMBER)
#endif
#define sizeof_field(TYPE, MEMBER) sizeof((((TYPE *)0)->MEMBER))
#define offsetofend(TYPE, MEMBER) \
	(offsetof(TYPE, MEMBER) + sizeof_field(TYPE, MEMBER))
#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]) + __must_be_array(arr))
#define container_of_const(ptr, type, member) container_of(ptr, type, member)
#define struct_group(NAME, MEMBERS...)                                   \
	union {                                                          \
		struct {                                                 \
			MEMBERS                                          \
		};                                                       \
		struct {                                                 \
			MEMBERS                                          \
		} NAME;                                                  \
	}
#define struct_group_tagged(TAG, NAME, MEMBERS...)                       \
	union {                                                          \
		struct {                                                 \
			MEMBERS                                          \
		};                                                       \
		struct TAG {                                             \
			MEMBERS                                          \
		} NAME;                                                  \
	}
#define __struct_group(TAG, NAME, ATTRS, MEMBERS...)                    \
	union {                                                          \
		struct {                                                 \
			MEMBERS                                          \
		} ATTRS;                                                 \
		struct TAG {                                             \
			MEMBERS                                          \
		} ATTRS NAME;                                            \
	} ATTRS
#define struct_group_attr(NAME, ATTRS, MEMBERS...)                       \
	union {                                                          \
		struct {                                                 \
			MEMBERS                                          \
		} ATTRS;                                                 \
		struct {                                                 \
			MEMBERS                                          \
		} ATTRS NAME;                                            \
	}
#define DECLARE_FLEX_ARRAY(TYPE, NAME)                                   \
	struct {                                                         \
		struct {                                                 \
		} __empty_##NAME;                                        \
		TYPE NAME[];                                             \
	}
#define __DECLARE_FLEX_ARRAY(T, N) DECLARE_FLEX_ARRAY(T, N)

/* ---- errno values beyond the system call set ---- */
#ifndef ENOTSUPP
#define ENOTSUPP 524
#endif
#ifndef EPROBE_DEFER
#define EPROBE_DEFER 517
#endif
#ifndef ENOIOCTLCMD
#define ENOIOCTLCMD 515
#endif
#ifndef ERFKILL
#define ERFKILL 132
#endif
#ifndef EALREADY
#define EALREADY 114
#endif
#ifndef ENOKEY
#define ENOKEY 126
#endif
#ifndef ENOTUNIQ
#define ENOTUNIQ 76
#endif
#ifndef ENOSR
#define ENOSR 63
#endif
#ifndef ENOSTR
#define ENOSTR 60
#endif
#ifndef ECOMM
#define ECOMM 70
#endif
#ifndef EDOM
#define EDOM 33
#endif
#ifndef EBADE
#define EBADE 52
#endif
#ifndef EBADR
#define EBADR 53
#endif
#ifndef ENOTRECOVERABLE
#define ENOTRECOVERABLE 131
#endif
#ifndef ESHUTDOWN
#define ESHUTDOWN 108
#endif
#ifndef ENOTSUP
#define ENOTSUP EOPNOTSUPP
#endif
#ifndef EDEADLK
#define EDEADLK 35
#endif
#ifndef ESTALE
#define ESTALE 116
#endif
#ifndef EWOULDBLOCK
#define EWOULDBLOCK EAGAIN
#endif
#ifndef ENOPKG
#define ENOPKG 65
#endif
#ifndef EUNATCH
#define EUNATCH 49
#endif
#ifndef ENONET
#define ENONET 64
#endif
#ifndef EL3RST
#define EL3RST 47
#endif
#ifndef ERESTART
#define ERESTART 85
#endif
#ifndef EKEYREJECTED
#define EKEYREJECTED 129
#endif
#ifndef ETXTBSY
#define ETXTBSY 26
#endif
#ifndef ENOCSI
#define ENOCSI 50
#endif
#ifndef EADV
#define EADV 68
#endif
#ifndef ENAVAIL
#define ENAVAIL 119
#endif
#ifndef ECHRNG
#define ECHRNG 44
#endif
#ifndef ELNRNG
#define ELNRNG 48
#endif
#ifndef ENETRESET
#define ENETRESET 102 /* Network dropped connection because of reset */
#endif
#ifndef ETOOSMALL
#define ETOOSMALL 525 /* kernel-internal: buffer or request too small */
#endif
#ifndef ENOMEDIUM
#define ENOMEDIUM 123
#endif
#ifndef EOWNERDEAD
#define EOWNERDEAD 130
#endif
#ifndef MAX_ERRNO
#define MAX_ERRNO 4095
#endif

/* ---- error pointers ---- */
#define IS_ERR_VALUE(x) unlikely((unsigned long)(void *)(x) >= (unsigned long)-MAX_ERRNO)
static inline void *ERR_PTR(long error)
{
	return (void *)error;
}
static inline long PTR_ERR(const void *ptr)
{
	return (long)ptr;
}
static inline bool IS_ERR(const void *ptr)
{
	return IS_ERR_VALUE((unsigned long)ptr);
}
static inline bool IS_ERR_OR_NULL(const void *ptr)
{
	return unlikely(!ptr) || IS_ERR_VALUE((unsigned long)ptr);
}
static inline void *ERR_CAST(const void *ptr)
{
	return (void *)ptr;
}
static inline int PTR_ERR_OR_ZERO(const void *ptr)
{
	return IS_ERR(ptr) ? (int)PTR_ERR(ptr) : 0;
}
#define ERR_PTR_PCI(err) ERR_PTR(err)

/* ---- min / max / clamp (type-checked like the originals) ---- */
#define __wl_cmp(op, x, y) ((x) op (y) ? (x) : (y))
#define __wl_cmp_once(op, x, y, ux, uy)                                  \
	({                                                               \
		__auto_type ux = (x);                                    \
		__auto_type uy = (y);                                    \
		__wl_cmp(op, ux, uy);                                    \
	})
#define min(x, y) __wl_cmp_once(<, x, y, __UNIQUE_ID(mx), __UNIQUE_ID(my))
#define max(x, y) __wl_cmp_once(>, x, y, __UNIQUE_ID(mx), __UNIQUE_ID(my))
#define min_t(type, x, y) __wl_cmp_once(<, (type)(x), (type)(y), __UNIQUE_ID(mx), __UNIQUE_ID(my))
#define max_t(type, x, y) __wl_cmp_once(>, (type)(x), (type)(y), __UNIQUE_ID(mx), __UNIQUE_ID(my))
#define umin(x, y) min_t(unsigned long long, x, y)
#define umax(x, y) max_t(unsigned long long, x, y)
#define min3(x, y, z) min((typeof(x))min(x, y), z)
#define max3(x, y, z) max((typeof(x))max(x, y), z)
#define min_not_zero(x, y)                                               \
	({                                                               \
		__auto_type __x = (x);                                   \
		__auto_type __y = (y);                                   \
		__x == 0 ? __y : ((__y == 0) ? __x : min(__x, __y));     \
	})
#define clamp(val, lo, hi) min((typeof(val))max(val, lo), hi)
#define clamp_t(type, val, lo, hi) min_t(type, max_t(type, val, lo), hi)
#define clamp_val(val, lo, hi) clamp_t(typeof(val), val, lo, hi)
#define in_range(val, start, len)                                        \
	((unsigned long long)(val) - (unsigned long long)(start) <       \
	 (unsigned long long)(len))
#define swap(a, b)                                                       \
	do {                                                             \
		__auto_type __tmp = (a);                                 \
		(a) = (b);                                               \
		(b) = __tmp;                                             \
	} while (0)
#define abs(x)                                                           \
	({                                                               \
		__auto_type __ax = (x);                                  \
		__ax < 0 ? -__ax : __ax;                                 \
	})
#define abs_diff(a, b)                                                   \
	({                                                               \
		__auto_type __a = (a);                                   \
		__auto_type __b = (b);                                   \
		__a > __b ? (__a - __b) : (__b - __a);                   \
	})

/* ---- rounding and division ---- */
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define DIV_ROUND_UP_ULL(ll, d) DIV_ROUND_UP((unsigned long long)(ll), (d))
#define DIV_U64_ROUND_UP(ll, d) (((u64)(ll) + (d) - 1) / (d))
static inline u64 roundup_u64(u64 x, u32 y)
{
	return DIV_U64_ROUND_UP(x, y) * y;
}
/* Compile-time check that x has the given type (1 as a value). */
#define typecheck(type, x)                                               \
	({                                                               \
		type __dummy;                                            \
		typeof(x) __dummy2;                                      \
		(void)(&__dummy == &__dummy2);                           \
		1;                                                       \
	})
/* The signed type of a scalar (other types unchanged). */
#define __wl_to_signed_cases(type)                                       \
	unsigned type: (signed type)0, signed type: (signed type)0
#define __signed_scalar_typeof(x)                                        \
	typeof(_Generic((x), char: (signed char)0,                       \
			__wl_to_signed_cases(char),                      \
			__wl_to_signed_cases(short),                     \
			__wl_to_signed_cases(int),                       \
			__wl_to_signed_cases(long),                      \
			__wl_to_signed_cases(long long),                 \
			default: (x)))
#define DIV_ROUND_DOWN_ULL(ll, d) ((unsigned long long)(ll) / (d))
#define DIV_ROUND_CLOSEST(x, divisor)                                    \
	({                                                               \
		__auto_type __x = (x);                                   \
		__auto_type __d = (divisor);                             \
		(((typeof(__x))-1) > 0 || ((typeof(__d))-1) > 0 ||       \
		 (((__x) > 0) == ((__d) > 0))) ?                         \
			(((__x) + ((__d) / 2)) / (__d)) :                \
			(((__x) - ((__d) / 2)) / (__d));                 \
	})
#define DIV_ROUND_CLOSEST_ULL(x, d)                                      \
	((unsigned long long)((x) + (d) / 2) / (d))
#define __round_mask(x, y) ((__typeof__(x))((y) - 1))
#define round_up(x, y) ((((x) - 1) | __round_mask(x, y)) + 1)
#define round_down(x, y) ((x) & ~__round_mask(x, y))
#define roundup(x, y) ((((x) + ((y) - 1)) / (y)) * (y))
#define rounddown(x, y) ((x) - ((x) % (y)))
#define ALIGN(x, a) (((x) + ((typeof(x))(a) - 1)) & ~((typeof(x))(a) - 1))
#define ALIGN_DOWN(x, a) ((x) & ~((typeof(x))(a) - 1))
#define PTR_ALIGN(p, a) ((typeof(p))ALIGN((unsigned long)(p), (a)))
#define PTR_ALIGN_DOWN(p, a) ((typeof(p))ALIGN_DOWN((unsigned long)(p), (a)))
#define IS_ALIGNED(x, a) (((x) & ((typeof(x))(a) - 1)) == 0)
#define mult_frac(x, n, d)                                               \
	({                                                               \
		__auto_type __q = (x) / (d);                             \
		__auto_type __r = (x) % (d);                             \
		(__q * (n)) + ((__r * (n)) / (d));                       \
	})
#define upper_32_bits(n) ((u32)(((n) >> 16) >> 16))
#define lower_32_bits(n) ((u32)((n) & 0xffffffff))
#define upper_16_bits(n) ((u16)((n) >> 16))
#define lower_16_bits(n) ((u16)((n) & 0xffff))
#define do_div(n, base)                                                  \
	({                                                               \
		u32 __base = (base);                                     \
		u32 __rem = (u32)((u64)(n) % __base);                    \
		(n) = (u64)(n) / __base;                                 \
		__rem;                                                   \
	})
static inline u64 div_u64_rem(u64 dividend, u32 divisor, u32 *remainder)
{
	*remainder = (u32)(dividend % divisor);
	return dividend / divisor;
}
static inline u64 div_u64(u64 dividend, u32 divisor)
{
	return dividend / divisor;
}
static inline s64 div_s64(s64 dividend, s32 divisor)
{
	return dividend / divisor;
}
static inline s64 div_s64_rem(s64 dividend, s32 divisor, s32 *remainder)
{
	*remainder = (s32)(dividend % divisor);
	return dividend / divisor;
}
static inline u64 div64_u64(u64 dividend, u64 divisor)
{
	return dividend / divisor;
}
static inline u64 div64_u64_rem(u64 dividend, u64 divisor, u64 *remainder)
{
	*remainder = dividend % divisor;
	return dividend / divisor;
}
static inline s64 div64_s64(s64 dividend, s64 divisor)
{
	return dividend / divisor;
}
static inline u64 div64_ul(u64 dividend, unsigned long divisor)
{
	return dividend / divisor;
}
#define DIV64_U64_ROUND_UP(ll, d) div64_u64((ll) + (d) - 1, (d))
#define DIV64_U64_ROUND_CLOSEST(dividend, divisor)                       \
	div64_u64((dividend) + ((divisor) / 2), (divisor))
static inline u64 mul_u32_u32(u32 a, u32 b)
{
	return (u64)a * b;
}
static inline u64 mul_u64_u32_div(u64 a, u32 mul, u32 divisor)
{
	/* (a % d) * mul < d * mul < 2^64: no 128-bit division needed. */
	return (a / divisor) * mul + ((a % divisor) * mul) / divisor;
}
static inline u64 mul_u64_u64_div_u64(u64 a, u64 b, u64 c)
{
	u64 lo, hi, q, r;

	__asm__("mulq %3" : "=a"(lo), "=d"(hi) : "a"(a), "rm"(b));
	if (hi >= c)
		return ~0ULL; /* the quotient does not fit */
	__asm__("divq %4" : "=a"(q), "=d"(r) : "a"(lo), "d"(hi), "rm"(c));
	(void)r;
	return q;
}

/* ---- overflow-checked arithmetic ---- */
#define check_add_overflow(a, b, d) __builtin_add_overflow(a, b, d)
#define check_sub_overflow(a, b, d) __builtin_sub_overflow(a, b, d)
#define check_mul_overflow(a, b, d) __builtin_mul_overflow(a, b, d)
static inline size_t size_mul(size_t a, size_t b)
{
	size_t r;

	return __builtin_mul_overflow(a, b, &r) ? SIZE_MAX : r;
}
static inline size_t size_add(size_t a, size_t b)
{
	size_t r;

	return __builtin_add_overflow(a, b, &r) ? SIZE_MAX : r;
}
static inline size_t size_sub(size_t a, size_t b)
{
	size_t r;

	if (a == SIZE_MAX || b == SIZE_MAX || __builtin_sub_overflow(a, b, &r))
		return SIZE_MAX;
	return r;
}
#define array_size(a, b) size_mul(a, b)
#define array3_size(a, b, c) size_mul(size_mul(a, b), c)
#define struct_size(p, member, count)                                    \
	size_add(sizeof(*(p)), size_mul(sizeof(*(p)->member), (count)))
#define struct_size_t(type, member, count)                               \
	struct_size((type *)NULL, member, count)
#define flex_array_size(p, member, count)                                \
	size_mul(count, sizeof(*(p)->member))
/* An on-stack structure with a flexible array member of a constant
 * count; __struct_size() of it is the whole object. */
#define _DEFINE_FLEX(type, name, member, count, initializer...)          \
	_Static_assert(__builtin_constant_p(count),                      \
		       "on-stack flex array needs a constant count");    \
	union {                                                          \
		u8 bytes[sizeof(type) +                                  \
			 sizeof(((type *)NULL)->member[0]) * (count)];   \
		type obj;                                                \
	} name##_u initializer;                                          \
	type *name = (type *)&name##_u
#define DEFINE_RAW_FLEX(type, name, member, count)                       \
	_DEFINE_FLEX(type, name, member, count, = {})
#define DEFINE_FLEX(type, name, member, counter, count)                  \
	_DEFINE_FLEX(type, name, member, count,                          \
		     = { .obj.counter = (count) })
#define __struct_size(p) __builtin_object_size(p, 0)

/* ---- sign extension, powers of two, logarithms ---- */
static inline s32 sign_extend32(u32 value, int index)
{
	u8 shift = 31 - index;

	return (s32)(value << shift) >> shift;
}
static inline s64 sign_extend64(u64 value, int index)
{
	u8 shift = 63 - index;

	return (s64)(value << shift) >> shift;
}
static inline bool is_power_of_2(unsigned long n)
{
	return n != 0 && ((n & (n - 1)) == 0);
}
static inline int __ilog2_u64(u64 n)
{
	return n ? 63 - __builtin_clzll(n) : -1;
}
/* Constant-folded for constants (usable in static initializers and
 * array sizes), a call otherwise. */
#define ilog2(n)                                                         \
	(__builtin_constant_p(n) ?                                       \
		 ((n) < 2 ? 0 : 63 - __builtin_clzll((u64)(n))) :        \
		 __ilog2_u64((u64)(n)))
static inline unsigned long __roundup_pow_of_two(unsigned long n)
{
	return n <= 1 ? 1 : 1UL << (64 - __builtin_clzl(n - 1));
}
/* Constant-folded for constants (usable in __aligned() and array
 * sizes), a call otherwise. */
#define roundup_pow_of_two(n)                                            \
	(__builtin_constant_p(n) ?                                       \
		 ((n) <= 1 ? 1UL :                                       \
			     1UL << (64 - __builtin_clzl((unsigned long)(n) - 1))) : \
		 __roundup_pow_of_two(n))
static inline unsigned long rounddown_pow_of_two(unsigned long n)
{
	return n ? 1UL << (63 - __builtin_clzl(n)) : 0;
}
#define order_base_2(n) ((n) > 1 ? ilog2((n) - 1) + 1 : 0)
static inline unsigned int get_order(unsigned long size)
{
	unsigned long pages = (size + PAGE_SIZE - 1) / PAGE_SIZE;

	return pages <= 1 ? 0 : (unsigned int)order_base_2(pages);
}
static inline u32 int_sqrt(unsigned long x)
{
	unsigned long b, m, y = 0;

	if (x <= 1)
		return (u32)x;
	m = 1UL << ((63 - __builtin_clzl(x)) & ~1UL);
	while (m != 0) {
		b = y + m;
		y >>= 1;
		if (x >= b) {
			x -= b;
			y += m;
		}
		m >>= 2;
	}
	return (u32)y;
}
static inline u32 reciprocal_scale(u32 val, u32 ep_ro)
{
	return (u32)(((u64)val * ep_ro) >> 32);
}
static inline unsigned long gcd(unsigned long a, unsigned long b)
{
	while (b) {
		unsigned long t = a % b;

		a = b;
		b = t;
	}
	return a;
}

/* ---- misc helpers ---- */
#define PAGE_SHIFT 12
#ifdef WL_CONVENTIONAL_DRIVER /* see BUILD_BUG_ON_FOLDED above */
#undef PAGE_SIZE
#define PAGE_SIZE (1UL << PAGE_SHIFT)
#endif
#define PAGE_MASK (~((unsigned long)PAGE_SIZE - 1))
#define U8_C(x) ((u8)(x))
#define U16_C(x) ((u16)(x))
#define U32_C(x) ((u32)(x))
#define U64_C(x) ((u64)(x##ULL))
#define _AC(X, Y) (X##Y)
#define _UL(x) (_AC(x, UL))
#define _ULL(x) (_AC(x, ULL))
#define UL(x) (_UL(x))
#define ULL(x) (_ULL(x))
#define KB(x) ((x) * 1024)
#define SZ_1 0x00000001
#define SZ_2 0x00000002
#define SZ_4 0x00000004
#define SZ_8 0x00000008
#define SZ_16 0x00000010
#define SZ_32 0x00000020
#define SZ_64 0x00000040
#define SZ_128 0x00000080
#define SZ_256 0x00000100
#define SZ_512 0x00000200
#define SZ_1K 0x00000400
#define SZ_2K 0x00000800
#define SZ_4K 0x00001000
#define SZ_8K 0x00002000
#define SZ_16K 0x00004000
#define SZ_32K 0x00008000
#define SZ_64K 0x00010000
#define SZ_128K 0x00020000
#define SZ_256K 0x00040000
#define SZ_512K 0x00080000
#define SZ_1M 0x00100000
#define SZ_2M 0x00200000
#define SZ_4M 0x00400000
#define SZ_8M 0x00800000
#define SZ_16M 0x01000000
#define SZ_32M 0x02000000
#define SZ_64M 0x04000000
#define SZ_128M 0x08000000
#define SZ_256M 0x10000000
#define SZ_512M 0x20000000
#define SZ_1G 0x40000000
#define SZ_2G 0x80000000
#define SZ_4G _AC(0x100000000, ULL)
#define HZ_PER_KHZ 1000UL
#define KHZ_PER_MHZ 1000UL
#define HZ_PER_MHZ 1000000UL
#define MILLIWATT_PER_WATT 1000UL
#define MICROWATT_PER_MILLIWATT 1000UL
#define MILLIDEGREE_PER_DEGREE 1000
#define ABSOLUTE_ZERO_MILLICELSIUS -273150
static inline long milli_kelvin_to_millicelsius(long t)
{
	return t + ABSOLUTE_ZERO_MILLICELSIUS;
}
#define ABSOLUTE_ZERO_CELSIUS -273
static inline long kelvin_to_celsius(long t)
{
	return t + ABSOLUTE_ZERO_CELSIUS;
}
static inline long celsius_to_kelvin(long t)
{
	return t - ABSOLUTE_ZERO_CELSIUS;
}
#define PTR_IF(cond, ptr) ((cond) ? (ptr) : NULL)
#define u64_to_user_ptr(x) ((void __user *)(uintptr_t)(x))
#define PTR_ALIGN_UP PTR_ALIGN
#define __ALIGN_KERNEL(x, a) ALIGN(x, a)
#define __KERNEL_DIV_ROUND_UP(n, d) DIV_ROUND_UP(n, d)
#define REPEAT_BYTE(x) ((~0ul / 0xff) * (x))
#define ACCESS_PRIVATE(p, member) ((p)->member)
#define if_not_guard(...)
#define no_free_ptr(p) ({ __auto_type __p = (p); (p) = NULL; __p; })
#define return_ptr(p) return no_free_ptr(p)
#define CONFIG_HZ 1000

/* ---- scope-bound cleanup (cleanup.h): __free(name) on a variable runs
 * the named release when it goes out of scope; guard(name)(args) holds a
 * lock until the end of the scope, scoped_guard(name, args) { } for a
 * block.  The lock classes are defined in wl/spinlock.h. ---- */
#define __cleanup(fn) __attribute__((cleanup(fn)))
#define DEFINE_FREE(_name, _type, _free)                                 \
	static inline void __free_##_name(void *p)                       \
	{                                                                \
		_type _T = *(_type *)p;                                  \
		_free;                                                   \
	}
#define __free(_name) __cleanup(__free_##_name)
#define DEFINE_CLASS(_name, _type, _exit, _init, _init_args...)          \
	typedef _type class_##_name##_t;                                 \
	static inline void class_##_name##_destructor(_type *p)          \
	{                                                                \
		_type _T = *p;                                           \
		_exit;                                                   \
	}                                                                \
	static inline _type class_##_name##_constructor(_init_args)      \
	{                                                                \
		_type t = _init;                                         \
		return t;                                                \
	}
#define CLASS(_name, var)                                                \
	class_##_name##_t var __cleanup(class_##_name##_destructor) =    \
		class_##_name##_constructor
#define DEFINE_GUARD(_name, _type, _lock, _unlock)                       \
	DEFINE_CLASS(_name, _type, if (_T) { _unlock; },                 \
		     ({ _lock; _T; }), _type _T)
#define guard(_name) CLASS(_name, __UNIQUE_ID(guard))
/* The body runs exactly once; the shape (constant condition, leaving through
 * a label) lets the compiler see that, so a `return' inside the body ends a
 * function without a "control reaches end" warning. */
#define __wl_scoped_guard(_name, _label, args...)                         \
	for (CLASS(_name, scope)(args); 1; ({ goto _label; }))            \
		if (0) {                                                  \
		_label:                                                   \
			break;                                            \
		} else
#define scoped_guard(_name, args...)                                     \
	__wl_scoped_guard(_name, __UNIQUE_ID(scoped_label), args)

/* struct module: no loadable modules; the type exists for signatures. */
struct module {
	const char *name;
};
extern struct module __this_module;
#define THIS_MODULE (&__this_module)

/* the atomic counter types (their operations are in wl/atomic.h) */
typedef struct {
	int counter;
} atomic_t;
typedef struct {
	s64 counter;
} atomic64_t;
typedef atomic64_t atomic_long_t;

#endif /* WL_TYPES_H */
