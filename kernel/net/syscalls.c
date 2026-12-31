// LikeOS -- the socket-layer syscalls.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/memory.h>
#include <kernel/ke/timer.h>
#include <kernel/ke/hrtimer.h>
#include <kernel/fs/icache.h>
#include <kernel/net/net.h>
#include <kernel/ke/uaccess.h>
#include <kernel/ke/uaccess_range.h>
#include <kernel/fs/file.h>

/* A descriptor passed over a socket that could not be handed to the
 * receiver: no free descriptor, or a control buffer too small to report
 * it.  The receiver learns only that its control data was truncated,
 * and a program that then gives up rarely says why -- said a few times
 * per boot. */
static void unix_report_dropped_fd(task_t *cur, int no_room_to_report)
{
	static int said;

	if (said >= 8)
		return;
	said++;
	kprintf("process %d (%s): a descriptor passed over a socket was dropped (%s)\n",
		cur ? (int)cur->tgid : -1, cur ? cur->comm : "?",
		no_room_to_report ? "control buffer too small" : "no free descriptor");
}

/* Descriptors received with one message, into the receiver's table and
 * one SCM_RIGHTS control message: as many as the control buffer can
 * report, the rest released and MSG_CTRUNC said.  Installed close-on-exec
 * under MSG_CMSG_CLOEXEC, in the same locked store as each install.  The
 * entries are the caller's to hand over or release; every one is consumed
 * here, whatever the result. */
static int unix_put_rights(struct msghdr *kmsg, void **entries, int n,
			   int rflags)
{
	task_t *cur = sched_current();
	uint8_t fdflags = (rflags & MSG_CMSG_CLOEXEC) ? FD_CLOEXEC : 0;
	unsigned char *cbuf = NULL;
	struct cmsghdr *c = NULL;
	int nfds = 0, space_fds = 0, r = 0;

	kmsg->msg_controllen = kmsg->msg_control ? kmsg->msg_controllen : 0;
	while (kmsg->msg_control && space_fds < n &&
	       CMSG_SPACE(sizeof(int) * (size_t)(space_fds + 1)) <=
		       kmsg->msg_controllen)
		space_fds++;
	if (space_fds) {
		/* Built in kernel memory: a message may carry SCM_MAX_FD
		 * descriptors, too many for the stack. */
		cbuf = (unsigned char *)kcalloc(
			1, CMSG_SPACE(sizeof(int) * (size_t)space_fds));
		if (!cbuf)
			space_fds = 0; /* none can be reported: all dropped */
		else
			c = (struct cmsghdr *)cbuf;
	}
	for (int i = 0; i < n; i++) {
		int nf = (nfds < space_fds && cur) ?
				 fd_install_from_flags(
					 cur, (vfs_file_t *)entries[i], 0,
					 fdflags) :
				 -1;

		if (nf < 0) {
			fd_release_entry((vfs_file_t *)entries[i]);
			kmsg->msg_flags |= MSG_CTRUNC;
			unix_report_dropped_fd(cur, nfds >= space_fds);
			continue;
		}
		((int *)CMSG_DATA(c))[nfds++] = nf;
	}
	if (!nfds) {
		kmsg->msg_controllen = 0;
		kfree(cbuf);
		return 0;
	}
	{
		size_t clen = CMSG_SPACE(sizeof(int) * (size_t)nfds);

		c->cmsg_len = CMSG_LEN(sizeof(int) * (size_t)nfds);
		c->cmsg_level = SOL_SOCKET;
		c->cmsg_type = SCM_RIGHTS;
		if (copy_to_user(kmsg->msg_control, cbuf, clen))
			r = -EFAULT;
		else
			kmsg->msg_controllen = clen;
	}
	kfree(cbuf);
	return r;
}

/* The sender's credentials, as an SCM_CREDENTIALS control message after the
 * control data already placed (msg_controllen of it, from unix_put_rights or
 * 0).  `cap' is the size of the caller's control buffer; no room for the
 * message is MSG_CTRUNC.  0 or -EFAULT. */
static int unix_put_creds(struct msghdr *kmsg, size_t cap,
			  const struct ucred *c)
{
	unsigned char cbuf[CMSG_SPACE(sizeof(struct ucred))] = { 0 };
	struct cmsghdr *h = (struct cmsghdr *)cbuf;
	size_t used = kmsg->msg_control ? kmsg->msg_controllen : 0;

	if (!kmsg->msg_control || used + sizeof(cbuf) > cap) {
		kmsg->msg_flags |= MSG_CTRUNC;
		return 0;
	}
	h->cmsg_len = CMSG_LEN(sizeof(struct ucred));
	h->cmsg_level = SOL_SOCKET;
	h->cmsg_type = SCM_CREDENTIALS;
	*(struct ucred *)CMSG_DATA(h) = *c;
	if (copy_to_user((unsigned char *)kmsg->msg_control + used, cbuf,
			 sizeof(cbuf)))
		return -EFAULT;
	kmsg->msg_controllen = used + sizeof(cbuf);
	return 0;
}

// Helper: extract socket index from a process fd (via fd_table marker)
/* Hand an accepted peer address back to userspace.
 *
 * addrlen is IN/OUT and both halves matter: on the way in it states how big
 * the caller's buffer is, and NOTHING may be written past it; on the way out it
 * reports the address's true size, which may be larger -- that is how a caller
 * learns the answer was truncated.
 *
 * The accept arms used to ignore the incoming value entirely and copy a whole
 * sizeof(struct sockaddr_un) -- 110 bytes -- into whatever the caller passed.
 * `struct sockaddr' is 16, and passing one is completely ordinary:
 * menu-cached does exactly that, so every client connection wrote 94 bytes
 * past a stack buffer.  It flattened the saved registers and return addresses
 * below it and the function returned into the wreckage, which showed up as
 * SIGSEGV at RIP 0 with no call frame to walk.  validate_user_ptr() cannot
 * catch it: the stack beyond the buffer is perfectly writable memory, it just
 * belongs to somebody else. */
static void sock_put_peer_addr(uint64_t uaddr, uint64_t ulenp,
			       const void *kaddr, socklen_t kaddrlen)
{
	socklen_t ulen = 0;

	if (!uaddr || !ulenp)
		return;
	if (!validate_user_ptr(ulenp, sizeof(socklen_t)))
		return;
	if (copy_from_user(&ulen, (const void *)ulenp, sizeof(socklen_t)) < 0)
		return;

	if (ulen > 0) {
		socklen_t n = (kaddrlen < ulen) ? kaddrlen : ulen;

		if (n && validate_user_ptr(uaddr, n))
			copy_to_user((void *)uaddr, kaddr, n);
	}
	/* The real length, not the truncated one. */
	copy_to_user((void *)ulenp, &kaddrlen, sizeof(socklen_t));
}

/* Resolve a descriptor to an AF_INET socket and HOLD it for the rest of the
 * syscall: the index is returned and *held names the hold, which the
 * SOCK_FD_HOLD variable releases automatically when the syscall's function
 * returns, whatever path it takes.
 *
 * The descriptor used to be read with no lock and no reference.  A sibling
 * thread's close() could then drop the socket's last reference while this
 * one was inside sock_send()/sock_recv(); the table slot was freed, a
 * concurrent socket() reused it, and the first thread carried on with
 * somebody else's socket -- its data sent on another connection.  fdget()
 * takes its reference in the same locked step that reads the slot (see
 * fs/file.c), so the slot cannot be recycled while the call runs; a close()
 * meanwhile only drops the descriptor's reference and the socket goes when
 * this hold does. */
static int sock_idx_from_fd(uint64_t fd, vfs_file_t **held)
{
	task_t *cur = sched_current();
	vfs_file_t *entry;

	*held = NULL;
	if (!cur || fd >= TASK_MAX_FDS)
		return -EBADF;
	entry = fdget(cur, (int)fd);
	if (!entry)
		return -EBADF;
	if (!IS_SOCKET_FD(entry)) {
		fdput(entry);
		return -ENOTSOCK;
	}
	*held = entry;
	return SOCKET_FD_IDX(entry);
}

static void sock_fd_release(vfs_file_t **held)
{
	if (*held)
		fdput(*held);
}

/* ---- the other socket families (AF_NETLINK, AF_PACKET) ----
 * Their addresses are their own, of the length the caller gives (at most
 * a sockaddr_storage): copied into a zeroed kernel buffer. */
#define SOCK_FAMILY_ADDR_MAX 128

static int sock_family_addr_in(uint64_t uaddr, socklen_t len,
			       uint8_t kaddr[SOCK_FAMILY_ADDR_MAX])
{
	mm_memset(kaddr, 0, SOCK_FAMILY_ADDR_MAX);
	if (len > SOCK_FAMILY_ADDR_MAX)
		return -EINVAL;
	if (!len)
		return 0;
	if (!uaddr || !validate_user_ptr(uaddr, len))
		return -EFAULT;
	if (copy_from_user(kaddr, (const void *)uaddr, len))
		return -EFAULT;
	return 0;
}

/* getsockname()/getpeername(): as much of the address as the caller's
 * buffer holds, and its real length. */
static int sock_family_getname(net_socket_t *fs, uint64_t uaddr,
			       uint64_t ulenp, int peer)
{
	uint8_t kaddr[SOCK_FAMILY_ADDR_MAX];
	socklen_t klen = SOCK_FAMILY_ADDR_MAX, given = 0;
	int rc;

	mm_memset(kaddr, 0, sizeof(kaddr));
	if (!ulenp || !validate_user_ptr(ulenp, sizeof(socklen_t)) ||
	    copy_from_user(&given, (const void *)ulenp, sizeof(socklen_t)))
		return -EFAULT;
	if ((int)given < 0)
		return -EINVAL;
	rc = fs->pops->getname(fs, kaddr, &klen, peer);
	if (rc < 0)
		return rc;
	if (klen > SOCK_FAMILY_ADDR_MAX)
		klen = SOCK_FAMILY_ADDR_MAX;
	if (given > klen)
		given = klen;
	if (given && (!uaddr || copy_to_user((void *)uaddr, kaddr, given)))
		return -EFAULT;
	if (copy_to_user((void *)ulenp, &klen, sizeof(socklen_t)))
		return -EFAULT;
	return 0;
}

/* One per socket syscall that resolves an AF_INET descriptor; the hold it
 * names is released when the enclosing function returns. */
#define SOCK_FD_HOLD \
	vfs_file_t *sock_held __attribute__((cleanup(sock_fd_release))) = NULL

/* Resolve a descriptor to a UNIX socket, and hold the socket for the rest of
 * this syscall.
 *
 * The descriptor read and the reference are taken together under the
 * descriptor-table lock, so a sibling thread closing the same descriptor
 * cannot slip between them.  The reference is parked on the task and released
 * by syscall_handler() once the call returns -- one acquire, one release,
 * rather than a release on each of the many early returns these arms have. */
static unix_socket_t *unix_sock_from_fd(uint64_t fd)
{
	task_t *cur = sched_current();
	uint64_t lflags;
	void *entry;

	if (!cur || fd >= TASK_MAX_FDS)
		return NULL;

	fds_lock(cur, &lflags);
	entry = task_fd_get(cur, (unsigned)fd);
	if (!entry || !unix_sock_is(entry)) {
		fds_unlock(cur, lflags);
		return NULL;
	}
	/* One resolution per syscall: every arm resolves a1 once.  A second
	 * would strand the first reference, so say so rather than leak. */
	WARN_ON_ONCE(cur->syscall_unix_ref != NULL);
	if (!cur->syscall_unix_ref)
		cur->syscall_unix_ref =
			unix_sock_lookup_hold((unix_socket_t *)entry);
	fds_unlock(cur, lflags);

	return cur->syscall_unix_ref;
}

// ---------------------------------------------------------------------------
// UNIX-domain sendmsg / recvmsg helpers.
// Kept out of syscall_handler_inner to avoid bloating the kernel stack.
// ---------------------------------------------------------------------------

/* A message's list of buffers: at most this many are looked at in one call
 * (a caller that passed more sees a short count), and up to UNIX_IOV_FEW are
 * kept on the stack.  A longer list is kernel memory: 256 of them are 4 KB,
 * a quarter of the stack, and below this call lie the page fault a user
 * buffer may take -- the filesystem, the block layer, the disk's driver --
 * and whatever interrupts arrive on top. */
