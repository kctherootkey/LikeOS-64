/*
 * ether_ntoa() and ether_aton() of the C library (src/net/ether.c).
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include <netinet/ether.h>
#include <stdio.h>
#include <string.h>

static int failures;

static void check(const char *text, const char *want)
{
	struct ether_addr a;
	char buf[18];
	const char *got = ether_aton_r(text, &a) ? ether_ntoa_r(&a, buf) : NULL;

	if (want ? !got || strcmp(got, want) : !!got) {
		printf("FAIL ether_aton(\"%s\"): %s, expected %s\n", text,
		       got ? got : "NULL", want ? want : "NULL");
		failures++;
	}
}

int main(void)
{
	check("00:1b:21:0A:ff:7", "0:1b:21:a:ff:7");
	check("0:0:0:0:0:0", "0:0:0:0:0:0");
	check("ff:ff:ff:ff:ff:ff", "ff:ff:ff:ff:ff:ff");
	check("", NULL);
	check("1:2:3:4:5", NULL);
	check("1:2:3:4:5:", NULL);
	check("1:2:3:4:5:6:7", NULL);
	check("1:2:3:4:5:678", NULL);
	check("1:2:3:4:5:g", NULL);
	check("1-2-3-4-5-6", NULL);
	check(" 1:2:3:4:5:6", NULL);
	if (strcmp(ether_ntoa(ether_aton("a:B:c:D:e:F")), "a:b:c:d:e:f")) {
		printf("FAIL ether_ntoa(ether_aton())\n");
		failures++;
	}
	printf("ether: %s\n", failures ? "FAILED" : "ok");
	return failures != 0;
}
