# Contributing to DittoFluent

Contributions, bug reports, and feature ideas are welcome!

## Development Setup

1. Install **Visual Studio 2022** (or **VS 2022 Build Tools**) with:
   - Desktop development with C++ (`v143` toolset, x64)
   - Windows 11 SDK (`10.0.26100.0`)
2. Restore the NuGet packages listed in `packages.config` into `%USERPROFILE%\.nuget\packages`:
   - `Microsoft.WindowsAppSDK` `1.7.260224002`
   - `Microsoft.Windows.CppWinRT` `2.0.250303.1`
   - `Microsoft.Windows.SDK.BuildTools` `10.0.22621.756`
   - `Microsoft.Web.WebView2` `1.0.2903.40`
3. Build from the repository root:
   ```powershell
   & "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\MSBuild\Current\Bin\amd64\MSBuild.exe" `
     DittoFluent.vcxproj /p:Configuration=Release /p:Platform=x64 /m /v:minimal
   ```

## Engineering Guidelines

- **Keep it native and fast:** Avoid adding heavy runtimes, background polling timers, or loading `ClipData` BLOBs during list/search queries.
- **C++20 coroutine safety:** Never pass capturing coroutine lambdas to `DispatcherQueue::TryEnqueue`; use static by-value `winrt::fire_and_forget` helpers with `weak_ref`.
- **COM / WIC threading:** Route WIC/OCR/import work through `AppController::PostBackgroundWork` so it runs on the bounded COM-initialized worker pool.
- **Fluent Design fidelity:** Use WinUI 3 theme brushes (`{ThemeResource ...}`), rounded geometry, and Segoe Fluent Icons so Light, Dark, and High Contrast themes work seamlessly.

## Submitting Pull Requests

1. Fork the repository and create a feature branch from `main`.
2. Build `Release|x64` cleanly with zero errors.
3. Verify no regressions in startup, search, preview, settings, and tray memory trimming.
4. Open a pull request describing what changed and why.
