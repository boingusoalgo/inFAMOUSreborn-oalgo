//! The launcher's artwork. All of it is generated here from shapes and noise (a storm over a made-up
//! city skyline, lightning, comic-print dots and ink): no image files, nothing taken from the game.

use crate::gfx::*;
use tiny_skia::{FillRule, Mask, Path, Transform};

// ---- palette ----------------------------------------------------------------------------------

pub const INK: Col = rgb(0x05070B);
pub const BG: Col = rgb(0x090C12);
pub const PANEL: Col = rgb(0x0E141D);
pub const PANEL_LO: Col = rgb(0x0A0F16);
pub const LINE: Col = rgb(0x223247);
pub const TRACK: Col = rgb(0x06090E);
pub const BLUE: Col = rgb(0x2FA8FF);
pub const BLUE_HI: Col = rgb(0x8FDBFF);
pub const BLUE_LO: Col = rgb(0x1273D0);
pub const BLUE_DEEP: Col = rgb(0x0B3F73);
pub const SPARK: Col = rgb(0xEAF8FF);
pub const PAPER: Col = rgb(0xE9DEB6);
pub const TEXT: Col = rgb(0xE6ECF3);
pub const DIM: Col = rgb(0x566477);
pub const RED: Col = rgb(0xE5483A);

/// Height of the picture at the top of the window.
pub const HERO_H: f32 = 196.0;

// ---- lightning --------------------------------------------------------------------------------

/// A jagged line from `a` to `b` (midpoint displacement); `rough` = sideways wander as a share of the length.
pub fn jagged(
    rng: &mut Rng,
    a: (f32, f32),
    b: (f32, f32),
    rough: f32,
    levels: u32,
) -> Vec<(f32, f32)> {
    let mut pts = vec![a, b];
    let mut amp = rough;
    for _ in 0..levels {
        let mut next = Vec::with_capacity(pts.len() * 2);
        for w in pts.windows(2) {
            let (p, q) = (w[0], w[1]);
            let (dx, dy) = (q.0 - p.0, q.1 - p.1);
            let len = (dx * dx + dy * dy).sqrt().max(0.001);
            let off = rng.range(-1.0, 1.0) * amp * len;
            let t = rng.range(0.38, 0.62);
            next.push(p);
            next.push((p.0 + dx * t - dy / len * off, p.1 + dy * t + dx / len * off));
        }
        next.push(*pts.last().unwrap());
        pts = next;
        amp *= 0.82;
    }
    pts
}

/// A solid shape following `pts`, `w0` wide at the start and `w1` at the end.
pub fn ribbon(pts: &[(f32, f32)], w0: f32, w1: f32) -> Option<Path> {
    let n = pts.len();
    if n < 2 {
        return None;
    }
    let (mut left, mut right) = (Vec::with_capacity(n), Vec::with_capacity(n));
    for i in 0..n {
        let p = pts[i];
        let a = pts[i.saturating_sub(1)];
        let b = pts[(i + 1).min(n - 1)];
        let (dx, dy) = (b.0 - a.0, b.1 - a.1);
        let len = (dx * dx + dy * dy).sqrt().max(0.001);
        let (nx, ny) = (-dy / len, dx / len);
        let t = i as f32 / (n - 1) as f32;
        // comic lightning: thick-thin, a little wider at every other corner
        let wob = if i % 2 == 1 { 1.25 } else { 0.8 };
        let hw = (w0 + (w1 - w0) * t) * 0.5 * wob;
        left.push((p.0 + nx * hw, p.1 + ny * hw));
        right.push((p.0 - nx * hw, p.1 - ny * hw));
    }
    right.reverse();
    left.extend(right);
    poly(&left)
}

/// Draw one bolt: wide blue haze, tighter light, white-hot core.
pub fn draw_bolt(c: &mut Canvas, pts: &[(f32, f32)], w0: f32, w1: f32, power: f32) {
    let shape = ribbon(pts, w0, w1);
    c.glow(&shape, None, 18.0, BLUE_LO, 1.5 * power);
    c.glow(&shape, None, 6.0, BLUE, 1.3 * power);
    c.glow(&shape, None, 2.0, BLUE_HI, 1.0 * power);
    c.fill(&shape, SPARK.a(power.min(1.0)));
}

