/* LikeOS wireless compat layer -- strings, memory, formatting and number
 * parsing (string.h, ctype.h, kstrtox.h, hex.h, sprintf.h,
 * string_choices.h, sysfs_emit).
 *
 * memcpy/memset/memcmp/strlen... map onto the kernel's k* functions;
 * the rest is in wl_core.c.  The printf family understands the
 * conventional %p extensions drivers log with: %pM %pMR %pm (MAC), %pI4
 * %pI6 %pI6c (addresses), %*ph %*phC %*phD %*phN (hex dumps of up to 64
 * bytes), %pU %pUb %pUl (UUIDs), %pe (error names), %pa %pad (physical /
 * DMA addresses passed by address), %pV (nested struct va_format), %pS %ps
 * (code addresses, printed as hex), %pK %px (plain pointers).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_STRING_H
#define WL_STRING_H

#include <wl/types.h>

#define memcpy(d, s, n) kmemcpy((d), (s), (n))
#define memset(p, c, n) kmemset((p), (c), (n))
/* A clear the compiler may not drop (secrets, state that must not
 * survive). */
#define memzero_explicit(p, n)                                           \
	do {                                                             \
		void *__mzp = (p);                                       \
		kmemset(__mzp, 0, (n));                                  \
		__asm__ __volatile__("" : : "r"(__mzp) : "memory");      \
	} while (0)
#define memcmp(a, b, n) kmemcmp((a), (b), (n))
/* Fill n 32-bit words with v. */
static inline void *memset32(u32 *s, u32 v, size_t n)
{
	u32 *p = s;

	while (n--)
		*p++ = v;
	return s;
}
#define strlen(s) kstrlen(s)
#define strcmp(a, b) kstrcmp((a), (b))
#define strncmp(a, b, n) kstrncmp((a), (b), (n))
#define strcpy(d, s) kstrcpy((d), (s))
#define strncpy(d, s, n) kstrncpy((d), (s), (n))
#define memmove wl_memmove
#define strnlen wl_strnlen
#define strchr wl_strchr
#define strnchr wl_strnchr
#define strrchr wl_strrchr
#define strstr wl_strstr
#define strnstr wl_strnstr
#define strcat wl_strcat
#define strncat wl_strncat
#define strlcpy wl_strlcpy
#define strlcat wl_strlcat
#define strsep wl_strsep
#define strspn wl_strspn
#define strcspn wl_strcspn
#define strpbrk wl_strpbrk
#define strcasecmp wl_strcasecmp
#define strncasecmp wl_strncasecmp
#define memchr wl_memchr
#define memchr_inv wl_memchr_inv
#define memscan wl_memscan
#define strim wl_strim
#define strstrip wl_strim
#define skip_spaces wl_skip_spaces
#define strreplace wl_strreplace
#define sprintf wl_sprintf
#define snprintf wl_snprintf
#define vsnprintf wl_vsnprintf
#define scnprintf wl_scnprintf
#define vscnprintf wl_vscnprintf
#define sscanf wl_sscanf

void *wl_memmove(void *dst, const void *src, size_t n);
size_t wl_strnlen(const char *s, size_t max);
char *wl_strchr(const char *s, int c);
char *wl_strnchr(const char *s, size_t n, int c);
/* The first c in s, or the terminating NUL. */
static inline char *strchrnul(const char *s, int c)
{
	while (*s && *s != (char)c)
		s++;
	return (char *)s;
}
char *wl_strrchr(const char *s, int c);
char *wl_strstr(const char *h, const char *n);
char *wl_strnstr(const char *h, const char *n, size_t len);
char *wl_strcat(char *d, const char *s);
char *wl_strncat(char *d, const char *s, size_t n);
size_t wl_strlcpy(char *d, const char *s, size_t size);
size_t wl_strlcat(char *d, const char *s, size_t size);
char *wl_strsep(char **s, const char *ct);
size_t wl_strspn(const char *s, const char *accept);
size_t wl_strcspn(const char *s, const char *reject);
char *wl_strpbrk(const char *cs, const char *ct);
int wl_strcasecmp(const char *a, const char *b);
int wl_strncasecmp(const char *a, const char *b, size_t n);
void *wl_memchr(const void *s, int c, size_t n);
void *wl_memchr_inv(const void *s, int c, size_t n);
void *wl_memscan(void *addr, int c, size_t size);
char *wl_strim(char *s);
char *wl_skip_spaces(const char *s);
char *wl_strreplace(char *s, char old, char new);
/* Copy with truncation: the length copied, or -E2BIG when `src' did not
 * fit (dst is then truncated and still NUL-terminated); size 0: -E2BIG. */
