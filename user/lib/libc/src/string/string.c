/*
 * Copyright (C) 2026 The LikeOS Project
 */

#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <stdint.h>

/* String-primitive replacements: previously these were the obvious
 * byte-at-a-time C loops.  EVERY userspace program (OpenSSL's TLS record
 * processing, libcurl's buffer shuffling, libc's stdio buffering,
 * printf/sprintf, fread/fwrite) goes through these — and a streaming
 * 100 MB curl download hits them tens of millions of times.  Compared to
 * a `rep movsb`/`rep stosb` (1-2 cycles per cache line on any modern x86
 * via ERMSB), the byte-loop is ~10x slower AND defeats the CPU's
 * store-buffer / write-combining.  This single change was the single
 * biggest factor in the 300 KB/s ceiling we'd been chasing through the
 * TCP stack and USB write path. */

void *memcpy(void *dest, const void *src, size_t n)
{
	void *ret = dest;
	__asm__ volatile("rep movsb"
			 : "+D"(dest), "+S"(src), "+c"(n)
			 :
			 : "memory");
	return ret;
}

void *memmove(void *dest, const void *src, size_t n)
{
	void *ret = dest;
	if ((uintptr_t)dest < (uintptr_t)src ||
	    (uintptr_t)dest >= (uintptr_t)src + n) {
		/* No overlap, or dest is below src — forward copy is safe. */
		__asm__ volatile("rep movsb"
				 : "+D"(dest), "+S"(src), "+c"(n)
				 :
				 : "memory");
	} else {
		/* Overlapping with dest > src — copy backward. */
		unsigned char *d = (unsigned char *)dest + n - 1;
		const unsigned char *s = (const unsigned char *)src + n - 1;
		__asm__ volatile("std\n\t"
				 "rep movsb\n\t"
				 "cld"
				 : "+D"(d), "+S"(s), "+c"(n)
				 :
				 : "memory");
	}
	return ret;
}

void *memset(void *s, int c, size_t n)
{
	void *ret = s;
	unsigned long val = (unsigned char)c;
	__asm__ volatile("rep stosb" : "+D"(s), "+c"(n) : "a"(val) : "memory");
	return ret;
}

int memcmp(const void *s1, const void *s2, size_t n)
{
	if (n == 0)
		return 0;
	/* `repe cmpsb` stops on the first mismatch or when ecx reaches 0.
     * After it stops, ZF indicates equality; *(rdi-1) and *(rsi-1) are the
     * last bytes compared. */
	const unsigned char *p1 = s1;
	const unsigned char *p2 = s2;
	int result;
	__asm__ volatile("repe cmpsb"
			 : "+D"(p1), "+S"(p2), "+c"(n)
			 :
			 : "memory", "cc");
	if (n == 0 && *(p1 - 1) == *(p2 - 1))
		return 0;
	result = (int)*(p1 - 1) - (int)*(p2 - 1);
	return result;
}

/* bcmp() only promises zero for equal blocks and non-zero otherwise, which
 * memcmp() gives. */
int bcmp(const void *s1, const void *s2, size_t n)
	__attribute__((alias("memcmp")));

void *memchr(const void *s, int c, size_t n)
{
	const unsigned char *p = s;
	unsigned char ch = (unsigned char)c;

	while (n--) {
		if (*p == ch) {
			return (void *)p;
		}
		p++;
	}
	return NULL;
}

/* Copy bytes from src to dest until the first byte equal to (unsigned
 * char)c has been copied or n bytes have been: a pointer just past that
 * byte in dest, or NULL when it was not among the n (POSIX). */
void *memccpy(void *restrict dest, const void *restrict src, int c, size_t n)
{
	unsigned char *d = dest;
	const unsigned char *s = src;
	unsigned char ch = (unsigned char)c;

	while (n--) {
		if ((*d++ = *s++) == ch)
			return d;
	}
	return NULL;
}

size_t strlen(const char *s)
{
	size_t len = 0;
	while (*s++) {
		len++;
	}
	return len;
}

