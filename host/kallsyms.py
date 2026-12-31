#!/usr/bin/env python3
"""Makes the table of the kernel's own symbols from a linked kernel.

    kallsyms.py KERNEL.ELF OUT		writes the table
    kallsyms.py --check KERNEL.ELF	is the table inside KERNEL.ELF the
					one that belongs to it?

kernel/ke/kallsyms.c reads it.  All addresses count from kernel_text_start,
so the table holds wherever the kernel is loaded.  The section .kallsyms:

    u32 magic, symbols, where markers, tokens, token index and names begin
    u32 offset[symbols]		sorted
    u32 marker[]		where in the names every 256th symbol begins
    u16 token index[256]	where in the tokens the text of a byte begins
    char tokens[]		texts, each with a 0 at its end
    u8 names[]			for each symbol: a length byte, then so many
				bytes, each standing for its token

The first character of a name is the symbol's type, as nm prints it.  Two
bytes that often stand side by side are replaced by one that is not in use,
again and again until all 256 have a meaning: names shrink to about half.

A symbol ends where the next one begins, so no sizes are stored.  Where
several have the same address, the one to show comes first.

Copyright (C) 2026 The LikeOS Project
"""

import collections
import os
import re
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import kelf  # noqa: E402

MAGIC = 0x53594C4C  # "LLYS"
STEP = 256

# Every function that uses __func__ has one of these; an address in the text
# of a name tells nothing.
SKIP = re.compile(r'^(__func__|__FUNCTION__|__PRETTY_FUNCTION__)(\.|$)')


def die(msg):
    raise SystemExit('kallsyms.py: ' + msg)


def letter(sec, bind):
    if sec.flags & kelf.SHF_EXEC:
        c = 't'
    elif sec.type == kelf.SHT_NOBITS:
        c = 'b'
    elif sec.flags & kelf.SHF_WRITE:
        c = 'd'
    else:
        c = 'r'
    return c if bind == kelf.STB_LOCAL else c.upper()


def symbols(elf):
    """[(offset, type and name)] in the order of the table."""
    base = elf.symbol('kernel_text_start')
    end = elf.symbol('kernel_end')
    out = []
    for name, value, _size, typ, bind, shndx in elf.symbols():
        if shndx == kelf.SHN_UNDEF or shndx >= len(elf.sections):
            continue
        sec = elf.sections[shndx]
        if not sec.flags & kelf.SHF_ALLOC or not base <= value <= end:
            continue
        if typ in (kelf.STT_SECTION, kelf.STT_FILE) or SKIP.match(name):
            continue
        # A label inside a function written in assembly.
        if typ == kelf.STT_NOTYPE and '.' in name:
            continue
        # First what somebody wrote as a function or an object, then what
        # is visible everywhere, then the plainest name.
        order = (value, typ == kelf.STT_NOTYPE, bind == kelf.STB_LOCAL,
                 len(name) - len(name.lstrip('_')), name)
        out.append((order, value - base, letter(sec, bind) + name))
    out.sort()
    if not out:
        die('the kernel has no symbols')
    # The same static function out of several headers' copies at one
    # address needs to be there only once.
    return list(dict.fromkeys((o, n) for _, o, n in out))


def compress(names):
    """(the 256 tokens, the names in bytes that stand for them)"""
    sep = b'\n'
    blob = sep.join(n.encode('ascii') for n in names)
    used = set(blob) - {10}
    tokens = {c: bytes([c]) for c in used}
    free = [c for c in range(256) if c not in used and c != 10]
    # Counting is what takes time; every eighth stretch is enough to see
    # which pairs are frequent.
    lines = blob.split(sep)
    sample = sep.join(lines[i] for i in range(len(lines)) if i & 63 < 8)
    if len(lines) < 4096:
        sample = blob
    for c in free:
        pairs = collections.Counter(zip(sample, sample[1:]))
        best = max(((n, p) for p, n in pairs.items() if 10 not in p),
                   default=(0, None))
        if best[0] < 2:
            break
        a, b = best[1]
        old, new = bytes((a, b)), bytes((c,))
        sample = sample.replace(old, new)
        blob = blob.replace(old, new)
        tokens[c] = tokens[a] + tokens[b]
    return tokens, blob.split(sep)


def table(elf):
    syms = symbols(elf)
    tokens, packed = compress([n for _, n in syms])

    names = bytearray()
    markers = []
    for i, p in enumerate(packed):
        if i % STEP == 0:
            markers.append(len(names))
        if not 0 < len(p) < 256:
            die('the name of %s is too long' % syms[i][1])
        names.append(len(p))
        names += p

    text = bytearray()
    index = []
    for c in range(256):
        index.append(len(text))
        text += tokens.get(c, b'') + b'\0'
    if len(text) > 65535:
        die('the tokens are too long')
    text += b'\0' * (-len(text) % 4)

    head = 6 * 4
    at_markers = head + 4 * len(syms)
    at_index = at_markers + 4 * len(markers)
    at_tokens = at_index + 512
    at_names = at_tokens + len(text)
    return (struct.pack('<6I', MAGIC, len(syms), at_markers, at_tokens,
                        at_index, at_names) +
            struct.pack('<%dI' % len(syms), *[o for o, _ in syms]) +
            struct.pack('<%dI' % len(markers), *markers) +
            struct.pack('<256H', *index) + bytes(text) + bytes(names))


def main():
    if len(sys.argv) != 3:
        sys.exit('usage: kallsyms.py KERNEL.ELF OUT | --check KERNEL.ELF')
    if sys.argv[1] == '--check':
        elf = kelf.Elf(sys.argv[2])
        have, want = elf.bytes('.kallsyms'), table(elf)
        # The section may be padded at its end.
        if have[:len(want)] != want or have[len(want):].strip(b'\0'):
            die('the symbol table in %s does not belong to it' % sys.argv[2])
        return
    data = table(kelf.Elf(sys.argv[1]))
    with open(sys.argv[2], 'wb') as f:
        f.write(data)


if __name__ == '__main__':
    main()
