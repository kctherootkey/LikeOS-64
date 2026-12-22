/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_SOCKET_H
#define _SYS_SOCKET_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stddef.h>

// Socket types
#define SOCK_STREAM     1
#define SOCK_DGRAM      2
#define SOCK_RAW        3
/* Reliable datagrams and sequenced packets are not implemented; socket(2)
 * rejects them.  The names exist because software switches on a socket type it
 * was given and needs every case to be nameable -- GLib's GSocket maps its
 * enumeration onto these and does not compile without them. */
#define SOCK_RDM        4
#define SOCK_SEQPACKET  5
/* The obsolete link-layer socket type; socket(2) rejects it. */
#define SOCK_PACKET     10

/*
 * The largest listen(2) backlog this system will honour.
 *
 * 16, which is what the kernel actually enforces -- see the clamps in
 * tcp_listen() and unix_listen().  Not the 128 or 4096 other systems use:
 * a program passing SOMAXCONN means "give me as much queue as you have", and
 * the number should be that rather than an aspiration the kernel silently
 * reduces.
 */
#define SOMAXCONN       16

// Socket type flags
#define SOCK_NONBLOCK   0x0800
#define SOCK_CLOEXEC    0x80000

// Address families
#define AF_UNSPEC       0
#define AF_UNIX         1
#define AF_LOCAL        AF_UNIX
#define AF_INET         2
#define AF_BRIDGE       7   /* names bridge link messages (ifi_family); no sockets */
#define AF_INET6        10
#define AF_NETLINK      16  /* kernel/user messages (netlink) */
#define AF_ROUTE        AF_NETLINK
#define AF_PACKET       17  /* link-layer frames: <netpacket/packet.h> */
#define PF_UNSPEC       AF_UNSPEC
#define PF_UNIX         AF_UNIX
#define PF_LOCAL        AF_LOCAL
#define PF_INET         AF_INET
#define PF_BRIDGE       AF_BRIDGE
#define PF_INET6        AF_INET6
#define PF_NETLINK      AF_NETLINK
#define PF_ROUTE        AF_ROUTE
#define PF_PACKET       AF_PACKET
/* The other address families, with their conventional numbers.  None of them
 * is implemented: socket(2) fails with EAFNOSUPPORT.  They are named so that
 * software which switches over families, or probes for one, compiles. */
#define AF_AX25        3
#define AF_IPX         4
#define AF_APPLETALK   5
#define AF_NETROM      6
#define AF_ATMPVC      8
#define AF_X25         9
#define AF_ROSE        11
#define AF_DECnet      12
#define AF_NETBEUI     13
#define AF_SECURITY    14
#define AF_KEY         15
#define AF_ASH         18
#define AF_ECONET      19
#define AF_ATMSVC      20
#define AF_RDS         21
#define AF_SNA         22
#define AF_IRDA        23
#define AF_PPPOX       24
#define AF_WANPIPE     25
#define AF_LLC         26
#define AF_IB          27
#define AF_MPLS        28
#define AF_CAN         29
#define AF_TIPC        30
#define AF_BLUETOOTH   31
#define AF_IUCV        32
#define AF_RXRPC       33
#define AF_ISDN        34
#define AF_PHONET      35
#define AF_IEEE802154  36
#define AF_CAIF        37
#define AF_ALG         38
#define AF_NFC         39
#define AF_VSOCK       40
#define AF_KCM         41
#define AF_QIPCRTR     42
#define AF_SMC         43
#define AF_XDP         44
#define AF_MCTP        45
#define AF_MAX          46
#define PF_AX25        AF_AX25
#define PF_IPX         AF_IPX
#define PF_APPLETALK   AF_APPLETALK
#define PF_NETROM      AF_NETROM
#define PF_ATMPVC      AF_ATMPVC
#define PF_X25         AF_X25
#define PF_ROSE        AF_ROSE
#define PF_DECnet      AF_DECnet
#define PF_NETBEUI     AF_NETBEUI
#define PF_SECURITY    AF_SECURITY
#define PF_KEY         AF_KEY
#define PF_ASH         AF_ASH
#define PF_ECONET      AF_ECONET
#define PF_ATMSVC      AF_ATMSVC
#define PF_RDS         AF_RDS
#define PF_SNA         AF_SNA
#define PF_IRDA        AF_IRDA
#define PF_PPPOX       AF_PPPOX
#define PF_WANPIPE     AF_WANPIPE
#define PF_LLC         AF_LLC
#define PF_IB          AF_IB
#define PF_MPLS        AF_MPLS
#define PF_CAN         AF_CAN
#define PF_TIPC        AF_TIPC
#define PF_BLUETOOTH   AF_BLUETOOTH
#define PF_IUCV        AF_IUCV
#define PF_RXRPC       AF_RXRPC
#define PF_ISDN        AF_ISDN
#define PF_PHONET      AF_PHONET
#define PF_IEEE802154  AF_IEEE802154
#define PF_CAIF        AF_CAIF
#define PF_ALG         AF_ALG
#define PF_NFC         AF_NFC
#define PF_VSOCK       AF_VSOCK
#define PF_KCM         AF_KCM
#define PF_QIPCRTR     AF_QIPCRTR
#define PF_SMC         AF_SMC
#define PF_XDP         AF_XDP
#define PF_MCTP        AF_MCTP
#define PF_MAX          AF_MAX

