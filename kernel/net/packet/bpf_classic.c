// LikeOS — classic BPF: the validator and the interpreter
//
// A program is checked once when it is attached and then run on every
// packet a socket would receive.  The checks make the run safe and
// bounded:
//   * only the opcodes of the classic instruction set (a table);
//   * jumps go forward and land inside the program (so a run executes at
//     most `len' instructions), the last instruction returns;
//   * no division or remainder by a constant zero, no shift by a constant
//     of 32 or more, scratch indexes below BPF_MEMWORDS;
//   * every scratch word is written on every path before it is read.
// At run time every packet load is bounds-checked (out of the packet: the
// program returns 0, the packet is dropped), so is a division by X = 0.
//
// Copyright (C) 2026 The LikeOS Project

#include <kernel/net/packet/packet.h>
#include <kernel/ke/syscall.h> // errno values
#include <kernel/mm/memory.h>

// The opcodes a program may use.
static int bpf_code_allowed(uint16_t code)
{
	switch (code) {
	// ALU
	case BPF_ALU | BPF_ADD | BPF_K:
	case BPF_ALU | BPF_ADD | BPF_X:
	case BPF_ALU | BPF_SUB | BPF_K:
	case BPF_ALU | BPF_SUB | BPF_X:
	case BPF_ALU | BPF_MUL | BPF_K:
	case BPF_ALU | BPF_MUL | BPF_X:
	case BPF_ALU | BPF_DIV | BPF_K:
	case BPF_ALU | BPF_DIV | BPF_X:
	case BPF_ALU | BPF_MOD | BPF_K:
	case BPF_ALU | BPF_MOD | BPF_X:
	case BPF_ALU | BPF_AND | BPF_K:
	case BPF_ALU | BPF_AND | BPF_X:
	case BPF_ALU | BPF_OR | BPF_K:
	case BPF_ALU | BPF_OR | BPF_X:
	case BPF_ALU | BPF_XOR | BPF_K:
	case BPF_ALU | BPF_XOR | BPF_X:
	case BPF_ALU | BPF_LSH | BPF_K:
	case BPF_ALU | BPF_LSH | BPF_X:
	case BPF_ALU | BPF_RSH | BPF_K:
	case BPF_ALU | BPF_RSH | BPF_X:
	case BPF_ALU | BPF_NEG:
	// loads
	case BPF_LD | BPF_W | BPF_ABS:
	case BPF_LD | BPF_H | BPF_ABS:
	case BPF_LD | BPF_B | BPF_ABS:
	case BPF_LD | BPF_W | BPF_LEN:
	case BPF_LD | BPF_W | BPF_IND:
	case BPF_LD | BPF_H | BPF_IND:
	case BPF_LD | BPF_B | BPF_IND:
	case BPF_LD | BPF_IMM:
	case BPF_LD | BPF_MEM:
	case BPF_LDX | BPF_W | BPF_LEN:
	case BPF_LDX | BPF_B | BPF_MSH:
	case BPF_LDX | BPF_IMM:
	case BPF_LDX | BPF_MEM:
	// stores
	case BPF_ST:
	case BPF_STX:
	// misc
	case BPF_MISC | BPF_TAX:
	case BPF_MISC | BPF_TXA:
	// return
	case BPF_RET | BPF_K:
	case BPF_RET | BPF_A:
	// jumps
	case BPF_JMP | BPF_JA:
	case BPF_JMP | BPF_JEQ | BPF_K:
	case BPF_JMP | BPF_JEQ | BPF_X:
	case BPF_JMP | BPF_JGE | BPF_K:
	case BPF_JMP | BPF_JGE | BPF_X:
	case BPF_JMP | BPF_JGT | BPF_K:
	case BPF_JMP | BPF_JGT | BPF_X:
	case BPF_JMP | BPF_JSET | BPF_K:
	case BPF_JMP | BPF_JSET | BPF_X:
		return 1;
	default:
		return 0;
	}
}

static int bpf_is_cond_jump(uint16_t code)
{
	return BPF_CLASS(code) == BPF_JMP && BPF_OP(code) != BPF_JA;
}

/* Every scratch word read is written before on every path.  `valid'
 * tracks the words written on the path reaching each instruction (the
 * intersection over the paths that jump there). */
