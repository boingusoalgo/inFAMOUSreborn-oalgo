//! The Windows side of the launcher: one frameless window that shows the picture `ui.rs` paints and
//! passes the mouse and keyboard to it. The window keeps its drop shadow, taskbar button, Alt+F4 and
//! minimise animation (it is a normal captioned window whose frame is given to the client area), and
//! is dragged by the picture at the top.

use crate::art;
use crate::model::*;
use crate::ui::{Act, Key, Ui, H, W};
use std::cell::RefCell;
use std::ffi::c_void;
use windows_sys::Win32::Foundation::*;
use windows_sys::Win32::Graphics::Dwm::DwmSetWindowAttribute;
use windows_sys::Win32::Graphics::Gdi::*;
use windows_sys::Win32::System::LibraryLoader::GetModuleHandleW;
use windows_sys::Win32::UI::HiDpi::{
    GetDpiForSystem, GetDpiForWindow, SetProcessDpiAwarenessContext,
    DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2,
};
use windows_sys::Win32::UI::Input::KeyboardAndMouse::{
    GetKeyState, ReleaseCapture, SetCapture, TrackMouseEvent, TME_LEAVE, TRACKMOUSEEVENT, VK_DOWN,
    VK_END, VK_ESCAPE, VK_HOME, VK_LEFT, VK_RETURN, VK_RIGHT, VK_SHIFT, VK_SPACE, VK_TAB, VK_UP,
};
use windows_sys::Win32::UI::Shell::ShellExecuteW;
use windows_sys::Win32::UI::WindowsAndMessaging::*;

// Message numbers spelled out so they don't depend on which module a crate version keeps them in.
const WM_MOUSELEAVE_: u32 = 0x02A3;
const WM_DPICHANGED_: u32 = 0x02E0;
const WM_FEATURES: u32 = 0x8000 + 1; // WM_APP + 1
const TIMER_ID: usize = 1;
const TIMER_MS: u32 = 45;
const STYLE: u32 = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;

fn w(s: &str) -> Vec<u16> {
    s.encode_utf16().chain(Some(0)).collect()
}

struct Win {
    hwnd: HWND,
    ui: Ui,
    /// The picture in the byte order Windows wants (BGRA).
    bgra: Vec<u8>,
    start: std::time::Instant,
    tracking: bool,
    played: bool,
}

thread_local! {
    static APP: RefCell<Option<Win>> = const { RefCell::new(None) };
}

/// Things that may run a nested message loop or destroy the window: done after the state is released.
enum After {
    Nothing,
    Fail(String),
    Close,
    Minimize,
    Link,
}

/// Size of the monitor the window is on, and its work area (without the taskbar).
unsafe fn monitor_of(hwnd: HWND) -> Option<((u32, u32), (i32, i32, i32, i32))> {
    let mon = MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST);
    let mut mi: MONITORINFO = std::mem::zeroed();
    mi.cbSize = std::mem::size_of::<MONITORINFO>() as u32;
    if GetMonitorInfoW(mon, &mut mi) == 0 {
        return None;
    }
    let (m, k) = (mi.rcMonitor, mi.rcWork);
    Some((
        (
            (m.right - m.left).max(1) as u32,
            (m.bottom - m.top).max(1) as u32,
        ),
        (k.left, k.top, k.right - k.left, k.bottom - k.top),
    ))
}

/// The scale to draw at: the monitor's scaling, made smaller if the window would not fit on it.
unsafe fn scale_for(hwnd: HWND, dpi: u32) -> f32 {
    let mut s = dpi.max(96) as f32 / 96.0;
    if let Some((_, (_, _, ww, wh))) = monitor_of(hwnd) {
        s = s.min(ww as f32 * 0.96 / W).min(wh as f32 * 0.96 / H);
    }
    s.max(0.5)
}

impl Win {
    fn act(&mut self, a: Act) -> After {
        match a {
            Act::None => After::Nothing,
            Act::Played => {
                self.played = true;
                After::Close
            }
            Act::Close => After::Close,
            Act::Minimize => After::Minimize,
            Act::OpenLink => After::Link,
            Act::Fail(e) => After::Fail(e),
        }
    }

    /// Ask for a repaint if the picture changed.
    unsafe fn refresh(&self) {
        if self.ui.needs_paint() {
            InvalidateRect(self.hwnd, std::ptr::null(), 0);
        }
    }

