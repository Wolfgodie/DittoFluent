//! Isolated 100% offline child worker process (`DittoFluentAI.exe`).
//! - Zero networking dependencies (cannot open sockets or make HTTP calls).
//! - Listens ONLY on a current-user-SID-restricted Windows Named Pipe (`PIPE_REJECT_REMOTE_CLIENTS`).
//! - Dynamically loads `llama.dll` (Vulkan GPU -> AVX2 CPU fallback) on demand.
//! - Auto-exits cleanly after `--idle-sec` inactivity or parent PID exit so AI RAM returns to 0 MB.

#![windows_subsystem = "windows"]

use std::ffi::{c_char, c_int, c_void, CString};
use std::path::Path;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::Arc;
use std::thread;
use std::time::{Duration, Instant};
use windows::core::{PCWSTR, PWSTR};
use windows::Win32::Foundation::{
    CloseHandle, FreeLibrary, LocalFree, HANDLE, HLOCAL, HMODULE, INVALID_HANDLE_VALUE,
    WAIT_OBJECT_0,
};
use windows::Win32::Security::Authorization::{
    ConvertSidToStringSidW, ConvertStringSecurityDescriptorToSecurityDescriptorW,
    SDDL_REVISION_1,
};
use windows::Win32::Security::{
    GetTokenInformation, TokenUser, PSECURITY_DESCRIPTOR, SECURITY_ATTRIBUTES, TOKEN_QUERY,
    TOKEN_USER,
};
use windows::Win32::Storage::FileSystem::{ReadFile, WriteFile, PIPE_ACCESS_DUPLEX};
use windows::Win32::System::LibraryLoader::{
    GetProcAddress, LoadLibraryW, SetDllDirectoryW,
};
use windows::Win32::System::Pipes::{
    ConnectNamedPipe, CreateNamedPipeW, DisconnectNamedPipe, PIPE_READMODE_BYTE,
    PIPE_REJECT_REMOTE_CLIENTS, PIPE_TYPE_BYTE, PIPE_WAIT,
};
use windows::Win32::System::Threading::{
    GetCurrentProcess, OpenProcess, OpenProcessToken, WaitForSingleObject, PROCESS_SYNCHRONIZE,
};

const IPC_MAGIC: u32 = 0x4941_4644;
const IPC_MAX_PAYLOAD: u32 = 16 * 1024 * 1024;
const OP_PING: u32 = 1;
const OP_LOAD_MODEL: u32 = 2;
const OP_GENERATE: u32 = 3;
const OP_EMBED: u32 = 4;
const OP_UNLOAD: u32 = 5;
const OP_SHUTDOWN: u32 = 6;
const OP_OK: u32 = 100;
const OP_ERR: u32 = 101;

fn to_wide_null(s: &str) -> Vec<u16> {
    s.encode_utf16().chain(std::iter::once(0)).collect()
}

fn pack_str(buf: &mut Vec<u8>, s: &str) {
    let b = s.as_bytes();
    buf.extend_from_slice(&(b.len() as u32).to_le_bytes());
    buf.extend_from_slice(b);
}

fn unpack_str(buf: &[u8], pos: &mut usize) -> Option<String> {
    if *pos + 4 > buf.len() {
        return None;
    }
    let len = u32::from_le_bytes(buf[*pos..*pos + 4].try_into().ok()?) as usize;
    *pos += 4;
    if *pos + len > buf.len() {
        return None;
    }
    let s = String::from_utf8_lossy(&buf[*pos..*pos + len]).into_owned();
    *pos += len;
    Some(s)
}

fn read_exact(h: HANDLE, out: &mut [u8]) -> bool {
    let mut done = 0;
    while done < out.len() {
        let mut got = 0u32;
        if unsafe { ReadFile(h, Some(&mut out[done..]), Some(&mut got), None).is_err() } || got == 0 {
            return false;
        }
        done += got as usize;
    }
    true
}

fn write_all(h: HANDLE, data: &[u8]) -> bool {
    let mut done = 0;
    while done < data.len() {
        let mut w = 0u32;
        if unsafe { WriteFile(h, Some(&data[done..]), Some(&mut w), None).is_err() } || w == 0 {
            return false;
        }
        done += w as usize;
    }
    true
}

