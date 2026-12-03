/* LikeOS wireless compat layer -- formatting and logging, strings, number
 * parsing, rate limits, module parameters, UUIDs, sorting, CORDIC,
 * notifier chains and the other small library routines of wl/string.h,
 * wl/printk.h, wl/module.h and wl/misc.h.
 *
 * Portions Copyright (C) 2011 Broadcom Corporation (the CORDIC angle
 * table and iteration)
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>

#ifndef ETH_ALEN
#define ETH_ALEN 6
#endif

struct module __this_module = { .name = "wifi" };
int acpi_disabled;
#ifndef LIKEOS_VERSION
#define LIKEOS_VERSION "0"
#endif
struct new_utsname wl_utsname = { .sysname = "LikeOS",
				  .release = LIKEOS_VERSION,
				  .version = "LikeOS",
				  .machine = "x86_64" };
#ifndef WL_HOST_NO_NET
const u8 eth_reserved_addr_base[ETH_ALEN] = { 0x01, 0x80, 0xc2, 0, 0, 0 };
#endif
const char hex_asc[] = "0123456789abcdef";
const char hex_asc_upper[] = "0123456789ABCDEF";

/* ==========================================================================
 * Strings
 * ========================================================================== */

void *wl_memmove(void *dst, const void *src, size_t n)
{
	u8 *d = dst;
	const u8 *s = src;

	if (d == s || !n)
		return dst;
	if (d < s || d >= s + n)
		return kmemcpy(dst, src, n);
	while (n--)
		d[n] = s[n];
	return dst;
}

size_t wl_strnlen(const char *s, size_t max)
{
	size_t n = 0;

	while (n < max && s[n])
		n++;
	return n;
}

char *wl_strchr(const char *s, int c)
{
	for (;; s++) {
		if (*s == (char)c)
			return (char *)s;
		if (!*s)
			return NULL;
	}
}

char *wl_strnchr(const char *s, size_t n, int c)
{
	for (; n-- && *s; s++)
		if (*s == (char)c)
			return (char *)s;
	return NULL;
}

char *wl_strrchr(const char *s, int c)
{
	const char *last = NULL;

	for (;; s++) {
		if (*s == (char)c)
			last = s;
		if (!*s)
			return (char *)last;
	}
}

char *wl_strnstr(const char *h, const char *n, size_t len)
{
	size_t l2 = kstrlen(n);

	if (!l2)
		return (char *)h;
	while (len >= l2) {
		len--;
		if (!kmemcmp(h, n, l2))
			return (char *)h;
		if (!*h)
			return NULL;
		h++;
	}
	return NULL;
}

char *wl_strstr(const char *h, const char *n)
{
	return wl_strnstr(h, n, kstrlen(h));
}

char *wl_strcat(char *d, const char *s)
{
	kstrcpy(d + kstrlen(d), s);
	return d;
}

char *wl_strncat(char *d, const char *s, size_t n)
{
	char *p = d + kstrlen(d);

	while (n-- && *s)
		*p++ = *s++;
	*p = 0;
	return d;
}

size_t wl_strlcpy(char *d, const char *s, size_t size)
{
	size_t len = kstrlen(s);

	if (size) {
		size_t n = len >= size ? size - 1 : len;

		kmemcpy(d, s, n);
		d[n] = 0;
	}
	return len;
}

size_t wl_strlcat(char *d, const char *s, size_t size)
{
	size_t dl = wl_strnlen(d, size);

	if (dl == size)
		return dl + kstrlen(s);
	return dl + wl_strlcpy(d + dl, s, size - dl);
}

ssize_t sized_strscpy(char *dst, const char *src, size_t size)
{
	size_t i;

	if (!size)
		return -E2BIG;
	for (i = 0; i < size; i++) {
		dst[i] = src[i];
		if (!src[i])
			return (ssize_t)i;
	}
	dst[size - 1] = 0;
	return -E2BIG;
}

ssize_t sized_strscpy_pad(char *dst, const char *src, size_t size)
{
	ssize_t n = sized_strscpy(dst, src, size);

	if (n >= 0 && (size_t)n + 1 < size)
		kmemset(dst + n + 1, 0, size - (size_t)n - 1);
	return n;
}

size_t wl_strspn(const char *s, const char *accept)
{
	size_t n = 0;

	while (s[n] && wl_strchr(accept, s[n]))
		n++;
	return n;
}

size_t wl_strcspn(const char *s, const char *reject)
{
	size_t n = 0;

	while (s[n] && !wl_strchr(reject, s[n]))
		n++;
	return n;
}

char *wl_strpbrk(const char *cs, const char *ct)
{
	for (; *cs; cs++)
		if (wl_strchr(ct, *cs))
			return (char *)cs;
	return NULL;
}

char *wl_strsep(char **s, const char *ct)
{
	char *sbegin = *s, *end;

	if (!sbegin)
		return NULL;
	end = wl_strpbrk(sbegin, ct);
	if (end)
		*end++ = 0;
	*s = end;
	return sbegin;
}

int wl_strncasecmp(const char *a, const char *b, size_t n)
{
	while (n--) {
		int c1 = tolower((unsigned char)*a++);
		int c2 = tolower((unsigned char)*b++);

		if (c1 != c2)
			return c1 - c2;
		if (!c1)
			return 0;
	}
	return 0;
}

int wl_strcasecmp(const char *a, const char *b)
{
	return wl_strncasecmp(a, b, SIZE_MAX);
}

void *wl_memchr(const void *s, int c, size_t n)
{
	const u8 *p = s;

	for (; n--; p++)
		if (*p == (u8)c)
			return (void *)p;
	return NULL;
}

void *wl_memchr_inv(const void *s, int c, size_t n)
{
	const u8 *p = s;

	for (; n--; p++)
		if (*p != (u8)c)
			return (void *)p;
	return NULL;
}

void *wl_memscan(void *addr, int c, size_t size)
{
	u8 *p = addr;

	while (size && *p != (u8)c) {
		p++;
		size--;
	}
	return p;
}

char *wl_skip_spaces(const char *s)
{
	while (isspace((unsigned char)*s))
		s++;
	return (char *)s;
}

char *wl_strim(char *s)
{
	size_t size = kstrlen(s);
	char *end;

	if (!size)
		return s;
	end = s + size - 1;
	while (end >= s && isspace((unsigned char)*end))
		end--;
	end[1] = 0;
	return wl_skip_spaces(s);
}

char *wl_strreplace(char *s, char old, char new)
{
	for (; *s; s++)
		if (*s == old)
			*s = new;
	return s;
}

bool sysfs_streq(const char *s1, const char *s2)
{
	while (*s1 && *s1 == *s2) {
		s1++;
		s2++;
	}
	if (*s1 == *s2)
		return 1;
	if (!*s1 && *s2 == '\n' && !s2[1])
		return 1;
	if (*s1 == '\n' && !s1[1] && !*s2)
		return 1;
	return 0;
}

int match_string(const char *const *array, size_t n, const char *string)
{
	for (size_t i = 0; i < n; i++) {
		if (!array[i])
			break;
		if (!kstrcmp(array[i], string))
			return (int)i;
	}
	return -EINVAL;
}

int __sysfs_match_string(const char *const *array, size_t n, const char *s)
{
	for (size_t i = 0; i < n; i++) {
		if (!array[i])
			continue;
		if (sysfs_streq(array[i], s))
			return (int)i;
	}
	return -EINVAL;
}

/* ---- hex ---- */
int hex_to_bin(unsigned char ch)
{
	if (ch >= '0' && ch <= '9')
		return ch - '0';
	ch = (unsigned char)tolower(ch);
	if (ch >= 'a' && ch <= 'f')
		return ch - 'a' + 10;
	return -1;
}

int hex2bin(u8 *dst, const char *src, size_t count)
{
	while (count--) {
		int hi = hex_to_bin((unsigned char)*src++);
		int lo;

		if (hi < 0)
			return -EINVAL;
		lo = hex_to_bin((unsigned char)*src++);
		if (lo < 0)
			return -EINVAL;
		*dst++ = (u8)((hi << 4) | lo);
	}
	return 0;
}

char *bin2hex(char *dst, const void *src, size_t count)
{
	const u8 *s = src;

	while (count--)
		dst = hex_byte_pack(dst, *s++);
	return dst;
}

