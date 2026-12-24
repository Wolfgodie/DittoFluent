#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <optional>

namespace DittoFluent::Core
{
    inline constexpr const wchar_t* kAppName = L"DittoFluent";
    inline constexpr const wchar_t* kAppVersion = L"1.5.0";
    inline constexpr const wchar_t* kAppPublisher = L"Wolfgodie";
    inline constexpr const wchar_t* kAppRepoOwner = L"Wolfgodie";
    inline constexpr const wchar_t* kAppRepoName = L"DittoFluent";
    inline constexpr const wchar_t* kAppRepoUrl = L"https://github.com/Wolfgodie/DittoFluent";
    inline constexpr const wchar_t* kAppLicense = L"MIT License";

    enum class MouseClickAction : int
    {
        SelectOnly = 0,
        SelectAndPreview = 1,
        PasteDefault = 2,
        PastePlainText = 3,
        EditClip = 4,
        TogglePin = 5,
        AddToQueue = 6,
        DeleteClip = 7,
        None = 8
    };

    enum class UpdateCheckFrequency : int
    {
        Daily = 0,
        Every3Days = 1,
        Weekly = 2,
        Every2Weeks = 3,
        Monthly = 4,
        ManualOnly = 5
    };

    struct KeyBinding
    {
        uint32_t mods = 0; // MOD_CONTROL=2, MOD_ALT=1, MOD_SHIFT=4, MOD_WIN=8
        uint32_t vk = 0;
    };

    enum class ClipKind : uint8_t
    {
        Text = 0,
        Image = 1,
        Link = 2,
        Files = 3,
        Code = 4,
        Color = 5,
        RichText = 6,
        Group = 7
    };

    enum class FilterMode : uint8_t
    {
        All = 0,
        Pinned = 1,
        Text = 2,
        Images = 3,
        Links = 4,
        Files = 5,
        Groups = 6,
        Snippets = 7,
        Symbols = 8
    };

    enum class CardDensity : int
    {
        Compact = 0,
        Comfortable = 1,
        Cozy = 2,
        UltraCompact = 3
    };

    enum class PasteTransform : uint8_t
    {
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
        CopyImageAsBase64 = 19
    };

    enum class AiModelTier : int
    {
        SearchOnly = 0, // Local embeddings only (~84 MB)
        Fast = 1,       // 1.5B-2B Q4_K_M (~1.1 GB)
        Quality = 2,    // 3B Q4_K_M (~2.0 GB)
        NeuralOcr = 3,  // PaddleOCR ONNX pack (~18 MB)
        CustomGguf = 4  // User-supplied local .gguf
    };

    enum class AiActionKind : uint8_t
    {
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
        ContextualPaste = 10
    };

    enum class PasteContextKind : uint8_t
    {
        General = 0,
        Email = 1,
        Chat = 2,
        Spreadsheet = 3,
        Terminal = 4,
        CodeEditor = 5,
        Document = 6
    };

    struct PasteTargetContext
    {
        PasteContextKind kind = PasteContextKind::General;
        std::wstring exeName;
        std::wstring windowTitle;
        std::wstring friendlyAppName = L"Active App";
        std::wstring profileLabel = L"Clean Text";
    };

    struct SearchOptions
    {
        bool regexMode = false;
        bool semanticMode = false;
        std::wstring appFilter;      // Optional source app filter (substring, case-insensitive)
        std::wstring colorTagFilter; // Optional color tag filter ("blue", "green", "amber", "red", "purple")
        int dateFilterDays = 0;      // 0 = any time, 1 = today (24h), 7 = last 7 days, 30 = last 30 days
    };

    struct CustomTransformRule
    {
        std::wstring name;
        std::wstring pattern;      // Optional regex pattern (empty if chain-only)
        std::wstring replacement;  // Regex replacement
        std::wstring chainSteps;   // Comma-separated built-in steps: "trim,strip_blank,sort_unique,upper,lower,single_line,prefix:X,suffix:Y"
    };

    enum class BackdropMode : int
    {
        MicaAlt = 0,
        Mica = 1,
        Acrylic = 2,
        Solid = 3
    };

    enum class AppThemeMode : int
    {
        System = 0,
        Light = 1,
        Dark = 2
    };

    enum class PopupPositionMode : int
    {
        AtCursor = 0,
        LastPosition = 1,
        CenterScreen = 2,
        AtCaret = 3
    };

