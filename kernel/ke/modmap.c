// LikeOS -- which module does an address belong to?
//
// See modmap.h.  Whatever is read here may be damaged, half built, or freed
// while it is being read: records are copied and checked before they are
// used, every loop has an end, and every pointer is followed by crash_read().
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/io/console.h>
#include <kernel/ke/modmap.h>
#include <kernel/ke/percpu.h>
#include <kernel/ke/sched.h>
#include <kernel/ke/syscall.h>
#include <kernel/ke/vdso.h>
#include <kernel/mm/layout.h>
#include <kernel/mm/memory.h>
#include <kernel/mm/regions.h>
#include <kernel/mm/reserve.h>
#include <kernel/mm/rwsem.h>
#include <kernel/mm/vmalloc.h>

extern const uint8_t __notes_start[], __notes_end[];
extern const uint8_t vdso_image_start[], vdso_image_end[];

#define KERNEL_HALF 0xFFFF800000000000ULL

/* Records on the way from an address to the beginning of its file. */
#define MODULE_REGIONS_MAX 64
/* Program headers and notes that are looked at. */
#define ELF_PHDRS_MAX 64
#define ELF_NOTES_MAX 32
#define ELF_NOTE_BYTES_MAX 65536

/* ---- reading memory ---- */

#define NO_PAGE (~0ULL)

/* The physical address behind a virtual one; *left: bytes up to the end of
 * the page. */
static __no_stack_protector uint64_t crash_translate(uint64_t root,
						     uint64_t addr,
						     uint64_t *left)
{
	uint64_t table = root & PTE_ADDR_MASK;

	/* not an address at all */
	if ((uint64_t)((int64_t)(addr << 16) >> 16) != addr)
		return NO_PAGE;
	for (int shift = 39; shift >= 12; shift -= 9) {
		uint64_t mask = (1ULL << shift) - 1;
		uint64_t e;

		if (!is_phys_in_direct_map(table + PAGE_SIZE - 1))
			return NO_PAGE;
		e = ((const volatile uint64_t *)
			     phys_to_virt(table))[(addr >> shift) & 511];
		if (!(e & PAGE_PRESENT))
			return NO_PAGE;
		if (shift == 12 || (shift < 39 && (e & PAGE_SIZE_FLAG))) {
			/* Reading a device can do anything. */
			if (e & (PAGE_DEVICE | PAGE_CACHE_DISABLE))
				return NO_PAGE;
			if (shift == 12 && (e & PAGE_PROT_NONE))
				return NO_PAGE;
			*left = mask + 1 - (addr & mask);
			return (e & PTE_ADDR_MASK & ~mask) | (addr & mask);
		}
		table = e & PTE_ADDR_MASK;
	}
	return NO_PAGE;
}

__no_stack_protector int crash_read(uint64_t root, uint64_t addr, void *to,
				    size_t len)
{
	uint8_t *out = to;

	if (!root)
		__asm__ volatile("mov %%cr3, %0" : "=r"(root));
	if (addr + len < addr)
		return 0;
	while (len) {
		uint64_t left, phys = crash_translate(root, addr, &left);
		const volatile uint8_t *from;

		if (phys == NO_PAGE)
			return 0;
		if (left > len)
			left = len;
		if (!is_phys_in_direct_map(phys + left - 1))
			return 0;
		from = phys_to_virt(phys);
		for (uint64_t i = 0; i < left; i++)
			out[i] = from[i];
		out += left;
		addr += left;
		len -= left;
	}
	return 1;
}

/* ---- the text of a module ---- */

static void put_char(char *buf, size_t size, size_t *n, char c)
{
	if (*n + 1 < size)
		buf[(*n)++] = c;
}

/* What came from memory that may hold anything is not sent to a terminal as
 * it is. */
static char printable(char c)
{
	return c >= ' ' && c < 0x7f ? c : '?';
}

