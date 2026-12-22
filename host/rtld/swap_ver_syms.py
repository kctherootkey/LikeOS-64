#!/usr/bin/env python3
# Swap the first two dynamic symbols named NAME (and their DT_VERSYM
# entries) in a shared object, for the loader's symbol-version test: the
# static linker always puts the hidden version first, and the test needs the
# other order too.  Both symbols have the same name, so they sit next to each
# other in the same hash chain and the hash table stays valid.  The object
# must not use either symbol in a relocation (it only defines them).
#
# Copyright (C) 2026 The LikeOS Project

import struct
import sys

SHT_DYNSYM, SHT_GNU_VERSYM = 11, 0x6FFFFFFF

path, name = sys.argv[1], sys.argv[2].encode()
with open(path, 'r+b') as f:
    b = bytearray(f.read())
    shoff, = struct.unpack_from('<Q', b, 0x28)
    shentsize, shnum = struct.unpack_from('<HH', b, 0x3A)
    secs = []
    for i in range(shnum):
        sh = shoff + i * shentsize
        typ, = struct.unpack_from('<I', b, sh + 4)
        off, size, link = struct.unpack_from('<QQI', b, sh + 0x18)
        secs.append((typ, off, size, link))
    dynsym = [s for s in secs if s[0] == SHT_DYNSYM][0]
    versym = [s for s in secs if s[0] == SHT_GNU_VERSYM][0]
    stroff = secs[dynsym[3]][1]
    idx = []
    for k in range(dynsym[2] // 24):
        st_name, = struct.unpack_from('<I', b, dynsym[1] + k * 24)
        end = b.index(0, stroff + st_name)
        if b[stroff + st_name:end] == name:
            idx.append(k)
    if len(idx) < 2 or idx[1] != idx[0] + 1:
        sys.exit('%s: two adjacent symbols %s not found' %
                 (path, name.decode()))
    i, j = idx[0], idx[1]
    for base, sz in ((dynsym[1], 24), (versym[1], 2)):
        a = b[base + i * sz:base + (i + 1) * sz]
        b[base + i * sz:base + (i + 1) * sz] = \
            b[base + j * sz:base + (j + 1) * sz]
        b[base + j * sz:base + (j + 1) * sz] = a
    f.seek(0)
    f.write(b)
