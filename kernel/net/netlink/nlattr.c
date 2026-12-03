// LikeOS — netlink attributes and messages: parsing, policy validation,
// building
//
// Everything here works on memory the caller owns (an skb being built, a
// received message) and takes no lock; it is safe in any context.  Every
// read of a received attribute is bounded by the lengths already checked:
// nla_ok() before an attribute is looked at, the policy before its payload
// is.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/net/netlink/netlink.h>
#include <kernel/io/console.h>
#include <kernel/mm/memory.h>

/* ===========================================================================
 * Validation
 * ======================================================================== */

// Exact payload sizes of the fixed-size types (0: not fixed).
static const uint8_t nla_attr_len[__NLA_TYPE_MAX] = {
	[NLA_U8] = 1,	[NLA_U16] = 2,	[NLA_U32] = 4,	[NLA_U64] = 8,
	[NLA_MSECS] = 8, [NLA_S8] = 1,	[NLA_S16] = 2,	[NLA_S32] = 4,
	[NLA_S64] = 8,	[NLA_BE16] = 2, [NLA_BE32] = 4,
};

// Minimum payload sizes (0: none).
static const uint8_t nla_attr_minlen[__NLA_TYPE_MAX] = {
	[NLA_U8] = 1,	[NLA_U16] = 2,	[NLA_U32] = 4,	[NLA_U64] = 8,
	[NLA_MSECS] = 8, [NLA_S8] = 1,	[NLA_S16] = 2,	[NLA_S32] = 4,
	[NLA_S64] = 8,	[NLA_BE16] = 2, [NLA_BE32] = 4, [NLA_SINT] = 4,
	[NLA_UINT] = 4, [NLA_NESTED_ARRAY] = 0,
};

static int nla_type_is_uint(uint8_t t)
{
	return t == NLA_U8 || t == NLA_U16 || t == NLA_U32 || t == NLA_U64 ||
	       t == NLA_UINT || t == NLA_BE16 || t == NLA_BE32 ||
	       t == NLA_MSECS;
}

static int nla_type_is_sint(uint8_t t)
{
	return t == NLA_S8 || t == NLA_S16 || t == NLA_S32 || t == NLA_S64 ||
	       t == NLA_SINT;
}

static uint16_t bswap16(uint16_t v)
{
	return (uint16_t)((v >> 8) | (v << 8));
}

static uint32_t bswap32(uint32_t v)
{
	return ((v >> 24) & 0xFF) | ((v >> 8) & 0xFF00) |
	       ((v << 8) & 0xFF0000) | ((v << 24) & 0xFF000000u);
}

/* The range a policy allows for an integer type: from the policy itself
 * or, without a bound, the type's own range. */
static void nla_get_range_unsigned(const struct nla_policy *pt, uint64_t *min,
				   uint64_t *max)
{
	*min = 0;
	switch (pt->type) {
	case NLA_U8:
		*max = 0xFF;
		break;
	case NLA_U16:
	case NLA_BE16:
	case NLA_BINARY:
		*max = 0xFFFF;
		break;
	case NLA_U32:
	case NLA_BE32:
		*max = 0xFFFFFFFFu;
		break;
	default:
		*max = ~0ULL;
		break;
	}
	switch (pt->validation_type) {
	case NLA_VALIDATE_RANGE:
	case NLA_VALIDATE_RANGE_WARN_TOO_LONG:
		*min = (uint64_t)(int64_t)pt->min;
		*max = (uint64_t)(int64_t)pt->max;
		break;
	case NLA_VALIDATE_RANGE_PTR:
		*min = pt->range->min;
		*max = pt->range->max;
		break;
	case NLA_VALIDATE_MIN:
		*min = (uint64_t)(int64_t)pt->min;
		break;
	case NLA_VALIDATE_MAX:
		*max = (uint64_t)(int64_t)pt->max;
		break;
	default:
		break;
	}
}

