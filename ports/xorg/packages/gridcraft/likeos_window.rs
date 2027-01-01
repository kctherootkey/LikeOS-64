//! Moving and resizing GridCraft's window by the frame it draws itself.
//!
//! The window manager does both, and keeps the mouse from the press to the
//! release.  GridCraft never hears of that release: it takes the button for
//! held, shows no button under the pointer, and does not see the next press as
//! a new one, so that only every other drag moved the window.  The library
//! for the user interface ends such a press by itself if it is the one that
//! asks the window manager, so it does that here.
//!
//! Copyright (C) 2026 The LikeOS Project

use craft_ui::runtime::windows::{ResizeEdge, WindowAction, act};
use egui::{Area, Context, CursorIcon, Id, Order, Rect, ResizeDirection, Sense, ViewportCommand, pos2};

/// Sends a command to the window that is being drawn.
pub fn send(ctx: &Context, command: ViewportCommand) {
    let action = match &command {
        ViewportCommand::StartDrag => Some(WindowAction::StartMove),
        ViewportCommand::BeginResize(direction) => Some(WindowAction::StartResize(match direction {
            ResizeDirection::North => ResizeEdge::Top,
            ResizeDirection::South => ResizeEdge::Bottom,
            ResizeDirection::East => ResizeEdge::Right,
            ResizeDirection::West => ResizeEdge::Left,
            ResizeDirection::NorthEast => ResizeEdge::TopRight,
            ResizeDirection::NorthWest => ResizeEdge::TopLeft,
            ResizeDirection::SouthEast => ResizeEdge::BottomRight,
            ResizeDirection::SouthWest => ResizeEdge::BottomLeft,
        })),
        _ => None,
    };
    if !action.is_some_and(|action| act(ctx, ctx.viewport_id(), action)) {
        ctx.send_viewport_cmd(command);
    }
}

/// Takes the mouse at the edges that resize the window, `band` wide and not
/// over its `controls`.  What lies under them would take the press as a click:
/// the sheet selected a row, a scroll bar jumped.
pub fn edges(ctx: &Context, band: f32, controls: Rect) {
    let window = ctx.content_rect();
    let (min, max) = (window.min, window.max);
    let strips = [
        Rect::from_min_max(min, pos2(controls.min.x, min.y + band)),
        Rect::from_min_max(pos2(min.x, max.y - band), max),
        Rect::from_min_max(min, pos2(min.x + band, max.y)),
        Rect::from_min_max(pos2(max.x - band, controls.max.y), max),
    ];
    for (i, strip) in strips.into_iter().enumerate() {
        let id = Id::unique(("likeos_window_edge", i));
        Area::new(id).order(Order::Foreground).fixed_pos(strip.min).constrain(false).fade_in(false).show(ctx, |ui| {
            // Not for the keyboard.
            ui.allocate_exact_size(strip.size(), Sense::CLICK | Sense::DRAG);
        });
    }
}

/// Shows at an edge or a corner which way the window can be resized there.
/// A button that is held belongs to what it was pressed on.
pub fn pointer(ctx: &Context, direction: ResizeDirection) {
    if ctx.input(|i| i.pointer.any_down() && !i.pointer.primary_pressed()) {
        return;
    }
    ctx.set_cursor_icon(match direction {
        ResizeDirection::North => CursorIcon::ResizeNorth,
        ResizeDirection::South => CursorIcon::ResizeSouth,
        ResizeDirection::East => CursorIcon::ResizeEast,
        ResizeDirection::West => CursorIcon::ResizeWest,
        ResizeDirection::NorthEast => CursorIcon::ResizeNorthEast,
        ResizeDirection::NorthWest => CursorIcon::ResizeNorthWest,
        ResizeDirection::SouthEast => CursorIcon::ResizeSouthEast,
        ResizeDirection::SouthWest => CursorIcon::ResizeSouthWest,
    });
}

#[cfg(test)]
mod tests {
    use egui::{Event, Modifiers, PointerButton, Pos2, ViewportBuilder, ViewportId, vec2};
    use gridcraft_engine::Session;

