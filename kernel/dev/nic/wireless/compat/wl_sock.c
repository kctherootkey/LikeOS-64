/*
 * LikeOS wireless compat layer -- kernel-internal sockets (see
 * wl/net-sock.h): the family table, socket/sock lifetime, the receive
 * queue with its accounting, send ownership and the kernel_*() calls.
 *
 * Locking: the family table is written at bring-up (sock_register from an
 * init function) and read by sock_create_kern under wl_sock_lock.  A sock's
 * receive queue has its own lock (skb queue); sk_err/sk_shutdown are single
 * words written before the callbacks that report them.  lock_sock() is the
 * family's owner lock and may sleep.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <wl/compat.h>
#include <wl/net-sock.h>

#define WL_SOCK_MAX_FAMILIES 4

static const struct net_proto_family *wl_sock_families[WL_SOCK_MAX_FAMILIES];
static DEFINE_MUTEX(wl_sock_lock);

int sock_register(const struct net_proto_family *ops)
{
	int i, free_slot = -1;

	if (!ops || !ops->create || ops->family <= 0)
		return -EINVAL;
	mutex_lock(&wl_sock_lock);
	for (i = 0; i < WL_SOCK_MAX_FAMILIES; i++) {
		if (wl_sock_families[i] &&
		    wl_sock_families[i]->family == ops->family) {
			mutex_unlock(&wl_sock_lock);
			return -EEXIST;
		}
		if (!wl_sock_families[i] && free_slot < 0)
			free_slot = i;
	}
	if (free_slot >= 0)
		wl_sock_families[free_slot] = ops;
	mutex_unlock(&wl_sock_lock);
	return free_slot >= 0 ? 0 : -ENOBUFS;
}

void sock_unregister(int family)
{
	int i;

	mutex_lock(&wl_sock_lock);
	for (i = 0; i < WL_SOCK_MAX_FAMILIES; i++)
		if (wl_sock_families[i] &&
		    wl_sock_families[i]->family == family)
			wl_sock_families[i] = NULL;
	mutex_unlock(&wl_sock_lock);
}

int sock_create_kern(struct net *net, int family, int type, int protocol,
		     struct socket **res)
{
	const struct net_proto_family *pf = NULL;
	struct socket *sock;
	int i, err;

	might_sleep();
	*res = NULL;
	sock = kzalloc(sizeof(*sock), GFP_KERNEL);
	if (!sock)
		return -ENOMEM;
	sock->type = (short)type;
	sock->state = SS_UNCONNECTED;

	/* create() runs under the table lock: a family is never
	 * unregistered while one of its sockets is being made. */
	mutex_lock(&wl_sock_lock);
	for (i = 0; i < WL_SOCK_MAX_FAMILIES; i++)
		if (wl_sock_families[i] &&
		    wl_sock_families[i]->family == family)
			pf = wl_sock_families[i];
	err = pf ? pf->create(net, sock, protocol, 1) : -EAFNOSUPPORT;
	mutex_unlock(&wl_sock_lock);
	if (err) {
		kfree(sock);
		return err;
	}
	*res = sock;
	return 0;
}

void sock_release(struct socket *sock)
{
	if (!sock)
		return;
	if (sock->ops) {
		sock->ops->release(sock);
		sock->ops = NULL;
	}
	kfree(sock);
}

int kernel_sendmsg(struct socket *sock, struct msghdr *msg,
		   struct kvec *vec, size_t num, size_t len)
{
	if (!sock || !sock->ops || !sock->ops->sendmsg)
		return -ENOTSOCK;
	/* struct kvec and struct iovec have the same layout. */
	BUILD_BUG_ON(sizeof(struct kvec) != sizeof(struct iovec));
	msg->msg_iov = (struct iovec *)vec;
	msg->msg_iovlen = (int)num;
	return sock->ops->sendmsg(sock, msg, len);
}

int kernel_recvmsg(struct socket *sock, struct msghdr *msg,
		   struct kvec *vec, size_t num, size_t len, int flags)
{
	if (!sock || !sock->ops || !sock->ops->recvmsg)
		return -ENOTSOCK;
	msg->msg_iov = (struct iovec *)vec;
	msg->msg_iovlen = (int)num;
	return sock->ops->recvmsg(sock, msg, len, flags);
}

