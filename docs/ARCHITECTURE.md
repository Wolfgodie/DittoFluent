# DittoFluent Architecture

DittoFluent is an unpackaged, self-contained **C++20 / C++/WinRT + WinUI 3** desktop application structured around strict separation between a pure native C++ core and thin WinUI 3 XAML presentation windows.

---

## Directory Layout

```text
DittoFluent/
├── DittoFluent.sln / DittoFluent.vcxproj   # Self-contained unpackaged WinUI 3 build
├── app.manifest                            # PerMonitorV2 DPI & Win11 manifest
├── Assets/app.ico                          # Multi-resolution Fluent icon
├── third_party/sqlite3/                    # SQLite 3.55 amalgamation (FTS5 + WAL)
└── src/
    ├── App.xaml(.h/.cpp)                   # Single-instance guard, lifecycle, crash log
    ├── Models/
    │   ├── ClipModels.h                    # Pure C++ POD structs & enums
    │   └── ClipItemViewModel.*             # Bindable WinRT runtimeclass for x:Bind
    ├── Core/
    │   ├── AppController.*                 # Central coordinator, search index, worker pool, FIFO queue
    │   ├── Database.*                      # SQLite3 WAL + FTS5 + zero-BLOB listing + Ditto.db importer
    │   ├── ClipboardMonitor.*              # Event-driven listener, privacy filter, paste engine
    │   ├── ImageUtils.*                    # WIC DIB<->PNG conversion, Fant scaler, bounded LRU cache
    │   ├── OcrAndSyntax.*                  # Windows.Media.Ocr wrapper, code tokenizer, OTP/secret detector
    │   ├── SettingsManager.*               # INI persistence, HKCU Run startup, Ditto registry decoder
    │   └── TrayAndHotkey.*                 # Hidden Win32 message window, 3 hotkeys, tray icon, RAM trim
    └── UI/
        ├── MainWindow.xaml(.h/.cpp)        # Quick-paste window, virtualized list, rich preview drawer
        ├── SettingsWindow.xaml(.h/.cpp)    # NavigationView Settings, hotkey recorders, storage cleaner
        └── TrayFlyoutWindow.xaml(.h/.cpp)  # Translucent Desktop Acrylic system tray flyout
```

---

## Key Engineering Decisions

### 1. Zero-BLOB Listing + Hybrid In-Memory & FTS5 Search
- `Clips` stores lightweight metadata (`id`, `title`, `quick_paste`, `formats_summary`, `total_bytes`, `image_width`, `image_height`, `is_pinned`, `is_ephemeral`, `expires_at_epoch`).
- `ClipData` holds raw binary payloads (`CF_UNICODETEXT`, `HTML Format`, `Rich Text Format`, `PNG`, `CF_HDROP`) and is **never** scanned when populating or scrolling the list.
- `ClipsFts` (SQLite FTS5 `unicode61 remove_diacritics 2`) indexes full clip bodies (up to 16 KB/clip) and pairs with the in-memory `std::vector<ClipMeta>` substring index so both exact partial matches and deep-body word searches complete in sub-millisecond to low-millisecond time.

### 2. Bounded COM-Initialized WIC Worker Pool
- Image decoding, Fant thumbnail scaling (`96px` list / `640px` preview), `CF_DIB` → PNG compression, and Windows 11 OCR run on a fixed **2-thread COM-initialized (`COINIT_MULTITHREADED`) worker queue** owned by `AppController`.
- Prevents unbounded thread creation during rapid scrolling, guarantees WIC COM initialization, cancels stale queued tasks on list refresh/hide, and joins cleanly on exit.
- Decoded PNG thumbnails are cached in an `8 MB` / `48`-entry LRU `ThumbnailCache`.

### 3. Dual-Pass Idle Memory Reclamation
- When `MainWindow` hides to the system tray (`HidePopupWindow` / `PrepareHiddenWindow`):
  1. Pending image work is canceled, `m_items` view models and preview `BitmapImage` surfaces are cleared, `ThumbnailCache` is flushed, SQLite executes `PRAGMA shrink_memory`, and `SetProcessWorkingSetSizeEx(-1, -1)` trims the working set immediately.
  2. A one-shot 8-second timer triggers a second `SetProcessWorkingSetSizeEx(-1, -1)` once DWM/WinUI finishes releasing GPU composition buffers, settling idle tray RAM around **1.6 MB**.
- While hidden, clipboard updates refresh the lightweight SQLite/in-memory index only and defer XAML UI rebuilding (`m_dirtyWhileHidden`) until the user opens the window.

### 4. Privacy & Ephemeral Secret Detection
- `ClipboardMonitor` checks `ExcludeClipboardContentFromMonitorProcessing`, `CanIncludeInClipboardHistory`, `Clipboard Viewer Ignore`, and user-configured excluded `.exe` names before recording.
- When `autoExpireSecrets` is enabled, `OcrAndSyntax::LooksLikeSecretOrOtp` flags standalone 6–8 digit OTP codes, JWTs, common API key prefixes (`sk-`, `ghp_`, `AKIA`, `AIza`, `xoxb-`, `Bearer `), and tokenized URLs as ephemeral. A 15-second low-overhead `WM_TIMER` purges expired non-pinned entries automatically.
