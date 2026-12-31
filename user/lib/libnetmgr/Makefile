# libnetmgr - the LikeOS network manager client library (talks to netmgrd).
#
# Builds libnetmgr.so (linked against libc.so, so DT_NEEDED records it) and a
# static libnetmgr.a from the same position-independent objects.  The public
# headers are include/netmgr/netmgr.h (the API) and include/netmgr/proto.h
# (the wire format, shared with user/sbin/netmgrd).
#
#   make             libnetmgr.so and libnetmgr.a
#   make host-test   build and run the library's tests on the build machine
#                    (fake daemon over a socketpair, ASan + UBSan); output
#                    goes to HOST_TEST_DIR
#
# Copyright (C) 2026 The LikeOS Project

CC = gcc
LD = ld
AR = ar
HOSTCC = gcc

LIBC_DIR = ../libc

# Userland flags plus -fPIC.  Symbols are hidden by default; the nm_* API is
# exported explicitly (NM_EXPORT), so internals never become ABI.
CFLAGS = -Wall -Wextra -Werror -O2 -g -nostdlib -fno-builtin -ffreestanding \
         -fstack-protector-strong -mno-red-zone -fPIC -fvisibility=hidden \
         -Iinclude -Isrc -I$(LIBC_DIR)/include

LDFLAGS = -shared -nostdlib -Bsymbolic --build-id=sha1 --hash-style=gnu -soname libnetmgr.so \
          -L$(LIBC_DIR) -lc

SRC = src/nmproto.c src/client.c
OBJ = $(SRC:.c=.o)
HDRS = include/netmgr/netmgr.h include/netmgr/proto.h src/nm_internal.h

all: libnetmgr.so libnetmgr.a

libnetmgr.so: $(OBJ)
	$(LD) -o $@ $(OBJ) $(LDFLAGS)

libnetmgr.a: $(OBJ)
	rm -f $@
	$(AR) rcs $@ $(OBJ)

$(OBJ): $(HDRS)

src/%.o: src/%.c Makefile
	$(CC) $(CFLAGS) -c $< -o $@

# ---- host tests -------------------------------------------------------------
HOST_TEST_DIR ?= /tmp/libnetmgr-host-test
HOST_CFLAGS = -std=gnu11 -g -O1 -Wall -Wextra -Werror -fno-omit-frame-pointer \
              -fsanitize=address,undefined -fno-sanitize-recover=all \
              -DNM_HOST_TEST -Iinclude -Isrc

host-test: $(HOST_TEST_DIR)/test_libnetmgr
	timeout 300 nice -n 19 $(HOST_TEST_DIR)/test_libnetmgr $(HOST_TEST_DIR)

$(HOST_TEST_DIR)/test_libnetmgr: tests/test_libnetmgr.c $(SRC) $(HDRS)
	mkdir -p $(HOST_TEST_DIR)
	$(HOSTCC) $(HOST_CFLAGS) -o $@ tests/test_libnetmgr.c $(SRC) -lpthread

clean:
	rm -f $(OBJ) libnetmgr.so libnetmgr.a

.PHONY: all clean host-test
