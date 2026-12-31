#!/bin/sh
# Host test for the dynamic loader (user/lib/rtld): the loader is built for
# the build host (its call numbers mapped to the host's), small test
# libraries and programs with no C library are built with the host compiler,
# and the programs run under that loader.  Covers DT_RPATH, DT_RUNPATH,
# $ORIGIN, LD_LIBRARY_PATH, RTLD_LOCAL scopes, more than 64 TLS modules with
# id reuse, DT_RELR, TLS descriptors, STT_GNU_IFUNC, address-space
# reservations, placement (alignment, refusal without room, random places,
# nothing left after dlclose),
# symbol versions (DT_VERSYM, DT_VERDEF, DT_VERNEED, dlvsym),
# object lifetime (constructor and destructor order, unloading, identity by file, static TLS in running threads, dl_iterate_phdr callbacks
# that close and open, DT_SYMBOLIC, large alignment), LD_PRELOAD and dlopen
# failure paths (nothing left behind: objects, mappings, TLS module ids,
# static TLS space).  Run from the repository root.
#
# Copyright (C) 2026 The LikeOS Project

set -e
ulimit -v 4000000
export LC_ALL=C
TMP=${TMPDIR:-/tmp}/likeos-rtld-test.$$
[ -n "$RTLD_TEST_KEEP" ] || trap 'rm -rf "$TMP"' EXIT
mkdir -p "$TMP/rtld"
S=host/rtld
R=user/lib/rtld
T=$TMP
run() { timeout 120 nice -n 19 "$@"; }
# has FILE TOOL-ARGS PATTERN: the build produced what the test relies on
has() {
	if ! readelf $2 "$1" | grep -q "$3"; then
		echo "build check failed: $1 lacks $3"
		exit 1
	fi
}

# ---- the loader, for the host ----
cp $R/rtld.c $R/rtld_stack_chk.c $R/rtld.lds $T/rtld/
sed -e 's/^#define __NR_mprotect .*/#define __NR_mprotect 10/' \
    -e 's/^#define __NR_gettid .*/#define __NR_gettid 186/' \
    -e 's/^#define __NR_futex .*/#define __NR_futex 202/' \
    -e 's/^#define __NR_arch_prctl .*/#define __NR_arch_prctl 158/' \
    -e 's/^#define __NR_getcwd .*/#define __NR_getcwd 79/' \
    -e 's/^#define __NR_readlink .*/#define __NR_readlink 89/' \
    -e 's/^#define __NR_fstat .*/#define __NR_fstat 5/' \
    -e 's/^#define __NR_rt_sigprocmask .*/#define __NR_rt_sigprocmask 14/' \
    $R/rtld_syscall.h > $T/rtld/rtld_syscall.h
sed -e 's/movq    \$318, %rax/movq    $158, %rax/' $R/rtld_entry.S \
    > $T/rtld/rtld_entry.S
grep -q 'movq    \$158, %rax' $T/rtld/rtld_entry.S || {
	echo "rtld_entry.S: arch_prctl call not found"
	exit 1
}
RCF="-Wall -Wextra -Werror -O2 -fPIC -fno-builtin -fstack-protector-strong \
 -nostdlib -nostdinc -ffreestanding -mno-red-zone -mcmodel=small \
 -fvisibility=hidden -DRTLD_PACKAGE_LIB_DIR=\"$T/pkg/\""
(cd $T/rtld &&
 run cc $RCF -c -o rtld.o rtld.c &&
 run cc $RCF -c -o rtld_stack_chk.o rtld_stack_chk.c &&
 run cc -c -o rtld_entry.o rtld_entry.S &&
 run ld -shared -nostdlib -T rtld.lds -Bsymbolic --no-undefined -z now \
	--hash-style=gnu -o ../ld-likeos.so rtld.o rtld_entry.o rtld_stack_chk.o)

# ---- helpers ----
CF="-O1 -Wall -Werror -fno-stack-protector -ffreestanding -fno-builtin \
 -fno-asynchronous-unwind-tables -I$S"
LDL="-L$T -l:ld-likeos.so"
INTERP="-Wl,--dynamic-linker=$T/ld-likeos.so"
# lib OUT SRC [flags...]
lib() {
	out=$1 src=$2
	shift 2
	mkdir -p "$(dirname "$out")"
	run cc $CF -fPIC -shared -nostdlib -Wl,--no-as-needed \
		-Wl,-soname,"$(basename "$out")" \
		-o "$out" $src "$@"
}
# prog OUT SRC [flags...]
prog() {
	out=$1 src=$2
	shift 2
	mkdir -p "$(dirname "$out")"
	run cc $CF -fPIE -pie -nostdlib -Wl,--no-as-needed $INTERP \
		-o "$out" $S/start.S $src \
		"$@" $LDL
}

