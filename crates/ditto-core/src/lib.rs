pub mod ai_protocol;
pub mod clipboard;
pub mod cloud_sync;
pub mod db;
pub mod image_ops;
pub mod local_ai;
pub mod models;
pub mod ocr;
pub mod settings;
pub mod smart_tools;
pub mod transforms;
pub mod tray_hotkey;
pub mod updater;

use clipboard::ClipboardEngine;
use db::{now_epoch, Database};
use local_ai::LocalAiManager;
use models::*;
use regex::Regex;
use settings::SettingsManager;
use std::collections::{HashMap, VecDeque};
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicI64, Ordering};
use std::sync::{Arc, Mutex};
use std::time::Instant;
use updater::MultiSegmentDownloader;
use windows::Win32::Foundation::HWND;

pub struct AppController {
    pub settings: Arc<Mutex<SettingsManager>>,
    pub db: Arc<Database>,
    pub clipboard: Arc<ClipboardEngine>,
    pub ai: Arc<LocalAiManager>,
    pub updater: Arc<MultiSegmentDownloader>,
    index: Mutex<Vec<ClipMeta>>,
    last_search_micros: Mutex<f64>,
    paste_queue: Mutex<VecDeque<i64>>,
    queue_mode: AtomicBool,
    undo_stack: Mutex<VecDeque<DeletedClipBackup>>,
    last_activity_epoch: AtomicI64,
    last_trim_epoch: AtomicI64,
}

impl AppController {
    pub fn new() -> Result<Arc<Self>, String> {
        let mut sm = SettingsManager::new();
        sm.load();
        let db_path = sm.database_path();
        let upd_dir = sm.data_dir().join("Updates");
        let settings = Arc::new(Mutex::new(sm));
        let db = Arc::new(Database::new());
        db.open(&db_path)?;

        let clipboard = Arc::new(ClipboardEngine::new(db.clone(), settings.clone()));
        let ai = Arc::new(LocalAiManager::new(db.clone(), settings.clone()));
        let updater = Arc::new(MultiSegmentDownloader::new(upd_dir));

        let ctrl = Arc::new(Self {
            settings,
            db,
            clipboard,
            ai,
            updater,
            index: Mutex::new(Vec::new()),
            last_search_micros: Mutex::new(0.0),
            paste_queue: Mutex::new(VecDeque::new()),
            queue_mode: AtomicBool::new(false),
            undo_stack: Mutex::new(VecDeque::new()),
            last_activity_epoch: AtomicI64::new(now_epoch()),
            last_trim_epoch: AtomicI64::new(0),
        });
        ctrl.reload_index();
        Ok(ctrl)
    }

    pub fn with_data_dir(dir: PathBuf) -> Result<Arc<Self>, String> {
        let mut sm = SettingsManager::with_data_dir(dir);
        sm.load();
        let db_path = sm.database_path();
        let upd_dir = sm.data_dir().join("Updates");
        let settings = Arc::new(Mutex::new(sm));
        let db = Arc::new(Database::new());
        db.open(&db_path)?;
        let clipboard = Arc::new(ClipboardEngine::new(db.clone(), settings.clone()));
        let ai = Arc::new(LocalAiManager::new(db.clone(), settings.clone()));
        let updater = Arc::new(MultiSegmentDownloader::new(upd_dir));

        let ctrl = Arc::new(Self {
            settings,
            db,
            clipboard,
            ai,
            updater,
            index: Mutex::new(Vec::new()),
            last_search_micros: Mutex::new(0.0),
            paste_queue: Mutex::new(VecDeque::new()),
            queue_mode: AtomicBool::new(false),
            undo_stack: Mutex::new(VecDeque::new()),
            last_activity_epoch: AtomicI64::new(now_epoch()),
            last_trim_epoch: AtomicI64::new(0),
        });
        ctrl.reload_index();
        Ok(ctrl)
    }

    pub fn touch_activity(&self) {
        self.last_activity_epoch.store(now_epoch(), Ordering::Relaxed);
    }

    pub fn auto_optimize_if_idle(&self) {
        let now = now_epoch();
        let idle = now - self.last_activity_epoch.load(Ordering::Relaxed);
        let since_trim = now - self.last_trim_epoch.load(Ordering::Relaxed);
        if idle >= 25 && since_trim >= 45 {
            self.last_trim_epoch.store(now, Ordering::Relaxed);
            let (max_c, exp_d) = {
                let sm = self.settings.lock().unwrap();
                (sm.settings().max_clips, sm.settings().expire_days)
            };
            if self.db.enforce_limits(max_c, exp_d) > 0 {
                self.reload_index();
            }
            tray_hotkey::trim_working_set();
        }
    }

