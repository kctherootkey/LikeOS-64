/* ============================================================================
 * ld-likeos.so  —  LikeOS Runtime Dynamic Linker
 *
 * Self-contained (no libc dependency).  The kernel loads this as the ELF
 * interpreter (PT_INTERP) at a fixed high address (0x7F0000000000).
 *
 * _start (in rtld_entry.S) finds our load base, applies R_X86_64_RELATIVE
 * self-relocations, then calls _dl_main() which:
 *   1. Parses the auxiliary vector from the user stack
 *   2. Registers the main executable
 *   3. Recursively loads all DT_NEEDED shared libraries from /lib
 *   4. Relocates everything (supports lazy PLT binding)
 *   5. Initialises TLS and runs DT_INIT/DT_INIT_ARRAY constructors
 *   6. Returns the application entry point
 *
 * _start then restores the original stack pointer and jumps to the app.
 *
 * Also provides:
 *   - __tls_get_addr   (compiler-generated TLS access)
 *   - _dl_fixup        (lazy PLT resolution)
 *   - _rtld_dlopen / _rtld_dlsym / _rtld_dlclose / _rtld_dlerror
 * =========================================================================
 *
 * Copyright (C) 2026 The LikeOS Project
 */

#include "rtld_syscall.h"

/* ================================================================== */
/*  Minimal ELF structures (self-contained — no kernel headers)       */
/* ================================================================== */

typedef uint16_t Elf64_Half;
typedef uint32_t Elf64_Word;
typedef int32_t Elf64_Sword;
typedef uint64_t Elf64_Xword;
typedef int64_t Elf64_Sxword;
typedef uint64_t Elf64_Addr;
typedef uint64_t Elf64_Off;

#define EI_NIDENT 16

typedef struct {
	unsigned char e_ident[EI_NIDENT];
	Elf64_Half e_type, e_machine;
	Elf64_Word e_version;
	Elf64_Addr e_entry;
	Elf64_Off e_phoff, e_shoff;
	Elf64_Word e_flags;
	Elf64_Half e_ehsize, e_phentsize, e_phnum;
	Elf64_Half e_shentsize, e_shnum, e_shstrndx;
} Elf64_Ehdr;

typedef struct {
	Elf64_Word p_type, p_flags;
	Elf64_Off p_offset;
	Elf64_Addr p_vaddr, p_paddr;
	Elf64_Xword p_filesz, p_memsz, p_align;
} Elf64_Phdr;

typedef struct {
	Elf64_Sxword d_tag;
	union {
		Elf64_Xword d_val;
		Elf64_Addr d_ptr;
	} d_un;
} Elf64_Dyn;

typedef struct {
	Elf64_Word st_name;
	unsigned char st_info, st_other;
	Elf64_Half st_shndx;
	Elf64_Addr st_value;
	Elf64_Xword st_size;
} Elf64_Sym;

typedef struct {
	Elf64_Addr r_offset;
	Elf64_Xword r_info;
	Elf64_Sxword r_addend;
} Elf64_Rela;

/* Symbol versioning: the versions an object defines (DT_VERDEF) and those
 * it needs from each of its dependencies (DT_VERNEED), each a chain of
 * records linked by byte offsets. */
typedef struct {
	Elf64_Half vd_version, vd_flags, vd_ndx, vd_cnt;
	Elf64_Word vd_hash, vd_aux, vd_next;
} Elf64_Verdef;

typedef struct {
	Elf64_Word vda_name, vda_next;
} Elf64_Verdaux;

typedef struct {
	Elf64_Half vn_version, vn_cnt;
	Elf64_Word vn_file, vn_aux, vn_next;
} Elf64_Verneed;

typedef struct {
	Elf64_Word vna_hash;
	Elf64_Half vna_flags, vna_other;
	Elf64_Word vna_name, vna_next;
} Elf64_Vernaux;

/* Program header types */
#define PT_NULL 0
#define PT_LOAD 1
#define PT_DYNAMIC 2
#define PT_INTERP 3
#define PT_PHDR 6
#define PT_TLS 7
/* The segment describing an object's exception-handling tables.  The C++
 * unwinder asks the loader for this one by address; see _rtld_find_object. */
#define PT_GNU_EH_FRAME 0x6474e550
#define PT_GNU_RELRO 0x6474e552

/* Segment flags */
#define PF_X 1
#define PF_W 2
#define PF_R 4

/* ELF types */
#define ET_DYN 3

/* Dynamic tags */
#define DT_NULL 0
#define DT_NEEDED 1
#define DT_PLTRELSZ 2
#define DT_PLTGOT 3
#define DT_HASH 4
#define DT_STRTAB 5
#define DT_SYMTAB 6
#define DT_RELA 7
#define DT_RELASZ 8
#define DT_RELAENT 9
#define DT_STRSZ 10
#define DT_SYMENT 11
#define DT_INIT 12
#define DT_FINI 13
#define DT_SONAME 14
#define DT_RPATH 15
#define DT_SYMBOLIC 16
/* Reserved by the linker with a value of zero in every dynamic executable, for
 * the loader to fill in with the address of its r_debug.  It is how a debugger
 * finds the object list without knowing anything about this loader. */
#define DT_DEBUG 21
#define DT_PLTREL 20
#define DT_JMPREL 23
#define DT_BIND_NOW_TAG 24
#define DT_INIT_ARRAY 25
#define DT_FINI_ARRAY 26
#define DT_INIT_ARRAYSZ 27
#define DT_FINI_ARRAYSZ 28
#define DT_RUNPATH 29
#define DT_FLAGS 30
/* Packed relative relocations: a list of addresses and bitmaps, each naming
 * words that get the load base added (see rtld_apply_relr). */
#define DT_RELRSZ 35
#define DT_RELR 36
#define DT_RELRENT 37
#define DT_FLAGS_1 0x6FFFFFFB
#define DT_GNU_HASH 0x6FFFFEF5
#define DT_VERSYM 0x6FFFFFF0
#define DT_VERDEF 0x6FFFFFFC
#define DT_VERDEFNUM 0x6FFFFFFD
#define DT_VERNEED 0x6FFFFFFE
#define DT_VERNEEDNUM 0x6FFFFFFF
/* DT_VERSYM entries: the version index, and the bit that hides a
 * non-default version from unversioned lookups. */
#define VERSYM_HIDDEN 0x8000
#define VERSYM_VERSION 0x7FFF
#define VER_NDX_GLOBAL 1
/* vd_flags of the DT_VERDEF record that names the object itself. */
#define VER_FLG_BASE 0x1
/* The lazy TLS-descriptor trampoline and its GOT slot.  Descriptors are
 * always bound when the object is relocated, so neither is ever reached. */
#define DT_TLSDESC_PLT 0x6FFFFEF6
#define DT_TLSDESC_GOT 0x6FFFFEF7

/* DT_FLAGS / DT_FLAGS_1 bits */
#define DF_SYMBOLIC 0x02
#define DF_BIND_NOW 0x08
#define DF_1_NOW 0x00000001
#define DF_1_NODELETE 0x00000008

/* Symbol binding */
#define STB_LOCAL 0
#define STB_GLOBAL 1
#define STB_WEAK 2
/*
 * A GNU extension: a definition of which the process must contain exactly ONE
 * instance, however many objects were loaded and whatever their symbol scope.
 *
 * C++ puts template and inline statics in this binding -- libstdc++ uses it for
 * every locale facet's `id' and for std::string's empty representation -- so a
 * loader that does not recognise it sees no definition at all and reports the
 * symbol as undefined.  That is precisely what happened: libstdc++ loaded with
 * forty-odd "undefined symbol: _ZNSt8numpunctIcE2idE" complaints and the first
 * C++ program died dereferencing one of them.
 *
 * A lookup treats it as STB_GLOBAL, and then makes the answer process-wide:
 * objects opened RTLD_LOCAL do not see each other's symbols, so two of them
 * could otherwise each bind to their own copy.  rtld_unique() replaces the
 * definition found with the first one any loaded object carries, and keeps
 * that object loaded for good (see there).
 */
#define STB_GNU_UNIQUE 10

/* Symbol type */
#define STT_NOTYPE 0
#define STT_OBJECT 1
#define STT_FUNC 2
#define STT_TLS 6
/* A function whose address is chosen at bind time: st_value names a resolver
 * that returns the implementation to use (see rtld_sym_addr). */
#define STT_GNU_IFUNC 10

/* Section indices */
#define SHN_UNDEF 0

/* Relocation types (x86-64) */
#define R_X86_64_NONE 0
#define R_X86_64_64 1
#define R_X86_64_COPY 5
#define R_X86_64_GLOB_DAT 6
#define R_X86_64_JUMP_SLOT 7
#define R_X86_64_RELATIVE 8
#define R_X86_64_DTPMOD64 16
#define R_X86_64_DTPOFF64 17
#define R_X86_64_TPOFF64 18
#define R_X86_64_TLSDESC 36
#define R_X86_64_IRELATIVE 37

/* Macros */
#define ELF64_R_SYM(i) ((i) >> 32)
#define ELF64_R_TYPE(i) ((i) & 0xFFFFFFFF)
#define ELF64_ST_BIND(i) ((i) >> 4)
#define ELF64_ST_TYPE(i) ((i) & 0xF)

/* Auxiliary vector types */
#define AT_NULL 0
#define AT_PHDR 3
#define AT_PHENT 4
#define AT_PHNUM 5
#define AT_PAGESZ 6
#define AT_BASE 7
#define AT_ENTRY 9
#define AT_SECURE 23
#define AT_EXECFN 31

/* ================================================================== */
/*  Utility helpers (no libc available)                               */
/* ================================================================== */

static int rtld_strcmp(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return (unsigned char)*a - (unsigned char)*b;
}

static void rtld_memcpy(void *d, const void *s, size_t n)
{
	uint8_t *dd = d;
	const uint8_t *ss = s;
	while (n--)
		*dd++ = *ss++;
}

static void rtld_memset(void *d, int c, size_t n)
{
	uint8_t *p = d;
	while (n--)
		*p++ = (uint8_t)c;
}

static char *rtld_strcpy(char *d, const char *s)
{
	char *r = d;
	while ((*d++ = *s++))
		;
	return r;
}

static char *rtld_strcat(char *d, const char *s)
{
	char *r = d;
	while (*d)
		d++;
	while ((*d++ = *s++))
		;
	return r;
}

__attribute__((noreturn)) static void rtld_die(const char *msg)
{
	rtld_write_str("ld-likeos.so: fatal: ");
	rtld_write_str(msg);
	rtld_write_str("\n");
	rtld_exit(127);
}

/* ================================================================== */
/*  DSO descriptor                                                    */
/* ================================================================== */

/* Bytes reserved at and above the thread pointer for libc's thread control
 * block.  The TCB lives INSIDE the TLS allocation, at the thread pointer, so
 * that %fs:0 is both the ABI-required self-pointer and the start of libc's
 * struct __pthread.  libc static-asserts its structure against this value
 * (LIKEOS_TCB_RESERVE in user/lib/libc/src/pthread/pthread_internal.h) — keep
 * the two in step. */
#define RTLD_TCB_RESERVE 2048

/* Spare static TLS.
 *
 * Only ONE kind of late-arriving object needs this now: one whose code was
 * compiled for the initial-exec model, whose __thread accesses are
 * R_X86_64_TPOFF64 relocations resolved to a FIXED offset from the thread
 * pointer.  Such an object cannot be given a block of its own, because
 * there is no indirection left to point at one -- the offset is already
 * burned into the instruction stream, and every thread's block was sized
 * before the object existed.
 *
 * Everything else that arrives through dlopen() -- the general-dynamic
 * model, which is what a shared library is compiled for unless it asks
 * otherwise -- goes through the DTV instead and takes nothing from here.
 * That is the difference between this and what it replaced: the surplus
 * used to be the ONLY route, so a single dlopen'd module with a few
 * kilobytes of __thread data exhausted it for everyone and the loader had
 * to refuse the object outright. */
#define RTLD_TLS_SURPLUS 1024

/* Per-thread dynamic thread vector (DTV).
 *
 * Every thread owns one: for each TLS module id, the address of that thread's
 * block for the module -- a slice of the static area for a module that has
 * one, or a block mapped on first access for one that does not.  The vector
 * is reached through a pointer at the bottom of the thread's own TLS
 * reservation (rtld_dtv_ptr); it starts out as the RTLD_DTV_INLINE-slot vector
 * that follows that pointer and is replaced by a mapped, larger one when a
 * module id beyond it is first used, so there is no limit on how many TLS
 * modules a process may have.
 *
 * `gen' is the module-table generation the vector was last brought up to
 * date with (see rtld_tls_mod).  A module id freed by dlclose can be handed
 * to a later module; a thread still holding a block for the old one notices
 * through the generation and drops it before using the slot again.
 *
 * The layout is read by the TLS-descriptor fast path in rtld_entry.S:
 * gen at 0, cap at 8, slot[m].ptr at 24 + 16 * m. */
struct rtld_dtv_slot {
	uint64_t ptr;	    /* the block, 0 if this thread has none yet */
	uint64_t alloc_len; /* bytes mapped for it; 0 = a static slice */
};
struct rtld_dtv {
	uint64_t gen;
	uint64_t cap;	  /* slots, ids 0 .. cap-1 (0 is never used) */
	uint64_t map_len; /* bytes mapped for this vector; 0 = the inline one */
	struct rtld_dtv_slot slot[];
};
#define RTLD_DTV_INLINE 32
/* The pointer, then the inline vector. */
#define RTLD_DTV_BYTES                                       \
	((uint64_t)8 + sizeof(struct rtld_dtv) +             \
	 (uint64_t)RTLD_DTV_INLINE * sizeof(struct rtld_dtv_slot))

/* Every thread whose block the loader set up (the initial thread, and each
 * thread the C library created through _rtld_tls_init) is on one list, linked
 * through this node directly above its inline vector, so that a module
 * dlopen'd later with a slice of the static area can have that slice filled
 * in every thread that exists (rtld_tls_fill_static).  The links are thread
 * pointers; under g_tls_lock. */
struct rtld_thread_node {
	uint64_t next, prev;
};
/* All the loader keeps at the bottom of a thread's reservation. */
#define RTLD_RESV_BYTES (RTLD_DTV_BYTES + sizeof(struct rtld_thread_node))

/* An X server loads its client libraries plus a driver module per device
 * and an extension module per protocol extension, so the object table has
 * to be far larger than a typical program needs. */
/* How many objects one process may have loaded at once.
 *
 * 256 is plenty for a program and its libraries, and far too few for one
 * that loads a directory full of plugins: a media framework enumerating its
 * plugins opens every one of them in a single process -- around 170 here,
 * on top of the sixty-odd libraries they share -- and ran straight into
 * this as "too many shared objects", after which it reported no plugins at
 * all.  The table is static, so the cost is address space in every process;
 * the entries are small beside the mappings they describe. */
#define MAX_DSOS 1024

/* Object names are normally a short basename ("libXfont2.so.2") and paths a
 * few dozen bytes, so each object carries buffers of these sizes inline and
 * the loader stays allocation-free in the usual case.  A longer name or path
 * -- a library dlopen'd from deep in a tree, up to PATH_MAX -- gets pages of
 * its own instead (rtld_dso_set_str), released when the object is. */
#define RTLD_NAME_MAX 96
#define RTLD_PATH_MAX 256
/* The longest path the kernel accepts, the NUL included. */
#define RTLD_PATH_LIMIT 4096

/* ---- The debugger rendezvous ------------------------------------------------
 *
 * Declared here to match user/lib/libc/include/link.h exactly; the loader
 * cannot include it, being freestanding and carrying its own ELF types.  The
 * LAYOUT is not ours to choose -- it is the SVR4 arrangement every ELF debugger
 * already reads, which is the entire reason for adopting it rather than
 * inventing something. Changing either copy without the other silently feeds a
 * debugger the wrong fields.
 *
 * See link.h for how a debugger finds and walks this. */
struct link_map {
	Elf64_Addr l_addr; /* load bias */
	char *l_name; /* object path; "" for the main executable */
	Elf64_Dyn *l_ld; /* its PT_DYNAMIC */
	struct link_map *l_next;
	struct link_map *l_prev;
};

#define RT_CONSISTENT 0
#define RT_ADD 1
#define RT_DELETE 2

struct r_debug {
	int r_version;
	struct link_map *r_map;
	Elf64_Addr r_brk;
	int r_state;
	Elf64_Addr r_ldbase;
};

/* The TLS-descriptor functions (rtld_entry.S; see "TLS descriptors" below)
 * and the argument block of a dynamic one, laid out like tls_index_t. */
extern char _dl_tlsdesc_return[] __attribute__((visibility("hidden")));
extern char _dl_tlsdesc_undefweak[] __attribute__((visibility("hidden")));
extern char _dl_tlsdesc_dynamic[] __attribute__((visibility("hidden")));

struct rtld_tlsdesc_dyn {
	uint64_t module, offset;
};

typedef struct dso {
	/* Points at name_buf below, or at a string literal with static
	 * lifetime.  It must NEVER borrow from another object's mapping: a
	 * DT_NEEDED name lives in the *parent's* strtab, and dlclose()ing the
	 * parent would leave every dependency holding a pointer into unmapped
	 * pages — which rtld_find_dso() then walks straight into. */
	const char *name;
	char name_buf[RTLD_NAME_MAX];
	/* Where this object was loaded FROM, as an absolute path.  Published to
	 * a debugger as link_map.l_name; see rtld_load_dso_from_file. */
	const char *path;
	char path_buf[RTLD_PATH_MAX];
	/* Pages holding name or path when they did not fit the buffers above
	 * (NULL otherwise), and their lengths; unmapped with the object. */
	char *name_map;
	size_t name_map_len;
	char *path_map;
	size_t path_map_len;
	uint64_t base;

	const Elf64_Phdr *phdrs;
	uint16_t phnum;
	const Elf64_Dyn *dynamic;

	/* Symbol tables */
	const char *strtab;
	const Elf64_Sym *symtab;
	uint64_t strtab_size;
	uint64_t syment;

	/* GNU hash */
	const uint32_t *gnu_hash;
	uint32_t gnu_nbuckets;
	uint32_t gnu_symoffset;
	uint32_t gnu_bloom_size;
	uint32_t gnu_bloom_shift;
	const uint64_t *gnu_bloom;
	const uint32_t *gnu_buckets;
	const uint32_t *gnu_chain;

	/* SysV hash */
	const uint32_t *sysv_hash;
	uint32_t sysv_nbuckets;
	uint32_t sysv_nchain;
	const uint32_t *sysv_buckets;
	const uint32_t *sysv_chain_tbl;

	/* Relocations */
	const Elf64_Rela *rela;
	uint64_t rela_size;
	const Elf64_Rela *jmprel;
	uint64_t jmprel_size;

	/* Init / Fini */
	void (*init_fn)(void);
	void (*fini_fn)(void);
	void **init_array;
	uint64_t init_array_sz;
	void **fini_array;
	uint64_t fini_array_sz;

	/* PLT GOT */
	uint64_t *pltgot;

	/* TLS */
	uint64_t tls_image;
	uint64_t tls_filesz;
	uint64_t tls_memsz;
	uint64_t tls_align;
	int tls_modid;
	int64_t tls_offset;
	/* No slice of the static area: this module's blocks are allocated
	 * per thread on first access and reached through the DTV. */
	int tls_dynamic;
	/* dlopen'd object whose TLS slice is still to be filled from the
	 * (now relocated) image -- see rtld_assign_tls / rtld_dlopen. */
	int tls_needs_init;
	/* Arguments of this object's dynamic TLS descriptors (see
	 * rtld_tlsdesc_arg), released with the object. */
	struct rtld_tlsdesc_dyn *tlsdesc_args;
	uint32_t tlsdesc_n, tlsdesc_cap;

	/* Search paths (strings in this object's strtab, NULL if absent).  An
	 * object with DT_RUNPATH has its DT_RPATH ignored, as specified. */
	const char *rpath;
	const char *runpath;
	/* The object whose dependency this one was loaded as (or whose dlopen
	 * call loaded it): its DT_RPATH is searched after this one's.  Cleared
	 * when that object goes away. */
	struct dso *loader;

	/* DT_RELR packed relative relocations. */
	const uint64_t *relr;
	uint64_t relr_size;

	/* Symbol versioning (NULL / 0 when the object has none): one
	 * DT_VERSYM entry per dynamic symbol, and the DT_VERDEF and DT_VERNEED
	 * chains with their record counts. */
	const uint16_t *versym;
	const Elf64_Verdef *verdef;
	uint64_t verdefnum;
	const Elf64_Verneed *verneed;
	uint64_t verneednum;

	/* Symbol scopes.
	 *
	 * deps: the objects named by DT_NEEDED, in order.
	 * search: this object followed by all its dependencies, breadth
	 * first -- the scope dlsym(handle) searches, and the local scope of
	 * everything a dlopen of this object brought in.  Built on demand.
	 * scope_root: whose `search' is this object's local scope; NULL for an
	 * object that only lives in the global scope (the start-up set).
	 * global: this object is in the global scope (rtld_gscope). */
	struct dso **deps;
	uint32_t ndeps;
	struct dso **search;
	uint32_t nsearch;
	struct dso *scope_root;
	int global;
	uint32_t visit; /* breadth-first walk stamp */
	/* Never unloaded: DF_1_NODELETE, RTLD_NODELETE, loaded at start-up, or
	 * a STB_GNU_UNIQUE definition another object bound to. */
	int nodelete;
	/* DT_SONAME (in this object's string table), NULL if it has none: a
	 * bare name asked for matches it as well as `name'. */
	const char *soname;
	/* The file this object was mapped from (device and inode number), so
	 * that the same file opened again under another name or path is
	 * recognised as already loaded.  has_id is 0 for objects not loaded
	 * from a file by this loader (the program, the loader itself) and for
	 * files without an inode number. */
	uint64_t st_dev, st_ino;
	int has_id;
	/* DT_SYMBOLIC or DF_SYMBOLIC: the object's own definitions come first
	 * for its own symbol uses. */
	int symbolic;
	/* Unloaded: out of every list and scope, finalised, but its mappings
	 * and its slot are kept until no lock-free reader can still be looking
	 * at it (rtld_reap). */
	int zombie;
	/* Being unloaded by a dlclose() that is running finalisers: a nested
	 * dlclose leaves it to that one. */
	int unloading;
	/* Finalisers run (DT_FINI_ARRAY, DT_FINI), at dlclose or at exit. */
	int finalized;
	/* Relocations that must wait until the rest of this object is
	 * relocated: IRELATIVE, and bindings to an STT_GNU_IFUNC whose object
	 * is not relocated yet (the resolver may read its own GOT). */
	const Elf64_Rela **defer;
	uint32_t ndefer, defer_cap;
	/* Everything but the deferred relocations is done. */
	int reloc_body_done;
	/* Objects this one bound symbols to that are not among its DT_NEEDED
	 * (found in the global scope, say): kept loaded as long as this one
	 * is, exactly like its dependencies. */
	struct dso **reldeps;
	uint32_t nreldeps, reldeps_cap;
	/* Fully set up and not being torn down: the lock-free readers
	 * (lazy binding, dladdr, dl_iterate_phdr) look at nothing else. */
	int live;

	/* Flags */
	/* reloc_started is set on ENTRY to rtld_relocate, relocated only when
	 * the work is finished.  Two fields rather than one because the RELRO
	 * pass must be able to tell "someone is relocating this right now"
	 * from "this is done": freezing the GOT of an object still being
	 * relocated faults the thread doing the relocating. */
	int reloc_started;
	int relocated;
	int initialized;
	int is_main;
	/* How many dlopen() handles are open on this object.  Dependencies
	 * are not counted here: an object stays loaded while it is reachable
	 * through `deps' from an open handle, from the start-up set or from a
	 * NODELETE object (see rtld_unload_unreachable). */
	int refcount;
	int bind_now;
	/* Load bookkeeping for the dlopen in progress (see rtld_load_begin):
	 * `loading' marks an object that dlopen brought in, discarded again if
	 * the dlopen fails, numbered in allocation order so that the objects
	 * loaded for one that fails are told apart from its siblings.  Zero
	 * outside a dlopen's load phase. */
	int loading;

	/* PT_GNU_RELRO: made read-only after relocation (see
	 * rtld_protect_relro).  relro_done keeps that to once. */
	uint64_t relro_start;
	uint64_t relro_len;
	int relro_done;

	/* For dlclose / munmap */
	uint64_t map_base;
	uint64_t map_size;

	/* This object's node in the debugger's object list.
	 *
	 * Embedded rather than allocated so its address is stable for as long
	 * as the slot is: a debugger reads this list out of the process's
	 * memory while the process is stopped and cannot be asked to re-resolve
	 * a pointer that moved.  Kept in step by rtld_link_map_add/remove. */
	struct link_map lm;
} dso_t;

static dso_t g_dsos[MAX_DSOS];
static int g_ndsos;

/* ================================================================== */
/*  Global state                                                      */
/* ================================================================== */

static uint64_t g_tls_static_size;
static uint64_t g_tls_static_align = 16;
static int g_tls_initialised;   /* the block is laid out exactly once */
/* Bytes below tp available for TLS (static area, surplus, DTV pointer and
 * inline vector).  Not static: the TLS-descriptor code in rtld_entry.S reads
 * it, as it does the generation below. */
uint64_t rtld_g_tls_reserved __attribute__((visibility("hidden")));
/* TLS module table generation: raised whenever a module id is handed out or
 * given back (see rtld_tls_mod).  A thread's DTV records the generation it was
 * last synchronised with; while the two agree, no slot of it can be stale. */
uint64_t rtld_g_tls_gen __attribute__((visibility("hidden"))) = 1;

/* One entry per TLS module id; index 0 unused.  Read and written only under
 * g_tls_lock (the DTV fast paths never look at it), so it may be replaced by
 * a larger copy when it fills up. */
