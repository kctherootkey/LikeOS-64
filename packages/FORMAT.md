# LikeOS packages: format, layout, database, repository

Copyright (C) 2026 The LikeOS Project

This is the contract between the package builder (`host/lpkg-build.py`), the
engine (`user/lib/liblikepkg`), the service (`user/sbin/likepkgd`), the
command (`user/bin/likepkg`) and the desktop programs
(`user/bin/shell/likeos-packages`).  Where code and this text disagree, one
of them is a bug.

## 1. Names and versions

**Package id**: reverse domain order, `[a-z0-9]` first, then `[a-z0-9.-]`,
at least one dot, no `..`, no `.` or `-` at the end, at most 100 bytes.
It is the domain of whoever makes the program and then its name, whoever
packages it: `com.google.chromium`, `io.github.hexchat`, and for a library
`org.gtk.gtk2`.  `net.likeos.` is for what LikeOS itself is the origin of.
Nothing in an id says whether it is an application or a library; `type` in the
manifest does.  A library whose ABI versions can be installed side by side has
the ABI in its id: `org.wxwidgets.wxwidgets-3.2`.  The parts of LikeOS that
packages depend on are named by the same rule (`org.gtk.gtk3`).  The display
name is only text.

**Version**: `upstream[-revision]`, bytes `[0-9A-Za-z.+~]` in the upstream
part, `[0-9]+` for the revision, first byte a digit, at most 64 bytes.  A
missing revision is 0.  Comparison: the upstream parts are compared run by
run, digits against digits as numbers (any length), other bytes as text with
`~` before everything including the end, letters before other bytes, the end
before anything else; then the revisions as numbers.

**Constraint**: one or two comparisons separated by one space, each one of
`>=` `>` `<=` `<` `=` followed by a version; at most one lower and one upper
bound (`=` is both).  `">=3.24"`, `">=3.2 <3.3"`.  Without a revision in the
constraint, `=` and `<=` accept every revision of that upstream version.
An empty string accepts every version.

## 2. The archive

A `.lpkg` is a ZIP archive with methods 0 (store) and 8 (deflate) only.
Entries, in this order:

    manifest.json
    checksums
    signature
    metadata/icon.png          128x128 PNG (applications)
    metadata/icon-cde.png      the same for the LikeOS CDE look (optional)
    metadata/screenshot.png    optional
    metadata/LICENSE           the licence text
    files/...                  the package's tree

The reader accepts nothing else: no ZIP64, encryption, archive comment,
data before the first or after the last record, or gaps between records; the
local and the central header of an entry must agree in every field; names
are UTF-8 without control bytes, backslash, empty, `.` or `..` components,
at most 1024 bytes, and unique; no name is a directory prefix of a
non-directory entry.  Directory entries are not stored.  "Version made by" is
3 (Unix), 2.0, and the internal attributes are 0.  The Unix mode in
the external attributes is `0100644`, `0100755` or `0120777` (a symbolic
link whose data is its target).  A link target is relative and stays inside
`files/` when resolved from the link's directory; at most 1024 bytes.

Limits: 65534 entries, 2 GiB per archive, 4 GiB - 1 unpacked per file,
manifest 1 MiB, checksums 64 MiB, signature 4 KiB, icon and screenshot
4 MiB each.  Sizes and CRC-32 are checked while unpacking, and unpacking
stops at the declared size.

### checksums

One line for every entry except `checksums` and `signature`, in byte order
of the path, each ended by `\n`:

    <sha256, 64 lower-case hex> <mode, 6 octal digits> <size, decimal> <path>

For a link the digest and size are those of its target text.  Mode and size
are part of the signed data on purpose.  An entry without a line, a line
without an entry, or a wrong order is an error.

### signature

    likeos-signature 1
    key <key id>
    sig <base64 of the 64 byte Ed25519 signature>

The key id is the first 8 bytes of the SHA-256 of the raw 32 byte public
key, as 16 lower-case hex digits.  Signed is the text
`LIKEOS-PACKAGE-1\n` followed by the bytes of `checksums`.

### Trusted keys

`/etc/likeos/packages/keys/*.pub`, each file exactly:

    likeos-key 1
    name <publisher, UTF-8 text to the end of the line>
    id <key id>
    key <base64 of the 32 byte public key>

Files not owned by root or writable by others are ignored (not checked with
`--root`).  An id that does not match its key is an error.

## 3. manifest.json

