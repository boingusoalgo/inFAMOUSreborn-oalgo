//! What the launcher knows without a window: how to start the game (`installer/launch.txt`), the
//! settings table (the same one as the in-game Settings menu, ps3recomp/libs/video/rsx_ui_overlay.c)
//! and `settings.ini`.

use std::collections::BTreeMap;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

pub const REPO_URL: &str = "https://github.com/whompay/inFAMOUSreborn";
pub const REPO_TEXT: &str = "github.com/whompay/inFAMOUSreborn";

// ---- launch.txt ------------------------------------------------------------------------------

pub fn message(text: &str) {
    #[cfg(windows)]
    {
        #[link(name = "user32")]
        extern "system" {
            fn MessageBoxW(
                hwnd: *mut core::ffi::c_void,
                text: *const u16,
                caption: *const u16,
                kind: u32,
            ) -> i32;
        }
        let w = |s: &str| s.encode_utf16().chain(Some(0)).collect::<Vec<u16>>();
        let (t, c) = (w(text), w("inFamous"));
        // SAFETY: both strings are NUL-terminated UTF-16; MB_OK | MB_ICONERROR.
        unsafe { MessageBoxW(core::ptr::null_mut(), t.as_ptr(), c.as_ptr(), 0x10) };
    }
    #[cfg(not(windows))]
    eprintln!("{text}");
}

pub fn resolve(root: &Path, p: &str) -> PathBuf {
    let pb = PathBuf::from(p);
    if pb.is_absolute() {
        pb
    } else {
        p.split('/')
            .filter(|s| !s.is_empty())
            .fold(root.to_path_buf(), |a, s| a.join(s))
    }
}

pub struct Launch {
    pub root: PathBuf,
    pub exe: PathBuf,
    pub cwd: PathBuf,
    pub args: Vec<PathBuf>,
    pub env: Vec<(String, String)>,
    pub out: Option<String>,
    pub err: Option<String>,
    /// `--settings-only`: Play just saves and returns to the calling script.
    pub settings_only: bool,
}

impl Launch {
    pub fn load() -> Result<Self, String> {
        let me = std::env::current_exe().map_err(|e| e.to_string())?;
        let root = me.parent().ok_or("no folder")?.to_path_buf();
        let cfg = root.join("installer").join("launch.txt");
        let txt = std::fs::read_to_string(&cfg).map_err(|_| {
            "The game has not been built yet.\n\nRun inFamous Setup again to finish the installation."
                .to_string()
        })?;
        let (mut exe, mut cwd, mut out, mut err) = (None, None, None, None);
        let mut args = Vec::new();
        let mut env = Vec::new();
        for line in txt.lines() {
            let line = line.trim_end();
            if line.starts_with('#') || line.is_empty() {
                continue;
            }
            let Some((k, v)) = line.split_once('=') else {
                continue;
            };
            match k {
                "exe" => exe = Some(resolve(&root, v)),
                "cwd" => cwd = Some(resolve(&root, v)),
                "arg" => args.push(resolve(&root, v)),
                "stdout" => out = Some(v.to_string()),
                "stderr" => err = Some(v.to_string()),
                "env" => {
                    if let Some((a, b)) = v.split_once('=') {
                        env.push((a.to_string(), b.to_string()));
                    }
                }
                _ => {}
            }
        }
        let exe = exe.ok_or("launch.txt names no game executable")?;
        let cwd = cwd.unwrap_or_else(|| root.clone());
        Ok(Self {
            root,
            exe,
            cwd,
            args,
            env,
            out,
            err,
            settings_only: false,
        })
    }

    /// `--settings-only --cwd <dir> --exe <exe>` (dev scripts).
    pub fn from_args(args: &[String]) -> Result<Self, String> {
        let get = |name: &str| {
            args.iter()
                .position(|a| a == name)
                .and_then(|i| args.get(i + 1))
                .map(|v| PathBuf::from(v.trim_end_matches(['\\', '/'])))
        };
        let cwd = match get("--cwd") {
            Some(d) => d,
            None => std::env::current_dir().map_err(|e| e.to_string())?,
        };
        let exe = get("--exe").unwrap_or_default();
        let root = std::env::current_exe()
            .ok()
            .and_then(|p| p.parent().map(Path::to_path_buf))
            .unwrap_or_else(|| cwd.clone());
        Ok(Self {
            root,
            exe,
            cwd,
            args: Vec::new(),
            env: Vec::new(),
            out: None,
            err: None,
            settings_only: true,
        })
    }

