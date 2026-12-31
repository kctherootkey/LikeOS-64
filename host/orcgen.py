#!/usr/bin/env python3
"""Makes the kernel's unwind table from .eh_frame of the linked kernel.

    orcgen.py [--part] KERNEL.ELF OUT-IP OUT-RULES

kernel/ke/unwind.c finds the caller of a function with it, at any
instruction and without frame pointers.  .eh_frame says the same but is
several times as large and slow to look up; this table is sorted, needs no
relocation (everything counts from kernel_text_start) and takes four bytes
for each place where the answer changes.

OUT-IP, the section .orc_unwind_ip:

    u32 magic, text size, number of blocks, of entries, of rules
    u32 first[blocks + 1]	the first entry of each 64 KB of code
    u16 ip[entries]		where in its block the entry begins

Every block has an entry at its start, so a lookup never leaves the block.
OUT-RULES, the section .orc_unwind:

    struct { s16 sp_off, bp_off; u8 sp_reg, bp_rule, type, flags }[rules]
    u16 rule[entries]

See kernel/ke/unwind.h for the meaning of a rule; the constants below are
the same as there.  Code written in assembly has no .eh_frame.  It describes
itself by records in the section .orc_hints (kernel/ke/orc.inc for nasm,
kernel/ke/orc_hint.h for C):

    u64 address; s16 sp_off, bp_off; u8 sp_reg, bp_rule, type, flags

With --part functions outside of kernel_text_start ... kernel_text_end are no
error: a host test has kernel code only in a part of the program.

Copyright (C) 2026 The LikeOS Project
"""

import bisect
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kelf  # noqa: E402

MAGIC = 0x43524F4C  # "LORC"
BLOCK = 0x10000

# type
T_NONE, T_CALL, T_REGS, T_IRET, T_END, T_ADJUST = 0, 1, 2, 3, 4, 5
# bp_rule: where the caller's RBP is
BP_SAME, BP_CFA, BP_BP = 0, 1, 2
# flags
F_INDIRECT = 1
F_BP_PUSHED = 2     # these two for T_ADJUST only
F_ENDS = 4

RBP, RSP, RA = 6, 7, 16

# What holds at the first instruction of every function, and in the filling
# between two of them: the return address is on top of the stack.
ENTRY = (8, 0, RSP, BP_SAME, T_CALL, 0)
NONE = (0, 0, 0, 0, T_NONE, 0)


def die(msg):
    raise SystemExit('orcgen.py: ' + msg)


def uleb(d, p):
    r = shift = 0
    while True:
        b = d[p]
        p += 1
        r |= (b & 127) << shift
        if b < 128:
            return r, p
        shift += 7


def sleb(d, p):
    r = shift = 0
    while True:
        b = d[p]
        p += 1
        r |= (b & 127) << shift
        shift += 7
        if b < 128:
            return (r - (1 << shift) if b & 64 else r), p


def breg(expr):
    """An expression "register + offset", perhaps with a memory access
    behind it: (register, offset, is it an access)."""
    if not 0x70 <= expr[0] <= 0x8f:
        return None
    off, p = sleb(expr, 1)
    if p == len(expr):
        return expr[0] - 0x70, off, False
    if p + 1 == len(expr) and expr[p] == 0x06:
        return expr[0] - 0x70, off, True
    return None


