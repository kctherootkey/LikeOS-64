// A sound card that exists only as numbers: what test.c sets up and card.c
// plays, on a clock of its own.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef HOST_CAPTURE_PATH_CARD_H
#define HOST_CAPTURE_PATH_CARD_H

struct card_model {
	const char *name;
	int emulated; /* moves the sound in steps, when its host gets to it */
	int hda; /* the ring in 128-byte pieces, 256 of them at most */
	unsigned step_ms; /* one step */
	unsigned jitter_ms; /* how much later a step may come */
	unsigned open_ms; /* from the start to the first sample */
	unsigned channels, format; /* 0: 16 bit stereo */
};

extern unsigned long long now; /* ns */

/* Every sample holds the millisecond at which it was spoken. */
void card_setup(const struct card_model *m);
void card_free(void);
void card_tick(void);
int card_open(void);
void card_close(void);
int card_ioctl(unsigned long req, void *arg); /* 0 or -errno */
long card_read(void *buf, long bytes);
void card_ring(unsigned *period, unsigned *periods);
int card_starts(void);

unsigned rnd(unsigned below);

#endif
