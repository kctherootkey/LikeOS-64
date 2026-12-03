/*
 * LikeOS wireless compat layer -- kernel-internal sockets (net/sock.h).
 *
 * A small socket layer for in-kernel users only: a protocol family is
 * registered with sock_register() and reached through sock_create_kern()
 * and the kernel_*() calls (kernel_sendmsg, kernel_recvmsg, kernel_bind,
 * kernel_connect, kernel_getsockname, sock_release).  Nothing here is
 * visible to user space: the socket system calls (kernel/net/socket.c)
 * never see these families.  The one user is the Qualcomm IPC router
 * (ath/qrtr: AF_QIPCRTR) with its name service and the QMI helpers on top
 * of it.
 *
 * What a family implementation gets (the conventional names):
 *   - struct sock with the receive queue, the callbacks (sk_data_ready,
 *     sk_error_report, sk_state_change), sk_err, sk_state, sk_shutdown,
 *     the socket flags (SOCK_ZAPPED, SOCK_DEAD), the owner lock
 *     (lock_sock/release_sock: a mutex, may sleep), sk_callback_lock and
 *     the use count (sock_hold/sock_put);
 *   - receive accounting: sock_queue_rcv_skb() charges skb->truesize to
 *     sk_rmem_alloc and refuses when sk_rcvbuf is reached; the skb's
 *     destructor gives it back;
 *   - send ownership: skb_set_owner_w() charges sk_wmem_alloc, which keeps
 *     the struct sock allocated while such skbs exist (sk_free() frees it
 *     when the last one is gone);
 *   - skb_recv_datagram(): a pending error first (returned once), then the
 *     queue, then -EAGAIN (MSG_DONTWAIT) or a wait for data/error/shutdown.
 *
 * The message helpers walk the msghdr's msg_iov array (kernel_sendmsg/
 * kernel_recvmsg point it at the caller's kvec array).  They do not
 * advance: a family copies a message with one call, as the router does.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#ifndef WL_NET_SOCK_H
#define WL_NET_SOCK_H

#include <wl/compat.h>
#include <wl/wait.h>
#include <wl/wireless-config.h>

/* The socket error numbers (conventional values), for builds whose
 * errno set lacks them. */
#ifndef EPIPE
#define EPIPE 32
#endif
#ifndef ENOTSOCK
#define ENOTSOCK 88
#endif
#ifndef EPROTOTYPE
#define EPROTOTYPE 91
#endif
#ifndef EAFNOSUPPORT
#define EAFNOSUPPORT 97
#endif
#ifndef EADDRINUSE
#define EADDRINUSE 98
#endif

struct net;
struct sock;
struct socket;
struct module;

struct kvec {
	void *iov_base;
	size_t iov_len;
};

/* A socket address of any size (the bind/connect argument type). */
struct sockaddr_unsized {
	sa_family_t sa_family;
	char sa_data[];
};

#define __sockaddr_check_size(size) \
	BUILD_BUG_ON(((size) > sizeof(struct sockaddr_storage_wl)))
struct sockaddr_storage_wl {
	sa_family_t ss_family;
	char __data[126];
};
#define DECLARE_SOCKADDR(type, dst, src)                                 \
	type dst = ({ __sockaddr_check_size(sizeof(*dst)); (type)(src); })

/* sk_state values (the TCP state names every datagram family uses). */
#define WL_SK_ESTABLISHED 1
#define WL_SK_CLOSE 7
#ifndef TCP_ESTABLISHED
#define TCP_ESTABLISHED WL_SK_ESTABLISHED
#endif
#ifndef TCP_CLOSE
#define TCP_CLOSE WL_SK_CLOSE
#endif

/* struct socket state */
typedef enum {
	SS_FREE = 0,
	SS_UNCONNECTED,
	SS_CONNECTING,
	SS_CONNECTED,
	SS_DISCONNECTING
} socket_state;

#define RCV_SHUTDOWN 1
#define SEND_SHUTDOWN 2
#define SHUTDOWN_MASK 3

/* socket flags (sk_flags bits) */
enum sock_flags {
	SOCK_DEAD,
	SOCK_DONE,
	SOCK_ZAPPED,
};

#define WL_SK_DEFAULT_BUF 212992

struct proto {
	const char *name;
	struct module *owner;
	unsigned int obj_size;
};

struct proto_ops {
	int family;
	struct module *owner;
	int (*release)(struct socket *sock);
	int (*bind)(struct socket *sock, struct sockaddr_unsized *myaddr,
		    int sockaddr_len);
	int (*connect)(struct socket *sock, struct sockaddr_unsized *vaddr,
		       int sockaddr_len, int flags);
	int (*getname)(struct socket *sock, struct sockaddr *addr, int peer);
	int (*sendmsg)(struct socket *sock, struct msghdr *m,
		       size_t total_len);
	int (*recvmsg)(struct socket *sock, struct msghdr *m,
		       size_t total_len, int flags);
};

struct net_proto_family {
	int family;
	int (*create)(struct net *net, struct socket *sock, int protocol,
		      int kern);
	struct module *owner;
};

