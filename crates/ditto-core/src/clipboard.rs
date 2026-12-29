use crate::db::{compute_crc32, make_preview_title, now_epoch, Database};
use crate::image_ops::{encode_dib_to_png, peek_dimensions, png_to_cf_dib};
use crate::models::{ClipFormatBlob, PasteTransform};
use crate::ocr::contains_sensitive_secret;
use crate::settings::{to_wide_null, SettingsManager};
use crate::transforms::{apply_transform, expand_snippet_variables};
use std::path::Path;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;
use windows::core::{PCWSTR, PWSTR};
use windows::Win32::Foundation::{CloseHandle, GlobalFree, HANDLE, HGLOBAL, HWND};
use windows::Win32::System::DataExchange::{
    CloseClipboard, EmptyClipboard, GetClipboardData, GetClipboardOwner, GetClipboardSequenceNumber,
    IsClipboardFormatAvailable, OpenClipboard, RegisterClipboardFormatW, SetClipboardData,
};
use windows::Win32::System::Memory::{GlobalAlloc, GlobalLock, GlobalSize, GlobalUnlock, GMEM_MOVEABLE};
use windows::Win32::System::Threading::{
    OpenProcess, QueryFullProcessImageNameW, PROCESS_NAME_WIN32, PROCESS_QUERY_LIMITED_INFORMATION,
};
use windows::Win32::UI::Input::KeyboardAndMouse::{
    GetAsyncKeyState, SendInput, INPUT, INPUT_0, INPUT_KEYBOARD, KEYBDINPUT, KEYEVENTF_EXTENDEDKEY,
    KEYEVENTF_KEYUP, VIRTUAL_KEY, VK_CONTROL, VK_INSERT, VK_LCONTROL, VK_LMENU, VK_LSHIFT,
    VK_LWIN, VK_MENU, VK_RCONTROL, VK_RMENU, VK_RSHIFT, VK_RWIN, VK_SHIFT, VK_V,
};
use windows::Win32::UI::WindowsAndMessaging::{
    GetForegroundWindow, GetWindowThreadProcessId, IsIconic, IsWindow, SetForegroundWindow,
    ShowWindow, SW_RESTORE,
};

const CF_TEXT: u32 = 1;
const CF_DIB: u32 = 8;
const CF_UNICODETEXT: u32 = 13;
const CF_HDROP: u32 = 15;

pub struct ClipboardEngine {
    db: Arc<Database>,
    settings: Arc<Mutex<SettingsManager>>,
    suppress_next_capture: AtomicBool,
    last_seq: Mutex<u32>,
    fmt_png: u32,
    fmt_html: u32,
    fmt_rtf: u32,
    fmt_exclude: u32,
    fmt_no_history: u32,
}

impl ClipboardEngine {
    pub fn new(db: Arc<Database>, settings: Arc<Mutex<SettingsManager>>) -> Self {
        let reg = |name: &str| unsafe {
            let w = to_wide_null(name);
            RegisterClipboardFormatW(PCWSTR(w.as_ptr()))
        };
        Self {
            db,
            settings,
            suppress_next_capture: AtomicBool::new(false),
            last_seq: Mutex::new(unsafe { GetClipboardSequenceNumber() }),
            fmt_png: reg("PNG"),
            fmt_html: reg("HTML Format"),
            fmt_rtf: reg("Rich Text Format"),
            fmt_exclude: reg("ExcludeClipboardContentFromMonitorProcessing"),
            fmt_no_history: reg("CanIncludeInClipboardHistory"),
        }
    }

    pub fn suppress_next(&self) {
        self.suppress_next_capture.store(true, Ordering::SeqCst);
    }

