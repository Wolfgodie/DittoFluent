use crate::d2d::{pt_in_rect, rect, D2dSurface, FontKind, HAlign, VAlign};
use crate::dialogs::{pick_save_file, show_text_modal, DialogAction};
use crate::settings_win::open_or_focus_settings;
use crate::picker_keyboard;
use crate::theme::{apply_dwm_backdrop, apply_window_icons, enable_dark_mode_menus, load_app_icons, FluentTheme, Rgba};
use ditto_core::db::now_epoch;
use ditto_core::image_ops::{make_thumbnail_rgba, redact_blur_region_png, rotate_90_cw_png};
use ditto_core::local_ai::LocalAiManager;
use ditto_core::models::*;
use ditto_core::settings::to_wide_null;
use ditto_core::smart_tools::{
    compute_line_diff, format_bytes_pretty, format_relative_time, generate_qr_png,
    parse_formatted_preview, symbol_catalog, time_group_label, try_smart_decode, DiffLine,
    DiffLineKind, FormattedBlockKind,
};
use ditto_core::transforms::{apply_interactive_prompts, find_interactive_prompts, friendly_app_name};
use ditto_core::{tray_hotkey, AppController};
use std::collections::{HashSet, VecDeque};
use std::sync::{Arc, Mutex};
use std::time::Instant;
use windows::core::PCWSTR;
use windows::Win32::Foundation::{HWND, LPARAM, LRESULT, POINT, RECT, WPARAM};
use windows::Win32::Graphics::Direct2D::Common::D2D_RECT_F;
use windows::Win32::Graphics::Gdi::{
    BeginPaint, EndPaint, GetMonitorInfoW, InvalidateRect, MonitorFromPoint, ScreenToClient,
    PAINTSTRUCT, MONITORINFO, MONITOR_DEFAULTTONEAREST,
};
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::System::Threading::{AttachThreadInput, GetCurrentThreadId};
use windows::Win32::UI::HiDpi::GetDpiForWindow;
use windows::Win32::UI::Input::KeyboardAndMouse::{
    GetAsyncKeyState, GetDoubleClickTime, SetActiveWindow, TrackMouseEvent, TME_LEAVE,
    TRACKMOUSEEVENT, VK_CONTROL, VK_MENU, VK_SHIFT,
};
use windows::Win32::UI::WindowsAndMessaging::{
    AppendMenuW, CallNextHookEx, CreatePopupMenu, CreateWindowExW, DefWindowProcW, DestroyMenu,
    GetClientRect, GetCursorPos, GetForegroundWindow, GetWindowLongPtrW, GetWindowRect,
    GetWindowThreadProcessId, IsWindow, IsWindowVisible, KillTimer, LoadCursorW, PostMessageW,
    RegisterClassExW, SetForegroundWindow, SetTimer, SetWindowLongPtrW, SetWindowPos,
    SetWindowsHookExW, ShowWindow, TrackPopupMenu, UnhookWindowsHookEx, WindowFromPoint,
    CS_HREDRAW, CS_VREDRAW, GWLP_USERDATA, GWL_EXSTYLE, HHOOK, HTBOTTOM, HTBOTTOMLEFT,
    HTBOTTOMRIGHT, HTCAPTION, HTCLIENT, HTLEFT, HTRIGHT, HTTOP, HTTOPLEFT, HTTOPRIGHT,
    HWND_NOTOPMOST, HWND_TOPMOST, IDC_ARROW, MA_ACTIVATE, MA_NOACTIVATE, MF_POPUP, MF_SEPARATOR, MF_STRING,
    MSLLHOOKSTRUCT, SWP_FRAMECHANGED, SWP_NOACTIVATE, SWP_NOMOVE, SWP_NOSIZE, SWP_SHOWWINDOW,
    SW_HIDE, SW_SHOWNOACTIVATE, TPM_LEFTALIGN, TPM_RETURNCMD, TPM_TOPALIGN, WA_INACTIVE,
    WH_MOUSE_LL, WM_ACTIVATE, WM_APP, WM_CHAR, WM_CLOSE, WM_DESTROY, WM_DPICHANGED,
    WM_EXITSIZEMOVE, WM_KEYDOWN, WM_LBUTTONDOWN, WM_LBUTTONUP, WM_MBUTTONDOWN, WM_MBUTTONUP,
    WM_MOUSEACTIVATE, WM_MOUSEMOVE, WM_MOUSEWHEEL, WM_NCHITTEST, WM_PAINT, WM_RBUTTONDOWN,
    WM_RBUTTONUP, WM_SIZE, WM_TIMER, WNDCLASSEXW, WS_EX_NOACTIVATE, WS_EX_TOOLWINDOW,
    WS_EX_TOPMOST, WS_POPUP, WS_THICKFRAME,
};
const WM_MOUSELEAVE: u32 = 0x02A3;
const WM_APP_DISMISS_OUTSIDE: u32 = WM_APP + 106;

static OUTSIDE_MAIN_HWND: std::sync::atomic::AtomicIsize = std::sync::atomic::AtomicIsize::new(0);

unsafe extern "system" fn outside_click_hook_proc(code: i32, wparam: WPARAM, lparam: LPARAM) -> LRESULT {
    if code >= 0 && matches!(wparam.0 as u32, WM_LBUTTONDOWN | WM_RBUTTONDOWN | WM_MBUTTONDOWN) {
        let raw = OUTSIDE_MAIN_HWND.load(std::sync::atomic::Ordering::Relaxed);
        if raw != 0 {
            let main_hwnd = HWND(raw as *mut _);
            if IsWindowVisible(main_hwnd).as_bool() {
                let ms = &*(lparam.0 as *const MSLLHOOKSTRUCT);
                let mut rc = RECT::default();
                if GetWindowRect(main_hwnd, &mut rc).is_ok() {
                    let inside = ms.pt.x >= rc.left && ms.pt.x <= rc.right && ms.pt.y >= rc.top && ms.pt.y <= rc.bottom;
                    if !inside {
                        let hit = WindowFromPoint(ms.pt);
                        let mut hit_pid = 0u32;
                        if !hit.0.is_null() {
                            GetWindowThreadProcessId(hit, Some(&mut hit_pid));
                        }
                        if hit_pid != std::process::id() {
                            picker_keyboard::disarm();
                            let _ = PostMessageW(main_hwnd, WM_APP_DISMISS_OUTSIDE, WPARAM(0), LPARAM(0));
                        }
                    }
                }
            }
        }
    }
    CallNextHookEx(HHOOK::default(), code, wparam, lparam)
}

pub const WM_APP_REFRESH_CLIPS: u32 = WM_APP + 101;
pub const WM_APP_SHOW_TOAST: u32 = WM_APP + 102;
pub const WM_APP_AI_RESULT: u32 = WM_APP + 103;
pub const WM_APP_OPEN_SETTINGS: u32 = WM_APP + 104;
pub const WM_APP_TOGGLE_WINDOW: u32 = WM_APP + 105;

const TIMER_CARET: usize = 1;
const TIMER_TOOLTIP: usize = 2;
const TIMER_IDLE_OPT: usize = 3;

