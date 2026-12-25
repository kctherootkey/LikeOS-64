//! The colours of LikeOS for PdfCraft.
//!
//! With "Use system setting" as its interface theme, PdfCraft has the colours
//! of LikeOS Classic, whichever theme the desktop shows: a document needs calm
//! surroundings and text that is easy to read.  "Light gray" and "Dark gray"
//! stay PdfCraft's own.
//!
//! Only colours: shapes, sizes, icons and the drawing are those of
//! PdfCraft's own theme, which this one is made from.
//!
//! Copyright (C) 2026 The LikeOS Project

use std::sync::{Arc, OnceLock};

use craft::theme::{Mode, ThemeDef, builtins, format};

const THEME_CONF: &str = "/etc/likeos/theme.conf";

/// The theme PdfCraft shows by itself.
const OWN: &str = "craft.graphite";

/// Text is readable at 4.5:1, a control's outline visible at 3:1.
const READABLE: f64 = 4.5;
const VISIBLE: f64 = 3.0;

type Rgb = [u8; 3];
const BLACK: Rgb = [0, 0, 0];
const WHITE: Rgb = [255, 255, 255];

/// The colours of LikeOS as a theme of PdfCraft, and the mode it is for.
/// `None` where there is no LikeOS desktop.
pub fn current() -> Option<(Arc<ThemeDef>, Mode)> {
    static THEME: OnceLock<Option<(Arc<ThemeDef>, Mode)>> = OnceLock::new();
    THEME
        .get_or_init(|| setting().and_then(|_| build(&classic())).map(|theme| (Arc::new(theme), Mode::Light)))
        .clone()
}

/// Whether the desktop shows the LikeOS CDE theme, for the program's icon.
pub fn is_cde() -> bool {
    setting().is_some_and(|text| names_cde(&text))
}

fn setting() -> Option<String> {
    std::fs::read_to_string(THEME_CONF).ok()
}

/// key=value lines; '#' starts a comment first on a line.
fn names_cde(setting: &str) -> bool {
    setting
        .lines()
        .filter_map(|line| line.split_once('='))
        .any(|(key, value)| key.trim() == "theme" && value.trim() == "cde")
}

const fn rgb(value: u32) -> Rgb {
    [(value >> 16) as u8, (value >> 8) as u8, value as u8]
}

/// `a` mixed with `b`, `t` of the way to `b`.
fn mix(a: Rgb, b: Rgb, t: f64) -> Rgb {
    std::array::from_fn(|i| (f64::from(a[i]) + (f64::from(b[i]) - f64::from(a[i])) * t).round() as u8)
}

fn luminance(c: Rgb) -> f64 {
    let lin = |v: u8| {
        let x = f64::from(v) / 255.0;
        if x <= 0.03928 { x / 12.92 } else { ((x + 0.055) / 1.055).powf(2.4) }
    };
    0.2126 * lin(c[0]) + 0.7152 * lin(c[1]) + 0.0722 * lin(c[2])
}

fn contrast(a: Rgb, b: Rgb) -> f64 {
    let (a, b) = (luminance(a), luminance(b));
    (a.max(b) + 0.05) / (a.min(b) + 0.05)
}

/// The lowest contrast of `c` on any of `faces`.
fn worst(c: Rgb, faces: &[Rgb]) -> f64 {
    faces.iter().map(|face| contrast(c, *face)).fold(f64::INFINITY, f64::min)
}

fn black_or_white(faces: &[Rgb]) -> Rgb {
    if worst(BLACK, faces) >= worst(WHITE, faces) { BLACK } else { WHITE }
}

/// The first of `candidates` that reaches `need` on all of `faces`, else the
/// first one made lighter or darker, its hue kept, until it does.
fn tint(faces: &[Rgb], candidates: &[Rgb], need: f64) -> Rgb {
    if let Some(c) = candidates.iter().find(|c| worst(**c, faces) >= need) {
        return *c;
    }
    let to = black_or_white(faces);
    (1..=20).map(|i| mix(candidates[0], to, f64::from(i) / 20.0)).find(|c| worst(*c, faces) >= need).unwrap_or(to)
}