    /// Where the exe-feature cache goes: the installer folder of an install, else next to the game's settings.
    pub fn cache_path(&self) -> PathBuf {
        if self.settings_only {
            self.cwd.join("launcher-features.txt")
        } else {
            self.root.join("installer").join("launcher-features.txt")
        }
    }

    pub fn env_value(&self, key: &str) -> Option<String> {
        self.env
            .iter()
            .rev()
            .find(|(k, _)| k == key)
            .map(|(_, v)| v.clone())
            .or_else(|| std::env::var(key).ok())
    }

    /// `settings.ini` lives in the game's working folder (the in-game menu writes it there too).
    pub fn settings_path(&self) -> PathBuf {
        self.cwd.join("settings.ini")
    }

    pub fn start(&self) -> Result<(), String> {
        if !self.exe.is_file() {
            return Err(format!(
                "{} is missing.\n\nRun inFamous Setup again to rebuild the game.",
                self.exe.display()
            ));
        }
        let mut c = Command::new(&self.exe);
        c.args(&self.args)
            .current_dir(&self.cwd)
            .envs(self.env.iter().cloned())
            .stdin(Stdio::null());
        // The previous run's log is kept as <name>.prev.log (play.err.prev.log): a player who hits a problem
        // usually restarts the game before sending the log, and File::create would have emptied it.
        let open = |name: &Option<String>| -> Stdio {
            match name
                .as_deref()
                .map(|n| resolve(&self.cwd, n))
                .and_then(|p| {
                    if p.is_file() {
                        let prev = p.with_extension("prev.log");
                        let _ = std::fs::remove_file(&prev);
                        let _ = std::fs::rename(&p, &prev);
                    }
                    std::fs::File::create(p).ok()
                }) {
                Some(f) => Stdio::from(f),
                None => Stdio::null(),
            }
        };
        c.stdout(open(&self.out)).stderr(open(&self.err));
        #[cfg(windows)]
        {
            use std::os::windows::process::CommandExt;
            c.creation_flags(0x0800_0000); // CREATE_NO_WINDOW
        }
        c.spawn()
            .map_err(|e| format!("Could not start {}: {e}", self.exe.display()))?;
        Ok(())
    }
}

// ---- the settings (same table as the in-game menu: ps3recomp/libs/video/rsx_ui_overlay.c) -----

/// How a setting is shown in the window.
#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Kind {
    /// All choices side by side, one click.
    Buttons,
    /// A list that opens (many choices).
    List,
}

pub struct Row {
    pub key: &'static str,
    pub label: &'static str,
    /// One or two sentences shown at the bottom of the window while the row is pointed at.
    pub hint: &'static str,
    pub vals: &'static [&'static str],
    pub names: &'static [&'static str],
    /// Shorter names for the side-by-side buttons (empty: use `names`).
    pub short: &'static [&'static str],
    pub kind: Kind,
    /// Shown when neither settings.ini nor the launcher sets the key (menu_init's built-in default).
    pub fallback: usize,
}

