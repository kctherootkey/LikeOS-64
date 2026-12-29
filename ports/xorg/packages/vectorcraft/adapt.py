#!/usr/bin/env python3
# Fit VectorCraft into LikeOS: its source tree, and the crates it brings.
#
#   - the lightest of its appearances shows the colours of LikeOS
#     (likeos_theme.rs), and it starts with that one;
#   - file dialogs and system messages are GTK's (desktop-helper.c), which
#     sits beside the program;
#   - it draws its window with OpenGL;
#   - it does not update itself, likepkg does;
#   - it carries LikeOS's picture of it as its icon.
#
# VectorCraft has a new release every few days, and patches with line numbers
# and context would have to be made anew for many of them.  So this looks for
# the few places by what they say, and stops the build where one is missing.
#
# Usage:  adapt.py VECTORCRAFT-TREE VENDOR-DIRECTORY
#         adapt.py --check VECTORCRAFT-TREE
#
# The second form changes nothing and only says whether the places in
# VectorCraft's own tree are there; the crates are not known by then.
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
          '.map(|exe| exe.with_file_name("vectorcraft-desktop"))'
          '.unwrap_or_else(|| "vectorcraft-desktop".into())')

# (file, name of the rule, pattern, replacement, at least)
UI = "crates/ui-egui/src/"
APP = "apps/vectorcraft/src/"
ICONS = "assets/app-icon/hicolor/"
ICON = "ai.storyteller.vectorcraft.png"
OURS = "crate::likeos_theme::"
THEIRS = "vectorcraft_ui_egui::likeos_theme::"
# The same question where the user interface is not known.
LIKEOS = 'std::path::Path::new("/etc/likeos/theme.conf").exists()'

CUT = "crates/cut/src/device.rs"
# What that file uses of the crate, for a system without serial ports.
SERIAL = '''
mod serialport {
    use std::io;
    use std::time::Duration;

    pub(super) enum ClearBuffer {
        Input,
    }

    pub(super) trait SerialPort: io::Read + io::Write + Send {
        fn clear(&self, what: ClearBuffer) -> io::Result<()>;
    }

    pub(super) struct PortInfo {
        pub(super) port_name: String,
    }

    pub(super) struct Builder;

    impl Builder {
        pub(super) fn timeout(self, _: Duration) -> Self {
            self
        }
        pub(super) fn open(self) -> io::Result<Box<dyn SerialPort>> {
            Err(io::Error::new(io::ErrorKind::Unsupported, "this system has no serial ports"))
        }
    }

    pub(super) fn new(_: &str, _: u32) -> Builder {
        Builder
    }

    pub(super) fn available_ports() -> io::Result<Vec<PortInfo>> {
        Ok(Vec::new())
    }
}
'''

TREE = [
    (UI + "lib.rs", "the module with the colours of LikeOS",
     r'\npub mod theme;\n', '\npub mod likeos_theme;\npub mod theme;\n', 1),
    # Everything in the window has its colours from here.
    (UI + "app.rs", "the colours of LikeOS",
     r'(\n    let mut root = )RootEnv::new\(\)\.theme\(theme\)(\.mode\(mode\))',
     rf'\1match {OURS}library_theme(theme.as_str(), mode) {{'
     '\n        Some(likeos) => RootEnv::new().library_theme(likeos),'
     '\n        None => RootEnv::new().theme(theme),\n    }'
     r'\n    \2', 1),
    ("crates/engine/src/prefs.rs", "the start with these colours",
     r'(\n *ui_brightness: )s\("mediumDark"\),',
     rf'\1s(if {LIKEOS} {{ "light" }} else {{ "mediumDark" }}),', 1),
    # A first start takes the value of the window for the one above.
    (UI + "state.rs", "and what the window starts with",
     r'(\n *brightness: )Brightness::MediumDark,',
     rf'\1if {OURS}is_desktop() {{ Brightness::Light }} '
     'else { Brightness::MediumDark },', 1),
    # Updates.
    (APP + "main.rs", "no search for updates at the start",
     r'app\.set_startup_update_check\(',
     rf'\g<0>!{THEIRS}is_desktop() && ', 1),
    (UI + "updates_ui.rs", "but where they come from",
     r'(\npub\(crate\) fn check\(app: [^\n]*\n)(.*?)'
     r'(\n *let dialogs = app\.dialogs\(\)[^\n]*;)',
     rf'\1\2\3\n    if {OURS}is_desktop() {{'
     '\n        dialogs.with(|h| {'
     '\n            if !h.is_open::<HostedAlert>() {'
     '\n                h.open(HostedAlert::new(Alert::new('
     '\n                    tl!("VectorCraft Updates").to_string(),'
     '\n                    "New versions of VectorCraft come with LikeOS '
     'Packages.".to_owned(),'
     '\n                )));\n            }\n        });'
     '\n        return Ok(Value::Null);\n    }', 1),
    # The other ways there are would be tried first, and LikeOS has none.
    (APP + "main.rs", "the window is drawn with OpenGL",
     r'(create\.instance_descriptor\.backends = left_out\.backends\()'
     r'(gpu::backends\([^()]*\))\)',
     rf'\1if !env_set && {THEIRS}is_desktop() {{'
     r' eframe::wgpu::Backends::GL } else { \2 })', 1),
    # The name of the system.
    (APP + "hang_watch.rs", "the system in a report",
     r'std::env::consts::OS,',
     f'if {THEIRS}is_desktop() {{ "LikeOS" }} else {{ std::env::consts::OS }},',
     1),
    # Cutting machines: LikeOS has no serial ports and gives programs no USB
    # devices.  Those on the network, and files, stay.
    ("crates/cut/Cargo.toml", "no crate for serial ports",
     r'(\ndevice = \[)"dep:serialport", ', r'\1', 1),
    (CUT, "no cutters on USB",
     r'(\npub const USB: bool = )cfg!\([^;]*;', r'\1false;', 1),
    (CUT, "and none on a serial port",
     r'\Z', SERIAL, 1),
    (UI + "dialogs/cut.rs", "they are not offered",
     r'(let kinds = \[\("usb", usb\), )\("serial", "Serial Port"\), ', r'\1', 1),
    (UI + "dialogs/cut.rs", "the network comes first",
     r'(device::USB \{ "usb" \} else \{ )"serial"( \})', r'\1"network"\2', 1),
    # Icons and who makes it.
    (APP + "main.rs", "the icon of the window",
     r'(#\[cfg\(not\(target_os = "macos"\)\)\]\n *let png: &\[u8\] = )'
     r'(include_bytes!\("[^"]*/256x256/apps/)([^"]*"\));',
     rf'\1if {THEIRS}is_cde() {{ \2cde-\3 }} else {{ \2\3 }};', 1),
    (UI + "brand.rs", "the icon in the window",
     r'\nconst ICON_PNG(: &\[u8\] = include_bytes!\("[^"]*/)([^"/]*"\);)',
     r'\nconst ICON_PNG\1\2\nconst CDE_ICON_PNG\1cde-\2', 1),
    (UI + "brand.rs", "and its picture for LikeOS CDE",
     r'(craft_image_codecs::Format::Png, )ICON_PNG\)',
     rf'\1if {OURS}is_cde() {{ CDE_ICON_PNG }} else {{ ICON_PNG }})', 1),
    (UI + "credits.rs", "what About says of LikeOS",
     r'(\n *)(// The GPU the window renders with)',
     rf'\1if {OURS}is_desktop() {{'
     r'\1    built_with.push_str("\\nChanged for LikeOS. New versions come '
     r'with LikeOS Packages.");\1}\1\2', 1),
]

