#![windows_subsystem = "windows"]

mod d2d;
mod dialogs;
mod main_window;
mod picker_keyboard;
mod settings_win;
mod theme;
mod tray_flyout;

use ditto_core::models::KeyBinding;
use ditto_core::settings::to_wide_null;
use ditto_core::{tray_hotkey, AppController};
use main_window::{
    create_main_window, hide_main_window, show_main_window, toggle_main_window, toggle_hotkey_main_window,
    WM_APP_OPEN_SETTINGS, WM_APP_REFRESH_CLIPS,
};
use std::sync::{Arc, Mutex};
use windows::core::PCWSTR;
use windows::Win32::Foundation::{
    GetLastError, ERROR_ALREADY_EXISTS, HWND, LPARAM, LRESULT, POINT, WPARAM,
};
use windows::Win32::System::Com::{CoInitializeEx, CoUninitialize, COINIT_APARTMENTTHREADED};
use windows::Win32::System::DataExchange::{
    AddClipboardFormatListener, RemoveClipboardFormatListener,
};
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::System::Threading::{CreateMutexW, GetCurrentThreadId};
use windows::Win32::UI::Accessibility::{SetWinEventHook, UnhookWinEvent, HWINEVENTHOOK};
use windows::Win32::UI::Input::KeyboardAndMouse::{RegisterHotKey, UnregisterHotKey, HOT_KEY_MODIFIERS};
use windows::Win32::UI::Shell::{
    Shell_NotifyIconW, NIF_ICON, NIF_MESSAGE, NIF_TIP, NIM_ADD, NIM_DELETE, NOTIFYICONDATAW,
};
use windows::Win32::UI::WindowsAndMessaging::{
    CreateWindowExW, DefWindowProcW, DestroyWindow, DispatchMessageW, FindWindowW, GetCursorPos,
    GetMessageW, GetWindowLongPtrW, IsWindow, PostMessageW, PostQuitMessage, RegisterClassExW,
    RegisterWindowMessageW, SetWindowLongPtrW, TranslateMessage, EVENT_SYSTEM_FOREGROUND,
    GWLP_USERDATA, HICON, MSG, WINEVENT_OUTOFCONTEXT, WINEVENT_SKIPOWNPROCESS, WM_APP,
    WM_CLIPBOARDUPDATE, WM_DESTROY, WM_HOTKEY, WM_LBUTTONUP, WM_RBUTTONUP, WNDCLASSEXW,
};

const WM_TRAY_CALLBACK: u32 = WM_APP + 50;
const HK_OPEN: i32 = 1;
const HK_PLAIN: i32 = 2;
const HK_QUEUE: i32 = 3;

struct HotkeyHostState {
    hwnd_raw: isize,
    thread_id: u32,
    active: [KeyBinding; 3],
    startup_warning: Option<String>,
    prepare_update_msg: u32,
}

static HOTKEY_HOST: Mutex<Option<HotkeyHostState>> = Mutex::new(None);

/// Cooperatively requests the running app to close cleanly so a verified installer can proceed.
pub fn request_cooperative_update_exit() {
    let target = {
        let guard = HOTKEY_HOST.lock().unwrap();
        guard
            .as_ref()
            .map(|h| (HWND(h.hwnd_raw as *mut _), h.prepare_update_msg))
    };
    if let Some((hwnd, msg)) = target {
        if !hwnd.0.is_null() && msg != 0 {
            unsafe { let _ = PostMessageW(hwnd, msg, WPARAM(0), LPARAM(0)); }
        }
    }
}

fn slot_meta(idx: usize) -> (i32, &'static str) {
    match idx {
        0 => (HK_OPEN, "Open"),
        1 => (HK_PLAIN, "Plain Paste"),
        _ => (HK_QUEUE, "Queue Paste"),
    }
}

/// Returns and clears any startup global hotkey registration conflict warning.
pub fn take_startup_hotkey_warning() -> Option<String> {
    HOTKEY_HOST
        .lock()
        .unwrap()
        .as_mut()
        .and_then(|h| h.startup_warning.take())
}

