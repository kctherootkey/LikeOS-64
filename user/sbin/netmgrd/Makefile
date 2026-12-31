# netmgrd - the LikeOS network manager daemon.
#
# Built and linked like the programs in user/bin: PIE, crt1.o, dynamically
# against libc.so through ld-likeos.so.  The protocol helpers are compiled
# in from the client library (user/lib/libnetmgr/src/nmproto.c).
#
# Copyright (C) 2026 The LikeOS Project

CC = gcc
LD = ld

LIBC_DIR = ../../lib/libc
RTLD_DIR = ../../lib/rtld
BIN_DIR = ../../bin
NETMGR_LIB = ../../lib/libnetmgr

DEPFLAGS = -MMD -MP

CFLAGS = $(DEPFLAGS) -Wall -Wextra -Werror -O2 -g -nostdlib \
	-fno-builtin -fstack-protector-strong \
	-mno-red-zone -ffreestanding -fPIE -I$(LIBC_DIR)/include \
	-I$(NETMGR_LIB)/include -fno-tree-vectorize -fno-strict-aliasing

LDSCRIPT = $(BIN_DIR)/user_dyn.lds

LDFLAGS = -pie -nostdlib -T $(LDSCRIPT) --build-id=sha1 --hash-style=gnu \
	-z now -z relro --eh-frame-hdr \
	-rpath /lib -dynamic-linker /lib/ld-likeos.so \
	-L$(LIBC_DIR) -L$(RTLD_DIR)

CRT1 = $(LIBC_DIR)/crt1.o
LIBS = -lc -l:ld-likeos.so

SRCS = main.c util.c auth.c clients.c requests.c iface.c netcfg.c rtnl.c \
	dhcp.c dhcpio.c wifi.c wpaparse.c store.c psk.c policy.c rfkill.c \
	unmanaged.c
OBJS = $(SRCS:.c=.o) nmproto.o

all: netmgrd

netmgrd: $(CRT1) $(OBJS) $(LDSCRIPT)
	$(LD) $(LDFLAGS) $(CRT1) $(OBJS) $(LIBS) -o $@

%.o: %.c Makefile
	$(CC) $(CFLAGS) -c $< -o $@

nmproto.o: $(NETMGR_LIB)/src/nmproto.c Makefile
	$(CC) $(CFLAGS) -c $< -o $@

# Host unit tests (sanitizers; run on the build machine, touch nothing of
# the machine's network)
test:
	$(MAKE) -C tests run

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) netmgrd
	$(MAKE) -C tests clean

.PHONY: all clean test

-include $(wildcard *.d)
