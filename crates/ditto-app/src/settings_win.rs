use crate::d2d::{pt_in_rect, rect, D2dSurface, FontKind, HAlign, VAlign};
use crate::dialogs::{
    pick_folder, pick_open_file, pick_save_file, show_text_modal, show_text_modal_4, DialogAction,
};
use crate::theme::{
    apply_dwm_backdrop, apply_window_icons, enable_dark_mode_menus, load_app_icons, FluentTheme,
};
use ditto_core::models::*;
use ditto_core::settings::to_wide_null;
use ditto_core::smart_tools::format_bytes_pretty;
use ditto_core::updater::{check_latest_github_release, DownloadState, ReleaseInfo};
use ditto_core::AppController;
use std::path::PathBuf;
use std::sync::{Arc, Mutex};
use windows::core::PCWSTR;
use windows::Win32::Foundation::{HWND, LPARAM, LRESULT, RECT, WPARAM};
use windows::Win32::Graphics::Direct2D::Common::D2D_RECT_F;
use windows::Win32::Graphics::Gdi::InvalidateRect;
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::UI::HiDpi::GetDpiForWindow;
use windows::Win32::UI::Input::KeyboardAndMouse::{GetAsyncKeyState, VK_CONTROL, VK_SHIFT};
use windows::Win32::UI::Shell::ShellExecuteW;
use windows::Win32::UI::WindowsAndMessaging::{
    CreateWindowExW, DefWindowProcW, DestroyWindow, GetClientRect, GetWindowLongPtrW, IsWindow,
    KillTimer, LoadCursorW, PostQuitMessage, RegisterClassExW, SetForegroundWindow, SetTimer,
    SetWindowLongPtrW, SetWindowPos, ShowWindow, CS_HREDRAW, CS_VREDRAW, GWLP_USERDATA, IDC_ARROW,
    SWP_NOACTIVATE, SW_RESTORE, SW_SHOW, WM_CLOSE, WM_DESTROY, WM_DPICHANGED, WM_KEYDOWN,
    WM_LBUTTONDOWN, WM_MOUSEMOVE, WM_MOUSEWHEEL, WM_PAINT, WM_SIZE, WM_TIMER, WNDCLASSEXW,
    WS_EX_APPWINDOW, WS_OVERLAPPEDWINDOW,
};

const WM_SETTINGCHANGE_MSG: u32 = 0x001A;
const WM_DWMCOLORIZATIONCOLORCHANGED_MSG: u32 = 0x0320;

const DROPDOWN_ITEM_H: f32 = 32.0;
const DROPDOWN_MAX_VISIBLE: usize = 8;

fn highlight_after_scroll(offset: usize, previous: usize, hover: Option<usize>) -> usize {
    hover
        .unwrap_or(previous)
        .clamp(offset, offset + DROPDOWN_MAX_VISIBLE - 1)
}

#[test]
fn wheel_selection_stays_visible() {
    assert_eq!(highlight_after_scroll(1, 0, Some(1)), 1);
    assert_eq!(highlight_after_scroll(1, 0, None), 1);
    assert_eq!(highlight_after_scroll(0, 8, None), 7);
    assert_eq!(highlight_after_scroll(1, 3, Some(8)), 8);
}

#[derive(Clone, PartialEq, Eq)]
enum HitAction {
    SelectTab(usize),
    Toggle(&'static str),
    ToggleDropdown(&'static str),
    Button(&'static str),
    DeleteLargest(i64),
}

struct HitZone {
    rect: D2D_RECT_F,
    action: HitAction,
    is_content: bool,
}

struct OpenDropdown {
    key: &'static str,
    anchor_rect: D2D_RECT_F,
    popup_rect: D2D_RECT_F,
    item_rects: Vec<D2D_RECT_F>,
    highlighted_idx: usize,
    scroll_offset: usize,
    option_count: usize,
}

#[derive(Debug, PartialEq)]
enum DropdownKey {
    Accept,
    Cancel,
    Tab,
    Stay,
}

impl OpenDropdown {
    fn key_action(&mut self, vk: u32) -> DropdownKey {
        let last = self.option_count.saturating_sub(1);
        match vk {
            0x28 => self.highlighted_idx = (self.highlighted_idx + 1).min(last),
            0x26 => self.highlighted_idx = self.highlighted_idx.saturating_sub(1),
            0x24 => self.highlighted_idx = 0,
            0x23 => self.highlighted_idx = last,
            0x0D | 0x20 if self.option_count > 0 => return DropdownKey::Accept,
            0x1B => return DropdownKey::Cancel,
            0x09 => return DropdownKey::Tab,
            _ => return DropdownKey::Stay,
        }
        self.scroll_offset = self.scroll_offset.clamp(
            (self.highlighted_idx + 1).saturating_sub(DROPDOWN_MAX_VISIBLE),
            self.highlighted_idx,
        );
        DropdownKey::Stay
    }
}

#[test]
fn dropdown_keyboard_navigation_and_commit() {
    let mut dd = OpenDropdown {
        key: "left_click",
        anchor_rect: Default::default(),
        popup_rect: Default::default(),
        item_rects: Vec::new(),
        highlighted_idx: 0,
        scroll_offset: 0,
        option_count: 9,
    };
    assert_eq!(dd.key_action(0x23), DropdownKey::Stay);
    assert_eq!((dd.highlighted_idx, dd.scroll_offset), (8, 1));
    dd.key_action(0x28);
    assert_eq!(dd.highlighted_idx, 8);
    dd.key_action(0x26);
    assert_eq!(dd.highlighted_idx, 7);
    dd.key_action(0x24);
    assert_eq!((dd.highlighted_idx, dd.scroll_offset), (0, 0));
    assert_eq!(dd.key_action(0x0D), DropdownKey::Accept);
    assert_eq!(dd.key_action(0x20), DropdownKey::Accept);
    assert_eq!(dd.key_action(0x1B), DropdownKey::Cancel);
    assert_eq!(dd.key_action(0x09), DropdownKey::Tab);
}

pub struct SettingsWindowState {
    pub hwnd: HWND,
    slot: Arc<Mutex<Option<isize>>>,
    ctrl: Arc<AppController>,
    on_settings_changed: Arc<dyn Fn() + Send + Sync>,
    surface: Option<D2dSurface>,
    theme: FluentTheme,
    width: f32,
    height: f32,
    dpi: f32,
    active_tab: usize,
    scroll_y: f32,
    content_h: f32,
    viewport_h: f32,
    vp_rect: D2D_RECT_F,
    hover_pt: (f32, f32),
    hover_hit_idx: Option<usize>,
    hover_dd_idx: Option<usize>,
    hits: Vec<HitZone>,
    open_dropdown: Option<OpenDropdown>,
    focused_idx: Option<usize>,
    keyboard_nav: bool,
    advanced_ai_open: bool,
    status_banner: Arc<Mutex<String>>,
    latest_release: Arc<Mutex<Option<ReleaseInfo>>>,
    ocr_langs: Vec<(String, String)>,
    largest_clips: Vec<LargestClipInfo>,
}

const TAB_LABELS: &[(&str, &str)] = &[
    ("\u{E713}", "General"),
    ("\u{E765}", "Shortcuts & Clicks"),
    ("\u{E790}", "Appearance"),
    ("\u{E9D9}", "Performance"),
    ("\u{E72E}", "Privacy & Rules"),
    ("\u{E896}", "Data & Sync"),
    ("\u{E99A}", "Offline AI & OCR"),
    ("\u{E946}", "About & Updates"),
];

pub fn open_or_focus_settings(
    ctrl: Arc<AppController>,
    slot: &Arc<Mutex<Option<isize>>>,
    initial_tab: usize,
    on_changed: Arc<dyn Fn() + Send + Sync>,
) {
    unsafe {
        if let Some(raw) = *slot.lock().unwrap() {
            let h = HWND(raw as *mut _);
            if IsWindow(h).as_bool() {
                let ptr = GetWindowLongPtrW(h, GWLP_USERDATA) as *mut SettingsWindowState;
                if !ptr.is_null() {
                    let st = &mut *ptr;
                    st.active_tab = initial_tab.min(TAB_LABELS.len() - 1);
                    st.scroll_y = 0.0;
                    st.open_dropdown = None;
                    st.focused_idx = None;
                    st.largest_clips = st.ctrl.db.get_largest_clips(8);
                    let _ = InvalidateRect(h, None, false);
                }
                let _ = ShowWindow(h, SW_RESTORE);
                let _ = SetForegroundWindow(h);
                return;
            }
        }

        let hinst = GetModuleHandleW(None).unwrap_or_default();
        let cls = to_wide_null("DittoFluentSettingsWin");
        let (hicon_big, hicon_sm) = load_app_icons();
        let wc = WNDCLASSEXW {
            cbSize: std::mem::size_of::<WNDCLASSEXW>() as u32,
            style: CS_HREDRAW | CS_VREDRAW,
            lpfnWndProc: Some(settings_wnd_proc),
            hInstance: hinst.into(),
            hIcon: hicon_big,
            hIconSm: hicon_sm,
            hCursor: LoadCursorW(None, IDC_ARROW).unwrap_or_default(),
            lpszClassName: PCWSTR(cls.as_ptr()),
            ..Default::default()
        };
        let _ = RegisterClassExW(&wc);

        let title = to_wide_null("DittoFluent Settings");
        let hwnd = CreateWindowExW(
            WS_EX_APPWINDOW,
            PCWSTR(cls.as_ptr()),
            PCWSTR(title.as_ptr()),
            WS_OVERLAPPEDWINDOW,
            180,
            100,
            920,
            680,
            HWND::default(),
            None,
            hinst,
            None,
        )
        .unwrap_or_default();
        if hwnd.0.is_null() {
            return;
        }

        let dpi = GetDpiForWindow(hwnd).max(96) as f32;
        if (dpi - 96.0).abs() > 1.0 {
            let scaled_w = (920.0 * dpi / 96.0).round() as i32;
            let scaled_h = (680.0 * dpi / 96.0).round() as i32;
            let _ = SetWindowPos(hwnd, None, 180, 100, scaled_w, scaled_h, SWP_NOACTIVATE);
        }

        let (theme_mode, backdrop) = {
            let sm = ctrl.settings.lock().unwrap();
            (sm.settings().theme_mode, sm.settings().backdrop_mode)
        };
        let theme = FluentTheme::resolve(theme_mode, backdrop);
        apply_window_icons(hwnd);
        enable_dark_mode_menus(theme.is_dark);
        apply_dwm_backdrop(hwnd, backdrop, theme.is_dark);

        let mut rc = RECT::default();
        let _ = GetClientRect(hwnd, &mut rc);
        let wpx = (rc.right - rc.left).max(1) as u32;
        let hpx = (rc.bottom - rc.top).max(1) as u32;
        let surface = D2dSurface::new(hwnd, wpx, hpx, dpi).ok();

        let mut ocr_langs = vec![("".to_string(), "Auto (Windows Languages)".to_string())];
        ocr_langs.extend(ditto_core::ocr::get_installed_ocr_languages());
        let largest = ctrl.db.get_largest_clips(8);

        let state = Box::new(SettingsWindowState {
            hwnd,
            slot: slot.clone(),
            ctrl,
            on_settings_changed: on_changed,
            surface,
            theme,
            width: wpx as f32 * 96.0 / dpi,
            height: hpx as f32 * 96.0 / dpi,
            dpi,
            active_tab: initial_tab.min(TAB_LABELS.len() - 1),
            scroll_y: 0.0,
            content_h: 600.0,
            viewport_h: (hpx as f32 * 96.0 / dpi - 20.0).max(100.0),
            vp_rect: rect(220.0, 10.0, 680.0, 660.0),
            hover_pt: (-1.0, -1.0),
            hover_hit_idx: None,
            hover_dd_idx: None,
            hits: Vec::new(),
            open_dropdown: None,
            focused_idx: None,
            keyboard_nav: false,
            advanced_ai_open: false,
            status_banner: Arc::new(Mutex::new(String::new())),
            latest_release: Arc::new(Mutex::new(None)),
            ocr_langs,
            largest_clips: largest,
        });
        let raw_ptr = Box::into_raw(state);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, raw_ptr as isize);
        *slot.lock().unwrap() = Some(hwnd.0 as isize);

        // 250ms UI refresh timer (only repaints when Perf tab or downloads are active)
        SetTimer(hwnd, 77, 250, None);
        let _ = ShowWindow(hwnd, SW_SHOW);
        let _ = SetForegroundWindow(hwnd);
        let _ = InvalidateRect(hwnd, None, false);
    }
}

fn click_action_labels() -> Vec<String> {
    vec![
        "Select Only",
        "Select & Preview",
        "Paste Clip",
        "Paste Plain Text",
        "Edit Clip",
        "Toggle Pin",
        "Add to Queue",
        "Delete Clip",
        "None",
    ]
    .into_iter()
    .map(String::from)
    .collect()
}

fn font_size_values() -> &'static [i32] {
    &[11, 12, 13, 14, 15, 16, 17, 18]
}

fn max_clips_values() -> &'static [i32] {
    &[500, 1000, 2500, 5000]
}