struct rtld_tls_mod {
	uint64_t gen; /* generation of the last change to this entry */
	uint64_t image, filesz, memsz, align;
	int64_t offset; /* static slice, if !dynamic */
	int in_use;
	int dynamic;
};
static struct rtld_tls_mod *g_tls_mods;
static uint64_t g_tls_mods_cap;
static uint64_t g_tls_max_modid;
/* g_tls_lock (declared with rtld_tls_lock) protects the module table, the TLS
 * layout globals and the thread list.  A plain lock, held only for short
 * stretches that call nothing outside the loader -- never while a constructor
 * runs -- so __tls_get_addr may take it without risking a deadlock against a
 * dlopen whose constructor waits for another thread. */
/* How far the static area may grow: everything below THAT and above the
 * bottom of the reservation belongs to the DTV.  Separate from
 * g_tls_reserved because that now covers both, and a late static object
 * checked against the total would be handed space the vector is using. */
static uint64_t g_tls_static_limit;
static uint64_t g_page_size = 4096;
/* AT_SECURE: a set-id exec.  The environment and $ORIGIN are then not trusted
 * to choose where libraries come from. */
static int g_secure;
/* LD_LIBRARY_PATH as found in the initial environment, NULL if unset. */
static const char *g_ld_library_path;
/* argv[0] as the kernel recorded it, and the main executable's directory once
 * something has asked for it (rtld_origin). */
static const char *g_execfn;
static char g_main_origin[RTLD_PATH_LIMIT];
static int g_main_origin_state; /* 0 not looked up, 1 found, -1 unknown */
/* The main executable, the root of the start-up scope. */
static struct dso *g_main_dso;
/* The loader's own entry. */
static struct dso *g_rtld_dso;
/* LD_PRELOAD as found in the initial environment, NULL if unset or set-id. */
static const char *g_ld_preload;

/* Objects whose constructors have run, in the order they finished: the
 * finalisers run in the reverse order, at dlclose() and at exit
 * (_rtld_fini).  An object leaves the list when it is unloaded. */
static struct dso *g_init_list[MAX_DSOS];
static int g_ninit;
/* exit() has started running the finalisers: from then on nothing is
 * unloaded any more, since a finaliser still to run may use it. */
static int g_exiting;

/* Threads whose block the loader set up (struct rtld_thread_node): the
 * thread pointer of the first, 0 for none.  Under g_tls_lock. */
static uint64_t g_threads;

/* Room for a message naming a library by its full path. */
static char g_dlerror_buf[RTLD_PATH_LIMIT + 128];
static int g_dlerror_set;

/* Counts of objects added and removed over the process's life, reported through
 * dl_iterate_phdr().  A caller that caches per-object data -- which the C++
 * unwinder does, per address range -- compares these between walks to decide
 * whether its cache is still valid, so they have to move on dlopen and dlclose
 * or a stale entry is trusted after the library behind it is gone. */
static unsigned long long g_dl_adds;
static unsigned long long g_dl_subs;

/* A dlopen's load phase in progress (rtld_load_begin .. commit/abort): every
 * object allocated meanwhile is marked `loading', and any failure fails the
 * whole tree.  Outside it -- the start-up path -- a dependency that cannot be
 * found is reported and the program runs on. */
static int g_load_active;
static int g_load_seq; /* the last `loading' number handed out */
/* Why the load failed, for dlerror(): the reason, how much it says (a file
 * that could not be opened is a weaker reason than one that was opened and
 * found wanting, so a later attempt under another path can override the
 * former only), and the dependency that failed, "" when it was the object
 * named.  Copied, because the name lives in a string table being unmapped. */
static const char *g_load_why;
static int g_load_why_rank;
static char g_load_dep[RTLD_PATH_LIMIT];

/* ------------------------------------------------------------------ *
 * The loader lock.
 *
 * Everything below -- g_dsos, g_ndsos, the link map, the TLS block, the
 * dlerror buffer -- is process-wide state edited by whichever thread happens
 * to call dlopen().  It was edited without any lock at all, and WebKit calls
 * dlopen() from its worker threads while other threads are running, so two
 * dlopens could and did overlap.
 *
 * The failure that led here: rtld_relocate() marked an object relocated on
 * ENTRY, before doing the work, so a second thread's relocate pass skipped
 * the object as finished while the first was still inside its relocation
 * loop -- and then ran the RELRO pass, which mprotect()ed the very GOT pages
 * the first thread was still writing.  The next store faulted, in
 * rtld_apply_relocs, with the loader's own instruction pointer in the dump.
 * The array append (g_dsos[g_ndsos++]) raced just as freely; that one loses
 * an object quietly instead of crashing.
 *
 * RECURSIVE, and not optionally so: dlopen() runs the new object's
 * constructors, dlclose() runs its destructors, and either may call back into
 * dlopen/dlsym/dlclose.  A plain mutex would deadlock the process on the
 * first plugin whose constructor loads another plugin.
 *
 * Drepper's three-state futex mutex (0 free, 1 held, 2 held-with-waiters), so
 * the uncontended case is one compare-and-swap and no syscall, which is what
 * the common case is -- dlsym() through this lock is called hundreds of times
 * during GL entry-point resolution and must not enter the kernel each time.
 * ------------------------------------------------------------------ */
static int g_dl_lock;		/* 0 = free, 1 = held, 2 = held + waiters */
static int g_dl_lock_owner;	/* tid of the holder, 0 when free */
static unsigned g_dl_lock_depth;

static void rtld_lock(void)
{
	int tid = rtld_gettid();

	/* Already ours?  Only this thread can ever read its own tid here: the
	 * owner clears the field before releasing the lock, so a thread that
	 * does not hold it reads either 0 or somebody else's. */
	if (__atomic_load_n(&g_dl_lock_owner, __ATOMIC_RELAXED) == tid) {
		g_dl_lock_depth++;
		return;
	}

	int c = 0;
	if (!__atomic_compare_exchange_n(&g_dl_lock, &c, 1, 0, __ATOMIC_ACQUIRE,
					 __ATOMIC_RELAXED)) {
		/* Contended.  Announce the waiter (state 2) before sleeping,
		 * so the holder knows to wake somebody on the way out, and
		 * re-announce after every wake -- the exchange both takes the
		 * lock if it came free and re-arms the flag if it did not. */
		if (c != 2)
			c = __atomic_exchange_n(&g_dl_lock, 2, __ATOMIC_ACQUIRE);
		while (c != 0) {
			rtld_futex_wait(&g_dl_lock, 2);
			c = __atomic_exchange_n(&g_dl_lock, 2, __ATOMIC_ACQUIRE);
		}
	}
	__atomic_store_n(&g_dl_lock_owner, tid, __ATOMIC_RELAXED);
	g_dl_lock_depth = 1;
}

static int g_zombies;
static void rtld_reap(void);

/* Take the loader lock only if nobody holds it (the caller does not either).
 * 1 if taken. */
static int rtld_trylock(void)
{
	int c = 0;

	if (!__atomic_compare_exchange_n(&g_dl_lock, &c, 1, 0, __ATOMIC_ACQUIRE,
					 __ATOMIC_RELAXED))
		return 0;
	__atomic_store_n(&g_dl_lock_owner, rtld_gettid(), __ATOMIC_RELAXED);
	g_dl_lock_depth = 1;
	return 1;
}

static void rtld_unlock(void)
{
	/* On the way out of the outermost hold, reclaim what dlclose() left
	 * for later (see rtld_reap). */
	if (g_dl_lock_depth == 1 && __atomic_load_n(&g_zombies, __ATOMIC_RELAXED))
		rtld_reap();
	if (--g_dl_lock_depth)
		return;
	/* Owner cleared BEFORE the lock is dropped: the next holder writes
	 * this field, and it must not still say us when it does. */
	__atomic_store_n(&g_dl_lock_owner, 0, __ATOMIC_RELAXED);
	if (__atomic_fetch_sub(&g_dl_lock, 1, __ATOMIC_RELEASE) != 1) {
		__atomic_store_n(&g_dl_lock, 0, __ATOMIC_RELEASE);
		rtld_futex_wake(&g_dl_lock, 1);
	}
}

/* The libc wrappers hold the loader lock across one dl call AND the fetch of
 * the error it left, so that another thread's dlopen/dlsym -- every one of
 * which clears the process-wide buffer above on entry -- cannot wipe it in
 * between.  Recursive, like the lock itself. */
void _rtld_lock(void) __attribute__((visibility("default")));
void _rtld_unlock(void) __attribute__((visibility("default")));
void _rtld_lock(void)
{
	rtld_lock();
}
void _rtld_unlock(void)
{
	rtld_unlock();
}

/* A plain (non-recursive) futex lock, same protocol as the loader lock. */
static void rtld_plain_lock(int *l)
{
	int c = 0;

	if (__atomic_compare_exchange_n(l, &c, 1, 0, __ATOMIC_ACQUIRE,
					__ATOMIC_RELAXED))
		return;
	if (c != 2)
		c = __atomic_exchange_n(l, 2, __ATOMIC_ACQUIRE);
	while (c != 0) {
		rtld_futex_wait(l, 2);
		c = __atomic_exchange_n(l, 2, __ATOMIC_ACQUIRE);
	}
}

static void rtld_plain_unlock(int *l)
{
	if (__atomic_fetch_sub(l, 1, __ATOMIC_RELEASE) != 1) {
		__atomic_store_n(l, 0, __ATOMIC_RELEASE);
		rtld_futex_wake(l, 1);
	}
}

/* The TLS lock (g_tls_lock, below) is taken with every signal of the calling
 * thread blocked, and they are restored when it is released.  The first
 * access to a dynamic module's __thread data takes it (rtld_tls_slow), and a
 * signal handler may make exactly such an access: arriving while its own
 * thread held the lock, it would wait for itself forever.  Nothing done
 * under the lock allocates from anything but the kernel (mmap), so with
 * signals held off the slow path is safe to reach from a handler. */
static int g_tls_lock;

static void rtld_tls_lock(uint64_t *saved)
{
	uint64_t all = ~0ULL;

	rtld_sigprocmask(RTLD_SIG_BLOCK, &all, saved);
	rtld_plain_lock(&g_tls_lock);
}

static void rtld_tls_unlock(uint64_t saved)
{
	rtld_plain_unlock(&g_tls_lock);
	rtld_sigprocmask(RTLD_SIG_SETMASK, &saved, NULL);
}

/* ---- Lock-free readers ------------------------------------------------------
 *
 * Lazy binding (_dl_fixup) resolves symbols WITHOUT the loader lock: it runs on
 * the first call through every PLT slot, from any thread, possibly while
 * another thread is inside a constructor that dlopen() is running with the
 * lock held -- waiting for the lock there could deadlock the process.  dladdr,
 * dl_iterate_phdr and _dl_find_object are lock-free for the same reason (the
 * unwinder calls them while a C++ exception is in flight).
 *
 * What they read must therefore stay mapped until they are done.  Each reader
 * counts itself in here.  dlclose() makes an object invisible (live = 0, out
 * of every scope) and then, instead of unmapping it, leaves it as a zombie:
 * its mappings and its slot are released by rtld_reap() once the count has
 * been seen at zero AFTER the object became invisible -- whoever could still
 * see it is gone by then, and nobody who started later can find it.
 *
 * Nothing ever WAITS for the readers.  A reader may be the very thread that is
 * unloading (a dl_iterate_phdr() callback calling dlclose), or another thread's
 * reader may be about to call dlopen() from its callback and so be blocked on
 * the lock the unloading thread holds; waiting deadlocks in both cases. */
static int g_readers;

static void rtld_read_enter(void)
{
	__atomic_add_fetch(&g_readers, 1, __ATOMIC_SEQ_CST);
}

static void rtld_read_exit(void)
{
	/* The last reader out reclaims, if the lock is free; otherwise its
	 * holder does on the way out (rtld_unlock). */
	if (__atomic_sub_fetch(&g_readers, 1, __ATOMIC_SEQ_CST) == 0 &&
	    __atomic_load_n(&g_zombies, __ATOMIC_RELAXED) && rtld_trylock())
		rtld_unlock();
}

static int rtld_is_live(const struct dso *d)
{
	return __atomic_load_n(&d->live, __ATOMIC_ACQUIRE);
}

/* ---- Small allocations ------------------------------------------------------
 *
 * Dependency lists, search lists and TLS-descriptor arguments: small, made and
 * released under the loader lock only.  Power-of-two classes from 16 bytes to
 * 2 KiB on free lists carved from 64 KiB chunks; anything larger is mapped on
 * its own.  Every block remembers nothing about itself -- the caller passes
 * the size back to rtld_free, as it always knows it. */
#define RTLD_ALLOC_MIN_SHIFT 4
#define RTLD_ALLOC_MAX_SHIFT 11
#define RTLD_ALLOC_CHUNK (64 * 1024)
static void *g_alloc_free[RTLD_ALLOC_MAX_SHIFT + 1];
static uint8_t *g_alloc_cur;
static size_t g_alloc_left;

static unsigned rtld_alloc_class(size_t n)
{
	unsigned c = RTLD_ALLOC_MIN_SHIFT;

	while (((size_t)1 << c) < n)
		c++;
	return c;
}

static size_t rtld_page_round(size_t n);

