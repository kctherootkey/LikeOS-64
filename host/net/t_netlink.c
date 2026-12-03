/* Tests of netlink (AF_NETLINK, generic netlink, rtnetlink), the device
 * registry, packet sockets (AF_PACKET) and classic BPF: the group
 * "netlink" (host/test-net.sh netlink).
 *
 * The probes run inside the instances (host/net/kt_netlink.c, called as
 * n0_kt_* / n1_kt_*); the EAPOL test sends a frame from one instance's
 * packet socket over the simulated wire to the other's.
 *
 * Copyright (C) 2026 The LikeOS Project */
#include "tests.h"
#include <stdlib.h>
#include <string.h>

extern char n0_kt_msg[256];
extern char n1_kt_msg[256];
int n0_kt_nl_attr_policy(void);
int n0_kt_nl_attr_build(void);
int n0_kt_nl_attr_fuzz(unsigned iters);
int n0_kt_nl_getlink(void);
int n0_kt_nl_errors(void);
int n0_kt_nl_perm(void);
int n0_kt_nl_multicast(void);
int n0_kt_nl_operstate(void);
int n0_kt_nl_addr_route(void);
int n0_kt_netdev_register(void);
int n0_kt_inetaddr_notify(void);
int n0_kt_genl_ctrl(void);
int n0_kt_genl_family(void);
int n0_kt_packet(void);
int n0_kt_packet_lo(void);
int n0_kt_packet_mc(void);
int n0_kt_bpf(void);
int n0_kt_bpf_fuzz(unsigned iters);
int n0_kt_pk_eapol_open(void);
int n1_kt_pk_eapol_open(void);
int n0_kt_pk_eapol_send(const unsigned char *to_mac);
int n1_kt_pk_eapol_check(const unsigned char *from_mac);

#define KRUN(call)                                                       \
	do {                                                             \
		int line_ = (call);                                      \
		CHECK(line_ == 0, "%s: kt_netlink.c:%d: %s", #call, line_, \
		      n0_kt_msg);                                        \
	} while (0)

static int t_attr_policy(void)
{
	KRUN(n0_kt_nl_attr_policy());
	return 0;
}

static int t_attr_build(void)
{
	KRUN(n0_kt_nl_attr_build());
	return 0;
}

static int t_attr_fuzz(void)
{
	KRUN(n0_kt_nl_attr_fuzz(200000));
	return 0;
}

static int t_getlink(void)
{
	KRUN(n0_kt_nl_getlink());
	return 0;
}

static int t_errors(void)
{
	KRUN(n0_kt_nl_errors());
	return 0;
}

static int t_perm(void)
{
	KRUN(n0_kt_nl_perm());
	return 0;
}

static int t_multicast(void)
{
	KRUN(n0_kt_nl_multicast());
	return 0;
}

static int t_operstate(void)
{
	KRUN(n0_kt_nl_operstate());
	return 0;
}

static int t_addr_route(void)
{
	KRUN(n0_kt_nl_addr_route());
	return 0;
}

static int t_netdev(void)
{
	KRUN(n0_kt_netdev_register());
	return 0;
}

static int t_inetaddr(void)
{
	KRUN(n0_kt_inetaddr_notify());
	return 0;
}

static int t_genl_ctrl(void)
{
	KRUN(n0_kt_genl_ctrl());
	return 0;
}

static int t_genl_family(void)
{
	KRUN(n0_kt_genl_family());
	return 0;
}

static int t_packet(void)
{
	KRUN(n0_kt_packet());
	return 0;
}

static int t_packet_lo(void)
{
	KRUN(n0_kt_packet_lo());
	return 0;
}

static int t_packet_mc(void)
{
	KRUN(n0_kt_packet_mc());
	return 0;
}

static int t_bpf(void)
{
	KRUN(n0_kt_bpf());
	return 0;
}

static int t_bpf_fuzz(void)
{
	KRUN(n0_kt_bpf_fuzz(200000));
	return 0;
}

static int t_eapol_wire(void)
{
	unsigned char m0[6], m1[6];
	int line;

	inst_mac(0, m0);
	inst_mac(1, m1);
	KRUN(n0_kt_pk_eapol_open());
	line = n1_kt_pk_eapol_open();
	CHECK(line == 0, "n1 open: %d %s", line, n1_kt_msg);
	KRUN(n0_kt_pk_eapol_send(m1));
	sim_run_for(100 * MS);
	line = n1_kt_pk_eapol_check(m0);
	CHECK(line == 0, "n1 check: kt_netlink.c:%d: %s", line, n1_kt_msg);
	return 0;
}

#define T(n, f, ...) { .name = n, .group = "netlink", .fn = f, __VA_ARGS__ }
const struct test tests_netlink[] = {
	T("nl-attr-policy", t_attr_policy, .ninst = 1),
	T("nl-attr-build", t_attr_build, .ninst = 1),
	T("nl-attr-fuzz", t_attr_fuzz, .ninst = 1),
	T("nl-route-getlink", t_getlink, .ninst = 1),
	T("nl-errors-acks", t_errors, .ninst = 1),
	T("nl-permissions", t_perm, .ninst = 1),
	T("nl-multicast-enobufs", t_multicast, .ninst = 1),
	T("nl-operstate", t_operstate, .ninst = 1),
	T("nl-addr-route-metric", t_addr_route, .ninst = 1),
	T("netdev-register", t_netdev, .ninst = 1),
	T("inetaddr-notify", t_inetaddr, .ninst = 1),
	T("genl-ctrl", t_genl_ctrl, .ninst = 1),
	T("genl-family-dump", t_genl_family, .ninst = 1),
	T("packet-socket", t_packet, .ninst = 1),
	T("packet-loopback", t_packet_lo, .ninst = 1),
	T("packet-membership", t_packet_mc, .ninst = 1),
	T("packet-eapol-wire", t_eapol_wire),
	T("bpf-classic", t_bpf, .ninst = 1),
	T("bpf-fuzz", t_bpf_fuzz, .ninst = 1),
	{ 0 }
};
