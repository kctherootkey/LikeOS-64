#!/usr/bin/env python3
# Check that ELF files built by the Chromium port are LikeOS programs and
# libraries that ld-likeos.so can load:
#
#   - an executable is a PIE (ET_DYN with DF_1_PIE) whose interpreter is
#     /lib/ld-likeos.so; a shared library has no interpreter;
#   - every DT_NEEDED library is found where ld-likeos.so looks: the file's
#     DT_RPATH/DT_RUNPATH ($ORIGIN is the file's directory), any --lib-dir,
#     then the LikeOS library directories (the C library, the runtime
#     linker, the ports' sysroot); none is a library of another C library
#     (no glibc names or glibc version needs);
#   - every symbol version the file needs is defined by one of the libraries
#     it needs (ld-likeos.so binds versioned references);
#   - every strong undefined dynamic symbol is defined (exported) by one of
#     the needed libraries or the libraries they need in turn; weak undefined
#     symbols are listed, they bind to 0 when absent;
#   - every dynamic relocation is of a type ld-likeos.so applies, and there
#     are no text relocations;
#   - a program with constructors lists them in its dynamic section
#     (DT_INIT_ARRAY) and has a PT_PHDR header: that is how the C library's
#     constructor runner finds them;
#   - no two PT_LOAD segments of different permissions share a page: only
#     one mapping can own the page, and code there that lands in a
#     non-executable mapping faults on its first call.
#
# Usage: check.py --repo <LikeOS tree> [--sysroot DIR] [--readelf PATH]
#                 [--lib-dir DIR]... [--allow-missing SYM ...] FILE...
# --lib-dir names a directory with the file's own libraries, for a file
# checked away from them.
# Exit status 0 when every file passes.  Every finding is printed.
#
# Copyright (C) 2026 The LikeOS Project

import argparse
import os
import re
import subprocess
import sys

INTERP = "/lib/ld-likeos.so"

# The relocation types ld-likeos.so applies (user/lib/rtld/rtld.c).
RTLD_RELOCS = {
    "R_X86_64_NONE", "R_X86_64_64", "R_X86_64_COPY", "R_X86_64_GLOB_DAT",
    "R_X86_64_JUMP_SLOT", "R_X86_64_RELATIVE", "R_X86_64_IRELATIVE",
    "R_X86_64_DTPMOD64", "R_X86_64_DTPOFF64", "R_X86_64_TPOFF64",
    "R_X86_64_TLSDESC",
}


def run(readelf, args, path):
    env = dict(os.environ, LC_ALL="C")
    r = subprocess.run([readelf, "-W"] + args + [path], capture_output=True,
                       text=True, env=env)
    if r.returncode != 0:
        raise RuntimeError(f"readelf {' '.join(args)} {path}: {r.stderr.strip()}")
    return r.stdout


def dynamic(readelf, path):
    """(needed list, flags_1 text, has textrel, runpath) from -d."""
    out = run(readelf, ["-d"], path)
    needed, flags1, textrel, runpath = [], "", False, ""
    for line in out.splitlines():
        m = re.search(r"\((\w+)\)\s+(.*)$", line)
        if not m:
            continue
        tag, val = m.group(1), m.group(2)
        if tag == "NEEDED":
            needed.append(re.search(r"\[(.*)\]", val).group(1))
        elif tag == "FLAGS_1":
            flags1 = val
        elif tag == "TEXTREL" or (tag == "FLAGS" and "TEXTREL" in val):
            textrel = True
        elif tag in ("RUNPATH", "RPATH"):
            runpath = re.search(r"\[(.*)\]", val).group(1)
    return needed, flags1, textrel, runpath


def header(readelf, path):
    out = run(readelf, ["-h", "-l"], path)
    etype = re.search(r"Type:\s+(\w+)", out).group(1)
    m = re.search(r"Requesting program interpreter: ([^\]]+)\]", out)
    return etype, (m.group(1) if m else None)