/// The main strike of the picture with its side branches; `seed` changes its shape.
pub fn strike(c: &mut Canvas, seed: u64, from: (f32, f32), to: (f32, f32), power: f32) {
    let mut rng = Rng::new(seed);
    let main = jagged(&mut rng, from, to, 0.16, 4);
    // branches leave the main bolt and die out
    let n = main.len();
    for k in 0..4 {
        let i = (n as f32 * (0.15 + 0.2 * k as f32)) as usize;
        if i + 1 >= n {
            break;
        }
        let p = main[i];
        let side = if k % 2 == 0 { 1.0 } else { -1.0 };
        let len = rng.range(34.0, 70.0) * (1.0 - 0.12 * k as f32);
        let ang = rng.range(0.5, 1.0) * side;
        let (dx, dy) = (to.0 - from.0, to.1 - from.1);
        let l = (dx * dx + dy * dy).sqrt().max(0.001);
        let (ux, uy) = (dx / l, dy / l);
        let (bx, by) = (
            ux * ang.cos() - uy * ang.sin(),
            ux * ang.sin() + uy * ang.cos(),
        );
        let q = (p.0 + bx * len, p.1 + by * len);
        let br = jagged(&mut rng, p, q, 0.2, 3);
        draw_bolt(c, &br, 2.6, 0.4, power * 0.75);
        if rng.chance(0.6) {
            let j = br.len() / 2;
            let q2 = (
                br[j].0 + bx * len * 0.35 - by * len * 0.3 * side,
                br[j].1 + by * len * 0.4,
            );
            let tw = jagged(&mut rng, br[j], q2, 0.22, 2);
            draw_bolt(c, &tw, 1.6, 0.3, power * 0.55);
        }
    }
    draw_bolt(c, &main, 6.5, 2.2, power);
}

// ---- the city ---------------------------------------------------------------------------------

struct Layer {
    col: Col,
    /// base line (where the buildings stand)
    base: f32,
    min_h: f32,
    max_h: f32,
    min_w: f32,
    max_w: f32,
    lit: f32,
    detail: bool,
}

/// `scale_at(x)`: how tall buildings may get at `x` (1 = the layer's normal heights).
fn skyline_layer(
    c: &mut Canvas,
    rng: &mut Rng,
    x0: f32,
    x1: f32,
    ly: &Layer,
    scale_at: &dyn Fn(f32) -> f32,
) {
    let mut x = x0 - rng.range(0.0, 20.0);
    while x < x1 {
        let w = rng.range(ly.min_w, ly.max_w);
        // a few towers, mostly low blocks
        let tall = rng.chance(0.22);
        let k = scale_at(x + w / 2.0);
        let h = if tall {
            rng.range(ly.max_h * 0.7, ly.max_h)
        } else {
            rng.range(ly.min_h, ly.max_h * 0.62)
        } * k;
        let tall = tall && k > 0.8;
        let top = ly.base - h;
        c.rect(x, top, w, h + 2.0, ly.col);
        // roof shapes
        let kind = rng.next() % 8;
        match kind {
            0 | 1 if w > 16.0 => {
                // stepped top
                let sw = w * rng.range(0.45, 0.7);
                let sh = rng.range(5.0, 14.0);
                let sx = x + (w - sw) * rng.range(0.2, 0.8);
                c.rect(sx, top - sh, sw, sh, ly.col);
                if rng.chance(0.5) {
                    c.rect(
                        sx + sw * 0.5 - 0.75,
                        top - sh - rng.range(8.0, 20.0),
                        1.5,
                        22.0,
                        ly.col,
                    );
                }
            }
            2 if ly.detail => {
                // water tank on legs
                let tx = x + rng.range(3.0, (w - 12.0).max(4.0));
                c.rect(tx + 1.0, top - 6.0, 1.2, 6.0, ly.col);
                c.rect(tx + 7.8, top - 6.0, 1.2, 6.0, ly.col);
                c.rect(tx, top - 14.0, 10.0, 8.5, ly.col);
                c.fill(
                    &poly(&[
                        (tx - 1.0, top - 14.0),
                        (tx + 5.0, top - 18.5),
                        (tx + 11.0, top - 14.0),
                    ]),
                    ly.col,
                );
            }
            3 => {
                // slanted roof
                let d = rng.range(4.0, 10.0);
                let flip = rng.chance(0.5);
                let pts = if flip {
                    [
                        (x, top),
                        (x + w, top - d),
                        (x + w, top + 1.0),
                        (x, top + 1.0),
                    ]
                } else {
                    [
                        (x, top - d),
                        (x + w, top),
                        (x + w, top + 1.0),
                        (x, top + 1.0),
                    ]
                };
                c.fill(&poly(&pts), ly.col);
            }
            4 if tall => {
                // spire
                let cx = x + w / 2.0;
                c.fill(
                    &poly(&[
                        (cx - w * 0.28, top),
                        (cx, top - rng.range(14.0, 26.0)),
                        (cx + w * 0.28, top),
                    ]),
                    ly.col,
                );
                c.rect(cx - 0.6, top - 34.0, 1.2, 34.0, ly.col);
            }
            5 if ly.detail => {
                // aerials
                for _ in 0..(1 + rng.next() % 3) {
                    let ax = x + rng.range(2.0, w - 2.0);
                    c.rect(ax, top - rng.range(6.0, 16.0), 1.0, 16.0, ly.col);
                }
            }
            _ => {}
        }
        // windows
        if ly.lit > 0.0 && w > 9.0 && h > 14.0 {
            let (cw, chh) = (2.0, 2.6);
            let (gx, gy) = (5.0, 6.5);
            let cols = ((w - 5.0) / gx).floor() as i32;
            let rows = ((h - 6.0) / gy).floor() as i32;
            let warm = rng.chance(0.75);
            for r in 0..rows {
                // some floors are dark, some mostly lit
                let floor_lit = ly.lit * rng.range(0.2, 1.6);
                for q in 0..cols {
                    if rng.chance(floor_lit) {
                        let col = if warm { rgb(0xF4C56A) } else { rgb(0x9AD4FF) };
                        let a = rng.range(0.25, 0.85);
                        c.rect(
                            x + 3.5 + q as f32 * gx,
                            top + 5.0 + r as f32 * gy,
                            cw,
                            chh,
                            col.a(a),
                        );
                    }
                }
            }
        }
        x += w + if rng.chance(0.3) {
            rng.range(1.0, 5.0)
        } else {
            0.0
        };
    }
}

