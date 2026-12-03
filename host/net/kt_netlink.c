/* Kernel-side probes for the netlink, generic netlink, rtnetlink, packet
 * socket and classic BPF tests of the network harness (t_netlink.c).
 *
 * Compiled into every stack instance next to the real kernel/net sources
 * (host/test-net.sh); the host side calls them as n0_kt_nl_*().  Each
 * returns 0 on success or the line of the failed check, with a message in
 * kt_msg.  Sockets are driven through the socket layer's entry points
 * (sock_create, sock_sendmsg, sock_recvmsg, the family's bind) with host
 * buffers as the "user" memory, as the harness does everywhere.
 *
 * Copyright (C) 2026 The LikeOS Project */
#include <kernel/net/net.h>
#include <kernel/net/skb.h>
#include <kernel/net/softirq.h>
#include <kernel/net/netdevice.h>
#include <kernel/net/fib.h>
#include <kernel/net/ip.h>
#include <kernel/net/netlink/netlink.h>
#include <kernel/net/netlink/genetlink.h>
#include <kernel/net/netlink/rtnetlink.h>
#include <kernel/net/packet/packet.h>
#include <kernel/mm/memory.h>
#include <kernel/io/console.h>
#include <kernel/ke/syscall.h>
#include "kstubs.h"
#include <kernel/dev/rand/random.h>

static int kt_memcmp(const void *a, const void *b, size_t n)
{
	const unsigned char *x = a, *y = b;

	for (size_t i = 0; i < n; i++)
		if (x[i] != y[i])
			return x[i] < y[i] ? -1 : 1;
	return 0;
}

extern char kt_msg[256];

#define KT(cond, ...)                                                   \
	do {                                                            \
		if (!(cond)) {                                          \
			ksnprintf(kt_msg, sizeof(kt_msg), __VA_ARGS__); \
			return __LINE__;                                \
		}                                                       \
	} while (0)
#define KTRUN(call)                       \
	do {                                \
		int line_ = (call);         \
		if (line_)                  \
			return line_;       \
	} while (0)

#define IFF_UP_ 0x1
#define IFF_RUNNING_ 0x40
#define IFF_LOOPBACK_ 0x8

/* ===========================================================================
 * Helpers: a message builder and the socket calls
 * ======================================================================== */

struct nlb {
	uint8_t buf[16384];
	uint32_t len;
	struct nlmsghdr *cur;
};

static struct nlmsghdr *nlb_msg(struct nlb *b, uint16_t type, uint16_t flags,
				uint32_t seq, const void *hdr, int hdrlen)
{
	struct nlmsghdr *nlh = (struct nlmsghdr *)(b->buf + b->len);

	mm_memset(nlh, 0, (size_t)NLMSG_SPACE(hdrlen));
	nlh->nlmsg_type = type;
	nlh->nlmsg_flags = flags;
	nlh->nlmsg_seq = seq;
	nlh->nlmsg_len = (uint32_t)NLMSG_LENGTH(hdrlen);
	if (hdrlen)
		mm_memcpy(NLMSG_DATA(nlh), hdr, (size_t)hdrlen);
	b->cur = nlh;
	b->len += NLMSG_ALIGN(nlh->nlmsg_len);
	return nlh;
}

static struct nlattr *nlb_attr(struct nlb *b, uint16_t type, const void *data,
			       int len)
{
	struct nlattr *nla = (struct nlattr *)(b->buf + b->len);
	int total = NLA_ALIGN(NLA_HDRLEN + len);

	mm_memset(nla, 0, (size_t)total);
	nla->nla_type = type;
	nla->nla_len = (uint16_t)(NLA_HDRLEN + len);
	if (len)
		mm_memcpy((uint8_t *)nla + NLA_HDRLEN, data, (size_t)len);
	b->len += (uint32_t)total;
	b->cur->nlmsg_len = (uint32_t)(b->buf + b->len - (uint8_t *)b->cur);
	return nla;
}

static void nlb_u32(struct nlb *b, uint16_t type, uint32_t v)
{
	nlb_attr(b, type, &v, 4);
}

static void nlb_u8(struct nlb *b, uint16_t type, uint8_t v)
{
	nlb_attr(b, type, &v, 1);
}

static void nlb_str(struct nlb *b, uint16_t type, const char *s)
{
	int n = 0;

	while (s[n])
		n++;
	nlb_attr(b, type, s, n + 1);
}

static struct nlattr *nlb_nest(struct nlb *b, uint16_t type)
{
	return nlb_attr(b, type | NLA_F_NESTED, NULL, 0);
}

static void nlb_nest_end(struct nlb *b, struct nlattr *nest)
{
	nest->nla_len = (uint16_t)(b->buf + b->len - (uint8_t *)nest);
}

static void nlb_reset(struct nlb *b)
{
	b->len = 0;
	b->cur = NULL;
}

static int nl_open(int proto)
{
	return sock_create(AF_NETLINK, SOCK_RAW, proto);
}

static int nl_bind(int fd, uint32_t pid, uint32_t groups)
{
	struct sockaddr_nl a = { .nl_family = AF_NETLINK, .nl_pid = pid,
				 .nl_groups = groups };
	net_socket_t *s = sock_family_get(fd);

	return s ? s->pops->bind(s, &a, sizeof(a)) : -EBADF;
}

static uint32_t nl_portid(int fd)
{
	struct sockaddr_nl a;
	socklen_t len = sizeof(a);
	net_socket_t *s = sock_family_get(fd);

	if (!s || s->pops->getname(s, &a, &len, 0))
		return 0;
	return a.nl_pid;
}

static int nl_sendbuf(int fd, const void *buf, size_t len)
{
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };
	struct msghdr m;

	mm_memset(&m, 0, sizeof(m));
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	return sock_sendmsg(fd, &m, 0);
}

static int nl_send(int fd, struct nlb *b)
{
	return nl_sendbuf(fd, b->buf, b->len);
}

/* One datagram (nonblocking): the bytes, or -errno. */
static int nl_recv(int fd, void *buf, size_t len, int flags,
		   struct sockaddr_nl *from, void *ctl, size_t *ctllen)
{
	struct sockaddr_nl a;
	struct iovec iov = { .iov_base = buf, .iov_len = len };
	struct msghdr m;
	int r;

	softirq_drain();
	mm_memset(&m, 0, sizeof(m));
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_name = &a;
	m.msg_namelen = sizeof(a);
	if (ctl) {
		m.msg_control = ctl;
		m.msg_controllen = *ctllen;
	}
	r = sock_recvmsg(fd, &m, flags | MSG_DONTWAIT);
	if (r >= 0 && from)
		*from = a;
	if (ctl)
		*ctllen = m.msg_controllen;
	return r;
}

static int set_int(int fd, int level, int opt, int v)
{
	return sock_setsockopt(fd, level, opt, &v, sizeof(v));
}

/* The NLMSG_ERROR answer to the last request: its error, or 1 when the
 * next message is no error message, 2 when there is none. */
static int nl_ack(int fd, uint8_t *buf, size_t len, struct nlmsghdr **out)
{
	int n = nl_recv(fd, buf, len, 0, NULL, NULL, NULL);
	struct nlmsghdr *h = (struct nlmsghdr *)buf;

	if (n < 0)
		return 2;
	if (out)
		*out = h;
	if (n < (int)sizeof(*h) || h->nlmsg_type != NLMSG_ERROR)
		return 1;
	return ((struct nlmsgerr *)NLMSG_DATA(h))->error;
}

static net_device_t *eth0(void)
{
	return net_get_default_device();
}

/* ===========================================================================
 * Attributes and policies (no sockets)
 * ======================================================================== */

enum {
	TA_UNSPEC,
	TA_U8,
	TA_U32,
	TA_STR,
	TA_NSTR,
	TA_BIN,
	TA_FLAG,
	TA_RANGE,
	TA_MASK,
	TA_BF,
	TA_REJ,
	TA_NEST,
	TA_ARR,
	TA_S32,
	TA_FULL,
	TA_FN,
	TA_EXACTW,
	TA_UINT,
	TA_MINLEN,
	TA_STRICT,
	TA_MAX = TA_STRICT
};

static int fn_calls;
static int fn_validate(const struct nlattr *attr, struct netlink_ext_ack *ea)
{
	fn_calls++;
	if (nla_get_u32(attr) == 13) {
		NL_SET_ERR_MSG(ea, "unlucky");
		return -EINVAL;
	}
	return 0;
}

static const struct nla_policy inner_pol[3] = {
	[1] = { .type = NLA_U16 },
	[2] = NLA_POLICY_RANGE(NLA_U8, 0, 3),
};
static const struct netlink_range_validation full_range = { .min = 1000,
							    .max = 70000 };
static const struct nla_policy test_pol[TA_MAX + 1] = {
	[TA_UNSPEC] = { .strict_start_type = TA_STRICT },
	[TA_U8] = { .type = NLA_U8 },
	[TA_U32] = { .type = NLA_U32 },
	[TA_STR] = { .type = NLA_STRING, .len = 4 },
	[TA_NSTR] = { .type = NLA_NUL_STRING, .len = 8 },
	[TA_BIN] = { .type = NLA_BINARY, .len = 6 },
	[TA_FLAG] = { .type = NLA_FLAG },
	[TA_RANGE] = NLA_POLICY_RANGE(NLA_U8, 1, 10),
	[TA_MASK] = NLA_POLICY_MASK(NLA_U32, 0x0F),
	[TA_BF] = NLA_POLICY_BITFIELD32(0x3),
	[TA_REJ] = NLA_POLICY_REJECT_MSG("not today"),
	[TA_NEST] = NLA_POLICY_NESTED(inner_pol),
	[TA_ARR] = NLA_POLICY_NESTED_ARRAY(inner_pol),
	[TA_S32] = NLA_POLICY_RANGE(NLA_S32, -5, 5),
	[TA_FULL] = NLA_POLICY_FULL_RANGE(NLA_U32, &full_range),
	[TA_FN] = NLA_POLICY_VALIDATE_FN(NLA_U32, fn_validate),
	[TA_EXACTW] = NLA_POLICY_EXACT_LEN_WARN(6),
	[TA_UINT] = { .type = NLA_UINT },
	[TA_MINLEN] = NLA_POLICY_MIN_LEN(3),
	[TA_STRICT] = { .type = NLA_U32 },
};

/* A self-nesting policy to check the depth limit. */
static const struct nla_policy deep_pol[2];
static const struct nla_policy deep_pol[2] = {
	[1] = { .type = NLA_NESTED, .len = 1, .nested_policy = deep_pol },
};

/* Parse the attributes of buffer `b' (no message header): strict or not. */
static int parse(const uint8_t *buf, int len, int strict, struct nlattr **tb,
		 struct netlink_ext_ack *ea)
{
	mm_memset(ea, 0, sizeof(*ea));
	return __nla_parse(tb, TA_MAX, (const struct nlattr *)buf, len,
			   test_pol,
			   strict ? NL_VALIDATE_STRICT : NL_VALIDATE_LIBERAL, ea);
}

/* One attribute alone in a buffer of exactly its size. */
static int one(uint16_t type, const void *data, int len, int strict,
	       struct netlink_ext_ack *ea)
{
	uint8_t buf[256];
	struct nlattr *tb[TA_MAX + 1];
	struct nlattr *nla = (struct nlattr *)buf;

	mm_memset(buf, 0, sizeof(buf));
	nla->nla_type = type;
	nla->nla_len = (uint16_t)(NLA_HDRLEN + len);
	if (len)
		mm_memcpy(buf + NLA_HDRLEN, data, (size_t)len);
	return parse(buf, NLA_ALIGN(NLA_HDRLEN + len), strict, tb, ea);
}

