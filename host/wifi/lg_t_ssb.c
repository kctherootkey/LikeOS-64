/* Host test of the older PCI/PCIe drivers: the ssb bus's SPROM checks
 * and extraction (revisions 1..5, 8 and unknown ones) over garbage.  The
 * unit includes ssb/pci.c (the parsers are static there); the kernel
 * build compiles it as it is.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "pci.c"
#include "lg_test.h"

void ssbt_sprom_fuzz(int iters, unsigned int (*rnd)(void));
void ssbt_sprom_fuzz(int iters, unsigned int (*rnd)(void))
{
	static const u16 sizes[] = {
		SSB_SPROMSIZE_WORDS_R123, SSB_SPROMSIZE_WORDS_R4,
		SSB_SPROMSIZE_WORDS_R10, SSB_SPROMSIZE_WORDS_R11,
	};
	struct ssb_bus bus;
	struct ssb_sprom out;
	int crc_ok = 0;

	memset(&bus, 0, sizeof(bus));
	for (int k = 0; k < iters; k++) {
		u16 size = sizes[k % ARRAY_SIZE(sizes)];
		u16 *in = kmalloc_array(size, sizeof(u16), GFP_KERNEL);

		T_ASSERT(in);
		for (u16 i = 0; i < size; i++)
			in[i] = (u16)rnd();
		/* every revision the extractor knows, and others */
		in[size - 1] = (u16)((in[size - 1] & 0xff00) | (k % 12));
		bus.chip_id = (k % 7 == 0) ? 0x4401 : 0x4318;
		if (!sprom_check_crc(in, size))
			crc_ok++;
		T_EQ(sprom_extract(&bus, &out, in, size), 0);
		kfree(in);
	}
	kprintf("ssb: %d SPROM images extracted (%d with a valid CRC)\n",
		iters, crc_ok);
}