pub const DISPLAY: &[Row] = &[
    Row {
        key: "FULLSCREEN",
        label: "Display Mode",
        hint: "Play in a window or on the whole screen. F11 switches while the game runs.",
        vals: &["0", "1"],
        names: &["Windowed", "Fullscreen"],
        short: &[],
        kind: Kind::Buttons,
        fallback: 0,
    },
    Row {
        key: "RESOLUTION",
        label: "Resolution",
        hint: "The size the game is drawn at. Ultrawide sizes show more of the city to the left and right. Native uses your monitor's own size.",
        vals: &[
            "1280x720", "1920x1080", "2560x1440", "3200x1800", "3840x2160", "2560x1080", "3440x1440",
            "3840x1600", "5120x2160", "5120x1440", "native",
        ],
        names: &[
            "1280x720 (16:9)", "1920x1080 (16:9)", "2560x1440 (16:9)", "3200x1800 (16:9)", "3840x2160 (4K)",
            "2560x1080 (21:9)", "3440x1440 (21:9)", "3840x1600 (21:9)", "5120x2160 (21:9)", "5120x1440 (32:9)",
            "Native (monitor)",
        ],
        short: &[],
        kind: Kind::List,
        fallback: 4,
    },
    Row {
        key: "UW_HUD",
        label: "HUD Layout",
        hint: "Where the meters and the minimap go on an ultrawide screen: kept in the middle 16:9 area, moved out to the screen edges, or stretched across the full width.",
        vals: &["1", "2", "0"],
        names: &["Centered 16:9", "Screen Edges", "Stretched"],
        short: &["Centered", "Screen Edges", "Stretched"],
        kind: Kind::Buttons,
        fallback: 0,
    },
    Row {
        key: "PRESENT_VSYNC",
        label: "V-Sync",
        hint: "Matches frames to your monitor's refresh rate. Stops tearing, adds a little input delay.",
        vals: &["0", "1"],
        names: &["Off", "On"],
        short: &[],
        kind: Kind::Buttons,
        fallback: 0,
    },
    Row {
        key: "UI_FPS_CAP",
        label: "Frame Rate Limit",
        hint: "Upper limit for the frame rate. Off lets the game run as fast as your PC can.",
        vals: &["0", "60", "50", "45", "40", "30"],
        names: &["Off", "60 FPS", "50 FPS", "45 FPS", "40 FPS", "30 FPS"],
        short: &["Off", "60", "50", "45", "40", "30"],
        kind: Kind::Buttons,
        fallback: 0,
    },
];

// Frame generation (no upscaling): which choices exist depends on the SDKs the game was built with.
pub const FRAME_GEN_BOTH: Row = Row {
    key: "FRAME_GEN",
    label: "Frame Generation",
    hint: "Adds generated frames between real ones for smoother motion. DLSS needs an RTX 40 or 50 series card; FSR works on any modern graphics card.",
    vals: &["off", "dlss", "fsr"],
    names: &["Off", "On (DLSS)", "On (FSR)"],
    short: &["Off", "DLSS", "FSR"],
    kind: Kind::Buttons,
    fallback: 0,
};
pub const FRAME_GEN_DLSS: Row = Row {
    key: "FRAME_GEN",
    label: "Frame Generation",
    hint: "Adds generated frames between real ones for smoother motion. DLSS frame generation needs an RTX 40 or 50 series card.",
    vals: &["off", "dlss"],
    names: &["Off", "On (DLSS)"],
    short: &["Off", "DLSS"],
    kind: Kind::Buttons,
    fallback: 0,
};
pub const FRAME_GEN_FSR: Row = Row {
    key: "FRAME_GEN",
    label: "Frame Generation",
    hint: "Adds generated frames between real ones for smoother motion (AMD FSR, works on any modern graphics card).",
    vals: &["off", "fsr"],
    names: &["Off", "On (FSR)"],
    short: &["Off", "FSR"],
    kind: Kind::Buttons,
    fallback: 0,
};
/// Shown (greyed out) when the game was built without a frame generation SDK, or while that is being checked.
pub const FRAME_GEN_NONE: Row = Row {
    key: "FRAME_GEN",
    label: "Frame Generation",
    hint: "This build of the game has no frame generation: it was built without the DLSS and FSR kits.",
    vals: &["off"],
    names: &["Off"],
    short: &["Not in this build"],
    kind: Kind::Buttons,
    fallback: 0,
};