    unsafe fn paint(&mut self, dc: HDC) {
        let (pw, ph) = self.ui.size();
        let rgba = self.ui.paint();
        self.bgra.resize(rgba.len(), 0);
        for (d, s) in self.bgra.chunks_exact_mut(4).zip(rgba.chunks_exact(4)) {
            d[0] = s[2];
            d[1] = s[1];
            d[2] = s[0];
            d[3] = 255;
        }
        let mut bi: BITMAPINFO = std::mem::zeroed();
        bi.bmiHeader.biSize = std::mem::size_of::<BITMAPINFOHEADER>() as u32;
        bi.bmiHeader.biWidth = pw as i32;
        bi.bmiHeader.biHeight = -(ph as i32); // top-down
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB as u32;
        SetDIBitsToDevice(
            dc,
            0,
            0,
            pw,
            ph,
            0,
            0,
            0,
            ph,
            self.bgra.as_ptr() as *const c_void,
            &bi,
            DIB_RGB_COLORS,
        );
    }

    /// Mouse position in layout units.
    fn pos(&self, l: LPARAM) -> (f32, f32) {
        let x = (l & 0xFFFF) as i16 as f32;
        let y = ((l >> 16) & 0xFFFF) as i16 as f32;
        (x / self.ui.scale(), y / self.ui.scale())
    }

    /// Apply a new scale: resize the window around the same top-left corner (or the one Windows suggests).
    unsafe fn rescale(&mut self, dpi: u32, at: Option<(i32, i32)>) {
        self.ui.set_scale(scale_for(self.hwnd, dpi));
        self.ui.set_monitor(monitor_of(self.hwnd).map(|m| m.0));
        let (pw, ph) = self.ui.size();
        match at {
            Some((x, y)) => SetWindowPos(
                self.hwnd,
                std::ptr::null_mut(),
                x,
                y,
                pw as i32,
                ph as i32,
                SWP_NOZORDER | SWP_NOACTIVATE,
            ),
            None => SetWindowPos(
                self.hwnd,
                std::ptr::null_mut(),
                0,
                0,
                pw as i32,
                ph as i32,
                SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE,
            ),
        };
        InvalidateRect(self.hwnd, std::ptr::null(), 0);
    }
}

