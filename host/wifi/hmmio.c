/* Host harness: MMIO of simulated devices (see hmmio.h).
 *
 * Copyright (C) 2026 The LikeOS Project */
#include "hmmio.h"

#define HMMIO_MAX 8

static struct {
	unsigned long base;
	unsigned long size;
	hmmio_read_fn rd;
	hmmio_write_fn wr;
	void *ctx;
} g_win[HMMIO_MAX];

void hmmio_register(void *base, unsigned long size, hmmio_read_fn rd,
		    hmmio_write_fn wr, void *ctx)
{
	for (int i = 0; i < HMMIO_MAX; i++) {
		if (g_win[i].base)
			continue;
		g_win[i].size = size;
		g_win[i].rd = rd;
		g_win[i].wr = wr;
		g_win[i].ctx = ctx;
		__atomic_store_n(&g_win[i].base, (unsigned long)base, __ATOMIC_RELEASE);
		return;
	}
	T_ASSERT(0);
}

void hmmio_unregister(void *base)
{
	for (int i = 0; i < HMMIO_MAX; i++)
		if (g_win[i].base == (unsigned long)base)
			__atomic_store_n(&g_win[i].base, 0, __ATOMIC_RELEASE);
}

static int win(const volatile void *addr, uint32_t *off)
{
	unsigned long a = (unsigned long)addr;

	for (int i = 0; i < HMMIO_MAX; i++) {
		unsigned long b = __atomic_load_n(&g_win[i].base, __ATOMIC_ACQUIRE);

		if (b && a >= b && a < b + g_win[i].size) {
			*off = (uint32_t)(a - b);
			return i;
		}
	}
	return -1;
}

uint8_t hmmio_readb(const volatile void *addr)
{
	uint32_t off;
	int w = win(addr, &off);

	return w < 0 ? (readb)(addr) : (uint8_t)g_win[w].rd(g_win[w].ctx, off, 1);
}

uint16_t hmmio_readw(const volatile void *addr)
{
	uint32_t off;
	int w = win(addr, &off);

	return w < 0 ? (readw)(addr) : (uint16_t)g_win[w].rd(g_win[w].ctx, off, 2);
}

uint32_t hmmio_readl(const volatile void *addr)
{
	uint32_t off;
	int w = win(addr, &off);

	return w < 0 ? (readl)(addr) : g_win[w].rd(g_win[w].ctx, off, 4);
}

void hmmio_writeb(uint8_t v, volatile void *addr)
{
	uint32_t off;
	int w = win(addr, &off);

	if (w < 0)
		(writeb)(v, addr);
	else
		g_win[w].wr(g_win[w].ctx, off, v, 1);
}

void hmmio_writew(uint16_t v, volatile void *addr)
{
	uint32_t off;
	int w = win(addr, &off);

	if (w < 0)
		(writew)(v, addr);
	else
		g_win[w].wr(g_win[w].ctx, off, v, 2);
}

void hmmio_writel(uint32_t v, volatile void *addr)
{
	uint32_t off;
	int w = win(addr, &off);

	if (w < 0)
		(writel)(v, addr);
	else
		g_win[w].wr(g_win[w].ctx, off, v, 4);
}