    pub fn get_process_name_for_window(hwnd: HWND) -> String {
        if hwnd.0.is_null() {
            return String::new();
        }
        unsafe {
            let mut pid = 0u32;
            GetWindowThreadProcessId(hwnd, Some(&mut pid));
            if pid == 0 {
                return String::new();
            }
            let Ok(hproc) = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, pid) else {
                return String::new();
            };
            let mut buf = [0u16; 260];
            let mut len = buf.len() as u32;
            let res = if QueryFullProcessImageNameW(hproc, PROCESS_NAME_WIN32, PWSTR(buf.as_mut_ptr()), &mut len).is_ok() {
                let full = String::from_utf16_lossy(&buf[..len as usize]);
                Path::new(&full)
                    .file_name()
                    .and_then(|s| s.to_str())
                    .unwrap_or("")
                    .to_string()
            } else {
                String::new()
            };
            let _ = CloseHandle(hproc);
            res
        }
    }

    fn open_clipboard_retry(owner: HWND) -> bool {
        for _ in 0..8 {
            if unsafe { OpenClipboard(owner).is_ok() } {
                return true;
            }
            thread::sleep(Duration::from_millis(12));
        }
        false
    }

    fn trim_utf16_null(mut bytes: Vec<u8>) -> Vec<u8> {
        if bytes.len() < 2 {
            return bytes;
        }
        let mut end = bytes.len() & !1;
        let mut i = 0;
        while i + 1 < end {
            if bytes[i] == 0 && bytes[i + 1] == 0 {
                end = i + 2;
                break;
            }
            i += 2;
        }
        bytes.truncate(end);
        bytes
    }