static void nla_get_range_signed(const struct nla_policy *pt, int64_t *min,
				 int64_t *max)
{
	switch (pt->type) {
	case NLA_S8:
		*min = -128;
		*max = 127;
		break;
	case NLA_S16:
		*min = -32768;
		*max = 32767;
		break;
	case NLA_S32:
		*min = -2147483647LL - 1;
		*max = 2147483647LL;
		break;
	default:
		*min = -9223372036854775807LL - 1;
		*max = 9223372036854775807LL;
		break;
	}
	switch (pt->validation_type) {
	case NLA_VALIDATE_RANGE:
		*min = pt->min;
		*max = pt->max;
		break;
	case NLA_VALIDATE_RANGE_PTR:
		*min = pt->range_signed->min;
		*max = pt->range_signed->max;
		break;
	case NLA_VALIDATE_MIN:
		*min = pt->min;
		break;
	case NLA_VALIDATE_MAX:
		*max = pt->max;
		break;
	default:
		break;
	}
}

static int nla_validate_range_unsigned(const struct nla_policy *pt,
				       const struct nlattr *nla,
				       struct netlink_ext_ack *extack,
				       unsigned int validate)
{
	uint64_t value, min, max;

	switch (pt->type) {
	case NLA_U8:
		value = nla_get_u8(nla);
		break;
	case NLA_U16:
		value = nla_get_u16(nla);
		break;
	case NLA_U32:
		value = nla_get_u32(nla);
		break;
	case NLA_U64:
	case NLA_MSECS:
		value = nla_get_u64(nla);
		break;
	case NLA_UINT:
		value = nla_get_uint(nla);
		break;
	case NLA_BE16:
		value = bswap16(nla_get_u16(nla));
		break;
	case NLA_BE32:
		value = bswap32(nla_get_u32(nla));
		break;
	case NLA_BINARY:
		value = nla_len(nla);
		break;
	default:
		return -EINVAL;
	}
	nla_get_range_unsigned(pt, &min, &max);
	if (pt->validation_type == NLA_VALIDATE_RANGE_WARN_TOO_LONG &&
	    pt->type == NLA_BINARY && value > max) {
		/* Too long is tolerated (only noted) unless the parse is
		 * strict about lengths. */
		if (validate & NL_VALIDATE_STRICT_ATTRS) {
			NL_SET_ERR_MSG_ATTR_POL(extack, nla, pt,
						"invalid attribute length");
			return -EINVAL;
		}
		return 0;
	}
	if (value < min || value > max) {
		if (pt->type == NLA_BINARY)
			NL_SET_ERR_MSG_ATTR_POL(extack, nla, pt,
						"binary attribute size out of range");
		else
			NL_SET_ERR_MSG_ATTR_POL(extack, nla, pt,
						"integer out of range");
		return -ERANGE;
	}
	return 0;
}

static int nla_validate_range_signed(const struct nla_policy *pt,
				     const struct nlattr *nla,
				     struct netlink_ext_ack *extack)
{
	int64_t value, min, max;

	switch (pt->type) {
	case NLA_S8:
		value = nla_get_s8(nla);
		break;
	case NLA_S16:
		value = nla_get_s16(nla);
		break;
	case NLA_S32:
		value = nla_get_s32(nla);
		break;
	case NLA_S64:
		value = nla_get_s64(nla);
		break;
	case NLA_SINT:
		value = nla_get_sint(nla);
		break;
	default:
		return -EINVAL;
	}
	nla_get_range_signed(pt, &min, &max);
	if (value < min || value > max) {
		NL_SET_ERR_MSG_ATTR_POL(extack, nla, pt, "integer out of range");
		return -ERANGE;
	}
	return 0;
}

static int nla_validate_int_range(const struct nla_policy *pt,
				  const struct nlattr *nla,
				  struct netlink_ext_ack *extack,
				  unsigned int validate)
{
	if (nla_type_is_uint(pt->type) || pt->type == NLA_BINARY)
		return nla_validate_range_unsigned(pt, nla, extack, validate);
	if (nla_type_is_sint(pt->type))
		return nla_validate_range_signed(pt, nla, extack);
	WARN_ON_ONCE(1); // a range on a type without one: a policy bug
	return -EINVAL;
}

static int nla_validate_mask(const struct nla_policy *pt,
			     const struct nlattr *nla,
			     struct netlink_ext_ack *extack)
{
	uint64_t value;

	switch (pt->type) {
	case NLA_U8:
		value = nla_get_u8(nla);
		break;
	case NLA_U16:
		value = nla_get_u16(nla);
		break;
	case NLA_U32:
		value = nla_get_u32(nla);
		break;
	case NLA_U64:
		value = nla_get_u64(nla);
		break;
	case NLA_UINT:
		value = nla_get_uint(nla);
		break;
	case NLA_BE16:
		value = bswap16(nla_get_u16(nla));
		break;
	case NLA_BE32:
		value = bswap32(nla_get_u32(nla));
		break;
	default:
		return -EINVAL;
	}
	if (value & ~(uint64_t)pt->mask) {
		NL_SET_ERR_MSG_ATTR_POL(extack, nla, pt, "reserved bit set");
		return -EINVAL;
	}
	return 0;
}