int kt_nl_attr_policy(void)
{
	struct netlink_ext_ack ea;
	uint32_t v32 = 7;
	uint64_t v64 = 7;
	uint16_t v16 = 7;
	uint8_t v8;
	int rc;

	// fixed sizes: short is ERANGE always, long only in strict mode
	KT(one(TA_U32, &v32, 4, 1, &ea) == 0, "u32 ok");
	KT(one(TA_U32, &v16, 2, 0, &ea) == -ERANGE, "short u32 liberal");
	KT(one(TA_U32, &v16, 2, 1, &ea) == -EINVAL, "short u32 strict");
	KT(one(TA_U32, &v64, 8, 0, &ea) == 0, "long u32 liberal");
	rc = one(TA_U32, &v64, 8, 1, &ea);
	KT(rc == -EINVAL && ea._msg, "long u32 strict: %d", rc);
	// unknown types
	KT(one(TA_MAX + 1, &v32, 4, 0, &ea) == 0, "unknown liberal");
	rc = one(TA_MAX + 1, &v32, 4, 1, &ea);
	KT(rc == -EINVAL && ea.bad_attr, "unknown strict %d", rc);
	KT(one(0, &v32, 4, 1, &ea) == -EINVAL, "type 0 strict");
	// strings
	KT(one(TA_STR, "abcd", 5, 1, &ea) == 0, "string with NUL");
	KT(one(TA_STR, "abcd", 4, 1, &ea) == 0, "string without NUL");
	KT(one(TA_STR, "abcde", 5, 1, &ea) == -ERANGE, "long string");
	KT(one(TA_STR, "", 0, 1, &ea) == -ERANGE, "empty string");
	KT(one(TA_NSTR, "abc", 4, 1, &ea) == 0, "nul string");
	KT(one(TA_NSTR, "abc", 3, 1, &ea) == -EINVAL, "nul string w/o NUL");
	KT(one(TA_NSTR, "abcdefghi", 10, 1, &ea) == -EINVAL,
	   "nul string too long");
	KT(one(TA_BIN, "123456", 6, 1, &ea) == 0, "binary");
	KT(one(TA_BIN, "1234567", 7, 1, &ea) == -ERANGE, "binary too long");
	KT(one(TA_FLAG, NULL, 0, 1, &ea) == 0, "flag");
	KT(one(TA_FLAG, &v8, 1, 1, &ea) == -ERANGE, "flag with payload");
	// ranges, masks, bit fields
	v8 = 10;
	KT(one(TA_RANGE, &v8, 1, 1, &ea) == 0, "range max");
	v8 = 11;
	rc = one(TA_RANGE, &v8, 1, 1, &ea);
	KT(rc == -ERANGE && ea.policy == &test_pol[TA_RANGE], "range over %d",
	   rc);
	v8 = 0;
	KT(one(TA_RANGE, &v8, 1, 1, &ea) == -ERANGE, "range under");
	v32 = 0x0F;
	KT(one(TA_MASK, &v32, 4, 1, &ea) == 0, "mask ok");
	v32 = 0x10;
	KT(one(TA_MASK, &v32, 4, 1, &ea) == -EINVAL, "mask bit");
	{
		struct nla_bitfield32 bf = { 1, 1 };

		KT(one(TA_BF, &bf, 8, 1, &ea) == 0, "bitfield");
		bf.value = 4;
		bf.selector = 4;
		KT(one(TA_BF, &bf, 8, 1, &ea) == -EINVAL, "bitfield bits");
		bf.value = 1;
		bf.selector = 0;
		KT(one(TA_BF, &bf, 8, 1, &ea) == -EINVAL, "value outside sel");
		KT(one(TA_BF, &bf, 4, 1, &ea) == -ERANGE, "bitfield length");
	}
	rc = one(TA_REJ, &v32, 4, 0, &ea);
	KT(rc == -EINVAL && ea._msg && ea.bad_attr, "reject %d", rc);
	{
		int32_t s = -5;

		KT(one(TA_S32, &s, 4, 1, &ea) == 0, "signed min");
		s = -6;
		KT(one(TA_S32, &s, 4, 1, &ea) == -ERANGE, "signed under");
	}
	v32 = 70000;
	KT(one(TA_FULL, &v32, 4, 1, &ea) == 0, "full range max");
	v32 = 70001;
	KT(one(TA_FULL, &v32, 4, 1, &ea) == -ERANGE, "full range over");
	fn_calls = 0;
	v32 = 12;
	KT(one(TA_FN, &v32, 4, 1, &ea) == 0 && fn_calls == 1, "fn ok");
	v32 = 13;
	rc = one(TA_FN, &v32, 4, 1, &ea);
	KT(rc == -EINVAL && ea._msg && ea.bad_attr, "fn reject %d", rc);
	KT(one(TA_EXACTW, "123456", 6, 1, &ea) == 0, "exact");
	KT(one(TA_EXACTW, "1234567", 7, 0, &ea) == 0, "exact long liberal");
	KT(one(TA_EXACTW, "1234567", 7, 1, &ea) == -EINVAL, "exact long strict");
	KT(one(TA_EXACTW, "12345", 5, 0, &ea) == -ERANGE, "exact short");
	KT(one(TA_UINT, &v32, 4, 1, &ea) == 0, "uint 4");
	KT(one(TA_UINT, &v64, 8, 1, &ea) == 0, "uint 8");
	KT(one(TA_UINT, &v16, 2, 1, &ea) == -EINVAL, "uint 2");
	KT(one(TA_MINLEN, "ab", 2, 1, &ea) == -ERANGE, "min len");
	KT(one(TA_MINLEN, "abcdef", 6, 1, &ea) == 0, "min len ok");
	// strict_start_type: strict from TA_STRICT on, even liberally
	KT(one(TA_STRICT, &v64, 8, 0, &ea) == -EINVAL, "strict start type");

	// nests
	{
		uint8_t buf[128];
		struct nlattr *tb[TA_MAX + 1], *it[3];
		struct nlattr *n = (struct nlattr *)buf, *a;
		uint16_t u16 = 9;

		mm_memset(buf, 0, sizeof(buf));
		a = (struct nlattr *)(buf + NLA_HDRLEN);
		a->nla_type = 1;
		a->nla_len = NLA_HDRLEN + 2;
		mm_memcpy(nla_data(a), &u16, 2);
		n->nla_type = TA_NEST | NLA_F_NESTED;
		n->nla_len = (uint16_t)(NLA_HDRLEN + NLA_ALIGN(a->nla_len));
		KT(parse(buf, n->nla_len, 1, tb, &ea) == 0 && tb[TA_NEST] == n,
		   "nest");
		KT(nla_parse_nested(it, 2, tb[TA_NEST], inner_pol, &ea) == 0 &&
			   it[1] && nla_get_u16(it[1]) == 9,
		   "nested parse");
		n->nla_type = TA_NEST; // no NLA_F_NESTED
		KT(parse(buf, n->nla_len, 1, tb, &ea) == -EINVAL, "flag missing");
		KT(parse(buf, n->nla_len, 0, tb, &ea) == 0, "flag liberal");
		// inner violation
		n->nla_type = TA_NEST | NLA_F_NESTED;
		a->nla_type = 2;
		a->nla_len = NLA_HDRLEN + 1;
		*(uint8_t *)nla_data(a) = 7;
		n->nla_len = (uint16_t)(NLA_HDRLEN + NLA_ALIGN(a->nla_len));
		rc = parse(buf, n->nla_len, 1, tb, &ea);
		KT(rc == -ERANGE && ea.bad_attr == a, "inner range %d", rc);
		// empty nest
		n->nla_len = NLA_HDRLEN;
		KT(parse(buf, NLA_HDRLEN, 1, tb, &ea) == 0, "empty nest");
		// a nested array of two good elements, then one bad
		{
			uint8_t ab[128];
			struct nlattr *arr = (struct nlattr *)ab;
			uint8_t *p = ab + NLA_HDRLEN;

			mm_memset(ab, 0, sizeof(ab));
			for (int e = 0; e < 3; e++) {
				struct nlattr *el = (struct nlattr *)p;
				struct nlattr *x = (struct nlattr *)(p + NLA_HDRLEN);

				el->nla_type = (uint16_t)(e + 1) | NLA_F_NESTED;
				x->nla_type = 2;
				x->nla_len = NLA_HDRLEN + 1;
				*(uint8_t *)nla_data(x) = e == 2 ? 9 : 1;
				el->nla_len = NLA_HDRLEN + NLA_ALIGN(x->nla_len);
				p += el->nla_len;
			}
			arr->nla_type = TA_ARR | NLA_F_NESTED;
			arr->nla_len = (uint16_t)(p - ab);
			KT(parse(ab, arr->nla_len, 1, tb, &ea) == -ERANGE,
			   "array element");
		}
	}
	// depth limit
	{
		uint8_t buf[256];
		int depth = 12, len = depth * NLA_HDRLEN;

		mm_memset(buf, 0, sizeof(buf));
		for (int i = 0; i < depth; i++) {
			struct nlattr *n = (struct nlattr *)(buf + i * NLA_HDRLEN);

			n->nla_type = 1 | NLA_F_NESTED;
			n->nla_len = (uint16_t)(len - i * NLA_HDRLEN);
		}
		mm_memset(&ea, 0, sizeof(ea));
		rc = __nla_parse(NULL, 1, (struct nlattr *)buf, len, deep_pol,
				 NL_VALIDATE_STRICT, &ea);
		KT(rc == -EINVAL && ea._msg, "depth limit %d", rc);
	}
	// trailing bytes
	{
		uint8_t buf[16];
		struct nlattr *tb[TA_MAX + 1];
		struct nlattr *n = (struct nlattr *)buf;

		mm_memset(buf, 0, sizeof(buf));
		n->nla_type = TA_U32;
		n->nla_len = 8;
		KT(parse(buf, 11, 1, tb, &ea) == -EINVAL, "trailing strict");
		KT(parse(buf, 11, 0, tb, &ea) == 0 && tb[TA_U32], "trailing ok");
		/* a length beyond the buffer is no attribute */
		n->nla_len = 200;
		KT(parse(buf, 16, 0, tb, &ea) == 0 && !tb[TA_U32], "overlong");
	}
	return 0;
}

int kt_nl_attr_build(void)
{
	sk_buff_t *skb = nlmsg_new(200, 0);
	struct nlmsghdr *nlh;
	struct nlattr *nest, *tb[8];
	char out[8];
	int before;

	KT(skb, "alloc");
	nlh = nlmsg_put(skb, 7, 9, 0x20, 4, NLM_F_MULTI);
	KT(nlh && nlh->nlmsg_len == 20 && nlh->nlmsg_pid == 7, "put");
	KT(!nla_put_u32(skb, 1, 0x11223344) && !nla_put_string(skb, 2, "hello") &&
		   !nla_put_flag(skb, 3),
	   "puts");
	nest = nla_nest_start(skb, 4);
	KT(nest && (nest->nla_type & NLA_F_NESTED), "nest start");
	KT(!nla_put_u8(skb, 1, 5), "in nest");
	before = (int)skb->len;
	KT(nla_nest_end(skb, nest) == before && nest->nla_len == 12, "nest end");
	nlmsg_end(skb, nlh);
	KT(nlh->nlmsg_len == skb->len, "end %u %u", nlh->nlmsg_len, skb->len);
	KT(nlmsg_parse_deprecated(nlh, 4, tb, 7, NULL, NULL) == 0 && tb[1] &&
		   nla_get_u32(tb[1]) == 0x11223344 && tb[3] && tb[4],
	   "parse back");
	KT(nla_strcmp(tb[2], "hello") == 0 && nla_strcmp(tb[2], "hell") != 0,
	   "strcmp");
	KT(nla_strscpy(out, tb[2], 4) == -E2BIG && out[3] == 0 && out[0] == 'h',
	   "strscpy truncates");
	KT(nla_strscpy(out, tb[2], 8) == 5, "strscpy");
	KT(nla_find(nlmsg_attrdata(nlh, 4), nlmsg_attrlen(nlh, 4), 3) == tb[3],
	   "find");
	// cancel restores the length
	before = (int)skb->len;
	nest = nla_nest_start(skb, 5);
	KT(nest && !nla_put_u32(skb, 1, 1), "second nest");
	nla_nest_cancel(skb, nest);
	KT((int)skb->len == before, "cancel");
	// no room: EMSGSIZE, nothing written
	while (!nla_put_u32(skb, 6, 1))
		;
	before = (int)skb->len;
	KT(nla_put_u32(skb, 6, 1) == -EMSGSIZE && (int)skb->len == before,
	   "full");
	KT(!nlmsg_put(skb, 0, 0, 0x20, 64, 0), "put when full");
	nlmsg_free(skb);

	// policy description for extack
	skb = nlmsg_new(200, 0);
	KT(skb, "alloc2");
	KT(netlink_policy_dump_write_attr(skb, &test_pol[TA_RANGE],
					  NLMSGERR_ATTR_POLICY) == 0,
	   "policy dump");
	{
		struct nlattr *p = (struct nlattr *)skb->data, *pt[13];

		KT(nla_type(p) == NLMSGERR_ATTR_POLICY &&
			   nla_parse_nested(pt, 12, p, NULL, NULL) == 0 &&
			   pt[NL_POLICY_TYPE_ATTR_TYPE] &&
			   nla_get_u32(pt[NL_POLICY_TYPE_ATTR_TYPE]) ==
				   NL_ATTR_TYPE_U8 &&
			   pt[NL_POLICY_TYPE_ATTR_MAX_VALUE_U] &&
			   nla_get_u64(pt[NL_POLICY_TYPE_ATTR_MAX_VALUE_U]) == 10,
		   "policy content");
	}
	nlmsg_free(skb);
	return 0;
}

/* Parse random attribute streams in buffers of their exact size (ASan
 * sees any read past them), strictly and liberally. */
int kt_nl_attr_fuzz(unsigned iters)
{
	struct nlattr *tb[TA_MAX + 1];
	struct netlink_ext_ack ea;

	for (unsigned it = 0; it < iters; it++) {
		int len = (int)(random_u32() % 160);
		uint8_t *buf = (uint8_t *)kalloc((size_t)(len ? len : 1));
		int pos = 0;

		KT(buf, "alloc");
		random_get_bytes(buf, (size_t)len, 0);
		/* Mostly well-formed headers with random payloads, so the
		 * validators get exercised, not just the length checks. */
		while (pos + NLA_HDRLEN <= len && (random_u32() & 7)) {
			struct nlattr *n = (struct nlattr *)(buf + pos);
			int rest = len - pos, alen = (int)(random_u32() % 24);

			if (alen + NLA_HDRLEN > rest)
				alen = rest - NLA_HDRLEN;
			n->nla_len = (uint16_t)(NLA_HDRLEN + alen);
			n->nla_type = (uint16_t)(random_u32() % (TA_MAX + 3));
			if (random_u32() & 1)
				n->nla_type |= NLA_F_NESTED;
			pos += NLA_ALIGN(NLA_HDRLEN + alen);
		}
		(void)parse(buf, len, 1, tb, &ea);
		(void)parse(buf, len, 0, tb, &ea);
		(void)__nla_parse(NULL, 1, (const struct nlattr *)buf, len,
				  deep_pol, NL_VALIDATE_LIBERAL, &ea);
		if (len >= NLMSG_HDRLEN) {
			struct nlmsghdr *h = (struct nlmsghdr *)buf;
			int rem = len;

			// a walk of messages never leaves the buffer
			while (nlmsg_ok(h, rem)) {
				(void)__nlmsg_parse(h, 4, tb, TA_MAX, test_pol,
						    NL_VALIDATE_STRICT, &ea);
				h = nlmsg_next(h, &rem);
			}
		}
		kfree(buf);
	}
	return 0;
}

/* ===========================================================================
 * rtnetlink: links
 * ======================================================================== */

struct link_seen {
	int count, lo, eth, done, done_err, bad_flags;
	int eth_operstate, eth_mtu, eth_carrier, lo_mtu, lo_flags;
	uint8_t eth_mac[6];
	char eth_name[16];
};

static int scan_links(uint8_t *buf, int n, uint32_t seq, struct link_seen *ls)
{
	struct nlmsghdr *h = (struct nlmsghdr *)buf;

	while (nlmsg_ok(h, n)) {
		if (h->nlmsg_type == NLMSG_DONE) {
			ls->done = 1;
			ls->done_err = *(int *)NLMSG_DATA(h);
		} else if (h->nlmsg_type == RTM_NEWLINK) {
			struct ifinfomsg *ifm = (struct ifinfomsg *)NLMSG_DATA(h);
			struct nlattr *tb[IFLA_MAX + 1];

			if (!(h->nlmsg_flags & NLM_F_MULTI) || h->nlmsg_seq != seq)
				ls->bad_flags++;
			if (nlmsg_parse_deprecated(h, sizeof(*ifm), tb, IFLA_MAX,
						   NULL, NULL))
				return -1;
			ls->count++;
			if (ifm->ifi_index == 1 && tb[IFLA_IFNAME] &&
			    !nla_strcmp(tb[IFLA_IFNAME], "lo")) {
				ls->lo = 1;
				ls->lo_mtu = tb[IFLA_MTU] ? (int)nla_get_u32(tb[IFLA_MTU]) : -1;
				ls->lo_flags = (int)ifm->ifi_flags;
			}
			if (ifm->ifi_index == eth0()->ifindex && tb[IFLA_IFNAME]) {
				ls->eth = 1;
				nla_strscpy(ls->eth_name, tb[IFLA_IFNAME], 16);
				ls->eth_operstate = tb[IFLA_OPERSTATE] ?
							   nla_get_u8(tb[IFLA_OPERSTATE]) :
							   -1;
				ls->eth_mtu = tb[IFLA_MTU] ?
						      (int)nla_get_u32(tb[IFLA_MTU]) :
						      -1;
				ls->eth_carrier = tb[IFLA_CARRIER] ?
							  nla_get_u8(tb[IFLA_CARRIER]) :
							  -1;
				if (tb[IFLA_ADDRESS] && nla_len(tb[IFLA_ADDRESS]) == 6)
					mm_memcpy(ls->eth_mac,
						  nla_data(tb[IFLA_ADDRESS]), 6);
			}
		}
		h = nlmsg_next(h, &n);
	}
	return 0;
}

static int dump_links(int fd, uint32_t seq, struct link_seen *ls)
{
	static struct nlb b;
	uint8_t buf[32768];
	struct ifinfomsg ifm;

	mm_memset(ls, 0, sizeof(*ls));
	mm_memset(&ifm, 0, sizeof(ifm));
	nlb_reset(&b);
	nlb_msg(&b, RTM_GETLINK, NLM_F_REQUEST | NLM_F_DUMP, seq, &ifm,
		sizeof(ifm));
	KT(nl_send(fd, &b) == (int)b.len, "send dump");
	for (int i = 0; i < 20 && !ls->done; i++) {
		int n = nl_recv(fd, buf, sizeof(buf), 0, NULL, NULL, NULL);

		KT(n > 0, "recv %d", n);
		KT(scan_links(buf, n, seq, ls) == 0, "parse");
	}
	KT(ls->done && ls->done_err == 0, "done %d err %d", ls->done,
	   ls->done_err);
	return 0;
}

