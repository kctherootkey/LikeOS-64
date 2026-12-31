/*
 * The whole boot loader on the PC, from efi_main to the jump into the
 * kernel, on a made-up firmware (host/test-kaslr-boot.sh).
 *
 * Physical addresses are addresses of this process: the first 8 GB are
 * mapped at their own place (but for the lowest 64 KB, which the system does
 * not give away), and only what the firmware has handed out can be touched.
 * The program itself is linked into the region the loader would be in.  The
 * real trampoline runs; its privileged instructions fault, and are carried
 * out here.  Then the page tables it loaded are walked, entry by entry.
 *
 *   boot digest FIRST COUNT	start old kernels, and new ones with
 *				"nokaslr", and print a hash of all the
 *				loader leaves behind
 *   boot check FIRST COUNT	start with randomisation and check everything
 *   boot fail FIRST COUNT	the same with every firmware call failing once
 *   boot even			how the physical places are spread
 *   boot real KERNEL COUNT	the finished kernel file
 *
 * Built twice: with the loader as it is, and (OLD_LOADER) as it was before.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#define _GNU_SOURCE
#include <signal.h>
#include <setjmp.h>
#include <stdarg.h>
#include <sys/mman.h>
#include <ucontext.h>
#undef __size_t_defined
#include "pure.h"

EFI_SYSTEM_TABLE *ST;
EFI_BOOT_SERVICES *BS;
EFI_RUNTIME_SERVICES *RT;
EFI_GUID gEfiDevicePathProtocolGuid = DEVICE_PATH_PROTOCOL;
EFI_GUID gEfiGraphicsOutputProtocolGuid = EFI_GRAPHICS_OUTPUT_PROTOCOL_GUID;
EFI_GUID gEfiLoadedImageProtocolGuid = LOADED_IMAGE_PROTOCOL;
EFI_GUID gEfiSimpleFileSystemProtocolGuid = SIMPLE_FILE_SYSTEM_PROTOCOL;

static EFI_STATUS try_load_file_ext4(const char *path, UINT64 max_size,
				     VOID **buf, UINTN *size,
				     const CHAR16 *label);
#include LOADER
#ifndef OLD_LOADER
#include "../../boot/kaslr.c"
#endif

/* ---- this run ---------------------------------------------------------------- */

#define PHYS_LOW 0x10000ULL
#define PHYS_END 0x200000000ULL
#define SELF 0x60000000ULL /* the test script links the program here */
#define SELF_BYTES 0x8000000ULL
#define PG 4096ULL
#define MB 0x100000ULL
#define GB 0x40000000ULL

static struct {
	UINT64 id;
	int kaslr; /* the kernel has a table */
	int nokaslr; /* on the command line, or typed */
	const char *typed; /* while the kernel was read */
	UINT32 want; /* what the table allows */
	int roomy; /* one piece of free memory is enough for everything */
	int above; /* the firmware hands out memory above 4 GB first */
	int bottom; /* ... or from below */
	int fixed_fails; /* AllocateAddress: 1 always, 2 often */
	int rng; /* 0 none, 1 good, 2 failing, 3 stuck */
	int cpu_rand, cpu_seed; /* 0 none, 1 good, 2 fails, 3 zeros, 4 ones, 5 same, 6 zeros and ones */
	int cpu_nx;
	int fail_kind; /* the fail_at-th call of this kind fails */
	int fail_at;
	int exit_fails; /* ExitBootServices, the first time */
	UINT64 fb, fb_size;
	UINT64 ram_end;
} run;

static int bad;
static const char *failed_print; /* the last ERROR the loader printed */
static char print_text[200];

static void complain(const char *file, int line, const char *fmt, ...)
{
	extern int vprintf(const char *, va_list);
	va_list ap;

	printf("FAIL %s:%d: run %llu: ", file, line,
	       (unsigned long long)run.id);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	printf("\n");
	if (++bad > 20)
		exit(1);
}
#define CHECK(c, ...)                                         \
	do {                                                  \
		if (!(c))                                     \
			complain(__FILE__, __LINE__, __VA_ARGS__); \
	} while (0)
#define LL(x) ((unsigned long long)(x))

/* ---- the firmware's memory ----------------------------------------------------- */

struct region {
	UINT64 start, pages, attr;
	UINT32 type, owner; /* owner: number of the allocation */
};
static struct region mem[16384];
static UINT32 n_mem, owners;
static UINT64 map_key;
static UINT32 desc_bytes;

enum { K_NONE, K_PAGES, K_POOL, K_MAP, K_KINDS };
static int calls[K_KINDS];

static int fails(int kind)
{
	return ++calls[kind] == run.fail_at && run.fail_kind == kind;
}

static void region_add(UINT32 type, UINT64 start, UINT64 end, UINT64 attr)
{
	if (start >= end)
		return;
	/* free neighbours are one region from the start, as after give_back():
	 * otherwise any allocation given back changes what fits where */
	if (n_mem && type == EfiConventionalMemory &&
	    mem[n_mem - 1].type == type && mem[n_mem - 1].attr == attr &&
	    mem[n_mem - 1].start + mem[n_mem - 1].pages * PG == start) {
		mem[n_mem - 1].pages += (end - start) / PG;
		return;
	}
	mem[n_mem].start = start;
	mem[n_mem].pages = (end - start) / PG;
	mem[n_mem].attr = attr;
	mem[n_mem].type = type;
	mem[n_mem++].owner = 0;
}

static struct region *region_of(UINT64 at)
{
	UINT32 lo = 0, hi = n_mem;

	while (lo < hi) {
		UINT32 mid = (lo + hi) / 2;

		if (at < mem[mid].start)
			hi = mid;
		else if (at >= mem[mid].start + mem[mid].pages * PG)
			lo = mid + 1;
		else
			return &mem[mid];
	}
	return NULL;
}

/* Only where things go is asked: the big pieces are not touched at all. */
static int places_only;

static void protect(UINT64 start, UINT64 bytes, int prot)
{
	UINT64 end = start + bytes;

	if (places_only && bytes >= 2 * MB)
		return; /* stays out of reach */
	if (start < PHYS_LOW)
		start = PHYS_LOW;
	if (end > PHYS_END)
		end = PHYS_END;
	if (start < end && mprotect((void *)start, end - start, prot)) {
		printf("mprotect failed\n");
		exit(2);
	}
}

/* Where the leftovers are put that are looked for later. */
static UINT64 dirt(UINT64 chunk)
{
	return chunk + ((chunk >> 18) * 0x9E3779B1 % (0x40000 - 8));
}

/* One page in sixteen: touching all of them takes most of the time. */
static int looked_at(UINT64 page)
{
	return !((page >> 12) * 0x9E3779B97F4A7C15ULL >> 60);
}

/* Memory is handed out with something in it. */
static void soil(UINT64 start, UINT64 bytes)
{
	UINT64 c;

	if (places_only || start < PHYS_LOW || start + bytes > PHYS_END ||
	    (bytes == PG && !looked_at(start)))
		return;
	*(UINT64 *)start = 0xDDDDDDDDDDDDDDDDULL;
	*(UINT64 *)(start + bytes - 8) = 0xDDDDDDDDDDDDDDDDULL;
	for (c = (start + 0x3ffff) & ~0x3ffffULL; c + 0x40000 <= start + bytes;
	     c += 0x40000)
		memset((void *)dirt(c), 0xDD, 8);
}

static int take(struct region *r, UINT64 start, UINT64 pages, UINT32 type)
{
	struct region old = *r, piece[3];
	UINT32 n = 0, at = (UINT32)(r - mem), i;
	UINT64 end = start + pages * PG, old_end = old.start + old.pages * PG;

	if (n_mem + 2 > sizeof(mem) / sizeof(mem[0])) {
		printf("too many regions\n");
		exit(2);
	}
	if (start > old.start) {
		piece[n] = old;
		piece[n++].pages = (start - old.start) / PG;
	}
	piece[n] = old;
	piece[n].start = start;
	piece[n].pages = pages;
	piece[n].type = type;
	piece[n++].owner = type == EfiConventionalMemory ? 0 : ++owners;
	if (end < old_end) {
		piece[n] = old;
		piece[n].start = end;
		piece[n++].pages = (old_end - end) / PG;
	}
	memmove(&mem[at + n], &mem[at + 1], (n_mem - at - 1) * sizeof(mem[0]));
	n_mem += n - 1;
	for (i = 0; i < n; i++)
		mem[at + i] = piece[i];
	map_key++;
	return 1;
}

static EFI_STATUS pages_at(UINT64 start, UINTN pages, UINT32 type)
{
	struct region *r = region_of(start);

	if ((start & (PG - 1)) || !pages || !r ||
	    r->type != EfiConventionalMemory ||
	    start + pages * PG > r->start + r->pages * PG)
		return EFI_NOT_FOUND;
	take(r, start, pages, type);
	protect(start, pages * PG, PROT_READ | PROT_WRITE | PROT_EXEC);
	soil(start, pages * PG);
	return EFI_SUCCESS;
}

