#!/bin/sh
# Host test for the page tables of programs on processors with the Meltdown
# fault (kernel/mm/pti.c) and for the flushing of translations with them: the
# kernel's own memory management, exec and shootdown code runs on processors
# played by host/pti/test.c.  Then the same with a mistake put into the code,
# one after the other: each must be found.  Run from the repository root.
#
# test-pti.sh [steps [seed]]; NOMUTANTS=1 leaves the mistakes out.
#
# Copyright (C) 2026 The LikeOS Project

set -e
TMP=${TMPDIR:-/tmp}/likeos-pti-test.$$
trap 'wait; rm -rf "$TMP"' EXIT
mkdir -p "$TMP/kernel/mm"
fail() { echo "test-pti: $*" >&2; exit 1; }

# Physical addresses are host addresses here.
sed -E 's/^(#define PHYS_MAP_BASE ).*/\10x0ULL/' kernel/mm/memory.h \
	> "$TMP/kernel/mm/memory.h"
grep -q '^#define PHYS_MAP_BASE 0x0ULL' "$TMP/kernel/mm/memory.h"

CFLAGS="-std=gnu11 -Wall -Werror -O1 -g -ffreestanding -fno-stack-protector
	-fno-pie -mno-red-zone -fno-strict-aliasing -D__LIKEOS_KERNEL__
	-I$TMP -I. -Ikernel/hal/acpica/include"

# The files as they are tested: the page allocator and the kernel heap are the
# test's (their definitions get another name, the calls stay).
prepare() { # directory
	mkdir -p "$1"
	cp kernel/mm/memory.c kernel/mm/regions.c kernel/mm/mmap.c \
		kernel/mm/mprotect.c kernel/mm/mremap.c kernel/mm/madvise.c \
		kernel/mm/pti.c kernel/ke/elf_loader.c kernel/ke/smp.c "$1"
	for f in mm_alloc_page_do mm_free_physical_page \
		mm_free_physical_pages_batch mm_put_pages_batch mm_get_page \
		mm_put_page mm_get_page_refcount mm_get_usable_pages \
		mm_get_avail_pages mm_allocate_physical_page \
		mm_allocate_contiguous_pages_aligned \
		mm_allocate_contiguous_pages_below \
		kalloc kfree krealloc kcalloc; do
		sed -i -E "s/^((static )?[a-z_0-9]+ \*?)$f\(([^;]*)\$/__attribute__((unused)) \1orig_$f(\3/" \
			"$1/memory.c"
		grep -q "orig_$f(" "$1/memory.c" ||
			fail "no $f() in kernel/mm/memory.c"
	done
	sed -i '1i #include <kernel/uapi/types.h>\nuint64_t mm_alloc_page_do(void *caller);' \
		"$1/memory.c"
	cat >> "$1/memory.c" <<'END'
void test_mm_start(uint64_t kernel_pml4, uint64_t pool, uint64_t pages);
void test_mm_start(uint64_t kernel_pml4, uint64_t pool, uint64_t pages)
{
	g_kernel_pml4_phys = kernel_pml4;
	pt_pool_phys_start = pool;
	pt_pool_next = pt_pool_size = 0;
	pt_pool_initialized = true;
	g_direct_map_limit = pool + pages * PAGE_SIZE;
	mm_state.memory_start = pool;
	mm_state.memory_end = pool + pages * PAGE_SIZE;
}
END
	cat >> "$1/pti.c" <<'END'
void *pti_test_state(uint64_t *bytes);
void *pti_test_state(uint64_t *bytes)
{
	*bytes = sizeof(pti_cpus);
	return pti_cpus;
}
END
	cat >> "$1/smp.c" <<'END'
void test_smp_cpus(uint32_t n);
void test_smp_cpus(uint32_t n)
{
	g_cpu_count = n;
}
END
	# What is needed of others.
	{
		echo '#include <kernel/mm/regions.h>'
		echo '#include <kernel/mm/memory.h>'
		echo '#include <kernel/fs/vfs.h>'
		echo '#include <kernel/ke/percpu.h>'
		echo '#include <kernel/io/console.h>'
		sed -n '/^size_t kstrlen(/,/^}/p
			/^int kstrncmp(/,/^}/p' kernel/io/console.c
		sed -n '/^mmap_region_t \*task_register_lazy_region(/,/^}/p
			/^void sched_mmu_track_enter(/,/^}/p
			/^void sched_mmu_track_done(/,/^}/p' kernel/ke/sched.c
	} > "$1/parts.c"
	[ "$(grep -c '^}' "$1/parts.c")" = 5 ] || fail "parts of other files"
}

