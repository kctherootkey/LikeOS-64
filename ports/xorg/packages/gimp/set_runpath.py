#!/usr/bin/env python3
# Writes into every program and library of GIMP's package where the loader
# finds the package's own libraries, relative to the file itself.
#
#   set_runpath.py DIRECTORY        the package's tree, with lib/ in it
#
# They were linked with a long directory that does not exist, which keeps the
# room for the right one: a string in the middle of a file cannot grow.
#
# Copyright (C) 2026 The LikeOS Project
import os
import struct
import sys

ROOM = b"/likeos-runpath-of-the-package"
DT_STRTAB, DT_RPATH, DT_RUNPATH = 5, 15, 29


def runpath_at(data):
    """The place of the runpath in the file, or None."""
    phoff, = struct.unpack_from("<Q", data, 32)
    size, count = struct.unpack_from("<HH", data, 54)
    segments = [struct.unpack_from("<IIQQQQQQ", data, phoff + i * size)
                for i in range(count)]

    def offset(address):
        for kind, _, off, vaddr, _, filesz, _, _ in segments:
            if kind == 1 and vaddr <= address < vaddr + filesz:
                return off + address - vaddr
        raise ValueError("address in no segment")

    strtab = path = None
    for kind, _, off, _, _, filesz, _, _ in segments:
        if kind != 2:
            continue
        for at in range(off, off + filesz, 16):
            tag, value = struct.unpack_from("<QQ", data, at)
            if tag == 0:
                break
            if tag == DT_STRTAB:
                strtab = value
            elif tag in (DT_RPATH, DT_RUNPATH):
                path = value
    return None if path is None else offset(strtab) + path


def main():
    top = os.path.realpath(sys.argv[1])
    done = 0
    for folder, _, names in os.walk(top):
        for name in names:
            path = os.path.join(folder, name)
            if os.path.islink(path):
                continue
            with open(path, "rb") as f:
                data = f.read()
            if data[:4] != b"\x7fELF":
                continue
            if data[4] != 2:
                sys.exit(f"{path}: not a 64-bit file")
            at = runpath_at(data)
            old = b"" if at is None else data[at:data.index(b"\0", at)]
            if ROOM not in old:
                sys.exit(f"{path}: no room for a runpath")
            here = os.path.relpath(os.path.join(top, "lib"), folder)
            new = os.fsencode("$ORIGIN" if here == "." else "$ORIGIN/" + here)
            # The compiler's wrapper puts /lib first for programs, which is
            # looked in anyway.
            if len(new) > len(old):
                sys.exit(f"{path}: {new.decode()} is too long")
            with open(path, "r+b") as f:
                f.seek(at)
                f.write(new.ljust(len(old), b"\0"))
            done += 1
    print(f"runpath set in {done} files")


main()
