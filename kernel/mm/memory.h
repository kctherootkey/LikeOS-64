// LikeOS Memory Management - Interface
// Physical Memory Manager, Paging, and Kernel Allocator (kalloc)
//
// Copyright (C) 2026 The LikeOS Project

#ifndef MEMORY_H
#define MEMORY_H

#include <kernel/uapi/types.h>

// Memory constants
#define PAGE_SIZE 0x1000 // 4KB pages
#define PAGE_ALIGN(addr) ((addr + PAGE_SIZE - 1) & ~(PAGE_SIZE - 1))
#define PAGE_ALIGN_DOWN(addr) (addr & ~(PAGE_SIZE - 1))
#define PAGES_PER_BITMAP_ENTRY 32 // 32 pages per uint32_t
#define KERNEL_HEAP_SIZE 0x800000 // 8MB kernel heap size

// User space (its addresses: kernel/mm/layout.h)
/* The main thread's stack: 8 MB, which is what RLIMIT_STACK defaults to on
 * the systems this software was written against, and therefore what its
 * libraries size themselves by.
 *
 * It was 2 MB.  pthread_getattr_np() reports this figure for the main
 * thread (kernel/ke/system.c fills it from user_stack_size), and
 * JavaScriptCore sizes its interpreter stack from it: it allows itself
 * min(reported stack, 5 MB) minus reserve zones.  With 2 MB reported it got
 * ~1.8 MB where the same engine on the same sites gets 5 MB elsewhere, and
 * every framework-heavy page threw "Maximum call stack size exceeded" deep
 * inside site code that never sees it anywhere else.  The sites catch it
 * and show their generic failure: a shop calling a valid e-mail invalid, a
 * consent banner that never records the consent, a messenger's crypto
 * module failing to load, a search returning nothing.  No network or cookie
 * instrument can see it; a small test page never gets deep enough to hit it.
 *
 * Only the top USER_STACK_EAGER_SIZE is mapped at exec, exactly as the
 * whole stack used to be; the rest is a lazy zero-fill region below it
 * (task_register_lazy_region), so the growth room costs physical pages
 * only where a process actually recurses into it. */
#define USER_STACK_SIZE (8 * 1024 * 1024)
#define USER_STACK_EAGER_SIZE (2 * 1024 * 1024)
#define KERNEL_STACK_SIZE (16 * 1024) // 16KB kernel stack per task

// Kernel space virtual address constants
#define KERNEL_OFFSET 0xFFFFFFFF80000000ULL // Higher-half kernel base

