// LikeOS ELF64 Loader Implementation
// Supports static (ET_EXEC) and dynamic/PIE (ET_DYN) executables.
// When PT_INTERP is present, loads the dynamic linker (ld-likeos.so) and
// passes control to it with an auxiliary vector on the stack.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/ke/vdso.h>
#include <kernel/ke/task_path.h>
#include <kernel/ke/timer.h>
#include <kernel/mm/rwsem.h>
#include <kernel/fs/file.h>
#include <kernel/ke/elf.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/layout.h>
#include <kernel/mm/regions.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h> /* PROT_* for lazy BSS regions */
#include <kernel/io/console.h>
#include <kernel/fs/vfs.h>
#include <kernel/ke/pipe.h>
#include <kernel/net/net.h>
#include <kernel/ke/smp.h>
#include <kernel/dev/rand/random.h>
#include <kernel/uapi/bug.h>
#include <kernel/ke/futex.h>

// ============================================================================
// VALIDATION
// ============================================================================

int elf_validate(const void *data, size_t size)
{
	BUILD_BUG_ON(sizeof(Elf64_Ehdr) != 64);
	BUILD_BUG_ON(sizeof(Elf64_Phdr) != 56);
	if (!data || size < sizeof(Elf64_Ehdr))
		return -1;

	const Elf64_Ehdr *ehdr = (const Elf64_Ehdr *)data;

	if (ehdr->e_ident[EI_MAG0] != ELFMAG0 ||
	    ehdr->e_ident[EI_MAG1] != ELFMAG1 ||
	    ehdr->e_ident[EI_MAG2] != ELFMAG2 ||
	    ehdr->e_ident[EI_MAG3] != ELFMAG3)
		return -2;

	if (ehdr->e_ident[EI_CLASS] != ELFCLASS64)
		return -3;
	if (ehdr->e_ident[EI_DATA] != ELFDATA2LSB)
		return -4;

	// Accept both ET_EXEC (static) and ET_DYN (PIE / shared object)
	if (ehdr->e_type != ET_EXEC && ehdr->e_type != ET_DYN)
		return -5;
	if (ehdr->e_machine != EM_X86_64)
		return -6;
	if (ehdr->e_phoff == 0 || ehdr->e_phnum == 0)
		return -7;

	uint64_t ph_end =
		ehdr->e_phoff + (uint64_t)ehdr->e_phnum * ehdr->e_phentsize;
	if (ph_end > size)
		return -8;

	return 0;
}

// ============================================================================
// SEGMENT LOADER  (common for main binary & interpreter)
// ============================================================================

/* Read `len` bytes of the ELF image at `file_off` into `dst`.  Caller has
 * bounds-checked against elf_size. */
static int elf_image_read(vfs_file_t *file, uint64_t file_off, void *dst,
			  uint64_t len)
{
	if (vfs_seek(file, (long)file_off, SEEK_SET) < 0)
		return -1;
	if (vfs_read(file, dst, (long)len) != (long)len)
		return -1;
	return 0;
}

/* The addresses an image's segments ask for: from the lowest to behind the
 * highest, and the largest alignment. */
struct elf_span {
	uint64_t lo, hi, align;
};

/* Checks the segments on the way: in ascending order, none in another, inside
 * the file and the address space, and each at the same place in its page as in
 * the file's. */
static int elf_image_span(const Elf64_Ehdr *ehdr, const Elf64_Phdr *phdrs,
			  size_t elf_size, struct elf_span *s)
{
	s->lo = s->hi = 0;
	s->align = LAYOUT_PAGE;
	for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
		const Elf64_Phdr *ph = &phdrs[i];

		if (ph->p_type != PT_LOAD || !ph->p_memsz)
			continue;
		if (ph->p_filesz > ph->p_memsz || ph->p_offset > elf_size ||
		    ph->p_filesz > elf_size - ph->p_offset)
			return -9;
		if (ph->p_vaddr >= TASK_SIZE ||
		    ph->p_memsz > TASK_SIZE - ph->p_vaddr ||
		    ph->p_vaddr < s->hi ||
		    (ph->p_filesz &&
		     ((ph->p_offset ^ ph->p_vaddr) & (PAGE_SIZE - 1))))
			return -10;
		if (!s->hi)
			s->lo = ph->p_vaddr;
		s->hi = ph->p_vaddr + ph->p_memsz;
		if (layout_align(ph->p_align) > s->align)
			s->align = layout_align(ph->p_align);
	}
	return s->hi ? 0 : -10;
}

/* What to add to an image's addresses.  A program at fixed addresses stays
 * where it is.  A position-independent one with a loader gets the program's
 * place, which leaves the heap behind it all the room up to mmap's area; the
 * loader, and what runs without one (the loader started by hand, a static
 * program), is the first thing in mmap's area.  An error if the image would
 * lie on the stack, the vDSO, or the image `beside' it. */
static int elf_place(const struct user_layout *l, const struct elf_span *s,
		     int is_dynamic, int at_program,
		     const elf_load_result_t *beside, uint64_t *bias)
{
	uint64_t start, end;

	*bias = 0;
	if (is_dynamic) {
		*bias = at_program ?
				layout_bias_at(l->pie_base, s->lo, s->align) :
				layout_bias_below(l->mmap_ceiling, s->lo,
						  s->hi, s->align);
		if (!*bias)
			return -10;
	}
	start = layout_page_down(s->lo + *bias);
	end = layout_page_up(s->hi + *bias);
	if (!user_range_valid(start, end - start) ||
	    layout_ranges_meet(start, end,
			       l->stack_top - l->stack_size - LAYOUT_GUARD,
			       l->stack_top) ||
	    layout_ranges_meet(start, end, l->vdso,
			       l->vdso + LAYOUT_VDSO_MAX) ||
	    (beside &&
	     layout_ranges_meet(start, end, layout_page_down(beside->load_base),
				layout_page_up(beside->load_end))))
		return -10;
	return 0;
}

/* Record the pages [start, end) of an image, which come above all recorded so
 * far -- but for the first one, when two segments share a page: that one goes
 * by the later segment. */
static int elf_add_region(elf_load_result_t *result, uint64_t start,
			  uint64_t end, uint8_t prot, uint64_t file_off,
			  int file_idx)
{
	int n = result->num_lazy_regions;

	while (n && result->lazy_regions[n - 1].start +
				    result->lazy_regions[n - 1].length > start) {
		if (result->lazy_regions[n - 1].start >= start) {
			n--;
			continue;
		}
		result->lazy_regions[n - 1].length =
			start - result->lazy_regions[n - 1].start;
	}
	if (n >= ELF_MAX_LAZY_REGIONS)
		return -ENOEXEC;
	result->lazy_regions[n].start = start;
	result->lazy_regions[n].length = end - start;
	result->lazy_regions[n].prot = prot;
	result->lazy_regions[n].file_off = file_off;
	result->lazy_regions[n].file_idx = (uint8_t)file_idx;
	result->num_lazy_regions = n + 1;
	return 0;
}