/// Safely swaps global hotkeys strictly in-process on the tray host thread.
/// Never accepts or dereferences a raw Win32 message pointer.
/// Registers only changed slots and reports the actual active state if rollback fails.
pub fn apply_global_hotkeys_live(
    open: KeyBinding,
    plain: KeyBinding,
    queue: KeyBinding,
) -> Result<(), String> {
    let mut guard = HOTKEY_HOST.lock().unwrap();
    let Some(host) = guard.as_mut() else {
        return Err("Hotkey host is not active — changes were not applied.".into());
    };
    let current_tid = unsafe { GetCurrentThreadId() };
    if host.thread_id != current_tid {
        return Err("Hotkeys can only be updated on the UI thread — changes were not applied.".into());
    }
    let hwnd = HWND(host.hwnd_raw as *mut _);
    if host.hwnd_raw == 0 || unsafe { !IsWindow(hwnd).as_bool() } {
        return Err("Hotkey host window is unavailable — changes were not applied.".into());
    }
    let next = [open, plain, queue];
    apply_hotkeys_delta(hwnd, &mut host.active, next)
}

fn apply_hotkeys_delta(
    hwnd: HWND,
    active: &mut [KeyBinding; 3],
    next: [KeyBinding; 3],
) -> Result<(), String> {
    let prev = *active;
    let mut changed_indices = Vec::new();
    for i in 0..3 {
        if prev[i] != next[i] {
            changed_indices.push(i);
        }
    }
    if changed_indices.is_empty() {
        return Ok(());
    }

    // Unregister only changed slots, then try registering their replacements.
    for &i in &changed_indices {
        let (id, _) = slot_meta(i);
        if prev[i].vk != 0 {
            unsafe { let _ = UnregisterHotKey(hwnd, id); }
        }
    }

    let mut failed = Vec::new();
    let mut applied = [false; 3];
    for &i in &changed_indices {
        let (id, label) = slot_meta(i);
        if next[i].vk == 0 {
            applied[i] = true;
            continue;
        }
        let ok = unsafe { RegisterHotKey(hwnd, id, HOT_KEY_MODIFIERS(next[i].mods), next[i].vk).is_ok() };
        if ok {
            applied[i] = true;
        } else {
            failed.push(format!(
                "{label} ({})",
                ditto_core::settings::SettingsManager::format_keybinding(next[i])
            ));
        }
    }

    if failed.is_empty() {
        *active = next;
        return Ok(());
    }

    // Roll back all changed slots and record the ACTUAL live state.
    let mut rollback_failed = Vec::new();
    let mut actual = prev;
    for &i in &changed_indices {
        let (id, label) = slot_meta(i);
        if applied[i] && next[i].vk != 0 {
            unsafe { let _ = UnregisterHotKey(hwnd, id); }
        }
        if prev[i].vk != 0 {
            let restored = unsafe {
                RegisterHotKey(hwnd, id, HOT_KEY_MODIFIERS(prev[i].mods), prev[i].vk).is_ok()
            };
            if !restored {
                actual[i] = KeyBinding { mods: 0, vk: 0 };
                rollback_failed.push(format!(
                    "{label} ({})",
                    ditto_core::settings::SettingsManager::format_keybinding(prev[i])
                ));
            }
        } else {
            actual[i] = KeyBinding { mods: 0, vk: 0 };
        }
    }
    *active = actual;

    if rollback_failed.is_empty() {
        Err(format!(
            "Could not register {} — already in use by another app or Windows. Previous hotkeys restored.",
            failed.join(", ")
        ))
    } else {
        Err(format!(
            "Could not register {}. WARNING: failed to restore {} — those slots are currently inactive.",
            failed.join(", "),
            rollback_failed.join(", ")
        ))
    }
}

fn register_initial_hotkeys(hwnd: HWND, desired: [KeyBinding; 3]) -> ([KeyBinding; 3], Option<String>) {
    let mut active = [KeyBinding { mods: 0, vk: 0 }; 3];
    let mut conflicts = Vec::new();
    for i in 0..3 {
        let (id, label) = slot_meta(i);
        if desired[i].vk == 0 {
            continue;
        }
        let ok = unsafe {
            RegisterHotKey(hwnd, id, HOT_KEY_MODIFIERS(desired[i].mods), desired[i].vk).is_ok()
        };
        if ok {
            active[i] = desired[i];
        } else {
            conflicts.push(format!(
                "{label} ({})",
                ditto_core::settings::SettingsManager::format_keybinding(desired[i])
            ));
        }
    }
    let warning = if conflicts.is_empty() {
        None
    } else {
        Some(format!(
            "Global hotkey conflict at startup: {} could not be registered (already in use). Change it in Settings → Shortcuts & Clicks.",
            conflicts.join(", ")
        ))
    };
    (active, warning)
}

