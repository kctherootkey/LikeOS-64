// LikeOS -- the ioctl dispatcher.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/memory.h>
#include <kernel/ke/pipe.h>
#include <kernel/fs/devfs.h>
#include <kernel/fs/icache.h>
#include <kernel/net/net.h>
#include <kernel/ke/uaccess.h>
#include <kernel/fs/file.h>

static int64_t ioctl_held(task_t *cur, vfs_file_t *file, uint64_t fd,
			  uint64_t req, uint64_t argp);

int64_t sys_ioctl(uint64_t fd, uint64_t req, uint64_t argp)
{
	task_t *cur = sched_current();
	vfs_file_t *file;
	int64_t ret;

	if (!cur)
		return -EFAULT;
	/* Held across the whole dispatch: every arm below dereferences it or
	 * hands it to a device driver, and all of them can sleep.  A NULL
	 * result is not an error here -- an unredirected standard descriptor
	 * is an empty slot, which the terminal arms handle. */
	file = fdget(cur, (int)fd);
	ret = ioctl_held(cur, file, fd, req, argp);
	if (file)
		fdput(file);
	return ret;
}

static int64_t ioctl_held(task_t *cur, vfs_file_t *file, uint64_t fd,
			  uint64_t req, uint64_t argp)
{
	if (file && !fd_is_special(file) && file_is_path_only(file))
		return -EBADF;

	// Socket fd markers - route to network ioctl handler
	if (file && IS_SOCKET_FD(file)) {
		int idx = SOCKET_FD_IDX(file);
		size_t arg_len = 0;
		switch (req) {
		case SIOCGIFCONF:
			arg_len = sizeof(struct ifconf);
			break;
		case SIOCGIFFLAGS:
		case SIOCSIFFLAGS:
		case SIOCGIFADDR:
		case SIOCSIFADDR:
		case SIOCGIFNETMASK:
		case SIOCSIFNETMASK:
		case SIOCGIFBRDADDR:
		case SIOCSIFBRDADDR:
		case SIOCGIFMTU:
		case SIOCSIFMTU:
		case SIOCGIFHWADDR:
		case SIOCGIFINDEX:
		case SIOCGIFNAME:
		case SIOCGIFMETRIC:
		case SIOCSIFHWADDR:
		case SIOCGIFTXQLEN:
		case SIOCSIFTXQLEN:
		case SIOCGIWNAME: /* struct iwreq: the same 32 bytes */
		case SIOCETHTOOL: /* the command record is copied by the handler */
			arg_len = sizeof(struct ifreq);
			break;
		case 0x5421: /* FIONBIO */
		case 0x541B: /* FIONREAD, SIOCINQ */
		case SIOCOUTQ:
		case SIOCOUTQNSD:
		case SIOCATMARK:
		case SIOCGIFCOUNT:
			arg_len = sizeof(int);
			break;
		case SIOCGARP:
		case SIOCSARP:
		case SIOCDARP:
			arg_len = sizeof(struct arpreq);
			break;
		case SIOCADDRT:
		case SIOCDELRT:
			arg_len = sizeof(struct rtentry);
			break;
		default:
			/* The handler touches no argument for the rest. */
			arg_len = 0;
			break;
		}
		if (arg_len > 0) {
			if (!argp)
				return -EFAULT;
			if (!user_access_ok(argp, arg_len))
				return -EFAULT;
		}
		/* SIOCGIFCONF writes through the buffer pointer INSIDE the
		 * argument: the handler gets a kernel copy of the header whose
		 * buffer was checked for the length it claims, so the program
		 * cannot point it elsewhere after the check; the resulting
		 * length is copied back. */
		if (req == SIOCGIFCONF) {
			struct ifconf kifc;

			if (copy_from_user(&kifc, (void *)argp, sizeof(kifc)))
				return -EFAULT;
			if (kifc.ifc_buf && kifc.ifc_len > 0 &&
			    !user_access_ok((uint64_t)kifc.ifc_buf,
					    (size_t)kifc.ifc_len))
				return -EFAULT;
			smap_disable();
			int64_t r = sock_ioctl_net(idx, (unsigned long)req,
						   &kifc);
			smap_enable();
			if (r == 0 &&
			    copy_to_user((void *)argp, &kifc.ifc_len,
					 sizeof(kifc.ifc_len)))
				return -EFAULT;
			return r;
		}
		/* Mutating interface configuration (address, netmask, flags, MTU)
		 * is a privileged, system-wide change; the query ioctls are not. */
		switch (req) {
		case SIOCSIFFLAGS:
		case SIOCSIFADDR:
		case SIOCSIFNETMASK:
		case SIOCSIFBRDADDR:
		case SIOCSIFMTU:
		case SIOCSIFHWADDR:
		case SIOCSIFTXQLEN:
			if (!capable())
				return -EPERM;
			break;
		default:
			break;
		}
		smap_disable();
		int64_t ret =
			sock_ioctl_net(idx, (unsigned long)req, (void *)argp);
		smap_enable();
		return ret;
	}

	if (task_fd_is_console(cur, fd)) {
		tty_t *tty = cur->ctty ? cur->ctty : tty_get_console();
		return tty_ioctl(tty, (unsigned long)req, (void *)argp, cur);
	}
	/* Duplicated stdio markers: dup()/SCM_RIGHTS store the marker value
     * (1, 2 or 3 = oldfd+1) into the fd_table.  These should still be
     * routed to the controlling TTY, otherwise isatty()/tcgetattr() on
     * a dup'd stdin/stdout/stderr would fail. */
	if (file) {
		uintptr_t mk = (uintptr_t)file;
		if (mk >= 1 && mk <= 3) {
			tty_t *tty = cur->ctty ? cur->ctty : tty_get_console();
			return tty_ioctl(tty, (unsigned long)req, (void *)argp,
					 cur);
		}
	}
	if (!file) {
		return -EBADF;
	}

	/* AF_UNIX and epoll descriptors are fd-table MARKERS (small tagged
	 * integers), not vfs_file pointers, and a pipe end is a pipe object
	 * rather than a devfs file.  All three have to be classified HERE:
	 * the devfs fallthrough below dereferences whatever it is handed, so
	 * an ioctl() on a unix socket faulted the kernel on the marker value
	 * itself (scp hit this — ssh probes its socketpair with tcgetattr).
	 * The numeric marker tests come first because they dereference
	 * nothing. */
	if (unix_sock_is(file)) {
		unix_socket_t *us = (unix_socket_t *)file;
		if (!us)
			return -EBADF;
		if (req == 0x5421 /* FIONBIO */) {
			if (!argp || !validate_user_ptr(argp, sizeof(int)))
				return -EFAULT;
			int on = 0;
			if (copy_from_user(&on, (void *)argp, sizeof(on)) != 0)
				return -EFAULT;
			us->nonblock = on ? 1 : 0;
			return 0;
		}
		/* A datagram socket: the next datagram's length and what it
		 * sent that is still unread (SIOCINQ, SIOCOUTQ). */
		if (us->dgram && (req == 0x541B || req == 0x5411)) {
			int v = 0;
			int r = unix_dgram_ioctl(us, (unsigned long)req, &v);

			if (r < 0)
				return r;
			if (!argp || !validate_user_ptr(argp, sizeof(int)) ||
			    copy_to_user((void *)argp, &v, sizeof(v)))
				return -EFAULT;
			return 0;
		}
		/* A stream or SEQPACKET socket: its unread bytes (SIOCINQ).
		 * A SyncSocket's reader (Chromium's audio) asks this before
		 * every receive and takes an error for "nothing there". */
		if (!us->dgram && req == 0x541B) {
			int v = 0;
			int r = unix_stream_inq(us, &v);

			if (r < 0)
				return r;
			if (!argp || !validate_user_ptr(argp, sizeof(int)) ||
			    copy_to_user((void *)argp, &v, sizeof(v)))
				return -EFAULT;
			return 0;
		}
		/* Not a terminal: what tcgetattr()/isatty() expect to see. */
		return -ENOTTY;
	}
	if (IS_EPOLL_FD(file))
		return -ENOTTY;
	if (pipe_is_end(file)) {
		/* FIONBIO: fcntl(F_SETFL, O_NONBLOCK) by ioctl, on this end. */
		if (req == 0x5421 /* FIONBIO */) {
			pipe_end_t *end = (pipe_end_t *)file;
			int on = 0;

			if (!argp || !validate_user_ptr(argp, sizeof(int)))
				return -EFAULT;
			if (copy_from_user(&on, (void *)argp, sizeof(on)) != 0)
				return -EFAULT;
			end->flags = on ? (end->flags | O_NONBLOCK) :
					  (end->flags & ~(uint32_t)O_NONBLOCK);
			return 0;
		}
		return -ENOTTY;
	}

	/* A file of a filesystem with requests of its own (ext4's resize). */
	if (file->ops && file->ops->ioctl)
		return file->ops->ioctl(file, (unsigned long)req, (void *)argp,
					cur);
	return devfs_ioctl(file, (unsigned long)req, (void *)argp, cur);
}
