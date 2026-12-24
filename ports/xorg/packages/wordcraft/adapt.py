#!/usr/bin/env python3
# Fit WordCraft into LikeOS: its source tree, and the crates it brings.
#
#   - "Use system setting" shows the colours of LikeOS (likeos_theme.rs);
#   - file dialogs and system messages are GTK's (desktop-helper.c), which
#     sits beside the program;
#   - it does not update itself, likepkg does;
#   - it carries LikeOS's picture of it as its icon.
#
# WordCraft has a new release every few days, and patches with line numbers
# and context would have to be made anew for many of them.  So this looks for
# the few places by what they say, and stops the build where one is missing.
#
# Usage:  adapt.py WORDCRAFT-TREE VENDOR-DIRECTORY
#         adapt.py --check WORDCRAFT-TREE
#
# The second form changes nothing and only says whether the places in
# WordCraft's own tree are there; the crates are not known by then.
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
          '.map(|exe| exe.with_file_name("wordcraft-desktop"))'
          '.unwrap_or_else(|| "wordcraft-desktop".into())')

# (file, name of the rule, pattern, replacement, at least)
TREE = [
    ("crates/ui-egui/src/lib.rs", "the module with the colours of LikeOS",
     r'\npub mod icons;\n', '\npub mod icons;\npub mod likeos_theme;\n', 1),
    # The last thing root_env() does before it returns, so that nothing after
    # it takes the theme back.
    ("crates/ui-egui/src/app.rs", "the colours of LikeOS",
     r'(pub fn root_env\(&self\) -> RootEnv \{(?:(?!\n    \}\n).)*?\n)'
     r'        env\n    \}\n',
     r'\1        if self.ui.theme == crate::theme::Appearance::System\n'
     r'            && let Some((theme, mode)) = crate::likeos_theme::current()\n'
     '        {\n'
     '            env = env.library_theme(theme).mode(mode);\n'
     '        }\n'
     '        env\n    }\n', 1),
    ("apps/wordcraft/src/main.rs", "no search for updates at the start",
     r'app\.set_startup_update_check\(true\);',
     'app.set_startup_update_check(false);', 1),
    ("apps/wordcraft/src/main.rs", "no updates by itself",
     r'if updates_unsafe \{(\s*app\.disable_self_update\(\);)',
     r'let _ = updates_unsafe;\n            {\1', 1),
    ("apps/wordcraft/src/main.rs", "the icon of the window",
     r'let png: &\[u8\] = (include_bytes!\("[^"]*/)'
     r'(ai\.storyteller\.wordcraft\.png"\));',
     r'let png: &[u8] = if wordcraft_ui_egui::likeos_theme::is_cde() {'
     r' \1cde-\2 } else { \1\2 };', 1),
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
    ("craft-platform", "src/default_app.rs", "making it the default program",
     r'Command::new\("xdg-mime"\)\.args\(\["default", ',
     f'Command::new({HELPER}).args(["--make-default", ', 1),
]


def edit(path, rule, pattern, replacement, least, write):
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


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: adapt.py WORDCRAFT-TREE VENDOR-DIRECTORY\n"
                 "       adapt.py --check WORDCRAFT-TREE")
    if sys.argv[1] == "--check":
        for file, *rule in TREE:
            edit(pathlib.Path(sys.argv[2]) / file, *rule, lambda *_: None)
        print("every place LikeOS changes in WordCraft is there")
        return
    tree, vendor = (pathlib.Path(a) for a in sys.argv[1:])
    marker = vendor / ".wordcraft-adapted"
    if marker.exists():
        return
    stand_ins(tree, vendor)

    shutil.copy(HERE / "likeos_theme.rs", tree / "crates/ui-egui/src/")
    # The pictures inside the program are LikeOS's: window icon, About.
    icons = HERE.parents[3] / "packages/wordcraft/icons"
    assets = tree / "assets/app-icon/hicolor"
    for size in ("128x128", "256x256"):
        for theme, name in (("hicolor", ""), ("LikeOS-CDE", "cde-")):
            shutil.copy(icons / theme / size / "apps/wordcraft.png",
                        assets / size / f"apps/{name}ai.storyteller.wordcraft.png")
    for file, *rule in TREE:
        edit(tree / file, *rule, lambda path, text: path.write_text(text))
    for name, file, *rule in CRATES:
        found = adapt_crates.crates(vendor, name)
        if not found:
            sys.exit(f"adapt: no crate {name} in {vendor}")
        for crate in found:
            edit(crate / file, *rule,
                 lambda path, text: adapt_crates.write(crate, path, text))
    marker.write_text("")
    print("WordCraft: adapted")


if __name__ == "__main__":
    main()
