#!/usr/bin/env python3
# Make one segment of those of a finished program that share a memory page.
#
# The layout LikeOS programs are linked with does not start the code on a page
# of its own.  GNU ld then makes one segment of everything up to the code; lld
# makes two, and the page in which one ends and the next begins belongs to
# both.  A page has the access rights of one segment only, those of the first,
# so that the start of the code cannot be executed.  This makes of lld's
# program what GNU ld would have made.
#
# Usage:  join_segments.py PROGRAM...
#
# Copyright (C) 2026 The LikeOS Project

import struct
import sys

PAGE = 0x1000
PT_LOAD, PT_PHDR = 1, 6
WRITE = 2
# type, flags, offset, address, physical address, size in the file, in memory,
# alignment
HEADER = struct.Struct("<IIQQQQQQ")
TYPE, FLAGS, OFFSET, ADDRESS, PHYSICAL, IN_FILE, IN_MEMORY, _ = range(8)


def join(first, second):
    """Add the second to the first if they share a page."""
    end = first[ADDRESS] + first[IN_MEMORY]
    if end <= second[ADDRESS] & -PAGE:
        return False
    if end > second[ADDRESS]:
        raise ValueError("two segments overlap")
    if (first[FLAGS] | second[FLAGS]) & WRITE:
        raise ValueError("a writable segment shares a page")
    if first[IN_FILE] != first[IN_MEMORY]:
        raise ValueError("a segment without all its bytes shares a page")
    if first[ADDRESS] - first[OFFSET] != second[ADDRESS] - second[OFFSET]:
        raise ValueError("a shared page is at two places in the file")
    first[FLAGS] |= second[FLAGS]
    for field in (IN_FILE, IN_MEMORY):
        first[field] = second[ADDRESS] + second[field] - first[ADDRESS]
    return True


def main():
    for program in sys.argv[1:]:
        with open(program, "r+b") as f:
            ident = f.read(64)
            if ident[:6] != b"\x7fELF\x02\x01":
                sys.exit(f"join_segments: {program}: not a 64-bit program")
            table, = struct.unpack_from("<Q", ident, 32)
            size, count = struct.unpack_from("<HH", ident, 54)
            if size != HEADER.size:
                sys.exit(f"join_segments: {program}: unknown program headers")
            f.seek(table)
            headers, last = [], None
            try:
                for _ in range(count):
                    header = list(HEADER.unpack(f.read(size)))
                    if header[TYPE] == PT_LOAD:
                        if last and join(last, header):
                            continue
                        last = header
                    headers.append(header)
            except ValueError as why:
                sys.exit(f"join_segments: {program}: {why}")
            less = count - len(headers)
            if not less:
                continue
            for header in headers:
                if header[TYPE] == PT_PHDR:
                    for field in (IN_FILE, IN_MEMORY):
                        header[field] -= less * size
            f.seek(table)
            f.write(b"".join(HEADER.pack(*h) for h in headers))
            f.write(bytes(less * size))
            f.seek(56)
            f.write(struct.pack("<H", len(headers)))
            print(f"{program.rpartition('/')[2]}: {less} segment(s) joined")


if __name__ == "__main__":
    main()