int kernel_bind(struct socket *sock, struct sockaddr_unsized *addr,
		int addrlen)
{
	if (!sock || !sock->ops || !sock->ops->bind)
		return -EOPNOTSUPP;
	return sock->ops->bind(sock, addr, addrlen);
}

int kernel_connect(struct socket *sock, struct sockaddr_unsized *addr,
		   int addrlen, int flags)
{
	if (!sock || !sock->ops || !sock->ops->connect)
		return -EOPNOTSUPP;
	return sock->ops->connect(sock, addr, addrlen, flags);
}

int kernel_getsockname(struct socket *sock, struct sockaddr *addr)
{
	if (!sock || !sock->ops || !sock->ops->getname)
		return -EOPNOTSUPP;
	return sock->ops->getname(sock, addr, 0);
}

int kernel_getpeername(struct socket *sock, struct sockaddr *addr)
{
	if (!sock || !sock->ops || !sock->ops->getname)
		return -EOPNOTSUPP;
	return sock->ops->getname(sock, addr, 1);
}

/* ---- struct sock ---- */

static void wl_sock_def_wakeup(struct sock *sk)
{
	wake_up_interruptible_all(&sk->sk_wq);
}

struct sock *sk_alloc(struct net *net, int family, gfp_t priority,
		      struct proto *prot, int kern)
{
	struct sock *sk;

	(void)net;
	(void)kern;
	if (!prot || prot->obj_size < sizeof(struct sock))
		return NULL;
	sk = kzalloc(prot->obj_size, priority);
	if (!sk)
		return NULL;
	sk->sk_family = (unsigned short)family;
	sk->sk_prot = sk->sk_prot_creator = prot;
	refcount_set(&sk->sk_refcnt, 1);
	refcount_set(&sk->sk_wmem_alloc, 1);
	atomic_set(&sk->sk_rmem_alloc, 0);
	skb_queue_head_init(&sk->sk_receive_queue);
	init_waitqueue_head(&sk->sk_wq);
	mutex_init(&sk->sk_lock);
	rwlock_init(&sk->sk_callback_lock);
	return sk;
}

static void wl_sk_destroy(struct sock *sk)
{
	if (sk->sk_destruct)
		sk->sk_destruct(sk);
	kfree(sk);
}

/* The last sock_put().  The memory stays until the last send skb owned by
 * the socket is gone (sk_wmem_alloc). */
void sk_free(struct sock *sk)
{
	skb_queue_purge(&sk->sk_receive_queue);
	if (refcount_dec_and_test(&sk->sk_wmem_alloc))
		wl_sk_destroy(sk);
}

void sock_init_data(struct socket *sock, struct sock *sk)
{
	sk->sk_state = TCP_CLOSE;
	sk->sk_rcvbuf = WL_SK_DEFAULT_BUF;
	sk->sk_sndbuf = WL_SK_DEFAULT_BUF;
	sk->sk_rcvtimeo = MAX_SCHEDULE_TIMEOUT;
	sk->sk_sndtimeo = MAX_SCHEDULE_TIMEOUT;
	sk->sk_data_ready = wl_sock_def_wakeup;
	sk->sk_error_report = wl_sock_def_wakeup;
	sk->sk_state_change = wl_sock_def_wakeup;
	if (sock) {
		sk->sk_type = (unsigned short)sock->type;
		sk->sk_socket = sock;
		sock->sk = sk;
	}
}

void sock_orphan(struct sock *sk)
{
	write_lock_bh(&sk->sk_callback_lock);
	sock_set_flag(sk, SOCK_DEAD);
	sk->sk_socket = NULL;
	write_unlock_bh(&sk->sk_callback_lock);
}

static void wl_sock_rfree(struct sk_buff *skb)
{
	struct sock *sk = skb->sk;

	atomic_sub((int)skb->truesize, &sk->sk_rmem_alloc);
}

static void wl_sock_wfree(struct sk_buff *skb)
{
	struct sock *sk = skb->sk;

	/* truesize was added on top of the base 1: the base is only
	 * dropped by sk_free(), so this can reach 0 only after it. */
	if (refcount_sub_and_test((int)skb->truesize, &sk->sk_wmem_alloc))
		wl_sk_destroy(sk);
}

static void wl_skb_orphan(struct sk_buff *skb)
{
	if (skb->destructor) {
		void (*d)(struct sk_buff *) = skb->destructor;

		skb->destructor = NULL;
		d(skb);
	}
	skb->sk = NULL;
}