#define UNIX_IOV_MAX 256
#define UNIX_IOV_FEW 8

/* The array for `n' buffers: `few', or allocated (NULL: no memory). */
static struct iovec *unix_iov_get(struct iovec *few, int n)
{
	if (n <= UNIX_IOV_FEW)
		return few;
	if (n > UNIX_IOV_MAX)
		n = UNIX_IOV_MAX;
	return (struct iovec *)kalloc(sizeof(struct iovec) * (size_t)n);
}

static void unix_iov_put(struct iovec *few, struct iovec *iov)
{
	if (iov != few)
		kfree(iov);
}

/* Bytes of control data one sendmsg may carry: room for SCM_MAX_FD
 * descriptors and the credentials beside them. */
#define UNIX_CTRL_MAX 4096

static int unix_do_sendmsg_ents(unix_socket_t *ufd, struct msghdr *kmsg,
				int flags, void **seq_entries,
				struct iovec *iov);

/* The descriptors a message carries are collected into kernel memory, not
 * the stack: SCM_MAX_FD of them is more than a syscall frame should hold. */
__attribute__((noinline)) static int unix_do_sendmsg(unix_socket_t *ufd,
						     struct msghdr *kmsg,
						     int flags)
{
	struct iovec few[UNIX_IOV_FEW];
	struct iovec *iov = unix_iov_get(few, kmsg->msg_iovlen);
	void **ents = NULL;
	int r;

	if (!iov)
		return -ENOBUFS;
	if (kmsg->msg_control &&
	    kmsg->msg_controllen >= sizeof(struct cmsghdr)) {
		ents = (void **)kalloc(sizeof(void *) * SCM_MAX_FD);
		if (!ents) {
			unix_iov_put(few, iov);
			return -ENOBUFS;
		}
	}
	r = unix_do_sendmsg_ents(ufd, kmsg, flags, ents, iov);
	kfree(ents);
	unix_iov_put(few, iov);
	return r;
}

static int unix_do_sendmsg_ents(unix_socket_t *ufd, struct msghdr *kmsg,
				int flags, void **seq_entries,
				struct iovec *iov)
{
	unix_socket_t *us = ufd;
	if (!us)
		return -EBADF;
	/* The peer is deliberately NOT resolved here.  Reading it once and
	 * using it further down is what let an in-band descriptor be queued on
	 * a socket that had been replaced in the meantime; unix_send_fd()
	 * finds and pins it for the length of the operation instead. */
	if (!us->connected && !us->dgram)
		return -ENOTCONN;

	/* Collect the in-band descriptors FIRST, but do not queue them yet.
	 *
	 * For BOTH socket types they are handed to the send that carries the
	 * bytes -- unix_send_record_msg() for a SEQPACKET record,
	 * unix_send_fds() for a stream -- and queued in the same critical
	 * section that places the first byte.  Pushing them here first meant
	 * a failed or retried data send left them queued anyway: an EINTR
	 * from the full-ring wait (the caller retries the whole sendmsg)
	 * queued every descriptor twice, after which the peer's descriptor
	 * stream was permanently off by one -- WebKit's process pairs decoded
	 * the wrong attachment for every later message.  The stream path kept
	 * that arrangement until 2026-09-16 AND discarded unix_send_fd()'s
	 * return, so a full peer ring leaked the reference outright; a
	 * dma-buf so leaked pins its GEM object for the rest of the boot.
	 * See unix_send_fds().
	 *
	 * The imsg framing tmux uses is unaffected: the receiver pops the
	 * next pending fd when it parses each imsg header, and the fd is
	 * queued at the offset of that header's first byte. */
	int seq_nent = 0;
	int is_seqpacket = (us->type == SOCK_SEQPACKET);
	if (kmsg->msg_control &&
	    kmsg->msg_controllen >= sizeof(struct cmsghdr)) {
		size_t clen = kmsg->msg_controllen;
		int too_many = 0;
		if (clen > UNIX_CTRL_MAX)
			clen = UNIX_CTRL_MAX;
		if (!validate_user_ptr((uint64_t)kmsg->msg_control, clen))
			return -EFAULT;
		task_t *cur = sched_current();
		if (!cur)
			return -EFAULT;
		unsigned char *cbuf = (unsigned char *)kalloc(clen);
		if (!cbuf)
			return -ENOBUFS;
		if (copy_from_user(cbuf, kmsg->msg_control, clen)) {
			kfree(cbuf);
			return -EFAULT;
		}
		size_t off = 0;
		while (off + sizeof(struct cmsghdr) <= clen) {
			struct cmsghdr *cmsg = (struct cmsghdr *)(cbuf + off);
			if (cmsg->cmsg_len < sizeof(struct cmsghdr))
				break;
			if (off + cmsg->cmsg_len > clen)
				break;
			if (cmsg->cmsg_level == SOL_SOCKET &&
			    cmsg->cmsg_type == SCM_RIGHTS) {
				size_t hdr_align =
					CMSG_ALIGN(sizeof(struct cmsghdr));
				int n = (int)((cmsg->cmsg_len - hdr_align) /
					      sizeof(int));
				int *fds = (int *)(cbuf + off + hdr_align);
				for (int i = 0; i < n; i++) {
					int sfd = fds[i];
					if (sfd < 0 || sfd >= TASK_MAX_FDS)
						continue;
					/* Take the reference that keeps the
					 * entry alive until the peer receives
					 * it -- the sender may close its own
					 * descriptor first.
					 *
					 * Read and reference happen together:
					 * this open-coded the whole of
					 * fd_dup_entry, including its race
					 * against a sibling thread closing the
					 * same descriptor between the two. */
					void *entry;

					/* A standard descriptor still attached
					 * to the terminal has NO vfs_file
					 * behind it -- the console is
					 * represented by an empty slot -- so
					 * fd_dup_entry_at() finds nothing to
					 * reference and this used to `continue`,
					 * silently sending no descriptor at all
					 * while reporting success.  A terminal
					 * multiplexer hands its stdin to its
					 * server over exactly this socket, so
					 * the server was left with no terminal
					 * and answered "open terminal failed:
					 * not a terminal".
					 *
					 * dup() already encodes this case as the
					 * marker value, the pending-fd queue
					 * documents stdio markers as one of the
					 * things it carries, and
					 * fd_release_entry() knows not to
					 * release one.  The sender was the only
					 * place that did not take part. */
					if (task_fd_is_console(cur, sfd)) {
						entry = (void *)(uintptr_t)(sfd +
									    1);
					} else {
						entry = fd_dup_entry_at(cur,
									sfd);
						if (!entry)
							continue;
					}
					/* Both socket types: collected here,
					 * queued with the bytes.  More than
					 * one message may carry is refused
					 * whole (EINVAL below). */
					if (seq_nent < SCM_MAX_FD) {
						seq_entries[seq_nent++] = entry;
					} else {
						fd_release_entry(
							(vfs_file_t *)entry);
						too_many = 1;
					}
				}
			}
			off += CMSG_ALIGN(cmsg->cmsg_len);
		}
		kfree(cbuf);
		if (too_many) {
			for (int i = 0; i < seq_nent; i++)
				fd_release_entry((vfs_file_t *)seq_entries[i]);
			return -EINVAL;
		}
	}

	if (us->dgram) {
		/* One datagram, to msg_name or the connected destination;
		 * the descriptors go with it or stay ours to release. */
		struct sockaddr_un kaddr;
		const struct sockaddr_un *dst = NULL;
		socklen_t alen = kmsg->msg_namelen;
		struct iovec *dv = NULL;
		int dn = kmsg->msg_iovlen > 0 ? kmsg->msg_iovlen : 0;
		int r;

		if (dn > 1024) {
			r = -EMSGSIZE;
			goto dg_out;
		}
		if (kmsg->msg_name && alen) {
			if (alen < sizeof(sa_family_t)) {
				r = -EINVAL;
				goto dg_out;
			}
			if (alen > sizeof(kaddr))
				alen = sizeof(kaddr);
			mm_memset(&kaddr, 0, sizeof(kaddr));
			if (copy_from_user(&kaddr, kmsg->msg_name, alen)) {
				r = -EFAULT;
				goto dg_out;
			}
			dst = &kaddr;
		}
		if (dn) {
			dv = (struct iovec *)kalloc(sizeof(*dv) * (size_t)dn);
			if (!dv) {
				r = -ENOMEM;
				goto dg_out;
			}
			if (copy_from_user(dv, kmsg->msg_iov,
					   sizeof(*dv) * (size_t)dn)) {
				r = -EFAULT;
				goto dg_out;
			}
		}
		r = unix_dgram_send(us, dst, alen, dv, dn, flags,
				    seq_entries, seq_nent);
dg_out:
		if (dv)
			kfree(dv);
		if (r < 0)
			for (int i = 0; i < seq_nent; i++)
				fd_release_entry((vfs_file_t *)seq_entries[i]);
		return r;
	}

	if (kmsg->msg_iovlen <= 0) {
		/* Descriptors and no payload: a zero-byte SEQPACKET record,
		 * or -- for a stream -- descriptors queued at the current
		 * offset to ride with the next byte.  Either way a failure
		 * means nothing was queued and the references are still ours
		 * to drop. */
		if (seq_nent) {
			int r = is_seqpacket ?
					unix_send_record_msg(ufd, NULL, 0,
							     flags,
							     seq_entries,
							     seq_nent) :
					unix_send_fds(ufd, NULL, 0, flags,
						      seq_entries, seq_nent);
			if (r < 0) {
				for (int i = 0; i < seq_nent; i++)
					fd_release_entry(
						(vfs_file_t *)seq_entries[i]);
			}
			return r;
		}
		return 0;
	}
	int kiovcnt = kmsg->msg_iovlen;
	if (kiovcnt > UNIX_IOV_MAX)
		kiovcnt = UNIX_IOV_MAX;
	if (copy_from_user(iov, kmsg->msg_iov,
			   sizeof(struct iovec) * (size_t)kiovcnt)) {
		/* Nothing was queued: the descriptors taken are still
		 * ours to drop. */
		for (int i = 0; i < seq_nent; i++)
			fd_release_entry((vfs_file_t *)seq_entries[i]);
		return -EFAULT;
	}

	/* Send each iovec in turn, stopping at the first short write, exactly as
	 * sys_writev does.  A stream socket has no message boundaries, so this
	 * is indistinguishable from one big write -- and unix_send already
	 * bounces user memory through its own small on-stack buffer, so no
	 * flattening buffer is needed here at all.
	 *
	 * It used to flatten into a `static uint8_t sbuf[4096]`: ONE buffer for
	 * the whole system, with no lock.  Two processes sending on unix sockets
	 * at the same time overwrote each other's bytes, so each peer received a
	 * stream with someone else's data spliced into it.  Every byte an X
	 * client writes goes through here, which is how a window resize -- the
	 * window manager and the terminal both bursting at once -- ended in
	 * "[xcb] Unknown sequence number while processing queue".  Same bug
	 * class as the ext4 xattr static scratch list. */
	if (us->type == SOCK_SEQPACKET) {
		/* One sendmsg is ONE record, however many iovecs carry it:
		 * flattening here is what preserves the message boundary the
		 * caller is relying on.  The descriptors above were queued
		 * before any byte, so they carry this record's start offset. */
		/* Summed without wrapping: a record past the limit -- or
		 * lengths whose sum only looks small after wrapping -- is
		 * refused before anything is copied. */
		size_t rtotal = 0;
		int r;
		for (int i = 0; i < kiovcnt; i++) {
			if (iov[i].iov_len > 65536 - 8 - rtotal) {
				r = -EMSGSIZE;
				goto seq_done;
			}
			rtotal += iov[i].iov_len;
		}
		if (kiovcnt == 1 || rtotal == 0) {
			void *base = kiovcnt ? iov[0].iov_base : NULL;
			if (rtotal &&
			    !validate_user_ptr((uint64_t)base, rtotal)) {
				r = -EFAULT;
				goto seq_done;
			}
			r = unix_send_record_msg(ufd, base, rtotal, flags,
						 seq_entries, seq_nent);
			goto seq_done;
		}
		{
			uint8_t *flat = (uint8_t *)kalloc(rtotal);
			if (!flat) {
				r = -ENOMEM;
				goto seq_done;
			}
			size_t o = 0;
			for (int i = 0; i < kiovcnt; i++) {
				size_t want = iov[i].iov_len;
				if (!want)
					continue;
				if (copy_from_user(flat + o, iov[i].iov_base,
						   want)) {
					kfree(flat);
					r = -EFAULT;
					goto seq_done;
				}
				o += want;
			}
			/* The record layer bounces through kernel memory
			 * itself; a kernel pointer just makes that trivial. */
			r = unix_send_record_msg(ufd, flat, rtotal, flags,
						 seq_entries, seq_nent);
			kfree(flat);
		}
seq_done:
		/* On success the entries now belong to the peer's queue.  On
		 * ANY failure nothing was queued (the insert is atomic), so
		 * the references taken above must be dropped here -- the
		 * caller will retry the whole sendmsg and re-collect them.
		 * fd_release_entry knows a console marker from a real file. */
		if (r < 0) {
			for (int i = 0; i < seq_nent; i++)
				fd_release_entry(
					(vfs_file_t *)seq_entries[i]);
		}
		return r;
	}

