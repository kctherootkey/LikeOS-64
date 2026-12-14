/*
 * config.h - the build settings of the Info-ZIP UnZip port, for the LikeOS
 * libc.  Makefile.likeos force-includes it into every source.
 *
 * UnZip has no autoconf configure: unix/configure compiles (and for three
 * questions runs) test programs and passes what it found as -D options in
 * the "generic" build of unix/Makefile.  Its answers for the LikeOS libc,
 * taken by running it with a compiler that compiles and links as
 * Makefile.likeos does (2026-12-14), with the run tests answered by hand:
 *
 *   UNIX                  unix/Makefile's own -DUNIX
 *   LARGE_FILE_SUPPORT    off_t and st_size are 64 bits, fseeko/ftello are
 *                         in the libc (a run test): Zip64, members over
 *                         4 GiB
 *   UNICODE_SUPPORT, UNICODE_WCHAR, UTF8_MAYBE_NATIVE
 *                         UTF-8 names: setlocale, and a wchar_t holding
 *                         Unicode code points (the libc's mbstowcs and
 *                         wcstombs convert UTF-8; the run test asks for
 *                         __STDC_ISO_10646__, which the libc headers do not
 *                         define, so it is answered here)
 *   NO_LCHMOD             the libc has no lchmod (a run test)
 *   HAVE_DIRENT_H, HAVE_TERMIOS_H
 *                         readdir, and the no-echo password prompt for
 *                         encrypted members through termios
 *   _MBCS                 multibyte names through mblen
 * fchmod, fchown, lchown, nl_langinfo, memset, errno, readlink and valloc
 * are in the libc, so it adds no NO_xxx switch.
 *
 * Added, as Debian builds UnZip (debian/rules DEFINES, D_USE_BZ2):
 *   USE_BZIP2             bzip2-compressed members (method 12), libbz2
 *                         from ports/bzip2-1.0.8
 *   IZ_HAVE_UXUIDGID      -X restores the owner from the Unix extra field
 *   DATE_FORMAT=DF_YMD    listings show dates as year-month-day
 *   WILD_STOP_AT_DIR      wildcards do not match '/' (-W behaviour default)
 *   ACORN_FTYPE_NFS       RISC OS file types kept as ",xxx" name suffixes
 *   NO_WORKING_ISPRINT    unprintable characters in names are escaped by
 *                         UnZip's own test, not by isprint()
 *   NOMEMCPY              overlapping copies go through memmove
 * Decryption: traditional PKWARE (ZipCrypto); crypt.c is part of the
 * release.  (WinZip AES members are not supported by UnZip 6.0.)
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef LIKEOS_UNZIP_CONFIG_H
#define LIKEOS_UNZIP_CONFIG_H

#define UNIX 1
#define LARGE_FILE_SUPPORT 1
#define UNICODE_SUPPORT 1
#define UNICODE_WCHAR 1
#define UTF8_MAYBE_NATIVE 1
#define NO_LCHMOD 1
#define HAVE_DIRENT_H 1
#define HAVE_TERMIOS_H 1
#define _MBCS 1

#define USE_BZIP2 1
#define IZ_HAVE_UXUIDGID 1
#define DATE_FORMAT DF_YMD
#define WILD_STOP_AT_DIR 1
#define ACORN_FTYPE_NFS 1
#define NO_WORKING_ISPRINT 1
#define NOMEMCPY 1

#endif /* LIKEOS_UNZIP_CONFIG_H */
