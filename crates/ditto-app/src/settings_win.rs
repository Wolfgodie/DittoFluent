use crate::d2d::{pt_in_rect, rect, D2dSurface, FontKind, HAlign, VAlign};
use crate::dialogs::{pick_folder, pick_open_file, pick_save_file, show_info_box, show_text_modal, DialogAction};
use crate::theme::{apply_dwm_backdrop, apply_window_icons, enable_dark_mode_menus, load_app_icons, FluentTheme};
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
use windows::Win32::UI::Shell::ShellExecuteW;
use windows::Win32::UI::WindowsAndMessaging::{
    CreateWindowExW, DefWindowProcW, DestroyWindow, GetClientRect, GetWindowLongPtrW,
    IsWindow, KillTimer, LoadCursorW, RegisterClassExW, SetForegroundWindow,
    SetTimer, SetWindowLongPtrW, ShowWindow, CS_HREDRAW, CS_VREDRAW, GWLP_USERDATA, IDC_ARROW,
    SW_RESTORE, SW_SHOW, WM_CLOSE, WM_DESTROY, WM_DPICHANGED, WM_LBUTTONDOWN, WM_MOUSEMOVE,
    WM_MOUSEWHEEL, WM_PAINT, WM_SIZE, WM_TIMER, WNDCLASSEXW, WS_EX_APPWINDOW,
    WS_OVERLAPPEDWINDOW,
};

