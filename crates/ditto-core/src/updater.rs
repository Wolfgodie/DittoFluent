use crate::models::{APP_REPO_NAME, APP_REPO_OWNER, APP_VERSION};
use crate::settings::to_wide_null;
use sha2::{Digest, Sha256};
use std::fs::{self, File, OpenOptions};
use std::io::{Read, Seek, SeekFrom, Write};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};
use windows::core::PCWSTR;
use windows::Win32::Networking::WinHttp::{
    WinHttpAddRequestHeaders, WinHttpCloseHandle, WinHttpConnect, WinHttpCrackUrl, WinHttpOpen,
    WinHttpOpenRequest, WinHttpQueryDataAvailable, WinHttpQueryHeaders, WinHttpReadData,
    WinHttpReceiveResponse, WinHttpSendRequest, WinHttpSetOption, WinHttpSetTimeouts,
    URL_COMPONENTS, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_ADDREQ_FLAG_ADD,
    WINHTTP_ADDREQ_FLAG_REPLACE, WINHTTP_FLAG_SECURE, WINHTTP_OPTION_REDIRECT_POLICY,
    WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP, WINHTTP_QUERY_CONTENT_LENGTH,
    WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_QUERY_STATUS_CODE,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DownloadState {
    Idle,
    Checking,
    Downloading,
    Paused,
    Verifying,
    ReadyToInstall,
    Cancelled,
    Error,
}

#[derive(Debug, Clone, Default)]
pub struct ReleaseInfo {
    pub check_succeeded: bool,
    pub update_available: bool,
    pub latest_version: String,
    pub release_notes: String,
    pub release_url: String,
    pub asset_name: String,
    pub asset_download_url: String,
    pub asset_size_bytes: u64,
    pub expected_sha256: String,
    pub error_message: String,
}

#[derive(Debug, Clone)]
pub struct DownloadProgress {
    pub state: DownloadState,
    pub downloaded_bytes: u64,
    pub total_bytes: u64,
    pub speed_bps: f64,
    pub active_segments: usize,
    pub local_path: PathBuf,
    pub status_text: String,
}

impl Default for DownloadProgress {
    fn default() -> Self {
        Self {
            state: DownloadState::Idle,
            downloaded_bytes: 0,
            total_bytes: 0,
            speed_bps: 0.0,
            active_segments: 0,
            local_path: PathBuf::new(),
            status_text: String::new(),
        }
    }
}

struct ParsedUrl {
    host: String,
    port: u16,
    path: String,
    https: bool,
}

fn crack_url(url: &str) -> Option<ParsedUrl> {
    let wurl = to_wide_null(url);
    let mut host_buf = vec![0u16; 256];
    let mut path_buf = vec![0u16; 2048];
    let mut comps = URL_COMPONENTS {
        dwStructSize: std::mem::size_of::<URL_COMPONENTS>() as u32,
        lpszHostName: windows::core::PWSTR(host_buf.as_mut_ptr()),
        dwHostNameLength: host_buf.len() as u32,
        lpszUrlPath: windows::core::PWSTR(path_buf.as_mut_ptr()),
        dwUrlPathLength: path_buf.len() as u32,
        ..Default::default()
    };
    unsafe {
        WinHttpCrackUrl(&wurl[..wurl.len() - 1], 0, &mut comps).ok()?;
    }
    let host = String::from_utf16_lossy(&host_buf[..comps.dwHostNameLength as usize]);
    let path = String::from_utf16_lossy(&path_buf[..comps.dwUrlPathLength as usize]);
    Some(ParsedUrl {
        host,
        port: comps.nPort,
        path: if path.is_empty() { "/".into() } else { path },
        https: comps.nScheme.0 == 2, // INTERNET_SCHEME_HTTPS
    })
}

pub fn winhttp_get_string(url: &str, accept: &str) -> Result<String, String> {
    let parsed = crack_url(url).ok_or("Invalid URL")?;
    if !parsed.https {
        return Err("Refusing non-HTTPS URL.".into());
    }
    unsafe {
        let ua = to_wide_null("DittoFluent/2.0.1");
        let h_sess = WinHttpOpen(
            PCWSTR(ua.as_ptr()),
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
            PCWSTR::null(),
            PCWSTR::null(),
            0,
        );
        if h_sess.is_null() {
            return Err("WinHttpOpen failed".into());
        }
        let _ = WinHttpSetTimeouts(h_sess, 8000, 10000, 10000, 15000);
        let policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        let _ = WinHttpSetOption(
            Some(h_sess),
            WINHTTP_OPTION_REDIRECT_POLICY,
            Some(&policy.to_le_bytes()),
        );

        let whost = to_wide_null(&parsed.host);
        let h_conn = WinHttpConnect(h_sess, PCWSTR(whost.as_ptr()), parsed.port, 0);
        if h_conn.is_null() {
            let _ = WinHttpCloseHandle(h_sess);
            return Err("WinHttpConnect failed".into());
        }
        let wverb = to_wide_null("GET");
        let wpath = to_wide_null(&parsed.path);
        let flags = if parsed.https { WINHTTP_FLAG_SECURE } else { windows::Win32::Networking::WinHttp::WINHTTP_OPEN_REQUEST_FLAGS(0) };
        let h_req = WinHttpOpenRequest(
            h_conn,
            PCWSTR(wverb.as_ptr()),
            PCWSTR(wpath.as_ptr()),
            PCWSTR::null(),
            PCWSTR::null(),
            std::ptr::null(),
            flags,
        );
        if h_req.is_null() {
            let _ = WinHttpCloseHandle(h_conn);
            let _ = WinHttpCloseHandle(h_sess);
            return Err("WinHttpOpenRequest failed".into());
        }

        if !accept.is_empty() {
            let hdr = format!("Accept: {}\r\n", accept);
            let whdr = to_wide_null(&hdr);
            let _ = WinHttpAddRequestHeaders(
                h_req,
                &whdr[..whdr.len() - 1],
                WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE,
            );
        }

        let send_ok = WinHttpSendRequest(h_req, None, None, 0, 0, 0).is_ok()
            && WinHttpReceiveResponse(h_req, std::ptr::null_mut()).is_ok();
        let mut status: u32 = 0;
        let mut sz: u32 = 4;
        if send_ok {
            let _ = WinHttpQueryHeaders(
                h_req,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                PCWSTR::null(),
                Some(&mut status as *mut u32 as *mut _),
                &mut sz,
                std::ptr::null_mut(),
            );
        }

        let mut body = Vec::new();
        if send_ok && (200..300).contains(&status) {
            loop {
                let mut avail = 0u32;
                if WinHttpQueryDataAvailable(h_req, &mut avail).is_err() || avail == 0 {
                    break;
                }
                let mut chunk = vec![0u8; avail as usize];
                let mut read = 0u32;
                if WinHttpReadData(h_req, chunk.as_mut_ptr() as *mut _, avail, &mut read).is_err() || read == 0 {
                    break;
                }
                body.extend_from_slice(&chunk[..read as usize]);
                if body.len() > 8 * 1024 * 1024 {
                    break;
                }
            }
        }

        let _ = WinHttpCloseHandle(h_req);
        let _ = WinHttpCloseHandle(h_conn);
        let _ = WinHttpCloseHandle(h_sess);

        if !send_ok || !(200..300).contains(&status) {
            return Err(format!("HTTP error {}", status));
        }
        Ok(String::from_utf8_lossy(&body).into_owned())
    }
}

fn winhttp_head_content_length(url: &str) -> (u64, bool) {
    let Some(parsed) = crack_url(url) else {
        return (0, false);
    };
    if !parsed.https {
        return (0, false);
    }
    unsafe {
        let ua = to_wide_null("DittoFluent/2.0.1");
        let h_sess = WinHttpOpen(PCWSTR(ua.as_ptr()), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, PCWSTR::null(), PCWSTR::null(), 0);
        if h_sess.is_null() {
            return (0, false);
        }
        let _ = WinHttpSetTimeouts(h_sess, 8000, 10000, 10000, 15000);
        let policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        let _ = WinHttpSetOption(Some(h_sess), WINHTTP_OPTION_REDIRECT_POLICY, Some(&policy.to_le_bytes()));
        let whost = to_wide_null(&parsed.host);
        let h_conn = WinHttpConnect(h_sess, PCWSTR(whost.as_ptr()), parsed.port, 0);
        if h_conn.is_null() {
            let _ = WinHttpCloseHandle(h_sess);
            return (0, false);
        }
        let wverb = to_wide_null("GET");
        let wpath = to_wide_null(&parsed.path);
        let flags = if parsed.https { WINHTTP_FLAG_SECURE } else { windows::Win32::Networking::WinHttp::WINHTTP_OPEN_REQUEST_FLAGS(0) };
        let h_req = WinHttpOpenRequest(h_conn, PCWSTR(wverb.as_ptr()), PCWSTR(wpath.as_ptr()), PCWSTR::null(), PCWSTR::null(), std::ptr::null(), flags);
        if h_req.is_null() {
            let _ = WinHttpCloseHandle(h_conn);
            let _ = WinHttpCloseHandle(h_sess);
            return (0, false);
        }
        let rng = to_wide_null("Range: bytes=0-0\r\n");
        let _ = WinHttpAddRequestHeaders(h_req, &rng[..rng.len() - 1], WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);

        let mut total = 0u64;
        let mut supports_range = false;
        if WinHttpSendRequest(h_req, None, None, 0, 0, 0).is_ok()
            && WinHttpReceiveResponse(h_req, std::ptr::null_mut()).is_ok()
        {
            let mut status = 0u32;
            let mut sz = 4u32;
            let _ = WinHttpQueryHeaders(
                h_req,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                PCWSTR::null(),
                Some(&mut status as *mut u32 as *mut _),
                &mut sz,
                std::ptr::null_mut(),
            );
            if status == 206 {
                supports_range = true;
                // Parse Content-Range: bytes 0-0/TOTAL
                let mut cr_buf = vec![0u16; 128];
                let mut cr_bytes = (cr_buf.len() * 2) as u32;
                let cr_name = to_wide_null("Content-Range");
                if WinHttpQueryHeaders(
                    h_req,
                    windows::Win32::Networking::WinHttp::WINHTTP_QUERY_CUSTOM,
                    PCWSTR(cr_name.as_ptr()),
                    Some(cr_buf.as_mut_ptr() as *mut _),
                    &mut cr_bytes,
                    std::ptr::null_mut(),
                )
                .is_ok()
                {
                    let cr = String::from_utf16_lossy(&cr_buf[..(cr_bytes as usize / 2)]);
                    if let Some((_, tot)) = cr.split_once('/') {
                        total = tot.trim().parse::<u64>().unwrap_or(0);
                    }
                }
            } else if status == 200 {
                let mut cl_buf = vec![0u16; 64];
                let mut cl_bytes = (cl_buf.len() * 2) as u32;
                if WinHttpQueryHeaders(
                    h_req,
                    WINHTTP_QUERY_CONTENT_LENGTH,
                    PCWSTR::null(),
                    Some(cl_buf.as_mut_ptr() as *mut _),
                    &mut cl_bytes,
                    std::ptr::null_mut(),
                )
                .is_ok()
                {
                    let cl = String::from_utf16_lossy(&cl_buf[..(cl_bytes as usize / 2)]);
                    total = cl.trim().parse::<u64>().unwrap_or(0);
                }
            }
        }
        let _ = WinHttpCloseHandle(h_req);
        let _ = WinHttpCloseHandle(h_conn);
        let _ = WinHttpCloseHandle(h_sess);
        (total, supports_range)
    }
}

pub fn verify_downloaded_magic(path: &Path) -> Result<(), String> {
    let mut f = File::open(path).map_err(|_| "Downloaded file could not be opened.".to_string())?;
    let mut hdr = [0u8; 8];
    let n = f.read(&mut hdr).map_err(|_| "Downloaded file is empty.".to_string())?;
    if n < 4 {
        return Err("Downloaded file is incomplete.".into());
    }
    let ext = path
        .extension()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    match ext.as_str() {
        "exe" => {
            if &hdr[0..2] != b"MZ" {
                return Err("Downloaded installer is not a valid Windows executable.".into());
            }
        }
        "zip" => {
            if &hdr[0..4] != b"PK\x03\x04" {
                return Err("Downloaded archive is not a valid ZIP file.".into());
            }
        }
        "gguf" => {
            if &hdr[0..4] != b"GGUF" {
                return Err("Downloaded AI model failed GGUF format verification.".into());
            }
        }
        _ => {
            let head = String::from_utf8_lossy(&hdr[..n]).to_ascii_lowercase();
            if head.starts_with("<!doc") || head.starts_with("<html") {
                return Err("Server returned an HTML error page instead of the requested file.".into());
            }
        }
    }
    Ok(())
}

pub fn compute_file_sha256(path: &Path) -> Option<String> {
    let mut f = File::open(path).ok()?;
    let mut hasher = Sha256::new();
    let mut buf = [0u8; 65536];
    loop {
        let n = f.read(&mut buf).ok()?;
        if n == 0 {
            break;
        }
        hasher.update(&buf[..n]);
    }
    let digest = hasher.finalize();
    Some(digest.iter().map(|b| format!("{:02X}", b)).collect())
}

pub(crate) fn asset_digest(asset: &serde_json::Value) -> Option<&str> {
    asset
        .get("digest")?
        .as_str()?
        .strip_prefix("sha256:")
        .filter(|d| d.len() == 64 && d.bytes().all(|b| b.is_ascii_hexdigit()))
}

fn digest_matches(path: &Path, expected: &str) -> bool {
    compute_file_sha256(path).is_some_and(|actual| actual.eq_ignore_ascii_case(expected))
}

fn requires_digest(name: &str) -> bool {
    let lower = name.to_ascii_lowercase();
    lower.ends_with(".exe") || lower.ends_with(".zip")
}

pub fn extract_sha256_for_asset(notes: &str, asset_name: &str) -> String {
    let find_hex = |line: &str| -> Option<String> {
        line.split(|c: char| !c.is_ascii_hexdigit())
            .find(|tok| tok.len() == 64 && tok.bytes().all(|b| b.is_ascii_hexdigit()))
            .map(|tok| tok.to_ascii_uppercase())
    };
    if notes.trim().len() == 64 {
        return find_hex(notes.trim()).unwrap_or_default();
    }
    notes
        .lines()
        .find_map(|line| {
            let matches = line
                .split(|c: char| !c.is_ascii_alphanumeric() && !".-_".contains(c))
                .any(|name| !name.is_empty() && name.eq_ignore_ascii_case(asset_name));
            matches.then(|| find_hex(line)).flatten()
        })
        .unwrap_or_default()
}

pub fn is_newer_version(latest: &str, current: &str) -> bool {
    let parse = |s: &str| -> Vec<u32> {
        s.trim_start_matches(['v', 'V'])
            .split('.')
            .map(|p| p.parse::<u32>().unwrap_or(0))
            .collect()
    };
    let a = parse(latest);
    let b = parse(current);
    for i in 0..a.len().max(b.len()) {
        let av = *a.get(i).unwrap_or(&0);
        let bv = *b.get(i).unwrap_or(&0);
        if av != bv {
            return av > bv;
        }
    }
    false
}

pub fn check_latest_github_release() -> ReleaseInfo {
    let url = format!("https://api.github.com/repos/{}/{}/releases/latest", APP_REPO_OWNER, APP_REPO_NAME);
    let body = match winhttp_get_string(&url, "application/vnd.github+json") {
        Ok(b) => b,
        Err(e) => {
            return ReleaseInfo {
                error_message: format!("Could not check GitHub Releases ({})", e),
                ..Default::default()
            };
        }
    };
    let Ok(val) = serde_json::from_str::<serde_json::Value>(&body) else {
        return ReleaseInfo {
            error_message: "Invalid release response from GitHub.".into(),
            ..Default::default()
        };
    };

    let tag = val.get("tag_name").and_then(|v| v.as_str()).unwrap_or("").to_string();
    let notes = val.get("body").and_then(|v| v.as_str()).unwrap_or("").to_string();
    let html_url = val.get("html_url").and_then(|v| v.as_str()).unwrap_or("").to_string();

    let mut asset_name = String::new();
    let mut asset_url = String::new();
    let mut asset_size = 0u64;
    let mut digest = None;
    if let Some(assets) = val.get("assets").and_then(|v| v.as_array()) {
        for a in assets {
            let name = a.get("name").and_then(|v| v.as_str()).unwrap_or("");
            if name.to_ascii_lowercase().ends_with(".exe") {
                asset_name = name.to_string();
                digest = asset_digest(a);
                asset_url = a.get("browser_download_url").and_then(|v| v.as_str()).unwrap_or("").to_string();
                asset_size = a.get("size").and_then(|v| v.as_u64()).unwrap_or(0);
                break;
            }
        }
    }

    ReleaseInfo {
        check_succeeded: true,
        update_available: is_newer_version(&tag, APP_VERSION),
        latest_version: tag.trim_start_matches(['v', 'V']).to_string(),
        expected_sha256: digest.map(str::to_ascii_uppercase).unwrap_or_else(|| extract_sha256_for_asset(&notes, &asset_name)),
        release_notes: notes,
        release_url: html_url,
        asset_name,
        asset_download_url: asset_url,
        asset_size_bytes: asset_size,
        error_message: String::new(),
    }
}

/// Multi-segment HTTP Range downloader with Pause / Resume / Cancel + Magic & SHA-256 verification
pub struct MultiSegmentDownloader {
    download_dir: PathBuf,
    progress: Arc<Mutex<DownloadProgress>>,
    paused: Arc<AtomicBool>,
    cancelled: Arc<AtomicBool>,
}

impl MultiSegmentDownloader {
    pub fn new(download_dir: PathBuf) -> Self {
        let _ = fs::create_dir_all(&download_dir);
        Self {
            download_dir,
            progress: Arc::new(Mutex::new(DownloadProgress::default())),
            paused: Arc::new(AtomicBool::new(false)),
            cancelled: Arc::new(AtomicBool::new(false)),
        }
    }

    pub fn progress(&self) -> DownloadProgress {
        self.progress.lock().unwrap().clone()
    }

    pub fn pause(&self) {
        self.paused.store(true, Ordering::SeqCst);
        let mut p = self.progress.lock().unwrap();
        if p.state == DownloadState::Downloading {
            p.state = DownloadState::Paused;
            p.status_text = "Download paused".into();
        }
    }

    pub fn resume(&self) {
        self.paused.store(false, Ordering::SeqCst);
        let mut p = self.progress.lock().unwrap();
        if p.state == DownloadState::Paused {
            p.state = DownloadState::Downloading;
            p.status_text = "Resuming download…".into();
        }
    }

    pub fn cancel(&self) {
        self.cancelled.store(true, Ordering::SeqCst);
        self.paused.store(false, Ordering::SeqCst);
    }

    pub fn start_download<F>(
        &self,
        url: String,
        file_name: String,
        approx_bytes: u64,
        expected_sha256: String,
        segments: usize,
        on_update: F,
    ) where
        F: Fn(DownloadProgress) + Send + Sync + 'static,
    {
        {
            let cur_state = self.progress.lock().unwrap().state;
            if matches!(
                cur_state,
                DownloadState::Downloading | DownloadState::Paused | DownloadState::Verifying
            ) {
                return;
            }
        }
        if requires_digest(&file_name)
            && (expected_sha256.len() != 64 || !expected_sha256.bytes().all(|b| b.is_ascii_hexdigit()))
        {
            let error = DownloadProgress {
                state: DownloadState::Error,
                status_text: "Missing or invalid SHA-256. Download blocked.".into(),
                ..Default::default()
            };
            *self.progress.lock().unwrap() = error.clone();
            on_update(error);
            return;
        }
        self.cancelled.store(false, Ordering::SeqCst);
        self.paused.store(false, Ordering::SeqCst);

        let dest = self.download_dir.join(&file_name);
        let part = self.download_dir.join(format!("{}.part", file_name));
        let prog = self.progress.clone();
        let paused = self.paused.clone();
        let cancelled = self.cancelled.clone();
        let cb = Arc::new(on_update);

        {
            let mut p = prog.lock().unwrap();
            *p = DownloadProgress {
                state: DownloadState::Downloading,
                downloaded_bytes: 0,
                total_bytes: approx_bytes,
                speed_bps: 0.0,
                active_segments: segments.clamp(1, 16),
                local_path: dest.clone(),
                status_text: format!("Connecting to download {}…", file_name),
            };
            cb(p.clone());
        }

        thread::spawn(move || {
            let (head_total, supports_range) = winhttp_head_content_length(&url);
            let total = if head_total > 0 { head_total } else { approx_bytes };
            let seg_count = if supports_range && total > 512 * 1024 {
                segments.clamp(1, 16)
            } else {
                1
            };

            // Pre-allocate .part file
            if let Ok(f) = OpenOptions::new().create(true).write(true).truncate(true).open(&part) {
                if total > 0 {
                    let _ = f.set_len(total);
                }
            } else {
                let mut p = prog.lock().unwrap();
                p.state = DownloadState::Error;
                p.status_text = "Could not create download file in storage folder.".into();
                cb(p.clone());
                return;
            }

            let downloaded = Arc::new(AtomicU64::new(0));
            let failed = Arc::new(AtomicBool::new(false));
            let err_msg = Arc::new(Mutex::new(String::new()));
            let start_time = Instant::now();

            // Progress reporter thread
            let rep_done = Arc::new(AtomicBool::new(false));
            let rep_handle = {
                let rep_done = rep_done.clone();
                let downloaded = downloaded.clone();
                let prog = prog.clone();
                let paused = paused.clone();
                let cb = cb.clone();
                thread::spawn(move || {
                    while !rep_done.load(Ordering::Relaxed) {
                        thread::sleep(Duration::from_millis(180));
                        let dl = downloaded.load(Ordering::Relaxed);
                        let elapsed = start_time.elapsed().as_secs_f64().max(0.05);
                        let mut p = prog.lock().unwrap();
                        if p.state == DownloadState::Downloading || p.state == DownloadState::Paused {
                            p.downloaded_bytes = dl;
                            p.total_bytes = total.max(dl);
                            p.speed_bps = if paused.load(Ordering::Relaxed) { 0.0 } else { dl as f64 / elapsed };
                            p.active_segments = seg_count;
                            if !paused.load(Ordering::Relaxed) {
                                p.status_text = format!(
                                    "{:.1} / {:.1} MB · {:.1} MB/s",
                                    dl as f64 / 1_048_576.0,
                                    total.max(dl) as f64 / 1_048_576.0,
                                    p.speed_bps / 1_048_576.0
                                );
                            }
                            cb(p.clone());
                        }
                    }
                })
            };

            let mut workers = Vec::new();
            let chunk_size = if seg_count > 1 { total.div_ceil(seg_count as u64) } else { total };
            for i in 0..seg_count {
                let s_start = i as u64 * chunk_size;
                let s_end = if seg_count == 1 {
                    0
                } else {
                    ((i as u64 + 1) * chunk_size - 1).min(total.saturating_sub(1))
                };
                if seg_count > 1 && s_start > s_end {
                    continue;
                }
                let url = url.clone();
                let part = part.clone();
                let downloaded = downloaded.clone();
                let paused = paused.clone();
                let cancelled = cancelled.clone();
                let failed = failed.clone();
                let err_msg = err_msg.clone();

                workers.push(thread::spawn(move || {
                    if let Err(e) = download_range_segment(
                        &url,
                        &part,
                        s_start..=s_end,
                        seg_count > 1,
                        &downloaded,
                        &paused,
                        &cancelled,
                    ) {
                        if !cancelled.load(Ordering::Relaxed) {
                            failed.store(true, Ordering::SeqCst);
                            let mut em = err_msg.lock().unwrap();
                            if em.is_empty() {
                                *em = e;
                            }
                        }
                    }
                }));
            }

            for w in workers {
                let _ = w.join();
            }
            rep_done.store(true, Ordering::SeqCst);
            let _ = rep_handle.join();

            if cancelled.load(Ordering::Relaxed) {
                let _ = fs::remove_file(&part);
                let mut p = prog.lock().unwrap();
                p.state = DownloadState::Cancelled;
                p.status_text = "Download cancelled".into();
                cb(p.clone());
                return;
            }
            if failed.load(Ordering::Relaxed) {
                let _ = fs::remove_file(&part);
                let mut p = prog.lock().unwrap();
                p.state = DownloadState::Error;
                p.status_text = err_msg.lock().unwrap().clone();
                cb(p.clone());
                return;
            }

            {
                let mut p = prog.lock().unwrap();
                p.state = DownloadState::Verifying;
                p.status_text = "Verifying file integrity…".into();
                cb(p.clone());
            }

            if !expected_sha256.is_empty() && !digest_matches(&part, &expected_sha256) {
                let _ = fs::remove_file(&part);
                let mut p = prog.lock().unwrap();
                p.state = DownloadState::Error;
                p.status_text = "Downloaded file failed SHA-256 verification.".into();
                cb(p.clone());
                return;
            }

            if fs::rename(&part, &dest).is_err() {
                let _ = fs::remove_file(&part);
                let mut p = prog.lock().unwrap();
                p.state = DownloadState::Error;
                p.status_text = "Could not finalize downloaded file.".into();
                cb(p.clone());
                return;
            }

            if let Err(e) = verify_downloaded_magic(&dest) {
                let _ = fs::remove_file(&dest);
                let mut p = prog.lock().unwrap();
                p.state = DownloadState::Error;
                p.status_text = e;
                cb(p.clone());
                return;
            }


            let mut p = prog.lock().unwrap();
            p.state = DownloadState::ReadyToInstall;
            p.downloaded_bytes = p.total_bytes.max(downloaded.load(Ordering::Relaxed));
            p.local_path = dest;
            p.status_text = "Download verified and ready".into();
            cb(p.clone());
        });
    }
}

fn download_range_segment(
    url: &str,
    part_path: &Path,
    range: std::ops::RangeInclusive<u64>,
    use_range: bool,
    downloaded: &AtomicU64,
    paused: &AtomicBool,
    cancelled: &AtomicBool,
) -> Result<(), String> {
    let (start, end) = range.into_inner();
    let parsed = crack_url(url).ok_or("Invalid download URL")?;
    if !parsed.https {
        return Err("Refusing non-HTTPS download URL.".into());
    }
    let mut file = OpenOptions::new()
        .write(true)
        .open(part_path)
        .map_err(|e| e.to_string())?;
    file.seek(SeekFrom::Start(start)).map_err(|e| e.to_string())?;

    unsafe {
        let ua = to_wide_null("DittoFluent/2.0.1");
        let h_sess = WinHttpOpen(PCWSTR(ua.as_ptr()), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, PCWSTR::null(), PCWSTR::null(), 0);
        if h_sess.is_null() {
            return Err("WinHttpOpen failed".into());
        }
        let _ = WinHttpSetTimeouts(h_sess, 10000, 15000, 15000, 30000);
        let policy = WINHTTP_OPTION_REDIRECT_POLICY_DISALLOW_HTTPS_TO_HTTP;
        let _ = WinHttpSetOption(Some(h_sess), WINHTTP_OPTION_REDIRECT_POLICY, Some(&policy.to_le_bytes()));
        let whost = to_wide_null(&parsed.host);
        let h_conn = WinHttpConnect(h_sess, PCWSTR(whost.as_ptr()), parsed.port, 0);
        if h_conn.is_null() {
            let _ = WinHttpCloseHandle(h_sess);
            return Err("Connection failed".into());
        }
        let wverb = to_wide_null("GET");
        let wpath = to_wide_null(&parsed.path);
        let flags = if parsed.https { WINHTTP_FLAG_SECURE } else { windows::Win32::Networking::WinHttp::WINHTTP_OPEN_REQUEST_FLAGS(0) };
        let h_req = WinHttpOpenRequest(h_conn, PCWSTR(wverb.as_ptr()), PCWSTR(wpath.as_ptr()), PCWSTR::null(), PCWSTR::null(), std::ptr::null(), flags);
        if h_req.is_null() {
            let _ = WinHttpCloseHandle(h_conn);
            let _ = WinHttpCloseHandle(h_sess);
            return Err("Request failed".into());
        }

        if use_range {
            let rh = to_wide_null(&format!("Range: bytes={}-{}\r\n", start, end));
            let _ = WinHttpAddRequestHeaders(h_req, &rh[..rh.len() - 1], WINHTTP_ADDREQ_FLAG_ADD | WINHTTP_ADDREQ_FLAG_REPLACE);
        }

        let ok = WinHttpSendRequest(h_req, None, None, 0, 0, 0).is_ok()
            && WinHttpReceiveResponse(h_req, std::ptr::null_mut()).is_ok();
        let mut status = 0u32;
        let mut sz = 4u32;
        if ok {
            let _ = WinHttpQueryHeaders(
                h_req,
                WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                PCWSTR::null(),
                Some(&mut status as *mut u32 as *mut _),
                &mut sz,
                std::ptr::null_mut(),
            );
        }
        let status_ok = if use_range { status == 206 } else { status == 200 || status == 206 };
        if !ok || !status_ok {
            let _ = WinHttpCloseHandle(h_req);
            let _ = WinHttpCloseHandle(h_conn);
            let _ = WinHttpCloseHandle(h_sess);
            return Err(format!("Server returned HTTP {}", status));
        }

        let mut buf = vec![0u8; 65536];
        let mut seg_bytes = 0u64;
        loop {
            if cancelled.load(Ordering::Relaxed) {
                break;
            }
            while paused.load(Ordering::Relaxed) && !cancelled.load(Ordering::Relaxed) {
                thread::sleep(Duration::from_millis(80));
            }
            if cancelled.load(Ordering::Relaxed) {
                break;
            }
            let mut read = 0u32;
            if WinHttpReadData(h_req, buf.as_mut_ptr() as *mut _, buf.len() as u32, &mut read).is_err() {
                let _ = WinHttpCloseHandle(h_req);
                let _ = WinHttpCloseHandle(h_conn);
                let _ = WinHttpCloseHandle(h_sess);
                return Err("Network read interrupted".into());
            }
            if read == 0 {
                break;
            }
            file.write_all(&buf[..read as usize]).map_err(|e| e.to_string())?;
            seg_bytes += read as u64;
            downloaded.fetch_add(read as u64, Ordering::Relaxed);
        }

        let _ = WinHttpCloseHandle(h_req);
        let _ = WinHttpCloseHandle(h_conn);
        let _ = WinHttpCloseHandle(h_sess);

        if !cancelled.load(Ordering::Relaxed) && use_range {
            let expected = end.saturating_sub(start) + 1;
            if seg_bytes != expected {
                return Err(format!(
                    "Incomplete segment download ({} of {} bytes)",
                    seg_bytes, expected
                ));
            }
        }
    }
    Ok(())
}

#[test]
fn digest_is_bound_to_selected_installer() {
    let hash = "A".repeat(64);
    assert_eq!(extract_sha256_for_asset(&hash, "app.exe"), hash);
    assert!(
        extract_sha256_for_asset(&format!("sha256 other-app.exe {hash}"), "app.exe").is_empty()
    );
}

#[test]
fn block_unverified_executables_before_network_access() {
    let downloader =
        MultiSegmentDownloader::new(std::env::temp_dir().join("DittoAuditNoDownloads"));
    for name in ["update.EXE", "runtime.zip"] {
        for bad in ["", "invalid"] {
            downloader.start_download(String::new(), name.into(), 0, bad.into(), 1, |p| {
                assert_eq!(p.state, DownloadState::Error);
            });
            assert_eq!(
                downloader.progress.lock().unwrap().state,
                DownloadState::Error
            );
        }
    }
    assert!(asset_digest(&serde_json::json!({"digest": "sha256:bad"})).is_none());
    let file = std::env::temp_dir().join(format!("ditto-digest-{}.test", std::process::id()));
    std::fs::write(&file, b"abc").unwrap();
    let hash = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
    assert!(digest_matches(&file, hash));
    std::fs::write(&file, b"changed").unwrap();
    assert!(!digest_matches(&file, hash));
    std::fs::remove_file(&file).unwrap();
    assert!(!digest_matches(&file, hash));
    let valid = format!("sha256:{}", "b".repeat(64));
    assert!(asset_digest(&serde_json::json!({"digest": valid})).is_some());
}