pub const QUALITY: &[Row] = &[
    Row {
        key: "SHADOWS",
        label: "Shadows",
        hint: "Shadows cast by Cole, people and the city. Off gives a few more frames on slow graphics cards.",
        vals: &["1", "0"],
        names: &["On", "Off"],
        short: &[],
        kind: Kind::Buttons,
        fallback: 0,
    },
    Row {
        key: "TEX_ANISO",
        label: "Texture Filter",
        hint: "How sharp surfaces stay at a distance and at flat angles. 16x looks best and costs next to nothing on a modern card.",
        vals: &["-1", "0", "4", "8", "16"],
        names: &[
            "Game Default",
            "Bilinear",
            "Anisotropic 4x",
            "Anisotropic 8x",
            "Anisotropic 16x",
        ],
        short: &["Default", "Bilinear", "4x", "8x", "16x"],
        kind: Kind::Buttons,
        fallback: 0,
    },
    Row {
        key: "TEX_MIPS",
        label: "Mipmaps",
        hint: "Smaller copies of textures for far-away surfaces. On stops distant detail from shimmering.",
        vals: &["1", "0"],
        names: &["On", "Off"],
        short: &[],
        kind: Kind::Buttons,
        fallback: 0,
    },
];

pub const CONTROLS: &[Row] = &[
    Row {
        key: "KBM_GLYPHS",
        label: "Button Prompts",
        hint: "Which buttons the game shows in prompts. Automatic follows whichever device you used last.",
        vals: &["1", "0", "2"],
        names: &["Automatic", "Controller", "Keyboard & Mouse"],
        short: &["Automatic", "Controller", "Keyboard"],
        kind: Kind::Buttons,
        fallback: 0,
    },
    Row {
        key: "PAD_MOUSE_SPEED",
        label: "Mouse Speed",
        hint: "How fast the camera turns with the mouse: 1 is slow, 5 is fast.",
        vals: &["900", "650", "450", "325", "225"],
        names: &["1 (Slow)", "2", "3", "4", "5 (Fast)"],
        short: &["1", "2", "3", "4", "5"],
        kind: Kind::Buttons,
        fallback: 2,
    },
];

pub const GAME: &[Row] = &[Row {
    key: "PS3_LANG",
    label: "Language",
    hint: "Dialogue, subtitles and HUD. Korean and Chinese are text only.",
    vals: &[
        "english",
        "british",
        "french",
        "german",
        "italian",
        "spanish",
        "dutch",
        "polish",
        "portuguese",
        "russian",
        "korean",
        "chinese_t",
    ],
    names: &[
        "English (US)",
        "English (UK)",
        "French",
        "German",
        "Italian",
        "Spanish",
        "Dutch",
        "Polish",
        "Portuguese",
        "Russian",
        "Korean (text)",
        "Chinese (text)",
    ],
    short: &[],
    kind: Kind::List,
    fallback: 0,
}];

/// Order the in-game menu writes the keys in.
pub const INI_ORDER: &[&str] = &[
    "FULLSCREEN",
    "PRESENT_VSYNC",
    "UI_FPS_CAP",
    "KBM_GLYPHS",
    "PAD_MOUSE_SPEED",
    "RESOLUTION",
    "UW_HUD",
    "SHADOWS",
    "TEX_ANISO",
    "TEX_MIPS",
    "FRAME_GEN",
    "PS3_LANG",
];

impl Row {
    pub fn find(&self, v: &str) -> Option<usize> {
        let v = v.trim();
        if v.is_empty() {
            return None;
        }
        self.vals.iter().position(|x| *x == v).or_else(|| {
            if self.key == "RES_SCALE" {
                let f: f64 = v.parse().ok()?;
                self.vals
                    .iter()
                    .position(|x| (x.parse::<f64>().unwrap_or(-9.0) - f).abs() < 0.01)
            } else {
                None
            }
        })
    }
}

// ---- which frame generation choices this build has ----------------------------------------------

/// DLSS / FSR frame generation only exist in a game built with those SDKs; their menu labels are
/// then compiled into the exe, so look for them. Cached per exe (size + modified time).
#[derive(Clone, Copy, Default)]
pub struct Features {
    /// DLSS frame generation (NVIDIA Streamline SDK)
    pub dlss: bool,
    /// FSR frame generation (AMD FSR SDK)
    pub fsr: bool,
}