/* The end of a string in the kernel's memory, as much as fits. */
static int read_path(uint64_t addr, char *to, size_t size)
{
	size_t n = 0, skipped = 0;
	char c;

	for (;; n++) {
		if (n + skipped >= 4096 || !crash_read(0, addr + n + skipped,
						       &c, 1))
			return 0;
		if (!c)
			break;
		if (n == size - 1) {
			/* half of it makes room, so this is not done often */
			size_t half = size / 2;

			for (size_t i = half; i < n; i++)
				to[i - half] = to[i];
			skipped += half;
			n -= half;
		}
		to[n] = printable(c);
	}
	to[n] = '\0';
	if (skipped && n > 3)
		to[0] = to[1] = to[2] = '.';
	return n != 0;
}

static void set_path(struct modmap *m, const char *text)
{
	size_t n = 0;

	while (*text)
		put_char(m->path, sizeof(m->path), &n, printable(*text++));
	m->path[n] = '\0';
}

const char *modmap_name(const struct modmap *m)
{
	const char *name = m->path;

	for (const char *p = m->path; *p; p++)
		if (*p == '/' && p[1])
			name = p + 1;
	return name;
}

int modmap_text(char *buf, size_t size, const struct modmap *m, uint64_t addr)
{
	int n;

	if (m->bias_known)
		n = ksnprintf(buf, size, "%s+0x%llx", modmap_name(m),
			      (unsigned long long)(addr - m->bias));
	else
		n = ksnprintf(buf, size, "%s@0x%llx", modmap_name(m),
			      (unsigned long long)(addr - m->map_start +
						   m->map_offset));
	return n;
}

const char *modmap_id_text(char *buf, const struct modmap *m,
			   unsigned int digits)
{
	unsigned int n = 0;

	if (!m->id_len)
		return "unknown";
	for (; n < 2u * m->id_len && (!digits || n < digits); n++)
		buf[n] = "0123456789abcdef"[m->id[n / 2] >> (n & 1 ? 0 : 4) &
					    15];
	buf[n] = '\0';
	return buf;
}

/* ---- ELF ---- */

struct elf_header {
	uint8_t ident[16];
	uint16_t type;
	uint16_t machine;
	uint32_t version;
	uint64_t entry;
	uint64_t phoff;
	uint64_t shoff;
	uint32_t flags;
	uint16_t ehsize;
	uint16_t phentsize;
	uint16_t phnum;
	uint16_t shentsize;
	uint16_t shnum;
	uint16_t shstrndx;
};

struct elf_phdr {
	uint32_t type;
	uint32_t flags;
	uint64_t offset;
	uint64_t vaddr;
	uint64_t paddr;
	uint64_t filesz;
	uint64_t memsz;
	uint64_t align;
};

struct elf_note {
	uint32_t namesz;
	uint32_t descsz;
	uint32_t type;
	char name[4]; /* of the one that is wanted */
};

#define ELF_PT_LOAD 1
#define ELF_PT_NOTE 4
#define ELF_NOTE_BUILD_ID 3

/* What a file says about its own addresses is the word of whoever wrote it: a
 * process gets no answer from it about memory that is not its own. */
static int read_module(uint64_t root, uint64_t addr, void *to, size_t len)
{
	if (root && (addr >= TASK_SIZE || len > TASK_SIZE - addr))
		return 0;
	return crash_read(root, addr, to, len);
}

/* Finds the build ID in `len' bytes of notes.  `root' as for crash_read(). */
static void find_build_id(struct modmap *m, uint64_t root, uint64_t at,
			  uint64_t len)
{
	struct elf_note note;
	uint64_t end = at + len;

	if (len > ELF_NOTE_BYTES_MAX || end < at)
		return;
	for (int i = 0; i < ELF_NOTES_MAX && end - at >= sizeof(note); i++) {
		uint64_t desc, next;

		if (!read_module(root, at, &note, sizeof(note)))
			return;
		/* two 32-bit numbers and a pad: no sum here overflows */
		desc = at + 12 + (((uint64_t)note.namesz + 3) & ~3ULL);
		next = desc + (((uint64_t)note.descsz + 3) & ~3ULL);
		if (desc + note.descsz > end)
			return;
		if (note.type == ELF_NOTE_BUILD_ID && note.namesz == 4 &&
		    note.name[0] == 'G' && note.name[1] == 'N' &&
		    note.name[2] == 'U' && !note.name[3] && note.descsz &&
		    note.descsz <= MODMAP_ID_MAX) {
			if (read_module(root, desc, m->id, note.descsz))
				m->id_len = (uint8_t)note.descsz;
			return;
		}
		if (next > end)
			return;
		at = next;
	}
}

