/* <sys/syscall.h> -- system call numbers, for syscall(2).
 *
 * SYS_<name>, in lower case, for every call <asm/unistd.h> numbers as
 * __NR_<name>: the calls the kernel has, under their conventional names and
 * with the LikeOS numbers (kernel/ke/syscall.h).  A program that needs a
 * call the C library does not wrap uses syscall(SYS_xxx, ...); a
 * conventional name that is missing here is a call the kernel does not have.
 * The few calls only LikeOS has are reached through their C library
 * functions (getprocinfo(), getprocmaps() ...), not by number.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_SYSCALL_H
#define _SYS_SYSCALL_H

/* Lower-case SYS_<name> aliases, the spelling most portable code uses: one
 * for every __NR_<name> in <asm/unistd.h>. */
#include <asm/unistd.h>
#ifndef SYS_read
#define SYS_read __NR_read
#endif
#ifndef SYS_write
#define SYS_write __NR_write
#endif
#ifndef SYS_open
#define SYS_open __NR_open
#endif
#ifndef SYS_close
#define SYS_close __NR_close
#endif
#ifndef SYS_lseek
#define SYS_lseek __NR_lseek
#endif
#ifndef SYS_mmap
#define SYS_mmap __NR_mmap
#endif
#ifndef SYS_munmap
#define SYS_munmap __NR_munmap
#endif
#ifndef SYS_brk
#define SYS_brk __NR_brk
#endif
#ifndef SYS_pipe
#define SYS_pipe __NR_pipe
#endif
#ifndef SYS_sched_yield
#define SYS_sched_yield __NR_sched_yield
#endif
#ifndef SYS_dup
#define SYS_dup __NR_dup
#endif
#ifndef SYS_dup2
#define SYS_dup2 __NR_dup2
#endif
#ifndef SYS_getpid
#define SYS_getpid __NR_getpid
#endif
#ifndef SYS_fork
#define SYS_fork __NR_fork
#endif
#ifndef SYS_execve
#define SYS_execve __NR_execve
#endif
#ifndef SYS_exit
#define SYS_exit __NR_exit
#endif
#ifndef SYS_wait4
#define SYS_wait4 __NR_wait4
#endif
#ifndef SYS_getppid
#define SYS_getppid __NR_getppid
#endif
#ifndef SYS_stat
#define SYS_stat __NR_stat
#endif
#ifndef SYS_lstat
#define SYS_lstat __NR_lstat
#endif
#ifndef SYS_fstat
#define SYS_fstat __NR_fstat
#endif
#ifndef SYS_access
#define SYS_access __NR_access
#endif
#ifndef SYS_chdir
#define SYS_chdir __NR_chdir
#endif
#ifndef SYS_getcwd
#define SYS_getcwd __NR_getcwd
#endif
#ifndef SYS_umask
#define SYS_umask __NR_umask
#endif
#ifndef SYS_getuid
#define SYS_getuid __NR_getuid
#endif
#ifndef SYS_getgid
#define SYS_getgid __NR_getgid
#endif
#ifndef SYS_geteuid
#define SYS_geteuid __NR_geteuid
#endif
#ifndef SYS_getegid
#define SYS_getegid __NR_getegid
#endif
#ifndef SYS_getgroups
#define SYS_getgroups __NR_getgroups
#endif
#ifndef SYS_setgroups
#define SYS_setgroups __NR_setgroups
#endif
#ifndef SYS_uname
#define SYS_uname __NR_uname
#endif
#ifndef SYS_time
#define SYS_time __NR_time
#endif
#ifndef SYS_gettimeofday
#define SYS_gettimeofday __NR_gettimeofday
#endif
#ifndef SYS_fsync
#define SYS_fsync __NR_fsync
#endif
#ifndef SYS_ftruncate
#define SYS_ftruncate __NR_ftruncate
#endif
#ifndef SYS_fcntl
#define SYS_fcntl __NR_fcntl
#endif
#ifndef SYS_ioctl
#define SYS_ioctl __NR_ioctl
#endif
#ifndef SYS_setpgid
#define SYS_setpgid __NR_setpgid
#endif
#ifndef SYS_getpgrp
#define SYS_getpgrp __NR_getpgrp
#endif
#ifndef SYS_kill
#define SYS_kill __NR_kill
#endif
#ifndef SYS_setuid
#define SYS_setuid __NR_setuid
#endif
#ifndef SYS_setgid
#define SYS_setgid __NR_setgid
#endif
#ifndef SYS_unlink
#define SYS_unlink __NR_unlink
#endif
#ifndef SYS_rename
#define SYS_rename __NR_rename
#endif
#ifndef SYS_mkdir
#define SYS_mkdir __NR_mkdir
#endif
#ifndef SYS_rmdir
#define SYS_rmdir __NR_rmdir
#endif
#ifndef SYS_link
#define SYS_link __NR_link
#endif
#ifndef SYS_symlink
#define SYS_symlink __NR_symlink
#endif
#ifndef SYS_readlink
#define SYS_readlink __NR_readlink
#endif
#ifndef SYS_chmod
#define SYS_chmod __NR_chmod
#endif
#ifndef SYS_fchmod
#define SYS_fchmod __NR_fchmod
#endif
#ifndef SYS_chown
#define SYS_chown __NR_chown
#endif
#ifndef SYS_fchown
#define SYS_fchown __NR_fchown
#endif
#ifndef SYS_openat
#define SYS_openat __NR_openat
#endif
#ifndef SYS_newfstatat
#define SYS_newfstatat __NR_newfstatat
#endif
#ifndef SYS_faccessat
#define SYS_faccessat __NR_faccessat
#endif
#ifndef SYS_getdents64
#define SYS_getdents64 __NR_getdents64
#endif
#ifndef SYS_rt_sigaction
#define SYS_rt_sigaction __NR_rt_sigaction
#endif
#ifndef SYS_rt_sigprocmask
#define SYS_rt_sigprocmask __NR_rt_sigprocmask
#endif
#ifndef SYS_rt_sigpending
#define SYS_rt_sigpending __NR_rt_sigpending
#endif
#ifndef SYS_rt_sigtimedwait
#define SYS_rt_sigtimedwait __NR_rt_sigtimedwait
#endif
#ifndef SYS_rt_sigqueueinfo
#define SYS_rt_sigqueueinfo __NR_rt_sigqueueinfo
#endif
#ifndef SYS_rt_sigsuspend
#define SYS_rt_sigsuspend __NR_rt_sigsuspend
#endif
#ifndef SYS_rt_sigreturn
#define SYS_rt_sigreturn __NR_rt_sigreturn
#endif
#ifndef SYS_sigaltstack
#define SYS_sigaltstack __NR_sigaltstack
#endif
#ifndef SYS_tkill
#define SYS_tkill __NR_tkill
#endif
#ifndef SYS_tgkill
#define SYS_tgkill __NR_tgkill
#endif
#ifndef SYS_alarm
#define SYS_alarm __NR_alarm
#endif
#ifndef SYS_setitimer
#define SYS_setitimer __NR_setitimer
#endif
#ifndef SYS_getitimer
#define SYS_getitimer __NR_getitimer
#endif
#ifndef SYS_timer_create
#define SYS_timer_create __NR_timer_create
#endif
#ifndef SYS_timer_settime
#define SYS_timer_settime __NR_timer_settime
#endif
#ifndef SYS_timer_gettime
#define SYS_timer_gettime __NR_timer_gettime
#endif
#ifndef SYS_timer_getoverrun
#define SYS_timer_getoverrun __NR_timer_getoverrun
#endif
#ifndef SYS_timer_delete
#define SYS_timer_delete __NR_timer_delete
#endif
#ifndef SYS_signalfd
#define SYS_signalfd __NR_signalfd
#endif
#ifndef SYS_signalfd4
#define SYS_signalfd4 __NR_signalfd4
#endif
#ifndef SYS_pause
#define SYS_pause __NR_pause
#endif
#ifndef SYS_nanosleep
#define SYS_nanosleep __NR_nanosleep
#endif
#ifndef SYS_clock_gettime
#define SYS_clock_gettime __NR_clock_gettime
#endif
#ifndef SYS_clock_getres
#define SYS_clock_getres __NR_clock_getres
#endif
#ifndef SYS_clone
#define SYS_clone __NR_clone
#endif
#ifndef SYS_vfork
#define SYS_vfork __NR_vfork
#endif
#ifndef SYS_exit_group
#define SYS_exit_group __NR_exit_group
#endif
#ifndef SYS_gettid
#define SYS_gettid __NR_gettid
#endif
#ifndef SYS_set_tid_address
#define SYS_set_tid_address __NR_set_tid_address
#endif
#ifndef SYS_futex
#define SYS_futex __NR_futex
#endif
#ifndef SYS_set_robust_list
#define SYS_set_robust_list __NR_set_robust_list
#endif
#ifndef SYS_get_robust_list
#define SYS_get_robust_list __NR_get_robust_list
#endif
#ifndef SYS_arch_prctl
#define SYS_arch_prctl __NR_arch_prctl
#endif
#ifndef SYS_sched_setaffinity
#define SYS_sched_setaffinity __NR_sched_setaffinity
#endif
#ifndef SYS_sched_getaffinity
#define SYS_sched_getaffinity __NR_sched_getaffinity
#endif
#ifndef SYS_sched_setscheduler
#define SYS_sched_setscheduler __NR_sched_setscheduler
#endif
#ifndef SYS_sched_getscheduler
#define SYS_sched_getscheduler __NR_sched_getscheduler
#endif
#ifndef SYS_sched_setparam
#define SYS_sched_setparam __NR_sched_setparam
#endif
#ifndef SYS_sched_getparam
#define SYS_sched_getparam __NR_sched_getparam
#endif
#ifndef SYS_sched_get_priority_max
#define SYS_sched_get_priority_max __NR_sched_get_priority_max
#endif
#ifndef SYS_sched_get_priority_min
#define SYS_sched_get_priority_min __NR_sched_get_priority_min
#endif
#ifndef SYS_sched_rr_get_interval
#define SYS_sched_rr_get_interval __NR_sched_rr_get_interval
#endif
#ifndef SYS_mprotect
#define SYS_mprotect __NR_mprotect
#endif
#ifndef SYS_reboot
#define SYS_reboot __NR_reboot
#endif
#ifndef SYS_utimensat
#define SYS_utimensat __NR_utimensat
#endif
#ifndef SYS_statfs
#define SYS_statfs __NR_statfs
#endif
#ifndef SYS_fstatfs
#define SYS_fstatfs __NR_fstatfs
#endif
#ifndef SYS_sysinfo
#define SYS_sysinfo __NR_sysinfo
#endif
#ifndef SYS_syslog
#define SYS_syslog __NR_syslog
#endif
#ifndef SYS_settimeofday
#define SYS_settimeofday __NR_settimeofday
#endif
#ifndef SYS_sync
#define SYS_sync __NR_sync
#endif
#ifndef SYS_socket
#define SYS_socket __NR_socket
#endif
#ifndef SYS_bind
#define SYS_bind __NR_bind
#endif
#ifndef SYS_listen
#define SYS_listen __NR_listen
#endif
#ifndef SYS_accept
#define SYS_accept __NR_accept
#endif
#ifndef SYS_connect
#define SYS_connect __NR_connect
#endif
#ifndef SYS_sendto
#define SYS_sendto __NR_sendto
#endif
#ifndef SYS_recvfrom
#define SYS_recvfrom __NR_recvfrom
#endif
#ifndef SYS_shutdown
#define SYS_shutdown __NR_shutdown
#endif
#ifndef SYS_setsockopt
#define SYS_setsockopt __NR_setsockopt
#endif
#ifndef SYS_getsockopt
#define SYS_getsockopt __NR_getsockopt
#endif
#ifndef SYS_getpeername
#define SYS_getpeername __NR_getpeername
#endif
#ifndef SYS_getsockname
#define SYS_getsockname __NR_getsockname
#endif
#ifndef SYS_socketpair
#define SYS_socketpair __NR_socketpair
#endif
#ifndef SYS_accept4
#define SYS_accept4 __NR_accept4
#endif
#ifndef SYS_sendmsg
#define SYS_sendmsg __NR_sendmsg
#endif
#ifndef SYS_recvmsg
#define SYS_recvmsg __NR_recvmsg
#endif
#ifndef SYS_sendfile
#define SYS_sendfile __NR_sendfile
#endif
#ifndef SYS_select
#define SYS_select __NR_select
#endif
#ifndef SYS_pselect6
#define SYS_pselect6 __NR_pselect6
#endif
#ifndef SYS_poll
#define SYS_poll __NR_poll
#endif
#ifndef SYS_ppoll
#define SYS_ppoll __NR_ppoll
#endif
#ifndef SYS_epoll_create
#define SYS_epoll_create __NR_epoll_create
#endif
#ifndef SYS_epoll_create1
#define SYS_epoll_create1 __NR_epoll_create1
#endif
#ifndef SYS_epoll_ctl
#define SYS_epoll_ctl __NR_epoll_ctl
#endif
#ifndef SYS_epoll_wait
#define SYS_epoll_wait __NR_epoll_wait
#endif
#ifndef SYS_epoll_pwait
#define SYS_epoll_pwait __NR_epoll_pwait
#endif
#ifndef SYS_dup3
#define SYS_dup3 __NR_dup3
#endif
#ifndef SYS_sethostname
#define SYS_sethostname __NR_sethostname
#endif
#ifndef SYS_sendmmsg
#define SYS_sendmmsg __NR_sendmmsg
#endif
#ifndef SYS_recvmmsg
#define SYS_recvmmsg __NR_recvmmsg
#endif
#ifndef SYS_epoll_pwait2
#define SYS_epoll_pwait2 __NR_epoll_pwait2
#endif
#ifndef SYS_setsid
#define SYS_setsid __NR_setsid
#endif
#ifndef SYS_getsid
#define SYS_getsid __NR_getsid
#endif
#ifndef SYS_getpgid
#define SYS_getpgid __NR_getpgid
#endif
#ifndef SYS_getrusage
#define SYS_getrusage __NR_getrusage
#endif
#ifndef SYS_readv
#define SYS_readv __NR_readv
#endif
#ifndef SYS_writev
#define SYS_writev __NR_writev
#endif
#ifndef SYS_getrandom
#define SYS_getrandom __NR_getrandom
#endif
#ifndef SYS_setresuid
#define SYS_setresuid __NR_setresuid
#endif
#ifndef SYS_getresuid
#define SYS_getresuid __NR_getresuid
#endif
#ifndef SYS_setresgid
#define SYS_setresgid __NR_setresgid
#endif
#ifndef SYS_getresgid
#define SYS_getresgid __NR_getresgid
#endif
#ifndef SYS_setxattr
#define SYS_setxattr __NR_setxattr
#endif
#ifndef SYS_getxattr
#define SYS_getxattr __NR_getxattr
#endif
#ifndef SYS_listxattr
#define SYS_listxattr __NR_listxattr
#endif
#ifndef SYS_removexattr
#define SYS_removexattr __NR_removexattr
#endif
#ifndef SYS_fsetxattr
#define SYS_fsetxattr __NR_fsetxattr
#endif
#ifndef SYS_fgetxattr
#define SYS_fgetxattr __NR_fgetxattr
#endif
#ifndef SYS_flistxattr
#define SYS_flistxattr __NR_flistxattr
#endif
#ifndef SYS_fremovexattr
#define SYS_fremovexattr __NR_fremovexattr
#endif
#ifndef SYS_chroot
#define SYS_chroot __NR_chroot
#endif
#ifndef SYS_shmget
#define SYS_shmget __NR_shmget
#endif
#ifndef SYS_shmat
#define SYS_shmat __NR_shmat
#endif
#ifndef SYS_shmdt
#define SYS_shmdt __NR_shmdt
#endif
#ifndef SYS_shmctl
#define SYS_shmctl __NR_shmctl
#endif
#ifndef SYS_unlinkat
#define SYS_unlinkat __NR_unlinkat
#endif
#ifndef SYS_madvise
#define SYS_madvise __NR_madvise
#endif
#ifndef SYS_ptrace
#define SYS_ptrace __NR_ptrace
#endif
#ifndef SYS_mincore
#define SYS_mincore __NR_mincore
#endif
#ifndef SYS_clock_nanosleep
#define SYS_clock_nanosleep __NR_clock_nanosleep
#endif
#ifndef SYS_mremap
#define SYS_mremap __NR_mremap
#endif
#ifndef SYS_eventfd2
#define SYS_eventfd2 __NR_eventfd2
#endif
#ifndef SYS_timerfd_create
#define SYS_timerfd_create __NR_timerfd_create
#endif
#ifndef SYS_timerfd_settime
#define SYS_timerfd_settime __NR_timerfd_settime
#endif
#ifndef SYS_timerfd_gettime
#define SYS_timerfd_gettime __NR_timerfd_gettime
#endif
#ifndef SYS_memfd_create
#define SYS_memfd_create __NR_memfd_create
#endif
#ifndef SYS_pread64
#define SYS_pread64 __NR_pread64
#endif
#ifndef SYS_pwrite64
#define SYS_pwrite64 __NR_pwrite64
#endif
#ifndef SYS_fdatasync
#define SYS_fdatasync __NR_fdatasync
#endif
#ifndef SYS_fallocate
#define SYS_fallocate __NR_fallocate
#endif
#ifndef SYS_semget
#define SYS_semget __NR_semget
#endif
#ifndef SYS_semop
#define SYS_semop __NR_semop
#endif
#ifndef SYS_semctl
#define SYS_semctl __NR_semctl
#endif
#ifndef SYS_inotify_init1
#define SYS_inotify_init1 __NR_inotify_init1
#endif
#ifndef SYS_inotify_add_watch
#define SYS_inotify_add_watch __NR_inotify_add_watch
#endif
#ifndef SYS_inotify_rm_watch
#define SYS_inotify_rm_watch __NR_inotify_rm_watch
#endif
#ifndef SYS_preadv2
#define SYS_preadv2 __NR_preadv2
#endif
#ifndef SYS_pwritev2
#define SYS_pwritev2 __NR_pwritev2
#endif
#ifndef SYS_msync
#define SYS_msync __NR_msync
#endif
#ifndef SYS_mount
#define SYS_mount __NR_mount
#endif
#ifndef SYS_umount2
#define SYS_umount2 __NR_umount2
#endif
#ifndef SYS_mknodat
#define SYS_mknodat __NR_mknodat
#endif
#ifndef SYS_fchownat
#define SYS_fchownat __NR_fchownat
#endif
#ifndef SYS_linkat
#define SYS_linkat __NR_linkat
#endif
#ifndef SYS_symlinkat
#define SYS_symlinkat __NR_symlinkat
#endif
#ifndef SYS_mkdirat
#define SYS_mkdirat __NR_mkdirat
#endif
#ifndef SYS_renameat2
#define SYS_renameat2 __NR_renameat2
#endif
#ifndef SYS_fchmodat
#define SYS_fchmodat __NR_fchmodat
#endif
#ifndef SYS_syncfs
#define SYS_syncfs __NR_syncfs
#endif
#ifndef SYS_readlinkat
#define SYS_readlinkat __NR_readlinkat
#endif
#ifndef SYS_prctl
#define SYS_prctl __NR_prctl
#endif
#ifndef SYS_flock
#define SYS_flock __NR_flock
#endif
#ifndef SYS_pipe2
#define SYS_pipe2 __NR_pipe2
#endif
#ifndef SYS_prlimit64
#define SYS_prlimit64 __NR_prlimit64
#endif
#ifndef SYS_waitid
#define SYS_waitid __NR_waitid
#endif
#ifndef SYS_getcpu
#define SYS_getcpu __NR_getcpu
#endif
#ifndef SYS_close_range
#define SYS_close_range __NR_close_range
#endif
#ifndef SYS_unshare
#define SYS_unshare __NR_unshare
#endif
#ifndef SYS_setns
#define SYS_setns __NR_setns
#endif
#ifndef SYS_copy_file_range
#define SYS_copy_file_range __NR_copy_file_range
#endif
#ifndef SYS_splice
#define SYS_splice __NR_splice
#endif
#ifndef SYS_tee
#define SYS_tee __NR_tee
#endif
#ifndef SYS_vmsplice
#define SYS_vmsplice __NR_vmsplice
#endif
#ifndef SYS_personality
#define SYS_personality __NR_personality
#endif

#endif /* _SYS_SYSCALL_H */