static int bpf_check_load_and_stores(const struct sock_filter *f, uint32_t len)
{
	uint16_t *masks;
	uint16_t memvalid = 0; // one bit per word
	int rc = 0;

	masks = (uint16_t *)kalloc(len * sizeof(uint16_t));
	if (!masks)
		return -ENOMEM;
	for (uint32_t pc = 0; pc < len; pc++)
		masks[pc] = 0xFFFF;
	for (uint32_t pc = 0; pc < len; pc++) {
		memvalid &= masks[pc];
		switch (f[pc].code) {
		case BPF_ST:
		case BPF_STX:
			memvalid |= (uint16_t)(1u << f[pc].k);
			break;
		case BPF_LD | BPF_MEM:
		case BPF_LDX | BPF_MEM:
			if (!(memvalid & (1u << f[pc].k)))
				rc = -EINVAL;
			break;
		case BPF_JMP | BPF_JA:
			// a jump hands what is written to its target
			masks[pc + 1 + f[pc].k] &= memvalid;
			memvalid = 0xFFFF;
			break;
		default:
			if (bpf_is_cond_jump(f[pc].code)) {
				masks[pc + 1 + f[pc].jt] &= memvalid;
				masks[pc + 1 + f[pc].jf] &= memvalid;
				memvalid = 0xFFFF;
			}
			break;
		}
		if (rc)
			break;
	}
	kfree(masks);
	return rc;
}

int bpf_classic_check(const struct sock_filter *f, uint32_t len)
{
	if (len == 0 || len > BPF_MAXINSNS)
		return -EINVAL;
	for (uint32_t pc = 0; pc < len; pc++) {
		const struct sock_filter *ins = &f[pc];

		if (!bpf_code_allowed(ins->code))
			return -EINVAL;
		switch (ins->code) {
		case BPF_ALU | BPF_DIV | BPF_K:
		case BPF_ALU | BPF_MOD | BPF_K:
			if (ins->k == 0)
				return -EINVAL;
			break;
		case BPF_ALU | BPF_LSH | BPF_K:
		case BPF_ALU | BPF_RSH | BPF_K:
			if (ins->k >= 32)
				return -EINVAL;
			break;
		case BPF_LD | BPF_MEM:
		case BPF_LDX | BPF_MEM:
		case BPF_ST:
		case BPF_STX:
			if (ins->k >= BPF_MEMWORDS)
				return -EINVAL;
			break;
		case BPF_JMP | BPF_JA:
			// forward, inside the program (no overflow: len small)
			if (ins->k >= len - pc - 1)
				return -EINVAL;
			break;
		default:
			if (bpf_is_cond_jump(ins->code) &&
			    (pc + ins->jt + 1 >= len || pc + ins->jf + 1 >= len))
				return -EINVAL;
			break;
		}
	}
	switch (f[len - 1].code) {
	case BPF_RET | BPF_K:
	case BPF_RET | BPF_A:
		return bpf_check_load_and_stores(f, len);
	default:
		return -EINVAL;
	}
}

/* `n' (<= 4) bytes at `pos' of an skb-backed view into `out': 0 when
 * they are not all there. */
static int bpf_view_read(const struct bpf_pkt *pkt, uint64_t pos, int n,
			 uint8_t *out)
{
	for (int i = 0; i < n; i++, pos++) {
		if (pos < pkt->pre_len) {
			out[i] = pkt->pre[pos];
			continue;
		}
		/* the rest is in the skb: one gather for what is left */
		return skb_copy_bits(pkt->skb,
				     pkt->skb_off + (uint32_t)(pos - pkt->pre_len),
				     out + i, (uint32_t)(n - i)) == 0;
	}
	return 1;
}

/* `size' bytes at `off' of the packet as a host-order value (the bytes
 * are big-endian): 0 when the access leaves the packet. */
static int bpf_load(const struct bpf_pkt *pkt, int64_t off, int size,
		    uint32_t *out)
{
	const uint8_t *base;
	uint64_t avail;
	uint8_t tmp[4];

	if (pkt->skb) {
		int32_t start;

		if (off >= 0) {
			if ((uint64_t)off + (uint64_t)size > pkt->len ||
			    !bpf_view_read(pkt, (uint64_t)off, size, tmp))
				return 0;
		} else {
			if (off >= SKF_NET_OFF) {
				off -= SKF_NET_OFF;
				start = pkt->net_off;
				avail = pkt->net_len;
			} else if (off >= SKF_LL_OFF) {
				off -= SKF_LL_OFF;
				start = pkt->mac_off;
				avail = pkt->mac_len;
			} else {
				return 0;
			}
			if (start < 0 ||
			    (uint64_t)off + (uint64_t)size > avail ||
			    skb_copy_bits(pkt->skb, (uint32_t)start + (uint32_t)off,
					  tmp, (uint32_t)size))
				return 0;
		}
		base = tmp;
		goto value;
	}
	if (off >= 0) {
		base = pkt->data;
		avail = pkt->len;
	} else if (off >= SKF_NET_OFF) {
		// relative to the network header
		if (!pkt->net)
			return 0;
		off -= SKF_NET_OFF;
		base = pkt->net;
		avail = pkt->net_len;
	} else if (off >= SKF_LL_OFF) {
		if (!pkt->mac)
			return 0;
		off -= SKF_LL_OFF;
		base = pkt->mac;
		avail = pkt->mac_len;
	} else {
		return 0;
	}
	if ((uint64_t)off + (uint64_t)size > avail)
		return 0;
	base += off;
value:
	switch (size) {
	case 4:
		*out = ((uint32_t)base[0] << 24) | ((uint32_t)base[1] << 16) |
		       ((uint32_t)base[2] << 8) | base[3];
		break;
	case 2:
		*out = ((uint32_t)base[0] << 8) | base[1];
		break;
	default:
		*out = base[0];
		break;
	}
	return 1;
}

