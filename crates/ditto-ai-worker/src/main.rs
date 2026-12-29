//! Isolated 100% offline child worker process (`DittoFluentAI.exe`).
//! - ZERO networking dependencies (cannot open sockets or make HTTP calls).
//! - Listens ONLY on a current-user-SID-restricted Windows Named Pipe (`PIPE_REJECT_REMOTE_CLIENTS`).
//! - Accepts verified llama.cpp b13751 native files and reuses existing GGUF models.
//! - Auto-exits cleanly after `--idle-sec` inactivity or parent PID exit so AI RAM returns to 0 MB.

#![windows_subsystem = "windows"]

mod runtime_identity;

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
    ConvertSidToStringSidW, ConvertStringSecurityDescriptorToSecurityDescriptorW, SDDL_REVISION_1,
};
use windows::Win32::Security::{
    GetTokenInformation, TokenUser, PSECURITY_DESCRIPTOR, SECURITY_ATTRIBUTES, TOKEN_QUERY,
    TOKEN_USER,
};
use windows::Win32::Storage::FileSystem::{ReadFile, WriteFile, PIPE_ACCESS_DUPLEX};
use windows::Win32::System::LibraryLoader::{GetProcAddress, LoadLibraryExW, SetDllDirectoryW, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR, LOAD_LIBRARY_SEARCH_SYSTEM32};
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

// llama.cpp b13751, commit 126f6a93c9b2d0350522780dc2dd9430c2822c9c.
// Win64 MSVC. Verify the entire runtime before loading any native code.
// Unused callback pointers are pointer-sized opaque values, never invoked by Rust.
type LlamaToken = i32;
type LlamaPos = i32;
type LlamaSeqId = i32;

#[repr(C)]
#[derive(Clone, Copy)]
struct LlamaModelParams {
    devices: *mut c_void,
    tensor_buft_overrides: *mut c_void,
    n_gpu_layers: i32,
    split_mode: i32,
    load_mode: i32,
    lazy_mode: i32,
    main_gpu: i32,
    tensor_split: *const f32,
    progress_callback: *const c_void,
    progress_callback_user_data: *mut c_void,
    kv_overrides: *const c_void,
    vocab_only: u8,
    check_tensors: u8,
    use_extra_bufts: u8,
    no_host: u8,
    no_alloc: u8,
    load_mtp: u8,
}

#[repr(C, align(8))]
#[derive(Clone, Copy)]
struct LlamaContextParams {
    n_ctx: u32,
    n_batch: u32,
    n_ubatch: u32,
    n_seq_max: u32,
    n_rs_seq: u32,
    n_outputs_max: u32,
    n_outputs_max_per_seq: u32,
    n_threads: i32,
    n_threads_batch: i32,
    ctx_type: i32,
    rope_scaling_type: i32,
    pooling_type: i32,
    attention_type: i32,
    flash_attn_type: i32,
    rope_freq_base: f32,
    rope_freq_scale: f32,
    yarn_ext_factor: f32,
    yarn_attn_factor: f32,
    yarn_beta_fast: f32,
    yarn_beta_slow: f32,
    yarn_orig_ctx: u32,
    cb_eval: *const c_void,
    cb_eval_user_data: *mut c_void,
    type_k: i32,
    type_v: i32,
    type_act: i32,
    moe_cache_size: usize,
    moe_cache_cpu_share: f32,
    kv_offload_dir: *const c_char,
    abort_callback: *const c_void,
    abort_callback_data: *mut c_void,
    embeddings: u8,
    offload_kqv: u8,
    no_perf: u8,
    op_offload: u8,
    swa_full: u8,
    kv_unified: u8,
    samplers: *mut c_void,
    n_samplers: usize,
    ctx_other: *mut c_void,
}

#[repr(C)]
#[derive(Clone, Copy)]
struct LlamaBatch {
    n_tokens: i32,
    token: *mut LlamaToken,
    embd: *mut f32,
    pos: *mut LlamaPos,
    n_seq_id: *mut i32,
    seq_id: *mut *mut LlamaSeqId,
    logits: *mut i8,
}

