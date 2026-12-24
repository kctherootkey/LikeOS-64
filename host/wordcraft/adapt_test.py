#!/usr/bin/env python3
# The scripts that fit WordCraft and its crates into LikeOS, on small made-up
# trees: what they change, and that they stop where a place is missing.
#
# Copyright (C) 2026 The LikeOS Project

import hashlib
import json
import pathlib
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[2]
PORT = ROOT / "ports/xorg/packages"
CRATES = PORT / "rust/adapt_crates.py"


def crate(where, name, files, package="sum"):
    d = where / name
    sums = {}
    for path, text in files.items():
        f = d / path
        f.parent.mkdir(parents=True, exist_ok=True)
        f.write_text(text)
        sums[path] = hashlib.sha256(text.encode()).hexdigest()
    (d / ".cargo-checksum.json").write_text(
        json.dumps({"files": sums, "package": package}))
    return d


RUSTIX = {
    "src/system.rs": "Self::to_cstr(self.0.domainname.as_ptr().cast())",
    "src/ioctl/mod.rs": 'any(target_env = "gnu", target_env = "uclibc") '
                        'not(target_env = "gnu"),',
    "src/termios/types.rs":
        "/// `VSWTC`\n#[cfg(not(any(\n bsd,\n)))]\npub const VSWTC: Self\n"
        "#[cfg(not(any(\n bsd,\n)))]\nSelf::VSWTC => write!()\n"
        + 'target_env = "musl"\n' * 20,
    "src/backend/libc/fs/dir.rs": "d_off: dirent.d_off,",
    "src/backend/libc/net/msghdr.rs": 'not(target_env = "musl")',
}
LIKEOS = "src/unix/linux_like/linux/likeos/mod.rs"