char *strcpy(char *dest, const char *src)
{
	char *d = dest;
	while ((*d++ = *src++))
		;
	return dest;
}

char *strncpy(char *dest, const char *src, size_t n)
{
	size_t i;

	/* EXACTLY n bytes are written -- no more, and no fewer.
	 *
	 * The previous form was `while (n && (*d++ = *src++)) n--;` followed by
	 * a NUL-padding loop.  The character is copied BEFORE n is decremented,
	 * so when the terminator was copied the loop exited without decrementing
	 * -- and the padding loop then wrote one more NUL PAST the end.  With
	 * n = 3 and src = "ab" it wrote four bytes into a three-byte buffer.
	 *
	 * That overflowed by one every time the source was shorter than the
	 * destination, which is the common case, and it corrupted whatever
	 * followed the buffer -- the neighbouring heap allocation, or the next
	 * local on the stack. */
	for (i = 0; i < n && src[i] != '\0'; i++)
		dest[i] = src[i];
	for (; i < n; i++)
		dest[i] = '\0';
	return dest;
}

char *strcat(char *dest, const char *src)
{
	char *d = dest;
	while (*d) {
		d++;
	}
	while ((*d++ = *src++))
		;
	return dest;
}

char *strncat(char *dest, const char *src, size_t n)
{
	char *d = dest;
	size_t i;

	while (*d)
		d++;
	/* At most n characters, then exactly one terminator.
	 *
	 * Same defect as strncpy had: the old loop copied src's own NUL through
	 * the assignment and then wrote a second one after it, putting one byte
	 * beyond what the contract allows. */
	for (i = 0; i < n && src[i] != '\0'; i++)
		d[i] = src[i];
	d[i] = '\0';
	return dest;
}

int strcmp(const char *s1, const char *s2)
{
	while (*s1 && (*s1 == *s2)) {
		s1++;
		s2++;
	}
	return *(unsigned char *)s1 - *(unsigned char *)s2;
}

int strncmp(const char *s1, const char *s2, size_t n)
{
	while (n && *s1 && (*s1 == *s2)) {
		s1++;
		s2++;
		n--;
	}
	if (n == 0) {
		return 0;
	}
	return *(unsigned char *)s1 - *(unsigned char *)s2;
}

char *strchr(const char *s, int c)
{
	while (*s) {
		if (*s == (char)c) {
			return (char *)s;
		}
		s++;
	}
	return (c == '\0') ? (char *)s : NULL;
}

char *strrchr(const char *s, int c)
{
	const char *last = NULL;
	while (*s) {
		if (*s == (char)c) {
			last = s;
		}
		s++;
	}
	if (c == '\0') {
		return (char *)s;
	}
	return (char *)last;
}

char *strstr(const char *haystack, const char *needle)
{
	if (!*needle) {
		return (char *)haystack;
	}

	while (*haystack) {
		const char *h = haystack;
		const char *n = needle;

		while (*h && *n && (*h == *n)) {
			h++;
			n++;
		}

		if (!*n) {
			return (char *)haystack;
		}

		haystack++;
	}
	return NULL;
}

char *strdup(const char *s)
{
	size_t len = strlen(s) + 1;
	char *new = malloc(len);
	if (new) {
		memcpy(new, s, len);
	}
	return new;
}

/* Reentrant strtok: the caller owns the cursor, so two interleaved
 * tokenisations (or two threads) cannot clobber each other.  strtok() below is
 * this function over a single static cursor. */
char *strtok_r(char *str, const char *delim, char **saveptr)
{
	char *saved, *token;

	if (!saveptr || !delim)
		return NULL;
	saved = str ? str : *saveptr;
	if (!saved)
		return NULL;

	/* Skip leading delimiters */
	while (*saved && strchr(delim, *saved))
		saved++;

	if (!*saved) {
		*saveptr = NULL;
		return NULL;
	}

	token = saved;

	/* Find end of token */
	while (*saved && !strchr(delim, *saved))
		saved++;

	if (*saved) {
		*saved++ = '\0';
		*saveptr = saved;
	} else {
		*saveptr = NULL;
	}

	return token;
}