int kt_nl_getlink(void)
{
	static struct nlb b;
	struct link_seen ls;
	uint8_t buf[8192];
	struct ifinfomsg ifm;
	struct sockaddr_nl from;
	struct nlmsghdr *h;
	int fd = nl_open(NETLINK_ROUTE), n;

	KT(fd >= 0, "socket %d", fd);
	KT(nl_bind(fd, 0, 0) == 0, "bind");
	KT(nl_portid(fd) == 100 + (uint32_t)g_inst, "portid is the tgid: %u",
	   nl_portid(fd));
	KTRUN(dump_links(fd, 77, &ls));
	KT(ls.lo && ls.eth && ls.count == 2 && !ls.bad_flags, "links %d %d %d",
	   ls.lo, ls.eth, ls.count);
	KT(ls.lo_mtu == 65535 && (ls.lo_flags & IFF_LOOPBACK_) &&
		   (ls.lo_flags & IFF_UP_),
	   "lo attrs %d %x", ls.lo_mtu, ls.lo_flags);
	KT(ls.eth_operstate == IF_OPER_UP && ls.eth_mtu == 1500 &&
		   ls.eth_carrier == 1 &&
		   !kt_memcmp(ls.eth_mac, eth0()->mac_addr, 6) &&
		   !kt_memcmp(ls.eth_name, "eth0", 5),
	   "eth attrs %d %d %d %s", ls.eth_operstate, ls.eth_mtu,
	   ls.eth_carrier, ls.eth_name);

	// one device by index, with an acknowledgement
	mm_memset(&ifm, 0, sizeof(ifm));
	ifm.ifi_index = eth0()->ifindex;
	nlb_reset(&b);
	nlb_msg(&b, RTM_GETLINK, NLM_F_REQUEST | NLM_F_ACK, 5, &ifm, sizeof(ifm));
	KT(nl_send(fd, &b) == (int)b.len, "send get");
	n = nl_recv(fd, buf, sizeof(buf), 0, &from, NULL, NULL);
	h = (struct nlmsghdr *)buf;
	KT(n > 0 && h->nlmsg_type == RTM_NEWLINK && h->nlmsg_seq == 5 &&
		   !(h->nlmsg_flags & NLM_F_MULTI) && from.nl_pid == 0 &&
		   from.nl_groups == 0,
	   "get reply %d type %d", n, h->nlmsg_type);
	KT(nl_ack(fd, buf, sizeof(buf), &h) == 0 &&
		   (h->nlmsg_flags & NLM_F_CAPPED),
	   "ack after get");
	// by name
	mm_memset(&ifm, 0, sizeof(ifm));
	nlb_reset(&b);
	nlb_msg(&b, RTM_GETLINK, NLM_F_REQUEST, 6, &ifm, sizeof(ifm));
	nlb_str(&b, IFLA_IFNAME, "lo");
	KT(nl_send(fd, &b) == (int)b.len, "send by name");
	n = nl_recv(fd, buf, sizeof(buf), 0, NULL, NULL, NULL);
	h = (struct nlmsghdr *)buf;
	KT(n > 0 && h->nlmsg_type == RTM_NEWLINK &&
		   ((struct ifinfomsg *)NLMSG_DATA(h))->ifi_index == 1,
	   "by name");
	// no such device
	ifm.ifi_index = 99;
	nlb_reset(&b);
	nlb_msg(&b, RTM_GETLINK, NLM_F_REQUEST, 7, &ifm, sizeof(ifm));
	KT(nl_send(fd, &b) == (int)b.len, "send 99");
	KT(nl_ack(fd, buf, sizeof(buf), NULL) == -ENODEV, "ENODEV");
	KT(nl_recv(fd, buf, sizeof(buf), 0, NULL, NULL, NULL) == -EAGAIN,
	   "nothing more");
	sock_close(fd);
	return 0;
}

int kt_nl_errors(void)
{
	static struct nlb b;
	uint8_t buf[8192];
	struct ifinfomsg ifm;
	struct nlmsghdr *h;
	struct nlmsgerr *e;
	int fd = nl_open(NETLINK_ROUTE), rc;

	KT(fd >= 0, "socket");
	mm_memset(&ifm, 0, sizeof(ifm));
	// an unknown message type: EOPNOTSUPP with the request echoed
	nlb_reset(&b);
	nlb_msg(&b, 200, NLM_F_REQUEST, 1, &ifm, sizeof(ifm));
	KT(nl_send(fd, &b) == (int)b.len, "send 200");
	rc = nl_ack(fd, buf, sizeof(buf), &h);
	e = (struct nlmsgerr *)NLMSG_DATA(h);
	KT(rc == -EOPNOTSUPP && h->nlmsg_seq == 1 &&
		   h->nlmsg_len == NLMSG_HDRLEN + sizeof(*e) + sizeof(ifm) &&
		   !(h->nlmsg_flags & NLM_F_CAPPED) && e->msg.nlmsg_type == 200,
	   "unknown type %d len %u", rc, h->nlmsg_len);
	// capped
	KT(set_int(fd, SOL_NETLINK, NETLINK_CAP_ACK, 1) == 0, "cap ack");
	KT(nl_send(fd, &b) == (int)b.len, "send 200 again");
	rc = nl_ack(fd, buf, sizeof(buf), &h);
	KT(rc == -EOPNOTSUPP && (h->nlmsg_flags & NLM_F_CAPPED) &&
		   h->nlmsg_len == NLMSG_HDRLEN + sizeof(*e),
	   "capped %d", rc);
	// a short GETLINK: EINVAL, with an ext ack message when asked
	KT(set_int(fd, SOL_NETLINK, NETLINK_EXT_ACK, 1) == 0, "ext ack");
	nlb_reset(&b);
	nlb_msg(&b, RTM_GETLINK, NLM_F_REQUEST, 2, &ifm, 2);
	KT(nl_send(fd, &b) == (int)b.len, "send short");
	rc = nl_ack(fd, buf, sizeof(buf), &h);
	KT(rc == -EINVAL && (h->nlmsg_flags & NLM_F_ACK_TLVS), "short %d", rc);
	{
		struct nlattr *tb[NLMSGERR_ATTR_MAX + 1];
		int hdr = (int)sizeof(*e);

		KT(nlmsg_parse_deprecated(h, hdr, tb, NLMSGERR_ATTR_MAX, NULL,
					  NULL) == 0 &&
			   tb[NLMSGERR_ATTR_MSG],
		   "ext ack msg");
	}
	// a bad attribute: its offset and the policy it broke
	ifm.ifi_index = eth0()->ifindex;
	nlb_reset(&b);
	nlb_msg(&b, RTM_SETLINK, NLM_F_REQUEST | NLM_F_ACK, 3, &ifm,
		sizeof(ifm));
	{
		uint16_t short_mtu = 1400;
		struct nlattr *bad = nlb_attr(&b, IFLA_MTU, &short_mtu, 2);
		uint32_t off = (uint32_t)((uint8_t *)bad - b.buf);

		KT(nl_send(fd, &b) == (int)b.len, "send bad attr");
		rc = nl_ack(fd, buf, sizeof(buf), &h);
		KT(rc == -ERANGE, "bad attr %d", rc);
		{
			struct nlattr *tb[NLMSGERR_ATTR_MAX + 1];

			KT(nlmsg_parse_deprecated(h, sizeof(*e), tb,
						  NLMSGERR_ATTR_MAX, NULL,
						  NULL) == 0 &&
				   tb[NLMSGERR_ATTR_OFFS] &&
				   nla_get_u32(tb[NLMSGERR_ATTR_OFFS]) == off &&
				   tb[NLMSGERR_ATTR_POLICY],
			   "offset %u", tb[NLMSGERR_ATTR_OFFS] ?
						nla_get_u32(tb[NLMSGERR_ATTR_OFFS]) :
						0);
		}
	}
	// a message longer than what was sent: dropped silently
	nlb_reset(&b);
	h = nlb_msg(&b, RTM_GETLINK, NLM_F_REQUEST | NLM_F_ACK, 4, &ifm,
		    sizeof(ifm));
	h->nlmsg_len += 100;
	KT(nl_send(fd, &b) == (int)b.len, "send overlong");
	KT(nl_recv(fd, buf, sizeof(buf), 0, NULL, NULL, NULL) == -EAGAIN,
	   "overlong answered");
	// not a request: acknowledged only (NLM_F_ACK), never handled
	nlb_reset(&b);
	nlb_msg(&b, RTM_SETLINK, NLM_F_ACK, 5, &ifm, sizeof(ifm));
	nlb_u32(&b, IFLA_MTU, 1000);
	KT(nl_send(fd, &b) == (int)b.len, "send non-request");
	KT(nl_ack(fd, buf, sizeof(buf), NULL) == 0 && eth0()->mtu == 1500,
	   "non-request handled");
	// two messages in one send: both answered, in order
	nlb_reset(&b);
	nlb_msg(&b, 201, NLM_F_REQUEST, 10, NULL, 0);
	nlb_msg(&b, 202, NLM_F_REQUEST, 11, NULL, 0);
	KT(nl_send(fd, &b) == (int)b.len, "send two");
	KT(nl_ack(fd, buf, sizeof(buf), &h) == -EOPNOTSUPP && h->nlmsg_seq == 10,
	   "first of two");
	KT(nl_ack(fd, buf, sizeof(buf), &h) == -EOPNOTSUPP && h->nlmsg_seq == 11,
	   "second of two");
	// a too short datagram (below one header): nothing
	KT(nl_sendbuf(fd, b.buf, 8) == 8, "send 8 bytes");
	KT(nl_recv(fd, buf, sizeof(buf), 0, NULL, NULL, NULL) == -EAGAIN,
	   "fragment answered");
	// MSG_PEEK | MSG_TRUNC report the full length
	nlb_reset(&b);
	nlb_msg(&b, 203, NLM_F_REQUEST, 12, NULL, 0);
	KT(nl_send(fd, &b) == (int)b.len, "send 203");
	{
		int full = nl_recv(fd, buf, 4, MSG_PEEK | MSG_TRUNC, NULL, NULL,
				   NULL);

		KT(full == NLMSG_HDRLEN + (int)sizeof(*e), "peek trunc %d", full);
		KT(nl_recv(fd, buf, 4, 0, NULL, NULL, NULL) == 4, "truncated read");
		KT(nl_recv(fd, buf, sizeof(buf), 0, NULL, NULL, NULL) == -EAGAIN,
		   "truncated message gone");
	}
	sock_close(fd);

	// socket and address errors
	KT(sock_create(AF_NETLINK, SOCK_STREAM, 0) == -ESOCKTNOSUPPORT,
	   "stream netlink");
	KT(nl_open(25) == -EPROTONOSUPPORT, "protocol 25");
	{
		int a = nl_open(NETLINK_ROUTE), c = nl_open(NETLINK_ROUTE);

		KT(a >= 0 && c >= 0, "two sockets");
		KT(nl_bind(a, 4242, 0) == 0, "explicit pid");
		KT(nl_bind(c, 4242, 0) == -EADDRINUSE, "pid in use");
		KT(nl_bind(a, 4243, 0) == -EINVAL, "rebind other pid");
		KT(nl_bind(a, 4242, 0) == 0, "rebind same pid");
		sock_close(a);
		KT(nl_bind(c, 4242, 0) == 0, "pid free again");
		sock_close(c);
	}
	return 0;
}

int kt_nl_perm(void)
{
	static struct nlb b;
	struct link_seen ls;
	uint8_t buf[4096];
	struct ifinfomsg ifm;
	int fd = nl_open(NETLINK_ROUTE), rc;

	KT(fd >= 0, "socket");
	test_not_capable = 1;
	mm_memset(&ifm, 0, sizeof(ifm));
	ifm.ifi_index = eth0()->ifindex;
	nlb_reset(&b);
	nlb_msg(&b, RTM_SETLINK, NLM_F_REQUEST | NLM_F_ACK, 1, &ifm,
		sizeof(ifm));
	nlb_u8(&b, IFLA_OPERSTATE, IF_OPER_DORMANT);
	KT(nl_send(fd, &b) == (int)b.len, "send");
	rc = nl_ack(fd, buf, sizeof(buf), NULL);
	test_not_capable = 0;
	KT(rc == -EPERM, "unprivileged SETLINK %d", rc);
	test_not_capable = 1;
	rc = dump_links(fd, 2, &ls);
	test_not_capable = 0;
	KT(!rc && ls.count == 2, "unprivileged dump");
	test_not_capable = 1;
	rc = sock_create(AF_PACKET, SOCK_RAW, 0x0300);
	test_not_capable = 0;
	KT(rc == -EPERM, "unprivileged packet socket %d", rc);
	sock_close(fd);
	return 0;
}

/* ===========================================================================
 * rtnetlink: multicast, link state, operational state
 * ======================================================================== */

/* Count RTM_NEWLINK messages for ifindex in what is queued. */
static int count_link_events(int fd, int ifindex, int *dellink, int *last_oper)
{
	uint8_t buf[16384];
	int n, count = 0;

	while ((n = nl_recv(fd, buf, sizeof(buf), 0, NULL, NULL, NULL)) > 0) {
		struct nlmsghdr *h = (struct nlmsghdr *)buf;

		while (nlmsg_ok(h, n)) {
			struct ifinfomsg *ifm = (struct ifinfomsg *)NLMSG_DATA(h);

			if ((h->nlmsg_type == RTM_NEWLINK ||
			     h->nlmsg_type == RTM_DELLINK) &&
			    ifm->ifi_index == ifindex) {
				struct nlattr *tb[IFLA_MAX + 1];

				if (h->nlmsg_type == RTM_DELLINK && dellink)
					(*dellink)++;
				else
					count++;
				if (last_oper &&
				    !nlmsg_parse_deprecated(h, sizeof(*ifm), tb,
							    IFLA_MAX, NULL,
							    NULL) &&
				    tb[IFLA_OPERSTATE])
					*last_oper = nla_get_u8(tb[IFLA_OPERSTATE]);
			}
			h = nlmsg_next(h, &n);
		}
	}
	return count;
}