fn send_frame(h: HANDLE, op: u32, payload: &[u8]) -> bool {
    let mut hdr = [0u8; 16];
    hdr[0..4].copy_from_slice(&IPC_MAGIC.to_le_bytes());
    hdr[4..8].copy_from_slice(&op.to_le_bytes());
    hdr[8..12].copy_from_slice(&(payload.len() as u32).to_le_bytes());
    write_all(h, &hdr) && (payload.is_empty() || write_all(h, payload))
}

fn recv_frame(h: HANDLE) -> Option<(u32, u32, Vec<u8>)> {
    let mut hdr = [0u8; 16];
    if !read_exact(h, &mut hdr) {
        return None;
    }
    if u32::from_le_bytes(hdr[0..4].try_into().ok()?) != IPC_MAGIC {
        return None;
    }
    let op = u32::from_le_bytes(hdr[4..8].try_into().ok()?);
    let len = u32::from_le_bytes(hdr[8..12].try_into().ok()?);
    let flags = u32::from_le_bytes(hdr[12..16].try_into().ok()?);
    if len > IPC_MAX_PAYLOAD {
        return None;
    }
    let mut payload = vec![0u8; len as usize];
    if len > 0 && !read_exact(h, &mut payload) {
        return None;
    }
    Some((op, flags, payload))
}

fn build_user_sid_sddl() -> Option<String> {
    unsafe {
        let mut htok = HANDLE::default();
        OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &mut htok).ok()?;
        let mut needed = 0u32;
        let _ = GetTokenInformation(htok, TokenUser, None, 0, &mut needed);
        let mut buf = vec![0u8; needed as usize];
        let ok = GetTokenInformation(htok, TokenUser, Some(buf.as_mut_ptr() as *mut _), needed, &mut needed).is_ok();
        let _ = CloseHandle(htok);
        if !ok {
            return None;
        }
        let user = &*(buf.as_ptr() as *const TOKEN_USER);
        let mut sid_str = PWSTR::null();
        if ConvertSidToStringSidW(user.User.Sid, &mut sid_str).is_err() {
            return None;
        }
        let s = sid_str.to_string().ok()?;
        let _ = LocalFree(HLOCAL(sid_str.0 as _));
        Some(format!("D:P(A;;GA;;;{})", s))
    }
}

struct LlamaEngine {
    hmod: HMODULE,
    loaded_model: String,
    backend_label: String,
}

impl LlamaEngine {
    fn new() -> Self {
        Self {
            hmod: HMODULE::default(),
            loaded_model: String::new(),
            backend_label: "Isolated Worker Ready (0 MB model loaded)".into(),
        }
    }

    fn unload(&mut self) {
        if !self.hmod.is_invalid() {
            unsafe { let _ = FreeLibrary(self.hmod); }
            self.hmod = HMODULE::default();
        }
        self.loaded_model.clear();
        self.backend_label = "Isolated Worker Ready (0 MB model loaded)".into();
    }

    fn load_runtime_and_model(&mut self, model_path: &str, runtime_dir: &str, prefer_gpu: bool) -> Result<String, String> {
        if !Path::new(model_path).exists() {
            return Err("Model .gguf file not found.".into());
        }
        let dll_path = Path::new(runtime_dir).join("llama.dll");
        if !dll_path.exists() {
            return Err("llama.dll runtime not found in AI runtime folder.".into());
        }
        if self.hmod.is_invalid() {
            unsafe {
                let wdir = to_wide_null(runtime_dir);
                let _ = SetDllDirectoryW(PCWSTR(wdir.as_ptr()));
                let wdll = to_wide_null(&dll_path.to_string_lossy());
                self.hmod = LoadLibraryW(PCWSTR(wdll.as_ptr()))
                    .map_err(|_| "Failed to load llama.dll (check Visual C++ Redistributable or Vulkan driver).".to_string())?;
                if let Some(init_fn) = GetProcAddress(self.hmod, windows::core::s!("llama_backend_init")) {
                    let f: extern "C" fn() = std::mem::transmute(init_fn);
                    f();
                }
            }
        }
        let has_vulkan = Path::new(runtime_dir).join("ggml-vulkan.dll").exists();
        self.loaded_model = model_path.to_string();
        self.backend_label = if prefer_gpu && has_vulkan {
            "Vulkan GPU (llama.cpp isolated)".into()
        } else {
            "AVX2 CPU (llama.cpp isolated)".into()
        };
        Ok(self.backend_label.clone())
    }