# ---- search paths ----
lib $T/rp/librp2.so $S/paths_lib.c -DFN=rp2_val -DVAL=2
lib $T/rp/librp1.so $S/paths_lib.c -DFN=rp1_val -DVAL=1 -L$T/rp -lrp2
lib $T/pa/libprec.so $S/paths_lib.c -DFN=prec_which -DVAL=1
lib $T/pb/libprec.so $S/paths_lib.c -DFN=prec_which -DVAL=2
mkdir -p $T/tok
run cc $CF -fPIC -shared -nostdlib -Wl,-soname,'$ORIGIN/../tok/libtok.so' \
	-o $T/tok/libtok.so $S/paths_lib.c -DFN=tok_val -DVAL=7
lib $T/lib/x/libx.so $S/paths_lib.c -DFN=x_val -DVAL=3
lib $T/dl/sub/libdl2.so $S/paths_lib.c -DFN=dl2_val -DVAL=13
lib $T/dl/libdl1.so $S/paths_lib.c -DFN=dl1_val -DVAL=12 \
	-L$T/dl/sub -ldl2 -Wl,--enable-new-dtags,-rpath,'${ORIGIN}/sub'
lib $T/ru/libru2.so $S/paths_lib.c -DFN=ru2_val -DVAL=2
lib $T/ru/libru1.so $S/ru_lib.c
lib $T/ru/sub/libru3.so $S/paths_lib.c -DFN=ru3_val -DVAL=3
lib $T/ru/libru1b.so $S/paths_lib.c -DFN=ru1b_val -DVAL=4 \
	-L$T/ru/sub -lru3 -Wl,--enable-new-dtags,-rpath,'${ORIGIN}/sub'
# The directory of installed packages' libraries: a link by soname, as the
# package manager makes it, to the library in the package's own directory.
mkdir -p $T/pkg $T/pkgs/one
lib $T/pkgs/one/libpkg1.so.1.2 $S/paths_lib.c -DFN=pkg1_val -DVAL=21
ln -s ../pkgs/one/libpkg1.so.1.2 $T/pkg/libpkg1.so.1
prog $T/bin/t_rpath $S/t_paths.c -DRPATH_BUILD -L$T/rp -lrp1 \
	$T/tok/libtok.so \
	-Wl,--disable-new-dtags,-rpath,'$ORIGIN/../rp:$ORIGIN/../pa:$ORIGIN/../${LIB}/x'
prog $T/bin/t_runpath $S/t_paths.c -L$T/ru -lru1 -lru1b \
	-Wl,--enable-new-dtags,-rpath,'$ORIGIN/../ru:$ORIGIN/../pa'
has $T/bin/t_rpath -d '(RPATH)'
has $T/bin/t_runpath -d '(RUNPATH)'
has $T/bin/t_rpath -d 'Shared library: \[\$ORIGIN/../tok'

# ---- scopes ----
lib $T/sc/libla.so $S/scope_libs.c -DLA
lib $T/sc/liblb.so $S/scope_libs.c -DPROBE=lb_probe
lib $T/sc/liblc.so $S/scope_libs.c -DPROBE=lc_probe
lib $T/sc/libldep.so $S/scope_libs.c -DLDEP
lib $T/sc/liblp.so $S/scope_libs.c -DLP -L$T/sc -lldep \
	-Wl,--enable-new-dtags,-rpath,'$ORIGIN' -Wl,-z,lazy
lib $T/sc/liblp2.so $S/scope_libs.c -DLP -L$T/sc -lldep \
	-Wl,--enable-new-dtags,-rpath,'$ORIGIN' -Wl,-z,lazy
lib $T/sc/libnx.so $S/scope_libs.c -DNX
lib $T/sc/libres.so $S/scope_libs.c -DRES
for u in 1 2; do
	run c++ $CF -fno-exceptions -fno-rtti -fPIC -shared -nostdlib \
		-Wl,-soname,libu$u.so -DUFN=u${u}_addr -o $T/sc/libu$u.so \
		$S/uniq.cpp
done
has $T/sc/libu1.so -sW UNIQUE
prog $T/bin/t_scope $S/t_scope.c -Wl,--export-dynamic -L$T/sc -lnx \
	-Wl,--enable-new-dtags,-rpath,'$ORIGIN/../sc' -Wl,-z,lazy

