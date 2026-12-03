/* Host test of the Intel wireless driver (host/test-wifi.sh iwl): the PNVM
 * (platform NVM) parser of kernel/dev/nic/wireless/iwlwifi/fw/pnvm.c,
 * compiled in this unit so the test reaches the file-local parser.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "kernel/dev/nic/wireless/iwlwifi/fw/pnvm.c"
#include "iwl_test.h"

/* Parse `data' once for every SKU the file carries (as a device of that
 * SKU would); every chunk handed out must lie inside the file.  The number
 * of SKUs that parsed; *n_chunks: the chunks of the last one. */
int iwlt_pnvm_parse(struct iwl_trans *trans, const unsigned char *data,
		    size_t len, int *n_chunks)
{
	size_t off = 0;
	int ok = 0;

	*n_chunks = 0;
	while (len - off >= sizeof(struct iwl_ucode_tlv)) {
		const struct iwl_ucode_tlv *tlv = (const void *)(data + off);
		u32 tl = le32_to_cpu(tlv->length);
		size_t rest = len - off - sizeof(*tlv);

		if (tl > rest)
			break;
		if (le32_to_cpu(tlv->type) == IWL_UCODE_TLV_PNVM_SKU &&
		    tl >= sizeof(struct iwl_sku_id)) {
			const struct iwl_sku_id *s = (const void *)tlv->data;
			__le32 sku[3] = { s->data[0], s->data[1], s->data[2] };
			struct iwl_pnvm_image img;

			if (!iwl_pnvm_parse(trans, data, len, &img, sku)) {
				ok++;
				*n_chunks = img.n_chunks;
				for (u32 i = 0; i < img.n_chunks; i++) {
					const u8 *p = img.chunks[i].data;

					T_ASSERT(p >= data && p <= data + len);
					T_ASSERT(img.chunks[i].len <=
						 (size_t)(data + len - p));
				}
			}
		}
		if (rest < ALIGN((size_t)tl, 4))
			break;
		off += sizeof(*tlv) + ALIGN((size_t)tl, 4);
	}
	return ok;
}
