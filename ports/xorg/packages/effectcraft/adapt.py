#!/usr/bin/env python3
# Fit EffectCraft into LikeOS: its source tree, and the crates it brings.
#
#   - its light appearance shows the colours of LikeOS (likeos_theme.rs), and
#     it starts with that one;
#   - it plays through LikeOS's audio service (likeos_host.rs);
#   - file dialogs and system messages are GTK's (desktop-helper.c), which
#     sits beside the program;
#   - it draws its window with OpenGL;
#   - it does not update itself, likepkg does;
#   - it carries LikeOS's picture of it as its icon;
#   - it says in words who makes it: the logos of ArtCraft are not free, and
#     a changed EffectCraft must not carry them.
#
# EffectCraft has a new release every few days, and patches with line numbers
# and context would have to be made anew for many of them.  So this looks for
# the few places by what they say, and stops the build where one is missing.
#
# Usage:  adapt.py EFFECTCRAFT-TREE VENDOR-DIRECTORY
#         adapt.py --check EFFECTCRAFT-TREE
#
# The second form changes nothing and only says whether the places in
# EffectCraft's own tree are there; the crates are not known by then.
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
          '.map(|exe| exe.with_file_name("effectcraft-desktop"))'
          '.unwrap_or_else(|| "effectcraft-desktop".into())')

# (file, name of the rule, pattern, replacement, at least)
UI = "crates/ui-egui/src/"
ENGINE = "crates/engine/src/"
MAIN = "apps/effectcraft/src/main.rs"
ICONS = "assets/app-icon/hicolor/"
ICON = "ai.storyteller.effectcraft.png"
OURS = "crate::likeos_theme::"
DESKTOP = "effectcraft_ui_egui::likeos_theme::is_desktop()"
# The same question where the user interface is not known.
LIKEOS = 'std::path::Path::new("/etc/likeos/theme.conf").exists()'
OS = r"std::env::consts::OS"
OS_NAME = f'if {LIKEOS} {{ "LikeOS" }} else {{ std::env::consts::OS }}'
STRONG = f"{OURS}pick(&t, t.tab_text_active, Color32::WHITE)"
GHOST = r"Color32::from_rgba_premultiplied\(40, 40, 40, 230\)"


def ground(value):
    return "Color32::from_rgb\\(" + ", ".join(
        "0x" + value[i:i + 2] for i in (0, 2, 4)) + "\\)"


def ours(token):
    """Our colour where EffectCraft has one for its dark appearance only."""
    return rf"{OURS}pick(&t, t.{token}, \g<0>)"