char *strtok(char *str, const char *delim)
{
	static char *saved = NULL;

	if (str) {
		saved = str;
	}

	if (!saved) {
		return NULL;
	}

	// Skip leading delimiters
	while (*saved && strchr(delim, *saved)) {
		saved++;
	}

	if (!*saved) {
		return NULL;
	}

	char *token = saved;

	// Find end of token
	while (*saved && !strchr(delim, *saved)) {
		saved++;
	}

	if (*saved) {
		*saved++ = '\0';
	} else {
		saved = NULL;
	}

	return token;
}

char *strerror(int errnum)
{
	switch (errnum) {
	case 0:
		return "Success";
	case 1:
		return "Operation not permitted";
	case 2:
		return "No such file or directory";
	case 3:
		return "No such process";
	case 4:
		return "Interrupted system call";
	case 5:
		return "Input/output error";
	case 6:
		return "No such device or address";
	case 7:
		return "Argument list too long";
	case 8:
		return "Exec format error";
	case 9:
		return "Bad file descriptor";
	case 10:
		return "No child processes";
	case 11:
		return "Resource temporarily unavailable";
	case 12:
		return "Cannot allocate memory";
	case 13:
		return "Permission denied";
	case 14:
		return "Bad address";
	case 15:
		return "Block device required";
	case 16:
		return "Device or resource busy";
	case 17:
		return "File exists";
	case 18:
		return "Invalid cross-device link";
	case 19:
		return "No such device";
	case 20:
		return "Not a directory";
	case 21:
		return "Is a directory";
	case 22:
		return "Invalid argument";
	case 23:
		return "Too many open files in system";
	case 24:
		return "Too many open files";
	case 25:
		return "Inappropriate ioctl for device";
	case 26:
		return "Text file busy";
	case 27:
		return "File too large";
	case 28:
		return "No space left on device";
	case 29:
		return "Illegal seek";
	case 30:
		return "Read-only file system";
	case 31:
		return "Too many links";
	case 32:
		return "Broken pipe";
	case 33:
		return "Numerical argument out of domain";
	case 34:
		return "Numerical result out of range";
	case 35:
		return "Resource deadlock avoided";
	case 36:
		return "File name too long";
	case 37:
		return "No locks available";
	case 38:
		return "Function not implemented";
	case 39:
		return "Directory not empty";
	case 40:
		return "Too many levels of symbolic links";
	case 42:
		return "No message of desired type";
	case 43:
		return "Identifier removed";
	case 52:
		return "Invalid exchange";
	case 57:
		return "Invalid slot";
	case 60:
		return "Device not a stream";
	case 61:
		return "No data available";
	case 62:
		return "Timer expired";
	case 63:
		return "Out of streams resources";
	case 67:
		return "Link has been severed";
	case 71:
		return "Protocol error";
	case 74:
		return "Not a data message";
	case 75:
		return "Value too large for defined data type";
	case 84:
		return "Illegal byte sequence";
	case 88:
		return "Socket operation on non-socket";
	case 89:
		return "Destination address required";
	case 90:
		return "Message too long";
	case 91:
		return "Protocol wrong type for socket";
	case 92:
		return "Protocol not available";
	case 93:
		return "Protocol not supported";
	case 94:
		return "Socket type not supported";
	case 95:
		return "Operation not supported";
	case 97:
		return "Address family not supported by protocol";
	case 98:
		return "Address already in use";
	case 99:
		return "Cannot assign requested address";
	case 100:
		return "Network is down";
	case 101:
		return "Network is unreachable";
	case 103:
		return "Software caused connection abort";
	case 104:
		return "Connection reset by peer";
	case 105:
		return "No buffer space available";
	case 106:
		return "Transport endpoint is already connected";
	case 107:
		return "Transport endpoint is not connected";
	case 110:
		return "Connection timed out";
	case 111:
		return "Connection refused";
	case 113:
		return "No route to host";
	case 114:
		return "Operation already in progress";
	case 115:
		return "Operation now in progress";
	case 116:
		return "Stale file handle";
	case 117:
		return "Structure needs cleaning";
	case 121:
		return "Remote I/O error";
	case 123:
		return "No medium found";
	case 124:
		return "Wrong medium type";
	case 125:
		return "Operation canceled";
	case 126:
		return "Required key not available";
	case 130:
		return "Owner died";
	case 131:
		return "State not recoverable";
	case 44:
		return "Channel number out of range";
	case 45:
		return "Level 2 not synchronized";
	case 46:
		return "Level 3 halted";
	case 47:
		return "Level 3 reset";
	case 48:
		return "Link number out of range";
	case 49:
		return "Protocol driver not attached";
	case 50:
		return "No CSI structure available";
	case 51:
		return "Level 2 halted";
	case 53:
		return "Invalid request descriptor";
	case 54:
		return "Exchange full";
	case 55:
		return "No anode";
	case 56:
		return "Invalid request code";
	case 59:
		return "Bad font file format";
	case 64:
		return "Machine is not on the network";
	case 65:
		return "Package not installed";
	case 66:
		return "Object is remote";
	case 68:
		return "Advertise error";
	case 69:
		return "Srmount error";
	case 70:
		return "Communication error on send";
	case 72:
		return "Multihop attempted";
	case 73:
		return "RFS specific error";
	case 76:
		return "Name not unique on network";
	case 77:
		return "File descriptor in bad state";
	case 78:
		return "Remote address changed";
	case 79:
		return "Can not access a needed shared library";
	case 80:
		return "Accessing a corrupted shared library";
	case 81:
		return ".lib section in a.out corrupted";
	case 82:
		return "Attempting to link in too many shared libraries";
	case 83:
		return "Cannot exec a shared library directly";
	case 85:
		return "Interrupted system call should be restarted";
	case 86:
		return "Streams pipe error";
	case 87:
		return "Too many users";
	case 96:
		return "Protocol family not supported";
	case 102:
		return "Network dropped connection on reset";
	case 108:
		return "Cannot send after transport endpoint shutdown";
	case 109:
		return "Too many references: cannot splice";
	case 112:
		return "Host is down";
	case 118:
		return "Not a XENIX named type file";
	case 119:
		return "No XENIX semaphores available";
	case 120:
		return "Is a named type file";
	case 122:
		return "Disk quota exceeded";
	case 127:
		return "Key has expired";
	case 128:
		return "Key has been revoked";
	case 129:
		return "Key was rejected by service";
	case 132:
		return "Operation not possible due to RF-kill";
	case 133:
		return "Memory page has hardware error";
	default: {
		static char buf[32];
		char *p = buf;
		int n = errnum;
		*p++ = 'E';
		*p++ = 'r';
		*p++ = 'r';
		*p++ = 'o';
		*p++ = 'r';
		*p++ = ' ';
		if (n < 0) {
			*p++ = '-';
			n = -n;
		}
		if (n >= 100) {
			*p++ = '0' + (n / 100);
			n %= 100;
			*p++ = '0' + (n / 10);
			n %= 10;
		} else if (n >= 10) {
			*p++ = '0' + (n / 10);
			n %= 10;
		}
		*p++ = '0' + n;
		*p = '\0';
		return buf;
	}
	}
}

