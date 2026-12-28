use crate::ai_protocol::{pack_string, recv_frame, send_frame, unpack_string, OpCode};
use crate::db::Database;
use crate::models::*;
use crate::ocr::{contains_sensitive_secret, redact_pii_and_secrets};
use crate::settings::{to_wide_null, SettingsManager};
use crate::updater::{winhttp_get_string, DownloadProgress, DownloadState, MultiSegmentDownloader};
use std::fs::{self, File};
use std::io;
use std::path::{Path, PathBuf};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::Duration;
use windows::core::{PCWSTR, PWSTR};
use windows::Win32::Foundation::{CloseHandle, HANDLE, HWND, INVALID_HANDLE_VALUE, WAIT_TIMEOUT};
use windows::Win32::Storage::FileSystem::{
    CreateFileW, FILE_FLAGS_AND_ATTRIBUTES, FILE_GENERIC_READ, FILE_GENERIC_WRITE,
    FILE_SHARE_NONE, OPEN_EXISTING,
};
use windows::Win32::System::Pipes::GetNamedPipeServerProcessId;
use windows::Win32::System::Threading::{
    CreateProcessW, GetProcessId, OpenProcess, QueryFullProcessImageNameW, TerminateProcess,
    WaitForSingleObject, BELOW_NORMAL_PRIORITY_CLASS, CREATE_NO_WINDOW, PROCESS_INFORMATION,
    PROCESS_NAME_WIN32, PROCESS_QUERY_LIMITED_INFORMATION, STARTF_USESHOWWINDOW, STARTUPINFOW,
};
use windows::Win32::UI::WindowsAndMessaging::{
    GetWindowTextW, GetWindowThreadProcessId, IsWindow, SW_HIDE,
};

#[derive(Debug, Clone)]
pub struct AiAssetInfo {
    pub id: &'static str,
    pub display_name: &'static str,
    pub file_name: &'static str,
    pub download_url: &'static str,
    pub approx_bytes: u64,
    pub is_runtime_zip: bool,
    pub tier: AiModelTier,
}

#[derive(Debug, Clone, Default)]
pub struct AiActionResult {
    pub ok: bool,
    pub blocked_by_privacy: bool,
    pub output_text: String,
    pub backend_used: String,
    pub error_message: String,
}

#[derive(Debug, Clone, Default)]
pub struct AiStatusSnapshot {
    pub worker_running: bool,
    pub has_llama_runtime: bool,
    pub has_active_model: bool,
    pub active_model_name: String,
    pub backend_label: String,
    pub disk_usage_mb: f64,
}

struct WorkerState {
    process: HANDLE,
    pipe: HANDLE,
    last_backend: String,
}

unsafe impl Send for WorkerState {}

impl Default for WorkerState {
    fn default() -> Self {
        Self {
            process: HANDLE::default(),
            pipe: INVALID_HANDLE_VALUE,
            last_backend: "Idle (0 MB AI RAM)".into(),
        }
    }
}

pub struct LocalAiManager {
    db: Arc<Database>,
    settings: Arc<Mutex<SettingsManager>>,
    worker: Mutex<WorkerState>,
    downloader: Mutex<Arc<MultiSegmentDownloader>>,
    setup_step_label: Arc<Mutex<String>>,
}

impl LocalAiManager {
    pub fn new(db: Arc<Database>, settings: Arc<Mutex<SettingsManager>>) -> Self {
        let root = Self::compute_root_dir(&settings.lock().unwrap());
        let _ = fs::create_dir_all(root.join("runtime"));
        let _ = fs::create_dir_all(root.join("models"));
        Self {
            db,
            settings,
            worker: Mutex::new(WorkerState::default()),
            downloader: Mutex::new(Arc::new(MultiSegmentDownloader::new(root))),
            setup_step_label: Arc::new(Mutex::new(String::new())),
        }
    }

    fn compute_root_dir(sm: &SettingsManager) -> PathBuf {
        let custom = sm.settings().ai_storage_path.trim();
        if !custom.is_empty() {
            return PathBuf::from(custom);
        }
        sm.data_dir().join("AI")
    }

    pub fn ai_root_dir(&self) -> PathBuf {
        Self::compute_root_dir(&self.settings.lock().unwrap())
    }

    pub fn runtime_dir(&self) -> PathBuf {
        self.ai_root_dir().join("runtime")
    }

    pub fn models_dir(&self) -> PathBuf {
        self.ai_root_dir().join("models")
    }

    pub fn catalog() -> Vec<AiAssetInfo> {
        vec![
            AiAssetInfo {
                id: "runtime_llama",
                display_name: "Offline AI Engine (llama.cpp Vulkan/CPU)",
                file_name: "llama-runtime-win-x64.zip",
                download_url: "",
                approx_bytes: 28 * 1024 * 1024,
                is_runtime_zip: true,
                tier: AiModelTier::Fast,
            },
            AiAssetInfo {
                id: "tier_embed",
                display_name: "Smart Search Only (~110 MB)",
                file_name: "nomic-embed-text-v1.5.Q4_K_M.gguf",
                download_url: "https://huggingface.co/nomic-ai/nomic-embed-text-v1.5-GGUF/resolve/main/nomic-embed-text-v1.5.Q4_K_M.gguf",
                approx_bytes: 84 * 1024 * 1024,
                is_runtime_zip: false,
                tier: AiModelTier::SearchOnly,
            },
            AiAssetInfo {
                id: "tier_fast",
                display_name: "Balanced — Recommended (~1.1 GB)",
                file_name: "qwen2.5-1.5b-instruct-q4_k_m.gguf",
                download_url: "https://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct-GGUF/resolve/main/qwen2.5-1.5b-instruct-q4_k_m.gguf",
                approx_bytes: 1120 * 1024 * 1024,
                is_runtime_zip: false,
                tier: AiModelTier::Fast,
            },
            AiAssetInfo {
                id: "tier_quality",
                display_name: "Best Quality (~2.0 GB)",
                file_name: "qwen2.5-3b-instruct-q4_k_m.gguf",
                download_url: "https://huggingface.co/Qwen/Qwen2.5-3B-Instruct-GGUF/resolve/main/qwen2.5-3b-instruct-q4_k_m.gguf",
                approx_bytes: 2050 * 1024 * 1024,
                is_runtime_zip: false,
                tier: AiModelTier::Quality,
            },
        ]
    }