static int nla_validate_parse(const struct nlattr *head, int len, int maxtype,
			      const struct nla_policy *policy,
			      unsigned int validate,
			      struct netlink_ext_ack *extack,
			      struct nlattr **tb, unsigned int depth);

static int nla_validate_array(const struct nlattr *head, int len, int maxtype,
			      const struct nla_policy *policy,
			      unsigned int validate,
			      struct netlink_ext_ack *extack, unsigned int depth)
{
	const struct nlattr *entry;
	int rem;

	nla_for_each_attr(entry, head, len, rem) {
		int ret;

		if (nla_len(entry) == 0)
			continue;
		if (nla_len(entry) < NLA_HDRLEN) {
			NL_SET_ERR_MSG_ATTR_POL(extack, entry, policy,
						"Array element too short");
			return -ERANGE;
		}
		ret = nla_validate_parse(nla_data(entry), nla_len(entry),
					 maxtype, policy, validate, extack,
					 NULL, depth + 1);
		if (ret < 0)
			return ret;
	}
	return 0;
}

static int memchr_nul(const void *p, int n)
{
	const uint8_t *c = (const uint8_t *)p;

	for (int i = 0; i < n; i++)
		if (!c[i])
			return 1;
	return 0;
}

/* One attribute against its policy entry. */
static int validate_nla(const struct nlattr *nla, int maxtype,
			const struct nla_policy *policy, unsigned int validate,
			struct netlink_ext_ack *extack, unsigned int depth)
{
	uint16_t strict_start_type = policy[0].strict_start_type;
	const struct nla_policy *pt;
	int minlen = 0, attrlen = nla_len(nla), type = nla_type(nla);
	int err = -ERANGE;

	if (strict_start_type && type >= strict_start_type)
		validate |= NL_VALIDATE_STRICT;
	if (type <= 0 || type > maxtype)
		return 0;
	pt = &policy[type];
	if (pt->type > NLA_TYPE_MAX) {
		WARN_ON_ONCE(1); // a policy bug
		return -EINVAL;
	}

	if (nla_attr_len[pt->type] && attrlen != nla_attr_len[pt->type]) {
		if (validate & NL_VALIDATE_STRICT_ATTRS) {
			NL_SET_ERR_MSG_ATTR_POL(extack, nla, pt,
						"invalid attribute length");
			return -EINVAL;
		}
	}

	if (validate & NL_VALIDATE_NESTED) {
		if ((pt->type == NLA_NESTED || pt->type == NLA_NESTED_ARRAY) &&
		    !(nla->nla_type & NLA_F_NESTED)) {
			NL_SET_ERR_MSG_ATTR_POL(extack, nla, pt,
						"NLA_F_NESTED is missing");
			return -EINVAL;
		}
		if (pt->type != NLA_NESTED && pt->type != NLA_NESTED_ARRAY &&
		    pt->type != NLA_UNSPEC && (nla->nla_type & NLA_F_NESTED)) {
			NL_SET_ERR_MSG_ATTR_POL(extack, nla, pt,
						"NLA_F_NESTED not expected");
			return -EINVAL;
		}
	}