int kt_nl_multicast(void)
{
	net_device_t *dev = eth0();
	int a = nl_open(NETLINK_ROUTE), c = nl_open(NETLINK_ROUTE);
	uint8_t buf[4096], ctl[64];
	size_t ctllen;
	struct sockaddr_nl from;
	int n, val;
	socklen_t len;

	KT(a >= 0 && c >= 0, "sockets");
	KT(nl_bind(a, 0, 1 /* RTMGRP_LINK */) == 0, "bind groups");
	KT(nl_bind(c, 0, 0) == 0, "bind c");
	KT(set_int(c, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, RTNLGRP_LINK) == 0,
	   "join");
	KT(set_int(c, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, 0) == -EINVAL,
	   "join 0");
	KT(set_int(c, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, 5000) == -EINVAL,
	   "join 5000");
	KT(set_int(c, SOL_NETLINK, NETLINK_PKTINFO, 1) == 0, "pktinfo");
	KT(netlink_has_listeners(rtnl_ksock(), RTNLGRP_LINK), "listeners");
	netdev_state_change(dev);
	n = nl_recv(a, buf, sizeof(buf), 0, &from, NULL, NULL);
	KT(n > 0 && ((struct nlmsghdr *)buf)->nlmsg_type == RTM_NEWLINK &&
		   from.nl_pid == 0 && from.nl_groups == 1,
	   "event a %d", n);
	ctllen = sizeof(ctl);
	n = nl_recv(c, buf, sizeof(buf), 0, NULL, ctl, &ctllen);
	KT(n > 0 && ctllen >= CMSG_LEN(sizeof(struct nl_pktinfo)), "event c");
	{
		struct cmsghdr *cm = (struct cmsghdr *)ctl;
		struct nl_pktinfo pi;

		mm_memcpy(&pi, CMSG_DATA(cm), sizeof(pi));
		KT(cm->cmsg_level == SOL_NETLINK &&
			   cm->cmsg_type == NETLINK_PKTINFO &&
			   pi.group == RTNLGRP_LINK,
		   "pktinfo %d %d %u", cm->cmsg_level, cm->cmsg_type, pi.group);
	}
	len = sizeof(val);
	val = 0;
	KT(sock_getsockopt(c, SOL_NETLINK, NETLINK_LIST_MEMBERSHIPS, &val,
			   &len) == 0 &&
		   len == 4 && val == (1 << (RTNLGRP_LINK - 1)),
	   "list memberships %x", val);
	KT(set_int(c, SOL_NETLINK, NETLINK_DROP_MEMBERSHIP, RTNLGRP_LINK) == 0,
	   "leave");
	netdev_state_change(dev);
	KT(nl_recv(c, buf, sizeof(buf), 0, NULL, NULL, NULL) == -EAGAIN,
	   "event after leaving");
	KT(nl_recv(a, buf, sizeof(buf), 0, NULL, NULL, NULL) > 0, "a still");

	// overrun: ENOBUFS once, then the messages, then events again
	KT(set_int(a, SOL_SOCKET, SO_RCVBUF, 1) == 0, "small rcvbuf");
	for (int i = 0; i < 40; i++)
		netdev_state_change(dev);
	n = nl_recv(a, buf, sizeof(buf), 0, NULL, NULL, NULL);
	KT(n == -ENOBUFS, "ENOBUFS %d", n);
	KT(count_link_events(a, dev->ifindex, NULL, NULL) > 0, "queued ones");
	netdev_state_change(dev);
	KT(count_link_events(a, dev->ifindex, NULL, NULL) == 1,
	   "delivered again after draining");
	// NETLINK_NO_ENOBUFS: losses are silent
	KT(set_int(a, SOL_NETLINK, NETLINK_NO_ENOBUFS, 1) == 0, "no enobufs");
	for (int i = 0; i < 40; i++)
		netdev_state_change(dev);
	n = nl_recv(a, buf, sizeof(buf), 0, NULL, NULL, NULL);
	KT(n > 0, "no error with NO_ENOBUFS %d", n);
	(void)count_link_events(a, dev->ifindex, NULL, NULL);
	sock_close(a);
	sock_close(c);
	KT(!netlink_has_listeners(rtnl_ksock(), RTNLGRP_LINK), "listeners gone");
	return 0;
}

static int getlink_state(int fd, int ifindex, int *oper, int *mode,
			 unsigned *flags)
{
	static struct nlb b;
	uint8_t buf[4096];
	struct ifinfomsg ifm;
	struct nlattr *tb[IFLA_MAX + 1];
	struct nlmsghdr *h = (struct nlmsghdr *)buf;
	int n;

	mm_memset(&ifm, 0, sizeof(ifm));
	ifm.ifi_index = ifindex;
	nlb_reset(&b);
	nlb_msg(&b, RTM_GETLINK, NLM_F_REQUEST, 99, &ifm, sizeof(ifm));
	KT(nl_send(fd, &b) == (int)b.len, "send get");
	n = nl_recv(fd, buf, sizeof(buf), 0, NULL, NULL, NULL);
	KT(n > 0 && h->nlmsg_type == RTM_NEWLINK, "getlink %d", n);
	KT(!nlmsg_parse_deprecated(h, sizeof(ifm), tb, IFLA_MAX, NULL, NULL) &&
		   tb[IFLA_OPERSTATE] && tb[IFLA_LINKMODE],
	   "attrs");
	*oper = nla_get_u8(tb[IFLA_OPERSTATE]);
	*mode = nla_get_u8(tb[IFLA_LINKMODE]);
	*flags = ((struct ifinfomsg *)NLMSG_DATA(h))->ifi_flags;
	return 0;
}

static int setlink(int fd, int ifindex, int mode, int oper, unsigned flags,
		   unsigned change)
{
	static struct nlb b;
	uint8_t buf[4096];
	struct ifinfomsg ifm;

	mm_memset(&ifm, 0, sizeof(ifm));
	ifm.ifi_index = ifindex;
	ifm.ifi_flags = flags;
	ifm.ifi_change = change;
	nlb_reset(&b);
	nlb_msg(&b, RTM_SETLINK, NLM_F_REQUEST | NLM_F_ACK, 50, &ifm,
		sizeof(ifm));
	if (mode >= 0)
		nlb_u8(&b, IFLA_LINKMODE, (uint8_t)mode);
	if (oper >= 0)
		nlb_u8(&b, IFLA_OPERSTATE, (uint8_t)oper);
	if (nl_send(fd, &b) != (int)b.len)
		return -1000;
	return nl_ack(fd, buf, sizeof(buf), NULL);
}

int kt_nl_operstate(void)
{
	net_device_t *dev = eth0();
	int fd = nl_open(NETLINK_ROUTE), ev = nl_open(NETLINK_ROUTE);
	int oper, mode, last = -1;
	unsigned flags;

	KT(fd >= 0 && ev >= 0, "sockets");
	KT(nl_bind(ev, 0, 1) == 0, "listen");
	// what a supplicant does: dormant mode, DORMANT until authorized
	KT(setlink(fd, dev->ifindex, IF_LINK_MODE_DORMANT, IF_OPER_DORMANT, 0,
		   0) == 0,
	   "set dormant");
	KTRUN(getlink_state(fd, dev->ifindex, &oper, &mode, &flags));
	KT(oper == IF_OPER_DORMANT && mode == 1 && (flags & IFF_DORMANT) &&
		   !(flags & IFF_RUNNING_) && (flags & IFF_LOWER_UP),
	   "dormant: oper %d mode %d flags %x", oper, mode, flags);
	KT(count_link_events(ev, dev->ifindex, NULL, &last) >= 1 &&
		   last == IF_OPER_DORMANT,
	   "event dormant %d", last);
	KT(setlink(fd, dev->ifindex, -1, IF_OPER_UP, 0, 0) == 0, "set up");
	KTRUN(getlink_state(fd, dev->ifindex, &oper, &mode, &flags));
	KT(oper == IF_OPER_UP && (flags & IFF_RUNNING_) && !(flags & IFF_DORMANT),
	   "authorized: oper %d flags %x", oper, flags);
	KT(count_link_events(ev, dev->ifindex, NULL, &last) >= 1 &&
		   last == IF_OPER_UP,
	   "event up %d", last);
	// carrier lost: DOWN; back: DORMANT again (the mode holds it)
	netif_carrier_off(dev);
	softirq_drain();
	KTRUN(getlink_state(fd, dev->ifindex, &oper, &mode, &flags));
	KT(oper == IF_OPER_DOWN && !(flags & IFF_LOWER_UP), "carrier off: %d",
	   oper);
	netif_carrier_on(dev);
	softirq_drain();
	KTRUN(getlink_state(fd, dev->ifindex, &oper, &mode, &flags));
	KT(oper == IF_OPER_DORMANT, "carrier back: %d", oper);
	// the driver's dormancy wins over user space
	netif_dormant_on(dev);
	softirq_drain();
	KT(setlink(fd, dev->ifindex, -1, IF_OPER_UP, 0, 0) == 0, "set up 2");
	KTRUN(getlink_state(fd, dev->ifindex, &oper, &mode, &flags));
	KT(oper == IF_OPER_DORMANT, "held dormant: %d", oper);
	netif_dormant_off(dev);
	softirq_drain();
	KT(setlink(fd, dev->ifindex, 0, IF_OPER_UP, 0, 0) == 0, "default mode");
	KTRUN(getlink_state(fd, dev->ifindex, &oper, &mode, &flags));
	KT(oper == IF_OPER_UP && mode == 0, "up again: %d %d", oper, mode);
	// IFF_UP through ifi_flags / ifi_change
	KT(setlink(fd, dev->ifindex, -1, -1, 0, IFF_UP_) == 0, "down");
	KTRUN(getlink_state(fd, dev->ifindex, &oper, &mode, &flags));
	KT(!(flags & IFF_UP_) && oper == IF_OPER_DOWN && !netif_running(dev),
	   "is down: %x %d", flags, oper);
	KT(setlink(fd, dev->ifindex, -1, -1, IFF_UP_, IFF_UP_) == 0, "up");
	KTRUN(getlink_state(fd, dev->ifindex, &oper, &mode, &flags));
	KT((flags & IFF_UP_) && oper == IF_OPER_UP, "is up: %x %d", flags,
	   oper);
	sock_close(fd);
	sock_close(ev);
	return 0;
}

/* ===========================================================================
 * rtnetlink: addresses and routes; route metrics
 * ======================================================================== */

int kt_nl_addr_route(void)
{
	static struct nlb b;
	uint8_t buf[16384];
	net_device_t *dev = eth0();
	int fd = nl_open(NETLINK_ROUTE), n, lo_seen = 0, eth_seen = 0, done = 0;
	struct ifaddrmsg ifa;
	struct rtmsg rtm;
	struct fib_result res;

	KT(fd >= 0, "socket");
	mm_memset(&ifa, 0, sizeof(ifa));
	ifa.ifa_family = AF_INET;
	nlb_reset(&b);
	nlb_msg(&b, RTM_GETADDR, NLM_F_REQUEST | NLM_F_DUMP, 1, &ifa,
		sizeof(ifa));
	KT(nl_send(fd, &b) == (int)b.len, "send getaddr");
	while (!done && (n = nl_recv(fd, buf, sizeof(buf), 0, NULL, NULL,
				     NULL)) > 0) {
		struct nlmsghdr *h = (struct nlmsghdr *)buf;

		while (nlmsg_ok(h, n)) {
			if (h->nlmsg_type == NLMSG_DONE)
				done = 1;
			if (h->nlmsg_type == RTM_NEWADDR) {
				struct ifaddrmsg *m = (struct ifaddrmsg *)NLMSG_DATA(h);
				struct nlattr *tb[IFA_MAX + 1];

				KT(!nlmsg_parse_deprecated(h, sizeof(*m), tb,
							   IFA_MAX, NULL, NULL) &&
					   tb[IFA_LOCAL] && tb[IFA_LABEL],
				   "addr attrs");
				if (m->ifa_index == 1 && m->ifa_prefixlen == 8 &&
				    net_ntohl(nla_get_u32(tb[IFA_LOCAL])) ==
					    0x7F000001 &&
				    m->ifa_scope == RT_SCOPE_HOST)
					lo_seen = 1;
				if ((int)m->ifa_index == dev->ifindex &&
				    net_ntohl(nla_get_u32(tb[IFA_LOCAL])) ==
					    dev->ip_addr &&
				    tb[IFA_BROADCAST])
					eth_seen = 1;
			}
			h = nlmsg_next(h, &n);
		}
	}
	KT(done && lo_seen && eth_seen, "addr dump %d %d %d", done, lo_seen,
	   eth_seen);

	// two default routes: the lower metric wins, whatever the order
	while (fib_table_delete_ex(0, 0, 0, FIB_METRIC_ANY, NULL) == 0)
		; // the instance's own default route, if any
	mm_memset(&rtm, 0, sizeof(rtm));
	rtm.rtm_family = AF_INET;
	rtm.rtm_table = RT_TABLE_MAIN;
	rtm.rtm_type = RTN_UNICAST;
	for (int i = 0; i < 2; i++) {
		uint32_t gw = net_htonl((dev->ip_addr & dev->netmask) | (i ? 253 : 254));

		nlb_reset(&b);
		nlb_msg(&b, RTM_NEWROUTE,
			NLM_F_REQUEST | NLM_F_ACK | NLM_F_CREATE, 10 + i, &rtm,
			sizeof(rtm));
		nlb_attr(&b, RTA_GATEWAY, &gw, 4);
		nlb_u32(&b, RTA_PRIORITY, i ? 100 : 600);
		nlb_u32(&b, RTA_OIF, (uint32_t)dev->ifindex);
		KT(nl_send(fd, &b) == (int)b.len, "send route");
		KT(nl_ack(fd, buf, sizeof(buf), NULL) == 0, "route %d", i);
	}
	KT(fib_lookup(0x08080808, &res) == 0 && res.metric == 100 &&
		   (res.gw & 0xFF) == 253,
	   "metric 100 wins: %u", res.metric);
	// the dump lists both
	{
		int defaults = 0;

		done = 0;
		nlb_reset(&b);
		mm_memset(&rtm, 0, sizeof(rtm));
		rtm.rtm_family = AF_INET;
		nlb_msg(&b, RTM_GETROUTE, NLM_F_REQUEST | NLM_F_DUMP, 20, &rtm,
			sizeof(rtm));
		KT(nl_send(fd, &b) == (int)b.len, "send getroute");
		while (!done && (n = nl_recv(fd, buf, sizeof(buf), 0, NULL,
					     NULL, NULL)) > 0) {
			struct nlmsghdr *h = (struct nlmsghdr *)buf;

			while (nlmsg_ok(h, n)) {
				if (h->nlmsg_type == NLMSG_DONE)
					done = 1;
				if (h->nlmsg_type == RTM_NEWROUTE &&
				    ((struct rtmsg *)NLMSG_DATA(h))->rtm_dst_len == 0)
					defaults++;
				h = nlmsg_next(h, &n);
			}
		}
		KT(done && defaults >= 2, "route dump %d", defaults);
	}
	// delete the metric 100 one: the 600 one takes over
	mm_memset(&rtm, 0, sizeof(rtm));
	rtm.rtm_family = AF_INET;
	rtm.rtm_table = RT_TABLE_MAIN;
	nlb_reset(&b);
	nlb_msg(&b, RTM_DELROUTE, NLM_F_REQUEST | NLM_F_ACK, 30, &rtm,
		sizeof(rtm));
	nlb_u32(&b, RTA_PRIORITY, 100);
	KT(nl_send(fd, &b) == (int)b.len, "send delroute");
	KT(nl_ack(fd, buf, sizeof(buf), NULL) == 0, "delroute");
	KT(fib_lookup(0x08080808, &res) == 0 && res.metric == 600 &&
		   (res.gw & 0xFF) == 254,
	   "metric 600 now: %u", res.metric);
	nlb_reset(&b);
	nlb_msg(&b, RTM_DELROUTE, NLM_F_REQUEST | NLM_F_ACK, 31, &rtm,
		sizeof(rtm));
	nlb_u32(&b, RTA_PRIORITY, 100);
	KT(nl_send(fd, &b) == (int)b.len, "send delroute 2");
	KT(nl_ack(fd, buf, sizeof(buf), NULL) == -ESRCH, "gone");

	// SIOCADDRT: rt_metric is the metric plus one
	{
		struct rtentry rt;
		struct sockaddr_in *gw = (struct sockaddr_in *)&rt.rt_gateway;

		mm_memset(&rt, 0, sizeof(rt));
		((struct sockaddr_in *)&rt.rt_dst)->sin_family = AF_INET;
		((struct sockaddr_in *)&rt.rt_genmask)->sin_family = AF_INET;
		gw->sin_family = AF_INET;
		gw->sin_addr.s_addr = net_htonl((dev->ip_addr & dev->netmask) | 252);
		rt.rt_flags = RTF_UP | RTF_GATEWAY;
		rt.rt_metric = 51;
		KT(net_ioctl(SIOCADDRT, &rt) == 0, "SIOCADDRT");
		KT(fib_lookup(0x08080808, &res) == 0 && res.metric == 50 &&
			   (res.gw & 0xFF) == 252,
		   "ioctl metric: %u", res.metric);
		KT(net_ioctl(SIOCDELRT, &rt) == 0, "SIOCDELRT");
		KT(fib_lookup(0x08080808, &res) == 0 && res.metric == 600,
		   "after SIOCDELRT %u", res.metric);
	}
	sock_close(fd);
	return 0;
}

/* ===========================================================================
 * Device registration
 * ======================================================================== */