    use super::*;
    use crate::{Services, SheetApp};

    const SIZE: egui::Vec2 = vec2(1200.0, 800.0);

    fn app() -> (Context, SheetApp) {
        let mut session = Session::new();
        session.new_workbook();
        let mut app = SheetApp::new(session, Services::default());
        app.window_controls = true;
        let ctx = Context::default();
        crate::framework::install_headless(&ctx);
        SheetApp::setup_context_for_language(&ctx, false, app.ui.language);
        // The fonts come first.
        for _ in 0..4 {
            picture(&ctx, &mut app, vec![]);
        }
        (ctx, app)
    }

    /// One picture; the commands it sends the window.
    fn picture(ctx: &Context, app: &mut SheetApp, events: Vec<Event>) -> Vec<ViewportCommand> {
        output(ctx, app, events).viewport_output.remove(&ViewportId::ROOT).map(|v| v.commands).unwrap_or_default()
    }

    /// The pointer that is shown when the mouse has moved to `pos`.
    fn shown(ctx: &Context, app: &mut SheetApp, pos: Pos2) -> CursorIcon {
        picture(ctx, app, vec![Event::PointerMoved(pos)]);
        output(ctx, app, vec![]).platform_output.cursor_icon
    }

    fn output(ctx: &Context, app: &mut SheetApp, events: Vec<Event>) -> egui::FullOutput {
        let raw = egui::RawInput { screen_rect: Some(egui::Rect::from_min_size(Pos2::ZERO, SIZE)), events, ..Default::default() };
        app.before_input(ctx);
        let mut out = ctx.run_ui(raw, |ui| {
            app.logic(&ui.ctx().clone());
            app.ui(ui);
        });
        out.textures_delta.clear();
        out
    }

    fn press(pos: Pos2) -> Event {
        Event::PointerButton { pos, button: PointerButton::Primary, pressed: true, modifiers: Modifiers::NONE }
    }

    /// Presses and pulls; the window manager then has the mouse, and the
    /// window hears only that the pointer left and came back.
    fn pull(ctx: &Context, app: &mut SheetApp, from: Pos2) -> Vec<ViewportCommand> {
        let mut sent = Vec::new();
        sent.extend(picture(ctx, app, vec![Event::PointerMoved(from)]));
        sent.extend(picture(ctx, app, vec![press(from)]));
        for step in 1..4 {
            sent.extend(picture(ctx, app, vec![Event::PointerMoved(from + vec2(8.0 * step as f32, 0.0))]));
        }
        sent.extend(picture(ctx, app, vec![Event::PointerGone]));
        sent.extend(picture(ctx, app, vec![Event::PointerMoved(from)]));
        sent
    }

    #[test]
    fn every_pull_at_the_title_bar_moves_the_window() {
        let (ctx, mut app) = app();
        for _ in 0..4 {
            let sent = pull(&ctx, &mut app, pos2(420.0, 15.0));
            assert_eq!(sent.iter().filter(|c| matches!(c, ViewportCommand::StartDrag)).count(), 1, "{sent:?}");
            assert!(!ctx.input(|i| i.pointer.any_down()));
        }
    }

    fn selected(app: &SheetApp) -> String {
        format!("{:?}", app.session.active().map(|d| &d.selection))
    }

    #[test]
    fn every_pull_at_an_edge_resizes_the_window() {
        let (ctx, mut app) = app();
        let before = selected(&app);
        for (from, to) in [
            (pos2(2.0, 400.0), ResizeDirection::West),
            (pos2(1198.0, 400.0), ResizeDirection::East),
            (pos2(500.0, 798.0), ResizeDirection::South),
            (pos2(1198.0, 798.0), ResizeDirection::SouthEast),
            (pos2(2.0, 2.0), ResizeDirection::NorthWest),
        ] {
            let sent = pull(&ctx, &mut app, from);
            assert_eq!(sent.iter().filter(|c| **c == ViewportCommand::BeginResize(to)).count(), 1, "{sent:?}");
            assert!(!sent.contains(&ViewportCommand::StartDrag), "{sent:?}");
            assert!(!ctx.input(|i| i.pointer.any_down()));
            assert_eq!(before, selected(&app), "the sheet took the press at {from:?}");
        }
    }