/// The colours PdfCraft's own are replaced with.
struct Colors {
    id: &'static str,
    name: &'static str,
    neutral: Rgb,
    accent: Rgb,
    tokens: Vec<(&'static str, Rgb)>,
}

/// LikeOS Classic: the values of the LikeOS GTK theme.
fn classic() -> Colors {
    const STRIP: Rgb = rgb(0xeef2f9);
    const WINDOW: Rgb = rgb(0xf5f7fb);
    const TEXT: Rgb = rgb(0x141a24);
    const SECONDARY: Rgb = rgb(0x586174);
    const SELECTION: Rgb = rgb(0xdce7fd);
    const LINE: Rgb = rgb(0xcdd4e0);
    const HOVER: Rgb = rgb(0xe1e7f1);
    const BLUE: Rgb = rgb(0x2a5bd7);
    const LINK: Rgb = rgb(0x2251c4);
    let faces = [WHITE, WINDOW, STRIP, HOVER, LINE];
    Colors {
        id: "likeos.classic",
        name: "LikeOS Classic",
        neutral: rgb(0x8590a5),
        accent: BLUE,
        tokens: vec![
            ("surface.background", WINDOW),
            ("surface.chrome", STRIP),
            ("surface.panel", WHITE),
            ("surface.raised", WHITE),
            ("surface.sunken", WHITE),
            ("surface.canvas", HOVER),
            ("text.normal", TEXT),
            ("text.muted", tint(&faces, &[SECONDARY], READABLE)),
            ("text.faint", tint(&faces, &[SECONDARY], READABLE)),
            ("text.disabled", rgb(0x9aa3b5)),
            ("text.on_accent", WHITE),
            ("text.on_selected", TEXT),
            ("accent.solid", BLUE),
            ("accent.soft", SELECTION),
            ("accent.text", LINK),
            ("accent.on_soft", tint(&[SELECTION], &[LINK], READABLE)),
            ("state.hover", HOVER),
            ("state.pressed", LINE),
            ("state.selected", SELECTION),
            ("line.border", LINE),
            ("line.divider", LINE),
            ("line.control_edge", tint(&faces, &[rgb(0x7d879b)], VISIBLE)),
            ("line.focus", BLUE),
        ],
    }
}

/// PdfCraft's own theme with `colors` in place of its colours.
fn build(colors: &Colors) -> Option<ThemeDef> {
    let hex = |c: Rgb| format!("#{:02x}{:02x}{:02x}", c[0], c[1], c[2]);
    let own = builtins().iter().find(|t| t.id.as_str() == OWN)?;
    let tokens: serde_json::Map<String, serde_json::Value> =
        colors.tokens.iter().map(|(token, color)| ((*token).to_owned(), hex(*color).into())).collect();
    let status = format::write(&format::to_file(own).ok()?);
    let status: serde_json::Value = serde_json::from_str(&status.ok()?).ok()?;
    let file = serde_json::json!({
        "schema": format::SCHEMA,
        "schema_version": format::SCHEMA_VERSION,
        "id": colors.id,
        "name": colors.name,
        "version": 1,
        "variants": "light",
        "contrast_intent": "standard",
        "seeds": {
            "accent": hex(colors.accent),
            "neutral": hex(colors.neutral),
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
    use craft::theme::{AppId, Appearance, explain};

    /// Every pair of colours PdfCraft's own theme keeps readable is readable
    /// in the colours of LikeOS too.
    #[test]
    fn the_colours_are_readable() {
        let theme = build(&classic()).unwrap();
        theme.validate().unwrap();
        let app = AppId::parse("pdfcraft").unwrap();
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
