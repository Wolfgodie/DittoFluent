use crate::models::*;
use base64::Engine;
use std::fs;
use std::path::{Path, PathBuf};
use windows::core::{PCWSTR, PWSTR};
use windows::Win32::Foundation::LocalFree;
use windows::Win32::Security::Cryptography::{
    CryptProtectData, CryptUnprotectData, CRYPTPROTECT_UI_FORBIDDEN, CRYPT_INTEGER_BLOB,
};
use windows::Win32::Storage::FileSystem::{
    MoveFileExW, MOVEFILE_REPLACE_EXISTING, MOVEFILE_WRITE_THROUGH,
};
use windows::Win32::System::Registry::{
    RegCloseKey, RegCreateKeyExW, RegDeleteValueW, RegOpenKeyExW, RegQueryValueExW, RegSetValueExW,
    HKEY, HKEY_CURRENT_USER, KEY_READ, KEY_WRITE, REG_OPTION_NON_VOLATILE, REG_SZ,
};

pub struct SettingsManager {
    data_dir: PathBuf,
    portable: bool,
    settings: AppSettings,
    preserved_sync_pass_enc: String,
}

fn escape_ini_value(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    for ch in s.chars() {
        match ch {
            '\\' => out.push_str("\\\\"),
            '\r' => out.push_str("\\r"),
            '\n' => out.push_str("\\n"),
            _ => out.push(ch),
        }
    }
    out
}

fn unescape_ini_value(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    let mut chars = s.chars();
    while let Some(ch) = chars.next() {
        if ch == '\\' {
            match chars.next() {
                Some('n') => out.push('\n'),
                Some('r') => out.push('\r'),
                Some('\\') => out.push('\\'),
                Some(other) => {
                    out.push('\\');
                    out.push(other);
                }
                None => out.push('\\'),
            }
        } else {
            out.push(ch);
        }
    }
    out
}

pub(crate) fn atomic_write_file(target: &Path, bytes: &[u8]) -> std::io::Result<()> {
    let tmp = target.with_extension(format!(
        "{}.tmp",
        target
            .extension()
            .and_then(|e| e.to_str())
            .unwrap_or("dat")
    ));
    fs::write(&tmp, bytes)?;
    let wtmp = to_wide_null(&tmp.to_string_lossy());
    let wtgt = to_wide_null(&target.to_string_lossy());
    let moved = unsafe {
        MoveFileExW(
            PCWSTR(wtmp.as_ptr()),
            PCWSTR(wtgt.as_ptr()),
            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH,
        )
    };
    if moved.is_err() {
        let _ = fs::remove_file(&tmp);
        return Err(std::io::Error::other("atomic MoveFileExW replace failed"));
    }
    Ok(())
}

impl Default for SettingsManager {
    fn default() -> Self {
        Self::new()
    }
}

impl SettingsManager {
    pub fn new() -> Self {
        let exe_dir = std::env::current_exe()
            .ok()
            .and_then(|p| p.parent().map(|d| d.to_path_buf()))
            .unwrap_or_else(|| PathBuf::from("."));

        let portable = exe_dir.join("portable.flag").exists();
        let data_dir = if portable {
            exe_dir.join("Data")
        } else {
            let local_app_data = std::env::var("LOCALAPPDATA").unwrap_or_else(|_| ".".into());
            PathBuf::from(local_app_data).join("DittoFluent")
        };

        let _ = fs::create_dir_all(&data_dir);
        let mut mgr = Self {
            data_dir,
            portable,
            settings: AppSettings::default(),
            preserved_sync_pass_enc: String::new(),
        };
        mgr.detect_classic_ditto_db();
        mgr
    }

    pub fn with_data_dir(dir: PathBuf) -> Self {
        let _ = fs::create_dir_all(&dir);
        Self {
            data_dir: dir,
            portable: true,
            settings: AppSettings::default(),
            preserved_sync_pass_enc: String::new(),
        }
    }

    pub fn data_dir(&self) -> &Path {
        &self.data_dir
    }

    pub fn is_portable(&self) -> bool {
        self.portable
    }

    pub fn database_path(&self) -> PathBuf {
        self.data_dir.join("clips.db")
    }

    pub fn settings_path(&self) -> PathBuf {
        self.data_dir.join("settings.ini")
    }

