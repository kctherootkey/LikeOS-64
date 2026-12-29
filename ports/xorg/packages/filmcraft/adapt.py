#!/usr/bin/env python3
# Fit FilmCraft into LikeOS: its source tree, and the crates it brings.
#
#   - its light appearance shows the colours of LikeOS (likeos_theme.rs), and
#     it starts with that one;
#   - it plays and records through LikeOS's audio service (likeos_host.rs);
#   - file dialogs and system messages are GTK's (desktop-helper.c), which
#     sits beside the program;
#   - it draws with OpenGL;
#   - it does not update itself, likepkg does;
#   - it carries LikeOS's picture of it as its icon;
#   - it says in words who makes it: the logos of ArtCraft are not free, and
#     a changed FilmCraft must not carry them.
#
# FilmCraft has a new release every few days, and patches with line numbers
# and context would have to be made anew for many of them.  So this looks for
# the few places by what they say, and stops the build where one is missing.
#
# Usage:  adapt.py FILMCRAFT-TREE VENDOR-DIRECTORY
#         adapt.py --check FILMCRAFT-TREE
#
# The second form changes nothing and only says whether the places in
# FilmCraft's own tree are there; the crates are not known by then.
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
          '.map(|exe| exe.with_file_name("filmcraft-desktop"))'
          '.unwrap_or_else(|| "filmcraft-desktop".into())')

