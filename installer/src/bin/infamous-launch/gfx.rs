//! Drawing for the launcher window: everything is painted by this program into one pixel buffer
//! (tiny-skia for shapes, the bundled fonts for text), so the window looks the same on every Windows
//! version and can be rendered to a PNG without a screen (`--screenshot`, used for previews and CI).
//!
//! Coordinates are logical pixels (the layout at 100 %); the canvas multiplies by its scale.

use std::cell::RefCell;
use std::collections::HashMap;
use tiny_skia::{
    FillRule, GradientStop, LineCap, LineJoin, LinearGradient, Mask, Paint, Path, PathBuilder,
    Pixmap, Point, SpreadMode, Stroke, Transform,
};

// ---- colours ----------------------------------------------------------------------------------

#[derive(Clone, Copy, PartialEq)]
pub struct Col {
    pub r: u8,
    pub g: u8,
    pub b: u8,
    pub a: u8,
}

pub const fn rgb(hex: u32) -> Col {
    Col {
        r: (hex >> 16) as u8,
        g: (hex >> 8) as u8,
        b: hex as u8,
        a: 255,
    }
}

impl Col {
    /// Same colour with opacity `a` (0..1).
    pub fn a(self, a: f32) -> Col {
        Col {
            a: (self.a as f32 * a.clamp(0.0, 1.0) + 0.5) as u8,
            ..self
        }
    }
    /// Blend towards `o` by `t` (0..1).
    pub fn mix(self, o: Col, t: f32) -> Col {
        let t = t.clamp(0.0, 1.0);
        let f = |a: u8, b: u8| (a as f32 + (b as f32 - a as f32) * t + 0.5) as u8;
        Col {
            r: f(self.r, o.r),
            g: f(self.g, o.g),
            b: f(self.b, o.b),
            a: f(self.a, o.a),
        }
    }
    fn sk(self) -> tiny_skia::Color {
        tiny_skia::Color::from_rgba8(self.r, self.g, self.b, self.a)
    }
}

// ---- small deterministic random numbers (the art is generated, and must come out the same every time)

#[derive(Clone)]
pub struct Rng(u64);

impl Rng {
    pub fn new(seed: u64) -> Self {
        Rng(seed.wrapping_mul(0x9E37_79B9_7F4A_7C15) | 1)
    }
    pub fn next(&mut self) -> u32 {
        let mut x = self.0;
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        self.0 = x;
        (x >> 32) as u32
    }
    /// 0..1
    pub fn f(&mut self) -> f32 {
        (self.next() >> 8) as f32 / (1u32 << 24) as f32
    }
    pub fn range(&mut self, a: f32, b: f32) -> f32 {
        a + (b - a) * self.f()
    }
    pub fn chance(&mut self, p: f32) -> bool {
        self.f() < p
    }
}

/// Position hash, 0..1 (grain / speckle that does not depend on drawing order).
pub fn hash2(x: i32, y: i32, seed: u32) -> f32 {
    let mut h = (x as u32)
        .wrapping_mul(0x85EB_CA6B)
        .wrapping_add((y as u32).wrapping_mul(0xC2B2_AE35))
        .wrapping_add(seed.wrapping_mul(0x27D4_EB2F));
    h ^= h >> 15;
    h = h.wrapping_mul(0x2C1B_3C6D);
    h ^= h >> 12;
    h = h.wrapping_mul(0x297A_2D39);
    h ^= h >> 15;
    (h >> 8) as f32 / (1u32 << 24) as f32
}

/// Smooth value noise, 0..1.
pub fn noise2(x: f32, y: f32, seed: u32) -> f32 {
    let (xi, yi) = (x.floor(), y.floor());
    let (fx, fy) = (x - xi, y - yi);
    let (xi, yi) = (xi as i32, yi as i32);
    let s = |t: f32| t * t * (3.0 - 2.0 * t);
    let (u, v) = (s(fx), s(fy));
    let a = hash2(xi, yi, seed);
    let b = hash2(xi + 1, yi, seed);
    let c = hash2(xi, yi + 1, seed);
    let d = hash2(xi + 1, yi + 1, seed);
    a + (b - a) * u + (c - a) * v + (a - b - c + d) * u * v
}