/// A suspension bridge in the distance, deck at `deck_y` from `x0` to `x1`.
fn bridge(c: &mut Canvas, x0: f32, x1: f32, deck_y: f32, tower_h: f32, col: Col) {
    let span = x1 - x0;
    let t0 = x0 + span * 0.24;
    let t1 = x0 + span * 0.76;
    let top = deck_y - tower_h;
    c.rect(x0, deck_y, span, 3.0, col);
    c.rect(x0, deck_y + 3.0, span, 1.0, col.a(0.6));
    for t in [t0, t1] {
        c.rect(t - 3.5, top, 2.2, tower_h + 16.0, col);
        c.rect(t + 1.3, top, 2.2, tower_h + 16.0, col);
        c.rect(t - 3.5, top + 2.0, 7.0, 2.0, col);
        c.rect(t - 3.5, top + tower_h * 0.45, 7.0, 1.6, col);
    }
    // main cables: side spans fall to the deck, the middle hangs
    let cable = |c: &mut Canvas, xa: f32, ya: f32, xb: f32, yb: f32, sag: f32| {
        let mut pts = Vec::new();
        for i in 0..=24 {
            let t = i as f32 / 24.0;
            let y = ya + (yb - ya) * t + sag * 4.0 * t * (1.0 - t);
            pts.push((xa + (xb - xa) * t, y));
        }
        c.stroke(&polyline(&pts), 1.1, col);
        // hangers
        for i in (1..24).step_by(2) {
            let (px, py) = pts[i];
            if deck_y - py > 2.0 {
                c.rect(px, py, 0.6, deck_y - py, col.a(0.8));
            }
        }
    };
    cable(c, x0, deck_y - 1.0, t0, top + 1.0, tower_h * 0.18);
    cable(c, t0, top + 1.0, t1, top + 1.0, tower_h * 0.86);
    cable(c, t1, top + 1.0, x1, deck_y - 1.0, tower_h * 0.18);
}

