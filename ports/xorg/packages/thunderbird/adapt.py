#!/usr/bin/env python3
# Teach the Rust crates Thunderbird brings along about LikeOS.
#
# What is the same in every Rust program for LikeOS is in ../rust; here is what
# only Thunderbird's crates need, and its way to keep them: one directory for a
# crate, without the version in its name.
#
# Usage:  adapt.py THUNDERBIRD-TREE RUST-SRC-VENDOR-DIRECTORY
#
# Copyright (C) 2026 The LikeOS Project

import json
import pathlib
import re
import shutil
import sys

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / "rust"))
import adapt_crates  # noqa: E402

# (crate, file, name of the rule, pattern, replacement, at least)
CRATES = [
    ("socket2", "src/sys/unix.rs", "msg_iovlen is a size_t",
     r'(\n        any\(\n            )(target_env = "gnu",)'
     r'(\n            all\(target_env = "uclibc", target_pointer_width = "64"\)'
     r'\n[^;]*;?[^;]*\ntype IovLen = usize;)',
     r'\1\2 target_env = "likeos",\3', 1),
]


def version(crate):
    return re.search(r'^version = "([^"]+)"',
                     (crate / "Cargo.toml").read_text(), re.M)[1]


def crates(vendor, name):
    """Like the function of adapt_crates: "rustix-1" is any version 1.x."""
    name, _, major = re.fullmatch(r'(.*?)(-(\d+))?', name).groups()
    found = []
    for listing in vendor.glob(name + "*/Cargo.toml"):
        crate = listing.parent
        if re.search(rf'^name = "{re.escape(name)}"$', listing.read_text(),
                     re.M) and (not major
                                or version(crate).split(".")[0] == major):
            found.append(crate)
    return sorted(found)


def take_ported_libc(vendor, toolchain):
    """The libc crate of the Rust toolchain is the one ported to LikeOS."""
    ported, = toolchain.glob("libc-0.2.*")
    for crate in crates(vendor, "libc"):
        wanted = version(crate)
        if not wanted.startswith("0.2."):
            continue
        package = json.loads(
            (crate / ".cargo-checksum.json").read_text()).get("package")
        shutil.rmtree(crate)
        shutil.copytree(ported, crate)
        path = crate / "Cargo.toml"
        adapt_crates.write(crate, path, path.read_text().replace(
            f'\nversion = "{version(ported)}"\n', f'\nversion = "{wanted}"\n', 1))
        sums = json.loads((crate / ".cargo-checksum.json").read_text())
        sums["package"] = package
        (crate / ".cargo-checksum.json").write_text(json.dumps(sums))
        adapt_crates.complete_libc(crate)
        print(f"libc {wanted}: the one ported to LikeOS")


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: adapt.py THUNDERBIRD-TREE RUST-SRC-VENDOR-DIRECTORY")
    tree, toolchain = (pathlib.Path(a) for a in sys.argv[1:])
    vendor = tree / "comm/third_party/rust"
    marker = vendor / ".likeos-adapted"
    done = set(marker.read_text().splitlines()) if marker.exists() else set()
    if "libc" not in done:
        take_ported_libc(vendor, toolchain)
        done.add("libc")
    for name, file, rule, pattern, replacement, least in \
            adapt_crates.RULES + CRATES:
        key = f"{name}: {rule}"
        found = crates(vendor, name)
        if key in done or not found:
            continue
        for crate in found:
            files = [crate / file]
            if file.startswith("!"):
                files = sorted(p for p in crate.glob("src/**/*.rs")
                               if p != crate / file[1:])
            matches = 0
            for path in files:
                text, n = re.subn(pattern, replacement, path.read_text(),
                                  flags=re.S)
                if n:
                    adapt_crates.write(crate, path, text)
                    matches += n
            if matches < least:
                sys.exit(f"adapt: {crate.name}: \"{rule}\" matches {matches} "
                         f"times, expected {least} or more")
            print(f"{crate.name} {version(crate)}: {rule} ({matches})")
        done.add(key)
        marker.write_text("\n".join(sorted(done)) + "\n")
    marker.write_text("\n".join(sorted(done)) + "\n")


if __name__ == "__main__":
    main()
