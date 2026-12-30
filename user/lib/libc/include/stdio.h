/*
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef _STDIO_H
#define _STDIO_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#define EOF (-1)

#ifndef SEEK_SET
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#endif

#define BUFSIZ 4096

/* Temporary file directory */
#define P_tmpdir "/tmp"
#define L_tmpnam 20

/* ISO C requires these three in <stdio.h>.  They were missing, which is not a
 * theoretical gap: libpng's tools use FILENAME_MAX to size a path buffer and
 * simply failed to compile.
 *
 * The values are this system's real limits rather than borrowed constants:
 *   FILENAME_MAX  PATH_MAX (limits.h) -- the longest path fopen() can open.
 *   FOPEN_MAX     OPEN_MAX (limits.h) -- a stream needs a descriptor, so no
 *                 program can have more streams open than the fd table holds.
 *   TMP_MAX       how many distinct names tmpnam() can return.  It builds
 *                 "/tmp/tn<pid>_<counter>" into L_tmpnam bytes, so with a
 *                 five-digit pid there is room for six counter digits; 10000
 *                 is comfortably inside that and far above the 25 the standard
 *                 demands.  Understating it is safe, overstating it is not.
 *
 * Spelt as literals rather than by including <limits.h>, which <stdio.h> has
 * no other reason to pull in; test_libc checks the two pairs still agree, so
 * they cannot drift apart unnoticed.
 */
#define FILENAME_MAX 4096
#define FOPEN_MAX 4096 /* OPEN_MAX of <limits.h>: a stream per descriptor */
#define TMP_MAX 10000

/* Buffering modes for setvbuf */
#define _IONBF 0   /* unbuffered */
#define _IOLBF 1   /* line buffered */
#define _IOFBF 2   /* fully buffered */

/* FILE is a tagged struct, and the typedef is behind a shared guard, so that
 * <wchar.h> can declare the wide stream functions without pulling all of
 * <stdio.h> in -- and so that including both, in either order, defines the
 * typedef exactly once. */
#ifndef __FILE_defined
#define __FILE_defined
typedef struct _IO_FILE FILE;
#endif

/* fopencookie(): a stream whose reads, writes, seeks and close go to four
 * caller functions instead of a descriptor.
 *   read   returns the bytes read, 0 at end of file, -1 on error;
 *          NULL: the stream is always at end of file.
 *   write  returns the bytes written, 0 on error; NULL: output is discarded.
 *   seek   moves to *offset from whence, stores the new position in *offset,
 *          returns 0 or -1; NULL: the stream cannot seek (ESPIPE).
 *   close  returns 0 or -1; NULL: nothing to release. */
typedef ssize_t cookie_read_function_t(void *cookie, char *buf, size_t size);
typedef ssize_t cookie_write_function_t(void *cookie, const char *buf,
					size_t size);
typedef int cookie_seek_function_t(void *cookie, off64_t *offset, int whence);
typedef int cookie_close_function_t(void *cookie);

typedef struct {
    cookie_read_function_t *read;
    cookie_write_function_t *write;
    cookie_seek_function_t *seek;
    cookie_close_function_t *close;
} cookie_io_functions_t;

struct _IO_FILE {
    int fd;
    /* Read buffer */
    unsigned char* buffer;
    size_t buf_size;
    size_t buf_pos;
    size_t buf_end;
    /* Write buffer */
    unsigned char* wbuf;
    size_t wbuf_size;
    size_t wbuf_pos;
    /* Buffering mode and state */
    int buf_mode;       /* _IONBF, _IOLBF, _IOFBF */
    int flags;
    int error;
    int eof;
    int ungetc_buf;     /* -1 if empty, else the char put back last */
    /* Orientation, per ISO C: 0 = not yet set, <0 = byte, >0 = wide.  A
     * stream is committed to one or the other by the first read or write and
     * cannot be mixed afterwards, so the two sets of functions never have to
     * agree about buffer contents. */
    int wide_mode;
    /* Shift state for the wide functions.  UTF-8 is stateless between
     * characters, but fgetwc has to be able to stop half way through a
     * sequence and continue on the next call. */
    unsigned wc_count;
    unsigned wc_value;
    /* open_memstream(): a write-only stream whose backing store is a
     * growing malloc'd buffer instead of a descriptor.  wbuf IS the
     * buffer; these publish it to the caller's pointers on every flush.
     * Fields sit at the END of the struct: FILE objects are allocated by
     * this library only, so appending members never disturbs a caller. */
    int ms;             /* 1 = memstream */
    char **ms_bufp;     /* caller's buffer pointer, kept current */
    size_t *ms_sizep;   /* caller's size, kept current */
    /* fopencookie(): when ck is set, the stream's I/O goes to ck_io with
     * ck_cookie instead of to fd (which is -1).  Appended for the same
     * reason as the memstream fields. */
    int ck;
    void *ck_cookie;
    cookie_io_functions_t ck_io;
    /* Bytes put back before the one in ungetc_buf, the next to be read last:
     * a wide character is put back as all the bytes it was read from. */
    int unget_n;
    unsigned char unget_more[7];
};

FILE *open_memstream(char **bufp, size_t *sizep);
FILE *fopencookie(void *cookie, const char *mode, cookie_io_functions_t io_funcs);
/* A stream over the caller's `size'-byte buffer (POSIX). */
FILE *fmemopen(void *buf, size_t size, const char *mode);

extern FILE* stdin;
extern FILE* stdout;
extern FILE* stderr;

