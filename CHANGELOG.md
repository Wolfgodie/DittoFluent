# Changelog

All notable changes to **DittoFluent** are documented in this file.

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