Strict JSON (RFC 8259): UTF-8, no duplicate names, at most 32 levels, whole
numbers only.  Unknown members are an error in format 1.

    {
      "format": 1,
      "id": "org.filezilla-project.filezilla",
      "name": "FileZilla",
      "version": "3.72.1-1",
      "architecture": "x86_64",
      "type": "application",
      "publisher": "The LikeOS Project",
      "summary": "Transfer files with FTP and SFTP",
      "description": "One or more paragraphs.",
      "category": "Network",
      "homepage": "https://filezilla-project.org/",
      "license": "GPL-2.0-or-later",
      "built": 1798000000,
      "installed_size": 31457280,
      "dependencies": [
        { "name": "org.gtk.gtk3", "version": ">=3.24" },
        { "name": "org.wxwidgets.wxwidgets-3.2", "version": ">=3.2.12" }
      ],
      "provides": [ { "name": "org.example.ftp-client", "version": "1" } ],
      "conflicts": [ "org.example.other" ],
      "entrypoint": "bin/filezilla",
      "desktop_entry": "filezilla.desktop",
      "icon": "filezilla",
      "install": [
        { "kind": "link",     "path": "/usr/bin/filezilla",
                              "source": "bin/filezilla" },
        { "kind": "copy",     "path": "/usr/share/applications/filezilla.desktop",
                              "source": "share/applications/filezilla.desktop" },
        { "kind": "config",   "path": "/etc/filezilla/fzdefaults.xml",
                              "source": "share/defaults/fzdefaults.xml" },
        { "kind": "shortcut", "path": "filezilla.desktop",
                              "source": "share/desktop/filezilla.desktop" }
      ]
    }

Required: format, id, name, version, architecture (`x86_64` or `noarch`),
type (`application` or `library`), publisher, summary, description, license,
built (seconds since 1970), installed_size (the sum of the sizes that
`checksums` lists under `files/`, links included; checked), dependencies,
install.  `entrypoint` is optional even
for an application: OpenSSH has no main window.  `category` is one of
Network, Office, Development, Graphics, Multimedia, Utilities, System,
Libraries.

There are no scripts.  What a package can have done outside its own
directory is the `install` list:

| kind | effect |
|---|---|
| `link` | symbolic link at `path` to `<package dir>/current/<source>`; `source` may be a directory |
| `copy` | a copy of the regular file `source` at `path`, mode 0644 or 0755 as in the archive |
| `config` | a copy at `path` that the administrator may change (section 5) |
| `shortcut` | a desktop shortcut: `path` is a bare `*.desktop` name; placed in `/etc/skel/Desktop` and in the `Desktop` folder of every account that has one |

Allowed paths, always below, never the directory itself:

| kinds | path |
|---|---|
| link | `/usr/bin/` `/usr/sbin/` `/usr/libexec/` (one component) |
| link | `/usr/lib/likeos/lib/` (one component, contains `.so`): shared libraries of library packages |
| link | `/usr/lib/<name>` and `/usr/share/<name>` (one component), `<name>` not a directory of the system |
| link | `/usr/share/icons/<theme>/<size>/<context>/<file>` |
| link, copy | `/usr/share/man/man[1-8]/` (one component) |
| copy | `/usr/share/applications/*.desktop`, `/usr/share/glib-2.0/schemas/*.xml`, `/usr/share/mime/packages/*.xml`, `/usr/share/dbus-1/services/*.service` (one component) |
| config | `/etc/<dir>/...`, except `/etc/likeos/` , `/etc/ssl/`, `/etc/pam.d/`, `/etc/X11/`, `/etc/lightdm/`, `/etc/dbus-1/` |

A path that exists and is not recorded as owned by the package being
replaced belongs to LikeOS or to another package: a conflict, nothing is
installed.  (`config`: an existing unowned file is kept as the
administrator's, and the package's version is written beside it as
`<path>.lpkg-new`.)

Actions that follow from the paths, once at the end of a transaction:

- `/usr/share/applications`: `mimeinfo.cache` is written by the engine
  itself (the format of `ports/xorg/gtk3/stage.sh`: `[MIME Cache]`, then
  `type=a.desktop;b.desktop;` lines, byte order);
- `/usr/share/glib-2.0/schemas`: `glib-compile-schemas <dir>`;
- `/usr/share/mime/packages`: `update-mime-database /usr/share/mime`;
- `/usr/share/icons/<theme>`: the theme directory's time stamp is renewed.

A failing cache refresh is reported and does not undo the transaction.

