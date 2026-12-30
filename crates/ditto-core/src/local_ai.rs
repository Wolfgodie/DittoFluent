use crate::ai_protocol::{pack_string, recv_frame, send_frame, unpack_string, OpCode};
use crate::db::Database;
use crate::models::*;
use crate::ocr::{contains_sensitive_secret, redact_pii_and_secrets};
use crate::settings::{to_wide_null, SettingsManager};
use crate::updater::{DownloadProgress, DownloadState, MultiSegmentDownloader};
use std::fs::{self, File};
use std::io;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicU64, Ordering};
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
    cancellation: AtomicU64,
    downloader: Mutex<Arc<MultiSegmentDownloader>>,
    setup_step_label: Arc<Mutex<String>>,
}

// Only the owned worker holds the other end of this local pipe. Killing that
// process releases a synchronous read or write. Join before releasing its handle.
fn bounded_request<T>(
    process: HANDLE,
    timeout: Duration,
    cancellation: &AtomicU64,
    generation: u64,
    exchange: impl FnOnce() -> Option<T>,
) -> Result<T, &'static str> {
    let raw = process.0 as usize;
    thread::scope(|scope| {
        let (done, wait) = std::sync::mpsc::channel();
        let guard = scope.spawn(move || {
            let deadline = std::time::Instant::now() + timeout;
            loop {
                let remaining = deadline.saturating_duration_since(std::time::Instant::now());
                match wait.recv_timeout(remaining.min(Duration::from_millis(50))) {
                    Err(std::sync::mpsc::RecvTimeoutError::Timeout) => {}
                    _ => return Ok(()),
                }
                let cancelled = cancellation.load(Ordering::Acquire) != generation;
                if cancelled || std::time::Instant::now() >= deadline {
                    unsafe {
                        let _ = TerminateProcess(HANDLE(raw as _), 1);
                    }
                    return Err(if cancelled {
                        "AI request cancelled."
                    } else {
                        "AI worker timed out."
                    });
                }
            }
        });
        let response = exchange();
        let _ = done.send(());
        guard.join().map_err(|_| "AI watchdog failed.")??;
        response.ok_or("AI worker disconnected.")
    })
}

impl LocalAiManager {
    pub fn new(db: Arc<Database>, settings: Arc<Mutex<SettingsManager>>) -> Self {
        let (root, is_custom) = {
            let sm = settings.lock().unwrap();
            let custom = !sm.settings().ai_storage_path.trim().is_empty();
            (Self::compute_root_dir(&sm), custom)
        };
        if !is_custom || root.exists() || root.parent().is_some_and(Path::exists) {
            let _ = fs::create_dir_all(root.join("runtime"));
            let _ = fs::create_dir_all(root.join("models"));
        }
        Self {
            db,
            settings,
            cancellation: AtomicU64::new(0),
            worker: Mutex::new(WorkerState::default()),
            downloader: Mutex::new(Arc::new(MultiSegmentDownloader::new(root))),
            setup_step_label: Arc::new(Mutex::new(String::new())),
        }
    }

    pub fn legacy_runtime_present(&self) -> bool {
        self.runtime_dir().join("llama.dll").is_file() && !self.pinned_dir().join("llama.dll").is_file()
    }

    fn compute_root_dir(sm: &SettingsManager) -> PathBuf {
        let custom = sm.settings().ai_storage_path.trim();
        if !custom.is_empty() {
            return PathBuf::from(custom);
        }
        sm.data_dir().join("AI")
    }

