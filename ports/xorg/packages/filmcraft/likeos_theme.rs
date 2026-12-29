//! The colours of LikeOS for FilmCraft.
//!
//! In its light appearance, the one it starts with, FilmCraft has the colours
//! of LikeOS Classic, whichever theme the desktop shows.  The dark ones stay
//! FilmCraft's own.
//!
//! Only colours: shapes, sizes, icons and the drawing are those of FilmCraft's
//! own light appearance, which this one is made from.  So is what tells
//! something about the film: the grey around the picture, the colours of clips
//! and levels, and what is drawn on them.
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
    // Between the two around it: icons in colour stay readable on it.
    pub const PRESSED: Rgb = rgb(0xd7dde9);
    pub const LINE: Rgb = rgb(0xcdd4e0);
    pub const LINE_STRONG: Rgb = rgb(0xabb5c7);
    pub const EDGE: Rgb = rgb(0x707a8e);
    pub const NEUTRAL: Rgb = rgb(0x8590a5);
    pub const DISABLED: Rgb = rgb(0x9aa3b5);
    pub const SECONDARY: Rgb = rgb(0x586174);
    pub const TEXT: Rgb = rgb(0x141a24);
    pub const SELECTION: Rgb = rgb(0xdce7fd);
    pub const LILAC: Rgb = rgb(0xe6e1f3);
    pub const BLUE: Rgb = rgb(0x2a5bd7);
    pub const BLUE_HOVER: Rgb = rgb(0x3a6be7);
    pub const LINK: Rgb = rgb(0x2251c4);
}

const fn rgb(value: u32) -> Rgb {
    [(value >> 16) as u8, (value >> 8) as u8, value as u8]
}

/// FilmCraft's light colours, or on LikeOS those of LikeOS in their place.
pub fn light(own: Tokens) -> Tokens {
    if setting().is_some() { classic_tokens(own) } else { own }
}

/// Whether this is LikeOS.
pub fn is_desktop() -> bool {
    setting().is_some()
}

/// The highlight colour of the settings, unless it is the one FilmCraft comes
/// with: that is not LikeOS's blue, which the light appearance has.
pub fn highlight(kind: ThemeKind, chosen: Option<[u8; 3]>) -> Option<[u8; 3]> {
    let standard = filmcraft_engine::settings::parse_hex(filmcraft_engine::settings::DEFAULT_HIGHLIGHT);
    chosen.filter(|_| !(is_desktop() && kind == ThemeKind::Light && chosen == standard))
}

/// The ground of what is selected and the text on it, in the light appearance.
pub fn selection(t: &Tokens) -> Option<(Color32, Color32)> {
    (is_desktop() && t.kind == ThemeKind::Light).then(|| soft_selection(t))
}

/// The accent, most of it white.
fn soft_selection(t: &Tokens) -> (Color32, Color32) {
    (t.accent.lerp_to_gamma(Color32::WHITE, 0.68), t.text)
}

