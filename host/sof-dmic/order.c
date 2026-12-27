// Host test: in which order the sound card's trigger moves the DSP's
// pipelines and the host DMA engine.  A playing engine pushes data at the
// DSP's end of the DMA, which is open only while the pipelines have been
// started; a recording one must be ready before they produce anything.
//
// Copyright (C) 2026 The LikeOS Project

#include "sof_pcm.c"

void shim_say(const char *fmt, ...);
extern int shim_quiet;

static int dir, engine, pipes, fail_engine, fail_pipes, fails, checks;

#define CHECK(c, ...)                                  \
	do {                                           \
		checks++;                              \
		if (!(c)) {                            \
			fails++;                       \
			shim_say("  FAIL " __VA_ARGS__); \
			shim_say("\n");                \
		}                                      \
	} while (0)

int sof_stream_start(struct sof_hstream *st)
{
	(void)st;
	if (dir == AUDIO_DIR_PLAYBACK)
		CHECK(pipes, "playback: the engine runs before the pipelines");
	if (fail_engine)
		return -EIO;
	engine = 1;
	return 0;
}

int sof_stream_stop(struct sof_hstream *st)
{
	(void)st;
	CHECK(!pipes || fail_pipes, "the engine stops under running pipelines");
	engine = 0;
	return 0;
}

int sof_tplg_pcm_trigger(struct sof_dev *s, int idx, int d, int cmd)
{
	(void)s;
	(void)idx;
	CHECK(d == dir, "the other direction");
	if (fail_pipes)
		return -ETIMEDOUT;
	if (cmd == SND_TRIGGER_START && dir == AUDIO_DIR_CAPTURE)
		CHECK(engine, "recording: the pipelines run before the engine");
	pipes = cmd == SND_TRIGGER_START || cmd == SND_TRIGGER_RESUME;
	return 0;
}

int main(void)
{
	static struct sof_host h;
	static struct sof_pcm_dev pd;
	static struct snd_pcm pcm;
	static struct snd_pcm_substream ss;
	static struct sof_hstream st;

	shim_quiet = 1;
	pd.h = &h;
	pcm.private_data = &pd;
	ss.pcm = &pcm;
	for (dir = 0; dir < 2; dir++) {
		ss.direction = dir;
		pd.rt[dir].st = &st;
		pd.rt[dir].pipe_prepared = 1;
		for (int round = 0; round < 2; round++) {
			CHECK(!sof_pcm_trigger(&ss, SND_TRIGGER_START) &&
			      engine && pipes, "start");
			CHECK(!sof_pcm_trigger(&ss, SND_TRIGGER_PAUSE) &&
			      engine && !pipes, "pause");
			CHECK(!sof_pcm_trigger(&ss, SND_TRIGGER_RESUME) &&
			      engine && pipes, "resume");
			CHECK(!sof_pcm_trigger(&ss, SND_TRIGGER_STOP) &&
			      !engine && !pipes, "stop");
		}
		fail_engine = 1;
		CHECK(sof_pcm_trigger(&ss, SND_TRIGGER_START) == -EIO &&
		      !engine && !pipes, "a dead engine leaves the pipelines running");
		fail_engine = 0;
		fail_pipes = 1;
		CHECK(sof_pcm_trigger(&ss, SND_TRIGGER_START) == -ETIMEDOUT &&
		      !engine, "refused pipelines leave the engine running");
		fail_pipes = 0;
		CHECK(!sof_pcm_trigger(&ss, SND_TRIGGER_START), "start again");
		fail_pipes = 1;
		CHECK(sof_pcm_trigger(&ss, SND_TRIGGER_STOP) == -ETIMEDOUT &&
		      !engine, "a stop without an answer leaves the engine running");
		fail_pipes = 0;
		pipes = 0;
	}
	shim_say("start and stop order: %d checks, %d failed\n", checks, fails);
	return fails ? 1 : 0;
}