/// A lattice power pylon standing on `base`, with its top at (`cx`, `top`).
fn pylon(c: &mut Canvas, cx: f32, base: f32, top: f32, col: Col) -> [(f32, f32); 2] {
    let h = base - top;
    let hw = h * 0.16;
    let leg =
        |c: &mut Canvas, a: (f32, f32), b: (f32, f32), w: f32| c.stroke(&polyline(&[a, b]), w, col);
    leg(c, (cx - hw, base), (cx - hw * 0.25, top + h * 0.12), 1.6);
    leg(c, (cx + hw, base), (cx + hw * 0.25, top + h * 0.12), 1.6);
    c.rect(cx - 0.8, top, 1.6, h * 0.14, col);
    // bracing
    let n = 6;
    for i in 0..n {
        let t0 = i as f32 / n as f32;
        let t1 = (i + 1) as f32 / n as f32;
        let y0 = base - (h * 0.88) * t0;
        let y1 = base - (h * 0.88) * t1;
        let w0 = hw * (1.0 - 0.75 * t0);
        let w1 = hw * (1.0 - 0.75 * t1);
        leg(c, (cx - w0, y0), (cx + w1, y1), 0.8);
        leg(c, (cx + w0, y0), (cx - w1, y1), 0.8);
    }
    // two cross arms
    let arm1 = top + h * 0.14;
    let arm2 = top + h * 0.32;
    let (a1, a2) = (h * 0.34, h * 0.26);
    for (y, a) in [(arm1, a1), (arm2, a2)] {
        c.fill(
            &poly(&[
                (cx - a, y),
                (cx + a, y),
                (cx + hw * 0.3, y + 3.2),
                (cx - hw * 0.3, y + 3.2),
            ]),
            col,
        );
        c.rect(cx - a, y, 1.0, 4.5, col);
        c.rect(cx + a - 1.0, y, 1.0, 4.5, col);
    }
    [(cx - a1, arm1 + 4.0), (cx + a1, arm1 + 4.0)]
}

fn wire(c: &mut Canvas, a: (f32, f32), b: (f32, f32), sag: f32, col: Col) {
    let mut pts = Vec::new();
    for i in 0..=28 {
        let t = i as f32 / 28.0;
        pts.push((
            a.0 + (b.0 - a.0) * t,
            a.1 + (b.1 - a.1) * t + sag * 4.0 * t * (1.0 - t),
        ));
    }
    c.stroke(&polyline(&pts), 0.9, col);
}

// ---- hero picture -----------------------------------------------------------------------------

/// Where the big bolt hits (top of the tall mast).
pub const STRIKE_TO: (f32, f32) = (706.0, 62.0);
pub const STRIKE_FROM: (f32, f32) = (742.0, -6.0);

/// The storm sky behind everything in the hero picture. `flash` (0..1) lights the clouds up.
fn sky(c: &mut Canvas, w: f32, flash: f32) {
    let s = c.s;
    let top = rgb(0x03050A);
    let low = rgb(0x0B2A4A);
    let cloud_hi = rgb(0x1B3F63);
    let (sx, sy) = STRIKE_TO;
    let clouds = Field::new(w, HERO_H, 3.0, |x, y| fbm(x / 150.0 + 3.1, y / 62.0, 7, 4));
    let dark = Field::new(w, HERO_H, 3.0, |x, y| fbm(x / 60.0, y / 30.0 + 9.0, 21, 3));
    c.shade(0.0, 0.0, w, HERO_H, |px, py, p| {
        let (x, y) = (px as f32 / s, py as f32 / s);
        let t = (y / HERO_H).clamp(0.0, 1.0);
        let mut col = top.mix(low, t * t * 0.9 + t * 0.1);
        // storm clouds: big soft shapes, lit from below/inside
        let n = clouds.at(x, y);
        let cl = smoothstep(0.42, 0.74, n) * (1.0 - smoothstep(0.55, 0.98, t));
        col = col.mix(cloud_hi, cl * (0.55 + 0.45 * flash));
        let n2 = dark.at(x, y);
        col = col.mix(rgb(0x02040A), smoothstep(0.52, 0.8, n2) * 0.45 * (1.0 - t));
        over(p, col, 1.0);
        // light around the strike
        let d = ((x - sx).powi(2) + ((y - sy) * 1.5).powi(2)).sqrt();
        let g = (1.0 - d / 330.0).max(0.0);
        add(p, BLUE_LO, g * g * (0.42 + 0.5 * flash));
        // horizon haze
        add(p, rgb(0x0E4C86), smoothstep(0.55, 1.0, t) * 0.16);
        // printed dots (45 degree screen), denser towards the light
        let cell = 6.0;
        let (u, v) = ((x + y) * 0.7071 / cell, (x - y) * 0.7071 / cell);
        let (fu, fv) = (u - u.floor() - 0.5, v - v.floor() - 0.5);
        let dd = (fu * fu + fv * fv).sqrt();
        let amount = (g * 0.75 + smoothstep(0.45, 1.0, t) * 0.4 + cl * 0.25).min(0.95);
        let r = 0.55 * amount.sqrt();
        let cov = smoothstep(r + 0.5 / (cell * s), r - 0.5 / (cell * s), dd);
        add(p, rgb(0x2A7FCC), cov * (0.18 + 0.22 * flash));
        // grain
        let gr = hash2(px, py, 5) - 0.5;
        add(p, rgb(0x101820), gr.max(0.0) * 0.5);
    });
    // rain: thin slanted streaks
    let mut rng = Rng::new(99);
    for _ in 0..90 {
        let x = rng.range(-20.0, w + 20.0);
        let y = rng.range(-10.0, HERO_H - 30.0);
        let len = rng.range(10.0, 30.0);
        let a = rng.range(0.03, 0.10);
        c.stroke(
            &polyline(&[(x, y), (x - len * 0.26, y + len)]),
            0.7,
            rgb(0x9CCBF2).a(a),
        );
    }
}