    pub fn backups_dir(&self) -> PathBuf {
        let d = self.data_dir.join("Backups");
        let _ = fs::create_dir_all(&d);
        d
    }

    pub fn settings(&self) -> &AppSettings {
        &self.settings
    }

    pub fn settings_mut(&mut self) -> &mut AppSettings {
        &mut self.settings
    }

    fn detect_classic_ditto_db(&mut self) {
        if let Ok(appdata) = std::env::var("APPDATA") {
            let candidate = PathBuf::from(appdata).join("Ditto").join("Ditto.db");
            if candidate.exists() {
                self.settings.ditto_source_db_path = candidate.to_string_lossy().into_owned();
            }
        }
    }

    pub fn load(&mut self) {
        let path = self.settings_path();
        let Ok(content) = fs::read_to_string(&path) else {
            self.save();
            return;
        };

        for raw_line in content.lines() {
            let line = raw_line.trim();
            if line.is_empty() || line.starts_with('#') {
                continue;
            }
            let Some((key, val)) = line.split_once('=') else {
                continue;
            };
            let key = key.trim();
            let val = val.trim();
            let as_bool = || val == "1" || val.eq_ignore_ascii_case("true");
            let as_i32 = |def: i32| val.parse::<i32>().unwrap_or(def);
            let as_i64 = |def: i64| val.parse::<i64>().unwrap_or(def);
            let parse_kb = |dst: &mut KeyBinding| {
                if let Some((m, v)) = val.split_once(':') {
                    if let (Ok(mm), Ok(vv)) = (m.parse::<u32>(), v.parse::<u32>()) {
                        dst.mods = mm;
                        dst.vk = vv;
                    }
                }
            };

            let s = &mut self.settings;
            match key {
                "launchAtStartup" => s.launch_at_startup = as_bool(),
                "runElevated" => s.run_elevated = as_bool(),
                "startMinimized" => s.start_minimized = as_bool(),
                "autoPasteOnSelect" => s.auto_paste_on_select = as_bool(),
                "hideOnDeactivate" => s.hide_on_deactivate = as_bool(),
                "keepOpenPinned" => s.keep_open_pinned = as_bool(),
                "positionMode" => s.position_mode = PopupPositionMode::from_i32(as_i32(0)),
                "hotkeyModifiers" => s.hotkey_modifiers = as_i32(MOD_CONTROL as i32) as u32,
                "hotkeyVk" => s.hotkey_vk = as_i32(0xC0) as u32,
                "plainPasteModifiers" => s.plain_paste_modifiers = as_i32((MOD_CONTROL | MOD_SHIFT) as i32) as u32,
                "plainPasteVk" => s.plain_paste_vk = as_i32(b'V' as i32) as u32,
                "queuePasteModifiers" => s.queue_paste_modifiers = as_i32((MOD_CONTROL | MOD_ALT) as i32) as u32,
                "queuePasteVk" => s.queue_paste_vk = as_i32(b'V' as i32) as u32,
                "leftClickAction" => s.left_click_action = MouseClickAction::from_i32(as_i32(0)),
                "doubleClickAction" => s.double_click_action = MouseClickAction::from_i32(as_i32(2)),
                "middleClickAction" => s.middle_click_action = MouseClickAction::from_i32(as_i32(3)),
                "kbPaste" => parse_kb(&mut s.kb_paste),
                "kbPastePlain" => parse_kb(&mut s.kb_paste_plain),
                "kbContextualPaste" => parse_kb(&mut s.kb_contextual_paste),
                "kbTogglePreview" => parse_kb(&mut s.kb_toggle_preview),
                "kbTogglePin" => parse_kb(&mut s.kb_toggle_pin),
                "kbEditClip" => parse_kb(&mut s.kb_edit_clip),
                "kbDeleteClip" => parse_kb(&mut s.kb_delete_clip),
                "kbFocusSearch" => parse_kb(&mut s.kb_focus_search),
                "kbOpenSettings" => parse_kb(&mut s.kb_open_settings),
                "kbAddToQueue" => parse_kb(&mut s.kb_add_to_queue),
                "kbOcrImage" => parse_kb(&mut s.kb_ocr_image),
                "kbNewGroup" => parse_kb(&mut s.kb_new_group),
                "updateFrequency" => s.update_frequency = UpdateCheckFrequency::from_i32(as_i32(2)),
                "lastUpdateCheckEpoch" => s.last_update_check_epoch = as_i64(0),
                "downloadSegments" => s.download_segments = as_i32(8).clamp(1, 16),
                "autoDownloadUpdates" => s.auto_download_updates = as_bool(),
                "themeMode" => s.theme_mode = AppThemeMode::from_i32(as_i32(0)),
                "backdropMode" => s.backdrop_mode = BackdropMode::from_i32(as_i32(0)),
                "cardDensity" => s.card_density = CardDensity::from_i32(as_i32(1)),
                "showThumbnails" => s.show_thumbnails = as_bool(),
                "showQuickNumbers" => s.show_quick_numbers = as_bool(),
                "showPreviewPane" => s.show_preview_pane = as_bool(),
                "hoverUpdatesPreview" => s.hover_updates_preview = as_bool(),
                "enableEntranceAnimation" => s.enable_entrance_animation = as_bool(),
                "showTimeGroupHeaders" => s.show_time_group_headers = as_bool(),
                "tintColorTagCards" => s.tint_color_tag_cards = as_bool(),
                "previewPaneWidth" => s.preview_pane_width = as_i32(340).clamp(240, 680),
                "previewMaxLines" => s.preview_max_lines = as_i32(2).clamp(1, 4),
                "fontSize" => s.font_size = as_i32(13).clamp(11, 18),
                "windowWidth" => s.window_width = as_i32(440).clamp(340, 1400),
                "windowHeight" => s.window_height = as_i32(620).clamp(360, 1200),
                "windowX" => s.window_x = as_i32(-1),
                "windowY" => s.window_y = as_i32(-1),
                "maxClips" => s.max_clips = as_i32(1000).clamp(50, 25000),
                "expireDays" => s.expire_days = as_i32(90).clamp(0, 3650),
                "maxClipSizeMB" => s.max_clip_size_mb = as_i32(12).clamp(1, 100),
                "storePngOnlyForImages" => s.store_png_only_for_images = as_bool(),
                "deduplicateClips" => s.deduplicate_clips = as_bool(),
                "trimMemoryOnHide" => s.trim_memory_on_hide = as_bool(),
                "honorPrivacyFormats" => s.honor_privacy_formats = as_bool(),
                "autoExpireSecrets" => s.auto_expire_secrets = as_bool(),
                "secretExpireSeconds" => s.secret_expire_seconds = as_i32(120).clamp(15, 3600),
                "pasteDelayMs" => s.paste_delay_ms = as_i32(35).clamp(10, 300),
                "excludedApps" => s.excluded_apps = unescape_ini_value(val),
                "shiftInsertApps" => s.shift_insert_apps = unescape_ini_value(val),
                "plainTextApps" => s.plain_text_apps = unescape_ini_value(val),
                "autoGroupRules" => s.auto_group_rules = unescape_ini_value(val),
                "hasOfferedDittoImport" => s.has_offered_ditto_import = as_bool(),
                "enableAutoBackups" => s.enable_auto_backups = as_bool(),
                "enableCloudSync" => s.enable_cloud_sync = as_bool(),
                "syncFolderPath" => s.sync_folder_path = unescape_ini_value(val),
                "syncPassphraseEnc" => {
                    let dec = dpapi_unprotect_b64(val);
                    if dec.is_empty() && !val.is_empty() {
                        // Preserve undecryptable DPAPI blob across saves (e.g. portable move across PCs)
                        self.preserved_sync_pass_enc = val.to_string();
                    } else {
                        self.preserved_sync_pass_enc.clear();
                    }
                    s.sync_passphrase = dec;
                }
                "customTransformsRaw" => s.custom_transforms_raw = unescape_ini_value(val),
                "recentSymbols" => s.recent_symbols = unescape_ini_value(val),
                "enableEnhancedOcr" => s.enable_enhanced_ocr = as_bool(),
                "enableAutoOcrIndex" => s.enable_auto_ocr_index = as_bool(),
                "ocrLanguageTag" => s.ocr_language_tag = val.to_string(),
                "enableOfflineAi" => s.enable_offline_ai = as_bool(),
                "enableSemanticSearch" => s.enable_semantic_search = as_bool(),
                "previewBeforeSmartPaste" => s.preview_before_smart_paste = as_bool(),
                "preferGpuAcceleration" => s.prefer_gpu_acceleration = as_bool(),
                "aiModelTier" => {
                    let parsed = AiModelTier::from_i32(as_i32(1));
                    s.ai_model_tier = if parsed == AiModelTier::NeuralOcr {
                        AiModelTier::Fast
                    } else {
                        parsed
                    };
                }
                "aiIdleUnloadSeconds" => s.ai_idle_unload_seconds = as_i32(75).clamp(30, 300),
                "aiStoragePath" => s.ai_storage_path = unescape_ini_value(val),
                "customGgufPath" => s.custom_gguf_path = unescape_ini_value(val),
                "dittoSourceDbPath" if !val.is_empty() => s.ditto_source_db_path = unescape_ini_value(val),
                _ => {}
            }
        }
    }

