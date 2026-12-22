/*
 * Built with -z pack-relative-relocs: many relative pointers, with gaps in
 * between, so DT_RELR gets both address and bitmap entries.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define CAT2(a, b) a##b
#define CAT(a, b) CAT2(a, b)
#define NAME(x) CAT(PFX, x)

static int obj[200];
/* Pattern: a pointer where (i % 7) != 3, NULL elsewhere; long stretches go
 * past one bitmap word (63 slots). */
#define P(i) ((i) % 7 == 3 ? 0 : &obj[(i)])
#define P8(i) P(i), P(i + 1), P(i + 2), P(i + 3), P(i + 4), P(i + 5), \
	P(i + 6), P(i + 7)
#define P64(i) P8(i), P8(i + 8), P8(i + 16), P8(i + 24), P8(i + 32), \
	P8(i + 40), P8(i + 48), P8(i + 56)
int *NAME(tab)[192] = { P64(0), P64(64), P64(128) };
/* Isolated pointers far apart: address entries only. */
int *NAME(lone1) = &obj[1];
static char gap[8192] __attribute__((used)) = { 1 };
int *NAME(lone2) = &obj[2];

int NAME(check)(void)
{
	for (int i = 0; i < 192; i++)
		if (NAME(tab)[i] != P(i))
			return i + 1;
	if (NAME(lone1) != &obj[1] || NAME(lone2) != &obj[2])
		return 1000;
	return 0;
}
