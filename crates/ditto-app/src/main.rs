#![windows_subsystem = "windows"]

mod d2d;
mod dialogs;
mod main_window;
mod settings_win;
mod theme;

use ditto_core::settings::to_wide_null;
use ditto_core::{tray_hotkey, AppController};
use main_window::{
    create_main_window, hide_main_window, show_main_window, toggle_main_window,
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
use windows::Win32::System::Threading::CreateMutexW;
use windows::Win32::UI::Accessibility::{SetWinEventHook, UnhookWinEvent, HWINEVENTHOOK};
use windows::Win32::UI::Input::KeyboardAndMouse::{RegisterHotKey, UnregisterHotKey, HOT_KEY_MODIFIERS};
use windows::Win32::UI::Shell::{
    Shell_NotifyIconW, NIF_ICON, NIF_MESSAGE, NIF_TIP, NIM_ADD, NIM_DELETE, NOTIFYICONDATAW,
};
use windows::Win32::UI::WindowsAndMessaging::{
    AppendMenuW, CreatePopupMenu, CreateWindowExW, DefWindowProcW, DestroyMenu, DestroyWindow,
    DispatchMessageW, FindWindowW, GetCursorPos, GetMessageW, GetWindowLongPtrW, LoadImageW,
    PostMessageW, PostQuitMessage, RegisterClassExW, RegisterWindowMessageW, SetForegroundWindow,
    SetWindowLongPtrW, TrackPopupMenu, TranslateMessage, EVENT_SYSTEM_FOREGROUND, GWLP_USERDATA,
    HICON, IMAGE_ICON, LR_DEFAULTSIZE, LR_LOADFROMFILE, MF_SEPARATOR, MF_STRING, MSG,
    TPM_BOTTOMALIGN, TPM_LEFTALIGN, TPM_RETURNCMD, WINEVENT_OUTOFCONTEXT,
    WINEVENT_SKIPOWNPROCESS, WM_APP, WM_CLIPBOARDUPDATE, WM_DESTROY, WM_HOTKEY, WM_LBUTTONUP,
    WM_RBUTTONUP, WNDCLASSEXW,
};

const WM_TRAY_CALLBACK: u32 = WM_APP + 50;
const HK_OPEN: i32 = 1;
const HK_PLAIN: i32 = 2;
const HK_QUEUE: i32 = 3;

struct TrayHostState {
    ctrl: Arc<AppController>,
    main_hwnd: HWND,
    activate_msg: u32,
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
    unsafe {
        if let Ok(exe) = std::env::current_exe() {
            if let Some(dir) = exe.parent() {
                for cand in [dir.join("Assets").join("app.ico"), dir.join("app.ico")] {
                    if cand.exists() {
                        let wp = to_wide_null(&cand.to_string_lossy());
                        if let Ok(h) = LoadImageW(None, PCWSTR(wp.as_ptr()), IMAGE_ICON, 32, 32, LR_LOADFROMFILE | LR_DEFAULTSIZE) {
                            return HICON(h.0);
                        }
                    }
                }
            }
        }
        // Fallback to embedded resource icon #1
        let hinst = GetModuleHandleW(None).unwrap_or_default();
        LoadImageW(hinst, PCWSTR(1 as *const u16), IMAGE_ICON, 32, 32, LR_DEFAULTSIZE)
            .map(|h| HICON(h.0))
            .unwrap_or_default()
    }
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

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let start_minimized = args.iter().any(|a| a == "--minimized");

    unsafe {
        let _ = CoInitializeEx(None, COINIT_APARTMENTTHREADED);

        let act_name = to_wide_null("DittoFluent_ActivateExisting_Msg");
        let activate_msg = RegisterWindowMessageW(PCWSTR(act_name.as_ptr()));
        let mutex_name = to_wide_null("Local\\DittoFluent_SingleInstance_Mutex");
        let _mutex = CreateMutexW(None, false, PCWSTR(mutex_name.as_ptr()));
        if GetLastError() == ERROR_ALREADY_EXISTS {
            let cls = to_wide_null("DittoFluentTrayHost");
            if let Ok(existing) = FindWindowW(PCWSTR(cls.as_ptr()), PCWSTR::null()) {
                if !existing.0.is_null() {
                    let _ = PostMessageW(existing, activate_msg, WPARAM(0), LPARAM(0));
                }
            }
            CoUninitialize();
            return;
        }

        let ctrl = match AppController::new() {
            Ok(c) => c,
            Err(_) => {
                CoUninitialize();
                return;
            }
        };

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
        let icon = load_app_icon();

        let host_state = Box::new(TrayHostState {
            ctrl: ctrl.clone(),
            main_hwnd,
            activate_msg,
            taskbar_created_msg,
            icon,
        });
        SetWindowLongPtrW(tray_hwnd, GWLP_USERDATA, Box::into_raw(host_state) as isize);

        add_tray_icon(tray_hwnd, icon);
        let _ = AddClipboardFormatListener(tray_hwnd);

        // Register Global Hotkeys (Open, Plain-Text Paste, Queue Paste)
        {
            let sm = ctrl.settings.lock().unwrap();
            let s = sm.settings();
            if s.hotkey_vk != 0 {
                let _ = RegisterHotKey(tray_hwnd, HK_OPEN, HOT_KEY_MODIFIERS(s.hotkey_modifiers), s.hotkey_vk);
            }
            if s.plain_paste_vk != 0 {
                let _ = RegisterHotKey(tray_hwnd, HK_PLAIN, HOT_KEY_MODIFIERS(s.plain_paste_modifiers), s.plain_paste_vk);
            }
            if s.queue_paste_vk != 0 {
                let _ = RegisterHotKey(tray_hwnd, HK_QUEUE, HOT_KEY_MODIFIERS(s.queue_paste_modifiers), s.queue_paste_vk);
            }
        }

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
                    HK_OPEN => toggle_main_window(st.main_hwnd),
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
                    if let Ok(menu) = CreatePopupMenu() {
                        let add = |id: usize, txt: &str| {
                            let w = to_wide_null(txt);
                            let _ = AppendMenuW(menu, MF_STRING, id, PCWSTR(w.as_ptr()));
                        };
                        let paused = st.ctrl.settings.lock().unwrap().settings().capture_paused;
                        add(1, "Open DittoFluent (Ctrl+`)");
                        add(2, if paused { "Resume Clipboard Capture" } else { "Pause Clipboard Capture" });
                        add(3, "Paste Next from Queue (Ctrl+Alt+V)");
                        let _ = AppendMenuW(menu, MF_SEPARATOR, 0, PCWSTR::null());
                        add(4, "Settings…");
                        add(5, "Offline AI & OCR…");
                        add(6, "Check for Updates…");
                        add(7, "Trim RAM Now");
                        let _ = AppendMenuW(menu, MF_SEPARATOR, 0, PCWSTR::null());
                        add(9, "Quit DittoFluent");

                        let mut pt = POINT::default();
                        let _ = GetCursorPos(&mut pt);
                        let _ = SetForegroundWindow(hwnd);
                        let cmd = TrackPopupMenu(menu, TPM_LEFTALIGN | TPM_BOTTOMALIGN | TPM_RETURNCMD, pt.x, pt.y, 0, hwnd, None).0 as usize;
                        let _ = DestroyMenu(menu);

                        match cmd {
                            1 => show_main_window(st.main_hwnd),
                            2 => {
                                let mut sm = st.ctrl.settings.lock().unwrap();
                                sm.settings_mut().capture_paused = !sm.settings().capture_paused;
                                sm.save();
                                let _ = PostMessageW(st.main_hwnd, WM_APP_REFRESH_CLIPS, WPARAM(0), LPARAM(0));
                            }
                            3 => { st.ctrl.paste_next_from_queue(); }
                            4 => { let _ = PostMessageW(st.main_hwnd, WM_APP_OPEN_SETTINGS, WPARAM(0), LPARAM(0)); }
                            5 => { let _ = PostMessageW(st.main_hwnd, WM_APP_OPEN_SETTINGS, WPARAM(6), LPARAM(0)); }
                            6 => { let _ = PostMessageW(st.main_hwnd, WM_APP_OPEN_SETTINGS, WPARAM(7), LPARAM(0)); }
                            7 => tray_hotkey::trim_working_set(),
                            9 => {
                                hide_main_window(st.main_hwnd);
                                PostQuitMessage(0);
                            }
                            _ => {}
                        }
                    }
                }
                return LRESULT(0);
            }
            WM_DESTROY => {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                drop(Box::from_raw(ptr));
                return LRESULT(0);
            }
            _ => {}
        }
    }
    DefWindowProcW(hwnd, msg, wparam, lparam)
}
