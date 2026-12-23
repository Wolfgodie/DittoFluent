# Security & Privacy Policy

## Privacy Architecture

DittoFluent is built to keep clipboard history strictly local and private:

- **Zero Network Access:** DittoFluent never opens sockets, sends telemetry, or contacts external servers.
- **Local Storage Only:** All data is stored inside `%LOCALAPPDATA%\DittoFluent\clips.db` and `settings.ini`.
- **Password Manager Exclusion:** By default, DittoFluent honors Windows clipboard privacy formats (`ExcludeClipboardContentFromMonitorProcessing`, `CanIncludeInClipboardHistory`, `Clipboard Viewer Ignore`) and excludes common password managers (`KeePass.exe`, `KeePassXC.exe`, `1Password.exe`, `Bitwarden.exe`, `LastPass.exe`).
- **Ephemeral Secret Auto-Expiry:** Detected 6–8 digit OTP codes, JWTs, common API keys, and tokenized URLs are tagged as ephemeral and purged automatically after the configured timeout (default 120 seconds).

## Reporting a Vulnerability

If you discover a security issue (for example, clipboard privacy bypass, SQL injection, or memory corruption), please open a private security advisory on GitHub or report it responsibly via the repository's Security tab rather than posting exploit details publicly.
