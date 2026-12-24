#!/usr/bin/env python3
# The licence texts of the Rust crates a program is made of, in one file.
#
# Almost all of them ask for their notice to go along with the program.  Each
# text is written once, under the names of all crates that have it.
#
# Usage:  licenses.py VENDOR-DIRECTORY OUT --tree WORKSPACE --target SPEC
#                     --package NAME...
# with cargo on PATH and the environment the program is built with.
#
# Copyright (C) 2026 The LikeOS Project

import argparse
import collections
import pathlib
import re
import subprocess

NAMES = re.compile(r"(?i)^(licen[cs]e|copying|copyright|notice|unlicense|ofl)")


def main():
    p = argparse.ArgumentParser()
    p.add_argument("vendor", type=pathlib.Path)
    p.add_argument("out", type=pathlib.Path)
    p.add_argument("--tree", required=True)
    p.add_argument("--target", required=True)
    p.add_argument("--package", action="append", default=[])
    a = p.parse_args()

    # Only what is compiled into the programs: no build tools, no tests, none
    # of the parts for other systems.
    command = ["cargo", "--config", ".cargo/likeos.toml", "tree", "--locked",
               "-Zjson-target-spec", "--target", a.target, "-e", "normal,no-proc-macro",
               "--prefix", "none", "-f", "{p}|{l}|{r}"]
    for name in a.package:
        command += ["-p", name]
    listing = subprocess.run(command, cwd=a.tree, check=True, text=True,
                             stdout=subprocess.PIPE).stdout
    crates = {}
    for line in filter(None, listing.splitlines()):
        # "(*)" ends the line of a crate that was listed before.
        what, licence, home = line.removesuffix(" (*)").rsplit("|", 2)
        name, version = what.split()[:2]
        directory = a.vendor / f"{name}-{version[1:]}"
        if directory.is_dir():      # else one of the program's own
            crates[f"{name} {version[1:]}"] = (licence, home, directory)

    texts = collections.defaultdict(list)
    for crate, (_, _, directory) in sorted(crates.items()):
        for path in sorted(directory.iterdir()):
            if path.is_file() and NAMES.match(path.name):
                text = path.read_text(errors="replace").replace("\r\n", "\n")
                texts[text.strip()].append(crate)

    with open(a.out, "w") as f:
        f.write("This program contains the Rust crates listed here; the "
                "texts of their licences follow.\n\n")
        for crate, (licence, home, _) in sorted(crates.items()):
            f.write(f"{crate}: {licence or 'see its text'}"
                    f"{'  ' + home if home else ''}\n")
        for text, names in sorted(texts.items(), key=lambda t: t[1]):
            f.write("\n" + "=" * 72 + "\n" + ", ".join(dict.fromkeys(names))
                    + "\n" + "-" * 72 + "\n" + text + "\n")
    print(f"{len(crates)} crates, {len(texts)} licence texts")


if __name__ == "__main__":
    main()
