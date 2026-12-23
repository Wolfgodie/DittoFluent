#pragma once

#include <windows.h>
#include <shellapi.h>
#include <functional>
#include <cstdint>

namespace DittoFluent::Core
{
    struct TrayCallbacks
    {
        std::function<void()> onToggleWindow;
        std::function<void()> onPlainTextPaste;
        std::function<void()> onQueuePaste;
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
        void ScheduleDelayedTrim(UINT delayMs = 8000);
        void UpdateTrayTooltip(bool paused);

        HWND LastExternalForeground() const noexcept { return m_lastExternalHwnd; }
        void CaptureExternalForeground(HWND ownMainHwnd, HWND ownSettingsHwnd);

        // Low-resource helpers
        static void TrimWorkingSet();
        static void GetProcessMemoryMB(double& outWorkingSetMB, double& outPrivateMB);
        static void EnableDarkModeMenus();

    private:
        static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
        LRESULT HandleMessage(UINT msg, WPARAM wParam, LPARAM lParam);
        void ShowTrayContextMenu();
        void AddTrayIcon();
        void RemoveTrayIcon();

        HWND m_hwnd = nullptr;
        HWND m_lastExternalHwnd = nullptr;
        TrayCallbacks m_callbacks;
        UINT m_taskbarCreatedMsg = 0;
        bool m_trayAdded = false;
        HICON m_icon = nullptr;
    };
}