    struct ClipMeta
    {
        int64_t id = 0;
        int64_t createdEpoch = 0;
        int64_t lastPastedEpoch = 0;
        int64_t expiresAtEpoch = 0;
        int64_t parentId = -1;
        bool isGroup = false;
        bool isPinned = false;
        bool isLocked = false;
        bool burnAfterPaste = false;
        bool isEphemeral = false;
        uint32_t crc = 0;
        double clipOrder = 0.0;
        double stickyOrder = 0.0;
        int64_t totalBytes = 0;
        int imageWidth = 0;
        int imageHeight = 0;
        ClipKind kind = ClipKind::Text;

        std::wstring title;          // Display title / first lines preview
        std::wstring quickPasteText; // Optional alias
        std::wstring formatsSummary; // e.g., "Text, HTML" or "PNG"
        std::wstring sourceApp;      // Process name if captured
        std::wstring searchLower;    // Pre-lowercased text for sub-ms in-memory search
        std::wstring matchSnippet;   // Optional FTS5 snippet when deep body matched

        bool hasColor = false;
        uint8_t colorR = 0, colorG = 0, colorB = 0, colorA = 255;

        // Optional per-clip / per-group dedicated global hotkey
        uint32_t hotkeyMods = 0;
        uint32_t hotkeyVk = 0;

        // Optional custom color tag ("", "blue", "green", "amber", "red", "purple")
        std::wstring colorTag;

        // Optional background auto-OCR extracted text (indexed into FTS5)
        std::wstring ocrText;
    };

    struct ClipHotkeyEntry
    {
        int64_t clipId = 0;
        bool isGroup = false;
        uint32_t mods = 0;
        uint32_t vk = 0;
    };

    struct LargestClipInfo
    {
        int64_t id = 0;
        std::wstring title;
        std::wstring formats;
        int64_t bytes = 0;
        bool isPinned = false;
    };

    struct ClipFormatBlob
    {
        std::wstring formatName;
        std::vector<uint8_t> data;
    };

    struct DeletedClipBackup
    {
        ClipMeta meta;
        std::vector<ClipFormatBlob> formats;
    };

    struct GroupInfo
    {
        int64_t id = -1;
        int64_t parentId = -1;
        std::wstring name;
        int clipCount = 0;
    };

    struct ImportStats
    {
        int clipsImported = 0;
        int groupsImported = 0;
        int skippedDuplicates = 0;
        int64_t bytesSavedByDedup = 0;
        std::wstring errorMessage;
    };

    struct PerfStats
    {
        double workingSetMB = 0.0;
        double privateBytesMB = 0.0;
        double databaseSizeMB = 0.0;
        int totalClips = 0;
        int pinnedClips = 0;
        int cachedThumbnails = 0;
        double lastSearchMicros = 0.0;
        bool capturePaused = false;
    };

    struct AppSettings
    {
        // General
        bool launchAtStartup = false;
        bool runElevated = false;
        bool startMinimized = false;
        bool autoPasteOnSelect = true;
        bool hideOnDeactivate = true;
        bool keepOpenPinned = false;
        bool capturePaused = false;
        PopupPositionMode positionMode = PopupPositionMode::AtCursor;

        // Global Hotkey (default Ctrl + ` / VK_OEM_3 = 0xC0; migrates from DittoHotKey)
        uint32_t hotkeyModifiers = 0x0002; // MOD_CONTROL
        uint32_t hotkeyVk = 0xC0;          // `~ key

        // Global Plain-Text Paste Hotkey (default Ctrl + Shift + V; migrates from TextOnlyPaste)
        uint32_t plainPasteModifiers = 0x0002 | 0x0004; // MOD_CONTROL | MOD_SHIFT
        uint32_t plainPasteVk = 'V';                    // 0 = disabled

        // Global Sequential Queue Paste Hotkey (default Ctrl + Alt + V)
        uint32_t queuePasteModifiers = 0x0002 | 0x0001; // MOD_CONTROL | MOD_ALT
        uint32_t queuePasteVk = 'V';                    // 0 = disabled

        // Mouse Click Actions (Left click defaults to SelectOnly so user can preview; Double-click pastes!)
        MouseClickAction leftClickAction = MouseClickAction::SelectOnly;
        MouseClickAction doubleClickAction = MouseClickAction::PasteDefault;
        MouseClickAction middleClickAction = MouseClickAction::PastePlainText;