def dynsyms(readelf, path):
    """{name: (bind, ndx, vis)} for every dynamic symbol (unversioned name)."""
    out = run(readelf, ["--dyn-syms"], path)
    syms = {}
    versioned = []
    for line in out.splitlines():
        f = line.split()
        if len(f) < 8 or not f[0].rstrip(":").isdigit():
            continue
        name = f[7]
        if "@" in name:
            versioned.append(name)
            name = name.split("@")[0]
        if not name:
            continue
        typ, bind, vis, ndx = f[3], f[4], f[5], f[6]
        # A defined symbol wins over an undefined entry of the same name.
        if name not in syms or syms[name][1] == "UND":
            syms[name] = (bind, ndx, vis, typ)
    return syms, versioned


def relocs(readelf, path):
    out = run(readelf, ["-r"], path)
    types = {}
    for line in out.splitlines():
        m = re.search(r"\b(R_X86_64_\w+)\b", line)
        if m:
            types[m.group(1)] = types.get(m.group(1), 0) + 1
    return types


def has_init_array(readelf, path):
    out = run(readelf, ["-S"], path)
    return re.search(r"\]\s+\.init_array\s", out) is not None


def shared_load_pages(readelf, path):
    """(i, j, page) for PT_LOAD segments i < j of different flags whose
    page ranges meet."""
    out = run(readelf, ["-lW"], path)
    segs = []
    for line in out.splitlines():
        m = re.match(r"\s*LOAD\s+0x[0-9a-f]+\s+0x([0-9a-f]+)\s+0x[0-9a-f]+"
                     r"\s+0x[0-9a-f]+\s+0x([0-9a-f]+)\s+(.*?)\s+0x[0-9a-f]+$",
                     line)
        if m:
            va, memsz = int(m.group(1), 16), int(m.group(2), 16)
            if memsz:
                segs.append((va & ~0xfff, (va + memsz - 1) & ~0xfff,
                             m.group(3).replace(" ", "")))
    found = []
    for i in range(len(segs)):
        for j in range(i + 1, len(segs)):
            a, b = segs[i], segs[j]
            lo, hi = max(a[0], b[0]), min(a[1], b[1])
            if lo <= hi and a[2] != b[2]:
                found.append((i, j, lo))
    return found


def verneed(readelf, path):
    out = run(readelf, ["-V"], path)
    return re.findall(r"Name: (\S+)\s+Flags", out)


def verdefs(readelf, path):
    """The symbol versions a library defines."""
    out = run(readelf, ["-V"], path)
    return set(re.findall(r"Cnt: \d+\s+Name: (\S+)", out))


def init_array_reachable(readelf, path):
    """DT_INIT_ARRAY in the dynamic section and a PT_PHDR header."""
    dyn = run(readelf, ["-d"], path)
    ph = run(readelf, ["-l"], path)
    return (re.search(r"\(INIT_ARRAY\)", dyn) is not None and
            re.search(r"^\s+PHDR\s", ph, re.M) is not None)


class Libs:
    """The LikeOS library search path and the exports of what is found."""

    def __init__(self, readelf, dirs):
        self.readelf = readelf
        self.dirs = dirs
        self.cache = {}

    def find(self, soname, first=()):
        for d in list(first) + self.dirs:
            p = os.path.join(d, soname)
            if os.path.isfile(p):
                return os.path.realpath(p)
        return None

    def exports(self, path):
        if path not in self.cache:
            syms, _ = dynsyms(self.readelf, path)
            needed, _, _, _ = dynamic(self.readelf, path)
            defined = {n for n, (b, ndx, v, t) in syms.items()
                       if ndx != "UND" and b in ("GLOBAL", "WEAK", "UNIQUE")
                       and v in ("DEFAULT", "PROTECTED")}
            self.cache[path] = (defined, needed)
        return self.cache[path]


def search_dirs(path, runpath, lib_dirs):
    """Where the runtime linker looks first for this file's libraries."""
    origin = os.path.dirname(os.path.realpath(path))
    dirs = []
    for d in (runpath or "").split(":"):
        if d:
            dirs.append(d.replace("${ORIGIN}", origin).replace("$ORIGIN",
                                                                 origin))
    return dirs + list(lib_dirs)


