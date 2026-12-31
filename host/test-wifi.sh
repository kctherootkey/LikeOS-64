#!/bin/sh
# Host test of the wireless compat layer (kernel/dev/nic/wireless/compat),
# the generic DMA API (kernel/hal/dma.c) and the firmware loader's
# conventional interface (kernel/ke/firmware.c), compiled freestanding with
# the kernel shim (host/kshim) and the harness's own shims (host/wifi) over
# real threads, with AddressSanitizer and UndefinedBehaviorSanitizer; and the
# cipher library (kernel/crypto) against plain libc.
#
#   host/test-wifi.sh [all|headers|unit|crypto|crypto-bench|cfg|iwl|n80211|brcmf|hwsim|mt76|rtw|ath|legacy|wpa] [cc options]
#       headers  every wl/ header in one unit and each one alone, with the
#                kernel's own compiler flags (no host shims)
#       unit     the unit tests under ASan/UBSan (bit operations, printf
#                extensions, parsing, allocation and the atomic reserve,
#                devres, DMA coherent/pool/bounce, xarray/idr, RCU grace
#                periods with concurrent readers, timers on a fake tick,
#                tasklets, kernel threads, semaphores, firmware requests,
#                rhashtable, CRCs, locks, page pools, kfifo)
#       crypto   the cipher library (kernel/crypto) under ASan/UBSan: the
#                standard test vectors, the IEEE 802.11 test frames, generic
#                against AES-NI/PCLMULQDQ (when this CPU has them) for all
#                lengths 0..2048, tamper tests
#       crypto-bench  the cipher library's throughput, optimised build
#       cfg      the wireless core (kernel/net/wireless) under ASan/UBSan
#                over the real generic netlink and attribute code, with
#                fake SoftMAC and full-MAC drivers (host/wifi/test_cfg.c);
#                groups cfg80211, nl80211, reg, rfkill (all by default, or
#                the names given after "cfg --")
#       iwl      the Intel wireless driver (kernel/dev/nic/wireless/iwlwifi)
#                under ASan/UBSan: PCI table and configuration lookup (the
#                three test machines), the firmware loader over every
#                iwlwifi image and PNVM of the host's firmware package
#                (IWL_FW_SRC, default /usr/lib/firmware), TLV and PNVM
#                parser fuzzers (IWL_FUZZ_ITERS, default 100000), NVM and
#                MCC parsers, res/firmware/wifi.list (groups testbeds tables
#                fw_real pnvm_real fw_fuzz pnvm_fuzz nvm, after "iwl --");
#                then the mvm op mode end to end over a fake transport and
#                firmware that checks every command, once per card: an
#                AX201 and an AX211 with 6 GHz (iwl-mvm alone: that part;
#                tests mvm_fw_checks mvm_scan mvm_scan_all mvm_connect_24
#                mvm_connect_5 after "iwl-mvm --"); then the dvm op mode
#                the same way over a fake device and firmware, one run
#                per part (iwl-dvm alone; tests dvm_fw_checks dvm_scan
#                dvm_connect_24 dvm_connect_5 dvm_reconnect dvm_restart)
#                and the mld op mode (iwl-mld alone)
#       n80211   net80211 (kernel/net/net80211) over the wireless core with a
#                fake SoftMAC driver and a simulated access point, driven
#                through nl80211 as wpa_supplicant does (host/wifi/
#                test_n80211.c): groups n80211-core, n80211-nl (the
#                receive tests with every frame in pieces), n80211-rc,
#                n80211-agg, n80211-fuzz
#                (all by default, or the names given after "n80211 --")
#       n80211-bench  receive/transmit throughput of net80211, optimised
#       brcmf    the Broadcom full-MAC driver (broadcom/brcmfmac, PCIe) over a
#                simulated dongle: tables, board names and firmware requests,
#                NVRAM parser + fuzz, bring-up, nl80211 glue, hostile
#                completions/indices, event fuzz (groups tables board nvram
#                attach glue msgbuf fweh, after "brcmf --")
#       hwsim    the simulated radio driver (hwsim) end to end: two radios,
#                one as an AP driven like hostapd, one as a client driven
#                like wpa_supplicant (host/wifi/test_hwsim.c), the
#                client's driver calls checked against the original
#                stack's order (host/wifi/cb_rec.h): groups
#                hwsim-e2e, hwsim-fuzz (after "hwsim --"; by default both,
#                then both again with hwsim-paged: every received frame
#                in a page fragment)
#       mt76     the MediaTek drivers (mediatek/mt76, PCIe) with a fake
#                register bus and a fake MCU: PCI tables and firmware
#                names, the loaders over every real firmware file
#                (MT76_FW_SRC, default /usr/lib/firmware) and over mutated
#                images, DMA rings with a hostile device, MT7921 bring-up
#                and a scan through nl80211, hostile RX descriptors and MCU
#                events (MT76_FUZZ_ITERS; groups tables fw_real fw_fuzz dma
#                glue rx mcu, after "mt76 --")
#       rtw      the Realtek drivers (realtek/rtw88, realtek/rtw89, PCIe): PCI
#                tables and firmware names, the firmware parsers over every
#                real rtw88/rtw89 file (RTW_FW_SRC, default /usr/lib/firmware)
#                and over mutated images, hostile receive descriptors, PHY
#                status reports and firmware events (RTW_FUZZ_ITERS), the
#                rtw89 receive ring with a hostile device, registration and
#                a scan through nl80211 with a fake firmware (groups tables
#                fw_real fw_fuzz rx c2h glue, after "rtw --")
#       ath      the Qualcomm Atheros drivers (ath/ath5k, ath9k, ath10k; PCI/
#                PCIe): PCI tables and firmware names, the ath10k firmware
#                and board-2.bin parsers over every real file (ATH_FW_SRC,
#                default /usr/lib/firmware) and over mutated images,
#                regulatory domains, hostile ath9k/ath5k receive
#                descriptors, ath10k over a fake firmware: boot,
#                registration, a scan through nl80211, restart, hostile
#                HTC/WMI/HTT messages (ATH_FUZZ_ITERS; groups tables fw_real
#                fw_fuzz regd rxdesc boot glue msgfuzz, after "ath --")
#       ath1x    the Qualcomm Wi-Fi 6/6E/7 drivers (ath/ath11k, ath12k; PCIe)
#                with the MHI host stack, the in-kernel QRTR router + name
#                service and the QMI helpers: PCI tables and firmware names,
#                board-2.bin/firmware-2.bin parsers over every real file
#                (ATH_FW_SRC, default /usr/lib/firmware) and mutated ones,
#                QMI round trips of every message + hostile messages, the
#                router with a fake remote node (lookup, request/response,
#                flow control, hostile packets), MHI rings with a hostile
#                device, ath11k's QMI conversation with a fake firmware,
#                hostile WMI/HTC/HTT messages (ATH_FUZZ_ITERS; groups tables
#                fw_real fw_fuzz qmi qrtr mhi boot msgfuzz, after "ath1x --")
#       legacy   the older PCI/PCIe drivers (realtek/rtlwifi, ralink/rt2x00,
#                broadcom/b43 on ssb/bcma): PCI tables and firmware names,
#                firmware checks over every real file (LG_FW_SRC, default
#                /usr/lib/firmware) and mutated ones, efuse/EEPROM/SPROM
#                parsers over garbage, hostile receive descriptors through
#                the drivers' receive paths, registration and a scan from
#                nl80211 (LG_FUZZ_ITERS; groups tables fw_real fw_fuzz rx
#                eeprom glue, after "legacy --")
#       wpa      the real wpa_supplicant 2.12 and hostapd 2.12 with libnl
#                3.12 (the ports' tarballs and configurations) against the
#                kernel's af_netlink, generic netlink, rtnetlink, nl80211,
#                cfg80211, net80211 and hwsim: the supplicant started as
#                netmgrd starts it, its control interface, scan, WPA2-PSK
#                and WPA3-SAE connections with data through the keys and
#                the client radio's driver calls in the original order,
#                netmgrd's parsers over the real replies, and iw 6.17
#                (host/wifi/test_wpa.c)
#       all      headers, unit, crypto, cfg, iwl, n80211, brcmf, hwsim, mt76,
#                rtw, ath, ath1x, legacy and wpa
#                (default)
# Run from the repository root, through tmp/boxed.sh.
#
# Copyright (C) 2026 The LikeOS Project

set -e
cd "$(dirname "$0")/.."
what=${1:-all}
[ $# -gt 0 ] && shift
TMP=${TMPDIR:-/tmp}/likeos-test-wifi.$$
trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP"
WLINC="-Ikernel/dev/nic/wireless/compat/include -Ikernel/net/net80211/include -Ikernel/net/wireless/include"

headers() {
	KFLAGS="-O2 -fno-strict-aliasing -m64 -ffreestanding -nostdlib -nostdinc
		-fno-builtin -mno-sse -mno-sse2 -mno-mmx -mno-80387 -mno-red-zone
		-mcmodel=kernel -fno-pic -Wall -Wextra -Werror
		-I. -Ikernel/hal/acpica/include -D__LIKEOS__ -D__LIKEOS_KERNEL__
		-DACPI_USE_BUILTIN_STDARG $WLINC"
	hdrs=$(cd kernel/dev/nic/wireless/compat/include && find wl -name '*.h' | sort)
	for h in $hdrs; do echo "#include <$h>"; done > "$TMP/all.c"
	echo 'int wl_all_headers(void); int wl_all_headers(void) { return 0; }' >> "$TMP/all.c"
	timeout 300 nice -n 10 cc $KFLAGS -fsyntax-only "$TMP/all.c"
	n=0
	for h in $hdrs; do
		echo "#include <$h>" > "$TMP/one.c"
		timeout 60 nice -n 10 cc $KFLAGS -fsyntax-only "$TMP/one.c"
		n=$((n + 1))
	done
	echo "headers: all $n together and each alone: OK"
}

unit() {
	SAN="-fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
	KFLAGS="-std=gnu11 -O1 -g -ffreestanding -nostdinc -fno-builtin -I.
		-D__LIKEOS__ -D__LIKEOS_KERNEL__ -Wall -Wextra -Werror
		-Wno-unused-function -Wno-sign-compare $SAN $WLINC
		-include host/wifi/prelude.h $*"
	C=kernel/dev/nic/wireless/compat
	for f in $C/wl_core.c kernel/io/pointer.c host/ksyms/nosyms.c $C/wl_alloc.c kernel/mm/page_use.c $C/wl_device.c $C/wl_sched.c \
		$C/wl_timer.c kernel/ke/rcu.c $C/wl_idr.c $C/wl_rhashtable.c \
		$C/wl_bitmap.c $C/wl_crc.c $C/wl_page_pool.c kernel/hal/dma.c \
		kernel/ke/firmware.c kernel/ke/workqueue.c host/kshim/kshim.c \
		host/wifi/hshim.c host/wifi/test_wifi.c; do
		timeout 300 nice -n 10 cc $KFLAGS -c "$f" -o "$TMP/$(echo "$f" | tr / _ ).o"
	done
	for f in host/kshim/hrt.c host/wifi/hlibc.c; do
		timeout 300 nice -n 10 cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN \
			-c "$f" -o "$TMP/$(basename "$f" .c).host.o"
	done
	timeout 300 cc $SAN -pthread -rdynamic -o "$TMP/test-wifi" "$TMP"/*.o
	export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}
	export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
	timeout 600 nice -n 10 "$TMP/test-wifi"
}

# The cipher library builds against plain libc (-DCRYPTO80211_HOST); the
# compat layer's CRC-32 (WEP ICV) comes from wl_crc.c built as in unit().
crypto_build() {
	opt=$1
	shift
	CF="-std=gnu11 $opt -DCRYPTO80211_HOST -I. -Wall -Wextra -Werror $*"
	for f in kernel/crypto/*.c host/wifi/test_crypto.c; do
		x=
		case $f in
		*/aes_ni.c) x="-mssse3 -msse4.1 -maes -mpclmul" ;;
		esac
		timeout 300 nice -n 10 cc $CF $x -c "$f" \
			-o "$TMP/c_$(basename "$f" .c).o"
	done
	timeout 300 nice -n 10 cc -std=gnu11 $opt -ffreestanding -nostdinc \
		-fno-builtin -I. -D__LIKEOS__ -D__LIKEOS_KERNEL__ -Wall -Wextra \
		-Werror -Wno-unused-function -Wno-sign-compare $WLINC \
		-include host/wifi/prelude.h $* \
		-c kernel/dev/nic/wireless/compat/wl_crc.c -o "$TMP/c_wl_crc.o"
	timeout 300 cc $* -o "$TMP/test-crypto" "$TMP"/c_*.o
}