	int64_t sent_total = 0;
	/* The descriptors ride with the first byte this call places.  Until
	 * unix_send_fds() has taken them, every exit that placed nothing must
	 * release what fd_dup_entry_at() took above -- that is the leak this
	 * path used to have.  Once a send has returned bytes, the peer owns
	 * them. */
	int fds_pending = seq_nent;
	for (int i = 0; i < kiovcnt; i++) {
		size_t want = iov[i].iov_len;
		if (want == 0)
			continue;
		/* Bounded per call so the byte count cannot overflow the int this
		 * returns.  A caller that asked for more sees a short write and
		 * comes back for the rest, which is what it must already do for a
		 * full peer ring. */
		if (want > 65536)
			want = 65536;
		if (!validate_user_ptr((uint64_t)iov[i].iov_base, want)) {
			if (fds_pending)
				for (int k = 0; k < seq_nent; k++)
					fd_release_entry(
						(vfs_file_t *)seq_entries[k]);
			return sent_total ? (int)sent_total : -EFAULT;
		}
		int r = fds_pending ?
				unix_send_fds(ufd, iov[i].iov_base, want, flags,
					      seq_entries, seq_nent) :
				unix_send(ufd, iov[i].iov_base, want, flags);
		if (r < 0) {
			/* Nothing placed by this call, so nothing queued. */
			if (fds_pending)
				for (int k = 0; k < seq_nent; k++)
					fd_release_entry(
						(vfs_file_t *)seq_entries[k]);
			return sent_total ? (int)sent_total : r;
		}
		fds_pending = 0; /* queued with the bytes just placed */
		sent_total += r;
		if ((size_t)r < want)
			break; /* peer's ring is full; report what went */
	}
	if (fds_pending) {
		/* Every iovec was empty: the zero-byte case. */
		int r = unix_send_fds(ufd, NULL, 0, flags, seq_entries,
				      seq_nent);
		if (r < 0) {
			for (int k = 0; k < seq_nent; k++)
				fd_release_entry((vfs_file_t *)seq_entries[k]);
			return r;
		}
	}
	return (int)sent_total;
}

/* Take off `us''s queue the descriptors due with bytes read from offset
 * `start_br' on -- queued at or before it; with `first' the head is taken
 * whatever its offset -- and hand them to unix_put_rights().  0 or
 * -EFAULT. */
static int unix_take_rights(unix_socket_t *us, struct msghdr *kmsg,
			    uint64_t start_br, int first, int rflags)
{
	void **ents = (void **)kalloc(sizeof(void *) * UNIX_PENDING_FDS);
	uint64_t fd_off;
	int n = 0, taken = 0, r;

	for (;;) {
		void *entry = NULL;

		if (!(first && taken == 0) &&
		    (unix_peek_fd_offset(us, &fd_off) != 0 ||
		     fd_off > start_br))
			break;
		if (unix_pop_fd(us, &entry) != 0 || !entry)
			break;
		taken++;
		if (!ents || n >= UNIX_PENDING_FDS) {
			/* Nowhere to keep it for the caller: gone. */
			fd_release_entry((vfs_file_t *)entry);
			kmsg->msg_flags |= MSG_CTRUNC;
			continue;
		}
		ents[n++] = entry;
	}
	/* Queue slots were just freed.  A sender can be parked on exactly
	 * that: it waits when the pending-fd queue is full, and the wake it
	 * gets from the read fires BEFORE the descriptors are popped -- it
	 * re-checks, still sees a full queue, and parks again.  Without a
	 * second wake here it sleeps forever once the ring runs dry. */
	if (taken)
		unix_fd_space_wake(us);
	if (n) {
		r = unix_put_rights(kmsg, ents, n, rflags);
	} else {
		kmsg->msg_controllen = 0; /* nothing to report */
		r = 0;
	}
	kfree(ents);
	return r;
}

static int unix_do_recvmsg_iov(unix_socket_t *ufd, struct msghdr *kmsg,
			       int flags, struct iovec *iov);

__attribute__((noinline)) static int unix_do_recvmsg(unix_socket_t *ufd,
						     struct msghdr *kmsg,
						     int flags)
{
	struct iovec few[UNIX_IOV_FEW];
	struct iovec *iov = unix_iov_get(few, kmsg->msg_iovlen);
	int r;

	if (!iov)
		return -ENOBUFS;
	r = unix_do_recvmsg_iov(ufd, kmsg, flags, iov);
	unix_iov_put(few, iov);
	return r;
}

static int unix_do_recvmsg_iov(unix_socket_t *ufd, struct msghdr *kmsg,
			       int flags, struct iovec *iov)
{
	unix_socket_t *us = ufd;
	if (!us)
		return -EBADF;
	/* The caller's control buffer size, before the descriptors below
	 * overwrite msg_controllen with what they used. */
	size_t ctl_cap = kmsg->msg_control ? kmsg->msg_controllen : 0;
	struct ucred cr;

	if (us->dgram) {
		/* One datagram, its sender's name and its descriptors. */
		struct unix_dgram_rx rx;
		struct iovec *dv = NULL;
		int dn = kmsg->msg_iovlen > 0 ? kmsg->msg_iovlen : 0;
		int r;

		if (dn > 1024)
			return -EMSGSIZE;
		if (dn) {
			dv = (struct iovec *)kalloc(sizeof(*dv) * (size_t)dn);
			if (!dv)
				return -ENOMEM;
			if (copy_from_user(dv, kmsg->msg_iov,
					   sizeof(*dv) * (size_t)dn)) {
				kfree(dv);
				return -EFAULT;
			}
		}
		r = unix_dgram_recv(us, dv, dn, flags, &rx);
		if (dv)
			kfree(dv);
		kmsg->msg_flags = 0;
		if (r < 0) {
			for (int i = 0; i < rx.nfds; i++)
				fd_release_entry((vfs_file_t *)rx.fds[i]);
			unix_dgram_rx_free(&rx);
			return r;
		}
		kmsg->msg_flags = rx.msg_flags;
		if (kmsg->msg_name) {
			socklen_t give = kmsg->msg_namelen < rx.fromlen ?
						 kmsg->msg_namelen :
						 rx.fromlen;

			if (give && copy_to_user(kmsg->msg_name, &rx.from, give)) {
				for (int i = 0; i < rx.nfds; i++)
					fd_release_entry(
						(vfs_file_t *)rx.fds[i]);
				unix_dgram_rx_free(&rx);
				return -EFAULT;
			}
			kmsg->msg_namelen = rx.fromlen;
		} else {
			kmsg->msg_namelen = 0;
		}
		{
			int pr = unix_put_rights(kmsg, rx.fds, rx.nfds, flags);

			unix_dgram_rx_free(&rx);
			if (pr < 0)
				return -EFAULT;
		}
		if (us->passcred && unix_put_creds(kmsg, ctl_cap, &rx.cred) < 0)
			return -EFAULT;
		return r;
	}

	if (kmsg->msg_iovlen <= 0)
		return 0;
	int riovcnt = kmsg->msg_iovlen;
	if (riovcnt > UNIX_IOV_MAX)
		riovcnt = UNIX_IOV_MAX;
	if (copy_from_user(iov, kmsg->msg_iov,
			   sizeof(struct iovec) * (size_t)riovcnt))
		return -EFAULT;
	size_t total = 0;
	for (int i = 0; i < riovcnt; i++)
		total += iov[i].iov_len;
	if (total == 0)
		return 0;

	if (us->type == SOCK_SEQPACKET) {
		/* One recvmsg is ONE record.  Received into the iovecs -- via
		 * a flattening buffer when there are several, because the
		 * record must be consumed whole -- and accompanied by EVERY
		 * descriptor the sender attached to it: their queued offsets
		 * all equal the record's start position, captured here before
		 * the receive advances it. */
		uint64_t start_br = us->bytes_read;
		int n;
		if (riovcnt == 1) {
			if (!validate_user_ptr((uint64_t)iov[0].iov_base,
					       iov[0].iov_len))
				return -EFAULT;
			n = unix_recv(ufd, iov[0].iov_base, iov[0].iov_len,
				      flags & MSG_DONTWAIT);
		} else {
			/* A record cannot exceed the ring, so neither need
			 * the flattening buffer, whatever the iovecs add up
			 * to. */
			if (total > 65536)
				total = 65536;
			/* Every buffer the record can land in must be one the
			 * copy-out below reaches, before the record is taken. */
			for (int i = 0; i < riovcnt; i++)
				if (iov[i].iov_len &&
				    !user_access_ok((uint64_t)iov[i].iov_base,
						    iov[i].iov_len))
					return -EFAULT;
			uint8_t *flat = (uint8_t *)kalloc(total);
			if (!flat)
				return -ENOMEM;
			n = unix_recv(ufd, flat, total, flags & MSG_DONTWAIT);
			size_t o = 0;
			for (int i = 0; i < riovcnt && (int)o < n; i++) {
				size_t want = iov[i].iov_len;
				if (!want)
					continue;
				if (o + want > (size_t)n)
					want = (size_t)n - o;
				if (!validate_user_ptr(
					    (uint64_t)iov[i].iov_base, want)) {
					kfree(flat);
					return o ? (int)o : -EFAULT;
				}
				copy_to_user(iov[i].iov_base, flat + o, want);
				o += want;
			}
			kfree(flat);
		}
		kmsg->msg_flags = 0;
		if (n <= 0) {
			kmsg->msg_controllen = 0;
			return n;
		}

		/* This record's descriptors, into one SCM_RIGHTS control
		 * message: every one queued at or before the record's start.
		 * Those the control buffer cannot report are released and
		 * MSG_CTRUNC said, never installed unreported. */
		if (unix_take_rights(us, kmsg, start_br, 0, flags) < 0)
			return -EFAULT;
		/* And who sent the record, under SO_PASSCRED. */
		if (unix_cred_at(us, start_br, &cr) &&
		    unix_put_creds(kmsg, ctl_cap, &cr) < 0)
			return -EFAULT;
		return n;
	}

	/* Stream-mode SCM_RIGHTS framing: if a pending fd is queued at byte
     * offset N (in the receiver's bytes_read coordinate system), clamp
     * this recvmsg to either:
     *   - bytes_read < N: deliver only N - bytes_read bytes (no fd this
     *     round; fd waits for the next call);
     *   - bytes_read == N: deliver the fd and at most up to the next
     *     pending fd's offset bytes.
     * This keeps fds aligned with the imsg frame the sender attached them to. */
	int deliver_fd_now = 0;
	uint64_t fd_off = 0;
	/* Where this call starts reading.  Captured before anything is
	 * received, because the pending-fd question has to be asked again
	 * afterwards against this same position -- see below. */
	uint64_t start_br = us->bytes_read;
	int has_fd = (unix_peek_fd_offset(us, &fd_off) == 0);
	if (has_fd) {
		uint64_t br = start_br;
		if (br < fd_off) {
			size_t cap = (size_t)(fd_off - br);
			if (total > cap)
				total = cap;
		} else {
			deliver_fd_now = 1;
			/* Clamp to the offset of the next LATER pending fd, if any,
			 * so we don't pull data past it.
			 *
			 * This looked exactly one slot ahead, modulo 16 -- the
			 * ring's size before it became UNIX_PENDING_FDS.  With
			 * the head in the upper half of the ring that read a
			 * slot from a lap ago, whose offset is always behind
			 * `br', so nothing was clamped: the read ran on into the
			 * next frame and that frame's descriptor stayed queued
			 * until the read AFTER it.  The X server then had a
			 * DRI3 request in hand without its descriptor, failed
			 * it, and gave the late descriptor to the client's next
			 * such request -- every buffer of that connection one
			 * off from then on.  One slot is not enough either: the
			 * descriptors of one sendmsg all carry the same offset,
			 * so the first LATER one can be several slots on. */
			uint64_t irq_flags;
			spin_lock_irqsave(&us->lock, &irq_flags);
			for (int nxt = (us->pending_fd_head + 1) % UNIX_PENDING_FDS;
			     us->pending_fd_head != us->pending_fd_tail &&
			     nxt != us->pending_fd_tail;
			     nxt = (nxt + 1) % UNIX_PENDING_FDS) {
				uint64_t nxt_off = us->fdq->off[nxt];

				if (nxt_off <= br)
					continue;
				size_t cap = (size_t)(nxt_off - br);
				if (total > cap)
					total = cap;
				break;
			}
			spin_unlock_irqrestore(&us->lock, irq_flags);
		}
	}

	/* Under SO_PASSCRED one read never mixes two senders' bytes: it stops
	 * where the sender changes, as it stops for a later frame's
	 * descriptors above. */
	{
		uint64_t cred_off;

		if (unix_cred_next(us, start_br, &cred_off) &&
		    total > (size_t)(cred_off - start_br))
			total = (size_t)(cred_off - start_br);
	}

	/* Receive straight into the caller's iovecs.  unix_recv copies to user
	 * memory itself (with no lock held, so a demand fault may sleep), so
	 * there is nothing to stage through.
	 *
	 * This used to drain into a `static uint8_t rbuf[4096]`: ONE buffer for
	 * the whole system, with no lock.  Two processes reading unix sockets at
	 * the same time overwrote each other's bytes.  libxcb reads EVERY byte
	 * of the X protocol through recvmsg(), so a client got a stream with
	 * another client's data spliced into it and aborted with "[xcb] Unknown
	 * sequence number while processing queue" -- which needed simultaneous
	 * traffic to show up, hence a window resize triggering it.
	 *
	 * Only the first read may block.  Once any byte has been handed over the
	 * call must return what it has, so later iovecs use MSG_DONTWAIT and a
	 * drained ring ends the loop. */
	int got = 0;
	size_t off = 0;
	for (int i = 0; i < riovcnt && off < total; i++) {
		size_t want = iov[i].iov_len;
		if (want == 0)
			continue;
		if (off + want > total)
			want = total - off;
		if (!validate_user_ptr((uint64_t)iov[i].iov_base, want))
			return off ? (int)off : -EFAULT;
		int n = unix_recv(ufd, iov[i].iov_base, want,
				  off ? MSG_DONTWAIT : flags & MSG_DONTWAIT);
		if (n < 0) {
			if (off)
				break; /* keep what was already delivered */
			return n;
		}
		if (n == 0)
			break; /* peer closed, or nothing more queued */
		off += (size_t)n;
		if ((size_t)n < want)
			break; /* ring drained */
	}
	got = (int)off;

	/* Ask again, now that the data is in hand.
	 *
	 * The question "is a descriptor queued for this point in the stream"
	 * was answered above, BEFORE the receive -- and the receive blocks.  A
	 * reader that arrives at an empty socket and waits there is answered
	 * "no descriptor pending" while the sender has not sent anything yet;
	 * the sender then queues the descriptor and writes the byte that goes
	 * with it, the reader wakes and returns that byte, and the answer from
	 * before it slept is the one that decides the call.  The byte arrives
	 * with no control message attached.
	 *
	 * That is a race on which side gets there first, so it fails only
	 * sometimes.  It is what a login over ssh runs into: the monitor
	 * process passes the terminal it just allocated across this socket,
	 * one descriptor with one byte of payload, and the session's half of
	 * the handshake reaches the socket first about as often as not.  It
	 * reads the byte, finds no header on it, gives up -- and the monitor's
	 * own send then fails with a broken pipe because the reader is already
	 * gone.  Which of the two errors gets reported depends on the timing;
	 * the cause is the same either way.
	 *
	 * Re-asking against start_br -- where this call began reading, not
	 * where it ended -- is what makes the answer belong to the bytes being
	 * returned.  A descriptor queued at or before that point accompanies
	 * data this call has already handed over, so it is due now; one queued
	 * after it belongs to a later frame and must wait, exactly as the
	 * clamp above arranges when the answer was known in time. */
	if (!deliver_fd_now && got > 0 &&
	    unix_peek_fd_offset(us, &fd_off) == 0 && fd_off <= start_br)
		deliver_fd_now = 1;

	/* Deliver the pending descriptors due at this point in the stream --
	 * ALL of them, not one.
	 *
	 * One sendmsg may carry several descriptors, and they arrive together
	 * or not at all: the receiver reads one control message and takes what
	 * is in it.  Handing over only the first left the caller holding one
	 * descriptor and, for the rest, whatever its array was initialised to.
	 * A program that initialises to -1 -- which is the careful thing to do
	 * -- then maps -1, gets MAP_FAILED back, and stores THAT as a pointer.
	 * The fault comes much later and somewhere else: at -1 + a field
	 * offset, or as free() of an all-ones pointer, or as a jump into a run
	 * of 0xff.  Every one of those is this, seen from further away.
	 *
	 * The record path a few hundred lines above has always done it this
	 * way, and so does scm_detach_fds() of the stack this one follows:
	 * install as many as the caller's control buffer can report, release
	 * the remainder rather than leaking them into the process unreported,
	 * and say MSG_CTRUNC when any were left behind.
	 *
	 * The stream framing is unchanged: a descriptor is due only if it was
	 * queued at or before the byte offset this call started reading from.
	 * The loop re-asks that for every descriptor, so a later frame's
	 * descriptors stay queued for the read that carries their bytes. */
	kmsg->msg_flags = 0;
	if (deliver_fd_now && kmsg->msg_control &&
	    kmsg->msg_controllen >= CMSG_SPACE(sizeof(int))) {
		/* The head is known to belong to the bytes just delivered
		 * (deliver_fd_now); each further one is asked about in its
		 * own right. */
		if (unix_take_rights(us, kmsg, start_br, 1, flags) < 0)
			return -EFAULT;
	} else {
		kmsg->msg_controllen = 0;
	}
	if (got > 0 && unix_cred_at(us, start_br, &cr) &&
	    unix_put_creds(kmsg, ctl_cap, &cr) < 0)
		return -EFAULT;
	return got;
}