class Cfi:
    """Runs the instructions of one function."""

    def __init__(self, where):
        self.where = where

    def bad(self, what):
        die('function at %x: %s in .eh_frame' % (self.where, what))

    def rule(self, cfa, bp):
        reg, off, indirect = cfa
        kind, bpoff = bp
        if not (-32768 <= off <= 32767 and -32768 <= bpoff <= 32767):
            # No kernel stack is that large: such a function cannot run.
            self.bad('a stack frame of more than 32 KB')
        return (off, bpoff, reg, kind, T_CALL, F_INDIRECT if indirect else 0)

    def run(self, d, p, end, loc, state, init, align, out):
        """Appends (address, rule) for each change; returns the state."""
        code, data = align
        cfa, bp = state
        stack = []
        changed = out is not None
        while p < end:
            op = d[p]
            p += 1
            low = op & 63
            top = op >> 6
            if top == 1 or 2 <= op <= 4:
                if op == 2:
                    low = d[p]
                    p += 1
                elif op == 3:
                    low = d[p] | d[p + 1] << 8
                    p += 2
                elif op == 4:
                    low = int.from_bytes(d[p:p + 4], 'little')
                    p += 4
                if changed and low:
                    out.append((loc, self.rule(cfa, bp)))
                    changed = False
                loc += low * code
                continue
            if top == 2:                        # offset
                off, p = uleb(d, p)
                if low == RBP:
                    bp = (BP_CFA, off * data)
                    changed = True
            elif top == 3:                      # restore
                if low == RBP:
                    bp = init[1]
                    changed = True
            elif op == 0x0e:                    # def_cfa_offset
                off, p = uleb(d, p)
                if cfa[2]:
                    self.bad('an offset without a register')
                cfa = (cfa[0], off, False)
                changed = True
            elif op == 0x0a:                    # remember_state
                stack.append((cfa, bp))
            elif op == 0x0b:                    # restore_state
                cfa, bp = stack.pop()
                changed = True
            elif op == 0x0c:                    # def_cfa
                reg, p = uleb(d, p)
                off, p = uleb(d, p)
                cfa = (reg, off, False)
                changed = True
            elif op == 0x0d:                    # def_cfa_register
                reg, p = uleb(d, p)
                cfa = (reg, cfa[1], False)
                changed = True
            elif op == 0x0f:                    # def_cfa_expression
                n, p = uleb(d, p)
                e = breg(d[p:p + n])
                if e is None:
                    self.bad('an unknown CFA expression')
                cfa = e
                p += n
                changed = True
            elif op == 0x10:                    # expression
                reg, p = uleb(d, p)
                n, p = uleb(d, p)
                if reg == RBP:
                    e = breg(d[p:p + n])
                    if e is None or e[0] != RBP or e[2]:
                        self.bad('an unknown place of RBP')
                    bp = (BP_BP, e[1])
                    changed = True
                p += n
            elif op == 0x05:                    # offset_extended
                reg, p = uleb(d, p)
                off, p = uleb(d, p)
                if reg == RBP:
                    bp = (BP_CFA, off * data)
                    changed = True
            elif op in (0x06, 0x07, 0x08):      # restore_ext, undef, same
                reg, p = uleb(d, p)
                if reg == RBP:
                    bp = init[1] if op == 6 else (BP_SAME, 0)
                    changed = True
            elif op == 0x2e:                    # GNU_args_size
                _, p = uleb(d, p)
            elif op == 0:
                pass
            else:
                self.bad('instruction %#x' % op)
        if changed:
            out.append((loc, self.rule(cfa, bp)))
        return cfa, bp


def pointer(d, p, enc, addr):
    """One encoded address at p, which lies at address addr."""
    size, signed = {0x0: (8, False), 0x2: (2, False), 0x3: (4, False),
                    0x4: (8, False), 0xa: (2, True), 0xb: (4, True),
                    0xc: (8, True)}.get(enc & 15, (0, 0))
    if not size or enc & 0x70 not in (0, 0x10):
        die('.eh_frame: unknown pointer encoding %#x' % enc)
    v = int.from_bytes(d[p:p + size], 'little', signed=signed)
    if enc & 0x70 == 0x10:
        v += addr
    return v & 0xFFFFFFFFFFFFFFFF, p + size