// Load PT_LOAD segments of an ELF into *pml4*, at the place elf_place() finds
// for it: its base offset shifts every p_vaddr (0 for ET_EXEC, absolute
// addresses in ELF).
//
// Only ehdr+phdrs are in memory.  Non-writable segments are NOT loaded at all
// — they are recorded as file-backed lazy regions (tagged file_idx) and paged
// in from `file` on first touch.  Writable segments (small .data) are read
// eagerly, and recorded like the others; BSS is lazy-anonymous.
static int elf_load_segments_ex(const Elf64_Ehdr *ehdr, const Elf64_Phdr *phdrs,
				vfs_file_t *file, size_t elf_size,
				uint64_t *pml4, const struct user_layout *l,
				int file_idx, const elf_load_result_t *beside,
				elf_load_result_t *result)
{
	BUG_ON(ehdr == NULL || phdrs == NULL || pml4 == NULL || result == NULL);
	BUG_ON(file == NULL);

	struct elf_span span;
	uint64_t base_offset;
	int rc = elf_image_span(ehdr, phdrs, elf_size, &span);

	if (rc)
		return rc;

	result->load_base = ~0ULL;
	result->load_end = 0;
	result->brk_start = 0;
	result->phdr_addr = 0;
	result->has_interp = 0;
	result->is_dynamic = (ehdr->e_type == ET_DYN);
	result->interp_base = 0;
	result->interp_entry = 0;
	result->interp_path[0] = '\0';
	result->phnum = ehdr->e_phnum;
	result->phentsize = ehdr->e_phentsize;

	// ---- First pass: PT_INTERP ----
	for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
		const Elf64_Phdr *ph =
			(const Elf64_Phdr *)((const uint8_t *)phdrs +
					     (size_t)i * ehdr->e_phentsize);
		if (ph->p_type == PT_INTERP && ph->p_filesz > 0 &&
		    ph->p_offset + ph->p_filesz <= elf_size) {
			size_t len = ph->p_filesz;
			/* An interpreter name longer than interp_path holds
			 * is refused: ignoring it would start a dynamic
			 * program without its loader. */
			if (len > sizeof(result->interp_path))
				return -ENOEXEC;
			if (elf_image_read(file, ph->p_offset,
					   result->interp_path, len) != 0)
				continue;
			// Trim trailing NUL that the ELF may include in p_filesz
			while (len > 0 && result->interp_path[len - 1] == '\0')
				len--;
			if (len >= sizeof(result->interp_path))
				return -ENOEXEC;
			result->interp_path[len] = '\0';
			result->has_interp = 1;
		}
	}

	rc = elf_place(l, &span, result->is_dynamic,
		       file_idx == 1 && result->has_interp, beside,
		       &base_offset);
	if (rc)
		return rc;
	result->bias = base_offset;
	result->image.start_code = ~0ULL;

	// ---- Second pass: PT_LOAD + PT_PHDR ----
	for (uint16_t i = 0; i < ehdr->e_phnum; i++) {
		const Elf64_Phdr *ph =
			(const Elf64_Phdr *)((const uint8_t *)phdrs +
					     (size_t)i * ehdr->e_phentsize);

		if (ph->p_type == PT_PHDR) {
			result->phdr_addr = ph->p_vaddr + base_offset;
			continue;
		}
		if (ph->p_type != PT_LOAD || !ph->p_memsz)
			continue;

		uint64_t seg_vaddr = ph->p_vaddr + base_offset;
		uint64_t seg_end = seg_vaddr + ph->p_memsz;

		uint64_t data_end = seg_vaddr + ph->p_filesz;

		if (seg_vaddr < result->load_base)
			result->load_base = seg_vaddr;
		if (seg_end > result->load_end)
			result->load_end = seg_end;

		struct user_image *im = &result->image;

		if (ph->p_flags & PF_X) {
			if (seg_vaddr < im->start_code)
				im->start_code = seg_vaddr;
			im->end_code = data_end;
		}
		im->start_data = seg_vaddr;
		im->end_data = data_end;

		// Page flags
		uint64_t flags = PAGE_PRESENT | PAGE_USER;
		if (ph->p_flags & PF_W)
			flags |= PAGE_WRITABLE;
		if (!(ph->p_flags & PF_X))
			flags |= PAGE_NO_EXECUTE;

		uint64_t vaddr_start = seg_vaddr & ~0xFFFULL;
		uint64_t vaddr_end = (seg_end + 0xFFF) & ~0xFFFULL;
		uint64_t file_end = layout_page_up(data_end);
		uint8_t rprot = PROT_READ;

		if (ph->p_flags & PF_W)
			rprot |= PROT_WRITE;
		if (ph->p_flags & PF_X)
			rprot |= PROT_EXEC;

		/* Demand-paged executable text/rodata: a non-writable
		 * segment is not loaded here at all — the pages containing
		 * its file bytes become a file-backed lazy region and are
		 * paged in from disk on first touch.  Writable segments
		 * (small .data) stay eager.  Fall back to eager if the first
		 * page is already mapped (an earlier segment ends in it — the
		 * fault handler would never fire for a present page). */
		int lazy_file_seg =
			!(ph->p_flags & PF_W) &&
			mm_get_physical_address_from_pml4(pml4, vaddr_start) == 0;

		if (ph->p_filesz) {
			rc = elf_add_region(result, vaddr_start, file_end,
					    rprot,
					    layout_page_down(ph->p_offset),
					    file_idx);
			if (rc)
				return rc;
		} else {
			file_end = vaddr_start;
			lazy_file_seg = 1; /* nothing to load */
		}

		for (uint64_t va = vaddr_start;
		     lazy_file_seg == 0 && va < file_end; va += PAGE_SIZE) {
			// Copy window of file data that falls within this page.
			// The segment occupies user addresses [seg_vaddr, seg_vaddr+p_filesz)
			// for file-backed data and [seg_vaddr+p_filesz, seg_end) for BSS (zeros).
			// What the file has before it in its first page is mapped with it.
			uint64_t cpy_lo = va;
			uint64_t cpy_hi = va + PAGE_SIZE;

			if (cpy_hi > data_end)
				cpy_hi = data_end;

			// Check if page already mapped (overlapping segments)
			uint64_t existing =
				mm_get_physical_address_from_pml4(pml4, va);
			uint8_t *page_ptr;

			if (existing) {
				page_ptr = (uint8_t *)phys_to_virt(
					layout_page_down(existing));
				if (!mm_map_page_in_address_space(
					    pml4, va,
					    layout_page_down(existing), flags))
					return -12;
			} else {
				uint64_t phys = mm_allocate_physical_page();
				if (!phys)
					return -11;
				mm_memset(phys_to_virt(phys), 0, PAGE_SIZE);
				if (!mm_map_page_in_address_space(
					    pml4, va, phys, flags)) {
					mm_free_physical_page(phys);
					return -12;
				}
				page_ptr = (uint8_t *)phys_to_virt(phys);
			}

			if (cpy_lo < cpy_hi) {
				uint64_t dst_off = cpy_lo - va;
				uint64_t file_off =
					ph->p_offset + (cpy_lo - seg_vaddr);
				uint64_t len = cpy_hi - cpy_lo;
				if (file_off + len <= elf_size &&
				    elf_image_read(file, file_off,
						   page_ptr + dst_off,
						   len) != 0)
					return -13;
			}
		}

		/* Demand paging: a page with NO file bytes is pure BSS — left
		 * unmapped, and recorded for the fault handler to zero-fill on
		 * first touch.  A 67 MB BSS then costs nothing until actually
		 * used.  (A segment that is all BSS may begin in the page the
		 * one before ends in: that page is there already.) */
		int n = result->num_lazy_regions;

		if (!ph->p_filesz && n &&
		    result->lazy_regions[n - 1].start +
				    result->lazy_regions[n - 1].length >
			    file_end)
			file_end = result->lazy_regions[n - 1].start +
				   result->lazy_regions[n - 1].length;
		if (vaddr_end > file_end) {
			rc = elf_add_region(result, file_end, vaddr_end, rprot,
					    0, 0);
			if (rc)
				return rc;
		}
	}

	// phdr_addr fallback
	if (result->phdr_addr == 0 && result->load_base != ~0ULL)
		result->phdr_addr = result->load_base + ehdr->e_phoff;

	result->entry_point = ehdr->e_entry + base_offset;
	if (!user_range_valid(result->entry_point, 1))
		return -10; /* entry point outside user range */
	/* What lies in mmap's area has no room behind it to grow: its heap
	 * begins where a program would. */
	result->brk_start = result->is_dynamic && !result->has_interp ?
				    l->pie_base :
				    layout_page_up(result->load_end);
	result->brk_start += l->heap_offset;
	return 0;
}

