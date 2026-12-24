/*
 * wide-string.cpp - the std::wstring code wide-string.h makes the headers
 * expect in libstdc++
 *
 * Built (as C++11, like the narrow instances in libstdc++) into a static library that every library and program of these ports
 * links; its symbols stay inside each of them (--exclude-libs in build.sh).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

/* All members, also those C++17 replaced by templates and the headers no
 * longer declare; code built as C++17 calls them. */
#define _GLIBCXX_DEFINING_STRING_INSTANTIATIONS 1

#include <string>

namespace std {

template class basic_string<wchar_t>;

template wstring operator+(wstring::const_pointer, wstring const &);
template wstring operator+(wchar_t, wstring const &);
template wstring operator+(wstring const &, wstring const &);

}