def functions(elf, lo, hi, part):
    """(start, end, [(address, rule)]) of each function in .eh_frame."""
    sec = elf.section('.eh_frame')
    if sec is None:
        die('the kernel has no .eh_frame')
    d = elf.bytes('.eh_frame')
    base = sec.addr
    cies = {}
    out = []
    p = 0
    while p + 4 <= len(d):
        n = int.from_bytes(d[p:p + 4], 'little')
        if n == 0:
            p += 4
            continue
        if n == 0xffffffff:
            die('.eh_frame: 64-bit records')
        start = p + 4
        end = start + n
        ident = int.from_bytes(d[start:start + 4], 'little')
        q = start + 4
        if ident == 0:
            z = d.index(b'\0', q + 1)
            aug = d[q + 1:z]
            q = z + 1
            code, q = uleb(d, q)
            data, q = sleb(d, q)
            ra, q = uleb(d, q)
            enc = 0
            if ra != RA:
                die('.eh_frame: unknown return address register')
            if aug[:1] == b'z':
                alen, q = uleb(d, q)
                a = q
                for c in aug[1:]:
                    if c == ord('R'):
                        enc = d[a]
                        a += 1
                    else:
                        die('.eh_frame: unknown augmentation %r' % aug)
                q += alen
            elif aug:
                die('.eh_frame: unknown augmentation %r' % aug)
            state = Cfi(0).run(d, q, end, 0, ((RSP, 8, False), (BP_SAME, 0)),
                               ((RSP, 8, False), (BP_SAME, 0)), (code, data),
                               [])
            cies[p] = (enc, (code, data), state, bool(aug))
        else:
            enc, align, state, aug = cies[start - ident]
            loc, q = pointer(d, q, enc, base + q)
            size, q = pointer(d, q, enc & 15, 0)
            if aug:
                alen, q = uleb(d, q)
                q += alen
            if part and (loc + size <= lo or loc >= hi):
                size = 0
            if size:
                if not lo <= loc < loc + size <= hi:
                    die('.eh_frame: a function at %x outside the code' % loc)
                rules = []
                Cfi(loc).run(d, q, end, loc, state, state, align, rules)
                out.append((loc, loc + size, rules))
        p = end
    out.sort()
    for a, b in zip(out, out[1:]):
        if a[1] > b[0]:
            die('.eh_frame: functions at %x and %x overlap' % (a[0], b[0]))
    return out


def adjust(rules, end, adjusts):
    """Inside [a, b) the stack pointer stands sp_off bytes lower than the
    compiler knows: inline assembly pushed something.  Or it leaves for good
    (F_ENDS), and nobody has called what follows."""
    for a, b, off, flags in adjusts:
        pushed_bp = flags & F_BP_PUSHED
        locs = [r[0] for r in rules]
        i = bisect.bisect_right(locs, a) - 1
        j = bisect.bisect_left(locs, b)
        after = rules[j - 1][1]
        new = []
        for loc, r in rules[i:j]:
            if loc < a:
                new.append((loc, r))
                loc = a
            if flags & F_ENDS:
                r = (0, 0, RSP, BP_SAME, T_END, 0)
            elif r[2] == RSP and r[4] == T_CALL:
                r = (r[0] + off,) + r[1:]
                if pushed_bp:
                    r = (r[0], -r[0], RSP, BP_CFA, T_CALL, r[5])
            elif pushed_bp:
                die('RBP is pushed at %x in a function with a frame' % a)
            new.append((loc, r))
        if b < end and (j == len(rules) or rules[j][0] != b):
            new.append((b, after))
        rules[i:j] = new
    return rules