/* Demand-paged ELF load: reads ONLY the ehdr + program headers from the
 * file.  Non-writable segments become file-backed lazy regions (recorded
 * in result->lazy_regions with the given file_idx tag) and are paged in
 * on first touch; writable .data is read eagerly; BSS stays lazy-anon.
 * The caller owns `file` and must keep it open until the lazy regions
 * have been registered on the task (registration takes its own refs). */
int elf_load_user_file(vfs_file_t *file, uint64_t *pml4,
		       const struct user_layout *l, int file_idx,
		       const elf_load_result_t *beside,
		       elf_load_result_t *result)
{
	if (!file || !pml4 || !result)
		return -1;
	size_t sz = vfs_size(file);
	/* Read-only segments are paged in from the file on first touch, so the
	 * file's size costs no memory here; the bound only rejects nonsense.
	 * It was 64 MB, which refused large programs outright -- a browser's
	 * executable is several hundred. */
	if (sz < sizeof(Elf64_Ehdr) || sz > ELF_MAX_FILE_SIZE)
		return -2;

	Elf64_Ehdr ehdr;
	if (elf_image_read(file, 0, &ehdr, sizeof(ehdr)) != 0)
		return -3;
	int rc = elf_validate(&ehdr, sz); /* dereferences ehdr fields only */
	if (rc != 0)
		return rc;
	if (ehdr.e_phentsize != sizeof(Elf64_Phdr) || ehdr.e_phnum > 64)
		return -4;

	size_t phbytes = (size_t)ehdr.e_phnum * ehdr.e_phentsize;
	Elf64_Phdr *phdrs = (Elf64_Phdr *)kalloc(phbytes);
	if (!phdrs)
		return -5;
	if (elf_image_read(file, ehdr.e_phoff, phdrs, phbytes) != 0) {
		kfree(phdrs);
		return -6;
	}

	rc = elf_load_segments_ex(&ehdr, phdrs, file, sz, pml4, l, file_idx,
				  beside, result);
	kfree(phdrs);
	return rc;
}

// ============================================================================
// INTERPRETER LOADING
// ============================================================================

static int elf_load_interp(const char *path, uint64_t *pml4,
			   const struct user_layout *l, uint64_t *out_entry,
			   uint64_t *out_base, elf_load_result_t *main_result)
{
	vfs_file_t *file = NULL;
	int ret = vfs_open(path, 0, &file);
	if (ret != 0 || !file) {
		kprintf("elf: cannot open interp '%s' (err %d)\n", path, ret);
		return -1;
	}

	elf_load_result_t ir;
	mm_memset(&ir, 0, sizeof(ir));
	/* Demand-paged: only ehdr+phdrs are read; the interpreter's text is
	 * registered as file-backed lazy regions tagged file_idx 2. */
	ret = elf_load_user_file(file, pml4, l, 2, main_result, &ir);
	if (ret != 0) {
		vfs_close(file);
		return ret;
	}
	if (!ir.is_dynamic) {
		vfs_close(file);
		return -5;
	}

	/* Propagate the interpreter's lazy regions (file-backed text +
	 * anon BSS) into the main result.  Ownership of the open interp
	 * file transfers to main_result->backing[1]; the caller closes it
	 * after registering the regions (registration takes its own refs). */
	if (main_result) {
		for (int i = 0; i < ir.num_lazy_regions; i++) {
			if (main_result->num_lazy_regions >=
			    ELF_MAX_LAZY_REGIONS) {
				/* Dropping a FILE region would leave interp
				 * text unmapped and unfixable — fail hard. */
				WARN_ON(1);
				vfs_close(file);
				return -6;
			}
			main_result->lazy_regions
				[main_result->num_lazy_regions++] =
				ir.lazy_regions[i];
		}
		main_result->backing[1] = file;
	} else {
		/* No result to carry the lazy regions — the interp's demand-
		 * paged text could never be registered or paged in. */
		vfs_close(file);
		return -7;
	}

	*out_entry = ir.entry_point;
	*out_base = ir.bias;
	return 0;
}

// ============================================================================
// STACK BUILDER  (argc, argv, envp, auxv)
// ============================================================================

static size_t elf_strlen(const char *s)
{
	size_t n = 0;
	while (s[n])
		n++;
	return n;
}

/* `newcred' is the credential set the image being loaded will actually run
 * with.  It is passed in rather than read from the current task because a
 * set-id exec has not committed its transition yet at this point: the ids are
 * only applied once the image has been replaced successfully, so that a failed
 * exec cannot leave a process privileged in its old image.  Reading the task
 * here would therefore describe the CALLER, not the program -- which is how
 * AT_SECURE came to be reported as 0 for every setuid exec.  NULL means "no
 * transition pending", i.e. the current task's credentials are the answer. */
/* Copy `len' bytes to `va' in the address space `pml4', whose pages there
 * are mapped (the new stack's eager part): page by page through the direct
 * map.  0, or -1 for a page that is not there. */
