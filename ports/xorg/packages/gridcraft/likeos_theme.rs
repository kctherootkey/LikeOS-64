//! The colours of LikeOS for GridCraft.
//!
//! With "System" as its display theme, GridCraft has the colours of LikeOS
//! Classic, whichever theme the desktop shows: a sheet full of numbers needs
//! calm surroundings and text that is easy to read.  "Light" and "Dark" stay
//! GridCraft's own.
//!
//! Only colours: shapes, sizes, icons and the drawing are those of GridCraft's
//! own light theme, which this one is made from, and so is everything that
//! stands on the sheet and means something by its colour.
//!
//! Copyright (C) 2026 The LikeOS Project

use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, OnceLock};

use craft_theme::{ThemeDef, builtins, format};
use egui::Color32;

use crate::theme::Tokens;

const THEME_CONF: &str = "/etc/likeos/theme.conf";

type Rgb = [u8; 3];

/// LikeOS Classic: the values of the LikeOS GTK theme.
mod classic {
    use super::{Rgb, rgb};

    pub const WHITE: Rgb = rgb(0xffffff);
    pub const WINDOW: Rgb = rgb(0xf5f7fb);
    pub const STRIP: Rgb = rgb(0xeef2f9);
    pub const HOVER: Rgb = rgb(0xe1e7f1);
    // Between the two around it: icons in colour stay readable on it.
    pub const PRESSED: Rgb = rgb(0xd7deea);
    pub const LINE: Rgb = rgb(0xcdd4e0);
    pub const EDGE: Rgb = rgb(0x707a8e);
    pub const NEUTRAL: Rgb = rgb(0x8590a5);
    pub const DISABLED: Rgb = rgb(0x9aa3b5);
    pub const SECONDARY: Rgb = rgb(0x586174);
    pub const TEXT: Rgb = rgb(0x141a24);
    pub const SELECTION: Rgb = rgb(0xdce7fd);
    pub const SELECTION_STRONG: Rgb = rgb(0xbcd0fa);
    pub const BLUE: Rgb = rgb(0x2a5bd7);
    pub const LINK: Rgb = rgb(0x2251c4);
}

const fn rgb(value: u32) -> Rgb {
    [(value >> 16) as u8, (value >> 8) as u8, value as u8]
}

/// Whether "System" is chosen, and there is a LikeOS desktop it means.
static FOLLOWS: AtomicBool = AtomicBool::new(false);

/// Tells whether "System" is chosen; true when that changes the colours.
pub fn follow(system: bool) -> bool {
    let now = system && setting().is_some();
    FOLLOWS.swap(now, Ordering::Relaxed) != now
}

/// GridCraft's light colours, or those of LikeOS in their place.
pub fn light(own: Tokens) -> Tokens {
    if FOLLOWS.load(Ordering::Relaxed) { classic_tokens(own) } else { own }
}

/// The colours of LikeOS for the dialogs GridCraft shares with its sister
/// programs.
pub fn library_theme() -> Option<Arc<ThemeDef>> {
    static THEME: OnceLock<Option<Arc<ThemeDef>>> = OnceLock::new();
    FOLLOWS.load(Ordering::Relaxed).then(|| THEME.get_or_init(|| library_classic().map(Arc::new)).clone()).flatten()
}

/// Whether the desktop shows the LikeOS CDE theme, for the program's icon.
pub fn is_cde() -> bool {
    setting().is_some_and(names_cde)
}

/// The desktop's settings as they are at the start.
fn setting() -> Option<&'static str> {
    static SETTING: OnceLock<Option<String>> = OnceLock::new();
    SETTING.get_or_init(|| std::fs::read_to_string(THEME_CONF).ok()).as_deref()
}

/// key=value lines; '#' starts a comment first on a line.
fn names_cde(setting: &str) -> bool {
    setting
        .lines()
        .filter_map(|line| line.split_once('='))
        .any(|(key, value)| key.trim() == "theme" && value.trim() == "cde")
}

fn classic_tokens(own: Tokens) -> Tokens {
    use classic::*;
    let c = |[r, g, b]: Rgb| Color32::from_rgb(r, g, b);
    let tint = |[r, g, b]: Rgb, alpha: u8| Color32::from_rgba_unmultiplied(r, g, b, alpha);
    Tokens {
        window: c(WINDOW),
        ribbon: c(WHITE),
        ribbon_border: c(LINE),
        text: c(TEXT),
        text_dim: c(SECONDARY),
        text_disabled: c(DISABLED),
        accent: c(BLUE),
        accent_dark: c(LINK),
        accent_soft: c(SELECTION),
        hover: c(HOVER),
        pressed: c(PRESSED),
        separator: c(LINE),
        desk: c(HOVER),
        header_bg: c(STRIP),
        header_text: c(SECONDARY),
        header_line: c(LINE),
        header_sel_bg: c(SELECTION),
        header_sel_text: c(LINK),
        header_all_bg: c(SELECTION_STRONG),
        sel_fill: tint(BLUE, 0x1C),
        active_row: tint(BLUE, 0x2C),
        sel_border: c(BLUE),
        input_bg: c(WHITE),
        input_border: c(LINE),
        tab_bar: c(STRIP),
        tab_active: c(WHITE),
        status_bar: c(STRIP),
        menu_bg: c(WHITE),
        on_accent: c(WHITE),
        sheet_fill: c(BLUE),
        sheet_focus: c(BLUE),
        ..own
    }
}

