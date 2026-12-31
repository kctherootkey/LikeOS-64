#!/bin/sh
# Host test for the report of a smashed stack in a program
# (user/lib/libc/src/stack_chk.c with DEBUG=1): the addresses in it are those
# of a file, in the program and in a library, wherever they were loaded.
#
# Copyright (C) 2026 The LikeOS Project
set -eu
export LC_ALL=C
cd "$(dirname "$0")/.."
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT

# The two system calls that have another number here.
sed 's/"0"(313L)/"0"(186L)/; s/"a"(312L)/"a"(231L)/' \
	user/lib/libc/src/stack_chk.c > "$T/chk.c"
[ "$(grep -c '186L\|231L' "$T/chk.c")" = 2 ]
cat > "$T/lib.c" <<'END'
void __stack_chk_fail(void);
void in_library(void);
void in_library(void) { __stack_chk_fail(); __asm__(""); }
END
cat > "$T/main.c" <<'END'
void __stack_chk_fail(void);
void in_library(void);
__attribute__((noinline)) void in_program(void);
void in_program(void) { __stack_chk_fail(); __asm__(""); }
int main(int argc, char **argv)
{
	(void)argv;
	if (argc > 1)
		in_library();
	in_program();
}
END
CF="-O2 -g -Wall -Wextra -Werror -fno-stack-protector -fno-omit-frame-pointer"
rc=0
for pie in "-pie -fPIE" "-no-pie -fno-pie"; do
	# shellcheck disable=SC2086
	gcc $CF -fPIC -shared -Wl,-soname,libtest.so.1 -o "$T/libtest.so.1" \
		"$T/lib.c"
	# shellcheck disable=SC2086
	gcc $CF $pie -rdynamic -D_GNU_SOURCE -DSTACK_SMASH_DEBUG -o "$T/a-program" \
		"$T/main.c" "$T/chk.c" "$T/libtest.so.1" -Wl,-rpath,"$T"
	for arg in "" x; do
		# shellcheck disable=SC2086
		"$T/a-program" $arg 2> "$T/out" && status=0 || status=$?
		file=a-program where=in_program
		[ -z "$arg" ] || file=libtest.so.1 where=in_library
		# (the first one is RIP, then come the callers)
		at=$(sed -n "s/^ *= $file+0x\([0-9a-f]*\)\$/\1/p" "$T/out" |
			head -n 1)
		main=$(sed -n "s/^ *= a-program+0x\([0-9a-f]*\)\$/\1/p" \
			"$T/out" | tail -n 1)
		got=$(addr2line -f -e "$T/$file" "0x$at" | head -n 1)
		if [ "$status" != 127 ] || [ "$got" != "$where" ] ||
			[ -z "$main" ]; then
			echo "FAIL: $pie $arg: status $status, $got"
			cat "$T/out"
			rc=1
		fi
	done
done
[ $rc = 0 ] && echo "test-stack-chk: ok"
exit $rc
