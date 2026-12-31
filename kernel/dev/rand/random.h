// LikeOS - Cryptographically Secure Random Number Generator
// ChaCha20-based CSPRNG with entropy pool
//
// Copyright (C) 2026 The LikeOS Project

#ifndef _KERNEL_RANDOM_H_
#define _KERNEL_RANDOM_H_

#include <kernel/uapi/types.h>

// Initialize the CSPRNG: from the processor's random numbers and from timing.
// Once, early in boot, as soon as the per-CPU area is there.
void random_init(void);

// Take in a seed from elsewhere (the firmware, the boot loader), of which
// `bits' bits are unknown to everybody: 0 for data that merely differs from
// machine to machine.  Before or after random_init().
void random_add_seed(const void *data, size_t len, unsigned bits);

// Add entropy to the pool (from IRQ handlers, timers, devices)
void random_add_entropy(const void *data, size_t len);

// Get random bytes. blocking=1 waits for sufficient entropy (/dev/random),
// blocking=0 returns immediately once initially seeded (/dev/urandom).
// Returns number of bytes written, or -1 on error.
int random_get_bytes(void *buf, size_t len, int blocking);

// Convenience: get a random 32-bit value (non-blocking)
uint32_t random_u32(void);

// Convenience: get a random 64-bit value (non-blocking)
uint64_t random_u64(void);

// Called from timer IRQ to collect jitter entropy
void entropy_add_timer_jitter(void);

// Called from device IRQ handlers to collect timing entropy
void entropy_add_interrupt_timing(uint64_t extra);

// SipHash-2-4: keyed hash for TCP ISN generation (RFC 6528)
uint64_t siphash_2_4(const uint8_t key[16], const void *data, size_t len);

// Generate a single stack-protector canary value.
// Uses ChaCha20 CSPRNG when available (after random_init()), else RDRAND/RDTSC.
// Marked __no_stack_protector so it can be called before GS is set up.
// Low byte is always 0x00 (NULL-byte canary convention).
uint64_t generate_stack_canary(void);

#endif // _KERNEL_RANDOM_H_