TREE = [
    (UI + "lib.rs", "the module with the colours of LikeOS",
     r'\npub mod theme;\n', '\npub mod likeos_theme;\npub mod theme;\n', 1),
    (UI + "theme.rs", "the colours of LikeOS",
     r'(\n            ThemeKind::Light => )(Tokens \{\n.*?\n            \}),\n',
     rf'\1{OURS}light(\2),\n', 1),
    # The text on it has the colour of all text, which the light one is not
    # readable with on the accent.
    (UI + "theme.rs", "what is selected",
     r'(\n    v\.selection\.stroke = Stroke::new\(1\.0, Color32::WHITE\);\n)',
     rf'\1    if let Some((ground, text)) = {OURS}selection(t) {{'
     '\n        v.selection.bg_fill = ground;'
     '\n        v.selection.stroke = Stroke::new(1.0, text);\n    }\n', 1),
    (UI + "framework.rs", "the colours of shared dialogs",
     r'let root = (RootEnv::new\(\)\.mode\(mode\)[^\n]*\n)',
     r'let mut root = \1'
     '        if self.tokens.kind.is_light()\n'
     f'            && let Some(theme) = {OURS}library_theme()\n'
     '        {\n'
     '            root = root.library_theme(theme);\n'
     '        }\n', 1),
    (ENGINE + "settings/prefs/sections.rs", "the start with these colours",
     r'(\n    appearance_mode: String = )"dark"(\.into\(\),)',
     rf'\1if {LIKEOS} {{ "auto" }} else {{ "dark" }}\2', 1),
    (UI + "app/prefs.rs", "the desktop is a light one",
     r'(fn system_light\(&self, ctx: &egui::Context\)[^\n]*\n)',
     rf'\1        if {OURS}is_desktop() {{'
     '\n            return Some(true);\n        }\n', 1),
    # What is drawn for the dark appearance only.
    (UI + "panels/templates.rs", "the headings of the templates",
     r'(Tokens::semibold\(1\d\.0\), )Color32::WHITE\)', rf'\1{STRONG})', 2),
    (UI + "panels/templates.rs", "their cards", ground("2c2e37"),
     ours("hover"), 1),
    (UI + "panels/templates.rs", "at rest", ground("24262e"),
     ours("panel_bg"), 1),
    (UI + "panels/templates.rs", "without a picture", ground("1e2027"),
     ours("hover"), 1),
    (UI + "panels/learn.rs", "the headings of the tutorials",
     r'(Tokens::semibold\(1\d\.0\), )Color32::WHITE\)', rf'\1{STRONG})', 3),
    (UI + "panels/learn.rs", "in a tutorial",
     r'(\.color\()Color32::WHITE\)', rf'\1{STRONG})', 2),
    (UI + "panels/learn.rs", "its signs",
     r'\{(\s*)Color32::WHITE(\s*)\}', rf'{{\1{STRONG}\2}}', 2),
    (UI + "panels/learn.rs", "the steps to come",
     r'Color32::from_gray\(80\)', ours("field_border"), 1),
    (UI + "panels/learn.rs", "their cards", ground("2c2e37"),
     ours("hover"), 1),
    (UI + "panels/learn.rs", "at rest", ground("24262e"),
     ours("panel_bg"), 1),
    (UI + "panels/learn.rs", "and beside the work", ground("262830"),
     ours("panel_bg"), 1),
    (UI + "panels/timeline.rs", "the name of the selected layer",
     r'(lp\.rect_filled\(cell, 0\.0, )SELECTED_NAME_BG\)',
     rf'\1{OURS}pick(&t, t.field_bg, SELECTED_NAME_BG))', 1),
    (UI + "panels/project.rs", "and of the selected item", ground("a6a6a6"),
     ours("field_bg"), 1),
    (UI + "panels/shortcut_editor.rs", "the key that is chosen",
     r'(if sel \{ )Color32::WHITE( \} else \{ t\.field_border \})',
     rf'\1{STRONG}\2', 1),
    (UI + "panels/tracker.rs", "a button without use", ground("2a2a2a"),
     ours("hover"), 1),
    (UI + "panels/project.rs", "an item that is dragged", GHOST,
     ours("pressed"), 1),
    (UI + "panels/effects_presets.rs", "an effect that is dragged", GHOST,
     ours("pressed"), 1),
    # Text on what is dark in every appearance.
    (UI + "panels/expr_bar.rs", "text on the bar for errors",
     r'(\npub fn draw\([^\n]*\n    let t = )app\.tokens;',
     rf'\1{OURS}on_dark(app.tokens);', 1),
    (UI + "panels/viewer.rs", "text over the picture while it waits",
     r'(tr\("Caching frames"\)\.to_string\(\), Tokens::ui\(10\.5\), )'
     r't\.text_dim\)', rf'\1{OURS}on_dark(t).text_dim)', 1),
    (UI + "panels/viewer.rs", "and without one",
     r'(tr\("Video preview is off [^\n]*\), Tokens::ui\(11\.5\), )'
     r't\.timecode\)', rf'\1{OURS}on_dark(t).timecode)', 1),
    (UI + "panels/effect_controls/viewer.rs", "what a click over it does",
     r'(hint, Tokens::ui\(11\.5\), )(t|app\.tokens)\.text\)',
     rf'\1{OURS}on_dark(\2).text)', 2),
    (UI + "panels/crypto_pick.rs", "or takes",
     r'(\{ app\.tokens\.danger \} else \{ )app\.tokens\.text \}',
     rf'\1{OURS}on_dark(app.tokens).text }}', 1),
    (UI + "panels/dialogs.rs", "the version in About",
     r'(version, Tokens::ui\(12\.0\), )t\.text_dim\)',
     rf'\1{OURS}on_dark(*t).text_dim)', 1),
    # Updates.
    (MAIN, "no search for updates at the start",
     r'app\.set_startup_update_check\(',
     rf'\g<0>!{DESKTOP} && ', 1),
    (UI + "updates_ui.rs", "but where they come from",
     r'(\npub\(crate\) fn check\([^\n]*\n)',
     rf'\1    if {OURS}is_desktop() {{'
     '\n        app.ui.status = "New versions of EffectCraft come with LikeOS '
     'Packages.".into();\n        return;\n    }\n', 1),
    # The other ways there are would be tried first, and LikeOS has none.
    (MAIN, "the window is drawn with OpenGL",
     r'(\n        if let Some\(b\) = backends) '
     r'(\{\n            setup\.instance_descriptor\.backends = b;)',
     r'\n        let set = std::env::var_os("WGPU_BACKEND").is_some();'
     f'\n        let backends = backends.or((!set && {DESKTOP})'
     r'.then_some(eframe::wgpu::Backends::GL));\1 \2', 1),
    # The name of the system.
    ("apps/effectcraft/src/crash_report.rs", "the system in a report", OS,
     OS_NAME, 1),
    (ENGINE + "system/logging.rs", "in the log", OS, OS_NAME, 1),
    (ENGINE + "system/sysinfo.rs", "in the settings", OS, OS_NAME, 1),
    (ENGINE + "replay.rs", "and in a record", OS, OS_NAME, 1),
    # Icons and logos.
    (MAIN, "the icon of the window",
     r'(effectcraft-nightly\.png"\) \} else) \{ ICON_PNG \};',
     r'\1 if effectcraft_ui_egui::likeos_theme::is_cde() {'
     f'\n        include_bytes!("../../../{ICONS}256x256/apps/cde-{ICON}")'
     '\n    } else {\n        ICON_PNG\n    };', 1),
    (UI + "header.rs", "no logo but the program's own",
     r'\n///[^\n]*\n///[^\n]*\nstatic ARTCRAFT_MARK: &\[u8\] = include_bytes!'
     r'\("[^"]*"\);\n(.*?)\bARTCRAFT_MARK\b',
     f'\nstatic APP_ICON: &[u8] = include_bytes!("../../../{ICONS}'
     f'128x128/apps/{ICON}");\n'
     f'static APP_ICON_CDE: &[u8] = include_bytes!("../../../{ICONS}'
     f'128x128/apps/cde-{ICON}");\n'
     rf'\1if {OURS}is_cde() {{ APP_ICON_CDE }} else {{ APP_ICON }}', 1),
    (UI + "panels/dialogs.rs", "words in its place",
     r'(\n *)(ui\.label\(tr\("A clean-room, [^\n]*\);)',
     r'\1\2\1ui.label("Based on EffectCraft by the ArtCraft team, changed for '
     'LikeOS. New versions come with LikeOS Packages.");', 1),
    # The hand closes on what it holds.
    (UI + "panels/viewer.rs", "the hand closes in a drag",
     r'(\n *)(Tool::Hand )(=> egui::CursorIcon::Grab,)',
     r'\1\2if resp.is_pointer_button_down_on() => '
     r'egui::CursorIcon::Grabbing,\1\2\3', 1),
]

