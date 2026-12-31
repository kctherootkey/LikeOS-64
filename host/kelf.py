#!/usr/bin/env python3
"""The little of the ELF format host/orcgen.py and host/kallsyms.py need:
sections and symbols of a linked 64-bit little-endian file.

Copyright (C) 2026 The LikeOS Project
"""

import struct

STT_NOTYPE, STT_OBJECT, STT_FUNC, STT_SECTION, STT_FILE = 0, 1, 2, 3, 4
STB_LOCAL, STB_GLOBAL, STB_WEAK = 0, 1, 2
SHN_UNDEF, SHN_ABS = 0, 0xFFF1
SHT_SYMTAB, SHT_NOBITS = 2, 8
SHF_WRITE, SHF_ALLOC, SHF_EXEC = 1, 2, 4


class Section:
    __slots__ = ('name', 'type', 'flags', 'addr', 'offset', 'size', 'link')


class Elf:
    def __init__(self, path):
        with open(path, 'rb') as f:
            self.data = f.read()
        d = self.data
        if d[:6] != b'\x7fELF\x02\x01':
            raise SystemExit('%s: not a 64-bit little-endian ELF file' % path)
        shoff = struct.unpack_from('<Q', d, 40)[0]
        shentsize, shnum, shstrndx = struct.unpack_from('<HHH', d, 58)
        self.sections = []
        names = []
        for i in range(shnum):
            (name, typ, flags, addr, off, size, link) = struct.unpack_from(
                '<IIQQQQI', d, shoff + i * shentsize)
            s = Section()
            s.type, s.flags, s.addr = typ, flags, addr
            s.offset, s.size, s.link = off, size, link
            names.append(name)
            self.sections.append(s)
        strs = self.sections[shstrndx]
        for s, n in zip(self.sections, names):
            s.name = self._str(strs.offset + n)
        self.by_name = {s.name: s for s in self.sections}

    def _str(self, off):
        return self.data[off:self.data.index(b'\0', off)].decode()

    def section(self, name):
        return self.by_name.get(name)

    def bytes(self, name):
        s = self.by_name.get(name)
        if s is None or s.type == SHT_NOBITS:
            return b''
        return self.data[s.offset:s.offset + s.size]

    def symbols(self):
        """(name, value, size, type, binding, section index) of every one."""
        for tab in self.sections:
            if tab.type == SHT_SYMTAB:
                break
        else:
            return []
        d = self.data
        strs = self.sections[tab.link].offset
        out = []
        for name, info, _other, shndx, value, size in struct.iter_unpack(
                '<IBBHQQ', d[tab.offset:tab.offset + tab.size]):
            if not name:
                continue
            at = strs + name
            out.append((d[at:d.index(b'\0', at)].decode(), value, size,
                        info & 15, info >> 4, shndx))
        return out

    def symbol(self, name):
        if not hasattr(self, '_values'):
            self._values = {s[0]: s[1] for s in self.symbols()
                            if s[5] != SHN_UNDEF}
        try:
            return self._values[name]
        except KeyError:
            raise SystemExit('symbol %s is missing' % name)
