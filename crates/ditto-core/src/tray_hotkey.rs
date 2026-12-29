use crate::settings::to_wide_null;
use std::sync::atomic::{AtomicIsize, Ordering};
use windows::core::PCWSTR;
use windows::Win32::Foundation::{CloseHandle, HANDLE, HWND};
use windows::Win32::Security::{GetTokenInformation, TokenElevation, TOKEN_ELEVATION, TOKEN_QUERY};
use windows::Win32::System::ProcessStatus::{GetProcessMemoryInfo, PROCESS_MEMORY_COUNTERS_EX};
use windows::Win32::System::Threading::{
    GetCurrentProcess, OpenProcess, OpenProcessToken, SetProcessWorkingSetSize,
    PROCESS_QUERY_LIMITED_INFORMATION,
};
use windows::Win32::UI::Shell::ShellExecuteW;
use windows::Win32::UI::WindowsAndMessaging::{
    GetClassNameW, GetForegroundWindow, GetWindowThreadProcessId, IsWindow, IsWindowVisible,
    SW_SHOWNORMAL,
};

static LAST_EXTERNAL_HWND: AtomicIsize = AtomicIsize::new(0);

pub fn is_real_external_target_window(hwnd: HWND) -> bool {
    if hwnd.0.is_null() {
        return false;
    }
    unsafe {
        if !IsWindow(hwnd).as_bool() || !IsWindowVisible(hwnd).as_bool() {
            return false;
        }
        let mut pid = 0u32;
        GetWindowThreadProcessId(hwnd, Some(&mut pid));
        if pid == 0 || pid == std::process::id() {
            return false;
        }
        let mut cls = [0u16; 64];
        let n = GetClassNameW(hwnd, &mut cls);
        if n > 0 {
            let name = String::from_utf16_lossy(&cls[..n as usize]);
            if matches!(
                name.as_str(),
                "Shell_TrayWnd" | "Shell_SecondaryTrayWnd" | "Progman" | "WorkerW" | "NotifyIconOverflowWindow"
            ) {
                return false;
            }
        }
        true
    }
}

pub fn capture_external_foreground() {
    let fg = unsafe { GetForegroundWindow() };
    if is_real_external_target_window(fg) {
        LAST_EXTERNAL_HWND.store(fg.0 as isize, Ordering::Relaxed);
    }
}

pub fn remember_external_foreground(hwnd: HWND) {
    if is_real_external_target_window(hwnd) {
        LAST_EXTERNAL_HWND.store(hwnd.0 as isize, Ordering::Relaxed);
    }
}

pub fn last_external_foreground() -> HWND {
    let raw = LAST_EXTERNAL_HWND.load(Ordering::Relaxed);
    HWND(raw as *mut _)
}

pub fn resolve_paste_target_window() -> HWND {
    let fg = unsafe { GetForegroundWindow() };
    if is_real_external_target_window(fg) {
        return fg;
    }
    let last = last_external_foreground();
    if is_real_external_target_window(last) {
        return last;
    }
    HWND::default()
}

pub fn trim_working_set() {
    unsafe {
        let _ = SetProcessWorkingSetSize(GetCurrentProcess(), usize::MAX, usize::MAX);
    }
}

pub fn get_process_memory_mb() -> (f64, f64) {
    unsafe {
        let mut pmc = PROCESS_MEMORY_COUNTERS_EX {
            cb: std::mem::size_of::<PROCESS_MEMORY_COUNTERS_EX>() as u32,
            ..Default::default()
        };
        if GetProcessMemoryInfo(
            GetCurrentProcess(),
            &mut pmc as *mut PROCESS_MEMORY_COUNTERS_EX as *mut _,
            pmc.cb,
        )
        .is_ok()
        {
            return (
                pmc.WorkingSetSize as f64 / (1024.0 * 1024.0),
                pmc.PrivateUsage as f64 / (1024.0 * 1024.0),
            );
        }
    }
    (0.0, 0.0)
}

pub fn is_current_process_elevated() -> bool {
    unsafe {
        let mut htok = HANDLE::default();
        if OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &mut htok).is_err() {
            return false;
        }
        let mut elev = TOKEN_ELEVATION::default();
        let mut ret = 0u32;
        let ok = GetTokenInformation(
            htok,
            TokenElevation,
            Some(&mut elev as *mut TOKEN_ELEVATION as *mut _),
            std::mem::size_of::<TOKEN_ELEVATION>() as u32,
            &mut ret,
        )
        .is_ok();
        let _ = CloseHandle(htok);
        ok && elev.TokenIsElevated != 0
    }
}

pub fn is_window_elevated(hwnd: HWND) -> bool {
    if hwnd.0.is_null() {
        return false;
    }
    unsafe {
        let mut pid = 0u32;
        GetWindowThreadProcessId(hwnd, Some(&mut pid));
        if pid == 0 {
            return false;
        }
        let Ok(hproc) = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, pid) else {
            // Access denied on an unelevated caller typically means target is elevated
            return true;
        };
        let mut htok = HANDLE::default();
        let elevated = if OpenProcessToken(hproc, TOKEN_QUERY, &mut htok).is_ok() {
            let mut elev = TOKEN_ELEVATION::default();
            let mut ret = 0u32;
            let ok = GetTokenInformation(
                htok,
                TokenElevation,
                Some(&mut elev as *mut TOKEN_ELEVATION as *mut _),
                std::mem::size_of::<TOKEN_ELEVATION>() as u32,
                &mut ret,
            )
            .is_ok();
            let _ = CloseHandle(htok);
            ok && elev.TokenIsElevated != 0
        } else {
            true
        };
        let _ = CloseHandle(hproc);
        elevated
    }
}

pub fn relaunch_elevated(show_window: bool) -> bool {
    let Ok(exe) = std::env::current_exe() else {
        return false;
    };
    let verb = to_wide_null("runas");
    let file = to_wide_null(&exe.to_string_lossy());
    let params = to_wide_null(if show_window { "--elevated-handoff" } else { "--minimized --elevated-handoff" });
    unsafe {
        let res = ShellExecuteW(
            HWND::default(),
            PCWSTR(verb.as_ptr()),
            PCWSTR(file.as_ptr()),
            PCWSTR(params.as_ptr()),
            PCWSTR::null(),
            SW_SHOWNORMAL,
        );
        (res.0 as isize) > 32
    }
}