    pub fn save(&self) {
        let s = &self.settings;
        let b = |v: bool| if v { "1" } else { "0" };
        let kb = |k: KeyBinding| format!("{}:{}", k.mods, k.vk);

        let mut out = String::with_capacity(2048);
        out.push_str("# DittoFluent Settings\n");
        let lines: Vec<(&str, String)> = vec![
            ("settingsVersion", "3".into()),
            ("launchAtStartup", b(s.launch_at_startup).into()),
            ("runElevated", b(s.run_elevated).into()),
            ("startMinimized", b(s.start_minimized).into()),
            ("autoPasteOnSelect", b(s.auto_paste_on_select).into()),
            ("hideOnDeactivate", b(s.hide_on_deactivate).into()),
            ("keepOpenPinned", b(s.keep_open_pinned).into()),
            ("positionMode", (s.position_mode as i32).to_string()),
            ("hotkeyModifiers", s.hotkey_modifiers.to_string()),
            ("hotkeyVk", s.hotkey_vk.to_string()),
            ("plainPasteModifiers", s.plain_paste_modifiers.to_string()),
            ("plainPasteVk", s.plain_paste_vk.to_string()),
            ("queuePasteModifiers", s.queue_paste_modifiers.to_string()),
            ("queuePasteVk", s.queue_paste_vk.to_string()),
            ("leftClickAction", (s.left_click_action as i32).to_string()),
            ("doubleClickAction", (s.double_click_action as i32).to_string()),
            ("middleClickAction", (s.middle_click_action as i32).to_string()),
            ("kbPaste", kb(s.kb_paste)),
            ("kbPastePlain", kb(s.kb_paste_plain)),
            ("kbContextualPaste", kb(s.kb_contextual_paste)),
            ("kbTogglePreview", kb(s.kb_toggle_preview)),
            ("kbTogglePin", kb(s.kb_toggle_pin)),
            ("kbEditClip", kb(s.kb_edit_clip)),
            ("kbDeleteClip", kb(s.kb_delete_clip)),
            ("kbFocusSearch", kb(s.kb_focus_search)),
            ("kbOpenSettings", kb(s.kb_open_settings)),
            ("kbAddToQueue", kb(s.kb_add_to_queue)),
            ("kbOcrImage", kb(s.kb_ocr_image)),
            ("kbNewGroup", kb(s.kb_new_group)),
            ("updateFrequency", (s.update_frequency as i32).to_string()),
            ("lastUpdateCheckEpoch", s.last_update_check_epoch.to_string()),
            ("downloadSegments", s.download_segments.to_string()),
            ("autoDownloadUpdates", b(s.auto_download_updates).into()),
            ("themeMode", (s.theme_mode as i32).to_string()),
            ("backdropMode", (s.backdrop_mode as i32).to_string()),
            ("cardDensity", (s.card_density as i32).to_string()),
            ("showThumbnails", b(s.show_thumbnails).into()),
            ("showQuickNumbers", b(s.show_quick_numbers).into()),
            ("showPreviewPane", b(s.show_preview_pane).into()),
            ("hoverUpdatesPreview", b(s.hover_updates_preview).into()),
            ("enableEntranceAnimation", b(s.enable_entrance_animation).into()),
            ("showTimeGroupHeaders", b(s.show_time_group_headers).into()),
            ("tintColorTagCards", b(s.tint_color_tag_cards).into()),
            ("previewPaneWidth", s.preview_pane_width.to_string()),
            ("previewMaxLines", s.preview_max_lines.to_string()),
            ("fontSize", s.font_size.to_string()),
            ("windowWidth", s.window_width.to_string()),
            ("windowHeight", s.window_height.to_string()),
            ("windowX", s.window_x.to_string()),
            ("windowY", s.window_y.to_string()),
            ("maxClips", s.max_clips.to_string()),
            ("expireDays", s.expire_days.to_string()),
            ("maxClipSizeMB", s.max_clip_size_mb.to_string()),
            ("storePngOnlyForImages", b(s.store_png_only_for_images).into()),
            ("deduplicateClips", b(s.deduplicate_clips).into()),
            ("trimMemoryOnHide", b(s.trim_memory_on_hide).into()),
            ("honorPrivacyFormats", b(s.honor_privacy_formats).into()),
            ("autoExpireSecrets", b(s.auto_expire_secrets).into()),
            ("secretExpireSeconds", s.secret_expire_seconds.to_string()),
            ("pasteDelayMs", s.paste_delay_ms.to_string()),
            ("excludedApps", escape_ini_value(&s.excluded_apps)),
            ("shiftInsertApps", escape_ini_value(&s.shift_insert_apps)),
            ("plainTextApps", escape_ini_value(&s.plain_text_apps)),
            ("autoGroupRules", escape_ini_value(&s.auto_group_rules)),
            ("hasOfferedDittoImport", b(s.has_offered_ditto_import).into()),
            ("enableAutoBackups", b(s.enable_auto_backups).into()),
            ("enableCloudSync", b(s.enable_cloud_sync).into()),
            ("syncFolderPath", escape_ini_value(&s.sync_folder_path)),
            ("syncPassphraseEnc", if s.sync_passphrase.is_empty() && !self.preserved_sync_pass_enc.is_empty() {
                self.preserved_sync_pass_enc.clone()
            } else {
                dpapi_protect_b64(&s.sync_passphrase)
            }),
            ("customTransformsRaw", escape_ini_value(&s.custom_transforms_raw)),
            ("recentSymbols", escape_ini_value(&s.recent_symbols)),
            ("enableEnhancedOcr", b(s.enable_enhanced_ocr).into()),
            ("enableAutoOcrIndex", b(s.enable_auto_ocr_index).into()),
            ("ocrLanguageTag", s.ocr_language_tag.clone()),
            ("enableOfflineAi", b(s.enable_offline_ai).into()),
            ("enableSemanticSearch", b(s.enable_semantic_search).into()),
            ("previewBeforeSmartPaste", b(s.preview_before_smart_paste).into()),
            ("preferGpuAcceleration", b(s.prefer_gpu_acceleration).into()),
            ("aiModelTier", (s.ai_model_tier as i32).to_string()),
            ("aiIdleUnloadSeconds", s.ai_idle_unload_seconds.to_string()),
            ("aiStoragePath", escape_ini_value(&s.ai_storage_path)),
            ("customGgufPath", escape_ini_value(&s.custom_gguf_path)),
            ("dittoSourceDbPath", escape_ini_value(&s.ditto_source_db_path)),
        ];

        for (k, v) in lines {
            out.push_str(k);
            out.push('=');
            out.push_str(&v);
            out.push('\n');
        }
        let _ = atomic_write_file(&self.settings_path(), out.as_bytes());
    }

