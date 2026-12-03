/* LikeOS wireless core -- the compiled-in regulatory database.
 *
 * The table is generated at build time from the wireless-regdb source
 * (kernel/net/wireless/regdb/db.txt) by the host tool
 * kernel/net/wireless/gen_regdb.c into $(BUILD_DIR)/w/kernel/net/wireless/
 * regdb_data.c.  It holds what the distributed binary database holds:
 * per country (sorted by alpha2, "00" is the world domain) its DFS region
 * and frequency rules; per rule the range and maximum bandwidth in kHz,
 * the EIRP limit in mBm and the rule flags (NL80211_RRF_NO_OFDM,
 * NO_OUTDOOR, DFS, NO_IR, AUTO_BW -- the flags the binary database
 * carries), and the index of its WMM rule (-1: none).  NO-INDOOR rules
 * are left out, as by the binary database.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef LIKEOS_NET_WIRELESS_REGDB_H
#define LIKEOS_NET_WIRELESS_REGDB_H

#include <kernel/uapi/types.h>

struct regdb_wmm_ac {
	uint16_t cw_min;
	uint16_t cw_max;
	uint16_t cot; /* microseconds */
	uint8_t aifsn;
};

struct regdb_wmm {
	struct regdb_wmm_ac client[4]; /* VO, VI, BE, BK */
	struct regdb_wmm_ac ap[4];
};

struct regdb_rule {
	uint32_t start_khz;
	uint32_t end_khz;
	uint32_t max_bw_khz;
	int32_t max_eirp_mbm;
	uint32_t flags; /* NL80211_RRF_* */
	int16_t wmm; /* index into regdb_wmm_rules, -1: none */
};

struct regdb_country {
	char alpha2[2];
	uint8_t dfs_region; /* NL80211_DFS_* */
	uint16_t first_rule;
	uint16_t n_rules;
};

extern const struct regdb_wmm regdb_wmm_rules[];
extern const unsigned int regdb_n_wmm_rules;
extern const struct regdb_rule regdb_rules[];
extern const unsigned int regdb_n_rules;
extern const struct regdb_country regdb_countries[];
extern const unsigned int regdb_n_countries;
extern const char regdb_version[];

#endif /* LIKEOS_NET_WIRELESS_REGDB_H */