crypto() {
	SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
	crypto_build "-O1 -g" $SAN "$@"
	export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=1:abort_on_error=1}
	export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
	timeout 600 nice -n 10 "$TMP/test-crypto"
}

crypto_bench() {
	crypto_build "-O2" "$@"
	timeout 600 nice -n 10 "$TMP/test-crypto" bench
}

# The wireless core: cfg80211, nl80211, regulatory (with the database
# generated from kernel/net/wireless/regdb as the kernel build does), rfkill,
# over genetlink/nlattr/skb from kernel/net and the fakes of host/wifi/hnet.c.
cfg() {
	SAN="-fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
	opts=
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do opts="$opts $1"; shift; done
	[ "$1" = "--" ] && shift
	KFLAGS="-std=gnu11 -O1 -g -ffreestanding -nostdinc -fno-builtin -I.
		-D__LIKEOS__ -D__LIKEOS_KERNEL__ -DWL_HOST_WITH_NET -Wall -Wextra
		-Werror -Wno-unused-function -Wno-sign-compare $SAN $WLINC
		-include host/wifi/prelude.h $opts"
	R=kernel/net/wireless/regdb
	timeout 300 nice -n 10 cc -O2 -Wall -Wextra -Werror -o "$TMP/gen_regdb" \
		kernel/net/wireless/gen_regdb.c -lm
	"$TMP/gen_regdb" $R/db.txt "$(cat $R/VERSION)" "$TMP/regdb_data.c"
	C=kernel/dev/nic/wireless/compat
	for f in $C/wl_core.c kernel/io/pointer.c host/ksyms/nosyms.c $C/wl_alloc.c kernel/mm/page_use.c $C/wl_device.c $C/wl_sched.c \
		$C/wl_timer.c kernel/ke/rcu.c $C/wl_idr.c $C/wl_rhashtable.c \
		$C/wl_bitmap.c $C/wl_crc.c kernel/hal/dma.c kernel/ke/firmware.c \
		kernel/ke/workqueue.c host/kshim/kshim.c host/wifi/hshim.c \
		kernel/net/netlink/nlattr.c kernel/net/netlink/genetlink.c \
		kernel/net/skb.c kernel/net/wireless/*.c \
		"$TMP/regdb_data.c" host/wifi/hnet.c host/wifi/test_cfg.c; do
		case $f in */gen_regdb.c | */wl_sysfs.c) continue ;; esac
		timeout 300 nice -n 10 cc $KFLAGS -c "$f" \
			-o "$TMP/k_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
	done
	for f in host/kshim/hrt.c host/wifi/hlibc.c; do
		timeout 300 nice -n 10 cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN \
			-c "$f" -o "$TMP/h_$(basename "$f" .c).o"
	done
	# the cipher library (Michael for TKIP MIC failure reports), built as
	# in crypto_build()
	for f in kernel/crypto/*.c; do
		x=
		case $f in
		*/aes_ni.c) x="-mssse3 -msse4.1 -maes -mpclmul" ;;
		esac
		timeout 300 nice -n 10 cc -std=gnu11 -O1 -g -DCRYPTO80211_HOST -I. \
			-Wall -Wextra -Werror $SAN $x -c "$f" \
			-o "$TMP/h_c_$(basename "$f" .c).o"
	done
	timeout 300 cc $SAN -pthread -rdynamic -o "$TMP/test-cfg" "$TMP"/k_*.o \
		"$TMP"/h_*.o -lm
	export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}
	export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
	timeout 900 nice -n 10 "$TMP/test-cfg" "$@"
}

# The Intel wireless driver (kernel/dev/nic/wireless/iwlwifi): the PCI
# table and configuration lookup, the firmware loader over every iwlwifi
# image of the build host's firmware package (IWL_FW_SRC, decompressed into
# the temporary directory), the PNVM parser, fuzzers over both, the NVM and
# MCC parsers, res/firmware/wifi.list against the naming rules.  Built like
# cfg (the wireless core is linked in for the regulatory and channel
# helpers); the driver's files with the kernel build's iwlwifi flags.
# Functions of the transport and the op modes the tested code calls but
# the tests never reach are stubs (host/wifi/iwl_stubs.c).  Then the mvm
# op modes end to end (iwl_om below).  iwl_setup: the firmware files,
# flags and regulatory database of both.
iwl_setup() {
	FWSRC=${IWL_FW_SRC:-/usr/lib/firmware}
	O="$TMP/iwl"
	mkdir -p "$O/fw"
	nfw=0
	for f in "$FWSRC"/iwlwifi-*; do
		[ -e "$f" ] || continue
		b=$(basename "$f" .zst)
		case $f in
		*.zst) zstd -q -d -f "$f" -o "$O/fw/$b" ;;
		*) cp -L "$f" "$O/fw/$b" ;;
		esac
		nfw=$((nfw + 1))
	done
	echo "iwl: $nfw firmware files from $FWSRC"
	KFLAGS="-std=gnu11 -O1 -g -ffreestanding -nostdinc -fno-builtin -I.
		-D__LIKEOS__ -D__LIKEOS_KERNEL__ -DWL_HOST_WITH_NET -Wall -Wextra
		-Werror -Wno-unused-function -Wno-sign-compare $SAN $WLINC
		-include host/wifi/prelude.h $opts"
	IWL=kernel/dev/nic/wireless/iwlwifi
	IFLAGS="-I$IWL -include $IWL/iwl-likeos-config.h -fshort-wchar
		-Wno-unused-parameter -Wno-missing-field-initializers
		-Wno-type-limits -Wno-address-of-packed-member -Wno-pointer-sign
		-Wno-override-init"
	R=kernel/net/wireless/regdb
	timeout 300 nice -n 10 cc -O2 -Wall -Wextra -Werror -o "$O/gen_regdb" \
		kernel/net/wireless/gen_regdb.c -lm
	"$O/gen_regdb" $R/db.txt "$(cat $R/VERSION)" "$O/regdb_data.c"
}

iwl() {
	SAN="-fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
	opts=
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do opts="$opts $1"; shift; done
	[ "$1" = "--" ] && shift
	iwl_setup
	C=kernel/dev/nic/wireless/compat
	for f in $C/wl_core.c kernel/io/pointer.c host/ksyms/nosyms.c $C/wl_alloc.c kernel/mm/page_use.c $C/wl_device.c $C/wl_sched.c \
		$C/wl_timer.c kernel/ke/rcu.c $C/wl_idr.c $C/wl_rhashtable.c \
		$C/wl_bitmap.c $C/wl_crc.c $C/wl_scatterlist.c kernel/hal/dma.c \
		kernel/ke/firmware.c kernel/ke/workqueue.c host/kshim/kshim.c \
		host/wifi/hshim.c kernel/net/netlink/nlattr.c \
		kernel/net/netlink/genetlink.c kernel/net/skb.c \
		kernel/net/wireless/*.c "$O/regdb_data.c" host/wifi/hnet.c; do
		case $f in */gen_regdb.c | */wl_sysfs.c) continue ;; esac
		timeout 300 nice -n 10 cc $KFLAGS -c "$f" \
			-o "$O/k_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
	done
	for f in $IWL/iwl-debug.c $IWL/iwl-dbg-tlv.c $IWL/iwl-nvm-utils.c $IWL/iwl-utils.c \
		$IWL/iwl-trans.c $IWL/fw/img.c $IWL/fw/notif-wait.c $IWL/fw/uefi.c \
		$IWL/cfg/*.c host/wifi/iwl_t_drv.c host/wifi/iwl_t_pci.c \
		host/wifi/iwl_t_nvm.c host/wifi/iwl_t_pnvm.c \
		host/wifi/iwl_stubs.c host/wifi/test_iwl.c; do
		timeout 300 nice -n 10 cc $KFLAGS $IFLAGS -DKBUILD_MODNAME='"iwlwifi"' \
			-c "$f" -o "$O/i_$(echo "$f" | tr / _ ).o"
	done
	for f in host/kshim/hrt.c host/wifi/hlibc.c host/wifi/iwl_host.c; do
		timeout 300 nice -n 10 cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN \
			-c "$f" -o "$O/h_$(basename "$f" .c).o"
	done
	# the cipher library (the wireless core's Michael MIC), as in cfg()
	for f in kernel/crypto/*.c; do
		x=
		case $f in
		*/aes_ni.c) x="-mssse3 -msse4.1 -maes -mpclmul" ;;
		esac
		timeout 300 nice -n 10 cc -std=gnu11 -O1 -g -DCRYPTO80211_HOST -I. \
			-Wall -Wextra -Werror $SAN $x -c "$f" \
			-o "$O/h_c_$(basename "$f" .c).o"
	done
	timeout 300 cc $SAN -pthread -rdynamic -o "$O/test-iwl" "$O"/k_*.o \
		"$O"/i_*.o "$O"/h_*.o -lm
	export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}
	export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
	IWL_FW_DIR="$O/fw" timeout 1800 nice -n 10 "$O/test-iwl" "$@" || return 1
	iwl_om mvm "$@" || return 1
	iwl_om dvm "$@" || return 1
	iwl_om mld "$@"
}

# The mvm, dvm and mld op modes of the Intel driver end to end (host/wifi/
# iwl_t_mvm.c, iwl_t_dvm.c, iwl_t_mld.c): the op mode over a fake
# transport and a fake
# device whose firmware validates every command as the device does, the
# connection of host/wifi/conn_sim.c (scan, WPA2 connection, data,
# deauthentication, reconnection) with the firmware command order
# checked.  dvm runs once per part (6205, 5300, 1000, 2230).  Kernel
# functions nothing here provides are stubbed (a call stops the run).
# iwl-mvm / iwl-dvm / iwl-mld alone: that op mode (tests after "--").
iwl_om_group() {
	SAN="-fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
	om=$1
	shift
	opts=
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do opts="$opts $1"; shift; done
	[ "$1" = "--" ] && shift
	iwl_setup
	export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}
	export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
	iwl_om "$om" "$@"
}