/* An ancillary load (k = SKF_AD_OFF + what): 1 with the value in *a,
 * 0 for an offset that is no ancillary field (an ordinary load then). */
static int bpf_ancillary(const struct bpf_pkt *pkt, int32_t k, uint32_t x,
			 uint32_t *a)
{
	if (k < SKF_AD_OFF || k >= SKF_AD_OFF + SKF_AD_MAX)
		return 0;
	switch (k - SKF_AD_OFF) {
	case SKF_AD_PROTOCOL:
		*a = pkt->protocol;
		return 1;
	case SKF_AD_PKTTYPE:
		*a = pkt->pkttype;
		return 1;
	case SKF_AD_IFINDEX:
		*a = (uint32_t)pkt->ifindex;
		return 1;
	case SKF_AD_NLATTR:
	case SKF_AD_NLATTR_NEST:
		*a = 0; // not a netlink packet
		return 1;
	case SKF_AD_MARK:
		*a = pkt->mark;
		return 1;
	case SKF_AD_QUEUE:
		*a = 0;
		return 1;
	case SKF_AD_HATYPE:
		*a = pkt->hatype;
		return 1;
	case SKF_AD_RXHASH:
		*a = pkt->hash;
		return 1;
	case SKF_AD_CPU:
		*a = pkt->cpu;
		return 1;
	case SKF_AD_ALU_XOR_X:
		*a ^= x;
		return 1;
	case SKF_AD_VLAN_TAG:
	case SKF_AD_VLAN_TAG_PRESENT:
	case SKF_AD_VLAN_TPID:
		*a = 0; // tags are not kept apart from the frame
		return 1;
	case SKF_AD_PAY_OFFSET:
		*a = pkt->pay_offset;
		return 1;
	case SKF_AD_RANDOM:
		*a = pkt->random;
		return 1;
	default:
		return 0;
	}
}

