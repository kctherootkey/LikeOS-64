#!/usr/bin/env python3
# Fit PdfCraft into LikeOS: its source tree, and the crates it brings.
#
#   - "Use system setting" shows the colours of LikeOS (likeos_theme.rs);
#   - file dialogs and system messages are GTK's (desktop-helper.c), which
#     sits beside the program;
#   - the pointer over the title bar is the arrow;
#   - it does not update itself, likepkg does;
#   - it carries LikeOS's picture of it as its icon;
#   - it says in words who makes it: the logos of ArtCraft are not free, and
#     a changed PdfCraft must not carry them.
#
# PdfCraft has a new release every few days, and patches with line numbers
# and context would have to be made anew for many of them.  So this looks for
# the few places by what they say, and stops the build where one is missing.
#
# Usage:  adapt.py PDFCRAFT-TREE VENDOR-DIRECTORY
#         adapt.py --one-of-each PDFCRAFT-TREE
#         adapt.py --check PDFCRAFT-TREE
#
# The second form comes before the crates are fetched, see one_of_each().  The
# third changes nothing and only says whether the places in PdfCraft's own
# tree are there; the crates are not known by then.
#
# Copyright (C) 2026 The LikeOS Project

import pathlib
import re
import shutil
import sys

HERE = pathlib.Path(__file__).resolve().parent
sys.dont_write_bytecode = True
sys.path.insert(0, str(HERE.parent / "rust"))
import adapt_crates  # noqa: E402

# The program beside this one that shows the desktop's dialogs.  Found
# through the link in /usr/bin, wherever the package is.
HELPER = ('std::env::current_exe().ok()'
          '.map(|exe| exe.with_file_name("pdfcraft-desktop"))'
          '.unwrap_or_else(|| "pdfcraft-desktop".into())')

# (file, name of the rule, pattern, replacement, at least)
UI = "crates/ui-egui/src/"
MAIN = "apps/pdfcraft/src/main.rs"
TREE = [
    (UI + "lib.rs", "the module with the colours of LikeOS",
     r'\npub mod i18n;\n', '\npub mod i18n;\npub mod likeos_theme;\n', 1),
    # After PdfCraft has set its own theme, so that this one stays.
    (UI + "app.rs", "the colours of LikeOS",
     r'(fn root_env\(&self, [^\n]*-> RootEnv \{\n(?:(?!\n    \}\n).)*?'
     r'root\.set_theme\((?:(?!\n    \}\n).)*?'
     r'\n        root\.motion = [^\n]*\n)',
     r'\1        if self.theme_preference == craft::theme::ModeChoice::System'
     '\n            && let Some((theme, mode)) = crate::likeos_theme::current()'
     '\n        {\n'
     '            root = root.library_theme(theme).mode(mode);\n'
     '        }\n', 1),
    # The title bar can be dragged, also at its buttons, and PdfCraft shows a
    # hand for that, or what the pointers of the desktop have in its place.
    (UI + "app.rs", "the arrow over the title bar",
     r'\n *#\[cfg\(windows\)\](\n *root\.values\.set\([\w:]*'
     r'MoveBandCursor::Arrow\);)', r'\1', 1),
    (MAIN, "no search for updates at the start",
     r'app\.set_startup_update_check\(!is_nightly\(\)\);',
     'app.set_startup_update_check(false);', 1),
    (UI + "dialogs/preferences.rs", "no choice of that either",
     r'\n *rows\.push\(RowSpec::new\("general\.updates", [^\n]*\);\n', '\n',
     1),
    (UI + "platform/updates.rs", "no updates by itself",
     r'\n        #\[cfg\(not\(target_arch = "wasm32"\)\)\]'
     r'\n        self\.updater\.check_now\(\);\n',
     '\n        #[cfg(not(target_arch = "wasm32"))]'
     '\n        self.notify("New versions of PdfCraft come with LikeOS '
     'Packages.");\n', 1),
    (MAIN, "the icon of the window",
     r'(fn app_icon_png\(\) -> [^\n]*\n)(.*?) else \{ APP_ICON_PNG \}',
     r'\1\2 else if pdfcraft_ui_egui::likeos_theme::is_cde() {'
     '\n        include_bytes!("../../../assets/app-icon/hicolor/256x256/apps/'
     'cde-ai.storyteller.pdfcraft.png")'
     '\n    } else {\n        APP_ICON_PNG\n    }', 1),
    (UI + "dialogs/about.rs", "no logos in About",
     r'(?:\n///[^\n]*)*\nconst (?:MARK|LOGO|LOGO_WHITE): &\[u8\] = '
     r'include_bytes!\("[^"]*/docs/brand/[^"]*"\);', '', 3),
    (UI + "dialogs/about.rs", "nor where they were shown",
     r'\n *\.(?:mark|part_of)\(AboutImage::svg\([^\n]*\)(?=\n)', '', 2),
    (UI + "dialogs/about.rs", "nor what they were made with",
     r'\bAboutImage, ', '', 1),
    (UI + "dialogs/about.rs", "words in their place",
     r'\.built_with\("', '.built_with("Based on PdfCraft by the ArtCraft '
     'team, changed for LikeOS. ', 1),
    (UI + "home.rs", "no logo on the start page",
     r'\n *brand::mark\(ui, [^\n]*\);', '', 1),
    (UI + "home.rs", "nor what drew it", r'\{PdfCraftApp, brand, ',
     '{PdfCraftApp, ', 1),
    (UI + "home.rs", "nor its size",
     r'\{PictureSize, Text\};|\nuse craft::ui::list::ThumbSize;',
     lambda m: "Text;" if "Text" in m[0] else "", 2),
    (UI + "lib.rs", "nor its module", r'\npub\(crate\) mod brand;', '', 1),
]