# ---- TLS modules ----
i=0
while [ $i -lt 100 ]; do
	d=""
	[ $((i % 2)) -eq 1 ] && d=-mtls-dialect=gnu2
	lib $T/tm/libtm$i.so $S/tlsmod.c -DN=$i $d $LDL
	if [ $((i % 2)) -eq 0 ]; then
		lib $T/tm/libtn$((500 + i)).so $S/tlsmod.c -DN=$((500 + i)) \
			$LDL
	fi
	i=$((i + 1))
done
has $T/tm/libtm1.so -rW TLSDESC
has $T/tm/libtm2.so -rW DTPMOD64
lib $T/tm/libts.so $S/tls_libs.c -DSTATIC $LDL
lib $T/tm/libie.so $S/tls_libs.c -DIE $LDL
has $T/tm/libie.so -dW STATIC_TLS
prog $T/bin/t_tls $S/t_tls.c -L$T/tm -lts \
	-Wl,--enable-new-dtags,-rpath,'$ORIGIN/../tm'

# ---- TLS descriptors ----
lib $T/td/libtd_s.so "$S/tdesc.c $S/tdesc_regs.S" -DPFX=s_ \
	-mtls-dialect=gnu2
lib $T/td/libtd_d.so "$S/tdesc.c $S/tdesc_regs.S" -DPFX=d_ \
	-mtls-dialect=gnu2
has $T/td/libtd_s.so -rW TLSDESC
prog $T/bin/t_tlsdesc $S/t_tlsdesc.c -L$T/td -ltd_s \
	-Wl,--enable-new-dtags,-rpath,'$ORIGIN/../td:$ORIGIN/../tm'

# ---- IFUNC ----
lib $T/if/libifunc.so $S/ifunc_lib.c -Wl,-z,lazy
lib $T/if/libifuse.so $S/ifuse.c -Wl,-z,lazy
has $T/if/libifunc.so -rW IRELATIV
has $T/if/libifunc.so -sW 'IFUNC.*ifn$'
prog $T/bin/t_ifunc $S/t_ifunc.c -L$T/if -lifunc -Wl,-z,lazy \
	-Wl,--enable-new-dtags,-rpath,'$ORIGIN/../if'
prog $T/bin/t_ifunc_now $S/t_ifunc.c -L$T/if -lifunc -Wl,-z,now \
	-Wl,--enable-new-dtags,-rpath,'$ORIGIN/../if'

# ---- RELR ----
lib $T/rl/librelr.so $S/relr_lib.c -DPFX=l_ -Wl,-z,pack-relative-relocs
lib $T/rl/librelr2.so $S/relr_lib.c -DPFX=d_ -Wl,-z,pack-relative-relocs
prog $T/bin/t_relr "$S/t_relr.c $S/relr_lib.c" -DPFX=p_ -L$T/rl -lrelr \
	-Wl,-z,pack-relative-relocs \
	-Wl,--enable-new-dtags,-rpath,'$ORIGIN/../rl'
for f in $T/rl/librelr.so $T/rl/librelr2.so $T/bin/t_relr; do
	has $f -dW '(RELR)'
done

# ---- reservations ----
prog $T/bin/t_reserve $S/t_reserve.c \
	-Wl,--enable-new-dtags,-rpath,'$ORIGIN/../sc'
prog $T/bin/t_place $S/t_place.c \
	-Wl,--enable-new-dtags,-rpath,'$ORIGIN/../sc:$ORIGIN/../lf'

# ---- object lifetime ----
L=$T/lf
LS=$S/life_libs.c
# tag NAME CHAR [link flags...]: a library logging CHAR in its constructor
tag() {
	n=$1 c=$2
	shift 2
	lib $L/$n "$LS" -DTAG="'$c'" -DTAGNAME=$c -L$L -llog "$@" \
		-Wl,--enable-new-dtags,-rpath,'$ORIGIN'
}
lib $L/liblog.so "$LS" -DLOG
tag liblc.so C
tag liblb.so B -llc
tag libla.so A -llb -llc
tag libdc.so F
tag libdb.so E -ldc
tag libda.so D -ldb -ldc
tag libdx.so X -llc
tag libnd.so N
# A cycle: the first is linked once without its partner, then again with it.
tag libcy1.so G
tag libcy2.so H -lcy1
tag libcy1.so G -lcy2
lib $L/librdef.so "$LS" -DRDEF
lib $L/libruse.so "$LS" -DRUSE -Wl,-z,now
lib $L/libsym_plain.so "$LS" -DSYM -Wl,-z,origin
lib $L/libsym_sym.so "$LS" -DSYM -Wl,-z,origin
run python3 -I $S/set_df_symbolic.py $L/libsym_sym.so
has $L/libsym_sym.so -dW 'FLAGS.*SYMBOLIC'
lib $L/liblal.so "$LS" -DALIGNED -Wl,-z,max-page-size=0x200000 \
	-Wl,-z,common-page-size=0x200000