bool wl_mac_pton(const char *s, u8 *mac)
{
	size_t maxlen = 3 * ETH_ALEN - 1;

	if (wl_strnlen(s, maxlen) < maxlen)
		return 0;
	/* The whole string first: `mac' is left untouched unless it is a
	 * valid address (callers keep their default on failure). */
	for (int i = 0; i < ETH_ALEN; i++) {
		if (!isxdigit((unsigned char)s[i * 3]) ||
		    !isxdigit((unsigned char)s[i * 3 + 1]))
			return 0;
		if (i < ETH_ALEN - 1 && s[i * 3 + 2] != ':')
			return 0;
	}
	for (int i = 0; i < ETH_ALEN; i++)
		mac[i] = (u8)((hex_to_bin((unsigned char)s[i * 3]) << 4) |
			      hex_to_bin((unsigned char)s[i * 3 + 1]));
	return 1;
}

/* ==========================================================================
 * Number parsing
 * ========================================================================== */

/* Parse an unsigned number (base 0: 0x / 0 prefixes) up to a NUL or a
 * single trailing newline.  0, -EINVAL, -ERANGE. */
static int wl_parse_ull(const char *s, unsigned int base,
			unsigned long long *res, const char **endp,
			int allow_trailing)
{
	unsigned long long v = 0;
	int any = 0;

	if (base == 0) {
		if (s[0] == '0' && tolower((unsigned char)s[1]) == 'x' &&
		    isxdigit((unsigned char)s[2])) {
			base = 16;
			s += 2;
		} else if (s[0] == '0') {
			base = 8;
		} else {
			base = 10;
		}
	} else if (base == 16 && s[0] == '0' &&
		   tolower((unsigned char)s[1]) == 'x') {
		s += 2;
	}
	for (;; s++) {
		int d = hex_to_bin((unsigned char)*s);

		if (d < 0 || (unsigned int)d >= base)
			break;
		if (v > (ULLONG_MAX - (unsigned int)d) / base)
			return -ERANGE;
		v = v * base + (unsigned int)d;
		any = 1;
	}
	if (!any)
		return -EINVAL;
	if (endp)
		*endp = s;
	if (!allow_trailing) {
		if (*s == '\n')
			s++;
		if (*s)
			return -EINVAL;
	}
	*res = v;
	return 0;
}

int kstrtoull(const char *s, unsigned int base, unsigned long long *res)
{
	if (s[0] == '+')
		s++;
	return wl_parse_ull(s, base, res, NULL, 0);
}

int kstrtoll(const char *s, unsigned int base, long long *res)
{
	unsigned long long v;
	int rc;

	if (s[0] == '-') {
		rc = wl_parse_ull(s + 1, base, &v, NULL, 0);
		if (rc)
			return rc;
		if (v > (unsigned long long)LLONG_MAX + 1)
			return -ERANGE;
		*res = (long long)(0 - v);
		return 0;
	}
	rc = kstrtoull(s, base, &v);
	if (rc)
		return rc;
	if (v > (unsigned long long)LLONG_MAX)
		return -ERANGE;
	*res = (long long)v;
	return 0;
}

#define WL_KSTRTO_U(name, type, maxv)                                    \
	int name(const char *s, unsigned int base, type *res)            \
	{                                                                \
		unsigned long long v;                                    \
		int rc = kstrtoull(s, base, &v);                         \
		if (rc)                                                  \
			return rc;                                       \
		if (v > (maxv))                                          \
			return -ERANGE;                                  \
		*res = (type)v;                                          \
		return 0;                                                \
	}
#define WL_KSTRTO_S(name, type, minv, maxv)                              \
	int name(const char *s, unsigned int base, type *res)            \
	{                                                                \
		long long v;                                             \
		int rc = kstrtoll(s, base, &v);                          \
		if (rc)                                                  \
			return rc;                                       \
		if (v < (minv) || v > (maxv))                            \
			return -ERANGE;                                  \
		*res = (type)v;                                          \
		return 0;                                                \
	}
WL_KSTRTO_U(kstrtoul, unsigned long, ULONG_MAX)
WL_KSTRTO_U(kstrtouint, unsigned int, UINT_MAX)
WL_KSTRTO_U(kstrtou16, u16, U16_MAX)
WL_KSTRTO_U(kstrtou8, u8, U8_MAX)
WL_KSTRTO_S(kstrtol, long, LONG_MIN, LONG_MAX)
WL_KSTRTO_S(kstrtoint, int, INT_MIN, INT_MAX)
WL_KSTRTO_S(kstrtos16, s16, S16_MIN, S16_MAX)
WL_KSTRTO_S(kstrtos8, s8, S8_MIN, S8_MAX)

int kstrtobool(const char *s, bool *res)
{
	if (!s)
		return -EINVAL;
	switch (s[0]) {
	case 'y':
	case 'Y':
	case 't':
	case 'T':
	case '1':
		*res = 1;
		return 0;
	case 'n':
	case 'N':
	case 'f':
	case 'F':
	case '0':
		*res = 0;
		return 0;
	case 'o':
	case 'O':
		if (s[1] == 'n' || s[1] == 'N') {
			*res = 1;
			return 0;
		}
		if (s[1] == 'f' || s[1] == 'F') {
			*res = 0;
			return 0;
		}
		break;
	default:
		break;
	}
	return -EINVAL;
}

int kstrtouint_from_user(const char __user *s, size_t count,
			 unsigned int base, unsigned int *res)
{
	(void)s;
	(void)count;
	(void)base;
	(void)res;
	return -EFAULT; /* no user buffers reach this layer */
}

int kstrtou8_from_user(const char __user *s, size_t count,
		       unsigned int base, u8 *res)
{
	(void)s;
	(void)count;
	(void)base;
	(void)res;
	return -EFAULT; /* no user buffers reach this layer */
}

int kstrtobool_from_user(const char __user *s, size_t count, bool *res)
{
	(void)s;
	(void)count;
	(void)res;
	return -EFAULT;
}

unsigned long long simple_strtoull(const char *cp, char **endp,
				   unsigned int base)
{
	unsigned long long v = 0;
	const char *end = cp;

	if (wl_parse_ull(cp, base, &v, &end, 1))
		v = 0;
	if (endp)
		*endp = (char *)end;
	return v;
}

unsigned long simple_strtoul(const char *cp, char **endp, unsigned int base)
{
	return (unsigned long)simple_strtoull(cp, endp, base);
}

long simple_strtol(const char *cp, char **endp, unsigned int base)
{
	if (*cp == '-')
		return -(long)simple_strtoull(cp + 1, endp, base);
	return (long)simple_strtoull(cp, endp, base);
}

/* ==========================================================================
 * Formatting
 * ========================================================================== */

struct wl_out {
	char *buf;
	size_t size;
	size_t pos; /* total length produced (may exceed size) */
};

static void out_c(struct wl_out *o, char c)
{
	if (o->pos + 1 < o->size)
		o->buf[o->pos] = c;
	o->pos++;
}

static void out_s(struct wl_out *o, const char *s, size_t n)
{
	while (n--)
		out_c(o, *s++);
}

#define F_LEFT 0x01
#define F_PLUS 0x02
#define F_SPACE 0x04
#define F_ALT 0x08
#define F_ZERO 0x10
#define F_UPPER 0x20
#define F_SIGNED 0x40

static void out_pad(struct wl_out *o, char c, int n)
{
	while (n-- > 0)
		out_c(o, c);
}

static void out_str(struct wl_out *o, const char *s, int width, int prec,
		    int flags)
{
	size_t len;

	if (!s)
		s = "(null)";
	len = prec >= 0 ? wl_strnlen(s, (size_t)prec) : kstrlen(s);
	if (!(flags & F_LEFT))
		out_pad(o, ' ', width - (int)len);
	out_s(o, s, len);
	if (flags & F_LEFT)
		out_pad(o, ' ', width - (int)len);
}

