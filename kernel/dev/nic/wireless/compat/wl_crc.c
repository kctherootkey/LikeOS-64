/* LikeOS wireless compat layer -- CRCs (see wl/misc.h): CRC-32
 * (little- and big-endian bit order), CRC-32C, the CCITT and ITU-T
 * CRC-16s, CRC-16/ARC, CRC-7 and the table-driven CRC-8.
 *
 * The 32-bit ones are table driven; the tables are computed on first use
 * (a caller that finds them not ready yet computes bit by bit).
 *
 * Portions Copyright (C) 2011 Broadcom Corporation (the CRC-8 table
 * construction)
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>

static u32 wl_crc32_le_tab[256], wl_crc32_be_tab[256], wl_crc32c_tab[256];
static volatile int wl_crc_tabs_ready;

static void wl_crc_tabs_init(void)
{
	for (u32 i = 0; i < 256; i++) {
		u32 le = i, c = i, be = i << 24;

		for (int k = 0; k < 8; k++) {
			le = (le >> 1) ^ ((le & 1) ? 0xEDB88320u : 0);
			c = (c >> 1) ^ ((c & 1) ? 0x82F63B78u : 0);
			be = (be << 1) ^ ((be & 0x80000000u) ? 0x04C11DB7u : 0);
		}
		wl_crc32_le_tab[i] = le;
		wl_crc32c_tab[i] = c;
		wl_crc32_be_tab[i] = be;
	}
	__atomic_store_n(&wl_crc_tabs_ready, 1, __ATOMIC_RELEASE);
}

static bool wl_crc_tabs(void)
{
	if (__atomic_load_n(&wl_crc_tabs_ready, __ATOMIC_ACQUIRE))
		return 1;
	/* The tables are only ever written with the same values: two
	 * CPUs racing here do no harm; readers wait for the flag. */
	wl_crc_tabs_init();
	return 1;
}

static u32 wl_crc32_refl(u32 crc, const u8 *p, size_t len, const u32 *tab,
			 u32 poly)
{
	if (wl_crc_tabs()) {
		while (len--)
			crc = (crc >> 8) ^ tab[(crc ^ *p++) & 0xff];
		return crc;
	}
	while (len--) {
		crc ^= *p++;
		for (int k = 0; k < 8; k++)
			crc = (crc >> 1) ^ ((crc & 1) ? poly : 0);
	}
	return crc;
}

u32 crc32_le(u32 crc, const void *p, size_t len)
{
	return wl_crc32_refl(crc, p, len, wl_crc32_le_tab, 0xEDB88320u);
}

u32 __crc32c_le(u32 crc, const void *p, size_t len)
{
	return wl_crc32_refl(crc, p, len, wl_crc32c_tab, 0x82F63B78u);
}

u32 crc32_be(u32 crc, const void *p, size_t len)
{
	const u8 *b = p;

	wl_crc_tabs();
	while (len--)
		crc = (crc << 8) ^ wl_crc32_be_tab[((crc >> 24) ^ *b++) & 0xff];
	return crc;
}

/* CRC-CCITT as the conventional crc_ccitt(): reflected, poly 0x8408. */
u16 crc_ccitt(u16 crc, const u8 *buffer, size_t len)
{
	while (len--) {
		crc ^= *buffer++;
		for (int k = 0; k < 8; k++)
			crc = (u16)((crc >> 1) ^ ((crc & 1) ? 0x8408 : 0));
	}
	return crc;
}

/* MSB first, poly 0x1021 (crc_ccitt_false and crc_itu_t). */
static u16 wl_crc16_msb(u16 crc, const u8 *buffer, size_t len)
{
	while (len--) {
		crc ^= (u16)(*buffer++ << 8);
		for (int k = 0; k < 8; k++)
			crc = (u16)((crc << 1) ^ ((crc & 0x8000) ? 0x1021 : 0));
	}
	return crc;
}

u16 crc_ccitt_false(u16 crc, const u8 *buffer, size_t len)
{
	return wl_crc16_msb(crc, buffer, len);
}

u16 crc_itu_t(u16 crc, const u8 *buffer, size_t len)
{
	return wl_crc16_msb(crc, buffer, len);
}

/* CRC-16 (ARC): reflected, poly 0xA001. */
u16 crc16(u16 crc, const u8 *buffer, size_t len)
{
	while (len--) {
		crc ^= *buffer++;
		for (int k = 0; k < 8; k++)
			crc = (u16)((crc >> 1) ^ ((crc & 1) ? 0xA001 : 0));
	}
	return crc;
}

/* CRC-7 (x^7 + x^3 + 1), kept in the upper seven bits of the byte. */
u8 crc7_be(u8 crc, const u8 *buffer, size_t len)
{
	while (len--) {
		crc ^= *buffer++;
		for (int k = 0; k < 8; k++)
			crc = (u8)((crc & 0x80) ? (crc << 1) ^ 0x12 : crc << 1);
	}
	return crc;
}

void crc8_populate_msb(u8 table[CRC8_TABLE_SIZE], u8 polynomial)
{
	const u8 msbit = 0x80;
	u8 t = msbit;

	table[0] = 0;
	for (int i = 1; i < CRC8_TABLE_SIZE; i *= 2) {
		t = (u8)((t << 1) ^ (t & msbit ? polynomial : 0));
		for (int j = 0; j < i; j++)
			table[i + j] = table[j] ^ t;
	}
}

void crc8_populate_lsb(u8 table[CRC8_TABLE_SIZE], u8 polynomial)
{
	u8 t = 1;

	table[0] = 0;
	for (int i = CRC8_TABLE_SIZE >> 1; i; i >>= 1) {
		t = (u8)((t >> 1) ^ (t & 1 ? polynomial : 0));
		for (int j = 0; j < CRC8_TABLE_SIZE; j += 2 * i)
			table[i + j] = table[j] ^ t;
	}
}

u8 crc8(const u8 table[CRC8_TABLE_SIZE], const u8 *pdata, size_t nbytes,
	u8 crc)
{
	while (nbytes--)
		crc = table[(crc ^ *pdata++) & 0xff];
	return crc;
}