static EFI_STATUS pages_any(UINT64 below, UINTN pages, UINT32 type,
			    EFI_PHYSICAL_ADDRESS *out)
{
	UINT64 bytes = pages * PG, best = 0;
	UINT32 i;

	if (below > PHYS_END)
		below = PHYS_END;
	for (i = 0; i < n_mem; i++) {
		UINT64 s = mem[i].start, e = s + mem[i].pages * PG;

		if (mem[i].type != EfiConventionalMemory)
			continue;
		if (e > below)
			e = below & ~(PG - 1);
		if (s < PHYS_LOW)
			s = PHYS_LOW;
		if (s >= e || e - s < bytes)
			continue;
		if (run.bottom && s >= MB) {
			best = s;
			break;
		}
		best = e - bytes;
	}
	if (!best)
		return EFI_OUT_OF_RESOURCES;
	*out = best;
	return pages_at(best, pages, type);
}

/* Thousands of single pages, one after another and never freed: they become
 * one region, as in real firmware. */
#define SHARED 0x80000000u

static void share(UINT64 at)
{
	struct region *r = region_of(at);
	UINT32 i = (UINT32)(r - mem), k;

	r->owner = SHARED;
	for (k = i ? i - 1 : 0; k <= i && k + 1 < n_mem;) {
		if (mem[k].owner == SHARED && mem[k + 1].owner == SHARED &&
		    mem[k].start + mem[k].pages * PG == mem[k + 1].start &&
		    mem[k].attr == mem[k + 1].attr) {
			mem[k].pages += mem[k + 1].pages;
			memmove(&mem[k + 1], &mem[k + 2],
				(n_mem - k - 2) * sizeof(mem[0]));
			n_mem--;
		} else {
			k++;
		}
	}
}

static EFI_STATUS EFIAPI fw_allocate_pages(EFI_ALLOCATE_TYPE how,
					   EFI_MEMORY_TYPE type, UINTN pages,
					   EFI_PHYSICAL_ADDRESS *at)
{
	if (fails(K_PAGES))
		return EFI_OUT_OF_RESOURCES;
	if (how == AllocateAddress) {
		if (*at >= 16 * MB &&
		    (run.fixed_fails == 1 ||
		     (run.fixed_fails == 2 && rnd_below(4))))
			return EFI_NOT_FOUND;
		return pages_at(*at, pages, type);
	}
	if (how == AllocateMaxAddress)
		return pages_any(*at + 1, pages, type, at);
	if (EFI_ERROR(pages_any(run.above ? PHYS_END : 4 * GB, pages, type, at)))
		return EFI_OUT_OF_RESOURCES;
	if (pages == 1 && type == EfiLoaderData)
		share(*at);
	return EFI_SUCCESS;
}

static void give_back(UINT64 at)
{
	struct region *r = region_of(at);
	UINT32 i;

	CHECK(r && r->owner && r->start == at, "freed what was not allocated: %#llx",
	      LL(at));
	if (!r)
		return;
	if (!places_only)
		madvise((void *)at, r->pages * PG, MADV_DONTNEED);
	protect(at, r->pages * PG, PROT_NONE);
	r->type = EfiConventionalMemory;
	r->owner = 0;
	map_key++;
	/* put together again, as firmware does */
	i = (UINT32)(r - mem);
	if (i)
		i--;
	while (i + 1 < n_mem && i <= (UINT32)(r - mem)) {
		if (mem[i].type == EfiConventionalMemory &&
		    mem[i + 1].type == EfiConventionalMemory &&
		    mem[i].attr == mem[i + 1].attr &&
		    mem[i].start + mem[i].pages * PG == mem[i + 1].start) {
			mem[i].pages += mem[i + 1].pages;
			memmove(&mem[i + 1], &mem[i + 2],
				(n_mem - i - 2) * sizeof(mem[0]));
			n_mem--;
		} else {
			i++;
		}
	}
}

