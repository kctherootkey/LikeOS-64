/* Host harness of the SoftMAC drivers: a client connection end to end over
 * a simulated access point (host/wifi/conn_sim.c), shared by the driver
 * groups (mt76, rtw, ath, ath1x, legacy).
 *
 * The test unit of a driver registers its radio with its own fake
 * firmware or hardware model, then hands the radio to cs_attach().  The
 * radio's ieee80211_ops are wrapped: every driver call is recorded with
 * what the stack had set up at that moment (the EDCA parameters given
 * since the interface opened, the link's BSSID, basic rates, beacon
 * interval, DTIM period, the association, the AP station's rates and
 * capabilities), and every frame the driver takes (its tx operation, or
 * ieee80211_tx_dequeue: the harnesses link with
 * --wrap=ieee80211_tx_dequeue) goes on the air to the access point, whose
 * answers enter net80211 (or the driver's receive path when the unit
 * offers one).  cs_connection() runs, through nl80211 as wpa_supplicant
 * does, scan -> authentication -> association -> EAPOL over the control
 * port -> pairwise and group keys -> authorized -> data both ways ->
 * deauthentication, and checks the driver calls of the connection and of
 * the disconnection against the order the original SoftMAC stack makes
 * them in, with the state each call needs (see conn_sim.c).  The unit
 * checks its firmware's command stream itself (cs_dev.fw_errors).
 *
 * Copyright (C) 2026 The LikeOS Project */
#ifndef HOST_WIFI_CONN_SIM_H
#define HOST_WIFI_CONN_SIM_H

struct ieee80211_hw;
struct ieee80211_rx_status;
struct net_device;

struct cs_ap {
	const char *ssid;
	unsigned char addr[6];
	unsigned short freq;
	unsigned char chan;
	unsigned char five_ghz; /* VHT 80 MHz, HE with MU EDCA, BSS colour */
	int probes; /* probe responses and beacons it sent the radio */
	int auths, assocs, deauths;
	int data_rx; /* data frames from the client */
	int data_rx_protected; /* ... of them with the protected bit */
	int eapol_rx; /* EAPOL frames from the client */
	int null_rx; /* null data frames (power save) */
};

/* 2.4 GHz channel 1 with HT; 5 GHz channel 36 with VHT 80 MHz and HE */
extern struct cs_ap cs_ap24, cs_ap5;

struct cs_dev {
	const char *name;
	struct ieee80211_hw *hw;
	struct net_device *ndev;
	void *ctx;
	/* one step of the device (every simulated 5 ms): firmware events,
	 * completions, NAPI (may be NULL) */
	void (*pump)(void *ctx);
	/* a hardware scan the stack started: the access points' probe
	 * responses have been delivered, the firmware ends the scan */
	void (*scan_done)(void *ctx);
	/* a frame from the air through the driver's own receive path
	 * (NULL, or false returned: straight to net80211) */
	int (*rx)(void *ctx, const unsigned char *frame, int len,
		  const struct ieee80211_rx_status *st);
	/* the validation failures of the fake firmware/hardware so far */
	int (*fw_errors)(void *ctx);
	/* frames the stack handed to the network core (NULL: not checked) */
	int (*netif_count)(void);
	/* the connection is up (keys, data both ways): the unit checks the
	 * associated state of its device (may be NULL) */
	void (*connected)(void *ctx);
	/* (may be NULL) the driver's deferred transmit path held (true)
	 * during the deauthentication request and let go again (false),
	 * running what it holds at once: when the AP's station goes
	 * (NONE -> NOTEXIST: its keys freed, the station not yet) or at the
	 * end of the request.  The protected deauthentication then still
	 * waits in the driver's queue when the stack frees the keys. */
	void (*tx_hold)(void *ctx, bool hold);
	/* the model completes A-MPDUs (block ack status or notifications):
	 * with the AP accepting ADDBA (the default), every connection runs
	 * a session on TID 0 to operational and sends a burst through it,
	 * every frame an A-MPDU subframe within the agreement; the session
	 * stays up until the deauthentication ends it with the station */
	int ampdu;
};

/* Take the radio (interface down and up again, so that the open is
 * recorded too) and open the nl80211 sockets. */
