/*
 * <linux/random.h> -- the getrandom() flags and the random-device ioctl
 * requests.
 *
 * GRND_* are spelled exactly as <sys/random.h> and <unistd.h> spell them,
 * so a file that includes several of them sees one definition.  The RND*
 * requests and struct rand_pool_info are here for programs that name
 * them; LikeOS's /dev/random and /dev/urandom take no ioctls and answer
 * every one of them ENOTTY.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _LIKEOS_UAPI_RANDOM_H
#define _LIKEOS_UAPI_RANDOM_H

#include <linux/types.h>
#include <linux/ioctl.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Flags for getrandom(). */
#ifndef GRND_NONBLOCK
#define GRND_NONBLOCK   0x0001u
#endif
#ifndef GRND_RANDOM
#define GRND_RANDOM     0x0002u
#endif
#ifndef GRND_INSECURE
#define GRND_INSECURE   0x0004u
#endif

/* Random-device ioctl requests. */
#define RNDGETENTCNT _IOR('R', 0x00, int)
#define RNDADDTOENTCNT _IOW('R', 0x01, int)
#define RNDGETPOOL _IOR('R', 0x02, int[2])
#define RNDADDENTROPY _IOW('R', 0x03, int[2])
#define RNDZAPENTCNT _IO('R', 0x04)
#define RNDCLEARPOOL _IO('R', 0x06)
#define RNDRESEEDCRNG _IO('R', 0x07)

/* RNDADDENTROPY's argument. */
struct rand_pool_info {
	int entropy_count;
	int buf_size;
	__u32 buf[];
};

#ifdef __cplusplus
}
#endif

#endif /* _LIKEOS_UAPI_RANDOM_H */