int64_t sys_socket(uint64_t a1, uint64_t a2, uint64_t a3)
{
	/* Both descriptor flags are honoured here.
	 *
	 * SOCK_CLOEXEC was masked off the type and then forgotten, so
	 * a socket asked to close on exec did not -- it was inherited
	 * by every program the process went on to run.  socketpair()
	 * and accept4() both honour it; only this one did not.
	 *
	 * The slot is claimed from 3 upward, as it always has been.
	 * fd_install() would start at 0 and hand out a freed stdio
	 * descriptor, which is correct by the letter of the standard
	 * and a behaviour change this call has never had -- not
	 * something to introduce in passing while fixing a flag. */
	int real_type = (int)a2 & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
	task_t *cur = sched_current();
	int newfd;

	if (!cur)
		return -EFAULT;

	if ((int)a1 == AF_UNIX) {
		unix_socket_t *ufd = NULL;
		int rc = unix_create(real_type, &ufd);

		if (rc < 0)
			return rc;
		if ((int)a2 & SOCK_NONBLOCK) {
			ufd->nonblock = 1;
		}
		newfd = fd_install_from(cur, (vfs_file_t *)ufd, 3);
		if (newfd < 0) {
			unix_close(ufd);
			return newfd;
		}
	} else {
		int sock_idx = sock_create((int)a1, real_type, (int)a3);

		if (sock_idx < 0)
			return sock_idx;
		if ((int)a2 & SOCK_NONBLOCK) {
			net_socket_t *_s = sock_get(sock_idx);

			if (_s)
				_s->nonblock = 1;
		}
		newfd = fd_install_from(cur, MAKE_SOCKET_FD(sock_idx),
					3);
		if (newfd < 0) {
			sock_close(sock_idx);
			return newfd;
		}
	}
	if ((int)a2 & SOCK_CLOEXEC)
		task_set_fd_flags(cur, (unsigned)newfd, FD_CLOEXEC);
	return newfd;
}

int64_t sys_bind(uint64_t a1, uint64_t a2, uint64_t a3)
{
	SOCK_FD_HOLD;
	unix_socket_t *ufd = unix_sock_from_fd(a1);
	if (ufd) {
		/* Validate and copy only the DECLARED length, into a
		 * zeroed structure.
		 *
		 * Requiring the full sizeof(struct sockaddr_un) to be
		 * readable rejects a caller that allocated exactly
		 * SUN_LEN bytes -- which is legal, and which the
		 * address is normally sized by.  Zeroing first means
		 * the untouched tail is deterministic rather than
		 * stack garbage. */
		socklen_t alen = (socklen_t)a3;

		if (alen < sizeof(sa_family_t))
			return -EINVAL;
		if (alen > sizeof(struct sockaddr_un))
			alen = sizeof(struct sockaddr_un);
		if (!validate_user_ptr(a2, alen))
			return -EFAULT;
		struct sockaddr_un kaddr;
		mm_memset(&kaddr, 0, sizeof(kaddr));
		if (copy_from_user(&kaddr, (const void *)a2, alen) != 0)
			return -EFAULT;
		return unix_bind(ufd, &kaddr, alen);
	}
	int idx = sock_idx_from_fd(a1, &sock_held);
	if (idx < 0)
		return idx;
	net_socket_t *fs = sock_family_get(idx);
	if (fs) {
		uint8_t kfa[SOCK_FAMILY_ADDR_MAX];
		int rc = sock_family_addr_in(a2, (socklen_t)a3, kfa);

		if (rc < 0)
			return rc;
		return fs->pops->bind(fs, kfa, (socklen_t)a3);
	}
	struct sockaddr_in kaddr;
	if (!validate_user_ptr(a2, sizeof(struct sockaddr_in)))
		return -EFAULT;
	copy_from_user(&kaddr, (const void *)a2,
		       sizeof(struct sockaddr_in));
	return sock_bind(idx, &kaddr);
}

int64_t sys_listen(uint64_t a1, uint64_t a2)
{
	SOCK_FD_HOLD;
	unix_socket_t *ufd = unix_sock_from_fd(a1);
	if (ufd)
		return unix_listen(ufd, (int)a2);
	int idx = sock_idx_from_fd(a1, &sock_held);
	if (idx < 0)
		return idx;
	return sock_listen(idx, (int)a2);
}

int64_t sys_accept(uint64_t a1, uint64_t a2, uint64_t a3)
{
	SOCK_FD_HOLD;
	unix_socket_t *ufd = unix_sock_from_fd(a1);
	if (ufd) {
		struct sockaddr_un kaddr;
		socklen_t kaddrlen = sizeof(struct sockaddr_un);
		unix_socket_t *new_ufd = NULL;
		int arc = unix_accept(ufd, &kaddr, &kaddrlen, &new_ufd);

		if (arc < 0)
			return arc;
		task_t *cur = sched_current();
		if (!cur) {
			unix_close(new_ufd);
			return -EFAULT;
		}
		/* fd_install_from, not a hand-rolled scan: claiming
		 * the slot and storing the socket must be one locked
		 * step, or two threads accepting on the same listener
		 * at the same moment are handed the same number and
		 * one of the two connections is simply lost.  From 3,
		 * as this call has always allocated. */
		int newfd =
			fd_install_from(cur, (vfs_file_t *)new_ufd, 3);

		if (newfd < 0) {
			unix_close(new_ufd);
			return newfd;
		}
		sock_put_peer_addr(a2, a3, &kaddr, kaddrlen);
		return newfd;
	}
	int idx = sock_idx_from_fd(a1, &sock_held);
	if (idx < 0)
		return idx;
	struct sockaddr_in kaddr;
	socklen_t kaddrlen = sizeof(struct sockaddr_in);
	int new_sock_idx = sock_accept(idx, &kaddr, &kaddrlen);
	if (new_sock_idx < 0)
		return new_sock_idx;
	// Allocate fd for the new accepted socket
	task_t *cur = sched_current();
	if (!cur) {
		sock_close(new_sock_idx);
		return -EFAULT;
	}
	{
		int newfd = fd_install_from(
			cur, MAKE_SOCKET_FD(new_sock_idx), 3);

		if (newfd < 0) {
			sock_close(new_sock_idx);
			return newfd;
		}
		sock_put_peer_addr(a2, a3, &kaddr, kaddrlen);
		return newfd;
	}
}

