#include "pch.h"
#include "Core/TrayAndHotkey.h"

#include <psapi.h>

#pragma comment(lib, "psapi.lib")

namespace DittoFluent::Core
{
    namespace
    {
        constexpr UINT WM_TRAYICON = WM_APP + 101;
        constexpr int HOTKEY_ID = 0xDF01;
        constexpr int HOTKEY_ID_PLAIN = 0xDF02;
        constexpr int HOTKEY_ID_QUEUE = 0xDF03;
        constexpr int HOTKEY_CLIP_BASE = 0xE000;
        constexpr int HOTKEY_CLIP_MAX = 128;
        constexpr UINT_PTR TIMER_MAINTENANCE = 0xDF10;
        constexpr UINT_PTR TIMER_DELAYED_TRIM = 0xDF11;

        constexpr UINT IDM_TRAY_OPEN = 1001;
        constexpr UINT IDM_TRAY_PAUSE = 1002;
        constexpr UINT IDM_TRAY_SETTINGS = 1003;
        constexpr UINT IDM_TRAY_TRIM = 1004;
        constexpr UINT IDM_TRAY_QUIT = 1005;

        const wchar_t* kTrayClassName = L"DittoFluentHiddenTrayWnd";
        TrayAndHotkey* g_activeTrayInstance = nullptr;
    }

    TrayAndHotkey::TrayAndHotkey() = default;
    TrayAndHotkey::~TrayAndHotkey() { Shutdown(); }

    void TrayAndHotkey::EnableDarkModeMenus()
    {
        // Enable Windows 11 automatic dark/light system menus via uxtheme ordinal 135 (AllowDarkModeForApp)
        HMODULE hUx = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!hUx) return;

