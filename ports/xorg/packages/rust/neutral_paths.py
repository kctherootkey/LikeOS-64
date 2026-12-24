#!/usr/bin/env python3
# Take this machine's paths out of a finished program.
#
# --remap-path-prefix covers what the compiler writes, not what a crate asks
# for with env!("CARGO_MANIFEST_DIR") or a build script puts into its output.
# Such a path is overwritten in place: as many bytes, so nothing moves, and
# still a path, with slashes in the middle.
#
# Usage:  neutral_paths.py PROGRAM TOP PATH=NEUTRAL...
#         TOP: the directory no path of which may be left
#
# Copyright (C) 2026 The LikeOS Project

import os
import sys


def main():
    program, top, *pairs = sys.argv[1:]
    with open(program, "rb") as f:
        data = f.read()
    # The longest first: one can be the beginning of another.
    for pair in sorted(pairs, key=len, reverse=True):
        path, neutral = (os.fsencode(p) for p in pair.split("=", 1))
        if len(neutral) > len(path) or not neutral.startswith(b"/"):
            sys.exit(f"neutral_paths: {pair}: the neutral path has to fit in")
        head, _, tail = neutral.rpartition(b"/")
        padding = b"/" * (len(path) - len(neutral) + 1)
        count = data.count(path)
        data = data.replace(path, head + padding + tail)
        if count:
            print(f"{os.path.basename(program)}: {count} x "
                  f"{os.fsdecode(neutral)}")
    left = data.find(os.fsencode(top))
    if left >= 0:
        sys.exit(f"neutral_paths: {program} still has a path of this machine: "
                 f"{data[max(0, left - 40):left + 160]!r}")
    mode = os.stat(program).st_mode
    with open(program + ".new", "wb") as f:
        f.write(data)
    os.chmod(program + ".new", mode)
    os.rename(program + ".new", program)


if __name__ == "__main__":
    main()
