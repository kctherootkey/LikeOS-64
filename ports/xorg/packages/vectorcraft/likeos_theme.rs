//! The colours of LikeOS for VectorCraft.
//!
//! At its lightest brightness, the one it starts with here, VectorCraft has the
//! colours of LikeOS Classic, whichever theme the desktop shows.  The other
//! brightnesses and its second colour scheme stay VectorCraft's own.
//!
//! Only colours: shapes, sizes, icons and the drawing are VectorCraft's.  So is
//! what is next to a drawing -- the canvas keeps its neutral grey, because a
//! tint there changes how the colours of a drawing look.
//!
//! Copyright (C) 2026 The LikeOS Project

use std::sync::{Arc, OnceLock};

use craft::theme::{ModeChoice, ThemeDef, builtins, format};

const THEME_CONF: &str = "/etc/likeos/theme.conf";

/// The theme of VectorCraft these colours take the place of.
const OWN: &str = "craft.pro";

/// The theme with the colours of LikeOS in the place of VectorCraft's theme
/// `id`.  `None` for any other theme, and where there is no LikeOS desktop.
pub(crate) fn library_theme(id: &str, mode: ModeChoice) -> Option<Arc<ThemeDef>> {
    static THEME: OnceLock<Option<Arc<ThemeDef>>> = OnceLock::new();
    let ours = id == OWN && matches!(mode, ModeChoice::Light) && is_desktop();
    let made = || match library_classic() {
        Ok(theme) => Some(Arc::new(theme)),
        Err(why) => {
            log::error!("the colours of LikeOS are not taken: {why}");
            None
        }
    };
    ours.then(|| THEME.get_or_init(made).clone()).flatten()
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
/// VectorCraft's own.
const CANVAS: Rgb = rgb(0xd6d6d6);
const HOVER: Rgb = rgb(0xe1e7f1);
const LINE: Rgb = rgb(0xcdd4e0);
/// A little lighter than a line: the second text colour stays readable on it.
const PRESSED: Rgb = rgb(0xd7dde9);
const CONTROL_EDGE: Rgb = rgb(0x707a8e);
const NEUTRAL: Rgb = rgb(0x8590a5);
const DISABLED: Rgb = rgb(0x9aa3b5);
const SECONDARY: Rgb = rgb(0x586174);
const TEXT: Rgb = rgb(0x141a24);
const SELECTION: Rgb = rgb(0xdce7fd);
const BLUE: Rgb = rgb(0x2a5bd7);
const LINK: Rgb = rgb(0x2251c4);

/// VectorCraft's own lightest theme with these colours.
fn library_classic() -> Result<ThemeDef, String> {
    let hex = |c: Rgb| format!("#{:02x}{:02x}{:02x}", c[0], c[1], c[2]);
    let own = builtins().iter().find(|t| t.id.as_str() == OWN).ok_or("its own theme is not there")?;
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
        ("text.on_accent_indicator", WHITE),
        ("text.on_accent_fill", WHITE),
        ("text.on_selected", TEXT),
        ("accent.indicator", BLUE),
        ("accent.fill", BLUE),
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
    let status = format::to_file(own).map_err(|e| format!("{e:?}"))?;
    let status = format::write(&status).map_err(|e| format!("{e:?}"))?;
    let status: serde_json::Value = serde_json::from_str(&status).map_err(|e| e.to_string())?;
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
    let made = format::parse(file.to_string().as_bytes()).map_err(|e| format!("{e:?}"))?.theme;
    let mut theme = ThemeDef { shape: own.shape.clone(), icon_pack: own.icon_pack.clone(), apps: own.apps.clone(), ..made };
    for app in theme.apps.values_mut() {
        app.pins = Default::default();
        app.high_contrast = Default::default();
    }
    Ok(theme)
}

#[cfg(test)]
mod tests {
    use super::*;
    use craft::theme::{AppId, Appearance, Mode, Size, explain};

    /// Every pair of colours VectorCraft keeps readable in its own themes is
    /// readable in the colours of LikeOS too.
    #[test]
    fn the_colours_are_readable() {
        let theme = library_classic().unwrap();
        theme.validate().unwrap();
        let app = AppId::parse("vectorcraft").unwrap();
        for size in [Size::Compact, Size::Comfortable] {
            let appearance = Appearance {
                mode: Mode::Light,
                contrast: Default::default(),
                size,
                text_size: Default::default(),
                reduced_motion: false,
            };
            let pairs = explain(&theme, appearance, Some(&app)).pairs;
            assert!(!pairs.is_empty());
            let bad: Vec<_> = pairs.iter().filter(|r| !r.pair.passes()).map(|r| format!("{:?}", r.pair)).collect();
            assert!(bad.is_empty(), "{}\n{}", bad.len(), bad.join("\n"));
        }
    }

    /// The canvas has VectorCraft's own colour, and that is a grey.
    #[test]
    fn a_drawing_keeps_its_surroundings() {
        let own = builtins().iter().find(|t| t.id.as_str() == OWN).unwrap();
        let file: serde_json::Value = serde_json::from_str(&format::write(&format::to_file(own).unwrap()).unwrap()).unwrap();
        let [r, g, b] = CANVAS;
        assert_eq!(file["light"]["surface.canvas"], format!("#{r:02x}{g:02x}{b:02x}"));
        assert!(r == g && g == b);
    }

    #[test]
    fn the_desktops_theme() {
        assert!(names_cde("# theme\ntheme = cde\npalette=deepwater\n"));
        assert!(!names_cde("theme=classic\npalette=deepwater\n") && !names_cde("#theme=cde\n") && !names_cde(""));
    }
}