iwl_om() {
	# IWL_OM_BUILD_DIR: build there and keep it, rebuilding only the
	# objects whose source changed (header changes are not seen)
	om=$1
	shift
	if [ -n "${IWL_OM_BUILD_DIR:-}" ]; then
		O="$IWL_OM_BUILD_DIR/$om"
	else
		O="$TMP/iwl/$om"
		rm -rf "$O"
	fi
	mkdir -p "$O/k" "$O/h"
	cmp -s "$TMP/iwl/regdb_data.c" "$O/regdb_data.c" ||
		cp "$TMP/iwl/regdb_data.c" "$O/regdb_data.c"
	C=kernel/dev/nic/wireless/compat
	for f in $C/wl_core.c kernel/io/pointer.c host/ksyms/nosyms.c $C/wl_alloc.c kernel/mm/page_use.c $C/wl_device.c $C/wl_sched.c \
		$C/wl_timer.c kernel/ke/rcu.c $C/wl_idr.c $C/wl_rhashtable.c \
		$C/wl_bitmap.c $C/wl_crc.c $C/wl_netns.c $C/wl_scatterlist.c \
		$C/wl_page_pool.c kernel/hal/dma.c kernel/ke/firmware.c \
		kernel/ke/workqueue.c kernel/ke/ida.c host/kshim/kshim.c \
		host/wifi/hshim.c kernel/net/netlink/nlattr.c \
		kernel/net/netlink/genetlink.c kernel/net/skb.c \
		kernel/net/wireless/*.c kernel/net/net80211/*.c \
		"$O/regdb_data.c" host/wifi/hnet.c host/wifi/conn_sim.c; do
		case $f in */gen_regdb.c | */wl_sysfs.c) continue ;; esac
		o="$O/k/k_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
		[ -f "$o" ] && [ "$o" -nt "$f" ] && continue
		timeout 300 nice -n 10 cc $KFLAGS -c "$f" -o "$o" || return 1
	done
	case $om in
	dvm) oms="$IWL/dvm/main.c $IWL/dvm/rs.c $IWL/dvm/mac80211.c
		$IWL/dvm/ucode.c $IWL/dvm/tx.c $IWL/dvm/lib.c $IWL/dvm/calib.c
		$IWL/dvm/tt.c $IWL/dvm/sta.c $IWL/dvm/rx.c $IWL/dvm/eeprom.c
		$IWL/dvm/power.c $IWL/dvm/scan.c $IWL/dvm/rxon.c
		$IWL/dvm/devices.c" ;;
	mvm) oms=$(for x in fw mac80211 nvm ops phy-ctxt mac-ctxt utils rx \
		rxmq tx binding quota sta sf scan time-event rs rs-fw power coex \
		tt offloading tdls ftm-responder ftm-initiator rfi mld-key \
		mld-mac link mld-sta mld-mac80211 ptp time-sync; do
		echo "$IWL/mvm/$x.c"; done) ;;
	mld) oms=$(for x in mld notif mac80211 fw power iface link rx mcc \
		session-protect phy scan sta tx coex tlc agg key regulatory ap \
		thermal roc stats low_latency mlo ptp time_sync ftm-initiator \
		nan; do echo "$IWL/mld/$x.c"; done) ;;
	esac
	# the driver core and firmware runtime as the kernel builds them
	# (the Intel driver and op mode lists of the Makefile), the op mode,
	# then the test units
	for f in $IWL/iwl-io.c $IWL/iwl-drv.c $IWL/iwl-debug.c \
		$IWL/iwl-nvm-utils.c $IWL/iwl-utils.c $IWL/iwl-phy-db.c \
		$IWL/iwl-nvm-parse.c $IWL/iwl-dbg-tlv.c $IWL/iwl-trans.c \
		$IWL/cfg/*.c $IWL/fw/img.c $IWL/fw/notif-wait.c $IWL/fw/rs.c \
		$IWL/fw/dbg.c $IWL/fw/dbg-old.c $IWL/fw/pnvm.c $IWL/fw/dump.c \
		$IWL/fw/regulatory.c $IWL/fw/paging.c $IWL/fw/smem.c \
		$IWL/fw/init.c $IWL/fw/acpi.c $IWL/fw/uefi.c $oms \
		host/wifi/iwl_t_pci.c host/wifi/iwl_t_$om.c; do
		o="$O/k/i_$(echo "$f" | tr / _ ).o"
		[ -f "$o" ] && [ "$o" -nt "$f" ] && continue
		# the op modes take the private area of a NULL interface
		# before they check for NULL (pointer arithmetic only), and
		# move the 6 GHz band number into the top bits of an int (as
		# in the kernel, which is built without this check)
		x=
		case $f in */dvm/* | */mld/* | */mvm/*)
			x="-fno-sanitize=null -fno-sanitize=shift-base" ;;
		esac
		timeout 300 nice -n 10 cc $KFLAGS $IFLAGS $x \
			-DKBUILD_MODNAME='"iwlwifi"' -c "$f" -o "$o" || return 1
	done
	for f in host/kshim/hrt.c host/wifi/hlibc.c host/wifi/iwl_host.c; do
		timeout 300 nice -n 10 cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN \
			-c "$f" -o "$O/h/h_$(basename "$f" .c).o" || return 1
	done
	for f in kernel/crypto/*.c; do
		x=
		case $f in
		*/aes_ni.c) x="-mssse3 -msse4.1 -maes -mpclmul" ;;
		esac
		timeout 300 nice -n 10 cc -std=gnu11 -O1 -g -DCRYPTO80211_HOST -I. \
			-Wall -Wextra -Werror $SAN $x -c "$f" \
			-o "$O/h/h_c_$(basename "$f" .c).o" || return 1
	done
	# kernel functions nothing here provides: stubs that stop the run
	ld -r -o "$O/kpart.o" "$O"/k/*.o
	ld -r -o "$O/hpart.o" "$O"/h/*.o
	nm --defined-only -g "$O/hpart.o" | awk '{print $3}' | sort -u > "$O/hdef"
	nm -u "$O/kpart.o" | awk '{print $2}' | sort -u |
		grep -Ev '^(__asan|__ubsan|__sanitizer|__stack_chk|__start_|__stop_|_GLOBAL_OFFSET_TABLE_$|mem(cpy|set|move|cmp)$|__tls_get_addr$|__wrap_|__real_)' |
		comm -23 - "$O/hdef" > "$O/undef"
	{
		echo '/* generated by host/test-wifi.sh iwl: kernel functions nothing here provides */'
		echo 'void h_abort(void) __attribute__((noreturn));'
		echo 'int h_printf(const char *fmt, ...);'
		while read -r sym; do
			printf 'void %s(void); void %s(void) { h_printf("unprovided kernel function %%s called\\n", "%s"); h_abort(); }\n' "$sym" "$sym" "$sym"
		done < "$O/undef"
	} > "$O/autostub.c"
	[ -s "$O/undef" ] && echo "iwl $om: stubbed (stop the run if called): $(tr '\n' ' ' < "$O/undef")" >&2
	timeout 300 cc -std=gnu11 -O1 -g -c "$O/autostub.c" -o "$O/autostub.o" || return 1
	# (the objects themselves: --wrap applies to calls between input
	# objects, which a relocatable kpart.o would have bound)
	timeout 300 cc $SAN -pthread -rdynamic -Wl,--wrap=ieee80211_tx_dequeue \
		-o "$O/test-iwl-$om" "$O"/k/*.o "$O"/h/*.o "$O/autostub.o" -lm || return 1
	case $om in
	dvm)
		for p in 6205 5300 1000 2230; do
			echo "iwl dvm: part $p"
			IWL_FW_DIR="$TMP/iwl/fw" timeout 1800 nice -n 10 \
				"$O/test-iwl-$om" "dev=$p" "$@" || return 1
		done ;;
	mvm)
		for p in ax201 ax211; do
			echo "iwl mvm: card $p"
			IWL_FW_DIR="$TMP/iwl/fw" timeout 1800 nice -n 10 \
				"$O/test-iwl-$om" "card=$p" "$@" || return 1
		done ;;
	*)
		IWL_FW_DIR="$TMP/iwl/fw" timeout 1800 nice -n 10 "$O/test-iwl-$om" "$@" ;;
	esac
}

# The Broadcom full-MAC driver (kernel/dev/nic/wireless/broadcom/brcmfmac):
# the PCI and firmware tables against res/firmware/wifi.list and the build
# host's brcm firmware (BRCMF_FW_SRC, decompressed into the temporary
# directory), the board name from the SMBIOS strings, the firmware request,
# the NVRAM parser (real files + fuzzing), and the driver over a simulated
# dongle (host/wifi/brcmf_t_*.c: the real PCIe ring and message-buffer code,
# a fake firmware): bring-up, scan/connect/keys/PMKSA/power save/data over
# nl80211, hostile completions and ring indices, hostile events.  Groups
# after "brcmf --": tables board nvram attach glue msgbuf fweh.
brcmf() {
	SAN="-fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
	opts=
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do opts="$opts $1"; shift; done
	[ "$1" = "--" ] && shift
	FWSRC=${BRCMF_FW_SRC:-/usr/lib/firmware}
	O="$TMP/brcmf"
	mkdir -p "$O/fw/brcm"
	nfw=0
	for f in "$FWSRC"/brcm/brcmfmac*; do
		[ -e "$f" ] || continue
		b=$(basename "$f" .zst)
		case $b in
		*-pcie.*|*.txt) ;;
		*) continue ;;
		esac
		case $f in
		*.zst) zstd -q -d -f "$f" -o "$O/fw/brcm/$b" ;;
		*) cp -L "$f" "$O/fw/brcm/$b" ;;
		esac
		nfw=$((nfw + 1))
	done
	echo "brcmf: $nfw firmware/NVRAM files from $FWSRC/brcm"
	KFLAGS="-std=gnu11 -O1 -g -ffreestanding -nostdinc -fno-builtin -I.
		-D__LIKEOS__ -D__LIKEOS_KERNEL__ -DWL_HOST_WITH_NET -Wall -Wextra
		-Werror -Wno-unused-function -Wno-sign-compare $SAN $WLINC
		-include host/wifi/prelude.h $opts"
	B=kernel/dev/nic/wireless/broadcom/brcmfmac
	BFLAGS="-I$B -I$B/include -include $B/brcmf-likeos-config.h
		-fshort-wchar -Wno-unused-parameter -Wno-missing-field-initializers
		-Wno-type-limits -Wno-pointer-sign -Wno-maybe-uninitialized"
	R=kernel/net/wireless/regdb
	timeout 300 nice -n 10 cc -O2 -Wall -Wextra -Werror -o "$O/gen_regdb" \
		kernel/net/wireless/gen_regdb.c -lm
	"$O/gen_regdb" $R/db.txt "$(cat $R/VERSION)" "$O/regdb_data.c"
	C=kernel/dev/nic/wireless/compat
	for f in $C/wl_core.c kernel/io/pointer.c host/ksyms/nosyms.c $C/wl_alloc.c kernel/mm/page_use.c $C/wl_device.c $C/wl_sched.c \
		$C/wl_timer.c kernel/ke/rcu.c $C/wl_idr.c $C/wl_rhashtable.c \
		$C/wl_bitmap.c $C/wl_crc.c $C/wl_scatterlist.c $C/wl_netdev.c \
		kernel/hal/dma.c kernel/ke/firmware.c kernel/ke/workqueue.c \
		host/kshim/kshim.c host/wifi/hshim.c kernel/net/netlink/nlattr.c \
		kernel/net/netlink/genetlink.c kernel/net/skb.c \
		kernel/net/wireless/*.c "$O/regdb_data.c" host/wifi/hnet.c; do
		case $f in */gen_regdb.c | */wl_sysfs.c) continue ;; esac
		timeout 300 nice -n 10 cc $KFLAGS -c "$f" \
			-o "$O/k_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
	done
	# the driver; pcie.c, msgbuf.c and firmware.c come in through the
	# test units that include them
	for f in $B/*.c $B/wcc/core.c $B/cyw/core.c $B/bca/core.c \
		$B/brcmutil/utils.c $B/brcmutil/d11.c host/wifi/brcmf_t_pcie.c \
		host/wifi/brcmf_t_msgbuf.c host/wifi/brcmf_t_fw.c \
		host/wifi/brcmf_t_net.c host/wifi/test_brcmf.c; do
		case $f in */pcie.c|*/msgbuf.c|*/firmware.c) continue ;; esac
		timeout 300 nice -n 10 cc $KFLAGS $BFLAGS \
			-DKBUILD_MODNAME='"brcmfmac"' \
			-c "$f" -o "$O/b_$(echo "$f" | tr / _ ).o"
	done
	for f in host/kshim/hrt.c host/wifi/hlibc.c host/wifi/iwl_host.c; do
		timeout 300 nice -n 10 cc -std=gnu11 -O1 -g -Wall -Wextra -Werror $SAN \
			-c "$f" -o "$O/h_$(basename "$f" .c).o"
	done
	# the cipher library (the wireless core's Michael MIC), as in cfg()
	for f in kernel/crypto/*.c; do
		x=
		case $f in
		*/aes_ni.c) x="-mssse3 -msse4.1 -maes -mpclmul" ;;
		esac
		timeout 300 nice -n 10 cc -std=gnu11 -O1 -g -DCRYPTO80211_HOST -I. \
			-Wall -Wextra -Werror $SAN $x -c "$f" \
			-o "$O/h_c_$(basename "$f" .c).o"
	done
	timeout 300 cc $SAN -pthread -rdynamic -o "$O/test-brcmf" "$O"/k_*.o \
		"$O"/b_*.o "$O"/h_*.o -lm
	export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}
	export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
	BRCMF_FW_DIR="$O/fw" timeout 1800 nice -n 10 "$O/test-brcmf" "$@"
}

