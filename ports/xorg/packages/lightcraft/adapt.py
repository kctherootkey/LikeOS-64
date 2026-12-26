#!/usr/bin/env python3
# Fit LightCraft into LikeOS: its source tree, and the crates it brings.
#
#   - "Sync with System" and the first of its light themes show the colours of
#     LikeOS (likeos_theme.rs), and it starts with them;
#   - file dialogs and system messages are GTK's (desktop-helper.c), which
#     sits beside the program;
#   - it does not update itself, likepkg does;
#   - it carries LikeOS's picture of it as its icon.
#
# LightCraft has a new release every few days, and patches with line numbers
# and context would have to be made anew for many of them.  So this looks for
# the few places by what they say, and stops the build where one is missing.
#
# Usage:  adapt.py LIGHTCRAFT-TREE VENDOR-DIRECTORY
#         adapt.py --check LIGHTCRAFT-TREE
#
# The second form changes nothing and only says whether the places in
# LightCraft's own tree are there; the crates are not known by then.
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
          '.map(|exe| exe.with_file_name("lightcraft-desktop"))'
          '.unwrap_or_else(|| "lightcraft-desktop".into())')

# (file, name of the rule, pattern, replacement, at least)
UI = "crates/ui-egui/src/"
MAIN = "apps/lightcraft/src/main.rs"
TREE = [
    (UI + "lib.rs", "the module with the colours of LikeOS",
     r'\npub mod window_place;\n',
     '\npub mod likeos_theme;\npub mod window_place;\n', 1),
    (UI + "theme.rs", "the colours of LikeOS",
     r'(\n    pub fn )for_kind(\(kind: ThemeKind\) -> Tokens \{\n)',
     r'\1for_kind\2'
     '        let own = Self::own_for_kind(kind);\n'
     '        if kind == ThemeKind::Silver { '
     'crate::likeos_theme::light(own) } else { own }\n    }\n'
     r'\n    pub(crate) fn own_for_kind\2', 1),
    (UI + "theme.rs", "their name", r'ThemeKind::Silver => "Silver",',
     'ThemeKind::Silver => crate::likeos_theme::name("Silver"),', 1),
    (UI + "state/settings.rs", "the desktop is a light one",
     r'AppearanceMode::Auto => (system == Some\(egui::Theme::Light\)),',
     r'AppearanceMode::Auto => \1 || crate::likeos_theme::is_desktop(),', 1),
    (UI + "state/settings.rs", "the start with the desktop's colours",
     r'(\n *appearance_mode: )AppearanceMode::Dark,(\n *dark_theme:)',
     r'\1if crate::likeos_theme::is_desktop() { AppearanceMode::Auto }'
     r' else { AppearanceMode::Dark },\2', 1),
    (MAIN, "no search for updates at the start",
     r'app\.set_startup_update_check\(([^;]*)\);',
     r'let _ = \1;\n                app.set_startup_update_check(false);', 1),
    (UI + "dialogs/settings/general.rs", "no choice of that either",
     r'\n *#\[cfg\(not\(target_arch = "wasm32"\)\)\]'
     r'\n *if !crate::channel::is_nightly\(\) \{'
     r'\n *check\(ui, "settings\.checkForUpdatesAtStart", [^\n]*\n *\}', '',
     1),
    (UI + "dialogs/updates_ui.rs", "no updates by itself",
     r'app\.updates_rt\.check_requested = true;\s*'
     r'if let Some\(ctx\) = &app\.updates_rt\.repaint \{\s*'
     r'ctx\.request_repaint\(\);\s*\}',
     'if let Some(ctx) = app.updates_rt.repaint.clone() {'
     '\n            app.toast(&ctx, "New versions of LightCraft come with '
     'LikeOS Packages.");\n        }', 1),
    # Every start would first try Vulkan, which LikeOS does not have.
    ("apps/lightcraft/src/window_gpu.rs", "the window is drawn with OpenGL",
     r'\(forced\.is_none\(\) && (failed\.is_some_and\(\|f\| f != '
     r'WindowRenderer::Glow\))\)',
     r'(forced.is_none() && (\1 || (failed.is_none() && '
     r'lightcraft_ui_egui::likeos_theme::is_desktop())))', 1),
    (MAIN, "no advice at every start to get Vulkan",
     r'app\.gpu_notice = true;',
     'app.gpu_notice = !lightcraft_ui_egui::likeos_theme::is_desktop();', 1),
    (MAIN, "the icon of the window",
     r'let png: &\[u8\] = (include_bytes!\("[^"]*/hicolor/256x256/apps/)'
     r'(ai\.storyteller\.lightcraft\.png"\));',
     r'let png: &[u8] = if lightcraft_ui_egui::likeos_theme::is_cde() {'
     r' \1cde-\2 } else { \1\2 };', 1),
]

