/*
 * A library the interposition test opens with dlopen() and closes again: its
 * own allocations and the C library's on its behalf go to the program's
 * allocator, its destructor runs at dlclose, and an exit handler it
 * registered goes with it.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
typedef unsigned long size_t;
char *strdup(const char *);
void *malloc(size_t);
int atexit(void (*)(void));
void plugin_gone(void); /* the program's */

/* Must never run: the library is gone by the time exit handlers do. */
static void never(void)
{
	*(volatile int *)16 = 0;
}

char *plugin_dup(const char *s)
{
	atexit(never);
	return strdup(s);
}

void *plugin_alloc(void)
{
	return malloc(32);
}

__attribute__((destructor)) static void bye(void)
{
	plugin_gone();
}