## 4. Places

| Path | What |
|---|---|
| `/Applications/<id>/versions/<version>/` | the `files/` tree of an application |
| `/usr/lib/likeos/<id>/versions/<version>/` | of a library; an id has a dot, so it is never `lib` or `efi` |
| `.../current` | relative link `versions/<version>` |
| `.../versions/<version>/.lpkg/` | the package's own `manifest.json`, `checksums`, `signature`, `metadata/` |
| `/usr/lib/likeos/lib/` | links to the shared libraries of library packages, by soname; the program loader searches it after `/lib` |
| `/etc/likeos/packages/repositories.conf` | `url = https://packages.systemtrap.com/potato`, one or more, `#` comments; the directory is the codename of the release |
| `/etc/likeos-release` | the version and codename of LikeOS |
| `/etc/likeos/packages/keys/` | trusted keys |
| `/usr/share/likeos/packages/system.json` | what LikeOS itself provides (below) |
| `/var/lib/likepkg/database/packages.db` | SQLite; the directory is 0700 and the file 0600: only root opens it |
| `/var/lib/likepkg/packages.db` | the copy of it for everybody else, 0644 |
| `/var/lib/likepkg/transactions/<number, 6 digits>/` | `state`, `journal`, `staged/`, `backups/` |
| `/var/lib/likepkg/cache/` | `packages/` (0700, downloads), `index/`, `icons/` (0755) |
| `/var/lib/likepkg/locks/lock` | flock, exclusive for changes |
| `/var/run/likepkg/socket` | likepkgd |

`system.json`: `{"format": 1, "version": "<LikeOS version>", "provides":
[{"name": "org.gtk.gtk3", "version": "3.24.52"}, ...]}`.  It is shown as
the package `net.likeos.system`, satisfies dependencies, and can be neither
removed nor replaced.

## 5. Rules

**Explicit and automatic.**  A package the user named is `explicit`, one
installed only to satisfy a dependency `automatic`.  Installing an automatic
package by name makes it explicit.  Removing a package some other installed
package needs is refused, naming the packages.

**Removal** keeps exactly the packages reachable, over dependencies and
`provides`, from the explicit packages that stay.  Automatic packages
outside that set are removed in the same transaction, unless
`--keep-dependencies`; packages that cannot work without a removed one and
that nothing else needs (a cycle) go in either case.  Lists of dependents are always computed, never
stored.  Automatic packages that were already unreachable before (kept
earlier with `--keep-dependencies`) are left to `likepkg autoremove`, and
what they need stays too.

**Update** installs the new version directory beside the old one and
switches `current` with a rename.  One previous version is kept for
`likepkg rollback` until the next update of that package.  A version
directory a running program was started from is not deleted; it is recorded
and deleted by a later transaction or `likepkg recover`.  Files that no
package put into a version directory are never deleted: then only the
package's own files go, one by one.  This holds for a directory kept for a
running program too; the list of its files is recorded with it.  One that
is added while a transaction runs, or between a crash and recovery, stops
the transaction.  As long as such a file is there the same version cannot be
installed again; a version directory nobody owns with nothing but
directories in it is no obstacle.

**Config files.**  Unchanged since installation: replaced by an update and
deleted on removal.  Changed: kept; an update writes the new version as
`<path>.lpkg-new`.  Changed while a transaction runs, or between a crash and
recovery: the transaction is undone and the file keeps the change.

**Shortcuts** are written and removed in home directories only by a child
process that has taken the uid and gids of the account.  A shortcut that was
changed is left alone; one that the user deleted is not brought back by an
update.

**Running programs** (an `/proc/<pid>/exe` inside a version directory to be
removed) refuse a removal, naming the programs; `--force` on the command
line only.

## 6. Transactions

States: `CREATED RESOLVED STAGING PREPARED COMMITTING COMMITTED
ROLLING_BACK ROLLED_BACK`.  `state` holds one word and is replaced by
write, fsync, rename, fsync of the directory.  `journal` is written
completely, with every action and the data to do and undo it, before
PREPARED; its last line carries the SHA-256 of the lines before it.  An
action that takes away a file whose contents matter has their SHA-256 as
`expect`; it is compared before COMMITTING, before the file is moved, and
once more, in `backups/`, before the database is written.  Every
action can be repeated in both directions.  Replaced and
deleted things are moved to `backups/`, never deleted before COMMITTED.
What has to be on another file system than `/var/lib/likepkg` is prepared
and kept at the top of that one, as `.likepkg-<number>-...`.