int64_t sys_connect(uint64_t a1, uint64_t a2, uint64_t a3)
{
	SOCK_FD_HOLD;
	unix_socket_t *ufd = unix_sock_from_fd(a1);
	if (ufd) {
		/* Validate and copy only the DECLARED length, into a
		 * zeroed structure.
		 *
		 * Requiring the full sizeof(struct sockaddr_un) to be
		 * readable rejects a caller that allocated exactly
		 * SUN_LEN bytes -- which is legal, and which the
		 * address is normally sized by.  Zeroing first means
		 * the untouched tail is deterministic rather than
		 * stack garbage. */
		socklen_t alen = (socklen_t)a3;

		if (alen < sizeof(sa_family_t))
			return -EINVAL;
		if (alen > sizeof(struct sockaddr_un))
			alen = sizeof(struct sockaddr_un);
		if (!validate_user_ptr(a2, alen))
			return -EFAULT;
		struct sockaddr_un kaddr;
		mm_memset(&kaddr, 0, sizeof(kaddr));
		if (copy_from_user(&kaddr, (const void *)a2, alen) != 0)
			return -EFAULT;
		return unix_connect(ufd, &kaddr, alen);
	}
	int idx = sock_idx_from_fd(a1, &sock_held);
	if (idx < 0)
		return idx;
	net_socket_t *fs = sock_family_get(idx);
	if (fs) {
		uint8_t kfa[SOCK_FAMILY_ADDR_MAX];
		int rc = sock_family_addr_in(a2, (socklen_t)a3, kfa);

		if (rc < 0)
			return rc;
		return fs->pops->connect(fs, kfa, (socklen_t)a3);
	}
	struct sockaddr_in kaddr;
	if (!validate_user_ptr(a2, sizeof(struct sockaddr_in)))
		return -EFAULT;
	copy_from_user(&kaddr, (const void *)a2,
		       sizeof(struct sockaddr_in));
	return sock_connect(idx, &kaddr);
}

int64_t sys_sendto(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
		   uint64_t a6)
{
	SOCK_FD_HOLD;
	unix_socket_t *ufd = unix_sock_from_fd(a1);
	if (ufd) {
		if (!validate_user_ptr(a2, a3))
			return -EFAULT;
		if (ufd->dgram && a5) {
			/* one datagram to the address given */
			struct iovec iov = { .iov_base = (void *)a2,
					     .iov_len = (size_t)a3 };
			struct sockaddr_un kaddr;
			socklen_t alen = (socklen_t)a6;

			if (alen < sizeof(sa_family_t))
				return -EINVAL;
			if (alen > sizeof(kaddr))
				alen = sizeof(kaddr);
			mm_memset(&kaddr, 0, sizeof(kaddr));
			if (copy_from_user(&kaddr, (const void *)a5, alen))
				return -EFAULT;
			return unix_dgram_send(ufd, &kaddr, alen, &iov, 1,
					       (int)a4, NULL, 0);
		}
		return unix_send(ufd, (const void *)a2, (size_t)a3,
				 (int)a4);
	}
	int idx = sock_idx_from_fd(a1, &sock_held);
	if (idx < 0)
		return idx;
	if (!validate_user_ptr(a2, a3))
		return -EFAULT;
	net_socket_t *fs = sock_family_get(idx);
	if (fs) {
		/* One buffer and the caller's address, as sendmsg gives
		 * them: the address a checked user pointer. */
		struct iovec iov = { .iov_base = (void *)a2, .iov_len = a3 };
		struct msghdr km;
		socklen_t alen = (socklen_t)a6;

		mm_memset(&km, 0, sizeof(km));
		km.msg_iov = &iov;
		km.msg_iovlen = 1;
		if (a5) {
			if (alen > SOCK_FAMILY_ADDR_MAX)
				return -EINVAL;
			if (alen && !validate_user_ptr(a5, alen))
				return -EFAULT;
			km.msg_name = (void *)a5;
			km.msg_namelen = alen;
		}
		return fs->pops->sendmsg(fs, &km, (int)a4);
	}
	struct sockaddr_in kaddr;
	const struct sockaddr_in *dest = NULL;
	if (a5 && validate_user_ptr(a5, sizeof(struct sockaddr_in))) {
		copy_from_user(&kaddr, (const void *)a5,
			       sizeof(struct sockaddr_in));
		dest = &kaddr;
	}
	return sock_sendto(idx, (const void *)a2, (size_t)a3, (int)a4,
			   dest, dest ? sizeof(struct sockaddr_in) : 0);
}

int64_t sys_recvfrom(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5,
		     uint64_t a6)
{
	SOCK_FD_HOLD;
	unix_socket_t *ufd = unix_sock_from_fd(a1);
	if (ufd) {
		if (!validate_user_ptr(a2, a3))
			return -EFAULT;
		if (ufd->dgram) {
			/* one datagram and who sent it: as much of the name
			 * as *addrlen says fits, its real length back */
			struct iovec iov = { .iov_base = (void *)a2,
					     .iov_len = (size_t)a3 };
			struct unix_dgram_rx rx;
			socklen_t given = 0;
			int r;

			if (a5 && a6 &&
			    (!validate_user_ptr(a6, sizeof(socklen_t)) ||
			     copy_from_user(&given, (const void *)a6,
					    sizeof(socklen_t))))
				return -EFAULT;
			if (a5 && a6 && (int)given < 0)
				return -EINVAL;
			r = unix_dgram_recv(ufd, &iov, 1, (int)a4, &rx);
			for (int i = 0; i < rx.nfds; i++)
				fd_release_entry((vfs_file_t *)rx.fds[i]);
			unix_dgram_rx_free(&rx);
			if (r < 0 || !a5 || !a6)
				return r;
			if (given > rx.fromlen)
				given = rx.fromlen;
			if (given && copy_to_user((void *)a5, &rx.from, given))
				return -EFAULT;
			if (copy_to_user((void *)a6, &rx.fromlen,
					 sizeof(socklen_t)))
				return -EFAULT;
			return r;
		}
		return unix_recv(ufd, (void *)a2, (size_t)a3, (int)a4);
	}
	int idx = sock_idx_from_fd(a1, &sock_held);
	if (idx < 0)
		return idx;
	if (!validate_user_ptr(a2, a3))
		return -EFAULT;
	net_socket_t *fs = sock_family_get(idx);
	if (fs) {
		/* The sender's address goes to the caller's buffer, as much
		 * as *addrlen says fits; its real length comes back. */
		struct iovec iov = { .iov_base = (void *)a2, .iov_len = a3 };
		struct msghdr km;
		socklen_t alen = 0;
		int ret;

		mm_memset(&km, 0, sizeof(km));
		km.msg_iov = &iov;
		km.msg_iovlen = 1;
		if (a5 && a6) {
			if (!validate_user_ptr(a6, sizeof(socklen_t)) ||
			    copy_from_user(&alen, (const void *)a6,
					   sizeof(socklen_t)))
				return -EFAULT;
			if ((int)alen < 0)
				return -EINVAL;
			if (alen > SOCK_FAMILY_ADDR_MAX)
				alen = SOCK_FAMILY_ADDR_MAX;
			if (alen && !validate_user_ptr(a5, alen))
				return -EFAULT;
			km.msg_name = (void *)a5;
			km.msg_namelen = alen;
		}
		ret = fs->pops->recvmsg(fs, &km, (int)a4);
		if (ret >= 0 && a5 && a6 &&
		    copy_to_user((void *)a6, &km.msg_namelen,
				 sizeof(socklen_t)))
			return -EFAULT;
		return ret;
	}
	/* a stream does not fill it in */
	struct sockaddr_in kaddr = { 0 };
	socklen_t kaddrlen = sizeof(struct sockaddr_in);
	int ret = sock_recvfrom(idx, (void *)a2, (size_t)a3, (int)a4,
				&kaddr, &kaddrlen);
	if (ret >= 0 && a5 &&
	    validate_user_ptr(a5, sizeof(struct sockaddr_in)))
		copy_to_user((void *)a5, &kaddr,
			     sizeof(struct sockaddr_in));
	return ret;
}

int64_t sys_send(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
	SOCK_FD_HOLD;
	unix_socket_t *ufd = unix_sock_from_fd(a1);
	if (ufd) {
		if (!validate_user_ptr(a2, a3))
			return -EFAULT;
		return unix_send(ufd, (const void *)a2, (size_t)a3,
				 (int)a4);
	}
	int idx = sock_idx_from_fd(a1, &sock_held);
	if (idx < 0)
		return idx;
	if (!validate_user_ptr(a2, a3))
		return -EFAULT;
	return sock_send(idx, (const void *)a2, (size_t)a3, (int)a4);
}

int64_t sys_recv(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
	SOCK_FD_HOLD;
	unix_socket_t *ufd = unix_sock_from_fd(a1);
	if (ufd) {
		if (!validate_user_ptr(a2, a3))
			return -EFAULT;
		return unix_recv(ufd, (void *)a2, (size_t)a3, (int)a4);
	}
	int idx = sock_idx_from_fd(a1, &sock_held);
	if (idx < 0)
		return idx;
	if (!validate_user_ptr(a2, a3))
		return -EFAULT;
	return sock_recv(idx, (void *)a2, (size_t)a3, (int)a4);
}

int64_t sys_shutdown(uint64_t a1, uint64_t a2)
{
	SOCK_FD_HOLD;
	unix_socket_t *ufd = unix_sock_from_fd(a1);
	if (ufd)
		return unix_shutdown(ufd, (int)a2);
	int idx = sock_idx_from_fd(a1, &sock_held);
	if (idx < 0)
		return idx;
	return sock_shutdown(idx, (int)a2);
}

int64_t sys_setsockopt(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
	SOCK_FD_HOLD;
	/* AF_UNIX first, as in every other socket arm.  Going straight
	 * to sock_idx_from_fd() answered -ENOTSOCK for every option on
	 * every local socket, and a caller cannot read that as "option
	 * unsupported" -- it says the descriptor is not a socket, so
	 * the sensible reaction is to abandon it.  PCManFM sets
	 * SO_REUSEADDR on its single-instance socket and bails out of
	 * the same expression as its bind(), which made it exit with
	 * status 1 and no message instead of opening a window. */
	unix_socket_t *ufd = unix_sock_from_fd(a1);
	int idx = 0;

	if (!ufd) {
		idx = sock_idx_from_fd(a1, &sock_held);
		if (idx < 0)
			return idx;
	}
	socklen_t koptlen = (socklen_t)a5;
	uint8_t koptbuf[256] = { 0 };
	if (koptlen > 0) {
		size_t copy_len = koptlen;
		if (!a4)
			return -EFAULT;
		if (!validate_user_ptr(a4, copy_len))
			return -EFAULT;
		if (copy_len > sizeof(koptbuf))
			copy_len = sizeof(koptbuf);
		int copy_rc = copy_from_user(koptbuf, (const void *)a4,
					     copy_len);
		if (copy_rc < 0)
			return copy_rc;
	}
	if (ufd)
		return unix_setsockopt(ufd, (int)a2, (int)a3,
				       koptlen > 0 ?
					       (const void *)koptbuf :
					       NULL,
				       koptlen);
	return sock_setsockopt(
		idx, (int)a2, (int)a3,
		koptlen > 0 ? (const void *)koptbuf : NULL, koptlen);
}

