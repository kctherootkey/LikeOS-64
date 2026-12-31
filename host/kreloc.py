#!/usr/bin/env python3
"""The table the boot loader moves the kernel with (boot/kaslr.h).

  kreloc.py LINKED TABLE     make the table from a kernel linked with
                             --emit-relocs
  kreloc.py --attach KERNEL TABLE
                             put it into the finished (stripped) kernel file
                             under a program header of its own

The linker writes down every place it filled in.  Here each one is judged:

  - an address of the image has to follow the image,
  - an address built on __physmap_base, __vmalloc_base or __pageref_base has
    to follow that region,
  - the distance between two places of the image stays as it is; the distance
    to a fixed address shrinks when the image moves up,
  - a fixed address stays.

For each the value in the file must be what symbol and addend say.  What is
not known here (a type, a symbol, a place) is an error, never a guess: a
place that is missed or moved wrongly is a crash much later.

What the kernel can take is the absolute symbol __kaslr_flags (kernel.lds,
the bits KASLR_F_* in boot/kaslr.h); without it nothing is randomised.

Copyright (C) 2026 The LikeOS Project
"""

import os
import struct
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from kelf import Elf, SHF_ALLOC, SHN_ABS, SHN_UNDEF  # noqa: E402
from kelf import SHT_NOBITS, SHT_SYMTAB, STB_WEAK, STT_SECTION  # noqa: E402

PT_LOAD, PT_NOTE, PT_TABLE = 1, 4, 0x6C6B0001
SHT_RELA, SHT_REL = 4, 9
MAGIC, VERSION = b'LKRELOC1', 1
HEADER = struct.Struct('<8sIIIIQQQQQ20s4x')
HEADER_SIZE = HEADER.size + 6 * 8

IMAGE32, IMAGE64, IMAGE32_NEG, PHYSMAP64, VMALLOC64, PAGEREF64 = range(6)
WIDTH = (4, 8, 4, 8, 8, 8)

IMAGE_BASE = 0xFFFFFFFF80000000
IMAGE_RANGE = 1 << 30
REGIONS = {  # symbol: list, address without randomisation, flag
    '__physmap_base': (PHYSMAP64, 0xFFFF880000000000, 4),
    '__vmalloc_base': (VMALLOC64, 0xFFFFC90000000000, 8),
    '__pageref_base': (PAGEREF64, 0xFFFFEA0000000000, 16),
}
# Absolute symbols that are addresses of the image all the same.
IMAGE_SYMBOLS = ('KERNEL_BASE',)
KNOWN_FLAGS = 0xFF

R_NONE, R_64, R_PC32, R_PLT32, R_32, R_32S, R_PC64 = 0, 1, 2, 4, 10, 11, 24
NAMES = {R_64: 'R_X86_64_64', R_PC32: 'R_X86_64_PC32',
         R_PLT32: 'R_X86_64_PLT32', R_32: 'R_X86_64_32',
         R_32S: 'R_X86_64_32S', R_PC64: 'R_X86_64_PC64'}
M32, M64 = (1 << 32) - 1, (1 << 64) - 1


def die(text):
    raise SystemExit('kreloc.py: ' + text)


def signed(v, bits):
    v &= (1 << bits) - 1
    return v - (1 << bits) if v >> (bits - 1) else v


def segments(data, path):
    if len(data) < 64 or data[:6] != b'\x7fELF\x02\x01':
        die('%s: not a 64-bit little-endian ELF file' % path)
    phoff = struct.unpack_from('<Q', data, 32)[0]
    size, num = struct.unpack_from('<HH', data, 54)
    if size != 56:
        die('%s: unknown program headers' % path)
    # type, flags, offset, vaddr, paddr, filesz, memsz, align
    return phoff, [struct.unpack_from('<IIQQQQQQ', data, phoff + i * 56)
                   for i in range(num)]


def one_load(segs, path):
    loads = [s for s in segs if s[0] == PT_LOAD]
    if len(loads) != 1:
        die('%s: %d PT_LOAD segments, must be one' % (path, len(loads)))
    if loads[0][3] != IMAGE_BASE:
        die('%s: linked at %#x, not at %#x' % (path, loads[0][3], IMAGE_BASE))
    return loads[0]