static void out_num(struct wl_out *o, unsigned long long v, int neg,
		    unsigned int base, int width, int prec, int flags)
{
	char tmp[24];
	const char *digits = (flags & F_UPPER) ? hex_asc_upper : hex_asc;
	int n = 0, len, zeros;
	char sign = 0;
	const char *prefix = "";
	int plen = 0;

	if (neg)
		sign = '-';
	else if (flags & F_SIGNED && flags & F_PLUS)
		sign = '+';
	else if (flags & F_SIGNED && flags & F_SPACE)
		sign = ' ';
	if (flags & F_ALT) {
		if (base == 16 && v) {
			prefix = (flags & F_UPPER) ? "0X" : "0x";
			plen = 2;
		} else if (base == 8 && v) {
			prefix = "0";
			plen = 1;
		}
	}
	if (v == 0 && prec == 0)
		n = 0;
	else
		do {
			tmp[n++] = digits[v % base];
			v /= base;
		} while (v);
	zeros = prec > n ? prec - n : 0;
	len = n + zeros + plen + (sign ? 1 : 0);
	if ((flags & F_ZERO) && !(flags & F_LEFT) && prec < 0 && width > len) {
		zeros += width - len;
		len = width;
	}
	if (!(flags & F_LEFT))
		out_pad(o, ' ', width - len);
	if (sign)
		out_c(o, sign);
	out_s(o, prefix, (size_t)plen);
	out_pad(o, '0', zeros);
	while (n)
		out_c(o, tmp[--n]);
	if (flags & F_LEFT)
		out_pad(o, ' ', width - len);
}

static void out_hexbytes(struct wl_out *o, const u8 *p, int len, char sep)
{
	if (len > 64)
		len = 64;
	for (int i = 0; i < len; i++) {
		if (i && sep)
			out_c(o, sep);
		out_c(o, hex_asc_hi(p[i]));
		out_c(o, hex_asc_lo(p[i]));
	}
}

static void out_ip6(struct wl_out *o, const u8 *a, int compress)
{
	int best = -1, bestlen = 0, cur = -1, curlen = 0;
	u16 w[8];

	for (int i = 0; i < 8; i++)
		w[i] = (u16)(a[2 * i] << 8 | a[2 * i + 1]);
	if (compress) {
		for (int i = 0; i < 8; i++) {
			if (!w[i]) {
				if (cur < 0)
					cur = i, curlen = 0;
				curlen++;
				if (curlen > bestlen)
					best = cur, bestlen = curlen;
			} else {
				cur = -1;
			}
		}
		if (bestlen < 2)
			best = -1;
	}
	for (int i = 0; i < 8; i++) {
		if (i == best) {
			out_s(o, "::", 2);
			i += bestlen - 1;
			continue;
		}
		if (i && i != best + bestlen)
			out_c(o, ':');
		if (compress)
			out_num(o, w[i], 0, 16, 0, -1, 0);
		else
			out_num(o, w[i], 0, 16, 4, -1, F_ZERO);
	}
}

static void out_uuid(struct wl_out *o, const u8 *u, int le, int upper)
{
	static const u8 be_order[16] = { 0, 1, 2, 3, 4, 5, 6, 7,
					 8, 9, 10, 11, 12, 13, 14, 15 };
	static const u8 le_order[16] = { 3, 2, 1, 0, 5, 4, 7, 6,
					 8, 9, 10, 11, 12, 13, 14, 15 };
	const u8 *ord = le ? le_order : be_order;
	const char *dig = upper ? hex_asc_upper : hex_asc;

	for (int i = 0; i < 16; i++) {
		if (i == 4 || i == 6 || i == 8 || i == 10)
			out_c(o, '-');
		out_c(o, dig[u[ord[i]] >> 4]);
		out_c(o, dig[u[ord[i]] & 0xf]);
	}
}

static const struct {
	int err;
	const char *name;
} wl_errnames[] = {
	{ EPERM, "EPERM" },	   { ENOENT, "ENOENT" },
	{ EINTR, "EINTR" },	   { EIO, "EIO" },
	{ ENXIO, "ENXIO" },	   { E2BIG, "E2BIG" },
	{ EAGAIN, "EAGAIN" },	   { ENOMEM, "ENOMEM" },
	{ EACCES, "EACCES" },	   { EFAULT, "EFAULT" },
	{ EBUSY, "EBUSY" },	   { EEXIST, "EEXIST" },
	{ ENODEV, "ENODEV" },	   { EINVAL, "EINVAL" },
	{ EFBIG, "EFBIG" },	   { ENOSPC, "ENOSPC" },
	{ ERANGE, "ERANGE" },	   { ENOSYS, "ENOSYS" },
	{ ENODATA, "ENODATA" },	   { ETIME, "ETIME" },
	{ EPROTO, "EPROTO" },	   { EBADMSG, "EBADMSG" },
	{ EOVERFLOW, "EOVERFLOW" }, { EMSGSIZE, "EMSGSIZE" },
	{ EOPNOTSUPP, "EOPNOTSUPP" }, { ENOBUFS, "ENOBUFS" },
	{ ENOTCONN, "ENOTCONN" },  { ETIMEDOUT, "ETIMEDOUT" },
	{ ECONNREFUSED, "ECONNREFUSED" }, { EHOSTUNREACH, "EHOSTUNREACH" },
	{ EALREADY, "EALREADY" },  { EINPROGRESS, "EINPROGRESS" },
	{ ECANCELED, "ECANCELED" }, { ENOKEY, "ENOKEY" },
	{ ERFKILL, "ERFKILL" },	   { ENOTSUPP, "ENOTSUPP" },
	{ EPROBE_DEFER, "EPROBE_DEFER" }, { ENOLINK, "ENOLINK" },
	{ ENETDOWN, "ENETDOWN" },  { EREMOTEIO, "EREMOTEIO" },
	{ ENOTTY, "ENOTTY" },	   { ERESTARTSYS, "ERESTARTSYS" },
};

const char *errname(int err)
{
	int e = err < 0 ? -err : err;

	for (size_t i = 0; i < ARRAY_SIZE(wl_errnames); i++)
		if (wl_errnames[i].err == e)
			return wl_errnames[i].name;
	return NULL;
}

static int wl_vsnprintf_depth(char *buf, size_t size, const char *fmt,
			      va_list ap, int depth);

/* %p and its extensions.  Returns the number of format characters after
 * the 'p' that were consumed. */