#[cfg(target_arch = "x86_64")]
const _: () = {
    assert!(std::mem::size_of::<LlamaModelParams>() == 80);
    assert!(std::mem::offset_of!(LlamaModelParams, n_gpu_layers) == 16);
    assert!(std::mem::size_of::<LlamaContextParams>() == 192);
    assert!(std::mem::offset_of!(LlamaContextParams, n_threads) == 28);
    assert!(std::mem::offset_of!(LlamaContextParams, n_threads_batch) == 32);
    assert!(std::mem::size_of::<LlamaBatch>() == 56);
};

type FnVoid = unsafe extern "C" fn();
type FnModelDefaultParams = unsafe extern "C" fn() -> LlamaModelParams;
type FnContextDefaultParams = unsafe extern "C" fn() -> LlamaContextParams;
type FnModelLoadFromFile = unsafe extern "C" fn(*const c_char, LlamaModelParams) -> *mut c_void;
type FnModelFree = unsafe extern "C" fn(*mut c_void);
type FnInitFromModel = unsafe extern "C" fn(*mut c_void, LlamaContextParams) -> *mut c_void;
type FnFree = unsafe extern "C" fn(*mut c_void);
type FnModelGetVocab = unsafe extern "C" fn(*const c_void) -> *const c_void;
type FnTokenize = unsafe extern "C" fn(*const c_void, *const c_char, i32, *mut LlamaToken, i32, bool, bool) -> i32;
type FnTokenToPiece = unsafe extern "C" fn(*const c_void, LlamaToken, *mut c_char, i32, i32, bool) -> i32;
type FnVocabIsEog = unsafe extern "C" fn(*const c_void, LlamaToken) -> bool;
type FnVocabNTokens = unsafe extern "C" fn(*const c_void) -> i32;
type FnBatchGetOne = unsafe extern "C" fn(*mut LlamaToken, i32) -> LlamaBatch;
type FnDecode = unsafe extern "C" fn(*mut c_void, LlamaBatch) -> c_int;
type FnGetLogitsIth = unsafe extern "C" fn(*mut c_void, i32) -> *mut f32;
type FnGetMemory = unsafe extern "C" fn(*mut c_void) -> *mut c_void;
type FnMemoryClear = unsafe extern "C" fn(*mut c_void, bool);
type FnKvCacheClear = unsafe extern "C" fn(*mut c_void);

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

unsafe fn get_proc<T>(hmod: HMODULE, name: &[u8]) -> Option<T> {
    let ptr = GetProcAddress(hmod, windows::core::PCSTR(name.as_ptr()))?;
    Some(std::mem::transmute_copy(&ptr))
}

struct LlamaEngine {
    cli_gpu: bool,
    cli_verified: bool,
    runtime_files: Vec<std::fs::File>,
    hmod: HMODULE,
    extra_dlls: Vec<HMODULE>,
    has_vulkan: bool,
    model: *mut c_void,
    ctx: *mut c_void,
    loaded_model: String,
    runtime_dir: String,
    backend_label: String,

    fn_backend_init: Option<FnVoid>,
    fn_backend_free: Option<FnVoid>,
    fn_model_default_params: Option<FnModelDefaultParams>,
    fn_context_default_params: Option<FnContextDefaultParams>,
    fn_model_load: Option<FnModelLoadFromFile>,
    fn_model_free: Option<FnModelFree>,
    fn_init_from_model: Option<FnInitFromModel>,
    fn_free: Option<FnFree>,
    fn_model_get_vocab: Option<FnModelGetVocab>,
    fn_tokenize: Option<FnTokenize>,
    fn_token_to_piece: Option<FnTokenToPiece>,
    fn_vocab_is_eog: Option<FnVocabIsEog>,
    fn_vocab_n_tokens: Option<FnVocabNTokens>,
    fn_batch_get_one: Option<FnBatchGetOne>,
    fn_decode: Option<FnDecode>,
    fn_get_logits_ith: Option<FnGetLogitsIth>,
    fn_get_memory: Option<FnGetMemory>,
    fn_memory_clear: Option<FnMemoryClear>,
    fn_kv_cache_clear: Option<FnKvCacheClear>,
}