struct socket {
	socket_state state;
	short type;
	unsigned long flags;
	struct sock *sk;
	const struct proto_ops *ops;
};

struct sock {
	unsigned short sk_family;
	unsigned short sk_type;
	int sk_protocol;
	unsigned char sk_state;
	unsigned char sk_shutdown;
	int sk_err;
	unsigned long sk_flags;
	int sk_rcvbuf;
	int sk_sndbuf;
	long sk_rcvtimeo;
	long sk_sndtimeo;
	/* bytes of queued receive skbs (truesize) */
	atomic_t sk_rmem_alloc;
	/* 1 + bytes of send skbs owned by the socket: the struct stays
	 * allocated until it drops to 0 (sk_free) */
	refcount_t sk_wmem_alloc;
	refcount_t sk_refcnt;
	struct sk_buff_head sk_receive_queue;
	/* woken on data, errors and state changes (blocking receive) */
	wait_queue_head_t sk_wq;
	/* the owner lock (lock_sock) */
	struct mutex sk_lock;
	rwlock_t sk_callback_lock;
	struct proto *sk_prot;
	struct proto *sk_prot_creator;
	struct socket *sk_socket;
	void *sk_user_data;
	void (*sk_data_ready)(struct sock *sk);
	void (*sk_error_report)(struct sock *sk);
	void (*sk_state_change)(struct sock *sk);
	void (*sk_destruct)(struct sock *sk);
};

/* ---- families ---- */
int sock_register(const struct net_proto_family *ops);
void sock_unregister(int family);
#define MODULE_ALIAS_NETPROTO(proto)
#define proto_register(prot, alloc_slab) ((void)(prot), (void)(alloc_slab), 0)
#define proto_unregister(prot) do { (void)(prot); } while (0)

/* ---- kernel socket calls ---- */
int sock_create_kern(struct net *net, int family, int type, int protocol,
		     struct socket **res);
void sock_release(struct socket *sock);
int kernel_sendmsg(struct socket *sock, struct msghdr *msg,
		   struct kvec *vec, size_t num, size_t len);
int kernel_recvmsg(struct socket *sock, struct msghdr *msg,
		   struct kvec *vec, size_t num, size_t len, int flags);
int kernel_bind(struct socket *sock, struct sockaddr_unsized *addr,
		int addrlen);
int kernel_connect(struct socket *sock, struct sockaddr_unsized *addr,
		   int addrlen, int flags);
int kernel_getsockname(struct socket *sock, struct sockaddr *addr);
int kernel_getpeername(struct socket *sock, struct sockaddr *addr);

/* ---- for the family implementation ---- */
struct sock *sk_alloc(struct net *net, int family, gfp_t priority,
		      struct proto *prot, int kern);
void sk_free(struct sock *sk);
void sock_init_data(struct socket *sock, struct sock *sk);

static inline void sock_hold(struct sock *sk)
{
	refcount_inc(&sk->sk_refcnt);
}
static inline void sock_put(struct sock *sk)
{
	if (refcount_dec_and_test(&sk->sk_refcnt))
		sk_free(sk);
}
/* Drop a hold known not to be the last one. */
static inline void __sock_put(struct sock *sk)
{
	refcount_dec(&sk->sk_refcnt);
}

static inline bool sock_flag(const struct sock *sk, enum sock_flags flag)
{
	return test_bit(flag, &sk->sk_flags);
}
static inline void sock_set_flag(struct sock *sk, enum sock_flags flag)
{
	set_bit(flag, &sk->sk_flags);
}
static inline void sock_reset_flag(struct sock *sk, enum sock_flags flag)
{
	clear_bit(flag, &sk->sk_flags);
}

static inline void lock_sock(struct sock *sk)
{
	mutex_lock(&sk->sk_lock);
}
static inline void release_sock(struct sock *sk)
{
	mutex_unlock(&sk->sk_lock);
}

static inline void sk_error_report(struct sock *sk)
{
	sk->sk_error_report(sk);
}
/* The pending error, cleared (negative errno or 0). */
static inline int sock_error(struct sock *sk)
{
	int err = xchg(&sk->sk_err, 0);

	return -err;
}
void sock_orphan(struct sock *sk);

int sock_queue_rcv_skb(struct sock *sk, struct sk_buff *skb);
void skb_set_owner_w(struct sk_buff *skb, struct sock *sk);
void skb_set_owner_r(struct sk_buff *skb, struct sock *sk);
struct sk_buff *sock_alloc_send_skb(struct sock *sk, unsigned long size,
				    int noblock, int *errcode);
struct sk_buff *skb_recv_datagram(struct sock *sk, unsigned int flags,
				  int *err);
static inline void skb_free_datagram(struct sock *sk, struct sk_buff *skb)
{
	(void)sk;
	consume_skb(skb);
}

/* Copy between a message's msg_iov array and kernel memory. */
int memcpy_from_msg(void *data, struct msghdr *msg, int len);
int skb_copy_datagram_msg(const struct sk_buff *from, int offset,
			  struct msghdr *msg, int size);

#endif /* WL_NET_SOCK_H */
