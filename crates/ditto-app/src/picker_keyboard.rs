//! Keyboard routing for an explicitly hotkey-opened, nonactivating picker.
//! The original foreground window retains its edit focus. Only picker navigation
//! and explicitly focused search input are handled; no global keystroke logging.
use std::sync::atomic::{AtomicBool, AtomicIsize, Ordering::Relaxed};
use windows::Win32::Foundation::{HWND, LPARAM, LRESULT, WPARAM};
use windows::Win32::UI::Input::KeyboardAndMouse::{
    GetAsyncKeyState, GetKeyboardLayout, GetKeyboardState, ToUnicodeEx,
    VK_CONTROL, VK_LWIN, VK_MENU, VK_RWIN, VK_SHIFT,
};
use windows::Win32::UI::WindowsAndMessaging::{
    CallNextHookEx, GetForegroundWindow, GetWindowThreadProcessId, IsWindow,
    IsWindowVisible, PostMessageW, SetWindowsHookExW, UnhookWindowsHookEx, HHOOK,
    KBDLLHOOKSTRUCT, WH_KEYBOARD_LL, WM_APP, WM_KEYDOWN, WM_KEYUP, WM_SYSKEYDOWN,
    WM_SYSKEYUP,
};

pub const WM_ROUTED_KEY: u32 = WM_APP + 109;
pub const WM_ROUTED_CHAR: u32 = WM_APP + 110;
pub const CTRL: usize = 1;
pub const SHIFT: usize = 2;
pub const ALT: usize = 4;

static PICKER: AtomicIsize = AtomicIsize::new(0);
static TARGET: AtomicIsize = AtomicIsize::new(0);
static SEARCH: AtomicBool = AtomicBool::new(false);
static CAPTURED: [AtomicBool; 256] = [const { AtomicBool::new(false) }; 256];

pub fn disarm() {
    TARGET.store(0, Relaxed);
    PICKER.store(0, Relaxed);
    SEARCH.store(false, Relaxed);
}

pub fn set_search(active: bool) {
    SEARCH.store(active, Relaxed);
}

pub fn active_for(hwnd: HWND) -> bool {
    let target = HWND(TARGET.load(Relaxed) as *mut _);
    PICKER.load(Relaxed) == hwnd.0 as isize
        && !target.0.is_null()
        && unsafe { IsWindow(target).as_bool() && GetForegroundWindow() == target }
}

pub fn install(picker: HWND, target: HWND) -> Option<HHOOK> {
    disarm();
    for key in &CAPTURED { key.store(false, Relaxed); }
    if target.0.is_null() || !ditto_core::tray_hotkey::is_real_external_target_window(target) {
        return None;
    }
    PICKER.store(picker.0 as isize, Relaxed);
    TARGET.store(target.0 as isize, Relaxed);
    match unsafe { SetWindowsHookExW(WH_KEYBOARD_LL, Some(keyboard_hook), None, 0) } {
        Ok(hook) => Some(hook),
        Err(_) => { disarm(); None }
    }
}
pub fn uninstall(hook: &mut HHOOK) {
    disarm();
    if !hook.is_invalid() {
        unsafe { let _ = UnhookWindowsHookEx(*hook); }
        *hook = HHOOK::default();
    }
}

#[derive(Debug, PartialEq, Eq)]
enum Route { Key, Search, Text, Pass }

fn route(vk: u32, ctrl: bool, alt: bool, win: bool, search: bool) -> Route {
    if win { return Route::Pass; }
    match vk {
        0x1B | 0x26 | 0x28 if !ctrl && !alt => Route::Key,
        0x0D if !ctrl => Route::Key,
        0x46 if ctrl && !alt => Route::Search,
        0x08 if search && !alt => Route::Key,
        0x56 if search && ctrl && !alt => Route::Key,
        _ if search && !ctrl && !alt && matches!(vk, 0x20 | 0x30..=0x5A | 0x60..=0x6F | 0xBA..=0xE2) => Route::Text,
        _ => Route::Pass,
    }
}