def build_id(data, segs, path):
    for s in segs:
        n = data[s[2]:s[2] + s[5]]
        if s[0] == PT_NOTE and len(n) >= 36 and \
                struct.unpack_from('<III4s', n) == (4, 20, 3, b'GNU\0'):
            return n[16:36]
    die('%s: no build ID (sha1)' % path)


class Symbol:
    __slots__ = ('name', 'value', 'kind', 'list')


def read_symbols(elf, lo, hi):
    """What each symbol of the table stands for."""
    tab = next((s for s in elf.sections if s.type == SHT_SYMTAB), None)
    if tab is None:
        die('no symbol table')
    strs = elf.sections[tab.link].offset
    out = []
    for name, info, _o, shndx, value, _s in struct.iter_unpack(
            '<IBBHQQ', elf.data[tab.offset:tab.offset + tab.size]):
        s = Symbol()
        s.value, s.list = value, None
        s.name = elf._str(strs + name) if name else ''
        if not s.name and info & 15 == STT_SECTION and \
                shndx < len(elf.sections):
            s.name = elf.sections[shndx].name
        if s.name in REGIONS:
            if shndx != SHN_ABS:
                die('%s must be an absolute symbol' % s.name)
            s.kind, s.list = 'region', REGIONS[s.name][0]
            if value != REGIONS[s.name][1]:
                die('%s is %#x, must be %#x' %
                    (s.name, value, REGIONS[s.name][1]))
        elif shndx == SHN_UNDEF:
            # A weak one nobody defines is 0, and is asked for that.
            s.kind = 'fixed' if info >> 4 == STB_WEAK else 'undefined'
        elif shndx == SHN_ABS:
            if s.name in IMAGE_SYMBOLS:
                s.kind = 'image'
            else:
                s.kind = 'suspect' if lo <= value <= hi else 'fixed'
        elif shndx < len(elf.sections) and \
                elf.sections[shndx].flags & SHF_ALLOC and \
                lo <= value <= hi:
            s.kind = 'image'
        else:
            s.kind = 'outside'
        out.append(s)
    return out


def collect(path):
    elf = Elf(path)
    data = elf.data
    _, segs = segments(data, path)
    load = one_load(segs, path)
    lo, file_end, hi = load[3], load[3] + load[5], load[3] + load[6]
    syms = read_symbols(elf, lo, hi)
    lists = [[] for _ in range(6)]
    seen = 0

    for rel in elf.sections:
        if rel.type not in (SHT_RELA, SHT_REL):
            continue
        # sh_info, the section the places are in: 44 bytes into the header
        info = rela_target(elf, rel)
        if info is None or not info.flags & SHF_ALLOC:
            continue
        if rel.type == SHT_REL:
            die('%s: relocations without addends' % rel.name)
        if info.type == SHT_NOBITS:
            die('%s: relocations in memory that is not in the file' % rel.name)
        seen += 1
        for off, rinfo, addend in struct.iter_unpack(
                '<QQq', data[rel.offset:rel.offset + rel.size]):
            rtype = rinfo & M32
            if rtype == R_NONE:
                continue
            sym = syms[rinfo >> 32]
            judge(info, off, rtype, sym, addend, data, load, file_end, lists)
    if not seen:
        die('%s: no relocations; link it with --emit-relocs' % path)

    # In order, and nothing twice or overlapping.
    for lst in lists:
        lst.sort()
    end = -1
    for at, cls in sorted((at, c) for c in range(6) for at in lists[c]):
        if at < end:
            die('two relocations for the same place, image+%#x' % at)
        end = at + WIDTH[cls]

    flags, names = 0, {s.name: s for s in syms}
    if '__kaslr_flags' in names:
        flags = names['__kaslr_flags'].value
        if flags & ~KNOWN_FLAGS:
            die('__kaslr_flags %#x: unknown bits' % flags)
    for name, (cls, _base, bit) in REGIONS.items():
        if flags & bit and not lists[cls]:
            die('__kaslr_flags says %s can move, but nothing uses it' % name)
    return lists, flags, load[6], build_id(data, segs, path)


def rela_target(elf, rel):
    shoff = struct.unpack_from('<Q', elf.data, 40)[0]
    index = elf.sections.index(rel)
    info = struct.unpack_from('<I', elf.data, shoff + index * 64 + 44)[0]
    return elf.sections[info] if 0 < info < len(elf.sections) else None