/* OpenBSD-style bounded copies. Always NUL-terminate when siz > 0
 * and return the length the caller would have produced (i.e. truncation
 * is signalled by a return value >= siz). */
size_t strlcpy(char *dst, const char *src, size_t siz)
{
	const char *s = src;
	size_t n = siz;
	if (n != 0) {
		while (--n != 0) {
			if ((*dst++ = *s++) == '\0')
				break;
		}
	}
	if (n == 0) {
		if (siz != 0)
			*dst = '\0';
		while (*s++)
			;
	}
	return (size_t)(s - src - 1);
}

size_t strlcat(char *dst, const char *src, size_t siz)
{
	char *d = dst;
	const char *s = src;
	size_t n = siz;
	size_t dlen;
	while (n-- != 0 && *d != '\0')
		d++;
	dlen = (size_t)(d - dst);
	n = siz - dlen;
	if (n == 0) {
		size_t slen = 0;
		while (src[slen])
			slen++;
		return dlen + slen;
	}
	while (*s != '\0') {
		if (n != 1) {
			*d++ = *s;
			n--;
		}
		s++;
	}
	*d = '\0';
	return dlen + (size_t)(s - src);
}

char *strsep(char **stringp, const char *delim)
{
	char *s = *stringp;
	char *tok;
	const char *sp;
	int c, sc;
	if (s == 0)
		return 0;
	for (tok = s;;) {
		c = *s++;
		sp = delim;
		do {
			if ((sc = *sp++) == c) {
				if (c == 0)
					s = 0;
				else
					s[-1] = 0;
				*stringp = s;
				return tok;
			}
		} while (sc != 0);
	}
}