impl LlamaEngine {
    fn new() -> Self {
        Self {
            cli_gpu: false,
            cli_verified: false,
            runtime_files: Vec::new(),
            hmod: HMODULE::default(),
            extra_dlls: Vec::new(),
            has_vulkan: false,
            model: std::ptr::null_mut(),
            ctx: std::ptr::null_mut(),
            loaded_model: String::new(),
            runtime_dir: String::new(),
            backend_label: "Isolated Worker Ready (0 MB model loaded)".into(),
            fn_backend_init: None,
            fn_backend_free: None,
            fn_model_default_params: None,
            fn_context_default_params: None,
            fn_model_load: None,
            fn_model_free: None,
            fn_init_from_model: None,
            fn_free: None,
            fn_model_get_vocab: None,
            fn_tokenize: None,
            fn_token_to_piece: None,
            fn_vocab_is_eog: None,
            fn_vocab_n_tokens: None,
            fn_batch_get_one: None,
            fn_decode: None,
            fn_get_logits_ith: None,
            fn_get_memory: None,
            fn_memory_clear: None,
            fn_kv_cache_clear: None,
        }
    }

    fn unload_model(&mut self) {
        unsafe {
            if !self.ctx.is_null() {
                if let Some(f) = self.fn_free {
                    f(self.ctx);
                }
                self.ctx = std::ptr::null_mut();
            }
            if !self.model.is_null() {
                if let Some(f) = self.fn_model_free {
                    f(self.model);
                }
                self.model = std::ptr::null_mut();
            }
        }
        self.loaded_model.clear();
    }

    fn unload_all(&mut self) {
        self.unload_model();
        unsafe {
            if !self.hmod.is_invalid() {
                if let Some(f) = self.fn_backend_free {
                    f();
                }
                let _ = FreeLibrary(self.hmod);
                self.hmod = HMODULE::default();
            }
            for dll in self.extra_dlls.drain(..) {
                let _ = FreeLibrary(dll);
            }
        }
        self.has_vulkan = false;
        self.cli_verified = false;
        self.runtime_files.clear();
        self.backend_label = "Isolated Worker Ready (0 MB model loaded)".into();
    }

