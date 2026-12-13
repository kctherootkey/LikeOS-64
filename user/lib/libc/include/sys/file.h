/*
 * sys/file.h - flock(2): advisory whole-file locks.
 *
 * The lock belongs to the open file description: descriptors made from one
 * by dup() or fork() share it, and it is released by LOCK_UN or when the
 * last of them is closed.  Independent of the fcntl() record locks.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _SYS_FILE_H
#define _SYS_FILE_H

#define LOCK_SH 1
#define LOCK_EX 2
#define LOCK_NB 4
#define LOCK_UN 8

#ifdef __cplusplus
extern "C" {
#endif

int flock(int fd, int operation);

#ifdef __cplusplus
}
#endif

#endif /* _SYS_FILE_H */