    pub fn reload_index(&self) {
        let list = self.db.load_all_metadata();
        *self.index.lock().unwrap() = list;
    }

    pub fn find_meta(&self, clip_id: i64) -> Option<ClipMeta> {
        self.index.lock().unwrap().iter().find(|m| m.id == clip_id).cloned()
    }

    pub fn get_clip_hotkeys(&self) -> Vec<ClipHotkeyEntry> {
        self.index
            .lock()
            .unwrap()
            .iter()
            .filter(|m| m.hotkey_vk != 0)
            .map(|m| ClipHotkeyEntry {
                clip_id: m.id,
                is_group: m.is_group,
                mods: m.hotkey_mods,
                vk: m.hotkey_vk,
            })
            .collect()
    }

    pub fn get_groups(&self) -> Vec<GroupInfo> {
        let idx = self.index.lock().unwrap();
        let mut counts: HashMap<i64, i32> = HashMap::new();
        for m in idx.iter() {
            if !m.is_group && m.parent_id >= 0 {
                *counts.entry(m.parent_id).or_default() += 1;
            }
        }
        idx.iter()
            .filter(|m| m.is_group)
            .map(|g| GroupInfo {
                id: g.id,
                parent_id: g.parent_id,
                name: g.title.clone(),
                clip_count: *counts.get(&g.id).unwrap_or(&0),
            })
            .collect()
    }

    /// Sub-millisecond multi-filter search supporting:
    /// - Instant substring + SQLite FTS5 deep body/OCR search
    /// - Regex mode (`.*`)
    /// - Offline Semantic Search (`✦`)
    /// - Inline tokens: `app:code`, `tag:blue`, `date:today|7d|30d`
    pub fn query_clips(
        &self,
        raw_query: &str,
        filter: FilterMode,
        active_group_id: i64,
        opts: &SearchOptions,
    ) -> Vec<ClipMeta> {
        let t0 = Instant::now();
        let mut app_filter = opts.app_filter.to_lowercase();
        let mut tag_filter = opts.color_tag_filter.to_lowercase();
        let mut date_days = opts.date_filter_days;
        let mut free_tokens: Vec<&str> = Vec::new();

        for tok in raw_query.split_whitespace() {
            let low = tok.to_lowercase();
            if let Some(v) = low.strip_prefix("app:") {
                app_filter = v.to_string();
            } else if let Some(v) = low.strip_prefix("tag:") {
                tag_filter = v.to_string();
            } else if let Some(v) = low.strip_prefix("date:") {
                date_days = match v {
                    "today" | "1d" => 1,
                    "7d" | "week" => 7,
                    "30d" | "month" => 30,
                    _ => date_days,
                };
            } else {
                free_tokens.push(tok);
            }
        }

        let query = free_tokens.join(" ");
        let query_lower = query.to_lowercase();
        let now = now_epoch();

        // Semantic search ranking map
        let sem_ranks: HashMap<i64, f32> = if opts.semantic_mode && !query.is_empty() {
            self.ai.search_semantic(&query, 80).into_iter().collect()
        } else {
            HashMap::new()
        };

        // FTS5 deep body + OCR text hits
        let fts_hits: HashMap<i64, String> = if !opts.regex_mode && !opts.semantic_mode && query.len() >= 2 {
            self.db.search_full_text_fts(&query, 150).into_iter().collect()
        } else {
            HashMap::new()
        };

        let compiled_re = if opts.regex_mode && !query.is_empty() {
            Regex::new(&format!("(?i){}", query)).ok()
        } else {
            None
        };

        let idx = self.index.lock().unwrap();
        let mut out: Vec<ClipMeta> = Vec::new();

        for m in idx.iter() {
            // Group scoping
            if filter == FilterMode::Groups {
                if !m.is_group {
                    continue;
                }
            } else if active_group_id >= 0 {
                if m.is_group || m.parent_id != active_group_id {
                    continue;
                }
            } else if m.is_group {
                continue;
            }

            // Category filter
            let cat_ok = match filter {
                FilterMode::All | FilterMode::Groups | FilterMode::Symbols => true,
                FilterMode::Pinned => m.is_pinned,
                FilterMode::Text => matches!(m.kind, ClipKind::Text | ClipKind::Code | ClipKind::RichText | ClipKind::Color),
                FilterMode::Images => m.kind == ClipKind::Image,
                FilterMode::Links => m.kind == ClipKind::Link,
                FilterMode::Files => m.kind == ClipKind::Files,
                FilterMode::Snippets => !m.quick_paste_text.is_empty() || transforms::has_snippet_variables(&m.title),
            };
            if !cat_ok {
                continue;
            }

            if !app_filter.is_empty() && !m.source_app.to_lowercase().contains(&app_filter) {
                continue;
            }
            if !tag_filter.is_empty() && !m.color_tag.eq_ignore_ascii_case(&tag_filter) {
                continue;
            }
            if date_days > 0 && (now - m.created_epoch) > (date_days as i64) * 86_400 {
                continue;
            }

            let mut item = m.clone();
            if !query.is_empty() {
                if opts.semantic_mode {
                    if !sem_ranks.contains_key(&m.id) && !m.search_lower.contains(&query_lower) {
                        continue;
                    }
                } else if let Some(re) = &compiled_re {
                    if !re.is_match(&m.title) && !re.is_match(&m.quick_paste_text) && !re.is_match(&m.ocr_text) {
                        continue;
                    }
                } else {
                    let mem_hit = query_lower.split_whitespace().all(|t| m.search_lower.contains(t));
                    if !mem_hit {
                        if let Some(snip) = fts_hits.get(&m.id) {
                            item.match_snippet = snip.clone();
                        } else {
                            continue;
                        }
                    }
                }
            }
            out.push(item);
        }

        if opts.semantic_mode && !sem_ranks.is_empty() {
            out.sort_by(|a, b| {
                let sa = sem_ranks.get(&a.id).copied().unwrap_or(0.0);
                let sb = sem_ranks.get(&b.id).copied().unwrap_or(0.0);
                sb.total_cmp(&sa)
            });
        }

        *self.last_search_micros.lock().unwrap() = t0.elapsed().as_secs_f64() * 1_000_000.0;
        out
    }