/* The file's own header, mapped at m->start: how it was moved, how far it
 * reaches and its build ID.  Leaves *m as it is when there is no header of
 * ours, or no page. */
static void read_elf(struct modmap *m, uint64_t root)
{
	struct elf_header h;
	struct elf_phdr p;
	uint64_t top = 0;
	int moved = 0;

	if (!read_module(root, m->start, &h, sizeof(h)) ||
	    h.ident[0] != 0x7f || h.ident[1] != 'E' || h.ident[2] != 'L' ||
	    h.ident[3] != 'F' || h.ident[4] != 2 || h.ident[5] != 1 ||
	    h.phentsize != sizeof(p) || h.phnum > ELF_PHDRS_MAX ||
	    h.phoff > ELF_NOTE_BYTES_MAX)
		return;
	/* The segment with the beginning of the file, then the others. */
	for (int i = 0; i < h.phnum; i++) {
		if (!read_module(root, m->start + h.phoff + i * sizeof(p), &p,
				 sizeof(p)))
			return;
		if (p.type != ELF_PT_LOAD)
			continue;
		if (!moved) {
			if (p.offset >= PAGE_SIZE)
				return;
			m->bias = m->start + p.offset - p.vaddr;
			moved = 1;
		}
		if (p.flags & 1)
			m->code = 1;
		if (p.vaddr + p.memsz > top && p.vaddr + p.memsz >= p.vaddr)
			top = p.vaddr + p.memsz;
	}
	if (!moved)
		return;
	top = m->bias + ((top + PAGE_SIZE - 1) & ~(uint64_t)(PAGE_SIZE - 1));
	if (top > m->end && top <= TASK_SIZE)
		m->end = top;
	for (int i = 0; i < h.phnum && !m->id_len; i++) {
		if (!read_module(root, m->start + h.phoff + i * sizeof(p), &p,
				 sizeof(p)))
			return;
		if (p.type == ELF_PT_NOTE)
			find_build_id(m, root, m->bias + p.vaddr, p.filesz);
	}
}

/* ---- the kernel ---- */

static void kernel_module(struct modmap *m)
{
	uint8_t *note = (uint8_t *)__notes_start;
	uint64_t len = (uint64_t)__notes_end - (uint64_t)__notes_start;

	m->kind = MODMAP_KERNEL;
	m->code = m->bias_known = 1;
	m->start = m->map_start = (uint64_t)kernel_text_start;
	m->end = m->map_end = (uint64_t)kernel_end;
	/* Subtracted when it runs: the linker cannot, the boot loader moves
	 * the image later. */
	m->bias = m->start;
	__asm__("" : "+m"(m->bias));
	m->bias -= KERNEL_LINK_BASE;
	set_path(m, "kernel");
	/* One note, made by the linker; no page tables are needed for it. */
	if (len >= 16 && len - 16 <= MODMAP_ID_MAX) {
		m->id_len = (uint8_t)(len - 16);
		for (unsigned int i = 0; i < m->id_len; i++)
			m->id[i] = note[16 + i];
	}
}

/* Code beside the image.  Changed under the lock and read without it: `seq'
 * is odd while a slot is written, and has moved on when it was. */
struct modmap_slot {
	uint32_t seq;
	uint8_t id_len;
	uint8_t id[MODMAP_ID_MAX];
	uint64_t start; /* 0: free */
	uint64_t end;
	uint64_t bias;
	char name[56];
};

static struct modmap_slot modmap_slots[MODMAP_SLOTS];
static spinlock_t modmap_slot_lock = SPINLOCK_INIT("modmap");