/* strsignal: short text description of signal number. */
char *strsignal(int sig)
{
	static char buf[32];
	const char *m;
	switch (sig) {
	case 1:
		m = "Hangup";
		break;
	case 2:
		m = "Interrupt";
		break;
	case 3:
		m = "Quit";
		break;
	case 4:
		m = "Illegal instruction";
		break;
	case 5:
		m = "Trace/breakpoint trap";
		break;
	case 6:
		m = "Aborted";
		break;
	case 7:
		m = "Bus error";
		break;
	case 8:
		m = "Floating point exception";
		break;
	case 9:
		m = "Killed";
		break;
	case 10:
		m = "User defined signal 1";
		break;
	case 11:
		m = "Segmentation fault";
		break;
	case 12:
		m = "User defined signal 2";
		break;
	case 13:
		m = "Broken pipe";
		break;
	case 14:
		m = "Alarm clock";
		break;
	case 15:
		m = "Terminated";
		break;
	case 17:
		m = "Child exited";
		break;
	case 18:
		m = "Continued";
		break;
	case 19:
		m = "Stopped (signal)";
		break;
	case 20:
		m = "Stopped";
		break;
	case 21:
		m = "Stopped (tty input)";
		break;
	case 22:
		m = "Stopped (tty output)";
		break;
	case 23:
		m = "Urgent I/O condition";
		break;
	case 24:
		m = "CPU time limit exceeded";
		break;
	case 25:
		m = "File size limit exceeded";
		break;
	case 26:
		m = "Virtual timer expired";
		break;
	case 27:
		m = "Profiling timer expired";
		break;
	case 28:
		m = "Window changed";
		break;
	case 29:
		m = "I/O possible";
		break;
	case 30:
		m = "Power failure";
		break;
	case 31:
		m = "Bad system call";
		break;
	default: {
		char *p = buf;
		const char *pre = "Unknown signal ";
		while (*pre)
			*p++ = *pre++;
		if (sig < 0) {
			*p++ = '-';
			sig = -sig;
		}
		if (sig >= 100) {
			*p++ = '0' + (sig / 100);
			sig %= 100;
			*p++ = '0' + (sig / 10);
			sig %= 10;
		} else if (sig >= 10) {
			*p++ = '0' + (sig / 10);
			sig %= 10;
		}
		*p++ = '0' + sig;
		*p = '\0';
		return buf;
	}
	}
	return (char *)m;
}

int strerror_r(int errnum, char *buf, size_t buflen)
{
	const char *s = strerror(errnum);
	size_t len = strlen(s);
	if (len >= buflen) {
		if (buflen)
			buf[0] = '\0';
		errno = ERANGE;
		return ERANGE;
	}
	memcpy(buf, s, len + 1);
	return 0;
}

/* The name the XSI form of strerror_r() is linked under where two forms
 * exist; this library has only that one. */
