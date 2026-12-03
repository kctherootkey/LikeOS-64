/* Host test of the Qualcomm buses (host/test-wifi.sh ath1x): the fake
 * remote router node of a1x_t_bus.c, for the tests that talk to the
 * kernel side as a firmware would.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef HOST_WIFI_A1X_BUS_H
#define HOST_WIFI_A1X_BUS_H

/* A router packet the kernel sent to the remote. */
struct a1xt_pkt {
	u32 type, src_node, src_port, dst_node, dst_port, confirm_rx, len;
	u8 data[8192];
};

/* Register the remote endpoint (node id `node', learned by the router
 * from the remote's packets); close unregisters it. */
void a1xt_rt_open(u32 node);
void a1xt_rt_close(void);
/* Packets from the remote: raw bytes, one v1 packet, a control packet
 * (cmd, server service/instance/node/port or client node/port). */
int a1xt_rt_post_raw(const void *data, size_t len);
int a1xt_rt_post(u32 type, u32 src_port, u32 dst_node, u32 dst_port,
		 const void *payload, u32 len, bool confirm);
int a1xt_rt_ctrl(u32 cmd, u32 a, u32 b, u32 c, u32 d);
/* The next packet to the remote / the next one of `type'; -ETIME. */
int a1xt_rt_next(struct a1xt_pkt *p, int ms);
int a1xt_rt_expect(struct a1xt_pkt *p, u32 type, int ms);
void a1xt_rt_drain(void);
/* Answer confirm_rx packets with RESUME_TX automatically (default off). */
void a1xt_rt_auto_resume(bool on);

#endif /* HOST_WIFI_A1X_BUS_H */
