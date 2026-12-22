/*
 * Copyright (C) 2026 The LikeOS Project
 */

#include <ctype.h>

int isalpha(int c)
{
	return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

int isdigit(int c)
{
	return c >= '0' && c <= '9';
}

int isalnum(int c)
{
	return isalpha(c) || isdigit(c);
}

int isspace(int c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
	       c == '\v';
}

int isupper(int c)
{
	return c >= 'A' && c <= 'Z';
}

int islower(int c)
{
	return c >= 'a' && c <= 'z';
}

int isprint(int c)
{
	return c >= 0x20 && c <= 0x7E;
}

int iscntrl(int c)
{
	return (c >= 0 && c <= 0x1F) || c == 0x7F;
}

int isxdigit(int c)
{
	return isdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

int ispunct(int c)
{
	return isprint(c) && !isspace(c) && !isalnum(c);
}

int isgraph(int c)
{
	return isprint(c) && c != ' ';
}

int isblank(int c)
{
	return c == ' ' || c == '\t';
}

int isascii(int c)
{
	return (unsigned int)c <= 127;
}

/* A byte read through a signed char (-128 .. -2) is mapped to its unsigned
 * value, as the case tables do (see xlocale.c), so that a byte compares the
 * same after case mapping whichever way it was read.  EOF stays EOF. */
int toupper(int c)
{
	if (islower(c)) {
		return c - ('a' - 'A');
	}
	if (c >= -128 && c < -1)
		return c + 256;
	return c;
}

int tolower(int c)
{
	if (isupper(c)) {
		return c + ('a' - 'A');
	}
	if (c >= -128 && c < -1)
		return c + 256;
	return c;
}
