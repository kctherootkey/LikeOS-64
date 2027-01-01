#!/usr/bin/env python3
# Fit GridCraft into LikeOS: its source tree, and the crates it brings.
#
#   - "System" as display theme shows the colours of LikeOS (likeos_theme.rs);
#   - file dialogs are GTK's (desktop-helper.c), which sits beside the program;
#   - keys typed faster than it draws are not lost (likeos_keys.rs);
#   - it does not update itself, likepkg does;
#   - it carries LikeOS's picture of it as its icon;
#   - it says that programs cannot be confined here, instead of trying.
#
# GridCraft has a new release every few days, and patches with line numbers
# and context would have to be made anew for many of them.  So this looks for
# the few places by what they say, and stops the build where one is missing.
#
# Usage:  adapt.py GRIDCRAFT-TREE VENDOR-DIRECTORY
#         adapt.py --check GRIDCRAFT-TREE
#
# The second form changes nothing and only says whether the places in
# GridCraft's own tree are there; the crates are not known by then.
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
          '.map(|exe| exe.with_file_name("gridcraft-desktop"))'
          '.unwrap_or_else(|| "gridcraft-desktop".into())')

# For what a crate has only for the kernel most distributions run.
NOT_HERE = (r'target_os = "linux"',
            'all(target_os = "linux", not(target_env = "likeos"))')

UI = "crates/ui-egui/src/"
MAIN = "apps/gridcraft/src/main.rs"

# (file, name of the rule, pattern, replacement, at least)
TREE = [
    (UI + "lib.rs", "the modules of LikeOS",
     r'\npub mod keytips;\n', '\npub mod keytips;\npub mod likeos_keys;'
     '\npub mod likeos_theme;\npub mod likeos_window;\n', 1),
    (UI + "theme.rs", "the colours of LikeOS",
     r'(pub fn light\(\) -> Tokens \{\s*)Tokens::palette\(false\)',
     r'\1crate::likeos_theme::light(Tokens::palette(false))', 1),
    (UI + "theme.rs", "the pairs of colours, for the test",
     r'\nmod contrast_tests \{(.*?)\n    fn pairs\(',
     r'\npub(crate) mod contrast_tests {\1\n    pub(crate) fn pairs(', 1),
    # Before the preference is compared: applying the colours sets it.
    (UI + "app/prefs.rs", "another theme is chosen",
     r'(fn sync_theme_preference\(&mut self, ctx: &egui::Context\) \{\n)',
     r'\1        if crate::likeos_theme::follow(self.ui.system_theme) {'
     '\n            crate::theme::apply(ctx, self.effective_dark);\n        }\n',
     1),
    (UI + "framework.rs", "the colours of the shared dialogs",
     r'(let mut root = RootEnv::new\(\)[^;]*;\n)',
     r'\1        if let Some(theme) = crate::likeos_theme::library_theme() {'
     '\n            root = root.library_theme(theme);\n        }\n', 1),
    # There is no service on LikeOS to ask for light or dark every few
    # seconds.
    (MAIN, "no search for the desktop's light or dark",
     r'\n    app\.watch_desktop_theme\(\);', '', 1),
    (MAIN, "no search for updates at the start",
     r'\n    if !nightly \{\n        app\.start_update_check\(\);\n    \}', '',
     1),
    (UI + "app/prefs.rs", "no updates by itself",
     r'(pub fn check_for_updates\(&mut self\) \{\n).*?\n    \}\n',
     r'\1        self.message = Some(("GridCraft".into(), '
     '"New versions of GridCraft come with LikeOS Packages.".into()));\n'
     '    }\n', 1),
    (MAIN, "the keys that wait for the next picture",
     r'(\n        self\.app\.before_input\(ctx\);)',
     r'\1\n        gridcraft_ui_egui::likeos_keys::in_order(&self.app, ctx, raw);',
     1),
    (MAIN, "the icon of the window",
     r'let bytes = (include_bytes!\("[^"]*/)'
     r'(ai\.storyteller\.gridcraft\.png"\));',
     r'let bytes: &[u8] = if gridcraft_ui_egui::likeos_theme::is_cde() {'
     r' \1cde-\2 } else { \1\2 };', 1),
    # The window manager keeps the release of the mouse button.
    (UI + "ribbon/title_bar.rs", "moving the window",
     r'ui\.ctx\(\)\.send_viewport_cmd\((egui::ViewportCommand::StartDrag)\);',
     r'crate::likeos_window::send(ui.ctx(), \1);', 1),
    (UI + "ribbon/title_bar.rs", "its edges",
     r'(    let Some\(pos\) = ctx\.input\(\|i\| i\.pointer\.hover_pos\(\)\) else \{\s*return;\s*\};\s*'
     r'let l = pos\.x <= screen\.min\.x \+ RESIZE_BAND;)',
     r'    crate::likeos_window::edges(ctx, RESIZE_BAND, controls);\n\1', 1),
    (UI + "ribbon/title_bar.rs", "the pointer at its edges",
     r'(\n    if let Some\(dir\) = dir\s*&& ctx\.input\(\|i\| i\.pointer\.primary_pressed\(\)\))',
     r'\n    if let Some(dir) = dir\n        && !controls.contains(pos)\n    {'
     r'\n        crate::likeos_window::pointer(ctx, dir);\n    }\1', 1),
    (UI + "app.rs", "resizing it",
     r'(for command in self\.viewport_commands\.drain\(\.\.\) \{\s*)'
     r'ctx\.send_viewport_cmd\(command\);',
     r'\1crate::likeos_window::send(ctx, command);', 1),
    (UI + "viewports.rs", "one title bar for every window",
     r'(let mut viewport = builder\(id, data\))\.with_decorations\(true\);',
     r'\1;', 1),
    # The kernel has no Landlock: every program would be refused at its
    # start.  This way GridCraft knows beforehand, and says why.
    ("crates/sandbox/Cargo.toml", "no crates for confining programs",
     *NOT_HERE, 2),
    ("crates/sandbox/src/lib.rs", "no confining of programs", *NOT_HERE, 5),
    ("crates/sandbox/src/policy.rs", "no paths for that", *NOT_HERE, 1),
    ("crates/sandbox/src/probe.rs", "no trying of that", *NOT_HERE, 5),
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
        sys.exit("usage: adapt.py GRIDCRAFT-TREE VENDOR-DIRECTORY\n"
                 "       adapt.py --check GRIDCRAFT-TREE")
    if sys.argv[1] == "--check":
        for file, *rule in TREE:
            edit(pathlib.Path(sys.argv[2]) / file, *rule, lambda *_: None)
        print("every place LikeOS changes in GridCraft is there")
        return
    tree, vendor = (pathlib.Path(a) for a in sys.argv[1:])
    marker = vendor / ".gridcraft-adapted"
    if marker.exists():
        return
    stand_ins(tree, vendor)

    for module in ("likeos_theme.rs", "likeos_keys.rs", "likeos_window.rs"):
        shutil.copy(HERE / module, tree / UI)
    # The pictures inside the program are LikeOS's: window icon, dialogs.
    icons = HERE.parents[3] / "packages/gridcraft/icons"
    assets = tree / "assets/app-icon/hicolor"
    for size in ("128x128", "256x256"):
        for theme, name in (("hicolor", ""), ("LikeOS-CDE", "cde-")):
            shutil.copy(icons / theme / size / "apps/gridcraft.png",
                        assets / size / f"apps/{name}ai.storyteller.gridcraft.png")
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
    print("GridCraft: adapted")


if __name__ == "__main__":
    main()
