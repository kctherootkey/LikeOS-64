// LikeOS -- how the kernel prints pointers (see pointer.h)
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/dev/rand/random.h>
#include <kernel/io/pointer.h>
#include <kernel/ke/cred.h>
#include <kernel/ke/preempt.h>

static uint8_t hash_key[16];
static int hash_ready;

int g_kptr_restrict = 1;

void pointer_hash_init(void)
{
	if (__atomic_load_n(&hash_ready, __ATOMIC_ACQUIRE))
		return;
	random_get_bytes(hash_key, sizeof(hash_key), 0);
	__atomic_store_n(&hash_ready, 1, __ATOMIC_RELEASE);
}

/* 16 digits, as wide as any address. */
static void put_address(char *buf, uint64_t v)
{
	for (int i = 15; i >= 0; i--) {
		buf[i] = "0123456789abcdef"[v & 15];
		v >>= 4;
	}
	buf[16] = '\0';
}

static void put_text(char *buf, const char *text)
{
	while ((*buf++ = *text++))
		;
}

/* %pK, unless it is to be as %p */
static void restricted_text(char *buf, int restrict_to, uint64_t v)
{
	const cred_t *c;

	if (restrict_to == 1) {
		/* the process that happens to run here did not ask */
		if (in_interrupt()) {
			put_text(buf, "pK-error");
			return;
		}
		/* A set-uid program is not root for this: what it prints
		 * goes to the user who started it. */
		c = current_cred();
		if (!c || c->euid || c->uid || c->egid != c->gid)
			v = 0;
	} else {
		v = 0;
	}
	put_address(buf, v);
}

int pointer_text(char *buf, const char *ext, const void *ptr)
{
	uint64_t v = (uint64_t)ptr;

	switch (ext[0]) {
	case 'S':
		sprint_symbol(buf, v);
		return 1;
	case 's':
		sprint_symbol_no_offset(buf, v);
		return 1;
	case 'B':
		sprint_backtrace(buf, v);
		return 1;
	case 'x':
		put_address(buf, v);
		return 1;
	case 'K': {
		int level = __atomic_load_n(&g_kptr_restrict, __ATOMIC_RELAXED);

		if (level) {
			restricted_text(buf, level, v);
			return 1;
		}
		break;
	}
	default:
		break;
	}

	/* NULL and error numbers are not addresses, and it helps to see them. */
	if (!ptr)
		put_text(buf, "(null)");
	else if (v >= (uint64_t)-4095)
		put_address(buf, v);
	else if (!__atomic_load_n(&hash_ready, __ATOMIC_ACQUIRE))
		put_text(buf, "(____ptrval____)");
	else
		put_address(buf, (uint32_t)siphash_2_4(hash_key, &v,
						       sizeof(v)));
	return ext[0] == 'K';
}
