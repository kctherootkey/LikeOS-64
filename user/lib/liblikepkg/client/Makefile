# liblikepkg-client - the client library of the package service (likepkgd)
#
# Builds liblikepkg-client.so (linked against libc.so, so DT_NEEDED records
# it) and a static liblikepkg-client.a from the same position-independent
# objects.  Public headers: include/likepkg/client.h here, and likepkg.h and
# proto.h of ../include/likepkg.  Needs nothing of the package engine but two
# source files that need nothing themselves.
#
#   make             both
#   make host        the static one for the build machine, HOST_OUT/
#                    liblikepkg-client.a.  HOST_CFLAGS may be given
#                    (sanitizers; -DLPC_TEST: a socket of the tests')
#
# Copyright (C) 2026 The LikeOS Project

CC = gcc
LD = ld
AR = ar
HOSTCC = gcc

LIBC_DIR = ../../libc

DEPFLAGS = -MMD -MP
WARN = -Wall -Wextra -Werror
INCLUDES = -Iinclude -I../include -I../src

CFLAGS = $(DEPFLAGS) $(WARN) -O2 -g -nostdlib -fno-builtin -ffreestanding \
	-fstack-protector-strong -mno-red-zone -fPIC -fno-tree-vectorize \
	-fno-strict-aliasing $(INCLUDES) -I$(LIBC_DIR)/include

LDFLAGS = -shared -nostdlib -Bsymbolic --build-id=sha1 --hash-style=gnu -z defs \
	-soname liblikepkg-client.so --version-script exports.map \
	-L$(LIBC_DIR)

OBJS = obj/client.o obj/lpproto.o obj/shared.o
vpath %.c src ../src

all: liblikepkg-client.so liblikepkg-client.a

liblikepkg-client.so: $(OBJS) exports.map
	$(LD) $(LDFLAGS) -o $@ $(OBJS) -lc

liblikepkg-client.a: $(OBJS)
	rm -f $@
	$(AR) rcs $@ $(OBJS)

obj/%.o: %.c Makefile
	@mkdir -p obj
	$(CC) $(CFLAGS) -c $< -o $@

# ---- the build machine -------------------------------------------------------
HOST_OUT ?= host-build
HOST_CFLAGS ?= -O2 -g
HOST_OBJS = $(OBJS:obj/%=$(HOST_OUT)/client-obj/%)

host: $(HOST_OUT)/liblikepkg-client.a

$(HOST_OUT)/liblikepkg-client.a: $(HOST_OBJS)
	rm -f $@
	$(AR) rcs $@ $(HOST_OBJS)

$(HOST_OUT)/client-obj/%.o: %.c
	@mkdir -p $(HOST_OUT)/client-obj
	$(HOSTCC) $(DEPFLAGS) $(WARN) -std=gnu11 -D_GNU_SOURCE $(HOST_CFLAGS) \
		$(INCLUDES) -c $< -o $@

clean:
	rm -rf obj
	rm -f liblikepkg-client.so liblikepkg-client.a

.PHONY: all host clean

-include $(OBJS:.o=.d) $(HOST_OBJS:.o=.d)