CRATES = [
    ("rfd", "src/backend/linux/zenity.rs", "the program for dialogs",
     r'Command::new\("zenity"\);\s*cmd\.arg\("--no-markup"\);',
     f'Command::new({HELPER});', 1),
    # What the dialog library knows and that backend does not pass on.
    ("rfd", "src/backend/linux/zenity.rs", "title, folder and parent window",
     r'(?<=\n)    add_filename\(&mut command, &dialog\.file_name\);\n',
     '    add_filename(&mut command, &dialog.file_name);\n'
     '    add_place(&mut command, dialog);\n', 5),
    ("rfd", "src/backend/linux/zenity.rs", "their options",
     r'\nasync fn run\(', '''
fn add_place(command: &mut Command, dialog: &FileDialog) {
    use raw_window_handle::RawWindowHandle;
    if let Some(title) = &dialog.title {
        command.arg("--title").arg(title);
    }
    if let Some(folder) = &dialog.starting_directory {
        command.arg("--folder").arg(folder);
    }
    match dialog.parent {
        Some(RawWindowHandle::Xlib(w)) => command.arg("--attach").arg(w.window.to_string()),
        Some(RawWindowHandle::Xcb(w)) => command.arg("--attach").arg(w.window.to_string()),
        _ => command,
    };
}

async fn run(''', 1),
    # One file on a line: '|' and blanks at the ends are part of a name.
    ("rfd", "src/backend/linux/zenity.rs", "several files",
     r"buffer\.trim\(\)\.split\('\|'\)",
     r"buffer.trim_end_matches('\\n').split('\\n')", 2),
    ("rfd", "src/backend/linux/zenity.rs", "one file",
     r'buffer\.trim\(\);', r"buffer.trim_end_matches('\\n');", 3),
    ("craft-dialogs", "src/probe.rs", "dialogs are always there",
     r'zenity: std::env::var_os\("PATH"\)[^\n]*,\n',
     'zenity: { let _ = on_path; true },\n', 1),
    # For a kind of scheduling PdfCraft does not ask for: a call that does not
    # exist, as the kernel says of one it does not have.
    ("thread-priority", "src/unix.rs", "no deadlines for threads",
     r'libc::SYS_sched_[gs]etattr,', '-1 as libc::c_long,', 2),
]


def edit(path, rule, pattern, replacement, least, write):
    text, n = re.subn(pattern, replacement, path.read_text(), flags=re.S)
    if n < least:
        sys.exit(f"adapt: {path}: \"{rule}\" matches {n} times, expected "
                 f"{least} or more; look what that place became")
    write(path, text)