    pub fn on_clipboard_captured(&self, listener_hwnd: HWND) -> Option<i64> {
        let id = self.clipboard.capture_current_clipboard(listener_hwnd)?;
        self.reload_index();
        if self.queue_mode.load(Ordering::Relaxed) {
            self.enqueue_clip(id);
        }
        // Background Auto-OCR & Semantic indexing if enabled
        let (auto_ocr, sem_on) = {
            let sm = self.settings.lock().unwrap();
            (sm.settings().enable_auto_ocr_index, sm.settings().enable_semantic_search)
        };
        if let Some(meta) = self.find_meta(id) {
            if auto_ocr && meta.kind == ClipKind::Image && self.ai.is_clip_allowed_for_auto_ocr(&meta) {
                let db = self.db.clone();
                let sm = self.settings.clone();
                std::thread::spawn(move || {
                    if let Some((raw, is_dib)) = db.get_clip_primary_image(id) {
                        let (lang, enh) = {
                            let g = sm.lock().unwrap();
                            (g.settings().ocr_language_tag.clone(), g.settings().enable_enhanced_ocr)
                        };
                        let text = ocr::extract_text_from_image_bytes(&raw, is_dib, &lang, enh);
                        if !text.is_empty() && !ocr::contains_sensitive_secret(&text) {
                            db.set_clip_ocr_text(id, &text);
                        }
                    }
                });
            } else if sem_on && !meta.is_group && meta.kind != ClipKind::Image {
                let text = self.db.get_clip_plain_text(id);
                self.ai.index_clip_embedding_if_allowed(&meta, &text);
            }
        }
        Some(id)
    }

    pub fn paste_clip(&self, clip_id: i64, transform: PasteTransform, send_ctrl_v: bool) -> (bool, bool) {
        self.touch_activity();
        let meta = self.find_meta(clip_id);
        let burn = meta.as_ref().map(|m| m.burn_after_paste && !m.is_locked).unwrap_or(false);
        let target = tray_hotkey::resolve_paste_target_window();
        let res = self.clipboard.paste_clip_to_window(clip_id, transform, target, send_ctrl_v);
        if res.0 && burn {
            self.db.delete_clip(clip_id, false);
            self.reload_index();
        }
        res
    }

    pub fn paste_plain_text_directly(&self, text: &str, send_ctrl_v: bool) -> (bool, bool) {
        self.touch_activity();
        let target = tray_hotkey::resolve_paste_target_window();
        self.clipboard.paste_plain_text_to_window(text, target, send_ctrl_v)
    }

    pub fn paste_multiple_clips(&self, ids: &[i64], join_mode: &str, custom_sep: &str, send_ctrl_v: bool) -> (bool, bool) {
        let parts: Vec<String> = ids
            .iter()
            .map(|&id| self.db.get_clip_plain_text(id))
            .filter(|t| !t.is_empty())
            .collect();
        if parts.is_empty() {
            return (false, false);
        }
        let joined = match join_mode {
            "bullets" => parts.iter().map(|p| format!("- {}", p)).collect::<Vec<_>>().join("\r\n"),
            "json" => serde_json::to_string_pretty(&parts).unwrap_or_else(|_| parts.join("\r\n")),
            "newline" => parts.join("\r\n"),
            "comma" => parts.join(", "),
            "space" => parts.join(" "),
            "tab" => parts.join("\t"),
            "semicolon" => parts.join("; "),
            _ => parts.join(custom_sep),
        };
        self.paste_plain_text_directly(&joined, send_ctrl_v)
    }

