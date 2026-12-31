// LikeOS - ChaCha20-based CSPRNG with Entropy Pool
//
// Implements:
//   - ChaCha20 block cipher (RFC 7539)
//   - Entropy pool with mixing from timer jitter, interrupts, devices
//   - /dev/random (blocking) and /dev/urandom (non-blocking) support
//   - SipHash-2-4 for TCP ISN generation (RFC 6528)
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/dev/rand/random.h>
#include <kernel/dev/rand/hwrand.h>
#include <kernel/io/pointer.h>
#include <kernel/ke/timer.h>
#include <kernel/io/console.h>
#include <kernel/ke/sched.h> // spinlock_t
#include <kernel/uapi/bug.h>
#include <kernel/ke/syscall.h>
#include <kernel/mm/memory.h>
#include <kernel/fs/icache.h>
#include <kernel/ke/uaccess.h>

// ============================================================================
// ChaCha20 Core (RFC 7539)
// ============================================================================

// ChaCha20 state: 16 x 32-bit words
// Layout: constants[4] | key[8] | counter[1] | nonce[3]

static inline uint32_t rotl32(uint32_t x, int n)
{
	return (x << n) | (x >> (32 - n));
}

#define CHACHA_QR(a, b, c, d)      \
	do {                       \
		a += b;            \
		d ^= a;            \
		d = rotl32(d, 16); \
		c += d;            \
		b ^= c;            \
		b = rotl32(b, 12); \
		a += b;            \
		d ^= a;            \
		d = rotl32(d, 8);  \
		c += d;            \
		b ^= c;            \
		b = rotl32(b, 7);  \
	} while (0)

static void chacha20_block(const uint32_t input[16], uint32_t output[16])
{
	uint32_t x[16];
	for (int i = 0; i < 16; i++)
		x[i] = input[i];

	// 20 rounds = 10 double-rounds
	for (int i = 0; i < 10; i++) {
		// Column rounds
		CHACHA_QR(x[0], x[4], x[8], x[12]);
		CHACHA_QR(x[1], x[5], x[9], x[13]);
		CHACHA_QR(x[2], x[6], x[10], x[14]);
		CHACHA_QR(x[3], x[7], x[11], x[15]);
		// Diagonal rounds
		CHACHA_QR(x[0], x[5], x[10], x[15]);
		CHACHA_QR(x[1], x[6], x[11], x[12]);
		CHACHA_QR(x[2], x[7], x[8], x[13]);
		CHACHA_QR(x[3], x[4], x[9], x[14]);
	}

	for (int i = 0; i < 16; i++)
		output[i] = x[i] + input[i];
}

// ============================================================================
// Entropy Pool
// ============================================================================

// "expand 32-byte k" as 4 little-endian uint32_t
#define CHACHA_CONST0 0x61707865
#define CHACHA_CONST1 0x3320646e
#define CHACHA_CONST2 0x79622d32
#define CHACHA_CONST3 0x6b206574

typedef struct {
	uint32_t key[8]; // 256-bit key
	uint64_t counter; // Block counter
	uint32_t nonce[3]; // 96-bit nonce
	int entropy_bits; // Estimated entropy collected
	int seeded; // Has been initially seeded
	uint64_t last_tsc; // Last TSC value for jitter measurement
	uint64_t reseed_count; // Number of reseeds
	unsigned mix_pos; // Where in the key the next input is mixed in
	spinlock_t lock;
} entropy_pool_t;

static entropy_pool_t g_pool = { .lock = SPINLOCK_INIT("entropy") };

// Read TSC (Time Stamp Counter)
static inline uint64_t rdtsc(void)
{
	uint32_t lo, hi;
	__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
	return ((uint64_t)hi << 32) | lo;
}

// Mix data into entropy pool by XOR-folding into key, each input behind the
// one before
static void pool_mix(const uint8_t *data, size_t len)
{
	uint8_t *key_bytes = (uint8_t *)g_pool.key;
	for (size_t i = 0; i < len; i++) {
		key_bytes[g_pool.mix_pos++ % 32] ^= data[i];
	}
}

