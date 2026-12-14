/*
 * config.h - the build settings of the Info-ZIP Zip port, for the LikeOS
 * libc.  Makefile.likeos force-includes it into every source.
 *
 * Zip has no autoconf configure: unix/configure compiles (and for two
 * questions runs) test programs and passes what it found as -D options in
 * the "generic" build of unix/Makefile.  Its answers for the LikeOS libc,
 * taken by running it with a compiler that compiles and links as
 * Makefile.likeos does (2026-12-14), and the two run tests answered by hand:
 *
 *   UNIX                  unix/Makefile's own -DUNIX
 *   BZIP2_SUPPORT         libbz2 (ports/bzip2-1.0.8) links: -Z bzip2
 *   UIDGID_NOT_16BIT      uid_t/gid_t are 32 bits (a run test, answered
 *                         here): the Unix extra field with full ids is
 *                         written
 *   LARGE_FILE_SUPPORT    off_t and st_size are 64 bits, fseeko/ftello are
 *                         in the libc (a run test: a cross build cannot
 *                         run it, so it is answered here): Zip64 archives
 *                         and members over 4 GiB
 *   UNICODE_SUPPORT       UTF-8 names (setlocale, mbstowcs/wcstombs): the
 *                         Unicode path extra field and the UTF-8 flag
 *   HAVE_DIRENT_H, HAVE_TERMIOS_H
 *                         readdir, and the no-echo password prompt of
 *                         zip -e / zipcloak through termios
 * Every function configure looks for (rmdir, strchr, strrchr, rename,
 * mktemp, mktime, mkstemp, memset, memmove, strerror, errno, readlink,
 * valloc) is in the libc, so it adds no NO_xxx/NEED_xxx switch.  No
 * assembler CRC or match routine (they are 32-bit x86 code).
 * Encryption: traditional PKWARE (ZipCrypto) as Zip 3.0 knows it; crypt.c
 * is part of the release.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef LIKEOS_ZIP_CONFIG_H
#define LIKEOS_ZIP_CONFIG_H

#define UNIX 1
#define BZIP2_SUPPORT 1
#define UIDGID_NOT_16BIT 1
#define LARGE_FILE_SUPPORT 1
#define UNICODE_SUPPORT 1
#define HAVE_DIRENT_H 1
#define HAVE_TERMIOS_H 1

#endif /* LIKEOS_ZIP_CONFIG_H */