static void slot_write(struct modmap_slot *s, const struct modmap_slot *v)
{
	uint32_t seq = s->seq;

	__atomic_store_n(&s->seq, seq + 1, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	s->id_len = v->id_len;
	for (int i = 0; i < MODMAP_ID_MAX; i++)
		s->id[i] = v->id[i];
	s->end = v->end;
	s->bias = v->bias;
	for (size_t i = 0; i < sizeof(s->name); i++)
		s->name[i] = v->name[i];
	s->start = v->start;
	__atomic_store_n(&s->seq, seq + 2, __ATOMIC_RELEASE);
}

static uint64_t modules_base = MODULE_RANGE_BASE + PAGE_SIZE;

void modmap_init(void)
{
	modules_base = MODULE_RANGE_BASE +
		       (1 + vmalloc_random() % 1024) * PAGE_SIZE;
}

uint64_t modmap_modules(void)
{
	return modules_base;
}

int modmap_add(const char *name, uint64_t start, uint64_t bytes, uint64_t bias,
	       const uint8_t *id, unsigned int id_len)
{
	struct modmap_slot v = { .start = start, .end = start + bytes,
				 .bias = bias };
	uint64_t flags;
	size_t n = 0;
	int r = -1;

	if (start < KERNEL_HALF || !bytes || start + bytes < start ||
	    id_len > MODMAP_ID_MAX)
		return -1;
	while (*name)
		put_char(v.name, sizeof(v.name), &n, *name++);
	for (unsigned int i = 0; i < id_len; i++)
		v.id[i] = id[i];
	v.id_len = (uint8_t)id_len;
	spin_lock_irqsave(&modmap_slot_lock, &flags);
	for (int i = 0; i < MODMAP_SLOTS; i++) {
		if (modmap_slots[i].start)
			continue;
		slot_write(&modmap_slots[i], &v);
		r = 0;
		break;
	}
	spin_unlock_irqrestore(&modmap_slot_lock, flags);
	return r;
}

void modmap_remove(uint64_t start)
{
	static const struct modmap_slot none;
	uint64_t flags;

	spin_lock_irqsave(&modmap_slot_lock, &flags);
	for (int i = 0; i < MODMAP_SLOTS; i++)
		if (start && modmap_slots[i].start == start)
			slot_write(&modmap_slots[i], &none);
	spin_unlock_irqrestore(&modmap_slot_lock, flags);
}

static int slot_module(uint64_t addr, struct modmap *m)
{
	for (int i = 0; i < MODMAP_SLOTS; i++) {
		const struct modmap_slot *s = &modmap_slots[i];
		uint32_t seq = __atomic_load_n(&s->seq, __ATOMIC_ACQUIRE);

		if ((seq & 1) || !s->start || addr < s->start ||
		    addr >= s->end)
			continue;
		m->kind = MODMAP_SLOT;
		m->code = m->bias_known = 1;
		m->start = m->map_start = s->start;
		m->end = m->map_end = s->end;
		m->bias = s->bias;
		m->id_len = s->id_len;
		for (int k = 0; k < MODMAP_ID_MAX; k++)
			m->id[k] = s->id[k];
		for (size_t k = 0; k < sizeof(s->name); k++)
			m->path[k] = s->name[k];
		m->path[sizeof(s->name) - 1] = '\0';
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&s->seq, __ATOMIC_RELAXED) == seq)
			return 1;
		mm_memset(m, 0, sizeof(*m));
	}
	return 0;
}

/* ---- the region table of a process ---- */

struct region_walk {
	task_t *mm;
	uint64_t root; /* of its page tables, physical */
	uint64_t slots; /* where slot 1 is */
	uint32_t capacity;
	uint16_t top;
	bool locked;
	uint32_t searches; /* so many so far */
};

/* As much of a record as a search needs. */
struct region_node {
	uint64_t start;
	uint64_t length;
	uint16_t left;
	uint16_t right;
};
_Static_assert(__builtin_offsetof(mmap_region_t, length) == 8 &&
		       __builtin_offsetof(mmap_region_t, t_left) == 16 &&
		       __builtin_offsetof(mmap_region_t, t_right) == 18,
	       "struct region_node is the beginning of mmap_region_t");

uint64_t modmap_root(struct task *t)
{
	return t && t->pml4 ? virt_to_phys(t->pml4) : 0;
}

static int walk_begin(struct region_walk *w, task_t *t)
{
	w->mm = task_mm_owner(t);
	w->root = modmap_root(t);
	w->locked = false;
	w->searches = 0;
	if (!w->mm || !w->root)
		return 0;
	/* The semaphore is made for code that could sleep.  Anywhere else
	 * even its spinlock may be this processor's own; and one that is
	 * taken now is not waited for. */
	if (!irqs_disabled() && !in_interrupt() &&
	    !w->mm->mmap_lock.lock.locked)
		w->locked = mm_read_trylock(&w->mm->mmap_lock);
	w->slots = (uint64_t)__atomic_load_n(&w->mm->mmap_regions,
					     __ATOMIC_RELAXED);
	w->capacity = w->mm->mmap_capacity;
	w->top = w->mm->mmap_tree.root;
	return w->slots != 0;
}

