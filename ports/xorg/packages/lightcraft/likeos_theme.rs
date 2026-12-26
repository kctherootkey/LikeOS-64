//! The colours of LikeOS for LightCraft.
//!
//! With "Sync with System" as its appearance, the one it starts with here,
//! LightCraft has the colours of LikeOS Classic, whichever theme the desktop
//! shows.  They take the place of "Silver", the first of its two light themes.
//! "Paper" and the dark ones stay LightCraft's own.
//!
//! Only colours: shapes, sizes, icons and the drawing are LightCraft's.  So is
//! everything next to a photo -- the canvas, the grid and its cells are the
//! neutral greys of "Silver", because a tint there changes how a photo looks.
//!
//! Copyright (C) 2026 The LikeOS Project

use std::sync::OnceLock;

use egui::Color32;

use crate::theme::Tokens;

const THEME_CONF: &str = "/etc/likeos/theme.conf";

/// LightCraft's light colours, or on LikeOS those of LikeOS in their place.
/// LightCraft's own tests of its themes look at those of LikeOS.
pub fn light(own: Tokens) -> Tokens {
    if cfg!(test) || is_desktop() { classic(own) } else { own }
}

/// What the theme with these colours is called.
pub fn name(own: &'static str) -> &'static str {
    if is_desktop() { "LikeOS Classic" } else { own }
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

/// LikeOS Classic: the values of the LikeOS GTK theme.
fn classic(own: Tokens) -> Tokens {
    let c = |v: u32| Color32::from_rgb((v >> 16) as u8, (v >> 8) as u8, v as u8);
    let (white, window, strip, line) = (c(0xffffff), c(0xf5f7fb), c(0xeef2f9), c(0xcdd4e0));
    let (text, secondary, blue) = (c(0x141a24), c(0x586174), c(0x2a5bd7));
    Tokens {
        chrome: window,
        inset: strip,
        field: white,
        field_border: line,
        divider: line,
        // Its buttons have no outline: they are as dark as the desktop's are
        // under the pointer, and the steps after that follow.
        button: c(0xe1e7f1),
        button_border: c(0xabb5c7),
        hover: line,
        pressed: c(0xb4bdcc),
        tool_active: c(0xbcd0fa),
        text,
        text_label: c(0x2f3745),
        // Darker than the desktop's: it also stands on a selected photo's cell.
        text_dim: c(0x424957),
        text_disabled: c(0x9aa3b5),
        icon: secondary,
        track: c(0xabb5c7),
        thumb: secondary,
        thumb_hover: text,
        accent: blue,
        focus: blue,
        ..own
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::button::contrast;
    use crate::theme::ThemeKind;

    /// What is next to a photo or drawn on one has LightCraft's own colours.
    #[test]
    fn photos_keep_their_surroundings() {
        let own = Tokens::own_for_kind(ThemeKind::Silver);
        let t = Tokens::for_kind(ThemeKind::Silver);
        assert_ne!(t.chrome, own.chrome);
        assert_eq!((t.canvas, t.grid_bg, t.cell, t.cell_selected), (own.canvas, own.grid_bg, own.cell, own.cell_selected));
        assert_eq!((t.photo_mark, t.photo_accent, t.mask_overlay), (own.photo_mark, own.photo_accent, own.mask_overlay));
        for grey in [t.canvas, t.grid_bg, t.cell, t.cell_selected] {
            assert!(grey.r() == grey.g() && grey.g() == grey.b());
        }
    }

    /// LightCraft's own test of this wants a pressed button without any hue.
    #[test]
    fn the_active_tool_is_not_a_pressed_button() {
        let t = Tokens::for_kind(ThemeKind::Silver);
        assert!(contrast(t.tool_active, t.pressed) >= 1.2);
        assert!(contrast(t.tool_active, t.chrome) >= 1.2);
        assert!(contrast(t.pick, t.tool_active) >= 3.0);
    }

    #[test]
    fn the_desktops_theme() {
        assert!(names_cde("# theme\ntheme = cde\npalette=deepwater\n"));
        assert!(!names_cde("theme=classic\npalette=deepwater\n") && !names_cde("#theme=cde\n") && !names_cde(""));
    }
}