#[derive(Clone)]
enum Hit {
    Toolbar(&'static str),
    SearchBoxArea,
    SearchBtn(&'static str),
    Filter(FilterMode),
    TagFilter(&'static str),
    SymbolCat(&'static str),
    SymbolItem(String),
    ClipRow(i64),
    QueueBtn(&'static str),
    MultiBtn(&'static str),
    PreviewBtn(&'static str),
    ToastUndo,
    ToastClose,
}

struct HitRect {
    r: D2D_RECT_F,
    hit: Hit,
}

#[derive(Debug, PartialEq)]
enum PickerKey {
    ClearQuery,
    LeaveGroup,
    LeaveSearch,
    Hide,
    Paste(PasteTransform),
    Contextual,
    Other,
}

fn picker_key(
    vk: u32,
    query: bool,
    group: bool,
    pinned_search: bool,
    alt: bool,
    shift: bool,
) -> PickerKey {
    match vk {
        0x1B if query => PickerKey::ClearQuery,
        0x1B if group => PickerKey::LeaveGroup,
        0x1B if pinned_search => PickerKey::LeaveSearch,
        0x1B => PickerKey::Hide,
        0x0D if alt => PickerKey::Contextual,
        0x0D if shift => PickerKey::Paste(PasteTransform::PlainText),
        0x0D => PickerKey::Paste(PasteTransform::Default),
        _ => PickerKey::Other,
    }
}

#[test]
fn rename_edit_survives_cancel_and_accepts_deliberate_text() {
    use windows::Win32::UI::WindowsAndMessaging::{
        DestroyWindow, GetWindowTextW, SendMessageW, HWND_MESSAGE, WS_CHILD,
    };
    const EM_SETSEL: u32 = 0xb1;
    const EM_REPLACESEL: u32 = 0xc2;
    let key = |vk| picker_key(vk, false, false, false, false, false);
    assert_eq!(
        picker_key(0x1B, true, false, false, false, false),
        PickerKey::ClearQuery
    );
    assert_eq!(
        picker_key(0x1B, false, true, false, false, false),
        PickerKey::LeaveGroup
    );
    assert_eq!(
        picker_key(0x1B, false, false, true, false, false),
        PickerKey::LeaveSearch
    );
    assert_eq!(
        picker_key(0x0D, false, false, false, false, true),
        PickerKey::Paste(PasteTransform::PlainText)
    );
    // A private EDIT under HWND_MESSAGE stands in for the F2 field.
    // No focus change, SendInput, clipboard access, or global hook.
    unsafe {
        for (vk, expected) in [(0x1B, "old.txt"), (0x0D, "audit-name.txt")] {
            let edit = CreateWindowExW(
                Default::default(),
                windows::core::w!("EDIT"),
                windows::core::w!("old.txt"),
                WS_CHILD,
                0,
                0,
                320,
                24,
                HWND_MESSAGE,
                None,
                None,
                None,
            )
            .unwrap();
            SendMessageW(edit, EM_SETSEL, WPARAM(0), LPARAM(3));
            match key(vk) {
                PickerKey::Hide => {}
                PickerKey::Paste(PasteTransform::Default) => {
                    let name = to_wide_null("audit-name");
                    SendMessageW(
                        edit,
                        EM_REPLACESEL,
                        WPARAM(0),
                        LPARAM(name.as_ptr() as isize),
                    );
                }
                _ => panic!("unexpected picker action"),
            }
            assert!(IsWindow(edit).as_bool());
            let mut buf = [0u16; 64];
            let count = GetWindowTextW(edit, &mut buf) as usize;
            DestroyWindow(edit).unwrap();
            assert_eq!(String::from_utf16_lossy(&buf[..count]), expected);
        }
    }
}

fn picker_index(current: usize, len: usize, vk: u32) -> usize {
    if vk == 0x26 {
        current.saturating_sub(1)
    } else {
        (current + 1).min(len.saturating_sub(1))
    }
}

#[test]
fn synthetic_picker_query_and_arrow_bounds() {
    let dir = std::env::temp_dir().join(format!("DittoPicker-{}", std::process::id()));
    std::fs::create_dir(&dir).unwrap();
    let ctrl = AppController::with_data_dir(dir).unwrap();
    for name in ["auditname-one", "auditname-two", "unrelated"] {
        assert!(ctrl.db.insert_manual_snippet(name, name, "", "") > 0);
    }
    ctrl.reload_index();
    let clips = ctrl.query_clips("auditname", FilterMode::All, -1, &SearchOptions::default());
    assert_eq!(clips.len(), 2);
    let next = picker_index(0, clips.len(), 0x28);
    assert_eq!(next, 1);
    assert_eq!(picker_index(next, clips.len(), 0x28), next);
    assert_eq!(picker_index(next, clips.len(), 0x26), 0);
    assert_eq!(picker_index(0, clips.len(), 0x26), 0);
    assert!(ctrl
        .db
        .get_clip_plain_text(clips[next].id)
        .starts_with("auditname-"));
}

enum ListRow {
    Header(String),
    Clip(usize, Option<usize>),
}

pub struct PendingAiOutcome {
    pub title: String,
    pub backend: String,
    pub output_text: String,
    pub blocked_by_privacy: bool,
    pub error_message: String,
    pub direct_paste: bool,
}

const WM_SETTINGCHANGE_MSG: u32 = 0x001A;
const WM_DWMCOLORIZATIONCOLORCHANGED_MSG: u32 = 0x0320;

const WM_RUN_MODAL: u32 = WM_APP + 107;
type ApplyModal = Box<dyn FnOnce(&mut MainWindowState)>;
type RunModal = Box<dyn FnOnce() -> ApplyModal>;

// The box in GWLP_USERDATA owns the sole strong reference. Even if Windows
// reuses the HWND and allocator address, the old weak token cannot revive.
#[derive(Default)]
struct ModalLifetime(std::rc::Rc<()>);

impl ModalLifetime {
    fn ticket(&self) -> std::rc::Weak<()> {
        std::rc::Rc::downgrade(&self.0)
    }
}

fn after_modal<T>(ticket: std::rc::Weak<()>, run: impl FnOnce() -> T, resume: impl FnOnce(T)) {
    let value = run();
    if ticket.strong_count() != 0 {
        resume(value);
    }
}

#[test]
fn modal_result_requires_the_original_live_window() {
    use std::cell::RefCell;
    for reuse in [None, Some(false), Some(true)] {
        let owner = RefCell::new(Some((ModalLifetime::default(), 0)));
        let ticket = owner.borrow().as_ref().unwrap().0.ticket();
        after_modal(
            ticket,
            || {
                let mut nested = owner.borrow_mut();
                nested.as_mut().unwrap().1 += 1;
                if let Some(replace) = reuse {
                    *nested = replace.then(|| (ModalLifetime::default(), 42));
                }
                10
            },
            |result| owner.borrow_mut().as_mut().unwrap().1 += result,
        );
        let actual = owner.borrow().as_ref().map(|v| v.1);
        assert_eq!(
            actual,
            match reuse {
                None => Some(11),
                Some(false) => None,
                Some(true) => Some(42),
            }
        );
    }
}

pub struct MainWindowState {
    lifetime: ModalLifetime,
    modal: Option<RunModal>,
    pub hwnd: HWND,
    pub ctrl: Arc<AppController>,
    pub settings_hwnd_slot: Arc<Mutex<Option<isize>>>,
    pub pending_toast: Arc<Mutex<Option<(String, bool)>>>,
    pub pending_ai: Arc<Mutex<VecDeque<PendingAiOutcome>>>,
    surface: Option<D2dSurface>,
    theme: FluentTheme,
    width: f32,
    height: f32,
    dpi: f32,

    // Search & Filters
    search_text: String,
    search_focused: bool,
    caret_visible: bool,
    regex_mode: bool,
    semantic_mode: bool,
    date_filter_days: i32,
    active_filter: FilterMode,
    active_color_tag: String,
    active_group_id: i64,
    active_group_name: String,
    active_symbol_cat: String,

    // List & Selection
    clips: Vec<ClipMeta>,
    rows: Vec<ListRow>,
    selected_id: Option<i64>,
    multi_selected: HashSet<i64>,
    scroll_y: f32,
    content_h: f32,
    hover_pt: (f32, f32),
    hover_clip_id: Option<i64>,
    hover_since: Instant,
    show_hover_tooltip: bool,
    last_click_clip: Option<(i64, Instant)>,

    // Preview Pane
    preview_open: bool,
    preview_formatted: bool,
    preview_qr_on: bool,
    preview_qr_clip_id: Option<i64>,
    preview_diff: Option<Vec<DiffLine>>,
    preview_scroll_y: f32,
    preview_text_cache: (i64, String),

    // Feedback toast
    toast_text: String,
    toast_has_undo: bool,
    toast_until: Option<Instant>,

    // Focus & Hitboxes
    dialog_open: bool,
    tracking_mouse: bool,
    outside_hook: HHOOK,
    picker_keyboard_hook: HHOOK,
    search_box_rect: D2D_RECT_F,
    hits: Vec<HitRect>,
}

pub fn create_main_window(
    ctrl: Arc<AppController>,
    settings_hwnd_slot: Arc<Mutex<Option<isize>>>,
) -> Result<HWND, String> {
    unsafe {
        let hinst = GetModuleHandleW(None).unwrap_or_default();
        let cls = to_wide_null("DittoFluentMainWin");
        let (hicon_big, hicon_sm) = load_app_icons();
        let wc = WNDCLASSEXW {
            cbSize: std::mem::size_of::<WNDCLASSEXW>() as u32,
            style: CS_HREDRAW | CS_VREDRAW,
            lpfnWndProc: Some(main_wnd_proc),
            hInstance: hinst.into(),
            hIcon: hicon_big,
            hIconSm: hicon_sm,
            hCursor: LoadCursorW(None, IDC_ARROW).unwrap_or_default(),
            lpszClassName: PCWSTR(cls.as_ptr()),
            ..Default::default()
        };
        let _ = RegisterClassExW(&wc);

        let (w, h, preview_open, theme_mode, backdrop) = {
            let sm = ctrl.settings.lock().unwrap();
            let s = sm.settings();
            let base_w = if s.show_preview_pane { s.window_width + s.preview_pane_width } else { s.window_width };
            (base_w.clamp(360, 1280), s.window_height.clamp(400, 1000), s.show_preview_pane, s.theme_mode, s.backdrop_mode)
        };

        let title = to_wide_null("DittoFluent");
        let hwnd = CreateWindowExW(
            WS_EX_NOACTIVATE | WS_EX_TOPMOST | WS_EX_TOOLWINDOW,
            PCWSTR(cls.as_ptr()),
            PCWSTR(title.as_ptr()),
            WS_POPUP | WS_THICKFRAME,
            200,
            120,
            w,
            h,
            HWND::default(),
            None,
            hinst,
            None,
        )
        .map_err(|e| format!("CreateWindowExW failed: {}", e))?;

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

        let mut state = Box::new(MainWindowState {
            lifetime: ModalLifetime::default(),
            modal: None,
            hwnd,
            ctrl,
            settings_hwnd_slot,
            pending_toast: Arc::new(Mutex::new(None)),
            pending_ai: Arc::new(Mutex::new(VecDeque::new())),
            surface,
            theme,
            width: wpx as f32 * 96.0 / dpi,
            height: hpx as f32 * 96.0 / dpi,
            dpi,
            search_text: String::new(),
            search_focused: false,
            caret_visible: true,
            regex_mode: false,
            semantic_mode: false,
            date_filter_days: 0,
            active_filter: FilterMode::All,
            active_color_tag: String::new(),
            active_group_id: -1,
            active_group_name: String::new(),
            active_symbol_cat: "punct".into(),
            clips: Vec::new(),
            rows: Vec::new(),
            selected_id: None,
            multi_selected: HashSet::new(),
            scroll_y: 0.0,
            content_h: 400.0,
            hover_pt: (-1.0, -1.0),
            hover_clip_id: None,
            hover_since: Instant::now(),
            show_hover_tooltip: false,
            last_click_clip: None,
            preview_open,
            preview_formatted: true,
            preview_qr_on: false,
            preview_qr_clip_id: None,
            preview_diff: None,
            preview_scroll_y: 0.0,
            preview_text_cache: (-1, String::new()),
            toast_text: String::new(),
            toast_has_undo: false,
            toast_until: None,
            dialog_open: false,
            tracking_mouse: false,
            outside_hook: HHOOK::default(),
            picker_keyboard_hook: HHOOK::default(),
            search_box_rect: rect(0.0, 0.0, 0.0, 0.0),
            hits: Vec::new(),
        });
        state.refresh_list();

        SetWindowLongPtrW(hwnd, GWLP_USERDATA, Box::into_raw(state) as isize);
        SetTimer(hwnd, TIMER_CARET, 530, None);
        SetTimer(hwnd, TIMER_TOOLTIP, 220, None);
        SetTimer(hwnd, TIMER_IDLE_OPT, 15000, None);
        Ok(hwnd)
    }
}

pub fn show_main_window(hwnd: HWND) {
    unsafe {
        let ptr = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *mut MainWindowState;
        if ptr.is_null() {
            return;
        }
        let st = &mut *ptr;
        st.ctrl.touch_activity();
        st.ensure_no_activate_topmost();
        st.position_window();
        if st.surface.is_none() {
            let mut rc = RECT::default();
            let _ = GetClientRect(hwnd, &mut rc);
            let wpx = (rc.right - rc.left).max(1) as u32;
            let hpx = (rc.bottom - rc.top).max(1) as u32;
            st.dpi = GetDpiForWindow(hwnd).max(96) as f32;
            st.width = wpx as f32 * 96.0 / st.dpi;
            st.height = hpx as f32 * 96.0 / st.dpi;
            st.surface = D2dSurface::new(hwnd, wpx, hpx, st.dpi).ok();
        }
        st.refresh_list();
        let _ = SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        let _ = ShowWindow(hwnd, SW_SHOWNOACTIVATE);
        st.sync_outside_click_hook();
        let _ = InvalidateRect(hwnd, None, false);
    }
}

pub fn hide_main_window(hwnd: HWND) {
    unsafe {
        let ptr = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *mut MainWindowState;
        if !ptr.is_null() && !(*ptr).dialog_open {
            (*ptr).hide();
        }
    }
}

pub fn toggle_main_window(hwnd: HWND) {
    unsafe {
        if IsWindowVisible(hwnd).as_bool() {
            hide_main_window(hwnd);
        } else {
            tray_hotkey::capture_external_foreground();
            show_main_window(hwnd);
        }
    }
}

/// Open the picker for keyboard use without activating it or moving the
/// original edit focus. Tray clicks and pinned windows keep their normal behavior.
pub fn toggle_hotkey_main_window(hwnd: HWND) {
    let target = unsafe { GetForegroundWindow() };
    let already_visible = unsafe { IsWindowVisible(hwnd).as_bool() };
    toggle_main_window(hwnd);
    if already_visible || !unsafe { IsWindowVisible(hwnd).as_bool() } {
        return;
    }
    unsafe {
        let ptr = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *mut MainWindowState;
        if !ptr.is_null() {
            let st = &mut *ptr;
            let pinned = st.ctrl.settings.lock().unwrap().settings().keep_open_pinned;
            if !pinned && GetForegroundWindow() == target {
                picker_keyboard::uninstall(&mut st.picker_keyboard_hook);
                st.picker_keyboard_hook = picker_keyboard::install(hwnd, target).unwrap_or_default();
            }
        }
    }
}

impl MainWindowState {
    fn defer_modal<T: 'static>(
        &mut self,
        run: impl FnOnce(HWND, bool) -> T + 'static,
        apply: impl FnOnce(&mut Self, T) + 'static,
    ) {
        let hwnd = self.hwnd;
        let dark = self.theme.is_dark;
        self.dialog_open = true;
        self.modal = Some(Box::new(move || {
            let value = run(hwnd, dark);
            Box::new(move |st| {
                st.dialog_open = false;
                if !st.pending_ai.lock().unwrap().is_empty() {
                    unsafe {
                        let _ = PostMessageW(st.hwnd, WM_APP_AI_RESULT, WPARAM(0), LPARAM(0));
                    }
                }
                apply(st, value);
            })
        }));
        if unsafe { PostMessageW(hwnd, WM_RUN_MODAL, WPARAM(0), LPARAM(0)) }.is_err() {
            self.modal = None;
            self.dialog_open = false;
            self.exit_search_focus(true);
        }
    }

    fn hide(&mut self) {
        picker_keyboard::uninstall(&mut self.picker_keyboard_hook);
        self.remove_outside_click_hook();
        self.exit_search_focus(true);
        self.show_hover_tooltip = false;
        self.surface = None;
        self.preview_text_cache = (-1, String::new());
        if self
            .ctrl
            .settings
            .lock()
            .unwrap()
            .settings()
            .trim_memory_on_hide
        {
            tray_hotkey::trim_working_set();
        }
        unsafe {
            let _ = ShowWindow(self.hwnd, SW_HIDE);
        }
    }

    fn sync_outside_click_hook(&mut self) {
        let pinned = self.ctrl.settings.lock().unwrap().settings().keep_open_pinned;
        if pinned {
            picker_keyboard::uninstall(&mut self.picker_keyboard_hook);
            self.remove_outside_click_hook();
        } else if self.outside_hook.is_invalid() {
            OUTSIDE_MAIN_HWND.store(self.hwnd.0 as isize, std::sync::atomic::Ordering::Relaxed);
            if let Ok(hk) = unsafe { SetWindowsHookExW(WH_MOUSE_LL, Some(outside_click_hook_proc), None, 0) } {
                self.outside_hook = hk;
            }
        }
    }

    fn remove_outside_click_hook(&mut self) {
        if !self.outside_hook.is_invalid() {
            unsafe { let _ = UnhookWindowsHookEx(self.outside_hook); }
            self.outside_hook = HHOOK::default();
        }
        OUTSIDE_MAIN_HWND.store(0, std::sync::atomic::Ordering::Relaxed);
    }

    fn ensure_no_activate_topmost(&self) {
        unsafe {
            let ex = GetWindowLongPtrW(self.hwnd, GWL_EXSTYLE);
            let desired = ex | (WS_EX_NOACTIVATE.0 as isize) | (WS_EX_TOPMOST.0 as isize);
            if desired != ex {
                SetWindowLongPtrW(self.hwnd, GWL_EXSTYLE, desired);
            }
            let _ = SetWindowPos(self.hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_FRAMECHANGED);
        }
    }

    /// Temporarily suspends WS_EX_NOACTIVATE ONLY while typing in SearchBox or modal dialogs.
    fn enter_search_focus(&mut self) {
        tray_hotkey::capture_external_foreground();
        self.search_focused = true;
        self.caret_visible = true;
        if !self.dialog_open && picker_keyboard::active_for(self.hwnd) {
            picker_keyboard::set_search(true);
            self.invalidate();
            return;
        }
        picker_keyboard::uninstall(&mut self.picker_keyboard_hook);
        unsafe {
            let ex = GetWindowLongPtrW(self.hwnd, GWL_EXSTYLE);
            let desired = (ex & !(WS_EX_NOACTIVATE.0 as isize)) | (WS_EX_TOPMOST.0 as isize);
            if desired != ex {
                SetWindowLongPtrW(self.hwnd, GWL_EXSTYLE, desired);
            }
            if GetForegroundWindow() != self.hwnd {
                let fg = GetForegroundWindow();
                let fg_tid = if !fg.0.is_null() { GetWindowThreadProcessId(fg, None) } else { 0 };
                let cur_tid = GetCurrentThreadId();
                let attached = fg_tid != 0 && fg_tid != cur_tid && AttachThreadInput(fg_tid, cur_tid, true).as_bool();
                let _ = SetForegroundWindow(self.hwnd);
                let _ = SetActiveWindow(self.hwnd);
                if attached {
                    let _ = AttachThreadInput(fg_tid, cur_tid, false);
                }
            }
        }
        self.invalidate();
    }

    /// Immediately restores strict WS_EX_NOACTIVATE and hands keyboard focus back to user's app.
    fn exit_search_focus(&mut self, restore_external: bool) {
        let was_focused = self.search_focused;
        self.search_focused = false;
        picker_keyboard::set_search(false);
        self.ensure_no_activate_topmost();
        if restore_external && was_focused && !self.dialog_open {
            unsafe {
                if GetForegroundWindow() == self.hwnd {
                    let target = tray_hotkey::resolve_paste_target_window();
                    if !target.0.is_null() && IsWindow(target).as_bool() {
                        let _ = SetForegroundWindow(target);
                    }
                }
            }
        }
        self.invalidate();
    }

    fn position_window(&mut self) {
        let (mode, saved_x, saved_y) = {
            let sm = self.ctrl.settings.lock().unwrap();
            let s = sm.settings();
            (s.position_mode, s.window_x, s.window_y)
        };
        unsafe {
            let mut rc = RECT::default();
            let _ = GetWindowRect(self.hwnd, &mut rc);
            let win_w = (rc.right - rc.left).max(360);
            let win_h = (rc.bottom - rc.top).max(400);

            let mut cur = POINT::default();
            let _ = GetCursorPos(&mut cur);
            let hmon = MonitorFromPoint(cur, MONITOR_DEFAULTTONEAREST);
            let mut mi = MONITORINFO { cbSize: std::mem::size_of::<MONITORINFO>() as u32, ..Default::default() };
            let _ = GetMonitorInfoW(hmon, &mut mi);
            let wa = mi.rcWork;

            let (mut x, mut y) = match mode {
                PopupPositionMode::LastPosition if saved_x >= 0 && saved_y >= 0 => (saved_x, saved_y),
                PopupPositionMode::CenterScreen => (
                    wa.left + ((wa.right - wa.left) - win_w) / 2,
                    wa.top + ((wa.bottom - wa.top) - win_h) / 2,
                ),
                _ => (cur.x - 24, cur.y + 12),
            };
            x = x.clamp(wa.left + 8, (wa.right - win_w - 8).max(wa.left + 8));
            y = y.clamp(wa.top + 8, (wa.bottom - win_h - 8).max(wa.top + 8));
            let _ = SetWindowPos(self.hwnd, HWND_TOPMOST, x, y, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }

    fn refresh_theme(&mut self) {
        let (tm, bd) = {
            let sm = self.ctrl.settings.lock().unwrap();
            (sm.settings().theme_mode, sm.settings().backdrop_mode)
        };
        self.theme = FluentTheme::resolve(tm, bd);
        enable_dark_mode_menus(self.theme.is_dark);
        apply_dwm_backdrop(self.hwnd, bd, self.theme.is_dark);
    }

    fn show_toast(&mut self, msg: impl Into<String>, with_undo: bool) {
        self.toast_text = msg.into();
        self.toast_has_undo = with_undo;
        self.toast_until = Some(Instant::now() + std::time::Duration::from_secs(4));
        self.invalidate();
    }

    fn invalidate(&self) {
        unsafe { let _ = InvalidateRect(self.hwnd, None, false); }
    }

    fn refresh_list(&mut self) {
        let opts = SearchOptions {
            regex_mode: self.regex_mode,
            semantic_mode: self.semantic_mode,
            app_filter: String::new(),
            color_tag_filter: self.active_color_tag.clone(),
            date_filter_days: self.date_filter_days,
        };
        self.clips = self.ctrl.query_clips(&self.search_text, self.active_filter, self.active_group_id, &opts);
        self.rows.clear();

        let show_headers = self.ctrl.settings.lock().unwrap().settings().show_time_group_headers
            && self.active_filter != FilterMode::Groups
            && self.active_filter != FilterMode::Symbols;
        let now = now_epoch();
        let mut last_bucket: Option<&str> = None;
        let mut quick_num = 0usize;

        for (index, c) in self.clips.iter().enumerate() {
            if show_headers && !c.is_pinned && !c.is_group {
                let b = time_group_label(c.created_epoch, now);
                if last_bucket != Some(b) {
                    self.rows.push(ListRow::Header(b.to_string()));
                    last_bucket = Some(b);
                }
            }
            let qn = if !c.is_group && quick_num < 9 {
                quick_num += 1;
                Some(quick_num)
            } else {
                None
            };
            self.rows.push(ListRow::Clip(index, qn));
        }

        if self.selected_id.is_none() || !self.clips.iter().any(|c| Some(c.id) == self.selected_id) {
            self.selected_id = self.clips.first().map(|c| c.id);
        }
        self.invalidate();
    }

    fn selected_clip(&self) -> Option<ClipMeta> {
        let id = self.selected_id?;
        self.clips.iter().find(|c| c.id == id).cloned()
    }

    fn get_cached_plain_text(&mut self, clip_id: i64) -> String {
        if self.preview_text_cache.0 == clip_id {
            return self.preview_text_cache.1.clone();
        }
        let txt = self.ctrl.db.get_clip_plain_text(clip_id);
        self.preview_text_cache = (clip_id, txt.clone());
        txt
    }

    fn toggle_preview_pane(&mut self) {
        self.preview_open = !self.preview_open;
        let preview_w = {
            let mut sm = self.ctrl.settings.lock().unwrap();
            sm.settings_mut().show_preview_pane = self.preview_open;
            sm.save();
            sm.settings().preview_pane_width
        };
        unsafe {
            let mut rc = RECT::default();
            let _ = GetWindowRect(self.hwnd, &mut rc);
            let cur_w = rc.right - rc.left;
            let cur_h = rc.bottom - rc.top;
            let delta = (preview_w as f32 * self.dpi / 96.0).round() as i32;
            let new_w = if self.preview_open { cur_w + delta } else { (cur_w - delta).max(360) };
            let _ = SetWindowPos(self.hwnd, HWND_TOPMOST, 0, 0, new_w, cur_h, SWP_NOMOVE | SWP_NOACTIVATE);
        }
        self.invalidate();
    }

    // =========================================================================
    // GPU Direct2D + DirectWrite Fluent 2 Rendering
    // =========================================================================

    fn paint(&mut self) {
        // Expire toast automatically
        if let Some(until) = self.toast_until {
            if Instant::now() >= until {
                self.toast_text.clear();
                self.toast_has_undo = false;
                self.toast_until = None;
            }
        }

        let Some(mut surf) = self.surface.take() else {
            return;
        };
        self.hits.clear();
        let t = self.theme;
        let w = self.width;
        let h = self.height;
        let s = self.ctrl.settings.lock().unwrap().settings().clone();

        let list_w = if self.preview_open && w > 580.0 {
            (w - s.preview_pane_width as f32).clamp(320.0, w - 260.0)
        } else {
            w
        };

        surf.begin_draw(t.window_tint);

        // 1. Titlebar (clean, zero redundant status pills — Pin & Pause buttons themselves show state!)
        let logo_r = rect(14.0, 11.0, 22.0, 22.0);
        surf.fill_rounded_rect(logo_r, 6.0, t.accent);
        surf.draw_text("\u{E77F}", logo_r, FontKind::Icon, 12.0, t.text_on_accent, HAlign::Center, VAlign::Center, false);
        surf.draw_text("DittoFluent", rect(44.0, 10.0, 110.0, 24.0), FontKind::SemiBold, 14.0, t.text_primary, HAlign::Left, VAlign::Center, false);

        let queue_on = self.ctrl.is_queue_mode();
        let tb_btns: [(&str, &'static str, bool, Option<Rgba>); 8] = [
            ("\u{E8FD}", "queue", queue_on, None),
            ("\u{E89F}", "preview", self.preview_open, None),
            ("\u{E718}", "pin", s.keep_open_pinned, Some(t.accent)),
            ("\u{E769}", "pause", s.capture_paused, Some(t.warning)),
            ("\u{E710}", "new_snippet", false, None),
            ("\u{E8F4}", "new_group", false, None),
            ("\u{E713}", "settings", false, None),
            ("\u{E8BB}", "close", false, None),
        ];
        let mut bx = w - 12.0;
        for &(glyph, key, active, active_col) in tb_btns.iter().rev() {
            bx -= 30.0;
            let br = rect(bx, 8.0, 28.0, 28.0);
            let hov = pt_in_rect(self.hover_pt.0, self.hover_pt.1, br);
            let bg = if active {
                active_col.unwrap_or(t.surface_card_selected)
            } else if hov {
                t.surface_card_hover
            } else {
                Rgba::new(0.0, 0.0, 0.0, 0.0)
            };
            if bg.a > 0.01 {
                surf.fill_rounded_rect(br, 6.0, bg);
            }
            let fg = if active && active_col.is_some() { t.text_on_accent } else if hov { t.text_primary } else { t.text_secondary };
            surf.draw_text(glyph, br, FontKind::Icon, 13.0, fg, HAlign::Center, VAlign::Center, false);
            self.hits.push(HitRect { r: br, hit: Hit::Toolbar(key) });
            bx -= 3.0;
        }

        // 2. Search Bar (full-width inside left pane)
        let mut cy = 44.0;
        let sb_r = rect(12.0, cy, list_w - 24.0, 36.0);
        surf.fill_rounded_rect(sb_r, 8.0, t.surface_input);
        surf.stroke_rounded_rect(
            sb_r,
            8.0,
            if self.search_focused { 1.5 } else { 1.0 },
            if self.search_focused { t.accent } else { t.border_card },
        );
        surf.draw_text("\u{E721}", rect(sb_r.left + 10.0, sb_r.top, 18.0, 36.0), FontKind::Icon, 13.0, t.text_secondary, HAlign::Center, VAlign::Center, false);

        // Right-aligned inline search controls (Any, .*, ✦, count, ×)
        let mut rx = sb_r.right - 6.0;
        if !self.search_text.is_empty() {
            rx -= 22.0;
            let clr = rect(rx, sb_r.top + 7.0, 22.0, 22.0);
            let hov = pt_in_rect(self.hover_pt.0, self.hover_pt.1, clr);
            if hov { surf.fill_rounded_rect(clr, 5.0, t.surface_card_hover); }
            surf.draw_text("\u{E711}", clr, FontKind::Icon, 10.0, t.text_secondary, HAlign::Center, VAlign::Center, false);
            self.hits.push(HitRect { r: clr, hit: Hit::SearchBtn("clear") });
            rx -= 4.0;
        }
        // Count badge
        let cnt_str = format!("{}", self.clips.len());
        let cnt_w = (cnt_str.len() as f32 * 6.5 + 14.0).max(26.0);
        rx -= cnt_w;
        let cnt_r = rect(rx, sb_r.top + 8.0, cnt_w, 20.0);
        surf.fill_rounded_rect(cnt_r, 10.0, t.surface_subtle);
        surf.draw_text(&cnt_str, cnt_r, FontKind::Regular, 10.5, t.text_secondary, HAlign::Center, VAlign::Center, false);
        rx -= 4.0;

        // Semantic Search ✦
        rx -= 24.0;
        let sem_r = rect(rx, sb_r.top + 6.0, 24.0, 24.0);
        let sem_hov = pt_in_rect(self.hover_pt.0, self.hover_pt.1, sem_r);
        surf.fill_rounded_rect(sem_r, 6.0, if self.semantic_mode { t.accent } else if sem_hov { t.surface_card_hover } else { t.surface_subtle });
        surf.draw_text("✦", sem_r, FontKind::Regular, 11.0, if self.semantic_mode { t.text_on_accent } else { t.text_secondary }, HAlign::Center, VAlign::Center, false);
        self.hits.push(HitRect { r: sem_r, hit: Hit::SearchBtn("semantic") });
        rx -= 3.0;

        // Regex .*
        rx -= 26.0;
        let reg_r = rect(rx, sb_r.top + 6.0, 26.0, 24.0);
        let reg_hov = pt_in_rect(self.hover_pt.0, self.hover_pt.1, reg_r);
        surf.fill_rounded_rect(reg_r, 6.0, if self.regex_mode { t.accent } else if reg_hov { t.surface_card_hover } else { t.surface_subtle });
        surf.draw_text(".*", reg_r, FontKind::Mono, 11.0, if self.regex_mode { t.text_on_accent } else { t.text_secondary }, HAlign::Center, VAlign::Center, false);
        self.hits.push(HitRect { r: reg_r, hit: Hit::SearchBtn("regex") });
        rx -= 3.0;

        // Date filter (Any / 1d / 7d / 30d)
        let date_lbl = match self.date_filter_days { 1 => "1d", 7 => "7d", 30 => "30d", _ => "Any" };
        let dw = if date_lbl.len() >= 3 { 34.0 } else { 28.0 };
        rx -= dw;
        let dt_r = rect(rx, sb_r.top + 6.0, dw, 24.0);
        let dt_hov = pt_in_rect(self.hover_pt.0, self.hover_pt.1, dt_r);
        surf.fill_rounded_rect(dt_r, 6.0, if self.date_filter_days > 0 { t.accent } else if dt_hov { t.surface_card_hover } else { t.surface_subtle });
        surf.draw_text(date_lbl, dt_r, FontKind::SemiBold, 10.5, if self.date_filter_days > 0 { t.text_on_accent } else { t.text_secondary }, HAlign::Center, VAlign::Center, false);
        self.hits.push(HitRect { r: dt_r, hit: Hit::SearchBtn("date") });

        // Exact editable search text hitbox (stops cleanly left of the inline controls!)
        self.search_box_rect = rect(sb_r.left, sb_r.top, (rx - sb_r.left - 4.0).max(40.0), 36.0);
        let text_r = rect(sb_r.left + 32.0, sb_r.top, (rx - sb_r.left - 38.0).max(30.0), 36.0);
        if self.search_text.is_empty() {
            surf.draw_text("Search clips, app:code, tag:blue… (Ctrl+F)", text_r, FontKind::Regular, 12.5, t.text_tertiary, HAlign::Left, VAlign::Center, false);
            if self.search_focused && self.caret_visible {
                surf.draw_line(text_r.left + 1.0, sb_r.top + 9.0, text_r.left + 1.0, sb_r.bottom - 9.0, 1.5, t.accent);
            }
        } else {
            let shown = if self.search_focused && self.caret_visible { format!("{}|", self.search_text) } else { self.search_text.clone() };
            surf.draw_text(&shown, text_r, FontKind::Regular, 13.0, t.text_primary, HAlign::Left, VAlign::Center, false);
        }
        self.hits.push(HitRect { r: self.search_box_rect, hit: Hit::SearchBoxArea });
        cy += 44.0;

        // 3. Category & Color Tag Filter Strip
        let pills: &[(&str, FilterMode)] = &[
            ("All", FilterMode::All),
            ("Pinned", FilterMode::Pinned),
            ("Text", FilterMode::Text),
            ("Images", FilterMode::Images),
            ("Links", FilterMode::Links),
            ("Files", FilterMode::Files),
            ("Groups", FilterMode::Groups),
            ("Snippets", FilterMode::Snippets),
            ("Ω", FilterMode::Symbols),
        ];
        let mut px = 12.0;
        for &(lbl, fm) in pills {
            let pw = (lbl.chars().count() as f32 * 7.0 + 18.0).max(30.0);
            if px + pw > list_w - 12.0 {
                break;
            }
            let pr = rect(px, cy, pw, 26.0);
            let active = self.active_filter == fm;
            let hov = pt_in_rect(self.hover_pt.0, self.hover_pt.1, pr);
            surf.fill_rounded_rect(pr, 13.0, if active { t.accent } else if hov { t.surface_card_hover } else { t.surface_subtle });
            surf.draw_text(lbl, pr, if active { FontKind::SemiBold } else { FontKind::Regular }, 11.5, if active { t.text_on_accent } else { t.text_secondary }, HAlign::Center, VAlign::Center, false);
            self.hits.push(HitRect { r: pr, hit: Hit::Filter(fm) });
            px += pw + 5.0;
        }
        cy += 32.0;

        // Compact color tag dots row + active group breadcrumb
        let mut tx = 14.0;
        for &tag in &["blue", "green", "amber", "red", "purple"] {
            let tr = rect(tx, cy, 18.0, 18.0);
            let active = self.active_color_tag == tag;
            if active {
                surf.stroke_rounded_rect(tr, 9.0, 1.5, t.text_primary);
            }
            if let Some(dot) = FluentTheme::color_tag_dot(tag) {
                surf.fill_rounded_rect(rect(tr.left + 4.0, tr.top + 4.0, 10.0, 10.0), 5.0, dot);
            }
            self.hits.push(HitRect { r: tr, hit: Hit::TagFilter(tag) });
            tx += 22.0;
        }
        if self.active_group_id >= 0 {
            let back = rect(tx + 8.0, cy - 2.0, 160.0, 22.0);
            surf.fill_rounded_rect(back, 6.0, t.accent_subtle);
            surf.draw_text(&format!("← Group: {}", self.active_group_name), rect(back.left + 8.0, back.top, 144.0, 22.0), FontKind::SemiBold, 11.0, t.accent, HAlign::Left, VAlign::Center, false);
            self.hits.push(HitRect { r: back, hit: Hit::Toolbar("exit_group") });
        }
        cy += 24.0;

        // Optional Sequential Paste Queue Banner
        let q_snap = self.ctrl.queue_snapshot();
        if queue_on || !q_snap.is_empty() {
            let qr = rect(12.0, cy, list_w - 24.0, 34.0);
            surf.fill_rounded_rect(qr, 8.0, t.accent_subtle);
            surf.stroke_rounded_rect(qr, 8.0, 1.0, t.accent.with_alpha(0.45));
            let msg = format!("Paste Queue · {} item(s)", q_snap.len());
            surf.draw_text(&msg, rect(qr.left + 10.0, qr.top, qr.right - qr.left - 140.0, 34.0), FontKind::SemiBold, 11.5, t.text_primary, HAlign::Left, VAlign::Center, false);
            let pn = rect(qr.right - 128.0, qr.top + 5.0, 72.0, 24.0);
            surf.fill_rounded_rect(pn, 6.0, t.accent);
            surf.draw_text("Paste Next", pn, FontKind::SemiBold, 11.0, t.text_on_accent, HAlign::Center, VAlign::Center, false);
            self.hits.push(HitRect { r: pn, hit: Hit::QueueBtn("paste_next") });
            let cl = rect(qr.right - 50.0, qr.top + 5.0, 44.0, 24.0);
            surf.fill_rounded_rect(cl, 6.0, t.surface_subtle);
            surf.draw_text("Clear", cl, FontKind::Regular, 11.0, t.text_secondary, HAlign::Center, VAlign::Center, false);
            self.hits.push(HitRect { r: cl, hit: Hit::QueueBtn("clear") });
            cy += 40.0;
        }

        // Optional Multi-Select Bar
        if self.multi_selected.len() >= 2 {
            let mr = rect(12.0, cy, list_w - 24.0, 32.0);
            surf.fill_rounded_rect(mr, 8.0, t.surface_card_selected);
            surf.draw_text(&format!("{} selected", self.multi_selected.len()), rect(mr.left + 10.0, mr.top, 80.0, 32.0), FontKind::SemiBold, 11.5, t.accent, HAlign::Left, VAlign::Center, false);
            let mut mbx = mr.right - 6.0;
            for &(lbl, key) in &[("Delete", "del"), ("Join", "join"), ("AI Synth", "synth"), ("Diff", "diff")] {
                if key == "diff" && self.multi_selected.len() != 2 { continue; }
                let bw = (lbl.len() as f32 * 6.5 + 16.0).max(44.0);
                mbx -= bw;
                let br = rect(mbx, mr.top + 4.0, bw, 24.0);
                surf.fill_rounded_rect(br, 6.0, t.surface_subtle);
                surf.draw_text(lbl, br, FontKind::SemiBold, 11.0, t.text_primary, HAlign::Center, VAlign::Center, false);
                self.hits.push(HitRect { r: br, hit: Hit::MultiBtn(key) });
                mbx -= 4.0;
            }
            cy += 38.0;
        }

        // Optional Feedback Toast Banner
        if !self.toast_text.is_empty() {
            let tr = rect(12.0, cy, list_w - 24.0, 32.0);
            surf.fill_rounded_rect(tr, 8.0, t.surface_elevated);
            surf.stroke_rounded_rect(tr, 8.0, 1.0, t.accent.with_alpha(0.5));
            let text_right = if self.toast_has_undo { tr.right - 84.0 } else { tr.right - 28.0 };
            surf.draw_text(&self.toast_text, rect(tr.left + 10.0, tr.top, (text_right - tr.left - 10.0).max(40.0), 32.0), FontKind::Regular, 11.5, t.text_primary, HAlign::Left, VAlign::Center, false);
            if self.toast_has_undo {
                let ur = rect(tr.right - 80.0, tr.top + 4.0, 50.0, 24.0);
                surf.fill_rounded_rect(ur, 6.0, t.accent);
                surf.draw_text("Undo", ur, FontKind::SemiBold, 11.0, t.text_on_accent, HAlign::Center, VAlign::Center, false);
                self.hits.push(HitRect { r: ur, hit: Hit::ToastUndo });
            }
            let xr = rect(tr.right - 26.0, tr.top + 4.0, 22.0, 24.0);
            surf.draw_text("×", xr, FontKind::Regular, 13.0, t.text_secondary, HAlign::Center, VAlign::Center, false);
            self.hits.push(HitRect { r: xr, hit: Hit::ToastClose });
            cy += 38.0;
        }

        // 4. Main Content Viewport (Symbols Grid OR Virtualized Clip List)
        let footer_h = 28.0;
        let list_vp = rect(0.0, cy, list_w, (h - cy - footer_h).max(80.0));
        surf.push_clip(list_vp);

        if self.active_filter == FilterMode::Symbols {
            self.paint_symbols_view(&mut surf, list_vp);
        } else {
            self.paint_clip_list(&mut surf, list_vp, &s);
        }
        surf.pop_clip();

        // 5. Minimal Clean Footer (clip count only — zero confusing RAM/µs telemetry!)
        surf.draw_line(12.0, h - footer_h, list_w - 12.0, h - footer_h, 1.0, t.divider);
        let foot = if self.clips.len() == 1 { "1 clip".into() } else { format!("{} clips", self.clips.len()) };
        surf.draw_text(&foot, rect(14.0, h - footer_h, list_w - 28.0, footer_h), FontKind::Regular, 11.5, t.text_tertiary, HAlign::Left, VAlign::Center, false);

        // 6. Optional Split Preview Pane (Formatted/Raw, Smart Auto-Decoders, QR, 2-Clip Diff, Image)
        if self.preview_open && w > 580.0 {
            let pv_r = rect(list_w, 42.0, w - list_w, (h - 42.0).max(100.0));
            surf.draw_line(list_w, 42.0, list_w, h - 10.0, 1.0, t.divider);
            self.paint_preview_pane(&mut surf, pv_r);
        }

        // 7. Rich Hover Tooltip Overlay (non-activating, displays full preview + date/time + source app)
        if self.show_hover_tooltip {
            if let Some(cid) = self.hover_clip_id {
                self.paint_hover_tooltip(&mut surf, cid);
            }
        }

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

    fn paint_symbols_view(&mut self, surf: &mut D2dSurface, vp: D2D_RECT_F) {
        let t = self.theme;
        let mut cx = vp.left + 12.0;
        let cy = vp.top + 4.0;
        for &(cat, lbl) in &[("punct", "Punct"), ("arrows", "Arrows"), ("math", "Math"), ("currency", "Currency"), ("emoji", "Emoji")] {
            let bw = lbl.len() as f32 * 7.0 + 18.0;
            let br = rect(cx, cy, bw, 24.0);
            let act = self.active_symbol_cat == cat;
            surf.fill_rounded_rect(br, 12.0, if act { t.accent } else { t.surface_subtle });
            surf.draw_text(lbl, br, FontKind::SemiBold, 11.0, if act { t.text_on_accent } else { t.text_secondary }, HAlign::Center, VAlign::Center, false);
            self.hits.push(HitRect { r: br, hit: Hit::SymbolCat(cat) });
            cx += bw + 6.0;
        }
        let cell = 42.0;
        let gap = 6.0;
        let cols = (((vp.right - vp.left - 24.0) / (cell + gap)).floor() as usize).max(4);
        for (idx, sym) in symbol_catalog().iter().filter(|e| e.category == self.active_symbol_cat).enumerate() {
            let col = idx % cols;
            let row = idx / cols;
            let x = vp.left + 12.0 + col as f32 * (cell + gap);
            let y = vp.top + 38.0 + row as f32 * (cell + gap);
            let sr = rect(x, y, cell, cell);
            let hov = pt_in_rect(self.hover_pt.0, self.hover_pt.1, sr);
            surf.fill_rounded_rect(sr, 8.0, if hov { t.surface_card_hover } else { t.surface_card });
            surf.stroke_rounded_rect(sr, 8.0, 1.0, t.border_card);
            surf.draw_text(sym.symbol, sr, FontKind::Regular, 18.0, t.text_primary, HAlign::Center, VAlign::Center, false);
            self.hits.push(HitRect { r: sr, hit: Hit::SymbolItem(sym.symbol.to_string()) });
        }
    }

    fn paint_clip_list(&mut self, surf: &mut D2dSurface, vp: D2D_RECT_F, s: &AppSettings) {
        let t = self.theme;
        let ultra = s.card_density == CardDensity::UltraCompact;
        let card_h: f32 = match s.card_density {
            CardDensity::UltraCompact => 36.0,
            CardDensity::Compact => 56.0,
            CardDensity::Comfortable => 68.0,
            CardDensity::Cozy => 80.0,
        };
        let header_h = 26.0;
        let card_gap = if ultra { 4.0 } else { 6.0 };
        let now = now_epoch();

        let mut y = vp.top + 4.0 - self.scroll_y;
        let start_y = y;

        for row_idx in 0..self.rows.len() {
            match &self.rows[row_idx] {
                ListRow::Header(label) => {
                    if y + header_h >= vp.top && y <= vp.bottom {
                        surf.draw_text(label, rect(16.0, y, vp.right - 32.0, header_h), FontKind::SemiBold, 11.0, t.text_tertiary, HAlign::Left, VAlign::Center, false);
                        surf.draw_line(86.0, y + header_h * 0.5, vp.right - 16.0, y + header_h * 0.5, 1.0, t.divider);
                    }
                    y += header_h;
                }
                ListRow::Clip(index, quick_num) => {
                    let clip = self.clips[*index].clone();
                    let quick_num = *quick_num;
                    if y + card_h >= vp.top && y <= vp.bottom {
                        let cr = rect(12.0, y, vp.right - 26.0, card_h);
                        let selected = Some(clip.id) == self.selected_id || self.multi_selected.contains(&clip.id);
                        let hovered = pt_in_rect(self.hover_pt.0, self.hover_pt.1, cr);

                        let base_bg = if selected {
                            t.surface_card_selected
                        } else if hovered {
                            t.surface_card_hover
                        } else {
                            t.surface_card
                        };
                        surf.fill_rounded_rect(cr, 8.0, base_bg);
                        if s.tint_color_tag_cards {
                            if let Some(tint) = t.color_tag_tint(&clip.color_tag) {
                                surf.fill_rounded_rect(cr, 8.0, tint);
                            }
                        }
                        surf.stroke_rounded_rect(cr, 8.0, 1.0, if selected { t.accent.with_alpha(0.35) } else { t.border_card });

                        // Single very thin crisp selection accent line (matches user's exact preference!)
                        if selected {
                            let bar_h = (card_h - 14.0).max(16.0);
                            surf.fill_rounded_rect(rect(cr.left + 2.5, cr.top + (card_h - bar_h) * 0.5, 2.5, bar_h), 1.25, t.accent);
                        }

                        // Left icon / thumbnail / color swatch
                        let icon_sz = if ultra { 22.0 } else { 36.0 };
                        let ir = rect(cr.left + 12.0, cr.top + (card_h - icon_sz) * 0.5, icon_sz, icon_sz);
                        if clip.kind == ClipKind::Color && clip.has_color {
                            surf.fill_rounded_rect(ir, 6.0, Rgba::from_u8(clip.color_r, clip.color_g, clip.color_b, 1.0));
                            surf.stroke_rounded_rect(ir, 6.0, 1.0, t.border_card);
                        } else if clip.kind == ClipKind::Image && s.show_thumbnails {
                            if !surf.has_bitmap(clip.id) {
                                if let Some((raw, is_dib)) = self.ctrl.db.get_clip_primary_image(clip.id) {
                                    if let Some(thumb) = make_thumbnail_rgba(&raw, is_dib, 96, 96) {
                                        surf.upload_rgba_bitmap(clip.id, thumb.width(), thumb.height(), thumb.as_raw());
                                    }
                                }
                            }
                            surf.fill_rounded_rect(ir, 6.0, t.surface_subtle);
                            surf.draw_bitmap(clip.id, ir, 6.0);
                        } else {
                            surf.fill_rounded_rect(ir, 6.0, t.surface_subtle);
                            let glyph = match clip.kind {
                                ClipKind::Group => "\u{E8B7}",
                                ClipKind::Files => "\u{E838}",
                                ClipKind::Link => "\u{E71B}",
                                ClipKind::Code => "\u{E943}",
                                ClipKind::Image => "\u{EB9F}",
                                _ => "\u{E8C8}",
                            };
                            surf.draw_text(glyph, ir, FontKind::Icon, if ultra { 12.0 } else { 15.0 }, t.accent, HAlign::Center, VAlign::Center, false);
                        }

                        // Right metadata column (time + quick number + pin/lock/burn icons)
                        let right_w = 54.0;
                        let rel = format_relative_time(clip.created_epoch, now);
                        surf.draw_text(&rel, rect(cr.right - right_w - 8.0, cr.top + if ultra { 0.0 } else { 8.0 }, right_w, if ultra { card_h } else { 16.0 }), FontKind::Regular, 10.5, t.text_tertiary, HAlign::Right, VAlign::Center, false);
                        if !ultra && s.show_quick_numbers {
                            if let Some(qn) = quick_num {
                                let qr = rect(cr.right - 28.0, cr.bottom - 26.0, 20.0, 18.0);
                                surf.fill_rounded_rect(qr, 5.0, t.surface_subtle);
                                surf.draw_text(&format!("{}", qn), qr, FontKind::SemiBold, 10.0, t.text_tertiary, HAlign::Center, VAlign::Center, false);
                            }
                        }

                        // Title + metadata subline
                        let tx = ir.right + 10.0;
                        let tw = (cr.right - right_w - 14.0 - tx).max(60.0);
                        let clean_title = clip.title.replace('\n', " ");
                        if ultra {
                            surf.draw_text(&clean_title, rect(tx, cr.top, tw, card_h), FontKind::Regular, s.font_size as f32, t.text_primary, HAlign::Left, VAlign::Center, false);
                        } else {
                            surf.draw_text(&clean_title, rect(tx, cr.top + 8.0, tw, card_h - 32.0), FontKind::Regular, s.font_size as f32, t.text_primary, HAlign::Left, VAlign::Top, true);
                            let mut meta_parts: Vec<String> = Vec::new();
                            if clip.is_pinned { meta_parts.push("📌".into()); }
                            if clip.is_locked { meta_parts.push("🔒".into()); }
                            if clip.burn_after_paste { meta_parts.push("🔥".into()); }
                            let kind_str = match clip.kind {
                                ClipKind::Image => format!("{}×{}", clip.image_width, clip.image_height),
                                ClipKind::Files => "Files".into(),
                                ClipKind::Link => "Link".into(),
                                ClipKind::Code => "Code".into(),
                                ClipKind::Color => "Color".into(),
                                ClipKind::Group => "Group".into(),
                                _ => "Text".into(),
                            };
                            meta_parts.push(kind_str);
                            meta_parts.push(format_bytes_pretty(clip.total_bytes));
                            if !clip.source_app.is_empty() {
                                meta_parts.push(friendly_app_name(&clip.source_app));
                            }
                            let sub = meta_parts.join(" · ");
                            surf.draw_text(&sub, rect(tx, cr.bottom - 22.0, tw, 16.0), FontKind::Regular, 11.0, t.text_secondary, HAlign::Left, VAlign::Center, false);
                        }

                        self.hits.push(HitRect { r: cr, hit: Hit::ClipRow(clip.id) });
                    }
                    y += card_h + card_gap;
                }
            }
        }

        if self.clips.is_empty() {
            surf.draw_text("No matching clips", vp, FontKind::SemiBold, 14.0, t.text_tertiary, HAlign::Center, VAlign::Center, false);
        }

        self.content_h = (y - start_y + 12.0).max(vp.bottom - vp.top);
        let max_scroll = (self.content_h - (vp.bottom - vp.top)).max(0.0);
        if self.scroll_y > max_scroll {
            self.scroll_y = max_scroll;
        }
        // Apple-thin auto-styled overlay scrollbar (4px)
        if max_scroll > 2.0 {
            let track_h = vp.bottom - vp.top - 12.0;
            let thumb_h = ((vp.bottom - vp.top) / self.content_h * track_h).clamp(24.0, track_h);
            let thumb_y = vp.top + 6.0 + (self.scroll_y / max_scroll) * (track_h - thumb_h);
            surf.fill_rounded_rect(rect(vp.right - 6.0, thumb_y, 3.5, thumb_h), 1.75, t.scrollbar_thumb);
        }
    }

    fn paint_preview_pane(&mut self, surf: &mut D2dSurface, pv: D2D_RECT_F) {
        let t = self.theme;
        let pad = 14.0;
        let x = pv.left + pad;
        let w = (pv.right - pv.left - pad * 2.0).max(120.0);
        let mut y = pv.top + 8.0;

        // 2-Clip Diff View if active
        if let Some(diff) = self.preview_diff.clone() {
            surf.draw_text("2-Clip Diff Comparison", rect(x, y, w - 64.0, 24.0), FontKind::SemiBold, 14.0, t.text_primary, HAlign::Left, VAlign::Center, false);
            let close_r = rect(x + w - 58.0, y, 58.0, 24.0);
            surf.fill_rounded_rect(close_r, 6.0, t.surface_subtle);
            surf.draw_text("Close", close_r, FontKind::Regular, 11.5, t.text_secondary, HAlign::Center, VAlign::Center, false);
            self.hits.push(HitRect { r: close_r, hit: Hit::PreviewBtn("close_diff") });
            y += 32.0;

            let body_vp = rect(x, y, w, (pv.bottom - y - 12.0).max(60.0));
            surf.push_clip(body_vp);
            let mut dy = y - self.preview_scroll_y;
            for dl in &diff {
                let lr = rect(x, dy, w, 19.0);
                let (bg, prefix, fg) = match dl.kind {
                    DiffLineKind::Added => (t.success.with_alpha(0.16), "+ ", t.success),
                    DiffLineKind::Removed => (t.danger.with_alpha(0.16), "- ", t.danger),
                    DiffLineKind::Same => (Rgba::new(0.0, 0.0, 0.0, 0.0), "  ", t.text_secondary),
                };
                if bg.a > 0.01 { surf.fill_rounded_rect(lr, 3.0, bg); }
                surf.draw_text(&format!("{}{}", prefix, dl.text), lr, FontKind::Mono, 11.5, fg, HAlign::Left, VAlign::Center, false);
                dy += 20.0;
            }
            surf.pop_clip();
            return;
        }

        let Some(clip) = self.selected_clip() else {
            surf.draw_text("Select a clip to preview", pv, FontKind::Regular, 13.0, t.text_tertiary, HAlign::Center, VAlign::Center, false);
            return;
        };

        // Preview header + quick toggle buttons
        let hdr_title = if clip.kind == ClipKind::Image { format!("Image {} × {}", clip.image_width, clip.image_height) } else { "Preview".into() };
        surf.draw_text(&hdr_title, rect(x, y, w - 130.0, 26.0), FontKind::SemiBold, 14.0, t.text_primary, HAlign::Left, VAlign::Center, false);

        if clip.kind != ClipKind::Image {
            let qr_btn = rect(x + w - 42.0, y, 42.0, 24.0);
            surf.fill_rounded_rect(qr_btn, 6.0, if self.preview_qr_on { t.accent } else { t.surface_subtle });
            surf.draw_text("QR", qr_btn, FontKind::SemiBold, 11.0, if self.preview_qr_on { t.text_on_accent } else { t.text_secondary }, HAlign::Center, VAlign::Center, false);
            self.hits.push(HitRect { r: qr_btn, hit: Hit::PreviewBtn("qr") });

            let fmt_btn = rect(x + w - 114.0, y, 66.0, 24.0);
            surf.fill_rounded_rect(fmt_btn, 6.0, t.surface_subtle);
            surf.draw_text(if self.preview_formatted { "Formatted" } else { "Raw" }, fmt_btn, FontKind::Regular, 11.0, t.text_secondary, HAlign::Center, VAlign::Center, false);
            self.hits.push(HitRect { r: fmt_btn, hit: Hit::PreviewBtn("toggle_fmt") });
        }
        y += 32.0;

        let actions_h = 46.0;
        let meta_h = 38.0;
        let body_bottom = pv.bottom - actions_h - meta_h - 8.0;

        // Body content (QR / Image / Smart Auto-Decoder + Formatted or Raw Text)
        if clip.kind == ClipKind::Image {
            let key = -clip.id - 10_000;
            if !surf.has_bitmap(key) {
                if let Some((raw, is_dib)) = self.ctrl.db.get_clip_primary_image(clip.id) {
                    if let Some(img) = make_thumbnail_rgba(&raw, is_dib, 600, 420) {
                        surf.upload_rgba_bitmap(key, img.width(), img.height(), img.as_raw());
                    }
                }
            }
            let img_r = rect(x, y, w, (body_bottom - y).max(80.0));
            surf.fill_rounded_rect(img_r, 8.0, t.surface_card);
            surf.draw_bitmap(key, rect(img_r.left + 8.0, img_r.top + 8.0, (w - 16.0).max(40.0), (img_r.bottom - img_r.top - 16.0).max(40.0)), 6.0);
        } else {
            let full = self.get_cached_plain_text(clip.id);
            if self.preview_qr_on {
                let qr_key = -999_000 - clip.id;
                if self.preview_qr_clip_id != Some(clip.id) || !surf.has_bitmap(qr_key) {
                    if let Some((qw, qh, qpng)) = generate_qr_png(&full, 6) {
                        if let Ok(im) = image::load_from_memory(&qpng) {
                            let rgba = im.to_rgba8();
                            surf.upload_rgba_bitmap(qr_key, qw, qh, rgba.as_raw());
                            self.preview_qr_clip_id = Some(clip.id);
                        }
                    }
                }
                let qdim = w.min(body_bottom - y - 16.0).clamp(120.0, 260.0);
                let qr_box = rect(x + (w - qdim) * 0.5, y + 8.0, qdim, qdim);
                surf.fill_rounded_rect(qr_box, 10.0, Rgba::new(1.0, 1.0, 1.0, 1.0));
                surf.draw_bitmap(qr_key, qr_box, 8.0);
            } else {
                // Smart Auto-Decoder banner (JWT / Unix Timestamp / JSON / Base64)
                if let Some(dec) = try_smart_decode(&full) {
                    let dr = rect(x, y, w, 46.0);
                    surf.fill_rounded_rect(dr, 8.0, t.accent_subtle);
                    surf.stroke_rounded_rect(dr, 8.0, 1.0, t.accent.with_alpha(0.4));
                    surf.draw_text(&dec.badge_label, rect(dr.left + 10.0, dr.top + 5.0, w - 104.0, 16.0), FontKind::SemiBold, 11.5, t.accent, HAlign::Left, VAlign::Center, false);
                    surf.draw_text(&dec.summary, rect(dr.left + 10.0, dr.top + 22.0, w - 104.0, 18.0), FontKind::Regular, 11.0, t.text_primary, HAlign::Left, VAlign::Center, false);
                    let cb = rect(dr.right - 88.0, dr.top + 10.0, 80.0, 26.0);
                    surf.fill_rounded_rect(cb, 6.0, t.accent);
                    surf.draw_text("Copy Decoded", cb, FontKind::SemiBold, 10.5, t.text_on_accent, HAlign::Center, VAlign::Center, false);
                    self.hits.push(HitRect { r: cb, hit: Hit::PreviewBtn("copy_decoded") });
                    y += 54.0;
                }

                let text_vp = rect(x, y, w, (body_bottom - y).max(60.0));
                surf.fill_rounded_rect(text_vp, 8.0, t.surface_card);
                surf.stroke_rounded_rect(text_vp, 8.0, 1.0, t.border_card);
                surf.push_clip(rect(text_vp.left + 8.0, text_vp.top + 8.0, (w - 16.0).max(20.0), (text_vp.bottom - text_vp.top - 16.0).max(20.0)));

                if self.preview_formatted && clip.kind != ClipKind::Code {
                    let blocks = parse_formatted_preview(&full);
                    let mut by = text_vp.top + 10.0 - self.preview_scroll_y;
                    for blk in blocks.iter().take(40) {
                        let (fk, sz, col, indent) = match blk.kind {
                            FormattedBlockKind::Heading1 => (FontKind::Bold, 16.0, t.text_primary, 0.0),
                            FormattedBlockKind::Heading2 => (FontKind::SemiBold, 14.0, t.text_primary, 0.0),
                            FormattedBlockKind::Bullet => (FontKind::Regular, 12.5, t.text_primary, 12.0),
                            FormattedBlockKind::Code => (FontKind::Mono, 11.5, t.accent, 6.0),
                            FormattedBlockKind::Quote => (FontKind::Regular, 12.0, t.text_secondary, 10.0),
                            FormattedBlockKind::Paragraph => (FontKind::Regular, 12.5, t.text_primary, 0.0),
                        };
                        let shown = if blk.kind == FormattedBlockKind::Bullet { format!("• {}", blk.text) } else { blk.text.clone() };
                        let est_lines = ((shown.len() as f32 * (sz * 0.56)) / (w - 24.0 - indent).max(60.0)).ceil().max(1.0);
                        let bh = est_lines * (sz + 5.0) + 4.0;
                        surf.draw_text(&shown, rect(text_vp.left + 10.0 + indent, by, w - 20.0 - indent, bh), fk, sz, col, HAlign::Left, VAlign::Top, true);
                        by += bh + 4.0;
                    }
                } else {
                    let fk = if clip.kind == ClipKind::Code { FontKind::Mono } else { FontKind::Regular };
                    surf.draw_text(&full, rect(text_vp.left + 10.0, text_vp.top + 10.0 - self.preview_scroll_y, w - 20.0, 2400.0), fk, 12.0, t.text_primary, HAlign::Left, VAlign::Top, true);
                }
                surf.pop_clip();
            }
        }

        // Metadata bar (Date & Time · Source App · Size)
        let my = body_bottom + 6.0;
        let (yr, mo, dy, hh, mm, _) = ditto_core::transforms::epoch_to_utc_ymd_hms(clip.created_epoch);
        let app_disp = if clip.source_app.is_empty() { "Unknown".into() } else { friendly_app_name(&clip.source_app) };
        let meta_str = format!("{:04}-{:02}-{:02} {:02}:{:02} UTC  ·  {}  ·  {}", yr, mo, dy, hh, mm, app_disp, format_bytes_pretty(clip.total_bytes));
        surf.draw_text(&meta_str, rect(x, my, w, 28.0), FontKind::Regular, 11.0, t.text_secondary, HAlign::Left, VAlign::Center, false);

        // Action Buttons bar
        let ay = pv.bottom - actions_h + 4.0;
        let mut abx = x;
        let btns: Vec<(&str, &'static str, bool)> = if clip.kind == ClipKind::Image {
            vec![("Paste", "paste", true), ("OCR", "ocr", false), ("Rotate 90°", "rotate", false), ("Blur", "blur", false), ("Save PNG", "save_png", false)]
        } else {
            vec![("Paste", "paste", true), ("Plain", "plain", false), ("Smart Paste", "smart_paste", false), ("Edit", "edit", false), ("Pin", "pin", false), ("Delete", "delete", false)]
        };
        for (lbl, key, acc) in btns {
            let bw = (lbl.len() as f32 * 6.8 + 18.0).max(46.0);
            if abx + bw > x + w + 2.0 { break; }
            let br = rect(abx, ay, bw, 30.0);
            let hov = pt_in_rect(self.hover_pt.0, self.hover_pt.1, br);
            let bg = if acc { if hov { t.accent_hover } else { t.accent } } else if hov { t.surface_card_hover } else { t.surface_subtle };
            surf.fill_rounded_rect(br, 6.0, bg);
            surf.draw_text(lbl, br, FontKind::SemiBold, 11.5, if acc { t.text_on_accent } else { t.text_primary }, HAlign::Center, VAlign::Center, false);
            self.hits.push(HitRect { r: br, hit: Hit::PreviewBtn(key) });
            abx += bw + 6.0;
        }
    }

    fn paint_hover_tooltip(&mut self, surf: &mut D2dSurface, clip_id: i64) {
        let Some(clip) = self.clips.iter().find(|c| c.id == clip_id).cloned() else { return; };
        let t = self.theme;
        let tw = 310.0f32.min(self.width - 28.0);
        let th = 126.0;
        let tx = (self.hover_pt.0 + 14.0).clamp(12.0, (self.width - tw - 12.0).max(12.0));
        let ty = if self.hover_pt.1 + th + 20.0 < self.height {
            self.hover_pt.1 + 16.0
        } else {
            (self.hover_pt.1 - th - 12.0).max(46.0)
        };
        let tr = rect(tx, ty, tw, th);
        surf.fill_rounded_rect(tr, 8.0, t.surface_elevated);
        surf.stroke_rounded_rect(tr, 8.0, 1.0, t.accent.with_alpha(0.45));

        let body = if clip.kind == ClipKind::Image {
            format!("Image ({} × {} px)\n{}", clip.image_width, clip.image_height, if clip.ocr_text.is_empty() { "Right-click → Copy Text (OCR)" } else { &clip.ocr_text })
        } else {
            let full = self.get_cached_plain_text(clip.id);
            full.chars().take(280).collect()
        };
        surf.draw_text(&body, rect(tr.left + 12.0, tr.top + 10.0, tw - 24.0, 74.0), FontKind::Regular, 11.5, t.text_primary, HAlign::Left, VAlign::Top, true);
        surf.draw_line(tr.left + 10.0, tr.bottom - 30.0, tr.right - 10.0, tr.bottom - 30.0, 1.0, t.divider);
        let (yr, mo, dy, hh, mm, _) = ditto_core::transforms::epoch_to_utc_ymd_hms(clip.created_epoch);
        let app = if clip.source_app.is_empty() { "Unknown".into() } else { friendly_app_name(&clip.source_app) };
        let meta = format!("{:04}-{:02}-{:02} {:02}:{:02}  ·  {}  ·  {}", yr, mo, dy, hh, mm, app, format_bytes_pretty(clip.total_bytes));
        surf.draw_text(&meta, rect(tr.left + 12.0, tr.bottom - 26.0, tw - 24.0, 20.0), FontKind::Regular, 10.5, t.text_secondary, HAlign::Left, VAlign::Center, false);
    }

    // =========================================================================
    // Actions, Mouse Clicks, Context Menu, Offline AI & Contextual Paste
    // =========================================================================

    fn execute_paste(&mut self, clip_id: i64, transform: PasteTransform) {
        let Some(meta) = self.ctrl.find_meta(clip_id) else {
            return;
        };
        if meta.is_group {
            self.active_group_id = meta.id;
            self.active_group_name = meta.title;
            self.active_filter = FilterMode::All;
            self.refresh_list();
            return;
        }

        // Check for interactive {{input:Label}} snippet prompts
        if !matches!(
            transform,
            PasteTransform::CopyImageAsFile | PasteTransform::CopyImageAsBase64
        ) {
            let raw = self.ctrl.db.get_clip_plain_text(clip_id);
            let prompts = find_interactive_prompts(&raw);
            if !prompts.is_empty() {
                self.dialog_open = true;
                self.enter_search_focus();
                let ticket = self.lifetime.ticket();
                self.defer_modal(
                    move |hwnd, dark| {
                        let mut vals = Vec::new();
                        for p in prompts {
                            if ticket.strong_count() == 0 {
                                return None;
                            }
                            let res = show_text_modal(
                                hwnd,
                                dark,
                                "Fill Snippet Field",
                                Some(&p),
                                "",
                                None,
                                "",
                                None,
                                "",
                                "Continue",
                                None,
                            );
                            if res.action != DialogAction::Primary {
                                return None;
                            }
                            vals.push((p, res.field1));
                        }
                        Some(apply_interactive_prompts(&raw, &vals))
                    },
                    move |st, filled| {
                        st.exit_search_focus(false);
                        if let Some(text) = filled {
                            st.finish_interactive_paste(clip_id, &text);
                        }
                    },
                );
                return;
            }
        }

        self.paste_without_prompt(clip_id, transform);
    }

    fn finish_interactive_paste(&mut self, clip_id: i64, filled: &str) {
        if self.ctrl.find_meta(clip_id).is_none() {
            return;
        }
        let (auto_p, pinned) = {
            let sm = self.ctrl.settings.lock().unwrap();
            (
                sm.settings().auto_paste_on_select,
                sm.settings().keep_open_pinned,
            )
        };
        let (ok, elev) = self.ctrl.paste_plain_text_directly(filled, auto_p);
        if !ok {
            self.show_toast(
                "Paste failed. Check the target window and try again.",
                false,
            );
            return;
        }
        if elev {
            self.show_toast(
                "Target app is Administrator — enable Elevated Mode in Settings.",
                false,
            );
        }
        if let Some(meta) = self.ctrl.find_meta(clip_id) {
            if meta.burn_after_paste && !meta.is_locked {
                self.ctrl.db.delete_clip(clip_id, true);
                self.ctrl.reload_index();
                self.refresh_list();
            }
        }
        if !pinned {
            self.hide();
        }
    }

    fn paste_without_prompt(&mut self, clip_id: i64, transform: PasteTransform) {
        picker_keyboard::uninstall(&mut self.picker_keyboard_hook);
        self.exit_search_focus(false);
        let (auto_p, pinned) = {
            let sm = self.ctrl.settings.lock().unwrap();
            (
                sm.settings().auto_paste_on_select,
                sm.settings().keep_open_pinned,
            )
        };
        let (ok, elev) = self.ctrl.paste_clip(clip_id, transform, auto_p);
        if !ok {
            self.show_toast(
                "Paste failed. Check the target window and try again.",
                false,
            );
            return;
        }
        if elev {
            self.show_toast(
                "Target app is Administrator — enable Elevated Mode in Settings.",
                false,
            );
        }
        if !pinned {
            self.hide();
        } else {
            self.refresh_list();
        }
    }

    fn execute_mouse_action(&mut self, action: MouseClickAction, clip_id: i64) {
        match action {
            MouseClickAction::SelectOnly => {
                self.selected_id = Some(clip_id);
                self.preview_diff = None;
                self.invalidate();
            }
            MouseClickAction::SelectAndPreview => {
                self.selected_id = Some(clip_id);
                self.preview_diff = None;
                if !self.preview_open {
                    self.toggle_preview_pane();
                } else {
                    self.invalidate();
                }
            }
            MouseClickAction::PasteDefault => self.execute_paste(clip_id, PasteTransform::Default),
            MouseClickAction::PastePlainText => self.execute_paste(clip_id, PasteTransform::PlainText),
            MouseClickAction::EditClip => self.open_edit_clip_dialog(clip_id),
            MouseClickAction::TogglePin => {
                self.ctrl.db.toggle_pin(clip_id);
                self.ctrl.reload_index();
                self.refresh_list();
            }
            MouseClickAction::AddToQueue => {
                self.ctrl.enqueue_clip(clip_id);
                self.show_toast("Added clip to Sequential Paste Queue.", false);
            }
            MouseClickAction::DeleteClip => {
                if self.ctrl.delete_clip_with_undo(clip_id).is_some() {
                    self.refresh_list();
                    self.show_toast("Clip deleted.", true);
                } else {
                    self.show_toast("Locked clip cannot be deleted — unlock first.", false);
                }
            }
            MouseClickAction::None => {}
        }
    }

    fn run_ai_action_async(&mut self, clip_id: i64, action: AiActionKind) {
        let Some(meta) = self.ctrl.find_meta(clip_id) else { return; };
        let title = LocalAiManager::format_action_name(action).to_string();
        if action != AiActionKind::RedactPii {
            self.show_toast(format!("Offline AI · {} running locally in RAM…", title), false);
        }
        let ctrl = self.ctrl.clone();
        let pending = self.pending_ai.clone();
        let hwnd_raw = self.hwnd.0 as isize;
        std::thread::spawn(move || {
            let plain = ctrl.db.get_clip_plain_text(clip_id);
            let res = ctrl.ai.run_ai_action(action, &meta, &plain);
            pending.lock().unwrap().push_back(PendingAiOutcome {
                title,
                backend: res.backend_used,
                output_text: res.output_text,
                blocked_by_privacy: res.blocked_by_privacy,
                error_message: res.error_message,
                direct_paste: false,
            });
            unsafe { let _ = PostMessageW(HWND(hwnd_raw as *mut _), WM_APP_AI_RESULT, WPARAM(0), LPARAM(0)); }
        });
    }

    fn run_contextual_paste_async(&mut self, clip_id: i64) {
        let Some(meta) = self.ctrl.find_meta(clip_id) else { return; };
        if meta.is_group || meta.kind == ClipKind::Image || meta.kind == ClipKind::Files {
            return;
        }
        let target_hwnd = tray_hotkey::resolve_paste_target_window();
        let target_ctx = LocalAiManager::detect_target_context_for_window(target_hwnd);
        let preview_first = self.ctrl.settings.lock().unwrap().settings().preview_before_smart_paste;
        self.show_toast(format!("Smart Paste · Adapting for {} ({})…", target_ctx.friendly_app_name, target_ctx.profile_label), false);

        let ctrl = self.ctrl.clone();
        let pending = self.pending_ai.clone();
        let hwnd_raw = self.hwnd.0 as isize;
        std::thread::spawn(move || {
            let plain = ctrl.db.get_clip_plain_text(clip_id);
            let res = ctrl.ai.run_contextual_paste(&meta, &plain, &target_ctx);
            pending.lock().unwrap().push_back(PendingAiOutcome {
                title: format!("Smart Paste · {}", target_ctx.friendly_app_name),
                backend: format!("{} · {}", res.backend_used, target_ctx.profile_label),
                output_text: res.output_text,
                blocked_by_privacy: res.blocked_by_privacy,
                error_message: res.error_message,
                direct_paste: !preview_first,
            });
            unsafe { let _ = PostMessageW(HWND(hwnd_raw as *mut _), WM_APP_AI_RESULT, WPARAM(0), LPARAM(0)); }
        });
    }

    fn handle_ai_outcome(&mut self) {
        let outcome = self.pending_ai.lock().unwrap().pop_front();
        let Some(o) = outcome else { return; };
        if !o.error_message.is_empty() && o.output_text.is_empty() {
            self.show_toast(
                if o.blocked_by_privacy { format!("Privacy Guardrail: {}", o.error_message) } else { o.error_message },
                false,
            );
            return;
        }
        if o.direct_paste {
            self.exit_search_focus(false);
            let (auto_p, pinned) = {
                let sm = self.ctrl.settings.lock().unwrap();
                (sm.settings().auto_paste_on_select, sm.settings().keep_open_pinned)
            };
            self.ctrl.paste_plain_text_directly(&o.output_text, auto_p);
            if !pinned { self.hide(); }
            return;
        }

        self.dialog_open = true;
        self.enter_search_focus();
        self.defer_modal(move |hwnd, dark| show_text_modal(
            hwnd,
            dark,
            &format!("Offline AI · {}", o.title),
            None,
            "",
            None,
            "",
            Some(&format!("100% Offline · {} · RAM only", o.backend)),
            &o.output_text,
            "Paste",
            Some("Copy"),
        ), Self::finish_ai_preview);
    }

    fn finish_ai_preview(&mut self, res: crate::dialogs::TextDialogResult) {
        self.exit_search_focus(res.action == DialogAction::Cancelled);

        if res.action == DialogAction::Primary && !res.body.is_empty() {
            let (auto_p, pinned) = {
                let sm = self.ctrl.settings.lock().unwrap();
                (
                    sm.settings().auto_paste_on_select,
                    sm.settings().keep_open_pinned,
                )
            };
            self.ctrl.paste_plain_text_directly(&res.body, auto_p);
            if !pinned {
                self.hide();
            }
        } else if res.action == DialogAction::Secondary && !res.body.is_empty() {
            self.ctrl.clipboard.set_clipboard_plain_text(&res.body);
            self.show_toast("Copied Offline AI result to clipboard.", false);
        }
    }

    fn open_edit_clip_dialog(&mut self, clip_id: i64) {
        let Some(meta) = self.ctrl.find_meta(clip_id) else { return; };
        let body = self.ctrl.db.get_clip_plain_text(clip_id);
        self.dialog_open = true;
        self.enter_search_focus();
        self.defer_modal(move |hwnd, dark| show_text_modal(
            hwnd,
            dark,
            "Edit Clip",
            Some("Title"),
            &meta.title,
            Some("Quick-Paste Alias (optional)"),
            &meta.quick_paste_text,
            Some("Clip Content"),
            &body,
            "Save",
            None,
        ), move |st, res| st.finish_edit_clip(clip_id, res));
    }

    fn finish_edit_clip(&mut self, clip_id: i64, res: crate::dialogs::TextDialogResult) {
        self.exit_search_focus(true);
        if res.action == DialogAction::Primary {
            self.ctrl
                .db
                .update_clip_text(clip_id, &res.field1, &res.body, &res.field2);
            self.preview_text_cache = (-1, String::new());
            self.ctrl.reload_index();
            self.refresh_list();
            self.show_toast("Clip updated.", false);
        }
    }

    fn open_new_snippet_dialog(&mut self) {
        self.dialog_open = true;
        self.enter_search_focus();
        self.defer_modal(|hwnd, dark| show_text_modal(
            hwnd,
            dark,
            "New Snippet / Template",
            Some("Title"),
            "",
            Some("Quick-Paste Alias (optional, e.g. ;sig)"),
            "",
            Some("Body (supports {{date}}, {{uuid}}, {{input:Name}})"),
            "",
            "Save Snippet",
            None,
        ), Self::finish_new_snippet);
    }

    fn finish_new_snippet(&mut self, res: crate::dialogs::TextDialogResult) {
        self.exit_search_focus(true);
        if res.action == DialogAction::Primary && !res.body.trim().is_empty() {
            self.ctrl
                .db
                .insert_manual_snippet(&res.field1, &res.body, &res.field2, "blue");
            self.ctrl.reload_index();
            self.refresh_list();
            self.show_toast("Snippet saved and pinned.", false);
        }
    }

    fn open_new_group_dialog(&mut self) {
        self.dialog_open = true;
        self.enter_search_focus();
        self.defer_modal(|hwnd, dark| show_text_modal(
            hwnd, dark, "New Group", Some("Group Name"), "", None, "", None, "", "Create", None,
        ), Self::finish_new_group);
    }

    fn finish_new_group(&mut self, res: crate::dialogs::TextDialogResult) {
        self.exit_search_focus(true);
        if res.action == DialogAction::Primary && !res.field1.trim().is_empty() {
            self.ctrl.db.create_group(&res.field1, -1);
            self.ctrl.reload_index();
            self.refresh_list();
            self.show_toast("Group created.", false);
        }
    }

    fn open_settings(&self, tab: usize) {
        // Drop picker from HWND_TOPMOST while Settings is open so Settings is never obscured.
        unsafe {
            let _ = SetWindowPos(
                self.hwnd,
                HWND_NOTOPMOST,
                0,
                0,
                0,
                0,
                SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE,
            );
        }
        let hwnd_raw = self.hwnd.0 as isize;
        let on_changed = Arc::new(move || unsafe {
            let _ = PostMessageW(HWND(hwnd_raw as *mut _), WM_APP_REFRESH_CLIPS, WPARAM(1), LPARAM(0));
        });
        open_or_focus_settings(self.ctrl.clone(), &self.settings_hwnd_slot, tab, on_changed);
    }

    fn handle_left_click(&mut self, px: f32, py: f32) {
        let hit = self.hits.iter().rev().find(|h| pt_in_rect(px, py, h.r)).map(|h| h.hit.clone());
        let Some(hit) = hit else {
            if self.search_focused { self.exit_search_focus(true); }
            return;
        };

        match hit {
            Hit::SearchBoxArea => {
                self.enter_search_focus();
            }
            Hit::SearchBtn(k) => {
                match k {
                    "clear" => { self.search_text.clear(); self.refresh_list(); }
                    "date" => { self.date_filter_days = match self.date_filter_days { 0 => 1, 1 => 7, 7 => 30, _ => 0 }; self.refresh_list(); }
                    "regex" => { self.regex_mode = !self.regex_mode; if self.regex_mode { self.semantic_mode = false; } self.refresh_list(); }
                    "semantic" => { self.semantic_mode = !self.semantic_mode; if self.semantic_mode { self.regex_mode = false; } self.refresh_list(); }
                    _ => {}
                }
            }
            Hit::Filter(fm) => {
                self.active_filter = fm;
                if matches!(fm, FilterMode::Groups | FilterMode::Symbols) {
                    self.active_group_id = -1;
                    self.active_group_name.clear();
                }
                self.scroll_y = 0.0;
                self.refresh_list();
            }
            Hit::TagFilter(tag) => {
                self.active_color_tag = if self.active_color_tag == tag { String::new() } else { tag.to_string() };
                if self.active_filter == FilterMode::Symbols { self.active_filter = FilterMode::All; }
                self.refresh_list();
            }
            Hit::SymbolCat(cat) => {
                self.active_symbol_cat = cat.to_string();
                self.invalidate();
            }
            Hit::SymbolItem(sym) => {
                self.exit_search_focus(false);
                let (auto_p, pinned) = {
                    let sm = self.ctrl.settings.lock().unwrap();
                    (sm.settings().auto_paste_on_select, sm.settings().keep_open_pinned)
                };
                self.ctrl.paste_plain_text_directly(&sym, auto_p);
                if !pinned { self.hide(); }
            }
            Hit::Toolbar(k) => {
                match k {
                    "queue" => {
                        let next = !self.ctrl.is_queue_mode();
                        self.ctrl.set_queue_mode(next);
                        self.invalidate();
                    }
                    "preview" => self.toggle_preview_pane(),
                    "pin" => {
                        let mut sm = self.ctrl.settings.lock().unwrap();
                        sm.settings_mut().keep_open_pinned = !sm.settings().keep_open_pinned;
                        sm.save();
                        drop(sm);
                        self.sync_outside_click_hook();
                        self.invalidate();
                    }
                    "pause" => {
                        let mut sm = self.ctrl.settings.lock().unwrap();
                        sm.settings_mut().capture_paused = !sm.settings().capture_paused;
                        sm.save();
                        drop(sm);
                        self.invalidate();
                    }
                    "new_snippet" => self.open_new_snippet_dialog(),
                    "new_group" => self.open_new_group_dialog(),
                    "settings" => self.open_settings(0),
                    "close" => self.hide(),
                    "exit_group" => {
                        self.active_group_id = -1;
                        self.active_group_name.clear();
                        self.refresh_list();
                    }
                    _ => {}
                }
            }
            Hit::QueueBtn(k) => match k {
                "paste_next" => {
                    self.ctrl.paste_next_from_queue();
                    if !self.ctrl.settings.lock().unwrap().settings().keep_open_pinned { self.hide(); }
                    else { self.invalidate(); }
                }
                "clear" => { self.ctrl.clear_queue(); self.invalidate(); }
                _ => {}
            },
            Hit::MultiBtn(k) => {
                let ids: Vec<i64> = self.clips.iter().filter(|c| self.multi_selected.contains(&c.id)).map(|c| c.id).collect();
                match k {
                    "diff" if ids.len() == 2 => {
                        let a = self.ctrl.db.get_clip_plain_text(ids[0]);
                        let b = self.ctrl.db.get_clip_plain_text(ids[1]);
                        self.preview_diff = Some(compute_line_diff(&a, &b));
                        self.preview_scroll_y = 0.0;
                        if !self.preview_open { self.toggle_preview_pane(); }
                        self.invalidate();
                    }
                    "join" => {
                        let auto_p = self.ctrl.settings.lock().unwrap().settings().auto_paste_on_select;
                        self.ctrl.paste_multiple_clips(&ids, "newline", "", auto_p);
                        self.multi_selected.clear();
                        if !self.ctrl.settings.lock().unwrap().settings().keep_open_pinned { self.hide(); }
                    }
                    "synth" => {
                        let metas: Vec<ClipMeta> = ids.iter().filter_map(|&id| self.ctrl.find_meta(id)).collect();
                        let texts: Vec<String> = metas.iter().map(|m| self.ctrl.db.get_clip_plain_text(m.id)).collect();
                        self.show_toast("Offline AI · Synthesizing selected clips in RAM…", false);
                        let ctrl = self.ctrl.clone();
                        let pending = self.pending_ai.clone();
                        let hwnd_raw = self.hwnd.0 as isize;
                        std::thread::spawn(move || {
                            let res = ctrl.ai.run_multi_clip_synthesis(&metas, &texts);
                            pending.lock().unwrap().push_back(PendingAiOutcome {
                                title: "Multi-Clip Synthesis".into(),
                                backend: res.backend_used,
                                output_text: res.output_text,
                                blocked_by_privacy: res.blocked_by_privacy,
                                error_message: res.error_message,
                                direct_paste: false,
                            });
                            unsafe { let _ = PostMessageW(HWND(hwnd_raw as *mut _), WM_APP_AI_RESULT, WPARAM(0), LPARAM(0)); }
                        });
                    }
                    "del" => {
                        for id in ids { self.ctrl.delete_clip_with_undo(id); }
                        self.multi_selected.clear();
                        self.refresh_list();
                        self.show_toast("Selected clips deleted.", true);
                    }
                    _ => {}
                }
            }
            Hit::PreviewBtn(k) => {
                if k == "close_diff" { self.preview_diff = None; self.invalidate(); return; }
                if k == "qr" { self.preview_qr_on = !self.preview_qr_on; self.invalidate(); return; }
                if k == "toggle_fmt" { self.preview_formatted = !self.preview_formatted; self.invalidate(); return; }
                let Some(clip) = self.selected_clip() else { return; };
                match k {
                    "paste" => self.execute_paste(clip.id, PasteTransform::Default),
                    "plain" => self.execute_paste(clip.id, PasteTransform::PlainText),
                    "smart_paste" => self.run_contextual_paste_async(clip.id),
                    "edit" => self.open_edit_clip_dialog(clip.id),
                    "pin" => { self.ctrl.db.toggle_pin(clip.id); self.ctrl.reload_index(); self.refresh_list(); }
                    "delete" => self.execute_mouse_action(MouseClickAction::DeleteClip, clip.id),
                    "copy_decoded" => {
                        let full = self.get_cached_plain_text(clip.id);
                        if let Some(dec) = try_smart_decode(&full) {
                            self.ctrl.clipboard.set_clipboard_plain_text(&dec.copy_payload);
                            self.show_toast(format!("Copied {} result.", dec.badge_label), false);
                        }
                    }
                    "ocr" => {
                        let txt = self.ctrl.extract_clip_ocr_text(clip.id);
                        if txt.is_empty() {
                            self.show_toast("No text detected in image.", false);
                        } else {
                            self.ctrl.clipboard.set_clipboard_plain_text(&txt);
                            self.show_toast(format!("OCR extracted {} chars & copied to clipboard.", txt.len()), false);
                        }
                    }
                    "rotate" => {
                        if let Some((raw, is_dib)) = self.ctrl.db.get_clip_primary_image(clip.id) {
                            let png = if is_dib { ditto_core::image_ops::encode_dib_to_png(&raw).map(|(p, _, _)| p).unwrap_or(raw) } else { raw };
                            if let Some((out, nw, nh)) = rotate_90_cw_png(&png) {
                                self.ctrl.db.update_clip_image_png(clip.id, &out, nw, nh);
                                if let Some(s) = self.surface.as_mut() { s.clear_bitmap_cache(); }
                                self.ctrl.reload_index();
                                self.refresh_list();
                                self.show_toast("Rotated image 90° clockwise.", false);
                            }
                        }
                    }
                    "blur" => {
                        if let Some((raw, is_dib)) = self.ctrl.db.get_clip_primary_image(clip.id) {
                            let png = if is_dib { ditto_core::image_ops::encode_dib_to_png(&raw).map(|(p, _, _)| p).unwrap_or(raw) } else { raw };
                            if let Some((out, nw, nh)) = redact_blur_region_png(&png, 0.15, 0.35, 0.85, 0.65) {
                                self.ctrl.db.update_clip_image_png(clip.id, &out, nw, nh);
                                if let Some(s) = self.surface.as_mut() { s.clear_bitmap_cache(); }
                                self.ctrl.reload_index();
                                self.refresh_list();
                                self.show_toast("Applied privacy blur redaction.", false);
                            }
                        }
                    }
                    "save_png" => {
                        if let Some((raw, is_dib)) = self.ctrl.db.get_clip_primary_image(clip.id) {
                            let png = if is_dib { ditto_core::image_ops::encode_dib_to_png(&raw).map(|(p, _, _)| p).unwrap_or(raw) } else { raw };
                            self.save_png(png);
                        }
                    }
                    _ => {}
                }
            }
            Hit::ToastUndo => {
                if self.ctrl.undo_last_delete() {
                    self.toast_text.clear();
                    self.toast_has_undo = false;
                    self.refresh_list();
                }
            }
            Hit::ToastClose => {
                self.toast_text.clear();
                self.toast_has_undo = false;
                self.invalidate();
            }
            Hit::ClipRow(clip_id) => {
                if self.search_focused {
                    self.exit_search_focus(true);
                }
                let ctrl_down = unsafe { (GetAsyncKeyState(VK_CONTROL.0 as i32) as u16 & 0x8000) != 0 };
                if ctrl_down {
                    if !self.multi_selected.remove(&clip_id) {
                        if let Some(prev) = self.selected_id { self.multi_selected.insert(prev); }
                        self.multi_selected.insert(clip_id);
                    }
                    self.selected_id = Some(clip_id);
                    self.invalidate();
                    return;
                }
                self.multi_selected.clear();

                // Deterministic double-click detection (works cleanly even in WS_EX_NOACTIVATE mode!)
                let dbl_ms = unsafe { GetDoubleClickTime().clamp(250, 1000) } as u128;
                if let Some((prev_id, prev_t)) = self.last_click_clip {
                    if prev_id == clip_id && prev_t.elapsed().as_millis() <= dbl_ms {
                        self.last_click_clip = None;
                        let act = self.ctrl.settings.lock().unwrap().settings().double_click_action;
                        self.execute_mouse_action(act, clip_id);
                        return;
                    }
                }
                self.last_click_clip = Some((clip_id, Instant::now()));
                let act = self.ctrl.settings.lock().unwrap().settings().left_click_action;
                self.execute_mouse_action(act, clip_id);
            }
        }
    }

    fn show_clip_context_menu(&mut self, clip_id: i64) {
        let Some(meta) = self.ctrl.find_meta(clip_id) else { return; };
        self.selected_id = Some(clip_id);
        self.invalidate();

        let target_ctx = LocalAiManager::detect_target_context_for_window(tray_hotkey::resolve_paste_target_window());
        unsafe {
            let Ok(menu) = CreatePopupMenu() else { return; };
            let add = |m, id: usize, text: &str| {
                let w = to_wide_null(text);
                let _ = AppendMenuW(m, MF_STRING, id, PCWSTR(w.as_ptr()));
            };
            let sep = |m| { let _ = AppendMenuW(m, MF_SEPARATOR, 0, PCWSTR::null()); };

            add(menu, 1, "Paste\tEnter");
            add(menu, 2, "Paste as Plain Text\tShift+Enter");
            if !meta.is_group && meta.kind != ClipKind::Image && meta.kind != ClipKind::Files {
                add(menu, 3, &format!("Smart Paste for {}\tAlt+Enter", target_ctx.friendly_app_name));
            }
            sep(menu);

            // Offline AI & Privacy Submenu
            if !meta.is_group && meta.kind != ClipKind::Image && meta.kind != ClipKind::Files {
                if let Ok(ai_sub) = CreatePopupMenu() {
                    add(ai_sub, 3, &format!("Smart Paste for {} (Alt+Enter)", target_ctx.friendly_app_name));
                    sep(ai_sub);
                    add(ai_sub, 108, "Redact PII & Secrets (Instant Local)");
                    sep(ai_sub);
                    add(ai_sub, 100, "Fix Grammar");
                    add(ai_sub, 101, "Make Concise");
                    add(ai_sub, 102, "Formal Rewrite");
                    add(ai_sub, 103, "Casual Rewrite");
                    add(ai_sub, 104, "Summarize / TL;DR");
                    add(ai_sub, 105, "Smart Format (Table / JSON / Bullets)");
                    add(ai_sub, 106, "Explain Code / Error");
                    add(ai_sub, 107, "Fix OCR Typos");
                    let lbl = to_wide_null("Offline AI & Privacy");
                    let _ = AppendMenuW(menu, MF_POPUP, ai_sub.0 as usize, PCWSTR(lbl.as_ptr()));
                }
                if let Ok(tx_sub) = CreatePopupMenu() {
                    add(tx_sub, 202, "Trim Whitespace");
                    add(tx_sub, 203, "UPPERCASE");
                    add(tx_sub, 204, "lowercase");
                    add(tx_sub, 206, "Title Case");
                    add(tx_sub, 207, "camelCase");
                    add(tx_sub, 208, "snake_case");
                    add(tx_sub, 205, "Single Line");
                    add(tx_sub, 213, "Pretty JSON");
                    add(tx_sub, 214, "Sort & Deduplicate Lines");
                    add(tx_sub, 217, "Strip URL Tracking Params");
                    add(tx_sub, 218, "Format as Markdown Link");
                    let lbl = to_wide_null("Transform & Paste");
                    let _ = AppendMenuW(menu, MF_POPUP, tx_sub.0 as usize, PCWSTR(lbl.as_ptr()));
                }
            }

            if meta.kind == ClipKind::Image {
                add(menu, 40, "Copy Text from Image (OCR)");
                add(menu, 41, "Rotate Image 90° Clockwise");
                add(menu, 42, "Blur Redact Sensitive Area");
                add(menu, 43, "Save Image as PNG…");
                add(menu, 44, "Copy Image as Base64 Data URI");
                sep(menu);
            }

            if let Ok(tag_sub) = CreatePopupMenu() {
                add(tag_sub, 301, "Blue Tag");
                add(tag_sub, 302, "Green Tag");
                add(tag_sub, 303, "Amber Tag");
                add(tag_sub, 304, "Red Tag");
                add(tag_sub, 305, "Purple Tag");
                sep(tag_sub);
                add(tag_sub, 300, "Clear Color Tag");
                let lbl = to_wide_null("Color Tag");
                let _ = AppendMenuW(menu, MF_POPUP, tag_sub.0 as usize, PCWSTR(lbl.as_ptr()));
            }

            sep(menu);
            add(menu, 10, if meta.is_pinned { "Unpin Clip" } else { "Pin to Top" });
            add(menu, 11, if meta.is_locked { "Unlock Clip" } else { "Lock Clip (Protect from Delete & AI)" });
            add(menu, 12, if meta.burn_after_paste { "Disable Burn-After-Paste" } else { "Burn After Next Paste" });
            add(menu, 13, "Add to Sequential Paste Queue");
            if !meta.is_group && meta.kind != ClipKind::Image {
                add(menu, 14, "Edit Clip…");
            }
            sep(menu);
            add(menu, 15, "Delete Clip");

            let mut pt = POINT::default();
            let _ = GetCursorPos(&mut pt);
            struct OwnedMenu(windows::Win32::UI::WindowsAndMessaging::HMENU);
            impl Drop for OwnedMenu {
                fn drop(&mut self) {
                    unsafe { let _ = DestroyMenu(self.0); }
                }
            }
            let owned = OwnedMenu(menu);
            self.defer_modal(move |hwnd, _| {
                let cmd = TrackPopupMenu(owned.0, TPM_LEFTALIGN | TPM_TOPALIGN | TPM_RETURNCMD,
                    pt.x, pt.y, 0, hwnd, None).0 as usize;
                drop(owned);
                cmd
            }, move |st, cmd| {
                if st.ctrl.find_meta(clip_id).is_some() {
                    st.apply_menu_command(clip_id, cmd);
                }
            });
        }
    }

    fn apply_menu_command(&mut self, clip_id: i64, cmd: usize) {
        match cmd {
            1 => self.execute_paste(clip_id, PasteTransform::Default),
            2 => self.execute_paste(clip_id, PasteTransform::PlainText),
            3 => self.run_contextual_paste_async(clip_id),
            10 => {
                self.ctrl.db.toggle_pin(clip_id);
                self.ctrl.reload_index();
                self.refresh_list();
            }
            11 => {
                self.ctrl.db.toggle_lock(clip_id);
                self.ctrl.reload_index();
                self.refresh_list();
            }
            12 => {
                self.ctrl.db.toggle_burn_after_paste(clip_id);
                self.ctrl.reload_index();
                self.refresh_list();
            }
            13 => {
                self.ctrl.enqueue_clip(clip_id);
                self.show_toast("Added to Sequential Paste Queue.", false);
            }
            14 => self.open_edit_clip_dialog(clip_id),
            15 => self.execute_mouse_action(MouseClickAction::DeleteClip, clip_id),
            40 => {
                let txt = self.ctrl.extract_clip_ocr_text(clip_id);
                if !txt.is_empty() {
                    self.ctrl.clipboard.set_clipboard_plain_text(&txt);
                    self.show_toast(format!("OCR copied {} chars.", txt.len()), false);
                } else {
                    self.show_toast("No text detected in image.", false);
                }
            }
            41 => self.handle_preview_image_op(clip_id, "rotate"),
            42 => self.handle_preview_image_op(clip_id, "blur"),
            43 => self.handle_preview_image_op(clip_id, "save"),
            44 => self.execute_paste(clip_id, PasteTransform::CopyImageAsBase64),
            100..=108 => {
                let act = match cmd {
                    100 => AiActionKind::FixGrammar,
                    101 => AiActionKind::MakeConcise,
                    102 => AiActionKind::RewriteFormal,
                    103 => AiActionKind::RewriteCasual,
                    104 => AiActionKind::Summarize,
                    105 => AiActionKind::SmartFormat,
                    106 => AiActionKind::ExplainCode,
                    107 => AiActionKind::FixOcrTypos,
                    _ => AiActionKind::RedactPii,
                };
                self.run_ai_action_async(clip_id, act);
            }
            202..=218 => {
                let tr = match cmd {
                    202 => PasteTransform::Trimmed,
                    203 => PasteTransform::Uppercase,
                    204 => PasteTransform::Lowercase,
                    205 => PasteTransform::SingleLine,
                    206 => PasteTransform::TitleCase,
                    207 => PasteTransform::CamelCase,
                    208 => PasteTransform::SnakeCase,
                    213 => PasteTransform::PrettyJson,
                    214 => PasteTransform::SortUniqueLines,
                    217 => PasteTransform::StripTrackingUrl,
                    _ => PasteTransform::MarkdownLink,
                };
                self.execute_paste(clip_id, tr);
            }
            300..=305 => {
                let tag = match cmd {
                    301 => "blue",
                    302 => "green",
                    303 => "amber",
                    304 => "red",
                    305 => "purple",
                    _ => "",
                };
                self.ctrl.db.set_clip_color_tag(clip_id, tag);
                self.ctrl.reload_index();
                self.refresh_list();
            }
            _ => {}
        }
    }

    fn save_png(&mut self, png: Vec<u8>) {
        self.defer_modal(
            |hwnd, _| pick_save_file(hwnd, "clip_image.png", &[("PNG Image (*.png)", "*.png")], "png"),
            move |st, file| {
                if let Some(path) = file {
                    if std::fs::write(path, png).is_ok() {
                        st.show_toast("Image saved as PNG.", false);
                    }
                }
            },
        );
    }

    fn handle_preview_image_op(&mut self, clip_id: i64, op: &str) {
        let Some((raw, is_dib)) = self.ctrl.db.get_clip_primary_image(clip_id) else { return; };
        let png = if is_dib { ditto_core::image_ops::encode_dib_to_png(&raw).map(|(p, _, _)| p).unwrap_or(raw) } else { raw };
        match op {
            "rotate" => if let Some((out, nw, nh)) = rotate_90_cw_png(&png) {
                self.ctrl.db.update_clip_image_png(clip_id, &out, nw, nh);
                if let Some(s) = self.surface.as_mut() { s.clear_bitmap_cache(); }
                self.ctrl.reload_index();
                self.refresh_list();
            },
            "blur" => if let Some((out, nw, nh)) = redact_blur_region_png(&png, 0.15, 0.35, 0.85, 0.65) {
                self.ctrl.db.update_clip_image_png(clip_id, &out, nw, nh);
                if let Some(s) = self.surface.as_mut() { s.clear_bitmap_cache(); }
                self.ctrl.reload_index();
                self.refresh_list();
            },
            "save" => self.save_png(png),
            _ => {}
        }
    }

    fn handle_keydown(&mut self, vk: u32) {
        let ctrl = unsafe { (GetAsyncKeyState(VK_CONTROL.0 as i32) as u16 & 0x8000) != 0 };
        let shift = unsafe { (GetAsyncKeyState(VK_SHIFT.0 as i32) as u16 & 0x8000) != 0 };
        let alt = unsafe { (GetAsyncKeyState(VK_MENU.0 as i32) as u16 & 0x8000) != 0 };
        self.handle_keydown_with_modifiers(vk, ctrl, shift, alt);
    }

    fn handle_keydown_with_modifiers(&mut self, vk: u32, ctrl: bool, shift: bool, alt: bool) {
        let mods = (if ctrl { MOD_CONTROL } else { 0 })
            | (if shift { MOD_SHIFT } else { 0 })
            | (if alt { MOD_ALT } else { 0 });
        let matches_kb = |kb: KeyBinding| kb.vk != 0 && kb.vk == vk && kb.mods == mods;

        // Escape always retains deterministic picker close/clear behavior
        if vk == 0x1B {
            let pinned_search = self.search_focused && self.ctrl.settings.lock().unwrap().settings().keep_open_pinned;
            match picker_key(vk, !self.search_text.is_empty(), self.active_group_id >= 0, pinned_search, alt, shift) {
                PickerKey::ClearQuery => {
                    self.search_text.clear();
                    self.refresh_list();
                }
                PickerKey::LeaveGroup => {
                    self.active_group_id = -1;
                    self.active_group_name.clear();
                    self.refresh_list();
                }
                PickerKey::LeaveSearch => self.exit_search_focus(true),
                PickerKey::Hide => self.hide(),
                _ => {}
            }
            return;
        }

        // Quick-Paste slots 1–10 (Alt+1..9, Alt+0)
        if alt && !ctrl && !shift && matches!(vk, 0x30..=0x39) {
            let slot = if vk == 0x30 { 9 } else { (vk - 0x31) as usize };
            if let Some(clip) = self.clips.get(slot) {
                let id = clip.id;
                self.execute_paste(id, PasteTransform::Default);
            }
            return;
        }

        let (
            kb_paste,
            kb_paste_plain,
            kb_contextual,
            kb_preview,
            kb_pin,
            kb_edit,
            kb_delete,
            kb_search,
            kb_settings,
            kb_queue,
            kb_ocr,
            kb_new_group,
        ) = {
            let sm = self.ctrl.settings.lock().unwrap();
            let s = sm.settings();
            (
                s.kb_paste,
                s.kb_paste_plain,
                s.kb_contextual_paste,
                s.kb_toggle_preview,
                s.kb_toggle_pin,
                s.kb_edit_clip,
                s.kb_delete_clip,
                s.kb_focus_search,
                s.kb_open_settings,
                s.kb_add_to_queue,
                s.kb_ocr_image,
                s.kb_new_group,
            )
        };

        // Preserve text input while search box is focused: bare keys without Ctrl/Alt
        // (except Enter) are reserved for typing/editing inside the search query.
        let text_editing_key = self.search_focused && !ctrl && !alt && vk != 0x0D;

        if matches_kb(kb_contextual) && (!text_editing_key || kb_contextual.mods != 0) {
            if let Some(id) = self.selected_id {
                self.run_contextual_paste_async(id);
            }
            return;
        }
        if matches_kb(kb_paste_plain) && (!text_editing_key || kb_paste_plain.mods != 0) {
            if let Some(id) = self.selected_id {
                self.execute_paste(id, PasteTransform::PlainText);
            }
            return;
        }
        if matches_kb(kb_paste) && (!text_editing_key || kb_paste.mods != 0) {
            if let Some(id) = self.selected_id {
                self.execute_paste(id, PasteTransform::Default);
            }
            return;
        }
        if !text_editing_key {
            if matches_kb(kb_preview) {
                self.toggle_preview_pane();
                return;
            }
            if matches_kb(kb_pin) {
                if let Some(cid) = self.selected_id {
                    self.execute_mouse_action(MouseClickAction::TogglePin, cid);
                }
                return;
            }
            if matches_kb(kb_edit) {
                if let Some(cid) = self.selected_id {
                    self.open_edit_clip_dialog(cid);
                }
                return;
            }
            if matches_kb(kb_delete) {
                if let Some(cid) = self.selected_id {
                    self.execute_mouse_action(MouseClickAction::DeleteClip, cid);
                }
                return;
            }
            if matches_kb(kb_queue) {
                if let Some(cid) = self.selected_id {
                    self.execute_mouse_action(MouseClickAction::AddToQueue, cid);
                }
                return;
            }
            if matches_kb(kb_ocr) {
                if let Some(cid) = self.selected_id {
                    let txt = self.ctrl.extract_clip_ocr_text(cid);
                    if !txt.is_empty() {
                        self.show_toast(format!("OCR extracted {} chars & copied.", txt.len()), false);
                    }
                }
                return;
            }
            if matches_kb(kb_new_group) {
                self.open_new_group_dialog();
                return;
            }
        }
        if matches_kb(kb_search) && (ctrl || alt || !self.search_focused) {
            self.enter_search_focus();
            return;
        }
        if matches_kb(kb_settings) && (ctrl || alt || !self.search_focused) {
            self.open_settings(0);
            return;
        }

        // Fallback Enter when user cleared kb_paste stays safe (no-op if disabled)
        match vk {
            0x26 | 0x28 => {
                // Up / Down arrows navigate clip list smoothly even while typing in SearchBox!
                if !self.clips.is_empty() {
                    let cur_idx = self.selected_id.and_then(|id| self.clips.iter().position(|c| c.id == id)).unwrap_or(0);
                    let next = picker_index(cur_idx, self.clips.len(), vk);
                    let sel_id = self.clips[next].id;
                    self.selected_id = Some(sel_id);
                    // Scroll selected row into view using row stride estimate
                    let row_h = match self.ctrl.settings.lock().unwrap().settings().card_density {
                        CardDensity::UltraCompact => 30.0,
                        CardDensity::Compact => 48.0,
                        CardDensity::Comfortable => 62.0,
                        CardDensity::Cozy => 78.0,
                    };
                    let vp_h = (self.height - 150.0).max(row_h);
                    let row_pos = self.rows.iter().position(|r| matches!(r, ListRow::Clip(index, _) if *index == next)).unwrap_or(next);
                    let approx_top = row_pos as f32 * row_h;
                    let approx_bot = approx_top + row_h;
                    let max_s = (self.content_h - vp_h).max(0.0);
                    if approx_top < self.scroll_y {
                        self.scroll_y = approx_top.clamp(0.0, max_s);
                    } else if approx_bot > self.scroll_y + vp_h {
                        self.scroll_y = (approx_bot - vp_h).clamp(0.0, max_s);
                    }
                    self.invalidate();
                }
            }
            0x08 if self.search_focused => {
                if ctrl {
                    self.search_text.clear();
                } else {
                    self.search_text.pop();
                }
                self.refresh_list();
            }
            0x56 if ctrl && self.search_focused => {
                let pasted = ditto_core::clipboard::ClipboardEngine::read_current_clipboard_text();
                self.search_text.push_str(pasted.lines().next().unwrap_or(""));
                self.refresh_list();
            }
            0x5A if ctrl && !self.search_focused && self.ctrl.undo_last_delete() => {
                self.refresh_list();
                self.show_toast("Clip restored.", false);
            }
            _ => {}
        }
    }
}

unsafe extern "system" fn main_wnd_proc(hwnd: HWND, msg: u32, wparam: WPARAM, lparam: LPARAM) -> LRESULT {
    let ptr = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *mut MainWindowState;
    if !ptr.is_null() {
        if msg == WM_RUN_MODAL {
            let ticket = (*ptr).lifetime.ticket();
            if let Some(run) = (*ptr).modal.take() {
                after_modal(ticket, run, |apply| {
                    let live = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *mut MainWindowState;
                    if live == ptr {
                        apply(&mut *live);
                    }
                });
            }
            return LRESULT(0);
        }
        if (*ptr).dialog_open && matches!(msg, WM_APP_AI_RESULT | WM_KEYDOWN | WM_CHAR
            | WM_LBUTTONDOWN | WM_LBUTTONUP | WM_RBUTTONUP | WM_MBUTTONUP | WM_CLOSE | WM_APP_TOGGLE_WINDOW)
        {
            return LRESULT(0);
        }
        if msg == WM_APP_TOGGLE_WINDOW {
            toggle_main_window(hwnd);
            return LRESULT(0);
        }
        let st = &mut *ptr;
        match msg {
            WM_NCHITTEST => {
                let mut pt = POINT { x: (lparam.0 & 0xFFFF) as i16 as i32, y: ((lparam.0 >> 16) & 0xFFFF) as i16 as i32 };
                let mut rc = RECT::default();
                let _ = GetWindowRect(hwnd, &mut rc);
                let border = 6;
                let left = pt.x < rc.left + border;
                let right = pt.x >= rc.right - border;
                let top = pt.y < rc.top + border;
                let bottom = pt.y >= rc.bottom - border;
                if top && left { return LRESULT(HTTOPLEFT as isize); }
                if top && right { return LRESULT(HTTOPRIGHT as isize); }
                if bottom && left { return LRESULT(HTBOTTOMLEFT as isize); }
                if bottom && right { return LRESULT(HTBOTTOMRIGHT as isize); }
                if left { return LRESULT(HTLEFT as isize); }
                if right { return LRESULT(HTRIGHT as isize); }
                if top { return LRESULT(HTTOP as isize); }
                if bottom { return LRESULT(HTBOTTOM as isize); }

                let _ = ScreenToClient(hwnd, &mut pt);
                let lx = pt.x as f32 * 96.0 / st.dpi;
                let ly = pt.y as f32 * 96.0 / st.dpi;
                if ly < 42.0 && lx < st.width - 270.0 {
                    return LRESULT(HTCAPTION as isize);
                }
                return LRESULT(HTCLIENT as isize);
            }
            WM_MOUSEACTIVATE => {
                let mut pt = POINT::default();
                let _ = GetCursorPos(&mut pt);
                let _ = ScreenToClient(hwnd, &mut pt);
                let lx = pt.x as f32 * 96.0 / st.dpi;
                let ly = pt.y as f32 * 96.0 / st.dpi;
                if st.dialog_open || pt_in_rect(lx, ly, st.search_box_rect) {
                    st.enter_search_focus();
                    if picker_keyboard::active_for(hwnd) && !st.dialog_open {
                        return LRESULT(MA_NOACTIVATE as isize);
                    }
                    return LRESULT(MA_ACTIVATE as isize);
                }
                return LRESULT(MA_NOACTIVATE as isize);
            }
            WM_ACTIVATE => {
                let state_lo = (wparam.0 & 0xFFFF) as u32;
                if state_lo == WA_INACTIVE {
                    if st.search_focused && !st.dialog_open {
                        st.exit_search_focus(false);
                    }
                    let (hide_deact, pinned) = {
                        let sm = st.ctrl.settings.lock().unwrap();
                        (sm.settings().hide_on_deactivate, sm.settings().keep_open_pinned)
                    };
                    if hide_deact && !pinned && !st.dialog_open {
                        st.hide();
                    }
                }
                return LRESULT(0);
            }
            WM_EXITSIZEMOVE => {
                let mut rc = RECT::default();
                if GetWindowRect(hwnd, &mut rc).is_ok() {
                    let scale = 96.0 / st.dpi.max(96.0);
                    let logical_w = ((rc.right - rc.left) as f32 * scale).round() as i32;
                    let logical_h = ((rc.bottom - rc.top) as f32 * scale).round() as i32;
                    let mut sm = st.ctrl.settings.lock().unwrap();
                    let s = sm.settings_mut();
                    s.window_x = rc.left;
                    s.window_y = rc.top;
                    let list_w = if st.preview_open { logical_w - s.preview_pane_width } else { logical_w };
                    s.window_width = list_w.clamp(360, 1280);
                    s.window_height = logical_h.clamp(360, 1200);
                    sm.save();
                }
                if !st.search_focused {
                    st.exit_search_focus(true);
                }
                return LRESULT(0);
            }
            WM_SIZE => {
                let wpx = (lparam.0 & 0xFFFF) as u32;
                let hpx = ((lparam.0 >> 16) & 0xFFFF) as u32;
                st.dpi = GetDpiForWindow(hwnd).max(96) as f32;
                st.width = wpx as f32 * 96.0 / st.dpi;
                st.height = hpx as f32 * 96.0 / st.dpi;
                if let Some(surf) = st.surface.as_mut() {
                    surf.resize(wpx, hpx, st.dpi);
                }
                st.invalidate();
                return LRESULT(0);
            }
            WM_DPICHANGED => {
                let new_dpi = (wparam.0 & 0xFFFF).max(96) as f32;
                let suggested = &*(lparam.0 as *const RECT);
                st.dpi = new_dpi;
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
                st.invalidate();
                return LRESULT(0);
            }
            WM_SETTINGCHANGE_MSG | WM_DWMCOLORIZATIONCOLORCHANGED_MSG => {
                let tm = st.ctrl.settings.lock().unwrap().settings().theme_mode;
                if tm == AppThemeMode::System {
                    st.refresh_theme();
                    st.invalidate();
                }
                return LRESULT(0);
            }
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
                st.hover_pt = (lx, ly);
                let new_clip = st.hits.iter().rev().find(|h| pt_in_rect(lx, ly, h.r)).and_then(|h| match h.hit {
                    Hit::ClipRow(id) => Some(id),
                    _ => None,
                });
                if new_clip != st.hover_clip_id {
                    st.hover_clip_id = new_clip;
                    st.hover_since = Instant::now();
                    st.show_hover_tooltip = false;
                }
                st.invalidate();
                return LRESULT(0);
            }
            WM_MOUSELEAVE => {
                st.tracking_mouse = false;
                st.hover_pt = (-1.0, -1.0);
                st.hover_clip_id = None;
                st.show_hover_tooltip = false;
                st.invalidate();
                return LRESULT(0);
            }
            WM_LBUTTONDOWN => {
                let lx = (lparam.0 & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                let ly = ((lparam.0 >> 16) & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                st.show_hover_tooltip = false;
                st.handle_left_click(lx, ly);
                return LRESULT(0);
            }
            WM_LBUTTONUP => {
                return LRESULT(0);
            }
            WM_MBUTTONUP => {
                let lx = (lparam.0 & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                let ly = ((lparam.0 >> 16) & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                if let Some(Hit::ClipRow(id)) = st.hits.iter().rev().find(|h| pt_in_rect(lx, ly, h.r)).map(|h| h.hit.clone()) {
                    let act = st.ctrl.settings.lock().unwrap().settings().middle_click_action;
                    st.execute_mouse_action(act, id);
                }
                return LRESULT(0);
            }
            WM_RBUTTONUP => {
                let lx = (lparam.0 & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                let ly = ((lparam.0 >> 16) & 0xFFFF) as i16 as f32 * 96.0 / st.dpi;
                if let Some(Hit::ClipRow(id)) = st.hits.iter().rev().find(|h| pt_in_rect(lx, ly, h.r)).map(|h| h.hit.clone()) {
                    st.show_hover_tooltip = false;
                    st.show_clip_context_menu(id);
                }
                return LRESULT(0);
            }
            WM_MOUSEWHEEL => {
                let delta = ((wparam.0 >> 16) as i16) as f32;
                let list_w = if st.preview_open && st.width > 580.0 {
                    (st.width - st.ctrl.settings.lock().unwrap().settings().preview_pane_width as f32).clamp(320.0, st.width - 260.0)
                } else {
                    st.width
                };
                if st.preview_open && st.hover_pt.0 > list_w {
                    st.preview_scroll_y = (st.preview_scroll_y - delta * 0.45).max(0.0);
                } else {
                    let max_s = (st.content_h - (st.height - 140.0)).max(0.0);
                    st.scroll_y = (st.scroll_y - delta * 0.5).clamp(0.0, max_s);
                }
                st.show_hover_tooltip = false;
                st.invalidate();
                return LRESULT(0);
            }
            picker_keyboard::WM_ROUTED_KEY => {
                if !st.dialog_open && IsWindowVisible(hwnd).as_bool() && picker_keyboard::active_for(hwnd) {
                    let flags = lparam.0 as usize;
                    st.handle_keydown_with_modifiers(
                        wparam.0 as u32, flags & picker_keyboard::CTRL != 0,
                        flags & picker_keyboard::SHIFT != 0, flags & picker_keyboard::ALT != 0,
                    );
                }
                return LRESULT(0);
            }
            picker_keyboard::WM_ROUTED_CHAR => {
                if !st.dialog_open && st.search_focused && IsWindowVisible(hwnd).as_bool()
                    && picker_keyboard::active_for(hwnd)
                {
                    if let Some(c) = char::from_u32(wparam.0 as u32).filter(|c| !c.is_control()) {
                        st.search_text.push(c);
                        st.refresh_list();
                    }
                }
                return LRESULT(0);
            }
            WM_KEYDOWN => {
                st.handle_keydown(wparam.0 as u32);
                return LRESULT(0);
            }
            WM_CHAR => {
                if st.search_focused {
                    let ch = char::from_u32(wparam.0 as u32);
                    if let Some(c) = ch {
                        if !c.is_control() {
                            st.search_text.push(c);
                            st.refresh_list();
                        }
                    }
                }
                return LRESULT(0);
            }
            WM_TIMER => {
                match wparam.0 {
                    TIMER_CARET if st.search_focused => {
                        st.caret_visible = !st.caret_visible;
                        st.invalidate();
                    }
                    TIMER_TOOLTIP => {
                        if st.hover_clip_id.is_some() && !st.show_hover_tooltip && st.hover_since.elapsed().as_millis() >= 420 {
                            st.show_hover_tooltip = true;
                            st.invalidate();
                        }
                    }
                    TIMER_IDLE_OPT => {
                        st.ctrl.auto_optimize_if_idle();
                    }
                    _ => {}
                }
                return LRESULT(0);
            }
            WM_APP_REFRESH_CLIPS => {
                if wparam.0 == 1 {
                    st.refresh_theme();
                    st.sync_outside_click_hook();
                    let settings_open = st
                        .settings_hwnd_slot
                        .lock()
                        .unwrap()
                        .is_some_and(|raw| IsWindow(HWND(raw as *mut _)).as_bool());
                    if !settings_open {
                        let _ = SetWindowPos(
                            hwnd,
                            HWND_TOPMOST,
                            0,
                            0,
                            0,
                            0,
                            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE,
                        );
                    }
                }
                st.refresh_list();
                return LRESULT(0);
            }
            WM_APP_SHOW_TOAST => {
                let pending = st.pending_toast.lock().unwrap().take();
                if let Some((msg, undo)) = pending {
                    st.show_toast(msg, undo);
                }
                return LRESULT(0);
            }
            WM_APP_AI_RESULT => {
                st.handle_ai_outcome();
                if !st.dialog_open && !st.pending_ai.lock().unwrap().is_empty() {
                    let _ = PostMessageW(hwnd, WM_APP_AI_RESULT, WPARAM(0), LPARAM(0));
                }
                return LRESULT(0);
            }
            WM_APP_OPEN_SETTINGS => {
                st.open_settings(wparam.0);
                return LRESULT(0);
            }

            WM_APP_DISMISS_OUTSIDE => {
                picker_keyboard::uninstall(&mut st.picker_keyboard_hook);
                let (hide_deact, pinned) = {
                    let sm = st.ctrl.settings.lock().unwrap();
                    (sm.settings().hide_on_deactivate, sm.settings().keep_open_pinned)
                };
                if hide_deact && !pinned && !st.dialog_open && IsWindowVisible(hwnd).as_bool() {
                    st.hide();
                }
                return LRESULT(0);
            }
            WM_CLOSE => {
                st.hide();
                return LRESULT(0);
            }
            WM_DESTROY => {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                picker_keyboard::uninstall(&mut st.picker_keyboard_hook);
                st.remove_outside_click_hook();
                let _ = KillTimer(hwnd, TIMER_CARET);
                let _ = KillTimer(hwnd, TIMER_TOOLTIP);
                let _ = KillTimer(hwnd, TIMER_IDLE_OPT);
                drop(Box::from_raw(ptr));
                return LRESULT(0);
            }
            _ => {}
        }
    }
    DefWindowProcW(hwnd, msg, wparam, lparam)
}

#[test]
fn picker_messages_do_not_overlap_modal_or_other_routes() {
    let mut ids = [WM_APP_REFRESH_CLIPS, WM_APP_SHOW_TOAST, WM_APP_AI_RESULT, WM_APP_OPEN_SETTINGS, WM_APP_TOGGLE_WINDOW, WM_APP_DISMISS_OUTSIDE, WM_RUN_MODAL, picker_keyboard::WM_ROUTED_KEY, picker_keyboard::WM_ROUTED_CHAR];
    ids.sort();
    assert!(ids.windows(2).all(|pair| pair[0] != pair[1]));
}
