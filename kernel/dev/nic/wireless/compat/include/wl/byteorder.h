/* LikeOS wireless compat layer -- byte order and unaligned access
 * (byteorder/generic.h, swab.h, unaligned.h).
 *
 * The conversions are macros here (the LikeOS ones are functions) so that
 * they fold to constants in static initialisers, as drivers use them.
 * The machine is little-endian.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_BYTEORDER_H
#define WL_BYTEORDER_H

#include <wl/types.h>
#include <wl/bitops.h>

#ifndef __LITTLE_ENDIAN
#define __LITTLE_ENDIAN 1234
#endif
#ifndef __LITTLE_ENDIAN_BITFIELD
#define __LITTLE_ENDIAN_BITFIELD
#endif

#define ___wl_swab16(x) ((u16)__builtin_bswap16((u16)(x)))
#define ___wl_swab32(x) ((u32)__builtin_bswap32((u32)(x)))
#define ___wl_swab64(x) ((u64)__builtin_bswap64((u64)(x)))
#define __swab16(x) ___wl_swab16(x)
#define __swab32(x) ___wl_swab32(x)
#define __swab64(x) ___wl_swab64(x)
#undef swab16
#undef swab32
#undef swab64
#define swab16(x) ___wl_swab16(x)
#define swab32(x) ___wl_swab32(x)
#define swab64(x) ___wl_swab64(x)
static inline void swab16s(u16 *p)
{
	*p = swab16(*p);
}
static inline void swab32s(u32 *p)
{
	*p = swab32(*p);
}
static inline u32 swahw32(u32 x)
{
	return (x << 16) | (x >> 16);
}

#define cpu_to_le16(x) ((__le16)(u16)(x))
#define cpu_to_le32(x) ((__le32)(u32)(x))
#define cpu_to_le64(x) ((__le64)(u64)(x))
#define le16_to_cpu(x) ((u16)(__le16)(x))
#define le32_to_cpu(x) ((u32)(__le32)(x))
#define le64_to_cpu(x) ((u64)(__le64)(x))
#define cpu_to_be16(x) ((__be16)___wl_swab16(x))
#define cpu_to_be32(x) ((__be32)___wl_swab32(x))
#define cpu_to_be64(x) ((__be64)___wl_swab64(x))
#define be16_to_cpu(x) ((u16)___wl_swab16(x))
#define be32_to_cpu(x) ((u32)___wl_swab32(x))
#define be64_to_cpu(x) ((u64)___wl_swab64(x))
#define __cpu_to_le16(x) cpu_to_le16(x)
#define __cpu_to_le32(x) cpu_to_le32(x)
#define __cpu_to_le64(x) cpu_to_le64(x)
#define __le16_to_cpu(x) le16_to_cpu(x)
#define __le32_to_cpu(x) le32_to_cpu(x)
#define __le64_to_cpu(x) le64_to_cpu(x)
#define __cpu_to_be16(x) cpu_to_be16(x)
#define __cpu_to_be32(x) cpu_to_be32(x)
#define __cpu_to_be64(x) cpu_to_be64(x)
#define __be16_to_cpu(x) be16_to_cpu(x)
#define __be32_to_cpu(x) be32_to_cpu(x)
#define __be64_to_cpu(x) be64_to_cpu(x)
#define __constant_cpu_to_le16(x) cpu_to_le16(x)
#define __constant_cpu_to_le32(x) cpu_to_le32(x)
#define __constant_cpu_to_le64(x) cpu_to_le64(x)
#define __constant_le16_to_cpu(x) le16_to_cpu(x)
#define __constant_le32_to_cpu(x) le32_to_cpu(x)
#define __constant_cpu_to_be16(x) cpu_to_be16(x)
#define __constant_cpu_to_be32(x) cpu_to_be32(x)
#define __constant_htons(x) cpu_to_be16(x)
#define __constant_htonl(x) cpu_to_be32(x)
#define __constant_ntohs(x) be16_to_cpu(x)
#define __constant_ntohl(x) be32_to_cpu(x)
#define htons(x) cpu_to_be16(x)
#define ntohs(x) be16_to_cpu(x)
#define htonl(x) cpu_to_be32(x)
#define ntohl(x) be32_to_cpu(x)
#define le16_to_cpup(p) le16_to_cpu(*(const __le16 *)(p))
#define le32_to_cpup(p) le32_to_cpu(*(const __le32 *)(p))
#define __le16_to_cpup(p) le16_to_cpup(p)
#define __le32_to_cpup(p) le32_to_cpup(p)
#define le64_to_cpup(p) le64_to_cpu(*(const __le64 *)(p))
#define be16_to_cpup(p) be16_to_cpu(*(const __be16 *)(p))
#define be32_to_cpup(p) be32_to_cpu(*(const __be32 *)(p))
#define be64_to_cpup(p) be64_to_cpu(*(const __be64 *)(p))
#define cpu_to_le16p(p) cpu_to_le16(*(const u16 *)(p))
#define cpu_to_le32p(p) cpu_to_le32(*(const u32 *)(p))
#define le16_to_cpus(p) ((void)(p))
#define le32_to_cpus(p) ((void)(p))
#define le64_to_cpus(p) ((void)(p))
#define cpu_to_le16s(p) ((void)(p))
#define cpu_to_le32s(p) ((void)(p))
#define cpu_to_le64s(p) ((void)(p))
#define be16_to_cpus(p) swab16s((u16 *)(p))
#define be32_to_cpus(p) swab32s((u32 *)(p))
#define cpu_to_be16s(p) swab16s((u16 *)(p))
#define cpu_to_be32s(p) swab32s((u32 *)(p))
static inline void be16_add_cpu(__be16 *var, u16 val)
{
	*var = cpu_to_be16(be16_to_cpu(*var) + val);
}
static inline void be32_add_cpu(__be32 *var, u32 val)
{
	*var = cpu_to_be32(be32_to_cpu(*var) + val);
}

static inline void cpu_to_le32_array(u32 *buf, unsigned int words)
{
	(void)buf;
	(void)words;
}
static inline void le32_to_cpu_array(u32 *buf, unsigned int words)
{
	(void)buf;
	(void)words;
}
static inline void cpu_to_be32_array(__be32 *dst, const u32 *src, size_t len)
{
	for (size_t i = 0; i < len; i++)
		dst[i] = cpu_to_be32(src[i]);
}
static inline void be32_to_cpu_array(u32 *dst, const __be32 *src, size_t len)
{
	for (size_t i = 0; i < len; i++)
		dst[i] = be32_to_cpu(src[i]);
}

/* ---- unaligned access (the LikeOS byteorder.h has the le/be 16/32/64
 * forms; the generic and 24/48-bit ones are added here) ---- */