fn read_format_bytes(fmt: u32) -> Option<Vec<u8>> {
        unsafe {
            let h = GetClipboardData(fmt).ok()?;
            let hg = HGLOBAL(h.0);
            let sz = GlobalSize(hg);
            if sz == 0 {
                return None;
            }
            let ptr = GlobalLock(hg);
            if ptr.is_null() {
                return None;
            }
            let bytes = std::slice::from_raw_parts(ptr as *const u8, sz).to_vec();
            let _ = GlobalUnlock(hg);
            Some(bytes)
        }
    }

    fn decode_unicode(bytes: &[u8]) -> String {
        let units = bytes
            .as_chunks::<2>()
            .0
            .iter()
            .map(|pair| u16::from_le_bytes(*pair))
            .take_while(|&unit| unit != 0)
            .collect::<Vec<_>>();
        String::from_utf16_lossy(&units)
    }

    pub fn read_current_clipboard_text() -> String {
        if !Self::open_clipboard_retry(HWND::default()) {
            return String::new();
        }
        let text = Self::read_format_bytes(CF_UNICODETEXT)
            .map(|b| Self::decode_unicode(&b))
            .unwrap_or_default();
        unsafe { let _ = CloseClipboard(); }
        text
    }

    /// Captures the current Windows clipboard into SQLite if eligible. Returns `Some(clip_id)` on capture.
    pub fn capture_current_clipboard(&self, listener_hwnd: HWND) -> Option<i64> {
        let seq = unsafe { GetClipboardSequenceNumber() };
        {
            let last = self.last_seq.lock().unwrap();
            if seq == *last {
                return None;
            }
        }
        if self.suppress_next_capture.swap(false, Ordering::SeqCst) {
            *self.last_seq.lock().unwrap() = seq;
            return None;
        }

        let (paused, honor_privacy, auto_expire, expire_secs, max_bytes, png_only, dedup) = {
            let sm = self.settings.lock().unwrap();
            let s = sm.settings();
            (
                s.capture_paused,
                s.honor_privacy_formats,
                s.auto_expire_secrets,
                s.secret_expire_seconds,
                (s.max_clip_size_mb as usize).max(1) * 1024 * 1024,
                s.store_png_only_for_images,
                s.deduplicate_clips,
            )
        };
        if paused {
            *self.last_seq.lock().unwrap() = seq;
            return None;
        }

        let source_hwnd = unsafe {
            let own = GetClipboardOwner().unwrap_or_default();
            if !own.0.is_null() { own } else { GetForegroundWindow() }
        };
        let source_app = Self::get_process_name_for_window(source_hwnd);
        if self.settings.lock().unwrap().is_process_excluded(&source_app) {
            *self.last_seq.lock().unwrap() = seq;
            return None;
        }

        if !Self::open_clipboard_retry(listener_hwnd) {
            return None;
        }
        *self.last_seq.lock().unwrap() = seq;

        // Honor Windows / password-manager privacy clipboard formats
        if honor_privacy {
            let excluded = unsafe {
                (self.fmt_exclude != 0 && IsClipboardFormatAvailable(self.fmt_exclude).is_ok())
                    || (self.fmt_no_history != 0
                        && IsClipboardFormatAvailable(self.fmt_no_history).is_ok()
                        && Self::read_format_bytes(self.fmt_no_history)
                            .and_then(|b| b.get(0..4).map(|s| u32::from_le_bytes(s.try_into().unwrap()) == 0))
                            .unwrap_or(false))
            };
            if excluded {
                unsafe { let _ = CloseClipboard(); }
                return None;
            }
        }

        let mut formats: Vec<ClipFormatBlob> = Vec::new();
        let mut plain_text = String::new();
        let mut img_w = 0i32;
        let mut img_h = 0i32;

        if unsafe { IsClipboardFormatAvailable(CF_HDROP).is_ok() } {
            if let Some(b) = Self::read_format_bytes(CF_HDROP) {
                if b.len() <= max_bytes {
                    formats.push(ClipFormatBlob { format_name: "CF_HDROP".into(), data: b });
                }
            }
        }

        if unsafe { IsClipboardFormatAvailable(CF_UNICODETEXT).is_ok() } {
            if let Some(raw_b) = Self::read_format_bytes(CF_UNICODETEXT) {
                let b = Self::trim_utf16_null(raw_b);
                if b.len() <= max_bytes {
                    plain_text = Self::decode_unicode(&b);
                    if !plain_text.is_empty() {
                        formats.push(ClipFormatBlob { format_name: "CF_UNICODETEXT".into(), data: b });
                    }
                }
            }
        }

        if self.fmt_html != 0 && unsafe { IsClipboardFormatAvailable(self.fmt_html).is_ok() } {
            if let Some(b) = Self::read_format_bytes(self.fmt_html) {
                if b.len() <= max_bytes {
                    formats.push(ClipFormatBlob { format_name: "HTML Format".into(), data: b });
                }
            }
        }

        if self.fmt_rtf != 0 && unsafe { IsClipboardFormatAvailable(self.fmt_rtf).is_ok() } {
            if let Some(b) = Self::read_format_bytes(self.fmt_rtf) {
                if b.len() <= max_bytes {
                    formats.push(ClipFormatBlob { format_name: "Rich Text Format".into(), data: b });
                }
            }
        }

        let mut captured_png = false;
        if self.fmt_png != 0 && unsafe { IsClipboardFormatAvailable(self.fmt_png).is_ok() } {
            if let Some(b) = Self::read_format_bytes(self.fmt_png) {
                if b.len() <= max_bytes {
                    if let Some((w, h)) = peek_dimensions(&b, false) {
                        img_w = w;
                        img_h = h;
                    }
                    formats.push(ClipFormatBlob { format_name: "PNG".into(), data: b });
                    captured_png = true;
                }
            }
        }

        if !captured_png && unsafe { IsClipboardFormatAvailable(CF_DIB).is_ok() } {
            if let Some(dib) = Self::read_format_bytes(CF_DIB) {
                if png_only {
                    if let Some((png, w, h)) = encode_dib_to_png(&dib) {
                        if png.len() <= max_bytes {
                            img_w = w;
                            img_h = h;
                            formats.push(ClipFormatBlob { format_name: "PNG".into(), data: png });
                        }
                    }
                } else if dib.len() <= max_bytes {
                    if let Some((w, h)) = peek_dimensions(&dib, true) {
                        img_w = w;
                        img_h = h;
                    }
                    formats.push(ClipFormatBlob { format_name: "CF_DIB".into(), data: dib });
                }
            }
        }

        unsafe { let _ = CloseClipboard(); }

        if formats.is_empty() {
            return None;
        }

        let title = if let Some(hd) = formats.iter().find(|f| f.format_name == "CF_HDROP") {
            let files = crate::smart_tools::parse_hdrop_files(&hd.data);
            if files.is_empty() {
                "Copied Files".into()
            } else if files.len() == 1 {
                files[0].0.clone()
            } else {
                format!("{} (+{} more)", files[0].0, files.len() - 1)
            }
        } else if !plain_text.is_empty() {
            make_preview_title(&plain_text, 220)
        } else if img_w > 0 && img_h > 0 {
            format!("Image {} × {}", img_w, img_h)
        } else {
            formats[0].format_name.clone()
        };

        let primary_bytes = formats
            .iter()
            .find(|f| f.format_name == "CF_UNICODETEXT" || f.format_name == "PNG" || f.format_name == "CF_DIB" || f.format_name == "CF_HDROP")
            .map(|f| f.data.as_slice())
            .unwrap_or(&formats[0].data);
        let crc = compute_crc32(primary_bytes);

        let is_secret = auto_expire && !plain_text.is_empty() && contains_sensitive_secret(&plain_text);
        let expires_at = if is_secret { now_epoch() + expire_secs as i64 } else { 0 };

        let parent_id = self
            .settings
            .lock()
            .unwrap()
            .match_auto_group_rule(&source_app)
            .map(|g| self.db.find_or_create_group_by_name(&g))
            .unwrap_or(-1);

        let id = self.db.insert_clip(
            &title,
            &plain_text,
            &source_app,
            crc,
            &formats,
            img_w,
            img_h,
            dedup,
            is_secret,
            expires_at,
            parent_id,
        );
        if id > 0 { Some(id) } else { None }
    }

    pub fn set_clipboard_plain_text(&self, text: &str) -> bool {
        let utf16: Vec<u16> = text.encode_utf16().chain(std::iter::once(0)).collect();
        let bytes = unsafe { std::slice::from_raw_parts(utf16.as_ptr() as *const u8, utf16.len() * 2) };
        self.suppress_next();
        if !Self::open_clipboard_retry(HWND::default()) {
            self.suppress_next_capture.store(false, Ordering::SeqCst);
            return false;
        }
        unsafe {
            let _ = EmptyClipboard();
            let ok = put_hglobal(CF_UNICODETEXT, bytes);
            let _ = CloseClipboard();
            if ok {
                *self.last_seq.lock().unwrap() = GetClipboardSequenceNumber();
            }
            self.suppress_next_capture.store(false, Ordering::SeqCst);
            ok
        }
    }

    pub fn set_clipboard_image_png(&self, png: &[u8]) -> bool {
        self.suppress_next();
        if !Self::open_clipboard_retry(HWND::default()) {
            self.suppress_next_capture.store(false, Ordering::SeqCst);
            return false;
        }
        unsafe {
            let _ = EmptyClipboard();
            let mut ok = false;
            if self.fmt_png != 0 {
                ok |= put_hglobal(self.fmt_png, png);
            }
            if let Some(dib) = png_to_cf_dib(png) {
                ok |= put_hglobal(CF_DIB, &dib);
            }
            let _ = CloseClipboard();
            if ok {
                *self.last_seq.lock().unwrap() = GetClipboardSequenceNumber();
            }
            self.suppress_next_capture.store(false, Ordering::SeqCst);
            ok
        }
    }

    pub fn paste_plain_text_to_window(&self, text: &str, target_hwnd: HWND, send_ctrl_v: bool) -> (bool, bool) {
        if !self.set_clipboard_plain_text(text) {
            return (false, false);
        }
        if !send_ctrl_v {
            return (true, false);
        }
        self.deliver_paste_keystroke(target_hwnd)
    }

    pub fn paste_clip_to_window(
        &self,
        clip_id: i64,
        transform: PasteTransform,
        target_hwnd: HWND,
        send_ctrl_v: bool,
    ) -> (bool, bool) {
        let target_app = Self::get_process_name_for_window(target_hwnd);
        let force_plain = self.settings.lock().unwrap().should_force_plain_text(&target_app);
        let effective = if transform == PasteTransform::Default && force_plain {
            PasteTransform::PlainText
        } else {
            transform
        };

        if effective == PasteTransform::CopyImageAsBase64 {
            if let Some((raw, is_dib)) = self.db.get_clip_primary_image(clip_id) {
                let png = if is_dib {
                    encode_dib_to_png(&raw).map(|(p, _, _)| p).unwrap_or(raw)
                } else {
                    raw
                };
                let uri = crate::transforms::bytes_to_base64_data_uri(&png);
                return (self.set_clipboard_plain_text(&uri), false);
            }
            return (false, false);
        }

        if effective != PasteTransform::Default {
            let cur_clip = Self::read_current_clipboard_text();
            let raw = self.db.get_clip_plain_text(clip_id);
            let expanded = expand_snippet_variables(&raw, &cur_clip);
            let out = apply_transform(&expanded, effective);
            let res = self.paste_plain_text_to_window(&out, target_hwnd, send_ctrl_v);
            if res.0 {
                self.db.touch_last_pasted(clip_id);
            }
            return res;
        }

        // Default full-format paste (expands snippet variables if present)
        let formats = self.db.get_clip_formats(clip_id);
        if formats.is_empty() {
            return (false, false);
        }
        let plain = self.db.get_clip_plain_text(clip_id);
        if crate::transforms::has_snippet_variables(&plain) && !plain.contains("{{input:") {
            let cur = Self::read_current_clipboard_text();
            let expanded = expand_snippet_variables(&plain, &cur);
            let res = self.paste_plain_text_to_window(&expanded, target_hwnd, send_ctrl_v);
            if res.0 {
                self.db.touch_last_pasted(clip_id);
            }
            return res;
        }

        self.suppress_next();
        if !Self::open_clipboard_retry(HWND::default()) {
            self.suppress_next_capture.store(false, Ordering::SeqCst);
            return (false, false);
        }

        let mut wrote_any = false;
        unsafe {
            let _ = EmptyClipboard();
            for f in &formats {
                let fmt_id = match f.format_name.as_str() {
                    "CF_UNICODETEXT" => CF_UNICODETEXT,
                    "CF_TEXT" => CF_TEXT,
                    "CF_DIB" => CF_DIB,
                    "CF_HDROP" => CF_HDROP,
                    "PNG" => self.fmt_png,
                    "HTML Format" => self.fmt_html,
                    "Rich Text Format" => self.fmt_rtf,
                    other => {
                        let w = to_wide_null(other);
                        RegisterClipboardFormatW(PCWSTR(w.as_ptr()))
                    }
                };
                if fmt_id != 0 {
                    wrote_any |= put_hglobal(fmt_id, &f.data);
                }
                if f.format_name == "PNG" && !formats.iter().any(|x| x.format_name == "CF_DIB") {
                    if let Some(dib) = png_to_cf_dib(&f.data) {
                        wrote_any |= put_hglobal(CF_DIB, &dib);
                    }
                }
            }
            let _ = CloseClipboard();
            if wrote_any {
                *self.last_seq.lock().unwrap() = GetClipboardSequenceNumber();
            }
            self.suppress_next_capture.store(false, Ordering::SeqCst);
        }
        if !wrote_any {
            return (false, false);
        }
        self.db.touch_last_pasted(clip_id);
        if !send_ctrl_v {
            return (true, false);
        }
        self.deliver_paste_keystroke(target_hwnd)
    }

    fn deliver_paste_keystroke(&self, target_hwnd: HWND) -> (bool, bool) {
        let target_app = Self::get_process_name_for_window(target_hwnd);
        let (delay_ms, use_shift_ins) = {
            let sm = self.settings.lock().unwrap();
            (
                sm.settings().paste_delay_ms.clamp(10, 300) as u64,
                sm.should_use_shift_insert(&target_app),
            )
        };

        let target_elevated = !crate::tray_hotkey::is_current_process_elevated()
            && crate::tray_hotkey::is_window_elevated(target_hwnd);

        unsafe {
            if !target_hwnd.0.is_null() && IsWindow(target_hwnd).as_bool() {
                if IsIconic(target_hwnd).as_bool() {
                    let _ = ShowWindow(target_hwnd, SW_RESTORE);
                }
                if GetForegroundWindow() != target_hwnd {
                    let _ = SetForegroundWindow(target_hwnd);
                }
            }
        }

        // Wait briefly for user to release any held modifier keys (Alt/Shift/Ctrl/Win)
        for _ in 0..18 {
            let any_mod = unsafe {
                [VK_SHIFT, VK_CONTROL, VK_MENU, VK_LWIN, VK_RWIN]
                    .iter()
                    .any(|&vk| (GetAsyncKeyState(vk.0 as i32) as u16 & 0x8000) != 0)
            };
            if !any_mod {
                break;
            }
            thread::sleep(Duration::from_millis(12));
        }
        thread::sleep(Duration::from_millis(delay_ms));

        if target_elevated {
            return (true, true);
        }

        // Focus may have changed while modifiers were being released.
        let foreground = unsafe { GetForegroundWindow() };
        let sent = deliver_if_focused(target_hwnd, foreground, || send_paste_keys(use_shift_ins));
        (sent, false)
    }
}