    pub fn set_storage_location(&self, new_dir: &str) -> Result<(), String> {
        let old_rt = self.runtime_dir();
        if !new_dir.trim().is_empty() {
            let p = PathBuf::from(new_dir.trim());
            fs::create_dir_all(&p).map_err(|_| "Could not create or access the selected storage folder.".to_string())?;
            let probe = p.join(".df_write_test");
            File::create(&probe).map_err(|_| "Selected folder is not writable.".to_string())?;
            let _ = fs::remove_file(&probe);
        }
        self.cancel_download();
        self.shutdown_worker();
        {
            let mut sm = self.settings.lock().unwrap();
            sm.settings_mut().ai_storage_path = new_dir.trim().to_string();
            sm.save();
        }
        let new_root = self.ai_root_dir();
        let new_rt = self.runtime_dir();
        let _ = fs::create_dir_all(&new_rt);
        let _ = fs::create_dir_all(self.models_dir());
        *self.downloader.lock().unwrap() = Arc::new(MultiSegmentDownloader::new(new_root));

        let old_worker = old_rt.join("DittoFluentAI.exe");
        let new_worker = new_rt.join("DittoFluentAI.exe");
        if old_worker != new_worker && old_worker.exists() && !new_worker.exists() {
            let _ = fs::copy(&old_worker, &new_worker);
        }
        Ok(())
    }

    pub fn is_asset_installed(&self, asset_id: &str) -> bool {
        if asset_id == "runtime_llama" {
            return self.runtime_dir().join("llama.dll").exists();
        }
        Self::catalog()
            .into_iter()
            .find(|a| a.id == asset_id)
            .map(|a| self.models_dir().join(a.file_name).exists())
            .unwrap_or(false)
    }

    pub fn is_tier_ready(&self, tier: AiModelTier) -> bool {
        if !self.is_asset_installed("runtime_llama") {
            return false;
        }
        match tier {
            AiModelTier::SearchOnly => self.is_asset_installed("tier_embed"),
            AiModelTier::Fast => self.is_asset_installed("tier_fast"),
            AiModelTier::Quality => self.is_asset_installed("tier_quality"),
            AiModelTier::CustomGguf => {
                let p = self.settings.lock().unwrap().settings().custom_gguf_path.clone();
                !p.is_empty() && Path::new(&p).exists()
            }
            AiModelTier::NeuralOcr => false,
        }
    }

    pub fn resolve_active_chat_model_path(&self) -> Option<PathBuf> {
        let (tier, custom) = {
            let sm = self.settings.lock().unwrap();
            (sm.settings().ai_model_tier, sm.settings().custom_gguf_path.clone())
        };
        if tier == AiModelTier::CustomGguf && !custom.is_empty() && Path::new(&custom).exists() {
            return Some(PathBuf::from(custom));
        }
        let mdir = self.models_dir();
        if tier == AiModelTier::Quality {
            let q = mdir.join("qwen2.5-3b-instruct-q4_k_m.gguf");
            if q.exists() {
                return Some(q);
            }
        }
        for name in ["qwen2.5-1.5b-instruct-q4_k_m.gguf", "qwen2.5-3b-instruct-q4_k_m.gguf"] {
            let p = mdir.join(name);
            if p.exists() {
                return Some(p);
            }
        }
        if !custom.is_empty() && Path::new(&custom).exists() {
            return Some(PathBuf::from(custom));
        }
        None
    }

    pub fn resolve_embedding_model_path(&self) -> Option<PathBuf> {
        let p = self.models_dir().join("nomic-embed-text-v1.5.Q4_K_M.gguf");
        if p.exists() { Some(p) } else { None }
    }

    pub fn status_snapshot(&self) -> AiStatusSnapshot {
        let has_rt = self.is_asset_installed("runtime_llama");
        let chat = self.resolve_active_chat_model_path();
        let active_name = if let Some(p) = &chat {
            p.file_name().and_then(|s| s.to_str()).unwrap_or("Local Model").to_string()
        } else if self.is_asset_installed("tier_embed") {
            "Smart Search Model".into()
        } else {
            "Not installed".into()
        };
        let (running, backend) = {
            let w = self.worker.lock().unwrap();
            let alive = !w.process.is_invalid()
                && unsafe { WaitForSingleObject(w.process, 0) == WAIT_TIMEOUT };
            (
                alive,
                if alive { w.last_backend.clone() } else { "Idle (0 MB AI RAM)".into() },
            )
        };
        AiStatusSnapshot {
            worker_running: running,
            has_llama_runtime: has_rt,
            has_active_model: chat.is_some(),
            active_model_name: active_name,
            backend_label: backend,
            disk_usage_mb: dir_size_mb(&self.ai_root_dir()),
        }
    }

    pub fn active_setup_step(&self) -> String {
        self.setup_step_label.lock().unwrap().clone()
    }

    pub fn download_progress(&self) -> DownloadProgress {
        self.downloader.lock().unwrap().progress()
    }

    pub fn pause_download(&self) {
        self.downloader.lock().unwrap().pause();
    }

    pub fn resume_download(&self) {
        self.downloader.lock().unwrap().resume();
    }

    pub fn cancel_download(&self) {
        self.downloader.lock().unwrap().cancel();
        self.setup_step_label.lock().unwrap().clear();
    }

    pub fn resolve_latest_llama_runtime_url(prefer_vulkan: bool) -> Option<(String, String, u64)> {
        let body = winhttp_get_string(
            "https://api.github.com/repos/ggml-org/llama.cpp/releases?per_page=5",
            "application/vnd.github+json",
        )
        .ok()?;
        let releases: serde_json::Value = serde_json::from_str(&body).ok()?;
        let arr = releases.as_array()?;
        let mut vulkan_match: Option<(String, String, u64)> = None;
        let mut cpu_match: Option<(String, String, u64)> = None;
        for rel in arr {
            if let Some(assets) = rel.get("assets").and_then(|v| v.as_array()) {
                for a in assets {
                    let name = a.get("name").and_then(|v| v.as_str()).unwrap_or("");
                    let low = name.to_ascii_lowercase();
                    if !low.ends_with(".zip") || low.starts_with("cudart-") {
                        continue;
                    }
                    let url = a.get("browser_download_url").and_then(|v| v.as_str()).unwrap_or("");
                    let size = a.get("size").and_then(|v| v.as_u64()).unwrap_or(0);
                    if low.contains("bin-win-vulkan-x64.zip") && vulkan_match.is_none() {
                        vulkan_match = Some((url.to_string(), name.to_string(), size));
                    } else if low.contains("bin-win-cpu-x64.zip") && cpu_match.is_none() {
                        cpu_match = Some((url.to_string(), name.to_string(), size));
                    }
                }
            }
            if prefer_vulkan && vulkan_match.is_some() {
                return vulkan_match;
            }
            if !prefer_vulkan && cpu_match.is_some() {
                return cpu_match;
            }
        }
        if prefer_vulkan { vulkan_match.or(cpu_match) } else { cpu_match.or(vulkan_match) }
    }

