//! What is typed while GridCraft draws one picture.
//!
//! The first character typed on a sheet opens the cell for writing, and Enter
//! closes it again.  GridCraft does either once in a picture and looks at no
//! key after it, so where a picture takes long (no graphics hardware, a large
//! window) "=12" could become "=2".  Keys that follow such a change wait here
//! for the next picture instead.
//!
//! The same goes for Shift: GridCraft asks whether it is down at the end of a
//! picture, where it may already be down for the capital letter after Enter,
//! and Shift+Enter goes up instead of down.  And for a picture after the focus
//! went from the sheet to a cell or back, Tab, Escape and the arrows would
//! take it to some button.
//!
//! Copyright (C) 2026 The LikeOS Project

use egui::{Context, Event, Id, Key, RawInput};

use crate::SheetApp;

/// Keys that egui itself moves the focus with.
fn moves_focus(event: &Event) -> bool {
    matches!(
        event,
        Event::Key {
            key: Key::Tab | Key::Escape | Key::ArrowUp | Key::ArrowDown | Key::ArrowLeft | Key::ArrowRight,
            pressed: true,
            ..
        }
    )
}

/// How many events to hand on now: all, or those up to the first after which
/// the keys that follow mean something else.
fn until_change(editing: bool, events: &[Event]) -> usize {
    let changes = |e: &Event| match e {
        Event::Text(_) => !editing,
        Event::Key { key: Key::Enter, pressed: true, .. } => editing,
        e => editing && moves_focus(e),
    };
    // A key let go needs no picture of its own.  Nor do keys after Enter that
    // write nothing: one held down would lag behind.
    let matters = |e: &Event| match e {
        Event::Text(_) => true,
        Event::ModifiersChanged(_) => editing,
        Event::Key { pressed, .. } => *pressed && !editing,
        _ => false,
    };
    let after = events.iter().position(changes).map_or(events.len(), |at| at + 1);
    if events.iter().skip(after).any(matters) { after } else { events.len() }
}

/// Whether what is typed goes to the sheet or to one of its cells.
fn sheet_has_keys(app: &SheetApp, ctx: &Context) -> bool {
    let cell = [Id::unique("gridcraft.cell_editor"), Id::unique("gridcraft.formula_bar")];
    app.dialog.is_none()
        && app.message.is_none()
        && (!ctx.text_edit_focused() || ctx.memory(|m| m.focused()).is_some_and(|id| cell.contains(&id)))
}

/// Before every picture: what waited goes first, and what has to wait is kept.
pub fn in_order(app: &SheetApp, ctx: &Context, raw: &mut RawInput) {
    let kept = Id::unique("likeos.keys").with(raw.viewport_id);
    if let Some(waited) = ctx.data_mut(|d| d.remove_temp::<Vec<Event>>(kept)) {
        raw.events.splice(0..0, waited);
    }
    // One cell after another is written in under the same name.
    let focus = (ctx.memory(|m| m.focused()), app.editor.is_some());
    let before = ctx.data_mut(|d| std::mem::replace(d.get_temp_mut_or_default(kept.with("focus")), focus));
    if !sheet_has_keys(app, ctx) {
        return;
    }
    let mut now = until_change(app.editor.is_some(), &raw.events);
    if before != focus {
        now = raw.events.iter().position(moves_focus).map_or(now, |at| at.min(now));
    }
    let rest = raw.events.split_off(now);
    if !rest.is_empty() {
        ctx.data_mut(|d| d.insert_temp(kept, rest));
        ctx.request_repaint();
    }
}

#[cfg(test)]
mod tests {
    use egui::Modifiers;
    use gridcraft_engine::Session;
    use gridcraft_engine::core::{CellRef, Value};

    use super::*;

    fn typed(text: &str) -> Vec<Event> {
        let mut events = Vec::new();
        let mut held = Modifiers::NONE;
        for c in text.chars() {
            let modifiers = if c == '=' || c == '+' || c.is_uppercase() { Modifiers::SHIFT } else { Modifiers::NONE };
            let key = match c {
                '\n' => Key::Enter,
                '\t' => Key::Tab,
                c => Key::from_name(&c.to_uppercase().to_string()).unwrap(),
            };
            let press = |pressed| Event::Key { key, physical_key: None, pressed, repeat: false, modifiers };
            if modifiers != held {
                events.push(Event::ModifiersChanged(modifiers));
                held = modifiers;
            }
            events.push(press(true));
            if !c.is_control() {
                events.push(Event::Text(c.into()));
            }
            events.push(press(false));
        }
        events
    }

    /// The sheet after `text`, with `at_once` events in every picture.
    fn sheet_after(text: &str, at_once: usize) -> Vec<Option<Value>> {
        let mut session = Session::new();
        session.new_workbook();
        let mut h = egui_kittest::Harness::builder().with_size(egui::vec2(1200.0, 800.0)).build_ui_state(
            |ui, app: &mut SheetApp| {
                let ctx = ui.ctx().clone();
                app.logic(&ctx);
                app.ui(ui);
            },
            SheetApp::new(session, Default::default()),
        );
        h.run_steps(4);
        let events = typed(text);
        let mut left = events.as_slice();
        let mut idle = 0;
        while idle < 30 {
            let (now, later) = left.split_at(at_once.min(left.len()));
            left = later;
            idle += usize::from(now.is_empty());
            let mut raw = std::mem::take(h.input_mut());
            raw.events.extend(now.iter().cloned());
            in_order(h.state(), &h.ctx, &mut raw);
            *h.input_mut() = raw;
            h.step();
        }
        let sheet = h.state().session.active().and_then(|d| d.wb.active()).unwrap();
        ["A1", "A2", "B2", "A3", "A4", "B4", "A5"]
            .map(|a1| sheet.cell(CellRef::parse(a1).unwrap()).map(|c| c.value.clone()))
            .to_vec()
    }

    #[test]
    fn nothing_typed_is_lost() {
        let text = |t: &str| Some(Value::Text(t.into()));
        let number = |n: f64| Some(Value::Number(n));
        let expected = [number(15.0), text("Wr1"), number(45.0), number(4.0), text("Wr2"), number(46.0), None];
        for at_once in (1..20).chain([1000]) {
            assert_eq!(sheet_after("=12+3\nWr1\t45\n=4\nWr2\t46\n", at_once), expected, "{at_once} events at once");
        }
    }
}