has $L/liblal.so -lW 'LOAD.*0x200000$'
lib $L/libie2.so $S/tls_libs.c -DIE $LDL
lib $L/libgd.so $S/tlsmod.c -DN=900 $LDL
lib $L/libit.so $S/paths_lib.c -DFN=it_val -DVAL=1
lib $L/libit2.so $S/paths_lib.c -DFN=it2_val -DVAL=2
lib $L/libit3.so $S/paths_lib.c -DFN=it3_val -DVAL=3
lib $T/id/a/libsame.so $S/paths_lib.c -DFN=same_val -DVAL=1
lib $T/id/b/libsame.so $S/paths_lib.c -DFN=same_val -DVAL=2
ln -s a/libsame.so $T/id/link.so
prog $T/bin/t_life $S/t_life.c -Wl,--export-dynamic -L$L -llog -lla \
	-Wl,--enable-new-dtags,-rpath,'$ORIGIN/../lf'
has $T/bin/t_life -d 'Shared library: \[libla.so\]'

# ---- LD_PRELOAD ----
lib $T/pl/libplb.so "$LS" -DPRE -DPLV=1
lib $T/pl/libplp.so "$LS" -DPRE -DPLV=2
prog $T/bin/t_preload $S/t_preload.c -L$T/pl -lplb \
	-Wl,--enable-new-dtags,-rpath,'$ORIGIN/../pl'

# ---- symbol versions ----
V=$T/v
lib $V/vo/libver.so $S/ver_lib.c -DOLD -Wl,--version-script=$S/ver_old.map
lib $V/vn/libver.so $S/ver_lib.c -DNEW -Wl,--version-script=$S/ver_new.map
lib $V/vn2/libver.so $S/ver_lib.c -DNEW -Wl,--version-script=$S/ver_new.map
run python3 -I $S/swap_ver_syms.py $V/vn2/libver.so vf
readelf --dyn-syms -W $V/vn/libver.so | grep -A1 ' vf@V1$' | grep -q 'vf@@V2$' ||
	{ echo "build check failed: vn/libver.so order"; exit 1; }
readelf --dyn-syms -W $V/vn2/libver.so | grep -A1 ' vf@@V2$' |
	grep -q 'vf@V1$' ||
	{ echo "build check failed: vn2/libver.so order"; exit 1; }
lib $V/vu/libver.so $S/ver_lib.c -DUNV
lib $V/vb/libver.so $S/ver_lib.c -DBAS -Wl,--version-script=$S/ver_base.map
readelf --dyn-syms -W $V/vb/libver.so | grep -q ' vf@libver.so$' ||
readelf --dyn-syms -W $V/vb/libver.so | grep -q ' vf$' ||
	{ echo "build check failed: vb/libver.so vf in the base version"; exit 1; }
has $V/vb/libver.so -dW VERDEF
lib $V/vm/libvmid.so $S/ver_lib.c -DMID -L$V/vo -lver -Wl,-z,lazy
for f in $V/vn/libver.so $V/vn2/libver.so; do
	has $f -sW 'vf@V1$'
	has $f -sW 'vf@@V2$'
	has $f -dW VERSYM
done
has $V/vm/libvmid.so -VW 'Name: V1'
# vp PROG NAME EXPECT RUN-DIR LINK-LIB [flags...]
vp() {
	p=$1 n=$2 e=$3 rd=$4 ll=$5
	shift 5
	prog $T/bin/$p $S/t_ver.c -DNAME="\"$n\"" -DEXPECT=$e $ll "$@" \
		-Wl,--enable-new-dtags,-rpath,"\$ORIGIN/../v/$rd:\$ORIGIN/../v/vm"
}
MID="-DWANT_MID -L$V/vm -lvmid"
vp t_ver_old t_ver_old 1 vn $V/vo/libver.so $MID -Wl,-z,lazy
vp t_ver_old_now t_ver_old_now 1 vn $V/vo/libver.so $MID -Wl,-z,now
vp t_ver_old2 "t_ver_old (hidden last)" 1 vn2 $V/vo/libver.so $MID \
	-Wl,-z,lazy
