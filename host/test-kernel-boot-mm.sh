#!/bin/sh
# The kernel's first memory code on what the real boot loader hands over: the
# loader runs on the made-up firmware of host/kaslr, then the kernel's own
# kernel/mm/memory.c, vmalloc.c, slab.c, pti.c and cpu_area.c take over its page tables, its
# boot_info and its memory (host/kernmap).  Hundreds of machines, with this loader and with
# the one from before address randomisation.  Half of the processors have the
# Meltdown fault, and some are told on the command line what to do about it:
# what the programs' page tables then have of the kernel is looked at as well.
#
#   test-kernel-boot-mm.sh [KERNEL]
#
# KERNEL: also start this finished kernel (default build/kernel.elf, if it has
# a relocation table).  SCALE multiplies the number of machines; one takes
# about 3 seconds and up to 700 MB.  With KEEP=DIR the test programs are only
# built, and left there.
#
# Copyright (C) 2026 The LikeOS Project
set -eu
cd "$(dirname "$0")/.."
kernel=${1:-build/kernel.elf}
scale=${SCALE:-1}
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT

fail() {
	echo "FAIL: $*" >&2
	exit 1
}

# ---- the boot loaders (as in test-kaslr-boot.sh)

prepare() {
	sed -e 's|__asm__ volatile ("outb %0, %1".*|(void)port; (void)val;|' \
		-e 's|__asm__ volatile ("inb %1, %0".*|(void)port; ret = 0x20;|' \
		-e 's|^static EFI_STATUS try_load_file_ext4(|static EFI_STATUS __attribute__((unused)) not_used_load(|' \
		-e "s,#include \"\(bootcommon\|kaslr\)\.h\",#include \"$PWD/boot/\\1.h\"," \
		-e "s|#include \"../kernel/|#include \"$PWD/kernel/|" \
		"$1" > "$2"
	[ "$(grep -c 'ret = 0x20\|(void)val;\|not_used_load(' "$2")" = 3 ] ||
		fail "$1 has changed, this test does not know it"
}

loader() {
	o=$1
	src=$2
	shift 2
	gcc -g -O2 -fshort-wchar -fno-builtin -fno-stack-protector -Wall -Wextra \
		-Wno-sign-compare -Wno-unused-variable -Wno-int-to-pointer-cast \
		-Wno-pointer-to-int-cast -Wno-unused-function \
		-Wno-unused-parameter -Wno-address-of-packed-member \
		-fcf-protection=none -fno-pie -I/usr/include/efi \
		-I/usr/include/efi/x86_64 "$@" -DLOADER="\"$src\"" -c -o "$o" \
		host/kernmap/loader.c
}

if git cat-file -e "HEAD:boot/kaslr.c" 2> /dev/null; then
	old=$(git log --format=%H --diff-filter=A -- boot/kaslr.c | tail -1)^
else
	old=HEAD
fi
git show "$old:boot/bootloader.c" > "$out/old-loader.c"
git show "$old:boot/trampoline.S" > "$out/old-trampoline.S"
prepare boot/bootloader.c "$out/new-l.c"
prepare "$out/old-loader.c" "$out/old-l.c"
loader "$out/new-l.o" "$out/new-l.c"
loader "$out/old-l.o" "$out/old-l.c" -DOLD_LOADER
gcc -c -o "$out/new-t.o" boot/trampoline.S
gcc -c -o "$out/old-t.o" "$out/old-trampoline.S"

# ---- the kernel's code, at addresses a process can have (host/kernmap/mmu.h)

mkdir -p "$out/kernel/mm"
sed -E -e 's/^(#define )(PHYS_MAP|VMALLOC|PAGEREF)(_BASE ).*/extern uint64_t test_\2;\n\1\2\3test_\2/' \
	-e 's/0xFFFFFFFF(80000000)ULL/0x7FFF\1ULL/' \
	-e 's/^extern char kernel_([a-z_]*)\[\];/extern char *test_\1;\n#define kernel_\1 test_\1/' \
	kernel/mm/memory.h > "$out/kernel/mm/memory.h"
[ "$(grep -c '^#define kernel_.* test_' "$out/kernel/mm/memory.h")" = 9 ] ||
	fail "memory.h names other parts of the image"
[ "$(grep -c '^#define .*_BASE test_' "$out/kernel/mm/memory.h")" = 3 ] ||
	fail "memory.h has other regions"

