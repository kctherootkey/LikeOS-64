# likeos-dm - runs the graphical login (LightDM) or a text login on the
# console, and switches between them; likeos-session-switch - the setuid
# helper that asks it to.  likeos-dm is started by init from inittab.
# likeos-lock - the setuid helper that locks a desktop the graphical login
# did not start (startx), with the login screen's greeter.
# Copyright (C) 2026 The LikeOS Project
#
# Built and linked like the programs in user/bin: PIE, crt1.o, dynamically
# against libc.so through ld-likeos.so.
#
#   make             both programs
#   make host-test   the decisions and the request format (dmcore.c) on the
#                    build machine (ASan + UBSan), tests/test_dmcore.c

CC = gcc
LD = ld
HOSTCC = gcc

LIBC_DIR = ../../lib/libc
RTLD_DIR = ../../lib/rtld
LIBPAM_DIR = ../../lib/libpam
LIBCRYPT_DIR = ../../lib/libcrypt
BIN_DIR = ../../bin

DEPFLAGS = -MMD -MP

CFLAGS = $(DEPFLAGS) -Wall -Wextra -Werror=implicit-function-declaration \
	-Werror=misleading-indentation -Werror=format-security -O2 -g -nostdlib \
	-fno-builtin -fstack-protector-strong \
	-mno-red-zone -ffreestanding -fPIE -D__LIKEOS__ -I$(LIBC_DIR)/include \
	-I$(LIBPAM_DIR)/include \
	-fno-tree-vectorize -fno-strict-aliasing

LDSCRIPT = $(BIN_DIR)/user_dyn.lds

LDFLAGS = -pie -nostdlib -T $(LDSCRIPT) --build-id=sha1 --hash-style=gnu \
	-z now -z relro --eh-frame-hdr \
	-rpath /lib -dynamic-linker /lib/ld-likeos.so \
	-L$(LIBC_DIR) -L$(RTLD_DIR) \
	-rpath-link $(LIBC_DIR):$(RTLD_DIR)

CRT1 = $(LIBC_DIR)/crt1.o
LIBS = -lc -l:ld-likeos.so

DM_OBJS = likeos-dm.o dmcore.o
SWITCH_OBJS = session-switch.o dmcore.o
LOCK_OBJS = likeos-lock.o lockproto.o

# likeos-lock checks passwords: libpam, and libcrypt behind it.
AUTH_LDFLAGS = -L$(LIBPAM_DIR) -L$(LIBCRYPT_DIR) \
	-rpath-link $(LIBC_DIR):$(LIBCRYPT_DIR):$(LIBPAM_DIR):$(RTLD_DIR)

all: likeos-dm likeos-session-switch likeos-lock

likeos-dm: $(CRT1) $(DM_OBJS) $(LDSCRIPT)
	$(LD) $(LDFLAGS) $(CRT1) $(DM_OBJS) $(LIBS) -o $@

likeos-session-switch: $(CRT1) $(SWITCH_OBJS) $(LDSCRIPT)
	$(LD) $(LDFLAGS) $(CRT1) $(SWITCH_OBJS) $(LIBS) -o $@

likeos-lock: $(CRT1) $(LOCK_OBJS) $(LDSCRIPT)
	$(LD) $(LDFLAGS) $(AUTH_LDFLAGS) $(CRT1) $(LOCK_OBJS) -lpam $(LIBS) -o $@

%.o: %.c Makefile
	$(CC) $(CFLAGS) -c $< -o $@

# ---- host tests -------------------------------------------------------------
HOST_TEST_DIR ?= /tmp/likeos-dm-host-test
HOST_CFLAGS = -std=gnu11 -g -O1 -Wall -Wextra -Werror -fno-omit-frame-pointer \
	-fsanitize=address,undefined -fno-sanitize-recover=undefined \
	-D_GNU_SOURCE -I.

host-test: $(HOST_TEST_DIR)/test_dmcore $(HOST_TEST_DIR)/test_lockproto
	timeout 300 nice -n 19 $(HOST_TEST_DIR)/test_dmcore
	timeout 300 nice -n 19 $(HOST_TEST_DIR)/test_lockproto

$(HOST_TEST_DIR)/test_dmcore: tests/test_dmcore.c dmcore.c dmcore.h
	mkdir -p $(HOST_TEST_DIR)
	$(HOSTCC) $(HOST_CFLAGS) -o $@ tests/test_dmcore.c dmcore.c

$(HOST_TEST_DIR)/test_lockproto: tests/test_lockproto.c lockproto.c lockproto.h
	mkdir -p $(HOST_TEST_DIR)
	$(HOSTCC) $(HOST_CFLAGS) -o $@ tests/test_lockproto.c lockproto.c

clean:
	rm -f *.o *.d likeos-dm likeos-session-switch likeos-lock

.PHONY: all clean host-test

-include $(wildcard *.d)
