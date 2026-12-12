//! `inFamous.exe`: the launcher. One window with the game's settings (the same ones as the in-game
//! Settings menu, pause menu > Settings) and a Play button. Play writes them to `settings.ini` and
//! starts the game the way `installer/launch.txt` says, without a console window.
//!
//! The window is drawn by this program (model.rs: settings, ui.rs: layout and input, art.rs: the
//! artwork, gfx.rs: drawing, win.rs: the Windows window), so it looks the same everywhere.
//!
//! `inFamous.exe --play` skips the window and starts the game straight away.
//!
//! Dev builds (infamous-recomp/play_pgo.cmd): `infamous-launch.exe --settings-only --cwd <dir> --exe <game exe>`
//! shows the same window, saves `<dir>/settings.ini` and exits 0 on Play (the script then starts the
//! game itself), or exits 1 when the window is closed. Defaults come from the calling script's environment.
//!
//! `--screenshot <file.png>` paints the window into a PNG and exits (no window; works on any system).
//! With it: `--scale <n>` (1 = 100 %), `--monitor <W>x<H>` (the monitor size to assume) and
//! `--do "<steps>"`, steps separated by `;`: `move:x,y`, `click:x,y`, `down:x,y`, `up:x,y`,
//! `key:Tab|BackTab|Left|Right|Up|Down|Enter|Space|Esc|Home|End`, `features:dlss+fsr`, `time:<ms>`, `flash:<ms into a lightning flash>`.
#![cfg_attr(all(windows, not(test)), windows_subsystem = "windows")]
// Off Windows only the settings and the painting are used (tests, --screenshot).
#![cfg_attr(not(windows), allow(dead_code))]

mod art;
mod gfx;
mod model;
mod ui;
#[cfg(windows)]
mod win;

use model::{message, Features, Launch, State};

fn arg_value<'a>(argv: &'a [String], name: &str) -> Option<&'a str> {
    argv.iter()
        .position(|a| a == name)
        .and_then(|i| argv.get(i + 1))
        .map(|s| s.as_str())
}

/// `--screenshot`: paint the window as it would look and write it to `out`.
fn screenshot(launch: Launch, argv: &[String], out: &str) -> Result<(), String> {
    let scale: f32 = arg_value(argv, "--scale")
        .and_then(|v| v.parse().ok())
        .unwrap_or(1.0);
    let mut state = State::new(launch);
    if state.features.is_none() {
        let f = model::scan_features(&state.launch.exe, &state.launch.cache_path());
        state.set_features(f);
    }
    let mut u = ui::Ui::new(state, scale);
    u.animate = false;
    u.set_monitor(arg_value(argv, "--monitor").and_then(ui::parse_res));
    let xy = |v: &str| -> Option<(f32, f32)> {
        let (a, b) = v.split_once(',')?;
        Some((a.trim().parse().ok()?, b.trim().parse().ok()?))
    };
    for step in arg_value(argv, "--do").unwrap_or("").split(';') {
        let step = step.trim();
        if step.is_empty() {
            continue;
        }
        let (cmd, val) = step.split_once(':').unwrap_or((step, ""));
        let bad = || format!("--do: cannot read \"{step}\"");
        match cmd {
            "move" => {
                let (x, y) = xy(val).ok_or_else(bad)?;
                u.mouse_move(x, y);
            }
            "down" | "up" | "click" => {
                let (x, y) = xy(val).ok_or_else(bad)?;
                u.mouse_move(x, y);
                if cmd != "up" {
                    u.mouse_down(x, y);
                }
                if cmd != "down" {
                    u.mouse_up(x, y);
                }
            }
            "key" => {
                use ui::Key::*;
                let k = match val {
                    "Tab" => Tab,
                    "BackTab" => BackTab,
                    "Left" => Left,
                    "Right" => Right,
                    "Up" => Up,
                    "Down" => Down,
                    "Enter" => Enter,
                    "Space" => Space,
                    "Esc" => Esc,
                    "Home" => Home,
                    "End" => End,
                    _ => return Err(bad()),
                };
                u.key(k);
            }
            "features" => u.set_features(Features {
                dlss: val.contains("dlss"),
                fsr: val.contains("fsr"),
            }),
            "time" => {
                u.animate = true;
                u.tick(val.parse().map_err(|_| bad())?);
            }
            "flash" => u.show_flash(val.parse().map_err(|_| bad())?),
            _ => return Err(bad()),
        }
    }
    let (w, h) = u.size();
    let t0 = std::time::Instant::now();
    u.paint();
    if std::env::var_os("LAUNCHER_TIMING").is_some() {
        eprintln!("first paint {:?}", t0.elapsed());
    }
    let rgba = u.paint().to_vec();
    gfx::write_png(std::path::Path::new(out), w, h, &rgba).map_err(|e| format!("{out}: {e}"))
}

fn main() {
    let argv: Vec<String> = std::env::args().skip(1).collect();
    let loaded = if argv.iter().any(|a| a == "--settings-only") {
        Launch::from_args(&argv)
    } else {
        Launch::load()
    };
    let launch = match loaded {
        Ok(l) => l,
        Err(e) => {
            message(&e);
            std::process::exit(1);
        }
    };
    if let Some(out) = arg_value(&argv, "--screenshot") {
        if let Err(e) = screenshot(launch, &argv, out) {
            eprintln!("{e}");
            std::process::exit(1);
        }
        return;
    }
    if !launch.settings_only && argv.iter().any(|a| a == "--play" || a == "-play") {
        if let Err(e) = launch.start() {
            message(&e);
            std::process::exit(1);
        }
        return;
    }
    let settings_only = launch.settings_only;
    #[cfg(windows)]
    let played = win::run(State::new(launch));
    #[cfg(not(windows))]
    let played = {
        // No window off Windows (development only): behave like Play with the saved settings.
        let mut s = State::new(launch);
        match s.play() {
            Ok(()) => true,
            Err(e) => {
                message(&e);
                false
            }
        }
    };
    if settings_only && !played {
        std::process::exit(1);
    }
}
