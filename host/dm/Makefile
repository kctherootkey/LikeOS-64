# Device-mapper host unit tests, built with the build machine's compiler and
# the address and undefined-behaviour sanitizers.  The device-mapper's
# sources (all but the kernel glue in dm_dev.c) against the strict fakes of
# kshim.h / kshim.c.
#
# Copyright (C) 2026 The LikeOS Project

HOSTCC ?= cc
OUT ?= .

SRC_DIR = ../../kernel/dev/md
ROOT = ../..

HOSTCFLAGS = -std=gnu11 -O1 -g -D_GNU_SOURCE -DDM_HOST_TEST -Wall -Wextra \
	-Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	-fno-omit-frame-pointer -I$(ROOT) -I.

UNITS = $(SRC_DIR)/dm_core.c $(SRC_DIR)/dm_io.c $(SRC_DIR)/dm_table.c \
	$(SRC_DIR)/dm_target.c $(SRC_DIR)/dm_ioctl.c kshim.c

all: $(OUT)/test_dm

$(OUT)/test_dm: test_dm.c $(UNITS) $(wildcard $(SRC_DIR)/*.h) $(wildcard *.h) \
		$(ROOT)/kernel/uapi/dm_ioctl.h
	$(HOSTCC) $(HOSTCFLAGS) test_dm.c $(UNITS) -o $@

run: $(OUT)/test_dm
	timeout 300 nice -n 19 $(OUT)/test_dm

clean:
	rm -f $(OUT)/test_dm

.PHONY: all run clean