#[test]
fn route_is_limited_to_picker_controls_and_explicit_search() {
    assert_eq!(route(0x1B, false, false, false, false), Route::Key);
    assert_eq!(route(0x0D, false, false, false, false), Route::Key);
    assert_eq!(route(0x26, false, false, false, false), Route::Key);
    assert_eq!(route(0x41, false, false, false, false), Route::Pass);
    assert_eq!(route(0x46, true, false, false, false), Route::Search);
    assert_eq!(route(0x41, false, false, false, true), Route::Text);
    assert_eq!(route(0x56, false, false, true, true), Route::Pass); // native Win+V
    assert_eq!(route(0x09, false, true, false, true), Route::Pass); // Alt+Tab
    assert_eq!(route(0x1B, true, false, false, true), Route::Pass); // Ctrl+Esc
}

unsafe extern "system" fn keyboard_hook(code: i32, wparam: WPARAM, lparam: LPARAM) -> LRESULT {
    if code < 0 || lparam.0 == 0 {
        return CallNextHookEx(HHOOK::default(), code, wparam, lparam);
    }
    let picker = HWND(PICKER.load(Relaxed) as *mut _);
    let target = HWND(TARGET.load(Relaxed) as *mut _);
    if picker.0.is_null() || target.0.is_null() || !IsWindowVisible(picker).as_bool() {
        return CallNextHookEx(HHOOK::default(), code, wparam, lparam);
    }
    if GetForegroundWindow() != target || !IsWindow(target).as_bool() {
        disarm();
        return CallNextHookEx(HHOOK::default(), code, wparam, lparam);
    }
    let key = &*(lparam.0 as *const KBDLLHOOKSTRUCT);
    let vk = key.vkCode;
    let msg = wparam.0 as u32;
    if matches!(msg, WM_KEYUP | WM_SYSKEYUP) {
        if CAPTURED.get(vk as usize).is_some_and(|k| k.swap(false, Relaxed)) {
            return LRESULT(1);
        }
        return CallNextHookEx(HHOOK::default(), code, wparam, lparam);
    }
    if !matches!(msg, WM_KEYDOWN | WM_SYSKEYDOWN) {
        return CallNextHookEx(HHOOK::default(), code, wparam, lparam);
    }
    let down = |v: u16| (GetAsyncKeyState(v as i32) as u16 & 0x8000) != 0;
    let ctrl = down(VK_CONTROL.0);
    let shift = down(VK_SHIFT.0);
    let alt = down(VK_MENU.0);
    let win = down(VK_LWIN.0) || down(VK_RWIN.0);
    let flags = (if ctrl { CTRL } else { 0 }) | (if shift { SHIFT } else { 0 }) | (if alt { ALT } else { 0 });
    let routed = match route(vk, ctrl, alt, win, SEARCH.load(Relaxed)) {
        Route::Key => PostMessageW(picker, WM_ROUTED_KEY, WPARAM(vk as usize), LPARAM(flags as isize)).is_ok(),
        Route::Search => {
            SEARCH.store(true, Relaxed);
            PostMessageW(picker, WM_ROUTED_KEY, WPARAM(vk as usize), LPARAM(flags as isize)).is_ok()
        }
        Route::Text => {
            // Translate only explicit search input, using the target keyboard layout.
            // Bit 2 avoids mutating the system dead-key state (Windows 10+).
            let mut state = [0u8; 256];
            let _ = GetKeyboardState(&mut state);
            state[VK_SHIFT.0 as usize] = if shift { 0x80 } else { 0 };
            state[VK_CONTROL.0 as usize] = 0;
            state[VK_MENU.0 as usize] = 0;
            state[vk as usize] |= 0x80;
            let mut buf = [0u16; 8];
            let layout = GetKeyboardLayout(GetWindowThreadProcessId(target, None));
            let n = ToUnicodeEx(vk, key.scanCode, &state, &mut buf, 4, layout);
            if n > 0 {
                for c in char::decode_utf16(buf[..(n as usize).min(buf.len())].iter().copied()).flatten() {
                    if !c.is_control() {
                        let _ = PostMessageW(picker, WM_ROUTED_CHAR, WPARAM(c as usize), LPARAM(0));
                    }
                }
            }
            // Dead keys or unavailable mappings must not type into the original edit.
            true
        }
        Route::Pass => false,
    };
    if routed {
        if let Some(k) = CAPTURED.get(vk as usize) { k.store(true, Relaxed); }
        LRESULT(1)
    } else {
        CallNextHookEx(HHOOK::default(), code, wparam, lparam)
    }
}