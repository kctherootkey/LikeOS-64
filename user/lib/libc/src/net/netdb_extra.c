// Implements RFC 3493 / 4.4BSD address arithmetic helpers, getprotoby*,
// if_nametoindex / if_indextoname / if_nameindex, and parsers for
// /etc/protocols and /etc/resolv.conf.
//
// Implementation strategy:
//   - inet_network/makeaddr/lnaof/netof use classful boundaries (8/16/24-bit)
//     selected from the high bits of the address per RFC 791 §3.2.
//   - getprotobyname/number reads /etc/protocols if present, else falls back
//     to a tiny built-in table covering the protocols we actually transport.
//   - if_* helpers use ifconfig-style ioctl on a SOCK_DGRAM probe socket;
//     if_nameindex() returns a malloc'd list (if_freenameindex() frees it).
//
// All returned pointers are owned by the libc and overwritten on the next
// call (POSIX-2008 §3.2 «Concept»: getprotobyname not thread-safe).
//
// Copyright (C) 2026 The LikeOS Project

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netdb.h>
#include <net/if.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdint.h>
#include <errno.h>

// ===== inet_network / inet_makeaddr / inet_lnaof / inet_netof =====

in_addr_t inet_network(const char *cp)
{
	// Like inet_addr() but result is in HOST byte order, and trailing parts
	// collapse (e.g. "10.1" -> 0x0A000001).
	if (!cp)
		return (in_addr_t)-1;
	uint32_t parts[4] = { 0, 0, 0, 0 };
	int n = 0, digits = 0;
	while (*cp && n < 4) {
		if (*cp >= '0' && *cp <= '9') {
			parts[n] = parts[n] * 10 + (uint32_t)(*cp - '0');
			digits = 1;
		} else if (*cp == '.' && digits) {
			n++;
			digits = 0;
		} else {
			return (in_addr_t)-1;
		}
		cp++;
	}
	if (digits)
		n++;
	uint32_t out = 0;
	switch (n) {
	case 1:
		out = parts[0];
		break;
	case 2:
		out = (parts[0] << 24) | (parts[1] & 0xFFFFFF);
		break;
	case 3:
		out = (parts[0] << 24) | ((parts[1] & 0xFF) << 16) |
		      (parts[2] & 0xFFFF);
		break;
	case 4:
		out = (parts[0] << 24) | ((parts[1] & 0xFF) << 16) |
		      ((parts[2] & 0xFF) << 8) | (parts[3] & 0xFF);
		break;
	default:
		return (in_addr_t)-1;
	}
	return out;
}

static int classful_shift(uint32_t net)
{
	// Returns the shift to apply for "host portion" given a classful net.
	if ((net & 0x80000000U) == 0)
		return 24; // class A
	if ((net & 0xC0000000U) == 0x80000000U)
		return 16; // class B
	return 8; // class C/D/E
}

struct in_addr inet_makeaddr(in_addr_t net, in_addr_t host)
{
	struct in_addr a;
	int s = classful_shift(net << (32 - classful_shift(net))); // simplified
	// Use bit width inferred from net's magnitude:
	int width;
	if (net < 0x100)
		width = 24; // A: 8-bit net
	else if (net < 0x10000)
		width = 16; // B: 16-bit net
	else
		width = 8; // C: 24-bit net
	(void)s;
	a.s_addr = htonl((net << width) | (host & ((1U << width) - 1)));
	return a;
}

in_addr_t inet_lnaof(struct in_addr in)
{
	uint32_t a = ntohl(in.s_addr);
	int sh = classful_shift(a);
	return a & ((1U << sh) - 1);
}

in_addr_t inet_netof(struct in_addr in)
{
	uint32_t a = ntohl(in.s_addr);
	int sh = classful_shift(a);
	return a >> sh;
}

// ===== getprotoby* =====

static struct protoent g_pe;
static char g_pe_name[32];
static char *g_pe_aliases[1] = { 0 };