/// The suite's own theme with the colours of LikeOS Classic.
fn library_classic() -> Option<ThemeDef> {
    use classic::*;
    let hex = |c: Rgb| format!("#{:02x}{:02x}{:02x}", c[0], c[1], c[2]);
    let own = builtins().iter().find(|t| t.id.as_str() == craft_theme::SUITE_DEFAULT)?;
    let tokens: serde_json::Map<String, serde_json::Value> = [
        ("surface.background", WINDOW),
        ("surface.chrome", STRIP),
        ("surface.panel", WHITE),
        ("surface.raised", WHITE),
        ("surface.sunken", WHITE),
        ("surface.canvas", HOVER),
        ("text.normal", TEXT),
        ("text.muted", SECONDARY),
        ("text.faint", SECONDARY),
        ("text.disabled", DISABLED),
        ("text.on_accent", WHITE),
        ("text.on_selected", TEXT),
        ("accent.solid", BLUE),
        ("accent.soft", SELECTION),
        ("accent.text", LINK),
        ("accent.on_soft", LINK),
        ("state.hover", HOVER),
        ("state.pressed", PRESSED),
        ("state.selected", SELECTION),
        ("line.border", LINE),
        ("line.divider", LINE),
        ("line.control_edge", EDGE),
        ("line.focus", BLUE),
    ]
    .into_iter()
    .map(|(token, color)| (token.to_owned(), hex(color).into()))
    .collect();
    let status = format::write(&format::to_file(own).ok()?);
    let status: serde_json::Value = serde_json::from_str(&status.ok()?).ok()?;
    let file = serde_json::json!({
        "schema": format::SCHEMA,
        "schema_version": format::SCHEMA_VERSION,
        "id": "likeos.classic",
        "name": "LikeOS Classic",
        "version": 1,
        "variants": "light",
        "contrast_intent": "standard",
        "seeds": {
            "accent": hex(BLUE),
            "neutral": hex(NEUTRAL),
            "status": status["seeds"]["status"],
        },
        "light": tokens,
    });
    let made = match format::parse(file.to_string().as_bytes()) {
        Ok(file) => file.theme,
        Err(errors) => {
            log::error!("the colours of LikeOS are not taken: {errors:?}");
            return None;
        }
    };
    let mut theme = ThemeDef { shape: own.shape.clone(), icon_pack: own.icon_pack.clone(), apps: own.apps.clone(), ..made };
    for app in theme.apps.values_mut() {
        app.pins = Default::default();
        app.high_contrast = Default::default();
    }
    Some(theme)
}

#[cfg(test)]
mod tests {
    use super::*;
    use craft_theme::{AppId, Appearance, Mode, explain};

    /// Every pair of colours GridCraft keeps readable in its own themes is
    /// readable in the colours of LikeOS too.
    #[test]
    fn the_colours_are_readable() {
        let t = classic_tokens(Tokens::light());
        let bad: Vec<String> = crate::theme::contrast_tests::pairs(&t)
            .into_iter()
            .map(|(name, fg, bg, need)| (name, crate::theme::contrast(fg, bg), need))
            .filter(|(_, ratio, need)| ratio < need)
            .map(|(name, ratio, need)| format!("{name}: {ratio:.2}, needs {need}"))
            .collect();
        assert!(bad.is_empty(), "{}", bad.join("\n"));
    }

    #[test]
    fn the_colours_of_the_dialogs_are_readable() {
        let theme = library_classic().unwrap();
        theme.validate().unwrap();
        let app = AppId::parse("gridcraft").unwrap();
        let appearance = Appearance {
            mode: Mode::Light,
            contrast: Default::default(),
            size: craft_theme::Size::Compact,
            text_size: Default::default(),
            reduced_motion: false,
        };
        let pairs = explain(&theme, appearance, Some(&app)).pairs;
        assert!(!pairs.is_empty());
        let bad: Vec<_> = pairs.iter().filter(|r| !r.pair.passes()).map(|r| format!("{:?}", r.pair)).collect();
        assert!(bad.is_empty(), "{}\n{}", bad.len(), bad.join("\n"));
    }

    /// What is white paper stays so, and what means something by its colour
    /// keeps it.
    #[test]
    fn the_sheet_is_gridcrafts_own() {
        let own = Tokens::light();
        let t = classic_tokens(own);
        assert_eq!((t.grid_bg, t.gridline, t.cell_text), (own.grid_bg, own.gridline, own.cell_text));
        assert_eq!((t.cat, t.ref_colors, t.danger), (own.cat, own.ref_colors, own.danger));
    }

    #[test]
    fn the_desktops_theme() {
        assert!(names_cde("# theme\ntheme = cde\npalette=deepwater\n"));
        assert!(!names_cde("theme=classic\npalette=deepwater\n") && !names_cde("#theme=cde\n") && !names_cde(""));
    }
}
