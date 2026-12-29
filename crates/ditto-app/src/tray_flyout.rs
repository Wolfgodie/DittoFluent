//! Native GPU-rendered Fluent Design 2 Tray Flyout Menu (Direct2D + DirectWrite + DWM Mica/Acrylic)
//! Matches the app's exact Light/Dark theme, Windows Accent color, and rounded geometry.

use crate::d2d::{pt_in_rect, rect, D2dSurface, FontKind, HAlign, VAlign};
use crate::theme::{apply_dwm_backdrop, FluentTheme};
use ditto_core::settings::{to_wide_null, SettingsManager};
use ditto_core::AppController;
use std::sync::Arc;
use windows::core::PCWSTR;
use windows::Win32::Foundation::{HWND, LPARAM, LRESULT, POINT, RECT, WPARAM};
use windows::Win32::Graphics::Direct2D::Common::D2D_RECT_F;
use windows::Win32::Graphics::Gdi::{
    BeginPaint, EndPaint, GetMonitorInfoW, InvalidateRect, MonitorFromPoint, MONITORINFO,
    MONITOR_DEFAULTTONEAREST, PAINTSTRUCT,
};
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::UI::HiDpi::GetDpiForWindow;
use windows::Win32::UI::Input::KeyboardAndMouse::{TrackMouseEvent, TME_LEAVE, TRACKMOUSEEVENT};
use windows::Win32::UI::WindowsAndMessaging::{
    CreateWindowExW, DefWindowProcW, DestroyWindow, GetClientRect, GetWindowLongPtrW, IsWindow,
    LoadCursorW, RegisterClassExW, SetForegroundWindow, SetWindowLongPtrW, SetWindowPos,
    ShowWindow, CS_HREDRAW, CS_VREDRAW, GWLP_USERDATA, HWND_TOPMOST, IDC_ARROW, SWP_SHOWWINDOW,
    SW_SHOW, WA_INACTIVE, WM_ACTIVATE, WM_CLOSE, WM_DESTROY, WM_KEYDOWN, WM_LBUTTONDOWN,
    WM_MOUSEMOVE, WM_PAINT, WNDCLASSEXW, WS_EX_TOOLWINDOW, WS_EX_TOPMOST, WS_POPUP,
};

const WM_MOUSELEAVE: u32 = 0x02A3;

#[derive(Clone, Copy)]
pub enum TrayAction {
    OpenMain,
    TogglePause,
    PasteQueueNext,
    OpenSettings,
    OpenOfflineAi,
    CheckUpdates,
    TrimRam,
    Quit,
}

enum MenuRow {
    Item {
        glyph: &'static str,
        label: String,
        shortcut: String,
        action: TrayAction,
        danger: bool,
    },
    Separator,
}

struct FlyoutState {
    surface: Option<D2dSurface>,
    theme: FluentTheme,
    width: f32,
    height: f32,
    dpi: f32,
    rows: Vec<MenuRow>,
    hits: Vec<(D2D_RECT_F, TrayAction)>,
    hover_idx: Option<usize>,
    focused_idx: Option<usize>,
    tracking_mouse: bool,
    on_action: Box<dyn FnOnce(TrayAction)>,
}

static ACTIVE_FLYOUT: std::sync::atomic::AtomicIsize = std::sync::atomic::AtomicIsize::new(0);