The database change of a transaction is one SQLite transaction, after the
last file system action, and includes the transaction's row.  Whether it is
in the database decides: if it is, recovery only cleans up.  Otherwise,
after a crash, a transaction in COMMITTING is completed, and undone if that
is impossible; one before COMMITTING is undone; one in ROLLING_BACK is
undone further.  An error (no space, I/O) while committing undoes at once.

A cancellation, and SIGINT, SIGTERM or SIGHUP to `likepkg`, undoes what was
prepared.  From COMMITTING until the end the signals wait.

The order inside a commit: version directories into place, new links and
copies, `current`, removed links and copies, removed directories to
`backups/`, database, COMMITTED, caches, shortcuts, deletion of `backups/`,
the copy of the database.

With `SOURCE_DATE_EPOCH` in the environment and `--root`, all recorded times
are that value (reproducible images).

## 7. Database

    PRAGMA user_version = 2;  journal_mode = DELETE;  synchronous = FULL;
    foreign_keys = ON;

    packages(package_id TEXT PRIMARY KEY, name, version, architecture, type,
             publisher, summary, description, category, homepage, license,
             installed_size INTEGER,
             install_reason TEXT CHECK (IN ('explicit','automatic')),
             install_date INTEGER, status TEXT)
    dependencies(package_id REFERENCES packages, dependency_id,
             min_version, max_version, dependency_type,
             PRIMARY KEY (package_id, dependency_id))
    provides(package_id REFERENCES packages, name, version,
             PRIMARY KEY (package_id, name))
    files(file_path TEXT PRIMARY KEY, owner_package REFERENCES packages,
             checksum, file_type, permissions INTEGER)
    applications(package_id PRIMARY KEY REFERENCES packages, executable,
             desktop_file, icon)
    previous(package_id PRIMARY KEY REFERENCES packages, version)
    leftovers(path TEXT PRIMARY KEY)
    leftover_files(leftover REFERENCES leftovers ON DELETE CASCADE,
             file_path, file_type, PRIMARY KEY (leftover, file_path))
    transactions(transaction_id INTEGER PRIMARY KEY, operation,
             affected_packages, state, created_at INTEGER)

`min_version` and `max_version` hold the comparison with its operator
(`>=3.24`, `<4`), empty when there is none; `=` fills both.
`dependency_type` is `required`, or `conflict` for an entry of the
manifest's `conflicts` (both versions empty).  `file_type` is `file`, `symlink`,
`directory`, `config`, `shortcut`.  `files` lists everything the package
put on the system, its version directory's files as well as links and
copies outside it, and the directories made for them; of a shortcut only the
copy in `/etc/skel/Desktop`, not those in home directories.  `leftovers`
holds version directories still in use, and the directories around them;
`leftover_files` what the package had put into such a version directory.
`status` is `installed`.  Version 1 had no `leftover_files`; it is added when
root opens the database.

Whoever can open the database can lock it, so it is root's alone.  After
every change, and in recovery when it is missing or older, the file is copied
byte for byte to `/var/lib/likepkg/packages.db`: written under another name,
fsynced, renamed, and never modified afterwards.  Everybody else reads that,
opened with `immutable=1`, without locks.  A copy that cannot be written is
reported and does not undo anything; the next command or recovery writes it.

## 8. Repository

Flat files below the repository URL: the packages, `index.json`,
`index.json.sig` (the signature format above, over `LIKEOS-INDEX-1\n` and
the bytes of `index.json`), `icons/<id>.png`, `icons/<id>-cde.png`,
`screenshots/<id>.png`.  The index names the file of each package; it is
called like the directory of its recipe: `chromium.lpkg`, `lib-gtk2.lpkg`.

    { "format": 1, "serial": 1798000000, "packages": [
      { "file": "hexchat.lpkg", "size": 1234, "sha256": "...",
        "icon_sha256": "...", "icon_cde_sha256": "...",
        "screenshot_sha256": "...",      (the last three optional)
        "manifest": { ... the package's manifest without "install" ... } } ] }

At most one version of an id.  An index with a smaller serial than the one
already accepted from the same URL is refused.  Only `https:` URLs, with
certificate and host name checks, and redirects to `https:` only; a
`file:` URL is accepted from `repositories.conf` for tests and local
mirrors.  A download is checked against size and sha256 of the index, then
opened like any other package.  The manifest inside the package must equal
the index's in id and version.