// Re-key the pool: generate a new key from current state using ChaCha20
static void pool_rekey(void)
{
	uint32_t state[16];
	state[0] = CHACHA_CONST0;
	state[1] = CHACHA_CONST1;
	state[2] = CHACHA_CONST2;
	state[3] = CHACHA_CONST3;
	for (int i = 0; i < 8; i++)
		state[4 + i] = g_pool.key[i];
	state[12] = (uint32_t)g_pool.counter;
	state[13] = g_pool.nonce[0];
	state[14] = g_pool.nonce[1];
	state[15] = g_pool.nonce[2];

	uint32_t output[16];
	chacha20_block(state, output);

	// Use first 8 words as new key, next 3 as new nonce
	for (int i = 0; i < 8; i++)
		g_pool.key[i] = output[i];
	for (int i = 0; i < 3; i++)
		g_pool.nonce[i] = output[8 + i];
	g_pool.counter++;
	g_pool.reseed_count++;
}

// Take in data that is worth more than a sample: 32 bytes at a time, with the
// key replaced after each, so that no part of it can cancel another
static void pool_absorb(const uint8_t *data, size_t len)
{
	uint8_t *key_bytes = (uint8_t *)g_pool.key;

	while (len) {
		size_t n = len < 32 ? len : 32;

		for (size_t i = 0; i < n; i++)
			key_bytes[i] ^= data[i];
		pool_rekey();
		data += n;
		len -= n;
	}
}

// Generate random bytes from the pool
static void pool_generate(uint8_t *buf, size_t len)
{
	uint32_t state[16];
	state[0] = CHACHA_CONST0;
	state[1] = CHACHA_CONST1;
	state[2] = CHACHA_CONST2;
	state[3] = CHACHA_CONST3;
	for (int i = 0; i < 8; i++)
		state[4 + i] = g_pool.key[i];
	state[13] = g_pool.nonce[0];
	state[14] = g_pool.nonce[1];
	state[15] = g_pool.nonce[2];

	size_t offset = 0;
	while (offset < len) {
		state[12] = (uint32_t)(g_pool.counter++);
		uint32_t output[16];
		chacha20_block(state, output);

		size_t chunk = len - offset;
		if (chunk > 64)
			chunk = 64;
		uint8_t *out_bytes = (uint8_t *)output;
		for (size_t i = 0; i < chunk; i++)
			buf[offset + i] = out_bytes[i];
		offset += chunk;
	}

	// Forward secrecy: re-key after generation
	pool_rekey();
}

// ============================================================================
// Public API
// ============================================================================

void random_add_seed(const void *data, size_t len, unsigned bits)
{
	uint64_t flags;

	spin_lock_irqsave(&g_pool.lock, &flags);
	pool_absorb((const uint8_t *)data, len);
	g_pool.entropy_bits += (int)(bits > 4096 ? 4096 : bits);
	if (g_pool.entropy_bits > 4096)
		g_pool.entropy_bits = 4096;
	spin_unlock_irqrestore(&g_pool.lock, flags);
}

/* How often an instruction that has nothing to give is asked again. */
#define HW_RANDOM_RETRIES 100
#define HW_RANDOM_WORDS 8

/* HW_RANDOM_WORDS words from the processor.  False when it cannot, or when
 * what it gives is not random: 0, all ones, or the same value twice in a row
 * do not come up by chance. */
static bool hw_random_words(enum hw_random which, uint64_t *w)
{
	if (!hw_random_present(which))
		return false;
	for (int i = 0; i < HW_RANDOM_WORDS; i++) {
		int tries = 0;

		while (!hw_random_try(which, &w[i])) {
			if (++tries >= HW_RANDOM_RETRIES)
				return false;
			__asm__ volatile("pause");
		}
		if (w[i] == 0 || w[i] == ~0ULL || (i && w[i] == w[i - 1]))
			return false;
	}
	return true;
}