ssize_t sized_strscpy(char *dst, const char *src, size_t size);
ssize_t sized_strscpy_pad(char *dst, const char *src, size_t size);
#define __wl_strscpy2(d, s) sized_strscpy((d), (s), sizeof(d) + __must_be_array(d))
#define __wl_strscpy3(d, s, n) sized_strscpy((d), (s), (n))
#define __wl_strscpy_sel(_1, _2, _3, NAME, ...) NAME
#define strscpy(...)                                                     \
	__wl_strscpy_sel(__VA_ARGS__, __wl_strscpy3, __wl_strscpy2)(__VA_ARGS__)
#define __wl_strscpy_pad2(d, s) sized_strscpy_pad((d), (s), sizeof(d) + __must_be_array(d))
#define __wl_strscpy_pad3(d, s, n) sized_strscpy_pad((d), (s), (n))
#define strscpy_pad(...)                                                 \
	__wl_strscpy_sel(__VA_ARGS__, __wl_strscpy_pad3, __wl_strscpy_pad2)(__VA_ARGS__)
#define strtomem_pad(dest, src, pad)                                     \
	do {                                                             \
		size_t __n = wl_strnlen((src), sizeof(dest));            \
		kmemcpy((dest), (src), __n);                             \
		kmemset((char *)(dest) + __n, (pad), sizeof(dest) - __n); \
	} while (0)
#define strtomem(dest, src)                                              \
	kmemcpy((dest), (src), min(sizeof(dest), wl_strnlen((src), sizeof(dest))))
static inline void memcpy_and_pad(void *dest, size_t dest_len,
				  const void *src, size_t count, int pad)
{
	if (dest_len > count) {
		kmemcpy(dest, src, count);
		kmemset((char *)dest + count, pad, dest_len - count);
	} else {
		kmemcpy(dest, src, dest_len);
	}
}
#define memset_after(obj, v, member)                                     \
	kmemset((u8 *)(obj) + offsetofend(typeof(*(obj)), member), (v),  \
		sizeof(*(obj)) - offsetofend(typeof(*(obj)), member))
#define memset_startat(obj, v, member)                                   \
	kmemset((u8 *)(obj) + offsetof(typeof(*(obj)), member), (v),     \
		sizeof(*(obj)) - offsetof(typeof(*(obj)), member))
#define unsafe_memcpy(dst, src, bytes, justification) kmemcpy(dst, src, bytes)
static inline bool mem_is_zero(const void *s, size_t n)
{
	return wl_memchr_inv(s, 0, n) == NULL;
}
int match_string(const char *const *array, size_t n, const char *string);
int __sysfs_match_string(const char *const *array, size_t n, const char *s);
#define sysfs_match_string(_a, _s) __sysfs_match_string(_a, ARRAY_SIZE(_a), _s)
bool sysfs_streq(const char *s1, const char *s2);
static inline bool streq(const char *a, const char *b)
{
	return kstrcmp(a, b) == 0;
}
static inline bool strstarts(const char *str, const char *prefix)
{
	return kstrncmp(str, prefix, kstrlen(prefix)) == 0;
}
static inline bool str_has_prefix_bool(const char *str, const char *prefix)
{
	return strstarts(str, prefix);
}
static inline size_t str_has_prefix(const char *str, const char *prefix)
{
	size_t len = kstrlen(prefix);

	return kstrncmp(str, prefix, len) == 0 ? len : 0;
}

/* ---- formatting ---- */
typedef __builtin_va_list wl_va_list;
#ifndef va_start
#define va_start(ap, last) __builtin_va_start(ap, last)
#define va_end(ap) __builtin_va_end(ap)
#define va_arg(ap, type) __builtin_va_arg(ap, type)
#define va_copy(d, s) __builtin_va_copy(d, s)
#endif
struct va_format {
	const char *fmt;
	va_list *va;
};
int wl_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);
int wl_snprintf(char *buf, size_t size, const char *fmt, ...) __printf(3, 4);
int wl_sprintf(char *buf, const char *fmt, ...) __printf(2, 3);
int wl_vscnprintf(char *buf, size_t size, const char *fmt, va_list ap);
int wl_scnprintf(char *buf, size_t size, const char *fmt, ...) __printf(3, 4);
int wl_sscanf(const char *buf, const char *fmt, ...);
char *kasprintf(gfp_t gfp, const char *fmt, ...) __printf(2, 3);
char *kvasprintf(gfp_t gfp, const char *fmt, va_list ap);
const char *kvasprintf_const(gfp_t gfp, const char *fmt, va_list ap);
int sysfs_emit(char *buf, const char *fmt, ...) __printf(2, 3);
int sysfs_emit_at(char *buf, int at, const char *fmt, ...) __printf(3, 4);
/* Name of an errno value ("ENOMEM"), NULL when unknown. */
const char *errname(int err);