int64_t sys_getsockopt(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
	SOCK_FD_HOLD;
	/* AF_UNIX first — see SYS_SETSOCKOPT above. */
	unix_socket_t *ufd = unix_sock_from_fd(a1);
	int idx = 0;

	if (!ufd) {
		idx = sock_idx_from_fd(a1, &sock_held);
		if (idx < 0)
			return idx;
	}
	socklen_t koptlen = 0;
	uint8_t koptbuf[256] = { 0 };
	if (a5 && validate_user_ptr(a5, sizeof(socklen_t)))
		copy_from_user(&koptlen, (const void *)a5,
			       sizeof(socklen_t));
	if (koptlen > 0) {
		if (!a4)
			return -EFAULT;
		if (!validate_user_ptr(a4, koptlen))
			return -EFAULT;
		if (koptlen > sizeof(koptbuf))
			koptlen = sizeof(koptbuf);
	}
	int ret = ufd ? unix_getsockopt(ufd, (int)a2, (int)a3,
					koptlen > 0 ? (void *)koptbuf :
						      NULL,
					&koptlen) :
			sock_getsockopt(idx, (int)a2, (int)a3,
					koptlen > 0 ? (void *)koptbuf :
						      NULL,
					&koptlen);
	if (ret == 0 && a4 && koptlen > 0)
		copy_to_user((void *)a4, koptbuf, koptlen);
	if (ret == 0 && a5 && validate_user_ptr(a5, sizeof(socklen_t)))
		copy_to_user((void *)a5, &koptlen, sizeof(socklen_t));
	return ret;
}

int64_t sys_getpeername(uint64_t a1, uint64_t a2, uint64_t a3)
{
	SOCK_FD_HOLD;
	/* AF_UNIX first: sock_idx_from_fd() only knows AF_INET, so a
	 * Unix socket used to fail here -- and an X client that cannot
	 * name its own socket cannot choose an authorisation record,
	 * so it sends none and the server rejects it with
	 * "Authorization required, but no authorization protocol
	 * specified".  Neither message mentions getpeername(). */
	unix_socket_t *ufd = unix_sock_from_fd(a1);

	if (ufd) {
		struct sockaddr_un ukaddr;
		socklen_t ulen = sizeof(struct sockaddr_un);
		int uret;

		if (a3 && validate_user_ptr(a3, sizeof(socklen_t)))
			copy_from_user(&ulen, (const void *)a3,
				       sizeof(socklen_t));
		uret = unix_getname(ufd, 1, &ukaddr, &ulen);
		if (uret < 0)
			return uret;
		/* Copy only as much as the caller's buffer holds, but
		 * report the length the address really needs -- that
		 * is how a caller learns to retry with a bigger one. */
		{
			socklen_t cap = ulen;

			if (a3 &&
			    validate_user_ptr(a3, sizeof(socklen_t))) {
				socklen_t given = 0;

				copy_from_user(&given, (const void *)a3,
					       sizeof(socklen_t));
				if (given < cap)
					cap = given;
			}
			if (a2 && cap > 0 && validate_user_ptr(a2, cap))
				copy_to_user((void *)a2, &ukaddr, cap);
			if (a3 &&
			    validate_user_ptr(a3, sizeof(socklen_t)))
				copy_to_user((void *)a3, &ulen,
					     sizeof(socklen_t));
		}
		return 0;
	}

	int idx = sock_idx_from_fd(a1, &sock_held);
	if (idx < 0)
		return idx;
	net_socket_t *fs = sock_family_get(idx);
	if (fs)
		return sock_family_getname(fs, a2, a3, 1);
	struct sockaddr_in kaddr;
	socklen_t kaddrlen = sizeof(struct sockaddr_in);
	int ret = sock_getpeername(idx, &kaddr, &kaddrlen);
	if (ret == 0 && a2 &&
	    validate_user_ptr(a2, sizeof(struct sockaddr_in)))
		copy_to_user((void *)a2, &kaddr,
			     sizeof(struct sockaddr_in));
	if (ret == 0 && a3 && validate_user_ptr(a3, sizeof(socklen_t)))
		copy_to_user((void *)a3, &kaddrlen, sizeof(socklen_t));
	return ret;
}

int64_t sys_getsockname(uint64_t a1, uint64_t a2, uint64_t a3)
{
	SOCK_FD_HOLD;
	/* AF_UNIX first: sock_idx_from_fd() only knows AF_INET, so a
	 * Unix socket used to fail here -- and an X client that cannot
	 * name its own socket cannot choose an authorisation record,
	 * so it sends none and the server rejects it with
	 * "Authorization required, but no authorization protocol
	 * specified".  Neither message mentions getsockname(). */
	unix_socket_t *ufd = unix_sock_from_fd(a1);

	if (ufd) {
		struct sockaddr_un ukaddr;
		socklen_t ulen = sizeof(struct sockaddr_un);
		int uret;

		if (a3 && validate_user_ptr(a3, sizeof(socklen_t)))
			copy_from_user(&ulen, (const void *)a3,
				       sizeof(socklen_t));
		uret = unix_getname(ufd, 0, &ukaddr, &ulen);
		if (uret < 0)
			return uret;
		/* Copy only as much as the caller's buffer holds, but
		 * report the length the address really needs -- that
		 * is how a caller learns to retry with a bigger one. */
		{
			socklen_t cap = ulen;

			if (a3 &&
			    validate_user_ptr(a3, sizeof(socklen_t))) {
				socklen_t given = 0;

				copy_from_user(&given, (const void *)a3,
					       sizeof(socklen_t));
				if (given < cap)
					cap = given;
			}
			if (a2 && cap > 0 && validate_user_ptr(a2, cap))
				copy_to_user((void *)a2, &ukaddr, cap);
			if (a3 &&
			    validate_user_ptr(a3, sizeof(socklen_t)))
				copy_to_user((void *)a3, &ulen,
					     sizeof(socklen_t));
		}
		return 0;
	}

	int idx = sock_idx_from_fd(a1, &sock_held);
	if (idx < 0)
		return idx;
	net_socket_t *fs = sock_family_get(idx);
	if (fs)
		return sock_family_getname(fs, a2, a3, 0);
	struct sockaddr_in kaddr;
	socklen_t kaddrlen = sizeof(struct sockaddr_in);
	int ret = sock_getsockname(idx, &kaddr, &kaddrlen);
	if (ret == 0 && a2 &&
	    validate_user_ptr(a2, sizeof(struct sockaddr_in)))
		copy_to_user((void *)a2, &kaddr,
			     sizeof(struct sockaddr_in));
	if (ret == 0 && a3 && validate_user_ptr(a3, sizeof(socklen_t)))
		copy_to_user((void *)a3, &kaddrlen, sizeof(socklen_t));
	return ret;
}

