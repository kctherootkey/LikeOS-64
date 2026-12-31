# likepkg - install, update and remove packages
#
# Built and linked like the programs in user/bin (PIE, crt1.o, dynamically
# through ld-likeos.so), with the package engine (user/lib/liblikepkg) and
# the client library of the package service linked in.
#
#   make         likepkg for LikeOS.  SYSROOT_LIB: where libsqlite3,
#                libcrypto, libcurl and libz of LikeOS are.
#   make host    the command for the build machine, HOST_OUT/likepkg: the
#                image build installs packages into the staging tree with it
#                (likepkg --root).  HOST_CFLAGS as in the engine's Makefile.
#
# Copyright (C) 2026 The LikeOS Project

CC = gcc
LD = ld
HOSTCC = gcc

LIBC_DIR = ../../lib/libc
RTLD_DIR = ../../lib/rtld
ENGINE = ../../lib/liblikepkg
CLIENT = $(ENGINE)/client
SYSROOT_LIB = ../../../build/xorg-sysroot/usr/lib

DEPFLAGS = -MMD -MP
WARN = -Wall -Wextra -Werror

CFLAGS = $(DEPFLAGS) $(WARN) -O2 -g -nostdlib -fno-builtin \
	-fstack-protector-strong -mno-red-zone -ffreestanding -fPIE \
	-I$(LIBC_DIR)/include -I$(ENGINE)/include -I$(CLIENT)/include \
	-fno-tree-vectorize -fno-strict-aliasing

LDSCRIPT = ../user_dyn.lds

LDFLAGS = -pie -nostdlib -T $(LDSCRIPT) --build-id=sha1 --hash-style=gnu \
	-z now -z relro --eh-frame-hdr \
	-rpath /lib -dynamic-linker /lib/ld-likeos.so \
	-L$(LIBC_DIR) -L$(RTLD_DIR) -L$(SYSROOT_LIB) \
	-rpath-link $(LIBC_DIR):$(RTLD_DIR):$(SYSROOT_LIB)

CRT1 = $(LIBC_DIR)/crt1.o
# The engine first: both have the lists of likepkg.h, one is enough.
PARTS = $(ENGINE)/liblikepkg.a $(CLIENT)/liblikepkg-client.a
LIBS = -lsqlite3 -lcurl -lcrypto -lz -lc -l:ld-likeos.so

SRCS = likepkg.c be_engine.c be_service.c
OBJS = $(SRCS:.c=.o)

all: likepkg

likepkg: $(CRT1) $(OBJS) $(PARTS) $(LDSCRIPT)
	$(LD) $(LDFLAGS) $(CRT1) $(OBJS) $(PARTS) $(LIBS) -o $@

%.o: %.c Makefile
	$(CC) $(CFLAGS) -c $< -o $@

$(ENGINE)/liblikepkg.a: FORCE
	$(MAKE) -C $(ENGINE)

$(CLIENT)/liblikepkg-client.a: FORCE
	$(MAKE) -C $(CLIENT) liblikepkg-client.a

# ---- the build machine -------------------------------------------------------
HOST_OUT ?= host-build
HOST_CFLAGS ?= -O2 -g
HOST_ABS = $(abspath $(HOST_OUT))

host: $(HOST_OUT)/likepkg

HOST_PARTS = $(HOST_OUT)/liblikepkg.a $(HOST_OUT)/liblikepkg-client.a

$(HOST_OUT)/likepkg: $(SRCS) backend.h $(HOST_PARTS)
	$(HOSTCC) $(WARN) -std=gnu11 -D_GNU_SOURCE $(HOST_CFLAGS) \
		-I$(ENGINE)/include -I$(CLIENT)/include \
		-o $@ $(SRCS) $(HOST_PARTS) \
		$$($(MAKE) -s --no-print-directory -C $(ENGINE) host-libs)

$(HOST_OUT)/liblikepkg.a: FORCE
	$(MAKE) -C $(ENGINE) host HOST_OUT=$(HOST_ABS) \
		HOST_CFLAGS="$(HOST_CFLAGS)"

$(HOST_OUT)/liblikepkg-client.a: FORCE
	$(MAKE) -C $(CLIENT) host HOST_OUT=$(HOST_ABS) \
		HOST_CFLAGS="$(HOST_CFLAGS)"

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) likepkg

FORCE:

.PHONY: all host clean FORCE

-include $(OBJS:.o=.d)