/// The colours of LikeOS for the dialogs FilmCraft shares with its sister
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
        app_bg: c(LINE),
        header_bg: c(STRIP),
        panel_bg: c(WINDOW),
        tab_bg: c(WINDOW),
        tab_text: c(SECONDARY),
        tab_text_active: c(TEXT),
        focus: c(BLUE),
        accent: c(BLUE),
        accent_hover: c(BLUE_HOVER),
        text: c(TEXT),
        text_dim: c(SECONDARY),
        text_faint: c(EDGE),
        icon: c(SECONDARY),
        icon_active: c(TEXT),
        hover: c(HOVER),
        pressed: c(PRESSED),
        field_bg: c(WHITE),
        field_border: c(LINE_STRONG),
        separator: c(LINE),
        row_alt: c(STRIP),
        row_selected: c(SELECTION),
        hot_text: c(LINK),
        pill_active_bg: c(PRESSED),
        clip_bar_bg: c(SELECTION),
        control_surface: c(HOVER),
        control_well: c(LINE),
        control_border: c(LINE_STRONG),
        control_handle_bg: c(PRESSED),
        control_handle: c(TEXT),
        control_handle_dim: c(SECONDARY),
        plot_bg: c(WHITE),
        plot_grid: c(HOVER),
        plot_axis: c(LINE_STRONG),
        plot_handle: c(TEXT),
        plot_handle_dim: c(SECONDARY),
        panner_bg: c(LINE),
        panner_border: c(NEUTRAL),
        panner_speaker: c(SECONDARY),
        fader_knob: c(NEUTRAL),
        eq_track: c(LINE),
        eq_tick: c(NEUTRAL),
        eq_knob: c(SECONDARY),
        eq_knob_active: c(TEXT),
        eq_node: c(TEXT),
        eq_node_off: c(NEUTRAL),
        crossover_handle: c(TEXT),
        keyframe_plot_bg: c(WHITE),
        keyframe_plot_grid: c(HOVER),
        keyframe_plot_axis: c(LINE_STRONG),
        keyframe_handle: c(TEXT),
        switch_fill: c(SECONDARY),
        switch_knob: c(WHITE),
        switch_border: c(EDGE),
        slider_disabled_track: c(LINE),
        slider_disabled_knob: c(DISABLED),
        button_hover: c(HOVER),
        button_border: c(LINE_STRONG),
        caption_track_bg: c(LILAC),
        scroll_thumb: c(LINE_STRONG),
        scroll_thumb_hover: c(NEUTRAL),
        vertical_scroll_thumb: c(LINE_STRONG),
        in_out_shade: c(LINE),
        tl_bg: c(HOVER),
        tl_track_bg: c(STRIP),
        tl_track_bg_alt: c(WINDOW),
        tl_header_bg: c(HOVER),
        tl_ruler_bg: c(WINDOW),
        tl_ruler_tick: c(NEUTRAL),
        tl_ruler_text: c(SECONDARY),
        playhead: c(BLUE),
        track_target: c(LINK),
        timecode: c(LINK),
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

    fn own() -> Tokens {
        Tokens::for_kind(ThemeKind::Light)
    }

    #[test]
    fn the_colours_are_readable() {
        let t = classic_tokens(own());
        let panels = [t.header_bg, t.panel_bg, t.tab_bg, t.field_bg, t.row_alt, t.control_surface, t.plot_bg];
        let timeline = [t.tl_bg, t.tl_track_bg, t.tl_track_bg_alt, t.tl_header_bg, t.tl_ruler_bg, t.caption_track_bg];
        let states = [t.hover, t.pressed, t.pill_active_bg, t.row_selected, t.clip_bar_bg];
        for ground in panels.into_iter().chain(timeline).chain(states) {
            for text in [t.text, t.text_dim, t.tab_text, t.tab_text_active, t.icon, t.icon_active, t.hot_text, t.timecode, t.tl_ruler_text] {
                assert!(contrast(text, ground) >= 4.5, "{text:?} on {ground:?}: {}", contrast(text, ground));
            }
            for sign in [t.text_faint, t.accent, t.playhead, t.focus] {
                assert!(contrast(sign, ground) >= 3.0, "{sign:?} on {ground:?}: {}", contrast(sign, ground));
            }
        }
        for ground in [t.accent, t.accent_hover, t.track_target] {
            assert!(contrast(Color32::WHITE, ground) >= 4.5, "white on {ground:?}");
        }
        assert!(contrast(t.switch_knob, t.switch_fill) >= 4.5);
        let (ground, text) = soft_selection(&t);
        assert!(contrast(text, ground) >= 7.0 && contrast(ground, t.field_bg) >= 1.4, "{ground:?}");
    }

    /// A colour somebody chose is taken, also with the readable greys.
    #[test]
    fn the_highlight_of_the_settings() {
        let mine = Some([0xe0, 0x45, 0x7b]);
        assert_eq!(highlight(ThemeKind::Light, mine), mine);
        assert_eq!(highlight(ThemeKind::Dark, mine), mine);
        assert_eq!(classic_tokens(own()).with_appearance(None, false).accent, classic_tokens(own()).accent);
    }

    #[test]
    fn the_colours_of_the_dialogs_are_readable() {
        let theme = library_classic().unwrap();
        theme.validate().unwrap();
        let app = AppId::parse("filmcraft").unwrap();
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

    /// The picture and what is measured keep FilmCraft's colours.
    #[test]
    fn the_film_keeps_its_surroundings() {
        let (own, t) = (own(), classic_tokens(own()));
        assert_ne!(t.panel_bg, own.panel_bg);
        assert_eq!((t.monitor_bg, t.meter_bg, t.meter_clip_off, t.disabled_clip_bg), (own.monitor_bg, own.meter_bg, own.meter_clip_off, own.disabled_clip_bg));
        assert!(t.monitor_bg.r() == t.monitor_bg.g() && t.monitor_bg.g() == t.monitor_bg.b());
        assert_eq!((t.render_red, t.render_yellow, t.render_green, t.danger), (own.render_red, own.render_yellow, own.render_green, own.danger));
        assert_eq!((t.kind, t.radius, t.radius_sm, t.gap, t.tab_h), (own.kind, own.radius, own.radius_sm, own.gap, own.tab_h));
    }

    #[test]
    fn the_desktops_theme() {
        assert!(names_cde("# theme\ntheme = cde\npalette=deepwater\n"));
        assert!(!names_cde("theme=classic\npalette=deepwater\n") && !names_cde("#theme=cde\n") && !names_cde(""));
    }
}
