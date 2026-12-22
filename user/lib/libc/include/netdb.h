/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _NETDB_H
#define _NETDB_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>
#include <sys/socket.h>
#include <netinet/in.h>

/* NET_GETINFO sub-commands */
#define NET_GET_ARP_TABLE     1
#define NET_GET_ROUTE_TABLE   2
#define NET_GET_TCP_CONNS     3
#define NET_GET_UDP_SOCKS     4
#define NET_GET_IFACE_INFO    5
#define NET_DNS_QUERY         6
#define NET_GET_STATS         7

/* DHCP_CONTROL sub-commands — must match kernel kernel/ke/syscall.h */
#define DHCP_CMD_DISCOVER     1
#define DHCP_CMD_RELEASE      2
#define DHCP_CMD_RENEW        3
#define DHCP_CMD_STATUS       4
#define DHCP_CMD_REBIND       5

/* RAW_SEND sub-commands */
#define RAW_SEND_ICMP_ECHO    1
#define RAW_SEND_ARP_REQUEST  2

/* RAW_RECV sub-commands */
#define RAW_RECV_ICMP_REPLY   1
#define RAW_RECV_ARP_REPLY    2

/* ICMP types returned through RAW_RECV_ICMP_REPLY */
#define ICMP_ECHO_REPLY       0
#define ICMP_DEST_UNREACH     3
#define ICMP_TIME_EXCEEDED    11

/* Info structures for NET_GETINFO — must match kernel kernel/net/net.h */
typedef struct {
    uint32_t ip;
    uint8_t  mac[6];
    uint8_t  valid;
    uint8_t  pad;
} net_arp_info_t;

typedef struct {
    uint32_t dst_net;
    uint32_t netmask;
    uint32_t gateway;
    uint16_t flags;
    uint16_t metric;
    char     dev_name[16];
} net_route_info_t;

typedef struct {
    uint32_t local_ip;
    uint16_t local_port;
    uint32_t remote_ip;
    uint16_t remote_port;
    int      state;
    uint32_t rx_queue;
    uint32_t tx_queue;
} net_tcp_info_t;

typedef struct {
    uint32_t local_ip;
    uint16_t local_port;
    uint32_t remote_ip;
    uint16_t remote_port;
    uint32_t rx_queue;
} net_udp_info_t;

typedef struct {
    char     name[16];
    uint8_t  mac[6];
    uint16_t mtu;
    uint32_t ip_addr;
    uint32_t netmask;
    uint32_t gateway;
    uint32_t dns_server;
    uint16_t flags;
    uint16_t pad;
    uint64_t rx_packets;
    uint64_t tx_packets;
    uint64_t rx_bytes;
    uint64_t tx_bytes;
    uint64_t rx_errors;
    uint64_t tx_errors;
    uint64_t rx_dropped;
} net_iface_info_t;

/* Aggregate protocol counters — must match kernel net_stats_info in
 * kernel/net/net.h */
typedef struct {
    uint64_t ip_in_receives;
    uint64_t ip_in_hdr_errors;
    uint64_t ip_in_delivers;
    uint64_t ip_out_requests;
    uint64_t tcp_active_opens;
    uint64_t tcp_passive_opens;
    uint64_t tcp_attempt_fails;
    uint64_t tcp_estab_resets;
    uint64_t tcp_in_segs;
    uint64_t tcp_out_segs;
    uint64_t tcp_retrans_segs;
    uint64_t tcp_in_errs;
    uint64_t tcp_out_rsts;
    uint64_t tcp_paws_drop;
    uint64_t tcp_oow_seq_drop;
    uint64_t tcp_challenge_ack;
    uint64_t tcp_ooo_queue_full;
    uint64_t tcp_ooo_oversize_drop;
    uint64_t tcp_ooo_fin_refused;
    uint64_t tcp_acceptq_full;
    uint64_t tcp_listener_gone_rst;
    uint64_t tcp_rst_data_loss;
    uint64_t tcp_conn_table_full;
    uint64_t tcp_backlog_drop;
    uint64_t tcp_persist_probes;
    uint64_t tcp_syncookie_sent;
    uint64_t tcp_syncookie_recv;
    uint64_t tcp_syncookie_fail;
    uint64_t tcp_tw_created;
    uint64_t tcp_tw_reused;
    uint64_t tcp_tw_killed;
    uint64_t udp_in_datagrams;
    uint64_t udp_out_datagrams;
    uint64_t udp_no_ports;
    uint64_t udp_rcvbuf_errors;
    uint64_t skb_alloc_fail;
} net_stats_info_t;

typedef struct __attribute__((packed)) {
    uint32_t src_ip;
    uint8_t type;
    uint8_t code;
    uint16_t seq;
    uint64_t rtt_us;
    uint8_t ttl;
    uint8_t reserved[7];
} icmp_reply_t;

/* ARP reply result - 6 bytes MAC */
typedef struct {
    uint8_t mac[6];
} arp_reply_t;

/* DNS resolve syscall wrapper - returns IP in host byte order */
int dns_resolve(const char *hostname, uint32_t *ip_out);

/* Reverse DNS lookup (PTR) - ip_nbo is IP in network byte order */
int dns_resolve_reverse(uint32_t ip_nbo, char *out, int maxlen);

