#![windows_subsystem = "windows"]

use sha2::{Digest, Sha256};
use std::path::{Path, PathBuf};
use std::thread;
use std::time::{Duration, Instant};
use windows::core::PCWSTR;
use windows::Win32::Foundation::{
    CloseHandle, GetLastError, ERROR_ACCESS_DENIED, ERROR_CANCELLED, ERROR_FILE_NOT_FOUND, HANDLE,
    HWND, INVALID_HANDLE_VALUE, WAIT_OBJECT_0,
};
use windows::Win32::Storage::FileSystem::{
    CreateFileW, GetFileAttributesW, GetFileInformationByHandle, ReadFile,
    BY_HANDLE_FILE_INFORMATION, FILE_ATTRIBUTE_DIRECTORY, FILE_ATTRIBUTE_REPARSE_POINT,
    FILE_FLAG_OPEN_REPARSE_POINT, FILE_GENERIC_READ, FILE_SHARE_READ, INVALID_FILE_ATTRIBUTES,
    OPEN_EXISTING,
};
use windows::Win32::System::Registry::{
    RegCloseKey, RegOpenKeyExW, RegQueryValueExW, HKEY, HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE,
    KEY_READ, KEY_WOW64_64KEY,
};
use windows::Win32::System::Threading::{
    GetExitCodeProcess, OpenEventW, OpenMutexW, OpenProcess, QueryFullProcessImageNameW, SetEvent,
    WaitForSingleObject, INFINITE, PROCESS_NAME_WIN32, PROCESS_QUERY_LIMITED_INFORMATION,
    PROCESS_SYNCHRONIZE, SYNCHRONIZATION_ACCESS_RIGHTS,
};
use windows::Win32::UI::Shell::{ShellExecuteExW, SEE_MASK_NOCLOSEPROCESS, SHELLEXECUTEINFOW};
use windows::Win32::UI::WindowsAndMessaging::{
    MessageBoxW, MB_ICONERROR, MB_ICONINFORMATION, MB_OK, SW_SHOWNORMAL,
};

const APP_UNINSTALL_KEY: &str =
    "Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{8E9E4E4B-5C12-4A42-9A56-D1770F10E972}_is1";
const SINGLE_INSTANCE_MUTEX: &str = "Local\\DittoFluent_SingleInstance_Mutex";

fn to_wide_null(s: &str) -> Vec<u16> {
    s.encode_utf16().chain(std::iter::once(0)).collect()
}

fn show_msg(title: &str, body: &str, error: bool) {
    let wt = to_wide_null(title);
    let wb = to_wide_null(body);
    let flags = MB_OK | if error { MB_ICONERROR } else { MB_ICONINFORMATION };
    unsafe {
        let _ = MessageBoxW(HWND::default(), PCWSTR(wb.as_ptr()), PCWSTR(wt.as_ptr()), flags);
    }
}

#[derive(Debug, Clone, PartialEq, Eq)]
struct UpdaterArgs {
    installer: PathBuf,
    sha256: String,
    scope: String, // "user" or "machine"
    install_dir: PathBuf,
    expected_version: String,
    parent_pid: u32,
    ready_event: Option<String>,
    quiet: bool,
}

