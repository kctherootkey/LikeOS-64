#!/usr/bin/env python3
# Fit SoundCraft into LikeOS: its source tree, and the crates it brings.
#
#   - its light appearance shows the colours of LikeOS (likeos_theme.rs), and
#     it starts with that one;
#   - it plays and records through LikeOS's audio service (likeos_host.rs);
#   - file dialogs and system messages are GTK's (desktop-helper.c), which
#     sits beside the program;
#   - it draws with OpenGL;
#   - it does not update itself, likepkg does;
#   - it carries LikeOS's picture of it as its icon;
#   - it asks for no MIDI devices: LikeOS has no driver for them.
#
# SoundCraft has a new release every few days, and patches with line numbers
# and context would have to be made anew for many of them.  So this looks for
# the few places by what they say, and stops the build where one is missing.
#
# Usage:  adapt.py SOUNDCRAFT-TREE VENDOR-DIRECTORY
#         adapt.py --check SOUNDCRAFT-TREE
#
# The second form changes nothing and only says whether the places in
# SoundCraft's own tree are there; the crates are not known by then.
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
          '.map(|exe| exe.with_file_name("soundcraft-desktop"))'
          '.unwrap_or_else(|| "soundcraft-desktop".into())')

# (file, name of the rule, pattern, replacement, at least)
UI = "crates/ui-egui/src/"
MAIN = "apps/soundcraft/src/main.rs"
DESKTOP = "soundcraft_ui_egui::likeos_theme::is_desktop()"
MIDI = r'any\((test, )?target_os = "linux", target_os = "macos", '
NO_MIDI = (r'any(\1all(target_os = "linux", not(target_env = "likeos")), '
           r'target_os = "macos", ')