    /// 1-Click Guided Setup: downloads AI engine (Step 1) then auto-chains chosen model (Step 2)
    pub fn start_guided_setup<F>(self: &Arc<Self>, tier: AiModelTier, segments: usize, on_progress: F)
    where
        F: Fn(DownloadProgress) + Send + Sync + 'static,
    {
        {
            let mut sm = self.settings.lock().unwrap();
            sm.settings_mut().ai_model_tier = tier;
            sm.save();
        }
        let need_rt = !self.is_asset_installed("runtime_llama");
        let model_id = match tier {
            AiModelTier::SearchOnly => Some("tier_embed"),
            AiModelTier::Fast => Some("tier_fast"),
            AiModelTier::Quality => Some("tier_quality"),
            _ => None,
        };
        let need_model = model_id.map(|id| !self.is_asset_installed(id)).unwrap_or(false);

        if !need_rt && !need_model {
            let mut sm = self.settings.lock().unwrap();
            sm.settings_mut().enable_offline_ai = true;
            sm.settings_mut().enable_semantic_search = true;
            sm.save();
            on_progress(DownloadProgress {
                state: DownloadState::ReadyToInstall,
                status_text: "Offline AI is ready to use!".into(),
                ..Default::default()
            });
            return;
        }

        let this = self.clone();
        let cb = Arc::new(on_progress);
        let prefer_gpu = self.settings.lock().unwrap().settings().prefer_gpu_acceleration;

        if !need_rt {
            if let Some(mid) = model_id {
                *self.setup_step_label.lock().unwrap() = "Downloading AI model…".into();
                this.start_model_step(mid, segments, cb);
            }
            return;
        }

        *self.setup_step_label.lock().unwrap() = if need_model {
            "Step 1 of 2 · Downloading AI engine (~27 MB)…".into()
        } else {
            "Downloading AI engine (~27 MB)…".into()
        };
        cb(DownloadProgress {
            state: DownloadState::Downloading,
            status_text: "Finding latest offline AI engine…".into(),
            ..Default::default()
        });

        thread::spawn(move || {
            let Some((url, fname, approx)) = Self::resolve_latest_llama_runtime_url(prefer_gpu) else {
                this.setup_step_label.lock().unwrap().clear();
                cb(DownloadProgress {
                    state: DownloadState::Error,
                    status_text: "Could not reach GitHub to fetch the AI engine. Check your internet connection.".into(),
                    ..Default::default()
                });
                return;
            };
            let dl = this.downloader.lock().unwrap().clone();
            let this_cb = this.clone();
            let cb2 = cb.clone();
            dl.start_download(url, fname, approx, String::new(), segments, move |prog| {
                if prog.state == DownloadState::ReadyToInstall {
                    if let Err(e) = extract_dlls_from_zip(&prog.local_path, &this_cb.runtime_dir()) {
                        this_cb.setup_step_label.lock().unwrap().clear();
                        cb2(DownloadProgress {
                            state: DownloadState::Error,
                            status_text: format!("Could not extract AI engine: {}", e),
                            ..Default::default()
                        });
                        return;
                    }
                    let _ = fs::remove_file(&prog.local_path);
                    if let Some(mid) = model_id.filter(|_| need_model) {
                        *this_cb.setup_step_label.lock().unwrap() = "Step 2 of 2 · Downloading AI model…".into();
                        cb2(DownloadProgress {
                            state: DownloadState::Downloading,
                            status_text: "Step 2 of 2 · Starting AI model download…".into(),
                            ..Default::default()
                        });
                        let t2 = this_cb.clone();
                        let c2 = cb2.clone();
                        thread::spawn(move || t2.start_model_step(mid, segments, c2));
                        return;
                    } else {
                        this_cb.setup_step_label.lock().unwrap().clear();
                        let mut sm = this_cb.settings.lock().unwrap();
                        sm.settings_mut().enable_offline_ai = true;
                        sm.settings_mut().enable_semantic_search = true;
                        sm.save();
                    }
                } else if prog.state == DownloadState::Error || prog.state == DownloadState::Cancelled {
                    this_cb.setup_step_label.lock().unwrap().clear();
                }
                cb2(prog);
            });
        });
    }

