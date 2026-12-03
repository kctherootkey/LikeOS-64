/* Host test of the Intel wireless driver (host/test-wifi.sh iwl): the
 * host-side file access of the test (built against the host libc, like
 * hlibc.c): reading the firmware files the script decompressed, listing
 * them, reading the firmware list of the tree.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The whole file in a malloc'd buffer (*len bytes); NULL when unreadable. */
unsigned char *iwlh_read_file(const char *path, size_t *len);
unsigned char *iwlh_read_file(const char *path, size_t *len)
{
	FILE *f = fopen(path, "rb");
	unsigned char *buf = NULL;
	long n;

	if (!f)
		return NULL;
	if (fseek(f, 0, SEEK_END) == 0 && (n = ftell(f)) >= 0 &&
	    fseek(f, 0, SEEK_SET) == 0) {
		buf = malloc((size_t)n + 1);
		if (buf && fread(buf, 1, (size_t)n, f) != (size_t)n) {
			free(buf);
			buf = NULL;
		}
		if (buf)
			*len = (size_t)n;
	}
	fclose(f);
	return buf;
}

void iwlh_free(void *p);
void iwlh_free(void *p)
{
	free(p);
}

static int iwlh_cmp(const void *a, const void *b)
{
	return strcmp(*(char *const *)a, *(char *const *)b);
}

/* The names in `dir' starting with `prefix', sorted, in a malloc'd array
 * of malloc'd strings (free with iwlh_free_names); the count, -1 when the
 * directory cannot be read. */
int iwlh_list_dir(const char *dir, const char *prefix, char ***out);
int iwlh_list_dir(const char *dir, const char *prefix, char ***out)
{
	DIR *d = opendir(dir);
	struct dirent *e;
	char **names = NULL;
	int n = 0, cap = 0;

	if (!d)
		return -1;
	while ((e = readdir(d))) {
		if (strncmp(e->d_name, prefix, strlen(prefix)))
			continue;
		if (n == cap) {
			char **nn;

			cap = cap ? cap * 2 : 64;
			nn = realloc(names, sizeof(*names) * (size_t)cap);
			if (!nn)
				break;
			names = nn;
		}
		names[n] = strdup(e->d_name);
		if (names[n])
			n++;
	}
	closedir(d);
	if (n)
		qsort(names, (size_t)n, sizeof(*names), iwlh_cmp);
	*out = names;
	return n;
}

void iwlh_free_names(char **names, int n);
void iwlh_free_names(char **names, int n)
{
	for (int i = 0; i < n; i++)
		free(names[i]);
	free(names);
}

/* An environment variable (NULL when unset). */
const char *iwlh_getenv(const char *name);
const char *iwlh_getenv(const char *name)
{
	return getenv(name);
}