static int out_pointer(struct wl_out *o, const char *ext, const void *ptr,
		       int width, int prec, int flags, int depth)
{
	const u8 *p = ptr;

	switch (ext[0]) {
	case 'M':
	case 'm': {
		char sep = ext[0] == 'M' ? ':' : 0;
		int rev = ext[1] == 'R', n = 1;

		if (ext[1] == 'R' || ext[1] == 'F') {
			if (ext[1] == 'F')
				sep = '-';
			n = 2;
		}
		if (!p) {
			out_str(o, "(null)", width, -1, flags);
			return n;
		}
		for (int i = 0; i < 6; i++) {
			u8 b = rev ? p[5 - i] : p[i];

			if (i && sep)
				out_c(o, sep);
			out_c(o, hex_asc_hi(b));
			out_c(o, hex_asc_lo(b));
		}
		return n;
	}
	case 'I':
	case 'i':
		if (ext[1] == '4') {
			if (!p) {
				out_str(o, "(null)", width, -1, flags);
				return 2;
			}
			for (int i = 0; i < 4; i++) {
				if (i)
					out_c(o, '.');
				out_num(o, p[i], 0, 10, 0, -1, 0);
			}
			return 2;
		}
		if (ext[1] == '6') {
			int c = ext[2] == 'c';

			if (!p) {
				out_str(o, "(null)", width, -1, flags);
				return 2 + c;
			}
			if (ext[0] == 'i' && !c)
				out_hexbytes(o, p, 16, 0);
			else
				out_ip6(o, p, c);
			return 2 + c;
		}
		break;
	case 'h': {
		char sep = ' ';
		int n = 1, len = width > 0 ? width : 1;

		if (ext[1] == 'C')
			sep = ':', n = 2;
		else if (ext[1] == 'D')
			sep = '-', n = 2;
		else if (ext[1] == 'N')
			sep = 0, n = 2;
		if (!p) {
			out_str(o, "(null)", 0, -1, 0);
			return n;
		}
		out_hexbytes(o, p, len, sep);
		return n;
	}
	case 'U': {
		int le = ext[1] == 'l' || ext[1] == 'L';
		int up = ext[1] == 'B' || ext[1] == 'L';

		if (!p) {
			out_str(o, "(null)", width, -1, flags);
			return 1 + (ext[1] && wl_strchr("bBlL", ext[1]) ? 1 : 0);
		}
		out_uuid(o, p, le, up);
		return 1 + (ext[1] && wl_strchr("bBlL", ext[1]) ? 1 : 0);
	}
	case 'e': {
		long err = (long)ptr;
		const char *name = errname((int)err);

		if (name) {
			if (err < 0)
				out_c(o, '-');
			out_str(o, name, 0, -1, 0);
		} else {
			out_num(o, (unsigned long long)(err < 0 ? -err : err),
				err < 0, 10, 0, -1, F_SIGNED);
		}
		return 1;
	}
	case 'a': {
		int n = (ext[1] == 'd' || ext[1] == 'p') ? 2 : 1;
		u64 v = p ? *(const u64 *)p : 0;

		out_num(o, v, 0, 16, 18, -1, F_ALT | F_ZERO);
		return n;
	}
	case 'V':
		if (p && depth < 4) {
			const struct va_format *vf = ptr;
			va_list ap;
			char sub[256];
			int n;

			va_copy(ap, *vf->va);
			n = wl_vsnprintf_depth(sub, sizeof(sub), vf->fmt, ap,
					       depth + 1);
			va_end(ap);
			if (n >= (int)sizeof(sub))
				n = sizeof(sub) - 1;
			out_s(o, sub, (size_t)(n < 0 ? 0 : n));
		}
		return 1;
	case 'S':
	case 's':
	case 'B':
	case 'F':
	case 'f':
	case 'K':
	case 'x': {
		int n = 1;

		if ((ext[0] == 'S' || ext[0] == 's') && ext[1] == 'b')
			n = 2;
		out_num(o, (unsigned long long)(uintptr_t)ptr, 0, 16, 0, -1,
			F_ALT);
		return n;
	}
	default:
		break;
	}
	(void)prec;
	if (!ptr) {
		out_str(o, "(null)", width, -1, flags);
		return 0;
	}
	out_num(o, (unsigned long long)(uintptr_t)ptr, 0, 16, width, -1,
		flags | F_ALT);
	return 0;
}

static int wl_vsnprintf_depth(char *buf, size_t size, const char *fmt,
			      va_list ap, int depth)
{
	struct wl_out o = { .buf = buf, .size = size, .pos = 0 };

	while (*fmt) {
		int flags = 0, width = -1, prec = -1, lmod = 0;
		char c;

		if (*fmt != '%') {
			out_c(&o, *fmt++);
			continue;
		}
		fmt++;
		for (;; fmt++) {
			if (*fmt == '-')
				flags |= F_LEFT;
			else if (*fmt == '+')
				flags |= F_PLUS;
			else if (*fmt == ' ')
				flags |= F_SPACE;
			else if (*fmt == '#')
				flags |= F_ALT;
			else if (*fmt == '0')
				flags |= F_ZERO;
			else
				break;
		}
		if (*fmt == '*') {
			width = va_arg(ap, int);
			if (width < 0) {
				flags |= F_LEFT;
				width = -width;
			}
			fmt++;
		} else {
			while (isdigit((unsigned char)*fmt)) {
				width = (width < 0 ? 0 : width) * 10 + (*fmt - '0');
				fmt++;
			}
		}
		if (*fmt == '.') {
			fmt++;
			prec = 0;
			if (*fmt == '*') {
				prec = va_arg(ap, int);
				if (prec < 0)
					prec = -1;
				fmt++;
			} else {
				while (isdigit((unsigned char)*fmt))
					prec = prec * 10 + (*fmt++ - '0');
			}
		}
		/* length: 1 h, 2 hh, 3 l, 4 ll, 5 z/t, 6 j */
		if (*fmt == 'h') {
			lmod = 1;
			if (*++fmt == 'h') {
				lmod = 2;
				fmt++;
			}
		} else if (*fmt == 'l') {
			lmod = 3;
			if (*++fmt == 'l') {
				lmod = 4;
				fmt++;
			}
		} else if (*fmt == 'z' || *fmt == 't' || *fmt == 'Z') {
			lmod = 5;
			fmt++;
		} else if (*fmt == 'j' || *fmt == 'L' || *fmt == 'q') {
			lmod = 4;
			fmt++;
		}
		c = *fmt;
		if (!c)
			break;
		fmt++;
		switch (c) {
		case '%':
			out_c(&o, '%');
			break;
		case 'c':
			if (!(flags & F_LEFT))
				out_pad(&o, ' ', width - 1);
			out_c(&o, (char)va_arg(ap, int));
			if (flags & F_LEFT)
				out_pad(&o, ' ', width - 1);
			break;
		case 's':
			out_str(&o, va_arg(ap, const char *), width, prec, flags);
			break;
		case 'p':
			fmt += out_pointer(&o, fmt, va_arg(ap, const void *), width,
					   prec, flags, depth);
			break;
		case 'd':
		case 'i': {
			long long v;

			if (lmod >= 3)
				v = lmod == 3 ? va_arg(ap, long) : va_arg(ap, long long);
			else
				v = va_arg(ap, int);
			if (lmod == 1)
				v = (short)v;
			else if (lmod == 2)
				v = (signed char)v;
			out_num(&o, v < 0 ? 0ULL - (unsigned long long)v :
					    (unsigned long long)v,
				v < 0, 10, width, prec, flags | F_SIGNED);
			break;
		}
		case 'u':
		case 'x':
		case 'X':
		case 'o':
		case 'b': {
			unsigned long long v;
			unsigned int base = c == 'o' ? 8 : (c == 'u' ? 10 : 16);

			if (c == 'b')
				base = 2;
			if (lmod >= 3)
				v = lmod == 3 ? va_arg(ap, unsigned long) :
						va_arg(ap, unsigned long long);
			else
				v = va_arg(ap, unsigned int);
			if (lmod == 1)
				v = (unsigned short)v;
			else if (lmod == 2)
				v = (unsigned char)v;
			out_num(&o, v, 0, base, width, prec,
				flags | (c == 'X' ? F_UPPER : 0));
			break;
		}
		case 'n':
			(void)va_arg(ap, int *); /* not supported, ignored */
			break;
		default:
			out_c(&o, '%');
			out_c(&o, c);
			break;
		}
	}
	if (size)
		buf[o.pos < size ? o.pos : size - 1] = 0;
	return o.pos > INT_MAX ? INT_MAX : (int)o.pos;
}

int wl_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
	return wl_vsnprintf_depth(buf, size, fmt, ap, 0);
}

int wl_snprintf(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = wl_vsnprintf(buf, size, fmt, ap);
	va_end(ap);
	return n;
}

int wl_sprintf(char *buf, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = wl_vsnprintf(buf, INT_MAX, fmt, ap);
	va_end(ap);
	return n;
}

int wl_vscnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
	int n = wl_vsnprintf(buf, size, fmt, ap);

	if (!size)
		return 0;
	return (size_t)n < size ? n : (int)size - 1;
}

int wl_scnprintf(char *buf, size_t size, const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = wl_vscnprintf(buf, size, fmt, ap);
	va_end(ap);
	return n;
}

char *kvasprintf(gfp_t gfp, const char *fmt, va_list ap)
{
	va_list aq;
	char *p;
	int n;

	va_copy(aq, ap);
	n = wl_vsnprintf(NULL, 0, fmt, aq);
	va_end(aq);
	if (n < 0)
		return NULL;
	p = wl_kmalloc((size_t)n + 1, gfp);
	if (!p)
		return NULL;
	wl_vsnprintf(p, (size_t)n + 1, fmt, ap);
	return p;
}

const char *kvasprintf_const(gfp_t gfp, const char *fmt, va_list ap)
{
	return kvasprintf(gfp, fmt, ap);
}

char *kasprintf(gfp_t gfp, const char *fmt, ...)
{
	va_list ap;
	char *p;

	va_start(ap, fmt);
	p = kvasprintf(gfp, fmt, ap);
	va_end(ap);
	return p;
}