    fn load_runtime_and_model(&mut self, model_path: &str, runtime_dir: &str, prefer_gpu: bool) -> Result<String, String> {
        if !Path::new(model_path).exists() {
            return Err("Model .gguf file not found.".into());
        }
        if !self.model.is_null() && self.loaded_model == model_path {
            return Ok(self.backend_label.clone());
        }
        let dll_path = Path::new(runtime_dir).join("llama.dll");
        if !dll_path.exists() {
            return Err("llama.dll runtime not found in AI runtime folder.".into());
        }
        self.runtime_dir = runtime_dir.to_string();

        if self.hmod.is_invalid() {
            // ggml also honors a backend override outside its search directory.
            if std::env::var_os("GGML_BACKEND_PATH").is_some() {
                return Err("External GGML backend overrides are not supported.".into());
            }
            (self.runtime_files, self.cli_verified) = runtime_identity::verify(Path::new(runtime_dir))?;
            let backend_dir = CString::new(runtime_dir).map_err(|_| "Invalid runtime path.")?;
            unsafe {
                let wdir = to_wide_null(runtime_dir);
                SetDllDirectoryW(PCWSTR(wdir.as_ptr())).map_err(|_| "Cannot set runtime directory.")?;
                for extra in ["ggml-base.dll", "ggml.dll", "ggml-vulkan.dll"] {
                    let ep = Path::new(runtime_dir).join(extra);
                    if ep.exists() {
                        let we = to_wide_null(&ep.to_string_lossy());
                        if let Ok(hm) = LoadLibraryExW(PCWSTR(we.as_ptr()), None, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32) {
                            if extra == "ggml.dll" {
                                // The official Windows builds ship CPU/Vulkan backends as plugins.
                                type LoadBackends = unsafe extern "C" fn(*const c_char);
                                let load: LoadBackends = get_proc(hm, b"ggml_backend_load_all_from_path\0")
                                    .ok_or("Missing ggml backend loader.")?;
                                load(backend_dir.as_ptr());
                            }
                            if extra == "ggml-vulkan.dll" {
                                self.has_vulkan = true;
                            }
                            self.extra_dlls.push(hm);
                        } else if extra != "ggml-vulkan.dll" {
                            return Err(format!("Unable to load verified {extra}."));
                        }
                    }
                }
                let wdll = to_wide_null(&dll_path.to_string_lossy());
                self.hmod = LoadLibraryExW(PCWSTR(wdll.as_ptr()), None, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)
                    .map_err(|_| "Failed to load llama.dll from AI runtime folder.".to_string())?;

                self.fn_backend_init = get_proc(self.hmod, b"llama_backend_init\0");
                self.fn_backend_free = get_proc(self.hmod, b"llama_backend_free\0");
                self.fn_model_default_params = get_proc(self.hmod, b"llama_model_default_params\0");
                self.fn_context_default_params = get_proc(self.hmod, b"llama_context_default_params\0");
                self.fn_model_load = get_proc(self.hmod, b"llama_model_load_from_file\0")
                    .or_else(|| get_proc(self.hmod, b"llama_load_model_from_file\0"));
                self.fn_model_free = get_proc(self.hmod, b"llama_model_free\0")
                    .or_else(|| get_proc(self.hmod, b"llama_free_model\0"));
                self.fn_init_from_model = get_proc(self.hmod, b"llama_init_from_model\0")
                    .or_else(|| get_proc(self.hmod, b"llama_new_context_with_model\0"));
                self.fn_free = get_proc(self.hmod, b"llama_free\0");
                self.fn_model_get_vocab = get_proc(self.hmod, b"llama_model_get_vocab\0");
                self.fn_tokenize = get_proc(self.hmod, b"llama_tokenize\0");
                self.fn_token_to_piece = get_proc(self.hmod, b"llama_token_to_piece\0");
                self.fn_vocab_is_eog = get_proc(self.hmod, b"llama_vocab_is_eog\0");
                self.fn_vocab_n_tokens = get_proc(self.hmod, b"llama_vocab_n_tokens\0");
                self.fn_batch_get_one = get_proc(self.hmod, b"llama_batch_get_one\0");
                self.fn_decode = get_proc(self.hmod, b"llama_decode\0");
                self.fn_get_logits_ith = get_proc(self.hmod, b"llama_get_logits_ith\0");
                self.fn_get_memory = get_proc(self.hmod, b"llama_get_memory\0");
                self.fn_memory_clear = get_proc(self.hmod, b"llama_memory_clear\0");
                self.fn_kv_cache_clear = get_proc(self.hmod, b"llama_kv_cache_clear\0");

                if let Some(init) = self.fn_backend_init {
                    init();
                }
            }
        }

        // Load model directly via llama.dll C-ABI (Vulkan GPU offload first, automatic AVX2 CPU fallback)
        self.unload_model();
        let c_path = CString::new(model_path).map_err(|_| "Invalid model path.")?;
        let attempts: &[i32] = if prefer_gpu && self.has_vulkan { &[99, 0] } else { &[0] };

        if let (Some(load_fn), Some(init_ctx), Some(m_def), Some(c_def)) = (
            self.fn_model_load,
            self.fn_init_from_model,
            self.fn_model_default_params,
            self.fn_context_default_params,
        ) {
            for &gpu_layers in attempts {
                unsafe {
                    let mut mp = m_def();
                    mp.n_gpu_layers = gpu_layers;
                    let mdl = load_fn(c_path.as_ptr(), mp);
                    if mdl.is_null() {
                        continue;
                    }
                    let mut cp = c_def();
                    cp.n_ctx = 2048;
                    cp.n_batch = 512;
                    let cpus = std::thread::available_parallelism().map(|n| n.get() as i32).unwrap_or(4);
                    cp.n_threads = (cpus / 2).clamp(2, 8);
                    cp.n_threads_batch = cp.n_threads;

                    let ctx = init_ctx(mdl, cp);
                    if !ctx.is_null() {
                        self.model = mdl;
                        self.ctx = ctx;
                        self.loaded_model = model_path.to_string();
                        self.backend_label = if gpu_layers > 0 {
                            "Vulkan GPU (llama.dll)".into()
                        } else {
                            "AVX2 CPU (llama.dll)".into()
                        };
                        return Ok(self.backend_label.clone());
                    }
                    if let Some(free_m) = self.fn_model_free {
                        free_m(mdl);
                    }
                }
            }
        }

        // Fallback if llama-cli.exe exists beside llama.dll
        if self.cli_verified {
            self.cli_gpu = prefer_gpu && self.has_vulkan;
            self.loaded_model = model_path.to_string();
            self.backend_label = if prefer_gpu && self.has_vulkan {
                "llama-cli (Vulkan requested)".into()
            } else {
                "llama-cli (CPU requested)".into()
            };
            return Ok(self.backend_label.clone());
        }

        Err("Could not load GGUF model with llama.dll (Vulkan and CPU fallback failed).".into())
    }