mkdir -p "$out/kernel/ke"
sed 's/^#define CPU_ENTRY_BASE 0xFFFFFE\(.*\)$/#define CPU_ENTRY_BASE 0x7E\1/' \
	kernel/ke/cpu_area.h > "$out/kernel/ke/cpu_area.h"
grep -q 'CPU_ENTRY_BASE 0x7E0000000000ULL' "$out/kernel/ke/cpu_area.h" ||
	fail "cpu_area.h has another place"

# The upper half of the top-level table is where the kernel's addresses are.
upper='s/\(([a-z_]+) >> 39\) & 0x1FF/((\1 >> 39 \& 0x1FF) | (\1 >> 43 ? 256 : 0))/'
sed -E -e "$upper" \
	-e 's/&table\[\(va >> shift\) & 0x1FF\]/\&table[(va >> shift \& 0x1FF) | (shift == 39 \&\& va >> 43 ? 256 : 0)]/' \
	-e '/^static uint64_t early_take_pages\(/,/^\{/s/^\{/{\n\tif (n > 1 \&\& test_scattered())\n\t\treturn (uint64_t)-1;/' \
	-e '/^static uint64_t pt_pool_find\(/,/^\{/s/^\{/{\n\tif (test_no_pool())\n\t\treturn 0;/' \
	kernel/mm/memory.c > "$out/memory.c"
sed -i '1i #include <kernel/uapi/types.h>\nbool test_scattered(void), test_no_pool(void);' "$out/memory.c"
[ "$(grep -c test_scattered "$out/memory.c")" = 2 ] &&
	[ "$(grep -c test_no_pool "$out/memory.c")" = 2 ] ||
	fail "memory.c looks for its first pages in another way"
[ "$(grep -c ' >> 43 ? 256 : 0' "$out/memory.c")" = 7 ] ||
	fail "memory.c walks page tables in a way this test does not know"
cat >> "$out/memory.c" <<'END'

bool test_page_in_use(uint64_t phys);
bool test_page_in_use(uint64_t phys)
{
	return phys < mm_state.memory_start || phys >= mm_state.memory_end ||
	       is_page_allocated((phys - mm_state.memory_start) / PAGE_SIZE);
}
uint64_t test_window_used_end(void);
uint64_t test_window_used_end(void)
{
	return window_used_end();
}
/* A free page that somebody seems to use, plus 1.  Only the first count in
 * each page of counts: see dirty_memory(). */
uint64_t test_wrong_count(void);
uint64_t test_wrong_count(void)
{
	for (uint64_t i = 0; i < mm_state.total_pages; i += PAGE_SIZE / 2)
		if (PAGE_REFS[i] && !is_page_allocated(i))
			return i + 1;
	return 0;
}
uint64_t test_managed_start(void);
uint64_t test_managed_start(void)
{
	return mm_state.memory_start;
}
uint64_t test_managed_end(void);
uint64_t test_managed_end(void)
{
	return mm_state.memory_end;
}
END

# What it gives back to the page allocator goes past the test.
sed 's/mm_free_physical_pages_batch(/test_free_pages(/' kernel/mm/vmalloc.c \
	> "$out/vmalloc.c"
grep -q test_free_pages "$out/vmalloc.c" || fail "vmalloc.c has changed"
sed -i '1i #include <kernel/uapi/types.h>\nvoid test_free_pages(const uint64_t *phys, unsigned n);' \
	"$out/vmalloc.c"

# Page tables of their own for programs.
sed -E -e 's/\(\(?(va|CPU_ENTRY_BASE)\)? >> (39|shift)\) & 511/((\1 >> \2 \& 511) | (\2 == 39 \&\& \1 >> 43 ? 256 : 0))/' \
	-e 's/^extern const .*\*?__([a-z_]+)\[\], __([a-z_]+)\[\];/extern const uint8_t *test_\1, *test_\2;/' \
	-e 's/([( ])(__pti_[a-z_]+)([,)])/\1(const void *)test\2\3/g' \
	-e 's/__entry_text_/test_entry_text_/g' \
	-e 's/va >= TASK_SIZE/va >> 43/' \
	-e 's/^static inline void cpuid\(/void test_cpuid(uint32_t, uint32_t *, uint32_t *, uint32_t *, uint32_t *);\n__attribute__((unused)) static inline void cpuid(/' \
	-e 's/^\t+cpuid\(/\ttest_cpuid(/' kernel/mm/pti.c > "$out/pti.c"
