# liblikepkg - the LikeOS package engine
#
# A static library: the command likepkg and the service likepkgd are its
# only users.  src/lpproto.c (include/likepkg/proto.h) and src/shared.c are
# part of it and also of the client library, client/.
#
#   make                 liblikepkg.a for LikeOS.  Links with libsqlite3,
#                        libcrypto, libcurl and libz; their headers come
#                        from the port trees.
#   make host            the same for the build machine, in HOST_OUT.  With
#                        the build machine's SQLite, OpenSSL and zlib; when
#                        it has no libcurl headers only file: repositories
#                        work (LP_NO_CURL).  HOST_CFLAGS may be given
#                        (sanitizers, -DLP_TEST_HOOKS).
#   make host-libs       print what a program has to link with there
#
# Copyright (C) 2026 The LikeOS Project

CC = gcc
AR = ar
HOSTCC = gcc

LIBC_DIR = ../libc
PORTS = ../../../ports
SQLITE_DIR = $(PORTS)/xorg/gtk3/sqlite-autoconf-3530400

DEPFLAGS = -MMD -MP
WARN = -Wall -Wextra -Werror

CFLAGS = $(DEPFLAGS) $(WARN) -O2 -g -nostdlib -fno-builtin -ffreestanding \
	-fstack-protector-strong -mno-red-zone -fPIC -fvisibility=hidden \
	-fno-tree-vectorize -fno-strict-aliasing \
	-Iinclude -Isrc -I$(LIBC_DIR)/include \
	-I$(PORTS)/openssl-3.5.6/include -I$(PORTS)/lib/zlib-1.3.1 \
	-I$(PORTS)/curl-8.14.1/include -isystem $(SQLITE_DIR)

SRCS = db.c engine.c finish.c fsops.c install.c journal.c json.c lpproto.c \
	manifest.c pkgfile.c plan.c query.c repo.c resolve.c shared.c sign.c \
	system.c txn.c util.c version.c zip.c
OBJS = $(SRCS:%.c=src/%.o)

all: liblikepkg.a

liblikepkg.a: $(OBJS)
	rm -f $@
	$(AR) rcs $@ $(OBJS)

src/%.o: src/%.c Makefile
	$(CC) $(CFLAGS) -c $< -o $@

# ---- the build machine -------------------------------------------------------
HOST_OUT ?= host-build
HOST_CFLAGS ?= -O2 -g
# Another place of libcurl's headers and the library to link with, for a
# machine that has no development files of it.
HOST_CURL_INC ?=
HOST_CURL_LIB ?= -lcurl
HOST_CURL := $(shell $(HOSTCC) $(HOST_CURL_INC) -E -include curl/curl.h \
	-x c /dev/null >/dev/null 2>&1 && echo yes)
HOST_ALL_CFLAGS = $(DEPFLAGS) $(WARN) -std=gnu11 -D_GNU_SOURCE $(HOST_CFLAGS) \
	$(if $(HOST_CURL),$(HOST_CURL_INC),-DLP_NO_CURL) -Iinclude -Isrc
HOST_LIBS = -lsqlite3 -lcrypto -lz $(if $(HOST_CURL),$(HOST_CURL_LIB))
HOST_OBJS = $(SRCS:%.c=$(HOST_OUT)/obj/%.o)

host: $(HOST_OUT)/liblikepkg.a

host-libs:
	@echo $(HOST_LIBS)

$(HOST_OUT)/liblikepkg.a: $(HOST_OBJS)
	rm -f $@
	$(AR) rcs $@ $(HOST_OBJS)

$(HOST_OUT)/obj/%.o: src/%.c
	@mkdir -p $(HOST_OUT)/obj
	$(HOSTCC) $(HOST_ALL_CFLAGS) -c $< -o $@

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) liblikepkg.a

.PHONY: all host host-libs clean

-include $(OBJS:.o=.d) $(HOST_OBJS:.o=.d)