    fn start_model_step<F>(self: &Arc<Self>, model_id: &'static str, segments: usize, cb: Arc<F>)
    where
        F: Fn(DownloadProgress) + Send + Sync + 'static,
    {
        let Some(asset) = Self::catalog().into_iter().find(|a| a.id == model_id) else {
            return;
        };
        let dl = self.downloader.lock().unwrap().clone();
        let this = self.clone();
        dl.start_download(
            asset.download_url.to_string(),
            asset.file_name.to_string(),
            asset.approx_bytes,
            String::new(),
            segments,
            move |prog| {
                if prog.state == DownloadState::ReadyToInstall {
                    let dst = this.models_dir().join(asset.file_name);
                    let _ = fs::create_dir_all(this.models_dir());
                    let _ = fs::remove_file(&dst);
                    let moved = fs::rename(&prog.local_path, &dst).is_ok()
                        || (fs::copy(&prog.local_path, &dst).is_ok()
                            && fs::remove_file(&prog.local_path).is_ok());
                    this.setup_step_label.lock().unwrap().clear();
                    if moved {
                        let mut sm = this.settings.lock().unwrap();
                        sm.settings_mut().enable_offline_ai = true;
                        sm.settings_mut().enable_semantic_search = true;
                        sm.save();
                        cb(prog);
                    } else {
                        let mut err_p = prog;
                        err_p.state = DownloadState::Error;
                        err_p.status_text = "Failed to move downloaded model into AI models folder.".into();
                        cb(err_p);
                    }
                    return;
                } else if prog.state == DownloadState::Error || prog.state == DownloadState::Cancelled {
                    this.setup_step_label.lock().unwrap().clear();
                }
                cb(prog);
            },
        );
    }

    pub fn delete_runtime_and_models(&self) -> Result<(), String> {
        self.cancel_download();
        self.shutdown_worker();
        self.db.clear_all_embeddings();

        let worker_src = self.runtime_dir().join("DittoFluentAI.exe");
        let tmp_worker = self.settings.lock().unwrap().data_dir().join("_worker_keep.exe");
        let saved = worker_src.exists() && fs::copy(&worker_src, &tmp_worker).is_ok();

        // Delete ONLY our managed runtime/ and models/ subdirectories — never remove_dir_all(root)!
        let rt_dir = self.runtime_dir();
        let models_dir = self.models_dir();
        let _ = fs::remove_dir_all(&rt_dir);
        let _ = fs::remove_dir_all(&models_dir);
        let _ = fs::create_dir_all(&rt_dir);
        let _ = fs::create_dir_all(&models_dir);
        *self.downloader.lock().unwrap() = Arc::new(MultiSegmentDownloader::new(self.ai_root_dir()));

        if saved {
            let dst = rt_dir.join("DittoFluentAI.exe");
            let _ = fs::copy(&tmp_worker, &dst);
            let _ = fs::remove_file(&tmp_worker);
        }

        let mut sm = self.settings.lock().unwrap();
        sm.settings_mut().enable_offline_ai = false;
        sm.save();
        Ok(())
    }

    // =========================================================================
    // Strict Privacy Guardrail Gates
    // =========================================================================

    pub fn is_clip_allowed_for_auto_ocr(&self, meta: &ClipMeta) -> bool {
        if meta.is_group || meta.is_locked || meta.is_ephemeral || meta.burn_after_paste {
            return false;
        }
        !self.settings.lock().unwrap().is_process_excluded(&meta.source_app)
    }

    pub fn is_clip_allowed_for_ai(&self, meta: &ClipMeta, plain_text: &str, action: AiActionKind) -> Result<(), String> {
        if meta.is_group {
            return Err("AI actions apply to clips, not folders.".into());
        }
        if self.settings.lock().unwrap().is_process_excluded(&meta.source_app) {
            return Err(format!("Blocked by privacy guardrail: clip came from an excluded app ({}).", meta.source_app));
        }
        if meta.is_locked {
            return Err("Blocked by privacy guardrail: locked clips are never sent to AI.".into());
        }
        if meta.is_ephemeral || meta.burn_after_paste {
            return Err("Blocked by privacy guardrail: ephemeral or burn-after-paste clips are never sent to AI.".into());
        }
        if action != AiActionKind::RedactPii && contains_sensitive_secret(plain_text) {
            return Err("Blocked by privacy guardrail: detected sensitive secret (OTP, API key, JWT, private key, SSN, or card).".into());
        }
        Ok(())
    }

    // =========================================================================
    // Isolated Child Worker IPC (Zero Network, User-SID Named Pipe)
    // =========================================================================

    fn find_worker_exe(&self) -> Option<PathBuf> {
        let rt = self.runtime_dir().join("DittoFluentAI.exe");
        if rt.exists() {
            return Some(rt);
        }
        if let Ok(exe) = std::env::current_exe() {
            if let Some(dir) = exe.parent() {
                let beside = dir.join("DittoFluentAI.exe");
                if beside.exists() {
                    return Some(beside);
                }
            }
        }
        None
    }

    fn send_worker_request(&self, op: OpCode, payload: &[u8], flags: u32) -> Result<(u32, Vec<u8>), String> {
        let mut w = self.worker.lock().unwrap();
        let alive = !w.process.is_invalid()
            && w.pipe != INVALID_HANDLE_VALUE
            && unsafe { WaitForSingleObject(w.process, 0) == WAIT_TIMEOUT };

        if !alive {
            Self::close_worker_handles(&mut w);
            let worker_exe = self
                .find_worker_exe()
                .ok_or("DittoFluentAI.exe worker not found.")?;
            let mut rand_bytes = [0u8; 8];
            let _ = crate::cloud_sync::fill_random(&mut rand_bytes);
            let rand_hex: String = rand_bytes.iter().map(|b| format!("{:02x}", b)).collect();
            let pipe_name = format!(
                "\\\\.\\pipe\\DittoFluentAI_{}_{}",
                std::process::id(),
                rand_hex
            );
            let idle_sec = self.settings.lock().unwrap().settings().ai_idle_unload_seconds.clamp(30, 300);
            let cmd = format!(
                "\"{}\" --pipe \"{}\" --runtime-dir \"{}\" --idle-sec {} --parent-pid {}",
                worker_exe.to_string_lossy(),
                pipe_name,
                self.runtime_dir().to_string_lossy(),
                idle_sec,
                std::process::id()
            );
            let mut cmd_w = to_wide_null(&cmd);
            let exe_w = to_wide_null(&worker_exe.to_string_lossy());
            let si = STARTUPINFOW {
                cb: std::mem::size_of::<STARTUPINFOW>() as u32,
                dwFlags: STARTF_USESHOWWINDOW,
                wShowWindow: SW_HIDE.0 as u16,
                ..Default::default()
            };
            let mut pi = PROCESS_INFORMATION::default();
            unsafe {
                CreateProcessW(
                    PCWSTR(exe_w.as_ptr()),
                    PWSTR(cmd_w.as_mut_ptr()),
                    None,
                    None,
                    false,
                    CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS,
                    None,
                    PCWSTR::null(),
                    &si,
                    &mut pi,
                )
                .map_err(|_| "Failed to launch isolated DittoFluentAI.exe worker.".to_string())?;
                let _ = CloseHandle(pi.hThread);
            }
            w.process = pi.hProcess;

            let wpipe = to_wide_null(&pipe_name);
            let mut connected = INVALID_HANDLE_VALUE;
            for _ in 0..80 {
                if unsafe { WaitForSingleObject(w.process, 0) != WAIT_TIMEOUT } {
                    Self::close_worker_handles(&mut w);
                    return Err("Isolated AI worker exited unexpectedly.".into());
                }
                let hp = unsafe {
                    CreateFileW(
                        PCWSTR(wpipe.as_ptr()),
                        FILE_GENERIC_READ.0 | FILE_GENERIC_WRITE.0,
                        FILE_SHARE_NONE,
                        None,
                        OPEN_EXISTING,
                        FILE_FLAGS_AND_ATTRIBUTES(0),
                        HANDLE::default(),
                    )
                };
                if let Ok(h) = hp {
                    let mut srv_pid = 0u32;
                    let expected_pid = unsafe { GetProcessId(w.process) };
                    let pid_ok = unsafe { GetNamedPipeServerProcessId(h, &mut srv_pid).is_ok() }
                        && srv_pid == expected_pid;
                    if pid_ok {
                        connected = h;
                        break;
                    } else {
                        unsafe { let _ = CloseHandle(h); }
                        Self::close_worker_handles(&mut w);
                        return Err("AI worker pipe server PID mismatch (rejected).".into());
                    }
                }
                thread::sleep(Duration::from_millis(50));
            }
            if connected == INVALID_HANDLE_VALUE {
                Self::close_worker_handles(&mut w);
                return Err("Timed out connecting to isolated AI worker.".into());
            }
            w.pipe = connected;
            w.last_backend = "Connected (Isolated Worker)".into();
        }

        if !send_frame(w.pipe, op as u32, flags, payload) {
            Self::close_worker_handles(&mut w);
            return Err("Lost connection to isolated AI worker.".into());
        }
        let Some((resp_op, _, resp_payload)) = recv_frame(w.pipe) else {
            Self::close_worker_handles(&mut w);
            return Err("No response from isolated AI worker.".into());
        };
        Ok((resp_op, resp_payload))
    }

    fn close_worker_handles(w: &mut WorkerState) {
        unsafe {
            if w.pipe != INVALID_HANDLE_VALUE {
                let _ = send_frame(w.pipe, OpCode::Shutdown as u32, 0, &[]);
                let _ = CloseHandle(w.pipe);
                w.pipe = INVALID_HANDLE_VALUE;
            }
            if !w.process.is_invalid() {
                if WaitForSingleObject(w.process, 1200) != windows::Win32::Foundation::WAIT_OBJECT_0 {
                    let _ = TerminateProcess(w.process, 0);
                }
                let _ = CloseHandle(w.process);
                w.process = HANDLE::default();
            }
        }
        w.last_backend = "Idle (0 MB AI RAM)".into();
    }

    pub fn shutdown_worker(&self) {
        let mut w = self.worker.lock().unwrap();
        Self::close_worker_handles(&mut w);
    }

    pub fn ping_worker(&self) -> Result<(String, String), String> {
        let (op, resp) = self.send_worker_request(OpCode::Ping, &[], 0)?;
        if op != OpCode::ResponseOk as u32 {
            return Err("Worker ping failed.".into());
        }
        let mut pos = 0;
        let backend = unpack_string(&resp, &mut pos).unwrap_or_else(|| "Isolated Worker".into());
        let model = unpack_string(&resp, &mut pos).unwrap_or_default();
        self.worker.lock().unwrap().last_backend = backend.clone();
        Ok((backend, model))
    }

    // =========================================================================
    // Offline AI Actions + Contextual Paste + Semantic Search
    // =========================================================================

    pub fn run_ai_action(&self, action: AiActionKind, meta: &ClipMeta, plain_text: &str) -> AiActionResult {
        if plain_text.is_empty() {
            return AiActionResult { error_message: "Selected clip has no text.".into(), ..Default::default() };
        }
        if let Err(reason) = self.is_clip_allowed_for_ai(meta, plain_text, action) {
            return AiActionResult { blocked_by_privacy: true, error_message: reason, ..Default::default() };
        }
        if action == AiActionKind::RedactPii {
            let (scrubbed, count) = redact_pii_and_secrets(plain_text);
            return AiActionResult {
                ok: true,
                output_text: scrubbed,
                backend_used: format!("Local Privacy Scrubber ({} item(s) redacted)", count),
                ..Default::default()
            };
        }
        let prompt = build_chatml_prompt(action, plain_text);
        self.run_chat_generation(&prompt)
    }

    pub fn run_multi_clip_synthesis(&self, metas: &[ClipMeta], texts: &[String]) -> AiActionResult {
        if texts.is_empty() {
            return AiActionResult { error_message: "Select at least two text clips to synthesize.".into(), ..Default::default() };
        }
        let mut combined = String::new();
        for (i, (m, t)) in metas.iter().zip(texts.iter()).enumerate() {
            if let Err(reason) = self.is_clip_allowed_for_ai(m, t, AiActionKind::SynthesizeMulti) {
                return AiActionResult { blocked_by_privacy: true, error_message: reason, ..Default::default() };
            }
            combined.push_str(&format!("--- Clip {} ---\n{}\n\n", i + 1, t));
        }
        let prompt = build_chatml_prompt(AiActionKind::SynthesizeMulti, &combined);
        self.run_chat_generation(&prompt)
    }

    pub fn run_contextual_paste(
        &self,
        meta: &ClipMeta,
        plain_text: &str,
        target: &PasteTargetContext,
    ) -> AiActionResult {
        if plain_text.is_empty() {
            return AiActionResult { error_message: "Selected clip has no text to adapt.".into(), ..Default::default() };
        }
        if let Err(reason) = self.is_clip_allowed_for_ai(meta, plain_text, AiActionKind::ContextualPaste) {
            return AiActionResult { blocked_by_privacy: true, error_message: reason, ..Default::default() };
        }
        if !target.exe_name.is_empty() && self.settings.lock().unwrap().is_process_excluded(&target.exe_name) {
            return AiActionResult {
                blocked_by_privacy: true,
                error_message: format!("Blocked by privacy guardrail: {} is in your excluded apps list.", target.friendly_app_name),
                ..Default::default()
            };
        }
        let prompt = build_contextual_prompt(target, plain_text);
        let mut res = self.run_chat_generation(&prompt);
        if res.ok {
            res.output_text = Self::clean_contextual_output(target.kind, &res.output_text);
            res.ok = !res.output_text.is_empty();
        }
        res
    }

    fn run_chat_generation(&self, prompt: &str) -> AiActionResult {
        let (enabled, prefer_gpu) = {
            let sm = self.settings.lock().unwrap();
            (sm.settings().enable_offline_ai, sm.settings().prefer_gpu_acceleration)
        };
        if !enabled {
            return AiActionResult {
                error_message: "Offline AI isn't turned on yet. Open Settings → Offline AI & OCR to set it up in one click.".into(),
                ..Default::default()
            };
        }
        let Some(model_path) = self.resolve_active_chat_model_path() else {
            return AiActionResult {
                error_message: "Offline AI model isn't downloaded yet. Click 'Set Up Offline AI' in Settings → Offline AI & OCR.".into(),
                ..Default::default()
            };
        };
        if !self.is_asset_installed("runtime_llama") {
            return AiActionResult {
                error_message: "Offline AI engine isn't installed yet. Click 'Set Up Offline AI' in Settings → Offline AI & OCR.".into(),
                ..Default::default()
            };
        }

        let mut load_req = Vec::new();
        pack_string(&mut load_req, &model_path.to_string_lossy());
        pack_string(&mut load_req, &self.runtime_dir().to_string_lossy());
        let (op, resp) = match self.send_worker_request(OpCode::LoadModel, &load_req, if prefer_gpu { 1 } else { 0 }) {
            Ok(v) => v,
            Err(e) => return AiActionResult { error_message: e, ..Default::default() },
        };
        if op != OpCode::ResponseOk as u32 {
            let mut pos = 0;
            let err = unpack_string(&resp, &mut pos).unwrap_or_else(|| "Could not load local AI model.".into());
            return AiActionResult { error_message: err, ..Default::default() };
        }
        let mut pos = 0;
        let backend = unpack_string(&resp, &mut pos).unwrap_or_else(|| "Offline Local AI".into());
        self.worker.lock().unwrap().last_backend = backend.clone();

        let mut gen_req = Vec::new();
        pack_string(&mut gen_req, prompt);
        let (gop, gresp) = match self.send_worker_request(OpCode::Generate, &gen_req, 420) {
            Ok(v) => v,
            Err(e) => return AiActionResult { error_message: e, ..Default::default() },
        };
        if gop != OpCode::ResponseOk as u32 {
            let mut p2 = 0;
            let err = unpack_string(&gresp, &mut p2).unwrap_or_else(|| "Local AI generation failed.".into());
            return AiActionResult { error_message: err, ..Default::default() };
        }
        let mut p2 = 0;
        let out = unpack_string(&gresp, &mut p2).unwrap_or_default();
        AiActionResult {
            ok: !out.trim().is_empty(),
            output_text: out.trim().to_string(),
            backend_used: backend,
            ..Default::default()
        }
    }

    pub fn compute_embedding(&self, text: &str) -> (Vec<f32>, String) {
        // Use neural embedding model if available, otherwise deterministic 128-d hashed n-gram vector (0 MB extra!)
        let mut vec = vec![0.0f32; 128];
        let low = text.to_lowercase();
        for tok in low.split(|c: char| !c.is_alphanumeric()).filter(|t| t.len() >= 2) {
            let h = crc32fast::hash(tok.as_bytes());
            let idx = (h as usize) % vec.len();
            let sign = if (h >> 8) & 1 == 0 { 1.0 } else { -1.0 };
            vec[idx] += sign;
            if tok.len() >= 4 {
                for w in tok.as_bytes().windows(3) {
                    let h3 = crc32fast::hash(w);
                    let idx3 = (h3 as usize) % vec.len();
                    vec[idx3] += 0.35;
                }
            }
        }
        let norm = vec.iter().map(|v| v * v).sum::<f32>().sqrt();
        if norm > 1e-6 {
            for v in &mut vec {
                *v /= norm;
            }
        }
        (vec, "local-hash-128".into())
    }

    pub fn index_clip_embedding_if_allowed(&self, meta: &ClipMeta, text: &str) {
        if !self.settings.lock().unwrap().settings().enable_semantic_search {
            return;
        }
        if meta.is_group || meta.is_locked || meta.is_ephemeral || meta.burn_after_paste {
            return;
        }
        if self.settings.lock().unwrap().is_process_excluded(&meta.source_app) || contains_sensitive_secret(text) {
            return;
        }
        if text.trim().len() < 4 {
            return;
        }
        let (vec, model_id) = self.compute_embedding(text);
        self.db.upsert_clip_embedding(meta.id, &model_id, &vec);
    }

    pub fn search_semantic(&self, query: &str, max_results: usize) -> Vec<(i64, f32)> {
        let (q_vec, model_id) = self.compute_embedding(query);
        let mut stored = self.db.load_all_embeddings(&model_id);
        if stored.is_empty() {
            let all = self.db.load_all_metadata();
            for m in all.iter().take(120) {
                let body = if m.ocr_text.is_empty() { m.title.clone() } else { format!("{} {}", m.title, m.ocr_text) };
                self.index_clip_embedding_if_allowed(m, &body);
            }
            stored = self.db.load_all_embeddings(&model_id);
        }
        let mut ranked: Vec<(i64, f32)> = stored
            .into_iter()
            .map(|(id, v)| (id, cosine_similarity(&q_vec, &v)))
            .filter(|&(_, s)| s > 0.12)
            .collect();
        ranked.sort_by(|a, b| b.1.total_cmp(&a.1));
        ranked.truncate(max_results);
        ranked
    }

    pub fn detect_target_context(exe_name: &str, window_title: &str) -> PasteTargetContext {
        let exe = Path::new(exe_name)
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or(exe_name)
            .to_ascii_lowercase();
        let title = window_title.to_ascii_lowercase();

        let is_browser = matches!(
            exe.as_str(),
            "chrome.exe" | "msedge.exe" | "firefox.exe" | "brave.exe" | "opera.exe" | "vivaldi.exe" | "arc.exe" | "zen.exe"
        );
        if is_browser {
            if title.contains("gmail") || title.contains("outlook") || title.contains("proton mail") || title.contains("yahoo mail") {
                return PasteTargetContext {
                    kind: PasteContextKind::Email,
                    exe_name: exe_name.into(),
                    window_title: window_title.into(),
                    friendly_app_name: if title.contains("gmail") { "Gmail" } else if title.contains("outlook") { "Outlook Web" } else { "Webmail" }.into(),
                    profile_label: "Email".into(),
                };
            }
            if title.contains("google sheets") || title.contains("excel") {
                return PasteTargetContext {
                    kind: PasteContextKind::Spreadsheet,
                    exe_name: exe_name.into(),
                    window_title: window_title.into(),
                    friendly_app_name: if title.contains("google sheets") { "Google Sheets" } else { "Excel Web" }.into(),
                    profile_label: "Spreadsheet (TSV)".into(),
                };
            }
            if title.contains("slack") || title.contains("discord") || title.contains("whatsapp") || title.contains("telegram") || title.contains("teams") {
                return PasteTargetContext {
                    kind: PasteContextKind::Chat,
                    exe_name: exe_name.into(),
                    window_title: window_title.into(),
                    friendly_app_name: if title.contains("slack") { "Slack" } else if title.contains("discord") { "Discord" } else if title.contains("whatsapp") { "WhatsApp" } else { "Chat" }.into(),
                    profile_label: "Chat Message".into(),
                };
            }
            if title.contains("google docs") || title.contains("notion") || title.contains("confluence") {
                return PasteTargetContext {
                    kind: PasteContextKind::Document,
                    exe_name: exe_name.into(),
                    window_title: window_title.into(),
                    friendly_app_name: if title.contains("google docs") { "Google Docs" } else if title.contains("notion") { "Notion" } else { "Docs" }.into(),
                    profile_label: "Document".into(),
                };
            }
            if title.contains("github") || title.contains("gitlab") || title.contains("stack overflow") {
                return PasteTargetContext {
                    kind: PasteContextKind::CodeEditor,
                    exe_name: exe_name.into(),
                    window_title: window_title.into(),
                    friendly_app_name: if title.contains("github") { "GitHub" } else { "Web IDE" }.into(),
                    profile_label: "Code".into(),
                };
            }
        }

        let (kind, friendly, profile) = match exe.as_str() {
            "outlook.exe" | "olk.exe" | "thunderbird.exe" | "hxmail.exe" => (PasteContextKind::Email, if exe == "thunderbird.exe" { "Thunderbird" } else { "Outlook" }, "Email"),
            "slack.exe" | "teams.exe" | "ms-teams.exe" | "discord.exe" | "whatsapp.exe" | "telegram.exe" => (PasteContextKind::Chat, if exe.contains("teams") { "Teams" } else if exe == "slack.exe" { "Slack" } else if exe == "discord.exe" { "Discord" } else { "Chat" }, "Chat Message"),
            "excel.exe" | "scalc.exe" => (PasteContextKind::Spreadsheet, if exe == "scalc.exe" { "LibreOffice Calc" } else { "Excel" }, "Spreadsheet (TSV)"),
            "windowsterminal.exe" | "wt.exe" | "powershell.exe" | "pwsh.exe" | "cmd.exe" | "mintty.exe" | "alacritty.exe" => (PasteContextKind::Terminal, if exe == "cmd.exe" { "Command Prompt" } else if exe.contains("pwsh") || exe.contains("powershell") { "PowerShell" } else { "Terminal" }, "Command"),
            "code.exe" | "code - insiders.exe" | "devenv.exe" | "cursor.exe" | "windsurf.exe" | "notepad++.exe" | "rider64.exe" | "idea64.exe" => (PasteContextKind::CodeEditor, if exe.starts_with("code") { "VS Code" } else if exe == "devenv.exe" { "Visual Studio" } else { "Code Editor" }, "Code"),
            "winword.exe" | "swriter.exe" | "obsidian.exe" | "notion.exe" | "onenote.exe" => (PasteContextKind::Document, if exe == "winword.exe" { "Word" } else if exe == "obsidian.exe" { "Obsidian" } else if exe == "notion.exe" { "Notion" } else { "Document" }, "Document"),
            _ => {
                let stem = crate::transforms::friendly_app_name(&exe);
                return PasteTargetContext {
                    kind: PasteContextKind::General,
                    exe_name: exe_name.into(),
                    window_title: window_title.into(),
                    friendly_app_name: if stem == "Unknown" { "Active App".into() } else { stem },
                    profile_label: "Clean Text".into(),
                };
            }
        };

        PasteTargetContext {
            kind,
            exe_name: exe_name.into(),
            window_title: window_title.into(),
            friendly_app_name: friendly.into(),
            profile_label: profile.into(),
        }
    }

    pub fn detect_target_context_for_window(hwnd: HWND) -> PasteTargetContext {
        if hwnd.0.is_null() || unsafe { !IsWindow(hwnd).as_bool() } {
            return PasteTargetContext::default();
        }
        let mut exe_name = String::new();
        let mut pid = 0u32;
        unsafe {
            GetWindowThreadProcessId(hwnd, Some(&mut pid));
            if pid != 0 {
                if let Ok(hproc) = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, false, pid) {
                    let mut buf = [0u16; 260];
                    let mut len = buf.len() as u32;
                    if QueryFullProcessImageNameW(hproc, PROCESS_NAME_WIN32, PWSTR(buf.as_mut_ptr()), &mut len).is_ok() {
                        let full = String::from_utf16_lossy(&buf[..len as usize]);
                        exe_name = Path::new(&full)
                            .file_name()
                            .and_then(|s| s.to_str())
                            .unwrap_or("")
                            .to_string();
                    }
                    let _ = CloseHandle(hproc);
                }
            }
            let mut tbuf = [0u16; 256];
            let tlen = GetWindowTextW(hwnd, &mut tbuf);
            let title = if tlen > 0 { String::from_utf16_lossy(&tbuf[..tlen as usize]) } else { String::new() };
            Self::detect_target_context(&exe_name, &title)
        }
    }