fn parse_args(raw: &[String]) -> Result<UpdaterArgs, String> {
    let mut installer = None;
    let mut sha256 = None;
    let mut scope = None;
    let mut install_dir = None;
    let mut expected_version = None;
    let mut parent_pid = 0u32;
    let mut ready_event = None;
    let mut quiet = false;

    let mut i = 1;
    while i < raw.len() {
        let key = raw[i].as_str();
        match key {
            "--quiet" => {
                quiet = true;
                i += 1;
            }
            "--installer" | "--sha256" | "--scope" | "--dir" | "--expected-version" | "--parent-pid" | "--ready-event" => {
                let val = raw.get(i + 1).ok_or_else(|| format!("Missing value for {key}"))?;
                match key {
                    "--installer" => installer = Some(PathBuf::from(val)),
                    "--sha256" => sha256 = Some(val.trim().to_ascii_uppercase()),
                    "--scope" => scope = Some(val.trim().to_ascii_lowercase()),
                    "--dir" => install_dir = Some(PathBuf::from(val.trim_end_matches(['\\', '/']))),
                    "--expected-version" => expected_version = Some(val.trim().to_string()),
                    "--parent-pid" => {
                        parent_pid = val.parse::<u32>().map_err(|_| "Invalid --parent-pid".to_string())?;
                    }
                    "--ready-event" => {
                        let ev = val.trim();
                        if !ev.is_empty() {
                            ready_event = Some(ev.to_string());
                        }
                    }
                    _ => {}
                }
                i += 2;
            }
            other => return Err(format!("Unknown argument: {other}")),
        }
    }

    let sha = sha256.ok_or("Missing --sha256")?;
    if sha.len() != 64 || !sha.bytes().all(|b| b.is_ascii_hexdigit()) {
        return Err("Invalid SHA-256 checksum format.".into());
    }
    let sc = scope.ok_or("Missing --scope")?;
    if sc != "user" && sc != "machine" {
        return Err("--scope must be 'user' or 'machine'.".into());
    }
    let exp_ver = expected_version.ok_or("Missing --expected-version")?;
    if exp_ver.is_empty() {
        return Err("--expected-version cannot be empty.".into());
    }

    Ok(UpdaterArgs {
        installer: installer.ok_or("Missing --installer")?,
        sha256: sha,
        scope: sc,
        install_dir: install_dir.ok_or("Missing --dir")?,
        expected_version: exp_ver,
        parent_pid,
        ready_event,
        quiet,
    })
}

fn signal_ready_event(name: &str) {
    let wname = to_wide_null(name);
    // EVENT_MODIFY_STATE = 0x0002
    if let Ok(h) = unsafe { OpenEventW(SYNCHRONIZATION_ACCESS_RIGHTS(0x0002), false, PCWSTR(wname.as_ptr())) } {
        unsafe {
            let _ = SetEvent(h);
            let _ = CloseHandle(h);
        }
    }
}

fn parse_ver(s: &str) -> Vec<u32> {
    s.trim_start_matches(['v', 'V'])
        .split('.')
        .map(|p| p.parse::<u32>().unwrap_or(0))
        .collect()
}

fn is_downgrade(target: &str, current: &str) -> bool {
    let a = parse_ver(target);
    let b = parse_ver(current);
    for i in 0..a.len().max(b.len()) {
        let av = *a.get(i).unwrap_or(&0);
        let bv = *b.get(i).unwrap_or(&0);
        if av != bv {
            return av < bv;
        }
    }
    false
}

fn quote_win_arg(arg: &str) -> String {
    if !arg.is_empty() && !arg.contains([' ', '\t', '"', '\n', '\r']) {
        return arg.to_string();
    }
    let mut out = String::with_capacity(arg.len() + 2);
    out.push('"');
    let mut bs = 0usize;
    for ch in arg.chars() {
        if ch == '\\' {
            bs += 1;
        } else if ch == '"' {
            for _ in 0..(bs * 2 + 1) {
                out.push('\\');
            }
            bs = 0;
            out.push('"');
        } else {
            for _ in 0..bs {
                out.push('\\');
            }
            bs = 0;
            out.push(ch);
        }
    }
    for _ in 0..(bs * 2) {
        out.push('\\');
    }
    out.push('"');
    out
}

fn verify_no_reparse_ancestors(path: &Path) -> Result<(), String> {
    for ancestor in path.ancestors() {
        let s = ancestor.to_string_lossy();
        if s.is_empty() {
            continue;
        }
        let w = to_wide_null(&s);
        let attrs = unsafe { GetFileAttributesW(PCWSTR(w.as_ptr())) };
        if attrs == INVALID_FILE_ATTRIBUTES {
            return Err(format!("Path could not be verified: {s}"));
        }
        if attrs & FILE_ATTRIBUTE_REPARSE_POINT.0 != 0 {
            return Err(format!("Refusing path containing symlink or junction: {s}"));
        }
    }
    Ok(())
}

