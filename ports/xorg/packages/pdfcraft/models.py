#!/usr/bin/env python3
# Put the models of PdfCraft's text recognition into a directory, with the
# licence of each and a file that names their makers.
#
# They are not in PdfCraft's archive.  Its ATTRIBUTION.toml says where they
# are and what their bytes have to be, so a new release brings its own; what
# was fetched before stays in CACHE.
#
# Usage:  models.py PDFCRAFT-TREE CACHE DESTINATION
#
# Copyright (C) 2026 The LikeOS Project

import hashlib
import pathlib
import re
import shutil
import subprocess
import sys
import tomllib


def fetched(url, want, cache):
    """The file with the SHA-256 WANT, from the cache or else from URL."""
    if not re.fullmatch(r"[0-9a-f]{64}", want) or \
            not url.startswith("https://"):
        sys.exit(f"models: no address with a checksum: {url} {want}")
    path = cache / want
    if not path.exists():
        cache.mkdir(parents=True, exist_ok=True)
        part = cache / (want + ".part")
        print(f"models: fetching {url}")
        subprocess.run(["curl", "-fsSL", "--proto", "=https",
                        "--connect-timeout", "20", "--retry", "2",
                        "-o", part, "--", url], check=True)
        have = hashlib.sha256(part.read_bytes()).hexdigest()
        if have != want:
            part.unlink()
            sys.exit(f"models: {url} has changed: {have}, expected {want}")
        part.rename(path)
    return path


def main():
    if len(sys.argv) != 4:
        sys.exit("usage: models.py PDFCRAFT-TREE CACHE DESTINATION")
    tree, cache, dest = (pathlib.Path(a) for a in sys.argv[1:])
    listed = tomllib.loads((tree / "ATTRIBUTION.toml").read_text())
    models = [f for f in listed.get("fetched", []) if f["kind"] == "model"]
    if not models:
        sys.exit("models: ATTRIBUTION.toml names none; look what that became")
    credits = ["PdfCraft's text recognition uses these models, unmodified."]
    dest.mkdir(parents=True, exist_ok=True)
    for f in models:
        name = f["file"]
        if pathlib.PurePath(name).name != name:
            sys.exit(f"models: not a file name: {name}")
        shutil.copyfile(fetched(f["url"], f["sha256"], cache), dest / name)
        shutil.copyfile(fetched(f["licence_url"], f["licence_sha256"], cache),
                        dest / f"{name}.LICENCE.txt")
        credits.append(f"\n{name}\n  {f['title']}\n  by {f['author']}\n"
                       f"  from {f['source']}\n  licence: {f['licence']} "
                       f"({f['licence_url']}; full text in "
                       f"{name}.LICENCE.txt)")
    (dest / "ATTRIBUTION.txt").write_text("\n".join(credits) + "\n")


if __name__ == "__main__":
    main()