int __xpg_strerror_r(int errnum, char *buf, size_t buflen)
	__attribute__((alias("strerror_r")));

/* memmem: the memory analogue of strstr().  Returns NULL when the needle is
 * not present; an empty needle matches at the start, as on other systems. */
void *memmem(const void *haystack, size_t haystacklen, const void *needle,
	     size_t needlelen)
{
	const unsigned char *h = (const unsigned char *)haystack;
	const unsigned char *n = (const unsigned char *)needle;

	if (needlelen == 0)
		return (void *)haystack;
	if (!haystack || !needle || haystacklen < needlelen)
		return NULL;

	for (size_t i = 0; i + needlelen <= haystacklen; i++) {
		if (h[i] == n[0] && memcmp(h + i, n, needlelen) == 0)
			return (void *)(h + i);
	}
	return NULL;
}

/* strverscmp: like strcmp(), except that runs of digits compare by numeric
 * value, so "libfoo.so.9" sorts before "libfoo.so.10". */
int strverscmp(const char *s1, const char *s2)
{
	const char *p = s1, *q = s2;

	if (!p || !q)
		return p == q ? 0 : (p ? 1 : -1);

	while (*p && *q) {
		if (*p >= '0' && *p <= '9' && *q >= '0' && *q <= '9') {
			unsigned long lp = 0, lq = 0;

			while (*p == '0')
				p++;
			while (*q == '0')
				q++;
			while (*p >= '0' && *p <= '9')
				lp = lp * 10 + (unsigned long)(*p++ - '0');
			while (*q >= '0' && *q <= '9')
				lq = lq * 10 + (unsigned long)(*q++ - '0');
			if (lp != lq)
				return lp < lq ? -1 : 1;
			continue;
		}
		if (*p != *q)
			return (int)((unsigned char)*p) -
			       (int)((unsigned char)*q);
		p++;
		q++;
	}
	return (int)((unsigned char)*p) - (int)((unsigned char)*q);
}

/* ffs/ffsl/ffsll: index of the least significant set bit, counting from 1;
 * 0 when the argument has no bits set. */
int ffs(int i)
{
	unsigned int v = (unsigned int)i;
	int n = 1;

	if (v == 0)
		return 0;
	while ((v & 1u) == 0) {
		v >>= 1;
		n++;
	}
	return n;
}

int ffsl(long i)
{
	unsigned long v = (unsigned long)i;
	int n = 1;

	if (v == 0)
		return 0;
	while ((v & 1ul) == 0) {
		v >>= 1;
		n++;
	}
	return n;
}

int ffsll(long long i)
{
	unsigned long long v = (unsigned long long)i;
	int n = 1;

	if (v == 0)
		return 0;
	while ((v & 1ull) == 0) {
		v >>= 1;
		n++;
	}
	return n;
}

/* strcoll()/strxfrm(): locale-aware string comparison.
 *
 * This system runs in the "C" locale, where collation order IS byte order, so
 * strcoll is strcmp and strxfrm is a bounded copy — which is exactly what the
 * standard requires of a C-locale implementation, not a shortcut.  If real
 * locales ever arrive, these are where the collation table plugs in.
 */
int strcoll(const char *s1, const char *s2)
{
	return strcmp(s1, s2);
}

size_t strxfrm(char *dest, const char *src, size_t n)
{
	size_t len = strlen(src);

	/* Returns the length the transform WOULD need, and only writes when it
	 * fits — callers size their buffer from the return value. */
	if (dest && n > 0) {
		size_t copy = len < n - 1 ? len : n - 1;
		memcpy(dest, src, copy);
		dest[copy] = '\0';
	}
	return len;
}

char *strchrnul(const char *s, int c)
{
	while (*s && *s != (char)c)
		s++;
	return (char *)s;
}

void explicit_bzero(void *s, size_t n)
{
	volatile unsigned char *p = (volatile unsigned char *)s;
	while (n--)
		*p++ = 0;
}
