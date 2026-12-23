<div align="center">

# DittoFluent

**A blazing-fast, native C++20 / C++/WinRT + WinUI 3 Fluent Design 2 clipboard manager for Windows 11.**

[![Release](https://img.shields.io/github/v/release/Wolfgodie/DittoFluent?style=flat-square&color=0078D4)](https://github.com/Wolfgodie/DittoFluent/releases/latest)
[![Platform](https://img.shields.io/badge/platform-Windows%2011%20x64-0078D4?style=flat-square&logo=windows11)](https://github.com/Wolfgodie/DittoFluent/releases)
[![Stack](https://img.shields.io/badge/C%2B%2B20-WinUI%203%20%7C%20SQLite%20FTS5-5C2D91?style=flat-square)](docs/ARCHITECTURE.md)
[![Idle RAM](https://img.shields.io/badge/idle%20RAM-~1.6%20MB-107C10?style=flat-square)](#performance--benchmarks)
[![License](https://img.shields.io/github/license/Wolfgodie/DittoFluent?style=flat-square)](LICENSE)

*Modern Mica Alt & Acrylic UI · ~1.6 MB idle RAM · Full-body FTS5 search · Built-in Windows 11 Screenshot OCR · One-click classic Ditto migration*

</div>

---

## Quick Start

### Option 1 — Download Standalone Release (Recommended)
1. Download **`DittoFluent-v1.0.0-win-x64.zip`** from the [Releases](https://github.com/Wolfgodie/DittoFluent/releases/latest) page.
2. Extract anywhere (e.g. `%LOCALAPPDATA%\Programs\DittoFluent`) and run **`DittoFluent.exe`**.
   - Fully self-contained Windows App SDK 1.7 runtime included—no installer, no MSIX certificate, no `.NET` required.
3. Press **`Win + \``** (or **`Ctrl + \``**—fully customizable in **Settings → General**) to open DittoFluent anywhere in Windows.

### Option 2 — Migrate from Classic Ditto Automatically
If you already use classic [Ditto](https://ditto-cp.sourceforge.io/), run once to safely import your registry shortcuts/settings (`HKCU\Software\Ditto`) and full `Ditto.db` history (leaving your original `Ditto.db` untouched):
```powershell
DittoFluent.exe --migrate-ditto
```
Or click **Import Now** in the first-run banner / **Settings → Import & Data**.

---

## Why DittoFluent?

| Capability | Classic Ditto (MFC) | DittoFluent (WinUI 3 / C++20) |
| :--- | :---: | :---: |
| **Visual Design** | Win32 / MFC flat theme XMLs | **Native WinUI 3 Fluent Design 2** (Mica Alt, Mica, Acrylic, rounded geometry, Segoe UI Variable) |
| **System Tray Menu** | Classic Win32 popup | **Translucent Desktop Acrylic WinUI 3 Flyout** with live RAM readout |
| **Full-Body Search** | Basic SQL `LIKE` | **Hybrid in-memory + SQLite FTS5** with match snippets |
| **Image Storage** | Stores raw uncompressed `CF_DIB` + `PNG` | **Lossless PNG auto-compression** (cuts DB size by ~65–85%) |
| **Screenshot OCR** | None | **Built-in Windows 11 OCR** (`Windows.Media.Ocr`, zero external deps) |
| **Code & Link Previews** | Plain text | **Syntax-highlighted code**, live hex color swatches, link domain pills, file size explorer |
| **Multi-Select & Queue** | Basic multi-paste | **Extended multi-select bar** (Newline / CSV) + **FIFO Sequential Paste Queue** |
| **Secret / OTP Privacy** | App exclusion list | **Windows privacy flags + automatic OTP / JWT / API key auto-expiry** |
| **Idle CPU / RAM** | ~0% CPU | **~0% idle CPU & ~1.6 MB trimmed tray working set** |

---

## Features

### Fluent Design 2 Everywhere
- **Materials & Depth:** Live-switchable **Mica Alt**, **Mica**, **Desktop Acrylic**, and **Solid** backdrops across Light, Dark, and System themes, plus Windows 11 DWM rounded window corners and subtle card elevation.
- **Official Typography & Geometry:** **Segoe UI Variable** (`Display`, `Text`, `Small`), `Cascadia Mono` for code, consistent rounded radii (`4px` keycaps, `6px` controls, `8px` cards/menus/tooltips, `14px` filter pills), and system Accent active indicators.
- **Hover Quick-Actions:** Hover any clip card to reveal a floating Acrylic pill bar for 1-click *Paste Plain*, *Pin*, *Add to Queue*, and *Delete*.
- **6-Section Windows 11 Settings:** Built with `NavigationView` and Settings Cards — General (interactive hotkey recorders), Appearance, Performance (live resource monitor + Largest Clips storage cleaner), Privacy, Import & Data, and Shortcuts.

### Productivity & Type-Aware Intelligence
- **Built-in Screenshot OCR:** Extract text from any copied image using Windows 11's native `OcrEngine` with one click (`Preview → Copy Text (OCR)` or right-click menu).
- **Rich Type-Aware Previews (`Space`):**
  - **Code:** Lightweight dark/light syntax highlighting (C++, C#, JS/TS, Python, SQL, JSON).
  - **Colors:** Live color swatch preview on cards and banner in the preview drawer for `#RGB` / `#RRGGBB`.
  - **Links:** Domain badge pill + 1-click *Open in Browser*.
  - **Files (`CF_HDROP`):** Parsed file names, sizes, paths + *Reveal in Explorer*.
  - **Images:** Hardware-scaled WIC preview + *Copy Text (OCR)* + *Save PNG…*.
- **Multi-Select Combined Paste:** `Ctrl+Click` or `Shift+Click` clips to paste joined by newlines (`Enter` / *Paste Lines*), commas (*CSV*), enqueue all, or batch delete.
- **Sequential Paste Queue (FIFO Copy Stack):** Toggle Queue Mode in the TitleBar or Tray Flyout, copy items in sequence, and paste them one-by-one anywhere with **`Ctrl + Alt + V`**.
- **Interactive Custom Hotkey Recorders:** Press any modifier + key combo for *Open*, *Global Plain-Text Paste*, and *Sequential Queue Paste*, with instant Windows `RegisterHotKey` conflict checking.
- **Drag-and-Drop:** Drag text, links, code, or PNG images directly into other apps, or drag clips onto Group cards to organize them.
- **Paste Transformations:** Right-click any clip → *Transform & Paste* (*Trim Whitespace*, *UPPERCASE*, *lowercase*, *Join into Single Line*).

### Privacy & Security
- **100% Local & Offline:** Zero telemetry, zero network requests. Data lives exclusively in `%LOCALAPPDATA%\DittoFluent\`.
- **Password-Manager Protection:** Automatically respects `ExcludeClipboardContentFromMonitorProcessing`, `CanIncludeInClipboardHistory`, and `Clipboard Viewer Ignore` (1Password, Bitwarden, KeePass, Windows Passwords), plus custom excluded `.exe` names.
- **Smart OTP & Secret Auto-Expiry:** Automatically detects 6–8 digit OTP codes, JWTs, API keys (`sk-`, `ghp_`, `AKIA`, `AIza`, `Bearer `), and tokenized URLs, tagging them with an *Auto-Expire* badge and purging them after a configurable timeout (default 120s).

---

## Performance & Benchmarks

Measured on Windows 11 x64 (`Release|x64`, LTCG) against a real migrated 558-clip database containing 58 high-res screenshots:

| Metric | Measured Result |
| :--- | :--- |
| **Database Compression** (`Ditto.db` → `clips.db`) | **143.18 MB → 47.77 MB** (**67% smaller**, −95.4 MB saved via lossless PNG dedup) |
| **Idle Tray Working Set** (after dual-pass trim) | **1.4 – 1.6 MB** |
| **Idle CPU Usage** (event-driven `AddClipboardFormatListener`) | **~0.0%** (`0.015s` delta over 9s) |
| **Active Scrolling (558 clips + 58 PNG thumbnails)** | **~36.4 MB** working set |
| **Full-Text Search** (in-memory + SQLite FTS5) | **< 1.5 ms** |

---

## Keyboard Shortcuts

| Shortcut | Action |
| :--- | :--- |
| `Win + \`` *(configurable)* | Open / hide DittoFluent |
| `Ctrl + Shift + V` *(configurable)* | Global plain-text paste (strips formatting anywhere in Windows) |
| `Ctrl + Alt + V` *(configurable)* | Paste next item from Sequential Paste Queue (FIFO) |
| `Enter` | Paste selected clip(s) |
| `Shift + Enter` | Paste selected clip as plain unformatted text |
| `Alt + 1` .. `Alt + 9` | Instant quick-paste top 9 clips |
| `Space` | Toggle split live preview drawer |
| `Ctrl + F` | Focus full-text search bar |
| `Ctrl + P` | Pin or unpin selected clip |
| `Ctrl + E` | Edit clip title, content, and quick-paste alias |
| `Ctrl + ,` | Open Settings window |
| `Ctrl + Click` / `Shift + Click` | Multi-select clips for combined paste, queue, or delete |
| `Delete` | Delete selected clip(s) |
| `Esc` | Clear search, exit group, or hide to system tray |

---

## Building from Source

### Prerequisites
- **Windows 11** (`x64`, build 19041+ minimum; 22H2+ recommended for Mica Alt)
- **Visual Studio 2022** or **VS 2022 Build Tools** with:
  - Desktop development with C++ (`v143` toolset)
  - Windows 11 SDK (`10.0.26100.0`)
- NuGet packages (installed in `%USERPROFILE%\.nuget\packages` per `packages.config`):
  - `Microsoft.WindowsAppSDK` `1.7.260224002`
  - `Microsoft.Windows.CppWinRT` `2.0.250303.1`
  - `Microsoft.Windows.SDK.BuildTools` `10.0.22621.756`
  - `Microsoft.Web.WebView2` `1.0.2903.40`

### Build (`Release | x64`)
```powershell
& "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\amd64\MSBuild.exe" `
  DittoFluent.vcxproj /p:Configuration=Release /p:Platform=x64 /m /v:minimal
```

The standalone output is produced in `bin\x64\Release\DittoFluent.exe` with a single merged `resources.pri`.

### CLI Flags
- `DittoFluent.exe --minimized` — start silently in the system tray (used by Windows startup)
- `DittoFluent.exe --migrate-ditto` — one-shot import of classic Ditto registry settings and `Ditto.db`, then vacuum & exit

---

## Documentation

- [Architecture & Engineering Deep Dive](docs/ARCHITECTURE.md)
- [Changelog](CHANGELOG.md)
- [Contributing Guide](CONTRIBUTING.md)
- [Security & Privacy Policy](SECURITY.md)

## License

MIT License — see [LICENSE](LICENSE).