# Compiles one of them: what only the kernel may do is done by host/pti/cpu.S,
# and after everything that others can see, others may go on.
compile() { # directory file
	o="$1/${2%.c}"
	cc $CFLAGS -mcmodel=kernel -mgeneral-regs-only -Wno-unused-function -S -o "$o.s" "$1/$2"
	sed -i -E \
		-e 's/^([ \t]*)cli[ \t]*$/\1andq $-513, sim_flags(%rip)/' \
		-e 's/^([ \t]*)sti[ \t]*$/\1orq $512, sim_flags(%rip)/' \
		-e 's/^([ \t]*)pushfq[ \t]*$/\1pushq sim_flags(%rip)/' \
		-e 's/^([0-9]*:?[ \t]*)popfq[ \t]*$/\1popq sim_flags(%rip)\n\tcall t_hook/' \
		-e 's/^([ \t]*)(stac|clac)[ \t]*$/\1nop/' \
		-e 's/^([ \t]*)invlpg[ \t]+\((%r[a-z0-9]+)\).*/\1pushq \2\n\tcall t_invlpg/' \
		-e 's/^([ \t]*)invpcid[ \t]+\((%r[a-z0-9]+)\), *(%r[a-z0-9]+).*/\1pushq \2\n\tpushq \3\n\tcall t_invpcid/' \
		-e 's/^([ \t]*)movq?[ \t]+%(cr[034]), *(%r[a-z0-9]+)/\1movq sim_\2(%rip), \3/' \
		-e 's/^([ \t]*)movq?[ \t]+(%r[a-z0-9]+), *%(cr[034])/\1pushq \2\n\tcall t_write_\3/' \
		-e 's/^([ \t]*)cpuid[ \t]*$/\1call t_cpuid/' \
		-e 's/^([ \t]*)rdmsr[ \t]*$/\1call t_rdmsr/' \
		-e 's/^([ \t]*)rdtsc[ \t]*$/\1call t_rdtsc/' \
		-e 's/^([ \t]*)pause[ \t]*$/\1call t_pause/' \
		-e 's/^([ \t]*)mfence[ \t]*$/\1mfence\n\tcall t_hook/' \
		-e 's/^([ \t]*(lock[ \t]|xchg[bwlq]?[ \t]).*)$/\1\n\tcall t_hook/' \
		-e '/%[re]?sp|%gs/!s/^([ \t]*mov[bwlq][ \t]+[$%][^(]*, *[-+._a-zA-Z0-9]*\(.*\))[ \t]*$/\1\n\tcall t_hook/' \
		"$o.s"
	if grep -nE '%cr[034]|^[ \t0-9:]*(cli|invlpg|invpcid|pushfq|popfq|cpuid|rdmsr)([ \t]|$)' \
		"$o.s"; then
		fail "$2 has instructions this cannot run"
	fi
	cc -c -o "$o.o" "$o.s"
}
link() { # program directory [file of another directory]
	objs=
	for o in "$2"/*.o; do
		b=$(basename "$o")
		[ -n "$3" ] && [ -f "$3/$b" ] && o="$3/$b"
		objs="$objs $o"
	done
	# (What the calls under test never reach stays unresolved.)
	cc -no-pie -Wl,--unresolved-symbols=ignore-all -o "$1" "$TMP/test.o" \
		"$TMP/cpu.o" $objs
}

K="$TMP/k"
prepare "$K"
for src in "$K"/*.c; do
	compile "$K" "$(basename "$src")" &
done
cc $CFLAGS -Wno-unused-function -c -o "$TMP/test.o" host/pti/test.c
cc -c -o "$TMP/cpu.o" host/pti/cpu.S
wait
link "$TMP/test" "$K"

STEPS=${1:-6000}
SEED=${2:-1}
run() { timeout "${LIMIT:-100}" "$@"; }
run "$TMP/test" decision
for mode in invpcid noinvpcid nopcid off one one-noinvpcid one-nopcid one-off; do
	run "$TMP/test" $mode "$STEPS" "$SEED" > "$TMP/$mode.out" 2>&1 ||
		echo "test-pti: $mode fails" >> "$TMP/$mode.out" &
done
wait
cat "$TMP"/*.out
! grep -q 'test-pti: ' "$TMP"/*.out || exit 1
[ -z "$NOMUTANTS" ] || exit 0

# A mistake in one file.  It must be found in one of the ways to run it.
mutant() { # number "modes" "files" sed-script what
	d="$TMP/m$1"
	mkdir "$d"
	echo "test-pti: mistake $1 ($5) cannot be tried" > "$d.bad"
	for f in $3; do
		sed -z -E "$4" "$K/$f" > "$d/$f"
		if cmp -s "$K/$f" "$d/$f"; then
			echo "test-pti: mistake $1 ($5) is not there" > "$d.bad"
			return
		fi
		compile "$d" "$f"
	done
	link "$d/test" "$K" "$d"
	for seed in 1 2 3 4 5 6 7 8; do
		for mode in $2; do
			run "$d/test" $mode "$STEPS" $seed > "$d/out" 2>&1 ||
				true
			if grep -q '^FAIL ' "$d/out"; then
				echo "found: $5 ($mode, $seed)"
				rm -r "$d" "$d.bad"
				return
			fi
		done
	done
	echo "test-pti: not found: $5" > "$d.bad"
}
n=0
while IFS='@' read -r modes file script what; do
	[ -n "$what" ] || continue
	n=$((n + 1))
	mutant $n "$modes" "$file" "$script" "$what" &
	[ $((n % 4)) != 0 ] || wait
done <<'END'
decision@pti.c@s/if \(!model_is_real\(cpu->hypervisor\)\)\n\t\treturn NULL;//@any host's model is believed
decision@pti.c@s/cpu->stepping >= fixed/cpu->stepping + 1 >= fixed/@one stepping too early
decision@pti.c@s/\(1U << 8 [^|]*\| /(/@GFNI proves nothing
decision@pti.c@s/if \(acpi_oem \&\& /if (0 \&\& /@one host is not known by its tables
invpcid@pti.c@s/return __atomic_add_fetch\((counter_of\(pml4_phys\)), 1/return __atomic_load_n(\1/@changes are not counted
invpcid@pti.c@s/ \|\| c->slot\[i\]\.changes != changes//@changes are not looked at
noinvpcid@pti.c@s/(user_flush = flush) \|\| c->slot\[i\]\.user_stale/\1/@a flush of the program's half is forgotten at a change
noinvpcid invpcid@pti.c@s/p->entry_user_cr3 &= ~PTI_CR3_NO_FLUSH;/(void)p;/@the program's half is not flushed
invpcid@pti.c@s/ \| PTI_CR3_USER_PCID, va\);/, va);/@one page of the wrong half
one one-noinvpcid@pti.c@s/(\t)other_slots_stale\(c\);/\1;/@a kernel page stays in the other slots
one one-noinvpcid@pti.c@s/\tc->kernel_stale = true;/\t;/@a kernel page stays in the kernel's slot
invpcid@pti.c@s/entry \| PAGE_NO_EXECUTE : entry/entry : entry/@the kernel can execute the program
nopcid invpcid@pti.c@s/\tcr4 &= ~CR4_PGE;/\t;/@global translations
invpcid@pti.c@s/(\tuse_pcid = pcid_ok)/\tuser_part[402] = ((uint64_t *)phys_to_virt(pair))[402];\n\1/@more of the kernel than allowed
invpcid@pti.c@s/(\twrite_cr3\(flush \? cr3 : cr3 \| PTI_CR3_NO_FLUSH\);)/\1\n\tif (!kernel) c->slot[i].changes = __atomic_load_n(counter_of(pml4_phys), __ATOMIC_ACQUIRE);/@the count is read too late
invpcid@pti.c@s/(\t\tcase|\treturn)?(\tc->slot\[i\]\.pml4 = pml4_phys;)/\1\2\n\t\tflush = false;/@a slot is given away without a flush
invpcid noinvpcid nopcid@smp.c@s/\tpercpu_preempt_disable\(\);\n(\tchange = flush_here)/\1/;s/\tpercpu_preempt_enable\(\);\n(\tif \(wait\)|\})/\1/g@the caller moves before the others are told
off@smp.c@s/\tpercpu_preempt_disable\(\);\n(\tchange = flush_here)/\1/;s/\tpercpu_preempt_enable\(\);\n(\tif \(wait\)|\})/\1/g@the caller moves before the others are told, one table
invpcid@smp.c@s/if \(pti_tagged\(\)\) (\{\n[^\n]*pti_flush_mm[^\n]*\n[^\n]*else if \(mine)/if (0) \1/@the others flush the kernel's half only
nopcid invpcid@smp.c@s/\tpti_flush_mm\(pml4_phys, change, vaddrs, naddr\);\n\t\treturn/\t;\n\t\treturn/@this processor is forgotten
off one-off@smp.c@s/(\t__asm__ volatile\()\"invlpg \(%0\)\"( : : \"r\"\(vaddrs\[i\]\) : \"memory\"\);\n\treturn 0)/\1\"\"\2/@this processor is forgotten, one table
invpcid@smp.c@s/if \(pti_tagged\(\)\) \{\n[^\n]*smp_tlb_shootdown_kernel_sync\(\);\n\t\treturn;/if (0) {/@a kernel page stays elsewhere
invpcid off@memory.c@s/\tsmp_tlb_flush_here\(g->pml4_phys, vaddrs, naddr\);/\t;/@a change with interrupts off is not looked after here
invpcid@memory.c pti.c@s/\tsmp_tlb_shootdown_mm_sync\(pml4_phys\);\n\telse\n\t\tsmp_tlb_shootdown_sync\(\);/\t;/;s/\tpti_mm_changed\(pml4_phys\);/\t;/@what is kept of a program that has ended
invpcid off@memory.c@s/(mm_unmap_page_gathered\(pml4, virtual_addr, &g\);\n)/\1\tif (g.n) { mm_put_page(g.pages[0]); g.n = 0; }\n/@a page is given back before the flush
off one-off@mremap.c@s/\tsmp_tlb_shootdown_mm_sync\(virt_to_phys\(cur->pml4\)\);/\t;/@mremap does not flush
invpcid@memory.c@s/(\tif \(pti_on\(\) && i < 256\)\n\t\t)pti_set_user_entry\(pml4, i, entry\)/\1pml4[i] = entry/@the program's table lacks an entry
invpcid@pti.c@s/\(uint64_t\)__entry_text_end, 0\)/(uint64_t)__entry_text_end - PAGE_SIZE, 0)/@a page of the entry code is missing
invpcid@pti.c@s/\(uint64_t\)__entry_text_end, 0\)/(uint64_t)__entry_text_end, PAGE_WRITABLE)/@a program could write to the entry code
invpcid@pti.c@s/\(uint64_t\)&p->syscall_user_rsp/(uint64_t)p/@the first page of the per-CPU data is seen
invpcid@pti.c@s/s->to - \(at \+ 5\)/s->to - at/@the jumps lead elsewhere
nopcid@pti.c@s/\tif \(!use_pcid\)\n\t\twrite_nops/\tif (0)\n\t\twrite_nops/@bit 63 without PCID stays in the code
invpcid@pti.c@s/write_cr0\(read_cr0\(\) \| CR0_WP\);/;/@the code stays open
invpcid off@memory.c@s/smp_tlb_shootdown_pages_sync\(\s*faulting \? [^;]*;/(void)faulting; mm_flush_tlb(page_addr);/@the others read a copied page that is not the allocator's
invpcid@pti.c@s/\tdone = true;\n//@CLAC is written over CLAC
off@pti.c@s/write_clacs\(__pti_clac_start, __pti_clac_end\);/;/@CLAC is not written
END
wait
cat "$TMP"/*.bad 2>/dev/null && exit 1
echo "test-pti: all $n mistakes found"