# The newer one of the two is for another system.
RFD = "rfd-0.17"
ZENITY = "src/backend/linux/zenity.rs"
CRATES = [
    (RFD, ZENITY, "the program for dialogs",
     r'Command::new\("zenity"\);\s*cmd\.arg\("--no-markup"\);',
     f'Command::new({HELPER});', 1),
    # What the dialog library knows and that backend does not pass on.
    (RFD, ZENITY, "title, folder and parent window",
     r'(?<=\n)    add_filename\(&mut command, &dialog\.file_name\);\n',
     '    add_filename(&mut command, &dialog.file_name);\n'
     '    add_place(&mut command, dialog);\n', 5),
    (RFD, ZENITY, "their options",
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
    (RFD, ZENITY, "several files",
     r"buffer\.trim\(\)\.split\('\|'\)",
     r"buffer.trim_end_matches('\\n').split('\\n')", 2),
    (RFD, ZENITY, "one file",
     r'buffer\.trim\(\);', r"buffer.trim_end_matches('\\n');", 3),
    ("socket2", "src/sys/unix.rs", "msg_iovlen is a size_t",
     r'(\n        any\(\n            )(target_env = "gnu",)'
     r'(\n            all\(target_env = "uclibc", target_pointer_width = "64"\)'
     r'\n[^;]*;?[^;]*\ntype IovLen = usize;)',
     r'\1\2 target_env = "likeos",\3', 1),
    # The library for sound knows LikeOS's service as one more "host", in the
    # place of the one that is there for every system of this family.
    ("cpal", "src/host/mod.rs", "the sound of LikeOS",
     r'\n(#\[cfg\(any\(\n    target_os = "linux",[^)]*\)\)\]\n'
     r'(?:#\[[^\n]*\]\n)?pub\(crate\) mod alsa;\n)',
     '\n#[cfg(target_env = "likeos")]\npub(crate) mod likeos;\n'
     r'#[cfg(not(target_env = "likeos"))]\n\1', 1),
    ("cpal", "src/platform/mod.rs", "as the one there is",
     r'\n(#\[cfg\(any\(\n    target_os = "linux",[^)]*\)\)\]\n'
     r'mod platform_impl \{\n[^}]*?crate::host::alsa::)',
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

#[cfg(not(target_env = "likeos"))]
\1''', 1),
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
        sys.exit("usage: adapt.py EFFECTCRAFT-TREE VENDOR-DIRECTORY\n"
                 "       adapt.py --check EFFECTCRAFT-TREE")
    if sys.argv[1] == "--check":
        for file, *rule in TREE:
            edit(pathlib.Path(sys.argv[2]) / file, *rule, lambda *_: None)
        print("every place LikeOS changes in EffectCraft is there")
        return
    tree, vendor = (pathlib.Path(a) for a in sys.argv[1:])
    marker = vendor / ".effectcraft-adapted"
    if marker.exists():
        return
    stand_ins(tree, vendor)

    shutil.copy(HERE / "likeos_theme.rs", tree / UI)
    # The pictures inside the program are LikeOS's: the window's icon.
    icons = HERE.parents[3] / "packages/effectcraft/icons"
    for size in ("128x128", "256x256"):
        for theme, name in (("hicolor", ""), ("LikeOS-CDE", "cde-")):
            shutil.copy(icons / theme / size / "apps/effectcraft.png",
                        tree / ICONS / size / f"apps/{name}{ICON}")
    for file, *rule in TREE:
        edit(tree / file, *rule, lambda path, text: path.write_text(text))
    for name, file, *rule in CRATES:
        found = [crate for crate in
                 adapt_crates.crates(vendor, re.sub(r"-[\d.]+$", "", name))
                 if crate.name.startswith(name)]
        if not found:
            sys.exit(f"adapt: no crate {name} in {vendor}")
        for crate in found:
            edit(crate / file, *rule,
                 lambda path, text: adapt_crates.write(crate, path, text))
    shutil.copy(HERE / "likeos_host.rs",
                adapt_crates.crates(vendor, "cpal")[0] / "src/host/likeos.rs")
    # Whatever a later version shows of them, it does not compile.
    shutil.rmtree(tree / "docs/brand")
    marker.write_text("")
    print("EffectCraft: adapted")


if __name__ == "__main__":
    main()
