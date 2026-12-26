//! Moving DeckCraft's window by the title row it draws itself.
//!
//! The window manager does it, and keeps the mouse from the press to the
//! release.  DeckCraft never hears of that release: it takes the button for
//! held, shows no button under the pointer, and does not see the next press as
//! a new one, so that only every other drag moved the window.  The library
//! for the user interface ends such a press by itself if it is the one that
//! asks the window manager, so it does that here.
//!
//! Copyright (C) 2026 The LikeOS Project

use craft_ui::runtime::windows::{WindowAction, act};
use egui::{Context, ViewportCommand};

/// The window that is being drawn follows the mouse until the release.
pub fn start_move(ctx: &Context) {
    if !act(ctx, ctx.viewport_id(), WindowAction::StartMove) {
        ctx.send_viewport_cmd(ViewportCommand::StartDrag);
    }
}

#[cfg(test)]
mod tests {
    use deckcraft_engine::Session;
    use egui::{Event, Modifiers, PointerButton, Pos2, ViewportId, pos2, vec2};

    use super::*;
    use crate::{Services, SlideApp};

    /// One picture; the commands it sends the window.
    fn picture(ctx: &Context, app: &mut SlideApp, events: Vec<Event>) -> Vec<ViewportCommand> {
        let size = vec2(1200.0, 800.0);
        let raw = egui::RawInput { screen_rect: Some(egui::Rect::from_min_size(Pos2::ZERO, size)), events, ..Default::default() };
        app.before_input(ctx);
        let mut out = ctx.run_ui(raw, |ui| {
            app.logic(&ui.ctx().clone());
            app.ui(ui);
        });
        out.textures_delta.clear();
        out.viewport_output.remove(&ViewportId::ROOT).map(|v| v.commands).unwrap_or_default()
    }

    /// The window manager has the mouse from the first movement on; the
    /// window hears only that the pointer left and came back.
    #[test]
    fn every_pull_at_the_title_row_moves_the_window() {
        let mut app = SlideApp::new(Session::with_new(), Services::default());
        let ctx = Context::default();
        crate::framework::install_headless(&ctx);
        // The fonts come first.
        for _ in 0..4 {
            picture(&ctx, &mut app, vec![]);
        }
        let from = pos2(480.0, 12.0);
        for _ in 0..4 {
            let press = Event::PointerButton { pos: from, button: PointerButton::Primary, pressed: true, modifiers: Modifiers::NONE };
            let mut sent = Vec::new();
            for event in [
                Event::PointerMoved(from),
                press,
                Event::PointerMoved(from + vec2(8.0, 0.0)),
                Event::PointerMoved(from + vec2(16.0, 0.0)),
                Event::PointerGone,
                Event::PointerMoved(from),
            ] {
                sent.extend(picture(&ctx, &mut app, vec![event]));
            }
            assert_eq!(sent.iter().filter(|c| matches!(c, ViewportCommand::StartDrag)).count(), 1, "{sent:?}");
            assert!(!ctx.input(|i| i.pointer.any_down()));
        }
    }
}