	switch (pt->type) {
	case NLA_REJECT:
		if (pt->reject_message)
			NL_SET_ERR_MSG_ATTR_POL(extack, nla, pt,
						pt->reject_message);
		else
			NL_SET_ERR_MSG_ATTR_POL(extack, nla, pt,
						"Attribute not allowed");
		return -EINVAL;

	case NLA_FLAG:
		if (attrlen > 0)
			goto out_err;
		break;

	case NLA_SINT:
	case NLA_UINT:
		if (attrlen != 4 && attrlen != 8) {
			NL_SET_ERR_MSG_ATTR_POL(extack, nla, pt,
						"invalid attribute length");
			return -EINVAL;
		}
		break;

	case NLA_BITFIELD32: {
		struct nla_bitfield32 bf;

		if (attrlen != sizeof(struct nla_bitfield32))
			goto out_err;
		bf = nla_get_bitfield32(nla);
		if (bf.value & ~bf.selector) {
			NL_SET_ERR_MSG_ATTR(extack, nla,
					    "bits set in value outside of the selector");
			return -EINVAL;
		}
		if (bf.selector & ~pt->bitfield32_valid ||
		    bf.value & ~pt->bitfield32_valid) {
			NL_SET_ERR_MSG_ATTR_POL(extack, nla, pt,
						"Unexpected bits in bitfield32");
			return -EINVAL;
		}
		break;
	}

	case NLA_NUL_STRING:
		if (pt->len)
			minlen = attrlen < pt->len + 1 ? attrlen : pt->len + 1;
		else
			minlen = attrlen;
		if (!minlen || !memchr_nul(nla_data(nla), minlen)) {
			NL_SET_ERR_MSG_ATTR_POL(extack, nla, pt,
						"invalid attribute length");
			return -EINVAL;
		}
		__attribute__((fallthrough));
	case NLA_STRING:
		if (attrlen < 1)
			goto out_err;
		if (pt->len) {
			const char *buf = (const char *)nla_data(nla);
			int l = attrlen;

			if (buf[l - 1] == '\0')
				l--;
			if (l > pt->len)
				goto out_err;
		}
		break;

	case NLA_BINARY:
		if (pt->len && attrlen > pt->len)
			goto out_err;
		break;

	case NLA_NESTED:
		/* An empty nest is allowed (some protocols send them to
		 * clear something). */
		if (attrlen == 0)
			break;
		if (attrlen < NLA_HDRLEN)
			goto out_err;
		if (pt->nested_policy) {
			err = nla_validate_parse(nla_data(nla), attrlen, pt->len,
						 pt->nested_policy, validate,
						 extack, NULL, depth + 1);
			if (err < 0)
				return err; // extack set by the inner parse
		}
		break;

	case NLA_NESTED_ARRAY:
		if (attrlen == 0)
			break;
		if (attrlen < NLA_HDRLEN)
			goto out_err;
		if (pt->nested_policy) {
			err = nla_validate_array(nla_data(nla), attrlen, pt->len,
						 pt->nested_policy, validate,
						 extack, depth);
			if (err < 0)
				return err;
		}
		break;

	case NLA_UNSPEC:
		if (validate & NL_VALIDATE_UNSPEC) {
			NL_SET_ERR_MSG_ATTR(extack, nla, "Unsupported attribute");
			return -EINVAL;
		}
		if (attrlen < pt->len)
			goto out_err;
		break;

	default:
		if (pt->len)
			minlen = pt->len;
		else
			minlen = nla_attr_minlen[pt->type];
		if (attrlen < minlen)
			goto out_err;
		break;
	}

	// further validation
	switch (pt->validation_type) {
	case NLA_VALIDATE_NONE:
		break;
	case NLA_VALIDATE_RANGE_PTR:
	case NLA_VALIDATE_RANGE:
	case NLA_VALIDATE_RANGE_WARN_TOO_LONG:
	case NLA_VALIDATE_MIN:
	case NLA_VALIDATE_MAX:
		err = nla_validate_int_range(pt, nla, extack, validate);
		if (err)
			return err;
		break;
	case NLA_VALIDATE_MASK:
		err = nla_validate_mask(pt, nla, extack);
		if (err)
			return err;
		break;
	case NLA_VALIDATE_FUNCTION:
		if (pt->validate) {
			err = pt->validate(nla, extack);
			if (err < 0) {
				NL_SET_BAD_ATTR_POLICY(extack, nla, pt);
				return err;
			}
		}
		break;
	}
	return 0;

out_err:
	NL_SET_ERR_MSG_ATTR_POL(extack, nla, pt, "Attribute failed policy validation");
	return err;
}

static int nla_validate_parse(const struct nlattr *head, int len, int maxtype,
			      const struct nla_policy *policy,
			      unsigned int validate,
			      struct netlink_ext_ack *extack,
			      struct nlattr **tb, unsigned int depth)
{
	const struct nlattr *nla;
	int rem;

	if (depth >= NL_MAX_POLICY_DEPTH) {
		NL_SET_ERR_MSG(extack, "allowed policy recursion depth exceeded");
		return -EINVAL;
	}
	if (maxtype < 0)
		return -EINVAL;
	if (tb)
		mm_memset(tb, 0, sizeof(struct nlattr *) * (size_t)(maxtype + 1));
	if (len < 0)
		len = 0;