// Socket option levels
#define SOL_SOCKET      1
#define SOL_IP          0
#define SOL_TCP         6
#define SOL_UDP         17
#define SOL_PACKET      263
#define SOL_NETLINK     270
#define SOL_IPV6        41
#define SOL_ICMPV6      58
#define SOL_RAW         255
#define SOL_ALG         279 /* AF_ALG: not implemented */
#define SOL_TLS         282 /* kernel TLS: not implemented */

// Socket options (SOL_SOCKET)
#define SO_REUSEADDR    2
#define SO_TYPE         3
#define SO_ERROR        4
#define SO_BROADCAST    6
#define SO_SNDBUF       7
#define SO_RCVBUF       8
#define SO_KEEPALIVE    9
#define SO_OOBINLINE    10
#define SO_LINGER       13
#define SO_REUSEPORT    15
#define SO_PASSCRED     16  /* receive the sender's credentials (SCM_CREDENTIALS) */
#define SO_PEERCRED     17
#define SO_RCVTIMEO     20
#define SO_SNDTIMEO     21
#define SO_BINDTODEVICE 25
/* Classic BPF socket filters: attach a program, remove
 * it, and lock it so neither can happen any more. */
#define SO_ATTACH_FILTER 26
#define SO_DETACH_FILTER 27
#define SO_GET_FILTER   SO_ATTACH_FILTER
#define SO_LOCK_FILTER  44
#define SO_SNDBUFFORCE  32  /* privileged: beyond the system maximum */
#define SO_RCVBUFFORCE  33
#define SO_ACCEPTCONN   30  /* read-only: is this socket listening? */
#define SO_PRIORITY     12
#define SO_RCVLOWAT     18  /* bytes a stream needs queued to poll readable */
#define SO_SNDLOWAT     19  /* read-only (1) */
#define SO_TIMESTAMP    29  /* datagrams carry their receive time (timeval) */
#define SO_TIMESTAMPNS  35  /* ... as a timespec */
#define SO_MARK         36
#define SO_PROTOCOL     38  /* read-only */
#define SO_DOMAIN       39  /* read-only */
#define SO_PEEK_OFF     42
#define SO_MAX_PACING_RATE 47 /* bytes/s cap; setting it turns TCP pacing on */
/* Options this system does not implement: getsockopt()/setsockopt() fail
 * with ENOPROTOOPT. */
