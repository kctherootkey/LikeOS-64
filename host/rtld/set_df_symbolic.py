#!/usr/bin/env python3
# Set DF_SYMBOLIC in the DT_FLAGS entry of a shared object, for the loader's
# DT_SYMBOLIC test.  The static linker's -Bsymbolic cannot be used for it: it
# binds the object's symbol uses to its own definitions itself, leaving the
# loader nothing to do.  The object must already have a DT_FLAGS entry (link
# it with -z origin).
#
# Copyright (C) 2026 The LikeOS Project

import struct
import sys

DT_NULL, DT_FLAGS, DF_SYMBOLIC, SHT_DYNAMIC = 0, 30, 0x2, 6

path = sys.argv[1]
with open(path, 'r+b') as f:
    b = bytearray(f.read())
    shoff, = struct.unpack_from('<Q', b, 0x28)
    shentsize, shnum = struct.unpack_from('<HH', b, 0x3A)
    done = False
    for i in range(shnum):
        sh = shoff + i * shentsize
        typ, = struct.unpack_from('<I', b, sh + 4)
        if typ != SHT_DYNAMIC:
            continue
        off, size = struct.unpack_from('<QQ', b, sh + 0x18)
        for e in range(off, off + size, 16):
            tag, val = struct.unpack_from('<qQ', b, e)
            if tag == DT_NULL:
                break
            if tag == DT_FLAGS:
                struct.pack_into('<Q', b, e + 8, val | DF_SYMBOLIC)
                done = True
    if not done:
        sys.exit(path + ': no DT_FLAGS entry')
    f.seek(0)
    f.write(b)