uint32_t bpf_classic_run(const struct bpf_classic_prog *prog,
			 const struct bpf_pkt *pkt)
{
	uint32_t A = 0, X = 0, mem[BPF_MEMWORDS];
	uint32_t pc = 0, len = prog->len, tmp;

	for (int i = 0; i < BPF_MEMWORDS; i++)
		mem[i] = 0;
	while (pc < len) {
		const struct sock_filter *ins = &prog->insns[pc++];
		uint32_t k = ins->k;

		switch (ins->code) {
		case BPF_ALU | BPF_ADD | BPF_K:
			A += k;
			break;
		case BPF_ALU | BPF_ADD | BPF_X:
			A += X;
			break;
		case BPF_ALU | BPF_SUB | BPF_K:
			A -= k;
			break;
		case BPF_ALU | BPF_SUB | BPF_X:
			A -= X;
			break;
		case BPF_ALU | BPF_MUL | BPF_K:
			A *= k;
			break;
		case BPF_ALU | BPF_MUL | BPF_X:
			A *= X;
			break;
		case BPF_ALU | BPF_DIV | BPF_K:
			A /= k; // k != 0 (validated)
			break;
		case BPF_ALU | BPF_DIV | BPF_X:
			if (X == 0)
				return 0;
			A /= X;
			break;
		case BPF_ALU | BPF_MOD | BPF_K:
			A %= k;
			break;
		case BPF_ALU | BPF_MOD | BPF_X:
			if (X == 0)
				return 0;
			A %= X;
			break;
		case BPF_ALU | BPF_AND | BPF_K:
			A &= k;
			break;
		case BPF_ALU | BPF_AND | BPF_X:
			A &= X;
			break;
		case BPF_ALU | BPF_OR | BPF_K:
			A |= k;
			break;
		case BPF_ALU | BPF_OR | BPF_X:
			A |= X;
			break;
		case BPF_ALU | BPF_XOR | BPF_K:
			A ^= k;
			break;
		case BPF_ALU | BPF_XOR | BPF_X:
			A ^= X;
			break;
		case BPF_ALU | BPF_LSH | BPF_K:
			A <<= k; // k < 32 (validated)
			break;
		case BPF_ALU | BPF_LSH | BPF_X:
			A <<= (X & 31);
			break;
		case BPF_ALU | BPF_RSH | BPF_K:
			A >>= k;
			break;
		case BPF_ALU | BPF_RSH | BPF_X:
			A >>= (X & 31);
			break;
		case BPF_ALU | BPF_NEG:
			A = (uint32_t)-(int32_t)A;
			break;

		case BPF_LD | BPF_W | BPF_ABS:
		case BPF_LD | BPF_H | BPF_ABS:
		case BPF_LD | BPF_B | BPF_ABS: {
			int size = BPF_SIZE(ins->code) == BPF_W ? 4 :
				   BPF_SIZE(ins->code) == BPF_H ? 2 :
								  1;

			if (bpf_ancillary(pkt, (int32_t)k, X, &A))
				break;
			if (!bpf_load(pkt, (int32_t)k, size, &A))
				return 0;
			break;
		}
		case BPF_LD | BPF_W | BPF_IND:
		case BPF_LD | BPF_H | BPF_IND:
		case BPF_LD | BPF_B | BPF_IND: {
			int size = BPF_SIZE(ins->code) == BPF_W ? 4 :
				   BPF_SIZE(ins->code) == BPF_H ? 2 :
								  1;
			/* X + k in 32 bits, then taken as signed (an
			 * offset into the network or link header). */
			int32_t off = (int32_t)(X + k);

			if (!bpf_load(pkt, off, size, &A))
				return 0;
			break;
		}
		case BPF_LD | BPF_W | BPF_LEN:
			A = pkt->len;
			break;
		case BPF_LDX | BPF_W | BPF_LEN:
			X = pkt->len;
			break;
		case BPF_LD | BPF_IMM:
			A = k;
			break;
		case BPF_LDX | BPF_IMM:
			X = k;
			break;
		case BPF_LD | BPF_MEM:
			A = mem[k & (BPF_MEMWORDS - 1)];
			break;
		case BPF_LDX | BPF_MEM:
			X = mem[k & (BPF_MEMWORDS - 1)];
			break;
		case BPF_LDX | BPF_B | BPF_MSH:
			// the IP header length: 4 * (P[k] & 0xf)
			if (!bpf_load(pkt, (int32_t)k, 1, &tmp))
				return 0;
			X = (tmp & 0xF) << 2;
			break;
		case BPF_ST:
			mem[k & (BPF_MEMWORDS - 1)] = A;
			break;
		case BPF_STX:
			mem[k & (BPF_MEMWORDS - 1)] = X;
			break;
		case BPF_MISC | BPF_TAX:
			X = A;
			break;
		case BPF_MISC | BPF_TXA:
			A = X;
			break;
		case BPF_RET | BPF_K:
			return k;
		case BPF_RET | BPF_A:
			return A;

		case BPF_JMP | BPF_JA:
			pc += k;
			break;
		case BPF_JMP | BPF_JEQ | BPF_K:
			pc += (A == k) ? ins->jt : ins->jf;
			break;
		case BPF_JMP | BPF_JEQ | BPF_X:
			pc += (A == X) ? ins->jt : ins->jf;
			break;
		case BPF_JMP | BPF_JGT | BPF_K:
			pc += (A > k) ? ins->jt : ins->jf;
			break;
		case BPF_JMP | BPF_JGT | BPF_X:
			pc += (A > X) ? ins->jt : ins->jf;
			break;
		case BPF_JMP | BPF_JGE | BPF_K:
			pc += (A >= k) ? ins->jt : ins->jf;
			break;
		case BPF_JMP | BPF_JGE | BPF_X:
			pc += (A >= X) ? ins->jt : ins->jf;
			break;
		case BPF_JMP | BPF_JSET | BPF_K:
			pc += (A & k) ? ins->jt : ins->jf;
			break;
		case BPF_JMP | BPF_JSET | BPF_X:
			pc += (A & X) ? ins->jt : ins->jf;
			break;
		default:
			return 0; // not validated: never run
		}
	}
	return 0; // fell off the end: impossible for a validated program
}