ZENITY = "src/backend/linux/zenity.rs"
CRATES = [
    ("rfd", ZENITY, "the program for dialogs",
     r'Command::new\("zenity"\);\s*cmd\.arg\("--no-markup"\);',
     f'Command::new({HELPER});', 1),
    # What the dialog library knows and that backend does not pass on.
    ("rfd", ZENITY, "title, folder and parent window",
     r'(?<=\n)    add_filename\(&mut command, &dialog\.file_name\);\n',
     '    add_filename(&mut command, &dialog.file_name);\n'
     '    add_place(&mut command, dialog);\n', 5),
    ("rfd", ZENITY, "their options",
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
    ("rfd", ZENITY, "several files",
     r"buffer\.trim\(\)\.split\('\|'\)",
     r"buffer.trim_end_matches('\\n').split('\\n')", 2),
    ("rfd", ZENITY, "one file",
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


def colours_known(vendor):
    """The library of themes takes none of LikeOS's colours when it does not
    know the name of one, and has given some of them new names before."""
    names = re.findall(r'\n        \("([a-z_.]+)", [A-Z_]+\),',
                       (HERE / "likeos_theme.rs").read_text())
    crate, = adapt_crates.crates(vendor, "craft-theme")
    known = set(re.findall(r'= "([a-z_.]+)" =>',
                           (crate / "src/tokens/color.rs").read_text()))
    if not names or not known or set(names) - known:
        sys.exit("adapt: likeos_theme.rs has names of colours the library of "
                 "themes does not know: "
                 + (", ".join(sorted(set(names) - known)) or "all"))


def main():
    if len(sys.argv) != 3:
        sys.exit("usage: adapt.py VECTORCRAFT-TREE VENDOR-DIRECTORY\n"
                 "       adapt.py --check VECTORCRAFT-TREE")
    if sys.argv[1] == "--check":
        for file, *rule in TREE:
            edit(pathlib.Path(sys.argv[2]) / file, *rule, lambda *_: None)
        print("every place LikeOS changes in VectorCraft is there")
        return
    tree, vendor = (pathlib.Path(a) for a in sys.argv[1:])
    marker = vendor / ".vectorcraft-adapted"
    if marker.exists():
        return
    stand_ins(tree, vendor)
    colours_known(vendor)

    shutil.copy(HERE / "likeos_theme.rs", tree / UI)
    # The pictures inside the program are LikeOS's: window icon, app bar, About.
    icons = HERE.parents[3] / "packages/vectorcraft/icons"
    for size in ("128x128", "256x256"):
        for theme, name in (("hicolor", ""), ("LikeOS-CDE", "cde-")):
            shutil.copy(icons / theme / size / "apps/vectorcraft.png",
                        tree / ICONS / size / f"apps/{name}{ICON}")
    for file, *rule in TREE:
        edit(tree / file, *rule, lambda path, text: path.write_text(text))
    for name, file, *rule in CRATES:
        found = adapt_crates.crates(vendor, name)
        if not found:
            sys.exit(f"adapt: no crate {name} in {vendor}")
        for crate in found:
            edit(crate / file, *rule,
                 lambda path, text: adapt_crates.write(crate, path, text))
    # The logos of ArtCraft are not free, and a changed VectorCraft must not
    # carry them.  It shows none; a later version that does will not compile.
    shutil.rmtree(tree / "docs/brand")
    marker.write_text("")
    print("VectorCraft: adapted")


if __name__ == "__main__":
    main()