# There are two dialog libraries, of the shared parts and of LightCraft itself;
# a rule for one of them names its version after an "@".
CRATES = [
    ("rfd", "src/backend/linux/zenity.rs", "the program for dialogs",
     r'Command::new\("zenity"\);\s*cmd\.arg\("--no-markup"\);',
     f'Command::new({HELPER});', 1),
    # What the dialog library knows and that backend does not pass on.
    ("rfd@0.17", "src/backend/linux/zenity.rs", "title, folder and parent window",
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
    # The newer one passes on the folder, by starting the program in it.
    ("rfd@0.18", "src/backend/linux/zenity.rs", "title and parent window",
     r'if let Some\(dir\) = dialog\.starting_directory\.as_ref\(\) \{'
     r'\s*command\.current_dir\(dir\);\s*\}',
     'add_place(&mut command, dialog);', 1),
    # The program always separates files so.
    ("rfd@0.18", "src/backend/linux/zenity.rs", "several files",
     r',\s*"--separator=\\n"', '', 2),
    # One file on a line: '|' and blanks at the ends are part of a name.
    ("rfd@0.17", "src/backend/linux/zenity.rs", "several files",
     r"buffer\.trim\(\)\.split\('\|'\)",
     r"buffer.trim_end_matches('\\n').split('\\n')", 2),
    ("rfd@0.17", "src/backend/linux/zenity.rs", "one file",
     r'buffer\.trim\(\);', r"buffer.trim_end_matches('\\n');", 3),
    ("craft-dialogs", "src/probe.rs", "dialogs are always there",
     r'zenity: std::env::var_os\("PATH"\)[^\n]*,\n',
     'zenity: { let _ = on_path; true },\n', 1),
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
        sys.exit("usage: adapt.py LIGHTCRAFT-TREE VENDOR-DIRECTORY\n"
                 "       adapt.py --check LIGHTCRAFT-TREE")
    if sys.argv[1] == "--check":
        for file, *rule in TREE:
            edit(pathlib.Path(sys.argv[2]) / file, *rule, lambda *_: None)
        print("every place LikeOS changes in LightCraft is there")
        return
    tree, vendor = (pathlib.Path(a) for a in sys.argv[1:])
    marker = vendor / ".lightcraft-adapted"
    if marker.exists():
        return
    stand_ins(tree, vendor)

    shutil.copy(HERE / "likeos_theme.rs", tree / "crates/ui-egui/src/")
    # The pictures inside the program are LikeOS's: window icon, About.
    icons = HERE.parents[3] / "packages/lightcraft/icons"
    assets = tree / "assets/app-icon/hicolor"
    for size in ("128x128", "256x256"):
        for theme, name in (("hicolor", ""), ("LikeOS-CDE", "cde-")):
            shutil.copy(icons / theme / size / "apps/lightcraft.png",
                        assets / size / f"apps/{name}ai.storyteller.lightcraft.png")
    for file, *rule in TREE:
        edit(tree / file, *rule, lambda path, text: path.write_text(text))
    for name, file, *rule in CRATES:
        name, _, version = name.partition("@")
        found = adapt_crates.crates(vendor, name)
        if version:
            found = [c for c in found
                     if c.name.startswith(f"{name}-{version}.")]
        elif not found:
            sys.exit(f"adapt: no crate {name} in {vendor}")
        for crate in found:
            edit(crate / file, *rule,
                 lambda path, text: adapt_crates.write(crate, path, text))
    # A version neither of the rules above is for.
    for crate in adapt_crates.crates(vendor, "rfd"):
        text = (crate / "src/backend/linux/zenity.rs").read_text()
        if "add_place(&mut command" not in text:
            sys.exit(f"adapt: {crate.name}: its dialogs need rules of their own")
    # The logos of ArtCraft are not free, and a changed LightCraft must not carry
    # them.  It shows none; a later version that does will not compile.
    shutil.rmtree(tree / "docs/brand")
    marker.write_text("")
    print("LightCraft: adapted")


if __name__ == "__main__":
    main()
