/* Host harness: MMIO of simulated devices (host/wifi/hmmio.c).
 *
 * Force-included into the objects of the drivers whose hardware a test
 * unit models at the register level (ath9k, ath5k, b43 with ssb/bcma):
 * the readb/readw/readl/writeb/writew/writel accessors (and with them
 * the ioread and iowrite forms, which expand to them) go through hmmio,
 * which hands
 * an access inside a registered register window to the model of that
 * device and any other access to the plain memory accessors.
 *
 * Copyright (C) 2026 The LikeOS Project */
#ifndef HOST_WIFI_HMMIO_H
#define HOST_WIFI_HMMIO_H

#include <kernel/ke/io.h>

uint8_t hmmio_readb(const volatile void *addr);
uint16_t hmmio_readw(const volatile void *addr);
uint32_t hmmio_readl(const volatile void *addr);
void hmmio_writeb(uint8_t v, volatile void *addr);
void hmmio_writew(uint16_t v, volatile void *addr);
void hmmio_writel(uint32_t v, volatile void *addr);

#define readb(a) hmmio_readb(a)
#define readw(a) hmmio_readw(a)
#define readl(a) hmmio_readl(a)
#define writeb(v, a) hmmio_writeb((v), (a))
#define writew(v, a) hmmio_writew((v), (a))
#define writel(v, a) hmmio_writel((v), (a))

/* A register window: accesses at base..base+size go to read/write with
 * the offset and the access size in bytes (1, 2, 4). */
typedef uint32_t (*hmmio_read_fn)(void *ctx, uint32_t off, int size);
typedef void (*hmmio_write_fn)(void *ctx, uint32_t off, uint32_t v, int size);
void hmmio_register(void *base, unsigned long size, hmmio_read_fn rd,
		    hmmio_write_fn wr, void *ctx);
void hmmio_unregister(void *base);

#endif