/* ---- character classes ---- */
static inline int isdigit(int c)
{
	return c >= '0' && c <= '9';
}
static inline int isxdigit(int c)
{
	return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
static inline int islower(int c)
{
	return c >= 'a' && c <= 'z';
}
static inline int isupper(int c)
{
	return c >= 'A' && c <= 'Z';
}
static inline int isalpha(int c)
{
	return islower(c) || isupper(c);
}
static inline int isalnum(int c)
{
	return isalpha(c) || isdigit(c);
}
static inline int isspace(int c)
{
	return c == ' ' || (c >= '\t' && c <= '\r');
}
static inline int isprint(int c)
{
	return c >= 0x20 && c < 0x7f;
}
static inline int isgraph(int c)
{
	return c > 0x20 && c < 0x7f;
}
static inline int ispunct(int c)
{
	return isgraph(c) && !isalnum(c);
}
static inline int iscntrl(int c)
{
	return (c >= 0 && c < 0x20) || c == 0x7f;
}
static inline int isascii(int c)
{
	return (unsigned int)c <= 0x7f;
}
static inline int tolower(int c)
{
	return isupper(c) ? c - 'A' + 'a' : c;
}
static inline int toupper(int c)
{
	return islower(c) ? c - 'a' + 'A' : c;
}
static inline char _tolower(char c)
{
	return (char)(c | 0x20);
}

/* ---- hex ---- */
extern const char hex_asc[];
extern const char hex_asc_upper[];
#define hex_asc_lo(x) hex_asc[((x) & 0x0f)]
#define hex_asc_hi(x) hex_asc[((x) & 0xf0) >> 4]
#define hex_asc_upper_lo(x) hex_asc_upper[((x) & 0x0f)]
#define hex_asc_upper_hi(x) hex_asc_upper[((x) & 0xf0) >> 4]
static inline char *hex_byte_pack(char *buf, u8 byte)
{
	*buf++ = hex_asc_hi(byte);
	*buf++ = hex_asc_lo(byte);
	return buf;
}
static inline char *hex_byte_pack_upper(char *buf, u8 byte)
{
	*buf++ = hex_asc_upper_hi(byte);
	*buf++ = hex_asc_upper_lo(byte);
	return buf;
}
int hex_to_bin(unsigned char ch);
int hex2bin(u8 *dst, const char *src, size_t count);
char *bin2hex(char *dst, const void *src, size_t count);

/* ---- number parsing: 0 or -EINVAL / -ERANGE ---- */
int kstrtoull(const char *s, unsigned int base, unsigned long long *res);
int kstrtoll(const char *s, unsigned int base, long long *res);
int kstrtoul(const char *s, unsigned int base, unsigned long *res);
int kstrtol(const char *s, unsigned int base, long *res);
int kstrtouint(const char *s, unsigned int base, unsigned int *res);
int kstrtoint(const char *s, unsigned int base, int *res);
int kstrtou16(const char *s, unsigned int base, u16 *res);
int kstrtos16(const char *s, unsigned int base, s16 *res);
int kstrtou8(const char *s, unsigned int base, u8 *res);
int kstrtos8(const char *s, unsigned int base, s8 *res);
int kstrtobool(const char *s, bool *res);
#define kstrtou32 kstrtouint
#define kstrtos32 kstrtoint
#define kstrtou64 kstrtoull
#define kstrtos64 kstrtoll
int kstrtouint_from_user(const char __user *s, size_t count,
			 unsigned int base, unsigned int *res);
int kstrtobool_from_user(const char __user *s, size_t count, bool *res);
int kstrtou8_from_user(const char __user *s, size_t count,
		       unsigned int base, u8 *res);
unsigned long simple_strtoul(const char *cp, char **endp, unsigned int base);
long simple_strtol(const char *cp, char **endp, unsigned int base);
unsigned long long simple_strtoull(const char *cp, char **endp,
				   unsigned int base);

/* ---- string choices ---- */
static inline const char *str_on_off(bool v)
{
	return v ? "on" : "off";
}
static inline const char *str_enabled_disabled(bool v)
{
	return v ? "enabled" : "disabled";
}
static inline const char *str_enable_disable(bool v)
{
	return v ? "enable" : "disable";
}
static inline const char *str_yes_no(bool v)
{
	return v ? "yes" : "no";
}
static inline const char *str_true_false(bool v)
{
	return v ? "true" : "false";
}
static inline const char *str_up_down(bool v)
{
	return v ? "up" : "down";
}
static inline const char *str_read_write(bool v)
{
	return v ? "read" : "write";
}
static inline const char *str_success_fail(bool v)
{
	return v ? "success" : "fail";
}
static inline const char *str_plural(size_t num)
{
	return num == 1 ? "" : "s";
}
#define str_disabled_enabled(v) str_enabled_disabled(!(v))
#define str_off_on(v) str_on_off(!(v))
#define str_no_yes(v) str_yes_no(!(v))

#endif /* WL_STRING_H */
