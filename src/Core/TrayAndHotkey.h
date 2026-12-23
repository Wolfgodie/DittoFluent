#pragma once

#include <windows.h>
#include <shellapi.h>
#include "Models/ClipModels.h"
#include <functional>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace DittoFluent::Core
{
    struct TrayCallbacks
    {
        std::function<void()> onToggleWindow;
        std::function<void()> onPlainTextPaste;
        std::function<void()> onQueuePaste;
        std::function<void(int64_t, bool)> onClipHotkey;
        std::function<void(POINT)> onShowTrayFlyout;
        std::function<void()> onOpenSettings;
        std::function<void()> onTogglePause;
        std::function<void()> onTrimMemory;
        std::function<void()> onQuit;
        std::function<void()> onClipboardUpdated;
        std::function<void()> onPeriodicMaintenance;
        std::function<bool()> isCapturePaused;
    };

    class TrayAndHotkey
    {
    public:
        TrayAndHotkey();
        ~TrayAndHotkey();

        bool Initialize(
            const TrayCallbacks& callbacks,
            uint32_t hotkeyMods, uint32_t hotkeyVk,
            uint32_t plainMods, uint32_t plainVk,
            uint32_t queueMods, uint32_t queueVk);
        void Shutdown();

        bool UpdateHotkey(uint32_t mods, uint32_t vk);
        bool UpdatePlainPasteHotkey(uint32_t mods, uint32_t vk);
        bool UpdateQueuePasteHotkey(uint32_t mods, uint32_t vk);
        void SyncClipHotkeys(const std::vector<ClipHotkeyEntry>& entries);
        void ScheduleDelayedTrim(UINT delayMs = 8000);
        void UpdateTrayTooltip(bool paused);

        HWND LastExternalForeground() const noexcept { return m_lastExternalHwnd; }
        void CaptureExternalForeground(HWND ownMainHwnd, HWND ownSettingsHwnd);
        static bool IsRealExternalTargetWindow(HWND hwnd);

        // Low-resource & elevation helpers
        static void TrimWorkingSet();
        static void GetProcessMemoryMB(double& outWorkingSetMB, double& outPrivateMB);
        static void EnableDarkModeMenus();
        static UINT ActivateExistingMessage();
        static bool IsCurrentProcessElevated();
        static bool IsWindowElevated(HWND hwnd);
        static bool RelaunchElevated(bool showWindowAfter = true);

    private:
        static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
        static void CALLBACK ForegroundEventProc(HWINEVENTHOOK, DWORD, HWND hwnd, LONG, LONG, DWORD, DWORD);
        LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
        void ShowTrayContextMenu();
        void AddTrayIcon();
        void RemoveTrayIcon();

        HWND m_hwnd = nullptr;
        HWND m_lastExternalHwnd = nullptr;
        HWINEVENTHOOK m_fgHook = nullptr;
        TrayCallbacks m_callbacks;
        UINT m_taskbarCreatedMsg = 0;
        UINT m_activateExistingMsg = 0;
        bool m_trayAdded = false;
        HICON m_icon = nullptr;
        std::unordered_map<int, std::pair<int64_t, bool>> m_clipHotkeys;
    };
}