static const struct {
	const char *n;
	int p;
} g_proto_fallback[] = { { "ip", 0 },  { "icmp", 1 }, { "igmp", 2 },
			 { "tcp", 6 }, { "udp", 17 }, { "raw", 255 },
			 { 0, 0 } };

static int parse_protocols_line(char *line, char *name_out, size_t name_sz,
				int *num_out)
{
	// Format: name  number  [aliases...]   # comment
	char *p = line;
	while (*p == ' ' || *p == '\t')
		p++;
	if (*p == '#' || *p == '\n' || *p == 0)
		return 0;
	char *name = p;
	while (*p && *p != ' ' && *p != '\t' && *p != '\n')
		p++;
	if (!*p)
		return 0;
	*p++ = 0;
	while (*p == ' ' || *p == '\t')
		p++;
	char *num = p;
	while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '#')
		p++;
	*p = 0;
	int n = atoi(num);
	if (n < 0 || n > 255)
		return 0;
	size_t nl = strlen(name);
	if (nl >= name_sz)
		nl = name_sz - 1;
	for (size_t i = 0; i < nl; i++)
		name_out[i] = name[i];
	name_out[nl] = 0;
	*num_out = n;
	return 1;
}

static struct protoent *lookup_protocols(const char *match_name, int match_num)
{
	FILE *f = fopen("/etc/protocols", "r");
	if (f) {
		char line[160];
		while (fgets(line, sizeof(line), f)) {
			char nm[32];
			int n;
			if (!parse_protocols_line(line, nm, sizeof(nm), &n))
				continue;
			int hit = 0;
			if (match_name && strcmp(nm, match_name) == 0)
				hit = 1;
			if (!match_name && n == match_num)
				hit = 1;
			if (hit) {
				strncpy(g_pe_name, nm, sizeof(g_pe_name) - 1);
				g_pe_name[sizeof(g_pe_name) - 1] = 0;
				g_pe.p_name = g_pe_name;
				g_pe.p_aliases = g_pe_aliases;
				g_pe.p_proto = n;
				fclose(f);
				return &g_pe;
			}
		}
		fclose(f);
	}
	for (int i = 0; g_proto_fallback[i].n; i++) {
		if (match_name &&
		    strcmp(g_proto_fallback[i].n, match_name) == 0) {
			strncpy(g_pe_name, g_proto_fallback[i].n,
				sizeof(g_pe_name) - 1);
			g_pe_name[sizeof(g_pe_name) - 1] = 0;
			g_pe.p_name = g_pe_name;
			g_pe.p_aliases = g_pe_aliases;
			g_pe.p_proto = g_proto_fallback[i].p;
			return &g_pe;
		}
		if (!match_name && g_proto_fallback[i].p == match_num) {
			strncpy(g_pe_name, g_proto_fallback[i].n,
				sizeof(g_pe_name) - 1);
			g_pe_name[sizeof(g_pe_name) - 1] = 0;
			g_pe.p_name = g_pe_name;
			g_pe.p_aliases = g_pe_aliases;
			g_pe.p_proto = g_proto_fallback[i].p;
			return &g_pe;
		}
	}
	return 0;
}

struct protoent *getprotobyname(const char *name)
{
	if (!name)
		return 0;
	return lookup_protocols(name, -1);
}
struct protoent *getprotobynumber(int proto)
{
	return lookup_protocols(0, proto);
}
void setprotoent(int stayopen)
{
	(void)stayopen;
}
void endprotoent(void)
{
}

// ===== if_nametoindex / if_indextoname / if_nameindex =====

unsigned int if_nametoindex(const char *ifname)
{
	if (!ifname)
		return 0;
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0)
		return 0;
	struct ifreq ifr;
	memset(&ifr, 0, sizeof(ifr));
	strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
	int r = ioctl(s, SIOCGIFINDEX, &ifr);
	close(s);
	if (r < 0)
		return 0;
	return (unsigned int)ifr.ifr_ifindex;
}