static int open_calls, stop_calls;
static int t_open(net_device_t *dev)
{
	(void)dev;
	open_calls++;
	return 0;
}

static int t_stop(net_device_t *dev)
{
	(void)dev;
	stop_calls++;
	return 0;
}

static int t_xmit(sk_buff_t *skb, net_device_t *dev)
{
	(void)dev;
	skb_put(skb);
	return NETDEV_TX_OK;
}

static void wl_setup(net_device_t *dev)
{
	ether_setup(dev);
	dev->open = t_open;
	dev->stop = t_stop;
	dev->xmit = t_xmit;
	dev->mac_addr[0] = 0x02;
	dev->mac_addr[5] = 0x77;
}

int kt_netdev_register(void)
{
	net_device_t *w0, *w1, *w2, *again;
	int ev = nl_open(NETLINK_ROUTE), dels = 0, before;
	uint8_t *priv;

	KT(ev >= 0 && nl_bind(ev, 0, 1) == 0, "listener");
	w0 = alloc_netdev(64, "wlan%d", wl_setup);
	w1 = alloc_netdev(64, "wlan%d", NET_NAME_ENUM, wl_setup);
	KT(w0 && w1, "alloc");
	priv = (uint8_t *)netdev_priv(w0);
	KT(priv && ((uintptr_t)priv & 31) == 0, "priv aligned");
	for (int i = 0; i < 64; i++)
		KT(priv[i] == 0, "priv zeroed");
	KT(register_netdev(w0) == 0 && register_netdev(w1) == 0, "register");
	KT(!kt_memcmp(w0->name, "wlan0", 6) && !kt_memcmp(w1->name, "wlan1", 6),
	   "names %s %s", w0->name, w1->name);
	KT(w0->ifindex == 3 && w1->ifindex == 4, "ifindex %d %d", w0->ifindex,
	   w1->ifindex);
	KT(!netif_running(w0) && w0->reg_state == NETREG_REGISTERED &&
		   w0->type == ARPHRD_ETHER,
	   "starts down");
	KT(count_link_events(ev, w0->ifindex, NULL, NULL) == 1, "NEWLINK");
	{
		net_device_t *d = dev_get_by_name("wlan1");

		KT(d == w1, "by name");
		dev_put(d);
		d = dev_get_by_index(3);
		KT(d == w0, "by index");
		dev_put(d);
	}
	// up / down call the driver
	rtnl_lock();
	KT(dev_change_flags(w0, IFF_UP_) == 0 && open_calls == 1 &&
		   netif_running(w0),
	   "open");
	KT(dev_change_flags(w0, 0) == 0 && stop_calls == 1 && !netif_running(w0),
	   "stop");
	KT(dev_change_flags(w0, IFF_UP_) == 0, "up again");
	rtnl_unlock();
	// a route through it, then away it goes
	KT(route_add(0xC0A80000, 0xFFFFFF00, 0, w0, 0, RTF_UP) == 0, "route");
	before = net_device_live_count();
	unregister_netdev(w0);
	KT(w0->reg_state == NETREG_UNREGISTERED && stop_calls == 2 &&
		   net_device_live_count() == before - 1,
	   "unregistered");
	{
		struct fib_result res;

		KT(fib_lookup(0xC0A80001, &res) != 0 || res.dev != w0,
		   "route flushed");
	}
	KT(!dev_get_by_index(3) && !dev_get_by_name("wlan0"), "not found");
	(void)count_link_events(ev, 3, &dels, NULL);
	KT(dels == 1, "DELLINK %d", dels);
	free_netdev(w0);
	// the name is free again, the index is not reused
	w2 = alloc_netdev(0, "wlan%d", wl_setup);
	KT(w2 && register_netdev(w2) == 0, "re-register");
	KT(!kt_memcmp(w2->name, "wlan0", 6) && w2->ifindex == 5,
	   "reuse name %s idx %d", w2->name, w2->ifindex);
	// a fixed name taken: EEXIST
	again = alloc_netdev(0, "wlan1", wl_setup);
	KT(again && register_netdev(again) == -EEXIST, "EEXIST");
	free_netdev(again);
	// a legacy driver naming its second card "eth0" gets eth1
	{
		static net_device_t legacy;

		mm_memset(&legacy, 0, sizeof(legacy));
		legacy.name = "eth0";
		legacy.mtu = 1500;
		legacy.xmit = t_xmit;
		spinlock_init(&legacy.lock, "legacy");
		KT(net_register(&legacy) == 0 && !kt_memcmp(legacy.name, "eth1", 5),
		   "legacy name %s", legacy.name);
		KT(netif_running(&legacy), "legacy is up");
	}
	unregister_netdev(w1);
	free_netdev(w1);
	unregister_netdev(w2);
	free_netdev(w2);
	sock_close(ev);
	return 0;
}

/* ===========================================================================
 * IPv4 address notifiers
 * ======================================================================== */

struct ia_ev {
	unsigned long event;
	net_device_t *dev;
	uint32_t addr, mask;
	int rtnl;
};
static struct ia_ev ia_evs[16];
static int ia_n;

static void ia_fn(struct inetaddr_notifier *nb, unsigned long event,
		  const struct inet_addr_event *ifa)
{
	(void)nb;
	if (ia_n < 16)
		ia_evs[ia_n] = (struct ia_ev){ event, ifa->dev, ifa->address,
					       ifa->mask, rtnl_is_locked() };
	ia_n++;
}

static struct inetaddr_notifier ia_nb = { .fn = ia_fn };

static int ia_is(int i, unsigned long event, net_device_t *dev,
		 uint32_t addr, uint32_t mask)
{
	return i < ia_n && i < 16 && ia_evs[i].event == event &&
	       ia_evs[i].dev == dev && ia_evs[i].addr == addr &&
	       ia_evs[i].mask == mask && ia_evs[i].rtnl;
}

static int ia_rtm(int fd, struct nlb *b, uint8_t *buf, size_t len,
		  uint16_t type, net_device_t *dev, uint32_t addr, int plen)
{
	struct ifaddrmsg ifa;
	uint32_t a = net_htonl(addr);

	mm_memset(&ifa, 0, sizeof(ifa));
	ifa.ifa_family = AF_INET;
	ifa.ifa_prefixlen = (uint8_t)plen;
	ifa.ifa_index = (uint32_t)dev->ifindex;
	nlb_reset(b);
	nlb_msg(b, type, NLM_F_REQUEST | NLM_F_ACK |
			  (type == RTM_NEWADDR ? NLM_F_CREATE : 0),
		40, &ifa, sizeof(ifa));
	nlb_attr(b, IFA_LOCAL, &a, 4);
	if (nl_send(fd, b) != (int)b->len)
		return -EIO;
	return nl_ack(fd, buf, len, NULL);
}

static int ia_ioctl(unsigned long req, const char *name, uint32_t v)
{
	struct ifreq ifr;
	struct sockaddr_in *sin = req == SIOCSIFNETMASK ?
		(struct sockaddr_in *)&ifr.ifr_netmask :
		(struct sockaddr_in *)&ifr.ifr_addr;

	mm_memset(&ifr, 0, sizeof(ifr));
	for (int i = 0; name[i] && i < 15; i++)
		ifr.ifr_name[i] = name[i];
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = net_htonl(v);
	return net_ioctl(req, &ifr);
}

/* Addresses added, replaced, re-masked and removed through rtnetlink
 * and the ioctls, the device going down and away: the listeners hear of
 * each address that comes (NETDEV_UP) and goes (NETDEV_DOWN), under the
 * rtnl lock, in order; unregistered, they hear nothing. */
int kt_inetaddr_notify(void)
{
	static struct nlb b;
	uint8_t buf[4096];
	int fd = nl_open(NETLINK_ROUTE);
	net_device_t *w;
	uint32_t list[4];
	int n;

	KT(fd >= 0, "socket");
	w = alloc_netdev(0, "ia%d", wl_setup);
	KT(w && register_netdev(w) == 0, "register");
	ia_n = 0;
	inetaddr_notifier_register(&ia_nb);
	/* the first report: the addresses the instance's devices had
	 * already (eth0's), none for the new device */
	rtnl_lock();
	inetaddr_sync();
	KT(inet_dev_addr_list(w, list, 4) == 0, "no address yet");
	rtnl_unlock();
	for (int i = 0; i < ia_n && i < 16; i++)
		KT(ia_evs[i].dev != w && ia_evs[i].event == NETDEV_UP,
		   "first report %d", i);
	KT(ia_n >= 1 && ia_is(0, NETDEV_UP, eth0(), eth0()->ip_addr,
			       eth0()->netmask),
	   "eth0 reported: %d", ia_n);
	ia_n = 0;
	rtnl_lock();
	inetaddr_sync();
	rtnl_unlock();
	KT(ia_n == 0, "nothing new to report: %d", ia_n);

	/* an address comes */
	KT(ia_rtm(fd, &b, buf, sizeof(buf), RTM_NEWADDR, w, 0x0a010203, 24) == 0,
	   "newaddr");
	KT(ia_n == 1 && ia_is(0, NETDEV_UP, w, 0x0a010203, 0xffffff00),
	   "UP %d", ia_n);
	rtnl_lock();
	n = inet_dev_addr_list(w, list, 4);
	rtnl_unlock();
	KT(n == 1 && list[0] == 0x0a010203, "list %d", n);
	/* another replaces it: the old goes first */
	KT(ia_rtm(fd, &b, buf, sizeof(buf), RTM_NEWADDR, w, 0x0a010204, 24) == 0,
	   "newaddr 2");
	KT(ia_n == 3 && ia_is(1, NETDEV_DOWN, w, 0x0a010203, 0xffffff00) &&
		   ia_is(2, NETDEV_UP, w, 0x0a010204, 0xffffff00),
	   "replace %d", ia_n);
	/* a new netmask: the address goes and comes with it */
	KT(ia_ioctl(SIOCSIFNETMASK, w->name, 0xffff0000) == 0, "netmask");
	KT(ia_n == 5 && ia_is(3, NETDEV_DOWN, w, 0x0a010204, 0xffffff00) &&
		   ia_is(4, NETDEV_UP, w, 0x0a010204, 0xffff0000),
	   "remask %d", ia_n);
	/* the same address again: nothing */
	KT(ia_ioctl(SIOCSIFADDR, w->name, 0x0a010204) == 0, "same addr");
	rtnl_lock();
	inetaddr_sync();
	rtnl_unlock();
	KT(ia_n == 5, "unchanged %d", ia_n);
	/* the ioctl's new address */
	KT(ia_ioctl(SIOCSIFADDR, w->name, 0x0a010505) == 0, "ioctl addr");
	KT(ia_n == 7 && ia_is(5, NETDEV_DOWN, w, 0x0a010204, 0xffff0000) &&
		   ia_is(6, NETDEV_UP, w, 0x0a010505, 0xffff0000),
	   "ioctl %d", ia_n);
	/* down and up: the address stays */
	rtnl_lock();
	KT(dev_change_flags(w, IFF_UP_) == 0 && dev_change_flags(w, 0) == 0,
	   "up/down");
	inetaddr_sync();
	rtnl_unlock();
	KT(ia_n == 7, "down keeps it %d", ia_n);
	/* removed */
	KT(ia_rtm(fd, &b, buf, sizeof(buf), RTM_DELADDR, w, 0x0a010505, 16) == 0,
	   "deladdr");
	KT(ia_n == 8 && ia_is(7, NETDEV_DOWN, w, 0x0a010505, 0xffff0000),
	   "removed %d", ia_n);
	rtnl_lock();
	KT(inet_dev_addr_list(w, list, 4) == 0, "empty list");
	rtnl_unlock();
	/* an address, then the device goes: the address goes with it */
	KT(ia_rtm(fd, &b, buf, sizeof(buf), RTM_NEWADDR, w, 0x0a010606, 24) == 0,
	   "newaddr 3");
	KT(ia_n == 9, "added %d", ia_n);
	unregister_netdev(w);
	KT(ia_n == 10 && ia_is(9, NETDEV_DOWN, w, 0x0a010606, 0xffffff00),
	   "unregister %d", ia_n);
	free_netdev(w);
	/* a listener that left hears nothing */
	inetaddr_notifier_unregister(&ia_nb);
	w = alloc_netdev(0, "ia%d", wl_setup);
	KT(w && register_netdev(w) == 0, "register 2");
	KT(ia_rtm(fd, &b, buf, sizeof(buf), RTM_NEWADDR, w, 0x0a010707, 24) == 0,
	   "newaddr 4");
	KT(ia_n == 10, "unregistered listener %d", ia_n);
	unregister_netdev(w);
	free_netdev(w);
	sock_close(fd);
	return 0;
}

/* ===========================================================================
 * Generic netlink
 * ======================================================================== */

enum { KA_UNSPEC, KA_VAL, KA_NAME, KA_COUNT, KA_MAX = KA_COUNT };
enum { KC_UNSPEC, KC_ECHO, KC_ADMIN, KC_DUMP, KC_NOTIFY, KC_SMALL };

static struct genl_family kt_family;
static int pre_calls, post_calls, done_calls;

static const struct nla_policy kt_pol[KA_MAX + 1] = {
	[KA_VAL] = { .type = NLA_U32 },
	[KA_NAME] = { .type = NLA_STRING, .len = 8 },
	[KA_COUNT] = NLA_POLICY_RANGE(NLA_U32, 0, 30000),
};

static int kt_pre(const struct genl_split_ops *ops, sk_buff_t *skb,
		  struct genl_info *info)
{
	(void)skb;
	pre_calls++;
	info->user_ptr[0] = (void *)(uintptr_t)(0x1000 + ops->cmd);
	return 0;
}

static void kt_post(const struct genl_split_ops *ops, sk_buff_t *skb,
		    struct genl_info *info)
{
	(void)skb;
	if (info->user_ptr[0] == (void *)(uintptr_t)(0x1000 + ops->cmd))
		post_calls++;
}