    pub fn paste_with_custom_transform(&self, clip_id: i64, rule: &CustomTransformRule, send_ctrl_v: bool) -> (bool, bool) {
        let raw = self.db.get_clip_plain_text(clip_id);
        let transformed = transforms::apply_custom_transform(&raw, rule);
        self.paste_plain_text_directly(&transformed, send_ctrl_v)
    }

    pub fn extract_clip_ocr_text(&self, clip_id: i64) -> String {
        let Some((raw, is_dib)) = self.db.get_clip_primary_image(clip_id) else {
            return String::new();
        };
        let (lang, enh) = {
            let sm = self.settings.lock().unwrap();
            (sm.settings().ocr_language_tag.clone(), sm.settings().enable_enhanced_ocr)
        };
        let text = ocr::extract_text_from_image_bytes(&raw, is_dib, &lang, enh);
        if !text.is_empty() {
            if let Some(m) = self.find_meta(clip_id) {
                if self.ai.is_clip_allowed_for_auto_ocr(&m) && !ocr::contains_sensitive_secret(&text) {
                    self.db.set_clip_ocr_text(clip_id, &text);
                    self.reload_index();
                }
            }
        }
        text
    }

    pub fn delete_clip_with_undo(&self, clip_id: i64) -> Option<String> {
        let meta = self.find_meta(clip_id)?;
        if meta.is_locked {
            return None;
        }
        let formats = self.db.get_clip_formats(clip_id);
        let title = meta.title.clone();
        if self.db.delete_clip(clip_id, true) {
            let mut undo = self.undo_stack.lock().unwrap();
            undo.push_back(DeletedClipBackup { meta, formats });
            while undo.len() > 15 {
                undo.pop_front();
            }
            self.reload_index();
            return Some(title);
        }
        None
    }

    pub fn undo_last_delete(&self) -> bool {
        let backup = self.undo_stack.lock().unwrap().pop_back();
        if let Some(b) = backup {
            if self.db.restore_deleted_clip(&b) > 0 {
                self.reload_index();
                return true;
            }
        }
        false
    }

    pub fn can_undo_delete(&self) -> bool {
        !self.undo_stack.lock().unwrap().is_empty()
    }

    // Sequential FIFO Paste Queue
    pub fn is_queue_mode(&self) -> bool {
        self.queue_mode.load(Ordering::Relaxed)
    }

    pub fn set_queue_mode(&self, on: bool) {
        self.queue_mode.store(on, Ordering::Relaxed);
    }

    pub fn enqueue_clip(&self, clip_id: i64) {
        self.paste_queue.lock().unwrap().push_back(clip_id);
    }

    pub fn clear_queue(&self) {
        self.paste_queue.lock().unwrap().clear();
    }

    pub fn queue_snapshot(&self) -> Vec<(i64, String)> {
        let q = self.paste_queue.lock().unwrap().clone();
        q.into_iter()
            .map(|id| {
                let title = self
                    .find_meta(id)
                    .map(|m| m.title)
                    .unwrap_or_else(|| format!("Clip #{}", id));
                (id, title)
            })
            .collect()
    }

    pub fn paste_next_from_queue(&self) -> bool {
        let next = self.paste_queue.lock().unwrap().pop_front();
        if let Some(id) = next {
            self.paste_clip(id, PasteTransform::Default, true).0
        } else {
            false
        }
    }

    pub fn get_perf_stats(&self) -> PerfStats {
        let (ws, priv_mb) = tray_hotkey::get_process_memory_mb();
        let idx = self.index.lock().unwrap();
        let total = idx.iter().filter(|m| !m.is_group).count() as i32;
        let pinned = idx.iter().filter(|m| !m.is_group && m.is_pinned).count() as i32;
        PerfStats {
            working_set_mb: ws,
            private_bytes_mb: priv_mb,
            database_size_mb: self.db.db_size_mb(),
            total_clips: total,
            pinned_clips: pinned,
            cached_thumbnails: 0,
            last_search_micros: *self.last_search_micros.lock().unwrap(),
            capture_paused: self.settings.lock().unwrap().settings().capture_paused,
        }
    }

    pub fn run_cloud_sync_now(&self) -> cloud_sync::CloudSyncResult {
        let (folder, pass, excluded) = {
            let sm = self.settings.lock().unwrap();
            (
                sm.settings().sync_folder_path.clone(),
                sm.settings().sync_passphrase.clone(),
                sm.settings().excluded_apps.clone(),
            )
        };
        let res = cloud_sync::sync_folder_now(&self.db, Path::new(&folder), &pass, &excluded);
        if res.ok && res.pulled > 0 {
            self.reload_index();
        }
        res
    }

