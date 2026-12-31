# Making LikeOS packages

Copyright (C) 2026 The LikeOS Project

A package is made from a recipe, `packages/<name>/recipe.json`, by
`host/lpkg-build.py`.  What comes out is described in [FORMAT.md](FORMAT.md).
This file is about what goes in.

## The builder

    host/lpkg-build.py keygen
    host/lpkg-build.py build packages/<name>... --out packages/out/potato --system-libs DIR...
    host/lpkg-build.py index packages/out/potato
    host/lpkg-build.py sources packages/out/potato
    host/lpkg-build.py verify packages/out/potato/*.lpkg
    host/lpkg-build.py system OUT

It needs Python 3.12 and, for Ed25519, either the Python package
`cryptography` or the `openssl` command.

**keygen** makes the release key, once.  The private half goes to
`$LIKEPKG_SIGNING_DIR` (`~/.config/likeos-signing` if that is not set),
readable by its owner only; the public half to
`res/etc/likeos/packages/keys/likeos.pub`, which is in the tree and in every
image.  An existing key is never replaced.  When the tree has a public key and
the private one is missing or a different one, it stops: every LikeOS system
out there trusts the key in the tree, so the right thing is to bring back the
private key from its backup.  **Keep a backup of that directory.  Without the
key no installed system accepts another update.**

**build** collects the files, checks them, strips them (`NO_STRIP=1` or
`NO_STRIP_USER=1` keeps the symbols), signs the package and writes it to
the directory `--out`, `packages/out/<codename>` for a release.  The same recipe, files and `SOURCE_DATE_EPOCH` give
the same bytes.  `--system-libs` names the directories with the libraries
LikeOS itself has, normally `build/ext4_staging/lib`.  `--source NAME=DIR`
moves one of the sources below.

**index** checks every package in a directory and writes `index.json`, its
signature, `icons/` and `screenshots/`.  That directory is what is uploaded to
the repository, into the directory of the release: LikeOS 0.2.10 has the
codename `potato` and looks in `https://packages.systemtrap.com/potato`.  The
serial of the index rises when the packages change and stays when they do not.

**sources** writes `sources/<package>-<version>.tar` beside the packages: the
unchanged upstream archives, the patches and the build scripts of every
package whose recipe has `sources`.  Most of these programs are under the GNU
licences: whoever passes on the packages has to offer this source code too, so
the directory is uploaded with them.  Chromium's upstream archive (4.8 GB) is
not in its file, `packages.list` in there says where it is.

**verify** reads packages back with none of the code that wrote them, as
strictly as the format allows.  `--keys` names the trusted keys.

**system** writes `system.json` from `system-provides.json`: the parts of
LikeOS packages may depend on, by name and version.  The versions come from
the port manifests, so they cannot be forgotten.  LikeOS's own version is
`LIKEOS_VERSION`; in a package version `-` starts the revision, so
`0.2.9-HEAD` is written `0.2.9~HEAD`, which sorts before `0.2.9`.

## In the build

`packages/packages.mk`, a part of the top-level Makefile, runs all of this:

- `make` builds the packages that are on the image and `make packages` the
  others, one after the other.  Both build the ones that are missing in
  `packages/out/<codename>` (`packages/out/potato` for LikeOS 0.2.10) and leave the rest alone, whatever changed in their
  sources; they say which ones are older than what they are made from.
- `make distclean` deletes the ones on the image, `make packages clean` the
  others and what they were built from; `make clean` keeps all of them.  Those
  of other releases and the downloads stay.
- To build one again, delete its file and run the command that builds it.
- `make BUILD_PACKAGES=1` builds all of the image's again, `make packages
  BUILD_PACKAGES=1` all of the others, those from source.
- The first build makes the signing key.  On a second computer, bring the
  key's directory along: the public key in the tree and it belong together.

The packages named in `PACKAGES_PREINSTALLED` are on the image from the
start: `host/stage-packages.sh` installs them into the staging tree with
likepkg itself.  What the image's ports install for them is kept out of the
system by `ports/xorg/packaged.sh`.  `host/test-packages.sh` checks all of it
on a copy of the staged image.

**A new version**: raise `version` in the recipe (the part after `-` when only
the package changes), delete the old file, run `make packages` (`make` for one
on the image), upload
`packages/out/<codename>` as the repository's directory of the same name.

**A new release of LikeOS**: `LIKEOS_VERSION` and `CODENAME` in the top-level
Makefile.  `/etc/likeos-release` and the address in
`/etc/likeos/packages/repositories.conf` follow from them.  The directory with
the new codename has to be in the repository before the first system asks.

## The recipe

JSON, unknown members are errors, and a `"comment"` is allowed nearly
everywhere.  The members with the meaning they have in the manifest:

`id`, `name`, `version`, `architecture` (`x86_64` if missing), `type`,
`publisher` (The LikeOS Project), `summary`, `description` (a text, or a list
of paragraphs), `category`, `homepage`, `license`, `provides`, `conflicts`,
`entrypoint`, `desktop_entry`, `icon`.

The `id` is the domain of whoever makes the program, reversed, and its name:
`com.google.chromium`, `org.xfce.mousepad`; `net.likeos.<name>` only for what
LikeOS itself is the origin of.  An id is never changed once people have the
package: a different id is a different package.

And these:

| Member | Meaning |
|---|---|
| `upstream` | `{"list": "ports/.../packages.list", "package": "name"}`: the version without its revision has to be the one this port manifest builds |
| `license_files` | the licence texts, put together as `metadata/LICENSE` |
| `metadata` | `{"icon", "icon_cde", "screenshot"}`: PNG files; the icons 128x128 |
| `files` | the package's tree, see below |
| `install` | the manifest's list; a `source` may be a pattern, then `path` ends in `/` and gets the part below the fixed start of the pattern |
| `dependencies` | `[{"name", "version", "reason"}]`, see below |
| `sources` | patterns, from the top of the tree, of what has to be offered as the source code |
| `private_libraries` | patterns of files in `lib/` of a library package that other packages are not to use |

Raise the revision (`3.72.1-1`, `3.72.1-2`) when a package changes and its
upstream version does not: an update is only offered for a higher version.

### Sources

A file is named `SOURCE:path`.  Without a source it is in the recipe's
directory.

| Source | Directory |
|---|---|
| `tree` | the source tree |
| `sysroot` | `build/xorg-sysroot`, where the X.Org and GTK3 ports are installed |
| `openssh` | `build/openssh` |
| `overlay` | `ports/xorg/packages/.sysroot`, the ports made only for packages |
| `chromium` | the output directory of the Chromium build |

### files

    { "from": "overlay:usr/bin/filezilla", "to": "bin/" }
    { "from": "overlay:usr/lib/libfoo.so.*", "to": "lib/", "links": "keep" }
    { "link": "lib/libfoo.so.1", "target": "libfoo.so.1.2" }

`from` is a file, a directory (with all below it) or a pattern with `*`, `?`,
`[...]` and `**`.  `to` is the new name, or a directory when it ends in `/`;
files found by a pattern or in a directory keep the path they have below its
fixed part.  Optional members: `exclude` (patterns, a directory's name leaves
out all of it), `optional` (nothing found is not an error), `mode` (`"0644"`
or `"0755"`; otherwise 0755 for what is executable and 0644 for the rest),
`strip` (`false` leaves a file alone), `links` (`"keep"`; otherwise a link is
replaced by what it points to) and `replace` (`[["old", "new"], ...]`, each of
which must occur).

### Libraries

Every shared library directly in `lib/` of a library package gets its link
`/usr/lib/likeos/lib/<soname>` in the manifest by itself.

The builder refuses a package when

- a library a program or library names (`DT_NEEDED`) is not in the package
  where the loader finds it, not in a package it depends on, and not in
  LikeOS;
- that library belongs to a package, or to a part of LikeOS listed in
  `system-provides.json`, which is not among the dependencies;
- a dependency with libraries is there and nothing uses it.  A program that is
  started, or a module that is loaded at run time, cannot be seen: say so with
  `"reason"`;
- a dependency does not accept the version there is;
- a symbol is used that no library defines.

## Ports that exist only as packages

`ports/xorg/packages` builds wxWidgets, libfilezilla, Argon2, fzssh and
FileZilla into a directory of its own (`fetch.sh`, then `build.sh`), so that
nothing of them gets into the image.  The icons of FileZilla are drawn by
`filezilla/draw-icons.py`.

WordCraft, GridCraft, PdfCraft, DeckCraft, LightCraft, PhotoCraft, FilmCraft,
SoundCraft, EffectCraft and VectorCraft are there too, Rust programs by the same
makers.  They are compiled with the Rust compiler of the Chromium port, which is
only read: the crates and LikeOS's changes to them are these ports' own
(`rust/adapt_crates.py`, and `adapt.py` in the directory of each port).  Their
icons are drawn by the `draw-icons.py` of each package.

**A new release** of one of them takes one command,

    ports/xorg/packages/wordcraft/update.sh --build
    ports/xorg/packages/gridcraft/update.sh --build
    ports/xorg/packages/pdfcraft/update.sh --build
    ports/xorg/packages/deckcraft/update.sh --build
    ports/xorg/packages/lightcraft/update.sh --build
    ports/xorg/packages/photocraft/update.sh --build
    ports/xorg/packages/filmcraft/update.sh --build
    ports/xorg/packages/soundcraft/update.sh --build
    ports/xorg/packages/effectcraft/update.sh --build
    ports/xorg/packages/vectorcraft/update.sh --build
    ports/xorg/packages/gimp/update.sh --build
    ports/xorg/packages/libreoffice/update.sh --build
    ports/xorg/packages/thunderbird/update.sh --build

which finds the newest stable release, puts it into the port, compiles it and
makes and signs the package.  Without `--build` it stops before compiling, with
`--check` it only says what there is, and a version as argument takes that one.
What LikeOS changes in the programs is found by pattern, not by line number;
when a release changes one of those places, the script names it and leaves the
port as it was.  For a change of the package alone raise the revision in its
`recipe.json`.

They are linked with thin link-time optimisation, which takes a machine with
12 GB of memory; `WORDCRAFT_LTO=false`, `GRIDCRAFT_LTO=false`,
`PDFCRAFT_LTO=false`, `DECKCRAFT_LTO=false`, `LIGHTCRAFT_LTO=false`,
`PHOTOCRAFT_LTO=false`, `FILMCRAFT_LTO=false`, `SOUNDCRAFT_LTO=false`,
`EFFECTCRAFT_LTO=false` or `VECTORCRAFT_LTO=false` before the command does
without.
After a build that was interrupted, `LIKEOS_KEEP_TREE=1 ./build.sh gridcraft`
in `ports/xorg/packages` goes on with what is compiled already.

PdfCraft opens PDF files while it is installed: the image names it before
Chromium in `res/xorg/applications/mimeapps.list` and `res/etc/mailcap`, and
where it is not there the next one counts.

Word documents, Excel workbooks and PowerPoint presentations attached to a mail
open from Claws Mail in WordCraft, GridCraft and DeckCraft while those are
installed, else in LibreOffice, by rules in the same `mailcap`; without any of
them Claws asks for a program.

LightCraft opens the raw files of cameras while it is installed, by its desktop
entry alone.  Other pictures stay with the Image Viewer.

PhotoCraft opens in the same way what the Image Viewer cannot show: its own
documents, those of Photoshop, GIMP, Krita and Paint.NET, OpenRaster and
OpenEXR.

FilmCraft opens its own projects and MXF files.  Videos stay with the Media
Player: those in a format `mimeapps.list` gives to it have FilmCraft in "Open
With", and the others are not in FilmCraft's desktop entry, which would take
them away from it.

SoundCraft opens its own sessions and MIDI files, which nothing else does.  Audio
files stay with the Media Player in the same way.

EffectCraft is not in the repository for now (`PACKAGES_FROM_PORTS` in
`packages.mk` leaves it out); its port and recipe stay.  It opens its
own projects.  Of the videos and pictures it can show it is in "Open With" for
the most common kinds; they stay with the Media Player and the Image Viewer in
the same way.

VectorCraft opens its own drawings, SVG, .ai, EPS, EMF, DXF and DWG files, which
nothing else does.  PDF files and pictures stay with the programs they have.

GIMP is there too, with some thirty libraries LikeOS does not have otherwise.
They are GIMP's alone: `gimp/libraries.sh` compiles them, and they are in the one
package of GIMP, where its programs find them by a path relative to themselves.
GIMP is written for that (`relocatable-bundle`), so the package works from
wherever it is installed; only the list of picture modules and the tables for
CJK documents in PDF files name `/Applications/org.gimp.gimp/current`.
`gimp/libc.c` gives GIMP a correct `strtod()` and `fseek()` on LikeOS versions
whose C library does not have them; it can go when none of those is in use.
`update.sh` raises GIMP, babl and GEGL and takes the splash from upstream's
AppImage; the versions of the other libraries are in `packages.list`.
Its icon is GIMP's logo in the two looks of the desktop, by `draw-icons.py`.
GIMP opens its own XCF files; pictures stay with the programs they have.

LibreOffice is there as one package with its seven programs, each with an entry
in the menu and an icon on the desktop.  `libreoffice/build.sh` compiles it with
the libraries it brings along; `update.sh` raises it with its dictionaries and
translations.  Only its application icons have the two looks of the desktop,
made by `draw-icons.py` from LibreOffice's own; everything inside its windows is
as LibreOffice has it.  The icons of databases, formulas and drawings, which
the desktop does not have, are in the package too.

Documents open in WordCraft, GridCraft, DeckCraft and VectorCraft while those are
installed, otherwise in LibreOffice: `mimeapps.list` and `mailcap` name both, in
this order.  An image from before that has no such lines in `mimeapps.list`; the
order is the same there, because `mimeinfo.cache` has the desktop entries of a
type by their names, and those of the Craft programs come first.

Thunderbird is there as well.  `thunderbird/build.sh` compiles it with the
compilers of the Chromium port; `thunderbird/tools.sh` makes what else that needs
(cbindgen, Rust's standard library for LikeOS, a C library for WebAssembly) in
`.sysroot/thunderbird-tools`.  `thunderbird/libotr.sh` compiles the library for
encrypted chats there, too.  It takes a machine with 12 GB of memory and 15 GB
of free disk space.  `update.sh` takes the newest stable release, never a beta
and not the "ESR".  The program keeps the look of LikeOS Classic on both
desktops; its icon has two looks, by `draw-icons.py` from Thunderbird's logo.
Its own updater is left out, for LikeOS Packages does that.  It runs its
processes without a filter for system calls, which LikeOS's kernel does not have.

Mail opens in Claws Mail while that is installed, else in Thunderbird, which asks
when it is started whether it shall be the program for mail.  Dates (`.ics`) and
contacts (`.vcf`) open in Thunderbird, else in the editor.  "Share" in the
Explorer and the Image Viewer attaches files through `thunderbird --attach`, by
the line `X-LikeOS-Attach` of its desktop entry.

fzssh is under the GNU Affero General Public License with additional terms
(`lib-fzssh/NOTICE`): whoever passes on the package has to offer the source
too, and the notice in it has to stay.