def table(elf, part):
    """The whole table: [(offset in the text, rule)], sorted."""
    lo = elf.symbol('kernel_text_start')
    hi = elf.symbol('kernel_text_end')
    funcs = functions(elf, lo, hi, part)

    hints = []
    adjusts = []
    for addr, so, bo, sr, br, typ, fl in struct.iter_unpack(
            '<QhhBBBB', elf.bytes('.orc_hints')):
        if not lo <= addr <= hi:
            die('a hint at %x outside the code' % addr)
        if typ == T_ADJUST:
            adjusts.append((addr, addr + bo, so, fl))
        else:
            hints.append((addr, (so, bo, sr, br, typ, fl)))
    # The last hint given for an address counts.
    hints = sorted(dict(hints).items())
    hint_at = [h[0] for h in hints]
    adjusts.sort()
    adjust_at = [a[0] for a in adjusts]

    out = []
    bare = []       # code nothing is known about
    sec = next(s for s in elf.sections if s.addr <= lo < s.addr + s.size)
    code = elf.bytes(sec.name)
    used_hints = used_adjusts = 0

    def gap(a, b):
        """Between two functions: filling, or assembly with hints."""
        nonlocal used_hints
        i = bisect.bisect_left(hint_at, a)
        j = bisect.bisect_left(hint_at, b)
        first = hint_at[i] if i < j else b
        # (INT3 is what the linker fills up to a page boundary with)
        if first - a >= 64 and code[a - sec.addr:first - sec.addr].strip(
                b'\xcc'):
            bare.append((a, first))
        elif first > a:
            out.append((a, ENTRY))
        out.extend(hints[i:j])
        used_hints += j - i

    at = lo
    for start, end, rules in funcs:
        if start > at:
            gap(at, start)
        i = bisect.bisect_left(adjust_at, start)
        j = bisect.bisect_left(adjust_at, end)
        if i < j:
            rules = adjust(rules, end, adjusts[i:j])
            used_adjusts += j - i
        out.extend(rules)
        at = end
    if at < hi:
        gap(at, hi)

    if used_hints != len(hints):
        die('%d hints inside functions that have .eh_frame' %
            (len(hints) - used_hints))
    if used_adjusts != len(adjusts):
        die('%d stack hints outside of functions' %
            (len(adjusts) - used_adjusts))
    if bare:
        syms = sorted((v, n) for n, v, *_ in elf.symbols() if lo <= v < hi)
        for a, b in bare:
            i = bisect.bisect_right(syms, (b,)) - 1
            print('orcgen.py: nothing says how to unwind %x-%x (%s)' %
                  (a, b, syms[i][1] if i >= 0 else '?'), file=sys.stderr)
        raise SystemExit(1)

    # One entry for each change, and one at the start of each block.
    final = []
    last = None
    block = 0
    for loc, rule in out:
        off = loc - lo
        while block * BLOCK < off:
            if last is None:
                final.append((block * BLOCK, NONE))
            elif final[-1][0] != block * BLOCK:
                final.append((block * BLOCK, last))
            block += 1
        if off == block * BLOCK:
            block += 1
        elif rule == last:
            continue
        if final and final[-1][0] == off:
            final[-1] = (off, rule)
        else:
            final.append((off, rule))
        last = rule
    while block * BLOCK < hi - lo:
        final.append((block * BLOCK, last))
        block += 1
    return final, hi - lo


def encode(entries, size):
    blocks = (size + BLOCK - 1) // BLOCK
    first = [0] * (blocks + 1)
    n = 0
    for b in range(blocks):
        while entries[n][0] < b * BLOCK:
            n += 1
        assert entries[n][0] == b * BLOCK
        first[b] = n
    first[blocks] = len(entries)

    count = {}
    for _, r in entries:
        count[r] = count.get(r, 0) + 1
    # The most frequent first: they share cache lines.
    rules = sorted(count, key=lambda r: (-count[r], r))
    if len(rules) > 65536:
        die('%d different rules' % len(rules))
    index = {r: i for i, r in enumerate(rules)}

    ip = struct.pack('<5I', MAGIC, size, blocks, len(entries), len(rules))
    ip += struct.pack('<%dI' % len(first), *first)
    ip += struct.pack('<%dH' % len(entries), *[e[0] & 0xffff for e in entries])
    tab = b''.join(struct.pack('<hhBBBB', *r) for r in rules)
    tab += struct.pack('<%dH' % len(entries), *[index[e[1]] for e in entries])
    return ip, tab


def write(path, data):
    try:
        with open(path, 'rb') as f:
            if f.read() == data:
                return
    except OSError:
        pass
    with open(path, 'wb') as f:
        f.write(data)


def main():
    args = sys.argv[1:]
    part = args[:1] == ['--part']
    args = args[part:]
    if len(args) != 3:
        sys.exit('usage: orcgen.py [--part] KERNEL.ELF OUT-IP OUT-RULES')
    entries, size = table(kelf.Elf(args[0]), part)
    ip, tab = encode(entries, size)
    write(args[1], ip)
    write(args[2], tab)


if __name__ == '__main__':
    main()
