#!/usr/bin/env python3
# Conformance check of the Rust `libc` crate for the LikeOS Rust target
# (x86_64-unknown-linux-likeos) against the LikeOS C headers.
#
# 1. The items std and the vendored crates take from `libc` are collected
#    from their sources (`libc::NAME`, `use libc::{...}`, the socket alias
#    `netc::`/`c::` in std, `syscall!` names) and intersected with what the
#    crate offers for the target (rustdoc JSON).
# 2. The C side is read from the headers: clang's AST gives typedefs,
#    records with their fields and function prototypes, `-dM` the macros.
# 3. Two probes are generated over the same key list.  The C probe is built
#    with likeos-cc, the Rust probe for the LikeOS target against the
#    patched crate; each puts one record per key (constant value, size,
#    alignment, field offset and size, sample results of macro functions)
#    into a `.rconf` section.  Records that do not compile on one side are
#    dropped from that side and reported.
# 4. The records are compared, together with the static facts both type
#    graphs give (integer signedness, pointer/integer/record/array class of
#    fields, parameters and returns, variadic flags), and every function the
#    Rust probe refers to is looked up in libc.so and ld-likeos.so.
#
# A mismatch on a used item fails the run; mismatches on other items are
# listed.  Used items without a C counterpart are the C library gaps.
#
# Copyright (C) 2026 The LikeOS Project

import argparse
import json
import os
import re
import shutil
import struct
import subprocess
import sys

MAGIC = 0x52434F4E

# ----------------------------------------------------------------------------
# paths