#define __get_unaligned_t(type, ptr)                                     \
	({                                                               \
		const struct {                                           \
			type x;                                          \
		} __attribute__((packed)) *__pptr = (typeof(__pptr))(ptr); \
		__pptr->x;                                               \
	})
#define __put_unaligned_t(type, val, ptr)                                \
	do {                                                             \
		struct {                                                 \
			type x;                                          \
		} __attribute__((packed)) *__pptr = (typeof(__pptr))(ptr); \
		__pptr->x = (val);                                       \
	} while (0)
#define get_unaligned(ptr) __get_unaligned_t(typeof(*(ptr)), (ptr))
#define put_unaligned(val, ptr) __put_unaligned_t(typeof(*(ptr)), (val), (ptr))

static inline u32 get_unaligned_le24(const void *p)
{
	const u8 *b = p;

	return b[0] | (u32)b[1] << 8 | (u32)b[2] << 16;
}
static inline u32 get_unaligned_be24(const void *p)
{
	const u8 *b = p;

	return b[2] | (u32)b[1] << 8 | (u32)b[0] << 16;
}
static inline void put_unaligned_le24(u32 val, void *p)
{
	u8 *b = p;

	b[0] = (u8)val;
	b[1] = (u8)(val >> 8);
	b[2] = (u8)(val >> 16);
}
static inline void put_unaligned_be24(u32 val, void *p)
{
	u8 *b = p;

	b[2] = (u8)val;
	b[1] = (u8)(val >> 8);
	b[0] = (u8)(val >> 16);
}
static inline u64 get_unaligned_le48(const void *p)
{
	const u8 *b = p;

	return (u64)get_unaligned_le32(b) | (u64)get_unaligned_le16(b + 4) << 32;
}
static inline u64 get_unaligned_be48(const void *p)
{
	const u8 *b = p;

	return (u64)get_unaligned_be16(b) << 32 | get_unaligned_be32(b + 2);
}
static inline void put_unaligned_le48(u64 val, void *p)
{
	u8 *b = p;

	put_unaligned_le32((u32)val, b);
	put_unaligned_le16((u16)(val >> 32), b + 4);
}
static inline void put_unaligned_be48(u64 val, void *p)
{
	u8 *b = p;

	put_unaligned_be16((u16)(val >> 32), b);
	put_unaligned_be32((u32)val, b + 2);
}

/* le/be field helpers of bitfield.h (need the conversions above). */
__WL_MAKE_LE_BITS(__le16, le16, 16)
__WL_MAKE_LE_BITS(__le32, le32, 32)
__WL_MAKE_LE_BITS(__le64, le64, 64)
__WL_MAKE_BE_BITS(__be16, be16, 16)
__WL_MAKE_BE_BITS(__be32, be32, 32)
__WL_MAKE_BE_BITS(__be64, be64, 64)

#endif /* WL_BYTEORDER_H */