unsafe extern "system" fn wndproc(hwnd: HWND, msg: u32, wp: WPARAM, lp: LPARAM) -> LRESULT {
    match msg {
        // The whole window is ours to paint: no title bar, no border.
        WM_NCCALCSIZE => return 0,
        WM_NCACTIVATE => return DefWindowProcW(hwnd, msg, wp, -1),
        WM_ERASEBKGND => return 1,
        WM_CLOSE => {
            DestroyWindow(hwnd);
            return 0;
        }
        WM_DESTROY => {
            KillTimer(hwnd, TIMER_ID);
            PostQuitMessage(0);
            return 0;
        }
        _ => {}
    }
    // Everything else needs the state; never hold it across a modal call (message box) or DestroyWindow.
    let after = APP.with(|a| {
        let Ok(mut g) = a.try_borrow_mut() else {
            return None;
        };
        let app = g.as_mut()?;
        if app.hwnd != hwnd {
            return None;
        }
        let r = match msg {
            WM_PAINT => {
                let mut ps: PAINTSTRUCT = std::mem::zeroed();
                let dc = BeginPaint(hwnd, &mut ps);
                app.paint(dc);
                EndPaint(hwnd, &ps);
                (0, After::Nothing)
            }
            WM_NCHITTEST => {
                let mut pt = POINT {
                    x: (lp & 0xFFFF) as i16 as i32,
                    y: ((lp >> 16) & 0xFFFF) as i16 as i32,
                };
                ScreenToClient(hwnd, &mut pt);
                let s = app.ui.scale();
                let drag = app.ui.is_drag_area(pt.x as f32 / s, pt.y as f32 / s);
                (
                    if drag { HTCAPTION } else { HTCLIENT } as LRESULT,
                    After::Nothing,
                )
            }
            WM_MOUSEMOVE => {
                let (x, y) = app.pos(lp);
                app.ui.mouse_move(x, y);
                if !app.tracking {
                    let mut t = TRACKMOUSEEVENT {
                        cbSize: std::mem::size_of::<TRACKMOUSEEVENT>() as u32,
                        dwFlags: TME_LEAVE,
                        hwndTrack: hwnd,
                        dwHoverTime: 0,
                    };
                    app.tracking = TrackMouseEvent(&mut t) != 0;
                }
                app.refresh();
                (0, After::Nothing)
            }
            WM_MOUSELEAVE_ => {
                app.tracking = false;
                app.ui.mouse_leave();
                app.refresh();
                (0, After::Nothing)
            }
            WM_LBUTTONDOWN => {
                let (x, y) = app.pos(lp);
                SetCapture(hwnd);
                let a = app.ui.mouse_down(x, y);
                app.refresh();
                (0, app.act(a))
            }
            WM_LBUTTONUP => {
                let (x, y) = app.pos(lp);
                ReleaseCapture();
                let a = app.ui.mouse_up(x, y);
                app.refresh();
                (0, app.act(a))
            }
            WM_KEYDOWN => {
                let shift = GetKeyState(VK_SHIFT as i32) < 0;
                let key = match wp as u16 {
                    VK_TAB if shift => Some(Key::BackTab),
                    VK_TAB => Some(Key::Tab),
                    VK_LEFT => Some(Key::Left),
                    VK_RIGHT => Some(Key::Right),
                    VK_UP => Some(Key::Up),
                    VK_DOWN => Some(Key::Down),
                    VK_RETURN => Some(Key::Enter),
                    VK_SPACE => Some(Key::Space),
                    VK_ESCAPE => Some(Key::Esc),
                    VK_HOME => Some(Key::Home),
                    VK_END => Some(Key::End),
                    _ => None,
                };
                match key {
                    Some(k) => {
                        let a = app.ui.key(k);
                        app.refresh();
                        (0, app.act(a))
                    }
                    None => return None,
                }
            }
            WM_SETCURSOR if (lp & 0xFFFF) as u32 == HTCLIENT => {
                let mut pt = POINT { x: 0, y: 0 };
                GetCursorPos(&mut pt);
                ScreenToClient(hwnd, &mut pt);
                let s = app.ui.scale();
                let hand = app.ui.is_link(pt.x as f32 / s, pt.y as f32 / s);
                SetCursor(LoadCursorW(
                    std::ptr::null_mut(),
                    if hand { IDC_HAND } else { IDC_ARROW },
                ));
                (1, After::Nothing)
            }
            WM_TIMER if wp == TIMER_ID => {
                if IsIconic(hwnd) == 0 {
                    app.ui.tick(app.start.elapsed().as_millis() as u64);
                    app.refresh();
                }
                (0, After::Nothing)
            }
            WM_FEATURES => {
                app.ui.set_features(Features {
                    dlss: wp & 1 != 0,
                    fsr: wp & 2 != 0,
                });
                app.refresh();
                (0, After::Nothing)
            }
            WM_DPICHANGED_ => {
                let dpi = ((wp >> 16) & 0xFFFF) as u32;
                let r = &*(lp as *const RECT);
                app.rescale(dpi, Some((r.left, r.top)));
                (0, After::Nothing)
            }
            // moved to another monitor (same scaling) or the display mode changed: "Native" follows
            WM_EXITSIZEMOVE | WM_DISPLAYCHANGE => {
                app.ui.set_monitor(monitor_of(hwnd).map(|m| m.0));
                app.refresh();
                (0, After::Nothing)
            }
            _ => return None,
        };
        Some(r)
    });
    match after {
        Some((ret, After::Nothing)) => ret,
        Some((ret, After::Fail(e))) => {
            message(&e);
            ret
        }
        Some((ret, After::Close)) => {
            DestroyWindow(hwnd);
            ret
        }
        Some((ret, After::Minimize)) => {
            ShowWindow(hwnd, SW_MINIMIZE);
            ret
        }
        Some((ret, After::Link)) => {
            let (op, url) = (w("open"), w(REPO_URL));
            ShellExecuteW(
                hwnd,
                op.as_ptr(),
                url.as_ptr(),
                std::ptr::null(),
                std::ptr::null(),
                SW_SHOWNORMAL,
            );
            ret
        }
        None => DefWindowProcW(hwnd, msg, wp, lp),
    }
}