def check(path, libs, readelf, allow_missing, lib_dirs=()):
    bad = []
    note = []
    etype, interp = header(readelf, path)
    needed, flags1, textrel, runpath = dynamic(readelf, path)
    is_exec = interp is not None
    if etype != "DYN":
        bad.append(f"ELF type {etype}, not DYN (position independent)")
    if is_exec:
        if interp != INTERP:
            bad.append(f"interpreter {interp}, not {INTERP}")
        if "PIE" not in flags1:
            bad.append("executable without DF_1_PIE")
    if textrel:
        bad.append("text relocations")
    if runpath:
        note.append(f"RUNPATH/RPATH {runpath}")

    # The libraries needed, then what they need, from the LikeOS directories.
    first = search_dirs(path, runpath, lib_dirs)
    exported = set()
    versions = set()
    seen = set()
    todo = list(needed)
    while todo:
        so = todo.pop(0)
        if so in seen:
            continue
        seen.add(so)
        found = libs.find(so, first)
        if not found:
            if so in needed:
                bad.append(f"NEEDED {so}: not a LikeOS library")
            else:
                bad.append(f"{so} (needed by a needed library): not found")
            continue
        defined, more = libs.exports(found)
        exported |= defined
        versions |= verdefs(readelf, found)
        todo.extend(more)

    for vn in verneed(readelf, path):
        if vn.startswith("GLIBC_"):
            bad.append(f"symbol version need {vn} (another C library's)")
        elif vn not in versions:
            bad.append(f"symbol version need {vn}: no needed library "
                       "defines it")

    syms, versioned = dynsyms(readelf, path)
    for v in versioned:
        if "@" in v and "GLIBC" in v:
            bad.append(f"glibc-versioned symbol {v}")
    missing, weak_missing = [], []
    for name, (bind, ndx, vis, typ) in sorted(syms.items()):
        if ndx != "UND":
            continue
        if name in exported or name in allow_missing:
            continue
        (weak_missing if bind == "WEAK" else missing).append(name)
    for name in missing:
        bad.append(f"undefined symbol {name}: no needed LikeOS library "
                   "exports it")
    if weak_missing:
        note.append("weak undefined, bound to 0 at run time: " +
                    " ".join(weak_missing))

    types = relocs(readelf, path)
    for t, n in sorted(types.items()):
        if t not in RTLD_RELOCS:
            bad.append(f"{n} relocation(s) of type {t}, which ld-likeos.so "
                       "does not apply")

    if is_exec and has_init_array(readelf, path) and \
            not init_array_reachable(readelf, path):
        bad.append("constructors not reachable through DT_INIT_ARRAY and "
                   "PT_PHDR: the C library would run none")

    for i, j, page in shared_load_pages(readelf, path):
        bad.append(f"PT_LOAD segments {i} and {j} have different permissions "
                   f"but share the page at {page:#x}")

    und = sum(1 for v in syms.values() if v[1] == "UND")
    print(f"{path}: {'executable' if is_exec else 'shared library'}, "
          f"interpreter {interp or '-'}, NEEDED {' '.join(needed) or '-'}, "
          f"{und} undefined dynamic symbols, relocations " +
          ", ".join(f"{t.replace('R_X86_64_', '')} {n}"
                    for t, n in sorted(types.items())))
    for n in note:
        print(f"  note: {n}")
    for b in bad:
        print(f"  FAIL: {b}")
    return not bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", required=True)
    ap.add_argument("--sysroot")
    ap.add_argument("--readelf", default="readelf")
    ap.add_argument("--allow-missing", nargs="*", default=[])
    ap.add_argument("--lib-dir", action="append", default=[])
    ap.add_argument("files", nargs="+")
    a = ap.parse_args()
    sysroot = a.sysroot or os.path.join(a.repo, "build/xorg-sysroot")
    dirs = [os.path.join(a.repo, "user/lib/libc"),
            os.path.join(a.repo, "user/lib/rtld"),
            os.path.join(sysroot, "usr/lib"),
            os.path.join(sysroot, "lib")]
    libs = Libs(a.readelf, dirs)
    ok = True
    for f in a.files:
        try:
            ok &= check(f, libs, a.readelf, set(a.allow_missing),
                        a.lib_dir)
        except (RuntimeError, AttributeError) as e:
            print(f"{f}: FAIL: cannot read: {e}")
            ok = False
    print("chromium-elf: PASS" if ok else "chromium-elf: FAIL")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