#define SO_DEBUG        1
#define SO_DONTROUTE    5
#define SO_NO_CHECK     11
#define SO_PEERSEC      31
#define SO_PASSSEC      34
#define SO_TIMESTAMPING 37
#define SO_RXQ_OVFL     40
#define SO_WIFI_STATUS  41
#define SO_NOFCS        43
#define SO_SELECT_ERR_QUEUE 45
#define SO_BUSY_POLL    46
#define SO_ATTACH_REUSEPORT_CBPF 51
#define SO_ATTACH_REUSEPORT_EBPF 52
#define SO_INCOMING_CPU 49
#define SO_INCOMING_NAPI_ID 56
#define SO_COOKIE       57
#define SO_PEERGROUPS   59
#define SO_ZEROCOPY     60
#define SO_TXTIME       61
#define SO_BINDTOIFINDEX 62
#define SO_PEERPIDFD    77
#define SCM_TIMESTAMPING SO_TIMESTAMPING
#define SCM_TXTIME      SO_TXTIME
#define SCM_WIFI_STATUS SO_WIFI_STATUS

/* SO_TXTIME's argument. */
struct sock_txtime {
	int clockid;            /* clockid_t */
	uint32_t flags;
};

#define SCM_TIMESTAMP   SO_TIMESTAMP
#define SCM_TIMESTAMPNS SO_TIMESTAMPNS

/* What SO_PEERCRED returns on a UNIX socket: who is on the other end.
 *
 * The kernel recorded these when the connection was made; neither side sent
 * them and neither side can forge them.  That is what makes the option an
 * authentication mechanism rather than a courtesy -- it is how a daemon on a
 * UNIX socket decides whether a client may talk to it at all, which is
 * precisely what D-Bus's EXTERNAL mechanism does with it.
 *
 * Read with getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len), where len
 * starts as sizeof(struct ucred).  A socket that was never connected reports
 * ENOTCONN.
 *
 * SCM_CREDENTIALS carries the same three fields as an ancillary message. */
struct ucred {
    int32_t  pid;
    uint32_t uid;
    uint32_t gid;
};

struct linger {
    int l_onoff;
    int l_linger;
};

// Shutdown modes
#define SHUT_RD         0
#define SHUT_WR         1
#define SHUT_RDWR       2

// Message flags
#define MSG_OOB         0x01
#define MSG_PEEK        0x02
#define MSG_DONTROUTE   0x04
#define MSG_CTRUNC      0x08   /* control data was truncated */
#define MSG_TRUNC       0x20   /* datagram was truncated     */
#define MSG_DONTWAIT    0x40
#define MSG_EOR         0x80
#define MSG_WAITALL     0x100
#define MSG_CONFIRM     0x800  /* the peer answered (a hint; accepted, unused) */
#define MSG_ERRQUEUE    0x2000 /* read the socket's error queue */
#define MSG_NOSIGNAL    0x4000
#define MSG_MORE        0x8000
#define MSG_WAITFORONE  0x10000 /* recvmmsg: wait for the first only */
#define MSG_CMSG_CLOEXEC 0x40000000

typedef uint32_t socklen_t;
typedef uint16_t sa_family_t;

struct sockaddr {
    sa_family_t sa_family;
    char sa_data[14];
};

/* Generic socket-address container large enough to hold any AF. */
struct sockaddr_storage {
    sa_family_t ss_family;
    char        __ss_pad1[6];
    long        __ss_align;
    char        __ss_pad2[112];
};

// Scatter/gather I/O
#ifndef _STRUCT_IOVEC_DEFINED
#define _STRUCT_IOVEC_DEFINED
struct iovec {
    void*  iov_base;
    size_t iov_len;
};
#endif

struct msghdr {
    void*         msg_name;
    socklen_t     msg_namelen;
    struct iovec* msg_iov;
    size_t        msg_iovlen;
    void*         msg_control;
    size_t        msg_controllen;
    int           msg_flags;
};

// Ancillary data records — RFC 2292 §4.2.
struct cmsghdr {
    socklen_t cmsg_len;
    int       cmsg_level;
    int       cmsg_type;
};

#define CMSG_ALIGN(n)   (((n) + sizeof(long) - 1) & ~(sizeof(long) - 1))
#define CMSG_LEN(l)     (CMSG_ALIGN(sizeof(struct cmsghdr)) + (l))
#define CMSG_SPACE(l)   (CMSG_ALIGN(sizeof(struct cmsghdr)) + CMSG_ALIGN(l))
#define CMSG_FIRSTHDR(m) \
    ((m)->msg_controllen >= sizeof(struct cmsghdr) \
        ? (struct cmsghdr*)(m)->msg_control : (struct cmsghdr*)0)

