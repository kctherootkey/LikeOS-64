#!/bin/sh
# The packages of the image, tested on a copy of the staged image.
#
# Builds the packages that are on the image from the start with a throw-away
# key, takes their files out of a copy of the staging tree, installs the
# packages into it as the image build does (host/stage-packages.sh) and checks
# (host/test-packages.py):
#
#   - every program, library and data file the image had is still found by its
#     path, or by the program loader, with the same contents;
#   - nothing is new that no package owns;
#   - every library every program needs is found, and nothing that stays on
#     the image needs a library of a package;
#   - the settings schemas compile, and the desktop entries' index is the same;
#   - removing and installing each package again leaves nothing behind and
#     brings everything back; shared libraries stay while they are needed;
#   - staging twice gives the same database, and can be repeated on one tree.
#
#   host/test-packages.sh [STAGING-TREE]     from the repository root
#
# STAGING-TREE: build/ext4_staging if not given.  It is only read: the copy is
# made of hard links, and the test ends with a look whether anything in the
# original changed.  tmp/test-packages keeps the built packages for the next
# run; a package is built again when its recipe is newer.
#
# Needs the ports built (build/xorg-sysroot, build/openssh, Chromium if its
# package is to be tested) and a gigabyte of disk space.  About two minutes the
# first time, one after that.
#
# Copyright (C) 2026 The LikeOS Project

set -eu
unset SOURCE_DATE_EPOCH
tree=${1:-build/ext4_staging}
T=$PWD/tmp/test-packages
export LIKEPKG_SIGNING_DIR="$T/key" PYTHONDONTWRITEBYTECODE=1
export LIKEOS_SYMBOLS="$T/symbols"
compile=ports/xorg/.hosttools/bin/glib-compile-schemas
[ -d "$tree/lib" ] || { echo "no staging tree $tree" >&2; exit 1; }

# What the build puts on the image, as packages.mk has it.
list() {
	sed -n "/^$1 =/,/[^\\\\]\$/p" packages/packages.mk |
		sed 's/^[^=]*=//; s/\\$//' | tr '\n\t' '  '
}
apps=$(list PACKAGES_PREINSTALLED)
libs=$(list PACKAGES_PREINSTALLED_LIBS)

mkdir -p "$T/out" "$T/keys"
[ -f "$T/keys/likeos.pub" ] || {
	rm -rf "$T/key" "$T/out"/*
	python3 host/lpkg-build.py keygen "$T/keys/likeos.pub" >/dev/null
}
make -s -C user/bin/likepkg host HOST_OUT="$T/host" >/dev/null

# The engine waits for the disk at every step.  What that is for is tested with
# the engine (host/test-likepkg.sh); here it would be most of the time.
cc -shared -fPIC -o "$T/nosync.so" -xc - <<END
int fsync(int fd) { (void)fd; return 0; }
int fdatasync(int fd) { (void)fd; return 0; }
int syncfs(int fd) { (void)fd; return 0; }
void sync(void) { }
END

names=
chrome=$(echo ports/xorg/chromium/chromium-*/.likeos-build/chrome)
for p in $apps $libs; do
	if [ "$p" = chromium ] && [ ! -x "$chrome" ]; then
		echo "Chromium is not built: tested without it"
		rm -f "$T/out/chromium.lpkg"
		continue
	fi
	case " $apps " in *" $p "*) names="$names $p" ;; esac
	[ -f "$T/out/$p.lpkg" ] && [ -z "$(find "packages/$p" \
		host/lpkg-build.py packages/system-provides.json \
		-newer "$T/out/$p.lpkg")" ] && continue
	python3 host/lpkg-build.py build "packages/$p" --out "$T/out" \
		--work "$T/work" --recipes packages \
		--public-key "$T/keys/likeos.pub" \
		--system-libs build/xorg-sysroot/usr/lib build
done
rm -rf "$T/symbols"
python3 host/lpkg-build.py index "$T/out" --public-key "$T/keys/likeos.pub"
python3 host/lpkg-build.py system "$T/system.json" >/dev/null

cat >"$T/stage" <<END
#!/bin/sh
# stage ROOT
SOURCE_DATE_EPOCH=1766500000 exec host/stage-packages.sh -l "$T/host/likepkg" \\
	-c "$compile" -r "$T/out" -k "$T/keys/likeos.pub" \\
	-s "$T/system.json" "\$1" $names
END
chmod +x "$T/stage"
LD_PRELOAD="$T/nosync.so" exec python3 host/test-packages.py "$tree" "$T" $names
