//! The colours of LikeOS for SoundCraft.
//!
//! In its light appearance, the one it starts with, SoundCraft has the colours
//! of LikeOS Classic, whichever theme the desktop shows.  The dark ones stay
//! SoundCraft's own.
//!
//! Only colours: shapes, sizes, icons and the drawing are those of SoundCraft's
//! own light appearance, which this one is made from.  So is every colour that
//! says something: solo, mute, recording, automation, edit modes and levels.
//!
//! Copyright (C) 2026 The LikeOS Project

use std::sync::{Arc, OnceLock};

use craft_theme::{ThemeDef, builtins, format};
use egui::{Color32, Stroke};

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
    pub const LINK: Rgb = rgb(0x2251c4);
}

const fn rgb(value: u32) -> Rgb {
    [(value >> 16) as u8, (value >> 8) as u8, value as u8]
}

/// SoundCraft's light colours, or on LikeOS those of LikeOS in their place.
pub fn light(own: Tokens) -> Tokens {
    if setting().is_some() { classic_tokens(own) } else { own }
}

/// Whether this is LikeOS.
pub fn is_desktop() -> bool {
    setting().is_some()
}

/// The colours of the toolkit's own widgets, in the light appearance.
pub fn widgets(light: bool, t: &Tokens, v: &mut egui::Visuals) {
    if light && is_desktop() {
        // Whatever is selected has the text of everything else, or a blue
        // one: neither can be read on the accent.
        let (ground, text) = soft_selection(t);
        v.selection.bg_fill = ground;
        v.selection.stroke = Stroke::new(1.0, text);
        // White fields would not be seen without their edge.
        v.widgets.inactive.bg_stroke = Stroke::new(1.0, t.border_light);
        v.widgets.hovered.bg_stroke = Stroke::new(1.0, t.border);
        v.widgets.active.bg_stroke = Stroke::new(1.0, t.border);
        v.widgets.active.bg_fill = t.window_bg;
        v.widgets.active.weak_bg_fill = t.window_bg;
        v.widgets.open.weak_bg_fill = t.button;
        v.hyperlink_color = t.accent_dark;
    }
}

/// What shows where nothing is drawn: between the panels.
pub fn behind(own: Color32) -> Color32 {
    let t = Tokens::current();
    if crate::theme::is_light() && is_desktop() { t.window_bg } else { own }
}

/// The text on `fill`: where that is LikeOS's blue, dark text is not readable.
pub fn text_on(fill: Color32, own: Color32) -> Color32 {
    let blue = |[r, g, b]: Rgb| fill == Color32::from_rgb(r, g, b);
    if blue(classic::BLUE) || blue(classic::LINK) { Color32::WHITE } else { own }
}

/// The accent, most of it white.
fn soft_selection(t: &Tokens) -> (Color32, Color32) {
    (t.accent.lerp_to_gamma(Color32::WHITE, 0.68), t.text)
}