TREE = [
    (UI + "lib.rs", "the module with the colours of LikeOS",
     r'\npub mod localization;\n',
     '\npub mod likeos_theme;\npub mod localization;\n', 1),
    (UI + "theme.rs", "the colours of LikeOS",
     r'(\n    pub fn current\(\) -> Tokens \{\n        if is_light\(\) \{ )'
     r'Self::LIGHT( \} else \{ Self::DARK \})',
     r'\1crate::likeos_theme::light(Self::LIGHT)\2', 1),
    (UI + "theme.rs", "of the toolkit's widgets too",
     r'(\n    v\.menu_corner_radius = [^\n]*\n)',
     r'\1    crate::likeos_theme::widgets(light, &t, &mut v);\n', 1),
    (MAIN, "and between the panels",
     r'(\n    fn on_exit\(&mut self\) \{\n)',
     '\n    fn clear_color(&self, _visuals: &egui::Visuals) -> [f32; 4] {'
     '\n        soundcraft_ui_egui::likeos_theme::behind('
     'egui::Color32::from_rgba_unmultiplied(12, 12, 12, 180))'
     '.to_normalized_gamma_f32()'
     r'\n    }\1', 1),
    (UI + "widgets.rs", "the text of a key that is on",
     r'let col = if on \{ t\.text_dark \} else \{ t\.text \};',
     'let col = if on { crate::likeos_theme::text_on(on_color, t.text_dark) } '
     'else { t.text };', 1),
    (UI + "panels/sampler_window.rs", "and of a mark",
     r'(\*tag, regular\(9\.0\), )t\.text_dark\);',
     r'\1crate::likeos_theme::text_on(*col, t.text_dark));', 1),
    (UI + "dialogs.rs", "the text of a dialog's first button",
     r'(\.strong\(\))(\)\.fill\(Tokens::current\(\)\.accent\);)',
     r'\1.color(crate::likeos_theme::text_on(Tokens::current().accent, '
     r'ui.visuals().strong_text_color()))\2', 1),
    (UI + "dialogs/recovery.rs", "and there",
     r'(\.strong\(\))(\)\.fill\(Tokens::current\(\)\.accent\);)',
     r'\1.color(crate::likeos_theme::text_on(Tokens::current().accent, '
     r'ui.visuals().strong_text_color()))\2', 1),
    (UI + "preferences.rs", "and in the settings",
     r'egui::Button::new\((crate::localization::text\("OK"\))\)'
     r'(\.fill\(Tokens::current\(\)\.accent_dark\))',
     r'egui::Button::new(egui::RichText::new(\1).color('
     'crate::likeos_theme::text_on(Tokens::current().accent_dark, '
     r'ui.visuals().text_color())))\2', 1),
    (UI + "framework.rs", "the colours of shared dialogs",
     r'let root = (RootEnv::new\(\)\.mode\(mode\)[^\n]*\n)',
     r'let mut root = \1'
     '        if crate::theme::is_light()\n'
     '            && let Some(theme) = crate::likeos_theme::library_theme()\n'
     '        {\n'
     '            root = root.library_theme(theme);\n'
     '        }\n', 1),
    (UI + "theme.rs", "the start with these colours",
     r'\n    Light,\n    #\[default\]\n    Dark,\n',
     '\n    #[cfg_attr(target_env = "likeos", default)]\n    Light,'
     '\n    #[cfg_attr(not(target_env = "likeos"), default)]\n    Dark,\n', 1),
    (UI + "lib.rs", "also without settings",
     r'theme: theme::ThemeMode::Dark,', 'theme: theme::ThemeMode::default(),',
     1),
    (UI + "appearance.rs", "the desktop is a light one",
     r'(\npub fn desktop_theme\(ctx: &egui::Context\)[^\n]*\n)',
     r'\1    if crate::likeos_theme::is_desktop() {'
     '\n        return Some(egui::Theme::Light);\n    }\n', 1),
    # As in the builds a launcher keeps up to date: no search, no menu entry.
    (UI + "updates_ui.rs", "no updates by itself",
     r'(stable_services: crate::os_window::stable_services_allowed\(\))',
     r'\1 && !crate::likeos_theme::is_desktop()', 1),
    (UI + "menus.rs", "but from where they come",
     r'let message = ("SoundCraft Nightly is updated by [^\n]*)\.to_owned\(\);',
     r'let message = if crate::likeos_theme::is_desktop() {'
     '\n                    "New versions of SoundCraft come with LikeOS Packages"'
     '\n                } else {'
     r'\n                    \1' '\n                }\n                .to_owned();',
     1),
    (UI + "panels/about.rs", "also in About",
     r'(\n *)(ui\.label\(crate::localization::text\("An open-source digital '
     r'audio[^\n]*)',
     r'\1\2\1if crate::likeos_theme::is_desktop() {'
     r'\1    ui.label("Based on SoundCraft by the ArtCraft team, changed for '
     r'LikeOS. New versions come with LikeOS Packages.");\1}', 1),
    # The other ways there are would be tried first, and LikeOS has none.
    (MAIN, "the window is drawn with OpenGL",
     r'(\n    // Before eframe creates the wgpu instance: default Windows )',
     f'\n    if {DESKTOP}'
     '\n        && let eframe::egui_wgpu::WgpuSetup::CreateNew(create) = '
     '&mut options.wgpu_options.wgpu_setup'
     '\n    {'
     '\n        create.instance_descriptor.backends = '
     'eframe::wgpu::Backends::from_env().unwrap_or(eframe::wgpu::Backends::GL);'
     '\n    }'
     r'\1', 1),
    ("crates/automation/src/args.rs", "the name of the system",
     r'(env!\("CARGO_PKG_VERSION"\), )std::env::consts::OS,',
     r'\1if cfg!(target_env = "likeos") { "LikeOS" } '
     'else { std::env::consts::OS },', 1),
    (MAIN, "the icon of the window",
     r'(-nightly\.png"\)\n    \} else )(\{\n        include_bytes!\('
     r'"\.\./\.\./\.\./assets/app-icon/hicolor/256x256/apps/)'
     r'(ai\.storyteller\.soundcraft\.png"\)\n    )',
     r'\1if soundcraft_ui_egui::likeos_theme::is_cde() \2cde-\3} else \2\3', 1),
    ("crates/playback/Cargo.toml", "no library for MIDI devices",
     MIDI, NO_MIDI, 1),
    ("crates/playback/src/midi.rs", "and nothing that uses it",
     MIDI, NO_MIDI, 6),
    # The hand closes on what it holds, and stays when it leaves the track.
    (UI + "edit_window/input.rs", "the hand closes in a drag",
     r'if resp\.hovered\(\) (\{\n *let icon = match eff \{\n[^}]*?)'
     r'(\n *)(Tool::Grabber )(=> egui::CursorIcon::Grab,)',
     r'if resp.hovered() || resp.dragged() \1'
     r'\2\3if resp.is_pointer_button_down_on() => egui::CursorIcon::Grabbing,'
     r'\2\3\4', 1),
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
    # The library for sound knows LikeOS's service as one more "host", in the
    # place of the one that is there for every system of this family.
    ("cpal", "src/host/mod.rs", "the sound of LikeOS",
     r'#\[cfg\((any\(\n    target_os = "linux",[^)]*\))\)\]\n'
     r'pub\(crate\) mod alsa;\n',
     r'#[cfg(all(\1, not(target_env = "likeos")))]' '\npub(crate) mod alsa;\n'
     '#[cfg(target_env = "likeos")]\npub(crate) mod likeos;\n', 1),
    ("cpal", "src/platform/mod.rs", "as the one there is",
     r'\n#\[cfg\((any\(\n    target_os = "linux",[^)]*\))\)\]\n'
     r'(mod platform_impl \{\n[^}]*?crate::host::alsa::)',
     r'''
#[cfg(target_env = "likeos")]
mod platform_impl {
    use crate::host::likeos::Host as LikeosHost;

    impl_platform_host!(
        Likeos "LikeOS" => LikeosHost,
        #[cfg(feature = "custom")] Custom => super::CustomHost,
    );

    /// The default host for the current compilation target platform.
    pub fn default_host() -> Host {
        LikeosHost::new()
            .expect("the default host should always be available")
            .into()
    }
}

#[cfg(all(\1, not(target_env = "likeos")))]
\2''', 1),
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
        sys.exit("usage: adapt.py SOUNDCRAFT-TREE VENDOR-DIRECTORY\n"
                 "       adapt.py --check SOUNDCRAFT-TREE")
    if sys.argv[1] == "--check":
        for file, *rule in TREE:
            edit(pathlib.Path(sys.argv[2]) / file, *rule, lambda *_: None)
        print("every place LikeOS changes in SoundCraft is there")
        return
    tree, vendor = (pathlib.Path(a) for a in sys.argv[1:])
    marker = vendor / ".soundcraft-adapted"
    if marker.exists():
        return
    stand_ins(tree, vendor)

    shutil.copy(HERE / "likeos_theme.rs", tree / "crates/ui-egui/src/")
    # The pictures inside the program are LikeOS's: the window's icon.
    icons = HERE.parents[3] / "packages/soundcraft/icons"
    assets = tree / "assets/app-icon/hicolor"
    for size in ("128x128", "256x256"):
        for theme, name in (("hicolor", ""), ("LikeOS-CDE", "cde-")):
            shutil.copy(icons / theme / size / "apps/soundcraft.png",
                        assets / size / f"apps/{name}ai.storyteller.soundcraft.png")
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
    marker.write_text("")
    print("SoundCraft: adapted")


if __name__ == "__main__":
    main()