static int elf_stack_put(uint64_t *pml4, uint64_t va, const void *src,
			 size_t len)
{
	const uint8_t *s = (const uint8_t *)src;

	while (len) {
		uint64_t page = va & ~(uint64_t)(PAGE_SIZE - 1);
		size_t off = (size_t)(va - page);
		size_t n = PAGE_SIZE - off;
		uint64_t phys;

		if (n > len)
			n = len;
		phys = mm_get_physical_address_from_pml4(pml4, page);
		if (!phys)
			return -1;
		mm_memcpy((uint8_t *)phys_to_virt(phys & ~(uint64_t)(PAGE_SIZE - 1)) +
				  off,
			  s, n);
		va += n;
		s += n;
		len -= n;
	}
	return 0;
}

/* Where the parts of one exec's image go, and what else of it is random: all
 * from one draw. */
struct exec_place {
	struct user_layout l;
	uint64_t canary; /* the first stack protector value, at %fs:0x28 */
	uint64_t at_random[2]; /* AT_RANDOM's bytes */
};

int g_randomize_va_space = 2;
int g_mmap_rnd_bits = LAYOUT_RND_BITS_DEFAULT;

static void exec_place_draw(struct exec_place *p, task_t *t, uint32_t persona)
{
	uint64_t rnd[LAYOUT_RND_WORDS + 3] = { 0 };
	int how = __atomic_load_n(&g_randomize_va_space, __ATOMIC_RELAXED);
	int bits = __atomic_load_n(&g_mmap_rnd_bits, __ATOMIC_RELAXED);
	uint64_t limit = t ? t->rlim[RLIMIT_STACK].rlim_cur : RLIM64_INFINITY;
	unsigned what = 0;

	random_get_bytes(rnd, sizeof(rnd), 0);
	if (how > 0 && !(persona & ADDR_NO_RANDOMIZE))
		what = how > 1 ? LAYOUT_RANDOM | LAYOUT_RANDOM_HEAP :
				 LAYOUT_RANDOM;
	layout_compute(&p->l, rnd, what, (unsigned)bits,
		       layout_stack_size(limit, limit == RLIM64_INFINITY));
	p->canary = rnd[LAYOUT_RND_WORDS] & ~0xFFULL; /* (a string ends there) */
	p->at_random[0] = rnd[LAYOUT_RND_WORDS + 1];
	p->at_random[1] = rnd[LAYOUT_RND_WORDS + 2];
}

static uint64_t elf_setup_stack(uint64_t *pml4, const struct exec_place *p,
				char *const argv[], char *const envp[],
				elf_load_result_t *mr, uint64_t interp_base,
				const cred_t *newcred)
{
	const uint64_t stack_top = p->l.stack_top;
	const uint64_t stack_size = p->l.stack_size;

	BUG_ON(pml4 == NULL || mr == NULL);
	/* Only the top of the stack is mapped here; the caller registers it
	 * all as a lazy zero-fill region once the task has a region table
	 * (see USER_STACK_SIZE in memory.h for why the stack is bigger than
	 * what is worth mapping up front). */
	if (!mm_map_user_stack(pml4, stack_top,
			       stack_size > USER_STACK_EAGER_SIZE ?
				       USER_STACK_EAGER_SIZE : stack_size))
		return 0;

	size_t argc = 0;
	if (argv)
		while (argv[argc])
			argc++;
	size_t envc = 0;
	if (envp)
		while (envp[envc])
			envc++;
	/* (execve bounds both: EXEC_ARG_COUNT_MAX, EXEC_ARG_MAX, elf.h) */
	if (argc + envc > EXEC_ARG_COUNT_MAX + 16)
		return 0;

	// Auxiliary vector entries
	typedef struct {
		uint64_t t, v;
	} ax_t;
	ax_t ax[24];
	int ac = 0;
	ax[ac].t = AT_PHDR;
	ax[ac].v = mr->phdr_addr;
	ac++;
	ax[ac].t = AT_PHENT;
	ax[ac].v = mr->phentsize;
	ac++;
	ax[ac].t = AT_PHNUM;
	ax[ac].v = mr->phnum;
	ac++;
	ax[ac].t = AT_PAGESZ;
	ax[ac].v = PAGE_SIZE;
	ac++;
	ax[ac].t = AT_ENTRY;
	ax[ac].v = mr->entry_point;
	ac++;
	ax[ac].t = AT_BASE;
	ax[ac].v = interp_base;
	ac++;
	/* The credentials the new image starts with.  Reported truthfully rather
	 * than as zeroes: AT_SECURE is how a loader is told that this exec
	 * crossed a privilege boundary and that it must ignore anything the
	 * caller could have planted in the environment.  Our own loader takes
	 * no library path from the environment at all, so nothing depends on
	 * this today -- but a loader that grew one and trusted a hardcoded
	 * "not secure" here would hand root to any user with a setuid binary
	 * to point it at, and nothing about that would be visible from the
	 * loader's side. */
	{
		task_t *cur = sched_current();
		const cred_t *cc = newcred ? newcred : (cur ? &cur->cred : NULL);
		uint32_t uid = cc ? cc->uid : 0;
		uint32_t euid = cc ? cc->euid : 0;
		uint32_t gid = cc ? cc->gid : 0;
		uint32_t egid = cc ? cc->egid : 0;

		ax[ac].t = AT_UID;
		ax[ac].v = uid;
		ac++;
		ax[ac].t = AT_EUID;
		ax[ac].v = euid;
		ac++;
		ax[ac].t = AT_GID;
		ax[ac].v = gid;
		ac++;
		ax[ac].t = AT_EGID;
		ax[ac].v = egid;
		ac++;
		ax[ac].t = AT_SECURE;
		ax[ac].v = (uid != euid || gid != egid) ? 1 : 0;
		ac++;
	}
	/* Facts about the machine and the kernel that a runtime asks
	 * getauxval() for rather than probing: the CPUID feature word, the
	 * tick rate times() counts in, the platform name. */
	{
		uint32_t a, b, c, d;
		__asm__ volatile("cpuid"
				 : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
				 : "a"(1), "c"(0));
		ax[ac].t = AT_HWCAP;
		ax[ac].v = d;
		ac++;
		/* HWCAP2 bit 1: FSGSBASE usable from user mode. */
		ax[ac].t = AT_HWCAP2;
		ax[ac].v = (g_cpu_features_ext & CPU_FEATURE_FSGSBASE) ? 2 : 0;
		ac++;
		ax[ac].t = AT_CLKTCK;
		ax[ac].v = timer_get_frequency();
		ac++;
	}
	/* The vDSO's image, recorded in the address space by the caller
	 * (vdso_map()): it follows the vvar page. */
	if (vdso_available()) {
		ax[ac].t = AT_SYSINFO_EHDR;
		ax[ac].v = p->l.vdso + PAGE_SIZE;
		ac++;
	}
	/* Three entries whose values are addresses of strings/bytes placed
	 * on the stack below; filled in once those addresses are known. */
	int ac_platform = ac++;
	int ac_random = ac++;
	int ac_execfn = ac++;
	ax[ac].t = AT_NULL;
	ax[ac].v = 0;
	ac++;

	static const char platform_str[] = "x86_64";
	const char *execfn = (argc > 0 && argv[0]) ? argv[0] : "";

	// Total string space
	size_t str_total = 0;
	for (size_t i = 0; i < argc; i++)
		str_total += elf_strlen(argv[i]) + 1;
	for (size_t i = 0; i < envc; i++)
		str_total += elf_strlen(envp[i]) + 1;
	str_total += sizeof(platform_str) + sizeof(p->at_random) +
		     elf_strlen(execfn) + 1;

	// Pointers area: argc + argv[] + NULL + envp[] + NULL + auxv
	size_t ptrs = 8 + (argc + 1) * 8 + (envc + 1) * 8 + (size_t)ac * 16;

	/* The block -- strings at the top, packed downward in the order
	 * below, a random distance under them the pointers, 16-byte aligned,
	 * so that the first stack frame's place in its page is not known
	 * either -- is written
	 * straight into the new stack's pages, which are mapped (the eager
	 * part, USER_STACK_EAGER_SIZE) and zeroed: no copy of it is built in
	 * the kernel, whatever its size. */
	uint64_t mapped = stack_size > USER_STACK_EAGER_SIZE ?
				  USER_STACK_EAGER_SIZE :
				  stack_size;
	uint64_t sv = stack_top - str_total; /* lowest string byte */
	uint64_t sp_va = (sv - p->l.sp_offset - ptrs) & ~15ULL;
	if (str_total + ptrs > EXEC_STACK_BLOCK_MAX ||
	    stack_top - sp_va + PAGE_SIZE > mapped)
		return 0; /* (execve's budgets keep it far below) */

	uint64_t argv_va = sp_va + 8;
	uint64_t envp_va = argv_va + (argc + 1) * 8;
	uint64_t auxv_va = envp_va + (envc + 1) * 8;
	uint64_t w = stack_top; /* strings: from the top downward */
	uint64_t v;

#define STACK_PUT(va, src, len)                                             \
	do {                                                                \
		if (elf_stack_put(pml4, (va), (src), (len)) != 0)           \
			return 0;                                           \
	} while (0)

	for (size_t i = argc; i-- > 0;) {
		size_t l = elf_strlen(argv[i]) + 1;
		w -= l;
		STACK_PUT(w, argv[i], l);
		v = w;
		STACK_PUT(argv_va + i * 8, &v, 8);
	}
	mr->image.arg_start = w;
	mr->image.arg_end = stack_top;
	mr->image.env_end = w;
	for (size_t i = envc; i-- > 0;) {
		size_t l = elf_strlen(envp[i]) + 1;
		w -= l;
		STACK_PUT(w, envp[i], l);
		v = w;
		STACK_PUT(envp_va + i * 8, &v, 8);
	}
	mr->image.env_start = w;
	mr->image.start_stack = sp_va;
	{
		size_t l = elf_strlen(execfn) + 1;
		w -= l;
		STACK_PUT(w, execfn, l);
		ax[ac_execfn].t = AT_EXECFN;
		ax[ac_execfn].v = w;

		w -= sizeof(p->at_random);
		STACK_PUT(w, p->at_random, sizeof(p->at_random));
		ax[ac_random].t = AT_RANDOM;
		ax[ac_random].v = w;

		w -= sizeof(platform_str);
		STACK_PUT(w, platform_str, sizeof(platform_str));
		ax[ac_platform].t = AT_PLATFORM;
		ax[ac_platform].v = w;
	}
	WARN_ON(w != sv);

	v = (uint64_t)argc;
	STACK_PUT(sp_va, &v, 8);
	v = 0;
	STACK_PUT(argv_va + argc * 8, &v, 8); /* argv's NULL */
	STACK_PUT(envp_va + envc * 8, &v, 8); /* envp's NULL */
	/* Remember where the auxiliary vector landed.
	 *
	 * A debugger needs it, and needs it before it can read anything else
	 * usefully.  The executable is position-independent, so every address
	 * in its symbol table is an offset until the debugger knows the bias it
	 * was loaded at; the conventional way to learn that is to compare
	 * AT_ENTRY here against e_entry in the file on disk.  Nothing else in
	 * the process reveals it -- reading the dynamic section to find the
	 * loader's rendezvous would already require knowing the bias.
	 *
	 * Recorded as an address and a length rather than copied: the block
	 * belongs to the process, and ptrace hands it out from here.  In the
	 * result, not on a task: the image is nobody's yet, and may never
	 * be. */
	mr->auxv_addr = auxv_va;
	mr->auxv_len = (uint64_t)ac * 16;
	STACK_PUT(auxv_va, ax, (size_t)ac * 16);
#undef STACK_PUT

	return sp_va;
}