# (file, name of the rule, pattern, replacement, at least)
UI = "crates/ui-egui/src/"
PREFS = "crates/engine/src/settings/prefs.rs"
MAIN = "apps/filmcraft/src/main.rs"
DESKTOP = "filmcraft_ui_egui::likeos_theme::is_desktop()"
# The same question where the user interface is not known.
LIKEOS = 'std::path::Path::new("/etc/likeos/theme.conf").exists()'
TREE = [
    (UI + "lib.rs", "the module with the colours of LikeOS",
     r'\npub mod theme;\n', '\npub mod likeos_theme;\npub mod theme;\n', 1),
    (UI + "theme.rs", "the colours of LikeOS",
     r'(\n            ThemeKind::Light => )(Tokens \{\n.*?\n            \}),\n',
     r'\1crate::likeos_theme::light(\2),\n', 1),
    (UI + "theme.rs", "with their own blue",
     r'(fn with_appearance\([^\n]*\n)( *)(if let Some\(\[r, g, b\]\) = )'
     r'highlight \{',
     r'\1\2\3crate::likeos_theme::highlight(self.kind, highlight) {', 1),
    # The window manager moves the window and keeps the release of the mouse
    # button: FilmCraft would take it for held, show no button under the
    # pointer and miss the next press.  Its library ends such a press by
    # itself if it is the one that asks the window manager.
    (UI + "header.rs", "moving the window",
     r'ui\.ctx\(\)\.send_viewport_cmd\(egui::ViewportCommand::StartDrag\);',
     r'use craft_ui::runtime::windows::{WindowAction, act};'
     '\n        if !act(ui.ctx(), ui.ctx().viewport_id(), '
     'WindowAction::StartMove) {'
     r'\n            \g<0>\n        }', 1),
    # The text on it has the colour of all text, which the light one is not
    # readable with on the accent.
    (UI + "theme.rs", "what is selected",
     r'(\n    v\.selection\.stroke = Stroke::new\(1\.0, Color32::WHITE\);\n)',
     r'\1    if let Some((ground, text)) = crate::likeos_theme::selection(t) {'
     '\n        v.selection.bg_fill = ground;'
     '\n        v.selection.stroke = Stroke::new(1.0, text);\n    }\n', 1),
    (UI + "panels/import_mode.rs", "the text of the first link",
     r'(layout_no_wrap\(label\.to_string\(\), Tokens::ui\(13\.0\), )t\.text\);'
     r'(?=\n *let r = [^\n]*\n[^\n]*"imp-link")',
     r'\1Color32::PLACEHOLDER);', 1),
    (UI + "framework.rs", "the colours of menus and dialogs",
     r'let root = (RootEnv::new\(\)\.mode\(mode\)[^\n]*\n)',
     r'let mut root = \1'
     '    if let Some(theme) = crate::likeos_theme::library_theme()\n'
     '        && !app.ui.dark\n'
     '    {\n'
     '        root = root.library_theme(theme);\n'
     '    }\n', 1),
    (PREFS, "the start with these colours",
     r'(\n *appearance_mode: )"dark"(\.into\(\),\n *dark_theme: )',
     rf'\1if {LIKEOS} {{ "auto" }} else {{ "dark" }}\2', 1),
    (UI + "app/prefs.rs", "the desktop is a light one",
     r'(fn system_theme\(&self, ctx: &egui::Context\)[^\n]*\n)',
     r'\1        if crate::likeos_theme::is_desktop() {'
     '\n            return Some(egui::Theme::Light);\n        }\n', 1),
    (MAIN, "no search for updates at the start",
     r'app\.set_startup_update_check\(session_notice\.is_none\(\)\);',
     'app.set_startup_update_check(false);', 1),
    (UI + "updates_ui.rs", "no updates by itself",
     r'\n *app\.updates_rt\.check_requested = true;'
     r'\n *app\.updates_rt\.manual_window_open = true;',
     '\n        app.notice = Some(crate::notices::Notice::new('
     'crate::os_window::name(),'
     '\n            vec!["New versions of FilmCraft come with LikeOS '
     'Packages.".to_owned()]));', 1),
    (UI + "links.rs", "nor a promise of them",
     r'tl!\("Looks for a newer FilmCraft release and offers to update\."\)',
     '"Says where new versions of FilmCraft come from."', 1),
    # The other ways there are would be tried first, and LikeOS has none.
    ("apps/filmcraft/src/graphics.rs", "the window is drawn with OpenGL",
     r'(\n *)Mode::Default => \{\}\n',
     rf'\1Mode::Default if {DESKTOP} => create.instance_descriptor.backends = '
     r'backend_override.unwrap_or(Backends::GL),'
     r'\1Mode::Default => {}\n', 1),
    # As in most virtual machines, and nothing to be told at every start.
    (UI + "app/gpu.rs", "no word about graphics at every start",
     r'(\n *)(self\.ui\.status = format!\("\{\} \(\{why\}\)", [^\n]*;)',
     r'\1if !crate::likeos_theme::is_desktop() {\1    \2\1}', 1),
    ("apps/filmcraft/src/graphics.rs", "the name of the system",
     r'(env!\("CARGO_PKG_VERSION"\), )std::env::consts::OS,',
     rf'\1if {DESKTOP} {{ "LikeOS" }} else {{ std::env::consts::OS }},', 1),
    (MAIN, "also in the log", r'(version_text\(\), )std::env::consts::OS,',
     rf'\1if {DESKTOP} {{ "LikeOS" }} else {{ std::env::consts::OS }},', 1),
    ("crates/engine/src/project_tools.rs", "and in the report",
     r'"detail": format!\("\{\} \(\{\}\)", std::env::consts::OS,',
     f'"detail": format!("{{}} ({{}})", if {LIKEOS} {{ "LikeOS" }} '
     'else { std::env::consts::OS },', 1),
    (MAIN, "the icon of the window",
     r'let png = if (build_flavor::COMPILED == [^\n]*?) '
     r'\{ nightly \} else \{ stable \};',
     r'let png = if \1 {'
     '\n        nightly'
     '\n    } else if filmcraft_ui_egui::likeos_theme::is_cde() {'
     '\n        include_bytes!("../../../assets/app-icon/hicolor/256x256/apps/'
     'cde-ai.storyteller.filmcraft.png")'
     '\n    } else {\n        stable\n    };', 1),
    (UI + "panels/dialogs.rs", "no logo in About",
     r'\n *// ArtCraft wordmark[^\n]*\n *let \(r, _\) = [^\n]*'
     r'\n *crate::brand::paint_wordmark\([^\n]*\);'
     r'\n *ui\.add_space\([^\n]*\);', '', 1),
    (UI + "panels/dialogs.rs", "words in its place",
     r'(\n *)(ui\.label\(tl!\("A clean-room, [^\n]*\);)',
     r'\1\2\1ui.label("Based on FilmCraft by the ArtCraft team, changed for '
     'LikeOS.");', 1),
    (UI + "panels/import_mode.rs", "no logo on the start page",
     r'\n *// ArtCraft wordmark[^\n]*\n *let logo = '
     r'crate::brand::paint_wordmark\([^\n]*\);\n *let tx = [^\n]*;',
     '\n    let tx = rect.min.x + 24.0;', 1),
    (UI + "lib.rs", "nor its module", r'\npub mod brand;', '', 1),
    # The timeline says nothing about the pointer during a drag, which is the
    # arrow then: the hand stays, and closes on what it holds.
    (UI + "panels/timeline/interact.rs", "the hand closes in a drag",
     r'(\nfn hover_cursor\([^\n]*\{\n    let ctx = ui\.ctx\(\)\.clone\(\);\n)',
     r'\1    if matches!('
     '\n        app.tl.drag,'
     '\n        Some(Drag::Pan { .. } | Drag::WorkArea { edge: None, .. } '
     '| Drag::Transition { edge: None, .. })'
     '\n    ) {'
     '\n        ctx.set_cursor_icon(CursorIcon::Grabbing);'
     '\n    }\n', 1),
    (UI + "panels/timeline/interact.rs", "and as soon as it takes hold",
     r'(\n *)(\(Tool::Hand, )_(\) => CursorIcon::Grab,)',
     r'\1\2Grab::Other(Hit::Ruler)\3'
     r'\1(Tool::Hand, _) if app.tl.pressed.is_some() => CursorIcon::Grabbing,'
     r'\1\2_\3', 1),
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
    # The library for sound knows LikeOS's service as one more "host", in the
    # place of the one that is there for every system of this family.
    ("cpal", "src/host/mod.rs", "the sound of LikeOS",
     r'#\[cfg\((any\(\n    target_os = "linux",[^)]*\))\)\]\n'
     r'pub\(crate\) mod alsa;\n',
     r'#[cfg(all(\1, not(target_env = "likeos")))]' '\npub(crate) mod alsa;\n'
     '#[cfg(target_env = "likeos")]\npub(crate) mod likeos;\n', 1),
    ("cpal", "src/platform/mod.rs", "as the one there is",
     r'(\n// TODO: Add pulseaudio[^\n]*\n)#\[cfg\((any\([^)]*\))\)\]\n'
     r'(mod platform_impl \{\n    pub use crate::host::alsa::)',
     r'''\1#[cfg(target_env = "likeos")]
mod platform_impl {
    pub use crate::host::likeos::{
        Device as LikeosDevice, Devices as LikeosDevices, Host as LikeosHost,
        Stream as LikeosStream, SupportedInputConfigs as LikeosSupportedInputConfigs,
        SupportedOutputConfigs as LikeosSupportedOutputConfigs,
    };

    impl_platform_host!(Likeos likeos "LikeOS");

    /// The default host for the current compilation target platform.
    pub fn default_host() -> Host {
        LikeosHost::new()
            .expect("the default host should always be available")
            .into()
    }
}

#[cfg(all(\2, not(target_env = "likeos")))]
\3''', 1),
    ("cpal", "Cargo.toml", "without the library of the other",
     r"\n\[target\.'cfg\((any\(target_os = \"linux\"[^']*\))\)'"
     r"\.dependencies\.alsa\]",
     "\n[target.'cfg(all(\\1, not(target_env = \"likeos\")))'"
     '.dependencies.alsa]', 1),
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
        sys.exit("usage: adapt.py FILMCRAFT-TREE VENDOR-DIRECTORY\n"
                 "       adapt.py --check FILMCRAFT-TREE")
    if sys.argv[1] == "--check":
        for file, *rule in TREE:
            edit(pathlib.Path(sys.argv[2]) / file, *rule, lambda *_: None)
        print("every place LikeOS changes in FilmCraft is there")
        return
    tree, vendor = (pathlib.Path(a) for a in sys.argv[1:])
    marker = vendor / ".filmcraft-adapted"
    if marker.exists():
        return
    stand_ins(tree, vendor)

    shutil.copy(HERE / "likeos_theme.rs", tree / "crates/ui-egui/src/")
    # The pictures inside the program are LikeOS's: the window's icon.
    icons = HERE.parents[3] / "packages/filmcraft/icons"
    assets = tree / "assets/app-icon/hicolor"
    for size in ("128x128", "256x256"):
        for theme, name in (("hicolor", ""), ("LikeOS-CDE", "cde-")):
            shutil.copy(icons / theme / size / "apps/filmcraft.png",
                        assets / size / f"apps/{name}ai.storyteller.filmcraft.png")
    for file, *rule in TREE:
        edit(tree / file, *rule, lambda path, text: path.write_text(text))
    for name, file, *rule in CRATES:
        found = adapt_crates.crates(vendor, name)
        if not found:
            sys.exit(f"adapt: no crate {name} in {vendor}")
        for crate in found:
            edit(crate / file, *rule,
                 lambda path, text: adapt_crates.write(crate, path, text))
    shutil.copy(HERE / "likeos_host.rs",
                adapt_crates.crates(vendor, "cpal")[0] / "src/host/likeos.rs")
    # Whatever a later version shows of them, it does not compile.
    shutil.rmtree(tree / "docs/brand")
    (tree / UI / "brand.rs").unlink()
    marker.write_text("")
    print("FilmCraft: adapted")


if __name__ == "__main__":
    main()