    pub fn is_process_in_list(list: &str, process_name: &str) -> bool {
        if process_name.is_empty() || list.is_empty() {
            return false;
        }
        let target = Path::new(process_name)
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or(process_name)
            .trim()
            .to_ascii_lowercase();
        list.split([';', ',', '\n'])
            .map(|e| e.trim().to_ascii_lowercase())
            .any(|e| !e.is_empty() && e == target)
    }

    pub fn is_process_excluded(&self, proc_name: &str) -> bool {
        Self::is_process_in_list(&self.settings.excluded_apps, proc_name)
    }

    pub fn should_use_shift_insert(&self, proc_name: &str) -> bool {
        Self::is_process_in_list(&self.settings.shift_insert_apps, proc_name)
    }

    pub fn should_force_plain_text(&self, proc_name: &str) -> bool {
        Self::is_process_in_list(&self.settings.plain_text_apps, proc_name)
    }

    pub fn match_auto_group_rule(&self, proc_name: &str) -> Option<String> {
        if proc_name.is_empty() || self.settings.auto_group_rules.is_empty() {
            return None;
        }
        let target = Path::new(proc_name)
            .file_name()
            .and_then(|s| s.to_str())
            .unwrap_or(proc_name)
            .trim()
            .to_ascii_lowercase();
        for entry in self.settings.auto_group_rules.split([';', '\n']) {
            if let Some((exe, group)) = entry.split_once('=') {
                if exe.trim().to_ascii_lowercase() == target {
                    let g = group.trim();
                    if !g.is_empty() {
                        return Some(g.to_string());
                    }
                }
            }
        }
        None
    }