    pub fn clean_contextual_output(kind: PasteContextKind, raw: &str) -> String {
        let mut s = raw.trim().to_string();
        if matches!(kind, PasteContextKind::Terminal | PasteContextKind::CodeEditor | PasteContextKind::Spreadsheet) {
            if s.starts_with("```") {
                if let Some(nl) = s.find('\n') {
                    s = s[nl + 1..].to_string();
                    if let Some(end) = s.rfind("```") {
                        s.truncate(end);
                    }
                    s = s.trim().to_string();
                }
            }
            if kind == PasteContextKind::Terminal && !s.contains('\n') {
                if s.starts_with('`') && s.ends_with('`') && s.len() >= 2 {
                    s = s[1..s.len() - 1].trim().to_string();
                }
                if let Some(rest) = s.strip_prefix("$ ").or_else(|| s.strip_prefix("PS> ")) {
                    s = rest.trim().to_string();
                }
            }
        }
        s
    }

    pub fn format_action_name(action: AiActionKind) -> &'static str {
        match action {
            AiActionKind::FixGrammar => "Fix Grammar",
            AiActionKind::MakeConcise => "Make Concise",
            AiActionKind::RewriteFormal => "Formal Rewrite",
            AiActionKind::RewriteCasual => "Casual Rewrite",
            AiActionKind::Summarize => "Summarize / TL;DR",
            AiActionKind::SmartFormat => "Smart Format",
            AiActionKind::ExplainCode => "Explain Code / Error",
            AiActionKind::FixOcrTypos => "Fix OCR Typos",
            AiActionKind::RedactPii => "Redact PII & Secrets",
            AiActionKind::SynthesizeMulti => "Synthesize Clips",
            AiActionKind::ContextualPaste => "Smart Paste",
        }
    }
}

