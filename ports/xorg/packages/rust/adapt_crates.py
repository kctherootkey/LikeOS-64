#!/usr/bin/env python3
# Teach vendored Rust crates about LikeOS.
#
# The Rust target is x86_64-unknown-linux-likeos: the operating system family
# most crates know, with a C library of its own.  Crates that look at the C
# library (target_env) know the names of others only.  What has to change in
# them is the same few conditions in every version, so it is done here by
# pattern and not with patches, which would have to be made anew for each new
# version of a crate that a new version of a program brings along.
#
# Every rule says how often it has to match at least: a crate that changed so
# much that a rule finds nothing stops the build here, with the rule's name,
# and not as a program that misbehaves.
#
# Usage:  adapt_crates.py VENDOR-DIRECTORY RUST-SRC-VENDOR-DIRECTORY CARGO-HOME
#
# The second directory is the one of the Rust toolchain's own crates
# (lib/rustlib/src/rust/library/vendor): the standard library is built from
# source together with the program, so its crates have to be in the vendor
# directory, and its copy of the libc crate is the one ported to LikeOS.
#
# The third is the CARGO_HOME the vendor directory was filled from.  Only the
# vendor directory is ever written to: the toolchain is shared with Chromium.
#
# Copyright (C) 2026 The LikeOS Project

import hashlib
import json
import pathlib
import re
import shutil
import sys

# Constants of <sys/resource.h> and others that the libc crate's LikeOS part
# does not have because the standard library has no use for them.  Added only
# where missing.
LIBC_CONSTANTS = [
    ("RLIMIT_CPU", "c_int", "0"), ("RLIMIT_FSIZE", "c_int", "1"),
    ("RLIMIT_DATA", "c_int", "2"), ("RLIMIT_STACK", "c_int", "3"),
    ("RLIMIT_CORE", "c_int", "4"), ("RLIMIT_RSS", "c_int", "5"),
    ("RLIMIT_NPROC", "c_int", "6"), ("RLIMIT_NOFILE", "c_int", "7"),
    ("RLIMIT_MEMLOCK", "c_int", "8"), ("RLIMIT_AS", "c_int", "9"),
    ("RLIMIT_LOCKS", "c_int", "10"), ("RLIMIT_SIGPENDING", "c_int", "11"),
    ("RLIMIT_MSGQUEUE", "c_int", "12"), ("RLIMIT_NICE", "c_int", "13"),
    ("RLIMIT_RTPRIO", "c_int", "14"), ("RLIMIT_RTTIME", "c_int", "15"),
    # Not in <termios.h>: a flag that is no bit.
    ("ECHOPRT", "crate::tcflag_t", "0"),
]

# System calls LikeOS does not have.  Callers ask for them and take another
# way when the answer is ENOSYS, which is what the kernel says to a number
# that no call has.
LIBC_NO_SYSCALLS = [
    "SYS_statx", "SYS_pidfd_open", "SYS_pidfd_send_signal", "SYS_pidfd_getfd",
    "SYS_pivot_root", "SYS_init_module", "SYS_finit_module",
    "SYS_delete_module", "SYS_membarrier", "SYS_capget", "SYS_capset",
    "SYS_fsconfig", "SYS_fsmount", "SYS_fsopen", "SYS_fspick",
    "SYS_move_mount", "SYS_open_tree", "SYS_futex_waitv",
    "SYS_io_uring_enter", "SYS_io_uring_register", "SYS_io_uring_setup",
    "SYS_kcmp", "SYS_mlock2", "SYS_preadv", "SYS_pwritev",
    "SYS_setdomainname", "SYS_userfaultfd",
]

# (crate, file, name of the rule, pattern, replacement, at least)
# "name-1" means the versions 1.x of a crate only, a file name with "!" in
# front every source file but that one.
RULES = [
    # msg_iovlen and msg_controllen are size_t here, hence not that file.
    ("rustix", "!src/backend/libc/net/msghdr.rs", "C library without GNU extensions",
     r'target_env = "musl"',
     'any(target_env = "musl", target_env = "likeos")', 20),
    ("rustix", "src/ioctl/mod.rs", "request numbers are unsigned long",
     r'any\(target_env = "gnu", target_env = "uclibc"\)',
     'any(target_env = "gnu", target_env = "uclibc", target_env = "likeos")', 1),
    ("rustix", "src/ioctl/mod.rs", "request numbers are not int",
     r'not\(target_env = "gnu"\),',
     'not(target_env = "gnu"), not(target_env = "likeos"),', 1),
    ("rustix", "src/termios/types.rs", "no control character VSWTC",
     r'(#\[cfg\(not\(any\()((?:(?!#\[).)*?(?:pub const VSWTC:|Self::VSWTC =>))',
     r'\1target_env = "likeos",\2', 2),
    ("rustix", "src/system.rs", "no NIS domain in struct utsname",
     r'Self::to_cstr\(self\.0\.domainname\.as_ptr\(\)\.cast\(\)\)',
     'c"(none)"', 1),
    ("rustix-1", "src/backend/libc/fs/dir.rs", "d_off is unsigned",
     r'd_off: dirent\.d_off,', 'd_off: dirent.d_off as _,', 1),
]