	nla_for_each_attr(nla, head, len, rem) {
		int type = nla_type(nla);

		if (type == 0 || type > maxtype) {
			if (validate & NL_VALIDATE_MAXTYPE) {
				NL_SET_ERR_MSG_ATTR(extack, nla,
						    "Unknown attribute type");
				return -EINVAL;
			}
			continue;
		}
		if (policy) {
			int err = validate_nla(nla, maxtype, policy, validate,
					       extack, depth);

			if (err < 0)
				return err;
		}
		if (tb)
			tb[type] = (struct nlattr *)nla;
	}

	if (rem > 0 && (validate & NL_VALIDATE_TRAILING)) {
		NL_SET_ERR_MSG(extack, "bytes leftover after parsing attributes");
		return -EINVAL;
	}
	return 0;
}

int __nla_parse(struct nlattr **tb, int maxtype, const struct nlattr *head,
		int len, const struct nla_policy *policy, unsigned int validate,
		struct netlink_ext_ack *extack)
{
	return nla_validate_parse(head, len, maxtype, policy, validate, extack,
				  tb, 0);
}

int __nla_validate(const struct nlattr *head, int len, int maxtype,
		   const struct nla_policy *policy, unsigned int validate,
		   struct netlink_ext_ack *extack)
{
	return nla_validate_parse(head, len, maxtype, policy, validate, extack,
				  NULL, 0);
}

int __nlmsg_parse(const struct nlmsghdr *nlh, int hdrlen, struct nlattr **tb,
		  int maxtype, const struct nla_policy *policy,
		  unsigned int validate, struct netlink_ext_ack *extack)
{
	if (hdrlen < 0 || nlh->nlmsg_len < (uint32_t)nlmsg_msg_size(hdrlen)) {
		NL_SET_ERR_MSG(extack, "Invalid header length");
		return -EINVAL;
	}
	return __nla_parse(tb, maxtype, nlmsg_attrdata(nlh, hdrlen),
			   nlmsg_attrlen(nlh, hdrlen), policy, validate,
			   extack);
}

/* ===========================================================================
 * Access helpers
 * ======================================================================== */

int nla_memcpy(void *dest, const struct nlattr *src, int count)
{
	int minlen = nla_len(src) < count ? nla_len(src) : count;

	if (minlen < 0)
		minlen = 0;
	mm_memcpy(dest, nla_data(src), (size_t)minlen);
	if (count > minlen)
		mm_memset((uint8_t *)dest + minlen, 0, (size_t)(count - minlen));
	return minlen;
}

int nla_strscpy(char *dst, const struct nlattr *nla, size_t dstsize)
{
	size_t srclen = nla_len(nla);
	const char *src = (const char *)nla_data(nla);
	int ret;
	size_t len;

	if (dstsize == 0 || dstsize > 0x7FFFFFFF)
		return -E2BIG;
	if (srclen > 0 && src[srclen - 1] == '\0')
		srclen--;
	for (len = 0; len < srclen && src[len]; len++)
		;
	if (len >= dstsize) {
		len = dstsize - 1;
		ret = -E2BIG;
	} else {
		ret = (int)len;
	}
	mm_memcpy(dst, src, len);
	mm_memset(dst + len, 0, dstsize - len);
	return ret;
}

int nla_strcmp(const struct nlattr *nla, const char *str)
{
	int len = 0, attrlen = nla_len(nla);
	const char *buf = (const char *)nla_data(nla);

	while (str[len])
		len++;
	if (attrlen > 0 && buf[attrlen - 1] == '\0')
		attrlen--;
	if (attrlen != len)
		return attrlen - len;
	for (int i = 0; i < len; i++)
		if (buf[i] != str[i])
			return (uint8_t)buf[i] - (uint8_t)str[i];
	return 0;
}

int nla_memcmp(const struct nlattr *nla, const void *data, size_t size)
{
	int d = (int)nla_len(nla) - (int)size;
	const uint8_t *a = (const uint8_t *)nla_data(nla);
	const uint8_t *b = (const uint8_t *)data;

	if (d)
		return d;
	for (size_t i = 0; i < size; i++)
		if (a[i] != b[i])
			return (int)a[i] - (int)b[i];
	return 0;
}