static void walk_end(struct region_walk *w)
{
	if (w->locked)
		mm_read_unlock(&w->mm->mmap_lock);
}

static uint64_t slot_address(const struct region_walk *w, uint32_t ref)
{
	return w->slots + (uint64_t)(ref - 1) * sizeof(mmap_region_t);
}

/* below: the highest record that begins below `addr', else the lowest one
 * that ends above it.  A copy of it goes to *r. */
static int region_search(struct region_walk *w, uint64_t addr, int below,
			 mmap_region_t *r)
{
	uint32_t at = w->top, best = 0;
	struct region_node n;

	w->searches++;
	for (int depth = 0; at && depth < MM_REGION_DEPTH; depth++) {
		int hit;

		if (at > w->capacity ||
		    !crash_read(0, slot_address(w, at), &n, sizeof(n)))
			break;
		hit = below ? n.start < addr : n.start + n.length > addr;
		if (hit)
			best = at;
		at = hit == below ? n.right : n.left;
	}
	if (!best || !crash_read(0, slot_address(w, best), r, sizeof(*r)))
		return 0;
	/* freed or changed in the meantime? */
	return r->in_use && r->length && r->start + r->length > r->start &&
	       r->start + r->length <= TASK_SIZE + PAGE_SIZE &&
	       (below ? r->start < addr : r->start + r->length > addr);
}

/* Memory without a file or a device behind it: the rest of a library's data,
 * or what the loader keeps clear between two segments. */
static bool region_plain(const mmap_region_t *r)
{
	return !r->file && !r->device;
}

/* The whole module that `r' is a mapping of. */
static void file_module(struct region_walk *w, const mmap_region_t *r,
			struct modmap *m)
{
	const void *path_at = NULL;
	mmap_region_t near;
	uint64_t at, offset;

	m->kind = MODMAP_FILE;
	m->code = (r->prot & PROT_EXEC) != 0;
	m->start = r->start;
	m->end = mm_region_end(r);

	/* Down to where the file begins, and up to its last segment.  The
	 * segments of a file lie in its order. */
	offset = r->offset;
	at = r->start;
	for (int n = 0; n < MODULE_REGIONS_MAX; n++) {
		if (!region_search(w, at, 1, &near))
			break;
		if (near.file == r->file && near.offset <= offset) {
			m->start = near.start;
			offset = near.offset;
			m->code |= (near.prot & PROT_EXEC) != 0;
		} else if (!region_plain(&near)) {
			break;
		}
		at = near.start;
	}
	m->bias_known = offset == 0;
	offset = r->offset;
	at = m->end;
	for (int n = 0; n < MODULE_REGIONS_MAX; n++) {
		if (!region_search(w, at, 0, &near))
			break;
		if (near.file == r->file && near.offset >= offset) {
			m->end = mm_region_end(&near);
			offset = near.offset;
			m->code |= (near.prot & PROT_EXEC) != 0;
		} else if (!region_plain(&near)) {
			break;
		}
		at = mm_region_end(&near);
	}

	if (!crash_read(0,
			(uint64_t)r->file +
				__builtin_offsetof(vfs_file_t, at_path),
			&path_at, sizeof(path_at)) ||
	    !path_at ||
	    !read_path((uint64_t)path_at, m->path, sizeof(m->path)) ||
	    /* Without the lock the mapping may be gone by now, and with it the
	     * file and its name: those bytes were somebody else's then. */
	    (!w->locked &&
	     (!region_search(w, r->start, 0, &near) || near.file != r->file ||
	      near.start != r->start)))
		set_path(m, "[file]");
	if (!m->bias_known)
		return;
	/* right for every file whose first segment is linked for 0 */
	m->bias = m->start;
	read_elf(m, w->root);
}