    pub fn reset_shortcuts_to_defaults(&mut self) {
        let d = AppSettings::default();
        self.settings.left_click_action = d.left_click_action;
        self.settings.double_click_action = d.double_click_action;
        self.settings.middle_click_action = d.middle_click_action;
        self.settings.kb_paste = d.kb_paste;
        self.settings.kb_paste_plain = d.kb_paste_plain;
        self.settings.kb_contextual_paste = d.kb_contextual_paste;
        self.settings.kb_toggle_preview = d.kb_toggle_preview;
        self.settings.kb_toggle_pin = d.kb_toggle_pin;
        self.settings.kb_edit_clip = d.kb_edit_clip;
        self.settings.kb_delete_clip = d.kb_delete_clip;
        self.settings.kb_focus_search = d.kb_focus_search;
        self.settings.kb_open_settings = d.kb_open_settings;
        self.settings.kb_add_to_queue = d.kb_add_to_queue;
        self.settings.kb_ocr_image = d.kb_ocr_image;
        self.settings.kb_new_group = d.kb_new_group;
    }

    pub fn format_hotkey_display(mods: u32, vk: u32) -> String {
        if vk == 0 {
            return "None".into();
        }
        let mut parts: Vec<String> = Vec::new();
        if mods & MOD_CONTROL != 0 {
            parts.push("Ctrl".into());
        }
        if mods & MOD_ALT != 0 {
            parts.push("Alt".into());
        }
        if mods & MOD_SHIFT != 0 {
            parts.push("Shift".into());
        }
        if mods & MOD_WIN != 0 {
            parts.push("Win".into());
        }
        let key = match vk {
            0x0D => "Enter".into(),
            0x20 => "Space".into(),
            0x2E => "Delete".into(),
            0x1B => "Esc".into(),
            0x09 => "Tab".into(),
            0xC0 => "`".into(),
            0xBC => ",".into(),
            0xBE => ".".into(),
            0xBF => "/".into(),
            0x70..=0x7B => format!("F{}", vk - 0x6F),
            0x30..=0x39 | 0x41..=0x5A => (vk as u8 as char).to_string(),
            _ => format!("0x{:02X}", vk),
        };
        parts.push(key);
        parts.join("+")
    }