# Crates of a git repository that compile files outside their own directory,
# which the vendor directory therefore lacks: (crate, its directory in the
# repository, the directory it wants, relative to its own)
OUTSIDE = [
    ("harfbuzz-subset-sys", "rust/harfbuzz-subset-sys", "../../src"),
]


def crates(vendor, name):
    versions = r'(\.\d+)+' if re.search(r'-\d+$', name) else r'-\d+(\.\d+)+'
    pattern = re.compile(re.escape(name) + versions)
    return sorted(d for d in vendor.iterdir() if pattern.match(d.name))


def write(crate, path, text):
    path.write_text(text)
    # cargo compares every file with this list.
    listing = crate / ".cargo-checksum.json"
    sums = json.loads(listing.read_text())
    key = str(path.relative_to(crate))
    if key in sums["files"]:
        sums["files"][key] = hashlib.sha256(text.encode()).hexdigest()
        listing.write_text(json.dumps(sums))


def take_toolchain_crates(vendor, toolchain):
    for source in sorted(toolchain.iterdir()):
        target = vendor / source.name
        if not target.exists():
            shutil.copytree(source, target)
    ported = crates(toolchain, "libc")
    if len(ported) != 1:
        sys.exit("adapt_crates: not one libc crate in the Rust toolchain")
    ported = ported[0]
    adapted = []
    for crate in crates(vendor, "libc"):
        if not crate.name.startswith("libc-0.2."):
            continue
        # The ported one takes the place of whatever 0.2 version Cargo.lock
        # names, under that version and with the checksum the lock expects.
        listing = json.loads((crate / ".cargo-checksum.json").read_text())
        shutil.rmtree(crate)
        shutil.copytree(ported, crate)
        if crate.name != ported.name:
            path = crate / "Cargo.toml"
            old, new = (c.name.removeprefix("libc-") for c in (ported, crate))
            write(crate, path, path.read_text().replace(
                f'\nversion = "{old}"\n', f'\nversion = "{new}"\n', 1))
        sums = json.loads((crate / ".cargo-checksum.json").read_text())
        sums["package"] = listing["package"]
        (crate / ".cargo-checksum.json").write_text(json.dumps(sums))
        adapted.append(crate)
        print(f"{crate.name}: the one ported to LikeOS")
    return adapted


def complete_libc(crate):
    path = crate / "src/unix/linux_like/linux/likeos/mod.rs"
    text = path.read_text()
    everything = "\n".join(p.read_text() for p in crate.glob("src/new/likeos/*.rs")) + text
    lines = ["", "// Added by ports/xorg/packages/rust/adapt_crates.py."]
    wanted = LIBC_CONSTANTS + [(n, "c_long", "-1") for n in LIBC_NO_SYSCALLS]
    for name, kind, value in wanted:
        if not re.search(rf'pub const {name}\b', everything):
            lines.append(f"pub const {name}: {kind} = {value};")
    write(crate, path, text + "\n".join(lines) + "\n")


def take_outside_sources(vendor, cargo_home):
    for name, inside, wanted in OUTSIDE:
        for crate in crates(vendor, name):
            ours = (crate / "build.rs").read_text()
            found = [d for d in cargo_home.glob("git/checkouts/*/*/" + inside)
                     if (d / "build.rs").read_text() == ours]
            if not found or wanted not in ours:
                sys.exit(f"adapt_crates: {crate.name}: no sources for it in "
                         f"{cargo_home}")
            shutil.copytree(found[0] / wanted, crate / "outside",
                            dirs_exist_ok=True)
            write(crate, crate / "build.rs", ours.replace(wanted, "outside"))
            print(f"{crate.name}: sources from outside its directory")


def main():
    if len(sys.argv) != 4:
        sys.exit("usage: adapt_crates.py VENDOR RUST-SRC-VENDOR CARGO-HOME")
    vendor, toolchain, cargo_home = (pathlib.Path(a) for a in sys.argv[1:])
    marker = vendor / ".likeos-adapted"
    if marker.exists():
        return
    for crate in take_toolchain_crates(vendor, toolchain):
        complete_libc(crate)
    take_outside_sources(vendor, cargo_home)

    for name, file, rule, pattern, replacement, least in RULES:
        for crate in crates(vendor, name):
            files = [crate / file]
            if file.startswith("!"):
                files = sorted(p for p in crate.glob("src/**/*.rs")
                               if p != crate / file[1:])
            found = 0
            for path in files:
                text, n = re.subn(pattern, replacement, path.read_text(),
                                  flags=re.S)
                if n:
                    write(crate, path, text)
                    found += n
            if found < least:
                sys.exit(f"adapt_crates: {crate.name}: \"{rule}\" matches "
                         f"{found} times, expected {least} or more")
            print(f"{crate.name}: {rule} ({found})")
    marker.write_text("")


if __name__ == "__main__":
    main()