fn expire_days_values() -> &'static [i32] {
    &[30, 90, 365, 0]
}

fn secret_timeout_values() -> &'static [i32] {
    &[30, 60, 120, 300]
}

fn ai_idle_values() -> &'static [i32] {
    &[60, 75, 120, 300]
}

fn dl_segments_values() -> &'static [i32] {
    &[4, 8, 12, 16]
}

#[test]
fn all_dropdown_choices_round_trip_on_disk() {
    use ditto_core::settings::SettingsManager;
    let dir = std::env::temp_dir().join(format!("DittoDropdowns-{}", std::process::id()));
    std::fs::create_dir(&dir).unwrap();
    let languages = [
        ("en-US".into(), "English".into()),
        ("fr-FR".into(), "French".into()),
    ];
    let mut manager = SettingsManager::with_data_dir(dir.clone());
    let mut choices = 0;
    for key in [
        "position_mode",
        "left_click",
        "double_click",
        "middle_click",
        "theme_mode",
        "backdrop_mode",
        "card_density",
        "font_size",
        "max_clips",
        "expire_days",
        "secret_timeout",
        "ocr_lang",
        "ai_tier",
        "ai_idle_sec",
        "update_freq",
        "dl_segments",
    ] {
        let (labels, _) = SettingsWindowState::options_for(key, manager.settings(), &languages);
        assert!(!labels.is_empty(), "{key}");
        for (idx, label) in labels.iter().enumerate() {
            SettingsWindowState::set_option(manager.settings_mut(), key, idx, &languages);
            manager.save();
            let mut reloaded = SettingsManager::with_data_dir(dir.clone());
            reloaded.load();
            let (_, selected) =
                SettingsWindowState::options_for(key, reloaded.settings(), &languages);
            assert_eq!(selected, idx, "{key}: {label}");
            choices += 1;
        }
    }
    println!("{choices} persisted dropdown choices");
}

impl SettingsWindowState {
    fn refresh_theme(&mut self) {
        let (tm, bd) = {
            let sm = self.ctrl.settings.lock().unwrap();
            (sm.settings().theme_mode, sm.settings().backdrop_mode)
        };
        self.theme = FluentTheme::resolve(tm, bd);
        enable_dark_mode_menus(self.theme.is_dark);
        apply_dwm_backdrop(self.hwnd, bd, self.theme.is_dark);
    }

    fn needs_timer_repaint(&self) -> bool {
        if self.active_tab == 3 {
            return true;
        }
        let ai_prog = self.ctrl.ai.download_progress();
        if matches!(
            ai_prog.state,
            DownloadState::Downloading | DownloadState::Paused | DownloadState::Verifying
        ) {
            return true;
        }
        let upd_prog = self.ctrl.updater.progress();
        matches!(
            upd_prog.state,
            DownloadState::Downloading | DownloadState::Paused | DownloadState::Verifying
        )
    }

    fn dropdown_options(&self, key: &str, s: &AppSettings) -> (Vec<String>, usize) {
        Self::options_for(key, s, &self.ocr_langs)
    }

    fn options_for(key: &str, s: &AppSettings, languages: &[(String, String)]) -> (Vec<String>, usize) {
        match key {
            "position_mode" => (
                vec!["At Cursor", "Last Position", "Center Screen", "At Text Caret"]
                    .into_iter()
                    .map(String::from)
                    .collect(),
                (s.position_mode as usize).min(3),
            ),
            "left_click" => (click_action_labels(), (s.left_click_action as usize).min(8)),
            "double_click" => (click_action_labels(), (s.double_click_action as usize).min(8)),
            "middle_click" => (click_action_labels(), (s.middle_click_action as usize).min(8)),
            "theme_mode" => (
                vec!["System", "Light", "Dark"].into_iter().map(String::from).collect(),
                (s.theme_mode as usize).min(2),
            ),
            "backdrop_mode" => (
                vec!["Mica Alt", "Mica", "Acrylic", "Solid"]
                    .into_iter()
                    .map(String::from)
                    .collect(),
                (s.backdrop_mode as usize).min(3),
            ),
            "card_density" => (
                vec!["Compact", "Comfortable", "Cozy", "Ultra-Compact (1-Line)"]
                    .into_iter()
                    .map(String::from)
                    .collect(),
                (s.card_density as usize).min(3),
            ),
            "font_size" => {
                let vals = font_size_values();
                let labels = vals.iter().map(|v| format!("{} px", v)).collect();
                let idx = vals.iter().position(|&v| v == s.font_size).unwrap_or(2);
                (labels, idx)
            }
            "max_clips" => {
                let vals = max_clips_values();
                let labels = vals.iter().map(|v| format!("{}", v)).collect();
                let idx = vals.iter().position(|&v| v == s.max_clips).unwrap_or(1);
                (labels, idx)
            }
            "expire_days" => {
                let vals = expire_days_values();
                let labels = vals
                    .iter()
                    .map(|&v| if v == 0 { "Never".to_string() } else { format!("{} days", v) })
                    .collect();
                let idx = vals.iter().position(|&v| v == s.expire_days).unwrap_or(1);
                (labels, idx)
            }
            "secret_timeout" => {
                let vals = secret_timeout_values();
                let labels = vals.iter().map(|v| format!("{} sec", v)).collect();
                let idx = vals
                    .iter()
                    .position(|&v| v == s.secret_expire_seconds)
                    .unwrap_or(2);
                (labels, idx)
            }
            "ocr_lang" => {
                let labels = languages.iter().map(|(_, n)| n.clone()).collect();
                let idx = languages.iter()
                    .position(|(tag, _)| *tag == s.ocr_language_tag)
                    .unwrap_or(0);
                (labels, idx)
            }
            "ai_tier" => {
                let labels = vec![
                    "Local similarity search (no download)",
                    "Balanced — Recommended (~1.1 GB)",
                    "Best Quality (~2.0 GB)",
                    "Use my own AI file (.gguf)",
                ]
                .into_iter()
                .map(String::from)
                .collect();
                // Map legacy NeuralOcr cleanly to Balanced (Fast)
                let idx = match s.ai_model_tier {
                    AiModelTier::SearchOnly => 0,
                    AiModelTier::Fast | AiModelTier::NeuralOcr => 1,
                    AiModelTier::Quality => 2,
                    AiModelTier::CustomGguf => 3,
                };
                (labels, idx)
            }
            "ai_idle_sec" => {
                let vals = ai_idle_values();
                let labels = vals.iter().map(|v| format!("{} seconds", v)).collect();
                let idx = vals
                    .iter()
                    .position(|&v| v == s.ai_idle_unload_seconds)
                    .unwrap_or(1);
                (labels, idx)
            }
            "update_freq" => (
                vec!["Daily", "Every 3 Days", "Weekly", "Every 2 Weeks", "Monthly", "Manual Only"]
                    .into_iter()
                    .map(String::from)
                    .collect(),
                (s.update_frequency as usize).min(5),
            ),
            "dl_segments" => {
                let vals = dl_segments_values();
                let labels = vals.iter().map(|v| format!("{} segments", v)).collect();
                let idx = vals
                    .iter()
                    .position(|&v| v == s.download_segments)
                    .unwrap_or(1);
                (labels, idx)
            }
            _ => (Vec::new(), 0),
        }
    }

    /// Returns `true` if the window theme/backdrop must be refreshed.
    fn apply_dropdown_selection(&mut self, key: &str, idx: usize) -> bool {
        let mut sm = self.ctrl.settings.lock().unwrap();
        let refresh = Self::set_option(sm.settings_mut(), key, idx, &self.ocr_langs);
        sm.save();
        drop(sm);
        if refresh {
            self.refresh_theme();
        }
        refresh
    }

    fn set_option(
        s: &mut AppSettings,
        key: &str,
        idx: usize,
        languages: &[(String, String)],
    ) -> bool {
        let mut needs_theme_refresh = false;
        match key {
            "position_mode" => s.position_mode = PopupPositionMode::from_i32((idx.min(3)) as i32),
            "left_click" => s.left_click_action = MouseClickAction::from_i32((idx.min(8)) as i32),
            "double_click" => {
                s.double_click_action = MouseClickAction::from_i32((idx.min(8)) as i32)
            }
            "middle_click" => {
                s.middle_click_action = MouseClickAction::from_i32((idx.min(8)) as i32)
            }
            "theme_mode" => {
                s.theme_mode = AppThemeMode::from_i32((idx.min(2)) as i32);
                needs_theme_refresh = true;
            }
            "backdrop_mode" => {
                s.backdrop_mode = BackdropMode::from_i32((idx.min(3)) as i32);
                needs_theme_refresh = true;
            }
            "card_density" => s.card_density = CardDensity::from_i32((idx.min(3)) as i32),
            "font_size" => {
                if let Some(&v) = font_size_values().get(idx) {
                    s.font_size = v;
                }
            }
            "max_clips" => {
                if let Some(&v) = max_clips_values().get(idx) {
                    s.max_clips = v;
                }
            }
            "expire_days" => {
                if let Some(&v) = expire_days_values().get(idx) {
                    s.expire_days = v;
                }
            }
            "secret_timeout" => {
                if let Some(&v) = secret_timeout_values().get(idx) {
                    s.secret_expire_seconds = v;
                }
            }
            "ocr_lang" => {
                if let Some((tag, _)) = languages.get(idx) {
                    s.ocr_language_tag = tag.clone();
                }
            }
            "ai_tier" => {
                s.ai_model_tier = match idx {
                    0 => AiModelTier::SearchOnly,
                    1 => AiModelTier::Fast,
                    2 => AiModelTier::Quality,
                    3 => AiModelTier::CustomGguf,
                    _ => AiModelTier::Fast,
                };
            }
            "ai_idle_sec" => {
                if let Some(&v) = ai_idle_values().get(idx) {
                    s.ai_idle_unload_seconds = v;
                }
            }
            "update_freq" => {
                s.update_frequency = UpdateCheckFrequency::from_i32((idx.min(5)) as i32)
            }
            "dl_segments" => {
                if let Some(&v) = dl_segments_values().get(idx) {
                    s.download_segments = v;
                }
            }
            _ => {}
        }
        needs_theme_refresh
    }

