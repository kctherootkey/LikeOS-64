// A codec as a register dump describes it: what the answers to the driver's
// verbs are made from, and what the driver wrote.
//
// Copyright (C) 2026 The LikeOS Project

#ifndef HOST_HDA_MIC_FAKE_H
#define HOST_HDA_MIC_FAKE_H

#ifdef __LIKEOS_KERNEL__
#include <kernel/uapi/types.h>
#else
#include <stdint.h>
#endif

#define FK_CONNS 64

struct fk_node {
	uint8_t valid;
	uint32_t wcaps;
	uint32_t ampcaps[2]; /* 0 = input, 1 = output */
	uint32_t pcm, fmts;
	uint32_t pincap, cfg;
	uint8_t nconn;
	uint8_t conn[FK_CONNS];
	uint8_t dump_pinctl;
	uint8_t dump_nval; /* input amp values the dump lists */

	/* registers */
	uint8_t sel;
	uint8_t pinctl;
	uint8_t stream;
	uint8_t eapd;
	uint8_t power;
	uint8_t unsol;
	uint8_t present;
	uint8_t digi;
	uint16_t fmt;
	uint8_t amp[2][FK_CONNS][2]; /* [dir][index][0 = left] */
};

struct fk_codec {
	char file[256];
	char name[80];
	int addr;
	uint32_t vendor, subsys, rev;
	uint32_t pcm, fmts;
	uint32_t ampcaps[2];
	uint32_t gpio;
	int unsol;
	uint8_t afg;
	uint8_t first, last;
	uint32_t pci_ssid; /* device << 16 | vendor, as in config space */
	struct fk_node n[256];
	uint16_t coef[256][256];
	uint16_t coef_idx[256];
	uint8_t gpio_reg[3];
	uint8_t single_adc_amp;
};

/* Reads every codec of a dump file; returns how many. */
int fk_load(const char *file, struct fk_codec *out, int max);
void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
extern int shim_verbose;

int hda_mic_test(struct fk_codec *f, int show);
/* The codecs of one card, at different addresses, working as one. */
int hda_group_test(struct fk_codec *f, int n, int show);
/* Speakers on codec 0, the headset jack on codec 1. */
int hda_split_test(struct fk_codec *f, int show);
void hda_mic_totals(int *checks, int *failed);

#endif