/// The whole picture at the top of the window (sky, city, lightning, title). Drawn once per size;
/// `flash` > 0 draws the storm lit up (used for the occasional flicker).
pub fn hero(c: &mut Canvas, f: &Fonts, w: f32, flash: f32) {
    sky(c, w, flash);
    let mut rng = Rng::new(20_09);
    let horizon = HERO_H - 6.0;
    // the river gap with the bridge, between the title and the big strike
    let (gap0, gap1) = (436.0, 618.0);
    let gap = move |x: f32, low: f32| -> f32 {
        let d = smoothstep(gap0 - 26.0, gap0 + 8.0, x) * smoothstep(gap1 + 26.0, gap1 - 8.0, x);
        1.0 - d * (1.0 - low)
    };
    // the title sits on the left: keep the roofs under it low
    let under_title = |x: f32| 0.55 + 0.45 * smoothstep(300.0, 470.0, x);

    // far: hazy blocks and the bridge
    let far = rgb(0x0D2740).mix(rgb(0x1A4A75), flash * 0.6);
    skyline_layer(
        c,
        &mut rng,
        0.0,
        w,
        &Layer {
            col: far,
            base: horizon,
            min_h: 22.0,
            max_h: 78.0,
            min_w: 10.0,
            max_w: 26.0,
            lit: 0.0,
            detail: false,
        },
        &|x| gap(x, 0.0) * under_title(x),
    );
    let (bx0, bx1, deck) = (gap0 - 30.0, gap1 + 30.0, horizon - 30.0);
    bridge(c, bx0, bx1, deck, 64.0, far.mix(rgb(0x0A1E33), 0.35));
    // water under it: a few light streaks
    let mut wr = Rng::new(3);
    for _ in 0..16 {
        let x = wr.range(gap0 + 4.0, gap1 - 30.0);
        let y = wr.range(deck + 12.0, HERO_H - 8.0);
        c.rect(
            x,
            y,
            wr.range(8.0, 26.0),
            1.0,
            rgb(0x3C8DD0).a(wr.range(0.10, 0.28)),
        );
    }

    // middle
    let mid = rgb(0x081726).mix(rgb(0x0F2E4C), flash * 0.6);
    skyline_layer(
        c,
        &mut rng,
        0.0,
        w,
        &Layer {
            col: mid,
            base: horizon + 2.0,
            min_h: 26.0,
            max_h: 112.0,
            min_w: 16.0,
            max_w: 38.0,
            lit: 0.13,
            detail: true,
        },
        &|x| gap(x, 0.16) * under_title(x),
    );

    // the mast the lightning hits: a tall tower in the middle distance
    let (mx, my) = STRIKE_TO;
    c.rect(mx - 15.0, my + 46.0, 30.0, HERO_H - my - 46.0, mid);
    c.rect(mx - 10.0, my + 30.0, 20.0, 18.0, mid);
    c.fill(
        &poly(&[
            (mx - 7.0, my + 30.0),
            (mx - 1.2, my + 8.0),
            (mx + 1.2, my + 8.0),
            (mx + 7.0, my + 30.0),
        ]),
        mid,
    );
    c.rect(mx - 0.7, my, 1.4, 10.0, mid);
    c.rect(mx - 4.0, my + 14.0, 8.0, 1.0, mid);
    c.rect(mx - 5.5, my + 22.0, 11.0, 1.0, mid);
    let mut wr = Rng::new(5);
    for r in 0..14 {
        for q in 0..5 {
            if wr.chance(0.36) {
                c.rect(
                    mx - 12.0 + q as f32 * 5.2,
                    my + 52.0 + r as f32 * 6.5,
                    2.2,
                    2.8,
                    rgb(0xF4C56A).a(wr.range(0.3, 0.8)),
                );
            }
        }
    }

    // lightning (behind the nearest buildings)
    strike(c, 7, STRIKE_FROM, STRIKE_TO, 1.0);
    // a second, distant strike on the bridge tower
    let span = bx1 - bx0;
    let tower = (bx0 + span * 0.24, deck - 64.0);
    let mut r2 = Rng::new(31);
    let far_bolt = jagged(&mut r2, (tower.0 + 26.0, -4.0), tower, 0.15, 4);
    draw_bolt(c, &far_bolt, 2.4, 0.7, 0.55 + 0.35 * flash);
    c.glow(&circle(tower.0, tower.1, 2.0), None, 7.0, BLUE_HI, 1.4);
    // spark where the big one lands
    let spark = circle(mx, my, 3.0);
    c.glow(&spark, None, 10.0, BLUE_HI, 2.2);
    c.glow(&spark, None, 3.0, SPARK, 2.0);

    // near: almost black, with roof clutter
    let near = rgb(0x03060B);
    skyline_layer(
        c,
        &mut rng,
        0.0,
        w,
        &Layer {
            col: near,
            base: HERO_H + 2.0,
            min_h: 14.0,
            max_h: 64.0,
            min_w: 22.0,
            max_w: 54.0,
            lit: 0.08,
            detail: true,
        },
        &|x| gap(x, 0.3) * (0.7 + 0.3 * smoothstep(300.0, 470.0, x)),
    );
    // power line across the front
    let p1 = pylon(c, 640.0, HERO_H + 4.0, 100.0, near);
    let p2 = pylon(c, 896.0, HERO_H + 4.0, 88.0, near);
    for k in 0..2 {
        wire(c, p1[k], p2[k], 16.0, near);
        wire(c, (p1[k].0 - 330.0, p1[k].1 + 52.0), p1[k], 12.0, near);
        wire(c, p2[k], (p2[k].0 + 200.0, p2[k].1 + 10.0), 10.0, near);
    }
    // rim light on things facing the strike
    c.glow(&circle(p1[1].0, p1[1].1, 1.5), None, 5.0, BLUE, 0.9);

    title(c, f);
    // ink edge under the picture
    c.rect(0.0, HERO_H - 3.0, w, 3.0, INK);
}