    fn generate(&self, prompt: &str, max_tokens: u32) -> Result<String, String> {
        // 1. Direct in-process llama.dll inference (zero subprocess overhead, works with existing DLL-only installs!)
        if !self.ctx.is_null() && !self.model.is_null() {
            if let (Some(get_vocab), Some(tokenize), Some(batch_one), Some(decode), Some(get_logits)) = (
                self.fn_model_get_vocab,
                self.fn_tokenize,
                self.fn_batch_get_one,
                self.fn_decode,
                self.fn_get_logits_ith,
            ) {
                unsafe {
                    if let (Some(gm), Some(mc)) = (self.fn_get_memory, self.fn_memory_clear) {
                        let mem = gm(self.ctx);
                        if !mem.is_null() {
                            mc(mem, true);
                        }
                    } else if let Some(kv) = self.fn_kv_cache_clear {
                        kv(self.ctx);
                    }

                    let vocab = get_vocab(self.model);
                    if vocab.is_null() {
                        return Err("Failed to read model vocabulary.".into());
                    }
                    let mut tokens = vec![0i32; prompt.len().saturating_add(64)];
                    let mut n_tok = tokenize(
                        vocab,
                        prompt.as_ptr() as *const c_char,
                        prompt.len() as i32,
                        tokens.as_mut_ptr(),
                        tokens.len() as i32,
                        true,
                        true,
                    );
                    if n_tok < 0 {
                        let needed = (-n_tok) as usize + 8;
                        tokens.resize(needed, 0);
                        n_tok = tokenize(
                            vocab,
                            prompt.as_ptr() as *const c_char,
                            prompt.len() as i32,
                            tokens.as_mut_ptr(),
                            tokens.len() as i32,
                            true,
                            true,
                        );
                    }
                    if n_tok <= 0 {
                        return Err("Prompt tokenization failed.".into());
                    }
                    tokens.truncate(n_tok as usize);

                    // Chunk prompt decode into <= 512-token batches matching n_batch
                    const BATCH_CHUNK: usize = 512;
                    for chunk in tokens.chunks_mut(BATCH_CHUNK) {
                        let batch = batch_one(chunk.as_mut_ptr(), chunk.len() as i32);
                        if decode(self.ctx, batch) != 0 {
                            return Err("Prompt evaluation failed.".into());
                        }
                    }

                    let Some(vocab_n_fn) = self.fn_vocab_n_tokens else {
                        return Err("llama.dll missing llama_vocab_n_tokens export.".into());
                    };
                    let n_vocab = vocab_n_fn(vocab).max(1) as usize;
                    let limit = max_tokens.clamp(32, 768) as usize;
                    let mut out_bytes: Vec<u8> = Vec::with_capacity(1024);

                    for _ in 0..limit {
                        let logits = get_logits(self.ctx, -1);
                        if logits.is_null() {
                            break;
                        }
                        let slice = std::slice::from_raw_parts(logits, n_vocab);
                        let mut best_tok: i32 = 0;
                        let mut best_val = slice[0];
                        for (i, &v) in slice.iter().enumerate().skip(1) {
                            if v > best_val {
                                best_val = v;
                                best_tok = i as i32;
                            }
                        }

                        if let Some(is_eog) = self.fn_vocab_is_eog {
                            if is_eog(vocab, best_tok) {
                                break;
                            }
                        }

                        if let Some(to_piece) = self.fn_token_to_piece {
                            let mut piece = vec![0u8; 128];
                            let mut n = to_piece(vocab, best_tok, piece.as_mut_ptr() as *mut c_char, piece.len() as i32, 0, false);
                            if n < 0 {
                                let needed = (-n) as usize;
                                if needed <= 4096 {
                                    piece.resize(needed, 0);
                                    n = to_piece(vocab, best_tok, piece.as_mut_ptr() as *mut c_char, piece.len() as i32, 0, false);
                                }
                            }
                            if n > 0 {
                                out_bytes.extend_from_slice(&piece[..n as usize]);
                            }
                        }

                        if out_bytes.len() >= 10 {
                            if let Ok(s) = std::str::from_utf8(&out_bytes) {
                                if let Some(idx) = s.find("<|im_end|>") {
                                    return Ok(s[..idx].trim().to_string());
                                }
                            }
                        }

                        let mut next_tok = best_tok;
                        let nb = batch_one(&mut next_tok, 1);
                        if decode(self.ctx, nb) != 0 {
                            break;
                        }
                    }

                    let text = String::from_utf8_lossy(&out_bytes);
                    let cleaned = text.split("<|im_end|>").next().unwrap_or("").trim().to_string();
                    return Ok(cleaned);
                }
            }
        }

        // 2. Fallback to llama-cli.exe if present
        let cli = Path::new(&self.runtime_dir).join("llama-cli.exe");
        if self.cli_verified && cli.exists() && !self.loaded_model.is_empty() {
            return generate_cli(&cli, &self.loaded_model, prompt, max_tokens, self.cli_gpu);
        }

        Err("Local AI model is not loaded.".into())
    }
}

