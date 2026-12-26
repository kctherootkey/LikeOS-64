#!/usr/bin/env python3
# Fit DeckCraft into LikeOS: its source tree, and the crates it brings.
#
#   - its light appearance shows the colours of LikeOS (likeos_theme.rs);
#   - it plays sound through LikeOS's audio service (likeos_audio.rs and the
#     crate likeos-audio);
#   - file dialogs and system messages are GTK's (desktop-helper.c), which
#     sits beside the program;
#   - it does not update itself, likepkg does;
#   - it carries LikeOS's picture of it as its icon.
#
# DeckCraft has a new release every few days, and patches with line numbers
# and context would have to be made anew for many of them.  So this looks for
# the few places by what they say, and stops the build where one is missing.
#
# Usage:  adapt.py DECKCRAFT-TREE VENDOR-DIRECTORY
#         adapt.py --check DECKCRAFT-TREE
#
# The second form changes nothing and only says whether the places in
# DeckCraft's own tree are there; the crates are not known by then.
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
          '.map(|exe| exe.with_file_name("deckcraft-desktop"))'
          '.unwrap_or_else(|| "deckcraft-desktop".into())')

UI = "crates/ui-egui/src/"
APP = "apps/deckcraft/"

# (file, name of the rule, pattern, replacement, at least)
TREE = [
    (UI + "lib.rs", "the module with the colours of LikeOS",
     r'\npub mod theme;\n', '\npub mod likeos_theme;\npub mod likeos_window;\npub mod theme;\n', 1),
    # The window manager keeps the release of the mouse button.
    (UI + "ribbon/title_bar.rs", "moving the window",
     r'ui\.ctx\(\)\.send_viewport_cmd\(egui::ViewportCommand::StartDrag\);',
     r'crate::likeos_window::start_move(ui.ctx());', 1),
    (UI + "theme.rs", "the colours of LikeOS",
     r'(\n    pub fn )light(\(\) -> Self \{\n)(\s*Tokens \{\s*dark: false,)',
     r'\1light\2        crate::likeos_theme::light(Self::own_light())\n    }'
     r'\1own_light\2\3', 1),
    (UI + "framework.rs", "the colours of the shared dialogs",
     r'let (root = RootEnv::new\(\)[^;]*;\n)',
     r'let mut \1        if let Some(theme) = '
     'crate::likeos_theme::library_theme() {'
     '\n            root = root.library_theme(theme);\n        }\n', 1),
    (APP + "src/main.rs", "no search for updates at the start",
     r'\n *if !nightly \{(?:\s*//[^\n]*)*\s*app\.enable_update_checks\(\);'
     r'\s*\}', '', 1),
    (UI + "dialogs/updates_ui.rs", "no updates by itself",
     r'(pub\(crate\) fn request_check\(app: &mut SlideApp\)[^\n]*\{\n)'
     r'.*?\n    Ok\(\(\)\)\n\}',
     r'\1    app.notify("New versions of DeckCraft come with LikeOS Packages.");'
     '\n    Ok(())\n}', 1),
    (APP + "src/main.rs", "the icon of the window",
     r'let png: &\[u8\] = (include_bytes!\("[^"]*/)'
     r'(ai\.storyteller\.deckcraft\.png"\));',
     r'let png: &[u8] = if deckcraft_ui_egui::likeos_theme::is_cde() {'
     r' \1cde-\2 } else { \1\2 };', 1),
    # The library for sound has no way to LikeOS's service.  Cargo.lock lists
    # it, so it stays named, for no system at all.
    (APP + "Cargo.toml", "sound through LikeOS's service",
     r'\n(cpal = [^\n]*)(\n.*)\Z',
     r'\nlikeos-audio = { path = "../../crates/likeos-audio" }\2'
     r'\n[target."cfg(any())".dependencies]\n\1\n', 1),
    ("Cargo.lock", "and its entry there",
     r'(\nname = "deckcraft"\nversion = "[^"]*"\ndependencies = \[\n'
     r'(?: "[a-k][^"]*",\n)*(?: "l(?:[a-h]|i[a-j])[^"]*",\n)*)',
     r'\1 "likeos-audio",\n', 1),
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
]


def edit(path, rule, pattern, replacement, least, write):
    if not path.exists():
        sys.exit(f"adapt: {path}: no such file, for \"{rule}\"; look where "
                 "that place went")
    text, n = re.subn(pattern, replacement, path.read_text(), flags=re.S)
    if n < least:
        sys.exit(f"adapt: {path}: \"{rule}\" matches {n} times, expected "
                 f"{least} or more; look what that place became")
    write(path, text)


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


def list_sound(tree):
    """The crate for sound in Cargo.lock, where the names are in order."""
    path = tree / "Cargo.lock"
    head, *packages = path.read_text().split("[[package]]\n")
    version = re.search(r'\nversion = "([^"]*)"',
                        (HERE / "likeos-audio/Cargo.toml").read_text())[1]
    # What follows the packages belongs to the last one of them.
    at = next(i for i, p in enumerate(packages)
              if re.match(r'name = "([^"]*)"', p)[1] > "likeos-audio")
    packages.insert(at, f'name = "likeos-audio"\nversion = "{version}"\n\n')
    path.write_text("[[package]]\n".join([head, *packages]))


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: adapt.py DECKCRAFT-TREE VENDOR-DIRECTORY\n"
                 "       adapt.py --check DECKCRAFT-TREE")
    if sys.argv[1] == "--check":
        for file, *rule in TREE:
            edit(pathlib.Path(sys.argv[2]) / file, *rule, lambda *_: None)
        print("every place LikeOS changes in DeckCraft is there")
        return
    tree, vendor = (pathlib.Path(a) for a in sys.argv[1:])
    marker = vendor / ".deckcraft-adapted"
    if marker.exists():
        return
    stand_ins(tree, vendor)

    for module in ("likeos_theme.rs", "likeos_window.rs"):
        shutil.copy(HERE / module, tree / UI)
    shutil.copy(HERE / "likeos_audio.rs", tree / APP / "src/audio.rs")
    shutil.copytree(HERE / "likeos-audio", tree / "crates/likeos-audio")
    # The pictures inside the program are LikeOS's: window icon, dialogs.
    icons = HERE.parents[3] / "packages/deckcraft/icons"
    assets = tree / "assets/app-icon/hicolor"
    for size in ("128x128", "256x256"):
        for theme, name in (("hicolor", ""), ("LikeOS-CDE", "cde-")):
            shutil.copy(icons / theme / size / "apps/deckcraft.png",
                        assets / size / f"apps/{name}ai.storyteller.deckcraft.png")
    for file, *rule in TREE:
        edit(tree / file, *rule, lambda path, text: path.write_text(text))
    list_sound(tree)
    for name, file, *rule in CRATES:
        found = adapt_crates.crates(vendor, name)
        if not found:
            sys.exit(f"adapt: no crate {name} in {vendor}")
        for crate in found:
            edit(crate / file, *rule,
                 lambda path, text: adapt_crates.write(crate, path, text))
    # The logos of ArtCraft are not free, and a changed DeckCraft must not
    # carry them.  It shows none; a later version that does will not compile.
    shutil.rmtree(tree / "docs/brand")
    marker.write_text("")
    print("DeckCraft: adapted")


if __name__ == "__main__":
    main()
