# Copyright (C) 2026 The LikeOS Project

CC = gcc
LD = ld

LIBC_DIR = ../lib/libc
RTLD_DIR = ../lib/rtld
LIBPAM_DIR = ../lib/libpam
LIBCRYPT_DIR = ../lib/libcrypt
LIBAUDIO_DIR = ../lib/libaudio
LIBUDEV_DIR = ../lib/libudev
LIBNETMGR_DIR = ../lib/libnetmgr

# Header dependencies: without them a change to a libc header rebuilt none of
# these programs, so a binary could be linked against a libc whose structures
# it was not compiled for.  See the note in the top Makefile.
DEPFLAGS = -MMD -MP

# -g costs the image nothing: the copies that go into it are stripped, and
# their debug information is kept in symbols/ by build ID (USER_STRIP in the
# top Makefile, host/install-debug.sh).  The objects depend on this file, so a
# change of the flags reaches them.
CFLAGS = $(DEPFLAGS) -Wall -Wextra -Werror=implicit-function-declaration \
	-Werror=misleading-indentation -O2 -g -nostdlib -fno-builtin -fstack-protector-strong \
         -mno-red-zone -ffreestanding -fPIE -I$(LIBC_DIR)/include \
         -I$(LIBPAM_DIR)/include -I$(LIBAUDIO_DIR)/include \
         -I$(LIBUDEV_DIR)/include -I$(LIBNETMGR_DIR)/include \
         -fno-tree-vectorize -fno-strict-aliasing

# Dynamic PIE linking against libc.so (includes pthread)
#
# --eh-frame-hdr builds the index of the unwind tables and, with it, the
# PT_GNU_EH_FRAME program header naming that index.  gcc passes this itself when
# it drives a link; the link here is ld directly, so it has to be said.  It is
# what lets a stack be walked -- which the C++ runtime needs for every throw,
# and which nothing else can substitute for.
#
# -z relro, with -z now: the linker script marks the GOT and the other data that
# is only written while relocating as a region of its own, and ld-likeos.so
# turns it read-only once it has finished with it.  A wild write into the GOT
# then faults where it is made, instead of surfacing much later as a jump
# through a corrupted PLT slot with nothing left to say who broke it.
LDSCRIPT = user_dyn.lds

LDFLAGS = -pie -nostdlib -T $(LDSCRIPT) --build-id=sha1 --hash-style=gnu \
          -z now -z relro --eh-frame-hdr \
          -rpath /lib -dynamic-linker /lib/ld-likeos.so \
          -L$(LIBC_DIR) -L$(RTLD_DIR)

CRT1 = $(LIBC_DIR)/crt1.o

# Shared libraries to link against (ld-likeos.so provides _rtld_* symbols for dlfcn)
LIBS = -lc -l:ld-likeos.so

# Extra flags for auth programs that pull in libpam/libcrypt.
# -rpath-link lets ld resolve the *transitive* DT_NEEDED of our shared libs
# (libpam -> libcrypt -> libc) from the LikeOS build tree instead of falling
# through to the host's /usr/lib libraries.
AUTH_LDFLAGS = -L$(LIBPAM_DIR) -L$(LIBCRYPT_DIR) \
               -rpath-link $(LIBC_DIR):$(LIBCRYPT_DIR):$(LIBPAM_DIR):$(RTLD_DIR)

# Programs (sources live alongside this Makefile in user/bin/)
# getty/init link only against libc; login needs libpam+libcrypt (custom rule below).
PROGRAMS = hello ls cat cmp pwd stat progerr memstat uname nproc shutdown poweroff ps cp mv rm mkdir rmdir touch more less clear env kill find df du hexdump sleep strings file grep wc head tail echo printf free uptime dmesg which date time sort uniq cut tr sed expr tty yes true false top man hostname ping ifconfig netstat route arp traceroute arping dhclient dig nslookup host ln chmod readlink getty id whoami groups adduser deluser permbench kdump drminfo backlight likeos-display-save likeos-keyboard-save mktemp basename dirname setarch

# Test programs (sources live in user/bin/tests/, built as tests/<name>)
# test_libc has a custom rule (needs libpam+libcrypt for the auth tests).
TESTS = test_syscalls testmem teststress netstress openssltest usbtest ext4test fbtest pmap ttydump \
	forkstress wkstress codecheck disktest mounttest usbhotplug pathtest flocktest exectest threadtest kbench
TEST_BINS = $(addprefix tests/,$(TESTS))

# The audio tools talk to audiod through libaudio (custom rule below).
AUDIO_PROGS = audioctl audioplay audiotest audioinfo eventsound
AUDIO_LDFLAGS = -L$(LIBAUDIO_DIR) -rpath-link $(LIBC_DIR):$(LIBAUDIO_DIR):$(RTLD_DIR)

# The wifi command talks to netmgrd through libnetmgr (custom rule below).
NETMGR_PROGS = wifi
NETMGR_LDFLAGS = -L$(LIBNETMGR_DIR) -rpath-link $(LIBC_DIR):$(LIBNETMGR_DIR):$(RTLD_DIR)

