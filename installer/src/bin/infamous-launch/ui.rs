//! The launcher window's contents: where everything sits, how it is painted and what the mouse and
//! keyboard do. Nothing here touches Windows; `win.rs` only shows the picture this module paints and
//! passes input in, and `--screenshot` paints it into a PNG.

use crate::art::*;
use crate::gfx::*;
use crate::model::*;

/// Window size at 100 % scaling.
pub const W: f32 = 960.0;
pub const H: f32 = 640.0;

const ROW_H: f32 = 36.0;
const CTRL_W: f32 = 262.0;
const CTRL_H: f32 = 28.0;

#[derive(Clone, Copy, Default, Debug, PartialEq)]
pub struct R {
    pub x: f32,
    pub y: f32,
    pub w: f32,
    pub h: f32,
}

impl R {
    const fn new(x: f32, y: f32, w: f32, h: f32) -> R {
        R { x, y, w, h }
    }
    fn has(&self, p: (f32, f32)) -> bool {
        p.0 >= self.x && p.0 < self.x + self.w && p.1 >= self.y && p.1 < self.y + self.h
    }
    fn r(&self) -> f32 {
        self.x + self.w
    }
    fn b(&self) -> f32 {
        self.y + self.h
    }
}

/// What is under the mouse.
#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Hit {
    None,
    Min,
    Close,
    Link,
    /// One choice of a side-by-side row: (row, choice).
    Cell(usize, usize),
    /// The closed box of a list row.
    Field(usize),
    /// Somewhere else on a row (shows its description).
    Row(usize),
    /// A choice in the open list.
    Item(usize),
    /// Inside the open list, not on a choice.
    PopBg,
    Restore,
    Save,
    Play,
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Focus {
    Row(usize),
    Restore,
    Save,
    Play,
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Key {
    Tab,
    BackTab,
    Left,
    Right,
    Up,
    Down,
    Enter,
    Space,
    Esc,
    Home,
    End,
}

/// What the window has to do after an input event.
#[derive(Debug, PartialEq)]
pub enum Act {
    None,
    /// Play succeeded (settings saved, game started, or `--settings-only`): close with success.
    Played,
    Close,
    Minimize,
    OpenLink,
    Fail(String),
}

struct Slot {
    row: &'static Row,
    /// false: shown greyed out, cannot be changed (frame generation missing from this build)
    live: bool,
    area: R,
    ctrl: R,
    cells: Vec<R>,
}

struct Lay {
    panels: [(R, &'static str); 3],
    slots: Vec<Slot>,
    preview: R,
    hint: R,
    restore: R,
    save: R,
    play: R,
    min: R,
    close: R,
    link: R,
}

enum Entry {
    Head(String),
    Item(usize),
}

struct Pop {
    r: R,
    entries: Vec<(Entry, R)>,
    /// choices column by column, top to bottom (keyboard order)
    cols: Vec<Vec<usize>>,
}

struct Open {
    slot: usize,
    hot: usize,
}

/// A flash of lightning over the city: started at `t0`, an extra bolt at `x`.
struct Flash {
    t0: u64,
    seed: u64,
    x: f32,
}

pub struct Ui {
    pub state: State,
    fonts: Fonts,
    scale: f32,
    /// Size of the monitor the window is on, if known (for "Native" and the monitor badge).
    pub monitor: Option<(u32, u32)>,
    /// The parts that never change (picture, panels), painted once per scale; and the same with the storm lit up.
    base: Option<Canvas>,
    lit: Option<Canvas>,
    /// The lit version is painted on another thread (it is only needed for the first flash).
    lit_job: Option<std::sync::mpsc::Receiver<Canvas>>,
    frame: Canvas,
    dirty: bool,
    /// The last frame without the Play button's sparks, kept while they run so that a new set of
    /// sparks does not repaint the whole window.
    still: Option<Canvas>,
    /// Which set of sparks the frame shows, and whether the next set is due.
    spark_step: u64,
    spark_due: bool,
    mouse: Option<(f32, f32)>,
    hover: Hit,
    pressed: Hit,
    focus: Focus,
    /// Show the focus marker (only once the keyboard has been used).
    keys: bool,
    open: Option<Open>,
    now: u64,
    flash: Option<Flash>,
    next_flash: u64,
    rng: Rng,
    /// Lightning flicker and the Play button's sparks; off for screenshots.
    pub animate: bool,
}

/// How long one set of sparks on the Play button stays (milliseconds).
const SPARK_MS: u64 = 70;
/// How far the Play button leans.
const PLAY_LEAN: f32 = 13.0;

fn px(scale: f32, v: f32) -> u32 {
    (v * scale).round().max(1.0) as u32
}

/// Parse "3440x1440".
pub fn parse_res(v: &str) -> Option<(u32, u32)> {
    let (a, b) = v.split_once('x')?;
    Some((a.trim().parse().ok()?, b.trim().parse().ok()?))
}

/// Name of a screen shape: "16:9", "21:9", ...
pub fn aspect_name(w: u32, h: u32) -> &'static str {
    let a = w as f32 / h.max(1) as f32;
    const KNOWN: &[(f32, &str)] = &[
        (1.25, "5:4"),
        (1.333, "4:3"),
        (1.5, "3:2"),
        (1.6, "16:10"),
        (1.778, "16:9"),
        (2.37, "21:9"),
        (3.556, "32:9"),
    ];
    KNOWN
        .iter()
        .min_by(|x, y| (x.0 - a).abs().total_cmp(&(y.0 - a).abs()))
        .map(|k| k.1)
        .unwrap_or("16:9")
}

pub fn is_ultrawide(w: u32, h: u32) -> bool {
    w as f32 / h.max(1) as f32 > 1.9
}

fn res_text(w: u32, h: u32) -> String {
    format!("{w} \u{d7} {h}")
}

impl Ui {
    pub fn new(state: State, scale: f32) -> Ui {
        let scale = scale.clamp(0.5, 4.0);
        Ui {
            state,
            fonts: Fonts::load(),
            scale,
            monitor: None,
            base: None,
            lit: None,
            lit_job: None,
            frame: Canvas::new(px(scale, W), px(scale, H), scale),
            still: None,
            spark_step: 0,
            spark_due: false,
            dirty: true,
            mouse: None,
            hover: Hit::None,
            pressed: Hit::None,
            focus: Focus::Play,
            keys: false,
            open: None,
            now: 0,
            flash: None,
            next_flash: 1400,
            rng: Rng::new(0x1F),
            animate: true,
        }
    }

    pub fn scale(&self) -> f32 {
        self.scale
    }

    /// Size of the picture in device pixels.
    pub fn size(&self) -> (u32, u32) {
        (self.frame.w(), self.frame.h())
    }

    pub fn set_scale(&mut self, scale: f32) {
        let scale = scale.clamp(0.5, 4.0);
        if (scale - self.scale).abs() < 0.001 {
            return;
        }
        self.scale = scale;
        self.base = None;
        self.lit = None;
        self.still = None;
        self.lit_job = None;
        self.frame = Canvas::new(px(scale, W), px(scale, H), scale);
        self.dirty = true;
    }

    pub fn set_monitor(&mut self, m: Option<(u32, u32)>) {
        if self.monitor != m {
            self.monitor = m;
            self.dirty = true;
        }
    }

    pub fn set_features(&mut self, f: Features) {
        self.state.set_features(f);
        self.open = None;
        self.dirty = true;
    }

    /// True when the picture has to be painted again.
    pub fn needs_paint(&self) -> bool {
        self.dirty || self.spark_due
    }

    /// Sparks crawl over the Play button while it is pointed at.
    fn sparks_on(&self) -> bool {
        self.animate
            && self.hover == Hit::Play
            && self.open.is_none()
            && (self.pressed == Hit::None || self.pressed == Hit::Play)
    }

    // ---- the settings as the window sees them ---------------------------------------------------

    /// The size the game will draw at with the current choice (Native: the monitor's).
    fn chosen_res(&self) -> Option<(u32, u32)> {
        let r = &DISPLAY[1];
        let v = r.vals[self.state.get(r)];
        if v == "native" {
            self.monitor
        } else {
            parse_res(v)
        }
    }

    fn ultrawide(&self) -> bool {
        self.chosen_res()
            .map(|(w, h)| is_ultrawide(w, h))
            .unwrap_or(false)
    }

    /// Can this row be changed right now? Not when the build lacks the feature, and HUD Layout
    /// only on an ultrawide picture.
    fn usable(&self, sl: &Slot) -> bool {
        sl.live && (sl.row.key != "UW_HUD" || self.ultrawide())
    }

    fn cell_names(row: &'static Row) -> &'static [&'static str] {
        if row.short.is_empty() {
            row.names
        } else {
            row.short
        }
    }

    // ---- layout ---------------------------------------------------------------------------------

    fn lay(&self) -> Lay {
        let left = R::new(20.0, 224.0, 452.0, 326.0);
        let gfx = R::new(488.0, 224.0, 452.0, 176.0);
        let ctl = R::new(488.0, 416.0, 452.0, 134.0);
        let groups = self.state.groups();
        let mut slots = Vec::new();
        let mut add = |panel: &R, i: usize, row: &'static Row, live: bool| {
            let area = R::new(
                panel.x + 6.0,
                panel.y + 17.0 + i as f32 * ROW_H,
                panel.w - 12.0,
                ROW_H,
            );
            let ctrl = R::new(
                panel.r() - 16.0 - CTRL_W,
                area.y + (ROW_H - CTRL_H) / 2.0,
                CTRL_W,
                CTRL_H,
            );
            let mut cells = Vec::new();
            if row.kind == Kind::Buttons {
                // widths follow the words, so short and long choices both fit
                let names = Self::cell_names(row);
                let tw: Vec<f32> = names
                    .iter()
                    .map(|n| self.fonts.label.width(13.5, n, 0.0))
                    .collect();
                let pad = ((CTRL_W - tw.iter().sum::<f32>()) / names.len() as f32).max(8.0);
                let total: f32 = tw.iter().map(|t| t + pad).sum();
                let mut x = ctrl.x;
                for t in &tw {
                    let w = (t + pad) * CTRL_W / total;
                    cells.push(R::new(x, ctrl.y, w, CTRL_H));
                    x += w;
                }
            }
            slots.push(Slot {
                row,
                live,
                area,
                ctrl,
                cells,
            });
        };
        for (i, r) in groups[0].iter().enumerate() {
            add(&left, i, r, true);
        }
        let mut gi = 0;
        if !groups[1].iter().any(|r| r.key == "FRAME_GEN") {
            add(&gfx, gi, &FRAME_GEN_NONE, false);
            gi += 1;
        }
        for r in groups[1].iter() {
            add(&gfx, gi, r, true);
            gi += 1;
        }
        for (i, r) in groups[2].iter().chain(groups[3].iter()).enumerate() {
            add(&ctl, i, r, true);
        }
        let link_w = self.fonts.body.width(12.5, REPO_TEXT, 0.2) + 20.0;
        Lay {
            panels: [
                (left, "DISPLAY"),
                (gfx, "GRAPHICS"),
                (ctl, "CONTROLS & LANGUAGE"),
            ],
            slots,
            preview: R::new(
                left.x + 18.0,
                left.y + 17.0 + 5.0 * ROW_H + 8.0,
                left.w - 36.0,
                112.0,
            ),
            hint: R::new(24.0, 564.0, 430.0, 70.0),
            restore: R::new(474.0, 580.0, 150.0, 32.0),
            save: R::new(636.0, 576.0, 104.0, 40.0),
            play: R::new(758.0, 569.0, 176.0, 52.0),
            min: R::new(W - 84.0, 0.0, 42.0, 30.0),
            close: R::new(W - 42.0, 0.0, 42.0, 30.0),
            link: R::new(W - 14.0 - link_w, HERO_H - 26.0, link_w, 20.0),
        }
    }

    /// The choices of a list row, in the columns they are shown in.
    fn pop_columns(&self, row: &'static Row) -> Vec<Vec<Entry>> {
        if row.key == "RESOLUTION" {
            let mut a = vec![
                Entry::Head("MATCH MY MONITOR".into()),
                Entry::Item(10),
                Entry::Head("16:9 WIDESCREEN".into()),
            ];
            a.extend((0..5).map(Entry::Item));
            let mut b = vec![Entry::Head("21:9 ULTRAWIDE".into())];
            b.extend((5..9).map(Entry::Item));
            b.push(Entry::Head("32:9 SUPER ULTRAWIDE".into()));
            b.push(Entry::Item(9));
            return vec![a, b];
        }
        let n = row.vals.len();
        if n > 8 {
            let half = n.div_ceil(2);
            vec![
                (0..half).map(Entry::Item).collect(),
                (half..n).map(Entry::Item).collect(),
            ]
        } else {
            vec![(0..n).map(Entry::Item).collect()]
        }
    }

    fn pop(&self, lay: &Lay, slot: usize) -> Pop {
        let sl = &lay.slots[slot];
        let cols = self.pop_columns(sl.row);
        let col_w = if sl.row.key == "RESOLUTION" {
            204.0
        } else {
            152.0
        };
        let (item_h, head_h, pad) = (27.0, 25.0, 6.0);
        let col_h = |c: &Vec<Entry>| -> f32 {
            c.iter()
                .map(|e| match e {
                    Entry::Head(_) => head_h,
                    Entry::Item(_) => item_h,
                })
                .sum()
        };
        let h = cols.iter().map(col_h).fold(0.0, f32::max) + pad * 2.0;
        let w = (col_w * cols.len() as f32 + pad * 2.0).max(sl.ctrl.w);
        let x = (sl.ctrl.r() - w).clamp(8.0, W - 8.0 - w);
        let below = sl.ctrl.b() + 5.0;
        let y = if below + h <= H - 8.0 {
            below
        } else {
            sl.ctrl.y - 5.0 - h
        };
        let mut entries = Vec::new();
        let mut order = Vec::new();
        let cw = (w - pad * 2.0) / cols.len() as f32;
        for (ci, col) in cols.into_iter().enumerate() {
            let mut cy = y + pad;
            let mut items = Vec::new();
            for e in col {
                let eh = match e {
                    Entry::Head(_) => head_h,
                    Entry::Item(_) => item_h,
                };
                if let Entry::Item(i) = e {
                    items.push(i);
                }
                entries.push((e, R::new(x + pad + ci as f32 * cw, cy, cw, eh)));
                cy += eh;
            }
            order.push(items);
        }
        Pop {
            r: R::new(x, y, w, h),
            entries,
            cols: order,
        }
    }

    fn hit(&self, p: (f32, f32)) -> Hit {
        let lay = self.lay();
        if let Some(o) = &self.open {
            let pop = self.pop(&lay, o.slot);
            if pop.r.has(p) {
                for (e, r) in &pop.entries {
                    if let (Entry::Item(i), true) = (e, r.has(p)) {
                        return Hit::Item(*i);
                    }
                }
                return Hit::PopBg;
            }
            if lay.slots[o.slot].ctrl.has(p) {
                return Hit::Field(o.slot);
            }
            return Hit::None;
        }
        if lay.close.has(p) {
            return Hit::Close;
        }
        if lay.min.has(p) {
            return Hit::Min;
        }
        if lay.link.has(p) {
            return Hit::Link;
        }
        if lay.play.has(p) {
            return Hit::Play;
        }
        if lay.save.has(p) {
            return Hit::Save;
        }
        if lay.restore.has(p) {
            return Hit::Restore;
        }
        for (i, sl) in lay.slots.iter().enumerate() {
            if !sl.area.has(p) {
                continue;
            }
            if self.usable(sl) {
                if sl.row.kind == Kind::List && sl.ctrl.has(p) {
                    return Hit::Field(i);
                }
                for (k, c) in sl.cells.iter().enumerate() {
                    if c.has(p) {
                        return Hit::Cell(i, k);
                    }
                }
            }
            return Hit::Row(i);
        }
        Hit::None
    }

    /// True where dragging moves the window (the picture at the top, away from its buttons).
    pub fn is_drag_area(&self, x: f32, y: f32) -> bool {
        self.open.is_none() && y < HERO_H && self.hit((x, y)) == Hit::None
    }

    /// True where the mouse pointer should be a hand.
    pub fn is_link(&self, x: f32, y: f32) -> bool {
        self.hit((x, y)) == Hit::Link
    }

    // ---- input ----------------------------------------------------------------------------------

    fn set_hover(&mut self, h: Hit) {
        if h != self.hover {
            self.hover = h;
            self.dirty = true;
        }
    }

    pub fn mouse_move(&mut self, x: f32, y: f32) {
        self.mouse = Some((x, y));
        let h = self.hit((x, y));
        if let (Hit::Item(i), Some(o)) = (h, self.open.as_mut()) {
            if o.hot != i {
                o.hot = i;
                self.dirty = true;
            }
        }
        self.set_hover(h);
    }

    pub fn mouse_leave(&mut self) {
        self.mouse = None;
        self.set_hover(Hit::None);
        if self.pressed != Hit::None {
            self.pressed = Hit::None;
            self.dirty = true;
        }
    }

    fn set_value(&mut self, slot: usize, val: usize) {
        let lay = self.lay();
        if let Some(sl) = lay.slots.get(slot) {
            if self.usable(sl) && val < sl.row.vals.len() {
                self.state.cur.insert(sl.row.key, val);
                self.dirty = true;
            }
        }
    }

    fn toggle_list(&mut self, slot: usize) {
        self.dirty = true;
        if self.open.as_ref().map(|o| o.slot) == Some(slot) {
            self.open = None;
            return;
        }
        let lay = self.lay();
        if let Some(sl) = lay.slots.get(slot) {
            self.open = Some(Open {
                slot,
                hot: self.state.get(sl.row),
            });
        }
    }

    pub fn mouse_down(&mut self, x: f32, y: f32) -> Act {
        self.mouse = Some((x, y));
        let h = self.hit((x, y));
        self.hover = h;
        self.pressed = h;
        self.keys = false;
        self.dirty = true;
        match h {
            Hit::Cell(s, v) => {
                self.focus = Focus::Row(s);
                self.set_value(s, v);
            }
            Hit::Field(s) => {
                self.focus = Focus::Row(s);
                self.toggle_list(s);
            }
            Hit::Item(v) => {
                if let Some(o) = self.open.take() {
                    self.set_value(o.slot, v);
                }
                self.hover = self.hit((x, y));
            }
            Hit::PopBg => {}
            Hit::Row(s) if self.open.is_none() => {
                if self.usable(&self.lay().slots[s]) {
                    self.focus = Focus::Row(s);
                }
            }
            _ => {
                if self.open.take().is_some() {
                    // a click outside the list only closes it
                    self.pressed = Hit::None;
                    self.hover = self.hit((x, y));
                }
            }
        }
        Act::None
    }

    pub fn mouse_up(&mut self, x: f32, y: f32) -> Act {
        self.mouse = Some((x, y));
        let h = self.hit((x, y));
        let was = std::mem::replace(&mut self.pressed, Hit::None);
        self.hover = h;
        self.dirty = true;
        if h != was {
            return Act::None;
        }
        match h {
            Hit::Close => Act::Close,
            Hit::Min => Act::Minimize,
            Hit::Link => Act::OpenLink,
            Hit::Play => self.play(),
            Hit::Save => self.save(),
            Hit::Restore => {
                self.restore();
                Act::None
            }
            _ => Act::None,
        }
    }

    fn play(&mut self) -> Act {
        match self.state.play() {
            Ok(()) => Act::Played,
            Err(e) => Act::Fail(e),
        }
    }

    fn save(&mut self) -> Act {
        self.dirty = true;
        match self.state.save() {
            Ok(()) => Act::None,
            Err(e) => Act::Fail(e),
        }
    }

    fn restore(&mut self) {
        self.state.restore_defaults();
        self.dirty = true;
    }

    fn focus_order(&self, lay: &Lay) -> Vec<Focus> {
        let mut v: Vec<Focus> = lay
            .slots
            .iter()
            .enumerate()
            .filter(|(_, s)| self.usable(s))
            .map(|(i, _)| Focus::Row(i))
            .collect();
        v.push(Focus::Restore);
        if self.state.dirty() {
            v.push(Focus::Save);
        }
        v.push(Focus::Play);
        v
    }

    fn move_focus(&mut self, d: i32) {
        let lay = self.lay();
        let order = self.focus_order(&lay);
        let n = order.len() as i32;
        let at = order
            .iter()
            .position(|f| *f == self.focus)
            .map(|i| i as i32);
        let next = match at {
            Some(i) => (i + d).rem_euclid(n),
            None => {
                if d > 0 {
                    0
                } else {
                    n - 1
                }
            }
        };
        self.focus = order[next as usize];
    }

    pub fn key(&mut self, k: Key) -> Act {
        self.dirty = true;
        let lay = self.lay();
        // the open list takes the keys
        if let Some(o) = &self.open {
            let pop = self.pop(&lay, o.slot);
            let (slot, hot) = (o.slot, o.hot);
            let flat: Vec<usize> = pop.cols.iter().flatten().copied().collect();
            let at = flat.iter().position(|v| *v == hot).unwrap_or(0);
            let (ci, ri) = pop
                .cols
                .iter()
                .enumerate()
                .find_map(|(c, items)| items.iter().position(|v| *v == hot).map(|r| (c, r)))
                .unwrap_or((0, 0));
            let side = |c: usize| -> usize {
                let col = &pop.cols[c];
                col[ri.min(col.len() - 1)]
            };
            let new_hot = match k {
                Key::Up => flat[at.saturating_sub(1)],
                Key::Down => flat[(at + 1).min(flat.len() - 1)],
                Key::Left if ci > 0 => side(ci - 1),
                Key::Right if ci + 1 < pop.cols.len() => side(ci + 1),
                Key::Home => flat[0],
                Key::End => flat[flat.len() - 1],
                Key::Enter | Key::Space => {
                    self.open = None;
                    self.set_value(slot, hot);
                    return Act::None;
                }
                Key::Esc | Key::Tab | Key::BackTab => {
                    self.open = None;
                    return Act::None;
                }
                _ => hot,
            };
            if let Some(o) = self.open.as_mut() {
                o.hot = new_hot;
            }
            return Act::None;
        }
        if k != Key::Enter && k != Key::Esc {
            self.keys = true;
        }
        match k {
            Key::Esc => return Act::Close,
            Key::Tab | Key::Down => self.move_focus(1),
            Key::BackTab | Key::Up => self.move_focus(-1),
            Key::Left | Key::Right | Key::Home | Key::End => {
                if let Focus::Row(s) = self.focus {
                    if let Some(sl) = lay.slots.get(s) {
                        let n = sl.row.vals.len();
                        let cur = self.state.get(sl.row);
                        // lists step through their choices in the order they are shown
                        let order: Vec<usize> = if sl.row.kind == Kind::List {
                            self.pop(&lay, s).cols.into_iter().flatten().collect()
                        } else {
                            (0..n).collect()
                        };
                        let at = order.iter().position(|v| *v == cur).unwrap_or(0);
                        let to = match k {
                            Key::Left => at.saturating_sub(1),
                            Key::Right => (at + 1).min(order.len() - 1),
                            Key::Home => 0,
                            _ => order.len() - 1,
                        };
                        self.set_value(s, order[to]);
                    }
                } else {
                    // on the buttons, left / right walk along them
                    self.move_focus(if k == Key::Left || k == Key::Home {
                        -1
                    } else {
                        1
                    });
                }
            }
            Key::Space | Key::Enter => match self.focus {
                Focus::Row(s)
                    if lay.slots.get(s).map(|sl| sl.row.kind) == Some(Kind::List)
                        && (k == Key::Space || self.keys) =>
                {
                    self.keys = true;
                    self.toggle_list(s);
                }
                Focus::Restore if self.keys => self.restore(),
                Focus::Save if self.keys => {
                    let a = self.save();
                    self.focus = Focus::Play;
                    return a;
                }
                // with the focus mark on a setting, Enter and Space leave it alone
                Focus::Row(_) if self.keys => {}
                // otherwise Enter (and Space on Play) starts the game, like a default button
                _ if k == Key::Enter || self.focus == Focus::Play => return self.play(),
                _ => {}
            },
        }
        Act::None
    }

    /// Advance the clock (milliseconds since the window opened).
    pub fn tick(&mut self, now: u64) {
        self.now = now;
        if !self.animate {
            return;
        }
        if let Some(c) = self.lit_job.as_ref().and_then(|j| j.try_recv().ok()) {
            self.lit = Some(c);
            self.lit_job = None;
        }
        if let Some(f) = &self.flash {
            self.dirty = true;
            if now.saturating_sub(f.t0) > 520 {
                self.flash = None;
                self.next_flash = now + 4200 + (self.rng.f() * 6500.0) as u64;
            }
        } else if now >= self.next_flash && self.lit.is_some() {
            self.flash = Some(Flash {
                t0: now,
                seed: self.rng.next() as u64,
                x: self.rng.range(450.0, 930.0),
            });
            self.dirty = true;
        }
        if self.sparks_on() && now / SPARK_MS != self.spark_step {
            self.spark_due = true;
        }
    }

    /// Show a lightning flash as it looks `age` milliseconds in (screenshots).
    pub fn show_flash(&mut self, age: u64) {
        self.now = self.now.max(age);
        self.flash = Some(Flash {
            t0: self.now - age,
            seed: 12,
            x: 840.0,
        });
        self.dirty = true;
    }

    /// How bright the flash is right now (0..1).
    fn flash_k(&self) -> f32 {
        let Some(f) = &self.flash else { return 0.0 };
        let t = self.now.saturating_sub(f.t0) as f32;
        // two quick pulses, then an afterglow
        let pulse = |a: f32, b: f32, peak: f32| {
            if t < a || t > b {
                0.0
            } else {
                let u = (t - a) / (b - a);
                peak * (1.0 - u) * (1.0 - u)
            }
        };
        (pulse(0.0, 110.0, 1.0) + pulse(120.0, 520.0, 0.8)).min(1.0)
    }

    // ---- painting -------------------------------------------------------------------------------

    fn paint_static(&self) -> Canvas {
        let mut c = Canvas::new(px(self.scale, W), px(self.scale, H), self.scale);
        hero(&mut c, &self.fonts, W, 0.0);
        backdrop(&mut c, W, H);
        hero_edge(&mut c, W);
        for (r, name) in self.lay().panels {
            panel(&mut c, &self.fonts, r.x, r.y, r.w, r.h, name);
        }
        // outer edge of the window
        c.frame(0.0, 0.0, W, H, 1.0, rgb(0x1B2B3E));
        c
    }

    /// The picture at the top with the storm lit up (only those rows of the canvas are painted).
    fn paint_lit(scale: f32) -> Canvas {
        let mut c = Canvas::new(px(scale, W), px(scale, HERO_H), scale);
        hero(&mut c, &Fonts::load(), W, 1.0);
        c
    }

    /// Paint the window. Returns the picture: RGBA, `size()` pixels.
    pub fn paint(&mut self) -> &[u8] {
        if self.base.is_none() {
            self.base = Some(self.paint_static());
            if self.animate && self.lit.is_none() {
                let (tx, rx) = std::sync::mpsc::channel();
                let scale = self.scale;
                std::thread::spawn(move || {
                    let _ = tx.send(Self::paint_lit(scale));
                });
                self.lit_job = Some(rx);
            }
        }
        let k = self.flash_k();
        if k > 0.0 && self.lit.is_none() {
            // only when a flash is asked for before the background job is done (screenshots)
            self.lit = Some(Self::paint_lit(self.scale));
        }
        let mut c = std::mem::replace(&mut self.frame, Canvas::new(1, 1, self.scale));
        let sparks = self.sparks_on();
        if let (false, true, Some(still)) = (self.dirty, sparks, &self.still) {
            // only the sparks moved: everything under them is as it was
            c.copy_from(still);
            self.paint_sparks(&mut c);
            self.frame = c;
            self.spark_step = self.now / SPARK_MS;
            self.spark_due = false;
            return self.frame.pm.data();
        }
        c.copy_from(self.base.as_ref().unwrap());
        if let (true, Some(lit)) = (k > 0.0, &self.lit) {
            // the lit version only differs in the picture at the top
            let n = lit.pm.data().len().min(c.pm.data().len());
            let kk = (k * 256.0) as i32;
            let (dst, src) = (c.pm.data_mut(), lit.pm.data());
            for i in 0..n {
                let (a, b) = (dst[i] as i32, src[i] as i32);
                dst[i] = (a + ((b - a) * kk >> 8)) as u8;
            }
            if let Some(f) = &self.flash {
                let mut r = Rng::new(f.seed);
                let top = (f.x + r.range(-30.0, 30.0), -4.0);
                let end = (f.x + r.range(-50.0, 50.0), r.range(40.0, 84.0));
                let pts = jagged(&mut r, top, end, 0.17, 4);
                draw_bolt(&mut c, &pts, 3.2, 0.8, k);
            }
        }
        let lay = self.lay();
        self.paint_chrome(&mut c, &lay);
        for (i, sl) in lay.slots.iter().enumerate() {
            self.paint_row(&mut c, i, sl);
        }
        self.paint_preview(&mut c, &lay);
        self.paint_hint(&mut c, &lay);
        self.paint_buttons(&mut c, &lay);
        if let Some(o) = &self.open {
            let pop = self.pop(&lay, o.slot);
            self.paint_pop(&mut c, &lay.slots[o.slot], &pop, o.hot);
        }
        if sparks {
            match &mut self.still {
                Some(still) => still.copy_from(&c),
                None => {
                    let mut still = Canvas::new(c.pm.width(), c.pm.height(), self.scale);
                    still.copy_from(&c);
                    self.still = Some(still);
                }
            }
            self.paint_sparks(&mut c);
            self.spark_step = self.now / SPARK_MS;
        } else {
            self.still = None;
        }
        self.frame = c;
        self.dirty = false;
        self.spark_due = false;
        self.frame.pm.data()
    }

    /// Window buttons and the link on the picture.
    fn paint_chrome(&self, c: &mut Canvas, lay: &Lay) {
        let hot = |h: Hit| self.hover == h && (self.pressed == Hit::None || self.pressed == h);
        // minimise
        let m = lay.min;
        if hot(Hit::Min) {
            c.rect(m.x, m.y, m.w, m.h, rgb(0xFFFFFF).a(0.14));
        }
        let (cx, cy) = (m.x + m.w / 2.0, m.y + m.h / 2.0);
        // a dark line under a light one, so it shows on the bright parts of the sky too
        c.rect(cx - 6.5, cy + 2.0, 13.0, 4.0, INK.a(0.5));
        c.rect(
            cx - 5.5,
            cy + 3.0,
            11.0,
            2.0,
            TEXT.a(if hot(Hit::Min) { 1.0 } else { 0.9 }),
        );
        // close
        let m = lay.close;
        if hot(Hit::Close) {
            c.rect(m.x, m.y, m.w, m.h, RED);
        }
        let (cx, cy) = (m.x + m.w / 2.0, m.y + m.h / 2.0);
        let col = TEXT.a(if hot(Hit::Close) { 1.0 } else { 0.9 });
        let cross = [
            polyline(&[(cx - 5.0, cy - 5.0), (cx + 5.0, cy + 5.0)]),
            polyline(&[(cx + 5.0, cy - 5.0), (cx - 5.0, cy + 5.0)]),
        ];
        if !hot(Hit::Close) {
            for l in &cross {
                c.stroke(l, 3.6, INK.a(0.5));
            }
        }
        for l in &cross {
            c.stroke(l, 1.6, col);
        }
        // link
        let l = lay.link;
        let on = hot(Hit::Link);
        let col = if on { BLUE_HI } else { rgb(0x86A9C8) };
        let tw = self.fonts.body.width(12.5, REPO_TEXT, 0.2);
        let tx = l.r() - 10.0 - tw;
        c.rect(l.x, l.y, l.w, l.h, INK.a(0.55));
        c.text_tracked(&self.fonts.body, 12.5, tx, l.y + 14.0, REPO_TEXT, col, 0.2);
        if on {
            c.rect(tx, l.y + 16.0, tw, 1.0, col);
        }
    }

    fn row_hot(&self, i: usize) -> bool {
        if self.open.is_some() {
            return false;
        }
        matches!(self.hover, Hit::Row(r) | Hit::Cell(r, _) | Hit::Field(r) if r == i)
    }

    fn paint_row(&self, c: &mut Canvas, i: usize, sl: &Slot) {
        let f = &self.fonts;
        let focused = self.keys && self.focus == Focus::Row(i);
        let hot = self.row_hot(i);
        let open = self.open.as_ref().map(|o| o.slot) == Some(i);
        // HUD Layout only does something on an ultrawide picture
        let idle = !self.usable(sl);
        let a = sl.area;
        if hot || focused || open {
            c.fill_grad(
                &cham(a.x, a.y + 1.0, a.w, a.h - 2.0, 6.0, 2 | 8),
                (a.x, 0.0),
                (a.r(), 0.0),
                BLUE.a(0.13),
                BLUE.a(0.03),
            );
            c.rect(a.x, a.y + 5.0, 2.5, a.h - 10.0, BLUE);
        }
        let label_col = if idle {
            DIM
        } else if hot || focused {
            rgb(0xFFFFFF)
        } else {
            TEXT
        };
        c.text_in(
            &f.label,
            15.5,
            a.x + 14.0,
            a.y,
            160.0,
            a.h,
            Align::Left,
            sl.row.label,
            label_col,
            0.1,
        );

        let r = sl.ctrl;
        let edge = if focused || open {
            BLUE_HI
        } else if hot {
            rgb(0x35506E)
        } else {
            LINE
        };
        let track = cham(r.x, r.y, r.w, r.h, 5.0, 1 | 4);
        c.fill(&track, TRACK);
        let cur = self.state.get(sl.row);
        if sl.row.kind == Kind::Buttons {
            let names = Self::cell_names(sl.row);
            for (k, cell) in sl.cells.iter().enumerate() {
                let sel = sl.live && k == cur;
                let over_cell = self.hover == Hit::Cell(i, k) && self.open.is_none();
                let first = k == 0;
                let last = k + 1 == sl.cells.len();
                let which = if first { 1 } else { 0 } | if last { 4 } else { 0 };
                if sel {
                    let shape = cham(
                        cell.x + 1.5,
                        cell.y + 1.5,
                        cell.w - 3.0,
                        cell.h - 3.0,
                        4.0,
                        which,
                    );
                    if idle {
                        c.fill(&shape, rgb(0x2A3B50));
                    } else {
                        c.glow(&shape, None, 5.0, BLUE, 0.35);
                        c.fill_grad(
                            &shape,
                            (0.0, cell.y),
                            (0.0, cell.b()),
                            rgb(0x5CC2FF),
                            rgb(0x1E8FEA),
                        );
                        // top light line
                        c.rect(
                            cell.x + 5.0,
                            cell.y + 2.0,
                            cell.w - 10.0,
                            1.0,
                            rgb(0xFFFFFF).a(0.35),
                        );
                    }
                } else if over_cell {
                    let shape = cham(
                        cell.x + 1.5,
                        cell.y + 1.5,
                        cell.w - 3.0,
                        cell.h - 3.0,
                        4.0,
                        which,
                    );
                    c.fill(&shape, rgb(0x14263A));
                }
                if !first && !sel && k != cur + 1 {
                    c.rect(cell.x, cell.y + 7.0, 1.0, cell.h - 14.0, LINE);
                }
                let col = if !sl.live {
                    DIM
                } else if sel {
                    if idle {
                        rgb(0xC7D3E0)
                    } else {
                        rgb(0x03101D)
                    }
                } else if over_cell {
                    rgb(0xE8F5FF)
                } else if idle {
                    DIM
                } else {
                    rgb(0xA3B3C6)
                };
                c.text_in(
                    &f.label,
                    13.5,
                    cell.x,
                    cell.y,
                    cell.w,
                    cell.h,
                    Align::Center,
                    names[k],
                    col,
                    0.0,
                );
            }
        } else {
            // closed list: current choice + arrow
            let (main, side) = self.choice_text(sl.row, cur);
            let tx = r.x + 12.0;
            let base = r.y + (r.h + f.label.cap_h(14.5)) / 2.0;
            let wd = c.text(
                &f.label,
                14.5,
                tx,
                base,
                &main,
                if hot || open { rgb(0xFFFFFF) } else { TEXT },
            );
            if !side.is_empty() {
                c.text_tracked(&f.head, 12.5, tx + wd + 9.0, base - 0.5, &side, BLUE, 1.0);
            }
            let (ax, ay) = (r.r() - 19.0, r.y + r.h / 2.0);
            let arrow = if open {
                poly(&[(ax - 5.0, ay + 2.5), (ax, ay - 3.0), (ax + 5.0, ay + 2.5)])
            } else {
                poly(&[(ax - 5.0, ay - 2.5), (ax, ay + 3.0), (ax + 5.0, ay - 2.5)])
            };
            c.rect(r.r() - 36.0, r.y + 6.0, 1.0, r.h - 12.0, LINE);
            c.fill(&arrow, if hot || open { BLUE_HI } else { BLUE });
        }
        c.stroke(&track, if focused || open { 1.6 } else { 1.0 }, edge);
    }

    /// Words for a list choice: (main text, small tag after it).
    fn choice_text(&self, row: &'static Row, i: usize) -> (String, String) {
        if row.key != "RESOLUTION" {
            return (row.names[i].to_string(), String::new());
        }
        let v = row.vals[i];
        if v == "native" {
            return match self.monitor {
                Some((w, h)) => ("Native".into(), res_text(w, h)),
                None => ("Native".into(), "YOUR MONITOR".into()),
            };
        }
        match parse_res(v) {
            Some((w, h)) => (res_text(w, h), aspect_name(w, h).to_string()),
            None => (row.names[i].to_string(), String::new()),
        }
    }

    fn paint_pop(&self, c: &mut Canvas, sl: &Slot, pop: &Pop, hot: usize) {
        let f = &self.fonts;
        let r = pop.r;
        let shape = cham(r.x, r.y, r.w, r.h, 9.0, 2 | 8);
        c.shadow(&shape, 14.0, 0.0, 6.0, 0.8);
        c.fill(
            &cham(r.x + 4.0, r.y + 4.0, r.w, r.h, 9.0, 2 | 8),
            INK.a(0.8),
        );
        c.fill_grad(
            &shape,
            (0.0, r.y),
            (0.0, r.b()),
            rgb(0x101925),
            rgb(0x0A1018),
        );
        c.stroke(&shape, 1.6, BLUE);
        let cur = self.state.get(sl.row);
        for (e, er) in &pop.entries {
            match e {
                Entry::Head(t) => {
                    c.text_tracked(
                        &f.head,
                        11.5,
                        er.x + 10.0,
                        er.b() - 7.0,
                        t,
                        rgb(0x6F86A0),
                        1.6,
                    );
                    let tw = f.head.width(11.5, t, 1.6);
                    c.rect(er.x + 16.0 + tw, er.b() - 11.0, er.w - tw - 24.0, 1.0, LINE);
                }
                Entry::Item(i) => {
                    let is_hot = *i == hot;
                    let is_cur = *i == cur;
                    if is_hot {
                        c.fill_grad(
                            &cham(er.x + 2.0, er.y + 1.0, er.w - 4.0, er.h - 2.0, 4.0, 2 | 8),
                            (er.x, 0.0),
                            (er.r(), 0.0),
                            BLUE.a(0.34),
                            BLUE.a(0.12),
                        );
                        c.rect(er.x + 2.0, er.y + 4.0, 2.5, er.h - 8.0, BLUE_HI);
                    }
                    let (main, side) = self.choice_text(sl.row, *i);
                    let col = if is_cur {
                        BLUE_HI
                    } else if is_hot {
                        rgb(0xFFFFFF)
                    } else {
                        TEXT
                    };
                    let base = er.y + (er.h + f.label.cap_h(14.0)) / 2.0;
                    let mut x = er.x + 26.0;
                    if is_cur {
                        c.fill(&bolt_mark(er.x + 10.0, er.y + 6.5, 14.0), BLUE_HI);
                    }
                    x += c.text(&f.label, 14.0, x, base, &main, col);
                    let mut tag = side;
                    if sl.row.key == "RESOLUTION" {
                        let v = sl.row.vals[*i];
                        if v != "native" {
                            // the plain list shows the shape in its headings; tag the monitor's own size instead
                            tag = match (parse_res(v), self.monitor) {
                                (Some(a), Some(m)) if a == m => "YOUR MONITOR".into(),
                                (Some((3840, 2160)), _) => "4K".into(),
                                _ => String::new(),
                            };
                        }
                    }
                    if !tag.is_empty() {
                        let tw = f.head.width(11.0, &tag, 1.2);
                        let (bx, bw) = (x + 8.0, tw + 10.0);
                        if bx + bw <= er.r() - 2.0 {
                            c.fill(&cham(bx, er.y + 6.5, bw, 14.0, 3.0, 2 | 8), BLUE.a(0.2));
                            c.text_tracked(
                                &f.head,
                                11.0,
                                bx + 5.0,
                                er.y + 17.3,
                                &tag,
                                BLUE_HI,
                                1.2,
                            );
                        }
                    }
                }
            }
        }
    }

    /// The little screen that shows the chosen shape and where the HUD goes.
    fn paint_preview(&self, c: &mut Canvas, lay: &Lay) {
        let f = &self.fonts;
        let p = lay.preview;
        c.rect(p.x - 6.0, p.y - 4.0, p.w + 12.0, 1.0, LINE);
        let res = self.chosen_res();
        let (rw, rh) = res.unwrap_or((1920, 1080));
        let asp = (rw as f32 / rh.max(1) as f32).clamp(1.0, 4.0);
        let uw = res.map(|(w, h)| is_ultrawide(w, h)).unwrap_or(false);
        let hud = DISPLAY[2].vals[self.state.get(&DISPLAY[2])];

        // the screen
        let (max_w, max_h) = (196.0, 84.0);
        let (sw, sh) = if asp >= max_w / max_h {
            (max_w, max_w / asp)
        } else {
            (max_h * asp, max_h)
        };
        let (sx, sy) = (
            p.x + 4.0 + (max_w - sw) / 2.0,
            p.y + 8.0 + (max_h - sh) / 2.0,
        );
        c.rect(sx - 3.0, sy - 3.0, sw + 6.0, sh + 6.0, rgb(0x02040A));
        c.frame(sx - 3.0, sy - 3.0, sw + 6.0, sh + 6.0, 1.0, rgb(0x3A4D66));
        // stand
        c.rect(sx + sw / 2.0 - 3.0, sy + sh + 3.0, 6.0, 5.0, rgb(0x2A3A4E));
        c.rect(
            sx + sw / 2.0 - 16.0,
            sy + sh + 8.0,
            32.0,
            2.0,
            rgb(0x3A4D66),
        );
        // picture on it: dusk sky, a few blocks
        c.fill_grad(
            &poly(&[(sx, sy), (sx + sw, sy), (sx + sw, sy + sh), (sx, sy + sh)]),
            (0.0, sy),
            (0.0, sy + sh),
            rgb(0x0A1A2E),
            rgb(0x134A7C),
        );
        let mut rng = Rng::new(42);
        let mut bx = sx;
        while bx < sx + sw {
            let bw = rng.range(5.0, 12.0).min(sx + sw - bx);
            let bh = rng.range(sh * 0.12, sh * 0.5);
            c.rect(bx, sy + sh - bh, bw, bh, rgb(0x050B14));
            bx += bw;
        }
        // the 16:9 middle
        let mid_w = (sh * 16.0 / 9.0).min(sw);
        let mid_x = sx + (sw - mid_w) / 2.0;
        if uw {
            // the extra view at the sides
            for (x0, x1) in [(sx, mid_x), (mid_x + mid_w, sx + sw)] {
                c.rect(x0, sy, x1 - x0, sh, BLUE.a(0.16));
            }
            let dash = |c: &mut Canvas, x: f32| {
                let mut y = sy;
                while y < sy + sh {
                    c.rect(x - 0.5, y, 1.0, 3.0_f32.min(sy + sh - y), BLUE_HI.a(0.8));
                    y += 6.0;
                }
            };
            dash(c, mid_x);
            dash(c, mid_x + mid_w);
        }
        // HUD pieces: meter top left, map top right
        let (hx0, hx1, stretch) = match (uw, hud) {
            (true, "1") => (mid_x, mid_x + mid_w, 1.0),
            (true, "0") => (sx, sx + sw, sw / mid_w),
            _ => (sx, sx + sw, 1.0),
        };
        let hud_col = rgb(0xFFE08A);
        let u = (sh / 84.0).max(0.6);
        let ring = |c: &mut Canvas, cx: f32, cy: f32, r: f32| {
            let e = tiny_skia::PathBuilder::from_oval(
                tiny_skia::Rect::from_xywh(cx - r * stretch, cy - r, 2.0 * r * stretch, 2.0 * r)
                    .unwrap(),
            );
            c.stroke(&e, 1.6 * u, hud_col);
        };
        ring(c, hx0 + (4.0 + 6.0 * stretch) * u, sy + 10.0 * u, 5.5 * u);
        c.rect(
            hx0 + (5.0 + 13.0 * stretch) * u,
            sy + 8.5 * u,
            20.0 * u * stretch,
            3.0 * u,
            hud_col,
        );
        let e = tiny_skia::PathBuilder::from_oval(
            tiny_skia::Rect::from_xywh(
                hx1 - (4.0 + 15.0 * stretch) * u,
                sy + 3.5 * u,
                15.0 * u * stretch,
                15.0 * u,
            )
            .unwrap(),
        );
        c.fill(&e, hud_col.a(0.9));

        // words
        let tx = p.x + 218.0;
        let name = match res {
            Some((w, h)) => res_text(w, h),
            None => "Native".to_string(),
        };
        c.text(&f.label, 18.0, tx, p.y + 22.0, &name, rgb(0xFFFFFF));
        let shape = match res {
            Some((w, h)) => {
                let a = aspect_name(w, h);
                match a {
                    "21:9" => "21:9 ULTRAWIDE".to_string(),
                    "32:9" => "32:9 SUPER ULTRAWIDE".to_string(),
                    "16:9" => "16:9 WIDESCREEN".to_string(),
                    _ => a.to_string(),
                }
            }
            None => "YOUR MONITOR'S OWN SIZE".to_string(),
        };
        c.text_tracked(&f.head, 12.5, tx, p.y + 39.0, &shape, BLUE, 1.5);
        let note = if res.is_none() {
            "The game uses the full size of the screen it starts on."
        } else if !uw {
            "HUD Layout only matters at ultrawide sizes."
        } else {
            match hud {
                "1" => "Wider view of the city. The HUD stays in the middle 16:9 area.",
                "2" => "Wider view of the city. The HUD moves out to the screen edges.",
                _ => "Wider view of the city. The HUD is stretched across the screen.",
            }
        };
        let mut y = p.y + 58.0;
        for line in wrap(&f.body, 13.0, note, p.r() - tx) {
            c.text(&f.body, 13.0, tx, y, &line, rgb(0xA9B6C5));
            y += 16.0;
        }
        if let (Some(m), Some(r)) = (self.monitor, res) {
            let t = if m == r {
                "Matches your monitor.".to_string()
            } else {
                format!("Your monitor: {}", res_text(m.0, m.1))
            };
            c.text(
                &f.body,
                12.5,
                tx,
                p.b() - 6.0,
                &t,
                if m == r { rgb(0x7FD7A2) } else { DIM },
            );
        }
    }

    fn hint_text(&self, lay: &Lay) -> (String, String) {
        let row_hint = |i: usize| -> Option<(String, String)> {
            let sl = lay.slots.get(i)?;
            let mut t = sl.row.hint.to_string();
            if sl.row.key == "UW_HUD" && !self.ultrawide() {
                t = format!("Only used at ultrawide resolutions (21:9 and 32:9). {t}");
            }
            Some((sl.row.label.to_uppercase(), t))
        };
        let from_hover = match self.hover {
            _ if self.open.is_some() => self.open.as_ref().and_then(|o| row_hint(o.slot)),
            Hit::Row(i) | Hit::Cell(i, _) | Hit::Field(i) => row_hint(i),
            Hit::Play => Some(("PLAY".into(), "Saves your settings and starts the game. Enter does the same.".into())),
            Hit::Save => Some(("SAVE".into(), "Saves your settings without starting the game.".into())),
            Hit::Restore => Some((
                "RESTORE DEFAULTS".into(),
                "Puts every setting back to its default. Nothing is saved until you press Save or Play.".into(),
            )),
            Hit::Link => Some(("PROJECT PAGE".into(), "Opens the project's page on GitHub in your browser.".into())),
            _ => None,
        };
        if let Some(h) = from_hover {
            return h;
        }
        if self.keys {
            match self.focus {
                Focus::Row(i) => {
                    if let Some(h) = row_hint(i) {
                        return h;
                    }
                }
                Focus::Play => {
                    return (
                        "PLAY".into(),
                        "Saves your settings and starts the game.".into(),
                    )
                }
                Focus::Save => {
                    return (
                        "SAVE".into(),
                        "Saves your settings without starting the game.".into(),
                    )
                }
                Focus::Restore => {
                    return (
                        "RESTORE DEFAULTS".into(),
                        "Puts every setting back to its default.".into(),
                    )
                }
            }
        }
        (
            "SETTINGS".into(),
            "Point at a setting to see what it does. You can change all of these in the game too: pause, then Settings.".into(),
        )
    }

    fn paint_hint(&self, c: &mut Canvas, lay: &Lay) {
        let f = &self.fonts;
        let h = lay.hint;
        let (title, text) = self.hint_text(lay);
        c.fill(&bolt_mark(h.x, h.y + 3.0, 15.0), BLUE);
        c.text_tracked(&f.head, 13.5, h.x + 15.0, h.y + 15.0, &title, BLUE, 1.6);
        let mut y = h.y + 33.0;
        for line in wrap(&f.body, 13.5, &text, h.w).into_iter().take(3) {
            c.text(&f.body, 13.5, h.x, y, &line, rgb(0xB4C0CE));
            y += 16.5;
        }
    }

    fn paint_buttons(&self, c: &mut Canvas, lay: &Lay) {
        let f = &self.fonts;
        let state = |h: Hit, fc: Focus| -> (bool, bool, bool) {
            let over_it = self.hover == h && self.open.is_none();
            (
                over_it && (self.pressed == Hit::None || self.pressed == h),
                over_it && self.pressed == h,
                self.keys && self.focus == fc,
            )
        };

        // Restore defaults: plain words
        let r = lay.restore;
        let (hot, down, focus) = state(Hit::Restore, Focus::Restore);
        let col = if down {
            BLUE
        } else if hot || focus {
            BLUE_HI
        } else {
            rgb(0x93A4B8)
        };
        let tw = f.head.width(13.5, "RESTORE DEFAULTS", 1.5);
        let tx = r.x + (r.w - tw - 18.0) / 2.0 + 18.0;
        let cy = r.y + r.h / 2.0;
        // a small "turn back" arrow
        let arc: Vec<(f32, f32)> = (0..=10)
            .map(|i| {
                let a = -0.6 + i as f32 * 0.5;
                (tx - 12.0 + a.cos() * 5.0, cy + a.sin() * 5.0)
            })
            .collect();
        c.stroke(&polyline(&arc), 1.5, col);
        let (ex, ey) = arc[0];
        c.fill(
            &poly(&[
                (ex - 3.6, ey - 0.6),
                (ex + 3.0, ey - 3.2),
                (ex + 2.2, ey + 3.6),
            ]),
            col,
        );
        c.text_tracked(
            &f.head,
            13.5,
            tx,
            cy + f.head.cap_h(13.5) / 2.0,
            "RESTORE DEFAULTS",
            col,
            1.5,
        );
        if hot || focus {
            c.rect(tx, cy + 9.0, tw, 1.0, col.a(0.7));
        }

        // Save
        let r = lay.save;
        let (hot, down, focus) = state(Hit::Save, Focus::Save);
        let dirty = self.state.dirty();
        let off = if down && dirty { 2.0 } else { 0.0 };
        let shape = slant(r.x + off, r.y + off, r.w, r.h, 9.0);
        if dirty {
            c.fill(&slant(r.x + 4.0, r.y + 4.0, r.w, r.h, 9.0), INK);
            c.fill(&shape, if hot { rgb(0x16324C) } else { rgb(0x0E1D2D) });
            c.stroke(
                &shape,
                if focus { 2.4 } else { 1.8 },
                if hot || focus { BLUE_HI } else { BLUE },
            );
        } else {
            c.fill(&shape, rgb(0x0B1119));
            c.stroke(&shape, 1.2, LINE);
        }
        let label = if dirty { "SAVE" } else { "SAVED" };
        let col = if !dirty {
            DIM
        } else if hot {
            rgb(0xFFFFFF)
        } else {
            rgb(0xCFEAFF)
        };
        c.text_in(
            &f.head,
            16.0,
            r.x + off + 4.5,
            r.y + off,
            r.w,
            r.h,
            Align::Center,
            label,
            col,
            2.0,
        );

        // Play
        let r = lay.play;
        let (hot, down, focus) = state(Hit::Play, Focus::Play);
        let off = if down { 3.0 } else { 0.0 };
        let lean = PLAY_LEAN;
        let depth = 6.0;
        let back = slant(r.x + depth, r.y + depth, r.w, r.h, lean);
        c.stroke(&back, 4.0, INK);
        c.fill(&back, BLUE_DEEP);
        let face = slant(r.x + off, r.y + off, r.w, r.h, lean);
        if hot || focus {
            c.glow(&face, None, 16.0, BLUE, if hot { 0.75 } else { 0.5 });
        }
        c.stroke(&face, 4.0, INK);
        let (top, bot) = if hot {
            (rgb(0x9FE0FF), rgb(0x34A6FF))
        } else {
            (rgb(0x62C4FF), rgb(0x1C8BEA))
        };
        c.fill_grad(&face, (0.0, r.y), (0.0, r.b()), top, bot);
        // print dots fading in from the right
        let s = c.s;
        let (fx, fy, fw, fh) = (r.x + off, r.y + off, r.w, r.h);
        c.shade(fx, fy, fw + lean, fh, |pxx, pyy, p| {
            let (x, y) = (pxx as f32 / s - fx, pyy as f32 / s - fy);
            // inside the slanted face
            let l = lean * (1.0 - y / fh);
            if x < l + 2.0 || x > l + fw - 2.0 || y < 2.0 || y > fh - 2.0 {
                return;
            }
            let t = ((x - l) / fw - 0.45).max(0.0) / 0.55;
            let cell = 5.0;
            let (u, v) = ((x + y) * 0.7071 / cell, (x - y) * 0.7071 / cell);
            let (fu, fv) = (u - u.floor() - 0.5, v - v.floor() - 0.5);
            let d = (fu * fu + fv * fv).sqrt();
            let rr = 0.5 * t;
            let cov = smoothstep(rr + 0.5 / (cell * s), rr - 0.5 / (cell * s), d);
            over(p, rgb(0x0B4F94), cov * 0.55);
        });
        c.stroke(
            &polyline(&[
                (fx + lean + 4.0, fy + 3.0),
                (fx + lean + fw - 6.0, fy + 3.0),
            ]),
            1.2,
            rgb(0xFFFFFF).a(0.55),
        );
        let ink = rgb(0x03101D);
        let tw = f.display.width(30.0, "PLAY", 2.0);
        let total = tw + 24.0;
        let tx = fx + lean / 2.0 + (fw - total) / 2.0;
        c.fill(&bolt_mark(tx, fy + 12.5, 27.0), ink);
        let word = f.display.path(
            30.0,
            tx + 24.0,
            fy + fh / 2.0 + f.display.cap_h(30.0) / 2.0,
            "PLAY",
            2.0,
            0.14,
        );
        c.fill(&word, ink);
        if focus && !hot {
            c.stroke(
                &slant(r.x - 4.0, r.y - 4.0, r.w + 8.0, r.h + 8.0, lean + 2.0),
                1.4,
                BLUE_HI,
            );
        }
    }

    /// The sparks on the Play button (a new set every SPARK_MS).
    fn paint_sparks(&self, c: &mut Canvas) {
        let r = self.lay().play;
        let off = if self.pressed == Hit::Play { 3.0 } else { 0.0 };
        let (fx, fy, fw, fh) = (r.x + off, r.y + off, r.w, r.h);
        let lean = PLAY_LEAN;
        let mut rng = Rng::new(self.now / SPARK_MS + 1);
        for _ in 0..3 {
            let top_edge = rng.chance(0.5);
            let x0 = rng.range(fx + 6.0, fx + fw - 30.0);
            let len = rng.range(24.0, 60.0);
            let y0 = if top_edge { fy - 1.0 } else { fy + fh + 1.0 };
            let (a, b) = if top_edge {
                ((x0 + lean, y0), (x0 + lean + len, y0 - rng.range(1.0, 7.0)))
            } else {
                ((x0, y0), (x0 + len, y0 + rng.range(1.0, 7.0)))
            };
            let pts = jagged(&mut rng, a, b, 0.28, 3);
            draw_bolt(c, &pts, 1.8, 0.5, 0.9);
        }
    }
}

/// Break `text` into lines no wider than `max_w`.
pub fn wrap(font: &Font, size: f32, text: &str, max_w: f32) -> Vec<String> {
    let mut lines = Vec::new();
    let mut cur = String::new();
    for word in text.split_whitespace() {
        let trial = if cur.is_empty() {
            word.to_string()
        } else {
            format!("{cur} {word}")
        };
        if font.width(size, &trial, 0.0) <= max_w || cur.is_empty() {
            cur = trial;
        } else {
            lines.push(std::mem::replace(&mut cur, word.to_string()));
        }
    }
    if !cur.is_empty() {
        lines.push(cur);
    }
    lines
}

#[cfg(test)]
mod tests {
    use super::*;

    /// A launcher state on its own empty folder (as `--settings-only --cwd <dir>` gives), with `ini` as settings.ini.
    fn ui_with(name: &str, ini: &str, features: Features) -> (Ui, std::path::PathBuf) {
        let dir = std::env::temp_dir().join(format!(
            "infamous-launch-test-{}-{name}",
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        if !ini.is_empty() {
            std::fs::write(dir.join("settings.ini"), ini).unwrap();
        }
        let args: Vec<String> = [
            "--settings-only",
            "--cwd",
            dir.to_str().unwrap(),
            "--exe",
            "none.exe",
        ]
        .iter()
        .map(|s| s.to_string())
        .collect();
        let mut state = State::new(Launch::from_args(&args).unwrap());
        state.set_features(features);
        let mut u = Ui::new(state, 1.0);
        u.animate = false;
        u.set_monitor(Some((3440, 1440)));
        (u, dir)
    }

    fn value(u: &Ui, key: &str) -> &'static str {
        let row = u
            .state
            .groups()
            .into_iter()
            .flatten()
            .find(|r| r.key == key)
            .unwrap();
        row.vals[u.state.get(row)]
    }

    const BOTH: Features = Features {
        dlss: true,
        fsr: true,
    };

    #[test]
    fn screen_shapes() {
        assert_eq!(parse_res("3440x1440"), Some((3440, 1440)));
        assert_eq!(parse_res("native"), None);
        assert_eq!(aspect_name(1920, 1080), "16:9");
        assert_eq!(aspect_name(2560, 1080), "21:9");
        assert_eq!(aspect_name(3440, 1440), "21:9");
        assert_eq!(aspect_name(3840, 1600), "21:9");
        assert_eq!(aspect_name(5120, 1440), "32:9");
        assert_eq!(aspect_name(1920, 1200), "16:10");
        assert!(is_ultrawide(3440, 1440) && is_ultrawide(5120, 1440));
        assert!(!is_ultrawide(3840, 2160) && !is_ultrawide(1920, 1200));
    }

    #[test]
    fn every_setting_has_a_place_and_fits() {
        let (u, dir) = ui_with("fits", "", BOTH);
        let lay = u.lay();
        let keys: Vec<&str> = lay.slots.iter().map(|s| s.row.key).collect();
        assert_eq!(
            keys,
            [
                "FULLSCREEN",
                "RESOLUTION",
                "UW_HUD",
                "PRESENT_VSYNC",
                "UI_FPS_CAP",
                "FRAME_GEN",
                "SHADOWS",
                "TEX_ANISO",
                "TEX_MIPS",
                "KBM_GLYPHS",
                "PAD_MOUSE_SPEED",
                "PS3_LANG"
            ]
        );
        for sl in &lay.slots {
            // rows stay inside their panel, and every word fits its button
            let panel = lay
                .panels
                .iter()
                .map(|p| p.0)
                .find(|p| p.has((sl.area.x + 1.0, sl.area.y + 1.0)));
            let panel = panel.unwrap_or_else(|| panic!("{} is outside the panels", sl.row.key));
            assert!(
                sl.area.b() <= panel.b(),
                "{} hangs out of its panel",
                sl.row.key
            );
            let names = Ui::cell_names(sl.row);
            assert_eq!(names.len(), sl.row.vals.len());
            assert_eq!(sl.row.names.len(), sl.row.vals.len());
            for (cell, name) in sl.cells.iter().zip(names) {
                assert!(
                    u.fonts.label.width(13.5, name, 0.0) + 6.0 <= cell.w,
                    "{name} does not fit"
                );
            }
            // every choice of a list is in the list exactly once
            if sl.row.kind == Kind::List {
                let mut seen: Vec<usize> = u
                    .pop_columns(sl.row)
                    .into_iter()
                    .flatten()
                    .filter_map(|e| match e {
                        Entry::Item(i) => Some(i),
                        Entry::Head(_) => None,
                    })
                    .collect();
                seen.sort();
                assert_eq!(seen, (0..sl.row.vals.len()).collect::<Vec<_>>());
            }
            assert!(!sl.row.hint.is_empty());
        }
        // lists open inside the window
        for (i, sl) in lay.slots.iter().enumerate() {
            if sl.row.kind == Kind::List {
                let p = u.pop(&lay, i).r;
                assert!(
                    p.x >= 0.0 && p.y >= 0.0 && p.r() <= W && p.b() <= H,
                    "{} list leaves the window",
                    sl.row.key
                );
            }
        }
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn frame_generation_row_follows_the_build() {
        let (u, dir) = ui_with("fg-none", "FRAME_GEN=dlss\n", Features::default());
        let lay = u.lay();
        let fg = lay.slots.iter().find(|s| s.row.key == "FRAME_GEN").unwrap();
        assert!(!fg.live);
        // a click on the greyed-out row changes nothing, and saving keeps the line that was there
        let mut u = u;
        let c = fg.ctrl;
        u.mouse_down(c.x + 5.0, c.y + 5.0);
        u.mouse_up(c.x + 5.0, c.y + 5.0);
        u.state.cur.insert("SHADOWS", 1);
        u.state.save().unwrap();
        let ini = std::fs::read_to_string(dir.join("settings.ini")).unwrap();
        assert!(ini.contains("FRAME_GEN=dlss"), "{ini}");
        let _ = std::fs::remove_dir_all(dir);

        let (u, dir) = ui_with(
            "fg-fsr",
            "",
            Features {
                dlss: false,
                fsr: true,
            },
        );
        let lay = u.lay();
        let fg = lay.slots.iter().find(|s| s.row.key == "FRAME_GEN").unwrap();
        assert!(fg.live);
        assert_eq!(fg.row.vals, ["off", "fsr"]);
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn mouse_changes_settings_and_play_saves_them() {
        let (mut u, dir) = ui_with("mouse", "RESOLUTION=1920x1080\nKEEP_ME=1\n", BOTH);
        assert!(!u.state.dirty());
        let lay = u.lay();
        // Fullscreen (second button of the first row)
        let c = lay.slots[0].cells[1];
        u.mouse_down(c.x + 4.0, c.y + 4.0);
        u.mouse_up(c.x + 4.0, c.y + 4.0);
        assert_eq!(value(&u, "FULLSCREEN"), "1");
        // open the resolution list and pick 3440x1440
        let f = lay.slots[1].ctrl;
        u.mouse_down(f.x + 10.0, f.y + 10.0);
        u.mouse_up(f.x + 10.0, f.y + 10.0);
        assert!(u.open.is_some());
        assert!(
            !u.is_drag_area(100.0, 50.0),
            "an open list must get the click that closes it"
        );
        let pop = u.pop(&lay, 1);
        let item = pop
            .entries
            .iter()
            .find(|(e, _)| matches!(e, Entry::Item(6)))
            .unwrap()
            .1;
        u.mouse_move(item.x + 30.0, item.y + 10.0);
        u.mouse_down(item.x + 30.0, item.y + 10.0);
        u.mouse_up(item.x + 30.0, item.y + 10.0);
        assert!(u.open.is_none());
        assert_eq!(value(&u, "RESOLUTION"), "3440x1440");
        assert!(u.ultrawide());
        // HUD Layout: Screen Edges
        let c = lay.slots[2].cells[1];
        u.mouse_down(c.x + 4.0, c.y + 4.0);
        u.mouse_up(c.x + 4.0, c.y + 4.0);
        assert!(u.state.dirty());
        // Play (settings-only: saves and reports success)
        let p = lay.play;
        u.mouse_down(p.x + 60.0, p.y + 20.0);
        assert_eq!(u.mouse_up(p.x + 60.0, p.y + 20.0), Act::Played);
        let ini = std::fs::read_to_string(dir.join("settings.ini")).unwrap();
        for line in [
            "FULLSCREEN=1",
            "RESOLUTION=3440x1440",
            "UW_HUD=2",
            "KEEP_ME=1",
            "PS3_LANG=english",
        ] {
            assert!(ini.lines().any(|l| l == line), "{line} missing in:\n{ini}");
        }
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn keyboard_reaches_everything() {
        let (mut u, dir) = ui_with("keys", "", BOTH);
        assert_eq!(u.focus, Focus::Play);
        // Tab from Play wraps to the first row; left/right change it
        u.key(Key::Tab);
        assert_eq!(u.focus, Focus::Row(0));
        u.key(Key::Right);
        assert_eq!(value(&u, "FULLSCREEN"), "1");
        u.key(Key::Right);
        assert_eq!(value(&u, "FULLSCREEN"), "1");
        u.key(Key::Left);
        assert_eq!(value(&u, "FULLSCREEN"), "0");
        // the list: Space opens, arrows move, Enter picks, Esc only closes the list
        u.key(Key::Down);
        assert_eq!(u.focus, Focus::Row(1));
        u.key(Key::Space);
        assert!(u.open.is_some());
        u.key(Key::Home);
        u.key(Key::Enter);
        assert!(u.open.is_none());
        assert_eq!(value(&u, "RESOLUTION"), "native");
        u.key(Key::Space);
        assert_eq!(u.key(Key::Esc), Act::None);
        assert!(u.open.is_none());
        // Shift+Tab from the first row goes back to Play; a changed setting puts Save in the order
        u.key(Key::Up);
        u.key(Key::BackTab);
        assert_eq!(u.focus, Focus::Play);
        u.key(Key::BackTab);
        assert_eq!(u.focus, Focus::Save);
        assert_eq!(u.key(Key::Space), Act::None);
        assert!(!u.state.dirty());
        assert!(dir.join("settings.ini").is_file());
        // Esc closes the window, Enter plays
        assert_eq!(u.key(Key::Esc), Act::Close);
        assert_eq!(u.key(Key::Enter), Act::Played);
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn hud_layout_waits_for_an_ultrawide_picture() {
        // a 16:9 picture: the row is dimmed, so the keyboard skips it and clicks leave it alone
        let (mut u, dir) = ui_with("hud169", "RESOLUTION=1920x1080\nUW_HUD=1\n", BOTH);
        let lay = u.lay();
        let hud = lay
            .slots
            .iter()
            .position(|s| s.row.key == "UW_HUD")
            .unwrap();
        assert!(!u.usable(&lay.slots[hud]));
        assert!(!u.focus_order(&lay).contains(&Focus::Row(hud)));
        let c = lay.slots[hud].cells[2];
        let at = (c.x + c.w / 2.0, c.y + c.h / 2.0);
        assert_eq!(u.hit(at), Hit::Row(hud));
        u.mouse_move(at.0, at.1);
        u.mouse_down(at.0, at.1);
        u.mouse_up(at.0, at.1);
        assert_eq!(value(&u, "UW_HUD"), "1");
        assert_ne!(u.focus, Focus::Row(hud));
        // its explanation still shows when pointed at
        assert!(u.hint_text(&lay).1.starts_with("Only used at ultrawide"));
        let _ = std::fs::remove_dir_all(dir);

        // an ultrawide picture: it works like any other row
        let (mut u, dir) = ui_with("hud219", "RESOLUTION=3440x1440\nUW_HUD=1\n", BOTH);
        let lay = u.lay();
        assert!(u.usable(&lay.slots[hud]));
        assert!(u.focus_order(&lay).contains(&Focus::Row(hud)));
        u.mouse_move(at.0, at.1);
        u.mouse_down(at.0, at.1);
        u.mouse_up(at.0, at.1);
        assert_eq!(value(&u, "UW_HUD"), "0");
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn enter_on_a_setting_does_not_start_the_game() {
        let (mut u, dir) = ui_with("enter", "", BOTH);
        // straight after opening, Enter is Play
        assert_eq!(u.focus, Focus::Play);
        // with the focus mark on a setting it is not
        u.key(Key::Tab);
        assert_eq!(u.focus, Focus::Row(0));
        u.key(Key::Right);
        assert_eq!(u.key(Key::Enter), Act::None);
        assert_eq!(u.key(Key::Space), Act::None);
        assert!(!dir.join("settings.ini").exists());
        // back on Play it is
        u.key(Key::BackTab);
        assert_eq!(u.focus, Focus::Play);
        assert_eq!(u.key(Key::Enter), Act::Played);
        assert!(dir.join("settings.ini").is_file());
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn sparks_repaint_matches_a_full_repaint() {
        let (mut u, dir) = ui_with("sparks", "", BOTH);
        u.animate = true;
        u.next_flash = u64::MAX;
        let p = u.lay().play;
        u.mouse_move(p.x + p.w / 2.0, p.y + p.h / 2.0);
        u.tick(10);
        u.paint();
        assert!(!u.needs_paint());
        // same set of sparks: nothing to do; the next set: only the sparks are painted again
        u.tick(40);
        assert!(!u.needs_paint());
        u.tick(10 + 3 * SPARK_MS);
        assert!(u.needs_paint() && !u.dirty);
        let quick = u.paint().to_vec();
        assert!(!u.needs_paint());
        u.dirty = true;
        let full = u.paint().to_vec();
        assert!(quick == full, "sparks-only repaint differs from a full one");
        // moving off the button drops the sparks
        u.mouse_move(300.0, 600.0);
        let off = u.paint().to_vec();
        assert!(off != full);
        assert!(u.still.is_none());
        let _ = std::fs::remove_dir_all(dir);
    }

    #[test]
    fn paints_at_any_scale() {
        for scale in [1.0, 1.25, 2.0] {
            let (mut u, dir) = ui_with(
                &format!("paint{scale}"),
                "RESOLUTION=5120x1440\nUW_HUD=0\n",
                BOTH,
            );
            u.set_scale(scale);
            let (w, h) = u.size();
            assert_eq!(
                (w, h),
                ((W * scale).round() as u32, (H * scale).round() as u32)
            );
            u.key(Key::Tab);
            u.key(Key::Tab);
            u.key(Key::Space);
            u.show_flash(30);
            let n = u.paint().len();
            assert_eq!(n, (w * h * 4) as usize);
            assert!(!u.needs_paint());
            let _ = std::fs::remove_dir_all(dir);
        }
    }

    #[test]
    fn words_wrap() {
        let f = Fonts::load();
        let lines = wrap(
            &f.body,
            13.5,
            "one two three four five six seven eight nine ten",
            80.0,
        );
        assert!(lines.len() > 2);
        assert!(lines.iter().all(|l| f.body.width(13.5, l, 0.0) <= 80.0));
        assert_eq!(
            lines.join(" "),
            "one two three four five six seven eight nine ten"
        );
    }
}