#[derive(Clone)]
enum HitAction {
    SelectTab(usize),
    Toggle(&'static str),
    Cycle(&'static str),
    Button(&'static str),
    DeleteLargest(i64),
}

struct HitZone {
    rect: D2D_RECT_F,
    action: HitAction,
}

pub struct SettingsWindowState {
    pub hwnd: HWND,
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
    hover_pt: (f32, f32),
    hits: Vec<HitZone>,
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
            900,
            660,
            HWND::default(),
            None,
            hinst,
            None,
        )
        .unwrap_or_default();
        if hwnd.0.is_null() {
            return;
        }

        let (theme_mode, backdrop) = {
            let sm = ctrl.settings.lock().unwrap();
            (sm.settings().theme_mode, sm.settings().backdrop_mode)
        };
        let theme = FluentTheme::resolve(theme_mode, backdrop);
        apply_window_icons(hwnd);
        enable_dark_mode_menus(theme.is_dark);
        apply_dwm_backdrop(hwnd, backdrop, theme.is_dark);

        let dpi = GetDpiForWindow(hwnd).max(96) as f32;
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
            hover_pt: (-1.0, -1.0),
            hits: Vec::new(),
            advanced_ai_open: false,
            status_banner: Arc::new(Mutex::new(String::new())),
            latest_release: Arc::new(Mutex::new(None)),
            ocr_langs,
            largest_clips: largest,
        });
        let raw_ptr = Box::into_raw(state);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, raw_ptr as isize);
        *slot.lock().unwrap() = Some(hwnd.0 as isize);

        // 250ms UI refresh timer for live download progress & performance stats
        SetTimer(hwnd, 77, 250, None);
        let _ = ShowWindow(hwnd, SW_SHOW);
        let _ = SetForegroundWindow(hwnd);
        let _ = InvalidateRect(hwnd, None, false);
    }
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
            let hovered = pt_in_rect(self.hover_pt.0, self.hover_pt.1, r);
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
            self.hits.push(HitZone { rect: r, action: HitAction::SelectTab(idx) });
        }

        // Right scrollable content viewport
        let vp = rect(nav_w + 8.0, 10.0, (w - nav_w - 20.0).max(200.0), (h - 20.0).max(100.0));
        surf.push_clip(vp);

        let content_x = vp.left + 14.0;
        let content_w = (vp.right - vp.left - 34.0).max(180.0);
        let mut y = vp.top + 12.0 - self.scroll_y;
        let start_y = y;

        // Status feedback banner if set
        let banner = self.status_banner.lock().unwrap().clone();
        if !banner.is_empty() {
            let br = rect(content_x, y, content_w, 38.0);
            surf.fill_rounded_rect(br, 8.0, t.accent_subtle);
            surf.stroke_rounded_rect(br, 8.0, 1.0, t.accent.with_alpha(0.45));
            surf.draw_text(
                &banner,
                rect(br.left + 14.0, br.top, br.right - br.left - 28.0, 38.0),
                FontKind::SemiBold,
                12.5,
                t.text_primary,
                HAlign::Left,
                VAlign::Center,
                false,
            );
            y += 48.0;
        }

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
                let pos_lbl = match s.position_mode {
                    PopupPositionMode::AtCursor => "At Cursor",
                    PopupPositionMode::LastPosition => "Last Position",
                    PopupPositionMode::CenterScreen => "Center Screen",
                    PopupPositionMode::AtCaret => "At Text Caret",
                };
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Popup position", "Where DittoFluent appears when opened via global hotkey", pos_lbl, "position_mode");
            }
            1 => {
                // SHORTCUTS & CLICKS
                let click_lbl = |a: MouseClickAction| match a {
                    MouseClickAction::SelectOnly => "Select Only",
                    MouseClickAction::SelectAndPreview => "Select & Preview",
                    MouseClickAction::PasteDefault => "Paste Clip",
                    MouseClickAction::PastePlainText => "Paste Plain Text",
                    MouseClickAction::EditClip => "Edit Clip",
                    MouseClickAction::TogglePin => "Toggle Pin",
                    MouseClickAction::AddToQueue => "Add to Queue",
                    MouseClickAction::DeleteClip => "Delete Clip",
                    MouseClickAction::None => "None",
                };
                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Mouse Click Actions");
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Single Left-Click on clip", "Default: Select Only so you can inspect clips cleanly", click_lbl(s.left_click_action), "left_click");
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Double-Click on clip", "Default: Paste Clip directly into your active app", click_lbl(s.double_click_action), "double_click");
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Middle-Click on clip", "Default: Paste as unformatted plain text", click_lbl(s.middle_click_action), "middle_click");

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
                y = self.draw_info_card(&mut surf, content_x, y, content_w, "Active Key Bindings", &kb_summary, 74.0);
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[("Reset Shortcuts to Defaults", "reset_shortcuts", false)]);
            }
            2 => {
                // APPEARANCE
                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Material & Theme");
                let tm = match s.theme_mode { AppThemeMode::System => "System", AppThemeMode::Light => "Light", AppThemeMode::Dark => "Dark" };
                let bd = match s.backdrop_mode { BackdropMode::MicaAlt => "Mica Alt", BackdropMode::Mica => "Mica", BackdropMode::Acrylic => "Acrylic", BackdropMode::Solid => "Solid" };
                let dn = match s.card_density { CardDensity::Compact => "Compact", CardDensity::Comfortable => "Comfortable", CardDensity::Cozy => "Cozy", CardDensity::UltraCompact => "Ultra-Compact (1-Line)" };
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Color theme", "Match Windows 11 automatically or lock Light / Dark", tm, "theme_mode");
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Window material", "Native Windows 11 DWM Mica Alt, Mica, Acrylic, or Solid", bd, "backdrop_mode");
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Clip card density", "Choose comfortable breathing room or ultra-compact 1-line rows", dn, "card_density");
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Text size", "Adjust clip preview typography size", &format!("{} px", s.font_size), "font_size");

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
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Maximum stored clips", "Pinned and locked clips are never auto-deleted", &format!("{}", s.max_clips), "max_clips");
                let exp_lbl = if s.expire_days == 0 { "Never".to_string() } else { format!("{} days", s.expire_days) };
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Auto-expire unpinned clips", "Set to Never to keep history indefinitely", &exp_lbl, "expire_days");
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
                    let hov = pt_in_rect(self.hover_pt.0, self.hover_pt.1, del);
                    surf.fill_rounded_rect(del, 6.0, if hov { t.danger.with_alpha(0.25) } else { t.surface_subtle });
                    surf.draw_text("Delete", del, FontKind::SemiBold, 11.5, t.danger, HAlign::Center, VAlign::Center, false);
                    self.hits.push(HitZone { rect: del, action: HitAction::DeleteLargest(lc.id) });
                    y += 46.0;
                }
            }
            4 => {
                // PRIVACY & RULES
                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Sensitive Content Protection");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Honor password-manager privacy flags", "Ignores sensitive clips from 1Password, Bitwarden, KeePass & Windows", s.honor_privacy_formats, "honor_privacy");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Auto-expire OTP codes, API keys & tokens", "Automatically purges detected secrets after timeout", s.auto_expire_secrets, "auto_expire_secrets");
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Secret expiration timeout", "How long ephemeral OTPs & keys remain before auto-deletion", &format!("{} sec", s.secret_expire_seconds), "secret_timeout");

                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Per-Application Rules");
                y = self.draw_info_card(&mut surf, content_x, y, content_w, "Excluded Apps (never captured or sent to AI)", &s.excluded_apps, 62.0);
                y = self.draw_info_card(&mut surf, content_x, y, content_w, "Shift+Insert Terminal Apps", &s.shift_insert_apps, 56.0);
                y = self.draw_info_card(&mut surf, content_x, y, content_w, "Force Plain-Text Paste Apps", if s.plain_text_apps.is_empty() { "(None configured)" } else { &s.plain_text_apps }, 56.0);
                y = self.draw_info_card(&mut surf, content_x, y, content_w, "Auto-Group Rules (exe=Group)", if s.auto_group_rules.is_empty() { "(None configured)" } else { &s.auto_group_rules }, 56.0);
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
                y = self.draw_info_card(&mut surf, content_x, y, content_w, "Cloud-Synced Folder", &sync_folder, 58.0);
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[
                    ("Choose Sync Folder…", "pick_sync_folder", false),
                    ("Set Passphrase…", "set_sync_pass", false),
                    ("Sync Now", "sync_now", true),
                ]);
            }
            6 => {
                // OFFLINE AI & OCR (Plain-English, 1-click guided setup!)
                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Smart Text Recognition (OCR)");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Enhance small or dark screenshots", "Automatically upscales, sharpens, and cleans screenshots for higher accuracy", s.enable_enhanced_ocr, "enable_enhanced_ocr");
                let cur_lang = self
                    .ocr_langs
                    .iter()
                    .find(|(tag, _)| *tag == s.ocr_language_tag)
                    .map(|(_, name)| name.clone())
                    .unwrap_or_else(|| "Auto (Windows Languages)".to_string());
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Recognition language", "Language used when copying text from screenshots", &cur_lang, "ocr_lang");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Make copied screenshots searchable", "Reads text from copied screenshots in the background (skips private clips)", s.enable_auto_ocr_index, "enable_auto_ocr");

                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Private Offline AI Assistant");
                let snap = self.ctrl.ai.status_snapshot();
                let ready = self.ctrl.ai.is_tier_ready(s.ai_model_tier);
                let status_line = if ready {
                    format!("Ready · {} · {} · {:.0} MB on disk", snap.active_model_name, snap.backend_label, snap.disk_usage_mb)
                } else {
                    "Not set up yet · Pick a size below and click Set Up Offline AI (100% private on your PC)".into()
                };
                y = self.draw_info_card(&mut surf, content_x, y, content_w, "Offline AI Status", &status_line, 60.0);

                let tier_lbl = match s.ai_model_tier {
                    AiModelTier::SearchOnly => "Smart Search Only (~110 MB)",
                    AiModelTier::Fast => "Balanced — Recommended (~1.1 GB)",
                    AiModelTier::Quality => "Best Quality (~2.0 GB)",
                    AiModelTier::CustomGguf => "Use my own AI file (.gguf)",
                    AiModelTier::NeuralOcr => "Balanced — Recommended (~1.1 GB)",
                };
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Choose AI size", "Larger sizes give richer writing & code answers", tier_lbl, "ai_tier");

                let setup_btn_lbl = if ready { "Offline AI Ready (Re-verify)" } else { "Set Up Offline AI" };
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[
                    (setup_btn_lbl, "ai_quick_setup", true),
                    ("Remove AI Files", "ai_delete_all", false),
                ]);

                // Live download progress panel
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
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Smart meaning search (✦)", "Find clips by topic or meaning even when exact words don't match", s.enable_semantic_search, "enable_semantic");
                y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Preview before Smart Paste (Alt+Enter)", "Review AI-adapted text before pasting into your app (Off pastes directly)", s.preview_before_smart_paste, "preview_smart_paste");

                y = self.draw_section_header(&mut surf, content_x, y, content_w, "Storage Location");
                let ai_dir = self.ctrl.ai.ai_root_dir().to_string_lossy().into_owned();
                y = self.draw_info_card(&mut surf, content_x, y, content_w, "Where AI files are saved", &ai_dir, 58.0);
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[("Change Folder…", "ai_pick_folder", false), ("Open Folder", "ai_open_folder", false)]);

                // Collapsible Advanced AI Options
                let adv_lbl = if self.advanced_ai_open { "▾ Hide Advanced AI options" } else { "▸ Advanced AI options" };
                y = self.draw_action_row(&mut surf, content_x, y, content_w, &[(adv_lbl, "toggle_adv_ai", false)]);
                if self.advanced_ai_open {
                    y = self.draw_toggle_card(&mut surf, content_x, y, content_w, "Use graphics card when available", "Speeds up answers using Vulkan GPU (falls back to CPU automatically)", s.prefer_gpu_acceleration, "prefer_gpu");
                    y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Free AI memory after inactivity", "Automatically unloads background worker so AI RAM returns to 0 MB", &format!("{} seconds", s.ai_idle_unload_seconds), "ai_idle_sec");
                    let gguf = if s.custom_gguf_path.is_empty() { "(None selected)".into() } else { s.custom_gguf_path.clone() };
                    y = self.draw_info_card(&mut surf, content_x, y, content_w, "Custom local AI file (.gguf)", &gguf, 56.0);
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
                    content_x,
                    y,
                    content_w,
                    &format!("{} v{} (Pure Native Rust · Direct2D + Mica)", APP_NAME, APP_VERSION),
                    &format!("Publisher: {}  ·  {}\nZero WebView2 / zero runtime bloat · Drop-in compatible with clips.db", APP_PUBLISHER, APP_LICENSE),
                    78.0,
                );
                let freq = match s.update_frequency {
                    UpdateCheckFrequency::Daily => "Daily",
                    UpdateCheckFrequency::Every3Days => "Every 3 Days",
                    UpdateCheckFrequency::Weekly => "Weekly",
                    UpdateCheckFrequency::Every2Weeks => "Every 2 Weeks",
                    UpdateCheckFrequency::Monthly => "Monthly",
                    UpdateCheckFrequency::ManualOnly => "Manual Only",
                };
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Automatic update check frequency", "Check GitHub Releases silently on schedule", freq, "update_freq");
                y = self.draw_cycle_card(&mut surf, content_x, y, content_w, "Multi-segment download connections", "Parallel HTTP Range connections for fast downloads", &format!("{} segments", s.download_segments), "dl_segments");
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
                    y = self.draw_info_card(&mut surf, content_x, y, content_w, "Update Check Result", &msg, 60.0);
                    if rel.update_available && !rel.asset_download_url.is_empty() {
                        y = self.draw_action_row(&mut surf, content_x, y, content_w, &[("Download & Install Update", "download_update", true)]);
                    }
                }
                let uprog = self.ctrl.updater.progress();
                if matches!(uprog.state, DownloadState::Downloading | DownloadState::Paused | DownloadState::Verifying) {
                    y = self.draw_info_card(&mut surf, content_x, y, content_w, "Update Download", &uprog.status_text, 56.0);
                    let pl = if uprog.state == DownloadState::Paused { "Resume" } else { "Pause" };
                    y = self.draw_action_row(&mut surf, content_x, y, content_w, &[(pl, "upd_pause_resume", false), ("Cancel", "upd_cancel", false)]);
                }
            }
            _ => {}
        }

        self.content_h = (y - start_y + 32.0).max(vp.bottom - vp.top);
        let max_scroll = (self.content_h - (vp.bottom - vp.top)).max(0.0);
        if self.scroll_y > max_scroll {
            self.scroll_y = max_scroll;
        }

        // Apple-thin overlay scrollbar
        if max_scroll > 2.0 {
            let track_h = vp.bottom - vp.top - 16.0;
            let thumb_h = ((vp.bottom - vp.top) / self.content_h * track_h).clamp(28.0, track_h);
            let thumb_y = vp.top + 8.0 + (self.scroll_y / max_scroll) * (track_h - thumb_h);
            surf.fill_rounded_rect(rect(vp.right - 7.0, thumb_y, 4.0, thumb_h), 2.0, t.scrollbar_thumb);
        }

        surf.pop_clip();
        surf.end_draw();
        self.surface = Some(surf);
    }

    fn draw_section_header(&self, surf: &mut D2dSurface, x: f32, y: f32, w: f32, title: &str) -> f32 {
        surf.draw_text(title, rect(x + 2.0, y + 6.0, w, 20.0), FontKind::SemiBold, 12.5, self.theme.text_secondary, HAlign::Left, VAlign::Center, false);
        y + 30.0
    }

    fn draw_info_card(&self, surf: &mut D2dSurface, x: f32, y: f32, w: f32, title: &str, body: &str, h: f32) -> f32 {
        let r = rect(x, y, w, h);
        surf.fill_rounded_rect(r, 8.0, self.theme.surface_card);
        surf.stroke_rounded_rect(r, 8.0, 1.0, self.theme.border_card);
        surf.draw_text(title, rect(r.left + 16.0, r.top + 10.0, w - 32.0, 18.0), FontKind::SemiBold, 13.0, self.theme.text_primary, HAlign::Left, VAlign::Center, false);
        surf.draw_text(body, rect(r.left + 16.0, r.top + 30.0, w - 32.0, h - 38.0), FontKind::Regular, 12.0, self.theme.text_secondary, HAlign::Left, VAlign::Top, true);
        y + h + 8.0
    }

    fn draw_toggle_card(&mut self, surf: &mut D2dSurface, x: f32, y: f32, w: f32, title: &str, desc: &str, on: bool, key: &'static str) -> f32 {
        let r = rect(x, y, w, 62.0);
        let hov = pt_in_rect(self.hover_pt.0, self.hover_pt.1, r);
        surf.fill_rounded_rect(r, 8.0, if hov { self.theme.surface_card_hover } else { self.theme.surface_card });
        surf.stroke_rounded_rect(r, 8.0, 1.0, self.theme.border_card);

        // Strict non-overlapping 2-column layout (text column stops 96px before right edge!)
        let text_w = (w - 114.0).max(120.0);
        surf.draw_text(title, rect(r.left + 16.0, r.top + 11.0, text_w, 20.0), FontKind::SemiBold, 13.5, self.theme.text_primary, HAlign::Left, VAlign::Center, false);
        surf.draw_text(desc, rect(r.left + 16.0, r.top + 32.0, text_w, 22.0), FontKind::Regular, 11.5, self.theme.text_secondary, HAlign::Left, VAlign::Center, false);

        // Fluent 2 ToggleSwitch pill right-aligned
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

        self.hits.push(HitZone { rect: r, action: HitAction::Toggle(key) });
        y + 70.0
    }

    fn draw_cycle_card(&mut self, surf: &mut D2dSurface, x: f32, y: f32, w: f32, title: &str, desc: &str, val_label: &str, key: &'static str) -> f32 {
        let r = rect(x, y, w, 64.0);
        let hov = pt_in_rect(self.hover_pt.0, self.hover_pt.1, r);
        surf.fill_rounded_rect(r, 8.0, if hov { self.theme.surface_card_hover } else { self.theme.surface_card });
        surf.stroke_rounded_rect(r, 8.0, 1.0, self.theme.border_card);

        let pill_w = (val_label.len() as f32 * 7.2 + 34.0).clamp(112.0, 240.0);
        let text_w = (w - pill_w - 48.0).max(120.0);
        surf.draw_text(title, rect(r.left + 16.0, r.top + 11.0, text_w, 20.0), FontKind::SemiBold, 13.5, self.theme.text_primary, HAlign::Left, VAlign::Center, false);
        surf.draw_text(desc, rect(r.left + 16.0, r.top + 33.0, text_w, 22.0), FontKind::Regular, 11.5, self.theme.text_secondary, HAlign::Left, VAlign::Center, false);

        let pr = rect(r.right - 16.0 - pill_w, r.top + 16.0, pill_w, 32.0);
        surf.fill_rounded_rect(pr, 6.0, self.theme.surface_input);
        surf.stroke_rounded_rect(pr, 6.0, 1.0, self.theme.border_card);
        surf.draw_text(val_label, rect(pr.left + 10.0, pr.top, pill_w - 28.0, 32.0), FontKind::Regular, 12.0, self.theme.text_primary, HAlign::Left, VAlign::Center, false);
        surf.draw_text("▾", rect(pr.right - 22.0, pr.top, 16.0, 32.0), FontKind::Regular, 12.0, self.theme.text_secondary, HAlign::Center, VAlign::Center, false);

        self.hits.push(HitZone { rect: r, action: HitAction::Cycle(key) });
        y + 72.0
    }

    fn draw_action_row(&mut self, surf: &mut D2dSurface, x: f32, y: f32, _w: f32, btns: &[(&str, &'static str, bool)]) -> f32 {
        let mut bx = x;
        for &(label, key, accent) in btns {
            let bw = (label.len() as f32 * 7.4 + 28.0).max(96.0);
            let br = rect(bx, y, bw, 34.0);
            let hov = pt_in_rect(self.hover_pt.0, self.hover_pt.1, br);
            let bg = if accent {
                if hov { self.theme.accent_hover } else { self.theme.accent }
            } else if hov {
                self.theme.surface_card_hover
            } else {
                self.theme.surface_card
            };
            surf.fill_rounded_rect(br, 7.0, bg);
            if !accent {
                surf.stroke_rounded_rect(br, 7.0, 1.0, self.theme.border_card);
            }
            surf.draw_text(label, br, FontKind::SemiBold, 12.5, if accent { self.theme.text_on_accent } else { self.theme.text_primary }, HAlign::Center, VAlign::Center, false);
            self.hits.push(HitZone { rect: br, action: HitAction::Button(key) });
            bx += bw + 10.0;
        }
        y + 44.0
    }

    fn handle_click(&mut self, px: f32, py: f32) {
        let hit = self.hits.iter().rev().find(|h| pt_in_rect(px, py, h.rect)).map(|h| h.action.clone());
        let Some(action) = hit else { return; };

        let mut changed = false;
        match action {
            HitAction::SelectTab(idx) => {
                self.active_tab = idx;
                self.scroll_y = 0.0;
                if idx == 3 {
                    self.largest_clips = self.ctrl.db.get_largest_clips(8);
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
                        sm.apply_startup_registration(en, el);
                    }
                    "run_elevated" => {
                        s.run_elevated = !s.run_elevated;
                        if s.run_elevated && !ditto_core::tray_hotkey::is_current_process_elevated() {
                            drop(sm);
                            if ditto_core::tray_hotkey::relaunch_elevated(true) {
                                std::process::exit(0);
                            }
                            return;
                        }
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
            HitAction::Cycle(k) => {
                let mut sm = self.ctrl.settings.lock().unwrap();
                let s = sm.settings_mut();
                match k {
                    "position_mode" => s.position_mode = PopupPositionMode::from_i32((s.position_mode as i32 + 1) % 4),
                    "left_click" => s.left_click_action = MouseClickAction::from_i32((s.left_click_action as i32 + 1) % 9),
                    "double_click" => s.double_click_action = MouseClickAction::from_i32((s.double_click_action as i32 + 1) % 9),
                    "middle_click" => s.middle_click_action = MouseClickAction::from_i32((s.middle_click_action as i32 + 1) % 9),
                    "theme_mode" => s.theme_mode = AppThemeMode::from_i32((s.theme_mode as i32 + 1) % 3),
                    "backdrop_mode" => s.backdrop_mode = BackdropMode::from_i32((s.backdrop_mode as i32 + 1) % 4),
                    "card_density" => s.card_density = CardDensity::from_i32((s.card_density as i32 + 1) % 4),
                    "font_size" => s.font_size = if s.font_size >= 17 { 11 } else { s.font_size + 1 },
                    "max_clips" => s.max_clips = match s.max_clips { 500 => 1000, 1000 => 2500, 2500 => 5000, _ => 500 },
                    "expire_days" => s.expire_days = match s.expire_days { 30 => 90, 90 => 365, 365 => 0, _ => 30 },
                    "secret_timeout" => s.secret_expire_seconds = match s.secret_expire_seconds { 60 => 120, 120 => 300, 300 => 30, _ => 60 },
                    "ocr_lang" => {
                        let cur_idx = self.ocr_langs.iter().position(|(t, _)| *t == s.ocr_language_tag).unwrap_or(0);
                        let next_idx = (cur_idx + 1) % self.ocr_langs.len().max(1);
                        s.ocr_language_tag = self.ocr_langs[next_idx].0.clone();
                    }
                    "ai_tier" => {
                        s.ai_model_tier = match s.ai_model_tier {
                            AiModelTier::SearchOnly => AiModelTier::Fast,
                            AiModelTier::Fast => AiModelTier::Quality,
                            AiModelTier::Quality => AiModelTier::CustomGguf,
                            _ => AiModelTier::SearchOnly,
                        };
                    }
                    "ai_idle_sec" => s.ai_idle_unload_seconds = match s.ai_idle_unload_seconds { 60 => 75, 75 => 120, 120 => 300, _ => 60 },
                    "update_freq" => s.update_frequency = UpdateCheckFrequency::from_i32((s.update_frequency as i32 + 1) % 6),
                    "dl_segments" => s.download_segments = match s.download_segments { 4 => 8, 8 => 12, 12 => 16, _ => 4 },
                    _ => {}
                }
                sm.save();
                drop(sm);
                self.refresh_theme();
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
                    (s.excluded_apps.clone(), s.shift_insert_apps.clone(), s.plain_text_apps.clone(), s.auto_group_rules.clone())
                };
                let body = format!(
                    "Shift+Insert Apps:\n{}\n\nForce Plain-Text Apps:\n{}\n\nAuto-Group Rules (exe=Group):\n{}",
                    shift, plain, grp
                );
                let res = show_text_modal(
                    self.hwnd,
                    self.theme.is_dark,
                    "Privacy & Per-App Rules",
                    Some("Excluded Apps (semicolon-separated)"),
                    &excl,
                    Some("Shift+Insert Terminal Apps"),
                    &shift,
                    Some("Auto-Group Rules (e.g. Code.exe=VS Code;chrome.exe=Browser)"),
                    &grp,
                    "Save Rules",
                    None,
                );
                let _ = body;
                if res.action == DialogAction::Primary {
                    let mut sm = self.ctrl.settings.lock().unwrap();
                    sm.settings_mut().excluded_apps = res.field1.trim().to_string();
                    sm.settings_mut().shift_insert_apps = res.field2.trim().to_string();
                    sm.settings_mut().auto_group_rules = res.body.trim().to_string();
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
                    self.set_banner(format!("Imported {} clips & {} groups ({} duplicates skipped).", st.clips_imported, st.groups_imported, st.skipped_duplicates));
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
                        *banner_arc.lock().unwrap() = "Offline AI is ready to use!".into();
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
                                    let _ = ShellExecuteW(HWND(hwnd_raw as *mut _), PCWSTR(wop.as_ptr()), PCWSTR(wp.as_ptr()), PCWSTR(wargs.as_ptr()), PCWSTR::null(), SW_SHOW);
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
                show_info_box(self.hwnd, "DittoFluent", "Action completed.");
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
                if let Some(surf) = st.surface.as_mut() {
                    surf.resize(wpx, hpx, st.dpi);
                }
                let _ = InvalidateRect(hwnd, None, false);
                return LRESULT(0);
            }
            WM_DPICHANGED => {
                st.dpi = (wparam.0 & 0xFFFF).max(96) as f32;
                let _ = InvalidateRect(hwnd, None, false);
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
                let _ = InvalidateRect(hwnd, None, false);
                return LRESULT(0);
            }
            WM_LBUTTONDOWN => {
                let x = (lparam.0 & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                let y = ((lparam.0 >> 16) & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                st.handle_click(x, y);
                return LRESULT(0);
            }
            WM_MOUSEWHEEL => {
                let delta = ((wparam.0 >> 16) as i16) as f32;
                let max_s = (st.content_h - (st.height - 20.0)).max(0.0);
                st.scroll_y = (st.scroll_y - delta * 0.45).clamp(0.0, max_s);
                let _ = InvalidateRect(hwnd, None, false);
                return LRESULT(0);
            }
            WM_TIMER => {
                if wparam.0 == 77 {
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
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                drop(Box::from_raw(ptr));
                return LRESULT(0);
            }
            _ => {}
        }
    }
    DefWindowProcW(hwnd, msg, wparam, lparam)
}