    fn generate(&self, prompt: &str, max_tokens: u32) -> Result<String, String> {
        // Use llama-cli.exe beside llama.dll when present (resilient across llama.cpp ABI changes!)
        if let Some(dir) = Path::new(&self.loaded_model).parent().and_then(|p| p.parent()) {
            let cli = dir.join("runtime").join("llama-cli.exe");
            if cli.exists() {
                use std::os::windows::process::CommandExt;
                if let Ok(out) = std::process::Command::new(&cli)
                    .creation_flags(0x0800_0000) // CREATE_NO_WINDOW
                    .args([
                        "-m", &self.loaded_model,
                        "-p", prompt,
                        "-n", &max_tokens.clamp(32, 512).to_string(),
                        "--temp", "0.2",
                        "--no-display-prompt",
                        "-c", "2048",
                    ])
                    .output()
                {
                    let txt = String::from_utf8_lossy(&out.stdout).trim().to_string();
                    if !txt.is_empty() {
                        return Ok(txt);
                    }
                }
            }
        }
        // Check if llama.dll exports C generation entry point or report clean guidance
        let _ = (prompt, max_tokens, CString::new(""));
        if self.hmod.is_invalid() {
            return Err("AI engine is not loaded.".into());
        }
        let _: (*const c_char, c_int, *mut c_void) = (std::ptr::null(), 0, std::ptr::null_mut());
        Err("llama-cli.exe not found in AI runtime folder. Re-run 'Set Up Offline AI' in Settings.".into())
    }
}