/* Zeroed memory for `n' bytes, or NULL. */
static void *rtld_alloc(size_t n)
{
	unsigned c;
	void *p;

	if (!n)
		n = 1;
	c = rtld_alloc_class(n);
	if (c > RTLD_ALLOC_MAX_SHIFT) {
		p = rtld_mmap(NULL, rtld_page_round(n), PROT_READ | PROT_WRITE,
			      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		return p == MAP_FAILED ? NULL : p;
	}
	if (g_alloc_free[c]) {
		p = g_alloc_free[c];
		g_alloc_free[c] = *(void **)p;
	} else {
		size_t sz = (size_t)1 << c;

		if (g_alloc_left < sz) {
			void *m = rtld_mmap(NULL, RTLD_ALLOC_CHUNK,
					    PROT_READ | PROT_WRITE,
					    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
			if (m == MAP_FAILED)
				return NULL;
			/* The rest of the old chunk is too small for this
			 * class; it stays unused rather than being split. */
			g_alloc_cur = m;
			g_alloc_left = RTLD_ALLOC_CHUNK;
		}
		p = g_alloc_cur;
		g_alloc_cur += sz;
		g_alloc_left -= sz;
	}
	for (size_t i = 0; i < ((size_t)1 << c) / 8; i++)
		((uint64_t *)p)[i] = 0;
	return p;
}

static void rtld_free(void *p, size_t n)
{
	unsigned c;

	if (!p)
		return;
	if (!n)
		n = 1;
	c = rtld_alloc_class(n);
	if (c > RTLD_ALLOC_MAX_SHIFT) {
		rtld_munmap(p, rtld_page_round(n));
		return;
	}
	*(void **)p = g_alloc_free[c];
	g_alloc_free[c] = p;
}

static void rtld_set_error(const char *msg)
{
	size_t i = 0;
	while (msg[i] && i < sizeof(g_dlerror_buf) - 1) {
		g_dlerror_buf[i] = msg[i];
		i++;
	}
	g_dlerror_buf[i] = '\0';
	g_dlerror_set = 1;
}

/* Append `s` to the dlerror buffer at *pos, truncating at its end. */
static void rtld_error_cat(size_t *pos, const char *s)
{
	size_t i = *pos;

	while (*s && i < sizeof(g_dlerror_buf) - 1)
		g_dlerror_buf[i++] = *s++;
	g_dlerror_buf[i] = '\0';
	*pos = i;
}

/* ================================================================== */
/*  DSO helpers                                                       */
/* ================================================================== */

/* ---- The debugger rendezvous, continued ------------------------------------ */

/* Found by a debugger through DT_DEBUG in the executable's dynamic section,
 * which rtld_publish_r_debug() below points here. */
struct r_debug _r_debug __attribute__((visibility("default"))) = {
	.r_version = 1,
	.r_map = NULL,
	.r_brk = 0,
	.r_state = RT_CONSISTENT,
	.r_ldbase = 0,
};

/* The address a debugger breakpoints to be told the object list is changing.
 *
 * Empty on purpose: its whole value is being a fixed, named place to stop.
 * `noinline` and `used` because an empty function with no callers worth keeping
 * is exactly what a compiler removes -- and removing it removes the only way a
 * debugger learns that a library was loaded. */
void _dl_debug_state(void) __attribute__((visibility("default"), noinline,
					  used));
void _dl_debug_state(void)
{
	__asm__ volatile("" ::: "memory");
}

/* Announce that the list is about to change, and again once it has.
 *
 * Both calls matter.  A debugger stopped at the first sees RT_ADD/RT_DELETE and
 * knows not to trust the list yet; stopped at the second it sees RT_CONSISTENT
 * and reads it.  Reporting only the finished state would leave a debugger that
 * stopped for some other reason mid-edit unable to tell that is what happened. */
static void rtld_debug_state(int state)
{
	_r_debug.r_state = state;
	_dl_debug_state();
}

/* Append `d` to the object list.  Order is load order, and the main executable
 * must be first -- a debugger identifies it by position, having no other way to
 * tell which of the objects is the program. */
static void rtld_link_map_add(dso_t *d)
{
	struct link_map *m = &d->lm;

	m->l_addr = (Elf64_Addr)d->base;
	/* The main executable reports an empty name, as everything walking this
	 * list expects; the loader knows the path but the convention does not
	 * carry it. */
	/* The PATH, not the soname: a debugger opens this string to read the
	 * object's symbols.  The main executable reports an empty name, as
	 * everything walking this list expects. */
	m->l_name = d->is_main	       ? (char *)"" :
		    d->path && d->path[0] ? (char *)d->path :
					    (char *)d->name;
	m->l_ld = (Elf64_Dyn *)d->dynamic;
	m->l_next = NULL;
	m->l_prev = NULL;

	if (!_r_debug.r_map) {
		_r_debug.r_map = m;
		return;
	}
	struct link_map *last = _r_debug.r_map;

	while (last->l_next)
		last = last->l_next;
	last->l_next = m;
	m->l_prev = last;
}

static void rtld_link_map_remove(dso_t *d)
{
	struct link_map *m = &d->lm;

	if (m->l_prev)
		m->l_prev->l_next = m->l_next;
	else if (_r_debug.r_map == m)
		_r_debug.r_map = m->l_next;
	if (m->l_next)
		m->l_next->l_prev = m->l_prev;
	m->l_next = NULL;
	m->l_prev = NULL;
}

/* Store the address of _r_debug where a debugger looks for it: the DT_DEBUG
 * entry of the MAIN executable's dynamic section, which the linker reserves
 * with a value of zero for exactly this.
 *
 * Must run before PT_GNU_RELRO is applied -- the dynamic section is inside the
 * region that gets made read-only, so afterwards this store would fault. */
static void rtld_publish_r_debug(dso_t *main_dso, uint64_t interp_base)
{
	_r_debug.r_brk = (Elf64_Addr)(uint64_t)&_dl_debug_state;
	_r_debug.r_ldbase = (Elf64_Addr)interp_base;

	if (!main_dso || !main_dso->dynamic)
		return;
	for (Elf64_Dyn *e = (Elf64_Dyn *)main_dso->dynamic; e->d_tag != DT_NULL;
	     e++) {
		if (e->d_tag == DT_DEBUG) {
			e->d_un.d_ptr = (Elf64_Addr)(uint64_t)&_r_debug;
			break;
		}
	}
}

/* A loaded object known by `name' (a bare name: the one it was loaded under,
 * or its DT_SONAME).  Objects on their way out are not found. */
static dso_t *rtld_find_dso(const char *name)
{
	for (int i = 0; i < g_ndsos; i++) {
		dso_t *d = &g_dsos[i];

		if (!d->live || d->unloading)
			continue;
		if ((d->name && rtld_strcmp(d->name, name) == 0) ||
		    (d->soname && rtld_strcmp(d->soname, name) == 0))
			return d;
	}
	return NULL;
}

/* The loaded object mapped from the file with this identity, or NULL. */
static dso_t *rtld_find_by_id(uint64_t dev, uint64_t ino)
{
	for (int i = 0; i < g_ndsos; i++) {
		dso_t *d = &g_dsos[i];

		if (d->live && !d->unloading && d->has_id && d->st_dev == dev &&
		    d->st_ino == ino)
			return d;
	}
	return NULL;
}

/* A file's identity, from an open descriptor: 0, or -1 if unknown.  Only the
 * first two fields of the stat structure are read (device, inode), which
 * lead it in the C library's layout; the rest is room.  Every filesystem
 * instance reports a device number of its own, so the two name one file. */
static int rtld_file_id(int fd, uint64_t *dev, uint64_t *ino)
{
	uint64_t st[32];

	if (rtld_fstat(fd, st) != 0 || !st[1])
		return -1;
	*dev = st[0];
	*ino = st[1];
	return 0;
}

static dso_t *rtld_alloc_dso(void)
{
	/* Every object the process gains passes through here, whether at start-up
	 * or through dlopen, so this is where the add counter belongs. */
	g_dl_adds++;
	/* Reuse a previously dlclose'd slot (all fields zeroed) if available. */
	for (int i = 0; i < g_ndsos; i++) {
		if (!g_dsos[i].name && !g_dsos[i].symtab && !g_dsos[i].zombie) {
			dso_t *d = &g_dsos[i];
			rtld_memset(d, 0, sizeof(*d));
			d->loading = g_load_active ? ++g_load_seq : 0;
			return d;
		}
	}
	if (g_ndsos >= MAX_DSOS)
		rtld_die("too many shared objects");
	dso_t *d = &g_dsos[g_ndsos];
	rtld_memset(d, 0, sizeof(*d));
	d->loading = g_load_active ? ++g_load_seq : 0;
	/* Published after the slot is clean: the lock-free readers walk up
	 * to g_ndsos. */
	__atomic_store_n(&g_ndsos, g_ndsos + 1, __ATOMIC_RELEASE);
	return d;
}

static size_t rtld_strlen(const char *s)
{
	size_t n = 0;

	while (s[n])
		n++;
	return n;
}

static size_t rtld_page_round(size_t n)
{
	return (n + g_page_size - 1) & ~(size_t)(g_page_size - 1);
}

/* Copy `src` into an object's inline buffer `buf` of `cap` bytes, or into
 * pages of its own when it does not fit (recorded in *map / *map_len for
 * rtld_dso_free_strs).  Returns the copy, or NULL when no memory was to be
 * had -- the caller then records no string rather than a truncated one,
 * which would name a different file or fail every lookup by name. */
static const char *rtld_dso_set_str(char *buf, size_t cap, char **map,
				    size_t *map_len, const char *src)
{
	size_t n = rtld_strlen(src);
	char *dst = buf;

	if (n >= cap) {
		size_t len = rtld_page_round(n + 1);
		void *m = rtld_mmap(NULL, len, PROT_READ | PROT_WRITE,
				    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (m == MAP_FAILED)
			return NULL;
		*map = dst = m;
		*map_len = len;
	}
	rtld_memcpy(dst, src, n + 1);
	return dst;
}

/* Release what rtld_dso_set_str mapped for an object being discarded. */
static void rtld_dso_free_strs(dso_t *d)
{
	if (d->name_map)
		rtld_munmap(d->name_map, d->name_map_len);
	if (d->path_map)
		rtld_munmap(d->path_map, d->path_map_len);
	d->name_map = d->path_map = NULL;
	d->name_map_len = d->path_map_len = 0;
}

/* Release the loader's own allocations for an object being discarded. */
static void rtld_dso_free_extras(dso_t *d)
{
	rtld_free(d->deps, (size_t)d->ndeps * sizeof(dso_t *));
	d->deps = NULL;
	d->ndeps = 0;
	rtld_free(d->search, (size_t)d->nsearch * sizeof(dso_t *));
	d->search = NULL;
	d->nsearch = 0;
	rtld_free(d->reldeps, (size_t)d->reldeps_cap * sizeof(dso_t *));
	d->reldeps = NULL;
	d->nreldeps = d->reldeps_cap = 0;
	rtld_free(d->tlsdesc_args,
		  (size_t)d->tlsdesc_cap * sizeof(struct rtld_tlsdesc_dyn));
	d->tlsdesc_args = NULL;
	d->tlsdesc_n = d->tlsdesc_cap = 0;
	rtld_free(d->defer, (size_t)d->defer_cap * sizeof(*d->defer));
	d->defer = NULL;
	d->ndefer = d->defer_cap = 0;
}

/* ================================================================== */
/*  Parse PT_DYNAMIC                                                  */
/* ================================================================== */

static void rtld_parse_dynamic(dso_t *d)
{
	if (!d->dynamic)
		return;
	uint64_t b = d->base;

	for (const Elf64_Dyn *e = d->dynamic; e->d_tag != DT_NULL; e++) {
		switch (e->d_tag) {
		case DT_STRTAB:
			d->strtab = (const char *)(b + e->d_un.d_ptr);
			break;
		case DT_SYMTAB:
			d->symtab = (const Elf64_Sym *)(b + e->d_un.d_ptr);
			break;
		case DT_STRSZ:
			d->strtab_size = e->d_un.d_val;
			break;
		case DT_SYMENT:
			d->syment = e->d_un.d_val;
			break;
		case DT_RELA:
			d->rela = (const Elf64_Rela *)(b + e->d_un.d_ptr);
			break;
		case DT_RELASZ:
			d->rela_size = e->d_un.d_val;
			break;
		case DT_JMPREL:
			d->jmprel = (const Elf64_Rela *)(b + e->d_un.d_ptr);
			break;
		case DT_PLTRELSZ:
			d->jmprel_size = e->d_un.d_val;
			break;
		case DT_PLTGOT:
			d->pltgot = (uint64_t *)(b + e->d_un.d_ptr);
			break;
		case DT_INIT:
			d->init_fn = (void (*)(void))(b + e->d_un.d_ptr);
			break;
		case DT_FINI:
			d->fini_fn = (void (*)(void))(b + e->d_un.d_ptr);
			break;
		case DT_INIT_ARRAY:
			d->init_array = (void **)(b + e->d_un.d_ptr);
			break;
		case DT_INIT_ARRAYSZ:
			d->init_array_sz = e->d_un.d_val;
			break;
		case DT_FINI_ARRAY:
			d->fini_array = (void **)(b + e->d_un.d_ptr);
			break;
		case DT_FINI_ARRAYSZ:
			d->fini_array_sz = e->d_un.d_val;
			break;
		case DT_FLAGS:
			if (e->d_un.d_val & DF_BIND_NOW)
				d->bind_now = 1;
			if (e->d_un.d_val & DF_SYMBOLIC)
				d->symbolic = 1;
			break;
		case DT_SYMBOLIC:
			d->symbolic = 1;
			break;
		case DT_FLAGS_1:
			if (e->d_un.d_val & DF_1_NOW)
				d->bind_now = 1;
			break;
		case DT_GNU_HASH:
			d->gnu_hash = (const uint32_t *)(b + e->d_un.d_ptr);
			break;
		case DT_HASH:
			d->sysv_hash = (const uint32_t *)(b + e->d_un.d_ptr);
			break;
		case DT_RELR:
			d->relr = (const uint64_t *)(b + e->d_un.d_ptr);
			break;
		case DT_RELRSZ:
			d->relr_size = e->d_un.d_val;
			break;
		case DT_RELRENT:
			/* Always one 64-bit word per entry here. */
			break;
		case DT_VERSYM:
			d->versym = (const uint16_t *)(b + e->d_un.d_ptr);
			break;
		case DT_VERDEF:
			d->verdef = (const Elf64_Verdef *)(b + e->d_un.d_ptr);
			break;
		case DT_VERDEFNUM:
			d->verdefnum = e->d_un.d_val;
			break;
		case DT_VERNEED:
			d->verneed = (const Elf64_Verneed *)(b + e->d_un.d_ptr);
			break;
		case DT_VERNEEDNUM:
			d->verneednum = e->d_un.d_val;
			break;
		case DT_TLSDESC_PLT:
		case DT_TLSDESC_GOT:
			/* Only needed to bind TLS descriptors lazily; they are
			 * all bound at relocation time (rtld_setup_pltgot). */
			break;
		default:
			break;
		}
	}

	/* The search-path strings live in the string table, which may be
	 * named after them; a second pass once it is known. */
	d->rpath = d->runpath = NULL;
	d->soname = NULL;
	if (d->strtab)
		for (const Elf64_Dyn *e = d->dynamic; e->d_tag != DT_NULL; e++) {
			if (e->d_tag == DT_SONAME)
				d->soname = d->strtab + e->d_un.d_val;
			else if (e->d_tag == DT_RPATH)
				d->rpath = d->strtab + e->d_un.d_val;
			else if (e->d_tag == DT_RUNPATH)
				d->runpath = d->strtab + e->d_un.d_val;
			else if (e->d_tag == DT_FLAGS_1 &&
				 (e->d_un.d_val & DF_1_NODELETE))
				d->nodelete = 1;
		}
	/* DT_RPATH is ignored altogether in an object that has DT_RUNPATH. */
	if (d->runpath)
		d->rpath = NULL;

	if (d->gnu_hash) {
		const uint32_t *h = d->gnu_hash;
		d->gnu_nbuckets = h[0];
		d->gnu_symoffset = h[1];
		d->gnu_bloom_size = h[2];
		d->gnu_bloom_shift = h[3];
		d->gnu_bloom = (const uint64_t *)&h[4];
		d->gnu_buckets =
			(const uint32_t *)&d->gnu_bloom[d->gnu_bloom_size];
		d->gnu_chain = &d->gnu_buckets[d->gnu_nbuckets];
	}
	if (d->sysv_hash) {
		d->sysv_nbuckets = d->sysv_hash[0];
		d->sysv_nchain = d->sysv_hash[1];
		d->sysv_buckets = &d->sysv_hash[2];
		d->sysv_chain_tbl = &d->sysv_buckets[d->sysv_nbuckets];
	}
}

/* ================================================================== */
/*  Symbol lookup                                                     */
/* ================================================================== */

static uint32_t gnu_hash_fn(const char *name)
{
	uint32_t h = 5381;
	for (; *name; name++)
		h = (h << 5) + h + (uint8_t)*name;
	return h;
}

/* The ELF (SysV) hash: the DT_HASH buckets and the version records. */
static uint32_t elf_hash_fn(const char *name)
{
	uint32_t h = 0, g;

	for (const char *p = name; *p; p++) {
		h = (h << 4) + (uint8_t)*p;
		g = h & 0xF0000000;
		if (g)
			h ^= g >> 24;
		h &= ~g;
	}
	return h;
}

/* ---- Symbol versions ---------------------------------------------------------
 *
 * A reference names the version it was linked against through its DT_VERSYM
 * entry (an index into its DT_VERNEED records, or into its own DT_VERDEF for
 * a reference to a symbol it defines itself); a definition's DT_VERSYM entry
 * names the version it belongs to, with VERSYM_HIDDEN set for every version
 * of a name but the default one (foo@V1 beside foo@@V2).
 *
 *   - A versioned reference binds to the definition of that version.  An
 *     object without DT_VERSYM satisfies any reference (it predates
 *     versions); a definition outside any named version (index 0 or 1 in an
 *     object that defines no such version) satisfies a reference that is
 *     not restricted to its exact version.
 *   - An unversioned reference (and dlsym) binds to the default
 *     definition: any that is not hidden.  A hidden version is reached only
 *     by naming it (a versioned reference, dlvsym).
 *
 * So a library that keeps the old ABI of a function beside the new one
 * (libva: vaCreateSurfaces@VA_API_0.32.0 and @@VA_API_0.33.0) answers each
 * caller with the one it was built for, whatever order the two have in the
 * hash chain. */
struct rtld_ver {
	const char *name; /* NULL: an unversioned lookup */
	uint32_t hash;    /* elf_hash_fn(name) */
	int exact;        /* only a definition of exactly this version */
};

static const struct rtld_ver g_no_version = { NULL, 0, 0 };

/* The name of version `ndx' that `d' defines (and its hash), or NULL.  The
 * record naming the object itself (VER_FLG_BASE, the index of its
 * unversioned definitions) is no version: a definition there is outside
 * any named version. */
static const char *rtld_verdef_name(const dso_t *d, uint16_t ndx, uint32_t *hash)
{
	const Elf64_Verdef *vd = d->verdef;

	for (uint64_t i = 0; vd && i < d->verdefnum; i++) {
		if ((vd->vd_ndx & VERSYM_VERSION) == ndx && vd->vd_cnt &&
		    !(vd->vd_flags & VER_FLG_BASE)) {
			const Elf64_Verdaux *a =
				(const Elf64_Verdaux *)((const char *)vd + vd->vd_aux);

			*hash = vd->vd_hash;
			return d->strtab + a->vda_name;
		}
		if (!vd->vd_next)
			break;
		vd = (const Elf64_Verdef *)((const char *)vd + vd->vd_next);
	}
	return NULL;
}

/* The version `d''s use of its dynamic symbol `sidx' asks for. */
static struct rtld_ver rtld_ref_version(const dso_t *d, uint64_t sidx)
{
	struct rtld_ver v = g_no_version;
	const Elf64_Verneed *vn = d->verneed;
	uint16_t ndx;

	if (!d->versym)
		return v;
	ndx = d->versym[sidx] & VERSYM_VERSION;
	if (ndx <= VER_NDX_GLOBAL)
		return v;
	for (uint64_t i = 0; vn && i < d->verneednum; i++) {
		const Elf64_Vernaux *a =
			(const Elf64_Vernaux *)((const char *)vn + vn->vn_aux);

		for (uint16_t j = 0; j < vn->vn_cnt; j++) {
			if ((a->vna_other & VERSYM_VERSION) == ndx) {
				v.name = d->strtab + a->vna_name;
				v.hash = a->vna_hash;
				v.exact = (a->vna_other & VERSYM_HIDDEN) != 0;
				return v;
			}
			if (!a->vna_next)
				break;
			a = (const Elf64_Vernaux *)((const char *)a + a->vna_next);
		}
		if (!vn->vn_next)
			break;
		vn = (const Elf64_Verneed *)((const char *)vn + vn->vn_next);
	}
	v.name = rtld_verdef_name(d, ndx, &v.hash);
	return v;
}

/* Whether `d''s definition with symbol index `idx' answers a lookup for
 * version `v'. */
static int rtld_ver_ok(const dso_t *d, uint32_t idx, const struct rtld_ver *v)
{
	uint16_t vs, ndx;
	uint32_t h = 0;
	const char *n;

	if (!d->versym)
		return 1;
	vs = d->versym[idx];
	if (!v->name)
		return !(vs & VERSYM_HIDDEN);
	ndx = vs & VERSYM_VERSION;
	n = rtld_verdef_name(d, ndx, &h);
	if (n && h == v->hash && rtld_strcmp(n, v->name) == 0)
		return 1;
	/* Not of a named version: good for a reference that is not tied to
	 * its exact version, when it is a default definition. */
	return !n && !v->exact && !(vs & VERSYM_HIDDEN);
}

static const Elf64_Sym *gnu_hash_lookup(dso_t *d, const char *name, uint32_t h,
					const struct rtld_ver *v)
{
	if (!d->gnu_hash)
		return NULL;
	uint64_t bw = d->gnu_bloom[(h / 64) % d->gnu_bloom_size];
	uint64_t mask =
		(1ULL << (h % 64)) | (1ULL << ((h >> d->gnu_bloom_shift) % 64));
	if ((bw & mask) != mask)
		return NULL;

	uint32_t idx = d->gnu_buckets[h % d->gnu_nbuckets];
	if (idx == 0)
		return NULL;
	/* Every definition of the name in the chain, until one is of the
	 * version wanted. */
	for (;;) {
		const Elf64_Sym *s = &d->symtab[idx];
		uint32_t ch = d->gnu_chain[idx - d->gnu_symoffset];
		if ((h | 1) == (ch | 1) &&
		    s->st_shndx != SHN_UNDEF &&
		    rtld_strcmp(d->strtab + s->st_name, name) == 0 &&
		    rtld_ver_ok(d, idx, v))
			return s;
		if (ch & 1)
			break;
		idx++;
	}
	return NULL;
}

static const Elf64_Sym *sysv_hash_lookup(dso_t *d, const char *name,
					 const struct rtld_ver *v)
{
	if (!d->sysv_hash)
		return NULL;
	uint32_t h = elf_hash_fn(name);
	uint32_t idx = d->sysv_buckets[h % d->sysv_nbuckets];
	while (idx) {
		const Elf64_Sym *s = &d->symtab[idx];
		if (s->st_shndx != SHN_UNDEF &&
		    rtld_strcmp(d->strtab + s->st_name, name) == 0 &&
		    rtld_ver_ok(d, idx, v))
			return s;
		idx = d->sysv_chain_tbl[idx];
	}
	return NULL;
}

/* ---- Scopes ------------------------------------------------------------------
 *
 * Which definitions an object's symbol lookups may bind to.
 *
 * The GLOBAL scope: the program, then the LD_PRELOAD objects, then everything
 * else loaded with it at start-up in load order (the loader itself last),
 * followed by everything a dlopen(RTLD_GLOBAL) brought in, in the order it was
 * made global.  Every object searches it first.
 *
 * A LOCAL scope: the objects one dlopen() call loaded -- the object named and
 * its dependencies, breadth first (its `search' list).  Objects opened without
 * RTLD_GLOBAL are not in the global scope; each searches the global scope and
 * then the local scope of the dlopen that brought it in (scope_root), so a
 * plugin's lookups find the plugin's own dependencies and nothing another
 * plugin loaded.  A later dlopen(RTLD_GLOBAL) of an object makes it and its
 * dependencies global.
 *
 * The global list is read without the loader lock (lazy binding), so it only
 * grows by appending and an entry is removed by clearing it.  When it is full
 * the live entries are compacted into a new array, which is published in its
 * place; the old one is retired and released only when no reader can still be
 * walking it (rtld_reap). */
struct rtld_scope {
	int n;
	struct rtld_scope *retired_next; /* on g_scope_retired */
	dso_t *v[MAX_DSOS];
};
static struct rtld_scope g_scope0;
static struct rtld_scope *g_gscope = &g_scope0;
static struct rtld_scope *g_scope_retired;

static void rtld_gscope_add(dso_t *d)
{
	struct rtld_scope *s = g_gscope;

	if (d->global)
		return;
	if (s->n == MAX_DSOS) {
		struct rtld_scope *o;
		int k = 0;

		o = rtld_mmap(NULL, rtld_page_round(sizeof(*o)),
			      PROT_READ | PROT_WRITE,
			      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (o == MAP_FAILED)
			rtld_die("out of memory for the global scope");
		for (int i = 0; i < s->n; i++)
			if (s->v[i])
				o->v[k++] = s->v[i];
		o->n = k;
		__atomic_store_n(&g_gscope, o, __ATOMIC_RELEASE);
		/* The first array is static and stays; mapped ones are
		 * released once no reader can be walking them. */
		if (s != &g_scope0) {
			s->retired_next = g_scope_retired;
			g_scope_retired = s;
			__atomic_store_n(&g_zombies, 1, __ATOMIC_RELAXED);
		}
		s = o;
		/* A full array of live objects cannot happen: there are at
		 * most MAX_DSOS of them and `d' is not among the k. */
		if (s->n == MAX_DSOS)
			rtld_die("global scope overflow");
	}
	__atomic_store_n(&s->v[s->n], d, __ATOMIC_RELAXED);
	__atomic_store_n(&s->n, s->n + 1, __ATOMIC_RELEASE);
	d->global = 1;
}

static void rtld_gscope_remove(dso_t *d)
{
	struct rtld_scope *s = g_gscope;

	if (!d->global)
		return;
	for (int i = 0; i < s->n; i++)
		if (s->v[i] == d)
			__atomic_store_n(&s->v[i], NULL, __ATOMIC_RELEASE);
	d->global = 0;
}

/* Release what unloading left behind: the mappings, strings, lists and slots
 * of zombie objects, and retired global-scope arrays.  Under the loader lock.
 * Only when no lock-free reader is active: each became invisible before this
 * runs, so a reader that starts now cannot reach it, and one seen gone was
 * the last that could have.  Otherwise the last reader out, or the next
 * holder of the lock, tries again. */
static void rtld_reap(void)
{
	/* The stores that made them invisible before the look at the count. */
	__atomic_thread_fence(__ATOMIC_SEQ_CST);
	if (__atomic_load_n(&g_readers, __ATOMIC_SEQ_CST))
		return;
	__atomic_store_n(&g_zombies, 0, __ATOMIC_RELAXED);
	for (int i = 0; i < g_ndsos; i++) {
		dso_t *d = &g_dsos[i];

		if (!d->zombie)
			continue;
		rtld_dso_free_extras(d);
		if (d->map_base && d->map_size)
			rtld_munmap((void *)d->map_base, d->map_size);
		rtld_dso_free_strs(d);
		/* A zeroed slot is a free one (rtld_alloc_dso). */
		rtld_memset(d, 0, sizeof(*d));
	}
	while (g_scope_retired) {
		struct rtld_scope *s = g_scope_retired;

		g_scope_retired = s->retired_next;
		rtld_munmap(s, rtld_page_round(sizeof(*s)));
	}
}

/* Build `root''s search list: itself, then its dependencies breadth first,
 * each once.  Under the loader lock.  Returns 0, or -1 without memory. */
static uint32_t g_visit_stamp;

static int rtld_build_search(dso_t *root)
{
	uint32_t cap = 1, n = 0, head = 0;
	dso_t **q;

	if (root->search)
		return 0;
	/* Bound: the whole object table. */
	for (int i = 0; i < g_ndsos; i++)
		if (g_dsos[i].name || g_dsos[i].symtab)
			cap++;
	q = rtld_alloc((size_t)cap * sizeof(dso_t *));
	if (!q)
		return -1;
	if (++g_visit_stamp == 0)
		g_visit_stamp = 1;
	q[n++] = root;
	root->visit = g_visit_stamp;
	while (head < n) {
		dso_t *x = q[head++];

		for (uint32_t j = 0; j < x->ndeps; j++) {
			dso_t *y = x->deps[j];

			if (!y || y->visit == g_visit_stamp || n >= cap)
				continue;
			y->visit = g_visit_stamp;
			q[n++] = y;
		}
	}
	/* The recorded length is the allocation's (rtld_free needs it); the
	 * entries past the last one found are NULL and every walker skips
	 * them.  Published by the release store of whoever names this list
	 * as a scope. */
	root->nsearch = cap;
	root->search = q;
	return 0;
}

typedef struct {
	const Elf64_Sym *sym;
	dso_t *dso;
} sym_result_t;

/* A defined symbol of that name and version in one object, or NULL. */
static const Elf64_Sym *rtld_sym_in(dso_t *d, const char *name, uint32_t gh,
				    const struct rtld_ver *v)
{
	const Elf64_Sym *sym;

	if (!d->symtab || !d->strtab)
		return NULL;
	sym = d->gnu_hash ? gnu_hash_lookup(d, name, gh, v) :
			    sysv_hash_lookup(d, name, v);
	if (!sym || sym->st_shndx == SHN_UNDEF)
		return NULL;
	return sym;
}

/* Search `n' objects in order.  A GLOBAL (or UNIQUE) definition ends the
 * search and returns 1; the first WEAK one is remembered in *res in case
 * nothing stronger follows. */
static int rtld_search_list(dso_t *const *v, uint32_t n, const char *name,
			    uint32_t gh, const struct rtld_ver *ver,
			    const dso_t *skip, sym_result_t *res)
{
	for (uint32_t i = 0; i < n; i++) {
		dso_t *d = __atomic_load_n(&v[i], __ATOMIC_ACQUIRE);
		const Elf64_Sym *sym;
		uint8_t bind;

		if (!d || d == skip || !rtld_is_live(d))
			continue;
		sym = rtld_sym_in(d, name, gh, ver);
		if (!sym)
			continue;
		bind = ELF64_ST_BIND(sym->st_info);
		if (bind == STB_GLOBAL || bind == STB_GNU_UNIQUE) {
			res->sym = sym;
			res->dso = d;
			return 1;
		}
		if (bind == STB_WEAK && !res->sym) {
			res->sym = sym;
			res->dso = d;
		}
	}
	return 0;
}

/* The one process-wide instance of a STB_GNU_UNIQUE symbol: the definition in
 * the first loaded object that has one.  That object can never be unloaded
 * again once something else is bound to it. */
static sym_result_t rtld_unique(const char *name, uint32_t gh,
				const struct rtld_ver *ver, const dso_t *req,
				sym_result_t found)
{
	int n = __atomic_load_n(&g_ndsos, __ATOMIC_ACQUIRE);

	for (int i = 0; i < n; i++) {
		dso_t *d = &g_dsos[i];
		const Elf64_Sym *sym;

		if (!rtld_is_live(d))
			continue;
		sym = rtld_sym_in(d, name, gh, ver);
		if (sym && ELF64_ST_BIND(sym->st_info) == STB_GNU_UNIQUE) {
			found.sym = sym;
			found.dso = d;
			break;
		}
	}
	if (found.dso != req)
		__atomic_store_n(&found.dso->nodelete, 1, __ATOMIC_RELAXED);
	return found;
}

/* Resolve `name' of version `ver' for a lookup made by `req' (NULL: the
 * global scope alone), never answering with `skip'. */
static sym_result_t rtld_lookup_symbol(const char *name, const struct rtld_ver *ver,
				       dso_t *req, const dso_t *skip)
{
	sym_result_t res = { NULL, NULL };
	uint32_t gh = gnu_hash_fn(name);
	struct rtld_scope *s = __atomic_load_n(&g_gscope, __ATOMIC_ACQUIRE);
	int n = __atomic_load_n(&s->n, __ATOMIC_ACQUIRE);

	/* DT_SYMBOLIC: an object linked that way binds its own symbol uses to
	 * its own definitions first, whatever precedes it in the scope. */
	if (req && req->symbolic && req != skip) {
		dso_t *self = req;

		if (rtld_search_list(&self, 1, name, gh, ver, skip, &res))
			goto found;
	}
	if (!rtld_search_list(s->v, (uint32_t)n, name, gh, ver, skip, &res) && req) {
		dso_t *root = __atomic_load_n(&req->scope_root, __ATOMIC_ACQUIRE);

		if (root && root->search)
			rtld_search_list(root->search, root->nsearch, name, gh,
					 ver, skip, &res);
	}
found:
	if (res.sym && ELF64_ST_BIND(res.sym->st_info) == STB_GNU_UNIQUE)
		res = rtld_unique(name, gh, ver, req, res);
	return res;
}

/* The address a use of a found symbol binds to.  For an exported
 * STT_GNU_IFUNC that is not st_value itself but what the resolver there
 * returns; on this architecture the resolver takes no arguments and finds the
 * processor's features itself (cpuid), as the ABI specifies. */
static uint64_t rtld_sym_addr(sym_result_t sr)
{
	uint64_t a = sr.dso->base + sr.sym->st_value;

	if (ELF64_ST_TYPE(sr.sym->st_info) == STT_GNU_IFUNC)
		a = ((uint64_t(*)(void))a)();
	return a;
}

/* ================================================================== */
/*  Relocation engine                                                 */
/* ================================================================== */

/* Apply DT_RELR: each even entry is the address of a word to which the load
 * base is added (and the start of the run that follows); each odd entry is a
 * bitmap of the 63 words after the current run start, bit i+1 marking word i. */
static void rtld_dso_bounds(const dso_t *d, uint64_t *start, uint64_t *end);

/* Every word named has to lie inside the object's own loaded image: a table
 * that says otherwise is corrupt, and following it would add the base to
 * whatever else happens to be mapped there. */
static void rtld_apply_relr(dso_t *d)
{
	const uint64_t *r = d->relr;
	const uint64_t *end = r + d->relr_size / sizeof(uint64_t);
	uint64_t *where = NULL;
	uint64_t lo = 0, hi = ~0ULL;

	if (d->phdrs && d->phnum)
		rtld_dso_bounds(d, &lo, &hi);
	for (; r < end; r++) {
		uint64_t e = *r;

		if (!(e & 1)) {
			where = (uint64_t *)(d->base + e);
			if ((uint64_t)where < lo || (uint64_t)where > hi - 8)
				rtld_die("DT_RELR address outside the object");
			*where++ += d->base;
			continue;
		}
		if (!where)
			rtld_die("DT_RELR bitmap before any address");
		uint64_t *p = where;
		for (e >>= 1; e; e >>= 1, p++) {
			if (!(e & 1))
				continue;
			if ((uint64_t)p < lo || (uint64_t)p > hi - 8)
				rtld_die("DT_RELR bitmap outside the object");
			*p += d->base;
		}
		where += 63;
	}
}

static void rtld_tls_report(dso_t *d, const char *what, const char *sym)
{
	rtld_write_str("ld-likeos.so: ");
	rtld_write_str(d->name ? d->name : "?");
	rtld_write_str(what);
	rtld_write_str(sym);
	rtld_write_str("\n");
}

/* An argument block for one of `d''s dynamic TLS descriptors.  Sized for all
 * of them at the first need, since descriptors keep pointing at their block
 * for the life of the object and the array can therefore never move. */
static struct rtld_tlsdesc_dyn *rtld_tlsdesc_arg(dso_t *d)
{
	if (!d->tlsdesc_args) {
		uint32_t n = 0;
		const Elf64_Rela *lists[2] = { d->rela, d->jmprel };
		uint64_t sizes[2] = { d->rela_size, d->jmprel_size };

		for (int l = 0; l < 2; l++)
			for (uint64_t i = 0; lists[l] && i < sizes[l] / sizeof(Elf64_Rela);
			     i++)
				if (ELF64_R_TYPE(lists[l][i].r_info) ==
				    R_X86_64_TLSDESC)
					n++;
		d->tlsdesc_args =
			rtld_alloc((size_t)n * sizeof(struct rtld_tlsdesc_dyn));
		if (!d->tlsdesc_args)
			rtld_die("out of memory for TLS descriptors");
		d->tlsdesc_cap = n;
		d->tlsdesc_n = 0;
	}
	if (d->tlsdesc_n >= d->tlsdesc_cap)
		rtld_die("TLS descriptor count changed");
	return &d->tlsdesc_args[d->tlsdesc_n++];
}

static sym_result_t rtld_bind_lookup(dso_t *d, uint64_t sidx);

/* Fill the descriptor at `tgt' (function, argument) for one relocation. */
static void rtld_bind_tlsdesc(dso_t *d, const Elf64_Rela *rel, uint64_t *tgt)
{
	uint64_t sidx = ELF64_R_SYM(rel->r_info);
	dso_t *td = d;
	uint64_t val = (uint64_t)rel->r_addend;

	if (sidx) {
		const Elf64_Sym *sym = &d->symtab[sidx];
		const char *name = d->strtab + sym->st_name;
		sym_result_t sr = rtld_bind_lookup(d, sidx);

		if (!sr.sym) {
			if (ELF64_ST_BIND(sym->st_info) != STB_WEAK)
				rtld_tls_report(d, ": undefined symbol: ", name);
			/* tp + result == the addend: a null pointer plus it. */
			tgt[1] = val;
			tgt[0] = (uint64_t)_dl_tlsdesc_undefweak;
			return;
		}
		td = sr.dso;
		val += sr.sym->st_value;
	}
	if (!td->tls_modid) {
		rtld_tls_report(d, ": TLS descriptor for an object without TLS: ",
				td->name ? td->name : "?");
		tgt[1] = val;
		tgt[0] = (uint64_t)_dl_tlsdesc_undefweak;
		return;
	}
	if (!td->tls_dynamic) {
		/* A slice of the static area, at the same offset in every
		 * thread: the descriptor carries the answer. */
		tgt[1] = (uint64_t)(td->tls_offset + (int64_t)val);
		tgt[0] = (uint64_t)_dl_tlsdesc_return;
		return;
	}
	struct rtld_tlsdesc_dyn *a = rtld_tlsdesc_arg(d);

	a->module = (uint64_t)td->tls_modid;
	a->offset = val;
	tgt[1] = (uint64_t)a;
	tgt[0] = (uint64_t)_dl_tlsdesc_dynamic;
}

static void rtld_relocate(dso_t *d);

/* Keep `r' for the end of `d''s relocation (see dso_t.defer). */
static void rtld_defer(dso_t *d, const Elf64_Rela *r)
{
	if (d->ndefer == d->defer_cap) {
		uint32_t cap = d->defer_cap ? d->defer_cap * 2 : 16;
		const Elf64_Rela **v = rtld_alloc((size_t)cap * sizeof(*v));

		if (!v)
			rtld_die("out of memory for deferred relocations");
		for (uint32_t i = 0; i < d->ndefer; i++)
			v[i] = d->defer[i];
		rtld_free(d->defer, (size_t)d->defer_cap * sizeof(*v));
		d->defer = v;
		d->defer_cap = cap;
	}
	d->defer[d->ndefer++] = r;
}

/* Could `o' be unloaded at all (by a dlclose)? */
static int rtld_unloadable(const dso_t *o)
{
	return !__atomic_load_n(&o->nodelete, __ATOMIC_RELAXED) &&
	       !o->is_main && o != g_rtld_dso;
}

/* `d' has bound a symbol to `def': keep `def' loaded for as long as `d' is.
 * Under the loader lock.  Nothing to do for a dependency of `d', which is
 * kept anyway, or for an object that is never unloaded. */
static void rtld_note_binding(dso_t *d, dso_t *def)
{
	if (!def || def == d || !rtld_unloadable(def))
		return;
	for (uint32_t i = 0; i < d->ndeps; i++)
		if (d->deps[i] == def)
			return;
	for (uint32_t i = 0; i < d->nreldeps; i++)
		if (d->reldeps[i] == def)
			return;
	if (d->nreldeps == d->reldeps_cap) {
		uint32_t cap = d->reldeps_cap ? d->reldeps_cap * 2 : 4;
		dso_t **v = rtld_alloc((size_t)cap * sizeof(*v));

		if (!v) {
			/* Cannot record it: never unload it instead. */
			__atomic_store_n(&def->nodelete, 1, __ATOMIC_RELAXED);
			return;
		}
		for (uint32_t i = 0; i < d->nreldeps; i++)
			v[i] = d->reldeps[i];
		rtld_free(d->reldeps, (size_t)d->reldeps_cap * sizeof(*v));
		d->reldeps = v;
		d->reldeps_cap = cap;
	}
	d->reldeps[d->nreldeps++] = def;
}

/* The lookup for `d''s use of its dynamic symbol `sidx', made while
 * relocating `d', with the binding recorded. */
static sym_result_t rtld_bind_lookup(dso_t *d, uint64_t sidx)
{
	struct rtld_ver ver = rtld_ref_version(d, sidx);
	sym_result_t sr = rtld_lookup_symbol(d->strtab + d->symtab[sidx].st_name,
					     &ver, d, NULL);

	if (sr.sym && sr.dso)
		rtld_note_binding(d, sr.dso);
	return sr;
}

/* May a binding to `sr' be made now?  Anything but an STT_GNU_IFUNC, yes.
 * An IFUNC's resolver runs at bind time and may read its own object's GOT,
 * so that object has to be relocated first: relocated here and now if nobody
 * has started on it yet, else (it is the object being relocated, or one up
 * the chain of a dependency cycle) the binding waits for the deferred pass.
 * `final': that pass, which binds whatever the state. */
static int rtld_ifunc_ready(sym_result_t sr, int final)
{
	dso_t *o = sr.dso;

	if (final || ELF64_ST_TYPE(sr.sym->st_info) != STT_GNU_IFUNC)
		return 1;
	if (!o->reloc_started)
		rtld_relocate(o);
	return o->relocated || o->reloc_body_done;
}

static void rtld_apply_relocs(dso_t *d, const Elf64_Rela *rel, size_t sz,
			      int final)
{
	size_t n = sz / sizeof(Elf64_Rela);

	for (size_t i = 0; i < n; i++) {
		uint64_t type = ELF64_R_TYPE(rel[i].r_info);
		uint64_t sidx = ELF64_R_SYM(rel[i].r_info);
		uint64_t *tgt = (uint64_t *)(d->base + rel[i].r_offset);

		switch (type) {
		case R_X86_64_RELATIVE:
			*tgt = d->base + rel[i].r_addend;
			break;

		case R_X86_64_GLOB_DAT:
		case R_X86_64_JUMP_SLOT: {
			const Elf64_Sym *sym = &d->symtab[sidx];
			sym_result_t sr = rtld_bind_lookup(d, sidx);
			if (sr.sym && !rtld_ifunc_ready(sr, final)) {
				rtld_defer(d, &rel[i]);
				break;
			}
			if (sr.sym)
				*tgt = rtld_sym_addr(sr);
			else if (ELF64_ST_BIND(sym->st_info) == STB_WEAK)
				*tgt = 0;
			else {
				/* Name the object too: with a couple of dozen
				 * libraries loaded, the symbol alone does not
				 * say which one failed to resolve. */
				rtld_write_str("ld-likeos.so: ");
				rtld_write_str(d->name ? d->name : "?");
				rtld_write_str(": undefined symbol: ");
				rtld_write_str(d->strtab + sym->st_name);
				rtld_write_str("\n");
				*tgt = 0;
			}
			break;
		}

		case R_X86_64_64: {
			sym_result_t sr = rtld_bind_lookup(d, sidx);
			if (sr.sym && !rtld_ifunc_ready(sr, final)) {
				rtld_defer(d, &rel[i]);
				break;
			}
			if (sr.sym)
				*tgt = rtld_sym_addr(sr) + rel[i].r_addend;
			break;
		}

		case R_X86_64_COPY: {
			const Elf64_Sym *sym = &d->symtab[sidx];
			struct rtld_ver ver = rtld_ref_version(d, sidx);
			sym_result_t sr = rtld_lookup_symbol(
				d->strtab + sym->st_name, &ver, d, d);
			if (sr.sym && sr.dso)
				rtld_memcpy(tgt,
					    (const void *)(sr.dso->base +
							   sr.sym->st_value),
					    sr.sym->st_size);
			break;
		}

		case R_X86_64_DTPMOD64:
			if (sidx == 0) {
				*tgt = d->tls_modid;
				break;
			}
			{
				sym_result_t sr = rtld_bind_lookup(d, sidx);
				*tgt = (sr.sym && sr.dso) ? sr.dso->tls_modid :
							    d->tls_modid;
			}
			break;

		case R_X86_64_DTPOFF64:
			if (sidx == 0) {
				*tgt = rel[i].r_addend;
				break;
			}
			{
				/* Resolve the symbol, exactly as DTPMOD64 just
				 * above and TPOFF64 just below both do.  The
				 * offset wanted here is the variable's place
				 * inside the TLS block of whichever object
				 * DEFINES it -- and when the reference is to
				 * another library's variable, this object's
				 * own entry for it is UND with st_value 0.
				 *
				 * Reading st_value straight out of d->symtab
				 * therefore yielded 0 for every cross-object
				 * general-dynamic access, silently: the pair
				 * (module, offset) named the right module and
				 * the wrong slot, so a write landed at the
				 * front of that module's block and the owning
				 * library read its variable back as zero.
				 *
				 * WebKit hit this on std::__once_call, which
				 * libstdc++ places at offset 0x10.  WebKit's
				 * webkitInitialize() stores its lambda there
				 * through __tls_get_addr and calls
				 * pthread_once(&flag, __once_proxy); the proxy
				 * reads __once_call back from 0x10, found the
				 * zero this left, and tail-jumped to it.  Both
				 * WebKit and Claws Mail died at RIP=0 with
				 * pthread_once's return address on the stack
				 * and nothing to say why. */
				const Elf64_Sym *sym = &d->symtab[sidx];
				sym_result_t sr = rtld_bind_lookup(d, sidx);
				uint64_t sv = sr.sym ? sr.sym->st_value :
						       sym->st_value;
				*tgt = sv + rel[i].r_addend;
			}
			break;

		case R_X86_64_TPOFF64:
			if (sidx == 0) {
				*tgt = d->tls_offset + rel[i].r_addend;
				break;
			}
			{
				const Elf64_Sym *sym = &d->symtab[sidx];
				sym_result_t sr = rtld_bind_lookup(d, sidx);
				dso_t *td = (sr.sym && sr.dso) ? sr.dso : d;
				uint64_t sv = sr.sym ? sr.sym->st_value :
						       sym->st_value;
				/* A fixed offset from the thread pointer exists
				 * only for a module with a slice of the static
				 * area; one reached through the DTV has none. */
				if (td->tls_dynamic)
					rtld_tls_report(d,
							": initial-exec access to "
							"dynamic TLS: ",
							d->strtab + sym->st_name);
				*tgt = td->tls_offset + sv + rel[i].r_addend;
			}
			break;

		/* IRELATIVE: the addend is a resolver function in this object.
		 * Call it and store what it returns.  Skipping these (as the
		 * default case used to) leaves a NULL where a function pointer
		 * belongs, and the crash lands far from the cause. */
		case R_X86_64_IRELATIVE: {
			/* Only once everything else in the object is done:
			 * the resolver may read data that is relocated. */
			if (!final) {
				rtld_defer(d, &rel[i]);
				break;
			}
			uint64_t (*resolver)(void) =
				(uint64_t(*)(void))(d->base + rel[i].r_addend);
			*tgt = resolver();
			break;
		}

		case R_X86_64_TLSDESC:
			rtld_bind_tlsdesc(d, &rel[i], tgt);
			break;

		case R_X86_64_NONE:
			break;

		default:
			/* Say so rather than silently leaving the slot as it
			 * was: an unhandled relocation type otherwise shows up
			 * as an inexplicable jump to a wild address. */
			rtld_write_str("ld-likeos.so: ");
			rtld_write_str(d->name ? d->name : "?");
			rtld_write_str(": unhandled relocation type\n");
			break;
		}
	}
}

/* ================================================================== */
/*  TLS                                                               */
/* ================================================================== */

/* Hand out a slice of the static TLS block.
 *
 * ORDER IS PART OF THE ABI.  The main executable must be assigned FIRST, so
 * that its block sits immediately below the thread pointer.  Its __thread
 * accesses are compiled local-exec (R_X86_64_TPOFF32), which the *static*
 * linker resolves to constant offsets on exactly that assumption — there is no
 * dynamic relocation left for us to adjust.  Assign a library ahead of the
 * executable and every one of those accesses silently reads the wrong slice.
 * _dl_main() therefore calls this for main_dso before loading any DT_NEEDED
 * library; do not reorder it. */
/* Does this object reach its own __thread data by a fixed offset from the
 * thread pointer?  True when it carries an initial-exec relocation, which
 * only a static slice can satisfy -- see RTLD_TLS_SURPLUS.  Called before
 * relocation, on the tables rtld_parse_dynamic() has already found. */
static int rtld_needs_static_tls(const dso_t *d)
{
	const Elf64_Rela *r;
	uint64_t n;

	if (d->rela && d->rela_size) {
		r = d->rela;
		n = d->rela_size / sizeof(*r);
		for (uint64_t i = 0; i < n; i++)
			if (ELF64_R_TYPE(r[i].r_info) == R_X86_64_TPOFF64)
				return 1;
	}
	if (d->jmprel && d->jmprel_size) {
		r = d->jmprel;
		n = d->jmprel_size / sizeof(*r);
		for (uint64_t i = 0; i < n; i++)
			if (ELF64_R_TYPE(r[i].r_info) == R_X86_64_TPOFF64)
				return 1;
	}
	return 0;
}

/* ---- The TLS module table ---------------------------------------------- */

static size_t rtld_page_round(size_t n);

static size_t rtld_tls_mods_bytes(uint64_t cap)
{
	return rtld_page_round(cap * sizeof(struct rtld_tls_mod));
}

/* Room for ids up to `need'.  Under g_tls_lock; every reader of the table
 * holds it too, so the old copy can go at once. */
static int rtld_tls_mods_grow(uint64_t need)
{
	uint64_t cap = g_tls_mods_cap ? g_tls_mods_cap : 64;
	void *m;

	while (cap <= need)
		cap *= 2;
	m = rtld_mmap(NULL, rtld_tls_mods_bytes(cap), PROT_READ | PROT_WRITE,
		      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (m == MAP_FAILED)
		return -1;
	if (g_tls_mods) {
		rtld_memcpy(m, g_tls_mods,
			    g_tls_mods_cap * sizeof(struct rtld_tls_mod));
		rtld_munmap(g_tls_mods, rtld_tls_mods_bytes(g_tls_mods_cap));
	}
	g_tls_mods = m;
	g_tls_mods_cap = cap;
	return 0;
}

/* Every change to the table moves the generation on, so that each thread's
 * DTV drops what that change made stale the next time it is consulted. */
static uint64_t rtld_tls_gen_bump(void)
{
	uint64_t g = rtld_g_tls_gen + 1;

	__atomic_store_n(&rtld_g_tls_gen, g, __ATOMIC_RELEASE);
	return g;
}

/* Give `d' the lowest free module id.  Ids are reused once dlclose() has given
 * them back; that is safe because every thread's vector is checked against the
 * generation before a slot is trusted, and a slot whose module changed since
 * is dropped then (rtld_tls_slow). */
static int rtld_tls_mod_add(dso_t *d)
{
	uint64_t id, sigs;
	struct rtld_tls_mod *m;

	rtld_tls_lock(&sigs);
	for (id = 1; id < g_tls_mods_cap; id++)
		if (!g_tls_mods[id].in_use)
			break;
	if (id >= g_tls_mods_cap && rtld_tls_mods_grow(id) != 0) {
		rtld_tls_unlock(sigs);
		return -1;
	}
	m = &g_tls_mods[id];
	m->image = d->tls_image;
	m->filesz = d->tls_filesz;
	m->memsz = d->tls_memsz;
	m->align = d->tls_align;
	m->offset = d->tls_offset;
	m->dynamic = d->tls_dynamic;
	m->in_use = 1;
	m->gen = rtld_tls_gen_bump();
	if (id > g_tls_max_modid)
		g_tls_max_modid = id;
	rtld_tls_unlock(sigs);
	d->tls_modid = (int)id;
	return 0;
}

/* Give back `d''s module id: the object is going away. */
static void rtld_tls_mod_remove(dso_t *d)
{
	uint64_t id = (uint64_t)d->tls_modid, sigs;

	if (!d->tls_modid)
		return;
	rtld_tls_lock(&sigs);
	if (id < g_tls_mods_cap && g_tls_mods[id].in_use) {
		g_tls_mods[id].in_use = 0;
		g_tls_mods[id].gen = rtld_tls_gen_bump();
	}
	rtld_tls_unlock(sigs);
	d->tls_modid = 0;
}

/* Returns 0, or -1 when the object cannot be given the TLS it needs. */
static int rtld_assign_tls(dso_t *d)
{
	if (!d->tls_memsz)
		return 0;

	/* Arrived through dlopen, after every thread's block was sized.
	 *
	 * Unless it needs a fixed offset (initial-exec), give it no static
	 * slice at all: its blocks are allocated per thread on first access
	 * and found through the DTV, so its size is bounded by nothing here
	 * and it competes with no other object. */
	if (g_tls_initialised && !rtld_needs_static_tls(d)) {
		d->tls_dynamic = 1;
		d->tls_offset = 0;
		return rtld_tls_mod_add(d);
	}

	/* Use the object's OWN p_align, never a rounded-up minimum.  For
	 * local-exec accesses the static linker has already burned the offset
	 * into the instruction stream as
	 *
	 *     tpoff = offset_in_segment - align_up(p_memsz, p_align)
	 *
	 * so the slice has to be sized by that same formula.  Substituting a
	 * 16-byte floor here (p_align is commonly 4 or 8) moves the image a few
	 * bytes away from where every one of those instructions expects it, and
	 * the reads land just past the end of the data. */
	uint64_t a = d->tls_align ? d->tls_align : 1;

	/* The BLOCK alignment is a separate question: the thread pointer keeps
	 * a 16-byte floor so the TCB at tp stays suitably aligned.  Raising it
	 * after the block exists would mean nothing to running threads, so a
	 * late object asking for more than the block has is refused below. */
	if (!g_tls_initialised && a > g_tls_static_align)
		g_tls_static_align = a;

	uint64_t want = (g_tls_static_size + d->tls_memsz + a - 1) & ~(a - 1);

	/* Objects loaded after the block was laid out (dlopen) can only be
	 * given space that was already reserved as surplus — the block cannot
	 * grow, because every thread already has one at a fixed size.
	 *
	 * Then the object cannot be loaded at all: its initial-exec accesses
	 * would reach whatever lies at the offsets it was linked for.  Only a
	 * dlopen gets here (the block is laid out after start-up has loaded
	 * everything), and the dlopen fails and undoes the load. */
	if (g_tls_initialised &&
	    (want > g_tls_static_limit || a > g_tls_static_align)) {
		rtld_write_str("ld-likeos.so: ");
		rtld_write_str(d->name ? d->name : "?");
		rtld_write_str(": no static TLS space left for this object\n");
		d->tls_memsz = 0;
		d->tls_offset = 0;
		return -1;
	}

	g_tls_static_size = want;
	d->tls_offset = -(int64_t)g_tls_static_size; /* variant-II */

	/* Already-running threads have a block whose images were copied at
	 * creation, so a late arrival must have its slice filled in every one
	 * of them -- but NOT yet: this runs at load time, before the object is
	 * relocated, and a TLS initialiser can carry a dynamic
	 * relocation of its own -- Mesa's libGL starts its per-thread context
	 * pointer at `&dummyContext', which is an R_X86_64_RELATIVE into
	 * .tdata.  Copied here, the slice held the link-time address, every
	 * glX call compared it against the relocated one, missed, and
	 * dereferenced it (GTK's first GL context creation took the browser down).
	 * The copy is made by rtld_tls_fill_static() once the relocation pass
	 * is over. */
	if (g_tls_initialised)
		d->tls_needs_init = 1;
	return rtld_tls_mod_add(d);
}

/* ---- The per-thread vector ------------------------------------------------ */

/* Where this thread's vector pointer lives: the bottom of its reservation;
 * valid for any thread whose block was sized by _rtld_tls_size(). */
static struct rtld_dtv **rtld_dtv_ptr(uint64_t tp)
{
	return (struct rtld_dtv **)(tp - rtld_g_tls_reserved);
}

static struct rtld_dtv *rtld_dtv_inline(uint64_t tp)
{
	return (struct rtld_dtv *)(tp - rtld_g_tls_reserved + 8);
}

/* Replace the thread's vector by one with at least `need' slots. */
static struct rtld_dtv *rtld_dtv_grow(uint64_t tp, struct rtld_dtv *dtv,
				      uint64_t need)
{
	uint64_t cap = dtv->cap * 2;
	size_t len;
	struct rtld_dtv *nd;

	if (cap < need)
		cap = need;
	len = rtld_page_round(sizeof(struct rtld_dtv) +
			      cap * sizeof(struct rtld_dtv_slot));
	cap = (len - sizeof(struct rtld_dtv)) / sizeof(struct rtld_dtv_slot);
	nd = rtld_mmap(NULL, len, PROT_READ | PROT_WRITE,
		       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (nd == MAP_FAILED)
		rtld_die("out of memory for a thread's TLS vector");
	nd->gen = dtv->gen;
	nd->cap = cap;
	nd->map_len = len;
	rtld_memcpy(nd->slot, dtv->slot, dtv->cap * sizeof(struct rtld_dtv_slot));
	*rtld_dtv_ptr(tp) = nd;
	if (dtv->map_len)
		rtld_munmap(dtv, dtv->map_len);
	return nd;
}

/* ---- The thread list ------------------------------------------------------ */

static struct rtld_thread_node *rtld_thread_node(uint64_t tp)
{
	return (struct rtld_thread_node *)(tp - rtld_g_tls_reserved +
					   RTLD_DTV_BYTES);
}

/* Put the thread with pointer `tp' on the list (once).  Under g_tls_lock. */
static void rtld_thread_add(uint64_t tp)
{
	struct rtld_thread_node *n = rtld_thread_node(tp);

	for (uint64_t t = g_threads; t; t = rtld_thread_node(t)->next)
		if (t == tp)
			return;
	n->prev = 0;
	n->next = g_threads;
	if (g_threads)
		rtld_thread_node(g_threads)->prev = tp;
	g_threads = tp;
}

/* Take it off again (it is going away).  Under g_tls_lock. */
static void rtld_thread_remove(uint64_t tp)
{
	struct rtld_thread_node *n = rtld_thread_node(tp);
	uint64_t t;

	for (t = g_threads; t && t != tp; t = rtld_thread_node(t)->next)
		;
	if (!t)
		return; /* not on it */
	if (n->prev)
		rtld_thread_node(n->prev)->next = n->next;
	else
		g_threads = n->next;
	if (n->next)
		rtld_thread_node(n->next)->prev = n->prev;
	n->next = n->prev = 0;
}

/* Fill `d''s slice of the static area -- a module that arrived through dlopen
 * and needs a fixed offset from the thread pointer -- in EVERY thread the
 * loader knows of, from its now relocated image.  A thread created meanwhile
 * copied the image at creation under the same lock, either before this (and
 * is refilled here) or after it (and copied the relocated one). */
static void rtld_tls_fill_static(dso_t *d)
{
	uint64_t sigs;

	if (!d->tls_memsz || d->tls_dynamic)
		return;
	rtld_tls_lock(&sigs);
	for (uint64_t t = g_threads; t; t = rtld_thread_node(t)->next) {
		uint8_t *slice = (uint8_t *)t + d->tls_offset;

		rtld_memset(slice, 0, d->tls_memsz);
		if (d->tls_filesz && d->tls_image)
			rtld_memcpy(slice, (const void *)d->tls_image,
				    d->tls_filesz);
	}
	rtld_tls_unlock(sigs);
}

/* Set up a thread's vector: every static module's slot pointing at this
 * thread's slice, the rest empty.  A dynamic module's slot stays empty until
 * the thread first asks for it (see __tls_get_addr), because most threads
 * never touch most modules.  Under g_tls_lock. */
static void rtld_dtv_setup(uint64_t tp)
{
	struct rtld_dtv *dtv = rtld_dtv_inline(tp);

	rtld_memset(dtv, 0, RTLD_DTV_BYTES - 8);
	dtv->cap = RTLD_DTV_INLINE;
	*rtld_dtv_ptr(tp) = dtv;
	if (g_tls_max_modid >= dtv->cap)
		dtv = rtld_dtv_grow(tp, dtv, g_tls_max_modid + 1);
	for (uint64_t id = 1; id <= g_tls_max_modid; id++) {
		struct rtld_tls_mod *m = &g_tls_mods[id];

		if (m->in_use && !m->dynamic)
			dtv->slot[id].ptr = tp + (uint64_t)m->offset;
	}
	dtv->gen = rtld_g_tls_gen;
}

/* Lay out the initial thread's TLS block.
 *
 * Variant-II layout, which is what x86-64 __thread accesses assume:
 *
 *     [ DTV ][ surplus ][ static TLS ][ tp ][ TCB ... ]
 *                         negative offsets    %fs:0 = self-pointer = libc's
 *                                             struct __pthread
 *
 * The TCB deliberately lives inside this allocation.  libc used to point %fs
 * at a struct in its own .bss instead, which meant whichever of the two ran
 * last won: with libc winning, every __thread access at %fs:-N landed in
 * unrelated .bss.  Reserving RTLD_TCB_RESERVE bytes at the thread pointer lets
 * both live at the same address without fighting over it.
 *
 * Runs exactly once.  dlopen() used to call this again and hand the process a
 * brand-new block, silently discarding every thread's existing TLS. */
static void rtld_init_tls(void)
{
	uint64_t sigs;

	if (g_tls_initialised)
		return;

	/* Round the static area up, then add the dlopen surplus so late
	 * arrivals have somewhere to go. */
	uint64_t stat_sz = (g_tls_static_size + g_tls_static_align - 1) &
			   ~(g_tls_static_align - 1);
	uint64_t reserved = stat_sz + RTLD_TLS_SURPLUS;
	reserved = (reserved + g_tls_static_align - 1) &
		   ~(g_tls_static_align - 1);
	/* The DTV goes UNDERNEATH the static area, at the bottom of the
	 * reservation: static offsets are negative from the thread pointer
	 * and must keep the addresses they were resolved to, so nothing may
	 * be inserted between them and tp.  Every thread's block is sized
	 * through _rtld_tls_size(), so every thread gets one. */
	g_tls_static_limit = reserved;
	reserved += RTLD_RESV_BYTES;
	reserved = (reserved + g_tls_static_align - 1) &
		   ~(g_tls_static_align - 1);
	uint64_t total = reserved + RTLD_TCB_RESERVE;

	void *blk = rtld_mmap(NULL, total + g_page_size, PROT_READ | PROT_WRITE,
			      MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (blk == MAP_FAILED)
		rtld_die("cannot allocate TLS block");
	rtld_memset(blk, 0, total);

	uint8_t *tp = (uint8_t *)blk + reserved;
	*(uint64_t *)tp = (uint64_t)tp; /* self-pointer */

	rtld_g_tls_reserved = reserved;
	g_tls_initialised = 1;
	rtld_tls_lock(&sigs);
	rtld_dtv_setup((uint64_t)tp);
	rtld_thread_add((uint64_t)tp);
	rtld_tls_unlock(sigs);

	for (int i = 0; i < g_ndsos; i++) {
		dso_t *d = &g_dsos[i];
		if (d->tls_memsz && d->tls_filesz && d->tls_image &&
		    !d->tls_dynamic)
			rtld_memcpy(tp + d->tls_offset,
				    (const void *)d->tls_image, d->tls_filesz);
	}
	/* Preserve the bootstrap stack canary so stack-protected rtld frames
     * that saved it in their prologue still pass the epilogue check after
     * FS is switched to the real TLS block. */
	uint64_t bootstrap_canary;
	__asm__ volatile("mov %%fs:0x28, %0" : "=r"(bootstrap_canary));
	*(uint64_t *)(tp + 0x28) = bootstrap_canary;
	rtld_arch_prctl(ARCH_SET_FS, (uint64_t)tp);
}

/* A fresh per-thread block for a dynamic module, initialised from its image.
 * Mapped rather than carved out of the thread's block: the block was sized
 * before this module existed, which is the whole reason this path is here.  A
 * page is the smallest thing that can be mapped, so a module with a few bytes
 * of __thread data costs one -- paid once per thread that actually touches
 * it.  Returns the block; *len_out is what to unmap. */
static uint64_t rtld_tls_block_new(const struct rtld_tls_mod *m,
				   uint64_t *len_out)
{
	uint64_t len = rtld_page_round(m->memsz ? m->memsz : 1);
	uint64_t align = m->align ? m->align : 1;
	uint64_t extra = align > g_page_size ? align : 0;
	uint8_t *blk = rtld_mmap(NULL, len + extra, PROT_READ | PROT_WRITE,
				 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	uint64_t base;

	if (blk == MAP_FAILED) {
		rtld_write_str("ld-likeos.so: __tls_get_addr: out of "
			       "memory for a thread's TLS block\n");
		rtld_die("TLS allocation failed");
	}
	base = (uint64_t)blk;
	if (extra) {
		/* Alignment beyond a page: keep exactly the aligned stretch. */
		uint64_t al = (base + align - 1) & ~(align - 1);

		if (al > base)
			rtld_munmap(blk, al - base);
		if (base + len + extra > al + len)
			rtld_munmap((void *)(al + len),
				    base + len + extra - (al + len));
		base = al;
	}
	/* Anonymous pages are already zero, which is .tbss; the initialised
	 * part is copied over it. */
	if (m->filesz && m->image)
		rtld_memcpy((void *)base, (const void *)m->image, m->filesz);
	*len_out = len;
	return base;
}

/* The slow path of every dynamic TLS access: bring this thread's vector up to
 * date with the module table and give it a block for module `mod'. */
static uint64_t rtld_tls_slow(uint64_t tp, uint64_t mod)
{
	struct rtld_dtv *dtv;
	uint64_t gen, ptr, sigs;

	rtld_tls_lock(&sigs);
	dtv = *rtld_dtv_ptr(tp);
	gen = rtld_g_tls_gen;
	if (dtv->gen != gen) {
		/* Drop every block whose module has gone, or whose id was given
		 * to another module, since this vector was last in step. */
		for (uint64_t i = 1; i < dtv->cap; i++) {
			if (!dtv->slot[i].ptr)
				continue;
			if (i < g_tls_mods_cap && g_tls_mods[i].in_use &&
			    g_tls_mods[i].gen <= dtv->gen)
				continue;
			if (dtv->slot[i].alloc_len)
				rtld_munmap((void *)dtv->slot[i].ptr,
					    dtv->slot[i].alloc_len);
			dtv->slot[i].ptr = 0;
			dtv->slot[i].alloc_len = 0;
		}
		dtv->gen = gen;
	}

	if (mod == 0 || mod >= g_tls_mods_cap || !g_tls_mods[mod].in_use) {
		/* No module with that id.  Returning NULL here is the worst
		 * possible answer: the caller has asked "where is this
		 * thread's copy of that variable", and a null address is not
		 * a diagnosis, it is a booby trap.  The read or write lands
		 * at a low address and the failure surfaces somewhere else
		 * entirely -- and when the variable happens to hold a
		 * function pointer, as libstdc++'s std::__once_call does, the
		 * program does not fault on the access at all: it reads a
		 * zero and jumps to it, arriving at RIP=0 with nothing on the
		 * stack to say which variable was never allocated.
		 *
		 * Say what happened instead.  There is no correct value to
		 * return, so this does not return. */
		rtld_write_str("ld-likeos.so: __tls_get_addr: no TLS block for "
			       "module id\n");
		rtld_die("unallocated TLS module");
	}
	if (mod >= dtv->cap)
		dtv = rtld_dtv_grow(tp, dtv, mod + 1);
	if (!dtv->slot[mod].ptr) {
		const struct rtld_tls_mod *m = &g_tls_mods[mod];

		if (!m->dynamic) {
			/* A slice of the static area: fixed for the life of
			 * the thread, nothing to allocate. */
			dtv->slot[mod].ptr = tp + (uint64_t)m->offset;
			dtv->slot[mod].alloc_len = 0;
		} else {
			uint64_t len;

			dtv->slot[mod].ptr = rtld_tls_block_new(m, &len);
			dtv->slot[mod].alloc_len = len;
		}
	}
	ptr = dtv->slot[mod].ptr;
	rtld_tls_unlock(sigs);
	return ptr;
}

/* ---- __tls_get_addr ---- */

typedef struct {
	uint64_t ti_module, ti_offset;
} tls_index_t;

void *__tls_get_addr(tls_index_t *ti) __attribute__((visibility("default")));
void *__tls_get_addr(tls_index_t *ti)
{
	uint64_t tp;
	__asm__ volatile("mov %%fs:0, %0" : "=r"(tp));

	/* Fast path: the vector is in step with the module table and already
	 * has a block for this module.  A few loads and an add -- this is on
	 * the path of every general-dynamic __thread access in the process,
	 * so it stays free of locks, calls and searches. */
	uint64_t m = ti->ti_module;
	struct rtld_dtv *dtv = *rtld_dtv_ptr(tp);

	if (__builtin_expect(dtv->gen == __atomic_load_n(&rtld_g_tls_gen,
							 __ATOMIC_ACQUIRE) &&
				     m < dtv->cap && dtv->slot[m].ptr,
			     1))
		return (void *)(dtv->slot[m].ptr + ti->ti_offset);
	return (void *)(rtld_tls_slow(tp, m) + ti->ti_offset);
}

/* ---- TLS descriptors --------------------------------------------------------
 *
 * An R_X86_64_TLSDESC relocation fills a two-word descriptor: a function and
 * its argument.  Code reaches a TLS variable with `call *desc', and the
 * function returns the variable's offset from the thread pointer, changing no
 * register but %rax (and the flags).  Three functions, in rtld_entry.S:
 *
 *   _dl_tlsdesc_return     the module has a static slice: the argument IS the
 *                          offset, returned as it is.
 *   _dl_tlsdesc_undefweak  an undefined weak variable: the argument is the
 *                          addend, and the answer makes tp + result equal it.
 *   _dl_tlsdesc_dynamic    a module reached through the DTV: the argument
 *                          names the module and offset (struct rtld_tlsdesc_dyn,
 *                          laid out like tls_index_t); a fast path reads this
 *                          thread's vector, the rest comes here. */
uint64_t rtld_tlsdesc_slow(tls_index_t *ti)
	__attribute__((visibility("hidden")));
uint64_t rtld_tlsdesc_slow(tls_index_t *ti)
{
	uint64_t tp;

	__asm__ volatile("mov %%fs:0, %0" : "=r"(tp));
	return (uint64_t)__tls_get_addr(ti) - tp;
}

/* Release what this thread's DTV allocated.  Called by the C library from
 * the one place both an exiting detached thread and an exiting joinable one
 * pass through, while the thread still has a stack to run on.
 *
 * Only the mapped blocks and a mapped vector: a static module's slot points
 * into the thread's own allocation, which goes away with it.  The thread is
 * left with an empty inline vector, generation 0, so anything that still
 * reaches for TLS on its way out gets a fresh block instead of a freed one. */
void _rtld_tls_free(void *tp) __attribute__((visibility("default")));
void _rtld_tls_free(void *tp)
{
	struct rtld_dtv *dtv, *in;
	uint64_t sigs;

	if (!tp || !g_tls_initialised)
		return;
	/* Under the lock: off the thread list first, so that no dlopen fills
	 * a slice in a block about to be released, and with signals held off
	 * so that no handler on this thread reaches for a block being freed. */
	rtld_tls_lock(&sigs);
	rtld_thread_remove((uint64_t)tp);
	dtv = *rtld_dtv_ptr((uint64_t)tp);
	if (!dtv) {
		rtld_tls_unlock(sigs);
		return; /* never initialised for this thread */
	}
	for (uint64_t m = 1; m < dtv->cap; m++) {
		if (dtv->slot[m].ptr && dtv->slot[m].alloc_len)
			rtld_munmap((void *)dtv->slot[m].ptr,
				    dtv->slot[m].alloc_len);
		dtv->slot[m].ptr = 0;
		dtv->slot[m].alloc_len = 0;
	}
	in = rtld_dtv_inline((uint64_t)tp);
	if (dtv != in) {
		rtld_memset(in, 0, RTLD_DTV_BYTES - 8);
		in->cap = RTLD_DTV_INLINE;
		*rtld_dtv_ptr((uint64_t)tp) = in;
		rtld_munmap(dtv, dtv->map_len);
	} else {
		dtv->gen = 0;
	}
	rtld_tls_unlock(sigs);
}

/* ================================================================== */
/*  Lazy PLT resolution                                               */
/* ================================================================== */

/*
 * Called from _dl_runtime_resolve (rtld_entry.S).
 * PLT0 pushed *GOT[1] (dso_t *), PLTn pushed reloc_index.
 */
uint64_t _dl_fixup(dso_t *d, uint64_t reloc_idx)
	__attribute__((visibility("default")));

/*
 * Resolve one PLT entry on first call.
 *
 * A failure here is FATAL and has to be treated as such.  This used to patch
 * the GOT slot with 0 and return 0, so the PLT stub jumped straight to address
 * zero: the process died with RIP=0, no bytes around it to disassemble, no
 * stack that meant anything, and the one line that explained it ("lazy: _Znwm
 * not found") already scrolled past.  A program cannot continue past a call it
 * has no address for, so there is nothing to be gained by returning -- report
 * which object wanted which symbol, and stop.
 */
uint64_t _dl_fixup(dso_t *d, uint64_t reloc_idx)
{
	if (!d || !d->jmprel)
		rtld_die("PLT relocation on an object with no jump slots");

	const Elf64_Rela *rel = &d->jmprel[reloc_idx];
	uint64_t sidx = ELF64_R_SYM(rel->r_info);
	const Elf64_Sym *sym = &d->symtab[sidx];
	const char *name = d->strtab + sym->st_name;

	/* No loader lock here (see rtld_read_enter); counted as a reader so
	 * that nothing it walks is unmapped under it. */
	struct rtld_ver ver = rtld_ref_version(d, sidx);

	rtld_read_enter();
	sym_result_t sr = rtld_lookup_symbol(name, &ver, d, NULL);
	rtld_read_exit();
	if (!sr.sym || !sr.dso) {
		rtld_write_str("ld-likeos.so: ");
		rtld_write_str(d->name ? d->name : "?");
		rtld_write_str(": symbol lookup error: undefined symbol: ");
		rtld_write_str(name);
		rtld_write_str("\n");
		rtld_exit(127);
	}

	/* Bound to an object that could be unloaded and that is not one of
	 * this object's dependencies: without the lock the binding cannot be
	 * recorded (rtld_note_binding), so that object is kept for good. */
	if (sr.dso != d && rtld_unloadable(sr.dso)) {
		uint32_t i = 0;

		while (i < d->ndeps && d->deps[i] != sr.dso)
			i++;
		if (i == d->ndeps)
			__atomic_store_n(&sr.dso->nodelete, 1, __ATOMIC_RELAXED);
	}

	/* Outside the reader count: an IFUNC resolver is arbitrary code. */
	uint64_t addr = rtld_sym_addr(sr);

	/* Patch the GOT entry */
	*(uint64_t *)(d->base + rel->r_offset) = addr;
	return addr;
}

/* ---- PLT/GOT setup ---- */

extern void _dl_runtime_resolve(void) __attribute__((visibility("default")));

/*
 * Point PLT0 at the resolver.
 *
 * Done for EVERY object that has a PLT, eagerly bound ones included, and that
 * is deliberately not redundant.  Nothing is supposed to reach PLT0 in a
 * BIND_NOW object -- every slot was bound at load time -- but if anything ever
 * does, the stub pushes GOT[1] and jumps through GOT[2], and those two words
 * are zero unless somebody writes them.  A jump through a zero GOT[2] is the
 * least informative failure this loader can produce: RIP=0, no instruction
 * bytes to disassemble, and a stack whose top word is the zero just pushed.
 * Armed, the very same path resolves the symbol correctly instead, or stops in
 * _dl_fixup with a message naming the object and the symbol.
 */
static void rtld_arm_plt0(dso_t *d)
{
	if (!d->pltgot)
		return;
	d->pltgot[1] = (uint64_t)d;
	d->pltgot[2] = (uint64_t)&_dl_runtime_resolve;
}

/*
 * After eager binding, every jump slot must hold a real address.
 *
 * A slot left at zero does not announce itself: the symbol resolved, no error
 * was printed, and the program runs normally until the first call through that
 * slot.  Checking the slots while the object and its symbol names are still to
 * hand turns that into a message that names the symbol, instead of a null jump
 * somewhere far away with nothing left to identify it.
 */
static void rtld_verify_plt(dso_t *d)
{
	if (!d->jmprel || !d->jmprel_size || !d->symtab || !d->strtab)
		return;

	size_t n = d->jmprel_size / sizeof(Elf64_Rela);
	for (size_t i = 0; i < n; i++) {
		const Elf64_Rela *r = &d->jmprel[i];

		if (ELF64_R_TYPE(r->r_info) != R_X86_64_JUMP_SLOT)
			continue;
		if (*(uint64_t *)(d->base + r->r_offset))
			continue;

		const Elf64_Sym *sym = &d->symtab[ELF64_R_SYM(r->r_info)];

		/* Zero is the right answer for a weak symbol nobody defines;
		 * the caller is required to test it before calling. */
		if (ELF64_ST_BIND(sym->st_info) == STB_WEAK)
			continue;

		rtld_write_str("ld-likeos.so: ");
		rtld_write_str(d->name ? d->name : "?");
		rtld_write_str(": jump slot left null after binding: ");
		rtld_write_str(d->strtab + sym->st_name);
		rtld_write_str("\n");
	}
}

/* The PLT of an object bound lazily. */
static void rtld_setup_pltgot(dso_t *d)
{
	if (!d->pltgot)
		return;
	rtld_arm_plt0(d);
	/* For lazy binding, each .got.plt entry initially holds a 0-based file
	 * offset pointing back into the PLT stub (the push instruction).  Since
	 * the object is loaded at d->base, every entry is rebased so the PLT
	 * stub jumps to the correct in-memory address.
	 *
	 * Only jump slots are left for the resolver.  The other kinds a linker
	 * puts among them -- IRELATIVE, and TLS descriptors, which would
	 * otherwise need a lazy trampoline of their own -- are bound now;
	 * adding the base to one of those would leave a wild pointer where a
	 * function or a descriptor belongs. */
	if (d->jmprel && d->jmprel_size) {
		size_t n = d->jmprel_size / sizeof(Elf64_Rela);

		for (size_t i = 0; i < n; i++) {
			const Elf64_Rela *r = &d->jmprel[i];

			if (ELF64_R_TYPE(r->r_info) != R_X86_64_JUMP_SLOT) {
				rtld_apply_relocs(d, r, sizeof(*r), 0);
				continue;
			}
			*(uint64_t *)(d->base + r->r_offset) += d->base;
		}
	}
}

/* ================================================================== */
/*  Load a shared library from disk                                   */
/* ================================================================== */

/* Where the next library goes: upward from just above the loader, so that
 * libraries stay together and clear of the kernel's own top-down placement.
 * Only a starting point -- see rtld_reserve. */
#ifndef RTLD_LIB_BASE
#define RTLD_LIB_BASE 0x7F0001000000ULL
#endif
static uint64_t g_lib_mmap_base = RTLD_LIB_BASE;

/* The lowest address at or above `x' that is congruent to `res' modulo the
 * power of two `align'. */
static uint64_t rtld_align_to(uint64_t x, uint64_t align, uint64_t res)
{
	uint64_t y = (x & ~(align - 1)) + res;

	return y >= x ? y : y + align;
}

/* Claim `span' bytes of address space for one library, as an inaccessible
 * reservation its segments are then mapped over (MAP_FIXED within a range
 * that is already ours).  The gaps between segments stay reserved, so nothing
 * else can be placed inside a library either.
 *
 * `align' is the largest p_align of its PT_LOADs and `lo' its lowest
 * (page-rounded) p_vaddr: the load base (reservation - lo) must be a multiple
 * of `align', or a segment asking for more than page alignment -- data the
 * code expects at a 64 KiB or 2 MiB boundary -- would not get it.
 *
 * MAP_FIXED_NOREPLACE, never plain MAP_FIXED, at the preferred address: the
 * range may already hold a mapping the program made -- a large PROT_NONE
 * reservation for a JIT cage or an allocator pool reaches into this area --
 * and plain MAP_FIXED would silently replace it.  If the preferred range is
 * taken, the kernel picks a free one instead.  0 if there is no room. */
static uint64_t rtld_reserve(uint64_t span, uint64_t align, uint64_t lo)
{
	const int fl = MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE;
	uint64_t res, want, extra;
	long r;

	if (align < g_page_size || (align & (align - 1)))
		align = g_page_size;
	res = lo & (align - 1);
	extra = align - g_page_size;
	want = rtld_align_to(g_lib_mmap_base, align, res);

	r = rtld_mmap_raw((void *)want, span, PROT_NONE,
			  fl | MAP_FIXED_NOREPLACE, -1, 0);
	if (r == (long)want) {
		g_lib_mmap_base = rtld_page_round(want + span);
		return (uint64_t)r;
	}
	if (r > 0 || r < -4095) {
		/* Placed elsewhere (a kernel that takes the address as a
		 * hint): usable as it is when suitably aligned. */
		if ((((uint64_t)r) & (align - 1)) == res)
			return (uint64_t)r;
		rtld_munmap((void *)r, span);
	}
	/* Anywhere the kernel likes, with room to slide up to the alignment;
	 * the slack at both ends is given back. */
	r = rtld_mmap_raw(NULL, span + extra, PROT_NONE, fl, -1, 0);
	if (r < 0 && r > -4096)
		return 0;
	uint64_t m = rtld_align_to((uint64_t)r, align, res);

	if (m > (uint64_t)r)
		rtld_munmap((void *)r, m - (uint64_t)r);
	if ((uint64_t)r + span + extra > m + span)
		rtld_munmap((void *)(m + span), (uint64_t)r + span + extra -
						    (m + span));
	return m;
}

static dso_t *rtld_load_library(const char *name, dso_t *loader);
static void rtld_report_missing(const char *name);

/* ---- Undoing a load that failed ---------------------------------------------
 *
 * A dlopen loads a whole tree -- the object named and every dependency not yet
 * present -- before anything is relocated.  When any part of it fails, all of
 * it has to go again: an object left behind with its name registered but its
 * load unfinished is found by the next dlopen of that name and handed out as
 * a working handle, and a dependency left behind for a parent that never
 * arrived is a mapping nobody will ever close. */

/* What the load in progress started from, restored if it fails. */
static uint64_t g_load_snap_tls_size;
static uint64_t g_load_snap_tls_align;

/* Record why the load failed.  rank 1: the file could not be opened (another
 * path may still work); rank 2: it was opened and could not be loaded. */
static void rtld_load_why(const char *why, int rank)
{
	if (rank > g_load_why_rank) {
		g_load_why = why;
		g_load_why_rank = rank;
	}
}

static void rtld_load_why_open(int err)
{
	rtld_load_why(err == -2  ? "no such file" :
		      err == -13 ? "permission denied" :
		      err == -36 ? "file name too long" :
		      err == -20 ? "a path component is not a directory" :
				   "cannot open file",
		      1);
}

/* Throw away an object that never finished loading: its mappings, the pages
 * holding its name and path, and its slot (a zeroed slot is a free one, see
 * rtld_alloc_dso).  Not yet on the debugger's list or relocated, so nothing
 * else refers to it. */
static void rtld_discard_dso(dso_t *d)
{
	/* Out of sight of the lock-free readers before anything goes away;
	 * what they might still be reading is released later (rtld_reap). */
	__atomic_store_n(&d->live, 0, __ATOMIC_RELEASE);
	rtld_tls_mod_remove(d);
	d->loading = 0;
	d->zombie = 1;
	__atomic_store_n(&g_zombies, 1, __ATOMIC_RELAXED);
	/* Balances the add rtld_alloc_dso counted, for dl_iterate_phdr
	 * callers that cache per object. */
	g_dl_subs++;
}

/* Throw away `d' together with everything loaded for it: the objects
 * allocated after it in this load are its dependencies, the ones loaded
 * before it are its siblings and stay (a sibling's failure discards them
 * through its parent, or the dlopen does so through rtld_load_abort). */
static void rtld_discard_tree(dso_t *d)
{
	int seq = d->loading;

	if (!seq) {
		rtld_discard_dso(d);
		return;
	}
	for (int i = 0; i < g_ndsos; i++)
		if (g_dsos[i].loading >= seq)
			rtld_discard_dso(&g_dsos[i]);
}

static void rtld_load_begin(void)
{
	g_load_active = 1;
	g_load_seq = 0;
	g_load_why = NULL;
	g_load_why_rank = 0;
	g_load_dep[0] = '\0';
	g_load_snap_tls_size = g_tls_static_size;
	g_load_snap_tls_align = g_tls_static_align;
}

static void rtld_load_commit(void)
{
	g_load_active = 0;
	for (int i = 0; i < g_ndsos; i++)
		g_dsos[i].loading = 0;
}

/* Undo everything since rtld_load_begin.  Every object marked `loading' came
 * from this load, and the TLS module ids and static TLS space handed out
 * since were all handed to them -- the loader lock is held throughout and no
 * constructor has run -- so those go back too.  The library address range
 * (g_lib_mmap_base) is left where it is: there is plenty of it, and handing
 * an unmapped stretch back to MAP_FIXED placement is not worth the risk of
 * something else having been mapped there meanwhile. */
static void rtld_load_abort(void)
{
	g_load_active = 0;
	for (int i = 0; i < g_ndsos; i++) {
		dso_t *d = &g_dsos[i];

		if (d->loading)
			rtld_discard_dso(d);
	}
	g_tls_static_size = g_load_snap_tls_size;
	g_tls_static_align = g_load_snap_tls_align;
}

/* Seek+read helper for the header-only load path. */
static int rtld_pread(int fd, void *buf, size_t n, long off)
{
	if (rtld_lseek(fd, off, SEEK_SET) != off)
		return -1;
	uint8_t *dst = (uint8_t *)buf;
	size_t rem = n;
	while (rem) {
		long r = rtld_read(fd, dst, rem);
		if (r <= 0)
			return -1;
		dst += r;
		rem -= (size_t)r;
	}
	return 0;
}

/* Upper bound on a shared library, as a sanity check only: it rejects a file
 * that cannot be an ELF object before any of it is trusted.  It is NOT a
 * statement about how much can be mapped -- segments are mapped straight from
 * the file and paged in on demand, so a large library costs address space, not
 * memory.
 *
 * This was 64 MB, and that was too small for a real one.  libwebkit2gtk-4.1 is
 * 92,113,008 bytes, so every load of it failed here, before the ELF magic was
 * even checked.  The failure is quiet in the worst way: the library is simply
 * never mapped, and the first sign is a screen of "undefined symbol: webkit_*"
 * from the relocation pass, followed by a jump to a null PLT slot and a SIGSEGV
 * at RIP 0.  Nothing names the library that was skipped.
 *
 * One gigabyte instead.  Nothing legitimate approaches it -- the next largest
 * object in this system is libicudata at 33 MB -- while an unstripped or
 * debug-built engine has room to grow.  The value only has to be absurd, not
 * tight; e_type and the ELF magic are what actually decide validity, a few
 * lines below. */
#define RTLD_MAX_LIBRARY_SIZE (1024L * 1024 * 1024)

/* `path' made absolute against the working directory, in a buffer of the
 * loader's (or `path' itself when it already is, or the directory cannot be
 * had).  The recorded path is what $ORIGIN and dladdr() report, and a relative
 * one would change meaning with every chdir(). */
static char g_abs_buf[RTLD_PATH_LIMIT];

static const char *rtld_abs_path(const char *path)
{
	size_t n, k;

	if (path[0] == '/')
		return path;
	if (rtld_getcwd(g_abs_buf, sizeof(g_abs_buf)) < 0)
		return path;
	n = rtld_strlen(g_abs_buf);
	k = rtld_strlen(path);
	if (path[0] == '.' && path[1] == '/') {
		path += 2;
		k -= 2;
	}
	if (n + 1 + k + 1 > sizeof(g_abs_buf))
		return path;
	if (!n || g_abs_buf[n - 1] != '/')
		g_abs_buf[n++] = '/';
	rtld_memcpy(g_abs_buf + n, path, k + 1);
	return g_abs_buf;
}

static dso_t *rtld_find_unmapped(const char *path);

static dso_t *rtld_load_dso_from_file(const char *path, const char *soname,
				      dso_t *loader)
{
	dso_t *d = NULL;
	const char *why = "not a valid shared object";
	uint64_t dev = 0, ino = 0;
	int has_id;

	path = rtld_abs_path(path);
	int fd = rtld_open(path, O_RDONLY);
	if (fd < 0) {
		rtld_load_why_open(fd);
		return NULL;
	}
	/* The same file already loaded (under another name, through a link or
	 * another path) is that object, not a second copy of it. */
	has_id = rtld_file_id(fd, &dev, &ino) == 0;
	if (has_id) {
		dso_t *e = rtld_find_by_id(dev, ino);

		if (e) {
			rtld_close(fd);
			return e;
		}
	}
	{
		dso_t *e = rtld_find_unmapped(path);

		if (e) {
			rtld_close(fd);
			return e;
		}
	}

	/* Demand paging: read ONLY the ELF header and program headers.
	 * Read-only/executable segments are mapped straight from the file
	 * (MAP_PRIVATE, kernel pages them in on first touch), so a library's
	 * text costs neither disk reads nor memory until it is executed. */
	long file_size = rtld_lseek(fd, 0, SEEK_END);
	if (file_size <= (long)sizeof(Elf64_Ehdr) ||
	    file_size > RTLD_MAX_LIBRARY_SIZE)
		goto fail;

	Elf64_Ehdr ehdr_buf;
	Elf64_Ehdr *ehdr = &ehdr_buf;
	if (rtld_pread(fd, &ehdr_buf, sizeof(ehdr_buf), 0) != 0)
		goto fail;
	if (ehdr->e_ident[0] != 0x7F || ehdr->e_ident[1] != 'E' ||
	    ehdr->e_ident[2] != 'L' || ehdr->e_ident[3] != 'F' ||
	    ehdr->e_type != ET_DYN) {
		goto fail;
	}

	static Elf64_Phdr phdr_buf[64];
	Elf64_Phdr *phdrs = phdr_buf;
	if (ehdr->e_phnum > 64 ||
	    ehdr->e_phentsize != sizeof(Elf64_Phdr) ||
	    ehdr->e_phoff + (size_t)ehdr->e_phnum * ehdr->e_phentsize >
		    (size_t)file_size) {
		goto fail;
	}
	if (rtld_pread(fd, phdr_buf,
		       (size_t)ehdr->e_phnum * sizeof(Elf64_Phdr),
		       (long)ehdr->e_phoff) != 0)
		goto fail;

	/* Total memory span, and the largest alignment a segment asks for. */
	uint64_t lo = ~0ULL, hi = 0, align = g_page_size;
	for (int i = 0; i < ehdr->e_phnum; i++) {
		if (phdrs[i].p_type != PT_LOAD)
			continue;
		if (phdrs[i].p_align > align &&
		    !(phdrs[i].p_align & (phdrs[i].p_align - 1)) &&
		    phdrs[i].p_align <= (1ULL << 30))
			align = phdrs[i].p_align;
		uint64_t s = phdrs[i].p_vaddr & ~0xFFFULL;
		uint64_t e = (phdrs[i].p_vaddr + phdrs[i].p_memsz + 0xFFF) &
			     ~0xFFFULL;
		if (s < lo)
			lo = s;
		if (e > hi)
			hi = e;
	}
	if (lo >= hi)
		goto fail;
	uint64_t span = hi - lo;

	/* Reserve address space */
	uint64_t map = rtld_reserve(span, align, lo);
	if (!map) {
		why = "no address space for it";
		goto fail;
	}

	d = rtld_alloc_dso();
	/* At once, so that every failure below gives the range back. */
	d->map_base = map;
	d->map_size = span;
	d->has_id = has_id;
	d->st_dev = dev;
	d->st_ino = ino;
	/* Own the name (see the field comment): `soname` usually points into
	 * the requesting object's string table, which can be unmapped while
	 * this object is still loaded. */
	{
		d->name = rtld_dso_set_str(d->name_buf, sizeof(d->name_buf),
					   &d->name_map, &d->name_map_len,
					   soname ? soname : "");
		if (!d->name) {
			why = "out of memory";
			goto fail;
		}

		/* The PATH this was opened from, kept separately from the
		 * soname, because a debugger needs to open the same file.
		 *
		 * l_name in the link_map is that path -- not the soname -- and
		 * a debugger takes it literally: it opens the string to read
		 * the library's symbols.  Publishing "libglib-2.0.so.0" gave it
		 * nothing to open, so it reported "Could not load shared
		 * library symbols" and every frame in that library printed as
		 * `?? ()'.  The loader knows the path here and used to discard
		 * it. */
		d->path = rtld_dso_set_str(d->path_buf, sizeof(d->path_buf),
					   &d->path_map, &d->path_map_len,
					   path ? path : "");
		if (!d->path)
			d->path = ""; /* then l_name falls back to the name */
	}
	d->base = map - lo;

	/* Map each PT_LOAD.
	 *
	 * Read-only / executable segments with page-congruent file offsets
	 * are mapped DIRECTLY from the file (MAP_PRIVATE|MAP_FIXED with fd):
	 * the kernel registers a lazy file-backed region and pages text in
	 * on first execution — no read of the segment happens here at all.
	 * The mapping pins the file in the kernel, so closing fd below is
	 * safe.
	 *
	 * Writable segments (.data — small) are mapped anonymous (lazy
	 * zero-fill) and their file bytes read in eagerly: relocations
	 * touch essentially all of .data anyway, so laziness buys nothing
	 * and the eager read keeps kernel-write-under-lock faults out of
	 * the picture. */
	why = "cannot map its segments";
	for (int i = 0; i < ehdr->e_phnum; i++) {
		if (phdrs[i].p_type != PT_LOAD)
			continue;

		uint64_t va = phdrs[i].p_vaddr + d->base;
		uint64_t alv = va & ~0xFFFULL;
		uint64_t end = (va + phdrs[i].p_memsz + 0xFFF) & ~0xFFFULL;
		uint64_t len = end - alv;

		/* An empty segment (the linker emits one when a section group
		 * ends up with no bytes) has nothing to map. */
		if (!len)
			continue;

		int prot = 0;
		if (phdrs[i].p_flags & PF_R)
			prot |= PROT_READ;
		if (phdrs[i].p_flags & PF_W)
			prot |= PROT_WRITE;
		if (phdrs[i].p_flags & PF_X)
			prot |= PROT_EXEC;

		int congruent = ((phdrs[i].p_offset & 0xFFFULL) ==
				 (phdrs[i].p_vaddr & 0xFFFULL));

		if (!(prot & PROT_WRITE) && congruent &&
		    phdrs[i].p_filesz > 0) {
			/* Demand-paged from the file. */
			uint64_t fend = (va + phdrs[i].p_filesz + 0xFFFULL) &
					~0xFFFULL;
			long foff = (long)(phdrs[i].p_offset -
					   (phdrs[i].p_vaddr & 0xFFFULL));
			void *m = rtld_mmap((void *)alv, fend - alv, prot,
					    MAP_PRIVATE | MAP_FIXED, fd, foff);
			if (m == MAP_FAILED)
				goto fail;
			/* Rare RO-BSS tail beyond the file bytes. */
			if (end > fend) {
				m = rtld_mmap((void *)fend, end - fend, prot,
					      MAP_PRIVATE | MAP_ANONYMOUS |
						      MAP_FIXED,
					      -1, 0);
				if (m == MAP_FAILED)
					goto fail;
			}
			continue;
		}

		void *m = rtld_mmap((void *)alv, len, PROT_READ | PROT_WRITE,
				    MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1,
				    0);
		if (m == MAP_FAILED)
			goto fail;

		if (phdrs[i].p_filesz) {
			if (phdrs[i].p_offset + phdrs[i].p_filesz >
				    (uint64_t)file_size ||
			    rtld_pread(fd, (void *)va, phdrs[i].p_filesz,
				       (long)phdrs[i].p_offset) != 0) {
				why = "cannot read its data";
				goto fail;
			}
		}
		if (!(prot & PROT_WRITE))
			rtld_mprotect((void *)alv, len, prot);
	}
	rtld_close(fd);
	fd = -1;

	/* PT_DYNAMIC, PT_TLS */
	for (int i = 0; i < ehdr->e_phnum; i++) {
		if (phdrs[i].p_type == PT_DYNAMIC)
			d->dynamic =
				(const Elf64_Dyn *)(phdrs[i].p_vaddr + d->base);
		if (phdrs[i].p_type == PT_TLS) {
			d->tls_image = phdrs[i].p_vaddr + d->base;
			d->tls_filesz = phdrs[i].p_filesz;
			d->tls_memsz = phdrs[i].p_memsz;
			d->tls_align = phdrs[i].p_align;
		}
	}
	/* Where this object's program headers live IN THE MAPPED IMAGE.
	 *
	 * phnum was recorded here and phdrs was not, which left every library
	 * loaded from disk with a null table.  Nothing noticed until something
	 * asked: dl_iterate_phdr() then walked past every one of them and
	 * reported only the main executable, and _dl_find_object() could not
	 * resolve an address in a shared library at all -- so a C++ exception
	 * thrown inside one would find no unwind tables and reach
	 * std::terminate instead of its handler.
	 *
	 * `phdrs' cannot simply be stored: it points into phdr_buf, ONE static
	 * buffer reused by every call, so every object would end up describing
	 * whichever library was loaded last.  The mapped copy has to be found
	 * instead -- through PT_PHDR, which states its own address, or by
	 * locating the PT_LOAD whose file range covers e_phoff and translating
	 * that offset into the segment.  Nearly every shared object has the
	 * former; the latter is what the ones without it need.
	 */
	d->phnum = ehdr->e_phnum;
	d->phdrs = NULL;

	/* PT_GNU_RELRO: the part of the writable data that only needs to be
	 * writable WHILE relocating -- the GOT, .data.rel.ro, .init_array.
	 * Recorded now, made read-only once this object is relocated. */
	d->relro_start = 0;
	d->relro_len = 0;
	for (int i = 0; i < ehdr->e_phnum; i++) {
		if (phdrs[i].p_type == PT_GNU_RELRO) {
			d->relro_start = d->base + phdrs[i].p_vaddr;
			d->relro_len = phdrs[i].p_memsz;
			break;
		}
	}
	for (int i = 0; i < ehdr->e_phnum; i++) {
		if (phdrs[i].p_type == PT_PHDR) {
			d->phdrs = (const Elf64_Phdr *)(d->base +
						       phdrs[i].p_vaddr);
			break;
		}
	}
	if (!d->phdrs) {
		uint64_t need = (uint64_t)ehdr->e_phnum * sizeof(Elf64_Phdr);

		for (int i = 0; i < ehdr->e_phnum; i++) {
			if (phdrs[i].p_type != PT_LOAD)
				continue;
			if (ehdr->e_phoff < phdrs[i].p_offset)
				continue;
			if (ehdr->e_phoff + need >
			    phdrs[i].p_offset + phdrs[i].p_filesz)
				continue;
			d->phdrs = (const Elf64_Phdr *)(d->base +
					phdrs[i].p_vaddr +
					(ehdr->e_phoff - phdrs[i].p_offset));
			break;
		}
	}
	/* Report nothing rather than a wild pointer if neither route worked. */
	if (!d->phdrs)
		d->phnum = 0;

	rtld_parse_dynamic(d);
	d->loader = loader;
	if (rtld_assign_tls(d) != 0) {
		why = "no static TLS space left for it";
		goto fail;
	}
	/* Mapped and described: visible to dladdr() and friends from now on. */
	__atomic_store_n(&d->live, 1, __ATOMIC_RELEASE);

	/* Room for the dependency list (see the walk below). */
	if (d->dynamic) {
		uint32_t nn = 0;

		for (const Elf64_Dyn *e = d->dynamic; e->d_tag != DT_NULL; e++)
			if (e->d_tag == DT_NEEDED)
				nn++;
		if (nn) {
			d->deps = rtld_alloc((size_t)nn * sizeof(dso_t *));
			if (!d->deps) {
				why = "out of memory";
				goto fail;
			}
			d->ndeps = nn;
		}
	}

	/* Recursive DT_NEEDED.
	 *
	 * Inside a dlopen a dependency that cannot be loaded fails this object
	 * too, and with it the whole dlopen (which then discards everything
	 * the load brought in, see rtld_load_abort): handing out an object
	 * whose dependency is missing leaves its references to it unresolved,
	 * to be found by the first call through one.  The innermost name is
	 * kept for dlerror, being the one that is actually missing.  At
	 * start-up the dependency is reported and the program runs on. */
	if (d->dynamic) {
		uint32_t k = 0;

		for (const Elf64_Dyn *e = d->dynamic; e->d_tag != DT_NULL; e++)
			if (e->d_tag == DT_NEEDED) {
				const char *need = d->strtab + e->d_un.d_val;
				dso_t *dep = rtld_find_dso(need);

				if (!dep)
					dep = rtld_load_library(need, d);
				if (dep) {
					if (k < d->ndeps)
						d->deps[k++] = dep;
					continue;
				}
				if (!g_load_active) {
					rtld_report_missing(need);
					continue;
				}
				if (!g_load_dep[0]) {
					size_t k = 0;
					while (need[k] && k < sizeof(g_load_dep) - 1) {
						g_load_dep[k] = need[k];
						k++;
					}
					g_load_dep[k] = '\0';
				}
				rtld_discard_tree(d);
				return NULL;
			}
	}
	return d;

fail:
	if (fd >= 0)
		rtld_close(fd);
	/* Nothing of a half-loaded object may stay registered: the next
	 * lookup of its name would find it and take it for a loaded one. */
	if (d)
		rtld_discard_tree(d);
	rtld_load_why(why, 2);
	return NULL;
}

/* ---- Where a library is looked for ------------------------------------------ */

static int rtld_strncmp(const char *a, const char *b, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		if (a[i] != b[i] || !a[i])
			return (unsigned char)a[i] - (unsigned char)b[i];
	}
	return 0;
}

static const char *rtld_basename(const char *p)
{
	const char *bn = p;

	for (; *p; p++)
		if (*p == '/')
			bn = p + 1;
	return bn;
}

static int rtld_has_slash(const char *p)
{
	for (; *p; p++)
		if (*p == '/')
			return 1;
	return 0;
}

/* The directory an object was loaded from, as $ORIGIN means it: `*len' bytes
 * of the returned string, no trailing slash ("/" for the root).  NULL when it
 * is not known.  The program's own comes from /proc/self/exe, read once, the
 * first time something asks. */
static const char *rtld_origin(const dso_t *o, size_t *len)
{
	const char *p;
	size_t n, slash = 0;

	if (!o)
		return NULL;
	if (o->is_main) {
		if (!g_main_origin_state) {
			long r = rtld_readlink("/proc/self/exe", g_main_origin,
					       sizeof(g_main_origin) - 1);

			g_main_origin_state = -1;
			if (r > 0 && g_main_origin[0] == '/') {
				g_main_origin[r] = '\0';
				g_main_origin_state = 1;
			} else if (g_execfn && g_execfn[0] == '/' &&
				   rtld_strlen(g_execfn) < sizeof(g_main_origin)) {
				rtld_strcpy(g_main_origin, g_execfn);
				g_main_origin_state = 1;
			}
		}
		if (g_main_origin_state != 1)
			return NULL;
		p = g_main_origin;
	} else {
		p = o->path;
	}
	if (!p || p[0] != '/')
		return NULL;
	for (n = 0; p[n]; n++)
		if (p[n] == '/')
			slash = n;
	*len = slash ? slash : 1;
	return p;
}

/* Copy the `n' bytes at `in' to `out' (`cap' bytes, NUL-terminated) with the
 * dynamic string tokens replaced: $ORIGIN (the directory of `origin_obj'),
 * $LIB ("lib") and $PLATFORM ("x86_64"), each also as ${...}.  -1 when a token
 * is unknown or has no value, when $ORIGIN is used in a set-id program (the
 * invoker would choose the directory), or when the result does not fit. */
static int rtld_expand(const char *in, size_t n, const dso_t *origin_obj,
		       char *out, size_t cap)
{
	size_t o = 0, i = 0;

	while (i < n) {
		if (in[i] != '$') {
			if (o + 1 >= cap)
				return -1;
			out[o++] = in[i++];
			continue;
		}

		const char *nm = in + i + 1;
		size_t rest = n - i - 1, nl = 0, skip;

		if (rest && nm[0] == '{') {
			nm++;
			rest--;
			while (nl < rest && nm[nl] != '}')
				nl++;
			if (nl == rest)
				return -1;
			skip = nl + 3; /* ${ } */
		} else {
			while (nl < rest &&
			       ((nm[nl] >= 'A' && nm[nl] <= 'Z') ||
				(nm[nl] >= 'a' && nm[nl] <= 'z') ||
				(nm[nl] >= '0' && nm[nl] <= '9') || nm[nl] == '_'))
				nl++;
			skip = nl + 1;
		}

		const char *val;
		size_t vl;

		if (nl == 6 && !rtld_strncmp(nm, "ORIGIN", 6)) {
			if (g_secure)
				return -1;
			val = rtld_origin(origin_obj, &vl);
			if (!val)
				return -1;
		} else if (nl == 3 && !rtld_strncmp(nm, "LIB", 3)) {
			val = "lib";
			vl = 3;
		} else if (nl == 8 && !rtld_strncmp(nm, "PLATFORM", 8)) {
			val = "x86_64";
			vl = 6;
		} else {
			return -1;
		}
		if (o + vl >= cap)
			return -1;
		rtld_memcpy(out + o, val, vl);
		o += vl;
		i += skip;
	}
	out[o] = '\0';
	return 0;
}

/* Try `name' in each directory of a search list (entries separated by any of
 * `seps'; an empty entry is the working directory).  Tokens in an entry are
 * expanded against `origin_obj'; an entry that cannot be expanded is skipped.
 *
 * The two buffers are shared by every level of the recursive load: they are
 * filled afresh for each attempt and only read by rtld_load_dso_from_file
 * before it loads anything else. */
static char g_dir_buf[RTLD_PATH_LIMIT];
static char g_try_buf[RTLD_PATH_LIMIT];

static dso_t *rtld_try_list(const char *list, const char *seps,
			    const dso_t *origin_obj, const char *name,
			    dso_t *loader)
{
	size_t nlen = rtld_strlen(name);
	const char *p = list;

	for (;;) {
		size_t n = 0;

		while (p[n]) {
			const char *c = seps;

			while (*c && *c != p[n])
				c++;
			if (*c)
				break;
			n++;
		}

		const char *dir = ".";

		if (n)
			dir = rtld_expand(p, n, origin_obj, g_dir_buf,
					  sizeof(g_dir_buf)) == 0 ?
				      g_dir_buf :
				      NULL;
		if (dir) {
			size_t dl = rtld_strlen(dir), k = dl;

			if (dl + 1 + nlen + 1 <= sizeof(g_try_buf)) {
				rtld_memcpy(g_try_buf, dir, dl);
				if (!k || g_try_buf[k - 1] != '/')
					g_try_buf[k++] = '/';
				rtld_memcpy(g_try_buf + k, name, nlen + 1);
				dso_t *d = rtld_load_dso_from_file(g_try_buf,
								   name, loader);
				if (d)
					return d;
			}
		}
		if (!p[n])
			break;
		p += n + 1;
	}
	return NULL;
}

/* Where the package manager links the shared libraries of installed library
 * packages, by soname.  Searched after /lib, so a package never replaces a
 * library of the system.  Only root can write there, so set-id programs may
 * use it too.  (The host test gives a directory of its own.) */
#ifndef RTLD_PACKAGE_LIB_DIR
#define RTLD_PACKAGE_LIB_DIR "/usr/lib/likeos/lib/"
#endif

/* Load `name' on behalf of `loader' (the object that needs it, or the caller
 * of dlopen; NULL for none), or find it already loaded.
 *
 * A name with a slash is a path, used as it is after token expansion.  A bare
 * name is searched for, in this order:
 *   1. the DT_RPATH of `loader', then of the object that loaded it, and so on
 *      up to the program, then the program's -- all only if `loader' has no
 *      DT_RUNPATH, and skipping any object that has one;
 *   2. LD_LIBRARY_PATH, unless the program is set-id;
 *   3. the DT_RUNPATH of `loader' (only its own: it is not inherited);
 *   4. /lib, then the libraries of installed packages, then the root. */
static dso_t *rtld_load_library(const char *name, dso_t *loader)
{
	static const char sys_dirs[][sizeof(RTLD_PACKAGE_LIB_DIR)] = {
		"/lib/", RTLD_PACKAGE_LIB_DIR, "/"
	};
	int slash = rtld_has_slash(name);

	/* A bare name already loaded under that name or soname is that object.
	 * A path is matched by the file it names (rtld_load_dso_from_file), so
	 * that two different files with the same base name both load, and one
	 * file reached through another name or a link is not loaded twice. */
	if (!slash) {
		dso_t *e = rtld_find_dso(name);

		if (e)
			return e;
	}

	if (slash) {
		const char *path = name;

		for (const char *c = name; *c; c++)
			if (*c == '$') {
				if (rtld_expand(name, rtld_strlen(name), loader,
						g_dir_buf, sizeof(g_dir_buf)) != 0) {
					rtld_load_why("cannot expand $ in its name",
						      2);
					return NULL;
				}
				path = g_dir_buf;
				break;
			}
		if (rtld_strlen(path) >= RTLD_PATH_LIMIT) {
			rtld_load_why("file name too long", 2);
			return NULL;
		}
		return rtld_load_dso_from_file(path, rtld_basename(name), loader);
	}

	dso_t *d;

	if (!loader || !loader->runpath) {
		int saw_main = 0, steps = 0;

		for (dso_t *o = loader; o && steps < MAX_DSOS;
		     o = o->loader, steps++) {
			if (o == g_main_dso)
				saw_main = 1;
			if (o->rpath &&
			    (d = rtld_try_list(o->rpath, ":", o, name, loader)))
				return d;
		}
		if (!saw_main && g_main_dso && g_main_dso->rpath &&
		    (d = rtld_try_list(g_main_dso->rpath, ":", g_main_dso, name,
				       loader)))
			return d;
	}
	if (g_ld_library_path && !g_secure &&
	    (d = rtld_try_list(g_ld_library_path, ":;", g_main_dso, name,
			       loader)))
		return d;
	if (loader && loader->runpath &&
	    (d = rtld_try_list(loader->runpath, ":", loader, name, loader)))
		return d;

	/* The directory + name.  Names are short as a rule, so a small buffer
	 * on the stack serves; a longer one (up to a whole path) gets pages for
	 * the duration of the search rather than a PATH_MAX array on the stack
	 * of whichever thread called dlopen. */
	char sbuf[256];
	char *path = sbuf;
	size_t map_len = 0;
	size_t need = rtld_strlen(name) + sizeof(sys_dirs[0]);

	if (need > RTLD_PATH_LIMIT) {
		rtld_load_why("file name too long", 2);
		return NULL; /* no such path can be opened */
	}
	if (need > sizeof(sbuf)) {
		map_len = rtld_page_round(need);
		path = rtld_mmap(NULL, map_len, PROT_READ | PROT_WRITE,
				 MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (path == MAP_FAILED) {
			rtld_load_why("out of memory", 2);
			return NULL;
		}
	}

	d = NULL;
	for (size_t i = 0; !d && i < sizeof(sys_dirs) / sizeof(sys_dirs[0]);
	     i++) {
		rtld_strcpy(path, sys_dirs[i]);
		rtld_strcat(path, name);
		d = rtld_load_dso_from_file(path, name, loader);
	}
	if (map_len)
		rtld_munmap(path, map_len);
	if (d)
		return d;

	/* Deliberately silent.  Whether a library that cannot be found is worth
	 * a message depends entirely on WHO asked for it: a DT_NEEDED entry is
	 * a hard dependency and its absence is fatal, so those call sites report
	 * it; a dlopen() is a PROBE, and programs probe for things they expect
	 * to be missing.  libepoxy asks for libGL.so.1 and libGLX.so.1 on a
	 * system with no OpenGL, handles the failure perfectly well, and used to
	 * print two lines of alarming nonsense on the way past.  A failed
	 * dlopen() reports through dlerror(), which is what dlerror() is for. */
	return NULL;
}

/* A DT_NEEDED dependency that could not be found: fatal, and worth saying so. */
static void rtld_report_missing(const char *name)
{
	rtld_write_str("ld-likeos.so: cannot find: ");
	rtld_write_str(name);
	rtld_write_str("\n");
}

/* ================================================================== */
/*  Relocate + Initialise                                             */
/* ================================================================== */

/*
 * Make an object's RELRO region read-only, once it has been relocated.
 *
 * Everything in there -- the GOT above all -- is written by the loader and by
 * nothing else afterwards, so leaving it writable for the life of the process
 * only offers a target.  A stray write into the GOT is not a crash where it
 * happens: the program keeps running until it next calls through the damaged
 * slot, and then dies in a PLT stub with nothing to say about who broke it.
 * That is precisely how Claws Mail died -- jumping through a corrupted slot for
 * `stat', minutes after whatever wrote it had moved on.
 *
 * With the pages read-only the write faults where it is made, with the
 * offender's own instruction pointer in the crash dump.  And the crash it used
 * to cause cannot happen at all.
 *
 * Requires the object to be linked -z now as well: with lazy binding the GOT
 * has to stay writable, so anything still resolving on demand is left alone.
 */
static void rtld_protect_relro(dso_t *d)
{
	if (!d || !d->relro_len || d->relro_done)
		return;
	/* Not merely started -- FINISHED.  An object whose relocation is still
	 * running has GOT slots yet to be written, and freezing them here is a
	 * SIGSEGV in whoever is writing them. */
	if (!d->relocated)
		return;

	/* Both ends round DOWN.  The end especially: p_memsz is page-aligned by
	 * construction (the linker pads the region out), and rounding it up
	 * instead would freeze the first page of .data on any object where it
	 * is not -- which is the sort of damage that shows up much later as an
	 * inexplicable fault on an ordinary global.
	 *
	 * Rounding the start down is safe for the matching reason: -z relro
	 * makes the linker start the region on a page belonging to the writable
	 * segment alone, never one shared with the text or rodata above it. */
	uint64_t start = d->relro_start & ~(uint64_t)(g_page_size - 1);
	uint64_t end = (d->relro_start + d->relro_len) &
		       ~(uint64_t)(g_page_size - 1);

	/* An object that still binds lazily has its PLT slots written by the
	 * resolver, one per first call, for as long as it runs -- so its
	 * .got.plt cannot be frozen.  Only the three reserved entries at the
	 * front are written once, at load time.
	 *
	 * The stock linker script accounts for that and ends the region at
	 * pltgot+24, so a lazy object can be protected as it stands; ours puts
	 * the whole of .got.plt inside, which is only sound because it is
	 * always paired with -z now.  Deciding from the region itself rather
	 * than from the flag covers both, and costs one comparison. */
	if (!d->bind_now && d->pltgot) {
		uint64_t lazy_from = (uint64_t)d->pltgot + 3 * sizeof(uint64_t);
		if (end > lazy_from)
			return;
	}

	d->relro_done = 1;
	if (start < end)
		rtld_mprotect((void *)start, (size_t)(end - start), PROT_READ);
}

static void rtld_relocate(dso_t *d)
{
	if (d->reloc_started)
		return;
	d->reloc_started = 1;
	/* Packed relative relocations first: they only add the base, and the
	 * rest (IRELATIVE resolvers above all) may read what they fix up. */
	if (d->relr && d->relr_size)
		rtld_apply_relr(d);
	if (d->rela && d->rela_size)
		rtld_apply_relocs(d, d->rela, d->rela_size, 0);
	if (d->jmprel && d->jmprel_size) {
		if (d->bind_now || d->is_main) {
			rtld_apply_relocs(d, d->jmprel, d->jmprel_size, 0);
			/* The main executable took this branch on `is_main'
			 * alone and so never reached rtld_setup_pltgot, which
			 * is the only other place PLT0 gets armed.  gdb is the
			 * first executable here whose PLT is large enough to
			 * make that matter. */
			rtld_arm_plt0(d);
		} else {
			rtld_setup_pltgot(d);
		}
	}
	/* Now the relocations that had to wait: IRELATIVE, and bindings to an
	 * IFUNC of an object that was not relocated yet -- this one, or one
	 * up a dependency cycle (rtld_ifunc_ready). */
	d->reloc_body_done = 1;
	for (uint32_t i = 0; i < d->ndefer; i++)
		rtld_apply_relocs(d, d->defer[i], sizeof(Elf64_Rela), 1);
	rtld_free(d->defer, (size_t)d->defer_cap * sizeof(*d->defer));
	d->defer = NULL;
	d->ndefer = d->defer_cap = 0;
	if (d->jmprel && d->jmprel_size && (d->bind_now || d->is_main))
		rtld_verify_plt(d);
	/* Last, and only on the way out: rtld_protect_relro reads this to
	 * decide the GOT is finished with and may be frozen. */
	d->relocated = 1;
}

/* Objects in dependency order: everything `root' depends on, each before
 * whatever needs it, then `root' itself -- the order in which to relocate
 * (an IFUNC resolver or a copy relocation reads its object's relocated data)
 * and to run constructors.  Each object once; a dependency cycle is broken
 * where it is first met.  `out' holds `cap' entries; returns how many were
 * written, or -1 without memory for the walk.  Under the loader lock. */
static int rtld_dep_order(dso_t *root, dso_t **out, int cap)
{
	struct frame {
		dso_t *d;
		uint32_t next;
	} *st;
	int sp = 0, n = 0;

	st = rtld_alloc((size_t)cap * sizeof(*st));
	if (!st)
		return -1;
	if (++g_visit_stamp == 0)
		g_visit_stamp = 1;
	root->visit = g_visit_stamp;
	st[sp].d = root;
	st[sp++].next = 0;
	while (sp) {
		struct frame *f = &st[sp - 1];

		if (f->next < f->d->ndeps) {
			dso_t *c = f->d->deps[f->next++];

			if (c && c->visit != g_visit_stamp && sp < cap) {
				c->visit = g_visit_stamp;
				st[sp].d = c;
				st[sp++].next = 0;
			}
			continue;
		}
		if (n < cap)
			out[n++] = f->d;
		sp--;
	}
	rtld_free(st, (size_t)cap * sizeof(*st));
	return n;
}

static void rtld_init_dso(dso_t *d)
{
	if (d->initialized || d->is_main || !d->live)
		return;
	d->initialized = 1;
	if (d->init_fn)
		d->init_fn();
	if (d->init_array && d->init_array_sz) {
		size_t n = d->init_array_sz / sizeof(void *);
		for (size_t i = 0; i < n; i++) {
			void (*f)(void) = (void (*)(void))d->init_array[i];
			if (f && (uint64_t)f != (uint64_t)-1)
				f();
		}
	}
	/* Done: its finalisers are to run before those of everything that
	 * finished earlier -- its dependencies above all. */
	if (g_ninit < MAX_DSOS)
		g_init_list[g_ninit++] = d;
}

/* Run `d''s finalisers, DT_FINI_ARRAY last entry first, then DT_FINI.
 * rtld_run_fini: once, and only for an object whose constructors ran. */
static void rtld_call_fini(dso_t *d)
{
	if (d->fini_array && d->fini_array_sz) {
		size_t n = d->fini_array_sz / sizeof(void *);
		for (size_t i = n; i > 0; i--) {
			void (*f)(void) = (void (*)(void))d->fini_array[i - 1];
			if (f && (uint64_t)f != (uint64_t)-1)
				f();
		}
	}
	if (d->fini_fn)
		d->fini_fn();
}

static void rtld_run_fini(dso_t *d)
{
	if (!d->initialized || d->finalized)
		return;
	d->finalized = 1;
	rtld_call_fini(d);
}

static void rtld_init_list_remove(dso_t *d)
{
	int k = 0;

	for (int i = 0; i < g_ninit; i++)
		if (g_init_list[i] != d)
			g_init_list[k++] = g_init_list[i];
	g_ninit = k;
}

/* Relocate, then initialise, everything not done yet that `root' needs,
 * dependencies first (rtld_dep_order).  The order array is taken before any
 * constructor runs; an entry a constructor unloads meanwhile is no longer
 * live and is passed over.  Only the tree of `root': a dlopen() made by a
 * constructor must not run the constructors of an outer dlopen()'s objects
 * ahead of their turn.  Without memory for the walk, everything in the
 * table, last loaded first (dependencies are loaded after what needs them). */
static dso_t **rtld_setup_order(dso_t *root, int *n)
{
	dso_t **v = rtld_alloc(MAX_DSOS * sizeof(*v));

	*n = v ? rtld_dep_order(root, v, MAX_DSOS) : -1;
	if (*n < 0) {
		rtld_free(v, MAX_DSOS * sizeof(*v));
		return NULL;
	}
	return v;
}

static void rtld_relocate_tree(dso_t **v, int n)
{
	if (v) {
		for (int i = 0; i < n; i++)
			rtld_relocate(v[i]);
		return;
	}
	for (int i = g_ndsos - 1; i >= 0; i--)
		if (g_dsos[i].live)
			rtld_relocate(&g_dsos[i]);
}

static void rtld_init_tree(dso_t **v, int n)
{
	if (v) {
		for (int i = 0; i < n; i++)
			if (v[i]->live && !v[i]->unloading)
				rtld_init_dso(v[i]);
		rtld_free(v, MAX_DSOS * sizeof(*v));
		return;
	}
	for (int i = g_ndsos - 1; i >= 0; i--)
		if (g_dsos[i].live && !g_dsos[i].unloading)
			rtld_init_dso(&g_dsos[i]);
}

/* ================================================================== */
/*  dlopen / dlsym / dlclose / dlerror  (called from libc wrappers)   */
/* ================================================================== */

#define RTLD_DEFAULT ((void *)0)
#define RTLD_NEXT ((void *)-1)
/* dlopen() mode bits, as <dlfcn.h> defines them. */
#define RTLD_NOLOAD 0x0004
#define RTLD_GLOBAL 0x0100
#define RTLD_NODELETE 0x1000

void *_rtld_dlopen(const char *filename, int flags)
	__attribute__((visibility("default")));
void *_rtld_dlsym(void *handle, const char *symbol)
	__attribute__((visibility("default")));
/* The same two, told the address of the code that called dlopen/dlsym: the
 * caller's search paths and local scope apply, and RTLD_NEXT means the
 * objects after the caller's. */
void *_rtld_dlopen_from(const char *filename, int flags, const void *caller)
	__attribute__((visibility("default")));
void *_rtld_dlsym_from(void *handle, const char *symbol, const void *caller)
	__attribute__((visibility("default")));
void *_rtld_dlvsym_from(void *handle, const char *symbol, const char *version,
			const void *caller) __attribute__((visibility("default")));
int _rtld_dlclose(void *handle) __attribute__((visibility("default")));
int _rtld_dlinfo(void *handle, int request, void *arg)
	__attribute__((visibility("default")));
char *_rtld_dlerror(void) __attribute__((visibility("default")));

/* ------------------------------------------------------------------ *
 * TLS interface for libc.
 *
 * libc creates a thread's stack and control block, so it — not the loader —
 * has to place the per-thread TLS area.  These three calls tell it how much
 * room to leave below the thread pointer and fill that area with the initial
 * images.  Keeping the knowledge of which objects own which slice here means
 * libc never has to walk the object list.
 * ------------------------------------------------------------------ */

uint64_t _rtld_tls_size(void) __attribute__((visibility("default")));
uint64_t _rtld_tls_align(void) __attribute__((visibility("default")));
void _rtld_tls_init(void *tp) __attribute__((visibility("default")));

/* Bytes that must be reserved BELOW the thread pointer. */
uint64_t _rtld_tls_size(void)
{
	return rtld_g_tls_reserved;
}

uint64_t _rtld_tls_align(void)
{
	return g_tls_static_align;
}

/* Fill [tp - _rtld_tls_size(), tp) with each object's initial image, zeroing
 * the .tbss remainder.  The caller has already zeroed the block, but do it
 * again per-object so a recycled allocation cannot leak another thread's
 * values. */
void _rtld_tls_init(void *tp)
{
	uint8_t *t = (uint8_t *)tp;
	uint64_t sigs;

	if (!t || !g_tls_initialised)
		return;
	rtld_tls_lock(&sigs);
	for (uint64_t id = 1; id <= g_tls_max_modid; id++) {
		const struct rtld_tls_mod *m = &g_tls_mods[id];

		/* A dynamic module has no slice here; its block is made when
		 * this thread first reaches for it. */
		if (!m->in_use || m->dynamic || !m->memsz)
			continue;
		uint8_t *dst = t + m->offset;
		rtld_memset(dst, 0, m->memsz);
		if (m->filesz && m->image)
			rtld_memcpy(dst, (const void *)m->image, m->filesz);
	}
	/* The vector itself, at the bottom of the same reservation, and the
	 * thread on the list a later dlopen fills static slices through.  The
	 * C library calls _rtld_tls_free() for every block it set up this way
	 * before releasing it, whether the thread ran or not. */
	rtld_dtv_setup((uint64_t)t);
	rtld_thread_add((uint64_t)t);
	rtld_tls_unlock(sigs);
}

static dso_t *rtld_dso_for_addr(uint64_t a);

/* Make `d' and everything in its search list global (RTLD_GLOBAL). */
static int rtld_promote(dso_t *d)
{
	if (rtld_build_search(d) != 0)
		return -1;
	for (uint32_t i = 0; i < d->nsearch; i++)
		if (d->search[i])
			rtld_gscope_add(d->search[i]);
	return 0;
}

/* Forget every link other objects hold to `d', which is going away. */
static void rtld_forget(dso_t *d)
{
	for (int i = 0; i < g_ndsos; i++) {
		dso_t *o = &g_dsos[i];

		if (o == d)
			continue;
		if (o->loader == d)
			o->loader = NULL;
		if (o->scope_root == d && o->live) {
			/* Its local scope was `d''s list; from now on its own
			 * dependency tree, which it is guaranteed to need. */
			if (rtld_build_search(o) == 0)
				__atomic_store_n(&o->scope_root, o,
						 __ATOMIC_RELEASE);
			else
				__atomic_store_n(&o->scope_root, NULL,
						 __ATOMIC_RELEASE);
		}
	}
}

/* The object `caller' (an address in its code) belongs to, else the program. */
static dso_t *rtld_caller_dso(const void *caller)
{
	dso_t *d = caller ? rtld_dso_for_addr((uint64_t)caller) : NULL;

	return d ? d : g_main_dso;
}

/* The program or the loader, named by a path whose base name is theirs.
 * Neither was mapped by this loader, so its file identity is not known; a
 * second copy of either cannot work, so the name decides. */
static dso_t *rtld_find_unmapped(const char *path)
{
	const char *bn = rtld_basename(path);

	for (int i = 0; i < g_ndsos; i++) {
		dso_t *o = &g_dsos[i];

		if (o->live && !o->has_id && !o->unloading &&
		    (o->is_main || o == g_rtld_dso) && o->name &&
		    rtld_strcmp(rtld_basename(o->name), bn) == 0)
			return o;
	}
	return NULL;
}

/* The loaded object `filename' names, without loading anything: by name or
 * soname for a bare name, by the file's identity for a path. */
static dso_t *rtld_find_loaded(const char *filename)
{
	uint64_t dev, ino;
	dso_t *d = NULL;
	int fd;

	if (!rtld_has_slash(filename))
		return rtld_find_dso(filename);
	if (rtld_strlen(filename) >= RTLD_PATH_LIMIT)
		return NULL;
	fd = rtld_open(rtld_abs_path(filename), O_RDONLY);
	if (fd >= 0) {
		if (rtld_file_id(fd, &dev, &ino) == 0)
			d = rtld_find_by_id(dev, ino);
		rtld_close(fd);
	}
	return d ? d : rtld_find_unmapped(filename);
}

/* Is `h' a handle dlopen() handed out (an object still loaded)? */
static int rtld_valid_handle(const void *h)
{
	uint64_t a = (uint64_t)h, lo = (uint64_t)&g_dsos[0];
	uint64_t hi = (uint64_t)&g_dsos[g_ndsos];

	if (a < lo || a >= hi || (a - lo) % sizeof(dso_t))
		return 0;
	return ((const dso_t *)h)->live && !((const dso_t *)h)->unloading;
}

/* The body of dlopen, with the loader lock already held.  Split out rather
 * than locked inline because it returns from a dozen places and every one of
 * them has to unlock. */
static void *rtld_dlopen_locked(const char *filename, int flags,
				const void *caller)
{
	dso_t *ld;

	g_dlerror_set = 0;
	if (!filename)
		return g_main_dso;

	if (flags & RTLD_NOLOAD) {
		/* Only a question: "is it loaded?"  No is not an error. */
		ld = rtld_find_loaded(filename);
		if (!ld)
			return NULL;
	} else {
		rtld_load_begin();
		ld = rtld_load_library(filename, rtld_caller_dso(caller));
		if (ld && ld->loading && rtld_build_search(ld) != 0) {
			rtld_load_why("out of memory", 2);
			ld = NULL;
			/* Everything this load brought in, the named object
			 * included, is still marked and goes in the abort. */
		}
		if (!ld) {
			/* Leave nothing behind: a later dlopen of the same
			 * name must try again from scratch, not find the
			 * remains of this one. */
			rtld_load_abort();
			size_t pos = 0;
			rtld_error_cat(&pos, "cannot load shared library: ");
			rtld_error_cat(&pos, filename);
			if (g_load_dep[0]) {
				rtld_error_cat(&pos, ": dependency ");
				rtld_error_cat(&pos, g_load_dep);
			}
			rtld_error_cat(&pos, ": ");
			rtld_error_cat(&pos,
				       g_load_why ? g_load_why : "load failed");
			g_dlerror_set = 1;
			return NULL;
		}
	}

	if (!ld->loading) {
		/* Already loaded (found by name, soname or file). */
		if (!(flags & RTLD_NOLOAD))
			rtld_load_commit();
		if ((flags & RTLD_GLOBAL) && rtld_promote(ld) != 0) {
			rtld_set_error("out of memory");
			return NULL;
		}
		if (flags & RTLD_NODELETE)
			ld->nodelete = 1;
		ld->refcount++;
		return ld;
	}

	/* Everything this call brought in gets the new object's tree as its
	 * local scope -- set before relocating, which searches it. */
	for (int i = 0; i < g_ndsos; i++)
		if (g_dsos[i].loading)
			__atomic_store_n(&g_dsos[i].scope_root, ld,
					 __ATOMIC_RELEASE);
	rtld_load_commit();
	if (flags & RTLD_NODELETE)
		ld->nodelete = 1;
	/* Counted before any of its code runs (IFUNC resolvers, constructors):
	 * a dlclose() from in there must not find the new tree unused. */
	ld->refcount++;

	/* Relocate everything that is not done yet, not just the object named:
	 * loading it may have pulled in its own DT_NEEDED dependencies, and
	 * those arrive unrelocated.  Dependencies first. */
	int n;
	dso_t **order = rtld_setup_order(ld, &n);

	rtld_relocate_tree(order, n);
	/* Lock down RELRO for anything newly relocated (see the startup path). */
	for (int i = 0; i < g_ndsos; i++)
		if (g_dsos[i].live)
			rtld_protect_relro(&g_dsos[i]);
	/* No-op after the first call (the startup path lays the block out). */
	rtld_init_tls();
	/* Now that the images are relocated, fill the static TLS slice of
	 * every newly assigned object in every thread (rtld_assign_tls left
	 * it for this).  Before the constructors: those may already read
	 * __thread variables, in any thread. */
	for (int i = 0; i < g_ndsos; i++) {
		dso_t *t = &g_dsos[i];

		if (!t->live || !t->tls_needs_init)
			continue;
		t->tls_needs_init = 0;
		rtld_tls_fill_static(t);
	}
	/* Into the global scope only now, relocated: a lazy binding in another
	 * thread may find it there at once. */
	if ((flags & RTLD_GLOBAL) && rtld_promote(ld) != 0) {
		rtld_set_error("out of memory");
		/* Loaded and usable through the handle; not global. */
	}

	/* Tell a debugger the object list grew -- before any constructor runs,
	 * so that one stopped in a constructor knows the object it is in.
	 *
	 * Announced as RT_ADD first and RT_CONSISTENT after, with the list only
	 * edited in between: a debugger stopped at either call can tell from
	 * r_state whether what it is looking at is finished.  Everything newly
	 * loaded is added, not just the object named -- a dlopen pulls in its
	 * own dependencies, and a debugger that never heard about those cannot
	 * resolve a symbol in one. */
	rtld_debug_state(RT_ADD);
	for (int i = 0; i < g_ndsos; i++) {
		dso_t *t = &g_dsos[i];

		/* Not already on the list, and a loaded object. */
		if (t->live && !t->lm.l_ld && t->dynamic)
			rtld_link_map_add(t);
	}
	rtld_debug_state(RT_CONSISTENT);

	/* Constructors, dependencies first. */
	rtld_init_tree(order, n);
	return ld;
}

void *_rtld_dlopen_from(const char *filename, int flags, const void *caller)
{
	rtld_lock();
	void *r = rtld_dlopen_locked(filename, flags, caller);
	rtld_unlock();
	return r;
}

void *_rtld_dlopen(const char *filename, int flags)
{
	return _rtld_dlopen_from(filename, flags, NULL);
}

/* Locked for the walk of g_dsos, which a concurrent dlopen may be appending
 * to or a dlclose zeroing underneath it.  Recursion makes this safe to reach
 * from a constructor running inside dlopen. */
static void *rtld_dlsym_locked(void *handle, const char *symbol,
			       const struct rtld_ver *ver, const void *caller)
{
	sym_result_t sr = { NULL, NULL };
	uint32_t gh = gnu_hash_fn(symbol);

	g_dlerror_set = 0;
	if (handle == RTLD_NEXT) {
		/* The definition that comes after the caller's own object in
		 * the caller's scope: global, then its local one. */
		dso_t *me = rtld_caller_dso(caller);
		struct rtld_scope *s = g_gscope;
		int i = 0, found = 0;

		if (me->global) {
			for (; i < s->n; i++)
				if (s->v[i] == me) {
					i++;
					break;
				}
			rtld_search_list(s->v + i, (uint32_t)(s->n - i), symbol,
					 gh, ver, NULL, &sr);
		}
		if (!sr.sym && me->scope_root && me->scope_root->search) {
			dso_t *r = me->scope_root;
			uint32_t j = 0;

			if (!me->global) {
				for (; j < r->nsearch; j++)
					if (r->search[j] == me) {
						j++;
						found = 1;
						break;
					}
				if (!found)
					j = r->nsearch;
			}
			rtld_search_list(r->search + j, r->nsearch - j, symbol,
					 gh, ver, NULL, &sr);
		}
		if (sr.sym && ELF64_ST_BIND(sr.sym->st_info) == STB_GNU_UNIQUE)
			sr = rtld_unique(symbol, gh, ver, me, sr);
	} else if (handle == RTLD_DEFAULT ||
		   (rtld_valid_handle(handle) && ((dso_t *)handle)->is_main)) {
		/* The program's own handle -- what dlopen(NULL) returns --
		 * stands for the whole global scope, not for the executable's
		 * symbol table: the program, everything it depends on, and
		 * everything opened RTLD_GLOBAL since.  A program that looks
		 * itself up for a name one of its libraries defines (a
		 * GtkBuilder signal handler such as gtk_widget_destroy) holds
		 * only an undefined use of it; the definition it asks
		 * for is the library's.  RTLD_DEFAULT adds the caller's local
		 * scope, as it is the scope the caller's own lookups see. */
		sr = rtld_lookup_symbol(symbol, ver,
					handle == RTLD_DEFAULT ?
						rtld_caller_dso(caller) :
						NULL,
					NULL);
	} else if (!rtld_valid_handle(handle)) {
		rtld_set_error("invalid handle");
		return NULL;
	} else {
		/* A handle: the object and its dependencies, breadth first. */
		dso_t *d = (dso_t *)handle;

		if (rtld_build_search(d) == 0)
			rtld_search_list(d->search, d->nsearch, symbol, gh,
					 ver, NULL, &sr);
		if (sr.sym && ELF64_ST_BIND(sr.sym->st_info) == STB_GNU_UNIQUE)
			sr = rtld_unique(symbol, gh, ver, d, sr);
	}
	if (sr.sym && sr.dso)
		return (void *)rtld_sym_addr(sr);
	rtld_set_error(handle == RTLD_DEFAULT || handle == RTLD_NEXT ?
			       "symbol not found" :
			       "symbol not found in object");
	return NULL;
}

void *_rtld_dlsym_from(void *handle, const char *symbol, const void *caller)
{
	rtld_lock();
	void *r = rtld_dlsym_locked(handle, symbol, &g_no_version, caller);
	rtld_unlock();
	return r;
}

/* dlvsym(): the definition of exactly that version (a hidden one too). */
void *_rtld_dlvsym_from(void *handle, const char *symbol, const char *version,
			const void *caller)
{
	struct rtld_ver ver = { version, 0, 1 };

	if (!version)
		return _rtld_dlsym_from(handle, symbol, caller);
	ver.hash = elf_hash_fn(version);
	rtld_lock();
	void *r = rtld_dlsym_locked(handle, symbol, &ver, caller);
	rtld_unlock();
	return r;
}

void *_rtld_dlsym(void *handle, const char *symbol)
{
	return _rtld_dlsym_from(handle, symbol, NULL);
}

/* Unload every object nothing needs any more.
 *
 * Needed is what can be reached, through DT_NEEDED and through bindings to
 * objects outside it (reldeps), from an object that is open (dlopen()
 * handles), never unloaded (NODELETE, the start-up set), or still being
 * loaded.  Reachability rather than per-dependency counts, so that a cycle of
 * libraries that need each other goes as soon as nothing outside needs it.
 *
 * The finalisers of everything going run first, in the reverse of the order
 * the constructors finished in, while every one of those objects is still
 * there.  Then each is made invisible and left as a zombie for rtld_reap. */
static void rtld_unload_unused(void)
{
	dso_t **st, **gone;
	int sp = 0, ngone = 0;

	st = rtld_alloc(2 * MAX_DSOS * sizeof(*st));
	if (!st)
		return; /* keep everything rather than guess */
	gone = st + MAX_DSOS;
	if (++g_visit_stamp == 0)
		g_visit_stamp = 1;
	for (int i = 0; i < g_ndsos; i++) {
		dso_t *d = &g_dsos[i];

		if (!d->live || d->unloading)
			continue;
		if (d->refcount > 0 || d->nodelete || d->is_main ||
		    d == g_rtld_dso || d->loading || !d->relocated) {
			d->visit = g_visit_stamp;
			st[sp++] = d;
		}
	}
	while (sp) {
		dso_t *o = st[--sp];

		for (uint32_t k = 0; k < o->ndeps + o->nreldeps; k++) {
			dso_t *c = k < o->ndeps ? o->deps[k] :
						  o->reldeps[k - o->ndeps];

			if (c && c->live && !c->unloading &&
			    c->visit != g_visit_stamp) {
				c->visit = g_visit_stamp;
				st[sp++] = c;
			}
		}
	}
	/* What goes, finalisation order: initialised ones latest-finished
	 * first, then any whose constructors never ran. */
	for (int i = g_ninit; i > 0; i--) {
		dso_t *d = g_init_list[i - 1];

		if (d->live && !d->unloading && d->visit != g_visit_stamp) {
			d->unloading = 1;
			gone[ngone++] = d;
		}
	}
	for (int i = 0; i < g_ndsos; i++) {
		dso_t *d = &g_dsos[i];

		if (d->live && !d->unloading && d->visit != g_visit_stamp) {
			d->unloading = 1;
			gone[ngone++] = d;
		}
	}
	if (!ngone) {
		rtld_free(st, 2 * MAX_DSOS * sizeof(*st));
		return;
	}

	/* Marked `unloading' first: a dlclose() or dlopen() made by one of
	 * these finalisers leaves them alone. */
	for (int i = 0; i < ngone; i++)
		rtld_run_fini(gone[i]);

	/* Nothing may be left that would call into these pages once they are
	 * gone.  An object's own finalizers clear what it registered under
	 * its own handle, but atexit(3) cannot tag a registration with the
	 * object its caller lives in -- it is compiled once, inside the C
	 * library -- so a handler registered that way survives the object
	 * and exit() later jumps into the hole where it used to be.  The
	 * symptom is a crash on the way out with the instruction pointer in
	 * unmapped memory, long after the call that caused it.
	 *
	 * The C library is asked to drop anything pointing into the range,
	 * whatever it was tagged with.  Looked up rather than called
	 * directly: the loader links against nothing, and a program without
	 * a C library has nothing to purge. */
	{
		sym_result_t pr = rtld_lookup_symbol("__cxa_purge_range",
						     &g_no_version, NULL, NULL);

		for (int i = 0; i < ngone; i++) {
			dso_t *d = gone[i];

			if (pr.sym && pr.dso && pr.dso->live &&
			    !pr.dso->unloading && d->map_base && d->map_size)
				((void (*)(void *, unsigned long))(
					pr.dso->base + pr.sym->st_value))(
					(void *)d->map_base, d->map_size);
		}
	}

	/* Off the debugger's list BEFORE the pages go away, and announced as
	 * RT_DELETE while it happens.  A debugger that read the list after the
	 * unmap but before the removal would follow l_ld into memory that is no
	 * longer mapped -- the list has to stop describing the object strictly
	 * before the object stops existing. */
	rtld_debug_state(RT_DELETE);
	for (int i = 0; i < ngone; i++)
		rtld_link_map_remove(gone[i]);
	/* Out of every scope and out of sight of the lock-free readers. */
	for (int i = 0; i < ngone; i++) {
		__atomic_store_n(&gone[i]->live, 0, __ATOMIC_RELEASE);
		rtld_gscope_remove(gone[i]);
	}
	for (int i = 0; i < ngone; i++) {
		dso_t *d = gone[i];

		rtld_forget(d);
		/* Its TLS module id goes back for reuse; every thread's
		 * vector drops its block for it on the next access (see
		 * rtld_tls_slow). */
		rtld_tls_mod_remove(d);
		rtld_init_list_remove(d);
		/* Released by rtld_reap once no reader can be looking. */
		d->zombie = 1;
		/* Tells anything caching per-object data that its cache is
		 * now stale. */
		g_dl_subs++;
	}
	__atomic_store_n(&g_zombies, 1, __ATOMIC_RELAXED);
	rtld_debug_state(RT_CONSISTENT);
	rtld_free(st, 2 * MAX_DSOS * sizeof(*st));
}

static int rtld_dlclose_locked(void *handle)
{
	dso_t *d = (dso_t *)handle;

	g_dlerror_set = 0;
	if (!rtld_valid_handle(d)) {
		rtld_set_error("invalid handle");
		return -1;
	}
	if (d->is_main)
		return 0;
	if (d->refcount <= 0) {
		rtld_set_error("shared object not open");
		return -1;
	}
	/* Still open through another handle, or kept for good. */
	if (--d->refcount > 0)
		return 0;
	/* Once exit() is running the finalisers nothing is unloaded: one
	 * still to run may use it. */
	if (g_exiting)
		return 0;
	rtld_unload_unused();
	return 0;
}

int _rtld_dlclose(void *handle)
{
	rtld_lock();
	int r = rtld_dlclose_locked(handle);
	rtld_unlock();
	return r;
}

/* dlinfo(): the requests <dlfcn.h> documents, by its numbers. */
#define RTLD_DI_LINKMAP 2
#define RTLD_DI_ORIGIN 6

static int rtld_dlinfo_locked(void *handle, int request, void *arg)
{
	dso_t *d = handle;
	const char *dir;
	char *out = arg;
	size_t len;

	g_dlerror_set = 0;
	if (!rtld_valid_handle(handle)) {
		rtld_set_error("invalid handle");
		return -1;
	}
	switch (request) {
	case RTLD_DI_LINKMAP:
		*(struct link_map **)arg = &d->lm;
		return 0;
	case RTLD_DI_ORIGIN:
		dir = rtld_origin(d, &len);
		if (!dir) {
			rtld_set_error("directory of the object not known");
			return -1;
		}
		for (size_t i = 0; i < len; i++)
			out[i] = dir[i];
		out[len] = '\0';
		return 0;
	default:
		rtld_set_error("dlinfo request not supported");
		return -1;
	}
}

int _rtld_dlinfo(void *handle, int request, void *arg)
{
	rtld_lock();
	int r = rtld_dlinfo_locked(handle, request, arg);
	rtld_unlock();
	return r;
}

/* The child of fork() has one thread, the one that forked (`parent_tid' in
 * the parent; it has a new id here).  Whatever another thread held or
 * counted in the loader belongs to a thread that does not exist in the
 * child, so it is let go.  The loader lock is kept only if the forking
 * thread itself held it (fork from inside a constructor dlopen runs), and
 * then under the thread's new id.  The reader count and the TLS lock are
 * never held across a call out of the loader, so the forking thread cannot
 * be inside either.  Called by the C library's fork, in the child. */
void _rtld_fork_child(int parent_tid) __attribute__((visibility("default")));
void _rtld_fork_child(int parent_tid)
{
	__atomic_store_n(&g_readers, 0, __ATOMIC_RELAXED);
	__atomic_store_n(&g_tls_lock, 0, __ATOMIC_RELAXED);
	/* The only thread left is this one. */
	if (g_threads) {
		uint64_t me;

		__asm__ volatile("mov %%fs:0, %0" : "=r"(me));
		g_threads = 0;
		rtld_thread_add(me);
	}
	if (g_dl_lock && g_dl_lock_owner == parent_tid && parent_tid) {
		g_dl_lock = 1; /* no waiters: they were other threads */
		g_dl_lock_owner = rtld_gettid();
	} else {
		g_dl_lock = 0;
		g_dl_lock_owner = 0;
		g_dl_lock_depth = 0;
	}
}

/* Run the finalisers of every object whose constructors ran, the latest to
 * finish first -- an object before everything it depends on.  Called by the C
 * library's exit(), after the program's own.  The lock is held only to pick
 * the next one, not across it: a finaliser may wait for another thread that
 * is in a dl call.  One a finaliser loads meanwhile is finalised too. */
void _rtld_fini(void) __attribute__((visibility("default")));
void _rtld_fini(void)
{
	for (;;) {
		dso_t *d = NULL;

		rtld_lock();
		g_exiting = 1;
		for (int i = g_ninit; i > 0 && !d; i--)
			if (g_init_list[i - 1]->live &&
			    !g_init_list[i - 1]->finalized)
				d = g_init_list[i - 1];
		if (d)
			d->finalized = 1; /* claimed, by this thread */
		rtld_unlock();
		if (!d)
			return;
		rtld_call_fini(d);
	}
}

char *_rtld_dlerror(void)
{
	if (g_dlerror_set) {
		g_dlerror_set = 0;
		return g_dlerror_buf;
	}
	return NULL;
}

/* ================================================================== */
/*  Object introspection: _dl_find_object, dl_iterate_phdr, dladdr    */
/*                                                                    */
/*  All three answer the same question -- which loaded object covers  */
/*  this address, and what is in its program headers -- so all three  */
/*  are here, where the object list is, and libc wraps them.          */
/*                                                                    */
/*  _dl_find_object is not an optional extra.  It is how the C++      */
/*  exception unwinter finds an object's PT_GNU_EH_FRAME from a       */
/*  program counter: without it every throw ends in std::terminate    */
/*  rather than in the matching catch, and the failure names neither  */
/*  the loader nor the missing call.                                  */
/* ================================================================== */

struct rtld_find_object {
	unsigned long long dlfo_flags;
	void *dlfo_map_start;
	void *dlfo_map_end;
	void *dlfo_link_map;
	void *dlfo_eh_frame;
	unsigned long long __dlfo_reserved[7];
};

struct rtld_phdr_info {
	uint64_t dlpi_addr;
	const char *dlpi_name;
	const Elf64_Phdr *dlpi_phdr;
	uint16_t dlpi_phnum;
	unsigned long long dlpi_adds;
	unsigned long long dlpi_subs;
	size_t dlpi_tls_modid;
	void *dlpi_tls_data;
};

int _rtld_find_object(void *addr, struct rtld_find_object *result)
	__attribute__((visibility("default")));
static int rtld_find_object_read(void *addr, struct rtld_find_object *result);
int _rtld_iterate_phdr(int (*cb)(struct rtld_phdr_info *, size_t, void *),
		       void *data) __attribute__((visibility("default")));
int _rtld_dladdr(const void *addr, const char **fname, void **fbase,
		 const char **sname, void **saddr)
	__attribute__((visibility("default")));

/* The address range an object occupies: from its lowest PT_LOAD to the end of
 * its highest.  Derived from the program headers rather than read from
 * map_base/map_size, because those describe the mapping the loader made and are
 * not set for the main executable, which the kernel mapped. */
static void rtld_dso_bounds(const dso_t *d, uint64_t *start, uint64_t *end)
{
	uint64_t lo = (uint64_t)-1, hi = 0;

	for (int i = 0; i < d->phnum; i++) {
		if (d->phdrs[i].p_type != PT_LOAD)
			continue;
		uint64_t s = d->base + d->phdrs[i].p_vaddr;
		uint64_t e = s + d->phdrs[i].p_memsz;
		if (s < lo)
			lo = s;
		if (e > hi)
			hi = e;
	}
	if (lo == (uint64_t)-1)
		lo = d->base;
	if (hi < lo)
		hi = lo;
	*start = lo;
	*end = hi;
}

static dso_t *rtld_dso_for_addr(uint64_t a)
{
	int n = __atomic_load_n(&g_ndsos, __ATOMIC_ACQUIRE);

	for (int i = 0; i < n; i++) {
		dso_t *d = &g_dsos[i];
		uint64_t lo, hi;

		/* A dlclose()d slot is zeroed, so it has no headers to walk. */
		if (!rtld_is_live(d) || !d->phdrs || !d->phnum)
			continue;
		rtld_dso_bounds(d, &lo, &hi);
		if (a >= lo && a < hi)
			return d;
	}
	return NULL;
}

int _rtld_find_object(void *addr, struct rtld_find_object *result)
{
	int r;

	if (!result)
		return -1;
	rtld_read_enter();
	r = rtld_find_object_read(addr, result);
	rtld_read_exit();
	return r;
}

static int rtld_find_object_read(void *addr, struct rtld_find_object *result)
{
	dso_t *d = rtld_dso_for_addr((uint64_t)addr);
	uint64_t lo, hi;

	if (!d)
		return -1;
	rtld_dso_bounds(d, &lo, &hi);

	result->dlfo_flags = 0;
	result->dlfo_map_start = (void *)lo;
	result->dlfo_map_end = (void *)hi;
	result->dlfo_link_map = d;
	result->dlfo_eh_frame = NULL;
	for (int i = 0; i < 7; i++)
		result->__dlfo_reserved[i] = 0;

	/* The unwinder's actual question.  An object without the segment is not
	 * an error -- it simply has no exception data, and the caller then knows
	 * to look no further rather than searching a table that is not there. */
	for (int i = 0; i < d->phnum; i++)
		if (d->phdrs[i].p_type == PT_GNU_EH_FRAME) {
			result->dlfo_eh_frame =
				(void *)(d->base + d->phdrs[i].p_vaddr);
			break;
		}
	return 0;
}

int _rtld_iterate_phdr(int (*cb)(struct rtld_phdr_info *, size_t, void *),
		       void *data)
{
	if (!cb)
		return 0;
	/* Counted as a reader for the whole walk, callbacks included, so no
	 * object it reports can be unmapped while the callback looks at it. */
	rtld_read_enter();
	int n = __atomic_load_n(&g_ndsos, __ATOMIC_ACQUIRE);
	for (int i = 0; i < n; i++) {
		dso_t *d = &g_dsos[i];
		struct rtld_phdr_info info;
		int r;

		if (!rtld_is_live(d) || !d->phdrs || !d->phnum)
			continue;
		info.dlpi_addr = d->base;
		/* The main executable is reported with an empty name, which is
		 * what every caller of this interface expects to identify it
		 * by; the loader stores a placeholder for its own use. */
		info.dlpi_name = d->is_main ? "" : d->name;
		info.dlpi_phdr = d->phdrs;
		info.dlpi_phnum = d->phnum;
		info.dlpi_adds = g_dl_adds;
		info.dlpi_subs = g_dl_subs;
		info.dlpi_tls_modid = (size_t)d->tls_modid;
		info.dlpi_tls_data = NULL;

		/* A non-zero return ends the walk and is passed back: the
		 * caller uses it to say "found it, stop". */
		r = cb(&info, sizeof(info), data);
		if (r) {
			rtld_read_exit();
			return r;
		}
	}
	rtld_read_exit();
	return 0;
}

/* The defined symbol with the highest address at or below `a`, within one
 * object.  Walking the symbol table linearly is right here: the hash tables
 * answer name-to-address, and this is the other direction. */
static const Elf64_Sym *rtld_sym_for_addr(const dso_t *d, uint64_t a)
{
	const Elf64_Sym *best = NULL;
	uint32_t n = 0;

	if (!d->symtab || !d->strtab)
		return NULL;

	/* How many symbols there are is not recorded in the dynamic section, so
	 * it is taken from whichever hash table the object carries: the SysV
	 * chain has one entry per symbol, and the GNU table's last bucket chain
	 * ends at the highest index it covers. */
	if (d->sysv_hash) {
		n = d->sysv_nchain;
	} else if (d->gnu_hash && d->gnu_nbuckets) {
		uint32_t last = 0;
		for (uint32_t i = 0; i < d->gnu_nbuckets; i++)
			if (d->gnu_buckets[i] > last)
				last = d->gnu_buckets[i];
		if (last < d->gnu_symoffset)
			return NULL;
		/* Follow that bucket's chain to its terminator. */
		while (!(d->gnu_chain[last - d->gnu_symoffset] & 1))
			last++;
		n = last + 1;
	}

	for (uint32_t i = 0; i < n; i++) {
		const Elf64_Sym *s = &d->symtab[i];
		uint64_t v;

		if (s->st_shndx == SHN_UNDEF || !s->st_value)
			continue;
		v = d->base + s->st_value;
		if (v > a)
			continue;
		/* Prefer the closest match, and among equals the one whose size
		 * actually covers the address. */
		if (!best || v > d->base + best->st_value)
			best = s;
	}
	return best;
}

static int rtld_dladdr_read(const void *addr, const char **fname,
			    void **fbase, const char **sname, void **saddr);

/* An address in no loaded object -- the vDSO, the stack, the heap -- is
 * simply not found: only objects this loader mapped are consulted. */
int _rtld_dladdr(const void *addr, const char **fname, void **fbase,
		 const char **sname, void **saddr)
{
	int r;

	rtld_read_enter();
	r = rtld_dladdr_read(addr, fname, fbase, sname, saddr);
	rtld_read_exit();
	return r;
}

static int rtld_dladdr_read(const void *addr, const char **fname,
			    void **fbase, const char **sname, void **saddr)
{
	uint64_t a = (uint64_t)addr;
	dso_t *d = rtld_dso_for_addr(a);
	const Elf64_Sym *s;

	if (!d)
		return 0;
	if (fname)
		/* The PATHNAME of the object, not its soname.
		 *
		 * A library that wants to know where it is installed asks
		 * this and takes the directory of the answer.  Handed a bare
		 * "libfoo.so.0" the directory is "." -- which becomes
		 * whatever the process's working directory happens to be, so
		 * the library concludes it lives wherever the user ran the
		 * program from.  Relocatable builds locate their plugins and
		 * data that way: GStreamer reported "Using library installed
		 * in /root", looked for its plugins under that, found none,
		 * and -- since a missing directory is not an error -- said
		 * nothing at all. */
		*fname = d->path ? d->path : d->name;
	if (fbase)
		*fbase = (void *)d->base;
	if (sname)
		*sname = NULL;
	if (saddr)
		*saddr = NULL;

	s = rtld_sym_for_addr(d, a);
	if (s) {
		if (sname)
			*sname = d->strtab + s->st_name;
		if (saddr)
			*saddr = (void *)(d->base + s->st_value);
	}
	return 1;
}

/* ================================================================== */
/*  _dl_main  —  C entry called from _start (rtld_entry.S)           */
/*  Returns the application entry point address.                      */
/* ================================================================== */

uint64_t _dl_main(uint64_t *sp, uint64_t own_base)
	__attribute__((visibility("default")));

uint64_t _dl_main(uint64_t *sp, uint64_t own_base)
{
	/* ---- Locate our own PT_DYNAMIC ---- */
	const Elf64_Ehdr *eh = (const Elf64_Ehdr *)own_base;
	const Elf64_Phdr *ph = (const Elf64_Phdr *)(own_base + eh->e_phoff);
	const Elf64_Dyn *own_dyn = NULL;
	for (int i = 0; i < eh->e_phnum; i++)
		if (ph[i].p_type == PT_DYNAMIC) {
			own_dyn = (const Elf64_Dyn *)(own_base + ph[i].p_vaddr);
			break;
		}

	/* ---- Register ourselves ---- */
	dso_t *rtld = rtld_alloc_dso();
	rtld->name = "ld-likeos.so";
	/* And its path, for the same reason every other object has one: a
	 * debugger opens l_name to read symbols, and the loader appears in
	 * every backtrace that starts before main. */
	rtld->path = "/lib/ld-likeos.so";
	rtld->base = own_base;
	rtld->dynamic = own_dyn;
	rtld->reloc_started = 1;
	rtld->relocated = 1;
	rtld->initialized = 1;
	rtld_parse_dynamic(rtld);
	rtld->live = 1;
	g_rtld_dso = rtld;

	/* ---- Parse auxiliary vector ---- */
	uint64_t argc = sp[0];
	uint64_t *p = sp + 1 + argc + 1; /* past argv + NULL */
	const char *ld_library_path = NULL;
	const char *ld_preload = NULL;
	while (*p) {
		const char *ev = (const char *)*p;

		if (!rtld_strncmp(ev, "LD_LIBRARY_PATH=", 16))
			ld_library_path = ev + 16;
		else if (!rtld_strncmp(ev, "LD_PRELOAD=", 11))
			ld_preload = ev + 11;
		p++; /* skip envp        */
	}
	p++; /* past envp NULL   */

	uint64_t at_phdr = 0, at_phnum = 0, at_entry = 0, at_pagesz = 0;
	while (p[0] != AT_NULL) {
		switch (p[0]) {
		case AT_PHDR:
			at_phdr = p[1];
			break;
		case AT_PHNUM:
			at_phnum = p[1];
			break;
		case AT_ENTRY:
			at_entry = p[1];
			break;
		case AT_PAGESZ:
			at_pagesz = p[1];
			break;
		case AT_SECURE:
			g_secure = p[1] != 0;
			break;
		case AT_EXECFN:
			g_execfn = (const char *)p[1];
			break;
		}
		p += 2;
	}
	if (at_pagesz)
		g_page_size = at_pagesz;
	/* A set-id program does not let its invoker choose its libraries. */
	if (ld_library_path && ld_library_path[0] && !g_secure)
		g_ld_library_path = ld_library_path;
	if (ld_preload && ld_preload[0] && !g_secure)
		g_ld_preload = ld_preload;

	/* ---- Register the main executable ---- */
	dso_t *main_dso = rtld_alloc_dso();
	main_dso->name = "<main>";
	main_dso->is_main = 1;
	g_main_dso = main_dso;
	main_dso->phnum = (uint16_t)at_phnum;

	const Elf64_Phdr *mph = (const Elf64_Phdr *)at_phdr;
	uint64_t main_base = 0;
	for (uint64_t i = 0; i < at_phnum; i++)
		if (mph[i].p_type == PT_PHDR) {
			main_base = at_phdr - mph[i].p_vaddr;
			break;
		}
	if (!main_base) {
		/* Fallback: ELF header is at AT_PHDR - 0x40 (sizeof Elf64_Ehdr) */
		main_base = at_phdr - 0x40;
	}
	main_dso->base = main_base;
	main_dso->phdrs = mph;

	for (uint64_t i = 0; i < at_phnum; i++) {
		if (mph[i].p_type == PT_DYNAMIC)
			main_dso->dynamic =
				(const Elf64_Dyn *)(main_base + mph[i].p_vaddr);
		if (mph[i].p_type == PT_TLS) {
			main_dso->tls_image = main_base + mph[i].p_vaddr;
			main_dso->tls_filesz = mph[i].p_filesz;
			main_dso->tls_memsz = mph[i].p_memsz;
			main_dso->tls_align = mph[i].p_align;
		}
		if (mph[i].p_type == PT_GNU_RELRO) {
			main_dso->relro_start = main_base + mph[i].p_vaddr;
			main_dso->relro_len = mph[i].p_memsz;
		}
	}
	rtld_parse_dynamic(main_dso);
	(void)rtld_assign_tls(main_dso); /* cannot fail before the block exists */
	main_dso->live = 1;

	/* ---- LD_PRELOAD, then DT_NEEDED ----
	 * The program's dependency list (main_dso->deps) is the preloaded
	 * objects followed by its DT_NEEDED entries: the order constructors
	 * and relocation follow (rtld_dep_order). */
	{
		uint32_t cap = 0, k = 0;

		if (main_dso->dynamic)
			for (const Elf64_Dyn *e = main_dso->dynamic;
			     e->d_tag != DT_NULL; e++)
				if (e->d_tag == DT_NEEDED)
					cap++;
		if (g_ld_preload)
			for (const char *c = g_ld_preload; *c; c++)
				cap++; /* at most one per byte */
		if (cap) {
			main_dso->deps = rtld_alloc((size_t)cap *
						    sizeof(dso_t *));
			if (!main_dso->deps)
				rtld_die("out of memory");
		}

		/* Names separated by spaces or colons.  Each one is loaded as
		 * a DT_NEEDED entry of the program would be; one that cannot
		 * be is reported and skipped, as a preload is an addition the
		 * program can run without. */
		for (const char *c = g_ld_preload; c && *c;) {
			static char one[RTLD_PATH_LIMIT];
			size_t n = 0;

			while (*c == ' ' || *c == ':')
				c++;
			while (c[n] && c[n] != ' ' && c[n] != ':')
				n++;
			if (!n)
				break;
			if (n < sizeof(one)) {
				dso_t *pd;

				rtld_memcpy(one, c, n);
				one[n] = '\0';
				pd = rtld_load_library(one, main_dso);
				if (pd) {
					if (k < cap)
						main_dso->deps[k++] = pd;
				} else {
					rtld_write_str("ld-likeos.so: cannot "
						       "preload ");
					rtld_write_str(one);
					rtld_write_str(", ignored\n");
				}
			}
			c += n;
		}

		if (main_dso->dynamic)
			for (const Elf64_Dyn *e = main_dso->dynamic;
			     e->d_tag != DT_NULL; e++)
				if (e->d_tag == DT_NEEDED) {
					const char *need =
						main_dso->strtab + e->d_un.d_val;
					/* Reported here exactly as the
					 * recursive loader does: a library
					 * the program needs that fails to
					 * load must say so by name, not
					 * surface later as a screen of
					 * "undefined symbol". */
					dso_t *nd = rtld_load_library(need,
								      main_dso);

					if (nd) {
						if (k < cap)
							main_dso->deps[k++] = nd;
					} else {
						rtld_report_missing(need);
					}
				}
		main_dso->ndeps = k;
	}

	/* The start-up set is never unloaded. */
	for (int i = 0; i < g_ndsos; i++)
		if (g_dsos[i].live)
			g_dsos[i].nodelete = 1;

	/* The global scope: the program, the preloaded objects, then the rest
	 * in load order, the loader itself last. */
	rtld_gscope_add(main_dso);
	for (int i = 0; i < g_ndsos; i++)
		if (g_dsos[i].live && &g_dsos[i] != rtld)
			rtld_gscope_add(&g_dsos[i]);
	rtld_gscope_add(rtld);

	/* ---- Relocate (dependencies first) ---- */
	int norder;
	dso_t **order = rtld_setup_order(main_dso, &norder);

	rtld_relocate_tree(order, norder);

	/* Publish the debugger rendezvous.
	 *
	 * BEFORE the RELRO lock-down below, and that ordering is the whole
	 * reason it sits here: DT_DEBUG lives in the dynamic section, which is
	 * inside the region about to be made read-only, so the store has to
	 * happen while it is still writable.
	 *
	 * The object list is built in load order with the main executable
	 * first, then announced once as consistent -- there is no debugger
	 * attached yet to see the intermediate states of start-up, and a
	 * program stopped at its entry point wants one complete answer. */
	{
		dso_t *m = NULL;

		for (int i = 0; i < g_ndsos; i++)
			if (g_dsos[i].is_main) {
				m = &g_dsos[i];
				break;
			}
		if (m)
			rtld_link_map_add(m);
		for (int i = 0; i < g_ndsos; i++)
			if (!g_dsos[i].is_main &&
			    (g_dsos[i].name || g_dsos[i].symtab))
				rtld_link_map_add(&g_dsos[i]);
		rtld_publish_r_debug(m, own_base);
		rtld_debug_state(RT_CONSISTENT);
	}

	/* Relocation is done: lock down each object's RELRO region.  After all
	 * of them, not inside the loop -- an object relocated earlier may still
	 * be written by a later one's relocations. */
	for (int i = 0; i < g_ndsos; i++)
		rtld_protect_relro(&g_dsos[i]);

	/* ---- TLS ----
	 * Unconditional: even a program with no __thread data needs the block,
	 * because libc's thread control block lives at the thread pointer. */
	rtld_init_tls();

	/* ---- Initializers, dependencies first ---- */
	rtld_init_tree(order, norder);

	return at_entry;
}