pub fn exe_stamp(exe: &Path) -> Option<String> {
    let m = std::fs::metadata(exe).ok()?;
    let t = m
        .modified()
        .ok()?
        .duration_since(std::time::UNIX_EPOCH)
        .ok()?
        .as_secs();
    Some(format!("{} {}", m.len(), t))
}

pub fn scan_features(exe: &Path, cache: &Path) -> Features {
    let stamp = exe_stamp(exe);
    if let (Some(stamp), Ok(txt)) = (&stamp, std::fs::read_to_string(cache)) {
        let mut it = txt.lines();
        if it.next() == Some(stamp.as_str()) {
            let mut f = Features::default();
            for l in it {
                match l.trim() {
                    "dlss_fg" => f.dlss = true,
                    "fsr_fg" => f.fsr = true,
                    _ => {}
                }
            }
            return f;
        }
    }
    let mut f = Features::default();
    let needles: [&[u8]; 2] = [b"On (DLSS)\0", b"On (FSR)\0"];
    if let Ok(mut file) = std::fs::File::open(exe) {
        use std::io::Read;
        let keep = 16usize;
        let mut buf = vec![0u8; 8 << 20];
        let mut have = 0usize;
        loop {
            let n = match file.read(&mut buf[have..]) {
                Ok(0) | Err(_) => break,
                Ok(n) => n,
            };
            let end = have + n;
            let hay = &buf[..end];
            for (i, nd) in needles.iter().enumerate() {
                let hit = if i == 0 { &mut f.dlss } else { &mut f.fsr };
                if !*hit {
                    *hit = hay.windows(nd.len()).any(|w| w == *nd);
                }
            }
            if f.dlss && f.fsr {
                break;
            }
            let tail = end.min(keep);
            buf.copy_within(end - tail..end, 0);
            have = tail;
        }
        if let Some(stamp) = stamp {
            let mut t = stamp;
            if f.dlss {
                t.push_str("\ndlss_fg");
            }
            if f.fsr {
                t.push_str("\nfsr_fg");
            }
            t.push('\n');
            let _ = std::fs::write(cache, t);
        }
    }
    f
}

// ---- settings model (shared by the window and the tests) ----------------------------------------

/// The cached exe scan, if it matches the exe (instant); `None` means a scan is needed.
pub fn cached_features(exe: &Path, cache: &Path) -> Option<Features> {
    let stamp = exe_stamp(exe)?;
    let txt = std::fs::read_to_string(cache).ok()?;
    let mut it = txt.lines();
    if it.next() != Some(stamp.as_str()) {
        return None;
    }
    let mut f = Features::default();
    for l in it {
        match l.trim() {
            "dlss_fg" => f.dlss = true,
            "fsr_fg" => f.fsr = true,
            _ => {}
        }
    }
    Some(f)
}

pub struct State {
    pub launch: Launch,
    /// Values on disk in settings.ini (all keys, incl. ones the window doesn't show).
    pub ini: BTreeMap<String, String>,
    /// What the game would use right now for each shown key (index into the row's values).
    pub effective: BTreeMap<&'static str, usize>,
    pub cur: BTreeMap<&'static str, usize>,
    pub features: Option<Features>,
}

impl State {
    pub fn new(launch: Launch) -> Self {
        let ini = std::fs::read_to_string(launch.settings_path())
            .map(|t| {
                t.lines()
                    .filter(|l| !l.starts_with(';') && !l.starts_with('#'))
                    .filter_map(|l| l.split_once('='))
                    .map(|(k, v)| (k.trim().to_string(), v.trim().to_string()))
                    .collect()
            })
            .unwrap_or_default();
        let features = cached_features(&launch.exe, &launch.cache_path());
        let mut s = Self {
            launch,
            ini,
            effective: BTreeMap::new(),
            cur: BTreeMap::new(),
            features,
        };
        s.sync_rows();
        s
    }

    pub fn set_features(&mut self, f: Features) {
        self.features = Some(f);
        self.sync_rows();
    }