# net80211 (kernel/net/net80211) over the wireless core, with a fake SoftMAC
# driver and a simulated access point (host/wifi/test_n80211.c).  $1: the
# optimisation/sanitizer flags; the rest: groups for the test binary.
n80211_build() {
	opt=$1
	shift
	KFLAGS="-std=gnu11 $opt -ffreestanding -nostdinc -fno-builtin -I.
		-D__LIKEOS__ -D__LIKEOS_KERNEL__ -DWL_HOST_WITH_NET -Wall -Wextra
		-Werror -Wno-unused-function -Wno-sign-compare $WLINC
		-include host/wifi/prelude.h"
	R=kernel/net/wireless/regdb
	timeout 300 nice -n 10 cc -O2 -Wall -Wextra -Werror -o "$TMP/gen_regdb" \
		kernel/net/wireless/gen_regdb.c -lm
	"$TMP/gen_regdb" $R/db.txt "$(cat $R/VERSION)" "$TMP/regdb_data.c"
	C=kernel/dev/nic/wireless/compat
	rm -f "$TMP"/n_*.o
	for f in $C/wl_core.c kernel/io/pointer.c host/ksyms/nosyms.c $C/wl_alloc.c kernel/mm/page_use.c $C/wl_device.c $C/wl_sched.c \
		$C/wl_timer.c kernel/ke/rcu.c $C/wl_idr.c $C/wl_rhashtable.c \
		$C/wl_bitmap.c $C/wl_crc.c kernel/hal/dma.c kernel/ke/firmware.c \
		kernel/ke/workqueue.c host/kshim/kshim.c host/wifi/hshim.c \
		kernel/net/netlink/nlattr.c kernel/net/netlink/genetlink.c \
		kernel/net/skb.c kernel/net/wireless/*.c kernel/net/net80211/*.c \
		"$TMP/regdb_data.c" host/wifi/hnet.c host/wifi/test_n80211.c; do
		case $f in */gen_regdb.c | */wl_sysfs.c) continue ;; esac
		timeout 300 nice -n 10 cc $KFLAGS -c "$f" \
			-o "$TMP/n_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
	done
	for f in host/kshim/hrt.c host/wifi/hlibc.c; do
		timeout 300 nice -n 10 cc -std=gnu11 $opt -Wall -Wextra -Werror \
			-c "$f" -o "$TMP/n_h_$(basename "$f" .c).o"
	done
	for f in kernel/crypto/*.c; do
		x=
		case $f in
		*/aes_ni.c) x="-mssse3 -msse4.1 -maes -mpclmul" ;;
		esac
		timeout 300 nice -n 10 cc -std=gnu11 $opt -DCRYPTO80211_HOST -I. \
			-Wall -Wextra -Werror $x -c "$f" \
			-o "$TMP/n_hc_$(basename "$f" .c).o"
	done
	timeout 300 cc $opt -pthread -rdynamic -o "$TMP/test-n80211" \
		"$TMP"/n_*.o -lm
}

n80211() {
	SAN="-fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
	[ "$1" = "--" ] && shift
	n80211_build "-O1 -g $SAN"
	export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}
	export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
	if [ $# -gt 0 ]; then
		timeout 1800 nice -n 10 "$TMP/test-n80211" "$@"
	else
		timeout 1800 nice -n 10 "$TMP/test-n80211" n80211-core n80211-nl \
			n80211-rc n80211-agg n80211-fuzz
	fi
}