[ "$(grep -c ' >> 43 ? 256 : 0' "$out/pti.c")" = 3 ] &&
	[ "$(grep -c '(const void \*)test__pti' "$out/pti.c")" = 5 ] ||
	fail "pti.c has changed"
sed -i 's/test__pti/test_pti/g' "$out/pti.c"
sed -n '/^size_t kstrlen(/,/^}/p
	/^int kstrncmp(/,/^}/p' kernel/io/console.c >> "$out/pti.c"

# The framebuffer's part of the direct map.
{
	echo '#include <kernel/dev/video/fb.h>'
	echo '#include <kernel/mm/memory.h>'
	sed -n '/^int configure_pat_write_combining(/,/^}/p' \
		kernel/dev/video/fb.c | sed -E "$upper"
} > "$out/pat.c"
grep -q ' >> 43 ? 256 : 0' "$out/pat.c" ||
	fail "fb.c walks page tables in a way this test does not know"

# The order is that of kernel/ke/init.c.
{
	cat <<'END'
#include <kernel/ke/cpu_area.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/pti.h>
#include <kernel/mm/slab.h>
#include <kernel/uapi/bug.h>
void test_early_sequence(boot_info_t *boot_info, uint64_t memory_size);
void test_after(const char *what);
void test_framebuffer(void);
void test_pool_ready(void);
void test_remapped(void);
void test_processor(void);
void test_early_sequence(boot_info_t *boot_info, uint64_t memory_size)
{
END
	awk '/^__no_stack_protector void kernel_main/ { on = 1 }
	     /^\/\/ This function continues system startup/ { on = 0 }
	     on && /^\tpti_init\(/, /;$/ { print; next }
	     on && /^\t(mm_[a-z_]*|slab_init|cpu_area_load|pti_init_cpu|BUG_ON\(!(cpu_area_create|pti_map_cpu))\(.*\);$/ && !/mm_memcpy/ {
		print; n = $1; sub(/\(.*/, "", n)
		if (n == "mm_init_pt_pool") print "\ttest_pool_ready();"
		else if (n == "mm_remap_kernel_with_nx") print "\ttest_remapped();"
		else if (n == "pti_init_cpu") print "\ttest_processor();"
		else if (n == "BUG_ON" || n == "cpu_area_load") next
		else if (n == "mm_init_direct_map_limit") print "\ttest_framebuffer();"
		else if (n != "mm_enable_nx") print "\ttest_after(\"" n "\");" }' \
		kernel/ke/init.c
	echo "}"
} > "$out/order.c"
[ "$(grep -c '^	mm_\|^	slab_init\|cpu_area_\|	pti_' "$out/order.c")" = 16 ] ||
	fail "init.c starts memory in another order: $(cat "$out/order.c")"

# The flush on all processors.
{
	cat <<'END'
#include <kernel/ke/percpu.h>
#include <kernel/ke/smp.h>
#include <kernel/mm/memory.h>
bool test_send_and_wait(bool kernel);
#define tlb_shootdown_send_and_wait(pml4, pages, n, kernel, ...) \
	test_send_and_wait(kernel)
END
	sed -n '/^bool smp_tlb_shootdown_kernel_sync(/,/^}/p' kernel/ke/smp.c
} > "$out/flush.c"

# The area of a processor; what only a kernel may do is in kernel.c.
{
	echo '#include <kernel/ke/interrupt.h>'
	echo 'void test_gs_base(uint64_t v);'
	echo 'void test_table(int which, const struct idt_descriptor *d);'
	echo 'void test_ltr(int selector);'
	sed -e 's/__asm__ volatile("lgdt %0" : : "m"(d))/test_table(103, \&d)/' \
		-e 's/__asm__ volatile("lidt %0" : : "m"(d))/test_table(105, \&d)/' \
		-e 's/__asm__ volatile("ltr %w0" : : "r"(GDT_TSS))/test_ltr(GDT_TSS)/' \
		-e 's/\<write_gs_base(/test_gs_base(/' \
		-e 's/^	write_kernel_gs_base(0);$//' kernel/ke/cpu_area.c
} > "$out/cpu_area.c"
[ "$(grep -c '^	test_' "$out/cpu_area.c")" = 5 ] ||
	fail "cpu_area.c loads the registers in another way"

CF="-std=gnu11 -Wall -Wextra -Werror -O2 -g -ffreestanding -fno-stack-protector
	-fno-pie -mno-red-zone -fno-strict-aliasing -mno-sse -mgeneral-regs-only
	-fcf-protection=none -D__LIKEOS_KERNEL__ -I$out -I. -Ikernel/hal/acpica/include"
objs=
for src in "$out/memory.c" "$out/pti.c" "$out/vmalloc.c" kernel/mm/slab.c "$out/pat.c" "$out/order.c" "$out/flush.c" \
	"$out/cpu_area.c" kernel/ke/gdt.c; do
	o="$out/$(basename "$src" .c)"
	gcc $CF -S -o "$o.s" "$src"
	# interrupts do not exist here, and are switched on every line
	sed -i -E 's/^([ \t]*)(cli|sti|stac|clac)[ \t]*$/\1nop/' "$o.s"
	gcc -c -o "$o.o" "$o.s"
	objs="$objs $o.o"
done
gcc $CF -DKERNEL_IMAGE_WINDOW=0x8000000 -c -o "$out/kernel.o" host/kernmap/kernel.c
gcc -std=gnu11 -Wall -Wextra -Werror -O2 -g -fno-pie -fcf-protection=none \
	-c -o "$out/mmu.o" host/kernmap/mmu.c
for l in new old; do
	# (what the start never reaches stays unresolved)
	gcc -no-pie -Wl,-Ttext-segment=0x60000000 -Wl,-z,noexecstack \
		-Wl,--unresolved-symbols=ignore-all -o "$out/$l" \
		"$out/kernel.o" "$out/mmu.o" $objs "$out/$l-l.o" "$out/$l-t.o"
done
if [ -n "${KEEP:-}" ]; then
	cp "$out/new" "$out/old" "$KEEP/"
	exit
fi

# ---- what the kernel says it can take
grep '^__kaslr_flags *=.*;' kernel.lds > "$out/flags.lds" ||
	fail "no __kaslr_flags in kernel.lds"
gcc -c -x c -o "$out/empty.o" /dev/null
ld -T "$out/flags.lds" -o "$out/flags" "$out/empty.o" 2> "$out/flags.log" ||
	fail "$(cat "$out/flags.log")"
can=$(nm "$out/flags" | awk '$3 == "__kaslr_flags" { sub(/^0*/, "", $1); print $1 }')
run="setarch -R"

echo "made-up kernels, flags $can"
$run "$out/new" - - 1 $((60 * scale)) "$can"
echo "the loader from before"
$run "$out/old" - - 5000 $((20 * scale)) "$can"
if [ -f "$kernel" ] && readelf -lW "$kernel" 2> /dev/null | grep -q c6b0001; then
	echo "$kernel"
	# the kernel is stripped: the parts are its sections (kernel.lds)
	readelf -SW "$kernel" | sed 's/\[ */[/' | awk '
		function sym(at, name) { printf "%s T kernel_%s\n", at, name }
		function end(at, n) { # 32-bit halves: awk counts in doubles
			at = strtonum("0x" substr(at, 9)) + strtonum("0x" n)
			return sprintf("ffffffff%08x", at)
		}
		$2 == ".text" { sym(end($4, $6), "text_end") }
		$2 == ".rodata" { sym($4, "rodata_start") }
		$2 == ".kallsyms" { sym(end($4, $6), "rodata_end") }
		$2 == ".data" { sym($4, "data_start") }
		$2 == "__bug_table" { sym(end($4, $6), "data_end") }
		$2 == ".bss" { sym($4, "bss_start"); sym(end($4, $6), "bss_end")
			sym(end($4, $6), "end") }' > "$out/symbols"
	$run "$out/new" "$kernel" "$out/symbols" 9000 $((15 * scale)) "$can"
	# (number 24 has 512 GB of memory)
	$run "$out/new" "$kernel" "$out/symbols" 24 1 "$can"
	$run "$out/old" "$kernel" "$out/symbols" 5000 2 "$can"
else
	echo "SKIP: $kernel has no relocation table"
fi
# (interrupts_idt() of the test is among the constants; the kernel's, too?)
o=$(dirname "$kernel")/interrupt_c.o
[ ! -f "$o" ] || [ "$o" -ot kernel/ke/interrupt.c ] ||
	objdump -t "$o" | grep -q '[[:space:]]\.rodata[[:space:]].*[[:space:]]idt$' ||
	fail "the interrupt descriptor table can be written"
echo "test-kernel-boot-mm: passed"