struct nlattr *nla_find(const struct nlattr *head, int len, int attrtype)
{
	const struct nlattr *nla;
	int rem;

	nla_for_each_attr(nla, head, len, rem)
		if (nla_type(nla) == attrtype)
			return (struct nlattr *)nla;
	return NULL;
}

/* ===========================================================================
 * Building
 * ======================================================================== */

static struct nlattr *__nla_reserve(sk_buff_t *skb, int attrtype, int attrlen)
{
	struct nlattr *nla;

	nla = (struct nlattr *)skb_append(skb, (uint32_t)nla_total_size(attrlen));
	nla->nla_type = (uint16_t)attrtype;
	nla->nla_len = (uint16_t)nla_attr_size(attrlen);
	mm_memset((uint8_t *)nla + nla->nla_len, 0, (size_t)nla_padlen(attrlen));
	return nla;
}

struct nlattr *nla_reserve(sk_buff_t *skb, int attrtype, int attrlen)
{
	if (attrlen < 0 || attrlen > 0xFFFF - NLA_HDRLEN ||
	    skb_tailroom(skb) < (uint32_t)nla_total_size(attrlen))
		return NULL;
	return __nla_reserve(skb, attrtype, attrlen);
}

struct nlattr *nla_reserve_64bit(sk_buff_t *skb, int attrtype, int attrlen,
				 int padattr)
{
	(void)padattr; // no padding needed here (nla_need_padding_for_64bit)
	return nla_reserve(skb, attrtype, attrlen);
}

void *nla_reserve_nohdr(sk_buff_t *skb, int attrlen)
{
	uint8_t *p;

	if (attrlen < 0 || skb_tailroom(skb) < (uint32_t)NLA_ALIGN(attrlen))
		return NULL;
	p = skb_append(skb, (uint32_t)NLA_ALIGN(attrlen));
	mm_memset(p + attrlen, 0, (size_t)(NLA_ALIGN(attrlen) - attrlen));
	return p;
}

int nla_put(sk_buff_t *skb, int attrtype, int attrlen, const void *data)
{
	struct nlattr *nla = nla_reserve(skb, attrtype, attrlen);

	if (!nla)
		return -EMSGSIZE;
	if (attrlen)
		mm_memcpy(nla_data(nla), data, (size_t)attrlen);
	return 0;
}

int nla_put_64bit(sk_buff_t *skb, int attrtype, int attrlen, const void *data,
		  int padattr)
{
	(void)padattr;
	return nla_put(skb, attrtype, attrlen, data);
}

int nla_put_nohdr(sk_buff_t *skb, int attrlen, const void *data)
{
	void *p = nla_reserve_nohdr(skb, attrlen);

	if (!p)
		return -EMSGSIZE;
	if (attrlen)
		mm_memcpy(p, data, (size_t)attrlen);
	return 0;
}

int nla_append(sk_buff_t *skb, int attrlen, const void *data)
{
	if (attrlen < 0 || skb_tailroom(skb) < (uint32_t)attrlen)
		return -EMSGSIZE;
	if (attrlen)
		mm_memcpy(skb_append(skb, (uint32_t)attrlen), data,
			  (size_t)attrlen);
	return 0;
}

int nla_put_string(sk_buff_t *skb, int attrtype, const char *str)
{
	int len = 0;

	while (str[len])
		len++;
	return nla_put(skb, attrtype, len + 1, str);
}

struct nlattr *nla_nest_start_noflag(sk_buff_t *skb, int attrtype)
{
	struct nlattr *start = (struct nlattr *)skb->tail;

	if (nla_put(skb, attrtype, 0, NULL) < 0)
		return NULL;
	return start;
}

int nla_nest_end(sk_buff_t *skb, struct nlattr *start)
{
	uint32_t len = (uint32_t)(skb->tail - (uint8_t *)start);

	if (len > 0xFFFF) {
		/* More than an attribute can say: the nest cannot be
		 * expressed; drop it so the message stays well formed. */
		WARN_ON_ONCE(1);
		nla_nest_cancel(skb, start);
		return -EMSGSIZE;
	}
	start->nla_len = (uint16_t)len;
	return (int)skb->len;
}

void nla_nest_cancel(sk_buff_t *skb, struct nlattr *start)
{
	nlmsg_trim(skb, start);
}

/* ===========================================================================
 * Messages
 * ======================================================================== */