    pub fn ai_root_available(&self) -> bool {
        let custom = self.settings.lock().unwrap().settings().ai_storage_path.trim().to_string();
        if custom.is_empty() {
            return true;
        }
        let p = PathBuf::from(&custom);
        p.exists() && p.is_dir()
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
                display_name: "Embedding model (unused)",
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
            let trimmed = new_dir.trim().to_string();
            sm.settings_mut().ai_storage_path = trimmed.clone();
            sm.persist_ai_location_pointer(&trimmed);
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
            return self.active_runtime().join("llama.dll").is_file();
        }
        Self::catalog()
            .into_iter()
            .find(|a| a.id == asset_id)
            .map(|a| self.models_dir().join(a.file_name).exists())
            .unwrap_or(false)
    }

    pub fn is_tier_ready(&self, tier: AiModelTier) -> bool {
        if tier == AiModelTier::SearchOnly {
            return self.settings.lock().unwrap().settings().enable_semantic_search;
        }
        if !self.is_asset_installed("runtime_llama") {
            return false;
        }
        match tier {
            AiModelTier::Fast => self.is_asset_installed("tier_fast"),
            AiModelTier::Quality => self.is_asset_installed("tier_quality"),
            AiModelTier::CustomGguf => {
                let p = self.settings.lock().unwrap().settings().custom_gguf_path.clone();
                !p.is_empty() && Path::new(&p).exists()
            }
            AiModelTier::SearchOnly | AiModelTier::NeuralOcr => false,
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
            "Embedding model (unused)".into()
        } else {
            "Not installed".into()
        };
        let available = self.ai_root_available();
        let (running, backend) = {
            let w = self.worker.lock().unwrap();
            let alive = !w.process.is_invalid()
                && unsafe { WaitForSingleObject(w.process, 0) == WAIT_TIMEOUT };
            (
                alive,
                if !available {
                    "Storage path unavailable (setting preserved)".into()
                } else if alive {
                    w.last_backend.clone()
                } else {
                    "Idle (0 MB AI RAM)".into()
                },
            )
        };
        AiStatusSnapshot {
            worker_running: running,
            has_llama_runtime: available && has_rt,
            has_active_model: available && chat.is_some(),
            active_model_name: active_name,
            backend_label: backend,
            disk_usage_mb: if available { dir_size_mb(&self.ai_root_dir()) } else { 0.0 },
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

    fn pinned_runtime(vulkan: bool) -> (String, String, u64, String) {
        let (kind, bytes, sha) = if vulkan {
            (
                "vulkan",
                31_200_190,
                "f34d777f0580c6553a7d36689059e48eca683378660fa3c3f533f607824ce004",
            )
        } else {
            (
                "cpu",
                27_796_475,
                "504738c571cbdaed69e8ac227e0dc8f4b618741fb63989da823f6d7faffac9d5",
            )
        };
        let file = format!("llama-b13751-bin-win-{kind}-x64.zip");
        let url = format!("https://github.com/ggml-org/llama.cpp/releases/download/b13751/{file}");
        (url, file, bytes, sha.to_owned())
    }

    fn pinned_dir(&self) -> PathBuf {
        self.runtime_dir().join("b13751")
    }

    fn active_runtime(&self) -> PathBuf {
        let pinned = self.pinned_dir();
        if pinned.join("llama.dll").is_file() {
            pinned
        } else {
            // A matching existing set can be used in place. The worker still
            // verifies every native file before loading anything.
            self.runtime_dir()
        }
    }

    /// 1-Click Guided Setup: downloads AI engine (Step 1) then auto-chains chosen model (Step 2)
    pub fn start_guided_setup<F>(self: &Arc<Self>, tier: AiModelTier, segments: usize, on_progress: F)
    where
        F: Fn(DownloadProgress) + Send + Sync + 'static,
    {
        {
            let mut sm = self.settings.lock().unwrap();
            sm.settings_mut().ai_model_tier = tier;
            if tier == AiModelTier::SearchOnly {
                sm.settings_mut().enable_semantic_search = true;
            }
            sm.save();
        }
        if tier == AiModelTier::SearchOnly {
            on_progress(DownloadProgress {
                state: DownloadState::ReadyToInstall,
                status_text: "Local similarity search enabled. No model download required.".into(),
                ..Default::default()
            });
            return;
        }
        let need_rt = !self.pinned_dir().join("llama.dll").is_file();
        let model_id = match tier {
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
            let (url, fname, approx, digest) = Self::pinned_runtime(prefer_gpu);
            let dl = this.downloader.lock().unwrap().clone();
            let this_cb = this.clone();
            let cb2 = cb.clone();
            dl.start_download(url, fname, approx, digest, segments, move |prog| {
                if prog.state == DownloadState::ReadyToInstall {
                    if let Err(e) = stage_runtime(&prog.local_path, &this_cb.pinned_dir()) {
                        this_cb.setup_step_label.lock().unwrap().clear();
                        cb2(DownloadProgress {
                            state: DownloadState::Error,
                            status_text: format!("Could not extract AI engine: {}", e),
                            ..Default::default()
                        });
                        return;
                    }
                    this_cb.shutdown_worker();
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

        let root = self.ai_root_dir();
        if crate::updater::verify_no_reparse_ancestors(&root).is_err() {
            return Err("Refusing to remove AI files: storage path contains a symlink or junction.".into());
        }

        // Delete ONLY concrete app-owned catalog models & pinned b13751 runtime files.
        // Never call remove_dir_all on runtime/ or models/ so unrelated/custom files are never lost.
        let rt_dir = self.runtime_dir();
        let pinned_dir = self.pinned_dir();
        let models_dir = self.models_dir();
        let mut removed = 0usize;

        let remove_if_regular = |p: &Path, count: &mut usize| {
            if let Ok(meta) = fs::symlink_metadata(p) {
                if !meta.file_type().is_symlink() && meta.is_file() && fs::remove_file(p).is_ok() {
                    *count += 1;
                }
            }
        };

        for asset in Self::catalog() {
            if !asset.is_runtime_zip {
                remove_if_regular(&models_dir.join(asset.file_name), &mut removed);
            }
        }

        let known_rt: &[&str] = &[
            "llama-cli.exe", "llama.dll", "llama-common.dll", "llama-fit-params-impl.dll",
            "llama-bench-impl.dll", "llama-quantize-impl.dll", "llama-batched-bench-impl.dll",
            "llama-server-impl.dll", "llama-completion-impl.dll", "llama-cli-impl.dll",
            "llama-perplexity-impl.dll", "mtmd.dll", "libomp.dll", "ggml.dll", "ggml-base.dll",
            "ggml-rpc.dll", "ggml-vulkan.dll", "ggml-cpu-x64.dll", "ggml-cpu-sse42.dll",
            "ggml-cpu-sandybridge.dll", "ggml-cpu-ivybridge.dll", "ggml-cpu-haswell.dll",
            "ggml-cpu-piledriver.dll", "ggml-cpu-skylakex.dll", "ggml-cpu-cannonlake.dll",
            "ggml-cpu-cascadelake.dll", "ggml-cpu-icelake.dll", "ggml-cpu-cooperlake.dll",
            "ggml-cpu-alderlake.dll", "ggml-cpu-sapphirerapids.dll", "ggml-cpu-zen4.dll",
        ];
        for dir in [&rt_dir, &pinned_dir] {
            if dir.is_dir() && crate::updater::verify_no_reparse_ancestors(dir).is_ok() {
                for name in known_rt {
                    remove_if_regular(&dir.join(name), &mut removed);
                }
            }
        }
        // Non-recursive remove_dir succeeds only if the directory is completely empty.
        let _ = fs::remove_dir(&pinned_dir);
        let _ = fs::remove_dir(&rt_dir);
        let _ = fs::remove_dir(&models_dir);
        *self.downloader.lock().unwrap() = Arc::new(MultiSegmentDownloader::new(root));

        let mut sm = self.settings.lock().unwrap();
        sm.settings_mut().enable_offline_ai = false;
        sm.save();
        let _ = removed;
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
        let exe = std::env::current_exe().ok()?;
        self.worker_next_to(&exe)
    }

    pub(crate) fn worker_next_to(&self, exe: &Path) -> Option<PathBuf> {
        let bundled = exe.parent()?.join("DittoFluentAI.exe");
        if bundled.is_file() {
            return Some(bundled);
        }
        // Production never executes a stale worker from configurable model storage.
        #[cfg(test)]
        {
            let test_worker = self.runtime_dir().join("DittoFluentAI.exe");
            if test_worker.is_file() {
                return Some(test_worker);
            }
        }
        None
    }

    fn send_worker_request(&self, op: OpCode, payload: &[u8], flags: u32) -> Result<(u32, Vec<u8>), String> {
        let generation = self.cancellation.load(Ordering::Acquire);
        let mut w = self.worker.lock().unwrap();
        if generation != self.cancellation.load(Ordering::Acquire) {
            return Err("AI request cancelled.".into());
        }
        let alive = !w.process.is_invalid()
            && w.pipe != INVALID_HANDLE_VALUE
            && unsafe { WaitForSingleObject(w.process, 0) == WAIT_TIMEOUT };

        if !alive {
            Self::close_worker_handles(&mut w);
            let worker_exe = self
                .find_worker_exe()
                .ok_or("DittoFluentAI.exe worker not found.")?;
            let mut rand_bytes = [0u8; 8];
            crate::cloud_sync::fill_random(&mut rand_bytes)?;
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
                self.active_runtime().to_string_lossy(),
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

        let timeout = Duration::from_secs(if op == OpCode::Ping { 5 } else { 120 });
        let reply = bounded_request(w.process, timeout, &self.cancellation, generation, || {
            send_frame(w.pipe, op as u32, flags, payload)
                .then(|| recv_frame(w.pipe))
                .flatten()
                .map(|(code, _, data)| (code, data))
        });
        reply.map_err(|error| {
            Self::close_worker_handles(&mut w);
            error.to_string()
        })
    }

    fn close_worker_handles(w: &mut WorkerState) {
        unsafe {
            if w.pipe != INVALID_HANDLE_VALUE {
                // Closing sends EOF without a blocking final write.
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
        self.cancellation.fetch_add(1, Ordering::AcqRel);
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
        pack_string(&mut load_req, &self.active_runtime().to_string_lossy());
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
        // Search uses a local 128-dimensional hash of words and byte trigrams.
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

fn stage_runtime(zip: &Path, dest: &Path) -> Result<(), String> {
    // No in-place upgrades. Leave existing runtimes, partial installs and models intact.
    if dest.exists() {
        return Err(
            "The b13751 folder already exists. Choose a new AI folder or inspect it first.".into(),
        );
    }
    let mut nonce = [0; 8];
    crate::cloud_sync::fill_random(&mut nonce)?;
    let stage = dest.with_file_name(format!("b13751-{:016x}.partial", u64::from_le_bytes(nonce)));
    fs::create_dir_all(dest.parent().ok_or("Missing runtime parent")?)
        .map_err(|e| e.to_string())?;
    fs::create_dir(&stage).map_err(|e| e.to_string())?;
    extract_dlls_from_zip(zip, &stage)?;
    if !stage.join("llama.dll").is_file() {
        return Err("Runtime archive has no llama.dll".into());
    }
    fs::rename(stage, dest).map_err(|e| e.to_string())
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

#[cfg(test)]
mod watchdog_tests {
    use super::*;
    use std::os::windows::{io::AsRawHandle, process::CommandExt};

    #[test]
    fn downloads_are_pinned_and_setup_never_replaces_a_runtime() {
        for vulkan in [false, true] {
            let (url, file, size, hash) = LocalAiManager::pinned_runtime(vulkan);
            assert!(url.ends_with(&format!("/b13751/{file}")));
            assert!(file.contains(if vulkan { "vulkan" } else { "cpu" }));
            assert!(size > 0);
            assert_eq!(hash.len(), 64);
        }
        let dir = std::env::temp_dir().join(format!("DittoPin-{}", std::process::id()));
        fs::create_dir(&dir).unwrap();
        let existing = dir.join("llama.dll");
        fs::write(&existing, b"untouched").unwrap();
        assert!(stage_runtime(Path::new("missing.zip"), &dir).is_err());
        assert_eq!(fs::read(&existing).unwrap(), b"untouched");
        fs::remove_file(existing).unwrap();
        fs::remove_dir(dir).unwrap();
    }

    #[test]
    fn search_only_setup_needs_no_model_or_worker() {
        let root = std::env::temp_dir().join(format!("DittoSearchOnly-{}", std::process::id()));
        fs::create_dir(&root).unwrap();
        let controller = crate::AppController::with_data_dir(root).unwrap();
        let ai = &controller.ai;
        ai.start_guided_setup(AiModelTier::SearchOnly, 1, |progress| {
            assert_eq!(progress.state, DownloadState::ReadyToInstall);
        });
        assert!(ai.is_tier_ready(AiModelTier::SearchOnly));
        assert!(!ai.status_snapshot().worker_running);
        assert!(!ai.is_asset_installed("runtime_llama"));
        assert!(!ai.is_asset_installed("tier_embed"));
        let (vector, name) = ai.compute_embedding("blue notebook");
        assert_eq!(name, "local-hash-128");
        assert_eq!(vector.len(), 128);
    }

    #[test]
    fn unavailable_custom_ai_path_is_preserved_and_warned() {
        let root = std::env::temp_dir().join(format!("DittoMissingAiPath-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        fs::create_dir_all(&root).unwrap();
        let missing = root.join("disconnected_drive").join("AI");
        let controller = crate::AppController::with_data_dir(root.clone()).unwrap();
        {
            let mut sm = controller.settings.lock().unwrap();
            sm.settings_mut().ai_storage_path = missing.to_string_lossy().into_owned();
            sm.save();
        }
        assert!(!controller.ai.ai_root_available());
        let snap = controller.ai.status_snapshot();
        assert!(snap.backend_label.contains("unavailable"));
        // Setting must remain verbatim and never be silently cleared
        assert_eq!(
            controller.settings.lock().unwrap().settings().ai_storage_path,
            missing.to_string_lossy().into_owned()
        );
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn delete_runtime_and_models_preserves_unrelated_files_in_custom_root() {
        let root = std::env::temp_dir().join(format!("DittoSafeAiDel-{}", std::process::id()));
        let _ = fs::remove_dir_all(&root);
        let custom = root.join("custom_ai");
        let models = custom.join("models");
        let rt = custom.join("runtime");
        fs::create_dir_all(&models).unwrap();
        fs::create_dir_all(&rt).unwrap();
        let catalog_model = models.join("qwen2.5-1.5b-instruct-q4_k_m.gguf");
        let unrelated_model = models.join("my-personal-model.gguf");
        let unrelated_note = rt.join("notes.txt");
        fs::write(&catalog_model, b"dummy").unwrap();
        fs::write(&unrelated_model, b"keep-me").unwrap();
        fs::write(&unrelated_note, b"keep-note").unwrap();

        let controller = crate::AppController::with_data_dir(root.join("data")).unwrap();
        controller.settings.lock().unwrap().settings_mut().ai_storage_path = custom.to_string_lossy().into_owned();
        controller.ai.delete_runtime_and_models().unwrap();

        assert!(!catalog_model.exists());
        assert_eq!(fs::read(&unrelated_model).unwrap(), b"keep-me");
        assert_eq!(fs::read(&unrelated_note).unwrap(), b"keep-note");
        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn stalled_child() {
        if std::env::var_os("DITTO_AUDIT_CHILD").is_some() {
            thread::sleep(Duration::from_secs(10));
        }
    }

    #[test]
    fn timeout_and_cancellation_reap_only_the_test_child() {
        for cancel in [false, true] {
            let mut child = std::process::Command::new(std::env::current_exe().unwrap())
                .args(["--exact", "local_ai::watchdog_tests::stalled_child"])
                .env("DITTO_AUDIT_CHILD", "1")
                .creation_flags(0x0800_0000)
                .stdout(std::process::Stdio::null())
                .spawn()
                .unwrap();
            let generation = AtomicU64::new(0);
            let start = std::time::Instant::now();
            let result = bounded_request(
                HANDLE(child.as_raw_handle()),
                Duration::from_millis(500),
                &generation,
                0,
                || {
                    if cancel {
                        generation.fetch_add(1, Ordering::AcqRel);
                    }
                    child.wait().ok()
                },
            );
            assert_eq!(
                result.unwrap_err(),
                if cancel {
                    "AI request cancelled."
                } else {
                    "AI worker timed out."
                }
            );
            assert!(start.elapsed() < Duration::from_secs(3));
        }
    }
}