def one_of_each(tree):
    """PdfCraft and the libraries it shares with its siblings each name a
    commit of the library that prints on Windows, and not always the same one.
    A directory of crates has room for one of a version.  Nothing of it is
    compiled here, so take the one of the shared libraries for both."""
    path = tree / "Cargo.lock"
    lock = path.read_text()
    package = re.compile(r'\[\[package\]\]\nname = "winprint"\n'
                         r'version = "([^"]+)"\n'
                         r'source = "(git\+[^"#?]+\?rev=([0-9a-f]+))#[^"]*"\n'
                         r'.*?(?=\n\[\[|\Z)', re.S)
    found = list(package.finditer(lock))
    if len(found) < 2:
        return
    manifests = [m for m in tree.glob("crates/*/Cargo.toml")
                 if re.search(r'^winprint = .*git = ', m.read_text(), re.M)]
    own = {m[3] for m in found
           if any(m[3] in f.read_text() for f in manifests)}
    shared = [m for m in found if m[3] not in own]
    if len(shared) != 1 or len({m[1] for m in found}) != 1:
        sys.exit("adapt: Cargo.lock has winprint in a way not known here: "
                 + ", ".join(m[2] for m in found))
    for m in found:
        if m[3] in own:
            lock = lock.replace(m[0] + "\n", "", 1)
        # A name that is there once is written without its version and source.
        lock = lock.replace(f'"winprint {m[1]} ({m[2]})"', '"winprint"')
    path.write_text(lock)
    for manifest in manifests:
        text = manifest.read_text()
        for commit in own:
            text = text.replace(commit, shared[0][3])
        manifest.write_text(text)


def stand_ins(tree, vendor):
    """Cargo.lock lists crates of git repositories that nothing uses ("patch
    unused").  cargo wants them all the same once the repositories are
    replaced by a directory, and leaves them out when it fills that."""
    lock = (tree / "Cargo.lock").read_text()
    for entry in lock.split("[[patch.unused]]")[1:]:
        name = re.search(r'name = "([^"]+)"', entry).group(1)
        version = re.search(r'version = "([^"]+)"', entry).group(1)
        crate = vendor / f"{name}-{version}"
        if crate.exists():
            continue
        (crate / "src").mkdir(parents=True)
        (crate / "src/lib.rs").write_text("")
        (crate / "Cargo.toml").write_text(
            f'[package]\nname = "{name}"\nversion = "{version}"\n'
            f'edition = "2021"\n')
        (crate / ".cargo-checksum.json").write_text('{"files":{}}')


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: adapt.py PDFCRAFT-TREE VENDOR-DIRECTORY\n"
                 "       adapt.py --one-of-each PDFCRAFT-TREE\n"
                 "       adapt.py --check PDFCRAFT-TREE")
    if sys.argv[1] == "--one-of-each":
        one_of_each(pathlib.Path(sys.argv[2]))
        return
    if sys.argv[1] == "--check":
        for file, *rule in TREE:
            edit(pathlib.Path(sys.argv[2]) / file, *rule, lambda *_: None)
        print("every place LikeOS changes in PdfCraft is there")
        return
    tree, vendor = (pathlib.Path(a) for a in sys.argv[1:])
    marker = vendor / ".pdfcraft-adapted"
    if marker.exists():
        return
    stand_ins(tree, vendor)

    shutil.copy(HERE / "likeos_theme.rs", tree / "crates/ui-egui/src/")
    # The pictures inside the program are LikeOS's: window icon, About.
    icons = HERE.parents[3] / "packages/pdfcraft/icons"
    assets = tree / "assets/app-icon/hicolor"
    for size in ("128x128", "256x256"):
        for theme, name in (("hicolor", ""), ("LikeOS-CDE", "cde-")):
            shutil.copy(icons / theme / size / "apps/pdfcraft.png",
                        assets / size / f"apps/{name}ai.storyteller.pdfcraft.png")
    for file, *rule in TREE:
        edit(tree / file, *rule, lambda path, text: path.write_text(text))
    for name, file, *rule in CRATES:
        found = adapt_crates.crates(vendor, name)
        if not found:
            sys.exit(f"adapt: no crate {name} in {vendor}")
        for crate in found:
            edit(crate / file, *rule,
                 lambda path, text: adapt_crates.write(crate, path, text))
    # Whatever a later version shows of them, it does not compile.
    shutil.rmtree(tree / "docs/brand")
    (tree / UI / "brand.rs").unlink()
    marker.write_text("")
    print("PdfCraft: adapted")


if __name__ == "__main__":
    main()