sk_buff_t *nlmsg_new(size_t payload, unsigned int flags)
{
	uint32_t size = (uint32_t)nlmsg_total_size((int)payload);
	sk_buff_t *skb;

	(void)flags;
	if (payload > SKB_MAX_ALLOC - NLMSG_HDRLEN)
		return NULL;
	/* The smallest buffer that holds it (netlink needs no headroom), so
	 * the receiver is charged about what the message is. */
	skb = skb_alloc_fit(0, size);
	if (!skb)
		skb = skb_alloc_headroom(0, size);
	// a kernel message: sent by port 0, to no group (NETLINK_CB)
	if (skb)
		mm_memset(&NETLINK_CB(skb), 0, sizeof(struct netlink_skb_parms));
	return skb;
}

struct nlmsghdr *nlmsg_put(sk_buff_t *skb, uint32_t portid, uint32_t seq,
			   int type, int payload, int flags)
{
	struct nlmsghdr *nlh;
	int size = nlmsg_msg_size(payload);

	if (payload < 0 || skb_tailroom(skb) < (uint32_t)nlmsg_total_size(payload))
		return NULL;
	nlh = (struct nlmsghdr *)skb_append(skb, (uint32_t)NLMSG_ALIGN(size));
	nlh->nlmsg_type = (uint16_t)type;
	nlh->nlmsg_len = (uint32_t)size;
	nlh->nlmsg_flags = (uint16_t)flags;
	nlh->nlmsg_pid = portid;
	nlh->nlmsg_seq = seq;
	mm_memset((uint8_t *)nlmsg_data(nlh), 0, (size_t)NLMSG_ALIGN(payload));
	return nlh;
}

void *nlmsg_append(sk_buff_t *skb, uint32_t size)
{
	uint8_t *p;

	if (skb_tailroom(skb) < NLMSG_ALIGN(size))
		return NULL;
	p = skb_append(skb, NLMSG_ALIGN(size));
	mm_memset(p, 0, NLMSG_ALIGN(size));
	return p;
}

void nlmsg_trim(sk_buff_t *skb, const void *mark)
{
	if (mark) {
		const uint8_t *m = (const uint8_t *)mark;

		if (WARN_ON_ONCE(m < skb->data || m > skb->tail))
			return;
		skb_trim(skb, (uint32_t)(m - skb->data));
	}
}

void netlink_ext_ack_fmt(struct netlink_ext_ack *extack, const char *fmt, ...)
{
	va_list ap;

	if (!extack)
		return;
	__builtin_va_start(ap, fmt);
	kvsnprintf(extack->_msg_buf, sizeof(extack->_msg_buf), fmt, ap);
	__builtin_va_end(ap);
	extack->_msg = extack->_msg_buf;
}

/* ===========================================================================
 * Policy descriptions (NLMSGERR_ATTR_POLICY)
 * ======================================================================== */

int netlink_policy_dump_attr_size_estimate(const struct nla_policy *pt)
{
	(void)pt;
	// a nest with the type and at most two values or lengths
	return nla_total_size(0) + nla_total_size(sizeof(uint32_t)) +
	       2 * nla_total_size_64bit(sizeof(uint64_t)) +
	       nla_total_size(sizeof(uint32_t));
}