    #[test]
    fn every_edge_shows_how_it_resizes_the_window() {
        let (ctx, mut app) = app();
        let edges = [
            (pos2(2.0, 400.0), CursorIcon::ResizeWest),
            (pos2(1198.0, 400.0), CursorIcon::ResizeEast),
            (pos2(500.0, 2.0), CursorIcon::ResizeNorth),
            (pos2(500.0, 798.0), CursorIcon::ResizeSouth),
            (pos2(2.0, 2.0), CursorIcon::ResizeNorthWest),
            (pos2(2.0, 798.0), CursorIcon::ResizeSouthWest),
            (pos2(1198.0, 798.0), CursorIcon::ResizeSouthEast),
        ];
        let inside = pos2(500.0, 400.0);
        for (at, icon) in edges {
            assert_eq!(shown(&ctx, &mut app, at), icon, "at {at:?}");
            assert_eq!(shown(&ctx, &mut app, inside), CursorIcon::Cell);
        }
        // The buttons of the window lie in the fourth corner.
        assert_eq!(shown(&ctx, &mut app, pos2(1198.0, 2.0)), CursorIcon::Default);
        // Cells that are being selected do not become an edge.
        picture(&ctx, &mut app, vec![press(inside)]);
        for (at, icon) in edges {
            assert_ne!(shown(&ctx, &mut app, at), icon, "at {at:?}");
        }
    }

    #[test]
    fn a_window_that_fills_the_screen_has_no_edges() {
        let (ctx, mut app) = app();
        for (at, icon) in [(pos2(2.0, 400.0), CursorIcon::ResizeWest), (pos2(1198.0, 798.0), CursorIcon::ResizeSouthEast)] {
            for maximized in [false, true] {
                let mut last = None;
                for _ in 0..2 {
                    let mut raw = egui::RawInput {
                        screen_rect: Some(egui::Rect::from_min_size(Pos2::ZERO, SIZE)),
                        events: vec![Event::PointerMoved(at)],
                        ..Default::default()
                    };
                    raw.viewports.entry(ViewportId::ROOT).or_default().maximized = Some(maximized);
                    let mut out = ctx.run_ui(raw, |ui| {
                        app.logic(&ui.ctx().clone());
                        app.ui(ui);
                    });
                    out.textures_delta.clear();
                    last = Some(out.platform_output.cursor_icon);
                }
                assert_eq!(last == Some(icon), !maximized, "{last:?} at {at:?}");
            }
        }
    }

    /// A second window has the frame its builder asks for, as the first has.
    #[test]
    fn every_window_has_the_same_frame() {
        for frame in [false, true] {
            let (ctx, _) = app();
            let mut windows = craft_window::WindowList::new();
            let first = windows.open(());
            windows.open(());
            let mut viewports = crate::viewports::Viewports::default();
            viewports.set_root(Some(first));
            let seen = std::rc::Rc::new(std::cell::RefCell::new(Vec::new()));
            let builders = seen.clone();
            ctx.set_embed_viewports(false);
            Context::set_immediate_viewport_renderer(move |ctx, mut viewport| {
                builders.borrow_mut().push(viewport.builder.decorations);
                let mut raw = egui::RawInput { viewport_id: viewport.ids.this, ..Default::default() };
                raw.viewports.entry(raw.viewport_id).or_default();
                ctx.run_ui(raw, |ui| (viewport.viewport_ui_cb)(ui)).textures_delta.clear();
            });
            let mut out = ctx.run_ui(egui::RawInput::default(), |ui| {
                viewports.show(ui, &mut windows, |_, ()| ViewportBuilder::default().with_decorations(frame), |_, _, ()| ());
            });
            out.textures_delta.clear();
            assert!(!seen.borrow().is_empty());
            assert!(seen.borrow().iter().all(|d| *d == Some(frame)), "{seen:?}");
        }
    }
}
