/*
 * A kernel of a few functions with every kind of place the relocation table
 * knows (host/test-kreloc.sh).  Never run.
 *
 * Copyright (C) 2026 The LikeOS Project
 */
typedef unsigned long long u64;

#define BASE(name)                                                    \
	static inline u64 name##_base(void)                           \
	{                                                             \
		u64 v;                                                \
		__asm__("movabsq $__" #name "_base, %0" : "=r"(v));   \
		return v;                                             \
	}
BASE(physmap)
BASE(vmalloc)
BASE(pageref)

extern void fixed_function(void); /* absolute, outside of the image */
extern void missing_function(void) __attribute__((weak));
extern char fixed_number[]; /* absolute and small */
extern char kernel_end[], KERNEL_BASE[];

static int counter = 3;
static char room[4096 * 5];
int *const pointer = &counter;
static const char *const names[] = { "one", "two", "three", "wo" };
const char *const inside[] = { room + 5, room + sizeof(room), kernel_end,
			       KERNEL_BASE };

__asm__("	.data\n"
	"	.globl words\n"
	"words:	.byte 1\n"
	"	.quad __physmap_base + 0x123456789\n"
	"	.quad __vmalloc_base\n"
	"	.byte 2\n"
	"	.quad __pageref_base + 64\n"
	"	.quad words + 1\n"
	"	.quad fixed_number\n"
	"	.quad words - .\n"
	"	.long words - .\n"
	"	.section __bug_table, \"aw\"\n"
	"	.long words - ., jump - .\n"
	"	.text\n"
	"jump:	jmp *table(,%rax,8)\n"
	"	.section .rodata\n"
	"table:	.quad jump, jump + 2\n"
	"	.text\n");

__attribute__((noinline)) int pick(int n)
{
	switch (n) {
	case 1: return counter;
	case 2: return counter * 7;
	case 3: fixed_function(); return 1;
	case 4: return names[n & 3][1];
	case 5: return room[n];
	case 6: return (int)(u64)fixed_number;
	case 7: return n + 3;
	}
	return 0;
}

__attribute__((noinline)) u64 to_virt(u64 phys)
{
	return phys + physmap_base();
}

void kernel_main(void *info)
{
	u64 sum = to_virt((u64)info) + vmalloc_base() + pageref_base();
	u64 i;

	if (missing_function)
		missing_function();
	for (i = 0; i < sum; i++)
		room[i % sizeof(room)] = (char)(pick((int)i) + *pointer +
						names[i & 3][0]);
	__asm__ volatile("" : : "r"(physmap_base() + 0x1000), "r"(inside[i & 3]));
}
