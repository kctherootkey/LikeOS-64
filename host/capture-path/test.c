// Host test: does everything that is spoken arrive?  audiod's capture.c on
// the kernel's sound core on a card that is only simulated (card.c): real
// ones, whose position moves with the clock, and those of virtual machines,
// which move the sound in steps, when their host gets to it.
//
//   test [-v]
//
// Copyright (C) 2026 The LikeOS Project

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/audio.h>

#include "audiod.h"
#include "card.h"

#define RUN_MS 12000

static int verbose, checks, failed;
static const char *what;

#define CHECK(ok, ...) do { \
	checks++; \
	if (!(ok)) { \
		failed++; \
		printf("FAIL %s: ", what); \
		printf(__VA_ARGS__); \
		printf("\n"); \
	} \
} while (0)

static unsigned seed;

unsigned rnd(unsigned below)
{
	seed = seed * 1103515245u + 12345u;
	return (seed >> 16) % below;
}

/* ---- the rest of audiod --------------------------------------------------------- */

struct server srv;

static uint8_t heard[RUN_MS + 1000]; /* by the millisecond */
static int first_ms, last_ms, back, frames, errors;
static size_t frame_bytes;

int client_send(struct client *c, uint32_t type, const void *p, uint32_t len)
{
	struct aud_capture_data h;
	const uint8_t *d = p;

	(void)c;
	if (type != AUD_MSG_CAPTURE_DATA)
		return 0;
	memcpy(&h, p, sizeof(h));
	d += sizeof(h);
	CHECK(len == sizeof(h) + h.frames * frame_bytes, "message size");
	for (uint32_t i = 0; i < h.frames; i++) {
		int ms = *(const int16_t *)(d + i * frame_bytes);

		if (ms < last_ms - 1)
			back++;
		if (first_ms < 0 && ms)
			first_ms = ms;
		if (ms >= 0 && ms < (int)sizeof(heard))
			heard[ms] = 1;
		last_ms = ms;
		frames++;
	}
	return 0;
}

int client_send_error(struct client *c, int code, const char *msg)
{
	(void)c;
	errors++;
	printf("%s: error %d %s\n", what, code, msg);
	return 0;
}

int client_send_ok(struct client *c)
{
	(void)c;
	return 0;
}

void client_close(struct client *c, const char *why)
{
	c->dead = 1;
	errors++;
	printf("%s: closed: %s\n", what, why);
}

void logmsg(int level, const char *fmt, ...)
{
	va_list ap;

	if (!verbose || level > AL_WARN)
		return;
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
}

int log_level_from_name(const char *s)
{
	(void)s;
	return -1;
}

uint64_t now_ns(void)
{
	return now;
}

uint64_t now_ms(void)
{
	return now / 1000000;
}

uint32_t dev_fmt_to_hw(int sf)
{
	return sf == SF_S16LE ? AUDIO_FMT_S16_LE :
	       sf == SF_S32LE ? AUDIO_FMT_S32_LE : 0;
}

int dev_fmt_from_hw(uint32_t hw)
{
	return hw == AUDIO_FMT_S16_LE ? SF_S16LE :
	       hw == AUDIO_FMT_S32_LE ? SF_S32LE : SF_NONE;
}

void dev_copy_name(char *d, size_t cap, const char *s, size_t n)
{
	snprintf(d, cap, "%.*s", (int)n, s);
}

void dev_mixer_path(int card, char *buf, size_t cap)
{
	snprintf(buf, cap, "/dev/mixer%d", card);
}

void mic_apply(void)
{
}

float mic_gain(void)
{
	return 1.0f;
}

void mic_event(uint32_t type, uint32_t id, uint32_t value)
{
	(void)type;
	(void)id;
	(void)value;
}

int control_handle(struct client *c, uint32_t type, const uint8_t *p,
		   uint32_t len)
{
	(void)c;
	(void)type;
	(void)p;
	(void)len;
	return 0;
}

/* ---- its system calls ------------------------------------------------------------- */

int t_open(const char *path, int flags, ...)
{
	int rc;

	(void)flags;
	if (strcmp(path, "/dev/audio0") != 0) {
		errno = ENOENT;
		return -1;
	}
	rc = card_open();
	if (rc < 0) {
		errno = -rc;
		return -1;
	}
	return 100;
}

int t_close(int fd)
{
	(void)fd;
	card_close();
	return 0;
}

int t_ioctl(int fd, unsigned long req, ...)
{
	va_list ap;
	void *arg;
	int rc;

	(void)fd;
	va_start(ap, req);
	arg = va_arg(ap, void *);
	va_end(ap);
	rc = card_ioctl(req, arg);
	if (rc < 0) {
		errno = -rc;
		return -1;
	}
	return rc;
}

ssize_t t_read(int fd, void *buf, size_t n)
{
	long rc = card_read(buf, (long)n);

	(void)fd;
	if (rc < 0) {
		errno = (int)-rc;
		return -1;
	}
	return rc;
}

