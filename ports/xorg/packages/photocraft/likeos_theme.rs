//! The colours of LikeOS for PhotoCraft.
//!
//! In its light appearance, the one it starts with here, PhotoCraft has the
//! colours of LikeOS Classic, whichever theme the desktop shows.  They take
//! the place of "Pro (Light)", the first of its light themes.  The others and
//! the dark ones stay PhotoCraft's own.
//!
//! Only colours: shapes, sizes, icons and the drawing are PhotoCraft's.  So is
//! everything next to a picture -- the canvas is the neutral grey of "Pro
//! (Light)", because a tint there changes how a picture looks.
//!
//! Copyright (C) 2026 The LikeOS Project

use std::sync::{Arc, OnceLock};

use craft::theme::{ThemeDef, builtins, format};
use egui::Color32;

use crate::theme::Tokens;

const THEME_CONF: &str = "/etc/likeos/theme.conf";

/// The theme of PhotoCraft these colours take the place of.
const OWN: &str = "craft.pro";

/// PhotoCraft's light colours, or on LikeOS those of LikeOS in their place.
pub(crate) fn light(own: Tokens) -> Tokens {
    if is_desktop() { classic(own) } else { own }
}

/// What the theme with these colours is called.
pub(crate) fn name(own: &'static str) -> &'static str {
    if is_desktop() { "LikeOS Classic" } else { own }
}

/// The same colours for the menus, dialogs and controls PhotoCraft shares with
/// its sister programs.  `None` for any other theme, and where there is no
/// LikeOS desktop.
pub(crate) fn library_theme(id: &str, dark: bool) -> Option<Arc<ThemeDef>> {
    static THEME: OnceLock<Option<Arc<ThemeDef>>> = OnceLock::new();
    (id == OWN && !dark && is_desktop()).then(|| THEME.get_or_init(|| library_classic().map(Arc::new)).clone()).flatten()
}

/// Whether this is the desktop of LikeOS.
pub fn is_desktop() -> bool {
    setting().is_some()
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

type Rgb = [u8; 3];

const fn rgb(value: u32) -> Rgb {
    [(value >> 16) as u8, (value >> 8) as u8, value as u8]
}

// LikeOS Classic: the values of the LikeOS GTK theme.
const WHITE: Rgb = rgb(0xffffff);
const WINDOW: Rgb = rgb(0xf5f7fb);
const STRIP: Rgb = rgb(0xeef2f9);
/// The canvas of "Pro (Light)", which the shared parts would tint.
const CANVAS: Rgb = rgb(0xd6d6d6);
const HOVER: Rgb = rgb(0xe1e7f1);
const LINE: Rgb = rgb(0xcdd4e0);
/// A little lighter than a line: the second text colour stays readable on it.
const PRESSED: Rgb = rgb(0xd7dde9);
const EDGE: Rgb = rgb(0xabb5c7);
const CONTROL_EDGE: Rgb = rgb(0x707a8e);
const NEUTRAL: Rgb = rgb(0x8590a5);
const DISABLED: Rgb = rgb(0x9aa3b5);
const SECONDARY: Rgb = rgb(0x586174);
const LABEL: Rgb = rgb(0x424957);
const ICON: Rgb = rgb(0x2f3745);
const TEXT: Rgb = rgb(0x141a24);
const SELECTION: Rgb = rgb(0xdce7fd);
const SELECTION_STRONG: Rgb = rgb(0xbcd0fa);
const BLUE: Rgb = rgb(0x2a5bd7);
const LINK: Rgb = rgb(0x2251c4);

fn classic(own: Tokens) -> Tokens {
    let c = |[r, g, b]: Rgb| Color32::from_rgb(r, g, b);
    Tokens {
        chrome: c(WINDOW),
        dock: c(HOVER),
        card: c(WINDOW),
        card_border: c(LINE),
        field: c(WHITE),
        field_border: c(EDGE),
        hover: c(HOVER),
        pressed: c(PRESSED),
        text: c(TEXT),
        text_dim: c(LABEL),
        text_faint: c(SECONDARY),
        icon: c(ICON),
        accent: c(BLUE),
        accent_soft: c(SELECTION_STRONG),
        accent_border: c(BLUE),
        accent_text: c(LINK),
        separator: c(LINE),
        primary_bg: c(BLUE),
        primary_text: c(WHITE),
        tab_strip: c(HOVER),
        row_selected: c(SELECTION_STRONG),
        ..own
    }
}

/// PhotoCraft's own light theme of the shared parts with these colours.
fn library_classic() -> Option<ThemeDef> {
    let hex = |c: Rgb| format!("#{:02x}{:02x}{:02x}", c[0], c[1], c[2]);
    let own = builtins().iter().find(|t| t.id.as_str() == OWN)?;
    let tokens: serde_json::Map<String, serde_json::Value> = [
        ("surface.background", WINDOW),
        ("surface.chrome", STRIP),
        ("surface.panel", WINDOW),
        ("surface.raised", WHITE),
        ("surface.sunken", WHITE),
        ("surface.canvas", CANVAS),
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
        ("line.control_edge", CONTROL_EDGE),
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
    use craft::theme::{AppId, Appearance, Mode, explain};

    fn luminance(c: Color32) -> f64 {
        let lin = |v: u8| {
            let x = f64::from(v) / 255.0;
            if x <= 0.03928 { x / 12.92 } else { ((x + 0.055) / 1.055).powf(2.4) }
        };
        0.2126 * lin(c.r()) + 0.7152 * lin(c.g()) + 0.0722 * lin(c.b())
    }

    fn contrast(a: Color32, b: Color32) -> f64 {
        let (a, b) = (luminance(a), luminance(b));
        (a.max(b) + 0.05) / (a.min(b) + 0.05)
    }

    fn own() -> Tokens {
        crate::theme::AppTheme::pro_light().tokens()
    }

    #[test]
    fn the_colours_are_readable() {
        let t = classic(own());
        for face in [t.chrome, t.dock, t.card, t.field, t.hover, t.pressed, t.tab_strip, t.row_selected, t.accent_soft] {
            for (text, need) in [(t.text, 4.5), (t.text_dim, 4.5), (t.icon, 4.5), (t.text_faint, 3.0), (t.accent_text, 4.0)] {
                assert!(contrast(text, face) >= need, "{text:?} on {face:?}: {:.2}", contrast(text, face));
            }
        }
        assert!(contrast(t.primary_text, t.primary_bg) >= 4.5);
    }

    /// What is next to a picture has PhotoCraft's own colours.
    #[test]
    fn pictures_keep_their_surroundings() {
        let (own, t) = (own(), classic(own()));
        assert_ne!(t.chrome, own.chrome);
        assert_eq!((t.canvas, t.histogram_bg, t.histogram_level), (own.canvas, own.histogram_bg, own.histogram_level));
        assert_eq!([t.canvas.r(), t.canvas.g(), t.canvas.b()], CANVAS);
        assert!(CANVAS[0] == CANVAS[1] && CANVAS[1] == CANVAS[2]);
        assert_eq!((t.pro, t.bevel, t.dark, t.radius), (own.pro, own.bevel, own.dark, own.radius));
    }

    /// Every pair of colours the shared parts keep readable in their own
    /// themes is readable in the colours of LikeOS too.
    #[test]
    fn the_colours_of_the_dialogs_are_readable() {
        let theme = library_classic().unwrap();
        theme.validate().unwrap();
        let app = AppId::parse("photocraft").unwrap();
        let appearance = Appearance {
            mode: Mode::Light,
            contrast: Default::default(),
            size: craft::theme::Size::Compact,
            text_size: Default::default(),
            reduced_motion: false,
        };
        let pairs = explain(&theme, appearance, Some(&app)).pairs;
        assert!(!pairs.is_empty());
        let bad: Vec<_> = pairs.iter().filter(|r| !r.pair.passes()).map(|r| format!("{:?}", r.pair)).collect();
        assert!(bad.is_empty(), "{}\n{}", bad.len(), bad.join("\n"));
    }

    #[test]
    fn the_desktops_theme() {
        assert!(names_cde("# theme\ntheme = cde\npalette=deepwater\n"));
        assert!(!names_cde("theme=classic\npalette=deepwater\n") && !names_cde("#theme=cde\n") && !names_cde(""));
    }
}
