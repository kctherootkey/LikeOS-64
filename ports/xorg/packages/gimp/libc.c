/* Functions of LikeOS's C library that GIMP needs to be right, for the LikeOS
 * installations whose C library does not have them right yet.
 *
 * strtod() and its kin, compiled in from the C library's own strtod.c: the old
 * one was off in the last digits.  The largest number, which many settings of
 * plug-ins have as their limit, became infinity, and GIMP then could not read
 * the list of plug-ins it wrote itself.  It also took "1em" in a style sheet
 * for "1e" and an unknown unit "m".
 *
 * fseek() and fseeko(), here: from where the stream is, the old one counted
 * from the end of what is in the stream's buffer.  Pictures and their metadata
 * were read from the wrong place.
 *
 * This is a library that every program of GIMP names first, so that the loader
 * finds these before those of the C library, also for GLib, exiv2 and all
 * others.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>

int fseeko(FILE *stream, off_t offset, int whence)
{
	static int (*seek)(FILE *, off_t, int);

	if (!seek)
		seek = (int (*)(FILE *, off_t, int))dlsym(RTLD_NEXT, "fseeko");
	if (whence == SEEK_CUR) {
		off_t at = ftello(stream);

		if (at < 0)
			return -1;
		if (offset < 0 ? at + offset < 0 : offset > LLONG_MAX - at) {
			errno = EINVAL;
			return -1;
		}
		offset += at;
		whence = SEEK_SET;
	}
	return seek(stream, offset, whence);
}

int fseek(FILE *stream, long offset, int whence)
{
	return fseeko(stream, offset, whence);
}