// Direct map region - maps ALL physical memory to a high virtual address
// This is the conventional approach: no identity mapping after boot.
// Physical address 0 maps to PHYS_MAP_BASE, phys addr X maps to PHYS_MAP_BASE + X
//
// Where it begins is drawn by the boot loader at every start, which then
// writes the address into each of the instructions made here (the symbols are
// in kernel.lds): the base is a constant in the code and not a variable in
// memory, so nothing has to be loaded for an address translation.  The asm
// is not volatile and has no input: the compiler shares and moves it like any
// other constant.
#define KERNEL_REGION_BASE(symbol)                                     \
	__extension__({                                                \
		uint64_t __base;                                       \
		__asm__("movabsq $" #symbol ", %0" : "=r"(__base));    \
		__base;                                                \
	})
#define PHYS_MAP_BASE KERNEL_REGION_BASE(__physmap_base)
/* Kernel stacks, device memory and everything else that is mapped for itself:
 * kernel/mm/vmalloc.h.  How long the area is the boot loader says. */
#define VMALLOC_BASE KERNEL_REGION_BASE(__vmalloc_base)
#define VMALLOC_MIN_BYTES (1ULL << 40)
#define VMALLOC_MAX_BYTES (32ULL << 40)
/* How many references each page has. */
#define PAGEREF_BASE KERNEL_REGION_BASE(__pageref_base)

// Convert physical address to its direct-mapped virtual address
static inline void *phys_to_virt(uint64_t phys_addr)
{
	return (void *)(PHYS_MAP_BASE + phys_addr);
}

// Convert direct-mapped virtual address back to physical address
static inline uint64_t virt_to_phys(void *virt_addr)
{
	return (uint64_t)virt_addr - PHYS_MAP_BASE;
}

/* Bytes of physical address space the direct map covers: what the
 * bootloader built (RAM rounded up to whole GB), never less than the 16 GB
 * it always maps.  Set from boot_info before the console or any allocator
 * runs (mm_init_direct_map_limit). */
#define DIRECT_MAP_MIN_BYTES (16ULL * 1024 * 1024 * 1024)
extern uint64_t g_direct_map_bytes;

// Check if an address is in the direct map region
static inline bool is_direct_map_addr(uint64_t addr)
{
	return (addr >= PHYS_MAP_BASE) &&
	       (addr - PHYS_MAP_BASE < g_direct_map_bytes);
}

/* Could this value plausibly be a pointer to a kernel object?
 *
 * The descriptor table stores several kinds of thing in one slot: small
 * integers tagging a console stream, a network socket or an epoll instance,
 * and real pointers to kernel objects.  Telling a pointer from a tag means
 * reading a magic field out of the candidate, and that read must never be
 * attempted on a value that is not a kernel address at all -- which is what
 * this answers, before any dereference.
 *
 * ALL kernel ranges are accepted, and that is the point: allocated objects
 * lie in the direct map or in the vmalloc area, static ones in the kernel
 * image.  A predicate that knows only about one of them quietly stops
 * recognising the others' objects -- a failure with no symptom at the point
 * of the mistake.
 */
static inline bool kptr_plausible(uint64_t addr)
{
	if (addr < 0x100000ULL)
		return false; /* a tagged marker, not a pointer */
	if (addr >= KERNEL_OFFSET)
		return true; /* the kernel image */
	return is_direct_map_addr(addr) ||
	       addr - VMALLOC_BASE < VMALLOC_MAX_BYTES;
}

// Check if a physical address is covered by the bootloader's direct map
static inline bool is_phys_in_direct_map(uint64_t phys_addr)
{
	return phys_addr < g_direct_map_bytes;
}

// Function to get dynamic kernel heap start address
uint64_t mm_get_kernel_heap_start(void);

/* ---- Demand paging ----------------------------------------------------
 * Resolve a not-present fault on a user address against the current
 * task's lazy regions (anonymous mmap / brk heap / ELF BSS: zero-fill;
 * file-backed private mmap: page-in from the backing file).  Returns 1
 * if the fault was resolved and execution may resume, 0 if the address
 * is not covered by any lazy region (genuine fault).
 * `from_kernel_mode` is diagnostic: file page-in from a kernel-mode
 * fault means a pre-fault shield is missing at some user-copy site. */
int mm_handle_demand_fault(uint64_t fault_addr, int from_kernel_mode);

/* ==========================================================================
 * Dirty tracking for device mappings.
 *
 * A driver whose device holds a second copy of mapped pages registers these
 * callbacks on the mapping (device_mmap.dirty_ops); they ride on every
 * region record describing it.  `obj' is always the record's dev_obj and
 * `offset' a byte offset within the driver's FILE -- the record's offset
 * plus the page's distance into the record, which survives splits because
 * a split maintains offset = original + delta.
 * ========================================================================== */
struct mm_dirty_ops {
	/* A write faulted against an entry the tracker had write-protected
	 * (PAGE_DIRTY_TRACKED set, PAGE_WRITABLE absent).  Record the page;
	 * the fault handler grants write permission afterwards either way --
	 * the MAPPING is writable, only the tracker had borrowed the bit. */
	void (*mkwrite)(void *obj, uint64_t offset);
	/* The entry for a written page is about to be discarded by unmap,
	 * taking the processor's dirty record with it; called once per such
	 * page so the write is not forgotten. */
	void (*page_dirty)(void *obj, uint64_t offset);
	/* Should a NEW mapping's entries be created with the write bit
	 * withheld?  Asked once per mmap.  A tracker that learns of writes
	 * from faults must say yes: this kernel installs a device mapping's
	 * entries eagerly, and an entry born writable would never fault --
	 * the writes through it would simply never be seen.  (The reference
	 * implementation gets this for free from demand-faulted mappings,
	 * whose entries it creates read-only while fault-tracking.) */
	int (*wp_new_mapping)(void *obj);
	/* A record that can WRITE this object appeared (add = 1) or went away
	 * (add = 0).
	 *
	 * The tracker compares the records it can WALK against the records
	 * that EXIST, and answers a shortfall by reporting the whole object
	 * dirty -- so what "exists" must mean the same thing on both sides,
	 * and a read-only record belongs on neither.  It cannot dirty a page,
	 * and counting it made a browser whose UI process maps every tile
	 * read-only to composite it report every tile whole-dirty for ever.
	 *
	 * Driven from the record's own lifetime (mm_region_ref_hold/drop) and
	 * from mprotect, so a mapping that gains or loses write permission is
	 * counted from that moment. */
	void (*map_census)(void *obj, int add);
};

/* One pass over the CURRENT address space's mappings of one driver object.
 *
 * Matching is by record: in_use, device, dev_obj == obj, dev_dirty == ops
 * (or ops_alt, placed by file_base_alt).
 * `file_base' is the driver-file offset of the object's first page and
 * `npages' its length, so a record's pages can be placed within the object;
 * [first, last) further narrows the pass to a page window of the object.
 *
 * Both walks modify entries with atomic exchanges -- the processor sets
 * accessed/dirty bits with locked cycles of its own, and a plain
 * read-modify-write would lose a bit set between the read and the write --
 * and both return only after the changed translations are gone from every
 * processor, because a stale one still honouring the old entry would let
 * writes through unrecorded.  `marked' counts entries changed; `matched'
 * counts records seen, so the caller can tell whether OTHER address spaces
 * also map the object (their records are not walkable from here). */
struct mm_dirty_walk {
	void *obj;
	const struct mm_dirty_ops *ops;
	uint64_t file_base;
	/* A second flavour of record for the same object, with its own base:
	 * a buffer mapped through an exported descriptor carries the
	 * descriptor's callbacks and addresses the object from byte zero,
	 * where the device-node mapping carries the node's callbacks and sits
	 * at the object's window in the node's offset space.  Both write the
	 * same pages; a sweep that walks only one of them reports the other
	 * as unreachable and the whole object as dirty on every pass.  NULL
	 * when there is no second flavour. */
	const struct mm_dirty_ops *ops_alt;
	uint64_t file_base_alt;
	uint64_t npages;
	uint64_t first, last; /* page window within the object */
	/* clean walk only: called for each dirty page found, with the
	 * page's index within the object. */
	void (*record)(void *arg, uint64_t page);
	void *arg;
	/* out */
	uint64_t marked;
	uint64_t matched;
};
/* Take PAGE_WRITABLE from every writable entry in the window (marking it
 * PAGE_DIRTY_TRACKED); the next write faults and is reported to mkwrite. */
int mm_dirty_wp_mappings(struct mm_dirty_walk *w);
/* Clear the dirty bit of every dirty entry in the window, reporting each
 * through `record'. */
int mm_dirty_clean_mappings(struct mm_dirty_walk *w);

/* Pre-fault a user buffer range before copying to/from it while holding
 * FS/socket locks: materialises lazy pages (and resolves COW when the
 * copy will WRITE into the buffer) so no page fault needing file I/O can
 * fire inside a lock-holding copy loop.  Anonymous zero-fill faults are
 * safe from any context, so this shield only *needs* to run where the
 * buffer might overlap a file-backed lazy mapping — but it is cheap and
 * called unconditionally from the read/write/send/recv entry points.
 *
 * Returns how much of the range, from its start, the kernel may touch for
 * the process: `len', or less where a page that cannot be reached begins
 * -- a PROT_NONE page, or one no mapping provides.  The entry points
 * transfer no more than that (and fail with -EFAULT when it is 0). */
uint64_t mm_prefault_user_range(uint64_t addr, uint64_t len, int for_write);
/* How much of the current task's [addr, addr + len), from its start, the
 * kernel may read or write on the task's behalf: up to the first PROT_NONE
 * page (resident or not) or page nothing maps.  With `resolve', pages not
 * yet resident are faulted in on the way (interrupts on only), which is
 * what tells a lazy mapping from a hole; without it they are taken as
 * reachable and left to the access.  An exact-length copy asks with
 * `resolve' and fails unless the answer is `len'. */
uint64_t mm_user_access_prefix(uint64_t addr, uint64_t len, int resolve);
/* Can the kernel write all of [addr, addr + len) for the current task, as
 * the task itself could?  A resident page that is not writable is resolved
 * the way the task's own write fault would be (copy-on-write); false when
 * one cannot be -- a page the program made read-only -- so the caller
 * reports EFAULT instead of faulting.  With interrupts off nothing can be
 * resolved, and the range is left to the access. */
bool mm_user_make_writable(uint64_t addr, uint64_t len);
bool mm_user_write_ready(uint64_t addr, uint64_t len);

/* Map `file' into the calling process from kernel context (a driver
 * answering an ioctl with an address): mmap(2) semantics with no address
 * hint and no descriptor number recorded.  Returns the address or a
 * negative errno.  The caller must not hold the address-space lock. */
struct vfs_file;
int64_t mm_mmap_file(struct vfs_file *file, uint64_t length, uint64_t prot,
		     uint64_t flags, uint64_t offset);

// Page flags for virtual memory
#define PAGE_PRESENT 0x001
#define PAGE_WRITABLE 0x002
#define PAGE_USER 0x004
#define PAGE_WRITE_THROUGH 0x008
#define PAGE_CACHE_DISABLE 0x010
#define PAGE_ACCESSED 0x020
#define PAGE_DIRTY 0x040
#define PAGE_SIZE_FLAG 0x080
#define PAGE_GLOBAL 0x100
#define PAGE_COW 0x200 // Copy-on-Write marker (available bit)
// Device MMIO mapping marker (available bit 10): the physical page behind
// this PTE belongs to a device BAR (e.g. framebuffer VRAM), NOT to the
// physical page allocator.  Unmap/teardown/clone paths must never free,
// refcount or COW such pages — only clear or copy the PTE.
#define PAGE_DEVICE 0x400
/* Write permission withheld by a dirty tracker (available bit 11).  Set
 * when mm_dirty_wp_mappings() takes PAGE_WRITABLE away from an entry so
 * the write fault that follows is recognised as bookkeeping rather than a
 * protection error, and so mprotect() knows the missing write bit is not
 * its to restore.  Only meaningful together with PAGE_DEVICE. */
#define PAGE_DIRTY_TRACKED 0x800
#define PAGE_NO_EXECUTE 0x8000000000000000ULL

// Physical address mask for extracting physical address from page table entries
// Bits 12-51 contain the physical address, bits 0-11 are flags, bits 52-62 are available/reserved, bit 63 is NX
#define PTE_ADDR_MASK 0x000FFFFFFFFFF000ULL

// Flag mask including NX bit (for preserving flags when copying PTEs)
#define PTE_FLAGS_MASK (0xFFFULL | PAGE_NO_EXECUTE)

// UEFI memory map entry (matching bootloader)
typedef struct {
	uint32_t type;
	uint32_t pad;
	uint64_t physical_start;
	uint64_t virtual_start;
	uint64_t number_of_pages;
	uint64_t attribute;
} memory_map_entry_t;

// UEFI memory type constants (matching EfiMemoryType from UEFI spec)
#define EFI_RESERVED_MEMORY_TYPE 0 // Not usable
#define EFI_LOADER_CODE 1 // Usable after ExitBootServices
#define EFI_LOADER_DATA 2 // Usable after ExitBootServices
#define EFI_BOOT_SERVICES_CODE 3 // Usable after ExitBootServices
#define EFI_BOOT_SERVICES_DATA 4 // Usable after ExitBootServices
#define EFI_RUNTIME_SERVICES_CODE 5 // RESERVED - runtime firmware code
#define EFI_RUNTIME_SERVICES_DATA 6 // RESERVED - runtime firmware data
#define EFI_CONVENTIONAL_MEMORY 7 // Free usable memory
#define EFI_UNUSABLE_MEMORY 8 // Memory with errors, don't use
#define EFI_ACPI_RECLAIM_MEMORY 9 // ACPI tables, can reclaim after parsing
#define EFI_ACPI_MEMORY_NVS 10 // RESERVED - ACPI firmware needs this
#define EFI_MEMORY_MAPPED_IO 11 // RESERVED - MMIO regions
#define EFI_MEMORY_MAPPED_IO_PORT_SPACE 12 // RESERVED - MMIO port space
#define EFI_PAL_CODE 13 // RESERVED - processor specific
#define EFI_PERSISTENT_MEMORY 14 // Persistent memory (NVDIMM)
#define EFI_MAX_MEMORY_TYPE 15

// UEFI memory attribute bits (EFI_MEMORY_DESCRIPTOR.Attribute)
#define EFI_MEMORY_UC 0x0000000000000001ULL // uncacheable
#define EFI_MEMORY_WC 0x0000000000000002ULL // write-combining
#define EFI_MEMORY_WT 0x0000000000000004ULL // write-through
#define EFI_MEMORY_WB 0x0000000000000008ULL // write-back
#define EFI_MEMORY_WP 0x0000000000001000ULL // write-protected (cacheability)
#define EFI_MEMORY_RP 0x0000000000002000ULL // read-protected
#define EFI_MEMORY_XP 0x0000000000004000ULL // execute-protected
#define EFI_MEMORY_RO 0x0000000000020000ULL // read-only
#define EFI_MEMORY_RUNTIME 0x8000000000000000ULL // needed by runtime services

// Helper to check if memory type is usable (safe to allocate from)
static inline int mm_is_usable_memory_type(uint32_t type)
{
	switch (type) {
	case EFI_LOADER_CODE:
	case EFI_LOADER_DATA:
	case EFI_BOOT_SERVICES_CODE:
	case EFI_BOOT_SERVICES_DATA:
	case EFI_CONVENTIONAL_MEMORY:
		return 1; // These are safe to use after ExitBootServices
	default:
		return 0; // Everything else is reserved
	}
}

// Memory map information passed from bootloader
#define MAX_MEMORY_MAP_ENTRIES 256
typedef struct {
	uint32_t entry_count;
	uint32_t descriptor_size;
	uint64_t total_memory;
	memory_map_entry_t entries[MAX_MEMORY_MAP_ENTRIES];
} memory_map_info_t;

// Framebuffer information (matching bootloader)
typedef struct {
	void *framebuffer_base;
	uint32_t framebuffer_size;
	uint32_t horizontal_resolution;
	uint32_t vertical_resolution;
	uint32_t pixels_per_scanline;
	uint32_t bytes_per_pixel;
} boot_framebuffer_info_t;

// The firmware's display modes the bootloader passes on (distinct sizes)
#define BOOT_GOP_MODES_MAX 64

// The firmware's EFI_MEMORY_RUNTIME regions the bootloader passes on
#define BOOT_EFI_RT_MAX 128

// Boot information passed from bootloader
typedef struct {
	boot_framebuffer_info_t fb_info;
	memory_map_info_t mem_info;
	uint64_t rsdp_address; // ACPI RSDP physical address from UEFI
	uint64_t
		smp_trampoline_addr; // Reserved SMP AP trampoline address (4KB aligned, < 1MB)
	uint64_t
		boot_epoch; // Unix epoch seconds at boot (from UEFI GetTime before ExitBootServices)
	uint64_t
		direct_map_bytes; // Bytes of physical RAM covered by the direct map (0 = legacy bootloader, assume 16 GB)
	uint64_t smbios_magic; // BOOT_SMBIOS_MAGIC when the two fields below are valid
	uint64_t smbios_address; // SMBIOS 2.x entry point ("_SM_") from UEFI, 0 = none
	uint64_t smbios3_address; // SMBIOS 3.x entry point ("_SM3_") from UEFI, 0 = none
	uint64_t display_magic; // BOOT_DISPLAY_MAGIC when the fields below are valid
	uint32_t display_saved_width; // the saved display setting, 0 = none
	uint32_t display_saved_height;
	uint32_t hypervisor; // 1 when CPUID reports a hypervisor
	uint32_t gop_mode_count; // entries used in gop_modes[]
	struct {
		uint32_t width;
		uint32_t height;
	} gop_modes[BOOT_GOP_MODES_MAX]; // the firmware's 32 bpp sizes

	/* ---- Root identity (valid when rootid_magic == BOOT_ROOTID_MAGIC) ----
	 * Which partition the firmware started the bootloader from, and the
	 * boot command line.  The kernel finds its root filesystem by these
	 * (kernel/ke/storage.c): an explicit root= from the command line
	 * first, otherwise the partition of the standard x86-64 root type on
	 * the disk that holds the loader partition.  An older bootloader does
	 * not write these fields (the magic is then whatever followed its
	 * smaller structure, never this value) and the kernel falls back to
	 * its legacy root search.  The bootloader carries an identical copy
	 * of this structure (boot/bootloader.c); keep both the same. */
	uint64_t rootid_magic; // BOOT_ROOTID_MAGIC when the fields below are valid
	uint32_t loader_part_sig_type; // BOOT_PART_SIG_*: how the loader partition is identified
	uint32_t loader_part_number; // its number in the partition table (1-based), 0 unknown
	uint64_t loader_part_start; // its first LBA (the firmware's block size)
	uint64_t loader_part_size; // its length in blocks
	uint8_t loader_part_sig[16]; // GPT: unique partition GUID in on-disk byte order;
		// MBR: bytes 0-3 the disk signature (little-endian), rest 0
	char loader_partuuid[40]; // the same as text: GPT "xxxxxxxx-xxxx-...", MBR "xxxxxxxx-nn"
	uint32_t loader_disk_bus; // BOOT_DISK_BUS_*: the bus the firmware reached the disk by
	uint32_t loader_disk_port; // SATA HBA port, USB parent port, NVMe namespace; ~0u unknown
	char loader_device_path[256]; // the loader partition's device path as text (diagnostics)
	char kernel_partuuid[40]; // PARTUUID of the partition kernel.elf was read from, "" unknown
	char root_spec[128]; // root= value of the command line, "" none
	char cmdline[512]; // the whole boot command line (ASCII, one line), "" none
	uint32_t cmdline_source; // BOOT_CMDLINE_*: where the command line came from
	uint32_t rootid_reserved;

	/* ---- UEFI runtime services (valid when efi_magic == BOOT_EFI_MAGIC) ----
	 * What the kernel needs to call the firmware's runtime services after
	 * ExitBootServices (kernel/hal/efi.c): the system table and its
	 * runtime services table (physical addresses; SetVirtualAddressMap is
	 * never called, so the firmware stays in physical mode), and every
	 * memory region the firmware marked EFI_MEMORY_RUNTIME, collected here
	 * on their own so they survive the cap on mem_info.entries.  Appended
	 * after the root identity; an older bootloader leaves the magic as
	 * whatever followed its structure, never this value. */
	uint64_t efi_magic; // BOOT_EFI_MAGIC when the fields below are valid
	uint64_t efi_system_table; // physical address of EFI_SYSTEM_TABLE
	uint64_t efi_runtime_services; // physical address of EFI_RUNTIME_SERVICES
	uint32_t efi_memdesc_version; // the firmware's memory descriptor version
	uint32_t efi_memdesc_size; // the firmware's memory descriptor size (bytes)
	uint32_t efi_fw_revision; // EFI_SYSTEM_TABLE.FirmwareRevision
	uint32_t efi_spec_revision; // EFI_SYSTEM_TABLE.Hdr.Revision (major << 16 | minor)
	char efi_fw_vendor[64]; // EFI_SYSTEM_TABLE.FirmwareVendor, folded to ASCII
	uint32_t efi_rt_count; // entries used in efi_rt_regions[]
	uint32_t efi_rt_dropped; // runtime regions that did not fit (0 normally)
	struct {
		uint32_t type; // EFI memory type (EFI_RUNTIME_SERVICES_CODE, ...)
		uint32_t pad;
		uint64_t phys; // first byte (4 KiB aligned)
		uint64_t pages; // length in 4 KiB pages
		uint64_t attribute; // EFI_MEMORY_* bits, EFI_MEMORY_RUNTIME included
	} efi_rt_regions[BOOT_EFI_RT_MAX];
	uint32_t bootmenu_entry; // boot menu entry started (0-based), BOOT_MENU_NONE
	uint32_t efi_reserved;

	/* ---- Address randomisation (valid when kaslr_magic == BOOT_KASLR_MAGIC) ----
	 * Where the boot loader put the image and the regions of the kernel's
	 * address space, moved or not, and what it prepared for them. */
	uint64_t kaslr_magic; // BOOT_KASLR_MAGIC when the fields below are valid
	uint32_t kaslr_size; // bytes from kaslr_magic to the end of the block
	uint32_t kaslr_flags; // BOOT_KASLR_*: what was done
	uint64_t image_virt;
	uint64_t image_phys;
	uint64_t image_bytes; // the window mapped at image_virt
	uint64_t physmap_base;
	uint64_t vmalloc_base;
	uint64_t vmalloc_bytes;
	uint64_t pageref_base;
	uint64_t pageref_bytes;
	uint64_t pt_pool_phys; // page-table pool (not cleared), 0 = none
	uint64_t pt_pool_bytes;
	uint8_t seed[64]; // random bytes; wiped after use
	uint8_t kernel_build_id[20];
	uint8_t kaslr_pad[4];
} boot_info_t;

/* The bootloader's copy of boot_info_t (boot/bootloader.c) is laid out to
 * these offsets as well; a field added on one side only moves them. */
_Static_assert(__builtin_offsetof(boot_info_t, cmdline) == 11400,
	       "boot_info_t.cmdline moved");
_Static_assert(__builtin_offsetof(boot_info_t, efi_magic) == 11920,
	       "boot_info_t.efi_magic moved");
_Static_assert(__builtin_offsetof(boot_info_t, efi_fw_vendor) == 11960,
	       "boot_info_t.efi_fw_vendor moved");
_Static_assert(__builtin_offsetof(boot_info_t, efi_rt_count) == 12024,
	       "boot_info_t.efi_rt_count moved");
_Static_assert(__builtin_offsetof(boot_info_t, efi_rt_regions) == 12032,
	       "boot_info_t.efi_rt_regions moved");
_Static_assert(__builtin_offsetof(boot_info_t, bootmenu_entry) == 16128,
	       "boot_info_t.bootmenu_entry moved");
_Static_assert(__builtin_offsetof(boot_info_t, kaslr_magic) == 16136,
	       "boot_info_t.kaslr_magic moved");
_Static_assert(__builtin_offsetof(boot_info_t, image_virt) == 16152,
	       "boot_info_t.image_virt moved");
_Static_assert(__builtin_offsetof(boot_info_t, pt_pool_phys) == 16216,
	       "boot_info_t.pt_pool_phys moved");
_Static_assert(__builtin_offsetof(boot_info_t, seed) == 16232,
	       "boot_info_t.seed moved");
_Static_assert(__builtin_offsetof(boot_info_t, kernel_build_id) == 16296,
	       "boot_info_t.kernel_build_id moved");
_Static_assert(sizeof(boot_info_t) == 16320, "boot_info_t size changed");

#define BOOT_EFI_MAGIC 0x56524553544e5552ULL /* "RUNTSERV" */
#define BOOT_MENU_NONE 0xffffffffu // no boot menu was shown

#define BOOT_SMBIOS_MAGIC 0x534d42494f53424cULL
#define BOOT_DISPLAY_MAGIC 0x5953494459414c50ULL
#define BOOT_ROOTID_MAGIC 0x44494f544f4f524cULL /* "LROOTOID" */
#define BOOT_KASLR_MAGIC 0x52534C414B534F4CULL /* "LOSKALSR" */

/* boot_info_t.kaslr_flags; each can be missing on its own. */
#define BOOT_KASLR_IMAGE_VIRT 1u /* the image has another virtual address */
#define BOOT_KASLR_IMAGE_PHYS 2u /* ... and another physical one */
#define BOOT_KASLR_PHYSMAP 4u /* the direct map was moved */
#define BOOT_KASLR_VMALLOC 8u /* the vmalloc area was moved */
#define BOOT_KASLR_PAGEREF 16u /* the page array was moved */
#define BOOT_KASLR_IMAGE_2M 32u /* the image is mapped in 2 MB pages */
#define BOOT_KASLR_PT_POOL 64u /* pt_pool_phys is there */
#define BOOT_KASLR_PHYSMAP_NX 128u /* the direct map is no-execute */
#define BOOT_KASLR_ENTROPY (1u << 30) /* seed has a hardware source */
#define BOOT_KASLR_OFF (1u << 31) /* switched off with "nokaslr" */

// boot_info_t.loader_part_sig_type (the UEFI HD() device path SignatureType)
#define BOOT_PART_SIG_NONE 0 // no partition identity (loader not on a partition)
#define BOOT_PART_SIG_MBR 1 // MBR disk signature + partition number
#define BOOT_PART_SIG_GPT 2 // GPT unique partition GUID

// boot_info_t.loader_disk_bus
#define BOOT_DISK_BUS_UNKNOWN 0
#define BOOT_DISK_BUS_USB 1
#define BOOT_DISK_BUS_SATA 2
#define BOOT_DISK_BUS_NVME 3
#define BOOT_DISK_BUS_SCSI 4
#define BOOT_DISK_BUS_ATAPI 5 // parallel ATA / ATAPI device path node
#define BOOT_DISK_BUS_SD 6 // SD / eMMC
#define BOOT_DISK_BUS_VIRTUAL 7 // RAM disk, vendor-defined or other virtual media

// boot_info_t.cmdline_source
#define BOOT_CMDLINE_NONE 0 // no command line
#define BOOT_CMDLINE_LOAD_OPTIONS 1 // the boot entry's load options
#define BOOT_CMDLINE_ESP_FILE 2 // \EFI\LIKEOS\cmdline.txt on the ESP

// The SMBIOS entry points the bootloader found (0 = none or an older
// bootloader); saved by kernel_main before the identity map goes away.
extern uint64_t g_boot_smbios_entry;
extern uint64_t g_boot_smbios3_entry;

// Memory regions
typedef struct {
	uint64_t start;
	uint64_t end;
	uint32_t type;
} memory_region_t;

// Memory statistics
typedef struct {
	uint64_t total_memory;
	uint64_t free_memory;
	uint64_t used_memory;
	uint64_t total_pages;
	uint64_t free_pages;
	uint64_t used_pages;
	uint64_t heap_allocated;
	uint64_t heap_free;
	uint32_t allocations;
	uint32_t deallocations;
	/* Ownership breakdown of used pages — lets memstat attribute growth
	 * to a subsystem instead of showing one opaque "used" number. */
	uint64_t slab_pages; // pages held by the slab allocator (incl. large)
	uint64_t slab_large_active; // outstanding large allocations (count)
	uint64_t pagecache_pages; // file/page cache pages
} memory_stats_t;

// Heap block header
typedef struct heap_block {
	uint32_t magic;
	uint32_t size;
	uint8_t is_free;
	uint8_t padding[3];
	struct heap_block *next;
	struct heap_block *prev;
} heap_block_t;

// Physical Memory Manager
void mm_initialize_physical_memory(uint64_t memory_size);
void mm_initialize_from_boot_info(boot_info_t *boot_info);
/* The direct map's extent (g_direct_map_bytes) from boot_info: the first
 * thing the kernel does, before the console maps the framebuffer. */
void mm_init_direct_map_limit(const boot_info_t *boot_info);
/* Does [phys, phys + size) overlap memory the firmware's memory map
 * describes as RAM (any type backed by memory, not MMIO or reserved)? */
bool mm_phys_range_is_ram(uint64_t phys, uint64_t size);
uint64_t mm_allocate_physical_page(void);
void mm_free_physical_page(uint64_t physical_address);
uint64_t mm_allocate_contiguous_pages(size_t page_count);
/* The same for a big table no device looks at: from the memory above 4 GB
 * where there is any.  Searches from the start, so for initialization only. */
uint64_t mm_allocate_contiguous_pages_high(size_t page_count);
void mm_free_contiguous_pages(uint64_t physical_address, size_t page_count);
/* The allocator's slow path, for process context with no filesystem lock
 * held: when the free list has run dry, drop clean page-cache pages and try
 * again.  What a page fault uses; what anything else that needs frames in
 * bulk -- a GPU object's backing store -- must use too, or it fails while
 * the page cache holds most of RAM and every figure says memory is plentiful.
 * Never from an interrupt or under a spinlock: reclaim takes the cache's own
 * locks. */
uint64_t mm_allocate_physical_page_reclaim(void);
uint64_t mm_reclaim_for_pages(uint64_t pages);

// Virtual Memory Manager
void mm_initialize_virtual_memory(void);
void mm_remap_kernel_with_nx(void);
bool mm_map_page(uint64_t virtual_addr, uint64_t physical_addr, uint64_t flags);
bool mm_map_page_no_shootdown(uint64_t virtual_addr, uint64_t physical_addr,
			      uint64_t flags);
bool mm_map_page_in_address_space(uint64_t *pml4, uint64_t virtual_addr,
				  uint64_t physical_addr, uint64_t flags);
bool mm_set_page_in_address_space(uint64_t *pml4, uint64_t virtual_addr,
				  uint64_t physical_addr, uint64_t flags);
void mm_unmap_page(uint64_t virtual_addr);
void mm_unmap_page_no_shootdown(uint64_t virtual_addr);
void mm_unmap_page_in_address_space(uint64_t *pml4, uint64_t virtual_addr);
uint64_t mm_get_physical_address(uint64_t virtual_addr);
uint64_t mm_get_physical_address_from_pml4(uint64_t *pml4,
					   uint64_t virtual_addr);
bool mm_is_page_mapped(uint64_t virtual_addr);
uint64_t mm_get_page_flags(uint64_t virtual_addr);

// User Address Space Management
uint64_t *mm_create_user_address_space(void);
void mm_destroy_address_space(uint64_t *pml4);
void mm_switch_address_space(uint64_t *pml4);
uint64_t *mm_get_current_address_space(void);
bool mm_user_addr_mapped(uint64_t vaddr, size_t len);
/* Translate a user address in a GIVEN address space; 0 if unmapped.  For the
 * exit path, which may run on a CPU whose CR3 is somebody else's. */
uint64_t mm_virt_to_phys_in(uint64_t *pml4, uint64_t vaddr);
bool mm_map_user_stack(uint64_t *pml4, uint64_t stack_top, size_t stack_size);
bool mm_map_user_page(uint64_t *pml4, uint64_t virtual_addr,
		      uint64_t physical_addr, uint64_t flags);

// Copy-on-Write support
bool mm_mark_page_cow(uint64_t virtual_addr);
bool mm_handle_cow_fault(uint64_t fault_addr);

/* Declared here as well as further down: without it this prototype's
 * `struct task' would be a fresh incomplete type scoped to the prototype
 * itself, which then conflicts with the definition.  Repeating a forward
 * declaration is harmless. */
struct task;

/* Materialise one lazily-mapped page of ANOTHER address space, if it is not
 * resident already.
 *
 * A lazily-mapped range has a region record but no page until something
 * touches it, and a process that has been stopped since before it ran has
 * touched almost nothing.  Its own faults cannot help here -- it is not
 * running -- so a debugger reading its code, or planting a breakpoint in it,
 * would be refused for the whole of the program it most wants to look at.
 * gdb sets breakpoints at exactly that moment, before the first instruction.
 *
 * Returns true when the page is resident afterwards (including when it already
 * was), false when there is nothing mapped at that address to materialise.
 *
 * The caller holds `mm''s address-space semaphore; sleeps, because the page may
 * have to be read from the backing file. */
bool mm_populate_in(struct task *mm, uint64_t vaddr);


/* Make one page of ANOTHER address space privately writable.
 *
 * mm_handle_cow_fault() resolves a page of the address space this CPU is
 * running on, reached through CR3, and only one that is marked copy-on-write.
 * This does the broader job for a page belonging to some other process, which
 * is what writing into a stopped tracee needs.
 *
 * Two cases arrive here and are handled alike: a page still shared
 * copy-on-write after a fork, and a read-only mapping such as program text.
 * The second is the one a debugger depends on -- planting a breakpoint means
 * writing into code -- and it carries no copy-on-write marker at all.  What
 * decides between them is the reference count, not the marker: one holder
 * means the page is already private and only its permission is in the way,
 * more than one means it must be copied so the write cannot be seen by
 * anybody else.
 *
 * Returns true when the page is private and writable afterwards -- including
 * when it already was -- and false when it cannot be made so.
 *
 * The caller must hold the target's mmap_lock for writing, and must be in a
 * context that can sleep. */
bool mm_make_writable_in(uint64_t *pml4, uint64_t vaddr);
uint64_t *mm_clone_address_space(uint64_t *src_pml4);

// Clone with shared memory support (for MAP_SHARED regions)
// Shares (rather than COWs) every MAP_SHARED range in the region table of
// `mm', the address space's owner.  The table is read, never modified.
struct mmap_region;
struct task;
uint64_t *mm_clone_address_space_with_shared(uint64_t *src_pml4,
					     struct task *mm);

/* ---- batched unmap: flush first, free second ---------------------------
 *
 * Clearing a page-table entry ends no translation that a CPU has cached.
 * Releasing the page before every CPU has been told to forget it hands
 * a still-reachable page back to the allocator -- and freed pages are
 * poisoned, so the old owner starts reading 0xFEEDFACE out of its own memory.
 *
 * Collect the pages of a range here, invalidate once, then release the batch.
 * See the comment on the definitions in kernel/mm/memory.c for which paths
 * need this and which are already covered.
 */
#define MM_TLB_GATHER_BATCH 64
#define MM_TLB_GATHER_DEVICE 32
struct mm_tlb_gather {
	uint64_t pages[MM_TLB_GATHER_BATCH];
	/* The virtual page each entry was mapped at, so a small batch can be
	 * invalidated singly on the CPUs that hold the address space instead
	 * of costing every CPU its whole TLB. */
	uint64_t vaddrs[MM_TLB_GATHER_BATCH];
	unsigned n;
	/* Device-mapped entries cleared since the last flush.  They own no
	 * page to release, so they are not in the arrays above -- but their
	 * translations are cached on other processors all the same, and a
	 * flush with nothing to release must still invalidate them there. */
	unsigned device_cleared;
	uint64_t device_vaddrs[MM_TLB_GATHER_DEVICE]; /* the first ones */
	/* Physical root of the address space being unmapped, so the flush can
	 * ask which CPUs actually have it loaded instead of interrupting all
	 * of them.  Zero means "unknown" and falls back to a broadcast. */
	uint64_t pml4_phys;
};

/* ---- batched release ----------------------------------------------------
 *
 * Releasing pages one at a time costs an acquire/release of a global lock and
 * an interrupt-off window each, which is the dominant cost of tearing down a
 * large address space -- and, because a CPU queued behind that lock waits with
 * interrupts disabled, it stalls the TLB shootdown acknowledgements other CPUs
 * are blocked on.  These take the lock once for the whole batch.
 *
 * Both are callable only from a preemptible context.
 */
#define MM_FREE_BATCH_MAX 64
/* Release pages outright: the caller holds the only reference to each. */
void mm_free_physical_pages_batch(const uint64_t *phys, unsigned n);
/* Drop one reference on each, releasing those that reach zero. */
void mm_put_pages_batch(const uint64_t *phys, unsigned n);

/* `pml4` is the address space the pages are being unmapped from; pass NULL
 * only if it is genuinely not known, which costs a broadcast per flush. */
void mm_tlb_gather_init(struct mm_tlb_gather *g, uint64_t *pml4);
/* Queue a page whose entry is already cleared; its reference is held until the
 * flush, which is what stops the page being reused too early.  `vaddr` is
 * where it was mapped, for the targeted invalidation. */
void mm_tlb_gather_page(struct mm_tlb_gather *g, uint64_t phys, uint64_t vaddr);
/* Invalidate on every CPU, then drop the batch's references. */
void mm_tlb_gather_flush(struct mm_tlb_gather *g);
void mm_tlb_deferred_drain(void);

/* ---- the task's mmap region table --------------------------------------
 *
 * The records describing a process's mappings, and the teardown that keeps
 * them in step with the page tables.  These live here rather than in the
 * syscall layer because they ARE address-space management: the demand-fault
 * handler above is their other main consumer, and mm_unmap_range_and_regions()
 * is the only correct way to remove a mapping -- pages and record together.
 */
struct task;
/* Find the in-use region covering `addr`, or NULL. */
struct mmap_region *mm_find_mmap_region(struct task *task, uint64_t addr);
/* Claim a free, zeroed region slot (not in use: the caller fills it in and
 * calls mm_region_insert() once the mapping is fully built), or NULL when the
 * table is full. */
struct mmap_region *mm_alloc_mmap_region(struct task *task);
/* Where a mapping with no address of its own goes: the highest gap under the
 * ceiling that holds `length' bytes and overlaps no record, or 0 when there
 * is none.  Defined in kernel/mm/mmap.c; mremap's move uses the same choice.
 * Caller holds the address space's write lock. */
uint64_t mmap_find_gap(struct task *cur, uint64_t length);
bool meets_stack_guard(const struct task *cur, uint64_t start, uint64_t end);
/* Tear down every mapping in [addr, addr+length): free the pages AND release
 * or trim the records covering them.  Returns 1 if anything was found, and
 * -ENOMEM, having changed nothing, when a record had to be cut in two and there
 * was no memory for the second.  Both munmap and MAP_FIXED must use this -- freeing pages without releasing the
 * records leaks slots until every later mmap() fails with -ENOMEM. */
int mm_unmap_range_and_regions(struct task *task, uint64_t addr,
			       uint64_t length);
/* Release the physical pages backing [addr, addr+length) but KEEP the mapping
 * and its record.  The next access faults a fresh zero page.  This is what an
 * allocator wants when it returns memory it may need again shortly -- unmapping
 * would punch a hole in the mapping and cost a region record each time. */
void mm_dontneed_range(struct task *task, uint64_t addr, uint64_t length);
/* Region-table lifecycle.  The table is grown on demand rather than reserved,
 * so every task owns an allocation that has to be created, copied on fork and
 * released at teardown. */
bool mm_regions_init(struct task *task);
void mm_regions_free(struct task *task);
bool mm_regions_clone(struct task *dst, const struct task *src);
/* Clone a region table AND take its file references as one locked step.  Use
 * this from fork: see the definition for why the two cannot be separated. */
bool mm_regions_clone_ref(struct task *dst, struct task *src);
bool mm_regions_clone_ref_of(struct task *dst, struct task *t);
/* Coalesce one freshly installed region with the neighbours it abuts.  Call
 * after every successful mmap: without it the region table only ever grows,
 * because merging used to happen on munmap alone. */
void mm_merge_region_neighbours(struct task *task, struct mmap_region *region);
void mm_merge_regions_in(struct task *task, uint64_t start, uint64_t end);
/* Make two records of the one that `addr' lies inside, the second starting
 * there.  True as well when there is nothing to cut; false: no memory, and
 * nothing has changed. */
bool mm_region_split(struct task *task, uint64_t addr);
/* Take / drop the references a region record holds (its file and, for a
 * mapping of a driver object, the object).  A new record copied from an
 * existing one must hold before it is published. */
/* One record that can write a driver object came (add = 1) or went (add = 0).
 * Called by the record's lifetime hooks and by mprotect; a no-op for records
 * that are read-only or that watch nothing.  See mm_dirty_ops.map_census. */
void mm_region_census(const struct mmap_region *r, int add);


/* Hand a driver's dirty tracker every page whose entry says it was written,
 * before those entries are discarded.  A swept mapping keeps that fact
 * nowhere else, so a discard without this loses the write and leaves the
 * device showing what it had.  Called by munmap for the range it retires; the
 * exit path harvests through mm_region_retire() instead. */
void mm_region_harvest_dirty(uint64_t *pml4, const struct mmap_region *r,
			     uint64_t from, uint64_t to);
void mm_region_ref_hold(struct mmap_region *r);
void mm_region_ref_drop(struct mmap_region *r);
/* ref_drop, plus the harvest above over the record's whole range when `pml4'
 * is given: for the exit walk, where the entries are still in place and are
 * about to go with the page tables rather than through munmap. */
void mm_region_retire(struct mmap_region *r, uint64_t *pml4);
/* Close the files mm_region_retire() set aside for `t' while it held its
 * mmap_lock for writing.  Called by mm_write_unlock() once it is released. */
void mm_close_deferred(struct task *t);
/* Shared mappings of files on a disk filesystem (mmap_region.wb_file): what
 * is stored into their pages is written to the file by msync, munmap, exec
 * and exit.  mm_region_writes_back() says whether a record is one;
 * mm_region_writeback_queue() queues the written pages of [from, to), read
 * from `pml4', to be written once the caller's address-space write lock is
 * released; mm_writeback_page() writes one page at its file offset (never
 * past the end of the file), 0 or a negative errno. */
struct vfs_file;
bool mm_region_writes_back(const struct mmap_region *r);
void mm_region_writeback_queue(uint64_t *pml4, const struct mmap_region *r,
			       uint64_t from, uint64_t to);
int mm_writeback_page(struct vfs_file *f, uint64_t phys, uint64_t off);
/* The exit walk's form: the written pages of the whole record, read from
 * `pml4', written now through `f' -- the file the walk took out of the
 * record, with its hold.  Nothing may hold the address-space lock. */
void mm_region_writeback_exit(uint64_t *pml4, const struct mmap_region *r,
			      struct vfs_file *f);
/* msync(2) over [start, end), both page aligned, start < end, `flags'
 * already checked (MS_ASYNC / MS_SYNC / MS_INVALIDATE).  0 or a negative
 * errno; -ENOMEM when part of the range is not mapped. */
int64_t mm_msync(uint64_t start, uint64_t end, int flags);
/* Pages this address space actually has resident -- the real resident set,
 * as opposed to how much address space has been reserved. */
uint64_t mm_count_resident_pages(uint64_t *pml4);
/* /proc/<pid>/smaps_rollup's figures for the address space of mm owner
 * `mm' (struct mm_rollup, kernel/mm/reserve.h).  Under its mmap_lock
 * (read). */
struct mm_rollup;
void mm_rollup_count(struct task *mm, struct mm_rollup *ro);

/* Physical page reference counting.
 *
 * mm_allocate_physical_page() returns a page whose count is ONE -- the
 * reference the caller now holds.  Zero means the page is free and nothing
 * else; there is no "allocated but untracked" state, which is what the old
 * seed-on-first-share counter had and what made a page mapped twice but
 * counted once releasable by whichever mapping went away first.
 *
 * Take a reference for every new mapping of a page, drop one for every mapping
 * removed.  mm_put_page() releases the page itself when the last reference
 * goes, so no caller has to decide whether a free is due. */
void mm_get_page(uint64_t physical_addr);
void mm_put_page(uint64_t physical_addr);


uint16_t mm_get_page_refcount(uint64_t physical_addr);

// Kernel Heap Allocator
void mm_initialize_heap(void);
void mm_init_pt_pool(void); // Initialize page table page pool
void mm_pt_pool_range(uint64_t *start, uint64_t *end); // its physical extent
void *kalloc(size_t size);
void kfree(void *ptr);
void *krealloc(void *ptr, size_t new_size);
void *kcalloc(size_t count, size_t size);
int heap_validate(const char *caller);

// DMA-safe allocation (uses legacy heap which is in low physical memory)
// Use these for device DMA buffers that need physical addresses < 4GB
void *kalloc_dma(size_t size);
void *kcalloc_dma(size_t count, size_t size);
void kfree_dma(void *ptr);

// Memory utilities
void mm_get_memory_stats(memory_stats_t *stats);

/* Block/metadata buffer-cache accounting.  Filesystem drivers report the
 * bytes they hold in reclaimable block buffers (e.g. metadata block caches)
 * so sysinfo can surface them as "buffers" without mm or the syscall layer
 * knowing any filesystem specifics. */
void mm_buffercache_account(long delta);
uint64_t mm_buffercache_bytes(void);
/* In-memory file data (tmpfs, shared memory, memfd), in pages: added when
 * such a page is allocated, taken off when it is freed. */
void mm_shmem_account(long pages);
uint64_t mm_shmem_pages(void);
void mm_print_memory_stats(void);
void mm_print_heap_stats(void);
bool mm_validate_heap(void);
uint64_t mm_get_free_pages(void);
/* Free pages an ordinary allocation can use: without what is kept of the
 * memory below 4 GB for devices and contiguous runs. */
uint64_t mm_get_avail_pages(void);
uint64_t mm_get_usable_pages(void);
/* Print which call sites hold the allocated pages (diagnostics). */
/* Leak-hunt instrumentation, DEBUG builds only -- see the block comment in
 * kernel/mm/memory.c.  When it is off the counters do not exist and every use
 * below compiles to nothing, so no call site needs its own #ifdef. */
#ifndef MM_LEAK_INSTRUMENTATION
#define MM_LEAK_INSTRUMENTATION DEBUG
#endif

#if MM_LEAK_INSTRUMENTATION
void mm_dump_page_owners(void);
extern volatile unsigned long g_as_destroy_exit_self;
extern volatile unsigned long g_as_exit_self_own;
extern volatile unsigned long g_as_exit_self_mm;
extern volatile unsigned long g_mm_created;
extern volatile unsigned long g_mm_freed;
extern volatile unsigned long g_as_destroy_remove_task;
extern volatile unsigned long g_as_destroy_exec;
#define MM_LEAK_INC(v) __sync_fetch_and_add(&(v), 1)
#else
static inline void mm_dump_page_owners(void)
{
}
#define MM_LEAK_INC(v) do { } while (0)
#endif

// Page table management
uint64_t *mm_get_page_table(uint64_t virtual_addr, bool create);
uint64_t *mm_get_page_table_from_pml4(uint64_t *pml4, uint64_t virtual_addr,
				      bool create);
void mm_flush_tlb(uint64_t virtual_addr);
/* All of this CPU's, the global ones too. */
void mm_flush_all_tlb(void);
/* This CPU's translations of the running program. */
void mm_flush_user_tlb(void);
/* The kernel's own topmost table (physical address): what it is, and another
 * one with the same content. */
uint64_t mm_kernel_pml4(void);
void mm_set_kernel_pml4(uint64_t phys);

/* The entry that maps `va' in the kernel's page tables, whatever its size, and
 * in *size how much it maps.  NULL: nothing is mapped at `va', nor in the
 * *size bytes around it. */
uint64_t *mm_leaf_entry(uint64_t va, uint64_t *size);
/* The place for an entry in the kernel's half (see there): kernel/mm/vmalloc.c
 * and nobody else. */
uint64_t *mm_kernel_entry(uint64_t va, bool large);

// MMIO mapping for device BARs above the direct map
// Maps 'num_pages' of device MMIO starting at 'phys_addr' into kernel virtual
// address space with uncacheable (write-through + cache-disable) flags.
// Returns the virtual address, or 0 on failure.
uint64_t mm_map_mmio(uint64_t phys_addr, size_t num_pages);

/* The same with the cache attribute chosen by the caller.
 *
 * Device memory is not all the same kind: a register window must be
 * uncached (every access has a side effect), a framebuffer or a graphics
 * aperture wants write-combining (stores are buffered and burst out, which
 * is the difference between a screen that updates and one that crawls).
 * MM_MMIO_UC selects the uncached type; MM_MMIO_WC selects PAT entry 1,
 * which fb_pat_program_wc_this_cpu() has made write-combining on every
 * CPU.  The range is mapped where mm_map_device_mmio() would map it (in
 * the direct map when it lies inside it, else in a fresh range). */
#define MM_MMIO_UC 0
#define MM_MMIO_WC 1
uint64_t mm_map_mmio_flags(uint64_t phys_addr, size_t num_pages, int attr);
/* Undo a mapping made by mm_map_mmio_flags() or mm_map_device_mmio(), all of
 * it at once.  A direct-map range is returned to its write-back mapping. */
void mm_unmap_mmio(uint64_t virt_addr, size_t num_pages);
/* Physically contiguous pages whose base is a multiple of
 * `align_pages' * PAGE_SIZE (a power of two).  Same ownership rules as
 * mm_allocate_contiguous_pages(). */
uint64_t mm_allocate_contiguous_pages_aligned(size_t page_count,
					      size_t align_pages);
/* The same, but the whole run lies at or below the physical address
 * `max_phys' (a device whose DMA mask is narrower than the 4 GB the
 * ordinary allocation prefers, e.g. 30-bit DMA engines).  First fit from
 * the bottom of memory; 0 when no such run is free (never served from
 * above the limit). */
uint64_t mm_allocate_contiguous_pages_below(size_t page_count,
					    size_t align_pages,
					    uint64_t max_phys);

// Device MMIO mapping for PCI/SoC BARs.
// If the physical range is already covered by the kernel direct map, this
// rewrites the direct-map PTEs in place to use uncacheable attributes so we
// do not create a conflicting WB+UC alias for the same registers.
// If the range is outside the direct map, it falls back to mm_map_mmio().
uint64_t mm_map_device_mmio(uint64_t phys_addr, size_t num_pages);

// SYSCALL/SYSRET configuration
void mm_initialize_syscall(void);

// Memory utility functions
void mm_memset(void *dest, int val, size_t len);
void mm_memcpy(void *dest, const void *src, size_t len);

// External linker symbols
extern char kernel_text_start[];
extern char kernel_text_end[];
extern char kernel_rodata_start[];
extern char kernel_rodata_end[];
extern char kernel_data_start[];
extern char kernel_data_end[];
extern char kernel_bss_start[];
extern char kernel_bss_end[];
extern char kernel_end[];

// Enable NX bit support
void mm_enable_nx(void);

// Enable SMEP/SMAP if CPU supports them
void mm_enable_smep_smap(void);

// Switch to a kernel stack in higher-half space
// Must be called before mm_remove_identity_mapping()
void mm_switch_to_kernel_stack(void);

// Remove identity mapping from kernel PML4
// Call this after all boot-time initialization is complete
void mm_remove_identity_mapping(void);

// Temporarily restore identity mapping for SMP AP trampoline
// Maps physical address range to same virtual address
bool mm_identity_map_for_smp(uint64_t physical_addr, size_t size);
void mm_remove_smp_identity_map(uint64_t physical_addr, size_t size);

// Global flag indicating SMAP is active (use stac/clac only when true)
extern bool g_smap_enabled;

// SMAP control functions for user memory access
// Call smap_disable() before accessing user memory, smap_enable() after
void smap_disable(void); // Execute STAC if SMAP is enabled
void smap_enable(void); // Execute CLAC if SMAP is enabled

// ============================================================================
// KERNEL STACK GUARD PAGE ALLOCATOR
// ============================================================================
// Each guarded stack slot layout (x86-64 stacks grow downward):
//   [ slot_base + 0           .. slot_base + PAGE_SIZE - 1 ]  NOT PRESENT (guard)
//   [ slot_base + PAGE_SIZE   .. slot_base + PAGE_SIZE + usable_size - 1 ]  usable
// They lie in the vmalloc area: kernel/mm/vmalloc.c.

// Allocate a kernel stack with a guard page below the usable area.
// Returns a pointer to the first byte of the USABLE region (not the guard).
// usable_size must be a non-zero multiple of PAGE_SIZE.
// Returns NULL on allocation failure.
void *mm_alloc_guarded_kstack(size_t usable_size);

/* Where the stack lies the boot processor starts the kernel on. */
void mm_init_stack_bounds(uint64_t *base, uint64_t *size);

// Free a kernel stack previously returned by mm_alloc_guarded_kstack().
// stack_base must be exactly the pointer returned by mm_alloc_guarded_kstack()
// and usable_size must match the value passed at allocation time.
void mm_free_guarded_kstack(void *stack_base, size_t usable_size);

// SYS_BRK - set program break
/* ---- address-space syscalls -------------------------------------------
 *
 * Every syscall that changes the SHAPE of the address space runs with the
 * address-space semaphore held for writing, so it cannot race a page fault
 * (which holds it for reading) on the same address space.  Threads share one
 * page table, so without this an munmap and a fault on the same address ran
 * concurrently by default.
 *
 * The bodies are written as *_locked() helpers with the ordinary many-return
 * style, and the wrapper does the acquire/release exactly once -- adding an
 * unlock to every return path is how one gets missed.
 */
/* Same, but the result lands in `var' and control continues (for callers
 * with work to do after the lock is dropped). */
/* The task whose address-space bookkeeping `t' uses (task_mm_owner()), with
 * its mmap_lock held for reading or writing.  Which task that is can change
 * while the lock is waited for -- a vfork child's lender execs and hands the
 * old bookkeeping on (elf_loader.c) -- so it is looked up again under the lock
 * and the lock retaken until the two agree; under the lock it stays put.
 * NULL for a task without one. */
struct task *mm_owner_lock(struct task *t, bool write);
void mm_owner_unlock(struct task *owner, bool write);
/* For a caller that already looked the owner up (*mm, from task_mm_owner(t)):
 * lock it, and move *mm along until the lock is on the one `t' still uses. */
void mm_owner_relock(struct task *t, struct task **mm, bool write);

#define RUN_WRITE_LOCKED_RET(var, call)                         \
	do {                                                    \
		task_t *__mm = mm_owner_lock(sched_current(), true); \
		if (!__mm)                                      \
			return -EFAULT;                         \
		(var) = (call);                                 \
		mm_owner_unlock(__mm, true);                    \
	} while (0)

#define RUN_WRITE_LOCKED(call)                                  \
	do {                                                    \
		task_t *__mm = mm_owner_lock(sched_current(), true); \
		int64_t __ret;                                  \
		if (!__mm)                                      \
			return -EFAULT;                         \
		__ret = (call);                                 \
		mm_owner_unlock(__mm, true);                    \
		return __ret;                                   \
	} while (0)

#endif // _KERNEL_MEMORY_H_