    /// Groups of rows, in display order (a separator line goes between groups).
    pub fn groups(&self) -> Vec<Vec<&'static Row>> {
        let mut gfx: Vec<&'static Row> = Vec::new();
        if let Some(f) = self.features {
            match (f.dlss, f.fsr) {
                (true, true) => gfx.push(&FRAME_GEN_BOTH),
                (true, false) => gfx.push(&FRAME_GEN_DLSS),
                (false, true) => gfx.push(&FRAME_GEN_FSR),
                _ => {}
            }
        }
        gfx.extend(QUALITY.iter());
        vec![
            DISPLAY.iter().collect(),
            gfx,
            CONTROLS.iter().collect(),
            GAME.iter().collect(),
        ]
    }

    pub fn default_index(&self, r: &Row) -> usize {
        if let Some(k) = self.launch.env_value(r.key).and_then(|v| r.find(&v)) {
            return k;
        }
        if r.key == "RESOLUTION" {
            // Older installs set RES_SCALE (settings.ini or the launch config): map it to the 16:9 sizes.
            let rs = self
                .ini
                .get("RES_SCALE")
                .cloned()
                .or_else(|| self.launch.env_value("RES_SCALE"))
                .and_then(|v| v.trim().parse::<f64>().ok());
            if let Some(f) = rs {
                return if f >= 2.99 {
                    4
                } else if f >= 2.49 {
                    3
                } else if f >= 1.99 {
                    2
                } else if f >= 1.49 {
                    1
                } else {
                    0
                };
            }
        }
        r.fallback
    }

    pub fn sync_rows(&mut self) {
        for r in self.groups().into_iter().flatten() {
            if self.effective.contains_key(r.key) {
                continue;
            }
            let k = self
                .ini
                .get(r.key)
                .and_then(|v| r.find(v))
                .unwrap_or_else(|| self.default_index(r));
            self.effective.insert(r.key, k);
            self.cur.insert(r.key, k);
        }
    }

    pub fn get(&self, r: &Row) -> usize {
        self.cur
            .get(r.key)
            .copied()
            .unwrap_or(r.fallback)
            .min(r.vals.len() - 1)
    }

    pub fn dirty(&self) -> bool {
        self.cur
            .iter()
            .any(|(k, v)| self.effective.get(k) != Some(v))
    }

    pub fn save(&mut self) -> Result<(), String> {
        let rows: Vec<&'static Row> = self.groups().into_iter().flatten().collect();
        let mut vals = self.ini.clone();
        // Upscaling is gone and frame generation has its own key now: old builds' lines are dropped.
        vals.remove("UPSCALER");
        vals.remove("FSR_FG");
        for (k, &i) in &self.cur {
            if let Some(r) = rows.iter().find(|r| r.key == *k) {
                vals.insert(k.to_string(), r.vals[i.min(r.vals.len() - 1)].to_string());
            }
        }
        let mut t = String::from(
            "; inFamous recomp settings (written by the in-game Settings menu, F10). Loaded at startup; overrides the launcher.\n",
        );
        for k in INI_ORDER {
            if let Some(v) = vals.get(*k) {
                t.push_str(&format!("{k}={v}\n"));
            }
        }
        for (k, v) in &vals {
            if !INI_ORDER.contains(&k.as_str()) {
                t.push_str(&format!("{k}={v}\n"));
            }
        }
        std::fs::write(self.launch.settings_path(), t)
            .map_err(|e| format!("Could not save settings.ini: {e}"))?;
        self.ini = vals;
        self.effective = self.cur.clone();
        Ok(())
    }

    pub fn restore_defaults(&mut self) {
        for r in self.groups().into_iter().flatten() {
            let d = self.default_index(r);
            self.cur.insert(r.key, d);
        }
    }

    /// Play: save if needed, then start the game (or, `--settings-only`, just report success).
    pub fn play(&mut self) -> Result<(), String> {
        if self.dirty() {
            self.save()?;
        }
        if self.launch.settings_only {
            Ok(())
        } else {
            self.launch.start()
        }
    }
}