/// The bright line under the picture (drawn after the backdrop).
pub fn hero_edge(c: &mut Canvas, w: f32) {
    c.rect(0.0, HERO_H, w, 2.0, BLUE);
}

/// The title lettering (our own design: heavy slanted poster capitals, ink outline, blue block shadow).
fn title(c: &mut Canvas, f: &Fonts) {
    let (x, base) = (30.0, 106.0);
    let size = 84.0;
    let skew = 0.14;
    let word = f.display.path(size, x, base, "inFAMOUS", 1.5, skew);
    // dark cloud behind the letters so they stand off the sky
    c.shadow(&word, 26.0, 0.0, 4.0, 0.75);
    // block shadow
    let moved = |o: f32| {
        word.as_ref()
            .and_then(|p| p.clone().transform(Transform::from_translate(o, o)))
    };
    c.stroke(&moved(6.0), 5.0, INK);
    for i in (1..=6).rev() {
        c.fill(&moved(i as f32), if i == 6 { BLUE_DEEP } else { BLUE_LO });
    }
    c.stroke(&word, 6.0, INK);
    c.fill_grad(
        &word,
        (0.0, base - 70.0),
        (0.0, base),
        rgb(0xFFFFFF),
        rgb(0xBFE4FF),
    );
    // worn print: specks and scratches knocked out of the letters
    let s = c.s;
    let (ox, oy) = (((x - 4.0) * s).floor(), ((base - 80.0) * s).floor());
    let (mw, mh) = ((420.0 * s).ceil() as u32, (90.0 * s).ceil() as u32);
    if let (Some(p), Some(mut m)) = (&word, Mask::new(mw, mh)) {
        m.fill_path(
            p,
            FillRule::Winding,
            true,
            Transform::from_scale(s, s).post_translate(-ox, -oy),
        );
        let md = m.data();
        let (ox, oy) = (ox as i32, oy as i32);
        c.shade(x - 4.0, base - 80.0, 420.0, 90.0, |px, py, pix| {
            let (ix, iy) = (px - ox, py - oy);
            if ix < 0 || iy < 0 || ix >= mw as i32 || iy >= mh as i32 {
                return;
            }
            let cov = md[iy as usize * mw as usize + ix as usize] as f32 / 255.0;
            if cov <= 0.0 {
                return;
            }
            let (lx, ly) = (px as f32 / s, py as f32 / s);
            let speck = fbm(lx / 2.2, ly / 2.2, 77, 2);
            let scratch = fbm(lx / 26.0 + ly / 5.0, ly / 1.3 - lx / 7.0, 78, 2);
            let worn =
                smoothstep(0.66, 0.74, speck) * 0.85 + smoothstep(0.71, 0.77, scratch) * 0.55;
            // lower half of the letters is more worn
            let k = 0.45 + 0.55 * smoothstep(base - 60.0, base, ly);
            over(pix, rgb(0x0A1522), (worn * k * cov).min(0.9));
        });
    }

    // REBORN plate
    let (px, py, pw, ph) = (287.0, 115.0, 128.0, 34.0);
    let plate = slant(px, py, pw, ph, 9.0);
    let sh = slant(px + 4.0, py + 4.0, pw, ph, 9.0);
    c.stroke(&sh, 4.0, INK);
    c.fill(&sh, BLUE_DEEP);
    c.stroke(&plate, 4.0, INK);
    c.fill_grad(&plate, (0.0, py), (0.0, py + ph), rgb(0x58C0FF), BLUE);
    let t = f
        .display
        .path(26.0, px + 22.0, py + 27.0, "REBORN", 2.6, 0.14);
    c.fill(&t, rgb(0x04101C));

    // tag line
    c.text_tracked(
        &f.head,
        12.5,
        x + 6.0,
        136.0,
        "UNOFFICIAL PC RECOMPILATION",
        rgb(0x9CC6E8),
        2.4,
    );
}