static EFI_STATUS EFIAPI fw_free_pages(EFI_PHYSICAL_ADDRESS at, UINTN pages)
{
	(void)pages;
	give_back(at);
	return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI fw_allocate_pool(EFI_MEMORY_TYPE type, UINTN bytes,
					  VOID **out)
{
	EFI_PHYSICAL_ADDRESS at;
	EFI_STATUS st;

	if (fails(K_POOL))
		return EFI_OUT_OF_RESOURCES;
	st = pages_any(run.above ? PHYS_END : 4 * GB, (bytes + PG - 1) / PG,
		       type, &at);
	if (!EFI_ERROR(st))
		*out = (VOID *)at;
	return st;
}

static EFI_STATUS EFIAPI fw_free_pool(VOID *p)
{
	give_back((UINT64)p);
	return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI fw_memory_map(UINTN *size, EFI_MEMORY_DESCRIPTOR *map,
				       UINTN *key, UINTN *desc, UINT32 *version)
{
	UINTN need = (UINTN)n_mem * desc_bytes;
	UINT32 i;

	*desc = desc_bytes;
	*version = 1;
	if (*size < need) {
		*size = need;
		return EFI_BUFFER_TOO_SMALL;
	}
	if (fails(K_MAP))
		return EFI_DEVICE_ERROR;
	*size = need;
	*key = map_key;
	for (i = 0; i < n_mem; i++) {
		EFI_MEMORY_DESCRIPTOR *d =
			(EFI_MEMORY_DESCRIPTOR *)((UINT8 *)map + i * desc_bytes);

		memset(d, 0, desc_bytes);
		d->Type = mem[i].type;
		d->PhysicalStart = mem[i].start;
		d->NumberOfPages = mem[i].pages;
		d->Attribute = mem[i].attr;
	}
	return EFI_SUCCESS;
}

static VOID EFIAPI fw_set_mem(VOID *p, UINTN bytes, UINT8 v)
{
	UINT64 s = (UINT64)p, e = s + bytes;

	if (!v && bytes == PG && !(s & (PG - 1)) && !looked_at(s)) {
		CHECK(region_of(s) && region_of(s)->owner,
		      "cleared what was not allocated");
		return;
	}
	if (!v && bytes >= 2 * MB) {
		UINT64 a = (s + PG - 1) & ~(PG - 1), b = e & ~(PG - 1);

		/* whole pages: the same, only faster; first and last touched
		 * to see that they may be */
		memset(p, 0, a - s);
		*(volatile UINT8 *)a = 0;
		*(volatile UINT8 *)(b - 1) = 0;
		CHECK(region_of(a) == region_of(b - 1), "cleared across regions");
		madvise((void *)a, b - a, MADV_DONTNEED);
		memset((void *)b, 0, e - b);
		return;
	}
	memset(p, v, bytes);
}

static VOID EFIAPI fw_copy_mem(VOID *to, VOID *from, UINTN bytes)
{
	memcpy(to, from, bytes);
}

/* ---- the rest of the firmware ----------------------------------------------------- */

static EFI_GRAPHICS_OUTPUT_MODE_INFORMATION gop_info;
static EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE gop_mode;
static EFI_GRAPHICS_OUTPUT_PROTOCOL gop;
static EFI_LOADED_IMAGE loaded;
static CHAR16 options[200];
static EFI_RNG_PROTOCOL rng_protocol;
static UINT64 tsc_now;
static jmp_buf finish;
static int left_firmware;

static EFI_STATUS EFIAPI gop_query(struct _EFI_GRAPHICS_OUTPUT_PROTOCOL *t,
				   UINT32 mode, UINTN *size,
				   EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **info)
{
	(void)t;
	(void)mode;
	*size = sizeof(gop_info);
	*info = &gop_info;
	return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI rng_get(EFI_RNG_PROTOCOL *t, EFI_RNG_ALGORITHM *a,
				 UINTN n, UINT8 *out)
{
	(void)t;
	(void)a;
	CHECK(run.kaslr && !run.nokaslr, "asked the generator in safe mode");
	if (run.rng == 2)
		return EFI_DEVICE_ERROR;
	while (n--)
		*out++ = run.rng == 3 ? 0xff : (UINT8)rnd();
	return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI fw_locate(EFI_GUID *g, VOID *reg, VOID **out)
{
	static const EFI_GUID rng = EFI_RNG_PROTOCOL_GUID;

	(void)reg;
	if (!memcmp(g, &gEfiGraphicsOutputProtocolGuid, 16)) {
		if (!run.fb)
			return EFI_NOT_FOUND;
		*out = &gop;
		return EFI_SUCCESS;
	}
	if (!memcmp(g, &rng, 16) && run.rng) {
		*out = &rng_protocol;
		return EFI_SUCCESS;
	}
	return EFI_NOT_FOUND;
}

static EFI_STATUS EFIAPI fw_handle(EFI_HANDLE h, EFI_GUID *g, VOID **out)
{
	(void)h;
	if (memcmp(g, &gEfiLoadedImageProtocolGuid, 16))
		return EFI_UNSUPPORTED;
	*out = &loaded;
	return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI fw_handles(EFI_LOCATE_SEARCH_TYPE t, EFI_GUID *g,
				    VOID *k, UINTN *n, EFI_HANDLE **out)
{
	(void)t, (void)g, (void)k;
	*n = 0;
	*out = NULL;
	return EFI_NOT_FOUND;
}

static EFI_STATUS EFIAPI fw_exit(EFI_HANDLE h, UINTN key)
{
	(void)h;
	if (run.exit_fails) {
		run.exit_fails = 0;
		map_key++;
		return EFI_INVALID_PARAMETER;
	}
	if (key != map_key)
		return EFI_INVALID_PARAMETER;
	left_firmware = 1;
	return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI fw_time(EFI_TIME *t, EFI_TIME_CAPABILITIES *c)
{
	(void)c;
	memset(t, 0, sizeof(*t));
	t->Year = 2026;
	t->Month = 12;
	t->Day = 31;
	t->Second = 7;
	return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI con_reset(struct _SIMPLE_INPUT_INTERFACE *t, BOOLEAN x)
{
	(void)t, (void)x;
	return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI con_key(struct _SIMPLE_INPUT_INTERFACE *t,
				 EFI_INPUT_KEY *k)
{
	(void)t;
	if (!run.typed || !*run.typed)
		return EFI_NOT_READY;
	k->ScanCode = 0;
	k->UnicodeChar = (CHAR16)*run.typed++;
	return EFI_SUCCESS;
}

static void not_there(void)
{
	printf("FAIL: run %llu: a firmware call this test does not have\n",
	       LL(run.id));
	exit(1);
}

UINTN Print(IN CONST CHAR16 *fmt, ...)
{
	int i;

	CHECK(!left_firmware, "printed after ExitBootServices");
#ifndef OLD_LOADER
	/* Where the kernel is stays unseen once it is random. */
	static const char *const telling[] = {
		"Mapping ", "  Direct map: ", "  Kernel virtual: ",
		"  Virtual memory covers: ", "Trampoline a", "Allocated at ",
		"Kernel physical ", "About to exit "
	};

	for (UINTN k = 0; k < sizeof(telling) / sizeof(*telling); k++) {
		for (i = 0; telling[k][i] && fmt[i] == telling[k][i]; i++)
			;
		CHECK(telling[k][i] || !(g_kaslr.flags & 0x1f),
		      "shown on the screen: %s...", telling[k]);
	}
#endif
	if (fmt[0] != 'E' && fmt[0] != 'F')
		return 0;
	for (i = 0; fmt[i] && i < 199; i++)
		print_text[i] = (char)fmt[i];
	print_text[i] = 0;
	failed_print = print_text;
	return 0;
}

VOID InitializeLib(IN EFI_HANDLE h, IN EFI_SYSTEM_TABLE *t)
{
	(void)h;
	ST = t;
	BS = t->BootServices;
	RT = t->RuntimeServices;
}

CHAR16 *DevicePathToStr(EFI_DEVICE_PATH *p)
{
	(void)p;
	return NULL;
}

INT32 bootmenu_run(EFI_HANDLE image, char *args, UINTN cap)
{
	(void)image, (void)cap;
	args[0] = 0;
	return -1;
}

void boot_fallback_register(EFI_HANDLE image)
{
	(void)image;
}

void boot_init_canary(void)
{
}

/* ---- the processor ------------------------------------------------------------------ */

static void cpuid(UINT32 leaf, UINT32 *a, UINT32 *b, UINT32 *c, UINT32 *d)
{
	*a = *b = *c = *d = 0;
	if (leaf == 0)
		*a = run.cpu_seed ? 13 : 6;
	else if (leaf == 1)
		*c = run.cpu_rand ? 1u << 30 : 0;
	else if (leaf == 7)
		*b = run.cpu_seed ? 1u << 18 : 0;
	else if (leaf == 0x80000000)
		*a = run.cpu_nx == 2 ? 0x80000000 : 0x80000008;
	else if (leaf == 0x80000001)
		*d = run.cpu_nx == 1 ? 1u << 20 : 0;
	else
		CHECK(0, "cpuid leaf %#x", leaf);
}

static int hardware(int kind, UINT64 *v)
{
	CHECK(kind, "asked for random numbers the processor does not have");
	static int turn;

	*v = kind == 6 ? (turn = !turn) - 1ULL :
	     kind == 1 ? rnd() : kind == 4 ? ~0ULL : kind == 5 ? 42 : 0;
	return kind != 2 && (kind != 1 || rnd_below(3));
}

static int rdseed64(UINT64 *v)
{
	return hardware(run.cpu_seed, v);
}

static int rdrand64(UINT64 *v)
{
	return hardware(run.cpu_rand, v);
}

static UINT64 rdtsc64(void)
{
	return tsc_now += 20 + rnd_below(30);
}

static struct {
	UINT64 cr3, cr4, efer, efer_at_load, cr4_at_load, rip, rdi, tramp;
	int loads;
} cpu;

#define REG_OF(n) ((UINT64 *)&g[reg_index[n]])
static const int reg_index[16] = { REG_RAX, REG_RCX, REG_RDX, REG_RBX,
				   REG_RSP, REG_RBP, REG_RSI, REG_RDI,
				   REG_R8,  REG_R9,  REG_R10, REG_R11,
				   REG_R12, REG_R13, REG_R14, REG_R15 };

/* A privileged instruction of the trampoline, or the jump at its end. */
static int interrupts_off; /* the trampoline has said "cli" */

static void on_fault(int sig, siginfo_t *si, void *ctx)
{
	greg_t *g = ((ucontext_t *)ctx)->uc_mcontext.gregs;
	UINT64 rip = (UINT64)g[REG_RIP];
	const UINT8 *p = (const UINT8 *)rip;
	int rex = 0;

	if (rip >> 47) { /* the kernel */
		cpu.rip = rip;
		cpu.rdi = (UINT64)g[REG_RDI];
		siglongjmp(finish, 2);
	}
	if (left_firmware && (rip & ~(PG - 1)) == (trampoline_addr & ~(PG - 1))) {
		cpu.tramp = rip & ~(PG - 1);
		if (p[0] == 0xfa && !cpu.loads) {
			interrupts_off = 1;
			g[REG_RIP]++;
			return;
		}
		if ((p[0] & 0xf0) == 0x40)
			rex = *p++;
		if (p[0] == 0x0f && (p[1] == 0x20 || p[1] == 0x22)) {
			UINT64 *r = REG_OF((p[2] & 7) | (rex & 1) << 3);
			int cr = (p[2] >> 3 & 7) | (rex & 4) << 1;

			if (cr == 3 && p[1] == 0x22) {
				if (!cpu.loads++) {
					cpu.efer_at_load = cpu.efer;
					cpu.cr4_at_load = cpu.cr4;
				}
				cpu.cr3 = *r;
			} else if (cr == 3) {
				*r = cpu.cr3;
			} else if (cr == 4 && p[1] == 0x22) {
				cpu.cr4 = *r;
			} else if (cr == 4) {
				*r = cpu.cr4;
			} else {
				goto wild;
			}
			g[REG_RIP] = (greg_t)(p + 3);
			return;
		}
		if (p[0] == 0x0f && (p[1] == 0x32 || p[1] == 0x30) &&
		    (UINT32)g[REG_RCX] == 0xC0000080) {
			if (p[1] == 0x32) {
				g[REG_RAX] = (greg_t)(cpu.efer & 0xffffffff);
				g[REG_RDX] = (greg_t)(cpu.efer >> 32);
			} else {
				cpu.efer = (UINT32)g[REG_RAX] |
					   (UINT64)g[REG_RDX] << 32;
			}
			g[REG_RIP] = (greg_t)(p + 2);
			return;
		}
	}
wild:
	printf("FAIL: run %llu: signal %d at %#llx, address %#llx\n",
	       LL(run.id), sig, LL(rip), LL(si->si_addr));
	exit(1);
}

/* ---- the kernel file ------------------------------------------------------------------ */

#define MAX_PLACES 6000
static UINT8 *kfile;
static UINT64 kfile_size, k_offset, k_filesz, k_memsz, k_entry;
static UINT32 *k_list[6], k_count[6];
static UINT8 *expect; /* the image as it must be in memory */
static const UINT8 k_width[6] = { 4, 8, 4, 8, 8, 8 };
static const UINT64 k_link[6] = { 0xFFFFFFFF80000000, 0xFFFFFFFF80000000, 0,
				  0xFFFF880000000000, 0xFFFFC90000000000,
				  0xFFFFEA0000000000 };

static void make_kernel(int with_table, UINT32 flags)
{
	static UINT32 list[6][MAX_PLACES];
	UINT64 at = rnd_below(40), t, i;
	UINT8 *p, *image;
	UINT32 c, n;

	free(kfile);
	k_offset = 0x1000;
	k_filesz = 0x40000 + rnd_below(0x80000);
	k_memsz = k_filesz + rnd_below(3) * rnd_below(50 * MB);
	k_entry = rnd_below(k_filesz);
	kfile = calloc(1, 0x1000 + k_filesz + 64 + 6 * 4 * MAX_PLACES + 200);
	image = kfile + k_offset;
	for (i = 0; i + 8 <= k_filesz; i += 8)
		*(UINT64 *)(image + i) = rnd();
	memset(k_count, 0, sizeof(k_count));
	/* the build ID, where no place will be */
	t = k_filesz - 40;
	{
		static const UINT32 note[4] = { 4, 20, 3, 0x554E47 };

		memcpy(image + t, note, 16);
	}
	for (c = 0; c < 6; c++)
		k_list[c] = list[c];
	while (at + 8 < t) {
		UINT64 v = rnd();

		c = (UINT32)rnd_below(6);
		if (k_count[c] == MAX_PLACES)
			break;
		if (c < 2)
			v = k_link[c] + v % (127 * MB);
		else if (c == 2)
			v = (UINT32)(INT32)(-(INT64)(v % (GB - 5)));
		else
			v = k_link[c] + v % (1ULL << 44);
		memcpy(image + at, &v, k_width[c]);
		list[c][k_count[c]++] = (UINT32)at;
		at += k_width[c] + (rnd_below(3) ? rnd_below(300) : 0);
	}

	p = kfile;
	memcpy(p, "\177ELF\2\1\1", 7);
	*(UINT16 *)(p + 16) = 2;
	*(UINT16 *)(p + 18) = 62;
	*(UINT64 *)(p + 24) = 0xFFFFFFFF80000000 + k_entry;
	*(UINT64 *)(p + 32) = 64;
	*(UINT16 *)(p + 54) = 56;
	*(UINT16 *)(p + 56) = with_table ? 3 : 2;
	p += 64;
	*(UINT32 *)p = 1;
	*(UINT64 *)(p + 8) = k_offset;
	*(UINT64 *)(p + 16) = 0xFFFFFFFF80000000;
	*(UINT64 *)(p + 32) = k_filesz;
	*(UINT64 *)(p + 40) = k_memsz;
	p += 56;
	*(UINT32 *)p = 4;
	*(UINT64 *)(p + 8) = k_offset + t;
	*(UINT64 *)(p + 32) = 36;
	kfile_size = (k_offset + k_filesz + 7) & ~7ULL;
	if (with_table) {
		UINT32 *h;

		p += 56;
		*(UINT32 *)p = 0x6C6B0001;
		*(UINT64 *)(p + 8) = kfile_size;
		h = (UINT32 *)(kfile + kfile_size);
		memcpy(h, "LKRELOC1", 8);
		h[2] = 136;
		h[3] = 1;
		h[4] = flags;
		h[5] = 6;
		*(UINT64 *)(h + 6) = 0xFFFFFFFF80000000;
		for (c = 3; c < 6; c++)
			*(UINT64 *)(h + 2 + 2 * c) = k_link[c];
		*(UINT64 *)(h + 14) = k_memsz;
		memcpy(h + 16, image + t + 16, 20);
		for (c = 0, n = 136; c < 6; c++) {
			h[22 + 2 * c] = k_count[c];
			h[23 + 2 * c] = n;
			memcpy((UINT8 *)h + n, list[c], 4 * k_count[c]);
			n += 4 * k_count[c];
		}
		*(UINT64 *)(p + 32) = n;
		kfile_size += n;
	}
}

static EFI_STATUS try_load_file_ext4(const char *path, UINT64 max_size,
				     VOID **buf, UINTN *size,
				     const CHAR16 *label)
{
	int kind = run.fail_kind;

	(void)max_size, (void)label;
	if (strcmp(path, "/boot/kernel.elf"))
		return EFI_NOT_FOUND;
	run.fail_kind = 0; /* this is not what is tested */
	if (EFI_ERROR(fw_allocate_pool(EfiLoaderData, kfile_size, buf))) {
		run.fail_kind = kind;
		return EFI_OUT_OF_RESOURCES;
	}
	run.fail_kind = kind;
	calls[K_POOL]--;
	memcpy(*buf, kfile, kfile_size);
	*size = kfile_size;
	return EFI_SUCCESS;
}

/* The same work as kaslr_relocate(), from the lists of this file. */
static void expect_image(const UINT64 delta[6])
{
	UINT32 c, i;

	expect = malloc(k_filesz);
	memcpy(expect, kfile + k_offset, k_filesz);
	for (c = 0; c < 6; c++)
		for (i = 0; i < k_count[c]; i++) {
			UINT64 v = 0;

			memcpy(&v, expect + k_list[c][i], k_width[c]);
			v = c == 2 ? v - delta[0] : v + delta[c];
			memcpy(expect + k_list[c][i], &v, k_width[c]);
		}
}

/* ---- machines ------------------------------------------------------------------------ */

#define RAM 15ULL

/* Free memory between s and e, with holes and the firmware's own pieces. */
static void ram(UINT64 s, UINT64 e, UINT32 pieces, int holes)
{
	static const UINT32 types[] = {
		EfiBootServicesData, EfiBootServicesCode, EfiReservedMemoryType,
		EfiRuntimeServicesData, EfiACPIReclaimMemory, EfiACPIMemoryNVS,
		EfiLoaderData, EfiConventionalMemory, EfiUnusableMemory };
	UINT64 cut[2][256];
	UINT32 i, j, n = pieces;

	if (n > 255)
		n = 255;
	for (i = 0; i < n; i++) {
		UINT64 at = s + rnd_below((e - s) / PG) * PG;

		for (j = i; j && cut[0][j - 1] > at; j--)
			cut[0][j] = cut[0][j - 1];
		cut[0][j] = at;
	}
	for (i = 0; i < n; i++) {
		UINT64 to = i + 1 < n ? cut[0][i + 1] : e;
		UINT64 end = cut[0][i] + (1 + rnd_below(1 + rnd_below(3000))) * PG;
		UINT32 type = types[rnd_below(9)];

		region_add(EfiConventionalMemory, s, cut[0][i], RAM);
		s = cut[0][i];
		if (end > to)
			end = to;
		if (!holes || rnd_below(3))
			region_add(type, s, end,
				   type == EfiRuntimeServicesData ?
					   RAM | EFI_MEMORY_RUNTIME : RAM);
		s = end;
	}
	region_add(EfiConventionalMemory, s, e, RAM);
}

static UINT64 around(UINT64 s, UINT64 e, UINT32 pieces, int holes)
{
	/* the program itself */
	if (e <= SELF) {
		ram(s, e, pieces, holes);
	} else {
		ram(s, SELF, pieces, holes);
		region_add(EfiLoaderCode, SELF, SELF + SELF_BYTES, RAM);
		if (e > SELF + SELF_BYTES)
			ram(SELF + SELF_BYTES, e, pieces / 2, holes);
	}
	return e;
}

static void machine(void)
{
	UINT32 kind = (UINT32)rnd_below(6);
	UINT64 low = 0x9f000 - rnd_below(0x40) * PG, top, hole;

	n_mem = owners = 0;
	region_add(EfiBootServicesData, 0, 0x8000, RAM);
	region_add(rnd_below(8) ? EfiConventionalMemory : EfiBootServicesCode,
		   0x8000, 0x9000, RAM);
	region_add(EfiBootServicesData, 0x9000, 0x10000, RAM);
	if (rnd_below(4))
		region_add(EfiConventionalMemory, 0x10000, low, RAM);
	else
		ram(0x10000, low, 6, 0);
	region_add(EfiReservedMemoryType, low, 0xa0000, RAM);
	run.ram_end = 0;
	hole = 0x80000000ULL + rnd_below(5) * 0x10000000;
	switch (kind) {
	case 0: /* a notebook */
	case 1:
		top = around(MB, hole, 20 + (UINT32)rnd_below(60), 0);
		run.ram_end = (kind ? 16ULL : 8ULL) * GB + 4 * GB - top;
		break;
	case 2: /* tiny */
		top = MB + (100 + rnd_below(300)) * MB + rnd_below(256) * PG;
		around(MB, top, (UINT32)rnd_below(12), 0);
		region_add(EfiLoaderCode, SELF, SELF + SELF_BYTES, RAM);
		break;
	case 3: /* in small pieces */
		top = around(MB, hole, 60 + (UINT32)rnd_below(190), 1);
		if (rnd_below(2))
			run.ram_end = 4 * GB + rnd_below(20 * GB) / PG * PG;
		break;
	case 4: /* a lot of it */
		top = around(MB, hole, 30, 0);
		run.ram_end = (64ULL << rnd_below(6)) * GB + rnd_below(9) * GB;
		break;
	default: /* a virtual machine */
		top = around(MB, SELF + SELF_BYTES + rnd_below(256) * MB, 9, 0);
		break;
	}
	if (rnd_below(2))
		region_add(EfiMemoryMappedIO, 0xfed00000, 0xfee00000,
			   EFI_MEMORY_RUNTIME | 1);
	if (run.ram_end) {
		UINT64 at = 4 * GB;

		if (rnd_below(2)) {
			at += rnd_below(4) * GB;
			region_add(EfiConventionalMemory, 4 * GB, at, RAM);
			region_add(EfiReservedMemoryType, at, at + 16 * MB, RAM);
			at += 16 * MB;
		}
		if (run.ram_end <= at)
			run.ram_end = at + 256 * MB;
		region_add(EfiConventionalMemory, at, run.ram_end, RAM);
	} else {
		run.ram_end = top > SELF ? top : 0;
	}
}

/* Everything as after power-on; the scenario depends on the number alone,
 * not on what the loader did before. */
static void power_on(UINT64 id, int kaslr, UINT32 want)
{
	static EFI_SYSTEM_TABLE *st;
	static EFI_BOOT_SERVICES *bs;
	static EFI_RUNTIME_SERVICES *rt;
	static CHAR16 vendor[] = L"PC";
	UINT64 hw, i;
	void **slot;

	memset(&run, 0, sizeof(run));
	run.id = id;
	rnd_state = (id + 1) * 0x9E3779B97F4A7C15ULL;
	for (i = 0; i < 8; i++)
		rnd();
	memset(calls, 0, sizeof(calls));
	memset(&cpu, 0, sizeof(cpu));
	cpu.efer = 0x501;
	cpu.cr4 = 0x668;
	left_firmware = 0;
	failed_print = NULL;
	map_key = 100;
	desc_bytes = 40 + 8 * (UINT32)rnd_below(3);

	/* all memory back to nothing */
	if (mmap((void *)PHYS_LOW, SELF - PHYS_LOW, PROT_NONE,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1,
		 0) == MAP_FAILED ||
	    mmap((void *)(SELF + SELF_BYTES), PHYS_END - SELF - SELF_BYTES,
		 PROT_NONE,
		 MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1,
		 0) == MAP_FAILED) {
		printf("SKIP: cannot map low addresses\n");
		exit(77);
	}
	machine();
	for (i = 0; i < n_mem; i++)
		if (mem[i].type == EfiConventionalMemory &&
		    mem[i].start < 4 * GB && mem[i].pages * PG >= 420 * MB)
			run.roomy = 1;
	run.kaslr = kaslr;
	run.want = want;
	run.nokaslr = kaslr && rnd_below(2);
	run.above = !rnd_below(12) && run.ram_end > 5 * GB;
	run.bottom = !run.above && !rnd_below(6);
	run.fixed_fails = rnd_below(8) ? 0 : 1 + (int)rnd_below(2);
	run.rng = (int)rnd_below(4);
	hw = rnd_below(8);
	run.cpu_rand = hw < 7 ? (int)hw : 1;
	hw = rnd_below(8);
	run.cpu_seed = hw < 7 ? (int)hw : 1;
	run.cpu_nx = (int)rnd_below(8) ? 1 : 2 * (int)rnd_below(2);
	run.exit_fails = !rnd_below(8);
	tsc_now = rnd() >> 16;

	/* the framebuffer: low, high, across 4 GB, or none */
	hw = rnd_below(8);
	run.fb_size = (1 + rnd_below(33)) * MB - rnd_below(3) * PG;
	run.fb = hw < 4 ? 0xC0000000ULL + rnd_below(64) * 16 * MB / 4 :
		 hw < 6 ? 256 * GB + rnd_below(16) * 0x100000 :
		 hw < 7 ? 4 * GB - run.fb_size / 2 / PG * PG : 0;

	/* the firmware's tables: at the same place in both programs */
	st = (EFI_SYSTEM_TABLE *)0xE0000000ULL;
	mmap(st, 4 * PG, PROT_READ | PROT_WRITE,
	     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
	bs = (EFI_BOOT_SERVICES *)((UINT8 *)st + PG);
	rt = (EFI_RUNTIME_SERVICES *)((UINT8 *)st + 2 * PG);
	for (slot = (void **)&bs->RaiseTPL; slot < (void **)(bs + 1); slot++)
		*slot = (void *)not_there;
	for (slot = (void **)&rt->GetTime; slot < (void **)(rt + 1); slot++)
		*slot = (void *)not_there;
	bs->AllocatePages = fw_allocate_pages;
	bs->FreePages = fw_free_pages;
	bs->GetMemoryMap = fw_memory_map;
	bs->AllocatePool = fw_allocate_pool;
	bs->FreePool = fw_free_pool;
	bs->HandleProtocol = fw_handle;
	bs->LocateHandleBuffer = fw_handles;
	bs->LocateProtocol = fw_locate;
	bs->ExitBootServices = fw_exit;
	bs->SetMem = fw_set_mem;
	bs->CopyMem = fw_copy_mem;
	rt->GetTime = fw_time;
	st->BootServices = bs;
	st->RuntimeServices = rt;
	st->ConIn = (void *)((UINT8 *)st + 3 * PG);
	st->ConIn->Reset = con_reset;
	st->ConIn->ReadKeyStroke = con_key;
	st->FirmwareVendor = memcpy((UINT8 *)st + 3 * PG + 256, vendor,
				    sizeof(vendor));
	rng_protocol.GetRNG = rng_get;
	gop.QueryMode = gop_query;
	gop.Mode = &gop_mode;
	gop_mode.MaxMode = 1;
	gop_mode.Info = &gop_info;
	gop_mode.FrameBufferBase = run.fb;
	gop_mode.FrameBufferSize = run.fb_size;
	gop_info.HorizontalResolution = 1024;
	gop_info.VerticalResolution = 768;
	gop_info.PixelsPerScanLine = 1024;
	gop_info.PixelFormat = PixelBlueGreenRedReserved8BitPerColor;
	ST = st;
}

static void command_line(void)
{
	/* near misses that are not the word */
	static const char *const with[] = { "nokaslr", "root=/dev/sda2 nokaslr",
					    "nokaslr norandmaps pti=off",
					    "a  nokaslr   b" };
	static const char *const without[] = { "", "nokaslrx", "xnokaslr root=/dev/sda2",
					       "nokaslr=1 kaslr nokasl" };
	const char *s = run.nokaslr && !run.typed ? with[run.id % 4] :
						    without[run.id % 4];
	int i;

	for (i = 0; s[i]; i++)
		options[i] = s[i];
	options[i] = 0;
	loaded.LoadOptions = options;
	loaded.LoadOptionsSize = 2 * i + 2;
}

/* The loader's own memory as after loading it. */
static void fresh_loader(void)
{
	memset(&g_boot_info, 0, sizeof(g_boot_info));
	memset(g_pd_physmap_addr, 0, sizeof(g_pd_physmap_addr));
	g_num_physmap_pds = PHYSMAP_MIN_PDS;
	pt_pool_base = pt_pool_next = trampoline_addr = 0;
	pt_pool_pages = 128;
#ifndef OLD_LOADER
	g_pdpt_physmap2_addr = 0;
	memset(&g_kaslr, 0xAA, sizeof(g_kaslr));
#endif
}

/* 1: the kernel was entered.  0: the loader gave up. */
static int start(void)
{
	command_line();
	fresh_loader();
	if (sigsetjmp(finish, 1))
		return 1;
	efi_main((EFI_HANDLE)1, ST);
	return 0;
}

/* ---- the page tables -------------------------------------------------------------------- */

static struct {
	UINT64 identity, image, physmap, fb;
	UINT64 image_large;
} pages;
static UINT64 *image_page; /* physical address of each page of the window */
#define WINDOW (128 * MB)

static UINT64 *table_at(UINT64 entry)
{
	UINT64 at = entry & 0x000FFFFFFFFFF000ULL;
	struct region *r = region_of(at);

	CHECK(r && r->owner && r == region_of(g_pml4_addr),
	      "a page table outside of the loader's pool: %#llx", LL(at));
	if (!r || !r->owner)
		exit(1);
	return (UINT64 *)at;
}

/* One mapping: is it one of those that must be there? */
static void leaf(UINT64 virt, UINT64 entry, UINT64 bytes, int nx, UINT64 iv,
		 UINT64 pb, UINT64 pbytes, int want_nx)
{
	UINT64 phys = entry & (0x000FFFFFFFFFF000ULL & ~(bytes - 1));
	UINT64 i;

	CHECK((entry & 0xfff) == (bytes == PG ? 3 : 0x83),
	      "flags %#llx at %#llx", LL(entry & 0xfff), LL(virt));
	CHECK(!(entry & (bytes - 1) & 0x000FFFFFFFFFF000ULL),
	      "reserved bits at %#llx", LL(virt));
	if (virt < 4 * 512 * GB) {
		CHECK(virt == phys && !nx && bytes == 2 * MB,
		      "identity map at %#llx", LL(virt));
		if (virt < 4 * GB) {
			pages.identity++;
		} else {
			CHECK(virt + bytes > run.fb &&
			      virt < run.fb + run.fb_size,
			      "identity map of %#llx for nothing", LL(virt));
			pages.fb++;
		}
	} else if (virt >= iv && virt - iv < WINDOW) {
		CHECK(!nx, "the image must be executable");
		for (i = 0; i < bytes / PG; i++)
			image_page[(virt - iv) / PG + i] = phys + i * PG;
		pages.image += bytes / PG;
		pages.image_large += bytes != PG;
	} else if (virt >= pb && virt - pb < pbytes) {
		CHECK(phys == virt - pb && bytes == 2 * MB,
		      "direct map at %#llx", LL(virt));
		CHECK(nx == want_nx, "direct map: no-execute is %d", nx);
		pages.physmap++;
	} else {
		CHECK(0, "a mapping nobody asked for at %#llx", LL(virt));
	}
}

static void walk(UINT64 iv, UINT64 pb, UINT64 pbytes, int want_nx)
{
	UINT64 *l4 = table_at(cpu.cr3), *l3, *l2, *l1;
	UINT64 a, b, c, d, virt;

	CHECK(!(cpu.cr3 & 0xfff), "CR3 %#llx", LL(cpu.cr3));
	memset(&pages, 0, sizeof(pages));
	memset(image_page, 0, WINDOW / PG * 8);
	for (a = 0; a < 512; a++) {
		if (!l4[a])
			continue;
		CHECK((l4[a] & ~0x000FFFFFFFFFF000ULL) == 3, "level 4 entry");
		l3 = table_at(l4[a]);
		for (b = 0; b < 512; b++) {
			if (!l3[b])
				continue;
			CHECK((l3[b] & ~0x000FFFFFFFFFF000ULL) == 3,
			      "level 3 entry");
			l2 = table_at(l3[b]);
			for (c = 0; c < 512; c++) {
				if (!l2[c])
					continue;
				virt = a << 39 | b << 30 | c << 21;
				if (a & 256)
					virt |= 0xFFFFULL << 48;
				if (l2[c] & 0x80) {
					leaf(virt, l2[c], 2 * MB,
					     (int)(l2[c] >> 63), iv, pb, pbytes,
					     want_nx);
					continue;
				}
				CHECK((l2[c] & ~0x000FFFFFFFFFF000ULL) == 3,
				      "level 2 entry");
				l1 = table_at(l2[c]);
				for (d = 0; d < 512; d++)
					if (l1[d])
						leaf(virt | d << 12, l1[d], PG,
						     (int)(l1[d] >> 63), iv, pb,
						     pbytes, want_nx);
			}
		}
	}
}

/* ---- as it was before -------------------------------------------------------------------- */

static UINT64 hash;

static void mix(const void *p, UINT64 n)
{
	const UINT8 *b = p;

	while (n--)
		hash = (hash ^ *b++) * 0x100000001B3ULL;
}

static void mix_words(const UINT64 *p, UINT64 n)
{
	while (n--)
		hash = (hash ^ *p++) * 0x9E3779B97F4A7C15ULL, hash ^= hash >> 29;
}

static void mix_table(UINT64 at, int level)
{
	UINT64 *t = (UINT64 *)at, i;

	mix_words(t, 512);
	for (i = 0; level > 1 && i < 512; i++)
		if ((t[i] & 1) && !(level == 2 && (t[i] & 0x80)))
			mix_table(t[i] & 0x000FFFFFFFFFF000ULL, level - 1);
}

/* 3: with the whole window; 1: with holes in it. */
static int digest(void)
{
	UINT64 i;

	hash = 0xCBF29CE484222325ULL;
	if (!start()) {
		mix(failed_print ? failed_print : "", failed_print ?
			    strlen(failed_print) : 0);
		return 0;
	}
	CHECK(cpu.rdi == (UINT64)&g_boot_info, "boot_info not passed");
	cpu.rdi = 0; /* not at the same place in both programs */
	mix(&cpu, sizeof(cpu));
	mix_table(cpu.cr3, 4);
	/* up to the fields that are new */
	mix(&g_boot_info, 16136);
	walk(0xFFFFFFFF80000000, 0xFFFF880000000000,
	     g_boot_info.direct_map_bytes, 0);
	for (i = 0; i < WINDOW / PG; i++)
		if (image_page[i]) {
			if (i * PG < k_filesz + PG)
				mix_words((UINT64 *)image_page[i], 512);
			else if (looked_at(image_page[i]))
				mix_words((UINT64 *)image_page[i], 1);
		}
	return pages.image == WINDOW / PG ? 3 : 1;
}

static void digests(UINT64 first, UINT64 count)
{
	UINT64 id;
	int r;

	for (id = first; id < first + count; id++) {
		power_on(id, 0, 0);
		/* old kernels, and new ones that are told not to */
		run.kaslr = (int)(id & 1);
		run.nokaslr = run.kaslr;
		make_kernel(run.kaslr, (UINT32)rnd_below(256));
		/* above 4 GB the trampoline is placed differently now */
		if (run.above)
			run.above = 0;
		r = digest();
		printf("%llu %d %016llx\n", LL(id), r, LL(hash));
	}
}

/* Memory for the image's window and the page-table pool, and a few pages: with
 * both taken nothing would be left for the rest of the start. */
static void tighten(UINT64 more)
{
	UINT64 end = (80 + 128 + 48 + more) * MB +
		     (kfile_size + PG - 1) / PG * PG;

	n_mem = 0;
	region_add(EfiBootServicesData, 0, 0x8000, RAM);
	region_add(EfiConventionalMemory, 0x8000, 0x9000, RAM);
	region_add(EfiBootServicesData, 0x9000, 0x10000, RAM);
	region_add(EfiConventionalMemory, 0x10000, 0x10000 + 129 * PG, RAM);
	region_add(EfiReservedMemoryType, 0x10000 + 129 * PG, 80 * MB, RAM);
	region_add(EfiConventionalMemory, 80 * MB, end, RAM);
	region_add(EfiLoaderCode, SELF, SELF + SELF_BYTES, RAM);
	run.ram_end = end;
	run.roomy = run.above = run.bottom = run.fixed_fails = 0;
}
#define TIGHT 9000 /* the numbers of these machines */

/* ---- with randomisation -------------------------------------------------------------------- */

#ifdef OLD_LOADER
/* Which machines the old loader could start at all. */
static void outcomes(UINT64 first, UINT64 count)
{
	UINT64 id;

	for (id = first; id < first + count; id++) {
		power_on(id, 1, 0xff);
		make_kernel(1, 0xff);
		if (id >= TIGHT)
			tighten(id - TIGHT);
		printf("%llu %d\n", LL(id), digest() == 3);
	}
}
#else
static struct {
	UINT32 booted, stopped, flag[8], entropy, two_slots, off;
	UINT64 large_ram;
} sum;

static int good_entropy(void)
{
	return (run.kaslr && !run.nokaslr && run.rng == 1) ||
	       run.cpu_seed == 1 || run.cpu_rand == 1;
}

static void in_one_piece(UINT64 at, UINT64 bytes, UINT32 type, const char *what)
{
	struct region *r = region_of(at);

	CHECK(r && r->owner && r->type == type && r->start == at &&
	      r->pages * PG == bytes,
	      "%s at %#llx is not an allocation of its own", what, LL(at));
}

static void check_start(void)
{
	const boot_info_t *b = &g_boot_info;
	UINT32 f = b->kaslr_flags, want = run.want, i;
	int on = run.kaslr && !run.nokaslr;
	UINT64 iv = b->image_virt, delta[6], c, fb_pages;

	/* what boot_info says */
	CHECK(cpu.rdi == (UINT64)b, "boot_info not passed");
	CHECK(interrupts_off, "interrupts on under the new page tables");
	interrupts_off = 0;
	CHECK(b->kaslr_magic == 0x52534C414B534F4CULL && b->kaslr_size == 184,
	      "no block for the kernel");
	CHECK(!!(f & (1u << 31)) == !!run.nokaslr, "bit 31");
	CHECK(!!(f & (1u << 30)) == good_entropy(), "bit 30 is %d, not %d",
	      !!(f & (1u << 30)), good_entropy());
	f &= 0xff;
	CHECK(on ? !(f & ~want) : !f, "did %#x, allowed %#x", f, want);
	if (!run.cpu_nx || run.cpu_nx == 2) {
		CHECK(!(f & 128), "no-execute without the processor");
		want &= ~128u;
	}
	if (on && run.roomy && !run.fail_kind && !run.fixed_fails)
		CHECK(f == want, "did only %#x of %#x", f, want);
	if (on && !run.fail_kind)
		CHECK((f & (1 | 4 | 8 | 16 | 128)) ==
			      (want & (1 | 4 | 8 | 16 | 128)),
		      "did only %#x of %#x", f, want);
	CHECK(!!b->pt_pool_phys == !!(f & 64), "pool and its flag");
	CHECK(!memcmp(b->kernel_build_id, kfile + k_offset + k_filesz - 24, 20) ||
		      !run.id, "build ID");
	for (c = i = 0; i < 64; i++)
		c += !b->seed[i];
	CHECK(c < 12, "seed has %llu zeros", LL(c));
	CHECK(memcmp(b->seed, b->seed + 32, 32), "seed repeats");
	for (UINTN i = 0; i < sizeof(g_kaslr.seed); i++)
		CHECK(!g_kaslr.seed[i], "the loader keeps the seed");

	/* the places */
	CHECK(!(iv % (2 * MB)) && iv >= 0xFFFFFFFF80000000 &&
		      iv + WINDOW <= 0xFFFFFFFFC0000000 &&
		      b->image_bytes == WINDOW,
	      "image at %#llx", LL(iv));
	CHECK((f & 1) || iv == 0xFFFFFFFF80000000, "image moved");
	CHECK((f & 4) || b->physmap_base == 0xFFFF880000000000, "direct map moved");
	CHECK((f & 8) || b->vmalloc_base == 0xFFFFC90000000000, "vmalloc moved");
	CHECK((f & 16) || b->pageref_base == 0xFFFFEA0000000000, "page array moved");
	CHECK(b->physmap_base + b->direct_map_bytes < b->vmalloc_base &&
		      b->vmalloc_base + b->vmalloc_bytes < b->pageref_base &&
		      b->pageref_base + b->pageref_bytes < 0xFFFFFC0000000000,
	      "regions overlap");
	CHECK(run.fail_kind || /* then 16 GB, as before */
		      b->direct_map_bytes >= (run.ram_end < 512 * GB ? run.ram_end :
							       512 * GB),
	      "direct map too small");
	if (f & (2 | 32)) {
		CHECK(!(b->image_phys % (2 * MB)) && b->image_phys >= 32 * MB &&
			      b->image_phys + WINDOW <= 4 * GB,
		      "image at physical %#llx", LL(b->image_phys));
		CHECK((f & 64) || b->image_phys >= 80 * MB,
		      "image where the kernel puts its page tables");
		in_one_piece(b->image_phys, WINDOW, EfiLoaderCode, "image");
	}
	if (f & 64) {
		CHECK(b->pt_pool_bytes == 48 * MB &&
			      !(b->pt_pool_phys % (2 * MB)) &&
			      b->pt_pool_phys >= 32 * MB &&
			      b->pt_pool_phys + 48 * MB <= 4 * GB, "pool");
		in_one_piece(b->pt_pool_phys, 48 * MB, EfiLoaderData, "pool");
	}

	/* the processor at the jump */
	CHECK(cpu.rip == iv + k_entry, "entered at %#llx, not %#llx",
	      LL(cpu.rip), LL(iv + k_entry));
	CHECK(cpu.efer == (f & 128 ? 0xD01ULL : 0x501ULL) &&
		      cpu.efer_at_load == cpu.efer, "EFER %#llx", LL(cpu.efer));
	CHECK(cpu.cr4 == 0x6e8 && cpu.cr4_at_load == cpu.cr4, "CR4");
	CHECK(cpu.tramp < 4 * GB, "trampoline above the identity map");

	/* the page tables */
	walk(iv, b->physmap_base, b->direct_map_bytes, !!(f & 128));
	CHECK(pages.identity == 2048, "%llu identity pages", LL(pages.identity));
	CHECK(pages.physmap == b->direct_map_bytes / (2 * MB),
	      "%llu pages of direct map", LL(pages.physmap));
	c = run.fb ? ((run.fb + run.fb_size + 2 * MB - 1) & ~(2 * MB - 1)) : 0;
	fb_pages = c > 4 * GB ? (c - (run.fb > 4 * GB ? run.fb & ~(2 * MB - 1) :
							4 * GB)) / (2 * MB) : 0;
	CHECK(pages.fb == fb_pages, "%llu framebuffer pages, not %llu",
	      LL(pages.fb), LL(fb_pages));
	if (!run.fail_kind || (f & (2 | 32)))
		CHECK(pages.image == WINDOW / PG || !run.roomy,
		      "%llu pages of image", LL(pages.image));
	CHECK(pages.image_large == (f & 32 ? 64 : 0), "%llu large pages",
	      LL(pages.image_large));

	/* the image */
	delta[0] = delta[1] = delta[2] = iv - k_link[0];
	delta[3] = b->physmap_base - k_link[3];
	delta[4] = b->vmalloc_base - k_link[4];
	delta[5] = b->pageref_base - k_link[5];
	expect_image(delta);
	for (c = 0; c < WINDOW / PG; c++) {
		UINT64 p = image_page[c], v = c * PG, n;

		if (!p)
			continue;
		CHECK(region_of(p) && region_of(p)->owner &&
			      region_of(p)->type != EfiConventionalMemory &&
			      region_of(p) != region_of(g_pml4_addr) &&
			      region_of(p) != region_of(cpu.tramp),
		      "image page %#llx is not its own", LL(p));
		if (f & (2 | 32))
			CHECK(p == b->image_phys + v, "image not in one piece");
		if (v < k_filesz) {
			n = k_filesz - v < PG ? k_filesz - v : PG;
			CHECK(!memcmp((void *)p, expect + v, n),
			      "image differs at %#llx", LL(v));
			for (; n < PG && (v + n < k_memsz || (f & (2 | 32))); n++)
				CHECK(!((UINT8 *)p)[n], "bss not clear");
		} else if (v + PG <= k_memsz || v >= k_memsz ||
			   (f & (2 | 32))) {
			/* (the end of the last page of bss is not cleared
			 * without a window; the kernel does not use it) */
			if (looked_at(p) || (v >= k_memsz && v < k_memsz + PG) || v == WINDOW - PG)
				CHECK(!*(UINT64 *)p && !*(UINT64 *)(p + PG - 8),
				      "not clear at %#llx", LL(v));
			n = dirt(p & ~0x3ffffULL);
			if ((n & ~(PG - 1)) == p && (n & (PG - 1)) <= PG - 8)
				CHECK(!*(UINT64 *)n, "not clear at %#llx", LL(v));
		}
	}
	free(expect);
	CHECK(run.roomy || image_page[0], "no image");

	sum.booted++;
	for (i = 0; i < 8; i++)
		sum.flag[i] += f >> i & 1;
	sum.entropy += good_entropy();
	sum.off += !on;
	sum.two_slots += (b->physmap_base >> 39) !=
			 ((b->physmap_base + b->direct_map_bytes - 1) >> 39);
	sum.large_ram += b->direct_map_bytes >= 256 * GB;
}

/* What the loader cannot do without, now as before. */
static int may_stop(void)
{
	static const char *const why[] = {
		"ERROR: Could not allocate memory map",
		"ERROR: Could not get memory map",
		"ERROR: Could not get the final memory map",
		"ERROR: Could not exit boot services",
		"ERROR: Unexpected error getting memory map size",
		/* its second and last try, below 27 MB */
		"Failed to initialize page tables",
	};
	UINT32 i;

	for (i = 0; i < sizeof(why) / sizeof(why[0]) && failed_print; i++)
		if (strstr(failed_print, why[i]))
			return 1;
	return 0;
}

static UINT32 some_flags(void)
{
	return rnd_below(3) ? 0xff : (UINT32)rnd_below(256);
}

static void checks(UINT64 first, UINT64 count)
{
	UINT64 id;
	int up;

	for (id = first; id < first + count; id++) {
		power_on(id, 1, 0xff);
		run.nokaslr = !rnd_below(16);
		run.typed = run.nokaslr ? (id & 1 ? "xS" : NULL) :
					  (id & 1 ? "ab\r" : NULL);
		run.want = some_flags();
		if (rnd_below(16))
			make_kernel(1, run.want);
		else {
			run.kaslr = run.nokaslr = 0;
			run.typed = NULL;
			make_kernel(0, 0);
		}
		up = start();
		if (up)
			check_start();
		else
			sum.stopped++;
		/* A firmware that hands out memory from below puts a kernel
		 * without a window where the page tables have to go: that
		 * stops the old loader as well. */
		CHECK(up || !run.roomy ||
			      (run.bottom && !g_kaslr.image_phys &&
			       failed_print &&
			       strstr(failed_print, "initialize page tables")),
		      "did not start: %s", failed_print ? failed_print : "");
	}
}

/* The same machines as the old loader's list: 1 when it starts. */
static void outcomes(UINT64 first, UINT64 count)
{
	UINT64 id;
	int up;

	for (id = first; id < first + count; id++) {
		power_on(id, 1, 0xff);
		make_kernel(1, 0xff);
		if (id >= TIGHT)
			tighten(id - TIGHT);
		run.want = 0xff;
		run.nokaslr = 0;
		up = start();
		if (up) {
			check_start();
			up = pages.image == WINDOW / PG;
		}
		printf("%llu %d\n", LL(id), up);
	}
}

/* Each call of the firmware fails once. */
static void failures(UINT64 first, UINT64 count)
{
	UINT64 id, runs = 0, stopped = 0;
	int kind, nth, up;

	for (id = first; count; id++) {
		/* where there is no memory anyway a failure shows nothing */
		power_on(id, 1, 0xff);
		if (!run.roomy)
			continue;
		count--;
		for (kind = K_PAGES; kind < K_KINDS; kind++)
			for (nth = 1;; nth++) {
				power_on(id, 1, 0xff);
				run.nokaslr = 0;
				run.want = 0xff;
				run.fail_kind = kind;
				run.fail_at = nth;
				make_kernel(1, 0xff);
				up = start();
				runs++;
				if (up)
					check_start();
				else
					stopped++;
				CHECK(up || may_stop(),
				      "call %d of kind %d failed: %s", nth, kind,
				      failed_print ? failed_print : "");
				if (calls[kind] < nth)
					break;
				/* thousands of single pages without a window */
				if (nth > 40)
					nth += 1997;
			}
	}
	printf("  %llu starts with one failure each, %llu stopped where the old loader stops too\n",
	       LL(runs), LL(stopped));
}

/* kaslr_plan() alone, many times on the same machine. */
static void evenness(void)
{
	enum { ROUNDS = 20000 };
	static UINT32 phys[2048], virt[449];
	UINT64 i, n = 0, slots = 0, total;
	double want, x = 0, xv = 0;
	kaslr_t k;

	places_only = 1;
	power_on(1, 1, 0xff);
	n_mem = 0;
	region_add(EfiConventionalMemory, 0x100000, 0x100000 + 15 * MB, RAM);
	region_add(EfiReservedMemoryType, 16 * MB, 32 * MB + PG, RAM);
	region_add(EfiConventionalMemory, 32 * MB + PG, 300 * MB, RAM);
	region_add(EfiReservedMemoryType, 300 * MB, 300 * MB + PG, RAM);
	region_add(EfiConventionalMemory, 300 * MB + PG, 400 * MB + 3 * PG, RAM);
	region_add(EfiBootServicesData, 400 * MB + 3 * PG, 401 * MB, RAM);
	region_add(EfiConventionalMemory, 401 * MB, 701 * MB, RAM);
	region_add(EfiLoaderCode, SELF, SELF + SELF_BYTES, RAM);
	run.fixed_fails = 0;
	run.above = run.bottom = 0;
	run.nokaslr = 0;
	run.rng = 1;
	run.cpu_nx = 1;
	make_kernel(1, 0xff);
	BS = ST->BootServices;
	RT = ST->RuntimeServices;
	/* pool: the highest place, 652..700 MB; image: what is left */
	total = (300 - 34 - 128) / 2 + 1 + (652 - 402 - 128) / 2 + 1;
	for (i = 0; i < ROUNDS; i++) {
		kaslr_plan(&k, kfile, kfile_size, 16 * GB, FALSE);
		CHECK(k.pt_pool_phys == 652 * MB, "pool at %#llx",
		      LL(k.pt_pool_phys));
		CHECK(k.image_phys, "no place");
		phys[k.image_phys / (2 * MB)]++;
		virt[(k.image_virt - 0xFFFFFFFF80000000) / (2 * MB)]++;
		give_back(k.image_phys);
		give_back(k.pt_pool_phys);
		if (bad)
			return;
	}
	want = (double)ROUNDS / (double)total;
	for (i = 0; i < 2048; i++) {
		if (!phys[i])
			continue;
		slots++;
		n += phys[i];
		x += (phys[i] - want) * (phys[i] - want) / want;
	}
	for (i = 0; i < 449; i++) {
		want = ROUNDS / 449.0;
		xv += (virt[i] - want) * (virt[i] - want) / want;
	}
	CHECK(slots == total && n == ROUNDS, "%llu places used, %llu there are",
	      LL(slots), LL(total));
	/* mean + 5 deviations of a chi-square */
	CHECK(x < 130 + 5 * 17 && xv < 448 + 5 * 30,
	      "not even: chi-square %.0f and %.0f", x, xv);
	printf("  %llu physical places, chi-square %.0f; 449 virtual, %.0f\n",
	       LL(total), x, xv);
}

/* A kernel that takes no page-table pool from the loader puts its own at
 * 32 to 80 MB: the image is never there. */
static void no_pool(void)
{
	UINT64 i, low = ~0ULL;
	kaslr_t k;

	make_kernel(1, 0xff & ~64u);
	for (i = 0; i < 3000 && !bad; i++) {
		kaslr_plan(&k, kfile, kfile_size, 16 * GB, FALSE);
		CHECK(k.image_phys >= 80 * MB && !k.pt_pool_phys,
		      "image at %#llx", LL(k.image_phys));
		if (k.image_phys < low)
			low = k.image_phys;
		give_back(k.image_phys);
	}
	CHECK(low == 80 * MB, "lowest place %#llx", LL(low));
}

/* The finished kernel. */
static void real(const char *path, UINT64 count)
{
	const UINT32 *h = NULL;
	UINT64 id, i;
	kaslr_file_t f;
	UINT32 c;

	kfile = read_file(path, &kfile_size);
	kaslr_file(&f, kfile, kfile_size);
	if (!f.table) {
		printf("  %s has no table\n", path);
		exit(1);
	}
	h = (const UINT32 *)f.table;
	k_offset = f.load_offset;
	k_filesz = f.load_filesz;
	k_memsz = f.load_memsz;
	k_entry = *(UINT64 *)(kfile + 24) - 0xFFFFFFFF80000000;
	for (c = 0; c < 6; c++) {
		k_count[c] = h[22 + 2 * c];
		k_list[c] = (UINT32 *)(f.table + h[23 + 2 * c]);
	}
	for (i = id = 0; i < count; id++) {
		power_on(id, 1, 0xff);
		if (!run.roomy)
			continue;
		i++;
		run.id = 0; /* the build ID is somewhere else in this file */
		run.nokaslr = i % 5 == 0;
		run.want = i % 7 ? 0xff : h[4];
		((UINT32 *)f.table)[4] = run.want;
		CHECK(start(), "did not start: %s",
		      failed_print ? failed_print : "");
		if (bad)
			return;
		check_start();
		CHECK(!memcmp(g_boot_info.kernel_build_id, f.build_id, 20),
		      "build ID");
	}
	printf("  %llu starts of %s\n", LL(count), path);
}
#endif

int main(int argc, char **argv)
{
	static UINT8 other_stack[65536];
	stack_t ss = { .ss_sp = other_stack, .ss_size = sizeof(other_stack) };
	struct sigaction sa;
	UINT64 first = argc > 2 ? strtoull(argv[2], NULL, 10) : 0;
	UINT64 count = argc > 3 ? strtoull(argv[3], NULL, 10) : 0;

	sigaltstack(&ss, NULL);
	memset(&sa, 0, sizeof(sa));
	sa.sa_sigaction = on_fault;
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK;
	sigaction(SIGSEGV, &sa, NULL);
	sigaction(SIGBUS, &sa, NULL);
	image_page = calloc(WINDOW / PG, 8);
	if (argc < 2)
		return 2;
	if (!strcmp(argv[1], "digest")) {
		digests(first, count);
	} else if (!strcmp(argv[1], "outcome")) {
		outcomes(first, count);
#ifndef OLD_LOADER
	} else if (!strcmp(argv[1], "check")) {
		checks(first, count);
		printf("  %u started, %u had no memory for it; image virtual %u physical %u, regions %u %u %u, 2 MB pages %u, pool %u, no-execute %u; good entropy %u, off %u, over two slots %u, 256 GB and more %llu\n",
		       sum.booted, sum.stopped, sum.flag[0], sum.flag[1],
		       sum.flag[2], sum.flag[3], sum.flag[4], sum.flag[5],
		       sum.flag[6], sum.flag[7], sum.entropy, sum.off,
		       sum.two_slots, LL(sum.large_ram));
	} else if (!strcmp(argv[1], "fail")) {
		failures(first, count);
	} else if (!strcmp(argv[1], "even")) {
		evenness();
		no_pool();
	} else if (!strcmp(argv[1], "real") && argc > 3) {
		real(argv[2], count);
#endif
	} else {
		return 2;
	}
	return bad != 0;
}