static void vdso_module(const mmap_region_t *r, struct modmap *m)
{
	m->kind = MODMAP_VDSO;
	m->code = m->bias_known = 1;
	/* the page before it is the vvar page */
	m->start = r->start - (r->offset - PAGE_SIZE);
	m->bias = m->start;
	m->end = m->start +
		 PAGE_ALIGN((uint64_t)vdso_image_end -
			    (uint64_t)vdso_image_start);
	set_path(m, "[vdso]");
}

/* The same bytes are in the kernel image. */
static void vdso_build_id(struct modmap *m)
{
	struct modmap v = { .start = (uint64_t)vdso_image_start };

	read_elf(&v, 0);
	m->id_len = v.id_len;
	for (int i = 0; i < MODMAP_ID_MAX; i++)
		m->id[i] = v.id[i];
}

/* What *r is.  1: a module. */
static int region_module(struct region_walk *w, const mmap_region_t *r,
			 struct modmap *m)
{
	const char *special;

	mm_memset(m, 0, sizeof(*m));
	m->kind = MODMAP_ANON;
	m->map_start = r->start;
	m->map_end = mm_region_end(r);
	m->map_offset = r->offset;
	m->map_prot = (uint32_t)r->prot;
	special = r->device ? vdso_region_name(r->dev_obj, r->offset) : NULL;
	if (special && r->offset) {
		vdso_module(r, m);
		vdso_build_id(m);
		return 1;
	}
	if (r->file && !r->device) {
		file_module(w, r, m);
		return 1;
	}
	if (special)
		set_path(m, special);
	else if (r->device)
		set_path(m, "[device]");
	else if (r->start < w->mm->brk && mm_region_end(r) > w->mm->brk_start)
		set_path(m, "[heap]");
	else if (r->start <= w->mm->image.start_stack &&
		 mm_region_end(r) > w->mm->image.start_stack)
		set_path(m, "[stack]");
	else
		set_path(m, "[anonymous]");
	return 0;
}

int modmap_find(struct task *t, uint64_t addr, struct modmap *m)
{
	struct region_walk w;
	mmap_region_t r;
	int found = 0;

	mm_memset(m, 0, sizeof(*m));
	if (addr >= (uint64_t)kernel_text_start &&
	    addr < (uint64_t)kernel_end) {
		kernel_module(m);
		return 1;
	}
	if (addr >= KERNEL_HALF)
		return slot_module(addr, m);
	if (addr >= TASK_SIZE)
		return 0;
	if (walk_begin(&w, t) && region_search(&w, addr, 0, &r) &&
	    addr >= r.start)
		found = region_module(&w, &r, m);
	walk_end(&w);
	return found;
}

int modmap_next(struct task *t, uint64_t addr, struct modmap *m,
		uint32_t *searches)
{
	struct region_walk w;
	mmap_region_t r;
	int found = 0;

	if (walk_begin(&w, t)) {
		while (!found && w.searches < *searches) {
			if (!region_search(&w, addr, 0, &r))
				break;
			addr = mm_region_end(&r);
			if (region_plain(&r))
				continue;
			found = region_module(&w, &r, m) && m->code;
			if (found && m->end < addr)
				m->end = addr;
		}
		*searches -= w.searches < *searches ? w.searches : *searches;
	}
	walk_end(&w);
	return found;
}

/* FF /2 with an operand of the length that is left. */
static int call_length(const uint8_t *p)
{
	int mod = p[1] >> 6, rm = p[1] & 7;
	int len = 2 + (mod == 1 ? 1 : mod == 2 ? 4 : 0);

	if (mod == 3)
		return len;
	if (rm == 4)
		len += 1 + (mod == 0 && (p[2] & 7) == 5 ? 4 : 0);
	else if (mod == 0 && rm == 5)
		len += 4;
	return len;
}

int modmap_after_call(struct task *t, uint64_t addr)
{
	uint8_t b[8] = { 0 };

	if (addr < sizeof(b) || addr > TASK_SIZE ||
	    !crash_read(modmap_root(t), addr - 7, b, 7))
		return 0;
	if (b[2] == 0xe8)
		return 1;
	for (int n = 2; n <= 7; n++)
		if (b[7 - n] == 0xff && (b[8 - n] >> 3 & 7) == 2 &&
		    call_length(&b[7 - n]) == n)
			return 1;
	return 0;
}
