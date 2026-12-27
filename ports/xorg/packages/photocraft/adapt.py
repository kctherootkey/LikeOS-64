#!/usr/bin/env python3
# Fit PhotoCraft into LikeOS: its source tree, and the crates it brings.
#
#   - the first of its light themes shows the colours of LikeOS
#     (likeos_theme.rs), and it starts with that one;
#   - file dialogs and system messages are GTK's (desktop-helper.c), which
#     sits beside the program;
#   - it draws with OpenGL;
#   - it does not update itself, likepkg does;
#   - it carries LikeOS's picture of it as its icon.
#
# PhotoCraft has a new release every few days, and patches with line numbers
# and context would have to be made anew for many of them.  So this looks for
# the few places by what they say, and stops the build where one is missing.
#
# Usage:  adapt.py PHOTOCRAFT-TREE VENDOR-DIRECTORY
#         adapt.py --one-of-each PHOTOCRAFT-TREE
#         adapt.py --check PHOTOCRAFT-TREE
#
# The second form comes before the crates are fetched, see one_of_each().  The
# third changes nothing and only says whether the places in PhotoCraft's own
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
          '.map(|exe| exe.with_file_name("photocraft-desktop"))'
          '.unwrap_or_else(|| "photocraft-desktop".into())')

# (file, name of the rule, pattern, replacement, at least)
UI = "crates/ui-egui/src/"
APP = "apps/photocraft/src/"
DESKTOP = "photocraft_ui_egui::likeos_theme::is_desktop()"
TREE = [
    (UI + "lib.rs", "the module with the colours of LikeOS",
     r'\npub mod theme;\n', '\npub mod likeos_theme;\npub mod theme;\n', 1),
    (UI + "theme.rs", "the colours of LikeOS",
     r'(fn from\(palette: Palette\) -> Self \{\n[^\n]*\n[^\n]* tokens: )'
     r'Tokens::for_palette\(palette\),',
     r'\1match palette {'
     '\n            Palette::ProLight => '
     'crate::likeos_theme::light(Tokens::for_palette(palette)),'
     '\n            _ => Tokens::for_palette(palette),\n        },', 1),
    (UI + "theme.rs", "their name", r'Palette::ProLight => ("Pro \(Light\)"),',
     r'Palette::ProLight => crate::likeos_theme::name(\1),', 1),
    (UI + "app/framework.rs", "the colours of menus and dialogs",
     r'let root = match theme\.library\(\) \{\n( *)Some\(def\) => '
     r'base_root\(\)\.library_theme\(Arc::clone\(def\)\),',
     r'let likeos = crate::likeos_theme::library_theme('
     r'theme.id().as_str(), theme.is_dark());'
     r'\n        let root = match likeos.as_ref().or(theme.library()) {'
     r'\n\1Some(def) => base_root().library_theme(Arc::clone(def)),', 1),
    # The programs of this family tell each other what is chosen, and nothing
    # is while each has what it starts with.
    (UI + "app/framework.rs", "the start with these colours",
     r'(\n *mode: )ModeChoice::Dark,(\n *size: Size::default\(\),)',
     r'\1if crate::likeos_theme::is_desktop() { ModeChoice::System }'
     r' else { ModeChoice::Dark },\2', 1),
    ("crates/engine-core/src/prefs.rs", "and in the settings",
     r'(\n *appearance_mode: )AppearanceMode::Dark,(\n *dark_theme:)',
     r'\1if std::path::Path::new("/etc/likeos/theme.conf").exists() '
     r'{ AppearanceMode::Auto } else { AppearanceMode::Dark },\2', 1),
    (UI + "prefs/prefs_ui/appearance.rs", "the desktop is a light one",
     r'AppearanceMode::Auto => (system == Some\(egui::Theme::Light\)),',
     r'AppearanceMode::Auto => \1 || crate::likeos_theme::is_desktop(),', 1),
    (UI + "updates_ui.rs", "no search for updates at the start",
     r'if app\.session\.prefs\(\)\.general\.automatically_check_updates '
     r'\{\s*updater\.check_at_start\(\);\s*\} else \{\s*'
     r'(updater\.read_last_update\(\);)\s*\}', r'\1', 1),
    (UI + "prefs/prefs_ui/fields.rs", "no choice of that either",
     r'(for path in \[\n)( *)("interface\.theme",)',
     r'\1\2"general.automaticallyCheckUpdates",\n\2\3', 1),
    (UI + "updates_ui.rs", "no updates by itself",
     r'\n    let updater = app\.updates_rt\.updater\.as_mut\(\)\.ok_or_else'
     r'\(\|\| \{.*?\n    \}\)\?;\n    updater\.check_now\(\);'
     r'\n    app\.ui\.updates_open = true;'
     r'\n    Ok\(serde_json::json!\(\{"status": "checking"\}\)\)',
     '\n    crate::notices::post(app, "New versions of PhotoCraft come with '
     'LikeOS Packages.", Vec::new(), crate::notices::Tone::Neutral, None);'
     '\n    Ok(serde_json::json!({"status": "packages"}))', 1),
    (UI + "menus/state.rs", "that item of the menu can be chosen",
     r'("help\.about" \| )("help\.systemInfo")',
     r'\1"help.checkForUpdates" | \2', 1),
    # LikeOS has no profiles of screens, so that is no news either.
    (UI + "monitor_status.rs", "no word about the screen's profile",
     r'(\n    if fresh\.is_empty\(\))( \{\n        return;)',
     r'\1 || crate::likeos_theme::is_desktop()\2', 1),
    (UI + "gpu_status.rs", "the name of the system",
     r'\("os", std::env::consts::OS\)',
     '("os", if crate::likeos_theme::is_desktop() { "LikeOS" } '
     'else { std::env::consts::OS })', 1),
    # As upstream's own releases have it; so the list of licences has it too.
    ("apps/photocraft/Cargo.toml", "photos of telephones",
     r'(\n\[features\]\n)', r'\1default = ["heif"]\n', 1),
    ("apps/photocraft-cli/Cargo.toml", "also on the command line",
     r'(\n\[features\]\ndefault = \[)', r'\1"heif", ', 1),
    # The other ways there are would be tried first, and LikeOS has none.
    (APP + "gpu_startup.rs", "the window is drawn with OpenGL",
     r'(Some\(match plan\.backend \{\n *)GpuBackend::Auto => return None,',
     rf'\1GpuBackend::Auto if {DESKTOP} => wgpu::Backends::GL,'
     r'\n        GpuBackend::Auto => return None,', 1),
    # Without a graphics card for it, as in most virtual machines, that is
    # nothing to be told at every start.
    (APP + "main.rs", "no question about graphics at every start",
     r'if software_window && mode != ',
     rf'if software_window && !{DESKTOP} && mode != ', 1),
    (APP + "app_icon.rs", "the icon of the window",
     r'(if flavor != crate::build_flavor::BuildFlavor::NightlyV1 \{\n *)PNG\n',
     r'\1if photocraft_ui_egui::likeos_theme::is_cde() {'
     r' include_bytes!("../../../assets/app-icon/hicolor/256x256/apps/'
     r'cde-ai.storyteller.photocraft.png") } else { PNG }\n', 1),
    (UI + "panels/brand.rs", "the icon in the title row",
     r'photocraft_codecs::decode\(ICON_PNG\)',
     'photocraft_codecs::decode(if crate::likeos_theme::is_cde() '
     '{ CDE_ICON_PNG } else { ICON_PNG })', 1),
    (UI + "panels/brand.rs", "and its picture for LikeOS CDE",
     r'\nconst ICON_PNG(: &\[u8\] = include_bytes!\("[^"]*/)'
     r'(ai\.storyteller\.photocraft\.png"\);)',
     r'\nconst ICON_PNG\1\2\nconst CDE_ICON_PNG\1cde-\2', 1),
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
    ("socket2", "src/sys/unix.rs", "msg_iovlen is a size_t",
     r'(\n        any\(\n            )(target_env = "gnu",)'
     r'(\n            all\(target_env = "uclibc", target_pointer_width = "64"\)'
     r'\n[^;]*;?[^;]*\ntype IovLen = usize;)',
     r'\1\2 target_env = "likeos",\3', 1),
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


def one_of_each(tree):
    """PhotoCraft and the libraries it shares with its siblings each name a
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
        sys.exit("usage: adapt.py PHOTOCRAFT-TREE VENDOR-DIRECTORY\n"
                 "       adapt.py --one-of-each PHOTOCRAFT-TREE\n"
                 "       adapt.py --check PHOTOCRAFT-TREE")
    if sys.argv[1] == "--one-of-each":
        one_of_each(pathlib.Path(sys.argv[2]))
        return
    if sys.argv[1] == "--check":
        for file, *rule in TREE:
            edit(pathlib.Path(sys.argv[2]) / file, *rule, lambda *_: None)
        print("every place LikeOS changes in PhotoCraft is there")
        return
    tree, vendor = (pathlib.Path(a) for a in sys.argv[1:])
    marker = vendor / ".photocraft-adapted"
    if marker.exists():
        return
    stand_ins(tree, vendor)

    shutil.copy(HERE / "likeos_theme.rs", tree / "crates/ui-egui/src/")
    # The pictures inside the program are LikeOS's: window icon, title row.
    icons = HERE.parents[3] / "packages/photocraft/icons"
    assets = tree / "assets/app-icon/hicolor"
    for size in ("128x128", "256x256"):
        for theme, name in (("hicolor", ""), ("LikeOS-CDE", "cde-")):
            shutil.copy(icons / theme / size / "apps/photocraft.png",
                        assets / size / f"apps/{name}ai.storyteller.photocraft.png")
    for file, *rule in TREE:
        edit(tree / file, *rule, lambda path, text: path.write_text(text))
    for name, file, *rule in CRATES:
        found = adapt_crates.crates(vendor, name)
        if not found:
            sys.exit(f"adapt: no crate {name} in {vendor}")
        for crate in found:
            edit(crate / file, *rule,
                 lambda path, text: adapt_crates.write(crate, path, text))
    # The logos of ArtCraft are not free, and a changed PhotoCraft must not
    # carry them.  It shows none; a later version that does will not compile.
    shutil.rmtree(tree / "docs/brand")
    marker.write_text("")
    print("PhotoCraft: adapted")


if __name__ == "__main__":
    main()