void random_init(void)
{
	uint64_t w[HW_RANDOM_WORDS];
	const char *from = "timing only";

	if (g_pool.seeded)
		return;

	/* Timing first.  It is worth something, but nobody knows how much, so
	 * nothing is counted for it: a machine without the instructions below
	 * starts all the same, and /dev/random waits for the interrupts. */
	for (int round = 0; round < 16; round++) {
		for (int i = 0; i < HW_RANDOM_WORDS; i++)
			w[i] = hw_jitter_sample();
		random_add_seed(w, sizeof(w), 0);
	}
	if (hw_random_words(HW_RDSEED, w)) {
		random_add_seed(w, sizeof(w), 256);
		from = "RDSEED";
	} else if (hw_random_words(HW_RDRAND, w)) {
		random_add_seed(w, sizeof(w), 256);
		from = "RDRAND";
	}
	for (int i = 0; i < HW_RANDOM_WORDS; i++)
		__atomic_store_n(&w[i], 0, __ATOMIC_RELAXED);

	g_pool.last_tsc = rdtsc();
	__atomic_store_n(&g_pool.seeded, 1, __ATOMIC_RELEASE);

	pointer_hash_init(); /* %p */

	kprintf("RANDOM: ChaCha20 CSPRNG initialized (%s)\n", from);
}

void random_add_entropy(const void *data, size_t len)
{
	uint64_t flags;
	spin_lock_irqsave(&g_pool.lock, &flags);

	pool_mix((const uint8_t *)data, len);

	// Also mix in current TSC for additional jitter
	uint64_t tsc = rdtsc();
	pool_mix((const uint8_t *)&tsc, sizeof(tsc));

	// Estimate: 1 bit of entropy per byte of input (conservative)
	g_pool.entropy_bits += (int)len;
	if (g_pool.entropy_bits > 4096)
		g_pool.entropy_bits = 4096;

	// Re-key periodically
	if (g_pool.entropy_bits >= 256) {
		pool_rekey();
	}

	spin_unlock_irqrestore(&g_pool.lock, flags);
}

void entropy_add_timer_jitter(void)
{
	uint64_t tsc = rdtsc();
	uint64_t delta = tsc - g_pool.last_tsc;
	g_pool.last_tsc = tsc;

	// The lower bits of TSC delta contain jitter from interrupt timing
	uint64_t flags;
	spin_lock_irqsave(&g_pool.lock, &flags);

	pool_mix((const uint8_t *)&delta, sizeof(delta));

	// Conservative: 1 bit per timer jitter sample
	g_pool.entropy_bits++;
	if (g_pool.entropy_bits > 4096)
		g_pool.entropy_bits = 4096;

	spin_unlock_irqrestore(&g_pool.lock, flags);
}

void entropy_add_interrupt_timing(uint64_t extra)
{
	uint64_t tsc = rdtsc();
	uint64_t combined[2] = { tsc, extra };

	uint64_t flags;
	spin_lock_irqsave(&g_pool.lock, &flags);

	pool_mix((const uint8_t *)combined, sizeof(combined));
	g_pool.entropy_bits += 2;
	if (g_pool.entropy_bits > 4096)
		g_pool.entropy_bits = 4096;

	spin_unlock_irqrestore(&g_pool.lock, flags);
}