static int kt_echo(sk_buff_t *skb, struct genl_info *info)
{
	sk_buff_t *msg;
	void *hdr;

	(void)skb;
	if (!info->attrs[KA_VAL])
		return -EINVAL;
	msg = genlmsg_new(NLMSG_DEFAULT_SIZE, 0);
	if (!msg)
		return -ENOMEM;
	hdr = genlmsg_put_reply(msg, info, &kt_family, 0, KC_ECHO);
	if (!hdr || nla_put_u32(msg, KA_VAL, nla_get_u32(info->attrs[KA_VAL]) + 1)) {
		nlmsg_free(msg);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	return genlmsg_reply(msg, info);
}

static int kt_admin(sk_buff_t *skb, struct genl_info *info)
{
	(void)skb;
	(void)info;
	return 0;
}

static int kt_dump(sk_buff_t *skb, struct netlink_callback *cb)
{
	const struct genl_info *info = genl_info_dump(cb);
	uint32_t count = info->attrs && info->attrs[KA_COUNT] ?
				 nla_get_u32(info->attrs[KA_COUNT]) :
				 10;
	uint32_t i = (uint32_t)cb->args[0];

	for (; i < count; i++) {
		void *hdr = genlmsg_put(skb, NETLINK_CB(cb->skb).portid,
					cb->nlh->nlmsg_seq, &kt_family,
					NLM_F_MULTI, KC_DUMP);

		if (!hdr)
			break;
		if (nla_put_u32(skb, KA_VAL, i) ||
		    nla_put_string(skb, KA_NAME, "item")) {
			genlmsg_cancel(skb, hdr);
			break;
		}
		genlmsg_end(skb, hdr);
	}
	cb->args[0] = i;
	return (int)skb->len;
}

static int kt_dump_done(struct netlink_callback *cb)
{
	(void)cb;
	done_calls++;
	return 0;
}

static int kt_notify(sk_buff_t *skb, struct genl_info *info)
{
	sk_buff_t *msg = genlmsg_new(64, 0);
	void *hdr;

	(void)skb;
	(void)info;
	if (!msg)
		return -ENOMEM;
	hdr = genlmsg_put(msg, 0, 0, &kt_family, 0, KC_NOTIFY);
	if (!hdr || nla_put_u32(msg, KA_VAL, 4242)) {
		nlmsg_free(msg);
		return -EMSGSIZE;
	}
	genlmsg_end(msg, hdr);
	genlmsg_multicast(&kt_family, msg, 0, 0, 0);
	return 0;
}

static const struct genl_ops kt_ops[] = {
	{ .cmd = KC_ECHO, .doit = kt_echo,
	  .validate = GENL_DONT_VALIDATE_STRICT | GENL_DONT_VALIDATE_DUMP },
	{ .cmd = KC_ADMIN, .doit = kt_admin, .flags = GENL_ADMIN_PERM },
	{ .cmd = KC_DUMP, .dumpit = kt_dump, .done = kt_dump_done },
	{ .cmd = KC_NOTIFY, .doit = kt_notify, .flags = GENL_UNS_ADMIN_PERM },
};

static const struct genl_small_ops kt_small_ops[] = {
	{ .cmd = KC_SMALL, .doit = kt_admin },
};

static const struct genl_multicast_group kt_mcgrps[] = {
	{ .name = "events" },
	{ .name = "secure", .flags = GENL_MCAST_CAP_NET_ADMIN },
};

static struct genl_family kt_family = {
	.name = "kttest",
	.version = 3,
	.maxattr = KA_MAX,
	.policy = kt_pol,
	.parallel_ops = 0,
	.pre_doit = kt_pre,
	.post_doit = kt_post,
	.ops = kt_ops,
	.n_ops = 4,
	.small_ops = kt_small_ops,
	.n_small_ops = 1,
	.mcgrps = kt_mcgrps,
	.n_mcgrps = 2,
	.resv_start_op = KC_NOTIFY,
};

/* CTRL_CMD_GETFAMILY by name: the id (and the group ids), or -errno. */
static int genl_resolve(int fd, const char *name, int *grp_events,
			int *grp_secure)
{
	static struct nlb b;
	uint8_t buf[8192];
	struct genlmsghdr g = { .cmd = CTRL_CMD_GETFAMILY, .version = 1 };
	struct nlmsghdr *h = (struct nlmsghdr *)buf;
	struct nlattr *tb[CTRL_ATTR_MAX + 1];
	int n;

	nlb_reset(&b);
	nlb_msg(&b, GENL_ID_CTRL, NLM_F_REQUEST, 1, &g, sizeof(g));
	nlb_str(&b, CTRL_ATTR_FAMILY_NAME, name);
	if (nl_send(fd, &b) != (int)b.len)
		return -1000;
	n = nl_recv(fd, buf, sizeof(buf), 0, NULL, NULL, NULL);
	if (n <= 0)
		return -1001;
	if (h->nlmsg_type == NLMSG_ERROR)
		return ((struct nlmsgerr *)NLMSG_DATA(h))->error;
	if (nlmsg_parse_deprecated(h, GENL_HDRLEN, tb, CTRL_ATTR_MAX, NULL, NULL) ||
	    !tb[CTRL_ATTR_FAMILY_ID])
		return -1002;
	if (tb[CTRL_ATTR_MCAST_GROUPS] && (grp_events || grp_secure)) {
		struct nlattr *grp;
		int rem;

		nla_for_each_nested(grp, tb[CTRL_ATTR_MCAST_GROUPS], rem) {
			struct nlattr *gt[3];

			if (nla_parse_nested_deprecated(gt, 2, grp, NULL, NULL) ||
			    !gt[1] || !gt[2])
				continue;
			if (grp_events && !nla_strcmp(gt[1], "events"))
				*grp_events = (int)nla_get_u32(gt[2]);
			if (grp_secure && !nla_strcmp(gt[1], "secure"))
				*grp_secure = (int)nla_get_u32(gt[2]);
			if (grp_events && !nla_strcmp(gt[1], "notify"))
				*grp_events = (int)nla_get_u32(gt[2]);
		}
	}
	return nla_get_u16(tb[CTRL_ATTR_FAMILY_ID]);
}

int kt_genl_ctrl(void)
{
	static struct nlb b;
	uint8_t buf[16384];
	int fd = nl_open(NETLINK_GENERIC), id, notify = -1, n, fams = 0;
	int done = 0, saw_ctrl = 0;
	struct genlmsghdr g = { .cmd = CTRL_CMD_GETFAMILY, .version = 1 };

	KT(fd >= 0, "socket %d", fd);
	id = genl_resolve(fd, "nlctrl", &notify, NULL);
	KT(id == GENL_ID_CTRL && notify == GENL_ID_CTRL, "nlctrl id %d grp %d",
	   id, notify);
	KT(genl_resolve(fd, "nonexistent", NULL, NULL) == -ENOENT, "ENOENT");
	// by id, with the ops
	nlb_reset(&b);
	nlb_msg(&b, GENL_ID_CTRL, NLM_F_REQUEST, 2, &g, sizeof(g));
	{
		uint16_t v = GENL_ID_CTRL;

		nlb_attr(&b, CTRL_ATTR_FAMILY_ID, &v, 2);
	}
	KT(nl_send(fd, &b) == (int)b.len, "send by id");
	n = nl_recv(fd, buf, sizeof(buf), 0, NULL, NULL, NULL);
	{
		struct nlmsghdr *h = (struct nlmsghdr *)buf;
		struct nlattr *tb[CTRL_ATTR_MAX + 1], *op;
		int rem, has_getfamily = 0;

		KT(n > 0 && h->nlmsg_type == GENL_ID_CTRL &&
			   !nlmsg_parse_deprecated(h, GENL_HDRLEN, tb,
						   CTRL_ATTR_MAX, NULL, NULL) &&
			   tb[CTRL_ATTR_OPS] && tb[CTRL_ATTR_VERSION] &&
			   nla_get_u32(tb[CTRL_ATTR_VERSION]) == 2 &&
			   tb[CTRL_ATTR_MAXATTR] &&
			   !nla_strcmp(tb[CTRL_ATTR_FAMILY_NAME], "nlctrl"),
		   "by id");
		KT(((struct genlmsghdr *)NLMSG_DATA(h))->cmd == CTRL_CMD_NEWFAMILY,
		   "cmd");
		nla_for_each_nested(op, tb[CTRL_ATTR_OPS], rem) {
			struct nlattr *ot[3];

			if (!nla_parse_nested_deprecated(ot, 2, op, NULL, NULL) &&
			    ot[1] && nla_get_u32(ot[1]) == CTRL_CMD_GETFAMILY &&
			    ot[2] &&
			    (nla_get_u32(ot[2]) &
			     (GENL_CMD_CAP_DO | GENL_CMD_CAP_DUMP)) ==
				    (GENL_CMD_CAP_DO | GENL_CMD_CAP_DUMP))
				has_getfamily = 1;
		}
		KT(has_getfamily, "ops list");
	}
	// unknown id
	nlb_reset(&b);
	nlb_msg(&b, GENL_ID_CTRL, NLM_F_REQUEST, 3, &g, sizeof(g));
	{
		uint16_t v = 999;

		nlb_attr(&b, CTRL_ATTR_FAMILY_ID, &v, 2);
	}
	KT(nl_send(fd, &b) == (int)b.len, "send 999");
	KT(nl_ack(fd, buf, sizeof(buf), NULL) == -ENOENT, "id ENOENT");
	// neither: EINVAL
	nlb_reset(&b);
	nlb_msg(&b, GENL_ID_CTRL, NLM_F_REQUEST, 4, &g, sizeof(g));
	KT(nl_send(fd, &b) == (int)b.len, "send none");
	KT(nl_ack(fd, buf, sizeof(buf), NULL) == -EINVAL, "no attrs EINVAL");
	// a family id nobody has: ENOENT
	nlb_reset(&b);
	nlb_msg(&b, 0x300, NLM_F_REQUEST, 5, &g, sizeof(g));
	KT(nl_send(fd, &b) == (int)b.len, "send 0x300");
	KT(nl_ack(fd, buf, sizeof(buf), NULL) == -ENOENT, "unknown family");
	// short genl header: EINVAL
	nlb_reset(&b);
	nlb_msg(&b, GENL_ID_CTRL, NLM_F_REQUEST, 6, &g, 2);
	KT(nl_send(fd, &b) == (int)b.len, "send short");
	KT(nl_ack(fd, buf, sizeof(buf), NULL) == -EINVAL, "short header");
	// unknown command: EOPNOTSUPP
	{
		struct genlmsghdr g2 = { .cmd = 77, .version = 1 };

		nlb_reset(&b);
		nlb_msg(&b, GENL_ID_CTRL, NLM_F_REQUEST, 7, &g2, sizeof(g2));
		KT(nl_send(fd, &b) == (int)b.len, "send cmd 77");
		KT(nl_ack(fd, buf, sizeof(buf), NULL) == -EOPNOTSUPP, "cmd 77");
	}
	// the dump of every family
	nlb_reset(&b);
	nlb_msg(&b, GENL_ID_CTRL, NLM_F_REQUEST | NLM_F_DUMP, 8, &g, sizeof(g));
	KT(nl_send(fd, &b) == (int)b.len, "send dump");
	while (!done && (n = nl_recv(fd, buf, sizeof(buf), 0, NULL, NULL,
				     NULL)) > 0) {
		struct nlmsghdr *h = (struct nlmsghdr *)buf;

		while (nlmsg_ok(h, n)) {
			if (h->nlmsg_type == NLMSG_DONE)
				done = 1;
			else if (h->nlmsg_type == GENL_ID_CTRL) {
				struct nlattr *tb[CTRL_ATTR_MAX + 1];

				fams++;
				if (!nlmsg_parse_deprecated(h, GENL_HDRLEN, tb,
							    CTRL_ATTR_MAX, NULL,
							    NULL) &&
				    tb[CTRL_ATTR_FAMILY_NAME] &&
				    !nla_strcmp(tb[CTRL_ATTR_FAMILY_NAME], "nlctrl"))
					saw_ctrl = 1;
			}
			h = nlmsg_next(h, &n);
		}
	}
	KT(done && saw_ctrl && fams >= 1, "dump %d %d %d", done, saw_ctrl, fams);
	sock_close(fd);
	return 0;
}

int kt_genl_family(void)
{
	static struct nlb b;
	uint8_t buf[16384];
	int fd = nl_open(NETLINK_GENERIC), lis = nl_open(NETLINK_GENERIC);
	int id, ev = -1, sec = -1, rc, n;
	struct genlmsghdr g = { .version = 3 };

	KT(fd >= 0 && lis >= 0, "sockets");
	pre_calls = post_calls = done_calls = 0;
	KT(genl_register_family(&kt_family) == 0, "register");
	KT(genl_register_family(&kt_family) == -EEXIST, "twice");
	id = genl_resolve(fd, "kttest", &ev, &sec);
	KT(id >= GENL_START_ALLOC && ev > 0 && sec == ev + 1, "id %d %d %d", id,
	   ev, sec);

	// echo (liberal: an unknown attribute is ignored)
	g.cmd = KC_ECHO;
	nlb_reset(&b);
	nlb_msg(&b, (uint16_t)id, NLM_F_REQUEST, 1, &g, sizeof(g));
	nlb_u32(&b, KA_VAL, 41);
	nlb_u32(&b, 50, 1);
	KT(nl_send(fd, &b) == (int)b.len, "send echo");
	n = nl_recv(fd, buf, sizeof(buf), 0, NULL, NULL, NULL);
	{
		struct nlmsghdr *h = (struct nlmsghdr *)buf;
		struct nlattr *tb[KA_MAX + 1];

		KT(n > 0 && h->nlmsg_type == id &&
			   !genlmsg_parse_deprecated(h, &kt_family, tb, KA_MAX,
						     NULL, NULL) &&
			   tb[KA_VAL] && nla_get_u32(tb[KA_VAL]) == 42 &&
			   ((struct genlmsghdr *)NLMSG_DATA(h))->version == 3,
		   "echo reply");
	}
	KT(pre_calls == 1 && post_calls == 1, "pre/post %d %d", pre_calls,
	   post_calls);
	// a policy violation: EINVAL/ERANGE, no doit, no post
	nlb_reset(&b);
	nlb_msg(&b, (uint16_t)id, NLM_F_REQUEST, 2, &g, sizeof(g));
	nlb_str(&b, KA_NAME, "much too long");
	KT(nl_send(fd, &b) == (int)b.len, "send long");
	rc = nl_ack(fd, buf, sizeof(buf), NULL);
	KT(rc == -ERANGE && pre_calls == 1, "policy %d", rc);
	// strict from resv_start_op on: unknown attribute rejected
	g.cmd = KC_NOTIFY;
	nlb_reset(&b);
	nlb_msg(&b, (uint16_t)id, NLM_F_REQUEST, 3, &g, sizeof(g));
	nlb_u32(&b, 50, 1);
	KT(nl_send(fd, &b) == (int)b.len, "send strict");
	KT(nl_ack(fd, buf, sizeof(buf), NULL) == -EINVAL, "strict op");
	// permissions
	test_not_capable = 1;
	g.cmd = KC_ADMIN;
	nlb_reset(&b);
	nlb_msg(&b, (uint16_t)id, NLM_F_REQUEST | NLM_F_ACK, 4, &g, sizeof(g));
	KT(nl_send(fd, &b) == (int)b.len, "send admin");
	rc = nl_ack(fd, buf, sizeof(buf), NULL);
	KT(rc == -EPERM, "admin unprivileged %d", rc);
	rc = set_int(lis, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, sec);
	KT(rc == -EPERM, "secure group unprivileged %d", rc);
	test_not_capable = 0;
	KT(nl_send(fd, &b) == (int)b.len, "send admin 2");
	KT(nl_ack(fd, buf, sizeof(buf), NULL) == 0, "admin privileged");
	g.cmd = KC_SMALL;
	nlb_reset(&b);
	nlb_msg(&b, (uint16_t)id, NLM_F_REQUEST | NLM_F_ACK, 5, &g, sizeof(g));
	KT(nl_send(fd, &b) == (int)b.len, "send small");
	KT(nl_ack(fd, buf, sizeof(buf), NULL) == 0, "small op");
	// a dump request for a do-only command: EOPNOTSUPP
	g.cmd = KC_ECHO;
	nlb_reset(&b);
	nlb_msg(&b, (uint16_t)id, NLM_F_REQUEST | NLM_F_DUMP, 6, &g, sizeof(g));
	KT(nl_send(fd, &b) == (int)b.len, "send dump echo");
	KT(nl_ack(fd, buf, sizeof(buf), NULL) == -EOPNOTSUPP, "no dumpit");

	// multicast to the family's group
	KT(set_int(lis, SOL_NETLINK, NETLINK_ADD_MEMBERSHIP, ev) == 0, "join");
	KT(genl_has_listeners(&kt_family, NULL, 0), "has listeners");
	g.cmd = KC_NOTIFY;
	nlb_reset(&b);
	nlb_msg(&b, (uint16_t)id, NLM_F_REQUEST, 7, &g, sizeof(g));
	KT(nl_send(fd, &b) == (int)b.len, "send notify");
	n = nl_recv(lis, buf, sizeof(buf), 0, NULL, NULL, NULL);
	KT(n > 0 && ((struct nlmsghdr *)buf)->nlmsg_type == id &&
		   ((struct genlmsghdr *)NLMSG_DATA((struct nlmsghdr *)buf))->cmd ==
			   KC_NOTIFY,
	   "event %d", n);

	// a long dump through a small receive buffer: every item once, in
	// order, over several batches
	KT(set_int(fd, SOL_SOCKET, SO_RCVBUF, 4096) == 0, "rcvbuf");
	g.cmd = KC_DUMP;
	nlb_reset(&b);
	nlb_msg(&b, (uint16_t)id, NLM_F_REQUEST | NLM_F_DUMP, 8, &g, sizeof(g));
	nlb_u32(&b, KA_COUNT, 5000);
	KT(nl_send(fd, &b) == (int)b.len, "send dump");
	{
		uint32_t next = 0;
		int batches = 0, done = 0;

		while (!done && batches < 10000) {
			struct nlmsghdr *h = (struct nlmsghdr *)buf;

			n = nl_recv(fd, buf, sizeof(buf), 0, NULL, NULL, NULL);
			KT(n > 0, "batch %d: %d", batches, n);
			batches++;
			while (nlmsg_ok(h, n)) {
				if (h->nlmsg_type == NLMSG_DONE) {
					KT(*(int *)NLMSG_DATA(h) == 0, "done err");
					done = 1;
				} else {
					struct nlattr *tb[KA_MAX + 1];

					KT(h->nlmsg_type == id &&
						   (h->nlmsg_flags & NLM_F_MULTI) &&
						   !genlmsg_parse_deprecated(
							   h, &kt_family, tb,
							   KA_MAX, NULL, NULL) &&
						   tb[KA_VAL] &&
						   nla_get_u32(tb[KA_VAL]) == next,
					   "item %u", next);
					next++;
				}
				h = nlmsg_next(h, &n);
			}
		}
		KT(done && next == 5000 && batches > 5 && done_calls == 1,
		   "dump: %u items, %d batches, done %d", next, batches,
		   done_calls);
	}
	// a second dump while one runs: EBUSY; closing ends it (done).  The
	// receive buffer is large again: an answer that does not fit is lost
	// (and reported as ENOBUFS).
	KT(set_int(fd, SOL_SOCKET, SO_RCVBUF, 200000) == 0, "rcvbuf 2");
	nlb_reset(&b);
	nlb_msg(&b, (uint16_t)id, NLM_F_REQUEST | NLM_F_DUMP, 9, &g, sizeof(g));
	nlb_u32(&b, KA_COUNT, 3000);
	KT(nl_send(fd, &b) == (int)b.len, "send dump 2");
	b.cur->nlmsg_seq = 10;
	KT(nl_send(fd, &b) == (int)b.len, "send dump 3");
	{
		int busy = 0;

		for (int i = 0; i < 50 && !busy; i++) {
			struct nlmsghdr *h = (struct nlmsghdr *)buf;

			n = nl_recv(fd, buf, 4096, MSG_PEEK, NULL, NULL, NULL);
			if (n <= 0)
				break;
			if (h->nlmsg_type == NLMSG_ERROR && h->nlmsg_seq == 10) {
				busy = ((struct nlmsgerr *)NLMSG_DATA(h))->error ==
				       -EBUSY;
			}
			(void)nl_recv(fd, buf, 4096, 0, NULL, NULL, NULL);
		}
		KT(busy, "EBUSY");
	}
	sock_close(fd);
	KT(done_calls == 2, "done on close %d", done_calls);

	KT(genl_unregister_family(&kt_family) == 0, "unregister");
	fd = nl_open(NETLINK_GENERIC);
	KT(genl_resolve(fd, "kttest", NULL, NULL) == -ENOENT, "gone");
	g.cmd = KC_ECHO;
	nlb_reset(&b);
	nlb_msg(&b, (uint16_t)id, NLM_F_REQUEST, 11, &g, sizeof(g));
	nlb_u32(&b, KA_VAL, 1);
	KT(nl_send(fd, &b) == (int)b.len, "send after");
	KT(nl_ack(fd, buf, sizeof(buf), NULL) == -ENOENT, "requests ENOENT");
	sock_close(fd);
	sock_close(lis);
	// a family with a command declared twice is refused
	{
		static const struct genl_ops dup_ops[] = {
			{ .cmd = 1, .doit = kt_admin },
			{ .cmd = 1, .doit = kt_admin },
		};
		static struct genl_family dup = {
			.name = "ktdup",
			.ops = dup_ops,
			.n_ops = 2,
		};

		KT(genl_register_family(&dup) == -EINVAL, "duplicate command");
	}
	return 0;
}

/* ===========================================================================
 * Packet sockets
 * ======================================================================== */

static int pk_bind(int fd, int ifindex, uint16_t proto)
{
	struct sockaddr_ll sll;
	net_socket_t *s = sock_family_get(fd);

	mm_memset(&sll, 0, sizeof(sll));
	sll.sll_family = AF_PACKET;
	sll.sll_protocol = (uint16_t)((proto >> 8) | (proto << 8));
	sll.sll_ifindex = ifindex;
	return s ? s->pops->bind(s, &sll, sizeof(sll)) : -EBADF;
}

static int pk_recv(int fd, void *buf, size_t len, struct sockaddr_ll *sll)
{
	struct iovec iov = { .iov_base = buf, .iov_len = len };
	struct msghdr m;
	struct sockaddr_ll a;

	softirq_drain();
	mm_memset(&m, 0, sizeof(m));
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	m.msg_name = &a;
	m.msg_namelen = sizeof(a);
	{
		int r = sock_recvmsg(fd, &m, MSG_DONTWAIT);

		if (r >= 0 && sll)
			*sll = a;
		return r;
	}
}

static int pk_sendto(int fd, const void *buf, size_t len,
		     const struct sockaddr_ll *to)
{
	struct iovec iov = { .iov_base = (void *)buf, .iov_len = len };
	struct msghdr m;

	mm_memset(&m, 0, sizeof(m));
	m.msg_iov = &iov;
	m.msg_iovlen = 1;
	if (to) {
		m.msg_name = (void *)to;
		m.msg_namelen = sizeof(*to);
	}
	return sock_sendmsg(fd, &m, 0);
}

static int attach(int fd, const struct sock_filter *f, uint16_t n)
{
	struct sock_fprog p;

	mm_memset(&p, 0, sizeof(p));
	p.len = n;
	p.filter = (uint64_t)(uintptr_t)f;
	return sock_setsockopt(fd, SOL_SOCKET, SO_ATTACH_FILTER, &p, sizeof(p));
}

static void rx_frame(uint16_t type, const uint8_t *dst, const uint8_t *src,
		     int len)
{
	uint8_t f[1514];

	mm_memset(f, 0, sizeof(f));
	mm_memcpy(f, dst, 6);
	mm_memcpy(f + 6, src, 6);
	f[12] = (uint8_t)(type >> 8);
	f[13] = (uint8_t)type;
	for (int i = 14; i < len; i++)
		f[i] = (uint8_t)i;
	net_rx_packet(eth0(), f, (uint16_t)len);
	softirq_drain();
}

int kt_packet(void)
{
	net_device_t *dev = eth0();
	static const uint8_t bc[6] = { 0xff, 0xff, 0xff, 0xff, 0xff, 0xff };
	static const uint8_t peer[6] = { 0x02, 0, 0, 0, 0, 0x42 };
	uint8_t buf[2048];
	struct sockaddr_ll sll;
	int all = sock_create(AF_PACKET, SOCK_RAW, 0x0300); // htons(ETH_P_ALL)
	int pae = sock_create(AF_PACKET, SOCK_DGRAM, 0);
	int n;

	KT(all >= 0 && pae >= 0, "sockets %d %d", all, pae);
	KT(sock_create(AF_PACKET, SOCK_STREAM, 0) == -ESOCKTNOSUPPORT, "stream");
	KT(pk_bind(pae, dev->ifindex, ETH_P_PAE) == 0, "bind EAPOL");
	KT(pk_bind(pae, 99, ETH_P_PAE) == -ENODEV, "bind no device");
	// a received EAPOL frame: both see it
	rx_frame(ETH_P_PAE, dev->mac_addr, peer, 60);
	n = pk_recv(all, buf, sizeof(buf), &sll);
	KT(n == 60 && buf[12] == 0x88 && buf[13] == 0x8E, "raw got %d", n);
	KT(sll.sll_family == AF_PACKET && sll.sll_ifindex == dev->ifindex &&
		   sll.sll_pkttype == PACKET_HOST && sll.sll_hatype == ARPHRD_ETHER &&
		   sll.sll_halen == 6 && !kt_memcmp(sll.sll_addr, peer, 6) &&
		   sll.sll_protocol == 0x8E88,
	   "sockaddr_ll %d %d %d %x", sll.sll_ifindex, sll.sll_pkttype,
	   sll.sll_hatype, sll.sll_protocol);
	n = pk_recv(pae, buf, sizeof(buf), &sll);
	KT(n == 46 && buf[0] == 14, "dgram from the network header %d", n);
	// another protocol: only ETH_P_ALL sees it, and broadcast
	rx_frame(0x88B5, bc, peer, 80);
	n = pk_recv(all, buf, sizeof(buf), &sll);
	KT(n == 80 && sll.sll_pkttype == PACKET_BROADCAST, "bcast %d %d", n,
	   sll.sll_pkttype);
	KT(pk_recv(pae, buf, sizeof(buf), NULL) == -EAGAIN, "EAPOL only");
	// sent frames: OUTGOING to the others, not to the sender
	{
		uint8_t f[64];
		int tx = sock_create(AF_PACKET, SOCK_RAW, 0);

		KT(tx >= 0 && pk_bind(tx, dev->ifindex, 0) == 0, "tx socket");
		mm_memset(f, 0, sizeof(f));
		mm_memcpy(f, peer, 6);
		mm_memcpy(f + 6, dev->mac_addr, 6);
		f[12] = 0x88;
		f[13] = 0xB5;
		KT(pk_sendto(tx, f, sizeof(f), NULL) == (int)sizeof(f), "send raw");
		n = pk_recv(all, buf, sizeof(buf), &sll);
		KT(n == 64 && sll.sll_pkttype == PACKET_OUTGOING, "outgoing %d %d", n,
		   sll.sll_pkttype);
		KT(pk_recv(tx, buf, sizeof(buf), NULL) == -EAGAIN,
		   "the sender saw its own");
		KT(pk_sendto(tx, f, 10, NULL) == -EINVAL, "short raw frame");
		{
			uint8_t big[1600];

			mm_memset(big, 0, sizeof(big));
			mm_memcpy(big, f, 14);
			KT(pk_sendto(tx, big, 1515, NULL) == -EMSGSIZE, "too big");
		}
		sock_close(tx);
	}
	// SOCK_DGRAM send builds the Ethernet header
	{
		struct sockaddr_ll to;
		uint8_t payload[20];

		mm_memset(&to, 0, sizeof(to));
		to.sll_family = AF_PACKET;
		to.sll_ifindex = dev->ifindex;
		to.sll_protocol = 0x8E88;
		to.sll_halen = 6;
		mm_memcpy(to.sll_addr, peer, 6);
		mm_memset(payload, 0x5A, sizeof(payload));
		KT(pk_sendto(pae, payload, sizeof(payload), &to) == 20, "dgram send");
		n = pk_recv(all, buf, sizeof(buf), &sll);
		KT(n == 34 && !kt_memcmp(buf, peer, 6) &&
			   !kt_memcmp(buf + 6, dev->mac_addr, 6) && buf[12] == 0x88 &&
			   buf[13] == 0x8E && buf[14] == 0x5A,
		   "built header %d", n);
		to.sll_ifindex = 77;
		KT(pk_sendto(pae, payload, sizeof(payload), &to) == -ENXIO,
		   "no such device");
	}
	// filters: accept only 0x88B5, cut to 20 bytes
	{
		static const struct sock_filter only_b5[] = {
			{ BPF_LD | BPF_H | BPF_ABS, 0, 0, 12 },
			{ BPF_JMP | BPF_JEQ | BPF_K, 0, 1, 0x88B5 },
			{ BPF_RET | BPF_K, 0, 0, 20 },
			{ BPF_RET | BPF_K, 0, 0, 0 },
		};
		static const struct sock_filter bad_jump[] = {
			{ BPF_JMP | BPF_JA, 0, 0, 5 },
			{ BPF_RET | BPF_K, 0, 0, 0 },
		};
		static const struct sock_filter no_ret[] = {
			{ BPF_LD | BPF_IMM, 0, 0, 1 },
		};
		static const struct sock_filter bad_op[] = {
			{ 0xFFFF, 0, 0, 0 },
			{ BPF_RET | BPF_K, 0, 0, 0 },
		};
		struct tpacket_stats st;
		socklen_t len = sizeof(st);

		KT(attach(all, bad_jump, 2) == -EINVAL, "bad jump");
		KT(attach(all, no_ret, 1) == -EINVAL, "no return");
		KT(attach(all, bad_op, 2) == -EINVAL, "bad opcode");
		KT(attach(all, only_b5, 0) == -EINVAL, "empty program");
		KT(attach(all, only_b5, 4) == 0, "attach");
		KT(sock_getsockopt(all, SOL_PACKET, PACKET_STATISTICS, &st, &len) ==
			   0,
		   "stats reset");
		rx_frame(ETH_P_PAE, dev->mac_addr, peer, 60);
		KT(pk_recv(all, buf, sizeof(buf), NULL) == -EAGAIN, "filtered out");
		rx_frame(0x88B5, dev->mac_addr, peer, 90);
		n = pk_recv(all, buf, sizeof(buf), NULL);
		KT(n == 20, "cut to 20: %d", n);
		len = sizeof(st);
		KT(sock_getsockopt(all, SOL_PACKET, PACKET_STATISTICS, &st, &len) ==
				   0 &&
			   st.tp_packets == 1 && st.tp_drops == 0,
		   "stats %u %u", st.tp_packets, st.tp_drops);
		KT(set_int(all, SOL_SOCKET, SO_LOCK_FILTER, 1) == 0, "lock");
		KT(sock_setsockopt(all, SOL_SOCKET, SO_DETACH_FILTER, NULL, 0) ==
			   -EPERM,
		   "locked detach");
		KT(attach(all, only_b5, 4) == -EPERM, "locked attach");
	}
	// the l2_packet "not for another station" filter (ancillary load)
	{
		static const struct sock_filter pkttype[] = {
			{ 0x30, 0, 0, 0xfffff004 },
			{ 0x15, 1, 0, 0x00000003 },
			{ 0x6, 0, 0, 0xffffffff },
			{ 0x6, 0, 0, 0x00000000 },
		};
		int s = sock_create(AF_PACKET, SOCK_RAW, 0x0300);

		KT(s >= 0 && attach(s, pkttype, 4) == 0, "pkttype filter");
		dev->flags |= IFF_PROMISC;
		rx_frame(0x88B5, peer, peer, 60); // to another station
		KT(pk_recv(s, buf, sizeof(buf), NULL) == -EAGAIN, "OTHERHOST kept");
		rx_frame(0x88B5, dev->mac_addr, peer, 60);
		KT(pk_recv(s, buf, sizeof(buf), NULL) == 60, "HOST dropped");
		dev->flags &= ~(uint32_t)IFF_PROMISC;
		sock_close(s);
	}
	sock_close(all);
	sock_close(pae);
	KT(packet_sockets_active == 0, "active count %d", packet_sockets_active);
	return 0;
}

/* Memberships: a socket adding the same one twice holds it once on the
 * device, and closing the socket undoes it once -- another user's
 * promiscuous mode stays.  And a socket of one protocol, alone, gets its
 * frames through the lock-free protocol check and no others. */
int kt_packet_mc(void)
{
	net_device_t *dev = eth0();
	static const uint8_t peer[6] = { 0x02, 0, 0, 0, 0, 0x43 };
	struct packet_mreq mr;
	uint8_t buf[256];
	int s = sock_create(AF_PACKET, SOCK_RAW, 0);
	int base = dev->promiscuity, pae;

	KT(s >= 0, "socket");
	KT(dev_set_promiscuity(dev, 1) == 0, "another user");
	mm_memset(&mr, 0, sizeof(mr));
	mr.mr_ifindex = dev->ifindex;
	mr.mr_type = PACKET_MR_PROMISC;
	KT(sock_setsockopt(s, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr,
			   sizeof(mr)) == 0,
	   "add");
	KT(sock_setsockopt(s, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr,
			   sizeof(mr)) == 0,
	   "add again");
	KT(dev->promiscuity == base + 2, "held once: %d", dev->promiscuity);
	sock_close(s);
	KT(dev->promiscuity == base + 1 && (dev->flags & IFF_PROMISC),
	   "after close: %d", dev->promiscuity);
	KT(dev_set_promiscuity(dev, -1) == 0 && dev->promiscuity == base,
	   "back: %d", dev->promiscuity);

	pae = sock_create(AF_PACKET, SOCK_DGRAM, 0);
	KT(pae >= 0 && pk_bind(pae, dev->ifindex, ETH_P_PAE) == 0, "EAPOL");
	rx_frame(0x88B5, dev->mac_addr, peer, 60);
	rx_frame(ETH_P_IP, dev->mac_addr, peer, 60);
	KT(pk_recv(pae, buf, sizeof(buf), NULL) == -EAGAIN, "other protocols");
	rx_frame(ETH_P_PAE, dev->mac_addr, peer, 60);
	KT(pk_recv(pae, buf, sizeof(buf), NULL) == 46, "EAPOL frame");
	sock_close(pae);
	KT(packet_sockets_active == 0, "active %d", packet_sockets_active);
	return 0;
}

/* A packet socket on the loopback device sees the traffic both ways. */
int kt_packet_lo(void)
{
	uint8_t buf[2048];
	struct sockaddr_ll sll;
	int s = sock_create(AF_PACKET, SOCK_RAW, 0x0300), u, n;
	int out = 0, in = 0;
	struct sockaddr_in to;

	KT(s >= 0 && pk_bind(s, 1, 0x0003) == 0, "bind lo");
	u = sock_create(AF_INET, SOCK_DGRAM, 0);
	KT(u >= 0, "udp");
	mm_memset(&to, 0, sizeof(to));
	to.sin_family = AF_INET;
	to.sin_port = net_htons(9);
	to.sin_addr.s_addr = net_htonl(0x7F000001);
	KT(sock_sendto(u, "hello", 5, 0, &to, sizeof(to)) == 5, "udp send");
	while ((n = pk_recv(s, buf, sizeof(buf), &sll)) > 0) {
		KT(sll.sll_ifindex == 1 && sll.sll_hatype == ARPHRD_LOOPBACK &&
			   buf[12] == 0x08 && buf[13] == 0x00 && (buf[14] >> 4) == 4,
		   "lo frame");
		if (n < 34 || buf[23] != 17)
			continue; // not our UDP datagram (an ICMP answer)
		if (sll.sll_pkttype == PACKET_OUTGOING)
			out++;
		if (sll.sll_pkttype == PACKET_HOST)
			in++;
	}
	KT(out == 1 && in == 1, "both ways: out %d in %d", out, in);
	sock_close(u);
	sock_close(s);
	return 0;
}

/* Interop: instance i sends an EAPOL frame to the other with a packet
 * socket; the other's EAPOL socket receives it. */
static int pk_eapol_sock = -1;

int kt_pk_eapol_open(void)
{
	pk_eapol_sock = sock_create(AF_PACKET, SOCK_DGRAM, 0);
	KT(pk_eapol_sock >= 0, "socket");
	KT(pk_bind(pk_eapol_sock, eth0()->ifindex, ETH_P_PAE) == 0, "bind");
	return 0;
}

int kt_pk_eapol_send(const unsigned char *to_mac)
{
	struct sockaddr_ll to;
	uint8_t eapol[99];

	mm_memset(&to, 0, sizeof(to));
	to.sll_family = AF_PACKET;
	to.sll_ifindex = eth0()->ifindex;
	to.sll_protocol = 0x8E88;
	to.sll_halen = 6;
	mm_memcpy(to.sll_addr, to_mac, 6);
	for (int i = 0; i < (int)sizeof(eapol); i++)
		eapol[i] = (uint8_t)(i * 3);
	eapol[0] = 2; // EAPOL version
	eapol[1] = 3; // key
	KT(pk_sendto(pk_eapol_sock, eapol, sizeof(eapol), &to) == sizeof(eapol),
	   "send");
	return 0;
}

int kt_pk_eapol_check(const unsigned char *from_mac)
{
	uint8_t buf[256];
	struct sockaddr_ll sll;
	int n = pk_recv(pk_eapol_sock, buf, sizeof(buf), &sll);

	KT(n == 99 && buf[0] == 2 && buf[1] == 3 && buf[98] == (uint8_t)(98 * 3),
	   "frame %d", n);
	KT(!kt_memcmp(sll.sll_addr, from_mac, 6) && sll.sll_pkttype == PACKET_HOST,
	   "from");
	sock_close(pk_eapol_sock);
	return 0;
}

/* ===========================================================================
 * Classic BPF
 * ======================================================================== */

static uint32_t run(const struct sock_filter *f, uint32_t n,
		    const struct bpf_pkt *p)
{
	static uint8_t mem[sizeof(struct bpf_classic_prog) +
			   BPF_MAXINSNS * sizeof(struct sock_filter)];
	struct bpf_classic_prog *prog = (struct bpf_classic_prog *)mem;

	prog->len = n;
	mm_memcpy(prog->insns, f, n * sizeof(*f));
	return bpf_classic_run(prog, p);
}

int kt_bpf(void)
{
	uint8_t pkt[64];
	struct bpf_pkt p;

	for (int i = 0; i < 64; i++)
		pkt[i] = (uint8_t)i;
	mm_memset(&p, 0, sizeof(p));
	p.data = pkt;
	p.len = 64;
	p.mac = pkt;
	p.mac_len = 64;
	p.net = pkt + 14;
	p.net_len = 50;
	p.protocol = 0x0800;
	p.pkttype = 3;
	p.ifindex = 7;
	p.hatype = 1;
	{
		// loads and arithmetic
		static const struct sock_filter f[] = {
			{ BPF_LD | BPF_W | BPF_ABS, 0, 0, 0 }, // 0x00010203
			{ BPF_ALU | BPF_ADD | BPF_K, 0, 0, 1 },
			{ BPF_MISC | BPF_TAX, 0, 0, 0 },
			{ BPF_LD | BPF_H | BPF_ABS, 0, 0, 2 }, // 0x0203
			{ BPF_ALU | BPF_ADD | BPF_X, 0, 0, 0 },
			{ BPF_RET | BPF_A, 0, 0, 0 },
		};

		KT(bpf_classic_check(f, 6) == 0, "check");
		KT(run(f, 6, &p) == 0x00010204u + 0x0203u, "loads %x",
		   run(f, 6, &p));
	}
	{
		// out of the packet: 0; IND and MSH
		static const struct sock_filter oob[] = {
			{ BPF_LD | BPF_W | BPF_ABS, 0, 0, 62 },
			{ BPF_RET | BPF_K, 0, 0, 1 },
		};
		static const struct sock_filter msh[] = {
			{ BPF_LDX | BPF_B | BPF_MSH, 0, 0, 5 }, // 4 * (5 & 15)
			{ BPF_LD | BPF_B | BPF_IND, 0, 0, 2 }, // P[22]
			{ BPF_RET | BPF_A, 0, 0, 0 },
		};

		KT(run(oob, 2, &p) == 0, "oob");
		KT(bpf_classic_check(msh, 3) == 0 && run(msh, 3, &p) == 22, "msh %u",
		   run(msh, 3, &p));
	}
	{
		// ancillary data and the network/link offsets
		static const struct sock_filter anc[] = {
			{ BPF_LD | BPF_B | BPF_ABS, 0, 0, (uint32_t)(SKF_AD_OFF + SKF_AD_PKTTYPE) },
			{ BPF_ST, 0, 0, 0 },
			{ BPF_LD | BPF_W | BPF_ABS, 0, 0, (uint32_t)(SKF_AD_OFF + SKF_AD_IFINDEX) },
			{ BPF_ST, 0, 0, 1 },
			{ BPF_LD | BPF_H | BPF_ABS, 0, 0, (uint32_t)(SKF_AD_OFF + SKF_AD_PROTOCOL) },
			{ BPF_LDX | BPF_MEM, 0, 0, 0 },
			{ BPF_ALU | BPF_ADD | BPF_X, 0, 0, 0 },
			{ BPF_LDX | BPF_MEM, 0, 0, 1 },
			{ BPF_ALU | BPF_ADD | BPF_X, 0, 0, 0 },
			{ BPF_RET | BPF_A, 0, 0, 0 },
		};
		static const struct sock_filter net[] = {
			{ BPF_LD | BPF_B | BPF_ABS, 0, 0, (uint32_t)SKF_NET_OFF + 1 },
			{ BPF_RET | BPF_A, 0, 0, 0 },
		};

		KT(bpf_classic_check(anc, 10) == 0, "anc check");
		KT(run(anc, 10, &p) == 0x0800 + 3 + 7, "anc %x", run(anc, 10, &p));
		KT(run(net, 2, &p) == 15, "net off");
	}
	{
		// division by X = 0 at run time, by K = 0 at check time
		static const struct sock_filter divx[] = {
			{ BPF_LDX | BPF_IMM, 0, 0, 0 },
			{ BPF_LD | BPF_IMM, 0, 0, 10 },
			{ BPF_ALU | BPF_DIV | BPF_X, 0, 0, 0 },
			{ BPF_RET | BPF_K, 0, 0, 5 },
		};
		static const struct sock_filter divk[] = {
			{ BPF_ALU | BPF_DIV | BPF_K, 0, 0, 0 },
			{ BPF_RET | BPF_K, 0, 0, 5 },
		};
		static const struct sock_filter shift[] = {
			{ BPF_ALU | BPF_LSH | BPF_K, 0, 0, 32 },
			{ BPF_RET | BPF_K, 0, 0, 5 },
		};
		static const struct sock_filter uninit[] = {
			{ BPF_LD | BPF_MEM, 0, 0, 3 },
			{ BPF_RET | BPF_K, 0, 0, 5 },
		};
		static const struct sock_filter partly[] = {
			// M[0] written on one path only
			{ BPF_LD | BPF_IMM, 0, 0, 1 },
			{ BPF_JMP | BPF_JEQ | BPF_K, 0, 1, 1 },
			{ BPF_ST, 0, 0, 0 },
			{ BPF_LDX | BPF_MEM, 0, 0, 0 },
			{ BPF_RET | BPF_K, 0, 0, 5 },
		};
		static const struct sock_filter memidx[] = {
			{ BPF_ST, 0, 0, 16 },
			{ BPF_RET | BPF_K, 0, 0, 5 },
		};
		static const struct sock_filter jt_out[] = {
			{ BPF_JMP | BPF_JEQ | BPF_K, 1, 0, 0 },
			{ BPF_RET | BPF_K, 0, 0, 5 },
		};

		KT(bpf_classic_check(divx, 4) == 0 && run(divx, 4, &p) == 0,
		   "div by X=0");
		KT(bpf_classic_check(divk, 2) == -EINVAL, "div by 0");
		KT(bpf_classic_check(shift, 2) == -EINVAL, "shift 32");
		KT(bpf_classic_check(uninit, 2) == -EINVAL, "uninit mem");
		KT(bpf_classic_check(partly, 5) == -EINVAL, "mem on one path");
		KT(bpf_classic_check(memidx, 2) == -EINVAL, "mem index");
		KT(bpf_classic_check(jt_out, 2) == -EINVAL, "jump out");
		KT(bpf_classic_check(divx, 0) == -EINVAL, "length 0");
		KT(bpf_classic_check(divx, BPF_MAXINSNS + 1) == -EINVAL,
		   "length 4097");
	}
	return 0;
}

/* Random programs: checked; the valid ones run on random packets of
 * exactly their size (ASan sees any read past them). */
int kt_bpf_fuzz(unsigned iters)
{
	static const uint16_t codes[] = {
		BPF_LD | BPF_W | BPF_ABS, BPF_LD | BPF_H | BPF_ABS,
		BPF_LD | BPF_B | BPF_ABS, BPF_LD | BPF_W | BPF_IND,
		BPF_LD | BPF_H | BPF_IND, BPF_LD | BPF_B | BPF_IND,
		BPF_LD | BPF_W | BPF_LEN, BPF_LDX | BPF_B | BPF_MSH,
		BPF_LD | BPF_IMM, BPF_LDX | BPF_IMM, BPF_LD | BPF_MEM,
		BPF_LDX | BPF_MEM, BPF_ST, BPF_STX, BPF_ALU | BPF_ADD | BPF_X,
		BPF_ALU | BPF_DIV | BPF_X, BPF_ALU | BPF_MOD | BPF_X,
		BPF_ALU | BPF_LSH | BPF_X, BPF_ALU | BPF_RSH | BPF_K,
		BPF_ALU | BPF_NEG, BPF_MISC | BPF_TAX, BPF_MISC | BPF_TXA,
		BPF_JMP | BPF_JA, BPF_JMP | BPF_JEQ | BPF_K,
		BPF_JMP | BPF_JGT | BPF_X, BPF_JMP | BPF_JSET | BPF_K,
		BPF_RET | BPF_K, BPF_RET | BPF_A,
	};
	static struct sock_filter f[64];
	unsigned valid = 0;

	for (unsigned it = 0; it < iters; it++) {
		uint32_t n = 1 + random_u32() % 64;
		uint32_t plen = random_u32() % 100;
		uint8_t *pkt = (uint8_t *)kalloc(plen ? plen : 1);
		struct bpf_pkt p;

		KT(pkt, "alloc");
		random_get_bytes(pkt, plen, 0);
		for (uint32_t i = 0; i < n; i++) {
			f[i].code = (random_u32() & 15) ?
					    codes[random_u32() %
						  (sizeof(codes) / sizeof(codes[0]))] :
					    (uint16_t)random_u32();
			f[i].jt = (uint8_t)(random_u32() % 8);
			f[i].jf = (uint8_t)(random_u32() % 8);
			switch (random_u32() % 4) {
			case 0:
				f[i].k = random_u32() % 128;
				break;
			case 1:
				f[i].k = random_u32() % 16;
				break;
			case 2:
				f[i].k = (uint32_t)(SKF_AD_OFF +
						    (int)(random_u32() % 72));
				break;
			default:
				f[i].k = random_u32();
				break;
			}
		}
		if (random_u32() & 1)
			f[n - 1].code = BPF_RET | BPF_A;
		if (bpf_classic_check(f, n) == 0) {
			valid++;
			mm_memset(&p, 0, sizeof(p));
			p.data = pkt;
			p.len = plen;
			p.mac = pkt;
			p.mac_len = plen;
			p.net = plen >= 14 ? pkt + 14 : NULL;
			p.net_len = plen >= 14 ? plen - 14 : 0;
			(void)run(f, n, &p);
		}
		kfree(pkt);
	}
	KT(valid > iters / 100, "only %u valid programs", valid);
	return 0;
}