struct TrayHostState {
    ctrl: Arc<AppController>,
    main_hwnd: HWND,
    activate_msg: u32,
    prepare_update_msg: u32,
    taskbar_created_msg: u32,
    icon: HICON,
}

unsafe extern "system" fn fg_event_proc(
    _hook: HWINEVENTHOOK,
    _event: u32,
    hwnd: HWND,
    _id_obj: i32,
    _id_child: i32,
    _tid: u32,
    _time: u32,
) {
    tray_hotkey::remember_external_foreground(hwnd);
}

fn load_app_icon() -> HICON {
    theme::load_app_icons().0
}

fn add_tray_icon(hwnd: HWND, icon: HICON) {
    let mut nid = NOTIFYICONDATAW {
        cbSize: std::mem::size_of::<NOTIFYICONDATAW>() as u32,
        hWnd: hwnd,
        uID: 1,
        uFlags: NIF_MESSAGE | NIF_ICON | NIF_TIP,
        uCallbackMessage: WM_TRAY_CALLBACK,
        hIcon: icon,
        ..Default::default()
    };
    for (i, u) in "DittoFluent — Modern Clipboard Manager".encode_utf16().enumerate().take(120) {
        nid.szTip[i] = u;
    }
    unsafe { let _ = Shell_NotifyIconW(NIM_ADD, &nid); }
}

fn remove_tray_icon(hwnd: HWND) {
    let nid = NOTIFYICONDATAW {
        cbSize: std::mem::size_of::<NOTIFYICONDATAW>() as u32,
        hWnd: hwnd,
        uID: 1,
        ..Default::default()
    };
    unsafe { let _ = Shell_NotifyIconW(NIM_DELETE, &nid); }
}

fn acquire_instance(
    name: &[u16],
    handoff: bool,
) -> windows::core::Result<Option<windows::Win32::Foundation::HANDLE>> {
    let deadline = std::time::Instant::now() + std::time::Duration::from_secs(8);
    loop {
        unsafe {
            let handle = CreateMutexW(None, false, PCWSTR(name.as_ptr()))?;
            if GetLastError() != ERROR_ALREADY_EXISTS {
                return Ok(Some(handle));
            }
            // A duplicate handle would keep the old mutex alive.
            windows::Win32::Foundation::CloseHandle(handle)?;
        }
        if !handoff || std::time::Instant::now() >= deadline {
            return Ok(None);
        }
        std::thread::sleep(std::time::Duration::from_millis(100));
    }
}

#[test]
fn instance_handoff_releases_duplicate_handles() {
    use windows::Win32::Foundation::{CloseHandle, HANDLE};
    let name = to_wide_null(&format!("DittoAuditMutex_{}", std::process::id()));
    let first = acquire_instance(&name, false).unwrap().unwrap().0 as usize;
    assert!(acquire_instance(&name, false).unwrap().is_none());
    let old = std::thread::spawn(move || {
        std::thread::sleep(std::time::Duration::from_millis(200));
        unsafe { CloseHandle(HANDLE(first as _)).unwrap() };
    });
    let next = acquire_instance(&name, true).unwrap().unwrap();
    old.join().unwrap();
    unsafe { CloseHandle(next).unwrap() };
}