class Crates(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        top = pathlib.Path(self.tmp.name)
        self.vendor, self.rust = top / "vendor", top / "rust"
        self.cargo = top / "cargo"
        for d in (self.vendor, self.rust, self.cargo):
            d.mkdir()
        crate(self.rust, "libc-0.2.191", {
            "Cargo.toml": '[package]\nname = "libc"\nversion = "0.2.191"\n',
            LIKEOS: "pub const RLIMIT_CPU: c_int = 0;\n"}, "ported")
        crate(self.rust, "unwinding-0.2.8", {"Cargo.toml": ""})
        crate(self.vendor, "libc-0.2.200", {
            "Cargo.toml": '[package]\nname = "libc"\nversion = "0.2.200"\n'},
            "locked")
        crate(self.vendor, "rustix-1.1.6", RUSTIX)
        sources = self.cargo / "git/checkouts/harfbuzz-1/abc"
        build = 'file("../../src/harfbuzz-subset.cc")'
        inside = sources / "rust/harfbuzz-subset-sys"
        inside.mkdir(parents=True)
        (inside / "build.rs").write_text(build)
        (sources / "src").mkdir()
        (sources / "src/harfbuzz-subset.cc").write_text("//")
        crate(self.vendor, "harfbuzz-subset-sys-0.1.0", {"build.rs": build})

    def run_it(self):
        return subprocess.run([sys.executable, str(CRATES), str(self.vendor),
                               str(self.rust), str(self.cargo)],
                              capture_output=True, text=True)

    def test_everything(self):
        before = {p: p.read_bytes() for p in self.rust.rglob("*") if p.is_file()}
        r = self.run_it()
        self.assertEqual(r.returncode, 0, r.stderr)
        libc = self.vendor / "libc-0.2.200"
        self.assertIn('version = "0.2.200"', (libc / "Cargo.toml").read_text())
        text = (libc / LIKEOS).read_text()
        self.assertEqual(text.count("RLIMIT_CPU:"), 1)
        self.assertIn("pub const RLIMIT_NOFILE: c_int = 7;", text)
        self.assertIn("pub const SYS_statx: c_long = -1;", text)
        self.assertEqual(json.loads((libc / ".cargo-checksum.json")
                                    .read_text())["package"], "locked")
        # The standard library's own are there as well.
        self.assertTrue((self.vendor / "libc-0.2.191").is_dir())
        self.assertTrue((self.vendor / "unwinding-0.2.8").is_dir())
        x = self.vendor / "rustix-1.1.6/src"
        self.assertNotIn("likeos", (x / "backend/libc/net/msghdr.rs").read_text())
        self.assertEqual((x / "termios/types.rs").read_text().count("likeos"), 22)
        self.assertTrue((self.vendor / "harfbuzz-subset-sys-0.1.0/outside"
                         "/harfbuzz-subset.cc").is_file())
        # Every sum cargo compares is the one of the file.
        for d in self.vendor.iterdir():
            if d.is_dir():
                sums = json.loads((d / ".cargo-checksum.json").read_text())
                for path, want in sums["files"].items():
                    have = hashlib.sha256((d / path).read_bytes()).hexdigest()
                    self.assertEqual(have, want, d / path)
        # The toolchain is Chromium's: not a byte of it changes.
        after = {p: p.read_bytes() for p in self.rust.rglob("*") if p.is_file()}
        self.assertEqual(before, after)
        # A second run finds it done.
        self.assertEqual(self.run_it().stdout, "")

    def test_a_missing_place_stops_it(self):
        (self.vendor / "rustix-1.1.6/src/system.rs").write_text("")
        r = self.run_it()
        self.assertNotEqual(r.returncode, 0)
        self.assertIn("no NIS domain", r.stderr)


class NeutralPaths(unittest.TestCase):
    def run_on(self, data, *pairs):
        tool = (pathlib.Path(__file__).resolve().parents[2] /
                "ports/xorg/packages/rust/neutral_paths.py")
        with tempfile.TemporaryDirectory() as tmp:
            program = pathlib.Path(tmp) / "program"
            program.write_bytes(data)
            program.chmod(0o755)
            done = subprocess.run(
                [sys.executable, str(tool), str(program), "/home/me", *pairs],
                capture_output=True, text=True)
            self.assertEqual(program.stat().st_mode & 0o777, 0o755)
            return done.returncode, program.read_bytes()

    def test_same_length_and_nothing_left(self):
        before = b"\0a/home/me/src/x.rs\0/home/me/src/deps/y\0"
        code, after = self.run_on(before, "/home/me/src=/usr/src",
                                  "/home/me/src/deps=/usr/deps")
        self.assertEqual(code, 0)
        self.assertEqual(len(after), len(before))
        self.assertNotIn(b"/home/me", after)
        self.assertEqual(after.count(b"\0"), before.count(b"\0"))
        self.assertIn(b"src/x.rs\0", after)
        self.assertIn(b"deps/y\0", after)

    def test_a_path_left_is_an_error(self):
        before = b"/home/me/other/z"
        code, after = self.run_on(before, "/home/me/src=/usr/src")
        self.assertNotEqual(code, 0)
        self.assertEqual(after, before)

    def test_a_longer_neutral_path_is_an_error(self):
        code, _ = self.run_on(b"/home/me/a", "/home/me/a=/usr/src/longer")
        self.assertNotEqual(code, 0)


class JoinSegments(unittest.TestCase):
    R, RW, RX = 4, 6, 5

    def run_on(self, *segments):
        """Segments as (rights, address, size), at the same place in the file;
        what they are afterwards, or None when the program is refused."""
        tool = (pathlib.Path(__file__).resolve().parents[2] /
                "ports/xorg/packages/rust/join_segments.py")
        header = struct.Struct("<IIQQQQQQ")
        data = bytearray(0x8000)
        data[:6] = b"\x7fELF\x02\x01"
        struct.pack_into("<Q", data, 32, 64)
        struct.pack_into("<HH", data, 54, header.size, len(segments))
        for i, (rights, address, size) in enumerate(segments):
            header.pack_into(data, 64 + i * header.size, 1, rights, address,
                             address, address, size, size, 0x1000)
        with tempfile.TemporaryDirectory() as tmp:
            program = pathlib.Path(tmp) / "program"
            program.write_bytes(data)
            done = subprocess.run([sys.executable, str(tool), str(program)],
                                  capture_output=True, text=True)
            after = program.read_bytes()
        if done.returncode:
            self.assertEqual(after, bytes(data))
            return None
        found = []
        for i in range(struct.unpack_from("<H", after, 56)[0]):
            _, rights, offset, address, _, size, memory, _ = \
                header.unpack_from(after, 64 + i * header.size)
            self.assertEqual((offset, size), (address, memory))
            found.append((rights, address, size))
        return found

    def test_one_segment_for_a_shared_page(self):
        self.assertEqual(
            self.run_on((self.R, 0, 0x1a48), (self.RX, 0x1a50, 0x2000),
                        (self.RW, 0x5000, 0x10)),
            [(self.RX, 0, 0x3a50), (self.RW, 0x5000, 0x10)])
        self.assertEqual(
            self.run_on((self.R, 0, 0x1a48), (self.RX, 0x1a50, 0x2000),
                        (self.R, 0x3a80, 0x100)),
            [(self.RX, 0, 0x3b80)])

    def test_separate_pages_stay(self):
        segments = [(self.R, 0, 0x1000), (self.RX, 0x1000, 0x1200),
                    (self.RW, 0x3800, 0x100)]
        self.assertEqual(self.run_on(*segments), segments)

    def test_a_writable_page_is_refused(self):
        self.assertIsNone(
            self.run_on((self.RX, 0, 0x1a48), (self.RW, 0x1a50, 0x2000)))


if __name__ == "__main__":
    unittest.main()