int netlink_policy_dump_write_attr(sk_buff_t *skb, const struct nla_policy *pt,
				   int nestattr)
{
	struct nlattr *nest = nla_nest_start(skb, nestattr);
	uint32_t type = NL_ATTR_TYPE_INVALID;

	if (!nest)
		return -EMSGSIZE;
	switch (pt->type) {
	case NLA_U8:
	case NLA_U16:
	case NLA_U32:
	case NLA_U64:
	case NLA_UINT:
	case NLA_BE16:
	case NLA_BE32:
	case NLA_MSECS: {
		uint64_t min, max;

		type = pt->type == NLA_U8 ? NL_ATTR_TYPE_U8 :
		       pt->type == NLA_U16 || pt->type == NLA_BE16 ?
					    NL_ATTR_TYPE_U16 :
		       pt->type == NLA_U32 || pt->type == NLA_BE32 ?
					    NL_ATTR_TYPE_U32 :
		       pt->type == NLA_UINT ? NL_ATTR_TYPE_UINT :
					      NL_ATTR_TYPE_U64;
		if (pt->validation_type == NLA_VALIDATE_MASK) {
			if (nla_put_u64_64bit(skb, NL_POLICY_TYPE_ATTR_MASK,
					      pt->mask,
					      NL_POLICY_TYPE_ATTR_PAD))
				goto nla_put_failure;
			break;
		}
		if (pt->validation_type == NLA_VALIDATE_FUNCTION)
			break;
		nla_get_range_unsigned(pt, &min, &max);
		if (nla_put_u64_64bit(skb, NL_POLICY_TYPE_ATTR_MIN_VALUE_U, min,
				      NL_POLICY_TYPE_ATTR_PAD) ||
		    nla_put_u64_64bit(skb, NL_POLICY_TYPE_ATTR_MAX_VALUE_U, max,
				      NL_POLICY_TYPE_ATTR_PAD))
			goto nla_put_failure;
		break;
	}
	case NLA_S8:
	case NLA_S16:
	case NLA_S32:
	case NLA_S64:
	case NLA_SINT: {
		int64_t min, max;

		type = pt->type == NLA_S8 ? NL_ATTR_TYPE_S8 :
		       pt->type == NLA_S16 ? NL_ATTR_TYPE_S16 :
		       pt->type == NLA_S32 ? NL_ATTR_TYPE_S32 :
		       pt->type == NLA_SINT ? NL_ATTR_TYPE_SINT :
					      NL_ATTR_TYPE_S64;
		if (pt->validation_type == NLA_VALIDATE_FUNCTION)
			break;
		nla_get_range_signed(pt, &min, &max);
		if (nla_put_s64(skb, NL_POLICY_TYPE_ATTR_MIN_VALUE_S, min,
				NL_POLICY_TYPE_ATTR_PAD) ||
		    nla_put_s64(skb, NL_POLICY_TYPE_ATTR_MAX_VALUE_S, max,
				NL_POLICY_TYPE_ATTR_PAD))
			goto nla_put_failure;
		break;
	}
	case NLA_BITFIELD32:
		type = NL_ATTR_TYPE_BITFIELD32;
		if (nla_put_u32(skb, NL_POLICY_TYPE_ATTR_BITFIELD32_MASK,
				pt->bitfield32_valid))
			goto nla_put_failure;
		break;
	case NLA_STRING:
	case NLA_NUL_STRING:
	case NLA_BINARY:
		type = pt->type == NLA_STRING ? NL_ATTR_TYPE_STRING :
		       pt->type == NLA_NUL_STRING ? NL_ATTR_TYPE_NUL_STRING :
						    NL_ATTR_TYPE_BINARY;
		if (pt->validation_type == NLA_VALIDATE_RANGE ||
		    pt->validation_type == NLA_VALIDATE_RANGE_WARN_TOO_LONG) {
			uint64_t min, max;

			nla_get_range_unsigned(pt, &min, &max);
			if (min &&
			    nla_put_u32(skb, NL_POLICY_TYPE_ATTR_MIN_LENGTH,
					(uint32_t)min))
				goto nla_put_failure;
			if (max < 0xFFFF &&
			    nla_put_u32(skb, NL_POLICY_TYPE_ATTR_MAX_LENGTH,
					(uint32_t)max))
				goto nla_put_failure;
		} else if (pt->len &&
			   nla_put_u32(skb, NL_POLICY_TYPE_ATTR_MAX_LENGTH,
				       pt->len)) {
			goto nla_put_failure;
		}
		break;
	case NLA_NESTED:
		type = NL_ATTR_TYPE_NESTED;
		break;
	case NLA_NESTED_ARRAY:
		type = NL_ATTR_TYPE_NESTED_ARRAY;
		break;
	case NLA_FLAG:
		type = NL_ATTR_TYPE_FLAG;
		break;
	case NLA_UNSPEC:
		if (pt->len &&
		    nla_put_u32(skb, NL_POLICY_TYPE_ATTR_MIN_LENGTH, pt->len))
			goto nla_put_failure;
		type = NL_ATTR_TYPE_BINARY;
		break;
	default:
		break; // NLA_REJECT: described as invalid
	}
	if (nla_put_u32(skb, NL_POLICY_TYPE_ATTR_TYPE, type))
		goto nla_put_failure;
	nla_nest_end(skb, nest);
	return 0;

nla_put_failure:
	nla_nest_cancel(skb, nest);
	return -EMSGSIZE;
}