def judge(section, off, rtype, sym, addend, data, load, file_end, lists):
    def bad(why):
        die('%s+%#x: %s against %s%+d: %s' % (
            section.name, off - section.addr,
            NAMES.get(rtype, 'relocation type %d' % rtype),
            sym.name or 'symbol without a name', addend, why))

    if rtype not in NAMES:
        bad('unknown relocation type')
    width = 8 if rtype in (R_64, R_PC64) else 4
    if not (section.addr <= off and off + width <= section.addr + section.size
            and load[3] <= off and off + width <= file_end):
        bad('place outside of the image')
    kind = sym.kind
    if kind == 'undefined':
        bad('undefined symbol')
    if kind == 'outside':
        bad('target outside of the image')
    if kind == 'suspect':
        bad('absolute symbol with an address of the image; '
            'does it move or not?')
    pcrel = rtype in (R_PC32, R_PLT32, R_PC64)
    value = sym.value + addend - (off if pcrel else 0)
    at = off - load[3]
    raw = int.from_bytes(data[load[2] + at:load[2] + at + width], 'little')
    if raw != value & (M64 if width == 8 else M32):
        bad('the file has %#x there, expected %#x' %
            (raw, value & (M64 if width == 8 else M32)))

    if kind == 'region':
        if rtype != R_64:
            bad('the base of a region needs a 64-bit place (movabs)')
        lists[sym.list].append(at)
    elif pcrel:
        if kind == 'image':
            return  # both ends move
        if rtype == R_PC64:
            bad('64-bit distance to a fixed address')
        if signed(raw, 32) - IMAGE_RANGE < -(1 << 31):
            bad('out of reach when the image moves')
        lists[IMAGE32_NEG].append(at)
    elif kind == 'fixed':
        return
    elif rtype == R_32:
        bad('zero-extended 32-bit address of the image')
    else:
        full = signed(raw, 32) & M64 if rtype == R_32S else raw
        if not IMAGE_BASE <= full < (1 << 64) - IMAGE_RANGE:
            bad('%#x is not in the top 2 GB, or too high to move' % full)
        lists[IMAGE64 if rtype == R_64 else IMAGE32].append(at)


def table(lists, flags, mem, ident):
    out = bytearray(HEADER.pack(MAGIC, HEADER_SIZE, VERSION, flags, 6,
                                IMAGE_BASE,
                                *(r[1] for r in REGIONS.values()), mem, ident))
    at = HEADER_SIZE
    for lst in lists:
        out += struct.pack('<II', len(lst), at)
        at += 4 * len(lst)
    for lst in lists:
        out += struct.pack('<%dI' % len(lst), *lst)
    return bytes(out)


def attach(kernel, path):
    with open(kernel, 'rb') as f:
        data = bytearray(f.read())
    with open(path, 'rb') as f:
        tab = f.read()
    phoff, segs = segments(data, kernel)
    load = one_load(segs, kernel)
    if len(tab) < HEADER_SIZE or tab[:8] != MAGIC:
        die('%s: not a relocation table' % path)
    head = HEADER.unpack_from(tab)
    if head[10] != build_id(data, segs, kernel) or head[9] != load[6]:
        die('%s was not made from %s' % (path, kernel))
    if any(s[0] == PT_TABLE for s in segs):
        die('%s has a relocation table already' % kernel)
    # Room for one more program header behind the others: only unused bytes
    # may be there.
    at = phoff + 56 * len(segs)
    used = [s[2] for s in segs if s[5] and s[2] + s[5] > at]
    shoff, = struct.unpack_from('<Q', data, 40)
    if shoff:
        used.append(shoff if shoff >= at else 0)
    if any(u < at + 56 for u in used) or any(data[at:at + 56]):
        die('%s: no room for a program header' % kernel)
    data += bytes(-len(data) % 16)
    struct.pack_into('<IIQQQQQQ', data, at, PT_TABLE, 4, len(data), 0, 0,
                     len(tab), len(tab), 8)
    struct.pack_into('<H', data, 56, len(segs) + 1)
    data += tab
    with open(kernel, 'r+b') as f:
        f.write(data)


def main(args):
    if len(args) == 3 and args[0] == '--attach':
        attach(args[1], args[2])
    elif len(args) == 2 and not args[0].startswith('-'):
        tab = table(*collect(args[0]))
        with open(args[1], 'wb') as f:
            f.write(tab)
    else:
        raise SystemExit(__doc__)


if __name__ == '__main__':
    main(sys.argv[1:])