// ============================================================================
// Per-process initial TLS block with hardware-random stack canary
// ============================================================================
//
// GCC -fstack-protector-strong emits `mov %fs:0x28,%rax` to read the canary.
// We map one page into every new process's address space and write a
// hardware-random 64-bit value at offset 0x28 (= fs:0x28).
// The self-pointer at offset 0 satisfies the glibc/musl TCB convention.
// The dynamic linker / libc may later replace this via arch_prctl(ARCH_SET_FS).
//
// The page lies where mmap would put it, and is recorded: the search for free
// addresses believes the region table, and a mapping placed over a page that
// is present and NOT zero would come back from calloc() as cleared memory.
//
static int setup_user_tls_canary(task_t *task, uint64_t canary)
{
	uint64_t va = mmap_find_gap(task, PAGE_SIZE);
	uint64_t phys;

	if (!va || !task_register_lazy_region(task, va, PAGE_SIZE,
					      PROT_READ | PROT_WRITE, NULL, 0))
		return -1;
	phys = mm_allocate_physical_page();
	if (!phys)
		return -1;

	uint8_t *kp = (uint8_t *)phys_to_virt(phys);
	mm_memset(kp, 0, PAGE_SIZE);

	/* TCB self-pointer at offset 0 (required by glibc / musl). */
	*(uint64_t *)(kp + 0x00) = va;

	/* The per-process stack canary. */
	*(uint64_t *)(kp + 0x28) = canary; /* fs:0x28 */

	uint64_t flags =
		PAGE_PRESENT | PAGE_WRITABLE | PAGE_USER | PAGE_NO_EXECUTE;
	if (!mm_map_page_in_address_space(task->pml4, va, phys, flags)) {
		mm_free_physical_page(phys);
		return -1;
	}
	task->fs_base = va;
	return 0;
}

/* Give `t', whose region table is empty, the bookkeeping of the image that was
 * loaded into its page tables: every range of it is recorded, those that are
 * mapped already too.  -1 when there is no memory for that; `t' cannot run
 * then. */