/// The colours of LikeOS for the dialogs SoundCraft shares with its sister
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
        window_bg: c(LINE),
        panel_bg: c(STRIP),
        panel_bg2: c(WINDOW),
        toolbar_bg: c(STRIP),
        toolbar_group: c(WINDOW),
        border: c(NEUTRAL),
        border_light: c(LINE_STRONG),
        text: c(TEXT),
        text_dim: c(SECONDARY),
        text_dark: c(TEXT),
        header_text: c(TEXT),
        counter_bg: c(WHITE),
        counter_label: c(SECONDARY),
        accent: c(BLUE),
        accent_dark: c(LINK),
        button: c(HOVER),
        button_hi: c(PRESSED),
        button_border: c(NEUTRAL),
        name_field: c(WHITE),
        name_field_sel: c(SELECTION),
        ruler_bg: c(STRIP),
        ruler_label_bg: c(STRIP),
        ruler_text: c(SECONDARY),
        ruler_tick: c(NEUTRAL),
        marker_ruler: c(HOVER),
        playlist_bg: c(WINDOW),
        playlist_alt: c(STRIP),
        grid_line: c(LINE),
        bar_line: c(LINE_STRONG),
        // Lies over what is selected, and a clip under it stays readable.
        selection: chosen.gamma_multiply(0.45),
        insertion: c(TEXT),
        playback: c(NEUTRAL),
        fader_track: c(NEUTRAL),
        strip_bg: c(STRIP),
        strip_section: c(WINDOW),
        slot_bg: c(WHITE),
        automation_line: c(TEXT),
        menu_bar: c(STRIP),
        group_border: c(LINE_STRONG),
        mode_grid: c(BLUE),
        counter_border: c(NEUTRAL),
        counter_rule: c(LINE),
        tool_bracket_off: c(LINE_STRONG),
        row_selected: chosen,
        visible_dot: c(SECONDARY),
        big_counter_bg: c(WHITE),
        header_selected: chosen,
        strip_selected: chosen,
        marker_text: c(TEXT),
        playlist_lane: c(HOVER),
        universe_bg: c(HOVER),
        universe_view: c(TEXT),
        knob_bg: c(WHITE),
        knob_ring: c(NEUTRAL),
        knob_pointer: c(TEXT),
        section_label: c(SECONDARY),
        slot_well: c(HOVER),
        slot_empty: c(PRESSED),
        slot_face: [c(WHITE), c(HOVER)],
        slot_bypassed: [c(SELECTION), chosen],
        slot_mark: c(SECONDARY),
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

    #[test]
    fn the_colours_are_readable() {
        let t = classic_tokens(Tokens::LIGHT);
        let panels = [t.panel_bg, t.panel_bg2, t.toolbar_bg, t.toolbar_group, t.menu_bar, t.slot_bg, t.name_field, t.name_field_sel];
        let tracks = [t.ruler_bg, t.ruler_label_bg, t.marker_ruler, t.playlist_bg, t.playlist_alt, t.playlist_lane, t.strip_bg, t.strip_section];
        let states = [t.button, t.button_hi, t.slot_face[0], t.slot_face[1], t.slot_bypassed[0], t.slot_empty];
        for ground in panels.into_iter().chain(tracks).chain(states) {
            for text in [t.text, t.text_dim, t.text_dark, t.header_text, t.ruler_text, t.section_label, t.marker_text, t.slot_mark] {
                assert!(contrast(text, ground) >= 4.5, "{text:?} on {ground:?}: {}", contrast(text, ground));
            }
            assert!(contrast(t.accent, ground) >= 3.0, "the accent on {ground:?}");
        }
        for chosen in [t.row_selected, t.header_selected, t.strip_selected, t.slot_bypassed[1]] {
            assert!(contrast(t.text, chosen) >= 7.0 && contrast(t.text_dim, chosen) >= 3.5, "{chosen:?}");
        }
        assert!(contrast(t.counter_text, t.counter_bg) >= 4.5 && contrast(t.counter_label, t.counter_bg) >= 4.5);
        for ground in [t.accent, t.accent_dark, t.mode_grid] {
            assert_eq!(text_on(ground, t.text), Color32::WHITE);
            assert!(contrast(Color32::WHITE, ground) >= 4.5, "white on {ground:?}");
        }
        assert_eq!(text_on(t.solo, t.text), t.text);
        let (ground, text) = soft_selection(&t);
        assert!(contrast(text, ground) >= 7.0 && contrast(ground, t.slot_bg) >= 1.4, "{ground:?}");
    }

    #[test]
    fn the_colours_of_the_dialogs_are_readable() {
        let theme = library_classic().unwrap();
        theme.validate().unwrap();
        let app = AppId::parse("soundcraft").unwrap();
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

    /// What says something about the sound keeps SoundCraft's colours.
    #[test]
    fn the_signals_keep_their_colours() {
        let (own, t) = (Tokens::LIGHT, classic_tokens(Tokens::LIGHT));
        assert_ne!(t.panel_bg, own.panel_bg);
        assert_eq!((t.solo, t.mute, t.rec, t.input), (own.solo, own.mute, own.rec, own.input));
        assert_eq!((t.auto_read, t.auto_write, t.auto_touch, t.auto_latch), (own.auto_read, own.auto_write, own.auto_touch, own.auto_latch));
        assert_eq!((t.meter_green, t.meter_yellow, t.meter_red, t.meter_bg), (own.meter_green, own.meter_yellow, own.meter_red, own.meter_bg));
        assert_eq!((t.mode_shuffle, t.mode_spot, t.mode_slip, t.mode_on), (own.mode_shuffle, own.mode_spot, own.mode_slip, own.mode_on));
    }

    #[test]
    fn the_desktops_theme() {
        assert!(names_cde("# theme\ntheme = cde\npalette=deepwater\n"));
        assert!(!names_cde("theme=classic\npalette=deepwater\n") && !names_cde("#theme=cde\n") && !names_cde(""));
    }
}