int sysfs_emit(char *buf, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (!buf)
		return 0;
	va_start(ap, fmt);
	n = wl_vscnprintf(buf, PAGE_SIZE, fmt, ap);
	va_end(ap);
	return n;
}

int sysfs_emit_at(char *buf, int at, const char *fmt, ...)
{
	va_list ap;
	int n;

	if (!buf || at < 0 || at >= (int)PAGE_SIZE)
		return 0;
	va_start(ap, fmt);
	n = wl_vscnprintf(buf + at, PAGE_SIZE - (size_t)at, fmt, ap);
	va_end(ap);
	return n;
}

/* A minimal sscanf: %d %i %u %x %hhx %hx %ld %lu %lx %llx %s %c %n and
 * literal matching; whitespace in the format matches any amount. */
int wl_sscanf(const char *buf, const char *fmt, ...)
{
	va_list ap;
	int count = 0;
	const char *s = buf;

	va_start(ap, fmt);
	while (*fmt) {
		if (isspace((unsigned char)*fmt)) {
			s = wl_skip_spaces(s);
			fmt++;
			continue;
		}
		if (*fmt != '%') {
			if (*s != *fmt)
				break;
			s++;
			fmt++;
			continue;
		}
		fmt++;
		int width = 0, lmod = 0;

		while (isdigit((unsigned char)*fmt))
			width = width * 10 + (*fmt++ - '0');
		if (*fmt == 'h') {
			lmod = 1;
			if (*++fmt == 'h') {
				lmod = 2;
				fmt++;
			}
		} else if (*fmt == 'l') {
			lmod = 3;
			if (*++fmt == 'l') {
				lmod = 4;
				fmt++;
			}
		}
		char c = *fmt++;

		if (c == 'n') {
			*va_arg(ap, int *) = (int)(s - buf);
			continue;
		}
		if (c == 'c') {
			if (!*s)
				break;
			*va_arg(ap, char *) = *s++;
			count++;
			continue;
		}
		s = wl_skip_spaces(s);
		if (c == 's') {
			char *d = va_arg(ap, char *);
			int n = 0;

			if (!*s)
				break;
			while (*s && !isspace((unsigned char)*s) &&
			       (!width || n < width))
				d[n++] = *s++;
			d[n] = 0;
			count++;
			continue;
		}
		if (c == 'd' || c == 'i' || c == 'u' || c == 'x' || c == 'X') {
			unsigned int base = (c == 'x' || c == 'X') ? 16 :
					    (c == 'i' ? 0 : 10);
			int neg = 0;
			unsigned long long v;
			const char *end;
			char tmp[32];
			int n = 0;

			if ((c == 'd' || c == 'i') && (*s == '-' || *s == '+')) {
				neg = *s == '-';
				s++;
			}
			while (s[n] && (!width || n < width) && n < 31) {
				tmp[n] = s[n];
				n++;
			}
			tmp[n] = 0;
			if (wl_parse_ull(tmp, base, &v, &end, 1))
				break;
			s += end - tmp;
			if (neg)
				v = 0 - v;
			switch (lmod) {
			case 2:
				*va_arg(ap, u8 *) = (u8)v;
				break;
			case 1:
				*va_arg(ap, u16 *) = (u16)v;
				break;
			case 3:
				*va_arg(ap, unsigned long *) = (unsigned long)v;
				break;
			case 4:
				*va_arg(ap, unsigned long long *) = v;
				break;
			default:
				*va_arg(ap, unsigned int *) = (unsigned int)v;
				break;
			}
			count++;
			continue;
		}
		break;
	}
	va_end(ap);
	return count;
}

/* ==========================================================================
 * Logging
 * ========================================================================== */

#define WL_MSG_MAX 512

static void wl_emit(const char *level, const char *prefix1,
		    const char *prefix2, const char *msg)
{
	int lvl = level && level[0] == KERN_SOH_ASCII ? level[1] : '4';

#ifndef WL_DEBUG
	if (lvl == '7')
		return;
#endif
	(void)lvl;
	/* A device's message is a record of its own (as the conventional
	 * dev_printk): one without a trailing newline gets one, so the
	 * next message starts on its own line. */
	if (prefix2) {
		size_t n = strlen(msg);
		const char *nl = n && msg[n - 1] == '\n' ? "" : "\n";

		if (prefix1)
			kprintf("%s %s: %s%s", prefix1, prefix2, msg, nl);
		else
			kprintf("%s: %s%s", prefix2, msg, nl);
	} else {
		kprintf("%s", msg);
	}
}

int vprintk(const char *fmt, va_list args)
{
	char msg[WL_MSG_MAX];
	char level[3] = { KERN_SOH_ASCII, '4', 0 };
	int n;

	while (fmt[0] == KERN_SOH_ASCII && fmt[1]) {
		if (fmt[1] != 'c')
			level[1] = fmt[1];
		fmt += 2;
	}
	n = wl_vsnprintf(msg, sizeof(msg), fmt, args);
	wl_emit(level, NULL, NULL, msg);
	return n;
}

int printk(const char *fmt, ...)
{
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vprintk(fmt, ap);
	va_end(ap);
	return n;
}

void wl_dev_printk(const char *level, const struct device *dev,
		   const char *fmt, ...)
{
	char msg[WL_MSG_MAX];
	va_list ap;

	va_start(ap, fmt);
	wl_vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
	if (!dev) {
		wl_emit(level, NULL, "(NULL device *)", msg);
		return;
	}
	wl_emit(level, dev->driver ? dev_driver_string(dev) : NULL,
		dev_name(dev), msg);
}

void wl_netdev_printk(const char *level, const struct net_device *dev,
		      const char *fmt, ...)
{
	char msg[WL_MSG_MAX];
	va_list ap;

	va_start(ap, fmt);
	wl_vsnprintf(msg, sizeof(msg), fmt, ap);
	va_end(ap);
#ifdef WL_HOST_NO_NET
	wl_emit(level, NULL, dev ? "(net_device)" : "(unnamed net_device)", msg);
#else
	wl_emit(level, NULL, dev ? dev->name : "(unnamed net_device)", msg);
#endif
}

void wl_dump_stack(void)
{
	kprintf("wifi: dump_stack from %p\n", __builtin_return_address(0));
}

/* Implemented by the kernel's stack guard (callers' chain). */
extern void bug_report_atomic_sleep(const char *file, int line,
				    const char *func);

void wl_report_atomic_sleep(const char *file, int line, const char *func)
{
	static volatile int reports;

	if (__atomic_fetch_add(&reports, 1, __ATOMIC_RELAXED) >= 16)
		return;
	kprintf("wifi: BUG: sleeping function called from atomic context "
		"(preempt gate %d, irqs %s)\n",
		percpu_preempt_count(), irqs_disabled() ? "off" : "on");
	bug_report_atomic_sleep(file, line, func);
}

int ___ratelimit(struct ratelimit_state *rs, const char *func)
{
	unsigned long flags, now;
	int ret;

	if (!rs->interval)
		return 1;
	/* Never wait for the lock: a contended state suppresses. */
	if (!spin_trylock_irqsave(&rs->lock, flags))
		return 0;
	now = jiffies;
	if (!rs->begin)
		rs->begin = now;
	if (time_is_before_jiffies(rs->begin + (unsigned long)rs->interval)) {
		if (rs->missed)
			kprintf("%s: %d callbacks suppressed\n", func,
				rs->missed);
		rs->begin = now;
		rs->printed = 0;
		rs->missed = 0;
	}
	if (rs->burst && rs->burst > rs->printed) {
		rs->printed++;
		ret = 1;
	} else {
		rs->missed++;
		ret = 0;
	}
	spin_unlock_irqrestore(&rs->lock, flags);
	return ret;
}

int net_ratelimit(void)
{
	static DEFINE_RATELIMIT_STATE(net_rs, 5 * HZ, 10);

	return __ratelimit(&net_rs);
}