unsafe fn put_hglobal(fmt: u32, data: &[u8]) -> bool {
    if data.is_empty() {
        return false;
    }
    let Ok(hmem) = GlobalAlloc(GMEM_MOVEABLE, data.len()) else {
        return false;
    };
    let ptr = GlobalLock(hmem);
    if ptr.is_null() {
        let _ = GlobalFree(hmem);
        return false;
    }
    std::ptr::copy_nonoverlapping(data.as_ptr(), ptr as *mut u8, data.len());
    let _ = GlobalUnlock(hmem);
    if SetClipboardData(fmt, HANDLE(hmem.0)).is_err() {
        let _ = GlobalFree(hmem);
        return false;
    }
    true
}

#[test]
fn synthetic_filename_payload_and_focus_loss() {
    let name = "Audit-\u{1f4cb}-2026";
    let bytes = format!("{name}\0ignored")
        .encode_utf16()
        .flat_map(u16::to_le_bytes)
        .collect::<Vec<_>>();
    let payload = ClipboardEngine::trim_utf16_null(bytes);
    assert_eq!(ClipboardEngine::decode_unicode(&payload), name);
    let target = HWND(std::ptr::dangling_mut::<u8>().cast());
    let mut edit = String::from("old");
    assert!(!deliver_if_focused(target, HWND::default(), || panic!(
        "focus lost"
    )));
    assert!(!deliver_if_focused(
        HWND::default(),
        HWND::default(),
        || panic!("no target")
    ));
    assert_eq!(edit, "old");
    assert!(deliver_if_focused(target, target, || {
        edit = ClipboardEngine::decode_unicode(&payload);
        true
    }));
    assert_eq!(edit, name);
    assert!(!deliver_if_focused(target, target, || false));
}