        // Customizable In-App Keyboard Shortcuts
        KeyBinding kbPaste = { 0, VK_RETURN };                         // Enter
        KeyBinding kbPastePlain = { MOD_SHIFT, VK_RETURN };            // Shift+Enter
        KeyBinding kbContextualPaste = { MOD_ALT, VK_RETURN };         // Alt+Enter (Offline Contextual Paste)
        KeyBinding kbTogglePreview = { 0, VK_SPACE };                  // Space
        KeyBinding kbTogglePin = { MOD_CONTROL, 'P' };                 // Ctrl+P
        KeyBinding kbEditClip = { MOD_CONTROL, 'E' };                  // Ctrl+E
        KeyBinding kbDeleteClip = { 0, VK_DELETE };                    // Delete
        KeyBinding kbFocusSearch = { MOD_CONTROL, 'F' };               // Ctrl+F
        KeyBinding kbOpenSettings = { MOD_CONTROL, VK_OEM_COMMA };     // Ctrl+,
        KeyBinding kbAddToQueue = { MOD_CONTROL, 'Q' };                // Ctrl+Q
        KeyBinding kbOcrImage = { MOD_CONTROL, 'O' };                  // Ctrl+O
        KeyBinding kbNewGroup = { MOD_CONTROL, 'N' };                  // Ctrl+N

        // Updates
        UpdateCheckFrequency updateFrequency = UpdateCheckFrequency::Weekly;
        int64_t lastUpdateCheckEpoch = 0;
        int downloadSegments = 8;
        bool autoDownloadUpdates = false;

        // Appearance (Fluent / WinUI 3)
        AppThemeMode themeMode = AppThemeMode::System;
        BackdropMode backdropMode = BackdropMode::MicaAlt;
        CardDensity cardDensity = CardDensity::Comfortable;
        bool showThumbnails = true;
        bool showQuickNumbers = true;
        bool showPreviewPane = false;
        bool hoverUpdatesPreview = false;
        bool enableEntranceAnimation = true;
        bool showTimeGroupHeaders = true;
        bool tintColorTagCards = true;
        int previewPaneWidth = 340;
        int previewMaxLines = 2;
        int fontSize = 13;

        // Window geometry
        int windowWidth = 440;
        int windowHeight = 620;
        int windowX = -1;
        int windowY = -1;

        // Performance & History
        int maxClips = 1000;
        int expireDays = 90;
        int maxClipSizeMB = 12;
        bool storePngOnlyForImages = true;
        bool deduplicateClips = true;
        bool trimMemoryOnHide = true;

        // Privacy & Smart App Rules
        bool honorPrivacyFormats = true;
        bool autoExpireSecrets = true;
        int secretExpireSeconds = 120;
        int pasteDelayMs = 35;
        std::wstring excludedApps = L"KeePass.exe;KeePassXC.exe;1Password.exe;Bitwarden.exe;LastPass.exe";
        std::wstring shiftInsertApps = L"mintty.exe;putty.exe;kitty.exe;ConEmu64.exe;bash.exe";
        std::wstring plainTextApps;
        std::wstring autoGroupRules;

        // Data, Backups, Sync & Custom Transforms
        bool hasOfferedDittoImport = false;
        bool enableAutoBackups = true;
        bool enableCloudSync = false;
        std::wstring dittoSourceDbPath;
        std::wstring syncFolderPath;
        std::wstring syncPassphrase;
        std::wstring customTransformsRaw;
        std::wstring recentSymbols;

        // Enhanced Native OCR & Optional 100% Offline Local AI
        bool enableEnhancedOcr = true;
        bool enableAutoOcrIndex = false;
        std::wstring ocrLanguageTag; // empty = Auto (Windows user profile languages)
        bool enableOfflineAi = false;
        bool enableSemanticSearch = false;
        bool previewBeforeSmartPaste = false;
        bool preferGpuAcceleration = true;
        AiModelTier aiModelTier = AiModelTier::Fast;
        int aiIdleUnloadSeconds = 75; // 60-90s idle worker auto-exit -> 0 MB AI RAM
        std::wstring aiStoragePath;   // Optional custom download/storage folder (empty = default DataDir\AI)
        std::wstring customGgufPath;
    };
}