    fn open_dropdown_for(&mut self, key: &'static str, anchor_rect: D2D_RECT_F) {
        let s = self.ctrl.settings.lock().unwrap().settings().clone();
        let (opts, selected_idx) = self.dropdown_options(key, &s);
        if opts.is_empty() {
            return;
        }
        let scroll_offset = if opts.len() > DROPDOWN_MAX_VISIBLE && selected_idx >= DROPDOWN_MAX_VISIBLE {
            (selected_idx + 1 - DROPDOWN_MAX_VISIBLE).min(opts.len() - DROPDOWN_MAX_VISIBLE)
        } else {
            0
        };
        self.open_dropdown = Some(OpenDropdown {
            key,
            anchor_rect,
            popup_rect: rect(0.0, 0.0, 0.0, 0.0),
            item_rects: Vec::new(),
            highlighted_idx: selected_idx,
            scroll_offset,
            option_count: opts.len(),
        });
    }

    fn paint(&mut self) {
        let Some(mut surf) = self.surface.take() else {
            return;
        };
        self.hits.clear();
        let t = self.theme;
        let w = self.width;
        let h = self.height;
        let nav_w = 212.0;

        surf.begin_draw(t.window_tint);

        // Left navigation sidebar
        surf.fill_rounded_rect(rect(10.0, 10.0, nav_w - 16.0, h - 20.0), 10.0, t.surface_subtle);
        surf.draw_text(
            "Settings",
            rect(26.0, 22.0, nav_w - 40.0, 28.0),
            FontKind::Bold,
            18.0,
            t.text_primary,
            HAlign::Left,
            VAlign::Center,
            false,
        );

        for (idx, &(glyph, label)) in TAB_LABELS.iter().enumerate() {
            let y = 64.0 + idx as f32 * 40.0;
            let r = rect(18.0, y, nav_w - 32.0, 34.0);
            let active = idx == self.active_tab;
            let hovered = self.open_dropdown.is_none() && pt_in_rect(self.hover_pt.0, self.hover_pt.1, r);
            if active {
                surf.fill_rounded_rect(r, 7.0, t.surface_card_selected);
                surf.fill_rounded_rect(rect(r.left + 2.0, r.top + 8.0, 3.0, 18.0), 1.5, t.accent);
            } else if hovered {
                surf.fill_rounded_rect(r, 7.0, t.surface_card_hover);
            }
            surf.draw_text(
                glyph,
                rect(r.left + 12.0, r.top, 20.0, r.bottom - r.top),
                FontKind::Icon,
                14.0,
                if active { t.accent } else { t.text_secondary },
                HAlign::Center,
                VAlign::Center,
                false,
            );
            surf.draw_text(
                label,
                rect(r.left + 38.0, r.top, r.right - r.left - 44.0, r.bottom - r.top),
                if active { FontKind::SemiBold } else { FontKind::Regular },
                13.0,
                if active { t.text_primary } else { t.text_secondary },
                HAlign::Left,
                VAlign::Center,
                false,
            );
            let hit_idx = self.hits.len();
            self.hits.push(HitZone {
                rect: r,
                action: HitAction::SelectTab(idx),
                is_content: false,
            });
            if self.keyboard_nav && self.open_dropdown.is_none() && self.focused_idx == Some(hit_idx) {
                surf.stroke_rounded_rect(r, 7.0, 2.0, t.accent);
            }
        }

        // Pinned status banner above the scroll viewport so lower-tab feedback is always visible
        let vp_left = nav_w + 8.0;
        let vp_w = (w - nav_w - 20.0).max(200.0);
        let mut vp_top = 10.0;
        let banner = self.status_banner.lock().unwrap().clone();
        if !banner.is_empty() {
            let br = rect(vp_left + 14.0, vp_top + 4.0, (vp_w - 34.0).max(180.0), 36.0);
            surf.fill_rounded_rect(br, 8.0, t.accent_subtle);
            surf.stroke_rounded_rect(br, 8.0, 1.0, t.accent.with_alpha(0.45));
            surf.draw_text(
                &banner,
                rect(br.left + 14.0, br.top, br.right - br.left - 28.0, 36.0),
                FontKind::SemiBold,
                12.5,
                t.text_primary,
                HAlign::Left,
                VAlign::Center,
                false,
            );
            vp_top += 48.0;
        }

        // Right scrollable content viewport
        let vp = rect(vp_left, vp_top, vp_w, (h - vp_top - 10.0).max(100.0));
        self.viewport_h = vp.bottom - vp.top;
        self.vp_rect = vp;
        surf.push_clip(vp);

        let content_x = vp.left + 14.0;
        let content_w = (vp.right - vp.left - 34.0).max(180.0);
        let mut y = vp.top + 12.0 - self.scroll_y;
        let start_y = y;

        let s = self.ctrl.settings.lock().unwrap().settings().clone();
        let tab_title = TAB_LABELS[self.active_tab].1;
        surf.draw_text(
            tab_title,
            rect(content_x, y, content_w, 30.0),
            FontKind::Bold,
            21.0,
            t.text_primary,
            HAlign::Left,
            VAlign::Center,
            false,
        );
        y += 42.0;

        match self.active_tab {
            0 => {
                // GENERAL
                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Startup & Elevation");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Launch DittoFluent at Windows startup", "Starts silently in the system tray when you sign in", s.launch_at_startup, "launch_at_startup");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Elevated paste access (Administrator)", "Allows pasting directly into Administrator apps like Task Manager & elevated terminals", s.run_elevated, "run_elevated");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Start minimized to tray", "Keep main window hidden until opened via hotkey or tray icon", s.start_minimized, "start_minimized");

                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Popup & Paste Behavior");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Auto-paste on clip activation", "Immediately sends Ctrl+V into the target window when pasting a clip", s.auto_paste_on_select, "auto_paste_on_select");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Hide popup when clicking outside", "Dismisses DittoFluent automatically unless pinned Always-on-Top", s.hide_on_deactivate, "hide_on_deactivate");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Keep open (Always on Top)", "Floats DittoFluent above all apps without stealing keyboard focus", s.keep_open_pinned, "keep_open_pinned");
                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Popup position", "Where DittoFluent appears when opened via global hotkey", "position_mode", &s);
            }
            1 => {
                // SHORTCUTS & CLICKS
                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Mouse Click Actions");
                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Single Left-Click on clip", "Default: Select Only so you can inspect clips cleanly", "left_click", &s);
                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Double-Click on clip", "Default: Paste Clip directly into your active app", "double_click", &s);
                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Middle-Click on clip", "Default: Paste as unformatted plain text", "middle_click", &s);

                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Global & In-App Shortcuts");
                let kb_summary = format!(
                    "Open: {}   ·   Plain Paste: {}   ·   Queue Paste: {}\nPaste: {}   ·   Plain: {}   ·   Smart Paste: {}   ·   Preview: {}",
                    ditto_core::settings::SettingsManager::format_hotkey_display(s.hotkey_modifiers, s.hotkey_vk),
                    ditto_core::settings::SettingsManager::format_hotkey_display(s.plain_paste_modifiers, s.plain_paste_vk),
                    ditto_core::settings::SettingsManager::format_hotkey_display(s.queue_paste_modifiers, s.queue_paste_vk),
                    ditto_core::settings::SettingsManager::format_hotkey_display(s.kb_paste.mods, s.kb_paste.vk),
                    ditto_core::settings::SettingsManager::format_hotkey_display(s.kb_paste_plain.mods, s.kb_paste_plain.vk),
                    ditto_core::settings::SettingsManager::format_hotkey_display(s.kb_contextual_paste.mods, s.kb_contextual_paste.vk),
                    ditto_core::settings::SettingsManager::format_hotkey_display(s.kb_toggle_preview.mods, s.kb_toggle_preview.vk),
                );
                y = self.draw_info_card(&mut surf, (content_x, y, content_w), "Active Key Bindings", &kb_summary, 74.0);
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[("Reset Shortcuts to Defaults", "reset_shortcuts", false)]);
            }
            2 => {
                // APPEARANCE
                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Material & Theme");
                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Color theme", "Match Windows 11 automatically or lock Light / Dark", "theme_mode", &s);
                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Window material", "Native Windows 11 DWM Mica Alt, Mica, Acrylic, or Solid", "backdrop_mode", &s);
                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Clip card density", "Choose comfortable breathing room or ultra-compact 1-line rows", "card_density", &s);
                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Text size", "Adjust clip preview typography size", "font_size", &s);

                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Visual Details");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Show image thumbnails", "Display sharp miniature previews on image clips", s.show_thumbnails, "show_thumbnails");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Show quick-paste numbers (1–9)", "Display Alt+1..9 shortcut badges on the top clips", s.show_quick_numbers, "show_quick_numbers");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Group clips by time headers", "Show Today, Yesterday, This Week & Older dividers", s.show_time_group_headers, "show_time_group_headers");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Color-tag card tints", "Subtly tint clip cards that have a color tag assigned", s.tint_color_tag_cards, "tint_color_tag_cards");
            }
            3 => {
                // PERFORMANCE & STORAGE
                let st = self.ctrl.get_perf_stats();
                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Live Telemetry (Pure Native Rust)");
                let tile_w = (content_w - 24.0) / 4.0;
                let tiles = [
                    ("Working Set RAM", format!("{:.1} MB", st.working_set_mb)),
                    ("Database Size", format!("{:.2} MB", st.database_size_mb)),
                    ("Stored Clips", format!("{} ({} pinned)", st.total_clips, st.pinned_clips)),
                    ("Last Search", if st.last_search_micros < 1000.0 { format!("{:.0} µs", st.last_search_micros) } else { format!("{:.2} ms", st.last_search_micros / 1000.0) }),
                ];
                for (i, (k, v)) in tiles.iter().enumerate() {
                    let tr = rect(content_x + i as f32 * (tile_w + 8.0), y, tile_w, 60.0);
                    surf.fill_rounded_rect(tr, 8.0, t.surface_card);
                    surf.stroke_rounded_rect(tr, 8.0, 1.0, t.border_card);
                    surf.draw_text(k, rect(tr.left + 10.0, tr.top + 8.0, tile_w - 20.0, 16.0), FontKind::Regular, 11.0, t.text_tertiary, HAlign::Left, VAlign::Center, false);
                    surf.draw_text(v, rect(tr.left + 10.0, tr.top + 28.0, tile_w - 20.0, 22.0), FontKind::SemiBold, 14.0, t.accent, HAlign::Left, VAlign::Center, false);
                }
                y += 72.0;

                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Memory & History Limits");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Store compressed PNG instead of raw DIB", "Reduces screenshot database size by up to 85% with lossless quality", s.store_png_only_for_images, "store_png_only");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Deduplicate repeated clips", "Promotes existing identical clip to the top instead of duplicating", s.deduplicate_clips, "deduplicate");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Auto-trim memory when hidden", "Releases unused RAM pages automatically when DittoFluent is idle", s.trim_memory_on_hide, "trim_on_hide");
                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Maximum stored clips", "Pinned and locked clips are never auto-deleted", "max_clips", &s);
                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Auto-expire unpinned clips", "Set to Never to keep history indefinitely", "expire_days", &s);
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[("Vacuum Database", "vacuum_db", false), ("Trim RAM Now", "trim_ram", false), ("Purge Unpinned", "purge_unpinned", false)]);

                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Largest Clips");
                let largest = self.largest_clips.clone();
                for lc in largest.iter().take(6) {
                    let row = rect(content_x, y, content_w, 40.0);
                    surf.fill_rounded_rect(row, 7.0, t.surface_card);
                    let short: String = lc.title.replace('\n', " ").chars().take(48).collect();
                    surf.draw_text(&short, rect(row.left + 12.0, row.top, content_w - 170.0, 40.0), FontKind::Regular, 12.5, t.text_primary, HAlign::Left, VAlign::Center, false);
                    surf.draw_text(&format_bytes_pretty(lc.bytes), rect(row.right - 150.0, row.top, 70.0, 40.0), FontKind::Regular, 12.0, t.text_secondary, HAlign::Right, VAlign::Center, false);
                    let del = rect(row.right - 68.0, row.top + 7.0, 58.0, 26.0);
                    let hov = self.open_dropdown.is_none() && pt_in_rect(self.hover_pt.0, self.hover_pt.1, del);
                    surf.fill_rounded_rect(del, 6.0, if hov { t.danger.with_alpha(0.25) } else { t.surface_subtle });
                    surf.draw_text("Delete", del, FontKind::SemiBold, 11.5, t.danger, HAlign::Center, VAlign::Center, false);
                    let hit_idx = self.hits.len();
                    self.hits.push(HitZone { rect: del, action: HitAction::DeleteLargest(lc.id), is_content: true });
                    if self.keyboard_nav && self.open_dropdown.is_none() && self.focused_idx == Some(hit_idx) {
                        surf.stroke_rounded_rect(del, 6.0, 2.0, t.accent);
                    }
                    y += 46.0;
                }
            }
            4 => {
                // PRIVACY & RULES
                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Sensitive Content Protection");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Honor password-manager privacy flags", "Ignores sensitive clips from 1Password, Bitwarden, KeePass & Windows", s.honor_privacy_formats, "honor_privacy");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Auto-expire OTP codes, API keys & tokens", "Automatically purges detected secrets after timeout", s.auto_expire_secrets, "auto_expire_secrets");
                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Secret expiration timeout", "How long ephemeral OTPs & keys remain before auto-deletion", "secret_timeout", &s);

                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Per-Application Rules");
                y = self.draw_info_card(&mut surf, (content_x, y, content_w), "Excluded Apps (never captured or sent to AI)", &s.excluded_apps, 62.0);
                y = self.draw_info_card(&mut surf, (content_x, y, content_w), "Shift+Insert Terminal Apps", &s.shift_insert_apps, 56.0);
                y = self.draw_info_card(&mut surf, (content_x, y, content_w), "Force Plain-Text Paste Apps", if s.plain_text_apps.is_empty() { "(None configured)" } else { &s.plain_text_apps }, 56.0);
                y = self.draw_info_card(&mut surf, (content_x, y, content_w), "Auto-Group Rules (exe=Group)", if s.auto_group_rules.is_empty() { "(None configured)" } else { &s.auto_group_rules }, 56.0);
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[("Edit Privacy & App Rules…", "edit_privacy_rules", true)]);
            }
            5 => {
                // DATA, BACKUPS & SYNC
                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Backups & Migration");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Automatic 3-day rolling backups", "Silently creates crash-safe daily snapshots of clips.db", s.enable_auto_backups, "enable_auto_backups");
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[
                    ("Backup Now", "backup_now", false),
                    ("Restore Backup…", "restore_backup", false),
                    ("Import Classic Ditto", "import_ditto", false),
                ]);
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[
                    ("Export JSON…", "export_plain", false),
                    ("Export Encrypted…", "export_enc", false),
                    ("Import Backup…", "import_backup", false),
                ]);

                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Multi-PC AES-256-GCM Encrypted Cloud Folder Sync");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Enable encrypted folder sync", "Sync clips via OneDrive, Dropbox, Google Drive, or Syncthing — zero server required", s.enable_cloud_sync, "enable_cloud_sync");
                let sync_folder = if s.sync_folder_path.is_empty() { "(No sync folder selected)".to_string() } else { s.sync_folder_path.clone() };
                y = self.draw_info_card(&mut surf, (content_x, y, content_w), "Cloud-Synced Folder", &sync_folder, 58.0);
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[
                    ("Choose Sync Folder…", "pick_sync_folder", false),
                    ("Set Passphrase…", "set_sync_pass", false),
                    ("Sync Now", "sync_now", true),
                ]);
            }
            6 => {
                // OFFLINE AI & OCR
                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Smart Text Recognition (OCR)");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Enhance small or dark screenshots", "Automatically upscales, sharpens, and cleans screenshots for higher accuracy", s.enable_enhanced_ocr, "enable_enhanced_ocr");
                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Recognition language", "Language used when copying text from screenshots", "ocr_lang", &s);
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Make copied screenshots searchable", "Reads text from copied screenshots in the background (skips private clips)", s.enable_auto_ocr_index, "enable_auto_ocr");

                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Private Offline AI Assistant");
                let snap = self.ctrl.ai.status_snapshot();
                let ready = self.ctrl.ai.is_tier_ready(s.ai_model_tier);
                let legacy = self.ctrl.ai.legacy_runtime_present();
                let search_only = s.ai_model_tier == AiModelTier::SearchOnly;
                let status_line = if search_only {
                    if ready { "Local similarity search is enabled.".into() }
                    else { "Match words and character sequences locally. No model required.".into() }
                } else if legacy {
                    "Existing AI files must match b13751. Setup adds a separate runtime and keeps your models.".into()
                } else if ready {
                    format!("Ready · {} · {} · {:.0} MB on disk", snap.active_model_name, snap.backend_label, snap.disk_usage_mb)
                } else {
                    "Not set up yet · Pick a size below and click Set Up Offline AI (100% private on your PC)".into()
                };
                y = self.draw_info_card(&mut surf, (content_x, y, content_w), "Offline AI Status", &status_line, 60.0);

                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Choose AI size", "Larger sizes give richer writing & code answers", "ai_tier", &s);

                let setup_btn_lbl = if search_only { "Enable Local Search" } else if legacy { "Set Up b13751 Separately" } else if ready { "Offline AI Ready (Re-verify)" } else { "Set Up Offline AI" };
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[
                    (setup_btn_lbl, "ai_quick_setup", true),
                    ("Remove AI Files", "ai_delete_all", false),
                ]);

                let prog = self.ctrl.ai.download_progress();
                let step_lbl = self.ctrl.ai.active_setup_step();
                if matches!(prog.state, DownloadState::Downloading | DownloadState::Paused | DownloadState::Verifying) {
                    let frac = if prog.total_bytes > 0 {
                        (prog.downloaded_bytes as f32 / prog.total_bytes as f32).clamp(0.0, 1.0)
                    } else {
                        0.0
                    };
                    let pr = rect(content_x, y, content_w, 72.0);
                    surf.fill_rounded_rect(pr, 8.0, t.surface_card);
                    surf.stroke_rounded_rect(pr, 8.0, 1.0, t.accent.with_alpha(0.4));
                    let heading = if step_lbl.is_empty() { prog.status_text.clone() } else { format!("{} · {}", step_lbl, prog.status_text) };
                    surf.draw_text(&heading, rect(pr.left + 12.0, pr.top + 8.0, content_w - 24.0, 20.0), FontKind::SemiBold, 12.0, t.text_primary, HAlign::Left, VAlign::Center, false);
                    let bar_bg = rect(pr.left + 12.0, pr.top + 34.0, content_w - 24.0, 6.0);
                    surf.fill_rounded_rect(bar_bg, 3.0, t.surface_subtle);
                    surf.fill_rounded_rect(rect(bar_bg.left, bar_bg.top, (bar_bg.right - bar_bg.left) * frac, 6.0), 3.0, t.accent);
                    y += 80.0;
                    let pause_lbl = if prog.state == DownloadState::Paused { "Resume" } else { "Pause" };
                    y = self.draw_action_row(&mut surf, content_x, y, content_w, &[(pause_lbl, "ai_dl_pause_resume", false), ("Cancel", "ai_dl_cancel", false)]);
                }

                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Enable Offline AI menu", "Adds writing, summarize, explain code & Smart Paste actions", s.enable_offline_ai, "enable_offline_ai");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Local similarity search (✦)", "Matches shared words and character sequences without a neural model", s.enable_semantic_search, "enable_semantic");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Preview before Smart Paste (Alt+Enter)", "Review AI-adapted text before pasting into your app (Off pastes directly)", s.preview_before_smart_paste, "preview_smart_paste");

                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Storage Location");
                let ai_dir = self.ctrl.ai.ai_root_dir().to_string_lossy().into_owned();
                y = self.draw_info_card(&mut surf, (content_x, y, content_w), "Where AI files are saved", &ai_dir, 58.0);
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[("Change Folder…", "ai_pick_folder", false), ("Open Folder", "ai_open_folder", false)]);

                let adv_lbl = if self.advanced_ai_open { "▾ Hide Advanced AI options" } else { "▸ Advanced AI options" };
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[(adv_lbl, "toggle_adv_ai", false)]);
                if self.advanced_ai_open {
                    y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Use graphics card when available", "Speeds up answers using Vulkan GPU (falls back to CPU automatically)", s.prefer_gpu_acceleration, "prefer_gpu");
                    y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Free AI memory after inactivity", "Automatically unloads background worker so AI RAM returns to 0 MB", "ai_idle_sec", &s);
                    let gguf = if s.custom_gguf_path.is_empty() { "(None selected)".into() } else { s.custom_gguf_path.clone() };
                    y = self.draw_info_card(&mut surf, (content_x, y, content_w), "Custom local AI file (.gguf)", &gguf, 56.0);
                    y = self.draw_action_row(&mut surf, content_x, y, content_w, &[
                        ("Browse .gguf…", "ai_pick_gguf", false),
                        ("Test AI Connection", "ai_test_worker", false),
                        ("Free AI Memory Now", "ai_unload_now", false),
                    ]);
                }
            }
            7 => {
                // ABOUT & UPDATES
                y = self.draw_info_card(
                    &mut surf,
                    (content_x, y, content_w),
                    &format!("{} v{} (Pure Native Rust · Direct2D + Mica)", APP_NAME, APP_VERSION),
                    &format!("Publisher: {}  ·  {}\nZero WebView2 / zero runtime bloat · Drop-in compatible with clips.db", APP_PUBLISHER, APP_LICENSE),
                    78.0,
                );
                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Automatic update check frequency", "Check GitHub Releases silently on schedule", "update_freq", &s);
                y = self.draw_dropdown_card(&mut surf, content_x, y, content_w, "Multi-segment download connections", "Parallel HTTP Range connections for fast downloads", "dl_segments", &s);
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[
                    ("Check for Updates", "check_updates", true),
                    ("Open GitHub Repo", "open_github", false),
                ]);

                let rel_opt = self.latest_release.lock().unwrap().clone();
                if let Some(rel) = rel_opt {
                    let msg = if !rel.check_succeeded {
                        rel.error_message
                    } else if rel.update_available {
                        format!("Update v{} available! Click Download Update below.", rel.latest_version)
                    } else {
                        format!("You're up to date (v{} is the latest release).", APP_VERSION)
                    };
                    y = self.draw_info_card(&mut surf, (content_x, y, content_w), "Update Check Result", &msg, 60.0);
                    if rel.update_available && !rel.asset_download_url.is_empty() {
                        y = self.draw_action_row(&mut surf, content_x, y, content_w, &[("Download & Install Update", "download_update", true)]);
                    }
                }
                let uprog = self.ctrl.updater.progress();
                if matches!(uprog.state, DownloadState::Downloading | DownloadState::Paused | DownloadState::Verifying) {
                    y = self.draw_info_card(&mut surf, (content_x, y, content_w), "Update Download", &uprog.status_text, 56.0);
                    let pl = if uprog.state == DownloadState::Paused { "Resume" } else { "Pause" };
                    y = self.draw_action_row(&mut surf, content_x, y, content_w, &[(pl, "upd_pause_resume", false), ("Cancel", "upd_cancel", false)]);
                }
            }
            _ => {}
        }

        self.content_h = (y - start_y + 32.0).max(self.viewport_h);
        let max_scroll = (self.content_h - self.viewport_h).max(0.0);
        if self.scroll_y > max_scroll {
            self.scroll_y = max_scroll;
        }

        if max_scroll > 2.0 {
            let track_h = self.viewport_h - 16.0;
            let thumb_h = (self.viewport_h / self.content_h * track_h).clamp(28.0, track_h);
            let thumb_y = vp.top + 8.0 + (self.scroll_y / max_scroll) * (track_h - thumb_h);
            surf.fill_rounded_rect(rect(vp.right - 7.0, thumb_y, 4.0, thumb_h), 2.0, t.scrollbar_thumb);
        }

        surf.pop_clip();

        // Render active dropdown popup UNCLIPPED above all settings content
        self.draw_open_dropdown(&mut surf, &s);

        if surf.end_draw() {
            self.surface = Some(surf);
        } else {
            let mut rc = RECT::default();
            unsafe {
                let _ = GetClientRect(self.hwnd, &mut rc);
            }
            let wpx = (rc.right - rc.left).max(1) as u32;
            let hpx = (rc.bottom - rc.top).max(1) as u32;
            self.surface = D2dSurface::new(self.hwnd, wpx, hpx, self.dpi).ok();
        }
    }

    fn draw_open_dropdown(&mut self, surf: &mut D2dSurface, s: &AppSettings) {
        let Some(ref dd_state) = self.open_dropdown else {
            return;
        };
        let key = dd_state.key;
        let anchor = dd_state.anchor_rect;
        let highlighted = dd_state.highlighted_idx;
        let mut scroll_offset = dd_state.scroll_offset;

        let (opts, selected_idx) = self.dropdown_options(key, s);
        if opts.is_empty() {
            self.open_dropdown = None;
            return;
        }

        let visible_count = opts.len().min(DROPDOWN_MAX_VISIBLE);
        if opts.len() > visible_count {
            scroll_offset = scroll_offset.min(opts.len() - visible_count);
        } else {
            scroll_offset = 0;
        }

        let max_chars = opts.iter().map(|o| o.chars().count()).max().unwrap_or(8);
        let anchor_w = anchor.right - anchor.left;
        let popup_w = (max_chars as f32 * 7.2 + 54.0)
            .max(anchor_w)
            .clamp(160.0, (self.width - 24.0).max(160.0));
        let pad_v = 4.0;
        let popup_h = visible_count as f32 * DROPDOWN_ITEM_H + pad_v * 2.0;

        let popup_left = (anchor.right - popup_w).clamp(12.0, (self.width - popup_w - 12.0).max(12.0));
        let space_below = self.height - anchor.bottom - 12.0;
        let popup_top = if space_below >= popup_h || anchor.top - 12.0 < popup_h {
            (anchor.bottom + 4.0).clamp(12.0, (self.height - popup_h - 12.0).max(12.0))
        } else {
            (anchor.top - popup_h - 4.0).max(12.0)
        };
        let popup_rect = rect(popup_left, popup_top, popup_w, popup_h);

        let t = self.theme;
        // Solid opaque popup base matching active theme so underlying cards never bleed through
        let solid_bg = if t.is_dark {
            crate::theme::Rgba::from_u8(0x2B, 0x2B, 0x2E, 1.0)
        } else {
            crate::theme::Rgba::from_u8(0xF9, 0xF9, 0xFB, 1.0)
        };
        let shadow_col = if t.is_dark {
            crate::theme::Rgba::new(0.0, 0.0, 0.0, 0.45)
        } else {
            crate::theme::Rgba::new(0.0, 0.0, 0.0, 0.14)
        };

        // Soft drop shadow halo
        surf.fill_rounded_rect(
            rect(popup_rect.left + 1.0, popup_rect.top + 3.0, popup_w, popup_h),
            8.0,
            shadow_col,
        );
        surf.fill_rounded_rect(popup_rect, 8.0, solid_bg);
        surf.stroke_rounded_rect(popup_rect, 8.0, 1.0, t.border_card);

        let mut item_rects = Vec::with_capacity(visible_count);
        for v in 0..visible_count {
            let opt_idx = scroll_offset + v;
            let label = &opts[opt_idx];
            let ir = rect(
                popup_rect.left + 4.0,
                popup_rect.top + pad_v + v as f32 * DROPDOWN_ITEM_H,
                popup_w - 8.0,
                DROPDOWN_ITEM_H,
            );
            let is_selected = opt_idx == selected_idx;
            let is_hov = self.hover_dd_idx == Some(opt_idx) || highlighted == opt_idx;

            if is_selected {
                surf.fill_rounded_rect(ir, 6.0, t.surface_card_selected);
                surf.fill_rounded_rect(rect(ir.left + 2.0, ir.top + 7.0, 3.0, ir.bottom - ir.top - 14.0), 1.5, t.accent);
            } else if is_hov {
                surf.fill_rounded_rect(ir, 6.0, t.surface_card_hover);
            }
            if self.keyboard_nav && highlighted == opt_idx {
                surf.stroke_rounded_rect(ir, 6.0, 1.2, t.accent.with_alpha(0.7));
            }

            surf.draw_text(
                label,
                rect(ir.left + 12.0, ir.top, (ir.right - ir.left - 36.0).max(40.0), DROPDOWN_ITEM_H),
                if is_selected { FontKind::SemiBold } else { FontKind::Regular },
                12.5,
                t.text_primary,
                HAlign::Left,
                VAlign::Center,
                false,
            );
            if is_selected {
                surf.draw_text(
                    "✓",
                    rect(ir.right - 26.0, ir.top, 20.0, DROPDOWN_ITEM_H),
                    FontKind::SemiBold,
                    12.5,
                    t.accent,
                    HAlign::Center,
                    VAlign::Center,
                    false,
                );
            }
            item_rects.push(ir);
        }

        // Scroll indicator when options overflow visible height
        if opts.len() > visible_count {
            let track_h = popup_h - 16.0;
            let thumb_h = (visible_count as f32 / opts.len() as f32 * track_h).clamp(20.0, track_h);
            let max_off = (opts.len() - visible_count) as f32;
            let thumb_y = popup_rect.top + 8.0 + (scroll_offset as f32 / max_off) * (track_h - thumb_h);
            surf.fill_rounded_rect(rect(popup_rect.right - 5.0, thumb_y, 3.0, thumb_h), 1.5, t.scrollbar_thumb);
        }

        if let Some(ref mut dd_mut) = self.open_dropdown {
            dd_mut.popup_rect = popup_rect;
            dd_mut.item_rects = item_rects;
            dd_mut.scroll_offset = scroll_offset;
            dd_mut.option_count = opts.len();
        }
    }

    fn draw_section_header(&self, surf: &mut D2dSurface, x: f32, y: f32, w: f32, title: &str) -> f32 {
        surf.draw_text(title, rect(x + 2.0, y + 6.0, w, 20.0), FontKind::SemiBold, 12.5, self.theme.text_secondary, HAlign::Left, VAlign::Center, false);
        y + 30.0
    }

    fn draw_info_card(
        &self,
        surf: &mut D2dSurface,
        bounds: (f32, f32, f32),
        title: &str,
        body: &str,
        h: f32,
    ) -> f32 {
        let (x, y, w) = bounds;
        let r = rect(x, y, w, h);
        surf.fill_rounded_rect(r, 8.0, self.theme.surface_card);
        surf.stroke_rounded_rect(r, 8.0, 1.0, self.theme.border_card);
        surf.draw_text(
            title,
            rect(r.left + 16.0, r.top + 10.0, w - 32.0, 18.0),
            FontKind::SemiBold,
            13.0,
            self.theme.text_primary,
            HAlign::Left,
            VAlign::Center,
            false,
        );
        surf.draw_text(
            body,
            rect(r.left + 16.0, r.top + 30.0, w - 32.0, h - 38.0),
            FontKind::Regular,
            12.0,
            self.theme.text_secondary,
            HAlign::Left,
            VAlign::Top,
            true,
        );
        y + h + 8.0
    }

    #[allow(clippy::too_many_arguments)]
    fn draw_toggle_card(&mut self, surf: &mut D2dSurface, x: f32, y: f32, w: f32, title: &str, desc: &str, on: bool, key: &'static str) -> f32 {
        let r = rect(x, y, w, 62.0);
        let hov = self.open_dropdown.is_none() && pt_in_rect(self.hover_pt.0, self.hover_pt.1, r);
        surf.fill_rounded_rect(r, 8.0, if hov { self.theme.surface_card_hover } else { self.theme.surface_card });
        let hit_idx = self.hits.len();
        let focused = self.keyboard_nav && self.open_dropdown.is_none() && self.focused_idx == Some(hit_idx);
        surf.stroke_rounded_rect(r, 8.0, if focused { 2.0 } else { 1.0 }, if focused { self.theme.accent } else { self.theme.border_card });

        let text_w = (w - 114.0).max(120.0);
        surf.draw_text(title, rect(r.left + 16.0, r.top + 11.0, text_w, 20.0), FontKind::SemiBold, 13.5, self.theme.text_primary, HAlign::Left, VAlign::Center, false);
        surf.draw_text(desc, rect(r.left + 16.0, r.top + 32.0, text_w, 22.0), FontKind::Regular, 11.5, self.theme.text_secondary, HAlign::Left, VAlign::Center, false);

        let sw_w = 42.0;
        let sw_h = 22.0;
        let sw_r = rect(r.right - 16.0 - sw_w, r.top + (62.0 - sw_h) * 0.5, sw_w, sw_h);
        if on {
            surf.fill_rounded_rect(sw_r, 11.0, self.theme.accent);
            surf.fill_rounded_rect(rect(sw_r.right - 18.0, sw_r.top + 4.0, 14.0, 14.0), 7.0, self.theme.text_on_accent);
        } else {
            surf.fill_rounded_rect(sw_r, 11.0, self.theme.surface_subtle);
            surf.stroke_rounded_rect(sw_r, 11.0, 1.2, self.theme.text_tertiary);
            surf.fill_rounded_rect(rect(sw_r.left + 4.0, sw_r.top + 4.0, 14.0, 14.0), 7.0, self.theme.text_secondary);
        }

        self.hits.push(HitZone { rect: r, action: HitAction::Toggle(key), is_content: true });
        y + 70.0
    }

    #[allow(clippy::too_many_arguments)]
    fn draw_dropdown_card(
        &mut self,
        surf: &mut D2dSurface,
        x: f32,
        y: f32,
        w: f32,
        title: &str,
        desc: &str,
        key: &'static str,
        s: &AppSettings,
    ) -> f32 {
        let (opts, sel_idx) = self.dropdown_options(key, s);
        let val_label = opts.get(sel_idx).map(|v| v.as_str()).unwrap_or("");
        let is_open = self.open_dropdown.as_ref().is_some_and(|d| d.key == key);

        let r = rect(x, y, w, 64.0);
        let hov = self.open_dropdown.is_none() && pt_in_rect(self.hover_pt.0, self.hover_pt.1, r);
        surf.fill_rounded_rect(r, 8.0, if hov || is_open { self.theme.surface_card_hover } else { self.theme.surface_card });
        let hit_idx = self.hits.len();
        let focused = self.keyboard_nav && self.open_dropdown.is_none() && self.focused_idx == Some(hit_idx);
        surf.stroke_rounded_rect(r, 8.0, if focused { 2.0 } else { 1.0 }, if focused { self.theme.accent } else { self.theme.border_card });

        let pill_w = (val_label.chars().count() as f32 * 7.2 + 38.0).clamp(124.0, 260.0);
        let text_w = (w - pill_w - 48.0).max(120.0);
        surf.draw_text(title, rect(r.left + 16.0, r.top + 11.0, text_w, 20.0), FontKind::SemiBold, 13.5, self.theme.text_primary, HAlign::Left, VAlign::Center, false);
        surf.draw_text(desc, rect(r.left + 16.0, r.top + 33.0, text_w, 22.0), FontKind::Regular, 11.5, self.theme.text_secondary, HAlign::Left, VAlign::Center, false);

        let pr = rect(r.right - 16.0 - pill_w, r.top + 16.0, pill_w, 32.0);
        surf.fill_rounded_rect(pr, 6.0, self.theme.surface_input);
        surf.stroke_rounded_rect(pr, 6.0, if is_open { 1.5 } else { 1.0 }, if is_open { self.theme.accent } else { self.theme.border_card });
        surf.draw_text(val_label, rect(pr.left + 10.0, pr.top, pill_w - 30.0, 32.0), FontKind::Regular, 12.0, self.theme.text_primary, HAlign::Left, VAlign::Center, false);
        surf.draw_text(if is_open { "▴" } else { "▾" }, rect(pr.right - 22.0, pr.top, 16.0, 32.0), FontKind::Regular, 12.0, if is_open { self.theme.accent } else { self.theme.text_secondary }, HAlign::Center, VAlign::Center, false);

        if is_open {
            if let Some(ref mut dd) = self.open_dropdown {
                dd.anchor_rect = pr;
            }
        }

        self.hits.push(HitZone { rect: r, action: HitAction::ToggleDropdown(key), is_content: true });
        y + 72.0
    }

    fn draw_action_row(&mut self, surf: &mut D2dSurface, x: f32, y: f32, _w: f32, btns: &[(&str, &'static str, bool)]) -> f32 {
        let mut bx = x;
        for &(label, key, accent) in btns {
            let bw = (label.chars().count() as f32 * 7.4 + 30.0).max(96.0);
            let br = rect(bx, y, bw, 34.0);
            let hov = self.open_dropdown.is_none() && pt_in_rect(self.hover_pt.0, self.hover_pt.1, br);
            let bg = if accent {
                if hov { self.theme.accent_hover } else { self.theme.accent }
            } else if hov {
                self.theme.surface_card_hover
            } else {
                self.theme.surface_card
            };
            surf.fill_rounded_rect(br, 7.0, bg);
            let hit_idx = self.hits.len();
            let focused = self.keyboard_nav && self.open_dropdown.is_none() && self.focused_idx == Some(hit_idx);
            if focused {
                surf.stroke_rounded_rect(br, 7.0, 2.0, if accent { self.theme.text_primary } else { self.theme.accent });
            } else if !accent {
                surf.stroke_rounded_rect(br, 7.0, 1.0, self.theme.border_card);
            }
            surf.draw_text(label, br, FontKind::SemiBold, 12.5, if accent { self.theme.text_on_accent } else { self.theme.text_primary }, HAlign::Center, VAlign::Center, false);
            self.hits.push(HitZone { rect: br, action: HitAction::Button(key), is_content: true });
            bx += bw + 10.0;
        }
        y + 44.0
    }

    fn handle_click(&mut self, px: f32, py: f32) {
        self.keyboard_nav = false;

        // If a dropdown popup is open, intercept clicks first
        if let Some(dd) = self.open_dropdown.as_ref() {
            let key = dd.key;
            let popup_rect = dd.popup_rect;
            let scroll_offset = dd.scroll_offset;
            let selected = dd.item_rects.iter().position(|r| pt_in_rect(px, py, *r)).map(|v| scroll_offset + v);
            let inside_popup = pt_in_rect(px, py, popup_rect);
            if let Some(opt_idx) = selected {
                self.open_dropdown = None;
                self.hover_dd_idx = None;
                let _ = self.apply_dropdown_selection(key, opt_idx);
                (self.on_settings_changed)();
                unsafe { let _ = InvalidateRect(self.hwnd, None, false); }
                return;
            }
            if inside_popup {
                return;
            }
            // Clicking outside dismisses popup cleanly without triggering underlying controls
            self.open_dropdown = None;
            self.hover_dd_idx = None;
            unsafe { let _ = InvalidateRect(self.hwnd, None, false); }
            return;
        }

        let hit_info = self
            .hits
            .iter()
            .enumerate()
            .rev()
            .find(|(_, h)| {
                if h.is_content && !pt_in_rect(px, py, self.vp_rect) {
                    return false;
                }
                pt_in_rect(px, py, h.rect)
            })
            .map(|(i, h)| (i, h.rect, h.action.clone()));
        let Some((hit_idx, hit_rect, action)) = hit_info else { return; };
        self.focused_idx = Some(hit_idx);
        self.activate_action(action, hit_rect);
    }

    fn activate_action(&mut self, action: HitAction, anchor_rect: D2D_RECT_F) {
        let mut changed = false;
        match action {
            HitAction::SelectTab(idx) => {
                self.active_tab = idx;
                self.scroll_y = 0.0;
                self.open_dropdown = None;
                self.focused_idx = None;
                if idx == 3 {
                    self.largest_clips = self.ctrl.db.get_largest_clips(8);
                }
            }
            HitAction::ToggleDropdown(key) => {
                if self.open_dropdown.as_ref().is_some_and(|d| d.key == key) {
                    self.open_dropdown = None;
                    self.hover_dd_idx = None;
                } else {
                    self.open_dropdown_for(key, anchor_rect);
                }
            }
            HitAction::Toggle(k) => {
                let mut sm = self.ctrl.settings.lock().unwrap();
                let s = sm.settings_mut();
                match k {
                    "launch_at_startup" => {
                        s.launch_at_startup = !s.launch_at_startup;
                        let en = s.launch_at_startup;
                        let el = s.run_elevated;
                        sm.save();
                        drop(sm);
                        ditto_core::settings::SettingsManager::apply_startup_registration_now(en, el);
                        (self.on_settings_changed)();
                        unsafe { let _ = InvalidateRect(self.hwnd, None, false); }
                        return;
                    }
                    "run_elevated" => {
                        s.run_elevated = !s.run_elevated;
                        let en = s.launch_at_startup;
                        let el = s.run_elevated;
                        sm.save();
                        drop(sm);
                        ditto_core::settings::SettingsManager::apply_startup_registration_now(en, el);
                        if el && !ditto_core::tray_hotkey::is_current_process_elevated() {
                            if ditto_core::tray_hotkey::relaunch_elevated(true) {
                                unsafe { PostQuitMessage(0); }
                            } else {
                                self.set_banner("Elevation prompt cancelled — running standard mode.");
                                unsafe { let _ = InvalidateRect(self.hwnd, None, false); }
                            }
                            return;
                        }
                        (self.on_settings_changed)();
                        unsafe { let _ = InvalidateRect(self.hwnd, None, false); }
                        return;
                    }
                    "start_minimized" => s.start_minimized = !s.start_minimized,
                    "auto_paste_on_select" => s.auto_paste_on_select = !s.auto_paste_on_select,
                    "hide_on_deactivate" => s.hide_on_deactivate = !s.hide_on_deactivate,
                    "keep_open_pinned" => s.keep_open_pinned = !s.keep_open_pinned,
                    "show_thumbnails" => s.show_thumbnails = !s.show_thumbnails,
                    "show_quick_numbers" => s.show_quick_numbers = !s.show_quick_numbers,
                    "show_time_group_headers" => s.show_time_group_headers = !s.show_time_group_headers,
                    "tint_color_tag_cards" => s.tint_color_tag_cards = !s.tint_color_tag_cards,
                    "store_png_only" => s.store_png_only_for_images = !s.store_png_only_for_images,
                    "deduplicate" => s.deduplicate_clips = !s.deduplicate_clips,
                    "trim_on_hide" => s.trim_memory_on_hide = !s.trim_memory_on_hide,
                    "honor_privacy" => s.honor_privacy_formats = !s.honor_privacy_formats,
                    "auto_expire_secrets" => s.auto_expire_secrets = !s.auto_expire_secrets,
                    "enable_auto_backups" => s.enable_auto_backups = !s.enable_auto_backups,
                    "enable_cloud_sync" => s.enable_cloud_sync = !s.enable_cloud_sync,
                    "enable_enhanced_ocr" => s.enable_enhanced_ocr = !s.enable_enhanced_ocr,
                    "enable_auto_ocr" => s.enable_auto_ocr_index = !s.enable_auto_ocr_index,
                    "enable_offline_ai" => s.enable_offline_ai = !s.enable_offline_ai,
                    "enable_semantic" => s.enable_semantic_search = !s.enable_semantic_search,
                    "preview_smart_paste" => s.preview_before_smart_paste = !s.preview_before_smart_paste,
                    "prefer_gpu" => s.prefer_gpu_acceleration = !s.prefer_gpu_acceleration,
                    _ => {}
                }
                sm.save();
                changed = true;
            }
            HitAction::DeleteLargest(id) => {
                self.ctrl.delete_clip_with_undo(id);
                self.largest_clips = self.ctrl.db.get_largest_clips(8);
                changed = true;
            }
            HitAction::Button(k) => {
                self.handle_button(k, &mut changed);
            }
        }

        if changed {
            (self.on_settings_changed)();
        }
        unsafe { let _ = InvalidateRect(self.hwnd, None, false); }
    }

    fn handle_keydown(&mut self, vk: u32) {
        self.keyboard_nav = true;
        let ctrl = unsafe { (GetAsyncKeyState(VK_CONTROL.0 as i32) as u16 & 0x8000) != 0 };
        let shift = unsafe { (GetAsyncKeyState(VK_SHIFT.0 as i32) as u16 & 0x8000) != 0 };

        if let Some(dd) = self.open_dropdown.as_mut() {
            self.hover_dd_idx = None;
            match dd.key_action(vk) {
                DropdownKey::Accept => {
                    let (key, idx) = (dd.key, dd.highlighted_idx);
                    self.open_dropdown = None;
                    self.apply_dropdown_selection(key, idx);
                    (self.on_settings_changed)();
                }
                DropdownKey::Cancel => self.open_dropdown = None,
                DropdownKey::Tab => {
                    self.open_dropdown = None;
                    self.move_focus(if shift { -1 } else { 1 });
                }
                DropdownKey::Stay => {}
            }
            unsafe { let _ = InvalidateRect(self.hwnd, None, false); }
            return;
        }

        // Keyboard handling when no dropdown is open
        match vk {
            0x09 /* VK_TAB */ if ctrl => {
                let n = TAB_LABELS.len();
                self.active_tab = if shift {
                    (self.active_tab + n - 1) % n
                } else {
                    (self.active_tab + 1) % n
                };
                self.scroll_y = 0.0;
                self.focused_idx = None;
                if self.active_tab == 3 {
                    self.largest_clips = self.ctrl.db.get_largest_clips(8);
                }
            }
            0x09 /* VK_TAB */ => {
                self.move_focus(if shift { -1 } else { 1 });
            }
            0x0D | 0x20 /* VK_RETURN | VK_SPACE */ => {
                if let Some(idx) = self.focused_idx {
                    if let Some(h) = self.hits.get(idx) {
                        let act = h.action.clone();
                        let r = h.rect;
                        self.activate_action(act, r);
                        return;
                    }
                }
            }
            0x28 | 0x26 /* VK_DOWN | VK_UP */ => {
                if let Some(idx) = self.focused_idx {
                    if let Some(h) = self.hits.get(idx) {
                        if let HitAction::ToggleDropdown(key) = h.action {
                            let r = h.rect;
                            self.open_dropdown_for(key, r);
                            unsafe { let _ = InvalidateRect(self.hwnd, None, false); }
                            return;
                        }
                    }
                }
                self.move_focus(if vk == 0x28 { 1 } else { -1 });
            }
            0x1B /* VK_ESCAPE */ => {
                unsafe { let _ = DestroyWindow(self.hwnd); }
                return;
            }
            _ => {}
        }
        unsafe { let _ = InvalidateRect(self.hwnd, None, false); }
    }

    fn move_focus(&mut self, delta: isize) {
        let len = self.hits.len();
        if len == 0 {
            self.focused_idx = None;
            return;
        }
        let next = match self.focused_idx {
            Some(i) => (i as isize + delta).rem_euclid(len as isize) as usize,
            None => {
                if delta >= 0 { 0 } else { len - 1 }
            }
        };
        self.focused_idx = Some(next);
        // Auto-scroll viewport so focused content control stays visible
        if let Some(h) = self.hits.get(next) {
            if h.is_content {
                let banner_offset = if self.status_banner.lock().unwrap().is_empty() { 10.0 } else { 58.0 };
                let vp_top = banner_offset;
                let vp_bottom = vp_top + self.viewport_h;
                let max_s = (self.content_h - self.viewport_h).max(0.0);
                if h.rect.top < vp_top + 12.0 {
                    self.scroll_y = (self.scroll_y - (vp_top + 12.0 - h.rect.top)).clamp(0.0, max_s);
                } else if h.rect.bottom > vp_bottom - 12.0 {
                    self.scroll_y = (self.scroll_y + (h.rect.bottom - (vp_bottom - 12.0))).clamp(0.0, max_s);
                }
            }
        }
    }

    fn set_banner(&self, msg: impl Into<String>) {
        *self.status_banner.lock().unwrap() = msg.into();
    }

    fn handle_button(&mut self, key: &str, changed: &mut bool) {
        match key {
            "reset_shortcuts" => {
                let mut sm = self.ctrl.settings.lock().unwrap();
                sm.reset_shortcuts_to_defaults();
                sm.save();
                self.set_banner("All shortcuts and mouse click actions reset to defaults.");
                *changed = true;
            }
            "vacuum_db" => {
                if self.ctrl.db.vacuum() {
                    self.set_banner("Database vacuumed and optimized cleanly.");
                }
            }
            "trim_ram" => {
                ditto_core::tray_hotkey::trim_working_set();
                self.set_banner("Working-set RAM trimmed.");
            }
            "purge_unpinned" => {
                let n = self.ctrl.db.purge_non_pinned();
                self.ctrl.reload_index();
                self.largest_clips = self.ctrl.db.get_largest_clips(8);
                self.set_banner(format!("Purged {} unpinned clip(s).", n));
                *changed = true;
            }
            "edit_privacy_rules" => {
                let (excl, shift, plain, grp) = {
                    let sm = self.ctrl.settings.lock().unwrap();
                    let s = sm.settings();
                    (
                        s.excluded_apps.clone(),
                        s.shift_insert_apps.clone(),
                        s.plain_text_apps.clone(),
                        s.auto_group_rules.clone(),
                    )
                };
                let res = show_text_modal_4(
                    self.hwnd,
                    self.theme.is_dark,
                    "Privacy & Per-App Rules",
                    Some("Excluded Apps (semicolon-separated)"),
                    &excl,
                    Some("Shift+Insert Terminal Apps"),
                    &shift,
                    Some("Force Plain-Text Paste Apps"),
                    &plain,
                    Some("Auto-Group Rules (e.g. Code.exe=VS Code;chrome.exe=Browser)"),
                    &grp,
                    "Save Rules",
                    None,
                );
                if res.action == DialogAction::Primary {
                    let mut sm = self.ctrl.settings.lock().unwrap();
                    let s = sm.settings_mut();
                    s.excluded_apps = res.field1.trim().to_string();
                    s.shift_insert_apps = res.field2.trim().to_string();
                    s.plain_text_apps = res.field3.trim().to_string();
                    s.auto_group_rules = res.body.trim().to_string();
                    sm.save();
                    self.set_banner("Privacy & per-app rules saved.");
                    *changed = true;
                }
            }
            "backup_now" => match self.ctrl.trigger_rolling_backup() {
                Ok(p) => self.set_banner(format!("Backup created: {}", p.file_name().unwrap_or_default().to_string_lossy())),
                Err(e) => self.set_banner(format!("Backup failed: {}", e)),
            },
            "restore_backup" => {
                if let Some(p) = pick_open_file(self.hwnd, &[("SQLite Backup (*.db)", "*.db")], "Restore Rolling Backup") {
                    match self.ctrl.db.restore_from_backup_db(&p) {
                        Ok(()) => {
                            self.ctrl.reload_index();
                            self.set_banner("Database restored from backup!");
                            *changed = true;
                        }
                        Err(e) => self.set_banner(format!("Restore failed: {}", e)),
                    }
                }
            }
            "import_ditto" => {
                let src = {
                    let sm = self.ctrl.settings.lock().unwrap();
                    sm.settings().ditto_source_db_path.clone()
                };
                let chosen = if !src.is_empty() && PathBuf::from(&src).exists() {
                    Some(PathBuf::from(src))
                } else {
                    pick_open_file(self.hwnd, &[("Ditto Database (Ditto.db)", "*.db")], "Select Classic Ditto.db")
                };
                if let Some(p) = chosen {
                    let st = self.ctrl.db.import_classic_ditto(&p);
                    self.ctrl.reload_index();
                    if st.error_message.is_empty() {
                        self.set_banner(format!("Imported {} clips & {} groups ({} duplicates skipped).", st.clips_imported, st.groups_imported, st.skipped_duplicates));
                    } else {
                        self.set_banner(format!("Import finished with error: {}", st.error_message));
                    }
                    *changed = true;
                }
            }
            "export_plain" | "export_enc" => {
                let enc = key == "export_enc";
                let def = if enc { "dittofluent_backup.dfbak" } else { "dittofluent_backup.dfjson" };
                let filter = if enc { [("Encrypted Backup (*.dfbak)", "*.dfbak")] } else { [("Portable JSON (*.dfjson)", "*.dfjson")] };
                if let Some(p) = pick_save_file(self.hwnd, def, &filter, if enc { "dfbak" } else { "dfjson" }) {
                    match self.ctrl.db.export_portable_backup(&p, enc) {
                        Ok(n) => self.set_banner(format!("Exported {} clips cleanly.", n)),
                        Err(e) => self.set_banner(format!("Export failed: {}", e)),
                    }
                }
            }
            "import_backup" => {
                if let Some(p) = pick_open_file(self.hwnd, &[("DittoFluent Backup (*.dfjson;*.dfbak)", "*.dfjson;*.dfbak")], "Import Backup") {
                    match self.ctrl.db.import_portable_backup(&p) {
                        Ok((imp, skip)) => {
                            self.ctrl.reload_index();
                            self.set_banner(format!("Imported {} new clip(s) ({} duplicates skipped).", imp, skip));
                            *changed = true;
                        }
                        Err(e) => self.set_banner(format!("Import failed: {}", e)),
                    }
                }
            }
            "pick_sync_folder" => {
                if let Some(dir) = pick_folder(self.hwnd, "Choose Cloud-Synced Folder (OneDrive / Dropbox / Google Drive)") {
                    let mut sm = self.ctrl.settings.lock().unwrap();
                    sm.settings_mut().sync_folder_path = dir.to_string_lossy().into_owned();
                    sm.save();
                    self.set_banner("Cloud sync folder updated.");
                }
            }
            "set_sync_pass" => {
                let res = show_text_modal(self.hwnd, self.theme.is_dark, "Sync Encryption Passphrase", Some("Passphrase (same on every PC)"), "", None, "", None, "", "Save", None);
                if res.action == DialogAction::Primary && res.field1.len() >= 4 {
                    let mut sm = self.ctrl.settings.lock().unwrap();
                    sm.settings_mut().sync_passphrase = res.field1;
                    sm.save();
                    self.set_banner("Sync passphrase encrypted with Windows DPAPI and saved.");
                }
            }
            "sync_now" => {
                let res = self.ctrl.run_cloud_sync_now();
                self.set_banner(res.message);
                if res.pulled > 0 {
                    *changed = true;
                }
            }
            "ai_quick_setup" => {
                let (tier, segs) = {
                    let sm = self.ctrl.settings.lock().unwrap();
                    (sm.settings().ai_model_tier, sm.settings().download_segments as usize)
                };
                let banner_arc = self.status_banner.clone();
                self.set_banner("Starting 1-click Offline AI setup…");
                self.ctrl.ai.start_guided_setup(tier, segs, move |prog| {
                    if prog.state == DownloadState::Error {
                        *banner_arc.lock().unwrap() = format!("Setup failed: {}", prog.status_text);
                    } else if prog.state == DownloadState::ReadyToInstall {
                        *banner_arc.lock().unwrap() = if tier == AiModelTier::SearchOnly { prog.status_text } else { "Offline AI is ready to use!".into() };
                    }
                });
            }
            "ai_dl_pause_resume" => {
                if self.ctrl.ai.download_progress().state == DownloadState::Paused {
                    self.ctrl.ai.resume_download();
                } else {
                    self.ctrl.ai.pause_download();
                }
            }
            "ai_dl_cancel" => {
                self.ctrl.ai.cancel_download();
                self.set_banner("AI download cancelled.");
            }
            "ai_delete_all" => {
                let _ = self.ctrl.ai.delete_runtime_and_models();
                self.set_banner("Downloaded AI models and engine files removed.");
                *changed = true;
            }
            "ai_pick_folder" => {
                if let Some(dir) = pick_folder(self.hwnd, "Choose Local AI Storage Folder") {
                    match self.ctrl.ai.set_storage_location(&dir.to_string_lossy()) {
                        Ok(()) => self.set_banner(format!("AI storage moved to {}", dir.to_string_lossy())),
                        Err(e) => self.set_banner(e),
                    }
                }
            }
            "ai_open_folder" => {
                let dir = self.ctrl.ai.ai_root_dir();
                let _ = std::fs::create_dir_all(&dir);
                let wop = to_wide_null("open");
                let wp = to_wide_null(&dir.to_string_lossy());
                unsafe { let _ = ShellExecuteW(self.hwnd, PCWSTR(wop.as_ptr()), PCWSTR(wp.as_ptr()), PCWSTR::null(), PCWSTR::null(), SW_SHOW); }
            }
            "toggle_adv_ai" => {
                self.advanced_ai_open = !self.advanced_ai_open;
            }
            "ai_pick_gguf" => {
                if let Some(p) = pick_open_file(self.hwnd, &[("GGUF AI Model (*.gguf)", "*.gguf")], "Select Local .gguf Model") {
                    let mut sm = self.ctrl.settings.lock().unwrap();
                    sm.settings_mut().custom_gguf_path = p.to_string_lossy().into_owned();
                    sm.settings_mut().ai_model_tier = AiModelTier::CustomGguf;
                    sm.save();
                    self.set_banner("Custom .gguf model selected.");
                }
            }
            "ai_test_worker" => match self.ctrl.ai.ping_worker() {
                Ok((bk, _)) => self.set_banner(format!("Isolated AI worker healthy · {}", bk)),
                Err(e) => self.set_banner(format!("Worker check: {}", e)),
            },
            "ai_unload_now" => {
                self.ctrl.ai.shutdown_worker();
                self.set_banner("Background AI worker unloaded · 0 MB AI RAM.");
            }
            "check_updates" => {
                self.set_banner("Checking GitHub Releases for updates…");
                let rel_arc = self.latest_release.clone();
                let ban_arc = self.status_banner.clone();
                std::thread::spawn(move || {
                    let info = check_latest_github_release();
                    let msg = if !info.check_succeeded {
                        info.error_message.clone()
                    } else if info.update_available {
                        format!("Update v{} available!", info.latest_version)
                    } else {
                        format!("You're on the latest version (v{}).", APP_VERSION)
                    };
                    *rel_arc.lock().unwrap() = Some(info);
                    *ban_arc.lock().unwrap() = msg;
                });
            }
            "download_update" => {
                let rel_opt = self.latest_release.lock().unwrap().clone();
                if let Some(rel) = rel_opt {
                    if rel.expected_sha256.is_empty() {
                        *self.status_banner.lock().unwrap() = "Update blocked. No installer SHA-256 available.".into();
                        return;
                    }
                    let segs = self.ctrl.settings.lock().unwrap().settings().download_segments as usize;
                    let ban_arc = self.status_banner.clone();
                    let hwnd_raw = self.hwnd.0 as isize;
                    self.ctrl.updater.start_download(
                        rel.asset_download_url,
                        rel.asset_name,
                        rel.asset_size_bytes,
                        rel.expected_sha256,
                        segs,
                        move |prog| {
                            if prog.state == DownloadState::ReadyToInstall {
                                *ban_arc.lock().unwrap() = "Update verified! Launching silent installer…".into();
                                let wop = to_wide_null("open");
                                let wp = to_wide_null(&prog.local_path.to_string_lossy());
                                let wargs = to_wide_null("/VERYSILENT /NORESTART");
                                unsafe {
                                    let owner = HWND(hwnd_raw as *mut _);
                                    let safe_owner = if IsWindow(owner).as_bool() { owner } else { HWND::default() };
                                    let _ = ShellExecuteW(safe_owner, PCWSTR(wop.as_ptr()), PCWSTR(wp.as_ptr()), PCWSTR(wargs.as_ptr()), PCWSTR::null(), SW_SHOW);
                                }
                            } else if prog.state == DownloadState::Error {
                                *ban_arc.lock().unwrap() = format!("Update download failed: {}", prog.status_text);
                            }
                        },
                    );
                }
            }
            "upd_pause_resume" => {
                if self.ctrl.updater.progress().state == DownloadState::Paused {
                    self.ctrl.updater.resume();
                } else {
                    self.ctrl.updater.pause();
                }
            }
            "upd_cancel" => {
                self.ctrl.updater.cancel();
                self.set_banner("Update download cancelled.");
            }
            "open_github" => {
                let wop = to_wide_null("open");
                let wurl = to_wide_null(APP_REPO_URL);
                unsafe { let _ = ShellExecuteW(self.hwnd, PCWSTR(wop.as_ptr()), PCWSTR(wurl.as_ptr()), PCWSTR::null(), PCWSTR::null(), SW_SHOW); }
            }
            _ => {
                self.set_banner("Unknown action.");
            }
        }
    }
}

unsafe extern "system" fn settings_wnd_proc(hwnd: HWND, msg: u32, wparam: WPARAM, lparam: LPARAM) -> LRESULT {
    let ptr = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *mut SettingsWindowState;
    if !ptr.is_null() {
        let st = &mut *ptr;
        match msg {
            WM_SIZE => {
                let wpx = (lparam.0 & 0xFFFF) as u32;
                let hpx = ((lparam.0 >> 16) & 0xFFFF) as u32;
                st.dpi = GetDpiForWindow(hwnd).max(96) as f32;
                st.width = wpx as f32 * 96.0 / st.dpi;
                st.height = hpx as f32 * 96.0 / st.dpi;
                st.open_dropdown = None;
                if let Some(surf) = st.surface.as_mut() {
                    surf.resize(wpx, hpx, st.dpi);
                }
                let _ = InvalidateRect(hwnd, None, false);
                return LRESULT(0);
            }
            WM_DPICHANGED => {
                let new_dpi = (wparam.0 & 0xFFFF).max(96) as f32;
                let suggested = &*(lparam.0 as *const RECT);
                st.dpi = new_dpi;
                st.open_dropdown = None;
                let wpx = (suggested.right - suggested.left).max(1);
                let hpx = (suggested.bottom - suggested.top).max(1);
                let _ = SetWindowPos(hwnd, None, suggested.left, suggested.top, wpx, hpx, SWP_NOACTIVATE);
                let mut rc = RECT::default();
                let _ = GetClientRect(hwnd, &mut rc);
                let cw = (rc.right - rc.left).max(1) as u32;
                let ch = (rc.bottom - rc.top).max(1) as u32;
                st.width = cw as f32 * 96.0 / new_dpi;
                st.height = ch as f32 * 96.0 / new_dpi;
                if let Some(surf) = st.surface.as_mut() {
                    surf.resize(cw, ch, new_dpi);
                }
                let _ = InvalidateRect(hwnd, None, false);
                return LRESULT(0);
            }
            WM_SETTINGCHANGE_MSG | WM_DWMCOLORIZATIONCOLORCHANGED_MSG => {
                let tm = st.ctrl.settings.lock().unwrap().settings().theme_mode;
                if tm == AppThemeMode::System {
                    st.refresh_theme();
                    let _ = InvalidateRect(hwnd, None, false);
                }
                return LRESULT(0);
            }
            WM_PAINT => {
                let mut ps = windows::Win32::Graphics::Gdi::PAINTSTRUCT::default();
                let _ = windows::Win32::Graphics::Gdi::BeginPaint(hwnd, &mut ps);
                st.paint();
                let _ = windows::Win32::Graphics::Gdi::EndPaint(hwnd, &ps);
                return LRESULT(0);
            }
            WM_MOUSEMOVE => {
                let x = (lparam.0 & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                let y = ((lparam.0 >> 16) & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                st.hover_pt = (x, y);
                if let Some(ref mut dd) = st.open_dropdown {
                    let new_dd = dd.item_rects.iter().position(|r| pt_in_rect(x, y, *r)).map(|v| dd.scroll_offset + v);
                    if new_dd != st.hover_dd_idx {
                        st.hover_dd_idx = new_dd;
                        if let Some(idx) = new_dd {
                            dd.highlighted_idx = idx;
                            st.keyboard_nav = false;
                        }
                        let _ = InvalidateRect(hwnd, None, false);
                    }
                } else {
                    let new_hit = st.hits.iter().enumerate().rev().find(|(_, h)| {
                        if h.is_content && !pt_in_rect(x, y, st.vp_rect) {
                            return false;
                        }
                        pt_in_rect(x, y, h.rect)
                    }).map(|(i, _)| i);
                    if new_hit != st.hover_hit_idx {
                        st.hover_hit_idx = new_hit;
                        let _ = InvalidateRect(hwnd, None, false);
                    }
                }
                return LRESULT(0);
            }
            WM_LBUTTONDOWN => {
                let x = (lparam.0 & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                let y = ((lparam.0 >> 16) & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                st.handle_click(x, y);
                return LRESULT(0);
            }
            WM_KEYDOWN => {
                st.handle_keydown(wparam.0 as u32);
                return LRESULT(0);
            }
            WM_MOUSEWHEEL => {
                let delta = ((wparam.0 >> 16) as i16) as f32;
                if let Some(ref mut dd) = st.open_dropdown {
                    if pt_in_rect(st.hover_pt.0, st.hover_pt.1, dd.popup_rect) {
                        if dd.option_count > DROPDOWN_MAX_VISIBLE {
                            let max_off = dd.option_count - DROPDOWN_MAX_VISIBLE;
                            if delta > 0.0 {
                                dd.scroll_offset = dd.scroll_offset.saturating_sub(1);
                            } else {
                                dd.scroll_offset = (dd.scroll_offset + 1).min(max_off);
                            }
                            st.hover_dd_idx = dd.item_rects.iter()
                                .position(|r| pt_in_rect(st.hover_pt.0, st.hover_pt.1, *r))
                                .map(|row| dd.scroll_offset + row);
                            dd.highlighted_idx = highlight_after_scroll(
                                dd.scroll_offset, dd.highlighted_idx, st.hover_dd_idx,
                            );
                            let _ = InvalidateRect(hwnd, None, false);
                        }
                        return LRESULT(0);
                    }
                    // Scrolling main pane closes any open dropdown
                    st.open_dropdown = None;
                    st.hover_dd_idx = None;
                }
                let max_s = (st.content_h - st.viewport_h).max(0.0);
                st.scroll_y = (st.scroll_y - delta * 0.45).clamp(0.0, max_s);
                let _ = InvalidateRect(hwnd, None, false);
                return LRESULT(0);
            }
            WM_TIMER => {
                if wparam.0 == 77 && st.needs_timer_repaint() {
                    let _ = InvalidateRect(hwnd, None, false);
                }
                return LRESULT(0);
            }
            WM_CLOSE => {
                let _ = DestroyWindow(hwnd);
                return LRESULT(0);
            }
            WM_DESTROY => {
                let _ = KillTimer(hwnd, 77);
                *st.slot.lock().unwrap() = None;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                drop(Box::from_raw(ptr));
                return LRESULT(0);
            }
            _ => {}
        }
    }
    DefWindowProcW(hwnd, msg, wparam, lparam)
}