// ---- window background and panels ---------------------------------------------------------------

/// Everything below the hero picture: dark, slightly dirty paper with faint print dots.
pub fn backdrop(c: &mut Canvas, w: f32, h: f32) {
    let s = c.s;
    let stains = Field::new(w, h, 6.0, |x, y| fbm(x / 180.0, y / 120.0, 3, 3));
    c.shade(0.0, HERO_H, w, h - HERO_H, |px, py, p| {
        let (x, y) = (px as f32 / s, py as f32 / s);
        let mut col = BG;
        // large uneven stains
        let n = stains.at(x, y);
        col = col.mix(rgb(0x0D1420), smoothstep(0.35, 0.8, n) * 0.8);
        over(p, col, 1.0);
        // cold light from the bottom right (behind Play)
        let d = ((x - w * 0.86).powi(2) + ((y - h) * 1.6).powi(2)).sqrt();
        let g = (1.0 - d / 420.0).max(0.0);
        add(p, BLUE_DEEP, g * g * 0.55);
        // print dots in that light
        let cell = 7.0;
        let (u, v) = ((x + y) * 0.7071 / cell, (x - y) * 0.7071 / cell);
        let (fu, fv) = (u - u.floor() - 0.5, v - v.floor() - 0.5);
        let dd = (fu * fu + fv * fv).sqrt();
        let r = 0.5 * (g * 0.9).sqrt();
        let cov = smoothstep(r + 0.5 / (cell * s), r - 0.5 / (cell * s), dd);
        add(p, rgb(0x1E6DB8), cov * 0.22);
        // grain
        let gr = hash2(px, py, 11) - 0.5;
        if gr > 0.0 {
            add(p, rgb(0x141A22), gr * 0.55);
        } else {
            over(p, rgb(0x000000), -gr * 0.25);
        }
    });
}