fn open_and_pin_verified_installer(path: &Path, expected_sha256: &str) -> Result<HANDLE, String> {
    verify_no_reparse_ancestors(path)?;
    let wfile = to_wide_null(&path.to_string_lossy());
    // FILE_SHARE_READ denies write & delete while the helper verifies and runs the installer.
    let hfile = unsafe {
        CreateFileW(
            PCWSTR(wfile.as_ptr()),
            FILE_GENERIC_READ.0,
            FILE_SHARE_READ,
            None,
            OPEN_EXISTING,
            FILE_FLAG_OPEN_REPARSE_POINT,
            None,
        )
    }
    .map_err(|_| "Could not lock installer file for verification.".to_string())?;
    if hfile == INVALID_HANDLE_VALUE || hfile.is_invalid() {
        return Err("Installer handle is invalid.".into());
    }

    let mut info = BY_HANDLE_FILE_INFORMATION::default();
    if unsafe { GetFileInformationByHandle(hfile, &mut info) }.is_err()
        || (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY.0 | FILE_ATTRIBUTE_REPARSE_POINT.0)) != 0
    {
        unsafe { let _ = CloseHandle(hfile); }
        return Err("Refusing non-regular or symlinked installer file.".into());
    }

    let mut hasher = Sha256::new();
    let mut buf = [0u8; 65536];
    let mut hdr = [0u8; 2];
    let mut hdr_len = 0usize;
    loop {
        let mut read = 0u32;
        if unsafe { ReadFile(hfile, Some(&mut buf), Some(&mut read), None) }.is_err() {
            unsafe { let _ = CloseHandle(hfile); }
            return Err("Failed reading installer for SHA-256 verification.".into());
        }
        if read == 0 {
            break;
        }
        if hdr_len < 2 {
            let take = (2 - hdr_len).min(read as usize);
            hdr[hdr_len..hdr_len + take].copy_from_slice(&buf[..take]);
            hdr_len += take;
        }
        hasher.update(&buf[..read as usize]);
    }
    if hdr_len < 2 || &hdr != b"MZ" {
        unsafe { let _ = CloseHandle(hfile); }
        return Err("Installer is not a valid Windows executable.".into());
    }
    let actual: String = hasher.finalize().iter().map(|b| format!("{:02X}", b)).collect();
    if !actual.eq_ignore_ascii_case(expected_sha256) {
        unsafe { let _ = CloseHandle(hfile); }
        return Err(format!(
            "Installer SHA-256 mismatch (expected {expected_sha256}, got {actual}). Update aborted."
        ));
    }
    Ok(hfile)
}

fn wait_for_parent_and_mutex(parent_pid: u32, timeout: Duration) -> Result<(), String> {
    let deadline = Instant::now() + timeout;
    if parent_pid != 0 {
        if let Ok(hproc) = unsafe { OpenProcess(PROCESS_SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, false, parent_pid) } {
            let rem = deadline.saturating_duration_since(Instant::now()).as_millis() as u32;
            let wait = unsafe { WaitForSingleObject(hproc, rem) };
            unsafe { let _ = CloseHandle(hproc); }
            if wait != WAIT_OBJECT_0 {
                return Err("DittoFluent did not exit in time. Please close it from the tray and retry.".into());
            }
        }
    }
    let wname = to_wide_null(SINGLE_INSTANCE_MUTEX);
    let mut access_denied = false;
    while Instant::now() < deadline {
        let m = unsafe { OpenMutexW(SYNCHRONIZATION_ACCESS_RIGHTS(0x0010_0000), false, PCWSTR(wname.as_ptr())) };
        match m {
            Ok(h) => {
                unsafe { let _ = CloseHandle(h); }
                thread::sleep(Duration::from_millis(200));
            }
            Err(_) => {
                let err = unsafe { GetLastError() };
                if err == ERROR_FILE_NOT_FOUND {
                    return Ok(());
                }
                if err == ERROR_ACCESS_DENIED {
                    // Never treat access denied as absent — an elevated instance may still hold it.
                    access_denied = true;
                }
                thread::sleep(Duration::from_millis(200));
            }
        }
    }
    if access_denied {
        Err("Access denied checking DittoFluent single-instance lock (an elevated instance may still be running).".into())
    } else {
        Err("DittoFluent single-instance lock is still held. Please exit DittoFluent and retry.".into())
    }
}