# The simulated radio (mac80211_hwsim) end to end: two radios on one
# simulated air, net80211, the wireless core and nl80211; hostapd's and
# wpa_supplicant's requests (host/wifi/test_hwsim.c).  Groups after
# "hwsim --": hwsim-e2e, hwsim-fuzz (both by default, then both again
# with hwsim-paged: every received frame in a page fragment).
hwsim() {
	SAN="-fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
	[ "$1" = "--" ] && shift
	opt="-O1 -g $SAN"
	KFLAGS="-std=gnu11 $opt -ffreestanding -nostdinc -fno-builtin -I.
		-D__LIKEOS__ -D__LIKEOS_KERNEL__ -DWL_HOST_WITH_NET -Wall -Wextra
		-Werror -Wno-unused-function -Wno-sign-compare $WLINC
		-include host/wifi/prelude.h"
	R=kernel/net/wireless/regdb
	O="$TMP/hwsim"
	mkdir -p "$O"
	timeout 300 nice -n 10 cc -O2 -Wall -Wextra -Werror -o "$O/gen_regdb" \
		kernel/net/wireless/gen_regdb.c -lm
	"$O/gen_regdb" $R/db.txt "$(cat $R/VERSION)" "$O/regdb_data.c"
	C=kernel/dev/nic/wireless/compat
	H=kernel/dev/nic/wireless/hwsim
	for f in $C/wl_core.c kernel/io/pointer.c host/ksyms/nosyms.c $C/wl_alloc.c kernel/mm/page_use.c $C/wl_device.c $C/wl_sched.c \
		$C/wl_timer.c kernel/ke/rcu.c $C/wl_idr.c $C/wl_rhashtable.c \
		$C/wl_bitmap.c $C/wl_crc.c $C/wl_netns.c kernel/hal/dma.c \
		kernel/ke/firmware.c kernel/ke/workqueue.c kernel/ke/ida.c \
		host/kshim/kshim.c \
		host/wifi/hshim.c kernel/net/netlink/nlattr.c \
		kernel/net/netlink/genetlink.c kernel/net/skb.c \
		kernel/net/wireless/*.c kernel/net/net80211/*.c \
		"$O/regdb_data.c" host/wifi/hnet.c host/wifi/test_hwsim.c; do
		case $f in */gen_regdb.c | */wl_sysfs.c) continue ;; esac
		timeout 300 nice -n 10 cc $KFLAGS -c "$f" \
			-o "$O/k_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
	done
	for f in $H/mac80211_hwsim_main.c $H/mac80211_hwsim_nan.c; do
		timeout 300 nice -n 10 cc $KFLAGS -I$H -Wno-unused-parameter \
			-Wno-missing-field-initializers -Wno-type-limits \
			-DKBUILD_MODNAME='"mac80211_hwsim"' -c "$f" \
			-o "$O/d_$(basename "$f" .c).o"
	done
	for f in host/kshim/hrt.c host/wifi/hlibc.c; do
		timeout 300 nice -n 10 cc -std=gnu11 $opt -Wall -Wextra -Werror \
			-c "$f" -o "$O/h_$(basename "$f" .c).o"
	done
	for f in kernel/crypto/*.c; do
		x=
		case $f in
		*/aes_ni.c) x="-mssse3 -msse4.1 -maes -mpclmul" ;;
		esac
		timeout 300 nice -n 10 cc -std=gnu11 $opt -DCRYPTO80211_HOST -I. \
			-Wall -Wextra -Werror $x -c "$f" \
			-o "$O/hc_$(basename "$f" .c).o"
	done
	timeout 300 cc $opt -pthread -rdynamic -o "$O/test-hwsim" "$O"/*.o -lm
	export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}
	export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
	if [ $# -gt 0 ]; then
		timeout 1800 nice -n 10 "$O/test-hwsim" "$@"
	else
		timeout 1800 nice -n 10 "$O/test-hwsim" hwsim-e2e hwsim-fuzz
		# again with every received frame in pieces
		timeout 1800 nice -n 10 "$O/test-hwsim" hwsim-e2e hwsim-fuzz \
			hwsim-paged
	fi
}

# The MediaTek drivers (kernel/dev/nic/wireless/mediatek/mt76): the driver
# files with the kernel build's mt76 flags over the compat layer, the
# wireless core and net80211; the test units (host/wifi/mt76_t_*.c) include
# one driver family's headers each.  The host's MediaTek firmware is
# decompressed into the temporary directory (bundled files come from
# res/firmware).  Groups after "mt76 --".
mt76() {
	SAN="-fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
	opts=
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do opts="$opts $1"; shift; done
	[ "$1" = "--" ] && shift
	FWSRC=${MT76_FW_SRC:-/usr/lib/firmware}
	O="$TMP/mt76"
	mkdir -p "$O/fw"
	nfw=0
	for f in "$FWSRC"/mediatek/*.bin* "$FWSRC"/mediatek/mt7925/*.bin* \
		"$FWSRC"/mt7662*.bin*; do
		[ -e "$f" ] || continue
		r=${f#"$FWSRC"/}
		r=${r%.zst}
		mkdir -p "$O/fw/$(dirname "$r")"
		case $f in
		*.zst) zstd -q -d -f "$f" -o "$O/fw/$r" ;;
		*) cp -L "$f" "$O/fw/$r" ;;
		esac
		nfw=$((nfw + 1))
	done
	echo "mt76: $nfw firmware files from $FWSRC"
	opt="-O1 -g $SAN"
	KFLAGS="-std=gnu11 $opt -ffreestanding -nostdinc -fno-builtin -I.
		-D__LIKEOS__ -D__LIKEOS_KERNEL__ -DWL_HOST_WITH_NET -Wall -Wextra
		-Werror -Wno-unused-function -Wno-sign-compare $WLINC
		-include host/wifi/prelude.h $opts"
	M=kernel/dev/nic/wireless/mediatek/mt76
	MFLAGS="-I$M -include $M/mt76-likeos-config.h -Wno-unused-parameter
		-Wno-missing-field-initializers -Wno-type-limits -Wno-pointer-sign
		-Wno-address-of-packed-member -Wno-maybe-uninitialized"
	R=kernel/net/wireless/regdb
	timeout 300 nice -n 10 cc -O2 -Wall -Wextra -Werror -o "$O/gen_regdb" \
		kernel/net/wireless/gen_regdb.c -lm
	"$O/gen_regdb" $R/db.txt "$(cat $R/VERSION)" "$O/regdb_data.c"
	C=kernel/dev/nic/wireless/compat
	for f in $C/wl_core.c kernel/io/pointer.c host/ksyms/nosyms.c $C/wl_alloc.c kernel/mm/page_use.c $C/wl_device.c $C/wl_sched.c \
		$C/wl_timer.c kernel/ke/rcu.c $C/wl_idr.c $C/wl_rhashtable.c \
		$C/wl_bitmap.c $C/wl_crc.c $C/wl_netns.c $C/wl_scatterlist.c \
		$C/wl_page_pool.c kernel/hal/dma.c \
		kernel/ke/firmware.c kernel/ke/workqueue.c kernel/ke/ida.c \
		host/kshim/kshim.c host/wifi/hshim.c kernel/net/netlink/nlattr.c \
		kernel/net/netlink/genetlink.c kernel/net/skb.c \
		kernel/net/wireless/*.c kernel/net/net80211/*.c \
		"$O/regdb_data.c" host/wifi/hnet.c host/wifi/conn_sim.c \
		host/wifi/test_mt76.c; do
		case $f in */gen_regdb.c | */wl_sysfs.c) continue ;; esac
		timeout 300 nice -n 10 cc $KFLAGS -c "$f" \
			-o "$O/k_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
	done
	# the drivers as the kernel builds them (the WIFI_DRV_mt76* lists),
	# then the test units
	for f in $M/mmio.c $M/util.c $M/dma.c $M/mac80211.c $M/eeprom.c \
		$M/tx.c $M/agg-rx.c $M/mcu.c $M/wed.c $M/scan.c $M/channel.c \
		$M/pci.c $M/testmode.c $M/mt76-likeos-nodebugfs.c \
		$M/mt76_connac_mcu.c $M/mt76_connac_mac.c $M/mt76_connac3_mac.c \
		$M/mt792x_core.c $M/mt792x_mac.c $M/mt792x_dma.c \
		$M/mt792x_acpi_sar.c $M/mt76x02_*.c $M/mt76x0/*.c $M/mt76x2/*.c \
		$M/mt7915/*.c $M/mt7921/*.c $M/mt7925/*.c \
		host/wifi/mt76_t_core.c host/wifi/mt76_t_7921.c \
		host/wifi/mt76_t_7925.c host/wifi/mt76_t_7915.c \
		host/wifi/mt76_t_x02.c host/wifi/mt76_t_x02c.c \
		host/wifi/mt76_stubs.c; do
		[ -e "$f" ] || continue
		case $f in
		*/debugfs.c|*/mt76x02_debugfs.c|*/mt792x_debugfs.c|*/coredump.c) continue ;;
		*/mt76x0/pci.c) continue ;; # (in host/wifi/mt76_t_x02c.c)
		esac
		timeout 300 nice -n 10 cc $KFLAGS $MFLAGS \
			-DKBUILD_MODNAME='"mt76"' \
			-c "$f" -o "$O/m_$(echo "$f" | tr / _ ).o"
	done
	for f in host/kshim/hrt.c host/wifi/hlibc.c host/wifi/iwl_host.c; do
		timeout 300 nice -n 10 cc -std=gnu11 $opt -Wall -Wextra -Werror \
			-c "$f" -o "$O/h_$(basename "$f" .c).o"
	done
	for f in kernel/crypto/*.c; do
		x=
		case $f in
		*/aes_ni.c) x="-mssse3 -msse4.1 -maes -mpclmul" ;;
		esac
		timeout 300 nice -n 10 cc -std=gnu11 $opt -DCRYPTO80211_HOST -I. \
			-Wall -Wextra -Werror $x -c "$f" \
			-o "$O/hc_$(basename "$f" .c).o"
	done
	timeout 300 cc $opt -pthread -rdynamic -Wl,--wrap=ieee80211_tx_dequeue \
		-o "$O/test-mt76" "$O"/*.o -lm
	export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}
	export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
	MT76_FW_DIR="$O/fw" timeout 3000 nice -n 10 "$O/test-mt76" "$@"
}

# The Realtek drivers rtw88 and rtw89 (kernel/dev/nic/wireless/realtek, PCIe):
# the driver files with the kernel build's flags over the compat layer, the
# wireless core and net80211; the test units (host/wifi/rtw_t_88.c,
# rtw_t_89.c, the second one includes rtw89/pci.c for the receive ring)
# include one driver's headers each.  The host's rtw88/rtw89 firmware is
# decompressed into the temporary directory (bundled files come from
# res/firmware).  Groups after "rtw --".
rtw() {
	SAN="-fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
	opts=
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do opts="$opts $1"; shift; done
	[ "$1" = "--" ] && shift
	FWSRC=${RTW_FW_SRC:-/usr/lib/firmware}
	O="$TMP/rtw"
	mkdir -p "$O/fw/rtw88" "$O/fw/rtw89"
	nfw=0
	for f in "$FWSRC"/rtw88/*.bin* "$FWSRC"/rtw89/*.bin*; do
		[ -e "$f" ] || continue
		r=${f#"$FWSRC"/}
		r=${r%.zst}
		case $f in
		*.zst) zstd -q -d -f "$f" -o "$O/fw/$r" ;;
		*) cp -L "$f" "$O/fw/$r" ;;
		esac
		nfw=$((nfw + 1))
	done
	echo "rtw: $nfw firmware files from $FWSRC"
	opt="-O1 -g $SAN"
	KFLAGS="-std=gnu11 $opt -ffreestanding -nostdinc -fno-builtin -I.
		-D__LIKEOS__ -D__LIKEOS_KERNEL__ -DWL_HOST_WITH_NET -Wall -Wextra
		-Werror -Wno-unused-function -Wno-sign-compare $WLINC
		-include host/wifi/prelude.h $opts"
	DFLAGS="-Wno-unused-parameter -Wno-missing-field-initializers
		-Wno-type-limits -Wno-pointer-sign -Wno-address-of-packed-member
		-Wno-maybe-uninitialized"
	R8=kernel/dev/nic/wireless/realtek/rtw88
	R9=kernel/dev/nic/wireless/realtek/rtw89
	R=kernel/net/wireless/regdb
	timeout 300 nice -n 10 cc -O2 -Wall -Wextra -Werror -o "$O/gen_regdb" \
		kernel/net/wireless/gen_regdb.c -lm
	"$O/gen_regdb" $R/db.txt "$(cat $R/VERSION)" "$O/regdb_data.c"
	C=kernel/dev/nic/wireless/compat
	for f in $C/wl_core.c kernel/io/pointer.c host/ksyms/nosyms.c $C/wl_alloc.c kernel/mm/page_use.c $C/wl_device.c $C/wl_sched.c \
		$C/wl_timer.c kernel/ke/rcu.c $C/wl_idr.c $C/wl_rhashtable.c \
		$C/wl_bitmap.c $C/wl_crc.c $C/wl_netns.c $C/wl_scatterlist.c \
		kernel/hal/dma.c kernel/ke/firmware.c kernel/ke/workqueue.c \
		kernel/ke/ida.c host/kshim/kshim.c host/wifi/hshim.c \
		kernel/net/netlink/nlattr.c kernel/net/netlink/genetlink.c \
		kernel/net/skb.c kernel/net/wireless/*.c kernel/net/net80211/*.c \
		"$O/regdb_data.c" host/wifi/hnet.c host/wifi/conn_sim.c \
		host/wifi/test_rtw.c \
		host/wifi/rtw_stubs.c; do
		case $f in */gen_regdb.c | */wl_sysfs.c) continue ;; esac
		timeout 300 nice -n 10 cc $KFLAGS -c "$f" \
			-o "$O/k_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
	done
	# the drivers as the kernel builds them (the Realtek lists of the
	# Makefile); rtw88/main.c and mac.c come in through rtw_t_88.c,
	# rtw89/pci.c through rtw_t_89.c
	for f in $R8/mac80211.c $R8/util.c $R8/debug.c $R8/tx.c \
		$R8/rx.c $R8/phy.c $R8/coex.c $R8/efuse.c $R8/fw.c \
		$R8/ps.c $R8/sec.c $R8/bf.c $R8/sar.c $R8/regd.c $R8/pci.c \
		$R8/rtw8822b.c $R8/rtw8822b_table.c $R8/rtw8822be.c \
		$R8/rtw8822c.c $R8/rtw8822c_table.c $R8/rtw8822ce.c \
		$R8/rtw8821c.c $R8/rtw8821c_table.c $R8/rtw8821ce.c \
		$R8/rtw8723x.c $R8/rtw8723d.c $R8/rtw8723d_table.c \
		$R8/rtw8723de.c $R8/rtw8814a.c $R8/rtw8814a_table.c \
		$R8/rtw8814ae.c host/wifi/rtw_t_88.c; do
		# (a byte shifted into bit 31 of an int: GNU C defines it,
		# the sanitizer would not)
		timeout 600 nice -n 10 cc $KFLAGS $DFLAGS -I$R8 \
			-fno-sanitize=shift-base \
			-include $R8/rtw88-likeos-config.h \
			-DKBUILD_MODNAME='"rtw88"' \
			-c "$f" -o "$O/d8_$(basename "$f" .c).o"
	done
	for f in $R9/core.c $R9/mac80211.c $R9/mac.c $R9/mac_be.c $R9/phy.c \
		$R9/phy_be.c $R9/fw.c $R9/cam.c $R9/efuse.c $R9/efuse_be.c \
		$R9/regd.c $R9/sar.c $R9/coex.c $R9/ps.c $R9/chan.c $R9/ser.c \
		$R9/acpi.c $R9/util.c $R9/debug.c $R9/pci_be.c \
		$R9/rtw8851b*.c $R9/rtw8852a*.c $R9/rtw8852b*.c $R9/rtw8852c*.c \
		$R9/rtw8922a*.c $R9/rtw8922d*.c host/wifi/rtw_t_89.c; do
		timeout 600 nice -n 10 cc $KFLAGS $DFLAGS -I$R9 \
			-fno-sanitize=shift-base \
			-include $R9/rtw89-likeos-config.h \
			-DKBUILD_MODNAME='"rtw89"' \
			-c "$f" -o "$O/d9_$(basename "$f" .c).o"
	done
	for f in host/kshim/hrt.c host/wifi/hlibc.c host/wifi/iwl_host.c; do
		timeout 300 nice -n 10 cc -std=gnu11 $opt -Wall -Wextra -Werror \
			-c "$f" -o "$O/h_$(basename "$f" .c).o"
	done
	for f in kernel/crypto/*.c; do
		x=
		case $f in
		*/aes_ni.c) x="-mssse3 -msse4.1 -maes -mpclmul" ;;
		esac
		timeout 300 nice -n 10 cc -std=gnu11 $opt -DCRYPTO80211_HOST -I. \
			-Wall -Wextra -Werror $x -c "$f" \
			-o "$O/hc_$(basename "$f" .c).o"
	done
	# the rtw89 radio's power-up/-down: simulated (host/wifi/rtw_t_89.c)
	timeout 300 cc $opt -pthread -rdynamic \
		-Wl,--wrap=rtw89_core_start,--wrap=rtw89_core_stop \
		-Wl,--wrap=rtw_core_start,--wrap=rtw_core_stop \
		-Wl,--wrap=ieee80211_tx_dequeue \
		-o "$O/test-rtw" "$O"/*.o -lm
	export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}
	export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
	RTW_FW_DIR="$O/fw" timeout 3000 nice -n 10 "$O/test-rtw" "$@"
}

# The Qualcomm Atheros drivers (kernel/dev/nic/wireless/ath: ath, ath5k,
# ath9k, ath10k; PCI/PCIe): the driver files with the kernel build's flags
# over the compat layer, the wireless core and net80211; the test units
# (host/wifi/ath_t_*.c) include one driver's headers each (ath_t_5k.c
# includes ath5k/base.c, ath_t_10k.c ath10k/core.c for their static
# parsers).  The host's ath10k firmware is decompressed into the temporary
# directory.  Groups after "ath --".
ath() {
	SAN="-fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
	opts=
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do opts="$opts $1"; shift; done
	[ "$1" = "--" ] && shift
	FWSRC=${ATH_FW_SRC:-/usr/lib/firmware}
	O="$TMP/ath"
	mkdir -p "$O/fw"
	nfw=0
	for f in "$FWSRC"/ath10k/*/*/*.bin*; do
		[ -e "$f" ] || continue
		r=${f#"$FWSRC"/}
		r=${r%.zst}
		mkdir -p "$O/fw/$(dirname "$r")"
		case $f in
		*.zst) zstd -q -d -f "$f" -o "$O/fw/$r" ;;
		*) cp -L "$f" "$O/fw/$r" ;;
		esac
		nfw=$((nfw + 1))
	done
	echo "ath: $nfw firmware files from $FWSRC"
	opt="-O1 -g $SAN"
	KFLAGS="-std=gnu11 $opt -ffreestanding -nostdinc -fno-builtin -I.
		-D__LIKEOS__ -D__LIKEOS_KERNEL__ -DWL_HOST_WITH_NET -Wall -Wextra
		-Werror -Wno-unused-function -Wno-sign-compare $WLINC
		-include host/wifi/prelude.h $opts"
	A=kernel/dev/nic/wireless/ath
	AFLAGS="-include $A/ath-likeos-config.h -Wno-unused-parameter
		-Wno-missing-field-initializers -Wno-type-limits -Wno-pointer-sign
		-Wno-address-of-packed-member -Wno-shift-negative-value
		-Wno-maybe-uninitialized"
	R=kernel/net/wireless/regdb
	timeout 300 nice -n 10 cc -O2 -Wall -Wextra -Werror -o "$O/gen_regdb" \
		kernel/net/wireless/gen_regdb.c -lm
	"$O/gen_regdb" $R/db.txt "$(cat $R/VERSION)" "$O/regdb_data.c"
	C=kernel/dev/nic/wireless/compat
	for f in $C/wl_core.c kernel/io/pointer.c host/ksyms/nosyms.c $C/wl_alloc.c kernel/mm/page_use.c $C/wl_device.c $C/wl_sched.c \
		$C/wl_timer.c kernel/ke/rcu.c $C/wl_idr.c $C/wl_rhashtable.c \
		$C/wl_bitmap.c $C/wl_crc.c $C/wl_netns.c $C/wl_scatterlist.c \
		kernel/hal/dma.c kernel/ke/firmware.c kernel/ke/workqueue.c \
		kernel/ke/ida.c host/kshim/kshim.c host/wifi/hshim.c \
		kernel/net/netlink/nlattr.c kernel/net/netlink/genetlink.c \
		kernel/net/skb.c kernel/net/wireless/*.c kernel/net/net80211/*.c \
		"$O/regdb_data.c" host/wifi/hnet.c host/wifi/conn_sim.c \
		host/wifi/hmmio.c host/wifi/test_ath.c \
		host/wifi/ath_stubs.c; do
		case $f in */gen_regdb.c | */wl_sysfs.c) continue ;; esac
		timeout 300 nice -n 10 cc $KFLAGS -c "$f" \
			-o "$O/k_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
	done
	# the drivers as the kernel builds them (the Qualcomm Atheros lists of the
	# Makefile); ath5k/base.c comes in through ath_t_5k.c, ath10k/core.c
	# through ath_t_10k.c
	for f in $A/main.c $A/regd.c $A/hw.c $A/key.c \
		$A/dfs_pattern_detector.c $A/dfs_pri_detector.c $A/debug.c; do
		timeout 600 nice -n 10 cc $KFLAGS $AFLAGS -DKBUILD_MODNAME='"ath"' \
			-c "$f" -o "$O/a_$(basename "$f" .c).o"
	done
	for f in $A/ath5k/caps.c $A/ath5k/initvals.c $A/ath5k/eeprom.c \
		$A/ath5k/gpio.c $A/ath5k/desc.c $A/ath5k/dma.c $A/ath5k/qcu.c \
		$A/ath5k/pcu.c $A/ath5k/phy.c $A/ath5k/reset.c $A/ath5k/attach.c \
		$A/ath5k/led.c $A/ath5k/rfkill.c $A/ath5k/ani.c $A/ath5k/sysfs.c \
		$A/ath5k/mac80211-ops.c $A/ath5k/pci.c host/wifi/ath_t_5k.c \
		host/wifi/ath_t_5kc.c; do
		# (register accesses go to the card models: host/wifi/hmmio.h)
		timeout 600 nice -n 10 cc $KFLAGS $AFLAGS -I$A/ath5k \
			-include host/wifi/hmmio.h \
			-DKBUILD_MODNAME='"ath5k"' \
			-c "$f" -o "$O/a5_$(basename "$f" .c).o"
	done
	for f in $A/ath9k/ar9002_hw.c $A/ath9k/ar9003_hw.c $A/ath9k/hw.c \
		$A/ath9k/ar9003_phy.c $A/ath9k/ar9002_phy.c $A/ath9k/ar5008_phy.c \
		$A/ath9k/ar9002_calib.c $A/ath9k/ar9003_calib.c $A/ath9k/calib.c \
		$A/ath9k/eeprom.c $A/ath9k/eeprom_def.c $A/ath9k/eeprom_4k.c \
		$A/ath9k/eeprom_9287.c $A/ath9k/ani.c $A/ath9k/mac.c \
		$A/ath9k/ar9002_mac.c $A/ath9k/ar9003_mac.c \
		$A/ath9k/ar9003_eeprom.c $A/ath9k/ar9003_paprd.c \
		$A/ath9k/btcoex.c $A/ath9k/ar9003_mci.c $A/ath9k/ar9003_aic.c \
		$A/ath9k/ar9003_rtt.c $A/ath9k/common.c $A/ath9k/common-init.c \
		$A/ath9k/common-beacon.c $A/ath9k/beacon.c $A/ath9k/gpio.c \
		$A/ath9k/init.c $A/ath9k/main.c $A/ath9k/xmit.c \
		$A/ath9k/link.c $A/ath9k/antenna.c $A/ath9k/channel.c \
		$A/ath9k/mci.c $A/ath9k/pci.c host/wifi/ath_t_9k.c \
		host/wifi/ath_t_9kc.c; do
		timeout 600 nice -n 10 cc $KFLAGS $AFLAGS -I$A/ath9k \
			-include host/wifi/hmmio.h \
			-DKBUILD_MODNAME='"ath9k"' \
			-c "$f" -o "$O/a9_$(basename "$f" .c).o"
	done
	for f in $A/ath10k/mac.c $A/ath10k/debug.c $A/ath10k/htc.c \
		$A/ath10k/htt.c $A/ath10k/htt_rx.c $A/ath10k/htt_tx.c \
		$A/ath10k/txrx.c $A/ath10k/wmi.c $A/ath10k/wmi-tlv.c \
		$A/ath10k/bmi.c $A/ath10k/hw.c $A/ath10k/p2p.c $A/ath10k/swap.c \
		$A/ath10k/testmode.c $A/ath10k/ce.c $A/ath10k/pci.c \
		host/wifi/ath_t_10k.c; do
		timeout 600 nice -n 10 cc $KFLAGS $AFLAGS -I$A/ath10k \
			-DKBUILD_MODNAME='"ath10k"' \
			-c "$f" -o "$O/a10_$(basename "$f" .c).o"
	done
	for f in host/kshim/hrt.c host/wifi/hlibc.c host/wifi/iwl_host.c; do
		timeout 300 nice -n 10 cc -std=gnu11 $opt -Wall -Wextra -Werror \
			-c "$f" -o "$O/h_$(basename "$f" .c).o"
	done
	for f in kernel/crypto/*.c; do
		x=
		case $f in
		*/aes_ni.c) x="-mssse3 -msse4.1 -maes -mpclmul" ;;
		esac
		timeout 300 nice -n 10 cc -std=gnu11 $opt -DCRYPTO80211_HOST -I. \
			-Wall -Wextra -Werror $x -c "$f" \
			-o "$O/hc_$(basename "$f" .c).o"
	done
	timeout 300 cc $opt -pthread -rdynamic -Wl,--wrap=ieee80211_tx_dequeue \
		-o "$O/test-ath" "$O"/*.o -lm
	export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}
	export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
	ATH_FW_DIR="$O/fw" timeout 3000 nice -n 10 "$O/test-ath" "$@"
}

# The Qualcomm Wi-Fi 6/6E/7 drivers: ath11k and ath12k (PCIe) with
# the MHI host stack, the in-kernel QRTR router + name service and the QMI
# helpers.  The driver files with the kernel build's flags (their lists
# of the Makefile) over the compat layer, the wireless core and net80211;
# the test units include one driver file each where its tables/parsers
# are static (a11_t_core.c: ath11k/core.c, a11_t_qmi.c: ath11k/qmi.c,
# a11_t_wmi.c: ath11k/wmi.c, a12_t_core.c: ath12k/core.c, a12_t_hw.c:
# ath12k/wifi7/hw.c, a12_t_qmi.c: ath12k/qmi.c, a12_t_wmi.c: ath12k/wmi.c).
# The host's ath11k/ath12k firmware is decompressed into the temporary
# directory (ATH_FW_SRC, default /usr/lib/firmware); res/firmware bundles
# the rest.  Groups after "ath1x --" (test_ath1x.c).
ath1x() {
	SAN="-fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
	opts=
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do opts="$opts $1"; shift; done
	[ "$1" = "--" ] && shift
	FWSRC=${ATH_FW_SRC:-/usr/lib/firmware}
	O="$TMP/ath1x"
	mkdir -p "$O/fw"
	nfw=0
	for f in "$FWSRC"/ath11k/*/*/* "$FWSRC"/ath12k/*/*/*; do
		[ -f "$f" ] || continue
		r=${f#"$FWSRC"/}
		r=${r%.zst}
		mkdir -p "$O/fw/$(dirname "$r")"
		case $f in
		*.zst) zstd -q -d -f "$f" -o "$O/fw/$r" ;;
		*) cp -L "$f" "$O/fw/$r" ;;
		esac
		nfw=$((nfw + 1))
	done
	echo "ath1x: $nfw firmware files from $FWSRC"
	opt="-O1 -g $SAN"
	# (the drivers keep their receive rings full of mapped packet
	# buffers, which all bounce here: more bounce records, and the
	# physical memory for them)
	KFLAGS="-std=gnu11 $opt -ffreestanding -nostdinc -fno-builtin -I.
		-D__LIKEOS__ -D__LIKEOS_KERNEL__ -DWL_HOST_WITH_NET -Wall -Wextra
		-Werror -Wno-unused-function -Wno-sign-compare $WLINC
		-include host/wifi/prelude.h -DKDMA_BOUNCE_RECORDS=24576
		-DWL_HOST_PHYS_PAGES=49152u $opts"
	A=kernel/dev/nic/wireless/ath
	AFLAGS="-include $A/ath1x-likeos-config.h -Wno-unused-parameter
		-Wno-missing-field-initializers -Wno-type-limits -Wno-pointer-sign
		-Wno-address-of-packed-member -Wno-maybe-uninitialized"
	R=kernel/net/wireless/regdb
	timeout 300 nice -n 10 cc -O2 -Wall -Wextra -Werror -o "$O/gen_regdb" \
		kernel/net/wireless/gen_regdb.c -lm
	"$O/gen_regdb" $R/db.txt "$(cat $R/VERSION)" "$O/regdb_data.c"
	C=kernel/dev/nic/wireless/compat
	for f in $C/wl_core.c kernel/io/pointer.c host/ksyms/nosyms.c $C/wl_alloc.c kernel/mm/page_use.c $C/wl_device.c $C/wl_sched.c \
		$C/wl_timer.c kernel/ke/rcu.c $C/wl_idr.c $C/wl_rhashtable.c \
		$C/wl_bitmap.c $C/wl_crc.c $C/wl_netns.c $C/wl_scatterlist.c \
		$C/wl_sock.c \
		kernel/hal/dma.c kernel/ke/firmware.c kernel/ke/workqueue.c \
		kernel/ke/ida.c host/kshim/kshim.c host/wifi/hshim.c \
		kernel/net/netlink/nlattr.c kernel/net/netlink/genetlink.c \
		kernel/net/skb.c kernel/net/wireless/*.c kernel/net/net80211/*.c \
		"$O/regdb_data.c" host/wifi/hnet.c host/wifi/test_ath1x.c \
		host/wifi/a1x_stubs.c host/wifi/a1x_irq.c host/wifi/conn_sim.c; do
		case $f in */gen_regdb.c | */wl_sysfs.c) continue ;; esac
		timeout 300 nice -n 10 cc $KFLAGS -c "$f" \
			-o "$O/k_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
	done
	# the bus stack and the drivers as the kernel builds them (their
	# lists of the Makefile) minus the files the test units include
	for m in mhi:$A/mhi/host/init.c mhi:$A/mhi/host/main.c \
		mhi:$A/mhi/host/pm.c mhi:$A/mhi/host/boot.c \
		qrtr:$A/qrtr/af_qrtr.c qrtr:$A/qrtr/ns.c qrtr_mhi:$A/qrtr/mhi.c \
		qmi_helpers:$A/qmi/qmi_encdec.c qmi_helpers:$A/qmi/qmi_interface.c \
		a1xtest:host/wifi/a1x_t_bus.c a1xtest:host/wifi/a1x_t_mhi.c; do
		f=${m#*:}
		timeout 600 nice -n 10 cc $KFLAGS $AFLAGS -I$A \
			-DKBUILD_MODNAME="\"${m%%:*}\"" \
			-c "$f" -o "$O/b_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
	done
	for f in hal.c hal_tx.c hal_rx.c mac.c reg.c htc.c dp.c dp_tx.c \
		dp_rx.c debug.c ce.c peer.c dbring.c hw.c pcic.c fw.c p2p.c \
		testmode.c mhi.c pci.c; do
		timeout 600 nice -n 10 cc $KFLAGS $AFLAGS -I$A/ath11k \
			-DKBUILD_MODNAME='"ath11k"' \
			-c "$A/ath11k/$f" -o "$O/a11_$(basename "$f" .c).o"
	done
	for f in host/wifi/a11_t_core.c host/wifi/a11_t_qmi.c \
		host/wifi/a11_t_wmi.c; do
		timeout 600 nice -n 10 cc $KFLAGS $AFLAGS -I$A/ath11k \
			-DKBUILD_MODNAME='"ath11k"' \
			-c "$f" -o "$O/t_$(basename "$f" .c).o"
	done
	for f in hal.c mac.c reg.c htc.c dp.c dp_tx.c dp_rx.c dp_htt.c \
		dp_peer.c debug.c ce.c peer.c dbring.c mhi.c pci.c dp_mon.c fw.c \
		p2p.c acpi.c testmode.c; do
		timeout 600 nice -n 10 cc $KFLAGS $AFLAGS -I$A/ath12k \
			-DKBUILD_MODNAME='"ath12k"' \
			-c "$A/ath12k/$f" -o "$O/a12_$(basename "$f" .c).o"
	done
	for f in core.c pci.c wmi.c mhi.c ce.c hal_tx.c hal_rx.c dp_rx.c \
		dp_tx.c dp.c dp_mon.c hal.c hal_qcn9274.c hal_wcn7850.c \
		hal_qcc2072.c; do
		timeout 600 nice -n 10 cc $KFLAGS $AFLAGS -I$A/ath12k/wifi7 \
			-DKBUILD_MODNAME='"ath12k_wifi7"' \
			-c "$A/ath12k/wifi7/$f" -o "$O/a12w_$(basename "$f" .c).o"
	done
	for f in host/wifi/a12_t_core.c host/wifi/a12_t_qmi.c \
		host/wifi/a12_t_wmi.c; do
		timeout 600 nice -n 10 cc $KFLAGS $AFLAGS -I$A/ath12k \
			-DKBUILD_MODNAME='"ath12k"' \
			-c "$f" -o "$O/t_$(basename "$f" .c).o"
	done
	timeout 600 nice -n 10 cc $KFLAGS $AFLAGS -I$A/ath12k/wifi7 \
		-DKBUILD_MODNAME='"ath12k_wifi7"' \
		-c host/wifi/a12_t_hw.c -o "$O/t_a12_t_hw.o"
	for f in host/kshim/hrt.c host/wifi/hlibc.c host/wifi/iwl_host.c; do
		timeout 300 nice -n 10 cc -std=gnu11 $opt -Wall -Wextra -Werror \
			-c "$f" -o "$O/h_$(basename "$f" .c).o"
	done
	for f in kernel/crypto/*.c; do
		x=
		case $f in
		*/aes_ni.c) x="-mssse3 -msse4.1 -maes -mpclmul" ;;
		esac
		timeout 300 nice -n 10 cc -std=gnu11 $opt -DCRYPTO80211_HOST -I. \
			-Wall -Wextra -Werror $x -c "$f" \
			-o "$O/hc_$(basename "$f" .c).o"
	done
	timeout 300 cc $opt -pthread -rdynamic -o "$O/test-ath1x" "$O"/*.o -lm \
		-Wl,--wrap=ath11k_htc_send,--wrap=ath12k_htc_send,--wrap=ieee80211_tx_dequeue
	export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}
	export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
	ATH_FW_DIR="$O/fw" timeout 3000 nice -n 10 "$O/test-ath1x" "$@"
}

# throughput of the receive and transmit paths, optimised build
n80211_bench() {
	n80211_build "-O2"
	timeout 600 nice -n 10 "$TMP/test-n80211" n80211-perf
}

# The older PCI/PCIe drivers: Realtek rtlwifi, Ralink rt2x00, Broadcom
# b43 with its ssb/bcma buses.  The driver files with the kernel build's
# flags over the compat layer, the wireless core and net80211; the test
# units include one driver file each where its parsers are static
# (lg_t_rtl.c: rtlwifi/pci.c, lg_t_rt2x.c: rt2800pci.c, lg_t_rt61.c:
# rt61pci.c, lg_t_b43.c: b43/main.c, lg_t_ssb.c: ssb/pci.c, lg_t_bcma.c:
# bcma/sprom.c).  The host's rtlwifi/rt2x00 firmware is decompressed into
# the temporary directory.  Groups after "legacy --".
legacy() {
	SAN="-fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
	opts=
	while [ $# -gt 0 ] && [ "$1" != "--" ]; do opts="$opts $1"; shift; done
	[ "$1" = "--" ] && shift
	FWSRC=${LG_FW_SRC:-/usr/lib/firmware}
	O="$TMP/legacy"
	mkdir -p "$O/fw/rtlwifi"
	nfw=0
	for f in "$FWSRC"/rtlwifi/*.bin* "$FWSRC"/rt2860.bin* "$FWSRC"/rt3290.bin* \
		"$FWSRC"/rt2561.bin* "$FWSRC"/rt2561s.bin* "$FWSRC"/rt2661.bin*; do
		[ -e "$f" ] || continue
		r=${f#"$FWSRC"/}
		r=${r%.zst}
		case $f in
		*.zst) zstd -q -d -f "$f" -o "$O/fw/$r" ;;
		*) cp -L "$f" "$O/fw/$r" ;;
		esac
		nfw=$((nfw + 1))
	done
	echo "legacy: $nfw firmware files from $FWSRC"
	opt="-O1 -g $SAN"
	KFLAGS="-std=gnu11 $opt -ffreestanding -nostdinc -fno-builtin -I.
		-D__LIKEOS__ -D__LIKEOS_KERNEL__ -DWL_HOST_WITH_NET -Wall -Wextra
		-Werror -Wno-unused-function -Wno-sign-compare $WLINC
		-include host/wifi/prelude.h $opts"
	DFLAGS="-Wno-unused-parameter -Wno-missing-field-initializers
		-Wno-type-limits -Wno-pointer-sign -Wno-address-of-packed-member
		-Wno-maybe-uninitialized"
	W=kernel/dev/nic/wireless
	RL=$W/realtek/rtlwifi
	RT=$W/ralink/rt2x00
	BC=$W/broadcom
	R=kernel/net/wireless/regdb
	timeout 300 nice -n 10 cc -O2 -Wall -Wextra -Werror -o "$O/gen_regdb" \
		kernel/net/wireless/gen_regdb.c -lm
	"$O/gen_regdb" $R/db.txt "$(cat $R/VERSION)" "$O/regdb_data.c"
	C=$W/compat
	for f in $C/wl_core.c kernel/io/pointer.c host/ksyms/nosyms.c $C/wl_alloc.c kernel/mm/page_use.c $C/wl_device.c $C/wl_sched.c \
		$C/wl_timer.c kernel/ke/rcu.c $C/wl_idr.c $C/wl_rhashtable.c \
		$C/wl_bitmap.c $C/wl_crc.c $C/wl_netns.c $C/wl_scatterlist.c \
		kernel/hal/dma.c kernel/ke/firmware.c kernel/ke/workqueue.c \
		kernel/ke/ida.c host/kshim/kshim.c host/wifi/hshim.c \
		kernel/net/netlink/nlattr.c kernel/net/netlink/genetlink.c \
		kernel/net/skb.c kernel/net/wireless/*.c kernel/net/net80211/*.c \
		"$O/regdb_data.c" host/wifi/hnet.c host/wifi/conn_sim.c \
		host/wifi/test_legacy.c \
		host/wifi/lg_stubs.c; do
		case $f in */gen_regdb.c | */wl_sysfs.c) continue ;; esac
		timeout 300 nice -n 10 cc $KFLAGS -c "$f" \
			-o "$O/k_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
	done
	# the drivers as the kernel builds them (their lists of the
	# Makefile), minus the files the test units include
	for f in $RL/*.c $RL/*/*.c host/wifi/lg_t_rtl.c; do
		case $f in */rtlwifi/pci.c) continue ;; esac
		timeout 600 nice -n 10 cc $KFLAGS $DFLAGS -I$RL \
			-include $RL/rtlwifi-likeos-config.h -DKBUILD_MODNAME='"rtlwifi"' \
			-c "$f" -o "$O/dl_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
	done
	for f in $RT/rt2x00dev.c $RT/rt2x00mac.c $RT/rt2x00config.c \
		$RT/rt2x00queue.c $RT/rt2x00link.c $RT/rt2x00crypto.c \
		$RT/rt2x00firmware.c $RT/rt2x00mmio.c $RT/rt2x00pci.c \
		$RT/rt2800lib.c $RT/rt2800mmio.c $RT/rt2500pci.c $RT/rt2400pci.c \
		$C/eeprom_93cx6.c host/wifi/lg_t_rt2x.c host/wifi/lg_t_rt61.c; do
		timeout 600 nice -n 10 cc $KFLAGS $DFLAGS -I$RT \
			-include $RT/rt2x00-likeos-config.h -DKBUILD_MODNAME='"rt2x00"' \
			-c "$f" -o "$O/dr_$(basename "$f" .c).o"
	done
	for f in $BC/ssb/*.c $BC/bcma/*.c $BC/b43/*.c host/wifi/lg_t_b43.c \
		host/wifi/lg_t_ssb.c host/wifi/lg_t_bcma.c; do
		case $f in */ssb/pci.c|*/bcma/sprom.c|*/b43/main.c) continue ;; esac
		i=
		case $f in
		*/ssb/*|*/lg_t_ssb.c) i=-I$BC/ssb ;;
		*/bcma/*|*/lg_t_bcma.c) i=-I$BC/bcma ;;
		*) i=-I$BC/b43 ;;
		esac
		timeout 600 nice -n 10 cc $KFLAGS $DFLAGS $i \
			-include $BC/b43/b43-likeos-config.h -DKBUILD_MODNAME='"b43"' \
			-c "$f" -o "$O/db_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
	done
	for f in host/kshim/hrt.c host/wifi/hlibc.c host/wifi/iwl_host.c; do
		timeout 300 nice -n 10 cc -std=gnu11 $opt -Wall -Wextra -Werror \
			-c "$f" -o "$O/h_$(basename "$f" .c).o"
	done
	for f in kernel/crypto/*.c; do
		x=
		case $f in
		*/aes_ni.c) x="-mssse3 -msse4.1 -maes -mpclmul" ;;
		esac
		timeout 300 nice -n 10 cc -std=gnu11 $opt -DCRYPTO80211_HOST -I. \
			-Wall -Wextra -Werror $x -c "$f" \
			-o "$O/hc_$(basename "$f" .c).o"
	done
	timeout 300 cc $opt -pthread -rdynamic -Wl,--wrap=ieee80211_tx_dequeue \
		-o "$O/test-legacy" "$O"/*.o -lm
	export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}
	export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
	LG_FW_DIR="$O/fw" timeout 3000 nice -n 10 "$O/test-legacy" "$@"
}

# The real programs: wpa_supplicant 2.12 and hostapd 2.12 with libnl 3.12,
# built from the ports' tarballs with the ports' configurations
# (ports/hostap-2.12, ports/libnl-3.12.0) as shared objects whose socket
# calls are wrapped (host/wifi/wpa_shim.c), against the kernel stack of the
# hwsim group with the real af_netlink.c and rtnetlink.c over
# host/wifi/hsock.c.  The kernel objects are linked into one object whose
# symbols get a k_ prefix (libnl has nla_put, nlmsg_* ... of its own);
# kernel functions nothing provides become stubs that stop the run when
# called.  See host/wifi/test_wpa.c for what is checked.
WPA_WRAP="socket bind connect getsockname getpeername setsockopt getsockopt
	sendmsg recvmsg sendto recvfrom send recv close fcntl ioctl read write
	if_nametoindex if_indextoname realpath readlink open"
wpa() {
	SAN="-fsanitize=address,undefined -fno-sanitize=alignment -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
	[ "$1" = "--" ] && shift
	opt="-O1 -g $SAN"
	KFLAGS="-std=gnu11 $opt -ffreestanding -nostdinc -fno-builtin -I.
		-D__LIKEOS__ -D__LIKEOS_KERNEL__ -DWL_HOST_WITH_NET -DHN_REAL_NETLINK
		-Wall -Wextra -Werror -Wno-unused-function -Wno-sign-compare
		$WLINC -include host/wifi/prelude.h -include host/wifi/hsock.h"
	# the programs and libnl: the sanitizers too, but not for shifts (iw's
	# own "1 << 31" when it prints radar widths is not under test)
	HFLAGS="-std=gnu11 -O1 -g -fPIC $SAN -fno-sanitize=shift -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0"
	WR=""
	for w in $WPA_WRAP; do WR="$WR -Wl,--wrap=$w"; done
	R=kernel/net/wireless/regdb
	# WPA_BUILD_DIR: build there and keep it (the programs and libnl are
	# then built once; delete the directory to rebuild them)
	O="${WPA_BUILD_DIR:-$TMP/wpa}"
	# WPA_REUSE_OBJS=1 (with WPA_BUILD_DIR): keep the kernel objects and
	# rebuild those whose source changed (header changes are not seen)
	[ "${WPA_REUSE_OBJS:-0}" = 1 ] || rm -rf "$O/k" "$O/h"
	mkdir -p "$O/k" "$O/h" "$O/nl" "$O/hostap"
	# --- the kernel side ---
	timeout 300 nice -n 10 cc -O2 -Wall -Wextra -Werror -o "$O/gen_regdb" \
		kernel/net/wireless/gen_regdb.c -lm
	"$O/gen_regdb" $R/db.txt "$(cat $R/VERSION)" "$O/regdb_data.c"
	C=kernel/dev/nic/wireless/compat
	H=kernel/dev/nic/wireless/hwsim
	for f in $C/wl_core.c kernel/io/pointer.c host/ksyms/nosyms.c $C/wl_alloc.c kernel/mm/page_use.c $C/wl_device.c $C/wl_sched.c \
		$C/wl_timer.c kernel/ke/rcu.c $C/wl_idr.c $C/wl_rhashtable.c \
		$C/wl_bitmap.c $C/wl_crc.c $C/wl_netns.c kernel/hal/dma.c \
		kernel/ke/firmware.c kernel/ke/workqueue.c kernel/ke/ida.c \
		host/kshim/kshim.c host/wifi/hshim.c kernel/net/netlink/nlattr.c \
		kernel/net/netlink/genetlink.c kernel/net/netlink/af_netlink.c \
		kernel/net/netlink/rtnetlink.c kernel/net/skb.c \
		kernel/net/wireless/*.c kernel/net/net80211/*.c \
		"$O/regdb_data.c" host/wifi/hnet.c host/wifi/hsock.c \
		host/wifi/test_wpa_k.c; do
		case $f in */gen_regdb.c | */wl_sysfs.c) continue ;; esac
		o="$O/k/k_$(basename "$(dirname "$f")")_$(basename "$f" .c).o"
		[ -f "$o" ] && [ "$o" -nt "$f" ] && continue
		timeout 300 nice -n 10 cc $KFLAGS -c "$f" -o "$o"
	done
	for f in $H/mac80211_hwsim_main.c $H/mac80211_hwsim_nan.c; do
		timeout 300 nice -n 10 cc $KFLAGS -I$H -Wno-unused-parameter \
			-Wno-missing-field-initializers -Wno-type-limits \
			-DKBUILD_MODNAME='"mac80211_hwsim"' -c "$f" \
			-o "$O/k/d_$(basename "$f" .c).o"
	done
	for f in host/kshim/hrt.c host/wifi/hlibc.c; do
		timeout 300 nice -n 10 cc -std=gnu11 $opt -Wall -Wextra -Werror \
			-c "$f" -o "$O/h/h_$(basename "$f" .c).o"
	done
	for f in kernel/crypto/*.c; do
		x=
		case $f in
		*/aes_ni.c) x="-mssse3 -msse4.1 -maes -mpclmul" ;;
		esac
		timeout 300 nice -n 10 cc -std=gnu11 $opt -DCRYPTO80211_HOST -I. \
			-Wall -Wextra -Werror $x -c "$f" \
			-o "$O/h/hc_$(basename "$f" .c).o"
	done
	ld -r -o "$O/kpart.o" "$O"/k/*.o
	ld -r -o "$O/hpart.o" "$O"/h/*.o
	nm --defined-only -g "$O/hpart.o" | awk '{print $3}' | sort -u > "$O/hdef"
	nm -u "$O/kpart.o" | awk '{print $2}' | sort -u |
		grep -Ev '^(__asan|__ubsan|__sanitizer|__stack_chk|__start_|__stop_|_GLOBAL_OFFSET_TABLE_$|mem(cpy|set|move|cmp)$|__tls_get_addr$)' |
		comm -23 - "$O/hdef" > "$O/undef"
	{
		echo '/* generated by host/test-wifi.sh wpa: kernel functions nothing here provides */'
		echo 'void h_abort(void) __attribute__((noreturn));'
		echo 'int h_printf(const char *fmt, ...);'
		while read -r sym; do
			printf 'void %s(void); void %s(void) { h_printf("unprovided kernel function %%s called\\n", "%s"); h_abort(); }\n' "$sym" "$sym" "$sym"
		done < "$O/undef"
	} > "$O/autostub.c"
	[ -s "$O/undef" ] && echo "wpa: stubbed (stop the run if called): $(tr '\n' ' ' < "$O/undef")" >&2
	timeout 300 cc -std=gnu11 -O1 -g -c "$O/autostub.c" -o "$O/autostub.o"
	ld -r -o "$O/kern-full.o" "$O/kpart.o" "$O/hpart.o" "$O/autostub.o"
	nm --defined-only -g "$O/kern-full.o" | awk '{print $3}' | sort -u |
		awk '{print $1, "k_" $1}' > "$O/rename"
	objcopy --redefine-syms="$O/rename" "$O/kern-full.o" "$O/kern.o"
	# --- libnl, as the port lists its sources ---
	L=ports/libnl-3.12.0
	if [ ! -f "$O/hostap/done" ]; then
	rm -rf "$O/nl" "$O/hostap"
	mkdir -p "$O/nl" "$O/hostap"
	(cd $L && sh ./unpack.sh "$O/nl" > /dev/null)
	for f in lib/addr.c lib/attr.c lib/cache.c lib/cache_mngr.c \
		lib/cache_mngt.c lib/data.c lib/error.c lib/handlers.c lib/hash.c \
		lib/hashtable.c lib/mpls.c lib/msg.c lib/nl.c lib/object.c \
		lib/socket.c lib/utils.c lib/version.c lib/genl/ctrl.c \
		lib/genl/family.c lib/genl/genl.c lib/genl/mngt.c; do
		timeout 300 nice -n 10 cc $HFLAGS -D_GNU_SOURCE -I$L \
			-I"$O/nl/src/include" -I"$O/nl/src/include/linux-private" \
			-I"$O/nl/src/third_party/c-list/src" -w -c "$O/nl/src/$f" \
			-o "$O/nl/$(echo "$f" | tr / _).o"
	done
	mkdir -p "$O/nllib"
	ar rcs "$O/nllib/libnl-3.a" "$O"/nl/*.o
	echo 'int likeos_harness_genl_in_libnl3;' > "$O/nllib/g.c"
	cc -fPIC -c "$O/nllib/g.c" -o "$O/nllib/g.o"
	ar rcs "$O/nllib/libnl-genl-3.a" "$O/nllib/g.o"
	# --- wpa_supplicant and hostapd: the tarballs, the patches, the
	# ports' configurations, the releases' Makefiles ---
	P=ports/hostap-2.12
	for pkg in wpa_supplicant hostapd; do
		tar xf $P/$pkg-2.12.tar.gz -C "$O/hostap"
		for p in $P/patches/common/*.patch $P/patches/$pkg/*.patch; do
			[ -f "$p" ] || continue
			(cd "$O/hostap/$pkg-2.12" && patch -p1 --forward --silent) < "$p"
		done
	done
	cp $P/wpa_supplicant.config "$O/hostap/wpa_supplicant-2.12/wpa_supplicant/.config"
	cp $P/hostapd.config "$O/hostap/hostapd-2.12/hostapd/.config"
	for t in wpa_supplicant/wpa_supplicant hostapd/hostapd; do
		d="$O/hostap/$(dirname $t)-2.12/$(dirname $t)"
		CFLAGS="-MMD $HFLAGS -w" LDFLAGS="-shared -Wl,-Bsymbolic $SAN -L$O/nllib $WR" \
			timeout 1200 nice -n 10 make -s -C "$d" -j2 \
			LIBNL_INC="$O/nl/src/include" $(basename $t) > "$O/build-$(basename $t).log" 2>&1 ||
			{ tail -20 "$O/build-$(basename $t).log"; return 1; }
	done
	touch "$O/hostap/done"
	fi
	# iw: the tarball and patches of its port, its own Makefile
	I=ports/iw-6.17
	if [ ! -f "$O/iw/done" ]; then
	rm -rf "$O/iw"
	mkdir -p "$O/iw"
	tar xf $I/iw-6.17.tar.xz -C "$O/iw"
	for p in $I/patches/*.patch; do
		[ -f "$p" ] || continue
		(cd "$O/iw/iw-6.17" && patch -p1 --forward --silent) < "$p"
	done
	# without the sanitizers: iw prints a 9-byte EHT PHY capability
	# from an 8-byte buffer of its own (util.c), which is not under test
	CFLAGS="-std=gnu11 -O1 -g -fPIC -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 -w -I$O/nl/src/include -DCONFIG_LIBNL30" \
		timeout 1200 nice -n 10 make -s -C "$O/iw/iw-6.17" NO_PKG_CONFIG=1 \
		CC=cc LDFLAGS="-shared -Wl,-Bsymbolic -L$O/nllib $WR" \
		LIBS="-lnl-genl-3 -lnl-3" iw > "$O/build-iw.log" 2>&1 ||
		{ tail -20 "$O/build-iw.log"; return 1; }
	touch "$O/iw/done"
	fi
	# --- the host side ---
	N=user/sbin/netmgrd
	for f in host/wifi/wpa_shim.c host/wifi/test_wpa.c $N/wpaparse.c; do
		timeout 300 nice -n 10 cc -std=gnu11 -O1 -g $SAN -Wall -Wextra -Werror \
			-I$N -Iuser/lib/libnetmgr/include -Ihost/wifi \
			-c "$f" -o "$O/m_$(basename "$f" .c).o"
	done
	timeout 300 cc $SAN -pthread -rdynamic $WR -o "$O/test-wpa" \
		"$O"/m_*.o "$O/kern.o" -lcrypto -ldl -lm
	export ASAN_OPTIONS=${ASAN_OPTIONS:-detect_leaks=0:abort_on_error=1}
	export UBSAN_OPTIONS=${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}
	# the control sockets' names must fit sun_path (108 bytes): the short
	# temporary directory, not WPA_BUILD_DIR
	RUN="$TMP/run"
	mkdir -p "$RUN"
	timeout 900 nice -n 10 "$O/test-wpa" "$RUN" \
		"$O/hostap/hostapd-2.12/hostapd/hostapd" \
		"$O/hostap/wpa_supplicant-2.12/wpa_supplicant/wpa_supplicant" \
		"$O/iw/iw-6.17/iw"
}

case "$what" in
headers) headers ;;
unit) unit "$@" ;;
crypto) crypto "$@" ;;
crypto-bench) crypto_bench "$@" ;;
cfg) cfg "$@" ;;
iwl) iwl "$@" ;;
iwl-mvm) iwl_om_group mvm "$@" ;;
iwl-dvm) iwl_om_group dvm "$@" ;;
iwl-mld) iwl_om_group mld "$@" ;;
brcmf) brcmf "$@" ;;
n80211) n80211 "$@" ;;
n80211-bench) n80211_bench ;;
hwsim) hwsim "$@" ;;
mt76) mt76 "$@" ;;
rtw) rtw "$@" ;;
ath) ath "$@" ;;
ath1x) ath1x "$@" ;;
legacy) legacy "$@" ;;
wpa) wpa "$@" ;;
all) headers; unit "$@"; crypto; cfg; iwl; n80211; brcmf; hwsim; mt76; rtw; ath; ath1x; legacy; wpa ;;
*) echo "usage: $0 [all|headers|unit|crypto|crypto-bench|cfg|iwl|iwl-mvm|iwl-dvm|iwl-mld|n80211|n80211-bench|brcmf|hwsim|mt76|rtw|ath|ath1x|legacy|wpa] [cc options]" >&2; exit 2 ;;
esac
