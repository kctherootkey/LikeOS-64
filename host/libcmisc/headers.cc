/*
 * Compile-only check of C library headers as C++ sees them (C++20, clang,
 * -Wall -Wextra -Werror -Wunsafe-buffer-usage, the C library's include
 * directory as a system directory, as Chromium builds against it).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <stddef.h>
#include <stdlib.h>
#include <malloc.h>
#include <sys/syscall.h>
#include <linux/net.h>
#include <sys/socket.h>
#include <signal.h>
#include <sys/ptrace.h>
#include <asm/ptrace-abi.h>
#include <asm/prctl.h>
#include <sched.h>
#include <linux/ioctl.h>
#include <sys/ioctl.h>
#include <linux/kcmp.h>
#include <linux/mman.h>
#include <linux/fs.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <glob.h>
#include <linux/wireless.h>
#include <linux/unistd.h>
#include <linux/random.h>
#include <sys/random.h>
#include <sys/user.h>
#include <elf.h>

/* NULL is __null: an integer constant that also converts to any pointer.
 * With nullptr, the construction below is ambiguous (three pointer
 * constructors), and the integer overload set has no match. */
struct Arg {
	Arg(int) {}
	Arg(long) {}
	Arg(const char *) {}
	Arg(const wchar_t *) {}
	Arg(const void *) {}
};
static Arg null_arg(NULL);
static_assert(sizeof(NULL) == sizeof(void *), "NULL is pointer-sized");
static const char *null_ptr = NULL;

/* The allocator family is noexcept, and a replacement defined with __THROW
 * matches its declaration. */
static_assert(noexcept(malloc(1)) && noexcept(free(nullptr)) &&
		      noexcept(calloc(1, 1)) && noexcept(realloc(nullptr, 1)) &&
		      noexcept(aligned_alloc(16, 16)) &&
		      noexcept(memalign(16, 16)) && noexcept(valloc(1)) &&
		      noexcept(pvalloc(1)) &&
		      noexcept(malloc_usable_size(nullptr)) &&
		      noexcept(mallinfo()),
	      "the allocator family is __THROW");
extern "C" void *calloc(size_t, size_t) __THROW;
extern "C" int posix_memalign(void **, size_t, size_t) __THROW;

/* Upper-case SYS_* names belong to the program. */
struct Capability {
	enum Kind { SYS_ADMIN, SYS_CHROOT, SYS_READ };
};
static_assert(Capability::SYS_CHROOT == 1, "an enumerator SYS_CHROOT");
static_assert(SYS_SOCKET == 1 && SYS_SENDMMSG == 20, "socketcall numbers");
static_assert(SYS_socket == __NR_socket && SYS_chroot == __NR_chroot &&
		      SYS_read == 0,
	      "lower-case SYS_<name>");

/* The SIGSYS fields, where a system call filter's handler reads them. */
#if !defined(si_call_addr) || !defined(si_syscall) || !defined(si_arch)
#error "no SIGSYS siginfo fields"
#endif
static_assert(offsetof(siginfo_t, si_call_addr) == 16 &&
		      offsetof(siginfo_t, si_syscall) == 24 &&
		      offsetof(siginfo_t, si_arch) == 28 &&
		      sizeof(siginfo_t) == 128 && SYS_SECCOMP == 1,
	      "SIGSYS siginfo layout");

/* ptrace: the added requests meet none of LikeOS's own. */
static_assert(PTRACE_GETREGSET == 0x4204 && PTRACE_SETREGSET == 0x4205 &&
		      PTRACE_GET_THREAD_AREA > PTRACE_GETEXECPATH &&
		      PTRACE_SET_THREAD_AREA > PTRACE_GETEXECPATH,
	      "ptrace request numbers");

static_assert(ARCH_SET_FS == 0x1002 && ARCH_GET_UNTAG_MASK == 0x4001,
	      "<asm/prctl.h> beside <sched.h>");
static_assert(FS_IOC_GETFLAGS == 0x80086601UL &&
		      FS_IOC_SETFLAGS == 0x40086602UL &&
		      FS_IOC_FSGETXATTR == 0x801c581fUL &&
		      FS_IMMUTABLE_FL == 0x10,
	      "<linux/fs.h> attribute requests");
static_assert(KCMP_FILE == 0 && KCMP_TYPES == 8, "<linux/kcmp.h>");
static_assert(O_ASYNC == 0x2000 && O_NOATIME == 0x40000 &&
		      MAP_DENYWRITE == 0x800 && MAP_LOCKED == 0x2000 &&
		      RUSAGE_THREAD == 1 && OVERCOMMIT_NEVER == 2,
	      "flags");
static_assert(GLOB_TILDE == (1 << 12) && GLOB_TILDE_CHECK == (1 << 14) &&
		      GLOB_ONLYDIR == (1 << 13),
	      "GLOB_TILDE, GLOB_ONLYDIR");

/* <linux/wireless.h>: the request and its name field, as the network
 * sandbox policy and the connection-type probe use them. */
static_assert(SIOCGIWNAME == 0x8B01 && SIOCGIWESSID == 0x8B1B &&
		      IW_ESSID_MAX_SIZE == 32 && sizeof(iwreq) == 32 &&
		      sizeof(iwreq::ifr_name) == IFNAMSIZ &&
		      offsetof(iwreq, u) == IFNAMSIZ &&
		      sizeof(iw_point) == 16 && sizeof(iw_freq) == 8,
	      "<linux/wireless.h>");
static_assert(IW_EV_LCP_LEN == 8 && IW_EV_POINT_LEN == 16 &&
		      IW_EV_LCP_PK_LEN == 4 && IW_EV_POINT_PK_LEN == 8,
	      "iw_event");
int iw_probe(int (*ioc)(unsigned long, void *))
{
	iwreq w{};
	char ssid[IW_ESSID_MAX_SIZE + 1] = {};

	w.ifr_name[0] = 'w';
	w.ifr_ifrn.ifrn_name[1] = 0;
	w.u.essid.pointer = ssid;
	w.u.essid.length = IW_ESSID_MAX_SIZE;
	return ioc(SIOCGIWNAME, &w) + ioc(SIOCGIWESSID, &w);
}

/* <linux/unistd.h> is <asm/unistd.h>; <linux/random.h> spells GRND_* as
 * <sys/random.h> does (both included: no redefinition). */
static_assert(__NR_mmap == SYS_mmap && __NR_getrandom == SYS_getrandom,
	      "<linux/unistd.h>");
static_assert(GRND_NONBLOCK == 1 && GRND_RANDOM == 2 && GRND_INSECURE == 4 &&
		      RNDGETENTCNT == 0x80045200UL &&
		      RNDADDENTROPY == 0x40085203UL,
	      "<linux/random.h>");

/* PTRACE_GETREGSET note types and the register sets they move. */
static_assert(NT_PRSTATUS == 1 && NT_PRFPREG == 2 && NT_FPREGSET == 2 &&
		      sizeof(user_regs_struct) == 26 * 8 &&
		      sizeof(user_fpregs_struct) == 512,
	      "register sets");

/* The control-message macros leave no pointer arithmetic in the caller:
 * this compiles under -Wunsafe-buffer-usage. */
int count_rights(msghdr *m)
{
	int n = 0;

	for (cmsghdr *c = CMSG_FIRSTHDR(m); c; c = CMSG_NXTHDR(m, c)) {
		if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS &&
		    CMSG_DATA(c) != nullptr)
			n++;
	}
	return n + (null_ptr == nullptr);
}
