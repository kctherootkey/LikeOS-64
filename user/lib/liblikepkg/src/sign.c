/*
 * sign.c - signatures and the keys that are trusted
 *
 * Ed25519 over a prefix naming the kind of thing signed and the signed
 * bytes.  A key is known by the first 8 bytes of its SHA-256.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <openssl/evp.h>

#include "lp_internal.h"

#define KEY_LEN 32
#define SIG_LEN 64
#define ID_HEX 16

/* Decode n bytes of base64 to exactly want bytes; the one valid spelling
 * only (padding there, unused bits zero). */
int lp_base64(const char *src, size_t n, unsigned char *dst, size_t want)
{
	static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
				     "abcdefghijklmnopqrstuvwxyz0123456789+/";
	size_t pad = (3 - want % 3) % 3, out = 0;
	uint32_t acc = 0;

	if (n != (want + 2) / 3 * 4)
		return -1;
	for (size_t i = 0; i < n; i++) {
		const char *d;
		unsigned v = 0;

		if (i >= n - pad) {
			if (src[i] != '=')
				return -1;
		} else {
			d = src[i] ? strchr(digits, src[i]) : NULL;
			if (!d)
				return -1;
			v = (unsigned)(d - digits);
		}
		acc = acc << 6 | v;
		if (i % 4 != 3)
			continue;
		for (int k = 16; k >= 0; k -= 8) {
			unsigned char b = (unsigned char)(acc >> k);

			if (out < want)
				dst[out++] = b;
			else if (b)
				return -1;
		}
		acc = 0;
	}
	return 0;
}

/* The rest of the line after word, NUL-terminated; *p moves on.  NULL when
 * the line does not begin with it. */
static char *line(char **p, char *end, const char *word)
{
	size_t n = strlen(word);
	char *e = memchr(*p, '\n', (size_t)(end - *p)), *r;

	if (!e || (size_t)(e - *p) < n || memcmp(*p, word, n))
		return NULL;
	r = *p + n;
	*e = '\0';
	*p = e + 1;
	return r;
}

/*
 * Read a key file.  Returns 1 with the key when it is the one with this id,
 * 0 when it is another one, -1 for a file that is no key or whose id is not
 * its key's.
 */
static int read_key(char *text, size_t n, const char *id,
		    unsigned char key[KEY_LEN])
{
	unsigned char sum[LP_SHA_LEN];
	char *p = text, *end = text + n, *name, *kid, *b64;
	char hex[LP_SHA_HEX];

	if (memchr(text, 0, n))
		return -1;
	if (!(name = line(&p, end, "likeos-key 1")) || *name ||
	    !line(&p, end, "name ") || !(kid = line(&p, end, "id ")) ||
	    !(b64 = line(&p, end, "key ")) || p != end ||
	    lp_base64(b64, strlen(b64), key, KEY_LEN) ||
	    lp_sha_mem(key, KEY_LEN, sum))
		return -1;
	lp_hex(hex, sum, ID_HEX / 2);
	if (strcmp(hex, kid))
		return -1;
	return strcmp(kid, id) == 0;
}

/* Find a trusted key; LP_ESIGNATURE when there is none with this id. */
static int find_key(lp_ctx *lp, const char *what, const char *id,
		    unsigned char key[KEY_LEN])
{
	const char *where = lp->keys_dir ? lp->keys_dir : LP_KEYS_DIR;
	struct dirent *d;
	int fd, found = 0;
	DIR *dp;

	if (lp->keys_dir) {
		fd = open(where, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	} else {
		int p = lpf_dir(lp->rootfd, where, NULL);

		fd = p < 0 ? -1 : openat(p, ".", O_RDONLY | O_DIRECTORY |
						 O_CLOEXEC);
		if (p >= 0)
			close(p);
	}
	if (fd < 0)
		return lp_fail(lp, LP_ESIGNATURE,
			       "%s cannot be checked: there are no trusted "
			       "keys in %s", what, where);
	dp = fdopendir(fd);
	if (!dp) {
		close(fd);
		return lp_nomem(lp);
	}
	while (!found && (d = readdir(dp))) {
		size_t nl = strlen(d->d_name);
		char text[4097];
		struct stat st;
		size_t n = 0;
		ssize_t r;
		int kfd;

		if (nl < 5 || strcmp(d->d_name + nl - 4, ".pub"))
			continue;
		kfd = openat(dirfd(dp), d->d_name,
			     O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
		if (kfd < 0)
			continue;
		/* Who can write a key can install anything. */
		if (fstat(kfd, &st) || !S_ISREG(st.st_mode) ||
		    (lp->live && (st.st_uid != 0 || (st.st_mode & 022)))) {
			close(kfd);
			lp_warn(lp, "%s/%s is ignored: it must be a file that "
				"only root may change", where, d->d_name);
			continue;
		}
		while (n < sizeof(text) - 1 &&
		       (r = read(kfd, text + n, sizeof(text) - 1 - n)) > 0)
			n += (size_t)r;
		close(kfd);
		text[n] = '\0';
		found = read_key(text, n, id, key);
		if (found < 0) {
			lp_warn(lp, "%s/%s is not a valid key", where,
				d->d_name);
			found = 0;
		}
	}
	closedir(dp);
	if (!found)
		return lp_fail(lp, LP_ESIGNATURE,
			       "%s is signed with a key that is not trusted "
			       "here (%s)", what, id);
	return LP_OK;
}

int lp_verify_signature(lp_ctx *lp, const char *what, const char *sig,
			size_t siglen, const char *prefix, const void *data,
			size_t n)
{
	unsigned char key[KEY_LEN], raw[SIG_LEN];
	char *copy, *p, *end, *head, *id, *b64;
	size_t pl = strlen(prefix);
	EVP_PKEY *pk = NULL;
	EVP_MD_CTX *c = NULL;
	unsigned char *msg;
	int r, ok = 0;

	copy = malloc(siglen + 1);
	if (!copy)
		return lp_nomem(lp);
	memcpy(copy, sig, siglen);
	copy[siglen] = '\0';
	p = copy;
	end = copy + siglen;
	if (memchr(copy, 0, siglen) ||
	    !(head = line(&p, end, "likeos-signature 1")) || *head ||
	    !(id = line(&p, end, "key ")) || strlen(id) != ID_HEX ||
	    id[strspn(id, "0123456789abcdef")] ||
	    !(b64 = line(&p, end, "sig ")) || p != end ||
	    lp_base64(b64, strlen(b64), raw, SIG_LEN)) {
		free(copy);
		return lp_fail(lp, LP_ESIGNATURE, "%s has no valid signature",
			       what);
	}
	r = find_key(lp, what, id, key);
	free(copy);
	if (r)
		return r;
	/* Ed25519 needs the message in one piece. */
	msg = malloc(pl + n);
	if (!msg)
		return lp_nomem(lp);
	memcpy(msg, prefix, pl);
	if (n)
		memcpy(msg + pl, data, n);
	pk = EVP_PKEY_new_raw_public_key(EVP_PKEY_ED25519, NULL, key, KEY_LEN);
	c = EVP_MD_CTX_new();
	if (pk && c && EVP_DigestVerifyInit(c, NULL, NULL, NULL, pk) == 1)
		ok = EVP_DigestVerify(c, raw, SIG_LEN, msg, pl + n) == 1;
	EVP_MD_CTX_free(c);
	EVP_PKEY_free(pk);
	free(msg);
	if (!ok)
		return lp_fail(lp, LP_ESIGNATURE,
			       "%s was changed after it was signed", what);
	return LP_OK;
}
