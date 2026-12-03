# netmgrd host unit tests, built with the build machine's compiler and the
# address and undefined-behaviour sanitizers: the DHCP client against a
# scripted server (and 100k mutated packets), the supplicant parsers, the
# saved-network files (in a scratch directory), the primary/DNS policy,
# the passphrase -> PMK derivation, the protocol helpers, the request
# parser, the authorization decision and the list of interfaces netmgrd
# leaves alone (with the interface-type transitions); and the flow tests
# (below).  No system changes.
#
# Copyright (C) 2026 The LikeOS Project

HOSTCC ?= cc
OUT ?= .

SRC_DIR = ..
LIB_DIR = ../../../lib/libnetmgr

HOSTCFLAGS = -std=gnu11 -O1 -g -D_GNU_SOURCE -Wall -Wextra -Werror \
	-fsanitize=address,undefined -fno-sanitize-recover=all \
	-fno-omit-frame-pointer -I$(SRC_DIR) -I$(LIB_DIR)/include

UNITS = $(SRC_DIR)/dhcp.c $(SRC_DIR)/wpaparse.c $(SRC_DIR)/store.c \
	$(SRC_DIR)/psk.c $(SRC_DIR)/policy.c $(SRC_DIR)/auth.c \
	$(SRC_DIR)/util.c $(SRC_DIR)/unmanaged.c $(LIB_DIR)/src/nmproto.c

# The request parser runs against stubs of the rest of the daemon: its
# calls into the authorization and the state file are renamed to the
# test's.
REQ_RENAMES = -Dauth_may_modify=stub_auth_may_modify \
	-Dstate_save=stub_state_save

# The flow tests (test_flow.c): the daemon's interface, rtnetlink, Wi-Fi,
# DHCP, client and request code against a scripted kernel and supplicant.
# Each unit is compiled with its system calls renamed to the test's
# (netlink, the supplicant's sockets and process, the packet socket, the
# files) and the clock to the test's virtual one.
FLOW_CFLAGS = $(HOSTCFLAGS) -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 \
	-Dnow_ms=tnow
FLOW_NET = -Dsocket=fk_socket -Dbind=fk_bind -Dclose=fk_close \
	-Dsetsockopt=fk_setsockopt
FLOW_DEFS_rtnl = $(FLOW_NET) -Dsend=fk_send -Drecv=fk_recv -Dpoll=fk_poll
FLOW_DEFS_wifi = $(FLOW_NET) -Dconnect=fk_connect -Dsend=fk_send \
	-Drecv=fk_recv -Dpoll=fk_poll -Dunlink=fk_unlink -Dfcntl=fk_fcntl \
	-Dfork=fk_fork -Dkill=fk_kill -Dopen=fk_open -Ddup2=fk_dup2 \
	-Dexecve=fk_execve -Dwaitpid=fk_waitpid \
	-Dfile_write_atomic=fk_file_write_atomic -Dstore_save=fk_store_save \
	-Dstore_remove=fk_store_remove
FLOW_DEFS_dhcpio = $(FLOW_NET) -Dsendto=fk_sendto -Drecvfrom=fk_recvfrom \
	-Dlease_save=fk_lease_save
FLOW_DEFS_iface = -Dlease_save=fk_lease_save -Dlease_load=fk_lease_load \
	-Dunlink=fk_unlink
FLOW_DEFS_requests = -Dauth_may_modify=fk_auth_may_modify \
	-Dstate_save=fk_state_save
FLOW_DEFS_clients = -Dunlink=fk_unlink
FLOW_DEFS_util = -Unow_ms -Dnow_ms=util_clock_ms
FLOW_UNITS = iface rtnl wifi dhcpio clients requests unmanaged policy dhcp \
	store util wpaparse psk auth
FLOW_OBJS = $(FLOW_UNITS:%=$(OUT)/flow-%.o) $(OUT)/flow-nmproto.o \
	$(OUT)/flow-client.o

all: $(OUT)/test_netmgrd $(OUT)/test_flow

$(OUT)/flow-%.o: $(SRC_DIR)/%.c $(wildcard $(SRC_DIR)/*.h)
	$(HOSTCC) $(FLOW_CFLAGS) $(FLOW_DEFS_$*) -c $< -o $@

$(OUT)/flow-nmproto.o: $(LIB_DIR)/src/nmproto.c
	$(HOSTCC) $(FLOW_CFLAGS) -c $< -o $@

$(OUT)/flow-client.o: $(LIB_DIR)/src/client.c $(LIB_DIR)/src/nm_internal.h
	$(HOSTCC) $(HOSTCFLAGS) -DNM_HOST_TEST -I$(LIB_DIR)/src -c $< -o $@

$(OUT)/test_flow: test_flow.c $(FLOW_OBJS) $(wildcard $(SRC_DIR)/*.h)
	$(HOSTCC) $(FLOW_CFLAGS) -DNM_HOST_TEST -I$(LIB_DIR)/src test_flow.c \
		$(FLOW_OBJS) -o $@

$(OUT)/requests.o: $(SRC_DIR)/requests.c $(wildcard $(SRC_DIR)/*.h)
	$(HOSTCC) $(HOSTCFLAGS) $(REQ_RENAMES) -c $< -o $@

$(OUT)/test_netmgrd: test_netmgrd.c $(OUT)/requests.o $(UNITS) \
		$(wildcard $(SRC_DIR)/*.h)
	$(HOSTCC) $(HOSTCFLAGS) test_netmgrd.c $(OUT)/requests.o $(UNITS) -o $@

run: run-units run-flow

run-units: $(OUT)/test_netmgrd
	rm -rf $(OUT)/scratch && mkdir -p $(OUT)/scratch
	timeout 600 nice -n 19 $(OUT)/test_netmgrd $(OUT)/scratch

run-flow: $(OUT)/test_flow
	rm -rf $(OUT)/flow-scratch && mkdir -p $(OUT)/flow-scratch
	timeout 300 nice -n 19 $(OUT)/test_flow $(OUT)/flow-scratch

clean:
	rm -f $(OUT)/test_netmgrd $(OUT)/requests.o $(OUT)/test_flow \
		$(OUT)/flow-*.o
	rm -rf $(OUT)/scratch $(OUT)/flow-scratch

.PHONY: all run run-units run-flow clean
