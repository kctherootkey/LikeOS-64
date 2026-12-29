//! The colours of LikeOS for EffectCraft.
//!
//! In its light appearance, the one it starts with, EffectCraft has the colours
//! of LikeOS Classic, whichever theme the desktop shows.  The dark ones stay
//! EffectCraft's own.
//!
//! Only colours: shapes, sizes, icons and the drawing are those of EffectCraft's
//! own light appearance, which this one is made from.  So is what tells
//! something about the picture: the grey around it, the colours of layers and
//! of what is computed already.
//!
//! Copyright (C) 2026 The LikeOS Project

use std::sync::{Arc, OnceLock};

use craft_theme::{ThemeDef, builtins, format};
use egui::Color32;

use crate::theme::{ThemeKind, Tokens};

const THEME_CONF: &str = "/etc/likeos/theme.conf";

type Rgb = [u8; 3];

/// LikeOS Classic: the values of the LikeOS GTK theme.
mod classic {
    use super::{Rgb, rgb};

    pub const WHITE: Rgb = rgb(0xffffff);
    pub const WINDOW: Rgb = rgb(0xf5f7fb);
    pub const STRIP: Rgb = rgb(0xeef2f9);
    pub const HOVER: Rgb = rgb(0xe1e7f1);
    pub const PRESSED: Rgb = rgb(0xd7dde9);
    pub const LINE: Rgb = rgb(0xcdd4e0);
    pub const LINE_STRONG: Rgb = rgb(0xabb5c7);
    pub const EDGE: Rgb = rgb(0x707a8e);
    pub const NEUTRAL: Rgb = rgb(0x8590a5);
    pub const DISABLED: Rgb = rgb(0x9aa3b5);
    pub const SECONDARY: Rgb = rgb(0x586174);
    pub const TEXT: Rgb = rgb(0x141a24);
    pub const SELECTION: Rgb = rgb(0xdce7fd);
    pub const BLUE: Rgb = rgb(0x2a5bd7);
    pub const BLUE_HOVER: Rgb = rgb(0x3a6be7);
    pub const LINK: Rgb = rgb(0x2251c4);
}

const fn rgb(value: u32) -> Rgb {
    [(value >> 16) as u8, (value >> 8) as u8, value as u8]
}

/// EffectCraft's light colours, or on LikeOS those of LikeOS in their place.
pub fn light(own: Tokens) -> Tokens {
    if is_desktop() { classic_tokens(own) } else { own }
}

/// Whether this is LikeOS.
pub fn is_desktop() -> bool {
    setting().is_some()
}

fn is_ours(t: &Tokens) -> bool {
    is_desktop() && t.kind.is_light()
}

/// A colour EffectCraft has only one of, made for its dark appearance: `ours`
/// takes its place where the colours of LikeOS show.
pub fn pick(t: &Tokens, ours: Color32, own: Color32) -> Color32 {
    if is_ours(t) { ours } else { own }
}

/// The colours for text on a ground that is dark in every appearance.
pub fn on_dark(t: Tokens) -> Tokens {
    if is_ours(&t) { Tokens::for_kind(ThemeKind::Dark) } else { t }
}

/// The ground of what is selected and the text on it, in the light appearance.
pub fn selection(t: &Tokens) -> Option<(Color32, Color32)> {
    is_ours(t).then(|| soft_selection(t))
}

/// The accent, most of it white.
fn soft_selection(t: &Tokens) -> (Color32, Color32) {
    (t.accent.lerp_to_gamma(Color32::WHITE, 0.68), t.text)
}