void cs_attach(struct cs_dev *d);
/* Give the radio back its own operations. */
void cs_detach(void);
/* Let the simulation run (beacons of the AP in use, the device's pump,
 * timers). */
void cs_run_ms(int ms);
/* A scan through nl80211 until NEW_SCAN_RESULTS; 0 or -ETIME. */
int cs_scan(void);
/* every channel the card may use, with `n_ssids' names (the last one
 * empty) and NL80211_SCAN_FLAG_* */
int cs_scan_all(int n_ssids, u32 flags);
/* Whether the radio can connect to the AP (its band). */
int cs_can_use(const struct cs_ap *ap);
/* The whole connection to `ap' and its disconnection, with the checks;
 * the firmware validation must stay clean throughout. */
void cs_connection(struct cs_ap *ap);
/* The same with WPA3-Personal: SAE authentication (commit and confirm
 * through nl80211 as wpa_supplicant makes them), MFP required, the
 * integrity group key after the pairwise and group keys.  Only for
 * radios that offer management frame protection (cs_can_sae()). */
void cs_connection_sae(struct cs_ap *ap);

/* Block ack (A-MPDU) agreements the station starts as originator.
 * The AP answers ADDBA requests as set here: accept (the default after
 * cs_attach, as every AP does: the window echoed, at most 64, status
 * success), decline (status 37, request declined) or silent (no
 * answer: the station's response timer ends the session).  With
 * decline or silent, every connection also starts a session on TID 0
 * itself (as a rate control does) and checks that data keeps flowing
 * while the request is pending and after it ends, within
 * ADDBA_RESP_INTERVAL plus a margin, with the TID's TXQ running and no
 * session left. */
enum cs_addba { CS_ADDBA_ACCEPT, CS_ADDBA_DECLINE, CS_ADDBA_SILENT };
void cs_set_addba(enum cs_addba mode);
/* The station sends n IP frames (best effort, TID 0) to the AP of the
 * running connection (from the unit's connected() callback). */
void cs_send_ip(int n);
/* Devices that run the block ack sessions in their firmware
 * (TX_AMPDU_SETUP_IN_HW): a frame the firmware sends on its own (an
 * ADDBA request, a BlockAckReq) goes to the AP; `protected': encrypted
 * by the device under the pairwise key (`frame' carries the 8-byte CCMP
 * header after the MAC header, no MIC).  A frame of the station (taken
 * at the driver's transmit, counted then) that the firmware sent inside
 * an A-MPDU is checked against the AP's agreement as a subframe. */
void cs_fw_tx(const unsigned char *frame, int len, bool protected);
void cs_fw_ampdu_subframe(const unsigned char *hdr, int len);
/* The AP's agreement of a TID in the current connection. */
struct cs_ba {
	int active; /* accepted, not ended (DELBA, deauthentication) */
	unsigned short ssn; /* the ADDBA's starting sequence number */
	unsigned short buf; /* the window the AP accepted */
	unsigned short win_start; /* the AP's window start (moves with
				   * the subframes and with BARs) */
	int ampdu_rx; /* subframes received within the agreement */
	int bar_rx; /* BlockAckReqs */
};
const struct cs_ba *cs_ba(int tid);
/* Since cs_attach: ADDBA requests and DELBAs the AP received, and the
 * block ack rule violations it saw (A-MPDU subframe on a TID without
 * an agreement, a sequence number before the window, a malformed
 * ADDBA/DELBA/BAR); every connection fails on a violation. */
int cs_addba_requests(void);
int cs_delba_rx(void);
int cs_ba_errors(void);
int cs_can_sae(void);
/* Index of the next driver call record, the record log printed. */
int cs_mark(void);
void cs_dump(int from);
/* The driver calls made from `from' on, by kind name ("conf_tx",
 * "sta_state", "set_key", "bss_info_changed", ...). */
int cs_count(int from, const char *kind);
/* Frames the device sent that reached the air, in total. */
extern int cs_air_frames;
/* The station's address on the air (the interface's). */
const unsigned char *cs_sta_addr(void);
/* Optional trace of every recorded driver call (CS_TRACE=1). */
extern int cs_trace;

#endif
