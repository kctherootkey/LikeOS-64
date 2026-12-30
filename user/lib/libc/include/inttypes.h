/*
 * inttypes.h - C99 fixed-width formatting macros + integer routines.
 *
 * Light-weight version that only pulls in what portable applications
 * (notably tmux/libevent) need.  intmax_t / uintmax_t alias int64_t and
 * uint64_t since we are LP64 only.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _INTTYPES_H
#define _INTTYPES_H

#include <stdint.h>

typedef struct { intmax_t quot, rem; } imaxdiv_t;

/*
 * The length modifier for a 64-bit conversion.
 *
 * "l", not "ll", because <stdint.h> defines int64_t as `long` on this target
 * -- x86-64 is LP64, where long is already 64 bits.  These two headers have to
 * agree: the macros exist precisely so that a caller can print an int64_t
 * without knowing which type it is, and if they disagree the promise is broken
 * in the one place nobody looks.
 *
 * It said "ll" and so contradicted <stdint.h>.  With int64_t being long, every
 * printf("%" PRIi64, x) passed a long to a %lli conversion.  It happened to
 * work -- the two are the same width and are passed identically -- which is
 * why it went unnoticed; the compiler says so, and GLib builds with
 * -Werror=format, which is where it finally surfaced.
 */
#define __PRI64_PREFIX  "l"
#define __PRIPTR_PREFIX "l"

#define PRId8  "d"
#define PRId16 "d"
#define PRId32 "d"
#define PRId64 __PRI64_PREFIX "d"
#define PRIdMAX __PRI64_PREFIX "d"
#define PRIdPTR __PRIPTR_PREFIX "d"

#define PRIi8  "i"
#define PRIi16 "i"
#define PRIi32 "i"
#define PRIi64 __PRI64_PREFIX "i"
#define PRIiMAX __PRI64_PREFIX "i"
#define PRIiPTR __PRIPTR_PREFIX "i"

#define PRIo8  "o"
#define PRIo16 "o"
#define PRIo32 "o"
#define PRIo64 __PRI64_PREFIX "o"
#define PRIoMAX __PRI64_PREFIX "o"
#define PRIoPTR __PRIPTR_PREFIX "o"

#define PRIu8  "u"
#define PRIu16 "u"
#define PRIu32 "u"
#define PRIu64 __PRI64_PREFIX "u"
#define PRIuMAX __PRI64_PREFIX "u"
#define PRIuPTR __PRIPTR_PREFIX "u"

#define PRIx8  "x"
#define PRIx16 "x"
#define PRIx32 "x"
#define PRIx64 __PRI64_PREFIX "x"
#define PRIxMAX __PRI64_PREFIX "x"
#define PRIxPTR __PRIPTR_PREFIX "x"

#define PRIX8  "X"
#define PRIX16 "X"
#define PRIX32 "X"
#define PRIX64 __PRI64_PREFIX "X"
#define PRIXMAX __PRI64_PREFIX "X"
#define PRIXPTR __PRIPTR_PREFIX "X"

#define SCNd8  "hhd"
#define SCNd16 "hd"
#define SCNd32 "d"
#define SCNd64 __PRI64_PREFIX "d"
#define SCNdMAX __PRI64_PREFIX "d"
#define SCNdPTR __PRIPTR_PREFIX "d"

#define SCNi8  "hhi"
#define SCNi16 "hi"
#define SCNi32 "i"
#define SCNi64 __PRI64_PREFIX "i"
#define SCNiMAX __PRI64_PREFIX "i"
#define SCNiPTR __PRIPTR_PREFIX "i"

#define SCNu8  "hhu"
#define SCNu16 "hu"
#define SCNu32 "u"
#define SCNu64 __PRI64_PREFIX "u"
#define SCNuMAX __PRI64_PREFIX "u"
#define SCNuPTR __PRIPTR_PREFIX "u"

#define SCNx8  "hhx"
#define SCNx16 "hx"
#define SCNx32 "x"
#define SCNx64 __PRI64_PREFIX "x"
#define SCNxMAX __PRI64_PREFIX "x"
#define SCNxPTR __PRIPTR_PREFIX "x"

/* The least-width and fast integer types: each conversion follows the
 * type <stdint.h> picks (int_fast16_t and int_fast32_t are 32 bits). */