fn read_hive_install(hive: HKEY, access: windows::Win32::System::Registry::REG_SAM_FLAGS) -> Option<(String, String)> {
    let wsub = to_wide_null(APP_UNINSTALL_KEY);
    let mut hkey = HKEY::default();
    unsafe {
        if RegOpenKeyExW(hive, PCWSTR(wsub.as_ptr()), 0, access, &mut hkey).is_err() {
            return None;
        }
        let read_val = |name: &str| -> Option<String> {
            let wname = to_wide_null(name);
            let mut sz = 0u32;
            if RegQueryValueExW(hkey, PCWSTR(wname.as_ptr()), None, None, None, Some(&mut sz)).is_err() || sz < 2 {
                return None;
            }
            let mut buf = vec![0u16; (sz as usize).div_ceil(2)];
            if RegQueryValueExW(
                hkey,
                PCWSTR(wname.as_ptr()),
                None,
                None,
                Some(buf.as_mut_ptr() as *mut u8),
                Some(&mut sz),
            )
            .is_err()
            {
                return None;
            }
            let len = buf.iter().position(|&c| c == 0).unwrap_or(buf.len());
            Some(String::from_utf16_lossy(&buf[..len]))
        };
        let ver = read_val("DisplayVersion");
        let loc = read_val("InstallLocation");
        let _ = RegCloseKey(hkey);
        Some((ver?, loc?))
    }
}

fn read_installed_version(scope: &str) -> Result<(String, String), String> {
    let hkcu = read_hive_install(HKEY_CURRENT_USER, KEY_READ);
    let hklm = read_hive_install(HKEY_LOCAL_MACHINE, KEY_READ | KEY_WOW64_64KEY);
    if hkcu.is_some() && hklm.is_some() {
        return Err("Duplicate HKCU and HKLM64 DittoFluent installations detected — refusing to proceed.".into());
    }
    let chosen = if scope == "machine" { hklm } else { hkcu };
    chosen.ok_or_else(|| "Could not verify installed version metadata in the expected registry hive.".into())
}

fn relaunch_app(install_dir: &Path) -> Result<(), String> {
    let exe = install_dir.join("DittoFluent.exe");
    verify_no_reparse_ancestors(&exe)?;
    if !exe.is_file() {
        return Err(format!("Installed executable not found at {}", exe.display()));
    }
    let wverb = to_wide_null("open");
    let wfile = to_wide_null(&exe.to_string_lossy());
    let wdir = to_wide_null(&install_dir.to_string_lossy());
    let mut sei = SHELLEXECUTEINFOW {
        cbSize: std::mem::size_of::<SHELLEXECUTEINFOW>() as u32,
        fMask: SEE_MASK_NOCLOSEPROCESS,
        hwnd: HWND::default(),
        lpVerb: PCWSTR(wverb.as_ptr()),
        lpFile: PCWSTR(wfile.as_ptr()),
        lpDirectory: PCWSTR(wdir.as_ptr()),
        nShow: SW_SHOWNORMAL.0,
        ..Default::default()
    };
    unsafe { ShellExecuteExW(&mut sei) }.map_err(|_| "Could not relaunch DittoFluent.".to_string())?;
    if !sei.hProcess.is_invalid() && !sei.hProcess.0.is_null() {
        let mut buf = vec![0u16; 1024];
        let mut len = buf.len() as u32;
        let ok = unsafe {
            QueryFullProcessImageNameW(
                sei.hProcess,
                PROCESS_NAME_WIN32,
                windows::core::PWSTR(buf.as_mut_ptr()),
                &mut len,
            )
        };
        unsafe { let _ = CloseHandle(sei.hProcess); }
        if ok.is_ok() {
            let actual = String::from_utf16_lossy(&buf[..len as usize]).to_ascii_lowercase();
            let expected = exe.to_string_lossy().to_ascii_lowercase();
            if actual != expected {
                return Err(format!("Relaunched process path mismatch: expected {expected}, got {actual}"));
            }
        }
    }
    Ok(())
}

fn relaunch_note(install_dir: &Path) -> &'static str {
    if relaunch_app(install_dir).is_ok() {
        "Installed binary reopened."
    } else {
        "Could not reopen installed binary automatically."
    }
}