/// The colours of LikeOS for the dialogs EffectCraft shares with its sister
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
    let (chosen, _) = soft_selection(&Tokens { accent: c(BLUE), ..own });
    Tokens {
        app_bg: c(LINE),
        header_bg: c(STRIP),
        panel_bg: c(WINDOW),
        tab_text: c(SECONDARY),
        tab_text_active: c(TEXT),
        focus: c(BLUE),
        accent: c(BLUE),
        accent_hover: c(BLUE_HOVER),
        text: c(TEXT),
        text_dim: c(SECONDARY),
        text_faint: c(SECONDARY),
        icon: c(SECONDARY),
        icon_active: c(TEXT),
        hover: c(HOVER),
        pressed: c(PRESSED),
        field_bg: c(WHITE),
        field_border: c(LINE_STRONG),
        separator: c(LINE),
        row: c(WINDOW),
        row_alt: c(STRIP),
        row_selected: chosen,
        hot_text: c(LINK),
        tl_bg: c(HOVER),
        tl_ruler_bg: c(STRIP),
        tl_ruler_tick: c(NEUTRAL),
        tl_ruler_text: c(SECONDARY),
        cti: c(BLUE),
        work_area: c(NEUTRAL),
        keyframe: c(EDGE),
        keyframe_selected: c(BLUE),
        timecode: c(LINK),
        fx_header: c(HOVER),
        fx_header_active: c(SELECTION),
        tl_graph_selected: c(LINE),
        switch_well: c(WHITE),
        tl_nav_bar: c(LINE_STRONG),
        tl_work_area_bar: c(NEUTRAL),
        expr_bg: c(WHITE),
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
    use crate::theme::contrast_ratio as contrast;
    use craft_theme::{AppId, Appearance, Mode, explain};

    fn own() -> Tokens {
        Tokens::for_kind(ThemeKind::Light)
    }

    #[test]
    fn the_colours_are_readable() {
        let t = classic_tokens(own());
        let panels = [t.header_bg, t.panel_bg, t.field_bg, t.row, t.row_alt, t.switch_well, t.expr_bg];
        let timeline = [t.tl_bg, t.tl_ruler_bg, t.tl_graph_selected, t.fx_header, t.fx_header_active];
        for ground in panels.into_iter().chain(timeline).chain([t.hover, t.pressed]) {
            for text in [t.text, t.text_dim, t.text_faint, t.tab_text, t.tab_text_active, t.icon, t.icon_active, t.tl_ruler_text] {
                assert!(contrast(text, ground) >= 4.0, "{text:?} on {ground:?}: {}", contrast(text, ground));
            }
            for sign in [t.accent, t.cti, t.focus, t.hot_text, t.timecode, t.keyframe_selected, t.expr_text] {
                assert!(contrast(sign, ground) >= 3.0, "{sign:?} on {ground:?}: {}", contrast(sign, ground));
            }
        }
        for ground in [t.accent, t.accent_hover] {
            assert!(contrast(Color32::WHITE, ground) >= 4.5, "white on {ground:?}");
        }
        for ground in [t.tl_bg, t.tl_ruler_bg, t.panel_bg] {
            assert!(contrast(t.keyframe, ground) >= 3.0, "a keyframe on {ground:?}");
        }
        let (ground, text) = soft_selection(&t);
        assert!(contrast(text, ground) >= 7.0 && contrast(ground, t.field_bg) >= 1.4, "{ground:?}");
        assert_eq!(t.row_selected, ground);
        assert!(contrast(t.text_dim, ground) >= 3.5 && contrast(t.hot_text, ground) >= 3.0);
    }

    #[test]
    fn the_colours_of_the_dialogs_are_readable() {
        let theme = library_classic().unwrap();
        theme.validate().unwrap();
        let app = AppId::parse("effectcraft").unwrap();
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

    /// The picture and what is said about it keep EffectCraft's colours.
    #[test]
    fn the_picture_keeps_its_surroundings() {
        let (own, t) = (own(), classic_tokens(own()));
        assert_eq!(t.pasteboard, own.pasteboard);
        assert!(t.pasteboard.r() == t.pasteboard.g() && t.pasteboard.g() == t.pasteboard.b());
        assert_eq!((t.cache_green, t.cache_blue, t.danger, t.warning), (own.cache_green, own.cache_blue, own.danger, own.warning));
        assert_eq!((t.labels, t.kind), (own.labels, own.kind));
        assert_eq!((t.radius, t.radius_sm, t.gap, t.tab_h, t.row_h), (own.radius, own.radius_sm, own.gap, own.tab_h, own.row_h));
    }

    #[test]
    fn the_desktops_theme() {
        assert!(names_cde("# theme\ntheme = cde\npalette=deepwater\n"));
        assert!(!names_cde("theme=classic\npalette=deepwater\n") && !names_cde("#theme=cde\n") && !names_cde(""));
    }
}