/// A few octaves of `noise2`, 0..1.
pub fn fbm(x: f32, y: f32, seed: u32, octaves: u32) -> f32 {
    let (mut sum, mut amp, mut norm, mut f) = (0.0, 0.5, 0.0, 1.0);
    for o in 0..octaves {
        sum += amp * noise2(x * f, y * f, seed.wrapping_add(o * 131));
        norm += amp;
        amp *= 0.5;
        f *= 2.0;
    }
    sum / norm
}

/// A slowly changing value worked out on a coarse grid and read back with smoothing (noise is too
/// slow to work out for every pixel of a big window).
pub struct Field {
    w: usize,
    h: usize,
    step: f32,
    v: Vec<f32>,
}

impl Field {
    /// Values of `f` over the area (0,0)..(w,h), one every `step`.
    pub fn new(w: f32, h: f32, step: f32, f: impl Fn(f32, f32) -> f32) -> Field {
        let (gw, gh) = (
            (w / step).ceil() as usize + 2,
            (h / step).ceil() as usize + 2,
        );
        let mut v = Vec::with_capacity(gw * gh);
        for y in 0..gh {
            for x in 0..gw {
                v.push(f(x as f32 * step, y as f32 * step));
            }
        }
        Field {
            w: gw,
            h: gh,
            step,
            v,
        }
    }
    pub fn at(&self, x: f32, y: f32) -> f32 {
        let (gx, gy) = ((x / self.step).max(0.0), (y / self.step).max(0.0));
        let (x0, y0) = ((gx as usize).min(self.w - 2), (gy as usize).min(self.h - 2));
        let (fx, fy) = ((gx - x0 as f32).min(1.0), (gy - y0 as f32).min(1.0));
        let i = y0 * self.w + x0;
        let (a, b, c, d) = (
            self.v[i],
            self.v[i + 1],
            self.v[i + self.w],
            self.v[i + self.w + 1],
        );
        a + (b - a) * fx + (c - a) * fy + (a - b - c + d) * fx * fy
    }
}

pub fn smoothstep(a: f32, b: f32, x: f32) -> f32 {
    let t = ((x - a) / (b - a)).clamp(0.0, 1.0);
    t * t * (3.0 - 2.0 * t)
}

// ---- paths ------------------------------------------------------------------------------------

pub fn poly(pts: &[(f32, f32)]) -> Option<Path> {
    let mut pb = PathBuilder::new();
    for (i, &(x, y)) in pts.iter().enumerate() {
        if i == 0 {
            pb.move_to(x, y);
        } else {
            pb.line_to(x, y);
        }
    }
    pb.close();
    pb.finish()
}

pub fn polyline(pts: &[(f32, f32)]) -> Option<Path> {
    let mut pb = PathBuilder::new();
    for (i, &(x, y)) in pts.iter().enumerate() {
        if i == 0 {
            pb.move_to(x, y);
        } else {
            pb.line_to(x, y);
        }
    }
    pb.finish()
}

/// Rectangle with cut (chamfered) corners: `c` = cut size; `which` bits: 1 top-left, 2 top-right,
/// 4 bottom-right, 8 bottom-left.
pub fn cham(x: f32, y: f32, w: f32, h: f32, c: f32, which: u8) -> Option<Path> {
    let c = c.min(w / 2.0).min(h / 2.0);
    let k = |bit: u8| if which & bit != 0 { c } else { 0.0 };
    let (tl, tr, br, bl) = (k(1), k(2), k(4), k(8));
    poly(&[
        (x + tl, y),
        (x + w - tr, y),
        (x + w, y + tr),
        (x + w, y + h - br),
        (x + w - br, y + h),
        (x + bl, y + h),
        (x, y + h - bl),
        (x, y + tl),
    ])
}

/// Parallelogram leaning right by `lean` pixels over its height.
pub fn slant(x: f32, y: f32, w: f32, h: f32, lean: f32) -> Option<Path> {
    poly(&[(x + lean, y), (x + w + lean, y), (x + w, y + h), (x, y + h)])
}