fn writable_log_path() -> Option<PathBuf> {
    let local = std::env::var("LOCALAPPDATA").ok()?;
    let base = PathBuf::from(local).join("DittoFluent").join("Updates");
    let _ = std::fs::create_dir_all(&base);
    verify_no_reparse_ancestors(&base).ok()?;
    let nonce = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_millis())
        .unwrap_or(0);
    let dir = base.join(format!("install-log-{}-{}", std::process::id(), nonce));
    std::fs::create_dir(&dir).ok()?;
    Some(dir.join("update-install.log"))
}

fn run(args: &UpdaterArgs) -> Result<(), String> {
    // 0. Refuse duplicate hives, mismatched/unsafe registered path, or downgrade BEFORE signaling ready.
    let (cur_ver, cur_loc) = read_installed_version(&args.scope)?;
    let norm_cur = cur_loc.trim().trim_end_matches(['\\', '/']).to_ascii_lowercase();
    let norm_dir = args.install_dir.to_string_lossy().trim_end_matches(['\\', '/']).to_ascii_lowercase();
    if norm_cur.is_empty() || !Path::new(&cur_loc).is_absolute() {
        return Err("Registered InstallLocation is empty or not absolute — refusing update.".into());
    }
    if norm_cur != norm_dir {
        return Err(format!(
            "Install path mismatch before update: registered {}, requested {}.",
            cur_loc,
            args.install_dir.display()
        ));
    }
    verify_no_reparse_ancestors(&args.install_dir)?;
    if is_downgrade(&args.expected_version, &cur_ver) {
        return Err(format!(
            "Refusing downgrade from {cur_ver} to {}.",
            args.expected_version
        ));
    }

    // 1. Verify & pin installer handle BEFORE signaling ready (fail early on bad hash).
    let pinned = open_and_pin_verified_installer(&args.installer, &args.sha256)?;

    // 2. Two-phase handshake: signal parent ONLY after installer is verified and locked.
    if let Some(ref ev) = args.ready_event {
        signal_ready_event(ev);
    }

    // 3. Wait for parent app exit and single-instance mutex release.
    if let Err(e) = wait_for_parent_and_mutex(args.parent_pid, Duration::from_secs(15)) {
        unsafe { let _ = CloseHandle(pinned); }
        return Err(e);
    }

    // 4. Build safe quoted arguments preserving exact scope & install dir. Log goes to writable %LOCALAPPDATA%.
    let mut inst_args = vec![
        "/VERYSILENT".to_string(),
        "/SUPPRESSMSGBOXES".to_string(),
        "/NORESTART".to_string(),
        "/CLOSEAPPLICATIONS".to_string(),
        if args.scope == "machine" { "/ALLUSERS".into() } else { "/CURRENTUSER".into() },
        quote_win_arg(&format!("/DIR={}", args.install_dir.to_string_lossy())),
    ];
    if let Some(lp) = writable_log_path() {
        inst_args.push(quote_win_arg(&format!("/LOG={}", lp.to_string_lossy())));
    }
    let param_str = inst_args.join(" ");

    let wverb = to_wide_null("open");
    let wfile = to_wide_null(&args.installer.to_string_lossy());
    let wparams = to_wide_null(&param_str);
    let mut sei = SHELLEXECUTEINFOW {
        cbSize: std::mem::size_of::<SHELLEXECUTEINFOW>() as u32,
        fMask: SEE_MASK_NOCLOSEPROCESS,
        hwnd: HWND::default(),
        lpVerb: PCWSTR(wverb.as_ptr()),
        lpFile: PCWSTR(wfile.as_ptr()),
        lpParameters: PCWSTR(wparams.as_ptr()),
        nShow: SW_SHOWNORMAL.0,
        ..Default::default()
    };

    let launch_res = unsafe { ShellExecuteExW(&mut sei) };
    if launch_res.is_err() {
        let err = unsafe { GetLastError() };
        unsafe { let _ = CloseHandle(pinned); }
        let note = relaunch_note(&args.install_dir);
        if err == ERROR_CANCELLED {
            return Err(format!("Update cancelled. {note}"));
        }
        return Err(format!("Could not start installer (Win32 error {}). {note}", err.0));
    }
    if sei.hProcess.is_invalid() || sei.hProcess.0.is_null() {
        unsafe { let _ = CloseHandle(pinned); }
        let note = relaunch_note(&args.install_dir);
        return Err(format!("Installer launch could not be verified (no process handle). {note}"));
    }

    // 5. Wait for installer exit while keeping installer file pinned read-only.
    unsafe { let _ = WaitForSingleObject(sei.hProcess, INFINITE); }
    let mut exit_code = 1u32;
    unsafe {
        let _ = GetExitCodeProcess(sei.hProcess, &mut exit_code);
        let _ = CloseHandle(sei.hProcess);
        let _ = CloseHandle(pinned);
    }
    if exit_code != 0 {
        let note = relaunch_note(&args.install_dir);
        return Err(format!("Installer exited with code {exit_code}. {note}"));
    }

    // 6. Verify installed version & path match expectations before declaring success.
    match read_installed_version(&args.scope) {
        Ok((ver, loc)) => {
            let norm_loc = loc.trim().trim_end_matches(['\\', '/']).to_ascii_lowercase();
            let norm_exp = args.install_dir.to_string_lossy().trim_end_matches(['\\', '/']).to_ascii_lowercase();
            if ver != args.expected_version {
                let note = relaunch_note(&args.install_dir);
                return Err(format!(
                    "Version mismatch after install: expected {}, found {ver}. {note}",
                    args.expected_version
                ));
            }
            if !norm_loc.is_empty() && norm_loc != norm_exp {
                return Err(format!(
                    "Install path mismatch after install: expected {}, found {}.",
                    args.install_dir.display(),
                    loc
                ));
            }
        }
        Err(e) => return Err(e),
    }

    // 7. Relaunch DittoFluent as the original user.
    relaunch_app(&args.install_dir)?;
    Ok(())
}