pub fn show_tray_flyout<F>(ctrl: &Arc<AppController>, anchor_screen_pt: POINT, on_action: F)
where
    F: FnOnce(TrayAction) + 'static,
{
    unsafe {
        // Close any previous flyout cleanly
        let prev = ACTIVE_FLYOUT.swap(0, std::sync::atomic::Ordering::SeqCst);
        if prev != 0 {
            let ph = HWND(prev as *mut _);
            if IsWindow(ph).as_bool() {
                let _ = DestroyWindow(ph);
            }
        }

        let (tm, bd, paused, open_sc, queue_sc) = {
            let sm = ctrl.settings.lock().unwrap();
            let s = sm.settings();
            (
                s.theme_mode,
                s.backdrop_mode,
                s.capture_paused,
                SettingsManager::format_hotkey_display(s.hotkey_modifiers, s.hotkey_vk),
                SettingsManager::format_hotkey_display(s.queue_paste_modifiers, s.queue_paste_vk),
            )
        };
        let q_len = ctrl.queue_snapshot().len();
        let theme = FluentTheme::resolve(tm, bd);

        let rows = vec![
            MenuRow::Item {
                glyph: "\u{E77F}",
                label: "Open DittoFluent".into(),
                shortcut: open_sc,
                action: TrayAction::OpenMain,
                danger: false,
            },
            MenuRow::Item {
                glyph: if paused { "\u{E768}" } else { "\u{E769}" },
                label: if paused { "Resume Capture".into() } else { "Pause Capture".into() },
                shortcut: String::new(),
                action: TrayAction::TogglePause,
                danger: false,
            },
            MenuRow::Item {
                glyph: "\u{E8FD}",
                label: if q_len > 0 { format!("Paste Next ({})", q_len) } else { "Paste Queue Next".into() },
                shortcut: queue_sc,
                action: TrayAction::PasteQueueNext,
                danger: false,
            },
            MenuRow::Separator,
            MenuRow::Item {
                glyph: "\u{E713}",
                label: "Settings".into(),
                shortcut: "Ctrl+,".into(),
                action: TrayAction::OpenSettings,
                danger: false,
            },
            MenuRow::Item {
                glyph: "\u{E99A}",
                label: "Offline AI & OCR".into(),
                shortcut: String::new(),
                action: TrayAction::OpenOfflineAi,
                danger: false,
            },
            MenuRow::Item {
                glyph: "\u{E895}",
                label: "Check for Updates".into(),
                shortcut: String::new(),
                action: TrayAction::CheckUpdates,
                danger: false,
            },
            MenuRow::Item {
                glyph: "\u{E9D9}",
                label: "Optimize RAM Now".into(),
                shortcut: String::new(),
                action: TrayAction::TrimRam,
                danger: false,
            },
            MenuRow::Separator,
            MenuRow::Item {
                glyph: "\u{E7E8}",
                label: "Quit DittoFluent".into(),
                shortcut: String::new(),
                action: TrayAction::Quit,
                danger: true,
            },
        ];

        let logical_w = 256.0f32;
        let logical_h = 16.0
            + rows
                .iter()
                .map(|r| match r {
                    MenuRow::Item { .. } => 34.0,
                    MenuRow::Separator => 11.0,
                })
                .sum::<f32>();

        let hinst = GetModuleHandleW(None).unwrap_or_default();
        let cls = to_wide_null("DittoFluentTrayFlyout");
        let wc = WNDCLASSEXW {
            cbSize: std::mem::size_of::<WNDCLASSEXW>() as u32,
            style: CS_HREDRAW | CS_VREDRAW,
            lpfnWndProc: Some(flyout_wnd_proc),
            hInstance: hinst.into(),
            hCursor: LoadCursorW(None, IDC_ARROW).unwrap_or_default(),
            lpszClassName: PCWSTR(cls.as_ptr()),
            ..Default::default()
        };
        let _ = RegisterClassExW(&wc);

        let hwnd = CreateWindowExW(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            PCWSTR(cls.as_ptr()),
            PCWSTR::null(),
            WS_POPUP,
            0,
            0,
            logical_w as i32,
            logical_h as i32,
            HWND::default(),
            None,
            hinst,
            None,
        )
        .unwrap_or_default();
        if hwnd.0.is_null() {
            return;
        }

        apply_dwm_backdrop(hwnd, bd, theme.is_dark);

        let dpi = GetDpiForWindow(hwnd).max(96) as f32;
        let wpx = (logical_w * dpi / 96.0).round() as i32;
        let hpx = (logical_h * dpi / 96.0).round() as i32;

        // Position cleanly above the taskbar near the cursor without clipping off-screen
        let hmon = MonitorFromPoint(anchor_screen_pt, MONITOR_DEFAULTTONEAREST);
        let mut mi = MONITORINFO {
            cbSize: std::mem::size_of::<MONITORINFO>() as u32,
            ..Default::default()
        };
        let _ = GetMonitorInfoW(hmon, &mut mi);
        let wa = mi.rcWork;
        let x = (anchor_screen_pt.x - wpx / 2).clamp(wa.left + 8, (wa.right - wpx - 8).max(wa.left + 8));
        let y = (anchor_screen_pt.y - hpx - 10).clamp(wa.top + 8, (wa.bottom - hpx - 8).max(wa.top + 8));

        let _ = SetWindowPos(hwnd, HWND_TOPMOST, x, y, wpx, hpx, SWP_SHOWWINDOW);

        let mut rc = RECT::default();
        let _ = GetClientRect(hwnd, &mut rc);
        let cw = (rc.right - rc.left).max(1) as u32;
        let ch = (rc.bottom - rc.top).max(1) as u32;
        let surface = D2dSurface::new(hwnd, cw, ch, dpi).ok();

        let state = Box::new(FlyoutState {
            surface,
            theme,
            width: cw as f32 * 96.0 / dpi,
            height: ch as f32 * 96.0 / dpi,
            dpi,
            rows,
            hits: Vec::new(),
            hover_idx: None,
            focused_idx: None,
            tracking_mouse: false,
            on_action: Box::new(on_action),
        });
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, Box::into_raw(state) as isize);
        ACTIVE_FLYOUT.store(hwnd.0 as isize, std::sync::atomic::Ordering::SeqCst);

        let _ = ShowWindow(hwnd, SW_SHOW);
        let _ = SetForegroundWindow(hwnd);
        let _ = InvalidateRect(hwnd, None, false);
    }
}