int random_get_bytes(void *buf, size_t len, int blocking)
{
	if (!buf || len == 0)
		return 0;
	/* blocking path waits with IRQs enabled (unlocks + pause); not safe
     * to call with IRQs disabled when blocking is requested. */
	if (blocking)
		might_sleep();

	uint64_t flags;
	spin_lock_irqsave(&g_pool.lock, &flags);

	if (blocking) {
		// /dev/random behavior: wait for sufficient entropy
		// In practice we spin-wait (with unlock/relock) until entropy available
		while (g_pool.entropy_bits < (int)(len * 8) &&
		       g_pool.entropy_bits < 256) {
			spin_unlock_irqrestore(&g_pool.lock, flags);
			// Yield to allow entropy collection
			__asm__ volatile("pause");
			spin_lock_irqsave(&g_pool.lock, &flags);
		}
	}

	if (!g_pool.seeded) {
		// Not yet seeded — shouldn't happen after random_init, but be safe
		spin_unlock_irqrestore(&g_pool.lock, flags);
		return -1;
	}

	pool_generate((uint8_t *)buf, len);

	// Deplete entropy estimate for blocking mode
	if (blocking) {
		g_pool.entropy_bits -= (int)(len * 8);
		if (g_pool.entropy_bits < 0)
			g_pool.entropy_bits = 0;
	}

	spin_unlock_irqrestore(&g_pool.lock, flags);
	return (int)len;
}

uint32_t random_u32(void)
{
	uint32_t val;
	random_get_bytes(&val, sizeof(val), 0);
	return val;
}

uint64_t random_u64(void)
{
	uint64_t val;
	random_get_bytes(&val, sizeof(val), 0);
	return val;
}

// ============================================================================
// SipHash-2-4 — Keyed hash for TCP ISN generation
// Reference: https://131002.net/siphash/
// ============================================================================

static inline uint64_t sip_rotl(uint64_t x, int b)
{
	return (x << b) | (x >> (64 - b));
}

#define SIPROUND                       \
	do {                           \
		v0 += v1;              \
		v1 = sip_rotl(v1, 13); \
		v1 ^= v0;              \
		v0 = sip_rotl(v0, 32); \
		v2 += v3;              \
		v3 = sip_rotl(v3, 16); \
		v3 ^= v2;              \
		v0 += v3;              \
		v3 = sip_rotl(v3, 21); \
		v3 ^= v0;              \
		v2 += v1;              \
		v1 = sip_rotl(v1, 17); \
		v1 ^= v2;              \
		v2 = sip_rotl(v2, 32); \
	} while (0)

uint64_t siphash_2_4(const uint8_t key[16], const void *data, size_t len)
{
	uint64_t k0 = 0, k1 = 0;
	for (int i = 0; i < 8; i++) {
		k0 |= (uint64_t)key[i] << (i * 8);
		k1 |= (uint64_t)key[8 + i] << (i * 8);
	}

	uint64_t v0 = k0 ^ 0x736f6d6570736575ULL;
	uint64_t v1 = k1 ^ 0x646f72616e646f6dULL;
	uint64_t v2 = k0 ^ 0x6c7967656e657261ULL;
	uint64_t v3 = k1 ^ 0x7465646279746573ULL;

	const uint8_t *p = (const uint8_t *)data;
	size_t left = len;

	// Process full 8-byte blocks
	while (left >= 8) {
		uint64_t m = 0;
		for (int i = 0; i < 8; i++)
			m |= (uint64_t)p[i] << (i * 8);
		v3 ^= m;
		SIPROUND;
		SIPROUND;
		v0 ^= m;
		p += 8;
		left -= 8;
	}

	// Last block with length byte
	uint64_t b = ((uint64_t)len) << 56;
	switch (left) {
	case 7:
		b |= (uint64_t)p[6] << 48;
		__attribute__((fallthrough));
	case 6:
		b |= (uint64_t)p[5] << 40;
		__attribute__((fallthrough));
	case 5:
		b |= (uint64_t)p[4] << 32;
		__attribute__((fallthrough));
	case 4:
		b |= (uint64_t)p[3] << 24;
		__attribute__((fallthrough));
	case 3:
		b |= (uint64_t)p[2] << 16;
		__attribute__((fallthrough));
	case 2:
		b |= (uint64_t)p[1] << 8;
		__attribute__((fallthrough));
	case 1:
		b |= (uint64_t)p[0];
		break;
	case 0:
		break;
	}
	v3 ^= b;
	SIPROUND;
	SIPROUND;
	v0 ^= b;

	// Finalization
	v2 ^= 0xff;
	SIPROUND;
	SIPROUND;
	SIPROUND;
	SIPROUND;

	return v0 ^ v1 ^ v2 ^ v3;
}