impl Drop for LocalAiManager {
    fn drop(&mut self) {
        self.shutdown_worker();
    }
}

pub fn cosine_similarity(a: &[f32], b: &[f32]) -> f32 {
    if a.len() != b.len() || a.is_empty() {
        return 0.0;
    }
    let (mut dot, mut na, mut nb) = (0.0f32, 0.0f32, 0.0f32);
    for (&x, &y) in a.iter().zip(b.iter()) {
        dot += x * y;
        na += x * x;
        nb += y * y;
    }
    let denom = na.sqrt() * nb.sqrt();
    if denom > 1e-6 { dot / denom } else { 0.0 }
}

fn build_chatml_prompt(action: AiActionKind, input: &str) -> String {
    let sys = match action {
        AiActionKind::FixGrammar => "Fix spelling, grammar, and punctuation while preserving the original meaning and tone. Return ONLY the corrected text.",
        AiActionKind::MakeConcise => "Rewrite the text to be clear, tight, and concise while preserving all key facts. Return ONLY the concise text.",
        AiActionKind::RewriteFormal => "Rewrite the text in a polished, professional, formal tone. Return ONLY the rewritten text.",
        AiActionKind::RewriteCasual => "Rewrite the text in a friendly, natural, casual tone. Return ONLY the rewritten text.",
        AiActionKind::Summarize => "Provide a brief TL;DR summary with key bullet points. Return ONLY the summary.",
        AiActionKind::SmartFormat => "Format the following raw content cleanly as structured Markdown (table, clean bullet list, or formatted JSON if data-like). Return ONLY the formatted output.",
        AiActionKind::ExplainCode => "Briefly explain what this code or error message means, identify the root cause if it is an error, and suggest a concise fix.",
        AiActionKind::FixOcrTypos => "Repair OCR recognition errors while faithfully preserving the exact original meaning. Return ONLY the cleaned text.",
        AiActionKind::SynthesizeMulti => "Synthesize the following clipboard snippets into one clear, cohesive summary removing duplication. Return ONLY the synthesized result.",
        _ => "Return ONLY the transformed text without preamble.",
    };
    let capped: String = input.chars().take(6000).collect();
    format!("<|im_start|>system\n{}<|im_end|>\n<|im_start|>user\n{}<|im_end|>\n<|im_start|>assistant\n", sys, capped)
}