fn main() {
    let raw: Vec<String> = std::env::args().collect();
    let args = match parse_args(&raw) {
        Ok(a) => a,
        Err(e) => {
            show_msg("DittoFluent Updater", &e, true);
            std::process::exit(2);
        }
    };
    if let Err(e) = run(&args) {
        if !args.quiet {
            show_msg("DittoFluent Update Failed", &e, true);
        }
        std::process::exit(1);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_valid_args_and_rejects_bad_sha_or_scope() {
        let sha = "a".repeat(64);
        let ok = parse_args(&[
            "DittoFluentUpdater.exe".into(),
            "--installer".into(), r"C:\Temp\setup.exe".into(),
            "--sha256".into(), sha.clone(),
            "--scope".into(), "user".into(),
            "--dir".into(), r"C:\Users\Test\AppData\Local\Programs\DittoFluent\".into(),
            "--expected-version".into(), "2.0.2".into(),
            "--parent-pid".into(), "1234".into(),
        ]).unwrap();
        assert_eq!(ok.sha256, sha.to_ascii_uppercase());
        assert_eq!(ok.scope, "user");
        assert_eq!(ok.parent_pid, 1234);

        assert!(parse_args(&[
            "DittoFluentUpdater.exe".into(),
            "--installer".into(), "a.exe".into(),
            "--sha256".into(), "short".into(),
            "--scope".into(), "user".into(),
            "--dir".into(), "C:\\App".into(),
            "--expected-version".into(), "2.0.2".into(),
        ]).is_err());

        assert!(parse_args(&[
            "DittoFluentUpdater.exe".into(),
            "--installer".into(), "a.exe".into(),
            "--sha256".into(), sha,
            "--scope".into(), "invalid".into(),
            "--dir".into(), "C:\\App".into(),
            "--expected-version".into(), "2.0.2".into(),
        ]).is_err());
    }

    #[test]
    fn pin_rejects_hash_mismatch_and_holds_write_lock() {
        let path = std::env::temp_dir().join(format!("df-upd-test-{}.exe", std::process::id()));
        std::fs::write(&path, b"MZsynthetic-updater-fixture").unwrap();
        let bad = "0".repeat(64);
        assert!(open_and_pin_verified_installer(&path, &bad).is_err());

        let mut h = Sha256::new();
        h.update(b"MZsynthetic-updater-fixture");
        let good: String = h.finalize().iter().map(|b| format!("{:02X}", b)).collect();
        let pinned = open_and_pin_verified_installer(&path, &good).unwrap();
        assert!(std::fs::OpenOptions::new().write(true).open(&path).is_err());
        unsafe { let _ = CloseHandle(pinned); }
        std::fs::remove_file(&path).unwrap();
    }
}