        using fnSetPreferredAppMode = int(WINAPI*)(int);
        auto setPreferredAppMode = reinterpret_cast<fnSetPreferredAppMode>(GetProcAddress(hUx, MAKEINTRESOURCEA(135)));
        if (setPreferredAppMode)
        {
            setPreferredAppMode(1); // AllowDark
        }
        using fnFlushMenuThemes = void(WINAPI*)();
        auto flushMenuThemes = reinterpret_cast<fnFlushMenuThemes>(GetProcAddress(hUx, MAKEINTRESOURCEA(136)));
        if (flushMenuThemes) flushMenuThemes();
        FreeLibrary(hUx);
    }

    bool TrayAndHotkey::Initialize(
        const TrayCallbacks& callbacks,
        uint32_t hotkeyMods, uint32_t hotkeyVk,
        uint32_t plainMods, uint32_t plainVk,
        uint32_t queueMods, uint32_t queueVk)
    {
        m_callbacks = callbacks;
        EnableDarkModeMenus();

        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &TrayAndHotkey::WndProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kTrayClassName;
        RegisterClassExW(&wc);

        m_taskbarCreatedMsg = RegisterWindowMessageW(L"TaskbarCreated");
        m_activateExistingMsg = ActivateExistingMessage();

        m_hwnd = CreateWindowExW(
            0, kTrayClassName, L"DittoFluent Tray",
            WS_OVERLAPPED, 0, 0, 0, 0,
            nullptr, nullptr, wc.hInstance, this);

        if (!m_hwnd) return false;

        // Allow standard-privilege shortcuts / Explorer restarts to message this window even when running elevated (UIPI)
        ChangeWindowMessageFilterEx(m_hwnd, m_activateExistingMsg, MSGFLT_ALLOW, nullptr);
        if (m_taskbarCreatedMsg != 0)
            ChangeWindowMessageFilterEx(m_hwnd, m_taskbarCreatedMsg, MSGFLT_ALLOW, nullptr);

        // Event-driven clipboard listener (0.0% idle CPU)
        AddClipboardFormatListener(m_hwnd);

        // Track the real external foreground window continuously so clicking Tray Icon or Start Menu never overwrites it with Shell_TrayWnd!
        g_activeTrayInstance = this;
        HWND curFg = GetForegroundWindow();
        if (IsRealExternalTargetWindow(curFg)) m_lastExternalHwnd = curFg;
        m_fgHook = SetWinEventHook(
            EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND,
            nullptr, &TrayAndHotkey::ForegroundEventProc,
            0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);

        // Load app icon or crisp stock icon fallback
        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        m_icon = ExtractIconW(wc.hInstance, exePath, 0);
        if (!m_icon || reinterpret_cast<INT_PTR>(m_icon) == 1)
        {
            m_icon = LoadIconW(nullptr, IDI_APPLICATION);
        }

        AddTrayIcon();
        UpdateHotkey(hotkeyMods, hotkeyVk);
        UpdatePlainPasteHotkey(plainMods, plainVk);
        UpdateQueuePasteHotkey(queueMods, queueVk);
        // Low-frequency 15s maintenance timer for OTP/secret auto-expiry
        SetTimer(m_hwnd, TIMER_MAINTENANCE, 15000, nullptr);
        return true;
    }

    void TrayAndHotkey::Shutdown()
    {
        if (m_fgHook)
        {
            UnhookWinEvent(m_fgHook);
            m_fgHook = nullptr;
        }
        if (g_activeTrayInstance == this) g_activeTrayInstance = nullptr;

        if (m_hwnd)
        {
            KillTimer(m_hwnd, TIMER_MAINTENANCE);
            KillTimer(m_hwnd, TIMER_DELAYED_TRIM);
            UnregisterHotKey(m_hwnd, HOTKEY_ID);
            UnregisterHotKey(m_hwnd, HOTKEY_ID_PLAIN);
            UnregisterHotKey(m_hwnd, HOTKEY_ID_QUEUE);
            for (const auto& [hkId, _] : m_clipHotkeys)
                UnregisterHotKey(m_hwnd, hkId);
            m_clipHotkeys.clear();
            RemoveClipboardFormatListener(m_hwnd);
            RemoveTrayIcon();
            DestroyWindow(m_hwnd);
            m_hwnd = nullptr;
        }
    }

    void TrayAndHotkey::AddTrayIcon()
    {
        if (!m_hwnd) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = m_hwnd;
        nid.uID = 1;
        nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
        nid.uCallbackMessage = WM_TRAYICON;
        nid.hIcon = m_icon;
        wcscpy_s(nid.szTip, L"DittoFluent — Clipboard Manager");
        Shell_NotifyIconW(NIM_ADD, &nid);

        nid.uVersion = NOTIFYICON_VERSION_4;
        Shell_NotifyIconW(NIM_SETVERSION, &nid);
        m_trayAdded = true;
    }

    void TrayAndHotkey::RemoveTrayIcon()
    {
        if (!m_trayAdded || !m_hwnd) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = m_hwnd;
        nid.uID = 1;
        Shell_NotifyIconW(NIM_DELETE, &nid);
        m_trayAdded = false;
    }

    void TrayAndHotkey::UpdateTrayTooltip(bool paused)
    {
        if (!m_trayAdded || !m_hwnd) return;
        NOTIFYICONDATAW nid{};
        nid.cbSize = sizeof(nid);
        nid.hWnd = m_hwnd;
        nid.uID = 1;
        nid.uFlags = NIF_TIP | NIF_SHOWTIP;
        wcscpy_s(nid.szTip, paused
            ? L"DittoFluent — Capture Paused"
            : L"DittoFluent — Clipboard Manager");
        Shell_NotifyIconW(NIM_MODIFY, &nid);
    }

    bool TrayAndHotkey::UpdateHotkey(uint32_t mods, uint32_t vk)
    {
        if (!m_hwnd) return false;
        UnregisterHotKey(m_hwnd, HOTKEY_ID);
        if (vk == 0) return true;
        return RegisterHotKey(m_hwnd, HOTKEY_ID, mods | MOD_NOREPEAT, vk) != FALSE;
    }

    bool TrayAndHotkey::UpdatePlainPasteHotkey(uint32_t mods, uint32_t vk)
    {
        if (!m_hwnd) return false;
        UnregisterHotKey(m_hwnd, HOTKEY_ID_PLAIN);
        if (vk == 0) return true;
        return RegisterHotKey(m_hwnd, HOTKEY_ID_PLAIN, mods | MOD_NOREPEAT, vk) != FALSE;
    }

    bool TrayAndHotkey::UpdateQueuePasteHotkey(uint32_t mods, uint32_t vk)
    {
        if (!m_hwnd) return false;
        UnregisterHotKey(m_hwnd, HOTKEY_ID_QUEUE);
        if (vk == 0) return true;
        return RegisterHotKey(m_hwnd, HOTKEY_ID_QUEUE, mods | MOD_NOREPEAT, vk) != FALSE;
    }

    void TrayAndHotkey::SyncClipHotkeys(const std::vector<ClipHotkeyEntry>& entries)
    {
        if (!m_hwnd) return;
        for (const auto& [hkId, _] : m_clipHotkeys)
            UnregisterHotKey(m_hwnd, hkId);
        m_clipHotkeys.clear();

        int idx = 0;
        for (const auto& e : entries)
        {
            if (e.vk == 0 || idx >= HOTKEY_CLIP_MAX) continue;
            int id = HOTKEY_CLIP_BASE + idx;
            if (RegisterHotKey(m_hwnd, id, e.mods | MOD_NOREPEAT, e.vk))
            {
                m_clipHotkeys[id] = { e.clipId, e.isGroup };
                ++idx;
            }
        }
    }

    UINT TrayAndHotkey::ActivateExistingMessage()
    {
        static UINT s_msg = RegisterWindowMessageW(L"DittoFluent_ActivateExisting_v1");
        return s_msg;
    }

    bool TrayAndHotkey::IsCurrentProcessElevated()
    {
        HANDLE hTok = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hTok)) return false;
        TOKEN_ELEVATION elev{};
        DWORD len = sizeof(elev);
        bool isElev = false;
        if (GetTokenInformation(hTok, TokenElevation, &elev, sizeof(elev), &len))
            isElev = (elev.TokenIsElevated != 0);
        CloseHandle(hTok);
        return isElev;
    }

    bool TrayAndHotkey::IsWindowElevated(HWND hwnd)
    {
        if (!hwnd || !IsWindow(hwnd)) return false;
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (!pid) return false;
        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!hProc)
        {
            // Access denied on non-elevated caller strongly indicates target process is elevated
            return GetLastError() == ERROR_ACCESS_DENIED;
        }
        HANDLE hTok = nullptr;
        bool isElev = false;
        if (OpenProcessToken(hProc, TOKEN_QUERY, &hTok))
        {
            TOKEN_ELEVATION elev{};
            DWORD len = sizeof(elev);
            if (GetTokenInformation(hTok, TokenElevation, &elev, sizeof(elev), &len))
                isElev = (elev.TokenIsElevated != 0);
            CloseHandle(hTok);
        }
        else if (GetLastError() == ERROR_ACCESS_DENIED)
        {
            isElev = true;
        }
        CloseHandle(hProc);
        return isElev;
    }

    bool TrayAndHotkey::RelaunchElevated(bool showWindowAfter)
    {
        wchar_t exePath[MAX_PATH]{};
        if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) return false;
        std::wstring args = L"--wait-pid " + std::to_wstring(GetCurrentProcessId());
        if (!showWindowAfter) args += L" --minimized";
        HINSTANCE res = ShellExecuteW(nullptr, L"runas", exePath, args.c_str(), nullptr, SW_SHOWNORMAL);
        return reinterpret_cast<INT_PTR>(res) > 32;
    }

    void TrayAndHotkey::ScheduleDelayedTrim(UINT delayMs)
    {
        if (m_hwnd) SetTimer(m_hwnd, TIMER_DELAYED_TRIM, delayMs, nullptr);
    }

    bool TrayAndHotkey::IsRealExternalTargetWindow(HWND hwnd)
    {
        if (!hwnd || !IsWindow(hwnd) || !IsWindowVisible(hwnd)) return false;

        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (pid == 0 || pid == GetCurrentProcessId()) return false;

        wchar_t cls[128]{};
        if (GetClassNameW(hwnd, cls, 128) > 0)
        {
            std::wstring c(cls);
            // Never treat Windows Taskbar, System Tray, Start Menu, or Desktop wallpaper as a paste target!
            if (c == L"Shell_TrayWnd" ||
                c == L"Shell_SecondaryTrayWnd" ||
                c == L"NotifyIconOverflowWindow" ||
                c == L"TopLevelWindowForOverflowXamlIsland" ||
                c == L"TaskListThumbnailWnd" ||
                c == L"Progman" ||
                c == L"WorkerW" ||
                c == L"Windows.UI.Core.CoreWindow" ||
                c == L"XamlExplorerHostIslandWindow")
                return false;
        }
        return true;
    }

    void CALLBACK TrayAndHotkey::ForegroundEventProc(HWINEVENTHOOK, DWORD, HWND hwnd, LONG, LONG, DWORD, DWORD)
    {
        if (g_activeTrayInstance && IsRealExternalTargetWindow(hwnd))
        {
            g_activeTrayInstance->m_lastExternalHwnd = hwnd;
        }
    }

    void TrayAndHotkey::CaptureExternalForeground(HWND ownMainHwnd, HWND ownSettingsHwnd)
    {
        HWND fg = GetForegroundWindow();
        if (fg && fg != ownMainHwnd && fg != ownSettingsHwnd && fg != m_hwnd && IsRealExternalTargetWindow(fg))
        {
            m_lastExternalHwnd = fg;
        }
    }

    void TrayAndHotkey::TrimWorkingSet()
    {
        HeapCompact(GetProcessHeap(), 0);
        SetProcessWorkingSetSizeEx(
            GetCurrentProcess(),
            static_cast<SIZE_T>(-1),
            static_cast<SIZE_T>(-1),
            0);
    }

    void TrayAndHotkey::GetProcessMemoryMB(double& outWorkingSetMB, double& outPrivateMB)
    {
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc)))
        {
            outWorkingSetMB = static_cast<double>(pmc.WorkingSetSize) / (1024.0 * 1024.0);
            outPrivateMB = static_cast<double>(pmc.PrivateUsage) / (1024.0 * 1024.0);
        }
        else
        {
            outWorkingSetMB = 0.0;
            outPrivateMB = 0.0;
        }
    }

    void TrayAndHotkey::ShowTrayContextMenu()
    {
        HMENU menu = CreatePopupMenu();
        if (!menu) return;

        bool paused = m_callbacks.isCapturePaused ? m_callbacks.isCapturePaused() : false;
        AppendMenuW(menu, MF_STRING, IDM_TRAY_OPEN, L"Open DittoFluent");
        AppendMenuW(menu, MF_STRING | (paused ? MF_CHECKED : 0), IDM_TRAY_PAUSE,
            paused ? L"Resume Clipboard Capture" : L"Pause Clipboard Capture");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_TRAY_SETTINGS, L"Settings...");
        AppendMenuW(menu, MF_STRING, IDM_TRAY_TRIM, L"Trim Memory Now");
        AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(menu, MF_STRING, IDM_TRAY_QUIT, L"Quit DittoFluent");

        SetMenuDefaultItem(menu, IDM_TRAY_OPEN, FALSE);

        POINT pt{};
        GetCursorPos(&pt);
        SetForegroundWindow(m_hwnd);
        UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY, pt.x, pt.y, 0, m_hwnd, nullptr);
        PostMessageW(m_hwnd, WM_NULL, 0, 0);
        DestroyMenu(menu);

        switch (cmd)
        {
        case IDM_TRAY_OPEN:
            if (m_callbacks.onToggleWindow) m_callbacks.onToggleWindow();
            break;
        case IDM_TRAY_PAUSE:
            if (m_callbacks.onTogglePause) m_callbacks.onTogglePause();
            break;
        case IDM_TRAY_SETTINGS:
            if (m_callbacks.onOpenSettings) m_callbacks.onOpenSettings();
            break;
        case IDM_TRAY_TRIM:
            if (m_callbacks.onTrimMemory) m_callbacks.onTrimMemory();
            break;
        case IDM_TRAY_QUIT:
            if (m_callbacks.onQuit) m_callbacks.onQuit();
            break;
        default:
            break;
        }
    }

    LRESULT CALLBACK TrayAndHotkey::WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        TrayAndHotkey* self = nullptr;
        if (msg == WM_NCCREATE)
        {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            self = reinterpret_cast<TrayAndHotkey*>(cs->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
            self->m_hwnd = hwnd;
        }
        else
        {
            self = reinterpret_cast<TrayAndHotkey*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        }

        if (self) return self->HandleMessage(msg, wParam, lParam);
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    LRESULT TrayAndHotkey::HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (msg == m_taskbarCreatedMsg && m_taskbarCreatedMsg != 0)
        {
            AddTrayIcon();
            return 0;
        }
        if (msg == m_activateExistingMsg && m_activateExistingMsg != 0)
        {
            if (m_callbacks.onToggleWindow) m_callbacks.onToggleWindow();
            return 0;
        }

        switch (msg)
        {
        case WM_HOTKEY:
            if (wParam == HOTKEY_ID && m_callbacks.onToggleWindow)
            {
                m_callbacks.onToggleWindow();
            }
            else if (wParam == HOTKEY_ID_PLAIN && m_callbacks.onPlainTextPaste)
            {
                m_callbacks.onPlainTextPaste();
            }
            else if (wParam == HOTKEY_ID_QUEUE && m_callbacks.onQueuePaste)
            {
                m_callbacks.onQueuePaste();
            }
            else
            {
                auto it = m_clipHotkeys.find(static_cast<int>(wParam));
                if (it != m_clipHotkeys.end() && m_callbacks.onClipHotkey)
                {
                    m_callbacks.onClipHotkey(it->second.first, it->second.second);
                }
            }
            return 0;

        case WM_TIMER:
            if (wParam == TIMER_MAINTENANCE && m_callbacks.onPeriodicMaintenance)
            {
                m_callbacks.onPeriodicMaintenance();
            }
            else if (wParam == TIMER_DELAYED_TRIM)
            {
                KillTimer(m_hwnd, TIMER_DELAYED_TRIM);
                TrimWorkingSet();
            }
            return 0;

        case WM_CLIPBOARDUPDATE:
            if (m_callbacks.onClipboardUpdated)
            {
                m_callbacks.onClipboardUpdated();
            }
            return 0;

        case WM_TRAYICON:
            switch (LOWORD(lParam))
            {
            case WM_LBUTTONUP:
            case NIN_SELECT:
            case NIN_KEYSELECT:
                if (m_callbacks.onToggleWindow) m_callbacks.onToggleWindow();
                break;
            case WM_RBUTTONUP:
            case WM_CONTEXTMENU:
                if (m_callbacks.onShowTrayFlyout)
                {
                    POINT pt{};
                    GetCursorPos(&pt);
                    m_callbacks.onShowTrayFlyout(pt);
                }
                else
                {
                    ShowTrayContextMenu();
                }
                break;
            }
            return 0;
        }

        return DefWindowProcW(m_hwnd, msg, wParam, lParam);
    }
}