#[test]
fn hotkey_swap_rejects_missing_host_and_rolls_back_on_conflict() {
    use windows::Win32::UI::WindowsAndMessaging::{HWND_MESSAGE, WS_OVERLAPPED};
    let k_open = KeyBinding { mods: ditto_core::models::MOD_CONTROL | ditto_core::models::MOD_ALT | ditto_core::models::MOD_SHIFT, vk: 0x79 }; // Ctrl+Alt+Shift+F10
    let k_plain = KeyBinding { mods: 0, vk: 0 };
    let k_queue = KeyBinding { mods: 0, vk: 0 };
    let k_conflict = KeyBinding { mods: ditto_core::models::MOD_CONTROL | ditto_core::models::MOD_ALT | ditto_core::models::MOD_SHIFT, vk: 0x7A }; // Ctrl+Alt+Shift+F11

    // Missing/uninitialized host must NEVER report false success
    *HOTKEY_HOST.lock().unwrap() = None;
    assert!(apply_global_hotkeys_live(k_open, k_plain, k_queue).is_err());

    unsafe {
        let hinst = GetModuleHandleW(None).unwrap_or_default();
        let cls = to_wide_null("STATIC");
        let w1 = CreateWindowExW(Default::default(), PCWSTR(cls.as_ptr()), PCWSTR::null(), WS_OVERLAPPED, 0, 0, 0, 0, HWND_MESSAGE, None, hinst, None).unwrap();
        let w2 = CreateWindowExW(Default::default(), PCWSTR(cls.as_ptr()), PCWSTR::null(), WS_OVERLAPPED, 0, 0, 0, 0, HWND_MESSAGE, None, hinst, None).unwrap();

        // Hold k_conflict in w2 to simulate another app owning it
        let conflict_held = RegisterHotKey(w2, 99, HOT_KEY_MODIFIERS(k_conflict.mods), k_conflict.vk).is_ok();
        if conflict_held {
            let mut active = [KeyBinding { mods: 0, vk: 0 }; 3];
            let initial_ok = RegisterHotKey(w1, HK_OPEN, HOT_KEY_MODIFIERS(k_open.mods), k_open.vk).is_ok();
            if initial_ok {
                active[0] = k_open;
                // Attempting to swap to k_conflict must FAIL and roll back to k_open
                let res = apply_hotkeys_delta(w1, &mut active, [k_conflict, k_plain, k_queue]);
                assert!(res.is_err());
                assert_eq!(active[0], k_open);
                let _ = UnregisterHotKey(w1, HK_OPEN);
            }
            let _ = UnregisterHotKey(w2, 99);
        }
        let _ = DestroyWindow(w1);
        let _ = DestroyWindow(w2);
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let start_minimized = args.iter().any(|a| a == "--minimized");

    unsafe {
        let _ = CoInitializeEx(None, COINIT_APARTMENTTHREADED);

        let act_name = to_wide_null("DittoFluent_ActivateExisting_Msg");
        let activate_msg = RegisterWindowMessageW(PCWSTR(act_name.as_ptr()));
        let mutex_name = to_wide_null("Local\\DittoFluent_SingleInstance_Mutex");
        let handoff = args.iter().any(|arg| arg == "--elevated-handoff");
        let Ok(instance) = acquire_instance(&mutex_name, handoff) else {
            CoUninitialize();
            return;
        };
        let Some(_mutex) = instance else {
            let cls = to_wide_null("DittoFluentTrayHost");
            if let Ok(existing) = FindWindowW(PCWSTR(cls.as_ptr()), PCWSTR::null()) {
                if !existing.0.is_null() {
                    let _ = PostMessageW(existing, activate_msg, WPARAM(0), LPARAM(0));
                }
            }
            CoUninitialize();
            return;
        };

        let ctrl = match AppController::new() {
            Ok(c) => c,
            Err(_) => {
                CoUninitialize();
                return;
            }
        };

        // Sync Windows auto-startup registration cleanly with user settings off the UI thread
        {
            let (launch, elev, is_dark) = {
                let sm = ctrl.settings.lock().unwrap();
                let s = sm.settings();
                (
                    s.launch_at_startup,
                    s.run_elevated,
                    theme::FluentTheme::resolve(s.theme_mode, s.backdrop_mode).is_dark,
                )
            };
            theme::enable_dark_mode_menus(is_dark);
            let c_sync = (launch, elev);
            std::thread::spawn(move || {
                ditto_core::settings::SettingsManager::apply_startup_registration_now(c_sync.0, c_sync.1);
            });
        }

        // Trigger silent background 3-day rolling backup if enabled
        if ctrl.settings.lock().unwrap().settings().enable_auto_backups {
            let c_bak = ctrl.clone();
            std::thread::spawn(move || { let _ = c_bak.trigger_rolling_backup(); });
        }

        let settings_slot: Arc<Mutex<Option<isize>>> = Arc::new(Mutex::new(None));
        let main_hwnd = match create_main_window(ctrl.clone(), settings_slot) {
            Ok(h) => h,
            Err(_) => {
                CoUninitialize();
                return;
            }
        };

        // Hidden Win32 message host for Tray Icon, Global Hotkeys & Clipboard Listener
        let hinst = GetModuleHandleW(None).unwrap_or_default();
        let tray_cls = to_wide_null("DittoFluentTrayHost");
        let wc = WNDCLASSEXW {
            cbSize: std::mem::size_of::<WNDCLASSEXW>() as u32,
            lpfnWndProc: Some(tray_wnd_proc),
            hInstance: hinst.into(),
            lpszClassName: PCWSTR(tray_cls.as_ptr()),
            ..Default::default()
        };
        let _ = RegisterClassExW(&wc);

        let tray_hwnd = CreateWindowExW(
            Default::default(),
            PCWSTR(tray_cls.as_ptr()),
            PCWSTR::null(),
            Default::default(),
            0,
            0,
            0,
            0,
            HWND::default(),
            None,
            hinst,
            None,
        )
        .unwrap_or_default();

        let tb_name = to_wide_null("TaskbarCreated");
        let taskbar_created_msg = RegisterWindowMessageW(PCWSTR(tb_name.as_ptr()));
        let upd_name = to_wide_null("DittoFluent_PrepareUpdate_Msg");
        let prepare_update_msg = RegisterWindowMessageW(PCWSTR(upd_name.as_ptr()));
        let icon = load_app_icon();

        let initial_hotkeys = {
            let sm = ctrl.settings.lock().unwrap();
            let s = sm.settings();
            [
                KeyBinding { mods: s.hotkey_modifiers, vk: s.hotkey_vk },
                KeyBinding { mods: s.plain_paste_modifiers, vk: s.plain_paste_vk },
                KeyBinding { mods: s.queue_paste_modifiers, vk: s.queue_paste_vk },
            ]
        };
        let host_state = Box::new(TrayHostState {
            ctrl: ctrl.clone(),
            main_hwnd,
            activate_msg,
            prepare_update_msg,
            taskbar_created_msg,
            icon,
        });
        SetWindowLongPtrW(tray_hwnd, GWLP_USERDATA, Box::into_raw(host_state) as isize);

        add_tray_icon(tray_hwnd, icon);
        let _ = AddClipboardFormatListener(tray_hwnd);

        // Register Global Hotkeys (Open, Plain-Text Paste, Queue Paste) and record any conflicts
        let (active_hotkeys, startup_warning) = register_initial_hotkeys(tray_hwnd, initial_hotkeys);
        *HOTKEY_HOST.lock().unwrap() = Some(HotkeyHostState {
            hwnd_raw: tray_hwnd.0 as isize,
            thread_id: GetCurrentThreadId(),
            active: active_hotkeys,
            startup_warning,
            prepare_update_msg,
        });

        // Foreground window tracker so non-activating paste & Contextual Paste ALWAYS know target app
        let fg_hook = SetWinEventHook(
            EVENT_SYSTEM_FOREGROUND,
            EVENT_SYSTEM_FOREGROUND,
            None,
            Some(fg_event_proc),
            0,
            0,
            WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS,
        );
        tray_hotkey::capture_external_foreground();

        let cfg_min = ctrl.settings.lock().unwrap().settings().start_minimized;
        if !start_minimized && !cfg_min {
            show_main_window(main_hwnd);
        } else {
            tray_hotkey::trim_working_set();
        }

        let mut msg = MSG::default();
        while GetMessageW(&mut msg, HWND::default(), 0, 0).as_bool() {
            let _ = TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        if !fg_hook.is_invalid() {
            let _ = UnhookWinEvent(fg_hook);
        }
        let _ = UnregisterHotKey(tray_hwnd, HK_OPEN);
        let _ = UnregisterHotKey(tray_hwnd, HK_PLAIN);
        let _ = UnregisterHotKey(tray_hwnd, HK_QUEUE);
        let _ = RemoveClipboardFormatListener(tray_hwnd);
        remove_tray_icon(tray_hwnd);
        let _ = DestroyWindow(main_hwnd);
        let _ = DestroyWindow(tray_hwnd);
        ctrl.ai.shutdown_worker();
        CoUninitialize();
    }
}

unsafe extern "system" fn tray_wnd_proc(hwnd: HWND, msg: u32, wparam: WPARAM, lparam: LPARAM) -> LRESULT {
    let ptr = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *mut TrayHostState;
    if !ptr.is_null() {
        let st = &mut *ptr;
        if msg == st.activate_msg {
            show_main_window(st.main_hwnd);
            return LRESULT(0);
        }
        if msg == st.prepare_update_msg {
            st.ctrl.settings.lock().unwrap().save();
            hide_main_window(st.main_hwnd);
            PostQuitMessage(0);
            return LRESULT(0);
        }
        if msg == st.taskbar_created_msg {
            add_tray_icon(hwnd, st.icon);
            return LRESULT(0);
        }
        match msg {
            WM_CLIPBOARDUPDATE => {
                if st.ctrl.on_clipboard_captured(hwnd).is_some() {
                    let _ = PostMessageW(st.main_hwnd, WM_APP_REFRESH_CLIPS, WPARAM(0), LPARAM(0));
                }
                return LRESULT(0);
            }
            WM_HOTKEY => {
                match wparam.0 as i32 {
                    HK_OPEN => toggle_hotkey_main_window(st.main_hwnd),
                    HK_PLAIN => {
                        let txt = ditto_core::clipboard::ClipboardEngine::read_current_clipboard_text();
                        if !txt.is_empty() {
                            st.ctrl.paste_plain_text_directly(&txt, true);
                        }
                    }
                    HK_QUEUE => {
                        st.ctrl.paste_next_from_queue();
                        let _ = PostMessageW(st.main_hwnd, WM_APP_REFRESH_CLIPS, WPARAM(0), LPARAM(0));
                    }
                    _ => {}
                }
                return LRESULT(0);
            }
            WM_TRAY_CALLBACK => {
                let ev = (lparam.0 & 0xFFFF) as u32;
                if ev == WM_LBUTTONUP {
                    toggle_main_window(st.main_hwnd);
                } else if ev == WM_RBUTTONUP {
                    let mut pt = POINT::default();
                    let _ = GetCursorPos(&mut pt);
                    let ctrl = st.ctrl.clone();
                    let main_hwnd_raw = st.main_hwnd.0 as isize;
                    tray_flyout::show_tray_flyout(&st.ctrl, pt, move |act| {
                        let mh = HWND(main_hwnd_raw as *mut _);
                        match act {
                            tray_flyout::TrayAction::OpenMain => show_main_window(mh),
                            tray_flyout::TrayAction::TogglePause => {
                                let mut sm = ctrl.settings.lock().unwrap();
                                sm.settings_mut().capture_paused = !sm.settings().capture_paused;
                                sm.save();
                                let _ = PostMessageW(mh, WM_APP_REFRESH_CLIPS, WPARAM(0), LPARAM(0));
                            }
                            tray_flyout::TrayAction::PasteQueueNext => {
                                ctrl.paste_next_from_queue();
                                let _ = PostMessageW(mh, WM_APP_REFRESH_CLIPS, WPARAM(0), LPARAM(0));
                            }
                            tray_flyout::TrayAction::OpenSettings => {
                                let _ = PostMessageW(mh, WM_APP_OPEN_SETTINGS, WPARAM(0), LPARAM(0));
                            }
                            tray_flyout::TrayAction::OpenOfflineAi => {
                                let _ = PostMessageW(mh, WM_APP_OPEN_SETTINGS, WPARAM(6), LPARAM(0));
                            }
                            tray_flyout::TrayAction::CheckUpdates => {
                                let _ = PostMessageW(mh, WM_APP_OPEN_SETTINGS, WPARAM(7), LPARAM(0));
                            }
                            tray_flyout::TrayAction::TrimRam => tray_hotkey::trim_working_set(),
                            tray_flyout::TrayAction::Quit => {
                                hide_main_window(mh);
                                PostQuitMessage(0);
                            }
                        }
                    });
                }
                return LRESULT(0);
            }
            WM_DESTROY => {
                *HOTKEY_HOST.lock().unwrap() = None;
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                drop(Box::from_raw(ptr));
                return LRESULT(0);
            }
            _ => {}
        }
    }
    DefWindowProcW(hwnd, msg, wparam, lparam)
}