    pub fn apply_startup_registration(&self, enable: bool, elevated: bool) {
        Self::apply_startup_registration_now(enable, elevated);
    }

    pub fn apply_startup_registration_now(enable: bool, elevated: bool) {
        use std::os::windows::process::CommandExt;
        let subkey = to_wide_null("Software\\Microsoft\\Windows\\CurrentVersion\\Run");
        let name = to_wide_null("DittoFluent");

        // Handle elevated Task Scheduler registration cleanly when elevated, with automatic HKCU\Run fallback
        let mut scheduled_ok = false;
        if enable && elevated {
            if let Ok(exe) = std::env::current_exe() {
                let tr = format!("\"{}\" --minimized", exe.to_string_lossy());
                if let Ok(st) = std::process::Command::new("schtasks.exe")
                    .creation_flags(0x0800_0000)
                    .args(["/Create", "/TN", "DittoFluentElevatedStartup", "/TR", &tr, "/SC", "ONLOGON", "/RL", "HIGHEST", "/F"])
                    .status()
                {
                    scheduled_ok = st.success();
                }
            }
        } else if !enable || !elevated {
            let _ = std::process::Command::new("schtasks.exe")
                .creation_flags(0x0800_0000)
                .args(["/Delete", "/TN", "DittoFluentElevatedStartup", "/F"])
                .status();
        }

        unsafe {
            let mut hkey = HKEY::default();
            if RegCreateKeyExW(
                HKEY_CURRENT_USER,
                PCWSTR(subkey.as_ptr()),
                0,
                None,
                REG_OPTION_NON_VOLATILE,
                KEY_WRITE,
                None,
                &mut hkey,
                None,
            )
            .is_ok()
            {
                if enable && !scheduled_ok {
                    if let Ok(exe) = std::env::current_exe() {
                        let val = format!("\"{}\" --minimized", exe.to_string_lossy());
                        let wval = to_wide_null(&val);
                        let bytes = std::slice::from_raw_parts(
                            wval.as_ptr() as *const u8,
                            wval.len() * 2,
                        );
                        let _ = RegSetValueExW(hkey, PCWSTR(name.as_ptr()), 0, REG_SZ, Some(bytes));
                    }
                } else {
                    let _ = RegDeleteValueW(hkey, PCWSTR(name.as_ptr()));
                }
                let _ = RegCloseKey(hkey);
            }
        }
    }