#define PRIdLEAST8 "d"
#define PRIiLEAST8 "i"
#define PRIoLEAST8 "o"
#define PRIuLEAST8 "u"
#define PRIxLEAST8 "x"
#define PRIXLEAST8 "X"
#define PRIdLEAST16 "d"
#define PRIiLEAST16 "i"
#define PRIoLEAST16 "o"
#define PRIuLEAST16 "u"
#define PRIxLEAST16 "x"
#define PRIXLEAST16 "X"
#define PRIdLEAST32 "d"
#define PRIiLEAST32 "i"
#define PRIoLEAST32 "o"
#define PRIuLEAST32 "u"
#define PRIxLEAST32 "x"
#define PRIXLEAST32 "X"
#define PRIdLEAST64 __PRI64_PREFIX "d"
#define PRIiLEAST64 __PRI64_PREFIX "i"
#define PRIoLEAST64 __PRI64_PREFIX "o"
#define PRIuLEAST64 __PRI64_PREFIX "u"
#define PRIxLEAST64 __PRI64_PREFIX "x"
#define PRIXLEAST64 __PRI64_PREFIX "X"
#define PRIdFAST8 "d"
#define PRIiFAST8 "i"
#define PRIoFAST8 "o"
#define PRIuFAST8 "u"
#define PRIxFAST8 "x"
#define PRIXFAST8 "X"
#define PRIdFAST16 "d"
#define PRIiFAST16 "i"
#define PRIoFAST16 "o"
#define PRIuFAST16 "u"
#define PRIxFAST16 "x"
#define PRIXFAST16 "X"
#define PRIdFAST32 "d"
#define PRIiFAST32 "i"
#define PRIoFAST32 "o"
#define PRIuFAST32 "u"
#define PRIxFAST32 "x"
#define PRIXFAST32 "X"
#define PRIdFAST64 __PRI64_PREFIX "d"
#define PRIiFAST64 __PRI64_PREFIX "i"
#define PRIoFAST64 __PRI64_PREFIX "o"
#define PRIuFAST64 __PRI64_PREFIX "u"
#define PRIxFAST64 __PRI64_PREFIX "x"
#define PRIXFAST64 __PRI64_PREFIX "X"
#define SCNdLEAST8 "hh" "d"
#define SCNiLEAST8 "hh" "i"
#define SCNoLEAST8 "hh" "o"
#define SCNuLEAST8 "hh" "u"
#define SCNxLEAST8 "hh" "x"
#define SCNdLEAST16 "h" "d"
#define SCNiLEAST16 "h" "i"
#define SCNoLEAST16 "h" "o"
#define SCNuLEAST16 "h" "u"
#define SCNxLEAST16 "h" "x"
#define SCNdLEAST32 "d"
#define SCNiLEAST32 "i"
#define SCNoLEAST32 "o"
#define SCNuLEAST32 "u"
#define SCNxLEAST32 "x"
#define SCNdLEAST64 __PRI64_PREFIX "d"
#define SCNiLEAST64 __PRI64_PREFIX "i"
#define SCNoLEAST64 __PRI64_PREFIX "o"
#define SCNuLEAST64 __PRI64_PREFIX "u"
#define SCNxLEAST64 __PRI64_PREFIX "x"
#define SCNdFAST8 "hh" "d"
#define SCNiFAST8 "hh" "i"
#define SCNoFAST8 "hh" "o"
#define SCNuFAST8 "hh" "u"
#define SCNxFAST8 "hh" "x"
#define SCNdFAST16 "d"
#define SCNiFAST16 "i"
#define SCNoFAST16 "o"
#define SCNuFAST16 "u"
#define SCNxFAST16 "x"
#define SCNdFAST32 "d"
#define SCNiFAST32 "i"
#define SCNoFAST32 "o"
#define SCNuFAST32 "u"
#define SCNxFAST32 "x"
#define SCNdFAST64 __PRI64_PREFIX "d"
#define SCNiFAST64 __PRI64_PREFIX "i"
#define SCNoFAST64 __PRI64_PREFIX "o"
#define SCNuFAST64 __PRI64_PREFIX "u"
#define SCNxFAST64 __PRI64_PREFIX "x"

/* The rest of the exact-width, MAX and PTR conversions. */
#define SCNo8 "hh" "o"
#define SCNo16 "h" "o"
#define SCNo32 "o"
#define SCNo64 __PRI64_PREFIX "o"
#define SCNoMAX __PRI64_PREFIX "o"
#define SCNoPTR __PRIPTR_PREFIX "o"

#ifdef __cplusplus
extern "C" {
#endif

intmax_t    strtoimax(const char* nptr, char** endptr, int base);
uintmax_t   strtoumax(const char* nptr, char** endptr, int base);
/* wchar_t by the compiler's name for it: C gets no wchar_t from this header. */
#ifdef __cplusplus
intmax_t    wcstoimax(const wchar_t* nptr, wchar_t** endptr, int base);
uintmax_t   wcstoumax(const wchar_t* nptr, wchar_t** endptr, int base);
#else
intmax_t    wcstoimax(const __WCHAR_TYPE__* nptr, __WCHAR_TYPE__** endptr,
		      int base);
uintmax_t   wcstoumax(const __WCHAR_TYPE__* nptr, __WCHAR_TYPE__** endptr,
		      int base);
#endif
intmax_t    imaxabs(intmax_t j);
imaxdiv_t   imaxdiv(intmax_t numer, intmax_t denom);

#ifdef __cplusplus
}
#endif

#endif /* _INTTYPES_H */
