/*
 * <linux/if_alg.h> -- the kernel crypto socket interface.
 *
 * AF_ALG is not implemented here: socket(2) refuses it with EAFNOSUPPORT.
 * The address layout and the option names are defined for software that
 * uses the interface where it exists and falls back otherwise.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LINUX_IF_ALG_H
#define _LINUX_IF_ALG_H

#include <stdint.h>

struct sockaddr_alg {
	uint16_t salg_family;        /* AF_ALG */
	uint8_t salg_type[14];       /* "hash", "skcipher", "aead" ... */
	uint32_t salg_feat;
	uint32_t salg_mask;
	uint8_t salg_name[64];
};

/* The initialisation vector sent with ALG_SET_IV. */
struct af_alg_iv {
	uint32_t ivlen;
	uint8_t iv[];
};

/* setsockopt() options (level SOL_ALG). */
#define ALG_SET_KEY           1
#define ALG_SET_IV            2
#define ALG_SET_OP            3
#define ALG_SET_AEAD_ASSOCLEN 4
#define ALG_SET_AEAD_AUTHSIZE 5
#define ALG_SET_DRBG_ENTROPY  6
#define ALG_SET_KEY_BY_KEY_SERIAL 7

/* ALG_SET_OP values. */
#define ALG_OP_DECRYPT 0
#define ALG_OP_ENCRYPT 1

#endif /* _LINUX_IF_ALG_H */