    pub fn trigger_rolling_backup(&self) -> Result<PathBuf, String> {
        let dir = self.settings.lock().unwrap().backups_dir();
        self.db.create_rolling_backup(&dir)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;

    fn temp_dir(name: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("DittoFluent_RS_Test_{}_{}", name, std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

    #[test]
    fn sync_exclusions() {
        let root = temp_dir("sync");
        let folder = root.join("deltas");
        let peer = AppController::with_data_dir(root.join("peer")).unwrap();
        let local = AppController::with_data_dir(root.join("local")).unwrap();
        for (db, offset) in [(&peer.db, 10), (&local.db, 20)] {
            for source in ["Blocked.exe", "allowed.exe"] {
                let text = format!("sample-{offset}-{source}");
                assert!(db.insert_synced_text_clip(
                    &text,
                    &text,
                    "",
                    source,
                    "",
                    false,
                    crc32fast::hash(text.as_bytes()),
                    1700000000
                ));
            }
        }
        assert_eq!(
            cloud_sync::sync_folder_now(&peer.db, &folder, "synthetic", "").pushed,
            2
        );
        let path = fs::read_dir(&folder)
            .unwrap()
            .next()
            .unwrap()
            .unwrap()
            .path();
        fs::rename(path, folder.join("peer.dfsync")).unwrap();
        {
            let mut sm = local.settings.lock().unwrap();
            sm.settings_mut().sync_folder_path = folder.to_string_lossy().into_owned();
            sm.settings_mut().sync_passphrase = "synthetic".into();
            sm.settings_mut().excluded_apps = "blocked.exe".into();
        }
        let result = local.run_cloud_sync_now();
        assert!(result.ok);
        assert_eq!((result.pushed, result.pulled), (1, 1));
        assert_eq!(
            local
                .db
                .load_all_metadata()
                .iter()
                .filter(|m| m.source_app == "Blocked.exe")
                .count(),
            1
        );
    }

    #[test]
    fn test_transforms_and_smart_tools() {
        assert_eq!(transforms::apply_transform("hello world_test", PasteTransform::TitleCase), "Hello World_Test");
        assert_eq!(transforms::apply_transform("hello_world test", PasteTransform::CamelCase), "helloWorldTest");
        assert_eq!(transforms::apply_transform("helloWorldTest", PasteTransform::SnakeCase), "hello_world_test");
        let enc = transforms::apply_transform("a b&c=1", PasteTransform::UrlEncode);
        assert_eq!(transforms::apply_transform(&enc, PasteTransform::UrlDecode), "a b&c=1");
        let b64 = transforms::apply_transform("DittoFluent Rust!", PasteTransform::Base64Encode);
        assert_eq!(transforms::apply_transform(&b64, PasteTransform::Base64Decode), "DittoFluent Rust!");
        assert_eq!(
            transforms::strip_url_tracking_params("https://example.com/p?id=42&utm_source=x&fbclid=abc#top"),
            "https://example.com/p?id=42#top"
        );
        assert_eq!(
            transforms::format_markdown_link("https://www.github.com/Wolfgodie/DittoFluent?utm_medium=social"),
            "[github.com](https://www.github.com/Wolfgodie/DittoFluent)"
        );
        assert_eq!(transforms::format_color_hex(0, 120, 212), "#0078D4");
        assert_eq!(transforms::format_color_rgb(0, 120, 212), "rgb(0, 120, 212)");
        assert!(transforms::format_color_hsl(0, 120, 212).starts_with("hsl("));

        let prompts = transforms::find_interactive_prompts("Hi {{input:Name}}, project {{input:Proj}}");
        assert_eq!(prompts, vec!["Name", "Proj"]);
        assert_eq!(
            transforms::apply_interactive_prompts("Hi {{input:Name}}!", &[("Name".into(), "Alex".into())]),
            "Hi Alex!"
        );

        let jwt = "eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIiwiZXhwIjoxODkzNDU2MDAwfQ.sig";
        assert_eq!(smart_tools::try_smart_decode(jwt).unwrap().badge_label, "JWT Decoded");
        assert_eq!(smart_tools::try_smart_decode("1700000000").unwrap().badge_label, "Unix Timestamp");
        assert_eq!(smart_tools::try_smart_decode("{\"a\":1}").unwrap().badge_label, "JSON Valid");
        assert_eq!(smart_tools::try_smart_decode("{\"a\":").unwrap().badge_label, "JSON Invalid");
        assert_eq!(smart_tools::try_smart_decode("SGVsbG8gRGl0dG9GbHVlbnQh").unwrap().badge_label, "Base64 Decoded");

        let (qw, qh, qpng) = smart_tools::generate_qr_png("https://github.com/Wolfgodie/DittoFluent", 4).unwrap();
        assert!(qw > 80 && qw == qh && qpng.starts_with(b"\x89PNG"));

        let diff = smart_tools::compute_line_diff("a\nb\nc", "a\nx\nc");
        assert!(diff.iter().any(|l| l.kind == smart_tools::DiffLineKind::Removed && l.text == "b"));
        assert!(diff.iter().any(|l| l.kind == smart_tools::DiffLineKind::Added && l.text == "x"));
    }

    #[test]
    fn test_db_fts_undo_backups_sync_and_ocr_prep() {
        let dir = temp_dir("core");
        let ctrl = AppController::with_data_dir(dir.clone()).unwrap();

        let s1 = ctrl.db.insert_manual_snippet("Quarterly budget", "Quarterly financial budget forecast Q4", ";q4", "blue");
        let s2 = ctrl.db.insert_manual_snippet("Python error", "Python asyncio socket timeout exception", "", "green");
        assert!(s1 > 0 && s2 > 0);
        ctrl.reload_index();

        let fts = ctrl.db.search_full_text_fts("financial", 10);
        assert!(!fts.is_empty() && fts[0].0 == s1);

        // Lock protection & Undo delete
        assert!(ctrl.db.toggle_lock(s1));
        ctrl.reload_index();
        assert!(ctrl.delete_clip_with_undo(s1).is_none());
        assert!(ctrl.db.toggle_lock(s1)); // unlock so semantic search can index it cleanly
        assert!(ctrl.delete_clip_with_undo(s2).is_some());
        assert!(ctrl.can_undo_delete());
        assert!(ctrl.undo_last_delete());

        // Rolling backup
        let bak = ctrl.trigger_rolling_backup().unwrap();
        assert!(bak.exists());

        // Portable & DPAPI backup round-trip
        let p_plain = dir.join("bak.dfjson");
        let p_enc = dir.join("bak.dfbak");
        assert!(ctrl.db.export_portable_backup(&p_plain, false).unwrap() >= 2);
        assert!(ctrl.db.export_portable_backup(&p_enc, true).unwrap() >= 2);
        let (_, skipped) = ctrl.db.import_portable_backup(&p_enc).unwrap();
        assert!(skipped >= 2);

        // AES-256-GCM encrypted cloud sync round-trip
        let ct = cloud_sync::encrypt_aes256_gcm(b"secret clip payload", "StrongPass!2026").unwrap();
        assert_eq!(cloud_sync::decrypt_aes256_gcm(&ct, "StrongPass!2026").unwrap(), b"secret clip payload");
        assert!(cloud_sync::decrypt_aes256_gcm(&ct, "WrongPass").is_err());

        // Image OCR preprocessing + Lightbox Crop/Rotate/Blur
        let mut dark = image::RgbaImage::from_pixel(120, 40, image::Rgba([22, 22, 26, 255]));
        for y in 10..30 {
            for x in 15..105 {
                if (x / 4) % 2 == 0 {
                    dark.put_pixel(x, y, image::Rgba([235, 235, 235, 255]));
                }
            }
        }
        let png = image_ops::encode_rgba_to_png(&dark).unwrap();
        let (prep, was_dark, pw, ph) = image_ops::preprocess_for_ocr(&png, false, false).unwrap();
        assert!(was_dark && pw == 120 * 3 + 48 && ph == 40 * 3 + 48 && !prep.is_empty());
        let (rot, rw, rh) = image_ops::rotate_90_cw_png(&png).unwrap();
        assert_eq!((rw, rh), (40, 120));
        assert!(image_ops::crop_normalized_png(&rot, 0.1, 0.1, 0.8, 0.8).is_some());
        assert!(image_ops::redact_blur_region_png(&png, 0.2, 0.2, 0.7, 0.7).is_some());

        // Privacy guardrails, PII redaction & Contextual Paste context detection
        assert!(ocr::contains_sensitive_secret("482910"));
        assert!(ocr::contains_sensitive_secret("sk-proj-abcdef1234567890abcdef123456"));
        assert!(!ocr::contains_sensitive_secret("Meeting notes for Tuesday afternoon"));
        let (red, cnt) = ocr::redact_pii_and_secrets("Email alice@example.com, ssn 123-45-6789, ip 192.168.1.42, password=MySecret123");
        assert!(cnt >= 4 && red.contains("[REDACTED_EMAIL]") && !red.contains("MySecret123"));

        let c_mail = LocalAiManager::detect_target_context("chrome.exe", "Compose - Gmail - Google Chrome");
        let c_sheet = LocalAiManager::detect_target_context("msedge.exe", "Q4 Budget - Google Sheets");
        let c_term = LocalAiManager::detect_target_context("WindowsTerminal.exe", "PowerShell");
        let c_code = LocalAiManager::detect_target_context("Code.exe", "main.rs - VS Code");
        assert_eq!(c_mail.kind, PasteContextKind::Email);
        assert_eq!(c_mail.friendly_app_name, "Gmail");
        assert_eq!(c_sheet.kind, PasteContextKind::Spreadsheet);
        assert_eq!(c_term.kind, PasteContextKind::Terminal);
        assert_eq!(c_code.kind, PasteContextKind::CodeEditor);
        assert_eq!(LocalAiManager::clean_contextual_output(PasteContextKind::Terminal, "```bash\n$ git status\n```"), "git status");

        // Target-app & secret guardrails on Contextual Paste
        let m_ok = ClipMeta { source_app: "Code.exe".into(), ..Default::default() };
        let kp = LocalAiManager::detect_target_context("KeePassXC.exe", "Vault");
        assert!(ctrl.ai.run_contextual_paste(&m_ok, "hello", &kp).blocked_by_privacy);
        assert!(ctrl.ai.run_contextual_paste(&m_ok, "sk-proj-abcdef1234567890abcdef123456", &c_mail).blocked_by_privacy);

        // Semantic search ranking
        {
            let mut sm = ctrl.settings.lock().unwrap();
            sm.settings_mut().enable_semantic_search = true;
        }
        let sem = ctrl.ai.search_semantic("financial budget forecast", 5);
        assert!(!sem.is_empty() && sem[0].0 == s1);

        // Isolated DittoFluentAI.exe worker IPC end-to-end check (when built in target/release)
        let target = std::env::var_os("CARGO_TARGET_DIR")
            .map(PathBuf::from)
            .unwrap_or_else(|| PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("../../target"));
        let worker_bin = target.join("release").join("DittoFluentAI.exe");
        if worker_bin.exists() {
            let _ = fs::create_dir_all(ctrl.ai.runtime_dir());
            let cached = ctrl.ai.runtime_dir().join("DittoFluentAI.exe");
            fs::copy(&worker_bin, &cached).unwrap();
            let bundled = dir.join("DittoFluentAI.exe");
            fs::write(&bundled, b"synthetic path marker").unwrap();
            assert_eq!(ctrl.ai.worker_next_to(&dir.join("DittoFluent.exe")), Some(bundled));
            let (bk, _) = ctrl.ai.ping_worker().expect("Isolated Rust worker IPC ping failed");
            assert!(!bk.is_empty());
            assert!(ctrl.ai.status_snapshot().worker_running);
            ctrl.ai.shutdown_worker();
            assert!(!ctrl.ai.status_snapshot().worker_running);
        }

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn test_v201_audit_regressions() {
        let dir = temp_dir("v201");
        let ctrl = AppController::with_data_dir(dir.clone()).unwrap();

        // 1. Ephemeral secret expiration must purge ClipsFts plaintext too
        let past = db::now_epoch() - 10;
        let eid = ctrl.db.insert_clip(
            "temp token",
            "ephemeral_unique_secret_token_987",
            "TestApp.exe",
            123456,
            &[ClipFormatBlob {
                format_name: "CF_UNICODETEXT".into(),
                data: "ephemeral_unique_secret_token_987"
                    .encode_utf16()
                    .chain(std::iter::once(0))
                    .flat_map(|u| u.to_le_bytes())
                    .collect(),
            }],
            0,
            0,
            false,
            true,
            past,
            -1,
        );
        assert!(eid > 0);
        // Expired ephemeral clip is hidden immediately from load_all_metadata
        assert!(!ctrl.db.load_all_metadata().iter().any(|m| m.id == eid));
        assert!(ctrl.db.enforce_limits(100, 90) >= 1);
        assert!(ctrl.db.search_full_text_fts("ephemeral_unique_secret_token_987", 10).is_empty());

        // 2. Hyphenated/dotted FTS queries match unicode61 tokens
        let cid = ctrl.db.insert_manual_snippet("Config", "enable foo-bar.baz setting", ";cfg", "purple");
        assert!(cid > 0);
        let hits = ctrl.db.search_full_text_fts("foo-bar.baz", 5);
        assert!(hits.iter().any(|(id, _)| *id == cid));

        // 3. restore_deleted_clip preserves metadata
        assert!(ctrl.db.toggle_burn_after_paste(cid));
        assert!(ctrl.db.set_clip_hotkey(cid, MOD_CONTROL, b'9' as u32));
        ctrl.reload_index();
        assert!(ctrl.delete_clip_with_undo(cid).is_some());
        assert!(ctrl.undo_last_delete());
        let restored = ctrl.db.load_all_metadata().into_iter().find(|m| m.quick_paste_text == ";cfg").unwrap();
        assert!(restored.is_pinned && restored.burn_after_paste && restored.hotkey_vk == b'9' as u32);
        assert_eq!(restored.color_tag, "purple");

        // 4. contains_sensitive_secret matches key-value secret assignments
        assert!(ocr::contains_sensitive_secret("password=SuperSecretValue!"));
        assert!(ocr::contains_sensitive_secret("api_key: abcdef123456"));
        assert!(ocr::contains_sensitive_secret("token=xyz987654"));

        // 5. has_snippet_variables ignores literal JSON/braces and matches known tokens
        assert!(!transforms::has_snippet_variables(r#"{"a": {{1}}}"#));
        assert!(!transforms::has_snippet_variables("plain {{unknown}} braces"));
        assert!(transforms::has_snippet_variables("Today is {{date}}"));
        assert!(transforms::has_snippet_variables("ID {{uuid}}"));

        // 6. CSPRNG produces distinct encrypted blobs (unique salt/nonce) on rapid calls
        let c1 = cloud_sync::encrypt_aes256_gcm(b"same", "Pass1234").unwrap();
        let c2 = cloud_sync::encrypt_aes256_gcm(b"same", "Pass1234").unwrap();
        assert_ne!(c1, c2);

        // 7. Settings atomic save + multiline escaping + NeuralOcr normalization + enum persistence
        {
            let mut sm = ctrl.settings.lock().unwrap();
            let s = sm.settings_mut();
            s.theme_mode = AppThemeMode::Dark;
            s.backdrop_mode = BackdropMode::Acrylic;
            s.ai_model_tier = AiModelTier::NeuralOcr;
            s.font_size = 18;
            s.auto_group_rules = "Code.exe=VS Code\nchrome.exe=Browser".into();
            s.plain_text_apps = "cmd.exe;powershell.exe".into();
            sm.save();
        }
        let mut sm2 = settings::SettingsManager::with_data_dir(dir.clone());
        sm2.load();
        assert_eq!(sm2.settings().theme_mode, AppThemeMode::Dark);
        assert_eq!(sm2.settings().backdrop_mode, BackdropMode::Acrylic);
        assert_eq!(sm2.settings().ai_model_tier, AiModelTier::Fast);
        assert_eq!(sm2.settings().font_size, 18);
        assert_eq!(sm2.settings().auto_group_rules, "Code.exe=VS Code\nchrome.exe=Browser");
        assert_eq!(sm2.settings().plain_text_apps, "cmd.exe;powershell.exe");

        // 8. export_portable_backup skips image-only clips
        let img_id = ctrl.db.insert_clip(
            "Image 10 × 10",
            "",
            "mspaint.exe",
            999001,
            &[ClipFormatBlob { format_name: "PNG".into(), data: vec![0x89, b'P', b'N', b'G'] }],
            10,
            10,
            false,
            false,
            0,
            -1,
        );
        assert!(img_id > 0);
        let export_path = dir.join("export_check.dfjson");
        let n_exp = ctrl.db.export_portable_backup(&export_path, false).unwrap();
        let exported = fs::read_to_string(&export_path).unwrap();
        assert!(n_exp >= 1 && !exported.contains("Image 10 × 10"));

        // 9. delete_runtime_and_models deletes only concrete app-owned files (never unknown/sibling files)
        let ai_root = ctrl.ai.ai_root_dir();
        let sentinel = ai_root.join("keep_me_sentinel.txt");
        let _ = fs::create_dir_all(&ai_root);
        fs::write(&sentinel, "do not delete").unwrap();
        let rt_unknown = ctrl.ai.runtime_dir().join("junk.dll");
        let rt_known = ctrl.ai.runtime_dir().join("llama.dll");
        let _ = fs::create_dir_all(ctrl.ai.runtime_dir());
        fs::write(&rt_unknown, "unknown-keep").unwrap();
        fs::write(&rt_known, "known-remove").unwrap();
        ctrl.ai.delete_runtime_and_models().unwrap();
        assert!(sentinel.exists());
        assert!(rt_unknown.exists());
        assert!(!rt_known.exists());

        // 10. extract_sha256_for_asset prefers asset-matched line over earlier generic sha256 line
        let notes = "OtherFile-sha256: 0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\nDittoFluent-Setup-v2.0.1-win-x64.exe: deadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeefdeadbeef";
        assert_eq!(
            updater::extract_sha256_for_asset(notes, "DittoFluent-Setup-v2.0.1-win-x64.exe"),
            "DEADBEEFDEADBEEFDEADBEEFDEADBEEFDEADBEEFDEADBEEFDEADBEEFDEADBEEF"
        );

        let _ = fs::remove_dir_all(&dir);
    }
}