int hex_dump_to_buffer(const void *buf, size_t len, int rowsize,
		       int groupsize, char *linebuf, size_t linebuflen,
		       bool ascii)
{
	const u8 *ptr = buf;
	struct wl_out o = { .buf = linebuf, .size = linebuflen, .pos = 0 };
	size_t i, ngroups;

	if (rowsize != 16 && rowsize != 32)
		rowsize = 16;
	if (len > (size_t)rowsize)
		len = (size_t)rowsize;
	if (groupsize != 1 && groupsize != 2 && groupsize != 4 &&
	    groupsize != 8)
		groupsize = 1;
	if (len % (size_t)groupsize)
		groupsize = 1;
	ngroups = len / (size_t)groupsize;
	for (i = 0; i < ngroups; i++) {
		const u8 *g = ptr + i * (size_t)groupsize;

		if (i)
			out_c(&o, ' ');
		/* little-endian value of the group, most significant first */
		for (int b = groupsize - 1; b >= 0; b--) {
			out_c(&o, hex_asc_hi(g[b]));
			out_c(&o, hex_asc_lo(g[b]));
		}
	}
	if (ascii) {
		int pad = (rowsize / groupsize) * (groupsize * 2 + 1) -
			  (int)o.pos + 1;

		out_pad(&o, ' ', pad > 1 ? pad : 1);
		for (i = 0; i < len; i++)
			out_c(&o, isprint(ptr[i]) ? (char)ptr[i] : '.');
	}
	if (linebuflen)
		linebuf[o.pos < linebuflen ? o.pos : linebuflen - 1] = 0;
	return (int)o.pos;
}

void print_hex_dump(const char *level, const char *prefix_str,
		    int prefix_type, int rowsize, int groupsize,
		    const void *buf, size_t len, bool ascii)
{
	const u8 *ptr = buf;
	char linebuf[32 * 3 + 2 + 32 + 1];

	if (rowsize != 16 && rowsize != 32)
		rowsize = 16;
	for (size_t i = 0; i < len; i += (size_t)rowsize) {
		size_t linelen = min(len - i, (size_t)rowsize);

		hex_dump_to_buffer(ptr + i, linelen, rowsize, groupsize, linebuf,
				   sizeof(linebuf), ascii);
		switch (prefix_type) {
		case DUMP_PREFIX_ADDRESS:
			printk("%s%s%p: %s\n", level, prefix_str, ptr + i,
			       linebuf);
			break;
		case DUMP_PREFIX_OFFSET:
			printk("%s%s%.8zx: %s\n", level, prefix_str, i, linebuf);
			break;
		default:
			printk("%s%s%s\n", level, prefix_str, linebuf);
			break;
		}
	}
}

/* ==========================================================================
 * UUIDs, sorting, searching, CORDIC, time
 * ========================================================================== */