static int elf_commit_image(task_t *t, const elf_load_result_t *lr,
			    const struct exec_place *p)
{
	const struct user_layout *l = &p->l;

	t->brk_start = lr->brk_start;
	t->brk = lr->brk_start;
	t->user_stack_top = l->stack_top;
	t->user_stack_size = l->stack_size;
	t->mmap_base = l->mmap_ceiling;
	t->mmap_ceiling = l->mmap_ceiling;
	t->mmap_low_offset = (uint32_t)l->low_offset;
	t->auxv_addr = lr->auxv_addr;
	t->auxv_len = lr->auxv_len;
	t->image = lr->image;

	/* The executable's and the interpreter's ranges: anonymous BSS
	 * (zero-filled on first touch) and file-backed segments (paged in
	 * from their backing file).  Registration takes its own vfs
	 * references, so the caller releases the loader's after. */
	for (int i = 0; i < lr->num_lazy_regions; i++) {
		vfs_file_t *bf =
			lr->lazy_regions[i].file_idx ?
				lr->backing[lr->lazy_regions[i].file_idx - 1] :
				NULL;
		if (!task_register_lazy_region(t, lr->lazy_regions[i].start,
					       lr->lazy_regions[i].length,
					       lr->lazy_regions[i].prot, bf,
					       lr->lazy_regions[i].file_off))
			return -1;
	}
	/* The stack: its top is mapped, everything below that is growth room,
	 * zero-filled on first touch like BSS.  See USER_STACK_SIZE. */
	if (!task_register_lazy_region(t, l->stack_top - l->stack_size,
				       l->stack_size, PROT_READ | PROT_WRITE,
				       NULL, 0))
		return -1;
	/* The vDSO and its vvar page, announced by AT_SYSINFO_EHDR. */
	if (vdso_available() && vdso_map(t, l->vdso) != 0)
		return -1;
	return setup_user_tls_canary(t, p->canary);
}

// ============================================================================
// PUBLIC: elf_exec  (launch new task)
// ============================================================================

int elf_exec(const char *path, char *const argv[], char *const envp[],
	     task_t **out_task)
{
	might_sleep();
	BUG_ON(out_task == NULL);
	if (!path)
		return -1;

	vfs_file_t *file = NULL;
	int ret = vfs_open(path, 0, &file);
	if (ret || !file) {
		kprintf("elf_exec: open '%s' err %d\n", path, ret);
		return -1;
	}

	uint64_t *pml4 = mm_create_user_address_space();
	if (!pml4) {
		vfs_close(file);
		return -5;
	}

	task_t *cur = sched_current();
	uint32_t persona = cur ? cur->personality : 0;
	struct exec_place place;

	exec_place_draw(&place, cur, persona);

	elf_load_result_t lr;
	mm_memset(&lr, 0, sizeof(lr));
	/* Demand-paged exec: only ehdr+phdrs are read here.  Text/rodata
	 * page in from the file on first touch; the file stays open, owned
	 * by lr.backing[0] until the regions are registered on the task. */
	ret = elf_load_user_file(file, pml4, &place.l, 1, NULL, &lr);
	if (ret) {
		vfs_close(file);
		mm_destroy_address_space(pml4);
		return -6;
	}
	lr.backing[0] = file;

	uint64_t entry = lr.entry_point;
	uint64_t ib = 0;

	if (lr.has_interp) {
		uint64_t ie = 0;
		ret = elf_load_interp(lr.interp_path, pml4, &place.l, &ie, &ib,
				      &lr);
		if (ret) {
			kprintf("elf_exec: interp '%s' err %d\n",
				lr.interp_path, ret);
			vfs_close(lr.backing[0]);
			mm_destroy_address_space(pml4);
			return -6;
		}
		entry = ie;
		lr.interp_base = ib;
		lr.interp_entry = ie;
	}

	/* No set-id transition happens on this path -- it spawns a fresh task
	 * rather than replacing an image -- so the current credentials are
	 * already the ones the program will run with. */
	uint64_t sp = elf_setup_stack(pml4, &place, argv, envp, &lr, ib, NULL);
	if (!sp) {
		for (int b = 0; b < 2; b++)
			if (lr.backing[b])
				vfs_close(lr.backing[b]);
		mm_destroy_address_space(pml4);
		return -7;
	}

	task_t *t = sched_add_user_task((task_entry_t)entry, NULL, pml4, sp, 0);
	if (!t) {
		for (int b = 0; b < 2; b++)
			if (lr.backing[b])
				vfs_close(lr.backing[b]);
		mm_destroy_address_space(pml4);
		return -10;
	}

	t->personality = persona;
	/* All of it, the TLS page's canary at fs:0x28 included, MUST happen
	 * before sched_enqueue_ready: on SMP an AP could pick up the task
	 * immediately after enqueue, run arch_prctl to set
	 * fs_base = &_bootstrap_tls, and then we would overwrite it here —
	 * causing a false stack-protector mismatch on the next context switch.
	 * Without the memory for it, the process is ended before it runs a
	 * step. */
	if (elf_commit_image(t, &lr, &place) != 0)
		sigaddset_k_atomic(&t->signals.pending, SIGKILL);
	for (int b = 0; b < 2; b++)
		if (lr.backing[b])
			vfs_close(lr.backing[b]);

	/* Now safe to make the task runnable: fs_base is fully initialised. */
	sched_enqueue_ready(t);

	if (cur) {
		t->parent = cur;
		sched_add_child(cur, t);
		// Inherit session/group from parent, but only override ctty
		// if parent actually has one (otherwise keep the default from
		// sched_add_user_task which sets tty_get_console)
		t->pgid = cur->pgid;
		t->sid = cur->sid;
		t->login_uid = cur->login_uid;
		t->login_session = cur->login_session;
		if (cur->ctty)
			t->ctty = cur->ctty;
		/* The working directory (only it, not the root
		 * nor the executable) -- a reference to the same string. */
		task_path_set(t, TASK_PATH_CWD,
			      task_path_ref(cur, TASK_PATH_CWD));
	}
	// Set comm from basename of path
	{
		const char *src = path;
		const char *p2 = src;
		while (*p2) {
			if (*p2 == '/')
				src = p2 + 1;
			p2++;
		}
		int ci;
		for (ci = 0; ci < 255 && src[ci]; ci++)
			t->comm[ci] = task_comm_char(src[ci]);
		t->comm[ci] = '\0';
	}
	// Build cmdline from argv (space-separated)
	{
		int pos = 0;
		if (argv) {
			for (int a = 0; argv[a] && pos < 1023; a++) {
				if (a > 0 && pos < 1023)
					t->cmdline[pos++] = ' ';
				for (int c = 0; argv[a][c] && pos < 1023; c++)
					t->cmdline[pos++] = argv[a][c];
			}
		}
		t->cmdline[pos] = '\0';
	}
	// Build environ from envp (space-separated)
	{
		int pos = 0;
		if (envp) {
			for (int a = 0; envp[a] && pos < 2047; a++) {
				if (a > 0 && pos < 2047)
					t->environ[pos++] = ' ';
				for (int c = 0; envp[a][c] && pos < 2047; c++)
					t->environ[pos++] = envp[a][c];
			}
		}
		t->environ[pos] = '\0';
	}

	if (out_task)
		*out_task = t;
	return 0;
}