vp t_ver_new t_ver_new 2 vn $V/vn/libver.so -Wl,-z,lazy
vp t_ver_new2 "t_ver_new (hidden last)" 2 vn2 $V/vn2/libver.so -Wl,-z,now
vp t_ver_unref t_ver_unref 2 vn $V/vu/libver.so -Wl,-z,lazy
vp t_ver_nover t_ver_nover 3 vu $V/vn/libver.so -DRUN_UNV -Wl,-z,lazy
vp t_ver_base t_ver_base 4 vb $V/vo/libver.so -DRUN_BASE -Wl,-z,now
has $T/bin/t_ver_old -VW 'Name: V1'
has $T/bin/t_ver_new -VW 'Name: V2'

# ---- dlopen failure paths ----
F=$T/fl
FS=$S/fail_libs.c
ORG="-Wl,--enable-new-dtags,-rpath,\$ORIGIN"
lib $F/libgone.so $FS -DGONE
lib $F/libb.so $FS -DB -L$F -lgone $ORG
lib $F/liba.so $FS -DA -L$F -lb $ORG $LDL
lib $F/libok.so $FS -DOK
lib $F/libtd.so $FS -DTD $LDL
lib $F/libiebig.so $FS -DIEBIG
lib $F/libiedep.so $FS -DIEDEP -L$F -lgone $ORG
lib $F/libieok.so $FS -DIEOK
has $F/libiedep.so -dW STATIC_TLS
mv $F/libgone.so $F/libgone.so.keep
# A library cut off inside its writable segment: opened, given an object and
# partly mapped before the read of its data fails.
cp $F/libok.so $F/libtrunc.so
OFF=$(readelf -lW $F/libtrunc.so |
	awk '$1 == "LOAD" && $7 ~ /W/ { off = $2 } END { print off }')
[ -n "$OFF" ] || {
	echo "libtrunc.so: no writable segment"
	exit 1
}
truncate -s $((OFF + 1)) $F/libtrunc.so
echo "not an object" > $F/libtext.so
prog $T/bin/t_fail $S/t_fail.c

# ---- run ----
fail=0
if ! (cd $T && run taskset -c 0,1 $T/bin/t_fail $F); then
	echo "FAILED: t_fail"
	fail=1
fi
for t in t_rpath t_runpath t_scope t_tls t_tlsdesc t_ifunc t_ifunc_now \
	t_relr t_reserve t_place t_life t_ver_old t_ver_old_now t_ver_old2 t_ver_new \
	t_ver_new2 t_ver_unref t_ver_nover t_ver_base; do
	if ! (cd $T && LD_LIBRARY_PATH=$T/pb run taskset -c 0,1 $T/bin/$t); then
		echo "FAILED: $t"
		fail=1
	fi
done
# Every start puts the libraries and the loader somewhere else, and with the
# host's randomisation off at the same place.
places() {
	i=0
	while [ $i -lt 20 ]; do
		run "$@" $T/bin/t_place addr || echo failed
		i=$((i + 1))
	done | sort -u | tee $T/places | cut -d' ' -f1 | sort -u | wc -l
}
if [ "$(cat /proc/sys/kernel/randomize_va_space)" != 0 ]; then
	n=$(places)
	echo "t_place: 20 starts, $n places of a library"
	if [ "$n" -lt 18 ] || grep -q failed $T/places; then
		echo "FAILED: libraries are not at random places"
		fail=1
	fi
fi
n=$(places setarch -R)
if [ "$n" -ne 1 ] || grep -q failed $T/places; then
	echo "FAILED: $n places without randomisation"
	fail=1
fi
# LD_PRELOAD: none, one, and a list (spaces and colons) naming one that does
# not exist, which is reported and skipped.
preload_runs() {
	cd $T || return 1
	run $T/bin/t_preload 1 || return 1
	run env LD_PRELOAD=$T/pl/libplp.so $T/bin/t_preload 2 || return 1
	run env LD_PRELOAD="libnosuch.so:  $T/pl/libplp.so" $T/bin/t_preload 2 \
		> $T/preload.out 2>&1
	r=$?
	cat $T/preload.out
	[ $r -eq 0 ] && grep -q 'cannot preload libnosuch.so' $T/preload.out
}
if ! (preload_runs); then
	echo "FAILED: t_preload"
	fail=1
fi
[ $fail -eq 0 ] && echo "rtld host tests: all passed"
exit $fail