// ============================================================================
// Stack Canary Generator
// ============================================================================

// Generate a single stack-canary value.  Thread-safe; may be called before
// GS is live (marked __no_stack_protector).
//
// Priority:
//   1. ChaCha20 CSPRNG output (after random_init)
//   2. RDRAND (if CPUID leaf 1 ECX[30] set; avoids #UD on qemu64)
//   3. RDTSC + address-of-local for ASLR-derived entropy
//
// Result: low byte forced to 0x00 (NULL-byte canary convention — string
// overflows via strcpy/sprintf cannot reproduce a canary containing \0).
__no_stack_protector uint64_t generate_stack_canary(void)
{
	uint64_t canary = 0;

	/* Primary: ChaCha20 CSPRNG (available after random_init).
     * Caller must have GS valid when taking this path (APs do, BSP doesn't
     * reach here until after percpu_init which sets up GS first). */
	if (g_pool.seeded) {
		canary = random_u64();
		goto apply_mask;
	}

	/* Early-boot fallback: RDRAND with CPUID guard (avoids #UD). */
	{
		uint32_t ecx = 0;
		__asm__ volatile("cpuid" : "=c"(ecx) : "a"(1) : "ebx", "edx");
		if (ecx & (1U << 30)) {
			for (int i = 0; i < 10; i++) {
				uint8_t cf = 0;
				__asm__ volatile("rdrand %0\n\t"
						 "setc   %1\n\t"
						 : "=r"(canary), "=qm"(cf)
						 :
						 : "cc");
				if (cf)
					goto apply_mask;
			}
		}
	}

	/* RDRAND unavailable or transient failure — RDTSC + stack address. */
	{
		uint32_t lo, hi;
		__asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
		canary = ((uint64_t)hi << 32) ^ (uint64_t)lo;
		canary ^= (uint64_t)(uintptr_t)&canary; /* stack ASLR entropy */
	}

apply_mask:
	if (canary == 0 || canary == ~0ULL)
		canary ^= 0xDEADBEEFCAFEBABEULL;
	canary &= 0xFFFFFFFFFFFFFF00ULL; /* NULL-byte low byte */
	if (canary == 0)
		canary = 0xDEADBEEFCAFEBE00ULL;
	WARN_ON(canary ==
		0); /* generate_stack_canary returned zero - entropy source failed */
	WARN_ON(canary &
		0xFF); /* generate_stack_canary: low byte must be zero (NULL-byte terminator protection) */
	return canary;
}

int64_t sys_getrandom(uint64_t a1, uint64_t a2, uint64_t a3)
{
	void *buf = (void *)a1;
	size_t buflen = (size_t)a2;
	/* flags: GRND_NONBLOCK=0x1, GRND_RANDOM=0x2, GRND_INSECURE=0x4 */
	unsigned flags = (unsigned)a3;
	if (buflen == 0)
		return 0;
	if (!validate_user_ptr((uint64_t)buf, buflen))
		return -EFAULT;
	/* GRND_RANDOM(0x2) = blocking pool; default = urandom (non-blocking) */
	int blocking = (flags & 0x2) ? 1 : 0;
	/* Use a kernel-side staging buffer to keep SMAP integrity */
	uint8_t *kbuf = (uint8_t *)kalloc(buflen);
	if (!kbuf)
		return -ENOMEM;
	int n = random_get_bytes(kbuf, buflen, blocking);
	if (n < 0) {
		kfree(kbuf);
		return (blocking == 0) ? -EAGAIN : -EIO;
	}
	int cret = copy_to_user(buf, kbuf, (size_t)n);
	kfree(kbuf);
	if (cret < 0)
		return cret;
	return (int64_t)n;
}