/* LikeOS extension: install a recursive resolver. ifname=NULL or empty
 * applies to every interface (and loopback). ip_nbo in network byte order;
 * 0 clears. Used by the libc /etc/resolv.conf reader. */
int set_dns_server(const char *ifname, uint32_t ip_nbo);

/* Read /etc/resolv.conf and program every nameserver line into the
 * kernel via set_dns_server.  Returns the number of nameservers
 * installed (0 if file absent or empty), or -1/errno on hard error. */
int res_init(void);

/* Raw DNS query - returns raw DNS response for userland parsing */
#define DNS_TYPE_A      1
#define DNS_TYPE_PTR    12
#define DNS_TYPE_CNAME  5
#define DNS_CLASS_IN    1

typedef struct {
    char     name[256];       /* Query name (input) */
    uint16_t qtype;           /* Query type: DNS_TYPE_A, DNS_TYPE_PTR (input) */
    uint16_t pad;
    int      response_len;    /* Response length (output, -1 on error) */
    uint8_t  response[512];   /* Raw DNS response (output) */
} dns_query_buf_t;

int dns_query(dns_query_buf_t *buf);

/* Network info syscall wrappers */
int net_getinfo(int subcmd, void *buf, int max_entries);
int dhcp_control(int subcmd);
/* LikeOS extension: the same for the interface with index `ifindex'
 * (0: the default device).  -1/EOPNOTSUPP for a wireless interface. */
int dhcp_control_if(int subcmd, int ifindex);
int raw_send(int subcmd, uint32_t dst, uint32_t id_seq, uint32_t ttl);
int raw_recv(int subcmd, void *result, uint32_t param, uint64_t timeout_ms);

/* Simplified gethostbyname-style structure */
struct hostent {
    char  *h_name;
    char **h_aliases;
    int    h_addrtype;
    int    h_length;
    char **h_addr_list;
};

#define h_addr h_addr_list[0]

/* Error codes */
#define NETDB_INTERNAL  -1  /* see errno */
#define NETDB_SUCCESS   0
#define HOST_NOT_FOUND  1
#define TRY_AGAIN       2
#define NO_RECOVERY     3
#define NO_DATA         4
#define NO_ADDRESS      NO_DATA

/* RFC 3493 getaddrinfo. */
struct addrinfo {
    int               ai_flags;
    int               ai_family;
    int               ai_socktype;
    int               ai_protocol;
    socklen_t         ai_addrlen;
    struct sockaddr  *ai_addr;
    char             *ai_canonname;
    struct addrinfo  *ai_next;
};

#define AI_PASSIVE      0x0001
#define AI_CANONNAME    0x0002
#define AI_NUMERICHOST  0x0004
#define AI_NUMERICSERV  0x0400
#define AI_V4MAPPED     0x0008
#define AI_ALL          0x0010
#define AI_ADDRCONFIG   0x0020

#define EAI_BADFLAGS    -1
#define EAI_NONAME      -2
#define EAI_AGAIN       -3
#define EAI_FAIL        -4
#define EAI_NODATA      -5  /* the name has no address of the asked family */
#define EAI_FAMILY      -6
#define EAI_SOCKTYPE    -7
#define EAI_SERVICE     -8
#define EAI_ADDRFAMILY  -9  /* the host has no address in that family */
#define EAI_MEMORY      -10
#define EAI_SYSTEM      -11
#define EAI_OVERFLOW    -12

#define NI_MAXHOST      1025
#define NI_MAXSERV      32
#define NI_NUMERICHOST  1
#define NI_NUMERICSERV  2
#define NI_NOFQDN       4
#define NI_NAMEREQD     8
#define NI_DGRAM        16

int         getaddrinfo(const char *node, const char *service,
                        const struct addrinfo *hints, struct addrinfo **res);
void        freeaddrinfo(struct addrinfo *res);
const char *gai_strerror(int errcode);
int         getnameinfo(const struct sockaddr *sa, socklen_t salen,
                        char *host, socklen_t hostlen,
                        char *serv, socklen_t servlen, int flags);

struct hostent *gethostbyname(const char *name);
/* gethostbyname() for one address family: AF_INET resolves as
 * gethostbyname() does; AF_INET6 finds nothing (the network stack is IPv4
 * only: h_errno NO_DATA); any other family is EAFNOSUPPORT (h_errno
 * NETDB_INTERNAL). */
struct hostent *gethostbyname2(const char *name, int af);
struct hostent *gethostbyaddr(const void *addr, socklen_t len, int type);

struct servent {
    char  *s_name;
    char **s_aliases;
    int    s_port;
    char  *s_proto;
};

struct servent *getservbyname(const char *name, const char *proto);
struct servent *getservbyport(int port, const char *proto);

struct protoent {
    char  *p_name;
    char **p_aliases;
    int    p_proto;
};

struct protoent *getprotobyname(const char *name);
struct protoent *getprotobynumber(int proto);
void             setprotoent(int stayopen);
void             endprotoent(void);

/* Thread-unsafe h_errno variable set by gethostbyname() etc. */
extern int h_errno;

/* herror / hstrerror for compatibility with resolv-using code */
void        herror(const char *s);
const char *hstrerror(int err);

#ifdef __cplusplus
}
#endif

#endif /* _NETDB_H */