/* CMSG_DATA and CMSG_NXTHDR step through the control buffer, so they are
 * functions here rather than pointer arithmetic expanded into the caller:
 * the caller's compiler then has no raw buffer arithmetic of its own to
 * check (C++ built with -Wunsafe-buffer-usage, as Chromium is), the same as
 * with the other C libraries.  CMSG_NXTHDR returns NULL at the end of the
 * buffer and for a record whose cmsg_len is shorter than its header, which
 * could otherwise never advance.  Both take a const or a non-const record,
 * as the macros did. */
static __inline__ unsigned char *__cmsg_data(const struct cmsghdr *__c)
{
    return (unsigned char *)(uintptr_t)__c + CMSG_ALIGN(sizeof(struct cmsghdr));
}

static __inline__ struct cmsghdr *__cmsg_nxthdr(const struct msghdr *__m,
                                                const struct cmsghdr *__c)
{
    unsigned char *__at = (unsigned char *)(uintptr_t)__c;
    ptrdiff_t __room =
        (unsigned char *)__m->msg_control + __m->msg_controllen - __at;
    size_t __step = CMSG_ALIGN((size_t)__c->cmsg_len);

    if (__c->cmsg_len < sizeof(struct cmsghdr) || __room < 0 ||
        (size_t)__room < __step + sizeof(struct cmsghdr))
        return (struct cmsghdr *)0;
    return (struct cmsghdr *)(__at + __step);
}

#define CMSG_DATA(c)      __cmsg_data(c)
#define CMSG_NXTHDR(m, c) __cmsg_nxthdr((m), (c))

/* Ancillary message types (SOL_SOCKET) */
#define SCM_RIGHTS      0x01
#define SCM_CREDENTIALS 0x02

/* One message of sendmmsg()/recvmmsg(), and how many bytes it carried. */
struct mmsghdr {
    struct msghdr msg_hdr;
    unsigned int  msg_len;
};

// Socket syscall wrappers
int socket(int domain, int type, int protocol);
int socketpair(int domain, int type, int protocol, int sv[2]);
int bind(int sockfd, const struct sockaddr *addr, socklen_t addrlen);
int listen(int sockfd, int backlog);
int accept(int sockfd, struct sockaddr *addr, socklen_t *addrlen);
int accept4(int sockfd, struct sockaddr *addr, socklen_t *addrlen, int flags);
int connect(int sockfd, const struct sockaddr *addr, socklen_t addrlen);
ssize_t sendto(int sockfd, const void *buf, size_t len, int flags,
               const struct sockaddr *dest_addr, socklen_t addrlen);
ssize_t recvfrom(int sockfd, void *buf, size_t len, int flags,
                 struct sockaddr *src_addr, socklen_t *addrlen);
ssize_t send(int sockfd, const void *buf, size_t len, int flags);
ssize_t recv(int sockfd, void *buf, size_t len, int flags);
ssize_t sendmsg(int sockfd, const struct msghdr *msg, int flags);
ssize_t recvmsg(int sockfd, struct msghdr *msg, int flags);
struct timespec;
int sendmmsg(int sockfd, struct mmsghdr *msgvec, unsigned int vlen, int flags);
int recvmmsg(int sockfd, struct mmsghdr *msgvec, unsigned int vlen, int flags,
             struct timespec *timeout);
ssize_t sendfile(int out_fd, int in_fd, int64_t *offset, size_t count);
int shutdown(int sockfd, int how);
int setsockopt(int sockfd, int level, int optname,
               const void *optval, socklen_t optlen);
int getsockopt(int sockfd, int level, int optname,
               void *optval, socklen_t *optlen);
int getpeername(int sockfd, struct sockaddr *addr, socklen_t *addrlen);
int getsockname(int sockfd, struct sockaddr *addr, socklen_t *addrlen);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_SOCKET_H */