pub fn circle(cx: f32, cy: f32, r: f32) -> Option<Path> {
    PathBuilder::from_circle(cx, cy, r)
}

// ---- fonts ------------------------------------------------------------------------------------

pub struct Font {
    id: u8,
    face: ttf_parser::Face<'static>,
    upm: f32,
    cap: f32,
}

struct Outline {
    pb: PathBuilder,
    /// font units -> pixels (y flipped), then offset
    k: f32,
    dx: f32,
    dy: f32,
    skew: f32,
}

impl Outline {
    fn pt(&self, x: f32, y: f32) -> (f32, f32) {
        (self.dx + (x + y * self.skew) * self.k, self.dy - y * self.k)
    }
}

impl ttf_parser::OutlineBuilder for Outline {
    fn move_to(&mut self, x: f32, y: f32) {
        let (x, y) = self.pt(x, y);
        self.pb.move_to(x, y);
    }
    fn line_to(&mut self, x: f32, y: f32) {
        let (x, y) = self.pt(x, y);
        self.pb.line_to(x, y);
    }
    fn quad_to(&mut self, x1: f32, y1: f32, x: f32, y: f32) {
        let (x1, y1) = self.pt(x1, y1);
        let (x, y) = self.pt(x, y);
        self.pb.quad_to(x1, y1, x, y);
    }
    fn curve_to(&mut self, x1: f32, y1: f32, x2: f32, y2: f32, x: f32, y: f32) {
        let (x1, y1) = self.pt(x1, y1);
        let (x2, y2) = self.pt(x2, y2);
        let (x, y) = self.pt(x, y);
        self.pb.cubic_to(x1, y1, x2, y2, x, y);
    }
    fn close(&mut self) {
        self.pb.close();
    }
}

impl Font {
    fn new(id: u8, data: &'static [u8]) -> Font {
        let face = ttf_parser::Face::parse(data, 0).expect("bundled font");
        let upm = face.units_per_em() as f32;
        let cap = face.capital_height().map(|c| c as f32).unwrap_or(upm * 0.7);
        Font { id, face, upm, cap }
    }

    /// Height of capital letters at `size`.
    pub fn cap_h(&self, size: f32) -> f32 {
        self.cap * size / self.upm
    }

    fn advance(&self, ch: char) -> f32 {
        self.face
            .glyph_index(ch)
            .and_then(|g| self.face.glyph_hor_advance(g))
            .unwrap_or(0) as f32
            / self.upm
    }

    /// Width of `text` at `size` with `track` extra pixels between letters.
    pub fn width(&self, size: f32, text: &str, track: f32) -> f32 {
        let n = text.chars().count();
        if n == 0 {
            return 0.0;
        }
        text.chars().map(|c| self.advance(c)).sum::<f32>() * size + track * (n - 1) as f32
    }

    /// Outline of `text` with its baseline starting at (x, y); `skew` leans the letters (0.2 = italic-ish).
    pub fn path(
        &self,
        size: f32,
        x: f32,
        y: f32,
        text: &str,
        track: f32,
        skew: f32,
    ) -> Option<Path> {
        let mut o = Outline {
            pb: PathBuilder::new(),
            k: size / self.upm,
            dx: x,
            dy: y,
            skew,
        };
        for ch in text.chars() {
            if let Some(g) = self.face.glyph_index(ch) {
                self.face.outline_glyph(g, &mut o);
                o.dx += self.face.glyph_hor_advance(g).unwrap_or(0) as f32 * o.k + track;
            }
        }
        o.pb.finish()
    }
}

pub struct Fonts {
    /// Heavy poster letters (title, Play).
    pub display: Font,
    /// Condensed bold capitals (section captions, buttons).
    pub head: Font,
    /// Setting names and values.
    pub label: Font,
    /// Descriptions.
    pub body: Font,
}

impl Fonts {
    pub fn load() -> Fonts {
        Fonts {
            display: Font::new(0, include_bytes!("../../../assets/fonts/Anton-Regular.ttf")),
            head: Font::new(
                1,
                include_bytes!("../../../assets/fonts/BarlowCondensed-Bold.ttf"),
            ),
            label: Font::new(
                2,
                include_bytes!("../../../assets/fonts/BarlowSemiCondensed-SemiBold.ttf"),
            ),
            body: Font::new(
                3,
                include_bytes!("../../../assets/fonts/BarlowSemiCondensed-Medium.ttf"),
            ),
        }
    }
}