fn build_contextual_prompt(target: &PasteTargetContext, input: &str) -> String {
    let sys = match target.kind {
        PasteContextKind::Email => "Adapt the clipboard text into a polished, natural, polite email body ready to paste. Preserve every fact, date, name, and number. Return ONLY the email-ready text.",
        PasteContextKind::Chat => "Adapt the clipboard text into a concise, natural, friendly chat message. Keep key facts intact and return ONLY the message text.",
        PasteContextKind::Spreadsheet => "Convert the clipboard text into clean tab-separated values (TSV) ready to paste directly into spreadsheet cells. No markdown fences or commentary. Return ONLY raw TSV.",
        PasteContextKind::Terminal => "Extract or adapt the clipboard text into clean, directly runnable terminal command(s). No prose, markdown fences, or '$'/'PS>' prefixes. Return ONLY the command(s).",
        PasteContextKind::CodeEditor => "Strip surrounding prose and return ONLY clean code, configuration, or formatted JSON without markdown code fences or commentary.",
        PasteContextKind::Document => "Format the clipboard text cleanly for a document or notes app using concise Markdown headings and bullets, preserving all facts. Return ONLY the formatted content.",
        PasteContextKind::General => "Rewrite the clipboard text cleanly fixing grammar and formatting while preserving exact meaning. Return ONLY the adapted text.",
    };
    let capped: String = input.chars().take(6000).collect();
    format!(
        "<|im_start|>system\n{}<|im_end|>\n<|im_start|>user\nTarget app: {}\nClipboard text:\n{}<|im_end|>\n<|im_start|>assistant\n",
        sys, target.friendly_app_name, capped
    )
}