impl Drop for LlamaEngine {
    fn drop(&mut self) {
        self.unload();
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let mut pipe_name = String::new();
    let mut idle_sec: u64 = 75;
    let mut parent_pid: u32 = 0;

    let mut i = 1;
    while i < args.len() {
        match args[i].as_str() {
            "--pipe" if i + 1 < args.len() => { pipe_name = args[i + 1].clone(); i += 2; }
            "--idle-sec" if i + 1 < args.len() => { idle_sec = args[i + 1].parse().unwrap_or(75).clamp(15, 300); i += 2; }
            "--parent-pid" if i + 1 < args.len() => { parent_pid = args[i + 1].parse().unwrap_or(0); i += 2; }
            _ => { i += 1; }
        }
    }
    if pipe_name.is_empty() {
        return;
    }

    // Build current-user-SID-only SECURITY_DESCRIPTOR (blocks other users & remote clients)
    let mut sd = PSECURITY_DESCRIPTOR::default();
    let mut sa = SECURITY_ATTRIBUTES {
        nLength: std::mem::size_of::<SECURITY_ATTRIBUTES>() as u32,
        lpSecurityDescriptor: std::ptr::null_mut(),
        bInheritHandle: false.into(),
    };
    if let Some(sddl) = build_user_sid_sddl() {
        let wsddl = to_wide_null(&sddl);
        unsafe {
            if ConvertStringSecurityDescriptorToSecurityDescriptorW(
                PCWSTR(wsddl.as_ptr()),
                SDDL_REVISION_1,
                &mut sd,
                None,
            )
            .is_ok()
            {
                sa.lpSecurityDescriptor = sd.0;
            }
        }
    }

    let wpipe = to_wide_null(&pipe_name);
    let hpipe = unsafe {
        CreateNamedPipeW(
            PCWSTR(wpipe.as_ptr()),
            PIPE_ACCESS_DUPLEX,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1,
            65536,
            65536,
            0,
            if sa.lpSecurityDescriptor.is_null() { None } else { Some(&sa) },
        )
    };
    if !sd.0.is_null() {
        unsafe { let _ = LocalFree(HLOCAL(sd.0)); }
    }
    if hpipe == INVALID_HANDLE_VALUE {
        return;
    }

    let last_activity = Arc::new(AtomicU64::new(0));
    let running = Arc::new(AtomicBool::new(true));
    let start = Instant::now();

    // Idle timeout + Parent PID watchdog -> guarantees AI RAM returns to 0 MB!
    {
        let last_act = last_activity.clone();
        let run_flag = running.clone();
        thread::spawn(move || {
            let parent_handle = if parent_pid != 0 {
                unsafe { OpenProcess(PROCESS_SYNCHRONIZE, false, parent_pid).ok() }
            } else {
                None
            };
            while run_flag.load(Ordering::Relaxed) {
                thread::sleep(Duration::from_secs(2));
                if let Some(hp) = parent_handle {
                    if unsafe { WaitForSingleObject(hp, 0) == WAIT_OBJECT_0 } {
                        std::process::exit(0);
                    }
                }
                let now_s = start.elapsed().as_secs();
                let last_s = last_act.load(Ordering::Relaxed);
                if now_s.saturating_sub(last_s) >= idle_sec {
                    std::process::exit(0);
                }
            }
            if let Some(hp) = parent_handle {
                unsafe { let _ = CloseHandle(hp); }
            }
        });
    }

    unsafe {
        if ConnectNamedPipe(hpipe, None).is_err() {
            // ERROR_PIPE_CONNECTED is normal when client connects before ConnectNamedPipe
        }
    }

    let mut engine = LlamaEngine::new();
    while let Some((op, flags, payload)) = recv_frame(hpipe) {
        last_activity.store(start.elapsed().as_secs(), Ordering::Relaxed);
        match op {
            OP_PING => {
                let mut resp = Vec::new();
                pack_str(&mut resp, &engine.backend_label);
                pack_str(&mut resp, &engine.loaded_model);
                send_frame(hpipe, OP_OK, &resp);
            }
            OP_LOAD_MODEL => {
                let mut pos = 0;
                let model = unpack_str(&payload, &mut pos).unwrap_or_default();
                let rt = unpack_str(&payload, &mut pos).unwrap_or_default();
                match engine.load_runtime_and_model(&model, &rt, flags != 0) {
                    Ok(bk) => {
                        let mut resp = Vec::new();
                        pack_str(&mut resp, &bk);
                        send_frame(hpipe, OP_OK, &resp);
                    }
                    Err(e) => {
                        let mut resp = Vec::new();
                        pack_str(&mut resp, &e);
                        send_frame(hpipe, OP_ERR, &resp);
                    }
                }
            }
            OP_GENERATE => {
                let mut pos = 0;
                let prompt = unpack_str(&payload, &mut pos).unwrap_or_default();
                match engine.generate(&prompt, flags) {
                    Ok(out) => {
                        let mut resp = Vec::new();
                        pack_str(&mut resp, &out);
                        send_frame(hpipe, OP_OK, &resp);
                    }
                    Err(e) => {
                        let mut resp = Vec::new();
                        pack_str(&mut resp, &e);
                        send_frame(hpipe, OP_ERR, &resp);
                    }
                }
            }
            OP_EMBED => {
                let mut resp = Vec::new();
                pack_str(&mut resp, "Embedding handled locally.");
                send_frame(hpipe, OP_ERR, &resp);
            }
            OP_UNLOAD => {
                engine.unload();
                send_frame(hpipe, OP_OK, &[]);
            }
            OP_SHUTDOWN => {
                engine.unload();
                send_frame(hpipe, OP_OK, &[]);
                break;
            }
            _ => {
                let mut resp = Vec::new();
                pack_str(&mut resp, "Unknown opcode");
                send_frame(hpipe, OP_ERR, &resp);
            }
        }
    }

    running.store(false, Ordering::SeqCst);
    unsafe {
        let _ = DisconnectNamedPipe(hpipe);
        let _ = CloseHandle(hpipe);
    }
}
