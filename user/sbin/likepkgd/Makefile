# likepkgd - the LikeOS package service
#
# Built and linked like the programs in user/bin (PIE, crt1.o, dynamically
# through ld-likeos.so), with the package engine (user/lib/liblikepkg)
# linked in.
#
#   make         likepkgd for LikeOS.  SYSROOT_LIB: where libsqlite3,
#                libcrypto, libcurl and libz of LikeOS are.
#   make host    for the tests on the build machine, HOST_OUT/likepkgd:
#                works on a tree of its own, with a password check and login
#                sessions of the tests' (LIKEPKGD_TEST).  HOST_CFLAGS as in
#                the engine's Makefile.
#
# Copyright (C) 2026 The LikeOS Project

CC = gcc
LD = ld
HOSTCC = gcc

LIBC_DIR = ../../lib/libc
RTLD_DIR = ../../lib/rtld
LIBPAM_DIR = ../../lib/libpam
LIBCRYPT_DIR = ../../lib/libcrypt
ENGINE = ../../lib/liblikepkg
SYSROOT_LIB = ../../../build/xorg-sysroot/usr/lib

DEPFLAGS = -MMD -MP
WARN = -Wall -Wextra -Werror

CFLAGS = $(DEPFLAGS) $(WARN) -O2 -g -nostdlib -fno-builtin \
	-fstack-protector-strong -mno-red-zone -ffreestanding -fPIE \
	-I$(LIBC_DIR)/include -I$(LIBPAM_DIR)/include -I$(ENGINE)/include \
	-fno-tree-vectorize -fno-strict-aliasing

LDSCRIPT = ../../bin/user_dyn.lds

LDFLAGS = -pie -nostdlib -T $(LDSCRIPT) --build-id=sha1 --hash-style=gnu \
	-z now -z relro --eh-frame-hdr \
	-rpath /lib -dynamic-linker /lib/ld-likeos.so \
	-L$(LIBC_DIR) -L$(RTLD_DIR) -L$(LIBPAM_DIR) -L$(LIBCRYPT_DIR) \
	-L$(SYSROOT_LIB) -rpath-link \
	$(LIBC_DIR):$(RTLD_DIR):$(LIBPAM_DIR):$(LIBCRYPT_DIR):$(SYSROOT_LIB)

CRT1 = $(LIBC_DIR)/crt1.o
LIBS = -lpam -lsqlite3 -lcurl -lcrypto -lz -lc -l:ld-likeos.so

SRCS = main.c clients.c request.c auth.c jobs.c worker.c watch.c util.c
OBJS = $(SRCS:.c=.o)

all: likepkgd

likepkgd: $(CRT1) $(OBJS) $(ENGINE)/liblikepkg.a $(LDSCRIPT)
	$(LD) $(LDFLAGS) $(CRT1) $(OBJS) $(ENGINE)/liblikepkg.a $(LIBS) -o $@

%.o: %.c Makefile
	$(CC) $(CFLAGS) -c $< -o $@

$(ENGINE)/liblikepkg.a: FORCE
	$(MAKE) -C $(ENGINE)

# ---- the build machine -------------------------------------------------------
HOST_OUT ?= host-build
HOST_CFLAGS ?= -O2 -g
HOST_ABS = $(abspath $(HOST_OUT))
TEST_PAM = ../../../host/likepkg/fakepam.c

host: $(HOST_OUT)/likepkgd

$(HOST_OUT)/likepkgd: $(SRCS) likepkgd.h $(TEST_PAM) $(HOST_OUT)/liblikepkg.a
	$(HOSTCC) $(WARN) -std=gnu11 -D_GNU_SOURCE $(HOST_CFLAGS) \
		-DLIKEPKGD_TEST -I$(LIBPAM_DIR)/include -I$(ENGINE)/include \
		-o $@ $(SRCS) $(TEST_PAM) $(HOST_OUT)/liblikepkg.a \
		$$($(MAKE) -s --no-print-directory -C $(ENGINE) host-libs)

$(HOST_OUT)/liblikepkg.a: FORCE
	$(MAKE) -C $(ENGINE) host HOST_OUT=$(HOST_ABS) \
		HOST_CFLAGS="$(HOST_CFLAGS)"

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) likepkgd

FORCE:

.PHONY: all host clean FORCE

-include $(OBJS:.o=.d)