// File operations
FILE* fopen(const char* pathname, const char* mode);
FILE* freopen(const char* pathname, const char* mode, FILE* stream);
int fclose(FILE* stream);
FILE* popen(const char* command, const char* type);
int pclose(FILE* stream);
size_t fread(void* ptr, size_t size, size_t nmemb, FILE* stream);
size_t fwrite(const void* ptr, size_t size, size_t nmemb, FILE* stream);
int fseek(FILE* stream, long offset, int whence);
long ftell(FILE* stream);
int fseeko(FILE* stream, off_t offset, int whence);
off_t ftello(FILE* stream);
/* The large-file names: off_t is already 64 bits, so they are the same
 * functions (as lseek64 in <unistd.h>). */
#define fopen64 fopen
#define freopen64 freopen
#define tmpfile64 tmpfile
#define fseeko64 fseeko
#define ftello64 ftello
#define fgetpos64 fgetpos
#define fsetpos64 fsetpos
#define fpos64_t fpos_t

/* fpos_t and its two functions, required by ISO C.
 *
 * A STRUCT, not a bare integer, deliberately.  The standard says fpos_t is an
 * opaque object type and that a value may only be obtained from fgetpos() and
 * handed back to fsetpos() -- arithmetic on it is not allowed.  Making it a
 * typedef for off_t would let such code compile here and then break on any
 * other system, and would tie our hands if a position ever has to carry more
 * than a byte offset (a wide-oriented stream's parse state, for instance). */
typedef struct {
	off_t __pos;
} fpos_t;

int fgetpos(FILE* stream, fpos_t* pos);
int fsetpos(FILE* stream, const fpos_t* pos);
void rewind(FILE* stream);
int feof(FILE* stream);
int ferror(FILE* stream);
void clearerr(FILE* stream);
int fflush(FILE* stream);
int setvbuf(FILE* stream, char* buf, int mode, size_t size);
void setbuf(FILE* stream, char* buf);
void setlinebuf(FILE* stream);
int fileno(FILE* stream);

// Character I/O
int fgetc(FILE* stream);
int getc(FILE* stream);
int getchar(void);
int fputc(int c, FILE* stream);
int putc(int c, FILE* stream);
int putchar(int c);
int ungetc(int c, FILE* stream);

// Line I/O
char* fgets(char* s, int size, FILE* stream);
int fputs(const char* s, FILE* stream);
int puts(const char* s);

// Formatted I/O
int printf(const char* format, ...);
int fprintf(FILE* stream, const char* format, ...);
int sprintf(char* str, const char* format, ...);
int snprintf(char* str, size_t size, const char* format, ...);

// va_list formatted I/O (include <stdarg.h> before using these)
#ifdef __GNUC__
#include <stdarg.h>
int vfprintf(FILE* stream, const char* format, va_list ap);
int vsnprintf(char* str, size_t size, const char* format, va_list ap);
int vsprintf(char* str, const char* format, va_list ap);
int vprintf(const char* format, va_list ap);
int vasprintf(char **strp, const char* format, va_list ap);
#endif
int asprintf(char **strp, const char* format, ...);

int scanf(const char* format, ...);
int fscanf(FILE* stream, const char* format, ...);
int sscanf(const char* str, const char* format, ...);
#if defined(_STDARG_H) || defined(va_start)
int vscanf(const char* format, va_list ap);
int vfscanf(FILE* stream, const char* format, va_list ap);
int vsscanf(const char* str, const char* format, va_list ap);
#endif

// Error reporting
void perror(const char* s);

// Additional I/O
#include <sys/types.h>
ssize_t getline(char** lineptr, size_t* n, FILE* stream);
ssize_t getdelim(char** lineptr, size_t* n, int delim, FILE* stream);
FILE* tmpfile(void);
char* tmpnam(char* s);
int mkstemp(char* templ);
int mkstemps(char* templ, int suffixlen);
int remove(const char* pathname);
int rename(const char* oldpath, const char* newpath);
int renameat(int olddirfd, const char* oldpath, int newdirfd,
	     const char* newpath);
/* renameat2() flags: fail if the new name exists / swap the two names
 * (the second is refused with EINVAL by this system). */
#define RENAME_NOREPLACE (1 << 0)
#define RENAME_EXCHANGE  (1 << 1)
#define RENAME_WHITEOUT  (1 << 2)
int renameat2(int olddirfd, const char* oldpath, int newdirfd,
	      const char* newpath, unsigned int flags);
FILE* fdopen(int fd, const char *mode);
FILE* freopen(const char *pathname, const char *mode, FILE *stream);
int dprintf(int fd, const char *format, ...);
int vdprintf(int fd, const char *format, va_list ap);

/*
 * Implement flockfile/funlockfile as no-ops (single-threaded)
 *
 * __inline rather than inline, here and in every other header that defines a
 * function body.  `inline' is not a keyword in C89, and a system header has to
 * survive being included by a program compiled that way -- fribidi builds its
 * command-line tool with -ansi, and every one of these turned into "expected
 * ';' before 'void'".  __inline is a GCC spelling that means the same thing in
 * every language mode, which is why the C library headers on other systems use
 * it too.
 */
static __inline void flockfile(FILE *f) { (void)f; }
static __inline void funlockfile(FILE *f) { (void)f; }
static __inline int ftrylockfile(FILE *f) { (void)f; return 0; }
static __inline int getc_unlocked(FILE *f) { return fgetc(f); }

#ifdef __cplusplus
}
#endif

#endif
