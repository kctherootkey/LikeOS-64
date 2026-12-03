/* Host test of the Qualcomm Wi-Fi 6/6E/7 drivers and their buses
 * (host/test-wifi.sh ath1x): what the test units offer each other.  The
 * units include one driver file each where the parsers are static
 * (a11_t_core.c: ath11k/core.c, a11_t_qmi.c: ath11k/qmi.c, a11_t_wmi.c:
 * ath11k/wmi.c, a12_t_core.c: ath12k/core.c, a12_t_hw.c: ath12k/wifi7/
 * hw.c, a12_t_qmi.c: ath12k/qmi.c, a12_t_wmi.c: ath12k/wmi.c); their
 * headers cannot share a file.  The general helpers (firmware files,
 * random bytes, ASan poisoning, nl80211) are test_ath.c's (ath_test.h).
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef HOST_WIFI_ATH1X_TEST_H
#define HOST_WIFI_ATH1X_TEST_H

#include "ath_test.h"

struct device;
struct qmi_elem_info;

/* ---- test_ath1x.c ---- */
/* A named struct device for a driver's base structure. */
struct device *a1xt_device(const char *name);
/* The QMI message tests over one driver's descriptor table: every message
 * round-trips (random contents within the descriptors' limits: encode,
 * decode, encode again -> the same bytes), then `fuzz' hostile messages
 * (random, mutated valid ones, truncated) are decoded with the bytes
 * behind the buffer poisoned.  Returns the number of round trips. */
struct a1xt_qmi_msg {
	const char *name;
	const struct qmi_elem_info *ei;
	unsigned int size; /* sizeof the C structure */
};
int a1xt_qmi_messages(const struct a1xt_qmi_msg *msgs, int n, int fuzz);
/* A board-2.bin walker independent of the drivers: calls fn for every
 * board/regdb element name with its data (top-level element id, name,
 * data); returns the number of names or -1 when the file is malformed. */
int a1xt_bd_walk(const unsigned char *d, unsigned long len,
		 const char *magic,
		 void (*fn)(void *ctx, unsigned int ie, const char *name,
			    const unsigned char *data, unsigned int dlen),
		 void *ctx);
/* Mutate a buffer in place (bit flips, 32-bit length fields, zeroing);
 * returns the (possibly truncated) length. */
unsigned long a1xt_mutate(unsigned char *d, unsigned long len);

/* ---- a11_t_core.c ---- */
void a11t_tables(void);
/* The hardware parameters of a chip (enum ath11k_hw_rev), NULL if none. */
const void *a11t_hw_params(int rev);
void a11t_fw_real(void);
void a11t_fw_fuzz(void);

/* ---- a11_t_qmi.c ---- */
void a11t_qmi(void);
/* the QMI conversation with a fake firmware service (boot group) */
void a11t_boot(void);

/* ---- a11_t_wmi.c ---- */
void a11t_msgfuzz(void);
/* a client connection end to end over the WMI command model */
void a11t_connect(void);

/* ---- a12_t_core.c ---- */
void a12t_fw_real(void);
void a12t_fw_fuzz(void);

/* ---- a12_t_hw.c ---- */
void a12t_tables(void);
/* The hardware parameters of a chip (enum ath12k_hw_rev), NULL if none. */
const void *a12t_hw_params(int rev);

/* ---- a12_t_qmi.c ---- */
void a12t_qmi(void);

/* ---- a12_t_wmi.c ---- */
void a12t_msgfuzz(void);
/* a client connection end to end over the WMI command model */
void a12t_connect(void);

/* ---- a1x_stubs.c: the recording interrupt table ---- */
/* Handlers on `irq' / call the enabled ones (primary, then the thread
 * function when asked for); the number that handled it. */
int a1xt_irq_count(int irq);
int a1xt_irq_raise(int irq);

/* ---- a1x_t_bus.c: QRTR, the name service, QMI client, MHI ---- */
void a1xt_qrtr(void);
void a1xt_mhi(void);

#endif /* HOST_WIFI_ATH1X_TEST_H */
