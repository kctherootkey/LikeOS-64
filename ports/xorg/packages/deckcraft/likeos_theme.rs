//! The colours of LikeOS for DeckCraft.
//!
//! In its light appearance, the one it starts with, DeckCraft has the colours
//! of LikeOS Classic, whichever theme the desktop shows: slides need calm
//! surroundings and text that is easy to read.  The dark appearance stays
//! DeckCraft's own.
//!
//! Only colours: shapes, sizes, icons and the drawing are those of DeckCraft's
//! own light appearance, which this one is made from, and so is everything
//! drawn on a slide.
//!
//! Copyright (C) 2026 The LikeOS Project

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
    // A box without an outline, under the pointer and pressed.
    pub const CONTROL_HOVER: Rgb = rgb(0xbcc5d4);
    pub const CONTROL_PRESSED: Rgb = rgb(0xabb5c7);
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

/// DeckCraft's light colours, or on LikeOS those of LikeOS in their place.
pub fn light(own: Tokens) -> Tokens {
    if setting().is_some() { classic_tokens(own) } else { own }
}

/// The colours of LikeOS for the dialogs DeckCraft shares with its sister
/// programs.
pub fn library_theme() -> Option<Arc<ThemeDef>> {
    static THEME: OnceLock<Option<Arc<ThemeDef>>> = OnceLock::new();
    THEME.get_or_init(|| setting().and_then(|_| library_classic()).map(Arc::new)).clone()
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
    Tokens {
        chrome: c(WINDOW),
        card: c(WHITE),
        card_border: c(LINE),
        text_field: c(HOVER),
        canvas: c(HOVER),
        text: c(TEXT),
        text_dim: c(SECONDARY),
        text_faint: c(NEUTRAL),
        border: c(LINE),
        separator: c(LINE),
        hover: c(HOVER),
        pressed: c(PRESSED),
        selected: c(SELECTION),
        accent: c(BLUE),
        accent_text: c(WHITE),
        contextual: c(LINK),
        field_bg: c(WHITE),
        control: c(LINE),
        control_hover: c(CONTROL_HOVER),
        control_pressed: c(CONTROL_PRESSED),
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

    fn contrast(a: Color32, b: Color32) -> f32 {
        let light = |c: Color32| {
            let [r, g, b, _] = egui::Rgba::from(c).to_array();
            0.2126 * r + 0.7152 * g + 0.0722 * b + 0.05
        };
        let (a, b) = (light(a), light(b));
        a.max(b) / a.min(b)
    }

    /// Text is readable on everything it stands on, and what cannot be used
    /// at the moment is no paler than in DeckCraft's own colours.
    #[test]
    fn the_colours_are_readable() {
        let (own, t) = (Tokens::own_light(), classic_tokens(Tokens::own_light()));
        let grounds = [t.chrome, t.card, t.text_field, t.canvas, t.hover, t.pressed, t.selected, t.field_bg];
        for ground in grounds {
            for text in [t.text, t.text_dim] {
                assert!(contrast(text, ground) >= 4.5, "{text:?} on {ground:?}: {}", contrast(text, ground));
            }
            assert!(contrast(t.accent, ground) >= 4.0, "accent on {ground:?}: {}", contrast(t.accent, ground));
        }
        for ground in [t.chrome, t.card] {
            assert!(contrast(t.accent, ground) >= 4.5 && contrast(t.contextual, ground) >= 4.5);
            assert!(contrast(t.text_faint, ground) >= contrast(own.text_faint, own.card));
        }
        assert!(contrast(t.accent_text, t.accent) >= 4.5);
    }

    #[test]
    fn the_colours_of_the_dialogs_are_readable() {
        let theme = library_classic().unwrap();
        theme.validate().unwrap();
        let app = AppId::parse("deckcraft").unwrap();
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

    /// What is drawn on a slide keeps DeckCraft's colours.
    #[test]
    fn the_slide_is_deckcrafts_own() {
        let own = Tokens::own_light();
        let t = classic_tokens(own);
        assert_eq!((t.selection, t.handle_fill, t.handle_stroke), (own.selection, own.handle_fill, own.handle_stroke));
        assert_eq!((t.guide, t.caret, t.text_selection), (own.guide, own.caret, own.text_selection));
    }

    #[test]
    fn the_desktops_theme() {
        assert!(names_cde("# theme\ntheme = cde\npalette=deepwater\n"));
        assert!(!names_cde("theme=classic\npalette=deepwater\n") && !names_cde("#theme=cde\n") && !names_cde(""));
    }
}