/// One letter rendered at one size: coverage bitmap + where it sits relative to the pen.
struct Glyph {
    w: u32,
    h: u32,
    left: i32,
    top: i32,
    cov: Vec<u8>,
}

thread_local! {
    static GLYPHS: RefCell<HashMap<(u8, u16, u32, u8), Option<Glyph>>> = RefCell::new(HashMap::new());
}

const SUBPX: f32 = 4.0;

fn glyph_mask(font: &Font, gid: ttf_parser::GlyphId, px: f32, sub: u8) -> Option<Glyph> {
    let bb = font.face.glyph_bounding_box(gid)?;
    let k = px / font.upm;
    let fx = sub as f32 / SUBPX;
    let left = (bb.x_min as f32 * k).floor() as i32 - 1;
    let top = (-(bb.y_max as f32) * k).floor() as i32 - 1;
    let w = ((bb.x_max as f32 * k).ceil() as i32 + 2 - left).max(1) as u32;
    let h = ((-(bb.y_min as f32) * k).ceil() as i32 + 2 - top).max(1) as u32;
    if w > 512 || h > 512 {
        return None;
    }
    let mut o = Outline {
        pb: PathBuilder::new(),
        k,
        dx: fx - left as f32,
        dy: -top as f32,
        skew: 0.0,
    };
    font.face.outline_glyph(gid, &mut o)?;
    let path = o.pb.finish()?;
    let mut m = Mask::new(w, h)?;
    m.fill_path(&path, FillRule::Winding, true, Transform::identity());
    Some(Glyph {
        w,
        h,
        left,
        top,
        cov: m.data().to_vec(),
    })
}

// ---- canvas -----------------------------------------------------------------------------------

pub struct Canvas {
    pub pm: Pixmap,
    /// device pixels per logical pixel
    pub s: f32,
}

#[derive(Clone, Copy, PartialEq)]
pub enum Align {
    Left,
    Center,
}

impl Canvas {
    /// A canvas of `w` x `h` device pixels drawing at scale `s`.
    pub fn new(w: u32, h: u32, s: f32) -> Canvas {
        Canvas {
            pm: Pixmap::new(w.max(1), h.max(1)).expect("canvas"),
            s,
        }
    }

    pub fn w(&self) -> u32 {
        self.pm.width()
    }
    pub fn h(&self) -> u32 {
        self.pm.height()
    }

    fn ts(&self) -> Transform {
        Transform::from_scale(self.s, self.s)
    }

