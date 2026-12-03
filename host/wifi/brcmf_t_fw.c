/* Host test of the Broadcom full-MAC driver: firmware.c included whole for
 * its NVRAM parser (see brcmf_test.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "firmware.c"
#include "brcmf_test.h"

void *brcmft_nvram_strip(const unsigned char *data, unsigned long len,
			 unsigned int *new_len, unsigned short domain_nr,
			 unsigned short bus_nr)
{
	u32 nl = 0;
	void *p = brcmf_fw_nvram_strip(data, len, &nl, domain_nr, bus_nr, NULL);

	*new_len = nl;
	return p;
}

void brcmft_nvram_free(void *p)
{
	brcmf_fw_nvram_free(p);
}