/* ---- the runs ------------------------------------------------------------------------ */

/* Record for RUN_MS; `late' is by how much the service may be woken late,
 * `client_ms' the buffer the program asked for. */
static void run(const struct card_model *m, unsigned late, unsigned client_ms,
		unsigned rate, unsigned channels)
{
	static struct client c;
	struct aud_capture_open o = { .format = AUD_FMT_S16_LE, .rate = rate,
				      .channels = channels,
				      .buffer_ms = client_ms };
	unsigned period, periods;
	uint64_t due = 0;
	int lost = 0, gap = 0, longest = 0;
	char name[160];

	snprintf(name, sizeof(name),
		 "%s, step %u+%u ms, service %u ms late, buffer %u ms, %u Hz %u ch",
		 m->name, m->step_ms, m->jitter_ms, late, client_ms, rate,
		 channels);
	what = name;
	seed = 1;
	now = 5000000;
	memset(heard, 0, sizeof(heard));
	first_ms = -1;
	last_ms = back = frames = errors = 0;
	frame_bytes = 2 * channels;
	memset(&c, 0, sizeof(c));
	memset(&srv, 0, sizeof(srv));
	config_defaults(&srv.cfg);
	srv.clients = &c;
	srv.dev.rate = 48000;
	snprintf(o.name, sizeof(o.name), "test");
	card_setup(m);

	capture_msg(&c, AUD_MSG_CAPTURE_OPEN, (void *)&o, sizeof(o));
	capture_msg(&c, AUD_MSG_CAPTURE_START, NULL, 0);
	card_ring(&period, &periods);
	for (int i = 0; i < RUN_MS * 4; i++, now += 250000) {
		int t;

		card_tick();
		if (now < due)
			continue;
		t = capture_timeout_ms(now_ms());
		if (t > 0) {
			due = now + (unsigned)t * 1000000ull +
			      rnd(late * 4 + 1) * 250000ull;
			continue;
		}
		if (t == 0)
			capture_service(now_ms());
	}
	CHECK(!errors, "%d errors", errors);
	CHECK(frames > 0, "nothing recorded");
	for (int ms = first_ms > 0 ? first_ms : 0; ms < last_ms; ms++) {
		gap = heard[ms] ? 0 : gap + 1;
		lost += !heard[ms];
		if (gap > longest)
			longest = gap;
	}
	if (verbose)
		printf("%s: ring %u x %u, heard %d..%d ms, %d lost (longest %d), %d starts\n",
		       what, period, periods, first_ms, last_ms, lost, longest,
		       card_starts());
	CHECK(!lost, "%d of %d ms lost, the longest gap %d ms", lost,
	      last_ms - first_ms, longest);
	CHECK(!back, "%d frames out of order", back);
	CHECK(card_starts() == 1, "the recording was started %d times",
	      card_starts());
	CHECK(first_ms >= 0 && first_ms <= (int)m->open_ms + 6,
	      "begins at %d ms", first_ms);
	CHECK(last_ms >= RUN_MS - 2 * (int)(m->step_ms + m->jitter_ms) -
				 2 * (int)late - 50,
	      "ends at %d of %d ms", last_ms, RUN_MS);
	/* a real card is asked for what it always was */
	if (!m->emulated)
		CHECK(period == 480 && periods == 8, "ring of %u x %u frames",
		      period, periods);
	capture_client_gone(&c);
	capture_shutdown();
	card_free();
}

int main(int argc, char **argv)
{
	static const struct card_model real[] = {
		{ .name = "HDA codec", .hda = 1 },
		{ .name = "microphones behind the DSP", .hda = 1,
		  .channels = 2, .format = AUDIO_FMT_S32_LE },
		{ .name = "AC'97" },
	};
	static const unsigned steps[][2] = { { 5, 0 },	{ 10, 5 }, { 20, 20 },
					     { 40, 10 }, { 60, 40 }, { 80, 0 },
					     { 80, 60 }, { 100, 0 }, { 100, 100 },
					     { 160, 0 }, { 200, 100 } };

	verbose = argc > 1 && !strcmp(argv[1], "-v");
	for (size_t i = 0; i < sizeof(real) / sizeof(real[0]); i++)
		for (unsigned late = 0; late <= 40; late += 20) {
			run(&real[i], late, 0, 48000, 1);
			run(&real[i], late, 60, 48000, 2);
		}
	for (int hda = 0; hda < 2; hda++)
		for (size_t i = 0; i < sizeof(steps) / sizeof(steps[0]); i++)
			for (unsigned late = 0; late <= 40; late += 20) {
				struct card_model m = {
					.name = hda ? "virtual HDA" :
						      "virtual AudioPCI",
					.emulated = 1, .hda = hda,
					.step_ms = steps[i][0],
					.jitter_ms = steps[i][1],
					.open_ms = 30,
				};
				run(&m, late, 0, 48000, 1);
				run(&m, late, 60, 48000, 2);
			}
	printf("%d checks, %d failed\n", checks, failed);
	return failed != 0;
}