    fn paint(col: Col) -> Paint<'static> {
        let mut p = Paint::default();
        p.set_color(col.sk());
        p.anti_alias = true;
        p
    }

    /// Axis-aligned rectangle, edges snapped to whole device pixels (crisp lines at any scale).
    pub fn rect(&mut self, x: f32, y: f32, w: f32, h: f32, col: Col) {
        let s = self.s;
        let (x0, y0) = ((x * s).round(), (y * s).round());
        let (x1, y1) = (
            ((x + w) * s).round().max(x0 + 1.0),
            ((y + h) * s).round().max(y0 + 1.0),
        );
        if let Some(r) = tiny_skia::Rect::from_ltrb(x0, y0, x1, y1) {
            let mut p = Self::paint(col);
            p.anti_alias = false;
            self.pm.fill_rect(r, &p, Transform::identity(), None);
        }
    }

    /// Rectangle outline `t` logical pixels thick (at least one device pixel), inside the rectangle.
    pub fn frame(&mut self, x: f32, y: f32, w: f32, h: f32, t: f32, col: Col) {
        let t = t.max(1.0 / self.s);
        self.rect(x, y, w, t, col);
        self.rect(x, y + h - t, w, t, col);
        self.rect(x, y + t, t, h - 2.0 * t, col);
        self.rect(x + w - t, y + t, t, h - 2.0 * t, col);
    }

    pub fn fill(&mut self, path: &Option<Path>, col: Col) {
        if let Some(p) = path {
            self.pm
                .fill_path(p, &Self::paint(col), FillRule::Winding, self.ts(), None);
        }
    }

    /// Fill with a straight gradient from (x0,y0) `a` to (x1,y1) `b`.
    pub fn fill_grad(
        &mut self,
        path: &Option<Path>,
        p0: (f32, f32),
        p1: (f32, f32),
        a: Col,
        b: Col,
    ) {
        let Some(p) = path else { return };
        let Some(sh) = LinearGradient::new(
            Point::from_xy(p0.0, p0.1),
            Point::from_xy(p1.0, p1.1),
            vec![
                GradientStop::new(0.0, a.sk()),
                GradientStop::new(1.0, b.sk()),
            ],
            SpreadMode::Pad,
            Transform::identity(),
        ) else {
            return self.fill(path, a);
        };
        let paint = Paint {
            shader: sh,
            anti_alias: true,
            ..Paint::default()
        };
        self.pm
            .fill_path(p, &paint, FillRule::Winding, self.ts(), None);
    }

    pub fn stroke(&mut self, path: &Option<Path>, width: f32, col: Col) {
        if let Some(p) = path {
            let st = Stroke {
                width,
                line_cap: LineCap::Round,
                line_join: LineJoin::Miter,
                miter_limit: 3.0,
                ..Stroke::default()
            };
            self.pm
                .stroke_path(p, &Self::paint(col), &st, self.ts(), None);
        }
    }

    /// Soft light around a shape: the shape (or its `stroke_w` wide outline) blurred by `radius` and
    /// added on top in `col`, `strength` times.
    pub fn glow(
        &mut self,
        path: &Option<Path>,
        stroke_w: Option<f32>,
        radius: f32,
        col: Col,
        strength: f32,
    ) {
        let Some(p) = path else { return };
        let s = self.s;
        let shape = match stroke_w {
            Some(wd) => {
                let st = Stroke {
                    width: wd,
                    line_cap: LineCap::Round,
                    line_join: LineJoin::Round,
                    ..Stroke::default()
                };
                match p.stroke(&st, s) {
                    Some(x) => x,
                    None => return,
                }
            }
            None => p.clone(),
        };
        let b = shape.bounds();
        let r = (radius * s).max(1.0);
        let pad = (r * 2.0).ceil() + 2.0;
        let x0 = ((b.left() * s - pad).floor().max(0.0)) as i32;
        let y0 = ((b.top() * s - pad).floor().max(0.0)) as i32;
        let x1 = ((b.right() * s + pad).ceil().min(self.w() as f32)) as i32;
        let y1 = ((b.bottom() * s + pad).ceil().min(self.h() as f32)) as i32;
        if x1 <= x0 || y1 <= y0 {
            return;
        }
        let (w, h) = ((x1 - x0) as u32, (y1 - y0) as u32);
        let Some(mut m) = Mask::new(w, h) else { return };
        m.fill_path(
            &shape,
            FillRule::Winding,
            true,
            Transform::from_scale(s, s).post_translate(-x0 as f32, -y0 as f32),
        );
        let mut buf = m.data().to_vec();
        blur(&mut buf, w as usize, h as usize, r);
        let stride = self.w() as usize * 4;
        let data = self.pm.data_mut();
        let k = strength * col.a as f32 / 255.0;
        for yy in 0..h as usize {
            let row = (y0 as usize + yy) * stride + x0 as usize * 4;
            for xx in 0..w as usize {
                let c = buf[yy * w as usize + xx];
                if c == 0 {
                    continue;
                }
                let a = (c as f32 * k).min(255.0) as u32;
                let px = &mut data[row + xx * 4..row + xx * 4 + 4];
                px[0] = (px[0] as u32 + col.r as u32 * a / 255).min(255) as u8;
                px[1] = (px[1] as u32 + col.g as u32 * a / 255).min(255) as u8;
                px[2] = (px[2] as u32 + col.b as u32 * a / 255).min(255) as u8;
            }
        }
    }

    /// Soft dark shadow of a shape (same as `glow`, but darkens).
    pub fn shadow(&mut self, path: &Option<Path>, radius: f32, dx: f32, dy: f32, strength: f32) {
        let Some(p) = path else { return };
        let s = self.s;
        let b = p.bounds();
        let r = (radius * s).max(1.0);
        let pad = (r * 2.0).ceil() + 2.0;
        let x0 = (((b.left() + dx) * s - pad).floor().max(0.0)) as i32;
        let y0 = (((b.top() + dy) * s - pad).floor().max(0.0)) as i32;
        let x1 = (((b.right() + dx) * s + pad).ceil().min(self.w() as f32)) as i32;
        let y1 = (((b.bottom() + dy) * s + pad).ceil().min(self.h() as f32)) as i32;
        if x1 <= x0 || y1 <= y0 {
            return;
        }
        let (w, h) = ((x1 - x0) as u32, (y1 - y0) as u32);
        let Some(mut m) = Mask::new(w, h) else { return };
        m.fill_path(
            p,
            FillRule::Winding,
            true,
            Transform::from_scale(s, s).post_translate(dx * s - x0 as f32, dy * s - y0 as f32),
        );
        let mut buf = m.data().to_vec();
        blur(&mut buf, w as usize, h as usize, r);
        let stride = self.w() as usize * 4;
        let data = self.pm.data_mut();
        for yy in 0..h as usize {
            let row = (y0 as usize + yy) * stride + x0 as usize * 4;
            for xx in 0..w as usize {
                let c = buf[yy * w as usize + xx];
                if c == 0 {
                    continue;
                }
                let keep = 255 - (c as f32 * strength).min(255.0) as u32;
                let px = &mut data[row + xx * 4..row + xx * 4 + 4];
                px[0] = (px[0] as u32 * keep / 255) as u8;
                px[1] = (px[1] as u32 * keep / 255) as u8;
                px[2] = (px[2] as u32 * keep / 255) as u8;
            }
        }
    }

    /// Text with its baseline at `y`, starting at `x`. Returns the width drawn.
    pub fn text(&mut self, font: &Font, size: f32, x: f32, y: f32, text: &str, col: Col) -> f32 {
        self.text_tracked(font, size, x, y, text, col, 0.0)
    }

    /// Like `text`, with `track` extra logical pixels between letters.
    #[allow(clippy::too_many_arguments)]
    pub fn text_tracked(
        &mut self,
        font: &Font,
        size: f32,
        x: f32,
        y: f32,
        text: &str,
        col: Col,
        track: f32,
    ) -> f32 {
        let s = self.s;
        let px = size * s;
        let key_px = (px * 16.0).round() as u32;
        let px = key_px as f32 / 16.0;
        let mut pen = x * s;
        let base = (y * s).round() as i32;
        let (cw, chh) = (self.w() as i32, self.h() as i32);
        let stride = cw as usize * 4;
        let data = self.pm.data_mut();
        GLYPHS.with(|g| {
            let mut cache = g.borrow_mut();
            if cache.len() > 6000 {
                cache.clear();
            }
            for ch in text.chars() {
                let Some(gid) = font.face.glyph_index(ch) else {
                    continue;
                };
                let ix = pen.floor();
                let sub = (((pen - ix) * SUBPX).floor() as u8).min(SUBPX as u8 - 1);
                let glyph = cache
                    .entry((font.id, gid.0, key_px, sub))
                    .or_insert_with(|| glyph_mask(font, gid, px, sub));
                if let Some(gl) = glyph {
                    let (gx, gy) = (ix as i32 + gl.left, base + gl.top);
                    for yy in 0..gl.h as i32 {
                        let dy = gy + yy;
                        if dy < 0 || dy >= chh {
                            continue;
                        }
                        for xx in 0..gl.w as i32 {
                            let dx = gx + xx;
                            if dx < 0 || dx >= cw {
                                continue;
                            }
                            let c = gl.cov[(yy * gl.w as i32 + xx) as usize] as u32;
                            if c == 0 {
                                continue;
                            }
                            let a = c * col.a as u32 / 255;
                            let i = dy as usize * stride + dx as usize * 4;
                            let p = &mut data[i..i + 4];
                            p[0] = ((col.r as u32 * a + p[0] as u32 * (255 - a)) / 255) as u8;
                            p[1] = ((col.g as u32 * a + p[1] as u32 * (255 - a)) / 255) as u8;
                            p[2] = ((col.b as u32 * a + p[2] as u32 * (255 - a)) / 255) as u8;
                            p[3] = (a + p[3] as u32 * (255 - a) / 255).min(255) as u8;
                        }
                    }
                }
                pen += font.face.glyph_hor_advance(gid).unwrap_or(0) as f32 * px / font.upm
                    + track * s;
            }
        });
        pen / s - x
    }

    /// Text placed in the box (x, y, w, h): vertically centred on its capital letters.
    #[allow(clippy::too_many_arguments)]
    pub fn text_in(
        &mut self,
        font: &Font,
        size: f32,
        x: f32,
        y: f32,
        w: f32,
        h: f32,
        align: Align,
        text: &str,
        col: Col,
        track: f32,
    ) {
        let tw = font.width(size, text, track);
        let tx = match align {
            Align::Left => x,
            Align::Center => x + (w - tw) / 2.0,
        };
        let base = y + (h + font.cap_h(size)) / 2.0;
        self.text_tracked(font, size, tx, base, text, col, track);
    }

    /// Run `f(x, y, pixel)` for every device pixel of the logical rectangle; `pixel` is RGBA (opaque canvas).
    /// Large areas are split over the processor's cores.
    pub fn shade(
        &mut self,
        x: f32,
        y: f32,
        w: f32,
        h: f32,
        f: impl Fn(i32, i32, &mut [u8]) + Sync,
    ) {
        let s = self.s;
        let x0 = ((x * s).round() as i32).clamp(0, self.w() as i32) as usize;
        let y0 = ((y * s).round() as i32).clamp(0, self.h() as i32) as usize;
        let x1 = (((x + w) * s).round() as i32).clamp(0, self.w() as i32) as usize;
        let y1 = (((y + h) * s).round() as i32).clamp(0, self.h() as i32) as usize;
        if x1 <= x0 || y1 <= y0 {
            return;
        }
        let stride = self.w() as usize * 4;
        let rows = &mut self.pm.data_mut()[y0 * stride..y1 * stride];
        let band = |first: usize, part: &mut [u8]| {
            for (i, row) in part.chunks_exact_mut(stride).enumerate() {
                let py = (first + i) as i32;
                for px in x0..x1 {
                    f(px as i32, py, &mut row[px * 4..px * 4 + 4]);
                }
            }
        };
        let threads = if (x1 - x0) * (y1 - y0) < 40_000 {
            1
        } else {
            std::thread::available_parallelism()
                .map(|n| n.get())
                .unwrap_or(1)
                .min(8)
        };
        if threads <= 1 {
            band(y0, rows);
            return;
        }
        let per = (y1 - y0).div_ceil(threads);
        std::thread::scope(|sc| {
            for (i, part) in rows.chunks_mut(per * stride).enumerate() {
                let band = &band;
                sc.spawn(move || band(y0 + i * per, part));
            }
        });
    }

    /// Copy the same-sized canvas `src` over this one.
    pub fn copy_from(&mut self, src: &Canvas) {
        self.pm.data_mut().copy_from_slice(src.pm.data());
    }
}

