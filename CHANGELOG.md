# Changelog

All notable changes to **DittoFluent** are documented in this file.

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
