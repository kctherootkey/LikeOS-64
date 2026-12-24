/*
 * wide-string.h - std::wstring for the package-only ports
 *
 * The C library has no wide-character scanf (fwscanf, swscanf, wscanf and
 * their v- forms).  libstdc++'s configure takes that as "no wide characters",
 * so the system's libstdc++ is built without its wchar_t half: std::wstring
 * exists only as an unspecialised template, and std::to_wstring, std::stol
 * and std::hash for it are missing from the headers.  wxWidgets and FileZilla
 * are written in terms of std::wstring from end to end.
 *
 * What they use of it needs no wide scanf at all.  This header is included
 * ahead of every C++ source of these ports (build.sh passes -include) and
 * turns the wchar_t half of the headers on; wide-string.cpp has the template
 * instances the headers then expect to find in the library.  Wide streams and
 * locale facets stay unavailable: a use of one is an undefined symbol when
 * the library or program is linked, not a surprise at run time.
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#ifndef LIKEOS_WIDE_STRING_H
#define LIKEOS_WIDE_STRING_H

#ifdef __cplusplus

#include <stdio.h>
#include <wchar.h>

/* <cwchar> names these three in "using" declarations.  Calling one is an
 * error at compile time. */
extern "C" {
int fwscanf(FILE *, const wchar_t *, ...)
	__attribute__((error("no wide scanf in the C library")));
int swscanf(const wchar_t *, const wchar_t *, ...)
	__attribute__((error("no wide scanf in the C library")));
int wscanf(const wchar_t *, ...)
	__attribute__((error("no wide scanf in the C library")));
}

#define _GLIBCXX_USE_WCHAR_T 1

#endif /* __cplusplus */
#endif