static int wl_uuid_parse(const char *s, u8 out[16], const u8 order[16])
{
	static const u8 pos[16] = { 0, 2, 4, 6, 9, 11, 14, 16,
				    19, 21, 24, 26, 28, 30, 32, 34 };

	if (wl_strnlen(s, UUID_STRING_LEN) != UUID_STRING_LEN ||
	    s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-')
		return -EINVAL;
	for (int i = 0; i < 16; i++) {
		int hi = hex_to_bin((unsigned char)s[pos[i]]);
		int lo = hex_to_bin((unsigned char)s[pos[i] + 1]);

		if (hi < 0 || lo < 0)
			return -EINVAL;
		out[order[i]] = (u8)((hi << 4) | lo);
	}
	return 0;
}

int guid_parse(const char *uuid, guid_t *u)
{
	static const u8 le[16] = { 3, 2, 1, 0, 5, 4, 7, 6,
				   8, 9, 10, 11, 12, 13, 14, 15 };

	return wl_uuid_parse(uuid, u->b, le);
}

int uuid_parse(const char *uuid, uuid_t *u)
{
	static const u8 be[16] = { 0, 1, 2, 3, 4, 5, 6, 7,
				   8, 9, 10, 11, 12, 13, 14, 15 };

	return wl_uuid_parse(uuid, u->b, be);
}

static void wl_swap_bytes(void *a, void *b, size_t size)
{
	u8 *x = a, *y = b;

	while (size--) {
		u8 t = *x;

		*x++ = *y;
		*y++ = t;
	}
}

/* Heap sort: O(n log n), no recursion, no allocation. */
static void wl_sort_core(void *base, size_t num, size_t size,
			 int (*cmp)(const void *, const void *, const void *),
			 void (*swap_fn)(void *, void *, int),
			 const void *priv)
{
	u8 *b = base;
	size_t i, n = num;

	if (num < 2 || !size)
		return;
#define WL_EL(k) (b + (k) * size)
#define WL_SWAP(x, y)                                                    \
	do {                                                             \
		if (swap_fn)                                             \
			swap_fn(WL_EL(x), WL_EL(y), (int)size);          \
		else                                                     \
			wl_swap_bytes(WL_EL(x), WL_EL(y), size);         \
	} while (0)
	for (i = n / 2; i-- > 0;) {
		size_t r = i;

		for (;;) {
			size_t c = 2 * r + 1;

			if (c >= n)
				break;
			if (c + 1 < n && cmp(WL_EL(c), WL_EL(c + 1), priv) < 0)
				c++;
			if (cmp(WL_EL(r), WL_EL(c), priv) >= 0)
				break;
			WL_SWAP(r, c);
			r = c;
		}
	}
	for (i = n - 1; i > 0; i--) {
		size_t r = 0;

		WL_SWAP(0, i);
		for (;;) {
			size_t c = 2 * r + 1;

			if (c >= i)
				break;
			if (c + 1 < i && cmp(WL_EL(c), WL_EL(c + 1), priv) < 0)
				c++;
			if (cmp(WL_EL(r), WL_EL(c), priv) >= 0)
				break;
			WL_SWAP(r, c);
			r = c;
		}
	}
#undef WL_SWAP
#undef WL_EL
}

struct wl_sort_plain {
	int (*cmp)(const void *, const void *);
};

static int wl_sort_plain_cmp(const void *a, const void *b, const void *priv)
{
	const struct wl_sort_plain *p = priv;

	return p->cmp(a, b);
}

void wl_sort(void *base, size_t num, size_t size,
	     int (*cmp)(const void *, const void *),
	     void (*swap_fn)(void *, void *, int))
{
	struct wl_sort_plain p = { .cmp = cmp };

	wl_sort_core(base, num, size, wl_sort_plain_cmp, swap_fn, &p);
}

void wl_sort_r(void *base, size_t num, size_t size,
	       int (*cmp)(const void *, const void *, const void *),
	       void (*swap_fn)(void *, void *, int), const void *priv)
{
	wl_sort_core(base, num, size, cmp, swap_fn, priv);
}

void *wl_bsearch(const void *key, const void *base, size_t num, size_t size,
		 int (*cmp)(const void *key, const void *elt))
{
	const u8 *b = base;

	while (num) {
		const u8 *pivot = b + (num >> 1) * size;
		int r = cmp(key, pivot);

		if (r == 0)
			return (void *)pivot;
		if (r > 0) {
			b = pivot + size;
			num--;
		}
		num >>= 1;
	}
	return NULL;
}

/* Merge sort of a list (stable), bottom-up with an array of sublists. */
void list_sort(void *priv, struct list_head *head,
	       int (*cmp)(void *priv, const struct list_head *a,
			  const struct list_head *b))
{
	struct list_head *parts[64] = { NULL };
	struct list_head *list, *p;
	int maxlev = 0;

	if (list_empty(head) || list_is_singular(head))
		return;
	head->prev->next = NULL;
	list = head->next;
	while (list) {
		struct list_head *cur = list;
		int lev;

		list = list->next;
		cur->next = NULL;
		for (lev = 0; parts[lev]; lev++) {
			/* merge parts[lev] (earlier) with cur */
			struct list_head dummy, *t = &dummy, *a = parts[lev],
						 *b = cur;

			while (a && b) {
				if (cmp(priv, a, b) <= 0) {
					t->next = a;
					a = a->next;
				} else {
					t->next = b;
					b = b->next;
				}
				t = t->next;
			}
			t->next = a ? a : b;
			cur = dummy.next;
			parts[lev] = NULL;
			if (lev == 62)
				break;
		}
		parts[lev] = cur;
		if (lev > maxlev)
			maxlev = lev;
	}
	list = NULL;
	for (int lev = 0; lev <= maxlev; lev++) {
		struct list_head dummy, *t = &dummy, *a = parts[lev], *b = list;

		if (!a)
			continue;
		while (a && b) {
			if (cmp(priv, a, b) <= 0) {
				t->next = a;
				a = a->next;
			} else {
				t->next = b;
				b = b->next;
			}
			t = t->next;
		}
		t->next = a ? a : b;
		list = dummy.next;
	}
	/* Rebuild the prev links. */
	p = head;
	while (list) {
		p->next = list;
		list->prev = p;
		p = list;
		list = list->next;
	}
	p->next = head;
	head->prev = p;
}

/* CORDIC rotation in 16.16 fixed point (angles in degrees, 16.16). */
static const s32 wl_cordic_arctan[] = {
	2949120, 1740967, 919879, 466945, 234379, 117304, 58666, 29335,
	14668,	 7334,	  3667,	  1833,	  917,	  458,	  229,	 115,
	57,	 29
};

struct cordic_iq cordic_calc_iq(s32 theta)
{
	struct cordic_iq coord = { .i = CORDIC_ANGLE_GEN, .q = 0 };
	s32 angle = 0, signx = 1;

	theta = CORDIC_FIXED(theta);
	while (theta > CORDIC_FIXED(180))
		theta -= CORDIC_FIXED(360);
	while (theta < -CORDIC_FIXED(180))
		theta += CORDIC_FIXED(360);
	if (theta > CORDIC_FIXED(90)) {
		theta -= CORDIC_FIXED(180);
		signx = -1;
	} else if (theta < -CORDIC_FIXED(90)) {
		theta += CORDIC_FIXED(180);
		signx = -1;
	}
	for (int iter = 0; iter < CORDIC_NUM_ITER; iter++) {
		s32 valtmp;

		if (theta > angle) {
			valtmp = coord.i - (coord.q >> iter);
			coord.q = (coord.i >> iter) + coord.q;
			angle += wl_cordic_arctan[iter];
		} else {
			valtmp = coord.i + (coord.q >> iter);
			coord.q = -(coord.i >> iter) + coord.q;
			angle -= wl_cordic_arctan[iter];
		}
		coord.i = valtmp;
	}
	coord.i *= signx;
	coord.q *= signx;
	return coord;
}

void time64_to_tm(time64_t totalsecs, int offset, struct tm *result)
{
	s64 days, rem;
	long y = 1970;
	static const u8 mdays[12] = { 31, 28, 31, 30, 31, 30,
				      31, 31, 30, 31, 30, 31 };

	totalsecs += offset;
	days = totalsecs / 86400;
	rem = totalsecs % 86400;
	if (rem < 0) {
		rem += 86400;
		days--;
	}
	result->tm_hour = (int)(rem / 3600);
	rem %= 3600;
	result->tm_min = (int)(rem / 60);
	result->tm_sec = (int)(rem % 60);
	result->tm_wday = (int)((4 + days) % 7);
	if (result->tm_wday < 0)
		result->tm_wday += 7;
	for (;;) {
		int leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
		int ylen = leap ? 366 : 365;

		if (days < 0) {
			y--;
			leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
			days += leap ? 366 : 365;
			continue;
		}
		if (days < ylen)
			break;
		days -= ylen;
		y++;
	}
	result->tm_year = y - 1900;
	result->tm_yday = (int)days;
	for (int m = 0; m < 12; m++) {
		int leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
		int ml = mdays[m] + (m == 1 && leap);

		if (days < ml) {
			result->tm_mon = m;
			result->tm_mday = (int)days + 1;
			break;
		}
		days -= ml;
	}
}

/* ==========================================================================
 * Notifier chains
 * ========================================================================== */

static void wl_nb_insert(struct notifier_block **head, struct notifier_block *nb)
{
	while (*head && (*head)->priority >= nb->priority)
		head = &(*head)->next;
	nb->next = *head;
	/* Atomic chains are walked without the lock: the entry is
	 * complete before it becomes reachable. */
	__atomic_store_n(head, nb, __ATOMIC_RELEASE);
}

static int wl_nb_remove(struct notifier_block **head, struct notifier_block *nb)
{
	for (; *head; head = &(*head)->next) {
		if (*head == nb) {
			__atomic_store_n(head, nb->next, __ATOMIC_RELEASE);
			return 0;
		}
	}
	return -ENOENT;
}

static int wl_nb_call(struct notifier_block *nb, unsigned long val, void *v)
{
	int ret = NOTIFY_DONE;

	while (nb) {
		struct notifier_block *next = nb->next;

		ret = nb->notifier_call(nb, val, v);
		if (ret & NOTIFY_STOP_MASK)
			break;
		nb = next;
	}
	return ret;
}

#ifndef WL_HOST_NO_NET
/* The drivers' IPv4 address notifiers, on the kernel's chain through one
 * entry of this layer: the kernel calls it under the rtnl lock, which
 * also guards the drivers' chain; registration is serialised by
 * wl_inet_mutex (taken before the rtnl lock). */
static struct notifier_block *wl_inet_chain;
static struct mutex wl_inet_mutex = MUTEX_INITIALIZER("wl_inet");

static void wl_inet_event(struct inetaddr_notifier *knb, unsigned long event,
			  const struct inet_addr_event *e)
{
	struct in_device idev = { .dev = e->dev };
	struct in_ifaddr ifa = {
		.ifa_dev = &idev,
		.ifa_local = cpu_to_be32(e->address),
		.ifa_address = cpu_to_be32(e->address),
		.ifa_mask = cpu_to_be32(e->mask),
	};

	(void)knb;
	(void)wl_nb_call(wl_inet_chain, event, &ifa);
}

static struct inetaddr_notifier wl_inet_knb = { .fn = wl_inet_event };

int wl_register_inetaddr_notifier(struct notifier_block *nb)
{
	mutex_lock(&wl_inet_mutex);
	if (!wl_inet_chain)
		inetaddr_notifier_register(&wl_inet_knb);
	rtnl_lock();
	wl_nb_insert(&wl_inet_chain, nb);
	rtnl_unlock();
	mutex_unlock(&wl_inet_mutex);
	return 0;
}

int wl_unregister_inetaddr_notifier(struct notifier_block *nb)
{
	int rc;
	bool empty;

	mutex_lock(&wl_inet_mutex);
	rtnl_lock();
	rc = wl_nb_remove(&wl_inet_chain, nb);
	empty = !wl_inet_chain;
	rtnl_unlock();
	if (!rc && empty)
		inetaddr_notifier_unregister(&wl_inet_knb);
	mutex_unlock(&wl_inet_mutex);
	return rc;
}
#endif /* !WL_HOST_NO_NET */

int blocking_notifier_chain_register(struct blocking_notifier_head *nh,
				     struct notifier_block *nb)
{
	mutex_lock(&nh->lock);
	wl_nb_insert(&nh->head, nb);
	mutex_unlock(&nh->lock);
	return 0;
}

int blocking_notifier_chain_unregister(struct blocking_notifier_head *nh,
				       struct notifier_block *nb)
{
	int rc;

	mutex_lock(&nh->lock);
	rc = wl_nb_remove(&nh->head, nb);
	mutex_unlock(&nh->lock);
	return rc;
}

int blocking_notifier_call_chain(struct blocking_notifier_head *nh,
				 unsigned long val, void *v)
{
	int rc;

	mutex_lock(&nh->lock);
	rc = wl_nb_call(nh->head, val, v);
	mutex_unlock(&nh->lock);
	return rc;
}

int atomic_notifier_chain_register(struct atomic_notifier_head *nh,
				   struct notifier_block *nb)
{
	unsigned long flags;

	spin_lock_irqsave(&nh->lock, flags);
	wl_nb_insert(&nh->head, nb);
	spin_unlock_irqrestore(&nh->lock, flags);
	return 0;
}

int atomic_notifier_chain_unregister(struct atomic_notifier_head *nh,
				     struct notifier_block *nb)
{
	unsigned long flags;
	int rc;

	spin_lock_irqsave(&nh->lock, flags);
	rc = wl_nb_remove(&nh->head, nb);
	spin_unlock_irqrestore(&nh->lock, flags);
	/* A caller in the chain right now may still be using `nb'. */
	synchronize_rcu();
	return rc;
}

int atomic_notifier_call_chain(struct atomic_notifier_head *nh,
			       unsigned long val, void *v)
{
	int rc;

	rcu_read_lock();
	rc = wl_nb_call(READ_ONCE(nh->head), val, v);
	rcu_read_unlock();
	return rc;
}

/* ==========================================================================
 * Module parameters
 * ========================================================================== */

#ifdef WL_HOST
extern const struct wl_param __start_wl_params[] __attribute__((weak));
extern const struct wl_param __stop_wl_params[] __attribute__((weak));
#define WL_PARAMS_BEGIN __start_wl_params
#define WL_PARAMS_END __stop_wl_params
#else
extern const struct wl_param __wl_params_start[];
extern const struct wl_param __wl_params_end[];
#define WL_PARAMS_BEGIN __wl_params_start
#define WL_PARAMS_END __wl_params_end
#endif

static int wl_param_store(const struct wl_param *p, const char *val)
{
	long long sv;
	unsigned long long uv;
	bool b;
	int rc = 0;

	switch (p->type) {
	case WL_PARAM_BOOL:
		if (!val || !*val)
			b = 1; /* a bare "name" sets a bool */
		else if ((rc = kstrtobool(val, &b)))
			return rc;
		if (p->size == sizeof(bool))
			*(bool *)p->var = b;
		else
			*(int *)p->var = b;
		return 0;
	case WL_PARAM_INT:
	case WL_PARAM_LONG:
	case WL_PARAM_SHORT:
		if (!val || (rc = kstrtoll(val, 0, &sv)))
			return rc ? rc : -EINVAL;
		if (p->size == 8)
			*(s64 *)p->var = sv;
		else if (p->size == 4) {
			if (sv < INT_MIN || sv > INT_MAX)
				return -ERANGE;
			*(s32 *)p->var = (s32)sv;
		} else if (p->size == 2) {
			if (sv < S16_MIN || sv > S16_MAX)
				return -ERANGE;
			*(s16 *)p->var = (s16)sv;
		} else {
			return -EINVAL;
		}
		return 0;
	case WL_PARAM_UINT:
	case WL_PARAM_ULONG:
	case WL_PARAM_USHORT:
	case WL_PARAM_BYTE:
	case WL_PARAM_HEXINT:
		if (!val || (rc = kstrtoull(val, 0, &uv)))
			return rc ? rc : -EINVAL;
		if (p->size == 8)
			*(u64 *)p->var = uv;
		else if (p->size == 4) {
			if (uv > UINT_MAX)
				return -ERANGE;
			*(u32 *)p->var = (u32)uv;
		} else if (p->size == 2) {
			if (uv > U16_MAX)
				return -ERANGE;
			*(u16 *)p->var = (u16)uv;
		} else if (p->size == 1) {
			if (uv > U8_MAX)
				return -ERANGE;
			*(u8 *)p->var = (u8)uv;
		} else {
			return -EINVAL;
		}
		return 0;
	case WL_PARAM_CHARP:
		/* The command line outlives every driver: point into a copy
		 * that is never freed. */
		if (!val)
			return -EINVAL;
		{
			char *copy = kstrdup(val, GFP_KERNEL);

			if (!copy)
				return -ENOMEM;
			*(char **)p->var = copy;
		}
		return 0;
	case WL_PARAM_STRING:
		if (!val || !p->size || kstrlen(val) >= p->size)
			return -ENOSPC; /* left unchanged */
		sized_strscpy(p->var, val, p->size);
		return 0;
	case WL_PARAM_INT_ARRAY:
	case WL_PARAM_UINT_ARRAY: {
		unsigned int n = 0;
		char tmp[24];

		while (val && *val && n < p->size) {
			size_t len = wl_strcspn(val, ",");

			if (len >= sizeof(tmp))
				return -EINVAL;
			kmemcpy(tmp, val, len);
			tmp[len] = 0;
			if (p->type == WL_PARAM_INT_ARRAY) {
				int v;

				if ((rc = kstrtoint(tmp, 0, &v)))
					return rc;
				((int *)p->var)[n++] = v;
			} else {
				unsigned int v;

				if ((rc = kstrtouint(tmp, 0, &v)))
					return rc;
				((unsigned int *)p->var)[n++] = v;
			}
			val += len;
			if (*val == ',')
				val++;
		}
		if (p->count)
			*p->count = n;
		return 0;
	}
	case -1:
		if (p->ops && p->ops->set) {
			struct kernel_param kp = { .name = p->name,
						   .ops = p->ops,
						   .arg = p->var };

			return p->ops->set(val ? val : "", &kp);
		}
		return -EINVAL;
	default:
		return -EINVAL;
	}
}

int wl_param_set(const char *module, const char *name, const char *value)
{
	for (const struct wl_param *p = WL_PARAMS_BEGIN;
	     p && p < WL_PARAMS_END; p++) {
		if (kstrcmp(p->module, module) || kstrcmp(p->name, name))
			continue;
		return wl_param_store(p, value);
	}
	return -ENOENT;
}

void wl_params_apply(const char *cmdline)
{
	const char *s = cmdline;

	while (s && *s) {
		char tok[160], *mod, *name, *eq, *dot;
		size_t len;
		int rc;

		s = wl_skip_spaces(s);
		len = wl_strcspn(s, " \t\n");
		if (!len)
			break;
		if (len < sizeof(tok) && !kstrncmp(s, "wifi.", 5)) {
			kmemcpy(tok, s, len);
			tok[len] = 0;
			mod = tok + 5;
			eq = wl_strchr(mod, '=');
			if (eq)
				*eq++ = 0;
			dot = wl_strchr(mod, '.');
			if (dot) {
				*dot = 0;
				name = dot + 1;
				/* module names use '_' and '-' alike */
				for (char *c = mod; *c; c++)
					if (*c == '-')
						*c = '_';
				rc = wl_param_set(mod, name, eq);
				if (rc == -ENOENT) {
					for (char *c = mod; *c; c++)
						if (*c == '_')
							*c = '-';
					rc = wl_param_set(mod, name, eq);
				}
				if (rc)
					kprintf("wifi: parameter %s.%s: error %d\n",
						mod, name, rc);
				else
					kprintf("wifi: parameter %s.%s=%s\n", mod,
						name, eq ? eq : "");
			}
		}
		s += len;
	}
}

static int wl_param_get_fmt(char *buffer, const char *fmt, long long v)
{
	return wl_scnprintf(buffer, PAGE_SIZE, fmt, v);
}

int param_set_bool(const char *val, const struct kernel_param *kp)
{
	bool b = 1;
	int rc = 0;

	if (val && *val)
		rc = kstrtobool(val, &b);
	if (!rc)
		*(bool *)kp->arg = b;
	return rc;
}

int param_get_bool(char *buffer, const struct kernel_param *kp)
{
	return wl_scnprintf(buffer, PAGE_SIZE, "%c",
			    *(bool *)kp->arg ? 'Y' : 'N');
}

int param_set_int(const char *val, const struct kernel_param *kp)
{
	return kstrtoint(val, 0, (int *)kp->arg);
}

int param_get_int(char *buffer, const struct kernel_param *kp)
{
	return wl_param_get_fmt(buffer, "%lld", *(int *)kp->arg);
}

int param_set_uint(const char *val, const struct kernel_param *kp)
{
	return kstrtouint(val, 0, (unsigned int *)kp->arg);
}

int param_get_uint(char *buffer, const struct kernel_param *kp)
{
	return wl_param_get_fmt(buffer, "%lld", *(unsigned int *)kp->arg);
}

const struct kernel_param_ops param_ops_bool = { .set = param_set_bool,
						  .get = param_get_bool };
const struct kernel_param_ops param_ops_int = { .set = param_set_int,
						 .get = param_get_int };
const struct kernel_param_ops param_ops_uint = { .set = param_set_uint,
						  .get = param_get_uint };

/* ---- memory totals ---- */
void si_meminfo(struct sysinfo *si)
{
#ifdef WL_HOST
	si->totalram = WL_HOST_PHYS_PAGES;
	si->freeram = 0;
#else
	memory_stats_t s;

	mm_get_memory_stats(&s);
	si->totalram = (unsigned long)s.total_pages;
	si->freeram = (unsigned long)s.free_pages;
#endif
	si->mem_unit = PAGE_SIZE;
}