fn deliver_if_focused(target: HWND, foreground: HWND, send: impl FnOnce() -> bool) -> bool {
    !target.0.is_null() && target == foreground && send()
}

fn send_paste_keys(use_shift_insert: bool) -> bool {
    let make_key = |vk: VIRTUAL_KEY, up: bool, ext: bool| INPUT {
        r#type: INPUT_KEYBOARD,
        Anonymous: INPUT_0 {
            ki: KEYBDINPUT {
                wVk: vk,
                wScan: 0,
                dwFlags: (if up { KEYEVENTF_KEYUP } else { Default::default() })
                    | (if ext { KEYEVENTF_EXTENDEDKEY } else { Default::default() }),
                time: 0,
                dwExtraInfo: 0,
            },
        },
    };

    // Release any stuck modifiers first, then send Shift+Insert or Ctrl+V cleanly
    let mut seq: Vec<INPUT> = vec![
        make_key(VK_LSHIFT, true, false),
        make_key(VK_RSHIFT, true, false),
        make_key(VK_LCONTROL, true, false),
        make_key(VK_RCONTROL, true, false),
        make_key(VK_LMENU, true, false),
        make_key(VK_RMENU, true, false),
    ];
    if use_shift_insert {
        seq.push(make_key(VK_SHIFT, false, false));
        seq.push(make_key(VK_INSERT, false, true));
        seq.push(make_key(VK_INSERT, true, true));
        seq.push(make_key(VK_SHIFT, true, false));
    } else {
        seq.push(make_key(VK_CONTROL, false, false));
        seq.push(make_key(VK_V, false, false));
        seq.push(make_key(VK_V, true, false));
        seq.push(make_key(VK_CONTROL, true, false));
    }
    unsafe {
        SendInput(&seq, std::mem::size_of::<INPUT>() as i32) as usize == seq.len()
    }
}
