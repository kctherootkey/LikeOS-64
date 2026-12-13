# flock(2) host unit tests, built with the build machine's compiler and the
# address and undefined-behaviour sanitizers (`run'), or the thread
# sanitizer (`run-tsan').  The lock table of kernel/fs/flock.c (its system
# call glue left out) against the strict fakes of kshim.h / kshim.c.  Run
# through host/test-locks.sh.
#
# Copyright (C) 2026 The LikeOS Project

HOSTCC ?= cc
OUT ?= .

SRC_DIR = ../../kernel/fs
ROOT = ../..

HOSTCFLAGS_COMMON = -std=gnu11 -O1 -g -D_GNU_SOURCE -DFLOCK_HOST_TEST -Wall \
	-Wextra -Werror -fno-omit-frame-pointer -I$(ROOT) -I. -pthread
HOSTCFLAGS = $(HOSTCFLAGS_COMMON) -fsanitize=address,undefined \
	-fno-sanitize-recover=all
HOSTCFLAGS_TSAN = $(HOSTCFLAGS_COMMON) -fsanitize=thread

TESTS = test_flock
UNITS_test_flock = $(SRC_DIR)/flock.c kshim.c
COMMON_DEPS = $(SRC_DIR)/flock.h kshim.h kshim.c

all: $(addprefix $(OUT)/,$(TESTS))

$(OUT)/test_flock: test_flock.c $(SRC_DIR)/flock.c $(COMMON_DEPS)
	$(HOSTCC) $(HOSTCFLAGS) test_flock.c $(UNITS_test_flock) -o $@

$(OUT)/test_flock_tsan: test_flock.c $(SRC_DIR)/flock.c $(COMMON_DEPS)
	$(HOSTCC) $(HOSTCFLAGS_TSAN) test_flock.c $(UNITS_test_flock) -o $@

run: $(addprefix $(OUT)/,$(TESTS))
	timeout 300 nice -n 19 $(OUT)/test_flock

run-tsan: $(addprefix $(OUT)/,$(addsuffix _tsan,$(TESTS)))
	# Address-space randomisation off: the thread sanitizer needs its
	# fixed layout, which a high mmap entropy breaks.
	timeout 600 nice -n 19 setarch -R $(OUT)/test_flock_tsan

clean:
	rm -f $(addprefix $(OUT)/,$(TESTS) $(addsuffix _tsan,$(TESTS)))

.PHONY: all run run-tsan clean