fn cli_response(stdout: &[u8]) -> Result<String, String> {
    // b13751 prints a banner and an exit line even with --no-display-prompt.
    let text = String::from_utf8_lossy(stdout).replace("\r\n", "\n");
    let answer = text
        .split_once("\n> ")
        .and_then(|(_, body)| body.trim_end().strip_suffix("\nExiting..."))
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .ok_or("Missing llama-cli response.")?;
    Ok(answer.to_owned())
}

fn generate_cli(
    cli: &Path,
    model: &str,
    prompt: &str,
    max_tokens: u32,
    gpu: bool,
) -> Result<String, String> {
    use std::io::Write;
    use std::os::windows::process::CommandExt;
    use std::process::{Command, Stdio};

    // Do not expose clipboard text in process arguments or let an interactive
    // slash command be interpreted as a local file request.
    if prompt.trim_start().starts_with('/') || prompt.trim().is_empty() {
        return Err("Expected a non-command prompt.".into());
    }
    let mut child = Command::new(cli)
        .creation_flags(0x0800_0000)
        .args([
            "--offline",
            "--single-turn",
            "--simple-io",
            "--multiline-input",
            "--no-escape",
            "--color",
            "off",
            "--no-show-timings",
            "--no-display-prompt",
            "-m",
            model,
            "-ngl",
            if gpu { "99" } else { "0" },
            "-n",
            &max_tokens.clamp(32, 512).to_string(),
            "--temp",
            "0.2",
            "-c",
            "2048",
        ])
        .stdin(Stdio::piped())
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .spawn()
        .map_err(|_| "Could not start verified llama-cli.")?;
    let mut input = child.stdin.take().ok_or("No CLI input pipe.")?;
    let output = thread::scope(|scope| {
        let writer = scope.spawn(move || writeln!(input, "{prompt}"));
        let result = child.wait_with_output().map_err(|_| "CLI wait failed.")?;
        writer
            .join()
            .map_err(|_| "CLI input failed.")?
            .map_err(|_| "CLI input closed.")?;
        Ok::<_, String>(result)
    })?;
    if !output.status.success() {
        return Err("llama-cli failed. Check the local model and runtime.".into());
    }
    cli_response(&output.stdout)
}

#[test]
fn cli_output_requires_a_complete_answer() {
    assert!(cli_response(b"Loading model...").is_err());
    assert!(cli_response(b"banner\n> \nExiting...\n").is_err());
    assert_eq!(
        cli_response(b"banner\r\n> answer\r\n\r\nExiting...\r\n").unwrap(),
        "answer"
    );
}

#[test]
#[ignore = "Requires the verified tiny synthetic inference fixture and b13751 archives"]
fn verified_cli_inference() {
    use sha2::{Digest, Sha256};
    let model = std::env::var("DITTO_TEST_GGUF").unwrap();
    let bytes = std::fs::read(&model).unwrap();
    assert_eq!(
        format!("{:x}", Sha256::digest(bytes)),
        "270cba1bd5109f42d03350f60406024560464db173c0e387d91f0426d3bd256d"
    );
    for kind in ["cpu", "vulkan"] {
        let dir = Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("../../target/abi-b13751")
            .join(kind)
            .canonicalize()
            .unwrap();
        let (_guards, has_cli) = runtime_identity::verify(&dir).unwrap();
        assert!(has_cli);
        let answer = generate_cli(
            &dir.join("llama-cli.exe"),
            &model,
            "Once upon a time",
            32,
            kind == "vulkan",
        )
        .unwrap();
        assert!(!answer.contains("available commands:") && !answer.contains("Exiting..."));
        println!("{kind}: {answer}");
    }
}

