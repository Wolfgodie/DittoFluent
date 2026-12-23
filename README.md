# DittoFluent

A native **C++20 / C++/WinRT + WinUI 3** clipboard manager for Windows 11 built with **Fluent Design System 2**, designed for ultra-low memory usage, instant full-text search, and seamless migration from classic [Ditto](https://ditto-cp.sourceforge.io/).

---

## Highlights

- **100% Native WinUI 3 & Fluent Design 2**
  - Switchable **Mica Alt**, **Mica**, **Desktop Acrylic**, and **Solid** backdrops with Light, Dark, and System theme support.
  - Windows 11 rounded geometry (`4px` keycaps, `6px` controls, `8px` cards/menus/tooltips, `14px` filter pills), **Segoe UI Variable** typography hierarchy, and system Accent active indicators.
  - Styled **Fluent ToolTips**, **MenuFlyout** context menus, **ContentDialog** inline clip & group editors, a 6-section Windows 11 **Settings** window, and a translucent **Desktop Acrylic System Tray Flyout**.
- **Blazing Fast & Ultra-Low System Resources**
  - Compiled **SQLite 3.55** (`WAL`, `64 MB` memory-mapped I/O, bounded `8 MB` page cache) with zero-BLOB list queries.
  - Sub-millisecond in-memory search combined with **SQLite FTS5** full-body indexing and match snippets.
  - Event-driven `AddClipboardFormatListener` (**~0% idle CPU**), bounded 2-thread COM-initialized WIC thumbnail worker pool (`8 MB` LRU cache), and dual-pass working-set memory trimming (**~1.6 MB idle RAM in the system tray**).
  - Automatic `CF_DIB` → lossless **PNG** compression on capture and import (reducing image-heavy databases by ~65–85%).
- **Power-User Productivity**
  - **Built-in Windows 11 Screenshot OCR** (`Windows.Media.Ocr`) — extract text from any copied screenshot in one click with zero external dependencies.
  - **Rich Type-Aware Previews** — syntax-highlighted code blocks, live hex color swatches, link domain badges + *Open in Browser*, file sizes + *Reveal in File Explorer*, and *Save Image as PNG*.
  - **Hover Quick-Action Bar** on clip cards (*Paste Plain*, *Pin*, *Add to Queue*, *Delete*).
  - **Multi-Select & Combined Paste** (`Ctrl+Click` / `Shift+Click` to paste joined by newlines or commas).
  - **Sequential Paste Queue (FIFO Copy Stack)** — copy items in order, then paste them one by one with a single shortcut.
  - **Interactive Custom Hotkey Recorders** with live Windows `RegisterHotKey` conflict detection.
  - **Drag-and-Drop** clips directly into other apps or onto Group cards.
  - **Privacy First** — honors Windows password-manager privacy flags (`ExcludeClipboardContentFromMonitorProcessing`, `CanIncludeInClipboardHistory`), supports excluded apps, and automatically expires detected OTP codes, JWTs, API keys, and tokenized URLs.
  - **Safe Classic Ditto Migration** — reads your existing `Ditto.db` read-only and migrates clips, groups, pins, and registry shortcuts/settings.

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
- **Windows 11** (x64, build 19041+ recommended; Windows 11 22H2+ for Mica Alt)
- **Visual Studio 2022** or **Visual Studio 2022 Build Tools** with:
  - Desktop development with C++ (`v143` toolset)
  - Windows 11 SDK (`10.0.26100.0`)
- NuGet packages (restored into `%USERPROFILE%\.nuget\packages`):
  - `Microsoft.WindowsAppSDK` `1.7.260224002`
  - `Microsoft.Windows.CppWinRT` `2.0.250303.1`
  - `Microsoft.Windows.SDK.BuildTools` `10.0.22621.756`
  - `Microsoft.Web.WebView2` `1.0.2903.40`

### Compile (`Release | x64`)
```powershell
& "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\amd64\MSBuild.exe" `
  DittoFluent.vcxproj /p:Configuration=Release /p:Platform=x64 /m /v:minimal
```

The standalone, self-contained unpackaged executable and runtime are emitted to:
```
bin\x64\Release\DittoFluent.exe
```

No MSIX packaging or external Windows App Runtime installation is required.

---

## Migrating from Classic Ditto

DittoFluent can safely import your existing classic Ditto settings (`HKCU\Software\Ditto`) and database (`%APPDATA%\Ditto\Ditto.db`) in read-only mode without modifying classic Ditto:

- **In the UI:** Click **Import Now** on the first-run banner or go to **Settings → Import & Data → Import from Ditto.db**.
- **Via CLI (one-shot settings + DB migration):**
  ```powershell
  DittoFluent.exe --migrate-ditto
  ```
- **Start minimized in system tray:**
  ```powershell
  DittoFluent.exe --minimized
  ```

---

## Data & Privacy

- All user data is stored locally in `%LOCALAPPDATA%\DittoFluent\`:
  - `clips.db` — SQLite WAL + FTS5 database
  - `settings.ini` — plain-text configuration
  - `crash.log` — created only if an unhandled UI exception is caught
- DittoFluent makes **zero network connections**.

---

## Architecture

See [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) for a technical overview of the C++/WinRT WinUI 3 pipeline, SQLite schema, WIC worker pool, and memory management strategy.

## License

Released under the [MIT License](LICENSE).