# init, mount and umount share the mount table code of fstab-util.c
# (/etc/fstab, /proc/mounts, mount options, UUID=/LABEL= sources).
FSTAB_PROGS = init mount umount

all: $(PROGRAMS) $(FSTAB_PROGS) $(TEST_BINS) tests/test_libc login passwd su addgroup delgroup reboot halt \
	$(AUDIO_PROGS) $(NETMGR_PROGS) likeos-theme-save

# Generic link rule: crt1.o + program.o → PIE binary linked against libc.so + libpthread.so
define LINK_RULE
$(1): $(CRT1) $(1).o $(LDSCRIPT)
	$(LD) $(LDFLAGS) $(CRT1) $(1).o $(LIBS) -o $$@
endef

$(foreach prog,$(PROGRAMS),$(eval $(call LINK_RULE,$(prog))))
$(foreach prog,$(TEST_BINS),$(eval $(call LINK_RULE,$(prog))))

define FSTAB_LINK_RULE
$(1): $(CRT1) $(1).o fstab-util.o $(LDSCRIPT)
	$$(LD) $$(LDFLAGS) $$(CRT1) $(1).o fstab-util.o $$(LIBS) -o $$@
endef

$(foreach prog,$(FSTAB_PROGS),$(eval $(call FSTAB_LINK_RULE,$(prog))))

# login/su authenticate via libpam (which pulls in libcrypt transitively).
login: $(CRT1) login.o $(LDSCRIPT)
	$(LD) $(LDFLAGS) $(AUTH_LDFLAGS) $(CRT1) login.o -lpam $(LIBS) -o $@

su: $(CRT1) su.o $(LDSCRIPT)
	$(LD) $(LDFLAGS) $(AUTH_LDFLAGS) $(CRT1) su.o -lpam $(LIBS) -o $@

define AUDIO_LINK_RULE
$(1): $(CRT1) $(1).o $(LDSCRIPT)
	$$(LD) $$(LDFLAGS) $$(AUDIO_LDFLAGS) $$(CRT1) $(1).o -laudio $$(LIBS) -o $$@
endef

$(foreach prog,$(AUDIO_PROGS),$(eval $(call AUDIO_LINK_RULE,$(prog))))

define NETMGR_LINK_RULE
$(1): $(CRT1) $(1).o $(LDSCRIPT)
	$$(LD) $$(LDFLAGS) $$(NETMGR_LDFLAGS) $$(CRT1) $(1).o -lnetmgr $$(LIBS) -o $$@
endef

$(foreach prog,$(NETMGR_PROGS),$(eval $(call NETMGR_LINK_RULE,$(prog))))

# likeos-theme-save reads the theme setting and the CDE palettes with the
# desktop's own code (shell/theme-conf.c).
theme-conf.o: shell/theme-conf.c shell/theme-conf.h Makefile
	$(CC) $(CFLAGS) -c $< -o $@

likeos-theme-save.o: likeos-theme-save.c shell/theme-conf.h Makefile
	$(CC) $(CFLAGS) -Ishell -c $< -o $@

likeos-theme-save: $(CRT1) likeos-theme-save.o theme-conf.o $(LDSCRIPT)
	$(LD) $(LDFLAGS) $(CRT1) likeos-theme-save.o theme-conf.o $(LIBS) -o $@

# passwd hashes with libcrypt (crypt + crypt_gensalt) directly.
passwd: $(CRT1) passwd.o $(LDSCRIPT)
	$(LD) $(LDFLAGS) $(AUTH_LDFLAGS) $(CRT1) passwd.o -lcrypt $(LIBS) -o $@

# addgroup/delgroup are copies of adduser/deluser (mode chosen from argv[0]).
addgroup: adduser
	cp adduser addgroup

delgroup: deluser
	cp deluser delgroup

# test_libc: exercises pam_* and crypt() directly, so link both explicitly;
# and libudev (the input device information libinput reads).
tests/test_libc: $(CRT1) tests/test_libc.o $(LDSCRIPT)
	$(LD) $(LDFLAGS) $(AUTH_LDFLAGS) -L$(LIBUDEV_DIR) -rpath-link $(LIBUDEV_DIR) \
		$(CRT1) tests/test_libc.o -lpam -lcrypt -ludev $(LIBS) -o $@

# reboot and halt are copies of poweroff (determines action from argv[0])
reboot: poweroff
	cp poweroff reboot

halt: poweroff
	cp poweroff halt

%.o: %.c Makefile
	$(CC) $(CFLAGS) -c $< -o $@

%.o: %.S Makefile
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -f *.o $(PROGRAMS) likeos-theme-save $(FSTAB_PROGS) login passwd su addgroup delgroup reboot halt tests/*.o $(TEST_BINS) tests/test_libc
	rm -f $(AUDIO_PROGS) $(NETMGR_PROGS)
	rm -f *.d tests/*.d shell/*.d

.PHONY: all clean

# The header dependencies recorded by -MMD above.
-include $(wildcard *.d tests/*.d shell/*.d)