impl Drop for LlamaEngine {
    fn drop(&mut self) {
        self.unload_all();
    }
}

fn main() {
    let args: Vec<String> = std::env::args().collect();
    let mut pipe_name = String::new();
    let mut runtime_dir = String::new();
    let mut idle_sec: u64 = 75;
    let mut parent_pid: u32 = 0;

    let mut i = 1;
    while i < args.len() {
        match args[i].as_str() {
            "--runtime-dir" if i + 1 < args.len() => { runtime_dir = args[i + 1].clone(); i += 2; }
            "--pipe" if i + 1 < args.len() => { pipe_name = args[i + 1].clone(); i += 2; }
            "--idle-sec" if i + 1 < args.len() => { idle_sec = args[i + 1].parse().unwrap_or(75).clamp(15, 300); i += 2; }
            "--parent-pid" if i + 1 < args.len() => { parent_pid = args[i + 1].parse().unwrap_or(0); i += 2; }
            _ => { i += 1; }
        }
    }
    if pipe_name.is_empty() || parent_pid == 0 || runtime_dir.is_empty() {
        return;
    }

    let mut sd = PSECURITY_DESCRIPTOR::default();
    let mut sa = SECURITY_ATTRIBUTES {
        nLength: std::mem::size_of::<SECURITY_ATTRIBUTES>() as u32,
        lpSecurityDescriptor: std::ptr::null_mut(),
        bInheritHandle: false.into(),
    };
    let Some(sddl) = build_user_sid_sddl() else {
        // Fail closed rather than exposing an unauthenticated default pipe DACL
        return;
    };
    let wsddl = to_wide_null(&sddl);
    let sd_ok = unsafe {
        ConvertStringSecurityDescriptorToSecurityDescriptorW(
            PCWSTR(wsddl.as_ptr()),
            SDDL_REVISION_1,
            &mut sd,
            None,
        )
        .is_ok()
    };
    if !sd_ok || sd.0.is_null() {
        return;
    }
    sa.lpSecurityDescriptor = sd.0;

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
            Some(&sa),
        )
    };
    unsafe { let _ = LocalFree(HLOCAL(sd.0)); }
    if hpipe == INVALID_HANDLE_VALUE {
        return;
    }

    let last_activity = Arc::new(AtomicU64::new(0));
    let running = Arc::new(AtomicBool::new(true));
    let op_active = Arc::new(AtomicBool::new(false));
    let start = Instant::now();

    {
        let last_act = last_activity.clone();
        let run_flag = running.clone();
        let busy_flag = op_active.clone();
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
                if busy_flag.load(Ordering::Relaxed) {
                    last_act.store(start.elapsed().as_secs(), Ordering::Relaxed);
                    continue;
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

    unsafe { let _ = ConnectNamedPipe(hpipe, None); }

    let mut client = 0;
    if unsafe { windows::Win32::System::Pipes::GetNamedPipeClientProcessId(hpipe, &mut client) }.is_err()
        || client != parent_pid
    {
        return;
    }
    let mut engine = LlamaEngine::new();
    while let Some((op, flags, payload)) = recv_frame(hpipe) {
        op_active.store(true, Ordering::Relaxed);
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
                match engine.load_runtime_and_model(&model, &runtime_dir, flags != 0) {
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
                engine.unload_all();
                send_frame(hpipe, OP_OK, &[]);
            }
            OP_SHUTDOWN => {
                engine.unload_all();
                send_frame(hpipe, OP_OK, &[]);
                break;
            }
            _ => {
                let mut resp = Vec::new();
                pack_str(&mut resp, "Unknown opcode");
                send_frame(hpipe, OP_ERR, &resp);
            }
        }
        last_activity.store(start.elapsed().as_secs(), Ordering::Relaxed);
        op_active.store(false, Ordering::Relaxed);
    }

    running.store(false, Ordering::SeqCst);
    unsafe {
        let _ = DisconnectNamedPipe(hpipe);
        let _ = CloseHandle(hpipe);
    }
}