char *if_indextoname(unsigned int ifindex, char *ifname)
{
	// One SIOCGIFNAME for the index itself: interface indices are handed
	// out in increasing order and are never reused, so they are not
	// bounded by the number of interfaces.
	if (!ifname || ifindex == 0 || ifindex > (unsigned int)INT32_MAX) {
		errno = ENXIO;
		return 0;
	}
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0)
		return 0;
	struct ifreq ifr;
	memset(&ifr, 0, sizeof(ifr));
	ifr.ifr_ifindex = (int)ifindex;
	int r = ioctl(s, SIOCGIFNAME, &ifr);
	int err = errno;
	close(s);
	if (r < 0) {
		errno = (err == ENODEV) ? ENXIO : err;
		return 0;
	}
	memcpy(ifname, ifr.ifr_name, IFNAMSIZ);
	ifname[IFNAMSIZ - 1] = 0;
	return ifname;
}

// The interface list: SIOCGIFCONF for the names (every interface, the
// loopback first), SIOCGIFINDEX for each index.  One allocation holds the
// array, its terminating {0, NULL} entry and the names, so
// if_freenameindex() is a single free().
struct if_nameindex *if_nameindex(void)
{
	int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
	if (s < 0)
		return 0;

	struct ifconf ifc;
	struct ifreq *reqs = 0;
	int n = 0;
	for (int room = 16; ; room *= 2) {
		if (room > 4096) {
			errno = ENOBUFS;
			goto fail;
		}
		struct ifreq *nr = realloc(reqs, (size_t)room * sizeof(*nr));
		if (!nr) {
			errno = ENOMEM;
			goto fail;
		}
		reqs = nr;
		memset(&ifc, 0, sizeof(ifc));
		ifc.ifc_len = room * (int)sizeof(struct ifreq);
		ifc.ifc_req = reqs;
		if (ioctl(s, SIOCGIFCONF, &ifc) < 0)
			goto fail;
		// A full buffer may have been cut short; a larger length is the
		// size the list needs.  Either way: ask again with more room.
		if (ifc.ifc_len < room * (int)sizeof(struct ifreq)) {
			n = ifc.ifc_len / (int)sizeof(struct ifreq);
			break;
		}
	}

	size_t size = (size_t)(n + 1) * sizeof(struct if_nameindex) +
		      (size_t)n * IFNAMSIZ;
	struct if_nameindex *list = malloc(size);
	if (!list) {
		errno = ENOMEM;
		goto fail;
	}
	char *names = (char *)(list + n + 1);
	int k = 0;
	for (int i = 0; i < n; i++) {
		struct ifreq ifr;
		memset(&ifr, 0, sizeof(ifr));
		memcpy(ifr.ifr_name, reqs[i].ifr_name, IFNAMSIZ);
		ifr.ifr_name[IFNAMSIZ - 1] = 0;
		// Gone since the list was taken: leave it out.
		if (ioctl(s, SIOCGIFINDEX, &ifr) < 0 || ifr.ifr_ifindex <= 0)
			continue;
		char *nm = names + (size_t)k * IFNAMSIZ;
		memcpy(nm, reqs[i].ifr_name, IFNAMSIZ);
		nm[IFNAMSIZ - 1] = 0;
		list[k].if_index = (unsigned int)ifr.ifr_ifindex;
		list[k].if_name = nm;
		k++;
	}
	list[k].if_index = 0;
	list[k].if_name = 0;
	free(reqs);
	close(s);
	return list;

fail:;
	int err = errno;
	free(reqs);
	close(s);
	errno = err;
	return 0;
}

void if_freenameindex(struct if_nameindex *ptr)
{
	free(ptr);
}

/* res_init() moved to net/resolv.c, where the rest of the resolver now lives.
 * It keeps this file's behaviour -- programming the kernel resolver from
 * /etc/resolv.conf and returning how many servers it installed -- and
 * additionally fills in the _res state that res_query() and friends read.
 */
