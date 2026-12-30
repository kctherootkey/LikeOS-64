/*
 * A fake audio service for the test of Thunderbird's sound: it speaks the
 * real protocol on a real socket, in a thread of its own.
 *
 * Its device takes one or more periods of every playing stream at a time,
 * counts what ran dry and answers position requests as audiod does.  Every
 * frame of the test signal carries its number, so the fake sees at once when
 * a frame is lost, repeated or changed.  Its microphone sends numbered
 * frames.  The service can go away and come back, take nothing (a hang), and
 * lose its microphone.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef FAKE_AUDIOD_H
#define FAKE_AUDIOD_H

#include <pthread.h>
#include <stdint.h>

#define MS 1000000ull

/* The test signal wraps here; 0 is silence.  Exact as float and as S16. */
#define SIGNAL_WRAP 16384u

static inline uint32_t signal_value(uint64_t frame)
{
	return (uint32_t)(frame % (SIGNAL_WRAP - 1)) + 1;
}

struct fake_config {
	uint32_t period_ms; /* of the device */
	uint32_t burst; /* periods it takes at once */
	uint32_t dev_delay_ms; /* from taking a frame to hearing it */
	int has_mic;
};

/* Counted over all connections since fake_start(). */
struct fake_stats {
	int violations; /* protocol errors of the client */
	int jumps; /* test signal not continuous within a connection */
	uint32_t underruns;
	uint64_t signal_frames; /* frames of the test signal received */
	uint64_t signal_heard; /* ... and heard */
	uint64_t latency_requests;
	uint32_t streams_opened;
	uint32_t captures_opened;
	int streams_open, captures_running;
	int playing; /* streams open and not paused */
	float last_peak; /* loudest sample of the last DATA message */
};

void fake_start(const char *path, const struct fake_config *cfg);
void fake_stop(void);
/* The service ends (every connection with it), and is started again. */
void fake_down(void);
void fake_up(void);
/* The device takes nothing. */
void fake_hang(int on);
/* The microphone sends nothing, although it is there. */
void fake_mic_mute(int on);
void fake_check_signal(int on);
void fake_get(struct fake_stats *st);
uint64_t fake_now(void);

#endif