fn make_icon(n: u32) -> HICON {
    let mut bgra = art::icon_rgba(n);
    for p in bgra.chunks_exact_mut(4) {
        p.swap(0, 2);
    }
    let and = vec![0u8; (n * n / 8) as usize];
    // SAFETY: buffers sized for an n x n 32-bpp icon.
    unsafe {
        CreateIcon(
            GetModuleHandleW(std::ptr::null()),
            n as i32,
            n as i32,
            1,
            32,
            and.as_ptr(),
            bgra.as_ptr(),
        )
    }
}

/// Shows the window; returns true when Play was pressed (and succeeded).
pub fn run(state: State) -> bool {
    // SAFETY: plain Win32 window setup and message loop on this (the only UI) thread.
    unsafe {
        SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        let inst = GetModuleHandleW(std::ptr::null());
        let class = w("inFamousRebornLauncher");
        let wc = WNDCLASSEXW {
            cbSize: std::mem::size_of::<WNDCLASSEXW>() as u32,
            style: 0,
            lpfnWndProc: Some(wndproc),
            cbClsExtra: 0,
            cbWndExtra: 0,
            hInstance: inst,
            hIcon: make_icon(48),
            hCursor: LoadCursorW(std::ptr::null_mut(), IDC_ARROW),
            hbrBackground: std::ptr::null_mut(),
            lpszMenuName: std::ptr::null(),
            lpszClassName: class.as_ptr(),
            hIconSm: make_icon(16),
        };
        RegisterClassExW(&wc);
        let title = w("inFamous Reborn");
        let hwnd = CreateWindowExW(
            0,
            class.as_ptr(),
            title.as_ptr(),
            STYLE,
            CW_USEDEFAULT,
            CW_USEDEFAULT,
            W as i32,
            H as i32,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
            inst,
            std::ptr::null(),
        );
        if hwnd.is_null() {
            return state.launch.settings_only;
        }
        // Dark frame remnants and a border in our colour where Windows draws one (Windows 11); ignored elsewhere.
        let on: i32 = 1;
        DwmSetWindowAttribute(hwnd, 20, &on as *const i32 as *const c_void, 4);
        let border: u32 = 0x003E_2B1B; // 0x00BBGGRR
        DwmSetWindowAttribute(hwnd, 34, &border as *const u32 as *const c_void, 4);

        let mut dpi = GetDpiForWindow(hwnd);
        if dpi == 0 {
            dpi = GetDpiForSystem().max(96);
        }

        // exe scan (first run only; cached afterwards)
        if state.features.is_none() {
            let (exe, cache) = (state.launch.exe.clone(), state.launch.cache_path());
            let target = hwnd as usize;
            std::thread::spawn(move || {
                let f = scan_features(&exe, &cache);
                let bits = f.dlss as usize | (f.fsr as usize) << 1;
                PostMessageW(target as HWND, WM_FEATURES, bits, 0);
            });
        }

        let mut ui = Ui::new(state, scale_for(hwnd, dpi));
        let mon = monitor_of(hwnd);
        ui.set_monitor(mon.map(|m| m.0));
        if std::env::var_os("LAUNCHER_STILL").is_some() {
            ui.animate = false;
        }
        // size the window to the picture and centre it on the work area of its monitor
        let (pw, ph) = ui.size();
        let (wx, wy, ww, wh) = mon.map(|m| m.1).unwrap_or((0, 0, pw as i32, ph as i32));
        SetWindowPos(
            hwnd,
            std::ptr::null_mut(),
            wx + (ww - pw as i32) / 2,
            wy + (wh - ph as i32) / 2,
            pw as i32,
            ph as i32,
            SWP_NOZORDER | SWP_FRAMECHANGED,
        );
        APP.with(|a| {
            *a.borrow_mut() = Some(Win {
                hwnd,
                ui,
                bgra: Vec::new(),
                start: std::time::Instant::now(),
                tracking: false,
                played: false,
            })
        });

        ShowWindow(hwnd, SW_SHOW);
        UpdateWindow(hwnd);
        SetForegroundWindow(hwnd);
        SetTimer(hwnd, TIMER_ID, TIMER_MS, None);

        let mut msg: MSG = std::mem::zeroed();
        while GetMessageW(&mut msg, std::ptr::null_mut(), 0, 0) > 0 {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        APP.with(|a| a.borrow_mut().take().map(|x| x.played).unwrap_or(false))
    }
}