    pub fn is_system_dark_mode() -> bool {
        let subkey = to_wide_null("Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize");
        let value = to_wide_null("AppsUseLightTheme");
        unsafe {
            let mut hkey = HKEY::default();
            if RegOpenKeyExW(HKEY_CURRENT_USER, PCWSTR(subkey.as_ptr()), 0, KEY_READ, &mut hkey).is_ok() {
                let mut data: u32 = 1;
                let mut sz: u32 = 4;
                let ok = RegQueryValueExW(
                    hkey,
                    PCWSTR(value.as_ptr()),
                    None,
                    None,
                    Some(&mut data as *mut u32 as *mut u8),
                    Some(&mut sz),
                )
                .is_ok();
                let _ = RegCloseKey(hkey);
                if ok {
                    return data == 0;
                }
            }
        }
        true
    }
}

pub fn to_wide_null(s: &str) -> Vec<u16> {
    s.encode_utf16().chain(std::iter::once(0)).collect()
}

pub fn dpapi_protect_bytes(plain: &[u8]) -> Option<Vec<u8>> {
    if plain.is_empty() {
        return Some(Vec::new());
    }
    unsafe {
        let in_blob = CRYPT_INTEGER_BLOB {
            cbData: plain.len() as u32,
            pbData: plain.as_ptr() as *mut u8,
        };
        let mut out_blob = CRYPT_INTEGER_BLOB::default();
        if CryptProtectData(
            &in_blob,
            PCWSTR::null(),
            None,
            None,
            None,
            CRYPTPROTECT_UI_FORBIDDEN,
            &mut out_blob,
        )
        .is_ok()
        {
            let slice = std::slice::from_raw_parts(out_blob.pbData, out_blob.cbData as usize);
            let res = slice.to_vec();
            let _ = LocalFree(windows::Win32::Foundation::HLOCAL(out_blob.pbData as _));
            return Some(res);
        }
    }
    None
}

pub fn dpapi_unprotect_bytes(enc: &[u8]) -> Option<Vec<u8>> {
    if enc.is_empty() {
        return Some(Vec::new());
    }
    unsafe {
        let in_blob = CRYPT_INTEGER_BLOB {
            cbData: enc.len() as u32,
            pbData: enc.as_ptr() as *mut u8,
        };
        let mut out_blob = CRYPT_INTEGER_BLOB::default();
        let mut desc = PWSTR::null();
        if CryptUnprotectData(
            &in_blob,
            Some(&mut desc),
            None,
            None,
            None,
            CRYPTPROTECT_UI_FORBIDDEN,
            &mut out_blob,
        )
        .is_ok()
        {
            let slice = std::slice::from_raw_parts(out_blob.pbData, out_blob.cbData as usize);
            let res = slice.to_vec();
            let _ = LocalFree(windows::Win32::Foundation::HLOCAL(out_blob.pbData as _));
            if !desc.is_null() {
                let _ = LocalFree(windows::Win32::Foundation::HLOCAL(desc.0 as _));
            }
            return Some(res);
        }
    }
    None
}

pub fn dpapi_protect_b64(plain: &str) -> String {
    if plain.is_empty() {
        return String::new();
    }
    dpapi_protect_bytes(plain.as_bytes())
        .map(|b| base64::engine::general_purpose::STANDARD.encode(b))
        .unwrap_or_default()
}

pub fn dpapi_unprotect_b64(b64: &str) -> String {
    if b64.is_empty() {
        return String::new();
    }
    let Ok(bytes) = base64::engine::general_purpose::STANDARD.decode(b64) else {
        return String::new();
    };
    dpapi_unprotect_bytes(&bytes)
        .and_then(|v| String::from_utf8(v).ok())
        .unwrap_or_default()
}