/// Blend straight colour `c` with coverage `a` (0..1) onto an opaque pixel.
pub fn over(p: &mut [u8], c: Col, a: f32) {
    let a = (a * c.a as f32 / 255.0).clamp(0.0, 1.0);
    p[0] = (c.r as f32 * a + p[0] as f32 * (1.0 - a) + 0.5) as u8;
    p[1] = (c.g as f32 * a + p[1] as f32 * (1.0 - a) + 0.5) as u8;
    p[2] = (c.b as f32 * a + p[2] as f32 * (1.0 - a) + 0.5) as u8;
    p[3] = 255;
}

/// Add light `c` scaled by `a` to a pixel.
pub fn add(p: &mut [u8], c: Col, a: f32) {
    let a = a.max(0.0);
    p[0] = (p[0] as f32 + c.r as f32 * a).min(255.0) as u8;
    p[1] = (p[1] as f32 + c.g as f32 * a).min(255.0) as u8;
    p[2] = (p[2] as f32 + c.b as f32 * a).min(255.0) as u8;
}

/// Three box blurs (close to a Gaussian of about `radius` pixels) on a one-channel image.
pub fn blur(buf: &mut [u8], w: usize, h: usize, radius: f32) {
    let r = (radius * 0.6).round().max(1.0) as usize;
    let mut tmp = vec![0u8; buf.len()];
    for _ in 0..3 {
        // horizontal: buf -> tmp
        for y in 0..h {
            let row = &buf[y * w..(y + 1) * w];
            let out = &mut tmp[y * w..(y + 1) * w];
            let mut sum = 0u32;
            let win = (2 * r + 1) as u32;
            for i in 0..=r.min(w - 1) {
                sum += row[i] as u32;
            }
            for x in 0..w {
                out[x] = (sum / win) as u8;
                if x + r + 1 < w {
                    sum += row[x + r + 1] as u32;
                }
                if x >= r {
                    sum -= row[x - r] as u32;
                }
            }
        }
        // vertical: tmp -> buf
        let win = (2 * r + 1) as u32;
        let mut col = vec![0u32; w];
        for y in 0..=r.min(h - 1) {
            for x in 0..w {
                col[x] += tmp[y * w + x] as u32;
            }
        }
        for y in 0..h {
            for x in 0..w {
                buf[y * w + x] = (col[x] / win) as u8;
            }
            if y + r + 1 < h {
                for x in 0..w {
                    col[x] += tmp[(y + r + 1) * w + x] as u32;
                }
            }
            if y >= r {
                for x in 0..w {
                    col[x] -= tmp[(y - r) * w + x] as u32;
                }
            }
        }
    }
}