def parse_args():
    ap = argparse.ArgumentParser()
    ap.add_argument("--repo", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--crate", help="libc crate directory to check")
    ap.add_argument("--verbose", action="store_true")
    return ap.parse_args()


class P:
    pass


def setup_paths(a):
    p = P()
    p.repo = os.path.abspath(a.repo)
    p.work = os.path.abspath(a.work)
    p.ch = os.path.join(p.repo, "ports/xorg/chromium/chromium-159.0.8154.112")
    p.tc = os.path.join(p.ch, "third_party/rust-toolchain")
    p.rsrc = os.path.join(p.tc, "lib/rustlib/src/rust/library")
    p.clang = os.path.join(p.ch, "third_party/llvm-build/Release+Asserts/bin/clang")
    p.spec = os.path.join(p.repo, "ports/xorg/chromium/rust/x86_64-unknown-linux-likeos.json")
    p.crate = os.path.abspath(a.crate) if a.crate else os.path.join(
        p.ch, "third_party/rust/chromium_crates_io/vendor/libc-v0_2")
    p.inc = os.path.join(p.repo, "user/lib/libc/include")
    p.cc = os.path.join(p.repo, "ports/xorg/toolchain/likeos-cc")
    p.libc_so = os.path.join(p.repo, "user/lib/libc/libc.so")
    p.rtld_so = os.path.join(p.repo, "user/lib/rtld/ld-likeos.so")
    p.target = "x86_64-unknown-linux-likeos"
    return p


def run(cmd, cwd=None, env=None, check=True):
    env = dict(env if env is not None else os.environ)
    env["LC_ALL"] = "C"
    r = subprocess.run(cmd, cwd=cwd, env=env, stdout=subprocess.PIPE,
                       stderr=subprocess.PIPE, text=True)
    if check and r.returncode != 0:
        sys.stderr.write(r.stdout[-4000:] + r.stderr[-8000:])
        raise SystemExit("command failed: " + " ".join(cmd[:6]))
    return r


# ----------------------------------------------------------------------------
# Rust side: the crate as rustdoc sees it for the target


def cargo_env(p):
    env = dict(os.environ)
    env["CARGO_HOME"] = os.path.join(p.work, "cargo-home")
    env["RUSTC"] = os.path.join(p.tc, "bin/rustc")
    env["RUSTDOC"] = os.path.join(p.tc, "bin/rustdoc")
    env["PATH"] = os.path.join(p.tc, "bin") + ":" + env["PATH"]
    env["RUST_TARGET_PATH"] = os.path.dirname(p.spec)
    env["CARGO_TARGET_DIR"] = os.path.join(p.work, "target")
    env.pop("RUSTFLAGS", None)
    return env


def write_cargo_home(p):
    d = os.path.join(p.work, "cargo-home")
    os.makedirs(d, exist_ok=True)
    with open(os.path.join(d, "config.toml"), "w") as f:
        f.write('[source.crates-io]\nreplace-with = "rust-src-vendor"\n'
                '[source.rust-src-vendor]\ndirectory = "%s"\n'
                '[net]\noffline = true\n' % os.path.join(p.rsrc, "vendor"))


def write_probe_crate(p, body):
    d = os.path.join(p.work, "probe")
    os.makedirs(os.path.join(d, "src"), exist_ok=True)
    shutil.copy(p.spec, os.path.join(d, p.target + ".json"))
    with open(os.path.join(d, "Cargo.toml"), "w") as f:
        f.write('[package]\nname = "rconf"\nversion = "0.1.0"\nedition = "2021"\n'
                '[lib]\npath = "src/lib.rs"\n[dependencies]\n'
                'libc = { path = "%s", default-features = false, '
                'features = ["extra_traits"] }\n'
                '[profile.dev]\ncodegen-units = 1\ndebug = false\n' % p.crate)
    with open(os.path.join(d, "src/lib.rs"), "w") as f:
        f.write(body)
    return d


CARGO_Z = ["-Zbuild-std=core", "-Zjson-target-spec"]


def rustdoc_json(p):
    d = write_probe_crate(p, "#![no_std]\npub use libc;\n")
    cargo = os.path.join(p.tc, "bin/cargo")
    run([cargo, "rustdoc", "-q", "-p", "libc"] + CARGO_Z +
        ["--target", p.target + ".json", "--",
         "-Zunstable-options", "--output-format", "json"],
        cwd=d, env=cargo_env(p))
    path = os.path.join(p.work, "target", p.target, "doc/libc.json")
    with open(path) as f:
        return json.load(f)


EXT_PRIM = {
    "c_char": "i8", "c_schar": "i8", "c_uchar": "u8", "c_short": "i16",
    "c_ushort": "u16", "c_int": "i32", "c_uint": "u32", "c_long": "i64",
    "c_ulong": "u64", "c_longlong": "i64", "c_ulonglong": "u64",
    "c_float": "f32", "c_double": "f64", "size_t": "usize",
    "ssize_t": "isize", "intptr_t": "isize", "uintptr_t": "usize",
}


class RustCrate:
    def __init__(self, j):
        self.idx = j["index"]
        self.consts = {}
        self.aliases = {}
        self.records = {}     # name -> (kind, item)
        self.funcs = {}       # extern functions
        self.cfns = {}        # functions with a body (macro equivalents)
        for v in self.idx.values():
            if v.get("crate_id") != 0 or v.get("visibility") != "public":
                continue
            n = v.get("name")
            inner = v["inner"]
            k = next(iter(inner))
            if k == "constant":
                self.consts[n] = v
            elif k == "type_alias":
                self.aliases[n] = v
            elif k in ("struct", "union"):
                self.records[n] = (k, v)
            elif k == "function":
                if inner["function"].get("has_body"):
                    self.cfns[n] = v
                else:
                    self.funcs[n] = v

    def span(self, name):
        for d in (self.consts, self.aliases, self.funcs, self.cfns):
            if name in d:
                sp = d[name]["span"]
                return "%s:%d" % (sp["filename"], sp["begin"][0])
        if name in self.records:
            sp = self.records[name][1]["span"]
            return "%s:%d" % (sp["filename"], sp["begin"][0])
        return None

    def item(self, id_):
        return self.idx.get(str(id_))

    # class of a type: ("int", size, signed) ("float", size) ("ptr", pointee)
    # ("arr", elem, n) ("rec", name) ("void",) or None when unknown
    def tclass(self, t, depth=0):
        if depth > 20 or t is None:
            return None
        if "primitive" in t:
            return prim_class(t["primitive"])
        if "raw_pointer" in t:
            return ("ptr", self.tclass(t["raw_pointer"]["type"], depth + 1))
        if "borrowed_ref" in t:
            return ("ptr", self.tclass(t["borrowed_ref"]["type"], depth + 1))
        if "function_pointer" in t:
            return ("ptr", ("fn",))
        if "array" in t:
            return ("arr", self.tclass(t["array"]["type"], depth + 1),
                    t["array"]["len"])
        if "tuple" in t:
            return ("void",) if not t["tuple"] else None
        if "resolved_path" in t:
            rp = t["resolved_path"]
            name = rp["path"].split("::")[-1]
            it = self.item(rp["id"])
            if name == "Option":
                args = rp.get("args") or {}
                ab = args.get("angle_bracketed", {}).get("args", [])
                if ab and "type" in ab[0] and "function_pointer" in ab[0]["type"]:
                    return ("ptr", ("fn",))
                return None
            if name == "Padding":
                args = rp.get("args") or {}
                ab = args.get("angle_bracketed", {}).get("args", [])
                if ab and "type" in ab[0]:
                    return self.tclass(ab[0]["type"], depth + 1)
                return None
            if name == "c_void":
                return ("void",)
            if it is None or it.get("crate_id") != 0:
                if name in EXT_PRIM:
                    return prim_class(EXT_PRIM[name])
                return ("rec", name)
            k = next(iter(it["inner"]))
            if k == "type_alias":
                return self.tclass(it["inner"]["type_alias"]["type"], depth + 1)
            if k in ("struct", "union", "enum"):
                return ("rec", it["name"])
        return None


# name groups whose values are an enumeration: a name LikeOS lacks must not
# carry the value of one it has
FAMILIES = ("_PC_", "_SC_", "_CS_")


def family(name):
    # error numbers; ELF*, EXTA/EXTB (baud rates) and the register indices
    # ES/EFLAGS only share the letter
    if re.match(r"^E[A-Z0-9]+$", name) and not re.match(r"^(ELF|EXT[AB]$|ES$|EFLAGS$)", name):
        return "E"
    for f in FAMILIES:
        if name.startswith(f):
            return f
    return None


# Rust names for members C declares as anonymous unions
ANON_MEMBER = {("ifconf", "ifc_ifcu"), ("ifreq", "ifr_ifru")}

# Rust field names that differ from the C member they stand for
FIELD_ALIAS = {
    ("epoll_event", "u64"): "data",
}

# Rust fields that are the low half of a wider C integer member (x86-64 is
# little-endian, so the low half sits at the member's own offset; the
# following member's offset and the record size are compared as usual).
# None at present: sigaction.sa_flags is an `int` plus padding on both sides.
LOW_HALF = set()


def prim_class(n):
    if n in ("i8", "i16", "i32", "i64", "i128", "isize"):
        return ("int", {"isize": 8}.get(n, int(n[1:]) // 8 if n != "isize" else 8), True)
    if n in ("u8", "u16", "u32", "u64", "u128", "usize"):
        return ("int", 8 if n == "usize" else int(n[1:]) // 8, False)
    if n == "bool":
        return ("int", 1, False)
    if n == "char":
        return ("int", 4, False)
    if n in ("f32", "f64"):
        return ("float", int(n[1:]) // 8)
    return None


# ----------------------------------------------------------------------------
# the used set

USE_BLOCK = re.compile(r"\buse\s+(?:crate::|::)?(?:libc|netc)\s*::\s*\{", re.S)
QUAL = re.compile(r"\b(?:libc|netc)\s*::\s*([A-Za-z_][A-Za-z0-9_]*)")
SYSCALL = re.compile(r"\bsyscall!\s*\{?\s*(?:\[[^\]]*\]\s*)?(?:pub\s*(?:\([^)]*\)\s*)?)?"
                     r"(?:unsafe\s+)?fn\s+([a-z0-9_]+)|\bsyscall!\s*\(\s*([a-z0-9_]+)")
WORD = re.compile(r"[A-Za-z_][A-Za-z0-9_]*")


def brace_body(s, i):
    depth = 1
    j = i
    while j < len(s) and depth:
        if s[j] == "{":
            depth += 1
        elif s[j] == "}":
            depth -= 1
        j += 1
    return s[i:j - 1]


def used_names(p):
    roots = [os.path.join(p.rsrc, d) for d in
             ("std", "std_detect", "backtrace", "unwind", "panic_abort",
              "panic_unwind", "alloc")]
    vend = os.path.join(p.ch, "third_party/rust/chromium_crates_io/vendor")
    for c in ("android_system_properties-v0_1", "backtrace-v0_3",
              "core_affinity2-v0_16", "exceptional-v0_16", "fs2-v0_4",
              "getrandom-v0_4", "hostname-v0_4", "libafl-v0_16",
              "libafl_bolts-v0_16", "minibsod-v0_16", "nix-v0_31",
              "parking_lot_core-v0_9", "shmem_providers-v0_16", "uds-v0_4",
              "wait-timeout-v0_2"):
        roots.append(os.path.join(vend, c))
    for d in ("third_party/fontconfig/src/fc-fontations",
              "third_party/crabbyavif/src/src",
              "third_party/openscreen/src/cast/test"):
        roots.append(os.path.join(p.ch, d))
    names = set()
    sock = os.path.join(p.rsrc, "std/src/sys/net")
    for r in roots:
        for dp, _, fs in os.walk(r):
            for fn in fs:
                if not fn.endswith(".rs"):
                    continue
                path = os.path.join(dp, fn)
                with open(path, errors="replace") as f:
                    s = f.read()
                for m in QUAL.finditer(s):
                    names.add(m.group(1))
                for m in USE_BLOCK.finditer(s):
                    for w in WORD.findall(brace_body(s, m.end())):
                        names.add(w)
                for m in SYSCALL.finditer(s):
                    names.add("SYS_" + (m.group(1) or m.group(2)))
                if path.startswith(sock):
                    for m in re.finditer(r"\bc::([A-Za-z_][A-Za-z0-9_]*)", s):
                        names.add(m.group(1))
                if "SYS_" in s:
                    for m in re.finditer(r"\bSYS_[a-z0-9_]+", s):
                        names.add(m.group(0))
    names.discard("self")
    return names


# ----------------------------------------------------------------------------
# C side

SKIP_DIRS = ("drm/",)


def c_flags(p):
    res = run([p.clang, "-print-resource-dir"]).stdout.strip()
    return ["--target=x86_64-unknown-linux-gnu", "-nostdinc",
            "-isystem", p.inc, "-isystem", os.path.join(res, "include"),
            "-D__LIKEOS__", "-D_GNU_SOURCE", "-U__linux__", "-w",
            "-fno-builtin", "-ffreestanding"]


def header_set(p, flags):
    hs = []
    for dp, _, fs in os.walk(p.inc):
        for fn in fs:
            if fn.endswith(".h"):
                hs.append(os.path.relpath(os.path.join(dp, fn), p.inc))
    hs = sorted(h for h in hs if not h.startswith(SKIP_DIRS))
    ok = []
    t = os.path.join(p.work, "one.c")
    for h in hs:
        with open(t, "w") as f:
            f.write("#include <%s>\n" % h)
        if run([p.clang] + flags + ["-fsyntax-only", t], check=False).returncode == 0:
            ok.append(h)
    # drop headers that do not combine with the rest
    for _ in range(10):
        allc = os.path.join(p.work, "all.c")
        with open(allc, "w") as f:
            f.writelines("#include <%s>\n" % h for h in ok)
        r = run([p.clang] + flags + ["-fsyntax-only", "-ferror-limit=0", allc], check=False)
        if r.returncode == 0:
            return ok
        bad = set()
        for m in re.finditer(r"^(\S+?\.h):\d+:\d+: error", r.stderr, re.M):
            rel = os.path.relpath(os.path.realpath(m.group(1)), p.inc)
            if rel in ok:
                bad.add(rel)
        if not bad:
            sys.stderr.write(r.stderr[-3000:])
            raise SystemExit("headers do not combine")
        ok = [h for h in ok if h not in bad]
    raise SystemExit("headers do not combine")


C_INT = {
    "char": (1, True), "signed char": (1, True), "unsigned char": (1, False),
    "short": (2, True), "unsigned short": (2, False), "int": (4, True),
    "unsigned int": (4, False), "long": (8, True), "unsigned long": (8, False),
    "long long": (8, True), "unsigned long long": (8, False),
    "_Bool": (1, False), "__int128": (16, True), "unsigned __int128": (16, False),
}


def c_tclass(q):
    q = re.sub(r"\b(const|volatile|restrict|__restrict)\b", "", q)
    q = re.sub(r"\s+", " ", q).strip()
    if q.endswith("]") and not q.endswith(")]"):
        m = re.match(r"(.*?)\s*\[(\d*)\]$", q)
        if m and m.group(2) == "":
            return ("ptr", c_tclass(m.group(1)))
        if m:
            return ("arr", c_tclass(m.group(1)), int(m.group(2)))
    if re.match(r"^(struct|union) ", q) and not q.endswith(("*", "]")):
        return ("rec", q.split(" ", 1)[1])
    if "(" in q:
        return ("ptr", ("fn",)) if "*" in q or "^" in q else ("fn",)
    if q.endswith("]"):
        m = re.match(r"(.*?)\s*\[(\d*)\]$", q)
        if m and m.group(2) == "":
            return ("ptr", c_tclass(m.group(1)))
        inner = re.sub(r"\[(\d+)\]$", "", q).strip()
        return ("arr", c_tclass(inner), int(m.group(2)) if m else None)
    if q.endswith("*"):
        return ("ptr", c_tclass(q[:-1]))
    if q == "void":
        return ("void",)
    if q.startswith(("struct ", "union ")):
        return ("rec", q.split(" ", 1)[1])
    if q.startswith("enum "):
        return ("int", 4, None)
    if q in C_INT:
        s, sg = C_INT[q]
        return ("int", s, sg)
    if q in ("float", "double", "long double"):
        return ("float", {"float": 4, "double": 8, "long double": 16}[q])
    return None


def qt(t):
    return t.get("desugaredQualType", t.get("qualType"))


class CHeaders:
    def __init__(self, p, flags, headers):
        allc = os.path.join(p.work, "all.c")
        with open(allc, "w") as f:
            f.writelines("#include <%s>\n" % h for h in headers)
        ast = run([p.clang] + flags + ["-fsyntax-only", "-Xclang", "-ast-dump=json", allc]).stdout
        j = json.loads(ast)
        mac = run([p.clang] + flags + ["-E", "-dM", allc]).stdout
        self.macros = {}
        self.fmacros = set()
        for line in mac.splitlines():
            m = re.match(r"#define ([A-Za-z_][A-Za-z0-9_]*)(\(?)", line)
            if m:
                if m.group(2):
                    self.fmacros.add(m.group(1))
                else:
                    self.macros[m.group(1)] = line[len(m.group(0)):].strip()
        self.typedefs = {}
        self.records = {}   # "struct x" / "union x" -> field list
        self.byid = {}
        self.funcs = {}
        self.enums = set()
        self.td_record = {}  # typedef name -> record node (anonymous too)
        self.walk(j)
        for name, node in list(self.typedefs.items()):
            rid = self.find_decl_id(node)
            if rid and rid in self.byid:
                self.td_record[name] = self.byid[rid]

    def walk(self, j):
        for n in j.get("inner", []):
            self.visit(n)

    def visit(self, n):
        k = n.get("kind")
        if k == "RecordDecl":
            self.byid[n["id"]] = n
            if n.get("completeDefinition") and n.get("name"):
                self.records["%s %s" % (n["tagUsed"], n["name"])] = n
            for c in n.get("inner", []):
                if c.get("kind") == "RecordDecl":
                    self.visit(c)
        elif k == "TypedefDecl":
            self.typedefs[n["name"]] = n
        elif k == "FunctionDecl":
            if n.get("name") and n.get("storageClass") != "static":
                self.funcs[n["name"]] = n
        elif k == "EnumDecl":
            for c in n.get("inner", []):
                if c.get("kind") == "EnumConstantDecl":
                    self.enums.add(c["name"])
        elif k == "LinkageSpecDecl":
            self.walk(n)

    def find_decl_id(self, n):
        stack = list(n.get("inner", []))
        while stack:
            c = stack.pop()
            if "decl" in c and isinstance(c["decl"], dict) and c["decl"].get("kind") == "RecordDecl":
                return c["decl"]["id"]
            if "ownedTagDecl" in c and c["ownedTagDecl"].get("kind") == "RecordDecl":
                return c["ownedTagDecl"]["id"]
            stack.extend(c.get("inner", []))
        return None

    def fields(self, rec):
        """named fields reachable without a member name (anonymous members
        included) -> canonical type string"""
        out = {}
        inner = rec.get("inner", [])
        prev = None
        for c in inner:
            if c.get("kind") == "RecordDecl":
                prev = c
                continue
            if c.get("kind") != "FieldDecl":
                continue
            if c.get("isBitfield"):
                continue
            nm = c.get("name")
            if nm:
                out[nm] = qt(c["type"])
            elif prev is not None:
                # an anonymous struct or union member: clang puts its
                # definition right before the unnamed field
                out.update(self.fields(prev))
        return out

    # name of the C type that matches a Rust struct/union name
    def record_for(self, kind, name):
        alias = {"sigval": "sigval_t"}
        for cand in ("%s %s" % ("union" if kind == "union" else "struct", name),
                     "struct " + name, "union " + name):
            if cand in self.records:
                return cand, self.records[cand]
        for n in (name, alias.get(name)):
            if n and n in self.td_record:
                return n, self.td_record[n]
            if n and n in self.typedefs:
                return n, None
        return None, None


# ----------------------------------------------------------------------------
# probes


class Keys:
    def __init__(self):
        self.keys = []
        self.ids = {}

    def add(self, k):
        if k not in self.ids:
            self.ids[k] = len(self.keys)
            self.keys.append(k)
        return self.ids[k]


def elf_sections(obj, want):
    """contents of every section named WANT, in file order"""
    with open(obj, "rb") as f:
        e = f.read()
    shoff, = struct.unpack_from("<Q", e, 0x28)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", e, 0x3a)
    hdrs = [struct.unpack_from("<IIQQQQIIQQ", e, shoff + i * shentsize) for i in range(shnum)]
    stro = hdrs[shstrndx][4]
    out = []
    for h in hdrs:
        nm = e[stro + h[0]:e.index(b"\0", stro + h[0])].decode()
        if nm == want and h[1] != 8:
            out.append(e[h[4]:h[4] + h[5]])
    return out


def parse_records(obj):
    b = b"".join(x + b"\0" * (-len(x) % 8) for x in elf_sections(obj, ".rconf"))
    recs = {}
    i = 0
    while i + 16 <= len(b):
        m, rid, kind, ln = struct.unpack_from("<IIII", b, i)
        if m != MAGIC:
            i += 8
            continue
        v = b[i + 16:i + 16 + ln]
        recs[rid] = int.from_bytes(v, "little") if kind == 1 else v
        i += (16 + ln + 7) & ~7
    return recs


C_PRE = """#include <stddef.h>
#define RCQ(id, e) __asm__ volatile(".pushsection .rconf,\\"a\\"\\n.balign 8\\n" \\
  ".long 0x52434F4E, " #id ", 1, 8, %c0, %c1\\n.popsection" \\
  :: "i"((int)(unsigned)(unsigned long long)(e)), \\
     "i"((int)(unsigned)((unsigned long long)(e) >> 32)))
"""

R_PRE = """#![no_std]
#![allow(warnings)]
#![allow(unpredictable_function_pointer_comparisons)]
use core::mem::{align_of, offset_of, size_of};
#[repr(C, align(8))]
pub struct Q { m: u32, i: u32, k: u32, l: u32, v: u64 }
#[repr(C, align(8))]
pub struct B<const N: usize> { m: u32, i: u32, k: u32, l: u32, v: [u8; N] }
const M: u32 = 0x52434F4E;
const fn fsz<T, F>(_f: unsafe fn(*const T) -> *const F) -> usize { size_of::<F>() }
"""


def build_c(p, items, headers):
    src = os.path.join(p.work, "probe.c")
    obj = os.path.join(p.work, "probe_c.o")
    dropped = {}
    env = dict(os.environ)
    env["LIKEOS_SYSROOT"] = os.path.join(p.work, "no-sysroot")
    inc = "".join("#include <%s>\n" % h for h in headers)
    for _ in range(8):
        body = [C_PRE, inc]
        line_of = {}
        ln = (C_PRE + inc).count("\n") + 1
        statics, asms = [], []
        for kid, cexpr, ctype in items:
            if kid in dropped:
                continue
            if ctype:
                statics.append((kid, "__attribute__((used, section(\".rconf\"), aligned(8))) "
                                "static const struct { unsigned m, i, k, l; union { %s t; "
                                "unsigned char b[sizeof(%s)]; } v; } rc_%d = "
                                "{ 0x52434F4EU, %d, 2, sizeof(%s), { .t = %s } };\n"
                                % (ctype, ctype, kid, kid, ctype, cexpr)))
            else:
                asms.append((kid, "RCQ(%d, %s);\n" % (kid, cexpr)))
        for kid, line in statics:
            body.append(line)
            line_of[ln] = kid
            ln += 1
        body.append("void rc_probe(void)\n{\n")
        ln += 2
        for kid, line in asms:
            body.append(line)
            line_of[ln] = kid
            ln += 1
        body.append("}\n")
        with open(src, "w") as f:
            f.write("".join(body))
        r = run([p.cc, "-c", "-w", "-O2", "-ftrack-macro-expansion=0", "-o", obj, src],
                env=env, check=False)
        if r.returncode == 0:
            return parse_records(obj), dropped
        bad = set()
        for m in re.finditer(r"probe\.c:(\d+):\d+: error: (.*)", r.stderr):
            kid = line_of.get(int(m.group(1)))
            if kid is not None:
                bad.add(kid)
                dropped.setdefault(kid, m.group(2))
        if not bad:
            sys.stderr.write(r.stderr[-4000:])
            raise SystemExit("C probe does not build")
    raise SystemExit("C probe does not converge")


def build_rust(p, items, fnlist):
    dropped = {}
    cargo = os.path.join(p.tc, "bin/cargo")
    for _ in range(12):
        body = [R_PRE]
        line_of = {}
        ln = R_PRE.count("\n") + 1
        for kid, rexpr, rty in items:
            if kid in dropped:
                continue
            if rty:
                body.append("#[used] #[unsafe(link_section = \".rconf\")] static R%d: B<{size_of::<%s>()}> = "
                            "B { m: M, i: %d, k: 2, l: size_of::<%s>() as u32, v: unsafe { core::mem::transmute::<%s, [u8; size_of::<%s>()]>(%s) } };\n"
                            % (kid, rty, kid, rty, rty, rty, rexpr))
            else:
                body.append("#[used] #[unsafe(link_section = \".rconf\")] static R%d: Q = "
                            "Q { m: M, i: %d, k: 1, l: 8, v: (%s) as u64 };\n" % (kid, kid, rexpr))
            line_of[ln] = ("k", kid)
            ln += 1
        live = [f for f in fnlist if ("f", f) not in dropped]
        body.append("#[repr(C)] pub struct FnTab(pub [*const (); %d]);\n" % len(live))
        body.append("unsafe impl Sync for FnTab {}\n")
        body.append("#[used] #[unsafe(link_section = \".rcfn\")] pub static FNS: FnTab = FnTab([\n")
        ln += 3
        for f in live:
            body.append("    libc::%s as *const (),\n" % f)
            line_of[ln] = ("f", f)
            ln += 1
        body.append("]);\n")
        d = write_probe_crate(p, "".join(body))
        r = run([cargo, "rustc", "-q", "--lib", "--message-format=short"] + CARGO_Z +
                ["--target", p.target + ".json", "--", "--emit=obj", "-Ccodegen-units=1"],
                cwd=d, env=cargo_env(p), check=False)
        if r.returncode == 0:
            break
        bad = set()
        for m in re.finditer(r"^src/lib\.rs:(\d+):\d+: error(?:\[\w+\])?: (.*)$", r.stderr, re.M):
            k = line_of.get(int(m.group(1)))
            if k is not None:
                bad.add(k)
                if k[0] == "k":
                    dropped.setdefault(k[1], m.group(2))
                else:
                    dropped.setdefault(k, m.group(2))
        if not bad:
            sys.stderr.write(r.stderr[-6000:])
            raise SystemExit("Rust probe does not build")
    else:
        raise SystemExit("Rust probe does not converge")
    objs = []
    for dp, _, fs in os.walk(os.path.join(p.work, "target", p.target)):
        for f in fs:
            if f.startswith("rconf-") and f.endswith(".o"):
                objs.append((os.path.getmtime(os.path.join(dp, f)), os.path.join(dp, f)))
    obj = sorted(objs)[-1][1]
    recs = parse_records(obj)
    # which symbol each function table slot points at
    syms = {}
    rel = run(["readelf", "-rW", obj]).stdout
    sec = None
    for line in rel.splitlines():
        m = re.match(r"Relocation section '(\S+)'", line)
        if m:
            sec = m.group(1)
            continue
        if sec == ".rela.rcfn":
            f = line.split()
            if len(f) >= 5 and re.match(r"^[0-9a-f]+$", f[0]):
                syms[int(f[0], 16) // 8] = f[4]
    fnsym = {live[i]: s for i, s in syms.items() if i < len(live)}
    return recs, dropped, fnsym


# ----------------------------------------------------------------------------
# comparison


def compat(rc, cc, where):
    """None when the two classes agree, else a reason"""
    if rc is None or cc is None:
        return None
    if cc[0] == "fn" and rc[0] == "ptr":
        return None
    if rc[0] == "int" and cc[0] == "int":
        if rc[1] != cc[1]:
            return "size %d vs C %d" % (rc[1], cc[1])
        if cc[2] is not None and rc[2] != cc[2] and where != "pointee":
            return "%s vs C %s" % ("signed" if rc[2] else "unsigned",
                                   "signed" if cc[2] else "unsigned")
        return None
    if rc[0] == "ptr" and cc[0] == "ptr":
        a, b = rc[1], cc[1]
        if a and b and a[0] == "int" and b[0] == "int" and a[1] != b[1]:
            return "pointee size %d vs C %d" % (a[1], b[1])
        return None
    if {rc[0], cc[0]} == {"ptr", "int"}:
        i = rc if rc[0] == "int" else cc
        return None if i[1] == 8 else "pointer vs %d-byte integer" % i[1]
    if rc[0] == cc[0]:
        return None
    if where == "field" and {rc[0], cc[0]} <= {"rec", "arr", "int", "float", "ptr"}:
        return None      # sizes and offsets are compared by the probes
    if where == "param" and {rc[0], cc[0]} <= {"rec", "int"}:
        return None
    return "%s vs C %s" % (rc[0], cc[0])


def main():
    a = parse_args()
    p = setup_paths(a)
    os.makedirs(p.work, exist_ok=True)
    os.makedirs(os.path.join(p.work, "no-sysroot"), exist_ok=True)
    write_cargo_home(p)

    rs = RustCrate(rustdoc_json(p))
    used = used_names(p)
    flags = c_flags(p)
    headers = header_set(p, flags)
    ch = CHeaders(p, flags, headers)

    keys = Keys()
    citems, ritems = [], []
    meta = {}    # key -> dict(kind, name, used)

    def both(k, cexpr, rexpr, cty=None, rty=None, **m):
        kid = keys.add(k)
        meta[kid] = m
        if cexpr is not None:
            citems.append((kid, cexpr, cty))
        if rexpr is not None:
            ritems.append((kid, rexpr, rty))
        return kid

    report = {"gap": [], "static": [], "notes": []}
    absent = []      # (name, used, width) of constants the C headers lack
    used_items = set()

    # constants
    for n, v in sorted(rs.consts.items()):
        u = n in used
        t = rs.tclass(v["inner"]["constant"]["type"])
        if n.startswith("SYS_"):
            cn = "__NR_" + n[4:]
            if cn not in ch.macros:
                if u:
                    report["gap"].append(("constant", n, "no call number in <asm/unistd.h>"))
                    used_items.add(n)
                continue
        else:
            cn = n
            if cn not in ch.macros and cn not in ch.enums:
                if u:
                    report["gap"].append(("constant", n, "not in the C headers"))
                    used_items.add(n)
                if t and t[0] == "int" and family(n):
                    absent.append((n, u, t[1]))
                continue
        if u:
            used_items.add(n)
        if t and t[0] == "rec":
            rty = "libc::" + t[1]
            crt = t[1]
            cname, _ = ch.record_for("struct", t[1])
            if cname is None:
                continue
            both("C:" + n, cn, "libc::" + n, cty=cname, rty=rty, kind="const", name=n, used=u, bytes=True)
        elif t and t[0] in ("int",):
            both("C:" + n, cn, "libc::" + n, kind="const", name=n, used=u, width=t[1])
        elif t and t[0] == "ptr":
            both("C:" + n, cn, "unsafe { core::mem::transmute::<_, usize>(libc::%s) }" % n,
                 kind="const", name=n, used=u, width=8)

    # type aliases
    for n, v in sorted(rs.aliases.items()):
        u = n in used
        if n in EXT_PRIM or n in ("c_void",):
            pass
        if n not in ch.typedefs:
            # An alias for a record (stat64 = stat) stands for C's struct
            # of that name: compared by size and alignment.
            if ("struct " + n) in ch.records:
                if u:
                    used_items.add(n)
                both("T:%s:size" % n, "sizeof(struct %s)" % n, "size_of::<libc::%s>()" % n,
                     kind="tsize", name=n, used=u)
                both("T:%s:align" % n, "_Alignof(struct %s)" % n, "align_of::<libc::%s>()" % n,
                     kind="talign", name=n, used=u)
                continue
            if u and n not in EXT_PRIM and not n.startswith("c_"):
                report["gap"].append(("type", n, "no typedef in the C headers"))
            continue
        if u:
            used_items.add(n)
        rc = rs.tclass(v["inner"]["type_alias"]["type"])
        cc = c_tclass(qt(ch.typedefs[n]["type"]))
        both("T:%s:size" % n, "sizeof(%s)" % n, "size_of::<libc::%s>()" % n, kind="tsize", name=n, used=u)
        both("T:%s:align" % n, "_Alignof(%s)" % n, "align_of::<libc::%s>()" % n, kind="talign", name=n, used=u)
        why = compat(rc, cc, "type")
        if why:
            report["static"].append((u, "type %s: %s" % (n, why)))

    # structs and unions
    for n, (k, v) in sorted(rs.records.items()):
        u = n in used
        cname, crec = ch.record_for(k, n)
        if cname is None:
            if u:
                report["gap"].append(("struct", n, "no such type in the C headers"))
            continue
        if u:
            used_items.add(n)
        both("S:%s:size" % n, "sizeof(%s)" % cname, "size_of::<libc::%s>()" % n, kind="ssize", name=n, used=u)
        both("S:%s:align" % n, "_Alignof(%s)" % cname, "align_of::<libc::%s>()" % n, kind="salign", name=n, used=u)
        inner = v["inner"][k]
        fids = []
        if k == "struct":
            kind = inner["kind"]
            if "plain" in kind:
                fids = kind["plain"]["fields"]
        else:
            fids = inner.get("fields", [])
        cfields = ch.fields(crec) if crec else {}
        rnames = set()
        for fid in fids:
            fi = rs.item(fid)
            if not fi or fi.get("visibility") != "public":
                continue
            fname = fi["name"]
            rnames.add(fname)
            rc = rs.tclass(fi["inner"]["struct_field"])
            cfname = FIELD_ALIAS.get((n, fname), fname[:-1] if fname.endswith("_") else fname)
            if cfname != fname and cfname in cfields:
                cexpr_name = cfname
                cc = c_tclass(cfields[cfname])
            elif fname in cfields:
                cexpr_name = fname
                cc = c_tclass(cfields[fname])
            elif fname in ch.macros and re.match(r"^[A-Za-z_][\w.]*$", ch.macros[fname]):
                cexpr_name = fname
                cc = None
            elif fname.endswith("_nsec") and fname[:-5] in ch.macros and \
                    ch.macros[fname[:-5]].endswith(".tv_sec"):
                cexpr_name = ch.macros[fname[:-5]][:-len("tv_sec")] + "tv_nsec"
                cc = ("int", 8, True)
            elif (n, fname) in ANON_MEMBER:
                report["notes"].append("%s.%s: names a member C leaves anonymous" % (n, fname))
                continue
            else:
                if not fname.startswith("_") and crec is not None:
                    report["static"].append((u, "%s.%s: no such field in C %s" % (n, fname, cname)))
                continue
            both("F:%s.%s:off" % (n, fname), "offsetof(%s, %s)" % (cname, cexpr_name),
                 "offset_of!(libc::%s, %s)" % (n, fname), kind="foff", name=n, used=u)
            # A C flexible array member (`iv[]') has no size; the Rust side
            # stands for it with a zero-length array.  The offset is all
            # there is to compare.
            ctxt = re.sub(r"\s+", "", str(cfields.get(cexpr_name, "")))
            if ctxt.endswith("[]") and rc and rc[0] == "arr" and str(rc[2]) == "0":
                continue
            half = "/ 2" if (n, fname) in LOW_HALF else ""
            if half:
                if cc and cc[0] == "int" and rc and rc[0] == "int" and cc[1] == 2 * rc[1]:
                    cc = ("int", rc[1], rc[2])
                else:
                    report["static"].append((u, "%s.%s: not the low half of the C member" % (n, fname)))
            both("F:%s.%s:size" % (n, fname),
                 "sizeof(((%s *)0)->%s) %s" % (cname, cexpr_name, half),
                 "fsz(|p: *const libc::%s| unsafe { &raw const (*p).%s })" % (n, fname),
                 kind="fsize", name=n, used=u)
            why = compat(rc, cc, "field")
            if why:
                report["static"].append((u, "%s.%s: %s" % (n, fname, why)))
        rnames |= {FIELD_ALIAS.get((n, x), x[:-1] if x.endswith("_") else x) for x in rnames}
        for cf in sorted(cfields):
            if cf not in rnames and not cf.startswith("_") and fids and \
                    not inner.get("has_stripped_fields"):
                report["notes"].append("%s: C field %s has no Rust field" % (n, cf))

    # macro functions, sampled
    statuses = [0, 1, 9, 0x8b, 0x100, 0x2a00, 0x137f, 0xffff, 0x57f, 0x13f, 0x80]
    samples = {
        "WIFEXITED": statuses, "WEXITSTATUS": statuses, "WIFSIGNALED": statuses,
        "WTERMSIG": statuses, "WIFSTOPPED": statuses, "WSTOPSIG": statuses,
        "WIFCONTINUED": statuses, "WCOREDUMP": statuses,
        "CMSG_LEN": [0, 1, 4, 12, 13, 100], "CMSG_SPACE": [0, 1, 4, 12, 13, 100],
        "CMSG_ALIGN": [0, 1, 7, 8, 9],
    }
    for n, args in samples.items():
        if n not in rs.cfns:
            continue
        u = n in used
        if n not in ch.fmacros and n not in ch.funcs:
            if u:
                report["gap"].append(("macro", n, "not in the C headers"))
            continue
        if u:
            used_items.add(n)
        out = rs.cfns[n]["inner"]["function"]["sig"].get("output")
        isbool = out == {"primitive": "bool"}
        for x in args:
            both("M:%s:%d" % (n, x), "%s(%d)" % (n, x), "unsafe { libc::%s(%d as _) }" % (n, x),
                 kind="mfn", name=n, used=u, bool=isbool)
    for n, args in (("makedev", [(0, 0), (8, 1), (259, 65537), (0xfff, 0xfffff)]),):
        if n in rs.cfns and (n in ch.fmacros or n in ch.funcs):
            u = n in used
            for x, y in args:
                both("M:%s:%d,%d" % (n, x, y), "%s(%d, %d)" % (n, x, y),
                     "libc::%s(%d, %d)" % (n, x, y), kind="mfn", name=n, used=u)

    # functions: signatures statically, presence via the symbols the probe links
    fnlist = []
    fninfo = {}
    for n, v in sorted(rs.funcs.items()):
        u = n in used
        if u:
            used_items.add(n)
        fnlist.append(n)
        sig = v["inner"]["function"]["sig"]
        cf = ch.funcs.get(n)
        if cf is None:
            fninfo[n] = u
            continue
        fninfo[n] = u
        cparams = [c for c in cf.get("inner", []) if c.get("kind") == "ParmVarDecl"]
        ctype = cf["type"]["qualType"]
        cret = ctype.split("(")[0].strip() if not ctype.startswith(("int (*", "void (*")) else ctype
        m = re.match(r"^(.*?)\s*\((.*)\)$", ctype)
        if len(cparams) != len(sig["inputs"]):
            if not (len(sig["inputs"]) == 0 and len(cparams) == 0):
                report["static"].append((u, "fn %s: %d parameters vs C %d"
                                         % (n, len(sig["inputs"]), len(cparams))))
            continue
        if bool(sig.get("is_c_variadic")) != bool(cf.get("variadic")):
            report["static"].append((u, "fn %s: variadic mismatch" % n))
        for i, ((pn, pt), cp) in enumerate(zip(sig["inputs"], cparams)):
            why = compat(rs.tclass(pt), c_tclass(qt(cp["type"])), "param")
            if why:
                report["static"].append((u, "fn %s: parameter %d (%s): %s" % (n, i + 1, pn, why)))
        rret = rs.tclass(sig["output"]) if sig.get("output") else ("void",)
        if sig.get("output") is None:
            rret = ("void",)
        cret_t = None
        rett = cf["type"].get("desugaredQualType", ctype)
        mm = re.match(r"^(.*?)\s*\(", rett)
        if mm and not rett.startswith(("int (*", "void (*", "char *(*")):
            cret_t = c_tclass(mm.group(1))
        why = compat(rret, cret_t, "ret")
        if why:
            report["static"].append((u, "fn %s: return: %s" % (n, why)))

    cvals, cdrop = build_c(p, citems, headers)

    # A constant LikeOS does not define must not carry the value of another
    # name of the same family that it does define: the call would act on the
    # wrong thing instead of failing.
    errno_names = set()
    one = os.path.join(p.work, "one.c")
    with open(one, "w") as f:
        f.write("#include <errno.h>\n")
    for line in run([p.clang] + flags + ["-E", "-dM", one]).stdout.splitlines():
        m = re.match(r"#define (E[A-Z0-9]+) ", line)
        if m:
            errno_names.add(m.group(1))
    cval_by_name = {}
    for kid, m in meta.items():
        if m["kind"] == "const" and kid in cvals and not m.get("bytes"):
            if family(m["name"]) == "E" and m["name"] not in errno_names:
                continue
            cval_by_name[m["name"]] = cvals[kid]
    fam_vals = {}
    for nm, v in cval_by_name.items():
        if family(nm):
            fam_vals.setdefault(family(nm), {}).setdefault(v & 0xffffffff, []).append(nm)
    for n, u, w in absent:
        kid = keys.add("A:" + n)
        meta[kid] = {"kind": "absent", "name": n, "used": u, "width": w}
        ritems.append((kid, "libc::" + n, None))
    rvals, rdrop, fnsym = build_rust(p, ritems, fnlist)
    for kid, m in meta.items():
        if m["kind"] != "absent" or kid not in rvals:
            continue
        v = rvals[kid] & 0xffffffff
        hit = [x for x in fam_vals.get(family(m["name"]), {}).get(v, []) if x != m["name"]]
        expr = rs.consts[m["name"]]["inner"]["constant"]["const"].get("expr", "")
        hit = [x for x in hit if x not in re.findall(r"\w+", expr)]   # aliases are fine
        if hit:
            report["static"].append((m["used"], "%s: not a LikeOS name, but its value %#x is LikeOS's %s"
                                     % (m["name"], v, "/".join(sorted(hit)))))
    # every call number the kernel has must be there, and only those
    c_sys = {m[5:] for m in ch.macros if m.startswith("__NR_")}
    r_sys = {n[4:] for n in rs.consts if n.startswith("SYS_")}
    for n in sorted(c_sys - r_sys):
        report["static"].append((True, "SYS_%s: the kernel has the call, the crate lacks it" % n))
    for n in sorted(r_sys - c_sys):
        report["static"].append((True, "SYS_%s: the crate has it, the kernel lacks the call" % n))

    # exported symbols
    exported = set()
    for so in (p.libc_so, p.rtld_so):
        out = run(["nm", "-D", "--defined-only", so]).stdout
        for line in out.splitlines():
            f = line.split()
            if len(f) >= 3:
                exported.add(f[2].split("@")[0])

    # opaque Rust types (zero-sized stand-ins for types only used behind
    # pointers) have no layout to compare
    opaque = set()
    for kid, m in meta.items():
        if m["kind"] == "ssize" and rvals.get(kid) == 0:
            opaque.add(m["name"])
    fails, other, where = [], [], []
    for kid, m in meta.items():
        k = keys.keys[kid]
        cv, rv = cvals.get(kid), rvals.get(kid)
        if cv is None or rv is None or m["kind"] == "absent":
            continue
        if m["kind"] in ("ssize", "salign", "foff", "fsize") and m["name"] in opaque:
            continue
        if m.get("bool"):
            cv, rv = int(cv != 0), int(rv != 0)
        if m.get("bytes"):
            ok = cv == rv
            cvs, rvs = cv.hex(), rv.hex()
        elif m["kind"] == "const":
            mask = (1 << (8 * m["width"])) - 1
            ok = (cv & mask) == (rv & mask)
            cvs, rvs = hex(cv & mask), hex(rv & mask)
        else:
            ok = cv == rv
            cvs, rvs = str(cv), str(rv)
        if not ok:
            (fails if m["used"] else other).append("%s: Rust %s, C %s" % (k, rvs, cvs))
            where.append({"key": k, "rust": rvs, "c": cvs, "used": m["used"],
                          "span": rs.span(m["name"])})
    for u, s in report["static"]:
        (fails if u else other).append(s)

    missing_syms, missing_unused = [], []
    for n in fnlist:
        s = fnsym.get(n)
        if s is None:
            continue
        if s not in exported:
            (missing_syms if fninfo.get(n) else missing_unused).append(
                "fn %s: symbol %s is not exported by libc.so or ld-likeos.so" % (n, s))

    dropped_used = []
    for kid, why in rdrop.items():
        if isinstance(kid, tuple):
            continue
        if meta[kid]["used"] and kid in cvals:
            dropped_used.append("%s: Rust side does not build: %s" % (keys.keys[kid], why))
    for kid, why in cdrop.items():
        if meta[kid]["used"] and kid in rvals:
            dropped_used.append("%s: C side does not build: %s" % (keys.keys[kid], why))

    compared = sum(1 for kid in meta if kid in cvals and kid in rvals)
    compared_used = sum(1 for kid in meta if kid in cvals and kid in rvals and meta[kid]["used"])
    print("rustconf: %d headers, %d used libc names in the sources" % (len(headers), len(used)))
    print("rustconf: %d used items on the target (%d constants, %d types, %d records, %d functions)"
          % (len(used_items),
             sum(1 for n in used_items if n in rs.consts),
             sum(1 for n in used_items if n in rs.aliases),
             sum(1 for n in used_items if n in rs.records),
             sum(1 for n in used_items if n in rs.funcs)))
    print("rustconf: %d probe records compared (%d for used items), %d functions linked"
          % (compared, compared_used, len(fnsym)))
    gaps = sorted(set(report["gap"]))
    unused_c = [n for n in fnlist if fninfo.get(n) and n not in ch.funcs]
    with open(os.path.join(p.work, "cvalues.json"), "w") as f:
        json.dump({m["name"]: cvals[kid] for kid, m in meta.items()
                   if m["kind"] == "const" and kid in cvals and not m.get("bytes")}, f, indent=0)
    with open(os.path.join(p.work, "mismatches.json"), "w") as f:
        json.dump(where, f, indent=1)
    with open(os.path.join(p.work, "report.txt"), "w") as f:
        f.write("== C library gaps (used by std or the vendored crates)\n")
        for g in gaps:
            f.write("%s %s: %s\n" % g)
        for n in unused_c:
            f.write("function %s: no prototype in the C headers\n" % n)
        f.write("\n== missing symbols of used functions\n")
        f.writelines(s + "\n" for s in missing_syms)
        f.write("\n== missing symbols of functions not used\n")
        f.writelines(s + "\n" for s in missing_unused)
        f.write("\n== mismatches on items not used\n")
        f.writelines(s + "\n" for s in other)
        f.write("\n== used items that did not build on one side\n")
        f.writelines(s + "\n" for s in dropped_used)
        f.write("\n== items that did not build on the Rust side\n")
        for kid, why in sorted(rdrop.items(), key=str):
            f.write("%s: %s\n" % (kid[1] if isinstance(kid, tuple) else keys.keys[kid], why))
        f.write("\n== items that did not build on the C side\n")
        for kid, why in sorted(cdrop.items()):
            f.write("%s: %s\n" % (keys.keys[kid], why))
        f.write("\n== notes\n")
        f.writelines(s + "\n" for s in report["notes"])
    print("rustconf: %d gaps, %d missing symbols (%d more of unused functions), "
          "%d mismatches on unused items (details in %s)"
          % (len(gaps) + len(unused_c), len(missing_syms), len(missing_unused), len(other),
             os.path.join(p.work, "report.txt")))
    if a.verbose:
        for s in other:
            print("  other: " + s)
    for s in dropped_used:
        print("WARN " + s)
    if fails:
        for s in sorted(fails):
            print("FAIL " + s)
        print("rustconf: %d mismatches" % len(fails))
        return 1
    print("rustconf: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
