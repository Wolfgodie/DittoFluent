#pragma once

#include "Models/ClipModels.h"
#include "Core/Database.h"
#include "Core/SettingsManager.h"
#include <atomic>
#include <functional>

namespace DittoFluent::Core
{
    class ClipboardMonitor
    {
    public:
        ClipboardMonitor(Database& db, SettingsManager& settings);

        // Called from WM_CLIPBOARDUPDATE handler (event-driven, 0% idle CPU)
        bool HandleClipboardUpdate(int64_t& outNewClipId);

        // Places clip onto Windows clipboard (with optional transform), optionally sends Ctrl+V to targetHwnd
        bool PasteClip(
            int64_t clipId,
            PasteTransform transform,
            HWND targetHwnd,
            bool sendCtrlV,
            bool* outTargetElevated = nullptr);

        // Strips formatting from current Windows clipboard and pastes plain text (classic Ditto Ctrl+Shift+V)
        bool PasteCurrentClipboardAsPlainText(HWND targetHwnd);

        // Pastes arbitrary joined text (for multi-select paste or OCR copy)
        bool PastePlainTextString(const std::wstring& text, HWND targetHwnd, bool sendCtrlV, bool* outTargetElevated = nullptr);

        static std::wstring TransformText(const std::wstring& input, PasteTransform transform);
        static std::wstring GetProcessExeNameForHwnd(HWND hwnd);

    private:
        bool ShouldIgnoreCurrentClipboard() const;
        std::wstring GetClipboardOwnerExeName() const;
        void ScheduleDelayedPaste(HWND targetHwnd, bool* outTargetElevated) const;
        static void ForceFocusTargetWindow(HWND target);
        static void SendPasteInput(bool useShiftInsert = false);

        Database& m_db;
        SettingsManager& m_settings;
        std::atomic<DWORD> m_ignoreSeqNumber{ 0 };
        std::atomic<bool> m_isSelfWriting{ false };
    };
}
