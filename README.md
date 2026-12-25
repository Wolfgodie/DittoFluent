# DittoFluent v2.0 (Pure Native Rust)

A blazing-fast, ultra-lightweight **Fluent Design 2** clipboard manager for Windows 11, rebuilt from the ground up in **100% Pure Native Rust** (`windows-rs`, Direct2D 1.1, DirectWrite, DirectComposition, DWM Mica Alt / Mica / Acrylic, and SQLite FTS5) — zero WebView2, zero Electron, zero Windows App SDK bloat.

## Highlights
- **Single ~3.2 MB executable / ~3.7 MB Windows installer** — instant startup, GPU-accelerated Fluent 2 rendering, and automatic GPU surface release + working-set trim to minimal idle RAM when hidden in the tray.
- **Drop-In Compatible** with existing `%LOCALAPPDATA%\DittoFluent\clips.db` (SQLite WAL + FTS5 + `ocr_text` + `ClipEmbeddings`) and `settings.ini`, plus Classic Ditto.db import, 3-day rolling online backups, portable mode (`portable.flag`), DPAPI encrypted backups, and AES-256-GCM multi-PC cloud folder sync.
- **Strict Non-Activating Focus (`WS_EX_NOACTIVATE | WS_EX_TOPMOST`)**: Clicking, scrolling, hovering, pinning, or pasting clips never steals focus from your active app; clicking the Search Box temporarily suspends focus rules for native typing and automatically restores them the instant you paste, press `Escape`, click a clip, or click outside.
- **Full Power Feature Set**:
  - Instant search (`app:`, `tag:`, `date:`, Regex `.*`, Semantic `✦`, SQLite FTS5), customizable mouse click actions & global/in-app hotkeys, elevated paste mode, Sequential FIFO Paste Queue, 15-level Undo Delete, Color Tags, Time-Group Headers, Ultra-Compact 1-Line Mode, `Ω Symbols` & Emoji grid, Smart Auto-Decoders (JWT, Unix Timestamp, JSON, Base64), Pure-Rust QR Code generator, 2-Clip Diff Viewer, Screenshot Quick-Edit (Rotate / Blur Redact / Save PNG), and 20+ text transforms + interactive `{{input:...}}` snippets.
  - **Enhanced Native Windows 11 OCR** (`Windows.Media.Ocr`): 2×–3× cubic upscaling, auto dark-mode inversion, 2%–98% contrast stretch, unsharp mask, 24px white padding, Otsu fallback, layout-preserving bounding boxes, installed language selection, and background auto-OCR FTS5 indexing.
  - **Optional 100% Offline Local AI (`DittoFluentAI.exe`)**: Zero-network isolated child worker over a current-user-SID-restricted Named Pipe, 1-click guided setup, custom storage folder, auto-unload to 0 MB AI RAM when idle, strict privacy guardrails, Offline Semantic Search, 10 AI writing/code/OCR actions, and **Offline Contextual Paste (`Alt+Enter`)**.

## Modular Cargo Workspace Architecture
Prepared cleanly for ongoing feature updates:
- [`crates/ditto-core`](crates/ditto-core) — Pure Rust core library (database, settings, clipboard, OCR, smart tools, transforms, AES-256-GCM sync, multi-segment WinHTTP updater, Offline AI client + unit/IPC tests).
- [`crates/ditto-ai-worker`](crates/ditto-ai-worker) — Isolated zero-network Rust worker (`DittoFluentAI.exe`, ~238 KB).
- [`crates/ditto-app`](crates/ditto-app) — Native Direct2D / DirectWrite / DirectComposition Fluent 2 UI (`DittoFluent.exe`, ~3.2 MB) with 8-tab Settings window and Win32 tray host.

## Build & Test
```powershell
cargo test --workspace
.\scripts\build-installer.ps1
```