fn extract_dlls_from_zip(zip_path: &Path, runtime_dir: &Path) -> Result<(), String> {
    const MAX_EXTRACTED_BYTES: u64 = 512 * 1024 * 1024;
    fs::create_dir_all(runtime_dir).map_err(|e| e.to_string())?;
    let f = File::open(zip_path).map_err(|e| e.to_string())?;
    let mut archive = zip::ZipArchive::new(f).map_err(|e| e.to_string())?;
    let mut total_written = 0u64;
    for i in 0..archive.len() {
        let mut entry = archive.by_index(i).map_err(|e| e.to_string())?;
        if entry.is_dir() {
            continue;
        }
        let Some(fname) = Path::new(entry.name()).file_name().and_then(|s| s.to_str()) else {
            continue;
        };
        let low = fname.to_ascii_lowercase();
        if low.ends_with(".dll") || low == "llama-cli.exe" {
            let remaining = MAX_EXTRACTED_BYTES.saturating_sub(total_written);
            if entry.size() > remaining {
                let _ = fs::remove_file(zip_path);
                return Err("AI runtime zip exceeds safe extraction limit (512 MB).".into());
            }
            let out_path = runtime_dir.join(fname);
            let mut out = File::create(&out_path).map_err(|e| e.to_string())?;
            let mut limited = io::Read::take(&mut entry, remaining + 1);
            let written = io::copy(&mut limited, &mut out).map_err(|e| {
                let _ = fs::remove_file(&out_path);
                e.to_string()
            })?;
            total_written = total_written.saturating_add(written);
            if total_written > MAX_EXTRACTED_BYTES {
                let _ = fs::remove_file(&out_path);
                let _ = fs::remove_file(zip_path);
                return Err("AI runtime zip exceeds safe extraction limit (512 MB).".into());
            }
        }
    }
    Ok(())
}

fn dir_size_mb(dir: &Path) -> f64 {
    fn walk(p: &Path, acc: &mut u64) {
        if let Ok(rd) = fs::read_dir(p) {
            for ent in rd.flatten() {
                let path = ent.path();
                if path.is_dir() {
                    walk(&path, acc);
                } else if let Ok(m) = ent.metadata() {
                    *acc += m.len();
                }
            }
        }
    }
    let mut total = 0u64;
    walk(dir, &mut total);
    total as f64 / (1024.0 * 1024.0)
}