int64_t sys_socketpair(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
	if (!validate_user_ptr(a4, 2 * sizeof(int)))
		return -EFAULT;
	if ((int)a1 == AF_UNIX) {
		int real_type =
			(int)a2 & ~(SOCK_NONBLOCK | SOCK_CLOEXEC);
		unix_socket_t *usv[2];
		int ret = unix_socketpair(real_type, usv);
		if (ret < 0)
			return ret;
		task_t *cur = sched_current();
		if (!cur) {
			unix_close(usv[0]);
			unix_close(usv[1]);
			return -EFAULT;
		}
		/* Install through fd_install: it claims each slot and
		 * clears the slot's stale FD_CLOEXEC.  The old
		 * hand-rolled scan did neither, so a pair could inherit
		 * close-on-exec from whatever previously used those
		 * slots and vanish across the next exec. */
		int pfd[2];
		uint8_t pflags = ((int)a2 & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
		pfd[0] = fd_install_from_flags(cur, (vfs_file_t *)usv[0], 0,
					       pflags);
		if (pfd[0] < 0) {
			unix_close(usv[0]);
			unix_close(usv[1]);
			return pfd[0];
		}
		pfd[1] = fd_install_from_flags(cur, (vfs_file_t *)usv[1], 0,
					       pflags);
		if (pfd[1] < 0) {
			/* Undo the first install under the table lock: the
			 * slot is shared with every other thread here, and
			 * one of them may have closed it already. */
			if (fd_uninstall(cur, pfd[0], (vfs_file_t *)usv[0]))
				unix_close(usv[0]);
			unix_close(usv[1]);
			return pfd[1];
		}
		if ((int)a2 & SOCK_NONBLOCK) {
			usv[0]->nonblock = 1;
			usv[1]->nonblock = 1;
		}
		copy_to_user((void *)a4, pfd, 2 * sizeof(int));
		return 0;
	}
	int sv[2];
	int ret = sock_socketpair((int)a1, (int)a2, (int)a3, sv);
	if (ret < 0)
		return ret;
	// Allocate two process fds
	task_t *cur = sched_current();
	if (!cur) {
		sock_close(sv[0]);
		sock_close(sv[1]);
		return -EFAULT;
	}
	/* Same as the AF_UNIX path above: install via fd_install so the
	 * slots are claimed atomically and their stale FD_CLOEXEC is
	 * cleared. */
	int ufd[2];
	uint8_t uflags = ((int)a2 & SOCK_CLOEXEC) ? FD_CLOEXEC : 0;
	ufd[0] = fd_install_from_flags(cur, MAKE_SOCKET_FD(sv[0]), 0, uflags);
	if (ufd[0] < 0) {
		sock_close(sv[0]);
		sock_close(sv[1]);
		return ufd[0];
	}
	ufd[1] = fd_install_from_flags(cur, MAKE_SOCKET_FD(sv[1]), 0, uflags);
	if (ufd[1] < 0) {
		/* Undo the first install under the table lock: the slot is
		 * shared with every other thread here, and one of them may
		 * have closed it already. */
		if (fd_uninstall(cur, ufd[0], MAKE_SOCKET_FD(sv[0])))
			sock_close(sv[0]);
		sock_close(sv[1]);
		return ufd[1];
	}
	copy_to_user((void *)a4, ufd, 2 * sizeof(int));
	return 0;
}

int64_t sys_accept4(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
	SOCK_FD_HOLD;
	unix_socket_t *ufd = unix_sock_from_fd(a1);
	if (ufd) {
		struct sockaddr_un kaddr;
		socklen_t kaddrlen = sizeof(struct sockaddr_un);
		unix_socket_t *new_ufd = NULL;
		int arc = unix_accept(ufd, &kaddr, &kaddrlen, &new_ufd);

		if (arc < 0)
			return arc;
		task_t *cur = sched_current();
		if (!cur) {
			unix_close(new_ufd);
			return -EFAULT;
		}
		if ((int)a4 & SOCK_NONBLOCK)
			new_ufd->nonblock = 1;
		/* One locked step, and both flags honoured.
		 * SOCK_CLOEXEC was accepted and then ignored here, so
		 * a connection asked to close on exec was inherited by
		 * every program the process went on to run. */
		int newfd =
			fd_install_from(cur, (vfs_file_t *)new_ufd, 3);

		if (newfd < 0) {
			unix_close(new_ufd);
			return newfd;
		}
		if ((int)a4 & SOCK_CLOEXEC)
			task_set_fd_flags(cur, (unsigned)newfd,
					  FD_CLOEXEC);
		sock_put_peer_addr(a2, a3, &kaddr, kaddrlen);
		return newfd;
	}
	int idx = sock_idx_from_fd(a1, &sock_held);
	if (idx < 0)
		return idx;
	struct sockaddr_in kaddr;
	socklen_t kaddrlen = sizeof(struct sockaddr_in);
	int new_sock_idx =
		sock_accept4(idx, &kaddr, &kaddrlen, (int)a4);
	if (new_sock_idx < 0)
		return new_sock_idx;
	task_t *cur = sched_current();
	if (!cur) {
		sock_close(new_sock_idx);
		return -EFAULT;
	}
	{
		int newfd = fd_install_from(
			cur, MAKE_SOCKET_FD(new_sock_idx), 3);

		if (newfd < 0) {
			sock_close(new_sock_idx);
			return newfd;
		}
		if ((int)a4 & SOCK_CLOEXEC)
			task_set_fd_flags(cur, (unsigned)newfd,
					  FD_CLOEXEC);
		sock_put_peer_addr(a2, a3, &kaddr, kaddrlen);
		return newfd;
	}
}

/* The most iovecs one sendmsg/recvmsg may carry (UIO_MAXIOV). */
#define MSG_MAXIOV 1024

/* For the inet socket paths, which walk a msghdr's memory directly: check
 * every user range it points to -- the address, the control buffer, each
 * iovec's buffer -- and replace the iovec array by a kernel copy, so the
 * entries cannot change after the check.  *kiov_out (kfree) is that copy,
 * NULL when there is none. */
static int msghdr_prepare(struct msghdr *kmsg, struct iovec **kiov_out)
{
	struct iovec *kiov;
	size_t bytes;

	*kiov_out = NULL;
	if (kmsg->msg_iovlen < 0 || kmsg->msg_iovlen > MSG_MAXIOV)
		return -EMSGSIZE;
	/* Every buffer whole, and memory the process could reach itself (no
	 * PROT_NONE page, no hole): the socket layers copy without asking
	 * again. */
	if (kmsg->msg_name && kmsg->msg_namelen &&
	    !user_access_ok((uint64_t)kmsg->msg_name, kmsg->msg_namelen))
		return -EFAULT;
	if (kmsg->msg_control && kmsg->msg_controllen &&
	    !user_access_ok((uint64_t)kmsg->msg_control,
			    kmsg->msg_controllen))
		return -EFAULT;
	if (kmsg->msg_iovlen == 0) {
		kmsg->msg_iov = NULL;
		return 0;
	}
	bytes = (size_t)kmsg->msg_iovlen * sizeof(struct iovec);
	kiov = (struct iovec *)kalloc(bytes);
	if (!kiov)
		return -ENOMEM;
	if (copy_from_user(kiov, kmsg->msg_iov, bytes)) {
		kfree(kiov);
		return -EFAULT;
	}
	for (int i = 0; i < kmsg->msg_iovlen; i++)
		if (kiov[i].iov_len &&
		    !user_access_ok((uint64_t)kiov[i].iov_base,
				    kiov[i].iov_len)) {
			kfree(kiov);
			return -EFAULT;
		}
	kmsg->msg_iov = kiov;
	*kiov_out = kiov;
	return 0;
}

/* One message of sendmsg/sendmmsg on a socket already resolved: `ufd' for
 * AF_UNIX, else the inet socket `idx'. */
static int msg_send_one(unix_socket_t *ufd, int idx, uint64_t umsg, int flags)
{
	struct msghdr kmsg;
	struct iovec *kiov;
	int r;

	if (!validate_user_ptr(umsg, sizeof(struct msghdr)))
		return -EFAULT;
	if (copy_from_user(&kmsg, (const void *)umsg, sizeof(struct msghdr)))
		return -EFAULT;
	if (ufd)
		return unix_do_sendmsg(ufd, &kmsg, flags);
	r = msghdr_prepare(&kmsg, &kiov);
	if (r < 0)
		return r;
	r = sock_sendmsg(idx, &kmsg, flags);
	if (kiov)
		kfree(kiov);
	return r;
}

/* The receiving half: the caller's header gets the results back. */
static int msg_recv_one(unix_socket_t *ufd, int idx, uint64_t umsg, int flags)
{
	struct msghdr kmsg;
	struct iovec *uiov, *kiov;
	int ret;

	if (!validate_user_ptr(umsg, sizeof(struct msghdr)))
		return -EFAULT;
	if (copy_from_user(&kmsg, (const void *)umsg, sizeof(struct msghdr)))
		return -EFAULT;
	if (ufd) {
		ret = unix_do_recvmsg(ufd, &kmsg, flags);
		if (ret >= 0)
			copy_to_user((void *)umsg, &kmsg, sizeof(struct msghdr));
		return ret;
	}
	uiov = kmsg.msg_iov;
	ret = msghdr_prepare(&kmsg, &kiov);
	if (ret < 0)
		return ret;
	ret = sock_recvmsg(idx, &kmsg, flags);
	if (kiov)
		kfree(kiov);
	/* The caller's header gets its own iovec pointer back, not the
	 * kernel copy's. */
	kmsg.msg_iov = uiov;
	if (ret >= 0)
		copy_to_user((void *)umsg, &kmsg, sizeof(struct msghdr));
	return ret;
}

/* Resolve the socket of a msg call once: AF_UNIX (parked on the task) or
 * inet (held in *held).  Returns the inet index, 0 for AF_UNIX (*ufd set),
 * or -errno. */
static int msg_sock_resolve(uint64_t fd, unix_socket_t **ufd,
			    vfs_file_t **held)
{
	*ufd = unix_sock_from_fd(fd);
	if (*ufd)
		return 0;
	return sock_idx_from_fd(fd, held);
}

int64_t sys_sendmsg(uint64_t a1, uint64_t a2, uint64_t a3)
{
	SOCK_FD_HOLD;
	unix_socket_t *ufd;

	if (!validate_user_ptr(a2, sizeof(struct msghdr)))
		return -EFAULT;
	int idx = msg_sock_resolve(a1, &ufd, &sock_held);
	if (idx < 0)
		return idx;
	return msg_send_one(ufd, idx, a2, (int)a3);
}

int64_t sys_recvmsg(uint64_t a1, uint64_t a2, uint64_t a3)
{
	SOCK_FD_HOLD;
	unix_socket_t *ufd;

	if (!validate_user_ptr(a2, sizeof(struct msghdr)))
		return -EFAULT;
	int idx = msg_sock_resolve(a1, &ufd, &sock_held);
	if (idx < 0)
		return idx;
	return msg_recv_one(ufd, idx, a2, (int)a3);
}

/* struct mmsghdr: a message header and the length of its message. */
struct mmsghdr {
	struct msghdr msg_hdr;
	unsigned int msg_len;
};

/* The most messages one call handles (UIO_MAXIOV, as everywhere). */
#define MMSG_MAX 1024

/* sendmmsg(fd, vec, vlen, flags): the messages in order until one fails.
 * Returns how many were sent, or the error when the first one failed. */
int64_t sys_sendmmsg(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
	SOCK_FD_HOLD;
	unix_socket_t *ufd;
	unsigned vlen = (unsigned)a3;
	unsigned i;
	int idx, r = 0;

	if (vlen > MMSG_MAX)
		vlen = MMSG_MAX;
	idx = msg_sock_resolve(a1, &ufd, &sock_held);
	if (idx < 0)
		return idx;
	if (vlen && !validate_user_ptr(a2, (size_t)vlen * sizeof(struct mmsghdr)))
		return -EFAULT;
	for (i = 0; i < vlen; i++) {
		uint64_t m = a2 + (uint64_t)i * sizeof(struct mmsghdr);
		unsigned len;

		r = msg_send_one(ufd, idx, m, (int)a4);
		if (r < 0)
			break;
		len = (unsigned)r;
		if (copy_to_user((void *)(m + __builtin_offsetof(struct mmsghdr,
								 msg_len)),
				 &len, sizeof(len))) {
			r = -EFAULT;
			break;
		}
	}
	return i ? (int64_t)i : (int64_t)r;
}

/* recvmmsg(fd, vec, vlen, flags, timeout): up to vlen messages.  The
 * timeout is looked at after each message, as everywhere -- it does not
 * bound the wait for the first one (SO_RCVTIMEO does) -- and the time left
 * is written back. */
int64_t sys_recvmmsg(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4,
		     uint64_t a5)
{
	SOCK_FD_HOLD;
	unix_socket_t *ufd;
	unsigned vlen = (unsigned)a3;
	int flags = (int)a4;
	uint64_t deadline = 0, start = 0;
	int64_t tmo[2] = { 0, 0 };
	int forever = 0; // the timeout lies beyond what the clock counts
	unsigned i;
	int idx, r = 0;

	if (vlen > MMSG_MAX)
		vlen = MMSG_MAX;
	if (a5) {
		if (!validate_user_ptr(a5, sizeof(tmo)) ||
		    copy_from_user(tmo, (void *)a5, sizeof(tmo)))
			return -EFAULT;
		if (tmo[0] < 0 || tmo[1] < 0 || tmo[1] >= 1000000000LL)
			return -EINVAL;
		start = hrtimer_now_ns();
		forever = net_ts_deadline(start, tmo[0], tmo[1], &deadline);
	}
	idx = msg_sock_resolve(a1, &ufd, &sock_held);
	if (idx < 0)
		return idx;
	if (vlen && !validate_user_ptr(a2, (size_t)vlen * sizeof(struct mmsghdr)))
		return -EFAULT;
	for (i = 0; i < vlen; i++) {
		uint64_t m = a2 + (uint64_t)i * sizeof(struct mmsghdr);
		int f = flags & ~MSG_WAITFORONE;
		unsigned len;

		if (i && (flags & MSG_WAITFORONE))
			f |= MSG_DONTWAIT;
		r = msg_recv_one(ufd, idx, m, f);
		if (r < 0)
			break;
		len = (unsigned)r;
		if (copy_to_user((void *)(m + __builtin_offsetof(struct mmsghdr,
								 msg_len)),
				 &len, sizeof(len))) {
			r = -EFAULT;
			break;
		}
		/* Out-of-band data ends the batch. */
		{
			int mf = 0;

			copy_from_user(&mf,
				       (void *)(m + __builtin_offsetof(
							   struct msghdr,
							   msg_flags)),
				       sizeof(mf));
			if (mf & MSG_OOB) {
				i++;
				break;
			}
		}
		if (a5 && !forever && hrtimer_now_ns() >= deadline) {
			i++;
			break;
		}
	}
	if (a5) {
		int64_t ts[2];

		net_ts_left(hrtimer_now_ns(), start, deadline, forever, tmo[0],
			    tmo[1], ts);
		copy_to_user((void *)a5, ts, sizeof(ts));
	}
	/* A failure after some messages is not reported: the caller gets
	 * what was received, and the next call meets the condition again. */
	return i ? (int64_t)i : (int64_t)r;
}

int64_t sys_sendfile(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
	int64_t koffset = 0;
	int64_t *koffp = NULL;
	if (a3) {
		if (!validate_user_ptr(a3, sizeof(int64_t)))
			return -EFAULT;
		copy_from_user(&koffset, (void *)a3, sizeof(int64_t));
		koffp = &koffset;
	}
	int ret = sock_sendfile((int)a1, (int)a2, koffp, (size_t)a4);
	if (a3 && ret >= 0) {
		copy_to_user((void *)a3, &koffset, sizeof(int64_t));
	}
	return ret;
}

int64_t sys_dns_resolve(uint64_t a1, uint64_t a2)
{
	if (!validate_user_ptr(a1, 1))
		return -EFAULT;
	if (!validate_user_ptr(a2, sizeof(uint32_t)))
		return -EFAULT;
	// Copy hostname from user space (max 255 chars).
	// Copy page-by-page to avoid faulting across page boundaries.
	char khost[256];
	size_t off = 0;
	/* Never past the end of user space, wherever the string starts. */
	size_t lim = 255;
	if (user_range_room(a1) < lim)
		lim = (size_t)user_range_room(a1);
	khost[0] = '\0';
	while (off < lim) {
		uintptr_t addr = a1 + off;
		// Check that the page containing this byte is one the process
		// can read (faulted in if need be; not PROT_NONE, not a hole)
		if (mm_user_access_prefix(addr, 1, 1) != 1)
			break;
		// Copy up to end of this page (or remaining buffer)
		size_t page_end = (addr | 0xFFF) + 1;
		size_t chunk = page_end - addr;
		if (off + chunk > lim)
			chunk = lim - off;
		int done = 0;
		smap_disable();
		for (size_t j = 0; j < chunk; j++) {
			khost[off] = ((const char *)a1)[off];
			if (khost[off] == '\0') {
				done = 1;
				break;
			}
			off++;
		}
		smap_enable();
		if (done)
			break;
	}
	khost[off] = '\0';
	if (off == 0)
		return -EFAULT;
	uint32_t ip = 0;
	int ret = dns_resolve(khost, &ip);
	if (ret == 0) {
		copy_to_user((void *)a2, &ip, sizeof(uint32_t));
	}
	return ret;
}

int64_t sys_net_getinfo(uint64_t a1, uint64_t a2, uint64_t a3)
{
	int subcmd = (int)a1;
	if (!validate_user_ptr(a2, 1))
		return -EFAULT;
	int max_entries = (int)a3;
	if (max_entries <= 0)
		return -EINVAL;

	switch (subcmd) {
	case NET_GET_ARP_TABLE: {
		size_t sz =
			(size_t)max_entries * sizeof(net_arp_info_t);
		if (!validate_user_ptr(a2, sz))
			return -EFAULT;
		net_arp_info_t kbuf[64];
		int n = max_entries > 64 ? 64 : max_entries;
		int count = net_get_arp_table(kbuf, n);
		copy_to_user((void *)a2, kbuf,
			     (size_t)count * sizeof(net_arp_info_t));
		return count;
	}
	case NET_GET_ROUTE_TABLE: {
		size_t sz =
			(size_t)max_entries * sizeof(net_route_info_t);
		if (!validate_user_ptr(a2, sz))
			return -EFAULT;
		/* zeros: there is room between and behind the fields */
		net_route_info_t kbuf[32] = { 0 };
		int n = max_entries > 32 ? 32 : max_entries;
		int count = net_get_route_table(kbuf, n);
		copy_to_user((void *)a2, kbuf,
			     (size_t)count * sizeof(net_route_info_t));
		return count;
	}
	case NET_GET_TCP_CONNECTIONS: {
		size_t sz =
			(size_t)max_entries * sizeof(net_tcp_info_t);
		if (!validate_user_ptr(a2, sz))
			return -EFAULT;
		net_tcp_info_t kbuf[64] = { 0 };
		int n = max_entries > 64 ? 64 : max_entries;
		int count = net_get_tcp_connections(kbuf, n);
		copy_to_user((void *)a2, kbuf,
			     (size_t)count * sizeof(net_tcp_info_t));
		return count;
	}
	case NET_GET_UDP_SOCKETS: {
		size_t sz =
			(size_t)max_entries * sizeof(net_udp_info_t);
		if (!validate_user_ptr(a2, sz))
			return -EFAULT;
		net_udp_info_t kbuf[64] = { 0 };
		int n = max_entries > 64 ? 64 : max_entries;
		int count = net_get_udp_sockets(kbuf, n);
		copy_to_user((void *)a2, kbuf,
			     (size_t)count * sizeof(net_udp_info_t));
		return count;
	}
	case NET_GET_IFACE_STATS: {
		size_t sz =
			(size_t)max_entries * sizeof(net_iface_info_t);
		if (!validate_user_ptr(a2, sz))
			return -EFAULT;
		net_iface_info_t kbuf[8] = { 0 };
		int n = max_entries > 8 ? 8 : max_entries;
		int count = net_get_iface_info(kbuf, n);
		copy_to_user((void *)a2, kbuf,
			     (size_t)count * sizeof(net_iface_info_t));
		return count;
	}
	case NET_GET_NETSTATS: {
		if (!validate_user_ptr(a2, sizeof(net_stats_info_t)))
			return -EFAULT;
		net_stats_info_t kbuf;
		if (net_get_stats(&kbuf) != 0)
			return -EINVAL;
		copy_to_user((void *)a2, &kbuf,
			     sizeof(net_stats_info_t));
		return 1;
	}
	case NET_DNS_QUERY: {
		if (!validate_user_ptr(a2, sizeof(dns_query_buf_t)))
			return -EFAULT;
		dns_query_buf_t kbuf;
		copy_from_user(&kbuf, (void *)a2,
			       sizeof(dns_query_buf_t));
		kbuf.name[255] = '\0';
		int rlen = dns_query_raw(kbuf.name, kbuf.qtype,
					 kbuf.response, 512);
		kbuf.response_len = rlen;
		copy_to_user((void *)a2, &kbuf,
			     sizeof(dns_query_buf_t));
		return rlen > 0 ? 0 : rlen;
	}
	default:
		return -EINVAL;
	}
}

static int64_t dhcp_control_dev(int subcmd, net_device_t *dev);

/* a2: the interface index the command is about (dhclient eth0); 0 the
 * default device, as before interfaces could be named. */
int64_t sys_dhcp_control(uint64_t a1, uint64_t a2)
{
	int subcmd = (int)a1;
	int64_t rc;
	net_device_t *dev;

	/* DISCOVER/RELEASE/RENEW reconfigure the interface address and
	 * are privileged; STATUS is read-only and open to all. */
	if (subcmd != DHCP_CMD_STATUS && !capable())
		return -EPERM;
	if (a2 > 0x7FFFFFFFu)
		return -ENODEV;
	if (a2 == 0) {
		dev = net_get_default_device();
		return dev ? dhcp_control_dev(subcmd, dev) : -ENETDOWN;
	}
	dev = dev_get_by_index((int)a2);
	if (!dev)
		return -ENODEV;
	/* the kernel's client runs on wired links only; a wireless one
	 * gets its address from the network manager */
	rc = netdev_is_wireless(dev) || dev == net_get_loopback() ?
		     -EOPNOTSUPP :
		     dhcp_control_dev(subcmd, dev);
	dev_put(dev);
	return rc;
}

static int64_t dhcp_control_dev(int subcmd, net_device_t *dev)
{
	switch (subcmd) {
	case DHCP_CMD_DISCOVER:
		return dhcp_discover(dev);
	case DHCP_CMD_RELEASE:
		return dhcp_release(dev);
	case DHCP_CMD_RENEW:
		return dhcp_renew(dev);
	case DHCP_CMD_STATUS:
		return dhcp_get_status();
	default:
		return -EINVAL;
	}
}

int64_t sys_raw_send(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
	// a1 = subcmd (1=ICMP echo, 2=ARP request)
	// a2 = dst_ip, a3 = id/seq packed, a4 = ttl, a5 = data_ptr (optional,
	// not used: the echo always carries the 56-byte pattern below)
	int subcmd = (int)a1;

	(void)a5;
	if (subcmd == 1) {
		// ICMP echo: a2=dst_ip, a3=id<<16|seq, a4=ttl
		uint32_t dst_ip = (uint32_t)a2;
		uint16_t id = (uint16_t)(a3 >> 16);
		uint16_t seq = (uint16_t)(a3 & 0xFFFF);
		uint8_t ttl = (uint8_t)a4;
		if (ttl == 0)
			ttl = 64;
		// 56 bytes of padding data
		uint8_t pad[56];
		for (int pi = 0; pi < 56; pi++)
			pad[pi] = (uint8_t)pi;
		/* Routed like any unbound socket's datagram: out of the
		 * device the table picks for dst_ip (Wi-Fi while the cable
		 * is out), not the first registered one. */
		int send_ret = icmp_send_echo(NULL, dst_ip, id, seq, pad,
					      56, ttl);
		loopback_process_pending();
		return send_ret;
	} else if (subcmd == 2) {
		// ARP request: a2=target_ip
		uint32_t target_ip = (uint32_t)a2;
		// on the device the target is routed through
		net_device_t *dev = ip_route_dev(target_ip);

		if (!dev)
			return -ENETDOWN;
		return arp_send_request(dev, target_ip);
	}
	return -EINVAL;
}

int64_t sys_raw_recv(uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4)
{
	// a1 = subcmd (1=ICMP reply, 2=ARP reply)
	// a2 = ptr to result struct, a3 = expected_id or target_ip,
	// a4 = timeout in MILLISECONDS (0 = default).
	//
	// Milliseconds, not ticks: the tick rate is measured at boot
	// and is not a number userspace can know, yet this used to take
	// a tick count -- so ping, arping and traceroute each did their
	// own `seconds * 100' and every one of them waited for the
	// wrong length of time on a machine whose rate was not 100Hz.
	int subcmd = (int)a1;
	if (subcmd == 1) {
		// ICMP reply
		if (!validate_user_ptr(a2, 24))
			return -EFAULT;
		uint32_t src_ip = 0;
		uint8_t type = 0, code = 0, recv_ttl = 0;
		uint16_t seq = 0;
		uint16_t expected_id = (uint16_t)(a3 >> 16);
		uint16_t expected_seq = (uint16_t)(a3 & 0xFFFF);
		uint64_t timeout = timer_ms_to_ticks(a4 ? a4 : 5000);
		uint64_t rtt_us = 0;
		int ret = icmp_recv_reply(&src_ip, expected_id, &type,
					  &code, &seq, timeout, &rtt_us,
					  expected_seq, &recv_ttl);
		if (ret == 0) {
			// Pack result: [src_ip(4), type(1), code(1), seq(2), rtt_us(8), ttl(1), pad(7)]
			uint8_t result[24];
			for (int i = 0; i < 24; i++)
				result[i] = 0;
			result[0] = (src_ip >> 24) & 0xFF;
			result[1] = (src_ip >> 16) & 0xFF;
			result[2] = (src_ip >> 8) & 0xFF;
			result[3] = src_ip & 0xFF;
			result[4] = type;
			result[5] = code;
			result[6] = (seq >> 8) & 0xFF;
			result[7] = seq & 0xFF;
			// Pack RTT in microseconds (little-endian uint64_t)
			for (int i = 0; i < 8; i++)
				result[8 + i] =
					(rtt_us >> (i * 8)) & 0xFF;
			result[16] = recv_ttl;
			copy_to_user((void *)a2, result, 24);
		}
		return ret;
	} else if (subcmd == 2) {
		// ARP reply
		if (!validate_user_ptr(a2, 6))
			return -EFAULT;
		uint32_t target_ip = (uint32_t)a3;
		uint64_t timeout = timer_ms_to_ticks(a4 ? a4 : 5000);
		uint8_t mac[6];
		int ret = arp_recv_reply(target_ip, mac, timeout);
		if (ret == 0) {
			copy_to_user((void *)a2, mac, 6);
		}
		return ret;
	}
	return -EINVAL;
}

int64_t sys_dns_resolve_reverse(uint64_t a1, uint64_t a2, uint64_t a3)
{
	// a1 = IP address in network byte order
	// a2 = pointer to output hostname buffer (user)
	// a3 = max length of output buffer
	uint32_t ip_nbo = (uint32_t)a1;
	int maxlen = (int)a3;
	if (maxlen <= 0 || maxlen > 256)
		return -EINVAL;
	if (!validate_user_ptr(a2, (size_t)maxlen))
		return -EFAULT;

	char kbuf[256];
	int ret = dns_resolve_reverse(ip_nbo, kbuf, sizeof(kbuf));
	if (ret == 0) {
		// Copy result to user space
		size_t slen = 0;
		while (kbuf[slen])
			slen++;
		if ((int)(slen + 1) > maxlen)
			return -ENAMETOOLONG;
		copy_to_user((void *)a2, kbuf, slen + 1);
	}
	return ret;
}

int64_t sys_set_dns_server(uint64_t a1, uint64_t a2)
{
	// a1 = ifname (user, NUL-terminated, may be NULL/empty for "all")
	// a2 = IPv4 address in network byte order (0 to clear)
	// RFC 3493: install resolver server.  Used by the userland
	// /etc/resolv.conf parser at boot before DHCP completes, and
	// by `dhclient` for manual overrides.
	/* Stored in host byte order like every other address of a device
	 * (net.h); the call takes network order. */
	uint32_t ip = net_ntohl((uint32_t)a2);
	char ifname[16] = { 0 };
	int have_name = 0;
	/* The system resolver: changing it redirects every lookup on the
	 * machine, so it is for root only (an unprivileged res_init() gets
	 * EPERM and keeps using what root configured). */
	if (!capable())
		return -EPERM;
	if (a1) {
		if (!validate_user_ptr(a1, 1))
			return -EFAULT;
		copy_from_user(ifname, (void *)a1, sizeof(ifname) - 1);
		ifname[sizeof(ifname) - 1] = 0;
		if (ifname[0])
			have_name = 1;
	}
	int updated = 0;
	for (int i = 0; i < net_device_count(); i++) {
		net_device_t *d = net_get_device(i);
		if (!d)
			continue;
		if (have_name) {
			int match = 1;
			for (int k = 0; k < 16; k++) {
				if (d->name[k] != ifname[k]) {
					match = 0;
					break;
				}
				if (!ifname[k])
					break;
			}
			if (!match)
				continue;
		}
		d->dns_server = ip;
		updated++;
	}
	// Loopback too, so test_libc on loopback still has a resolver.
	net_device_t *lo = net_get_loopback();
	if (lo &&
	    (!have_name || (ifname[0] == 'l' && ifname[1] == 'o' &&
			    ifname[2] == 0))) {
		lo->dns_server = ip;
		updated++;
	}
	return updated > 0 ? 0 : -ENODEV;
}