impl FlyoutState {
    fn item_count(&self) -> usize {
        self.rows.iter().filter(|r| matches!(r, MenuRow::Item { .. })).count()
    }

    fn paint(&mut self) {
        let Some(mut surf) = self.surface.take() else { return; };
        self.hits.clear();
        let t = self.theme;
        surf.begin_draw(t.window_tint);
        surf.stroke_rounded_rect(rect(0.5, 0.5, self.width - 1.0, self.height - 1.0), 8.0, 1.0, t.border_card);

        let mut y = 8.0;
        let mut item_idx = 0usize;
        for row in &self.rows {
            match row {
                MenuRow::Separator => {
                    surf.draw_line(12.0, y + 5.0, self.width - 12.0, y + 5.0, 1.0, t.divider);
                    y += 11.0;
                }
                MenuRow::Item { glyph, label, shortcut, action, danger } => {
                    let r = rect(6.0, y, self.width - 12.0, 32.0);
                    let hov = self.hover_idx == Some(item_idx) || self.focused_idx == Some(item_idx);
                    if hov {
                        let bg = if *danger { t.danger.with_alpha(0.18) } else { t.surface_card_hover };
                        surf.fill_rounded_rect(r, 6.0, bg);
                    }
                    if self.focused_idx == Some(item_idx) {
                        surf.stroke_rounded_rect(r, 6.0, 1.2, t.accent.with_alpha(0.75));
                    }
                    let fg = if *danger { t.danger } else { t.text_primary };
                    let ic = if *danger { t.danger } else if hov { t.accent } else { t.text_secondary };
                    surf.draw_text(glyph, rect(r.left + 8.0, r.top, 22.0, 32.0), FontKind::Icon, 13.5, ic, HAlign::Center, VAlign::Center, false);
                    let sc_w = if shortcut.is_empty() { 0.0 } else { 78.0 };
                    surf.draw_text(label, rect(r.left + 36.0, r.top, (r.right - r.left - 44.0 - sc_w).max(60.0), 32.0), FontKind::Regular, 12.5, fg, HAlign::Left, VAlign::Center, false);
                    if !shortcut.is_empty() {
                        surf.draw_text(shortcut, rect(r.right - sc_w - 8.0, r.top, sc_w, 32.0), FontKind::Regular, 10.5, t.text_tertiary, HAlign::Right, VAlign::Center, false);
                    }
                    self.hits.push((r, *action));
                    item_idx += 1;
                    y += 34.0;
                }
            }
        }
        let _ = surf.end_draw();
        self.surface = Some(surf);
    }

    fn take_callback(&mut self) -> Box<dyn FnOnce(TrayAction)> {
        std::mem::replace(&mut self.on_action, Box::new(|_| {}))
    }
}

