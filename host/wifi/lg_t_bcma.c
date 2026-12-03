/* Host test of the older PCI/PCIe drivers: the bcma bus's SPROM checks
 * and revision 8..11 extraction over garbage.  The unit includes
 * bcma/sprom.c (the parsers are static there); the kernel build compiles
 * it as it is.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "sprom.c"
#include "lg_test.h"

void bcmat_sprom_fuzz(int iters, unsigned int (*rnd)(void));
void bcmat_sprom_fuzz(int iters, unsigned int (*rnd)(void))
{
	static const size_t sizes[] = {
		SSB_SPROMSIZE_WORDS_R4, SSB_SPROMSIZE_WORDS_R10,
		SSB_SPROMSIZE_WORDS_R11,
	};
	struct bcma_bus *bus = kzalloc(sizeof(*bus), GFP_KERNEL);
	int valid = 0;

	T_ASSERT(bus);
	for (int k = 0; k < iters; k++) {
		size_t words = sizes[k % ARRAY_SIZE(sizes)];
		u16 *sprom = kmalloc_array(words, sizeof(u16), GFP_KERNEL);

		T_ASSERT(sprom);
		for (size_t i = 0; i < words; i++)
			sprom[i] = (u16)rnd();
		sprom[words - 1] = (u16)((sprom[words - 1] & 0xff00) | (8 + k % 4));
		if (!bcma_sprom_valid(bus, sprom, words))
			valid++;
		/* the extraction runs on whatever passed or not: it reads
		 * fixed offsets of a revision-8+ image */
		if (words >= SSB_SPROMSIZE_WORDS_R10)
			bcma_sprom_extract_r8(bus, sprom);
		kfree(sprom);
	}
	kfree(bus);
	kprintf("bcma: %d SPROM images extracted (%d valid)\n", iters, valid);
}