void skb_set_owner_r(struct sk_buff *skb, struct sock *sk)
{
	wl_skb_orphan(skb);
	skb->sk = sk;
	skb->destructor = wl_sock_rfree;
	atomic_add((int)skb->truesize, &sk->sk_rmem_alloc);
}

void skb_set_owner_w(struct sk_buff *skb, struct sock *sk)
{
	wl_skb_orphan(skb);
	if (!sk)
		return;
	skb->sk = sk;
	skb->destructor = wl_sock_wfree;
	refcount_add((int)skb->truesize, &sk->sk_wmem_alloc);
}

int sock_queue_rcv_skb(struct sock *sk, struct sk_buff *skb)
{
	if (atomic_read(&sk->sk_rmem_alloc) >= READ_ONCE(sk->sk_rcvbuf))
		return -ENOMEM;
	if (sock_flag(sk, SOCK_DEAD))
		return -ENOTCONN;
	skb_set_owner_r(skb, sk);
	skb_queue_tail(&sk->sk_receive_queue, skb);
	if (!sock_flag(sk, SOCK_DEAD))
		sk->sk_data_ready(sk);
	return 0;
}

struct sk_buff *sock_alloc_send_skb(struct sock *sk, unsigned long size,
				    int noblock, int *errcode)
{
	struct sk_buff *skb;

	(void)noblock;
	if (READ_ONCE(sk->sk_shutdown) & SEND_SHUTDOWN) {
		*errcode = -EPIPE;
		return NULL;
	}
	if (size > 65536 + 256) {
		*errcode = -EMSGSIZE;
		return NULL;
	}
	skb = alloc_skb((unsigned int)size, GFP_KERNEL);
	if (!skb) {
		*errcode = -ENOBUFS;
		return NULL;
	}
	skb_set_owner_w(skb, sk);
	*errcode = 0;
	return skb;
}

static bool wl_sock_rx_ready(struct sock *sk)
{
	return !skb_queue_empty(&sk->sk_receive_queue) ||
	       READ_ONCE(sk->sk_err) ||
	       (READ_ONCE(sk->sk_shutdown) & RCV_SHUTDOWN);
}

struct sk_buff *skb_recv_datagram(struct sock *sk, unsigned int flags,
				  int *err)
{
	struct sk_buff *skb;
	long ret;

	for (;;) {
		int e = sock_error(sk);

		if (e) {
			*err = e;
			return NULL;
		}
		skb = skb_dequeue(&sk->sk_receive_queue);
		if (skb) {
			*err = 0;
			return skb;
		}
		if (READ_ONCE(sk->sk_shutdown) & RCV_SHUTDOWN) {
			*err = 0;
			return NULL;
		}
		if (flags & MSG_DONTWAIT) {
			*err = -EAGAIN;
			return NULL;
		}
		ret = wait_event_interruptible(sk->sk_wq,
					       wl_sock_rx_ready(sk));
		if (ret < 0) {
			*err = (int)ret;
			return NULL;
		}
	}
}

/* ---- message copies ---- */

int memcpy_from_msg(void *data, struct msghdr *msg, int len)
{
	u8 *to = data;
	int i;

	if (len < 0)
		return -EINVAL;
	for (i = 0; len > 0 && i < msg->msg_iovlen; i++) {
		const struct iovec *v = &msg->msg_iov[i];
		size_t n = min_t(size_t, v->iov_len, (size_t)len);

		if (n && !v->iov_base)
			return -EFAULT;
		memcpy(to, v->iov_base, n);
		to += n;
		len -= (int)n;
	}
	return len ? -EFAULT : 0;
}

int skb_copy_datagram_msg(const struct sk_buff *from, int offset,
			  struct msghdr *msg, int size)
{
	const u8 *src;
	int i;

	if (offset < 0 || size < 0 || (u32)offset > from->len ||
	    (u32)size > from->len - (u32)offset)
		return -EFAULT;
	src = from->data + offset;
	for (i = 0; size > 0 && i < msg->msg_iovlen; i++) {
		const struct iovec *v = &msg->msg_iov[i];
		size_t n = min_t(size_t, v->iov_len, (size_t)size);

		if (n && !v->iov_base)
			return -EFAULT;
		memcpy(v->iov_base, src, n);
		src += n;
		size -= (int)n;
	}
	return size ? -EFAULT : 0;
}