unsafe extern "system" fn flyout_wnd_proc(hwnd: HWND, msg: u32, wparam: WPARAM, lparam: LPARAM) -> LRESULT {
    let ptr = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *mut FlyoutState;
    if !ptr.is_null() {
        type PendingAction = (Box<dyn FnOnce(TrayAction)>, TrayAction);
        let mut invoke_after: Option<PendingAction> = None;
        {
            let st = &mut *ptr;
            match msg {
                WM_PAINT => {
                    let mut ps = PAINTSTRUCT::default();
                    let _ = BeginPaint(hwnd, &mut ps);
                    st.paint();
                    let _ = EndPaint(hwnd, &ps);
                    return LRESULT(0);
                }
                WM_MOUSEMOVE => {
                    if !st.tracking_mouse {
                        let mut tme = TRACKMOUSEEVENT {
                            cbSize: std::mem::size_of::<TRACKMOUSEEVENT>() as u32,
                            dwFlags: TME_LEAVE,
                            hwndTrack: hwnd,
                            dwHoverTime: 0,
                        };
                        let _ = TrackMouseEvent(&mut tme);
                        st.tracking_mouse = true;
                    }
                    let lx = (lparam.0 & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                    let ly = ((lparam.0 >> 16) & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                    let new_hov = st.hits.iter().position(|(r, _)| pt_in_rect(lx, ly, *r));
                    if new_hov != st.hover_idx {
                        st.hover_idx = new_hov;
                        st.focused_idx = None;
                        let _ = InvalidateRect(hwnd, None, false);
                    }
                    return LRESULT(0);
                }
                WM_MOUSELEAVE => {
                    st.tracking_mouse = false;
                    if st.hover_idx.is_some() {
                        st.hover_idx = None;
                        let _ = InvalidateRect(hwnd, None, false);
                    }
                    return LRESULT(0);
                }
                WM_LBUTTONDOWN => {
                    let lx = (lparam.0 & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                    let ly = ((lparam.0 >> 16) & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                    if let Some(&(_, act)) = st.hits.iter().find(|(r, _)| pt_in_rect(lx, ly, *r)) {
                        invoke_after = Some((st.take_callback(), act));
                    }
                }
                WM_KEYDOWN => {
                    let count = st.item_count();
                    match wparam.0 {
                        0x1B => {
                            let _ = DestroyWindow(hwnd);
                            return LRESULT(0);
                        }
                        0x28 if count > 0 => {
                            st.focused_idx = Some(match st.focused_idx {
                                Some(i) => (i + 1) % count,
                                None => 0,
                            });
                            let _ = InvalidateRect(hwnd, None, false);
                            return LRESULT(0);
                        }
                        0x26 if count > 0 => {
                            st.focused_idx = Some(match st.focused_idx {
                                Some(i) => if i == 0 { count - 1 } else { i - 1 },
                                None => count - 1,
                            });
                            let _ = InvalidateRect(hwnd, None, false);
                            return LRESULT(0);
                        }
                        0x24 if count > 0 => {
                            st.focused_idx = Some(0);
                            let _ = InvalidateRect(hwnd, None, false);
                            return LRESULT(0);
                        }
                        0x23 if count > 0 => {
                            st.focused_idx = Some(count - 1);
                            let _ = InvalidateRect(hwnd, None, false);
                            return LRESULT(0);
                        }
                        0x0D | 0x20 => {
                            if let Some(idx) = st.focused_idx {
                                if let Some(&(_, act)) = st.hits.get(idx) {
                                    invoke_after = Some((st.take_callback(), act));
                                }
                            }
                        }
                        _ => {}
                    }
                }
                WM_ACTIVATE => {
                    if (wparam.0 & 0xFFFF) as u32 == WA_INACTIVE {
                        let _ = DestroyWindow(hwnd);
                    }
                    return LRESULT(0);
                }
                WM_CLOSE => {
                    let _ = DestroyWindow(hwnd);
                    return LRESULT(0);
                }
                WM_DESTROY => {
                    let _ = ACTIVE_FLYOUT.compare_exchange(hwnd.0 as isize, 0, std::sync::atomic::Ordering::SeqCst, std::sync::atomic::Ordering::Relaxed);
                    SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                    drop(Box::from_raw(ptr));
                    return LRESULT(0);
                }
                _ => {}
            }
        }
        // DestroyWindow drops FlyoutState in WM_DESTROY, so run outside &mut FlyoutState borrow
        if let Some((cb, act)) = invoke_after {
            let _ = DestroyWindow(hwnd);
            cb(act);
            return LRESULT(0);
        }
    }
    DefWindowProcW(hwnd, msg, wparam, lparam)
}
