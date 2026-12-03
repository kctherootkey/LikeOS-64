/* LikeOS wireless compat layer -- binary-coded decimal (bcd.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_BCD_H
#define WL_BCD_H

#include <wl/compat.h>

/* The low byte of `val' as two BCD digits. */
static inline unsigned int bcd2bin(unsigned char val)
{
	return (val & 0x0f) + (val >> 4) * 10;
}

static inline unsigned char bin2bcd(unsigned int val)
{
	return (unsigned char)(((val / 10) << 4) + val % 10);
}

#endif /* WL_BCD_H */
