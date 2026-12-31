/*
 * Loads the finished kernel at any address, moved there by the boot loader's
 * own code.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
#include "../kaslr/pure.h"
#include "../../boot/kaslr.c"

static void cpuid(UINT32 leaf, UINT32 *a, UINT32 *b, UINT32 *c, UINT32 *d)
{
	(void)leaf;
	*a = *b = *c = *d = 0;
}
static int rdseed64(UINT64 *v) { *v = 0; return 0; }
static int rdrand64(UINT64 *v) { *v = 0; return 0; }
static UINT64 rdtsc64(void) { return 0; }

EFI_BOOT_SERVICES *BS;
EFI_RUNTIME_SERVICES *RT;
void bl_log(const char *s) { (void)s; }
UINTN Print(IN CONST CHAR16 *fmt, ...) { (void)fmt; return 0; }

static kaslr_file_t file;

UINT64 image_size(const char *path)
{
	UINT64 size;
	const UINT8 *data = read_file(path, &size);
	const char *wrong;

	kaslr_file(&file, data, size);
	wrong = file.table ? kaslr_table_check(&file) : "no relocation table";
	if (wrong) {
		printf("BROKEN: %s: %s\n", path, wrong);
		exit(3);
	}
	return file.load_memsz;
}

void image_load(const char *path, UINT8 *to, UINT64 base, UINT64 *bytes)
{
	kaslr_t k;

	(void)path;
	memcpy(to, file.file + file.load_offset, file.load_filesz);
	memset(&k, 0, sizeof(k));
	k.table = (const kaslr_table_t *)file.table;
	k.image_virt = base;
	k.physmap_base = 0x100000000000ULL; /* PHYSMAP, world.h */
	k.vmalloc_base = KASLR_VMALLOC_BASE;
	k.pageref_base = KASLR_PAGEREF_BASE;
	kaslr_relocate(to, &k);
	*bytes = file.load_memsz;
}