// ============================================================================
// PUBLIC: elf_exec_replace_file  (execve semantics)
// ============================================================================

uint64_t elf_exec_replace_file(vfs_file_t *file, char *const argv[],
			       char *const envp[], uint64_t *out_stack_ptr,
			       const cred_t *newcred, uint32_t persona)
{
	if (!file)
		return 0;
	task_t *cur = sched_current();
	if (!out_stack_ptr || !cur) {
		vfs_close(file);
		return 0;
	}
	int ret;

	uint64_t *old = cur->pml4;
	uint64_t *pml4 = mm_create_user_address_space();
	if (!pml4) {
		vfs_close(file);
		return 0;
	}

	/* The main thread's stack follows the soft RLIMIT_STACK, which a
	 * process passes on to what it executes. */
	struct exec_place place;

	exec_place_draw(&place, cur, persona);

	elf_load_result_t lr;
	mm_memset(&lr, 0, sizeof(lr));
	/* Demand-paged execve: only ehdr+phdrs are read; text/rodata page
	 * in on first touch (see elf_exec). */
	ret = elf_load_user_file(file, pml4, &place.l, 1, NULL, &lr);
	if (ret) {
		vfs_close(file);
		mm_destroy_address_space(pml4);
		return 0;
	}
	lr.backing[0] = file;

	uint64_t entry = lr.entry_point;
	uint64_t ib = 0;

	if (lr.has_interp) {
		uint64_t ie = 0;
		ret = elf_load_interp(lr.interp_path, pml4, &place.l, &ie, &ib,
				      &lr);
		if (ret) {
			vfs_close(lr.backing[0]);
			mm_destroy_address_space(pml4);
			return 0;
		}
		entry = ie;
		lr.interp_base = ib;
		lr.interp_entry = ie;
	}

	uint64_t sp =
		elf_setup_stack(pml4, &place, argv, envp, &lr, ib, newcred);
	if (!sp) {
		for (int b = 0; b < 2; b++)
			if (lr.backing[b])
				vfs_close(lr.backing[b]);
		mm_destroy_address_space(pml4);
		return 0;
	}

	/* What the process will need for itself once its other threads are
	 * gone -- a descriptor table and a record of its signal handlers not
	 * shared with another process -- taken now, while running out of
	 * memory can still be reported (the de-thread is the point of no
	 * return). */
	files_struct_t *spare_files = NULL;
	sighand_struct_t *spare_sighand = NULL;

	if (cur->files)
		spare_files = files_struct_create();
	if (cur->sighand &&
	    __atomic_load_n(&cur->sighand->refcount, __ATOMIC_SEQ_CST) > 1)
		spare_sighand = sighand_struct_create();
	if ((cur->files && !spare_files) ||
	    (cur->sighand && cur->sighand->refcount > 1 && !spare_sighand)) {
		if (spare_files)
			kfree(spare_files);
		if (spare_sighand)
			kfree(spare_sighand);
		for (int b = 0; b < 2; b++)
			if (lr.backing[b])
				vfs_close(lr.backing[b]);
		mm_destroy_address_space(pml4);
		return 0;
	}

	/* The new image is known to load.  Before anything of the old one is
	 * given up, every other thread of the process goes: killed, and waited
	 * for until none of them is running or using the address space or the
	 * descriptor table (sched_exec_de_thread()).  A thread that is not the
	 * leader comes back as the leader, under the process's pid.
	 *
	 * Whether the address space is a vfork lender's is decided before: the
	 * vfork child is the process's leader, and when an exec in another of
	 * its threads kills it, its exit lets the lender go -- after which
	 * nothing on this side would say the space is not ours to destroy. */
	bool lent = (cur->group_leader ? cur->group_leader : cur)
			    ->vfork_mm_owner != NULL;

	int dt = sched_exec_de_thread(NULL);
	/* Both take their spare, used or not. */
	int fr = dt ? 0 : files_exec_unshare(cur, spare_files);
	int sr = dt ? 0 : sighand_exec_unshare(cur, spare_sighand);
	/* vfork children still running on the old image keep it, and its
	 * bookkeeping, through a husk (vfork_lender_exec()). */
	int hr = (dt || fr || sr) ? 0 : vfork_lender_exec(cur);

	if (dt != 0 || fr != 0 || sr != 0 || hr != 0) {
		/* Killed instead (the process is ending), or -- a table that
		 * came to be shared after the spares above were taken -- out
		 * of memory for the process's own.  The new image goes either
		 * way.  In the second case the other threads are already gone
		 * and the old image cannot go on without them: past this
		 * point there is no way back, the process ends. */
		if (dt != 0) {
			if (spare_files)
				kfree(spare_files);
			if (spare_sighand)
				kfree(spare_sighand);
		} else {
			sigaddset_k_atomic(&cur->signals.pending, SIGKILL);
		}
		for (int b = 0; b < 2; b++)
			if (lr.backing[b])
				vfs_close(lr.backing[b]);
		mm_destroy_address_space(pml4);
		return 0;
	}

	/* set_tid_address()'s word belongs to the old image.  Written, as a
	 * thread exit writes it, only while somebody else can still see that
	 * memory -- the vfork lender -- and dropped either way. */
	if (cur->clear_child_tid) {
		uint64_t ctid = (uint64_t)cur->clear_child_tid;

		if (lent) {
			if (mm_user_addr_mapped(ctid, sizeof(int))) {
				smap_disable();
				*(volatile int *)ctid = 0;
				smap_enable();
			}
			futex_wake_for_task(ctid, 1, cur);
		}
		cur->clear_child_tid = NULL;
	}

	/* Point of no return for a vfork child: from here the new image is
	 * what this process becomes, so it stops being a borrower of its
	 * parent's address space.  The bookkeeping route is cut NOW -- the
	 * region table cleared below and the lazy ranges registered further
	 * down must be this process's own, not the lender's -- but the parent
	 * is not woken until this CPU has actually left its page tables, after
	 * mm_switch_address_space() at the end.  `old' is the lender's and is
	 * left alone.  A failure above this line returned with everything as
	 * it was, and the child carries on in the borrowed space until it
	 * exits (vfork_release() runs from exit_mm_self() then). */
	mm_struct_t *borrowed = NULL;
	/* The tables the old image's shared file mappings are written back
	 * from, below -- whoever goes on to destroy them. */
	uint64_t *old_tables = old;

	if (lent) {
		/* Done with the lender's bookkeeping -- and, if the lender has
		 * gone, the last to use it: its release, from the tables still
		 * held through `borrowed'. */
		vfork_borrow_end(cur, old_tables);
		borrowed = cur->mm;
		cur->mm = NULL;
		old = NULL;
	} else if (cur->mm &&
		   __atomic_load_n(&cur->mm->refcount, __ATOMIC_SEQ_CST) > 1) {
		/* Still held by something besides this, the process's only
		 * thread: not this exec's to take apart.  Leave it to its
		 * last holder, like a borrowed one, and go on with a plain
		 * address space of our own. */
		borrowed = cur->mm;
		cur->mm = NULL;
		old = NULL;
	}

	/* Published under g_task_list_lock (see exit_mm_self): a
	 * sys_getprocinfo walker that read the old root under the lock must
	 * be out of the old tables before they are destroyed below, and the
	 * lock is what orders the two. */
	{
		uint64_t lflags;
		spin_lock_irqsave(&g_task_list_lock, &lflags);
		cur->pml4 = pml4;
		/* And the shared record, if this process has one.
		 *
		 * Any process that has ever created a thread carries an
		 * mm_struct, and it keeps its own copy of the page-table root.
		 * Updating only the task left that copy pointing at the
		 * address space destroyed a few lines below -- so the next
		 * release of the mm_struct handed a long-dead page table to be
		 * taken apart a second time, feeding the page-table pool memory
		 * it had already been given.  Harmless only for as long as
		 * nothing routed an ordinary exit through the mm_struct; the
		 * teardown path does. */
		if (cur->mm)
			cur->mm->pml4 = pml4;
		spin_unlock_irqrestore(&g_task_list_lock, lflags);
	}
	/* Release the mmap_region slots inherited from the parent via
	 * fork+exec: EVERY reference an in-use record holds, through the one
	 * routine munmap() and the exit path use for the same job.
	 *
	 * This used to release only the record's file, by hand.  A record of
	 * a device mapping also holds a reference on the driver object behind
	 * it -- fork's mm_regions_clone_ref() takes one per record so the
	 * child's copy is as good as the parent's -- and that one was never
	 * dropped here.  A browser's UI process maps its GPU buffers and
	 * forks a helper process for every page it opens (its launcher passes
	 * descriptors to the child, which is what makes it fork rather than
	 * vfork); each fork put one more reference on every mapped buffer
	 * and each exec forgot it.  The buffers -- viewport-sized, a fixed
	 * fraction of everything the session allocated -- stayed referenced
	 * by nothing that any process could still close, hundreds of
	 * megabytes of them after an hour, while their pages, handles and
	 * descriptors were all correctly gone.  (kernel/dev/video/gpu/drm
	 * gem_stats: objects-live climbing with handles-held flat.)
	 *
	 * Under the address-space lock, because munmap() releases exactly the
	 * same references while holding it for writing.  Unlocked, the two
	 * could each read the same file out of a slot and each release it:
	 * one reference, dropped twice, and the file destroyed while other
	 * mappings still named it.  That is the general protection fault this
	 * loop was taking, with the allocator's poison where ->ops should be.
	 * mm_region_ref_drop() takes each reference OUT of the slot before
	 * releasing it, so whoever loses the race finds nothing left.
	 *
	 * ONLY an in-use slot owns references.  A slot that is not in use can
	 * still carry stale pointers -- mm_regions_clone() copies the whole
	 * table by value, and fork's incref pass deliberately skips the slots
	 * that are not in use -- so releasing on the pointers alone would
	 * drop references that were never taken. */
	{
		task_t *mm_owner = task_mm_owner(cur);

		mm_write_lock(&mm_owner->mmap_lock);
		for (uint32_t i = 0; i < cur->mmap_hwm; i++) {
			mmap_region_t *r = &cur->mmap_regions[i];

			/* What the old image stored into a shared file
			 * mapping goes to the file (written once the lock
			 * below is released), read from the old tables while
			 * they still exist. */
			if (r->in_use && old_tables)
				mm_region_writeback_queue(old_tables, r,
							  r->start,
							  r->start + r->length);
			if (r->in_use)
				mm_region_ref_drop(r);
			r->file = NULL;
			r->dev_obj = NULL;
			r->lazy = false;
			r->device = false;
			r->in_use = false;
		}
		mm_regions_reset(cur);

		/* The new image's, under the same lock: whoever reads the
		 * table from outside finds the one or the other.  Past the
		 * point of no return: without the memory for the records, the
		 * process ends. */
		cur->personality = persona;
		if (elf_commit_image(cur, &lr, &place) != 0)
			sigaddset_k_atomic(&cur->signals.pending, SIGKILL);
		mm_write_unlock(&mm_owner->mmap_lock);
	}
	for (int b = 0; b < 2; b++)
		if (lr.backing[b])
			vfs_close(lr.backing[b]);

	/* Close ONLY the descriptors marked close-on-exec.  POSIX keeps every
	 * other descriptor open across exec, and programs depend on it: a
	 * shell hands a child an already-open pipe end (process substitution
	 * passes it as /dev/fd/N), a service manager passes listening sockets
	 * down, and so on.  Closing everything >= 3 unconditionally broke all
	 * of that - the child found the descriptor gone (EBADF). */
	unsigned fd_span = task_fd_span(cur);

	for (unsigned i = 3; i < fd_span; i++) {
		vfs_file_t *entry = NULL;
		vfs_file_t **slot;
		uint64_t fdflags;

		if (!(task_get_fd_flags(cur, (unsigned)i) & FD_CLOEXEC))
			continue;
		/* Take the descriptor OUT of the table under the table's lock,
		 * then release it with the lock dropped -- the same order
		 * close() uses, and for the same two reasons.  A sibling thread
		 * closing the same descriptor must not also reach the release
		 * (one reference, freed twice), and releasing can sleep, which
		 * must never happen holding this lock.
		 *
		 * The other threads of the process are gone by now
		 * (sched_exec_de_thread()) and the table is this process's
		 * alone (files_exec_unshare()), but it can still be reached
		 * from outside -- a /proc reader taking a reference through
		 * it -- and that must find each slot either still there or
		 * already empty.
		 *
		 * fd_release_entry() knows what each kind of entry needs, so
		 * the per-kind ladder that used to be written out here -- and
		 * had to be kept in step with every other copy of it -- is gone.
		 */
		fds_lock(cur, &fdflags);
		slot = task_fd_slot(cur, i);
		if (slot) {
			entry = *slot;
			*slot = NULL;
		}
		task_set_fd_flags(cur, i, 0);
		fds_unlock(cur, fdflags);

		if (entry)
			fd_release_entry(entry);
	}

	mm_switch_address_space(pml4);
	if (borrowed) {
		/* The space just left is the lender's (or still held
		 * elsewhere): in use, and not changed by anything here, so
		 * there is nothing to invalidate and nothing to destroy.
		 * Drop this task's reference and let a vfork parent go (a
		 * no-op for anything but a vfork child). */
		mm_struct_put(borrowed);
		vfork_release(cur);
	} else {
		/* The address space being discarded is the one to invalidate,
		 * not the one just loaded -- and only on CPUs that still have
		 * it.  This CPU has already left it on the line above. */
		if (smp_is_enabled() && old)
			smp_tlb_shootdown_mm_sync(virt_to_phys(old));
		else if (smp_is_enabled())
			smp_tlb_shootdown_sync();
		if (old) {
			MM_LEAK_INC(g_as_destroy_exec);
			mm_destroy_address_space(old);
		}
	}

	*out_stack_ptr = sp;
	return entry;
}
