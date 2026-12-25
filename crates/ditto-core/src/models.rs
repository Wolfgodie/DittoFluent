use serde::{Deserialize, Serialize};

pub const APP_NAME: &str = "DittoFluent";
pub const APP_VERSION: &str = "2.0.0";
pub const APP_PUBLISHER: &str = "Wolfgodie";
pub const APP_REPO_OWNER: &str = "Wolfgodie";
pub const APP_REPO_NAME: &str = "DittoFluent";
pub const APP_REPO_URL: &str = "https://github.com/Wolfgodie/DittoFluent";
pub const APP_LICENSE: &str = "MIT License";

// Win32 modifier constants (matching WinUser.h)
pub const MOD_ALT: u32 = 0x0001;
pub const MOD_CONTROL: u32 = 0x0002;
pub const MOD_SHIFT: u32 = 0x0004;
pub const MOD_WIN: u32 = 0x0008;

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(i32)]
pub enum MouseClickAction {
    SelectOnly = 0,
    SelectAndPreview = 1,
    PasteDefault = 2,
    PastePlainText = 3,
    EditClip = 4,
    TogglePin = 5,
    AddToQueue = 6,
    DeleteClip = 7,
    None = 8,
}

impl MouseClickAction {
    pub fn from_i32(v: i32) -> Self {
        match v {
            0 => Self::SelectOnly,
            1 => Self::SelectAndPreview,
            2 => Self::PasteDefault,
            3 => Self::PastePlainText,
            4 => Self::EditClip,
            5 => Self::TogglePin,
            6 => Self::AddToQueue,
            7 => Self::DeleteClip,
            _ => Self::None,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(i32)]
pub enum UpdateCheckFrequency {
    Daily = 0,
    Every3Days = 1,
    Weekly = 2,
    Every2Weeks = 3,
    Monthly = 4,
    ManualOnly = 5,
}

impl UpdateCheckFrequency {
    pub fn from_i32(v: i32) -> Self {
        match v {
            0 => Self::Daily,
            1 => Self::Every3Days,
            2 => Self::Weekly,
            3 => Self::Every2Weeks,
            4 => Self::Monthly,
            _ => Self::ManualOnly,
        }
    }

    pub fn interval_seconds(self) -> Option<i64> {
        match self {
            Self::Daily => Some(86_400),
            Self::Every3Days => Some(86_400 * 3),
            Self::Weekly => Some(86_400 * 7),
            Self::Every2Weeks => Some(86_400 * 14),
            Self::Monthly => Some(86_400 * 30),
            Self::ManualOnly => None,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize, Default)]
pub struct KeyBinding {
    pub mods: u32,
    pub vk: u32,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(u8)]
pub enum ClipKind {
    Text = 0,
    Image = 1,
    Link = 2,
    Files = 3,
    Code = 4,
    Color = 5,
    RichText = 6,
    Group = 7,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(u8)]
pub enum FilterMode {
    All = 0,
    Pinned = 1,
    Text = 2,
    Images = 3,
    Links = 4,
    Files = 5,
    Groups = 6,
    Snippets = 7,
    Symbols = 8,
}

impl FilterMode {
    pub fn from_u8(v: u8) -> Self {
        match v {
            0 => Self::All,
            1 => Self::Pinned,
            2 => Self::Text,
            3 => Self::Images,
            4 => Self::Links,
            5 => Self::Files,
            6 => Self::Groups,
            7 => Self::Snippets,
            8 => Self::Symbols,
            _ => Self::All,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(i32)]
pub enum CardDensity {
    Compact = 0,
    Comfortable = 1,
    Cozy = 2,
    UltraCompact = 3,
}

impl CardDensity {
    pub fn from_i32(v: i32) -> Self {
        match v {
            0 => Self::Compact,
            1 => Self::Comfortable,
            2 => Self::Cozy,
            3 => Self::UltraCompact,
            _ => Self::Comfortable,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(u8)]
pub enum PasteTransform {
    Default = 0,
    PlainText = 1,
    Trimmed = 2,
    Uppercase = 3,
    Lowercase = 4,
    SingleLine = 5,
    TitleCase = 6,
    CamelCase = 7,
    SnakeCase = 8,
    UrlEncode = 9,
    UrlDecode = 10,
    Base64Encode = 11,
    Base64Decode = 12,
    PrettyJson = 13,
    SortUniqueLines = 14,
    StripBlankLines = 15,
    CopyImageAsFile = 16,
    StripTrackingUrl = 17,
    MarkdownLink = 18,
    CopyImageAsBase64 = 19,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(i32)]
pub enum AiModelTier {
    SearchOnly = 0,
    Fast = 1,
    Quality = 2,
    NeuralOcr = 3,
    CustomGguf = 4,
}

impl AiModelTier {
    pub fn from_i32(v: i32) -> Self {
        match v {
            0 => Self::SearchOnly,
            1 => Self::Fast,
            2 => Self::Quality,
            3 => Self::NeuralOcr,
            4 => Self::CustomGguf,
            _ => Self::Fast,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(u8)]
pub enum AiActionKind {
    FixGrammar = 0,
    MakeConcise = 1,
    RewriteFormal = 2,
    RewriteCasual = 3,
    Summarize = 4,
    SmartFormat = 5,
    ExplainCode = 6,
    FixOcrTypos = 7,
    RedactPii = 8,
    SynthesizeMulti = 9,
    ContextualPaste = 10,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(u8)]
pub enum PasteContextKind {
    General = 0,
    Email = 1,
    Chat = 2,
    Spreadsheet = 3,
    Terminal = 4,
    CodeEditor = 5,
    Document = 6,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct PasteTargetContext {
    pub kind: PasteContextKind,
    pub exe_name: String,
    pub window_title: String,
    pub friendly_app_name: String,
    pub profile_label: String,
}

impl Default for PasteTargetContext {
    fn default() -> Self {
        Self {
            kind: PasteContextKind::General,
            exe_name: String::new(),
            window_title: String::new(),
            friendly_app_name: "Active App".into(),
            profile_label: "Clean Text".into(),
        }
    }
}

#[derive(Debug, Clone, Default)]
pub struct SearchOptions {
    pub regex_mode: bool,
    pub semantic_mode: bool,
    pub app_filter: String,
    pub color_tag_filter: String,
    pub date_filter_days: i32,
}

#[derive(Debug, Clone, Default, Serialize, Deserialize, PartialEq, Eq)]
pub struct CustomTransformRule {
    pub name: String,
    pub pattern: String,
    pub replacement: String,
    pub chain_steps: String,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(i32)]
pub enum BackdropMode {
    MicaAlt = 0,
    Mica = 1,
    Acrylic = 2,
    Solid = 3,
}

impl BackdropMode {
    pub fn from_i32(v: i32) -> Self {
        match v {
            0 => Self::MicaAlt,
            1 => Self::Mica,
            2 => Self::Acrylic,
            _ => Self::Solid,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(i32)]
pub enum AppThemeMode {
    System = 0,
    Light = 1,
    Dark = 2,
}

impl AppThemeMode {
    pub fn from_i32(v: i32) -> Self {
        match v {
            0 => Self::System,
            1 => Self::Light,
            _ => Self::Dark,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq, Serialize, Deserialize)]
#[repr(i32)]
pub enum PopupPositionMode {
    AtCursor = 0,
    LastPosition = 1,
    CenterScreen = 2,
    AtCaret = 3,
}

impl PopupPositionMode {
    pub fn from_i32(v: i32) -> Self {
        match v {
            0 => Self::AtCursor,
            1 => Self::LastPosition,
            2 => Self::CenterScreen,
            3 => Self::AtCaret,
            _ => Self::AtCursor,
        }
    }
}

#[derive(Debug, Clone)]
pub struct ClipMeta {
    pub id: i64,
    pub created_epoch: i64,
    pub last_pasted_epoch: i64,
    pub expires_at_epoch: i64,
    pub parent_id: i64,
    pub is_group: bool,
    pub is_pinned: bool,
    pub is_locked: bool,
    pub burn_after_paste: bool,
    pub is_ephemeral: bool,
    pub crc: u32,
    pub clip_order: f64,
    pub sticky_order: f64,
    pub total_bytes: i64,
    pub image_width: i32,
    pub image_height: i32,
    pub kind: ClipKind,
    pub title: String,
    pub quick_paste_text: String,
    pub formats_summary: String,
    pub source_app: String,
    pub search_lower: String,
    pub match_snippet: String,
    pub has_color: bool,
    pub color_r: u8,
    pub color_g: u8,
    pub color_b: u8,
    pub color_a: u8,
    pub hotkey_mods: u32,
    pub hotkey_vk: u32,
    pub color_tag: String,
    pub ocr_text: String,
}

impl Default for ClipMeta {
    fn default() -> Self {
        Self {
            id: 0,
            created_epoch: 0,
            last_pasted_epoch: 0,
            expires_at_epoch: 0,
            parent_id: -1,
            is_group: false,
            is_pinned: false,
            is_locked: false,
            burn_after_paste: false,
            is_ephemeral: false,
            crc: 0,
            clip_order: 0.0,
            sticky_order: 0.0,
            total_bytes: 0,
            image_width: 0,
            image_height: 0,
            kind: ClipKind::Text,
            title: String::new(),
            quick_paste_text: String::new(),
            formats_summary: String::new(),
            source_app: String::new(),
            search_lower: String::new(),
            match_snippet: String::new(),
            has_color: false,
            color_r: 0,
            color_g: 0,
            color_b: 0,
            color_a: 255,
            hotkey_mods: 0,
            hotkey_vk: 0,
            color_tag: String::new(),
            ocr_text: String::new(),
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ClipHotkeyEntry {
    pub clip_id: i64,
    pub is_group: bool,
    pub mods: u32,
    pub vk: u32,
}

#[derive(Debug, Clone)]
pub struct LargestClipInfo {
    pub id: i64,
    pub title: String,
    pub formats: String,
    pub bytes: i64,
    pub is_pinned: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct ClipFormatBlob {
    pub format_name: String,
    pub data: Vec<u8>,
}

#[derive(Debug, Clone)]
pub struct DeletedClipBackup {
    pub meta: ClipMeta,
    pub formats: Vec<ClipFormatBlob>,
}

#[derive(Debug, Clone)]
pub struct GroupInfo {
    pub id: i64,
    pub parent_id: i64,
    pub name: String,
    pub clip_count: i32,
}

#[derive(Debug, Clone, Default)]
pub struct ImportStats {
    pub clips_imported: i32,
    pub groups_imported: i32,
    pub skipped_duplicates: i32,
    pub bytes_saved_by_dedup: i64,
    pub error_message: String,
}

#[derive(Debug, Clone, Default)]
pub struct PerfStats {
    pub working_set_mb: f64,
    pub private_bytes_mb: f64,
    pub database_size_mb: f64,
    pub total_clips: i32,
    pub pinned_clips: i32,
    pub cached_thumbnails: i32,
    pub last_search_micros: f64,
    pub capture_paused: bool,
}

#[derive(Debug, Clone)]
pub struct AppSettings {
    // General
    pub launch_at_startup: bool,
    pub run_elevated: bool,
    pub start_minimized: bool,
    pub auto_paste_on_select: bool,
    pub hide_on_deactivate: bool,
    pub keep_open_pinned: bool,
    pub capture_paused: bool,
    pub position_mode: PopupPositionMode,

    // Global Hotkeys
    pub hotkey_modifiers: u32,
    pub hotkey_vk: u32,
    pub plain_paste_modifiers: u32,
    pub plain_paste_vk: u32,
    pub queue_paste_modifiers: u32,
    pub queue_paste_vk: u32,

    // Mouse Click Actions
    pub left_click_action: MouseClickAction,
    pub double_click_action: MouseClickAction,
    pub middle_click_action: MouseClickAction,

    // In-App Shortcuts
    pub kb_paste: KeyBinding,
    pub kb_paste_plain: KeyBinding,
    pub kb_contextual_paste: KeyBinding,
    pub kb_toggle_preview: KeyBinding,
    pub kb_toggle_pin: KeyBinding,
    pub kb_edit_clip: KeyBinding,
    pub kb_delete_clip: KeyBinding,
    pub kb_focus_search: KeyBinding,
    pub kb_open_settings: KeyBinding,
    pub kb_add_to_queue: KeyBinding,
    pub kb_ocr_image: KeyBinding,
    pub kb_new_group: KeyBinding,

    // Updates
    pub update_frequency: UpdateCheckFrequency,
    pub last_update_check_epoch: i64,
    pub download_segments: i32,
    pub auto_download_updates: bool,

    // Appearance
    pub theme_mode: AppThemeMode,
    pub backdrop_mode: BackdropMode,
    pub card_density: CardDensity,
    pub show_thumbnails: bool,
    pub show_quick_numbers: bool,
    pub show_preview_pane: bool,
    pub hover_updates_preview: bool,
    pub enable_entrance_animation: bool,
    pub show_time_group_headers: bool,
    pub tint_color_tag_cards: bool,
    pub preview_pane_width: i32,
    pub preview_max_lines: i32,
    pub font_size: i32,

    // Window geometry
    pub window_width: i32,
    pub window_height: i32,
    pub window_x: i32,
    pub window_y: i32,

    // Performance & History
    pub max_clips: i32,
    pub expire_days: i32,
    pub max_clip_size_mb: i32,
    pub store_png_only_for_images: bool,
    pub deduplicate_clips: bool,
    pub trim_memory_on_hide: bool,

    // Privacy & Smart App Rules
    pub honor_privacy_formats: bool,
    pub auto_expire_secrets: bool,
    pub secret_expire_seconds: i32,
    pub paste_delay_ms: i32,
    pub excluded_apps: String,
    pub shift_insert_apps: String,
    pub plain_text_apps: String,
    pub auto_group_rules: String,

    // Data, Backups, Sync & Custom Transforms
    pub has_offered_ditto_import: bool,
    pub enable_auto_backups: bool,
    pub enable_cloud_sync: bool,
    pub ditto_source_db_path: String,
    pub sync_folder_path: String,
    pub sync_passphrase: String,
    pub custom_transforms_raw: String,
    pub recent_symbols: String,

    // Enhanced Native OCR & Optional 100% Offline Local AI
    pub enable_enhanced_ocr: bool,
    pub enable_auto_ocr_index: bool,
    pub ocr_language_tag: String,
    pub enable_offline_ai: bool,
    pub enable_semantic_search: bool,
    pub preview_before_smart_paste: bool,
    pub prefer_gpu_acceleration: bool,
    pub ai_model_tier: AiModelTier,
    pub ai_idle_unload_seconds: i32,
    pub ai_storage_path: String,
    pub custom_gguf_path: String,
}

impl Default for AppSettings {
    fn default() -> Self {
        Self {
            launch_at_startup: false,
            run_elevated: false,
            start_minimized: false,
            auto_paste_on_select: true,
            hide_on_deactivate: true,
            keep_open_pinned: false,
            capture_paused: false,
            position_mode: PopupPositionMode::AtCursor,

            hotkey_modifiers: MOD_CONTROL,
            hotkey_vk: 0xC0, // VK_OEM_3 (` ~)
            plain_paste_modifiers: MOD_CONTROL | MOD_SHIFT,
            plain_paste_vk: b'V' as u32,
            queue_paste_modifiers: MOD_CONTROL | MOD_ALT,
            queue_paste_vk: b'V' as u32,

            left_click_action: MouseClickAction::SelectOnly,
            double_click_action: MouseClickAction::PasteDefault,
            middle_click_action: MouseClickAction::PastePlainText,

            kb_paste: KeyBinding { mods: 0, vk: 0x0D },
            kb_paste_plain: KeyBinding { mods: MOD_SHIFT, vk: 0x0D },
            kb_contextual_paste: KeyBinding { mods: MOD_ALT, vk: 0x0D },
            kb_toggle_preview: KeyBinding { mods: 0, vk: 0x20 },
            kb_toggle_pin: KeyBinding { mods: MOD_CONTROL, vk: b'P' as u32 },
            kb_edit_clip: KeyBinding { mods: MOD_CONTROL, vk: b'E' as u32 },
            kb_delete_clip: KeyBinding { mods: 0, vk: 0x2E },
            kb_focus_search: KeyBinding { mods: MOD_CONTROL, vk: b'F' as u32 },
            kb_open_settings: KeyBinding { mods: MOD_CONTROL, vk: 0xBC },
            kb_add_to_queue: KeyBinding { mods: MOD_CONTROL, vk: b'Q' as u32 },
            kb_ocr_image: KeyBinding { mods: MOD_CONTROL, vk: b'O' as u32 },
            kb_new_group: KeyBinding { mods: MOD_CONTROL, vk: b'N' as u32 },

            update_frequency: UpdateCheckFrequency::Weekly,
            last_update_check_epoch: 0,
            download_segments: 8,
            auto_download_updates: false,

            theme_mode: AppThemeMode::System,
            backdrop_mode: BackdropMode::MicaAlt,
            card_density: CardDensity::Comfortable,
            show_thumbnails: true,
            show_quick_numbers: true,
            show_preview_pane: false,
            hover_updates_preview: false,
            enable_entrance_animation: true,
            show_time_group_headers: true,
            tint_color_tag_cards: true,
            preview_pane_width: 340,
            preview_max_lines: 2,
            font_size: 13,

            window_width: 440,
            window_height: 620,
            window_x: -1,
            window_y: -1,

            max_clips: 1000,
            expire_days: 90,
            max_clip_size_mb: 12,
            store_png_only_for_images: true,
            deduplicate_clips: true,
            trim_memory_on_hide: true,

            honor_privacy_formats: true,
            auto_expire_secrets: true,
            secret_expire_seconds: 120,
            paste_delay_ms: 35,
            excluded_apps: "KeePass.exe;KeePassXC.exe;1Password.exe;Bitwarden.exe;LastPass.exe".into(),
            shift_insert_apps: "mintty.exe;putty.exe;kitty.exe;ConEmu64.exe;bash.exe".into(),
            plain_text_apps: String::new(),
            auto_group_rules: String::new(),

            has_offered_ditto_import: false,
            enable_auto_backups: true,
            enable_cloud_sync: false,
            ditto_source_db_path: String::new(),
            sync_folder_path: String::new(),
            sync_passphrase: String::new(),
            custom_transforms_raw: String::new(),
            recent_symbols: String::new(),

            enable_enhanced_ocr: true,
            enable_auto_ocr_index: false,
            ocr_language_tag: String::new(),
            enable_offline_ai: false,
            enable_semantic_search: false,
            preview_before_smart_paste: false,
            prefer_gpu_acceleration: true,
            ai_model_tier: AiModelTier::Fast,
            ai_idle_unload_seconds: 75,
            ai_storage_path: String::new(),
            custom_gguf_path: String::new(),
        }
    }
}