// ---- PNG (previews; stored, not compressed, so no extra code is needed) --------------------------

pub fn write_png(path: &std::path::Path, w: u32, h: u32, rgba: &[u8]) -> std::io::Result<()> {
    fn crc(data: &[u8], mut c: u32) -> u32 {
        for &b in data {
            c ^= b as u32;
            for _ in 0..8 {
                c = if c & 1 != 0 {
                    0xEDB8_8320 ^ (c >> 1)
                } else {
                    c >> 1
                };
            }
        }
        c
    }
    fn chunk(out: &mut Vec<u8>, kind: &[u8; 4], data: &[u8]) {
        out.extend_from_slice(&(data.len() as u32).to_be_bytes());
        out.extend_from_slice(kind);
        out.extend_from_slice(data);
        let c = crc(data, crc(kind, 0xFFFF_FFFF)) ^ 0xFFFF_FFFF;
        out.extend_from_slice(&c.to_be_bytes());
    }
    let stride = w as usize * 4;
    let mut raw = Vec::with_capacity((stride + 1) * h as usize);
    for y in 0..h as usize {
        raw.push(0);
        raw.extend_from_slice(&rgba[y * stride..(y + 1) * stride]);
    }
    let mut z = vec![0x78, 0x01];
    let (mut a, mut b) = (1u32, 0u32);
    for &x in &raw {
        a = (a + x as u32) % 65521;
        b = (b + a) % 65521;
    }
    let mut blocks = raw.chunks(65535).peekable();
    while let Some(c) = blocks.next() {
        z.push(blocks.peek().is_none() as u8);
        z.extend_from_slice(&(c.len() as u16).to_le_bytes());
        z.extend_from_slice(&(!(c.len() as u16)).to_le_bytes());
        z.extend_from_slice(c);
    }
    z.extend_from_slice(&(b << 16 | a).to_be_bytes());
    let mut out = vec![0x89, b'P', b'N', b'G', 0x0D, 0x0A, 0x1A, 0x0A];
    let mut ihdr = Vec::new();
    ihdr.extend_from_slice(&w.to_be_bytes());
    ihdr.extend_from_slice(&h.to_be_bytes());
    ihdr.extend_from_slice(&[8, 6, 0, 0, 0]);
    chunk(&mut out, b"IHDR", &ihdr);
    chunk(&mut out, b"IDAT", &z);
    chunk(&mut out, b"IEND", &[]);
    std::fs::write(path, out)
}