/// A comic panel with a caption box on its top edge.
pub fn panel(c: &mut Canvas, f: &Fonts, x: f32, y: f32, w: f32, h: f32, caption: &str) {
    let cut = 14.0;
    let body = cham(x, y, w, h, cut, 2 | 8);
    let sh = cham(x + 5.0, y + 5.0, w, h, cut, 2 | 8);
    c.fill(&sh, rgb(0x000000).a(0.55));
    c.fill(&body, PANEL);
    // darker towards the bottom (dithered: a plain gradient between two colours this close shows steps),
    // with faint diagonal hatching in the lower right corner (comic shading)
    let s = c.s;
    c.shade(x + 1.0, y + 1.0, w - 2.0, h - 2.0, |px, py, p| {
        let (lx, ly) = (px as f32 / s - x, py as f32 / s - y);
        // stay inside the cut corners
        if (w - lx) + ly < cut + 1.5 || lx + (h - ly) < cut + 1.5 {
            return;
        }
        let t = ly / h;
        let dither = (hash2(px, py, 23) - 0.5) * 0.3;
        over(p, PANEL_LO, (t + dither).clamp(0.0, 1.0));
        let from_bottom = h - ly;
        if from_bottom < 68.0 {
            let stripe = ((lx + ly) / 5.0).fract();
            let fade = smoothstep(68.0, 0.0, from_bottom) * smoothstep(w * 0.35, w, lx);
            if stripe < 0.22 {
                add(p, rgb(0x16304A), fade * 0.45);
            }
        }
    });
    c.stroke(&body, 1.5, LINE);
    // corner accents
    c.stroke(&polyline(&[(x + w - cut, y), (x + w, y + cut)]), 2.0, BLUE);
    c.stroke(&polyline(&[(x, y + h - cut), (x + cut, y + h)]), 2.0, BLUE);

    // caption box
    let tw = f.head.width(14.5, caption, 1.8);
    let (bx, by, bw, bh) = (x + 16.0, y - 12.0, tw + 26.0, 23.0);
    let back = slant(bx + 3.0, by + 3.0, bw, bh, 6.0);
    c.fill(&back, BLUE_LO);
    c.stroke(&back, 2.0, INK);
    let box_ = slant(bx, by, bw, bh, 6.0);
    c.stroke(&box_, 3.0, INK);
    c.fill(&box_, PAPER);
    c.text_in(
        &f.head,
        14.5,
        bx + 3.0,
        by,
        bw,
        bh,
        Align::Center,
        caption,
        rgb(0x0B0F15),
        1.8,
    );
}

/// A small filled lightning-bolt mark with its top at (x, y), `h` tall.
pub fn bolt_mark(x: f32, y: f32, h: f32) -> Option<Path> {
    let k = h / 20.0;
    poly(&[
        (x + 9.0 * k, y),
        (x, y + 11.5 * k),
        (x + 5.2 * k, y + 11.5 * k),
        (x + 2.4 * k, y + 20.0 * k),
        (x + 12.6 * k, y + 7.6 * k),
        (x + 7.0 * k, y + 7.6 * k),
        (x + 11.0 * k, y),
    ])
}

/// The app icon, `n` x `n` RGBA: a bolt on a dark tile with a blue rim.
pub fn icon_rgba(n: u32) -> Vec<u8> {
    let s = n as f32 / 64.0;
    let mut c = Canvas::new(n, n, s);
    let tile = cham(2.0, 2.0, 60.0, 60.0, 12.0, 2 | 8);
    c.fill_grad(&tile, (0.0, 0.0), (0.0, 64.0), rgb(0x132033), rgb(0x070B12));
    c.stroke(&tile, if n >= 32 { 3.0 } else { 5.0 }, BLUE);
    let b = bolt_mark(17.0, 9.0, 46.0);
    if n >= 32 {
        c.glow(&b, None, 5.0, BLUE, 1.0);
    }
    c.fill(&b, SPARK);
    // un-premultiply for the icon API
    let mut out = c.pm.data().to_vec();
    for p in out.chunks_exact_mut(4) {
        let a = p[3] as u32;
        if a > 0 && a < 255 {
            for ch in &mut p[..3] {
                *ch = ((*ch as u32 * 255) / a).min(255) as u8;
            }
        }
    }
    out
}
