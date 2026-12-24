# Changelog

All notable changes to **DittoFluent** are documented in this file.

## [1.3.2] — 2026-12-24

### Performance, Packaging & Code Cleanliness
- **Trimmed ~1.8 MB of Build-Time Installer Artwork from Runtime Output:** Updated `DittoFluent.vcxproj` and `DittoFluent.iss` so installer-only wizard banners/icons are no longer copied into `%LOCALAPPDATA%\Programs\DittoFluent\Assets\` or bundled into `resources.pri`, keeping the installed app and `.exe` installer leaner.
- **Debounced Live Search (`55ms`):** Added a lightweight `DispatcherQueueTimer` debounce to `MainWindow::SearchBox_TextChanged` (instant on clear, `55ms` while typing) so fast queries no longer hammer SQLite FTS5 or rebuild the list on every intermediate keystroke.
- **Zero-Flicker Settings & Visual Diffing:**
  - Cached the visual card signature in `MainWindow::ApplyAppearanceAndSettings()` so changing non-visual settings (hotkeys, paste delay, app rules, update frequency) never clears or rebuilds the clip list.
  - Cached `m_appliedBackdropMode` in `SettingsWindow::ApplyAppearance()` (avoiding backdrop recreation on every setting toggle) and debounced rule text boxes (`250ms`) so typing rules doesn't rewrite `settings.ini` per character.
- **Deduplicated UTF-8 Helpers:** Consolidated 4 copy-pasted `WideToUtf8` / `Utf8ToWide` implementations across `Database.cpp`, `SettingsManager.cpp`, `TextTransforms.cpp`, and `UpdateManager.cpp` into one shared `src/Core/StringUtils.h`.

## [1.3.1] — 2026-12-24

### Stability, Memory & Code-Quality Hardening
- **Eliminated Window-Close & Update-Check Lifetime Races (Use-After-Free Prevention):**
  - Added `MainWindow::RemoveNoActivateHooks()` + `WM_NCDESTROY` auto-unsubclassing across `m_hwnd` and all WinUI bridge child windows so window teardown can never invoke a stale subclass callback.
  - Replaced `UpdateManager::CheckForUpdatesAsync()`'s detached thread with a tracked `m_checkThread` + `m_shuttingDown` flag joined cleanly in `~UpdateManager()`.
- **Eliminated UI-Thread Blocking on Image Drag:** Replaced synchronous `.get()` inside `ClipListView_DragItemsStarting` with an async deferred `DataPackage::SetDataProvider` (zero STA deadlock risk and zero wasted RAM if drag is cancelled).
- **Tighter RAM Footprint & Automatic Cleanup:**
  - Bounded `m_undoStack` to at most 5 clips / 8 MB (skipping >4 MB image BLOBs and clearing expired undo buffers after 5 minutes idle), preventing up to 180 MB of deleted-image BLOB retention.
  - Added `TextTransforms::ClearAppIconCache()` and `TextTransforms::CleanupTempImageFiles()` into idle/periodic optimization, and cleared preview `TextBlock` / `RichTextBlock` runs on hide.
- **Deduplicated & Cleaned Codebase:**
  - Unified 3 duplicated paste focus-restore / delayed-send code paths into `ClipboardMonitor::ScheduleDelayedPaste()` (also hardening global `Ctrl+Shift+V` plain-text paste with self-paste & elevation guards).
  - Unified 5 duplicated `GetClipPrimaryImage + DibToPng` blocks into `Database::GetClipPrimaryImagePng()`.
  - Unified 3 duplicated app-list matchers in `SettingsManager`, wired per-clip global hotkeys to `ResolvePasteTargetWindow()`, and removed dead legacy symbols (`compactDensity`, `m_bridgeHwnd`, empty click/double-tap stubs).

## [1.3.0] — 2026-12-23

### Added
- **True Caret-Anchored Positioning (`At text caret`):** Anchors DittoFluent right beneath your active text caret via `GetGUIThreadInfo` (with automatic cursor fallback), matching Windows Clipboard `Win+V`.
- **Snippets Library & Interactive `{{input:Label}}` Templates:** Added a **Snippets** filter pill, a **New Snippet (`+`)** creator dialog in the titlebar, and live interactive prompt dialogs when pasting templates containing `{{input:Name}}`.
- **Drag-to-Reorder Pinned Clips & Paste Queue Manager:** Drag any pinned clip onto another pinned clip to reorder persistently (`sticky_order`), and open the **Queue Manager** from the Sequential Paste banner to reorder (`▲`/`▼`) or remove queued clips.
- **Rich Preview Drawer Upgrades:** One-click **HEX / RGB / HSL** color copy buttons, **Image Lightbox Zoom** (click image preview) + **Copy as Base64 Data URI**, and **Copy Markdown Link** + **Strip Tracking Parameters (`utm_*`, `fbclid`, `gclid`)** for URLs.
- **Modifier Double-Click Power Actions:** `Shift + Double-Click` pastes **and keeps DittoFluent open**; `Ctrl + Double-Click` pastes **Plain Text** regardless of default click setting.
- **Custom Color Tags:** Right-click any clip → **Color Tag** (*Blue / Green / Amber / Red / Purple*) with crisp color dots on clip cards.
- **Smart Per-App Rules & Paste Controls (*Settings*):** Always paste plain text in chosen apps (e.g. Word/Outlook), auto-switch to **`Shift + Insert`** for legacy terminals (`mintty`, `PuTTY`, `ConEmu`, `bash`), auto-group copied clips by app (`Code.exe=VS Code`), and tune paste delay (`10–300 ms`).
- **Fluent Polish & Accessibility:** Optional **Preview follows mouse hover**, subtle `110ms` Fluent entrance fade (honoring Windows Animation settings), live **Pinned** titlebar indicator pill, and clean `WM_DPICHANGED` handling across mixed-DPI monitors.

### Fixed
- **Zero-Flicker Incremental Clip Insertion:** Copying a new item while DittoFluent is pinned inserts cleanly into the list without clearing/rebuilding or losing scroll position.
- **Elevated Auto-Update & Installer Upgrade Hardening:** Auto-updates preserve Elevated Mode automatically via the `DittoFluent` scheduled task, and the `.exe` installer cleanly stops any running elevated scheduled task before replacing files.

## [1.2.4] — 2026-12-23

### Added
- **Official Windows Installer (`.exe`):** Releases are now packaged as a native Inno Setup 6 Windows 11 installer (`DittoFluent-Setup-v1.2.4-win-x64.exe`) with LZMA2 solid compression, zero-UAC per-user install (optional all-users install), Start Menu & optional Desktop/Startup shortcuts, clean *Apps & Features* uninstaller, and built-in `.exe` installer support in DittoFluent's in-app auto-updater (`UpdateManager`).

### Fixed
- **Pasting While Pinned (Always on Top):**
  - Added `AppController::ResolvePasteTargetWindow()` so double-click, middle-click, multi-paste, plain-text paste, and Sequential Paste (`Ctrl+Alt+V`) **always target your live foreground external window** first (falling back to the tracked external window only when DittoFluent itself is focused), instead of pasting into a stale window handle while pinned.
  - Replaced `OverlappedPresenter::IsAlwaysOnTop()` re-calls with Win32 `EnsureNonActivatingTopmost()` (`WS_EX_NOACTIVATE | WS_EX_TOPMOST` + `EnumChildWindows` subclassing on all WinUI bridge children) so pinning or changing settings never strips `WS_EX_NOACTIVATE` or steals focus from your target app.
  - Made toggling the **Pin (Always on Top)** button instant and flicker-free (no backdrop teardown or clip list reload), unhooks the outside-click dismiss hook while pinned, and returns focus cleanly to your active app after dragging/resizing a pinned window (`WM_EXITSIZEMOVE`) or clicking SearchBox.
  - Guarded `ClipboardMonitor::PasteClip` / `PastePlainTextString` against pasting into DittoFluent's own process and re-verified target foreground focus after WinUI pointer-up before injecting `Ctrl+V`.

## [1.2.3] — 2026-12-23

### Fixed
- **Zero-Focus-Loss Overlay (Like Windows Clipboard `Win+V`):** Added `WS_EX_NOACTIVATE` + `WM_MOUSEACTIVATE (MA_NOACTIVATE)` subclassing on `MainWindow` and its XAML bridge plus click-outside dismiss, so opening DittoFluent and clicking/double-clicking/middle-clicking clips **never steals focus** from your active app (clicking directly inside the Search box still activates seamlessly for typing).
- **Direct Paste on Double-Click & Middle-Click:**
  - Added continuous `SetWinEventHook(EVENT_SYSTEM_FOREGROUND)` tracking that ignores Windows Taskbar (`Shell_TrayWnd`), Start Menu, and Desktop wallpaper so your real target window is never overwritten.
  - Restores focus synchronously before hiding the popup, binds `DoubleTapped` directly on clip cards, and triggers middle-click on button release (`PointerReleased`) so `Ctrl+V` pastes directly into your active app instead of only queueing onto the clipboard.
- **Sequential Paste (`Ctrl+Alt+V`) & Global Plain-Text Paste (`Ctrl+Shift+V`):** Fixed `SendCtrlVInput()` to release all left/right modifier keys (`VK_LMENU`, `VK_RMENU`, `VK_LSHIFT`, `VK_RSHIFT`, `VK_LCONTROL`, `VK_RCONTROL`, `VK_LWIN`, `VK_RWIN`) with hardware scan codes before injecting `Ctrl+V`, and clarified step-by-step instructions in the Sequential Paste Queue banner.

## [1.2.2] — 2026-12-23

### Added
- **Elevated Paste Mode (Paste into Every Windows App):**
  - Added **Elevated paste mode (Administrator)** in *Settings → General*, **Restart as Administrator** in the System Tray Flyout, and a one-click **Restart as Admin** action button on the elevated-window paste toast.
  - Uses standard Windows UAC authorization once and automatically registers a **Task Scheduler logon task (`RunLevel = HighestAvailable`)** with no battery/timeout restrictions so DittoFluent launches elevated silently on every future Windows login with **zero UAC prompts** and pastes directly into Administrator PowerShell, Registry Editor, Task Manager, elevated IDEs, and installers.
  - Added `ChangeWindowMessageFilterEx` UIPI allowance on the hidden tray message window and `--wait-pid` single-instance handoff so standard-privilege shortcuts cleanly wake an elevated DittoFluent instance.

## [1.2.1] — 2026-12-23

### Improved & Fixed
- **Single Ultra-Thin Selection Line:** Disabled WinUI 3's duplicate built-in `ListViewItem` selection indicator so only one razor-thin `1.5px` accent line highlights the selected clip.
- **Apple-Style Ultra-Thin Overlay Scrollbars:** Replaced thick WinUI scrollbars with floating translucent `3px` pill thumbs (expanding cleanly to `5px` on hover, no arrows, transparent track) across the entire app.
- **Minimal Human-Friendly Status Bar:** Removed the bottom-bar RAM and microsecond latency readout, leaving a clean clip & pin count.
- **Lower RAM & Automatic Self-Optimization:** Disabled SQLite's 64 MB `mmap_size`, bounded SQLite page cache to 2 MB, shared a single cached `BitmapImage` per source app icon, applied `DecodePixelWidth` sizing, released off-screen recycled thumbnails, and added automatic idle self-optimization (reclaiming thumbnails, SQLite cache, heap, and working set after 20s idle + periodic quiet DB optimization every 6h).
- **UTF-8 Text Rendering Fix (`/utf-8`):** Fixed `Â·` / `Ã—` character mojibake across all UI strings and automatically self-healed previously captured image clip titles.

## [1.2.0] — 2026-12-23

### Added
- **Per-Clip & Per-Group Dedicated Global Hotkeys:** Assign a dedicated Windows-wide shortcut (e.g. `Ctrl + Alt + 1`) to any pinned clip or group via right-click → *Set Dedicated Global Hotkey…*; displays as a compact badge on clip cards and triggers instantly from anywhere in Windows.
- **Undo Delete (`Ctrl + Z` & Toast Action):** Deleting clips now snapshots full formats into a bounded undo stack and shows a 1-click **Undo** button on the toast banner.
- **Smart Search (`app:`, `date:`, Regex `.*` & Highlighting):** Added a Regex toggle (`.*`), quick Date Range cycler (*Any → Today → 7d → 30d*), inline `app:<name>` / `date:<range>` search operators, and live Accent-colored search term highlighting in the preview drawer.
- **Dynamic Snippet Variables:** Clips containing `{{date}}`, `{{time}}`, `{{datetime}}`, `{{iso_date}}`, `{{year}}`, `{{uuid}}`, or `{{clipboard}}` expand live at paste time.
- **Expanded Developer & Image Transforms:** Added *Title Case*, *camelCase*, *snake_case*, *Pretty-Print JSON*, *URL Encode/Decode*, *Base64 Encode/Decode*, *Sort & Deduplicate Lines*, *Strip Blank Lines*, and **Copy Image as PNG File** (`CF_HDROP` for pasting screenshots straight into File Explorer or upload dialogs).
- **Portable & Encrypted Backups (`Settings → Import & Data`):** Export and import clips, pins, groups, and per-clip hotkeys as portable `.dfjson` or Windows DPAPI-encrypted `.dfbak` bundles with automatic deduplication.
- **Visual & Fluent Polish:** Added a high-contrast 3px Fluent left accent indicator on selected cards, draggable resize splitter for the Preview Side Panel (persisting custom width), **Compact / Comfortable / Cozy** card density selector in *Appearance*, and friendly source-app display names with cached 14×14 Windows app icons across cards, hover tooltips, and the preview metadata panel.
- **Updater Hardening & Background Auto-Download:** Added Windows CNG **SHA-256** checksum verification before install, persistent **Pause / Resume across app restarts** (`download.state`), optional **Auto-download updates in background** toggle, and PowerShell single-quote path escaping.

### Fixed
- **Single-Instance Relaunch:** Launching `DittoFluent.exe` while already running hidden in the tray now posts a registered activation message so `ShowPopupWindow()` properly positions near the cursor, refreshes clips, and focuses Search.
- **Hover Tooltips & Recycled Containers:** Reset hover action pills in `ContainerContentChanging` to prevent stale pills on fast scroll; image hover tooltips automatically refresh once async thumbnails finish decoding; clips larger than 32 KB enrich hover preview bodies asynchronously.
- **Dynamic Shortcut Tooltips & Conflict Detection:** All toolbar & preview tooltips now update dynamically from customized key bindings, and in-app shortcut assignment automatically resolves duplicate key conflicts with a clear warning banner.
- **Elevated-Window Paste Feedback:** Detects Windows UIPI elevation mismatch when targeting an Administrator window and notifies the user cleanly that the clip is copied and ready for manual `Ctrl + V`.

## [1.1.0] — 2026-12-23

### Added
- **Supercharged Shortcuts & Mouse Actions (`Settings → Shortcuts & Mouse`)**
  - Configurable **Left Click** (default: *Select clip only* so you can inspect it in the preview pane), **Double Click** (default: *Paste clip*), and **Middle Click** (default: *Paste as plain text*) with 9 selectable actions each.
  - All 3 **Global System Hotkeys** (*Open*, *Global Plain-Text Paste*, *Sequential Queue Paste*) plus **11 customizable In-App Keyboard Shortcuts** (*Paste*, *Paste Plain*, *Toggle Preview*, *Pin*, *Edit*, *Delete*, *Focus Search*, *Open Settings*, *Add to Queue*, *OCR Image*, *New Group*) with live interactive key recorders and one-click **Reset All to Defaults**.
  - Switched main shortcut handling to tunneling `PreviewKeyDown` so `Space` and custom shortcuts always respond even when a list item has focus.
- **Rich Hover Preview Tooltips & Preview Side-Panel Metadata**
  - Hovering over any clip now shows a rich Fluent tooltip containing the **actual clip content** (text snippet, syntax-styled code, file paths, or image thumbnail) plus structured metadata: exact **Copied date & time**, **Last pasted date & time**, **Source app**, **Formats**, and **Size** (replacing the old shortcut hint tooltip).
  - Added a persistent **Metadata Details Card** to the Preview Side Panel showing Copied date/time, Last pasted date/time, Source app, Formats, and Size / character-word-line stats or image resolution.
- **Dedicated About & Updates Page (`Settings → About & Updates` + Tray Flyout entry)**
  - Displays app version (`1.1.0`), publisher (`Wolfgodie`), license (`MIT`), engine stack, install/data folders, quick links (GitHub Repository, Releases, Report Issue, Open Install Folder), and **Check for Updates**.
  - Embedded `VS_VERSION_INFO` into `DittoFluent.exe` (`1.1.0.0`, Publisher `Wolfgodie`).
- **Configurable Auto-Update Scheduler & Fast Multi-Segment Downloader**
  - Configurable automatic background update schedule (*Daily*, *Every 3 days*, *Weekly*, *Every 2 weeks*, *Monthly*, *Manual only*) with a non-intrusive **Update Available** banner in the main window.
  - Native WinHTTP **multi-segment parallel HTTP `Range` downloader** (4–16 concurrent streams, default 8) with live speed/ETA telemetry, **true Pause & Resume** (preserving per-segment byte offsets), **Cancel** with partial file cleanup, and ZIP integrity verification.
  - **Seamless zero-input atomic updater & automatic restart**: installs cleanly with **no UAC prompt** when installed in a user-writable directory (such as `%LOCALAPPDATA%\Programs\DittoFluent`), and only requests elevation if the install directory requires administrator rights.

## [1.0.0] — 2026-12-23

### Added
- **WinUI 3 / Fluent Design 2 Interface**
  - Switchable **Mica Alt**, **Mica**, **Desktop Acrylic**, and **Solid** backdrops with System, Light, and Dark themes.
  - Official **Segoe UI Variable** typography hierarchy, rounded Fluent geometry, custom minimal TitleBar, styled ToolTips, `MenuFlyout` context menus, and inline `ContentDialog` clip & group editors.
  - Translucent **Desktop Acrylic System Tray Flyout** with live RAM pill, Queue Mode toggle, Pause toggle, Trim Memory, Settings, and Quit.
  - Hover quick-action pill bar on clip cards (*Paste Plain*, *Pin*, *Queue*, *Delete*).
- **High-Performance Native C++20 Engine**
  - Compiled SQLite 3.55 amalgamation (`WAL`, `64 MB` mmap, bounded `8 MB` cache, zero-BLOB listing).
  - Hybrid in-memory + **SQLite FTS5** full-body search with match snippets on cards.
  - Bounded 2-thread COM-initialized WIC worker pool (`8 MB` LRU thumbnail cache) with automatic `CF_DIB` → lossless PNG compression.
  - Dual-pass idle memory trimming dropping tray working set to ~1.6 MB with ~0% idle CPU.
  - Single-file `resources.pri` packaging and **Largest Clips Storage Cleaner** in Settings.
- **Productivity & Privacy**
  - Built-in Windows 11 **Screenshot OCR** (`Windows.Media.Ocr`) + **Save Image as PNG**.
  - Rich type-aware split Preview Drawer: syntax-highlighted code blocks, live hex color swatches, link domain badges + *Open in Browser*, file sizes + *Reveal in Explorer*.
  - Extended **Multi-Select** combined paste (*Paste Lines* / *CSV* / *Queue All* / *Delete All*).
  - **Sequential Paste Queue (FIFO)** with global hotkey (`Ctrl + Alt + V`).
  - **Interactive Custom Hotkey Recorders** with live `RegisterHotKey` conflict detection.
  - **Drag-and-Drop** clips out to apps or onto Group cards.
  - Password-manager privacy flag support + automatic **OTP / JWT / API key auto-expiry**.
  - Safe read-only **classic Ditto migration** (`HKCU\Software\Ditto` settings/shortcuts + `Ditto.db` clips/groups/pins).
