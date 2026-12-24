#pragma once

#include "Models/ClipModels.h"
#include "Core/Database.h"
#include "Core/SettingsManager.h"
#include "Core/ClipboardMonitor.h"
#include "Core/ImageUtils.h"
#include "Core/TrayAndHotkey.h"
#include "Core/UpdateManager.h"
#include "Core/CloudSync.h"
#include "Core/LocalAiManager.h"
#include "Core/SmartTools.h"

#include <condition_variable>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace DittoFluent::Core
{
    class AppController
    {
    public:
        static AppController& Instance();

        bool Initialize();
        void Shutdown();

        SettingsManager& SettingsMgr() noexcept { return m_settings; }
        AppSettings& Settings() noexcept { return m_settings.Settings(); }
        Database& Db() noexcept { return m_db; }
        ClipboardMonitor& Clipboard() noexcept { return *m_clipboard; }
        ThumbnailCache& Thumbnails() noexcept { return m_thumbnails; }
        TrayAndHotkey& Tray() noexcept { return m_tray; }
        UpdateManager& Updater() noexcept { return *m_updater; }
        LocalAiManager& Ai() noexcept { return *m_ai; }

        // Background scheduled update check (honors user frequency)
        void CheckUpdatesIfDue();
        void TriggerManualUpdateCheck(std::function<void(UpdateReleaseInfo)> cb = nullptr);

        // Fast in-memory metadata & sub-millisecond search (with Regex, app: & date filters)
        void ReloadIndex();
        void SyncClipHotkeys();
        std::vector<ClipMeta> QueryClips(
            const std::wstring& searchQuery,
            FilterMode filter,
            int64_t activeGroupId,
            double& outSearchMicros,
            const SearchOptions& opts = {});

        std::optional<ClipMeta> FindMetaById(int64_t clipId) const;
        std::vector<GroupInfo> GetGroups();
        std::vector<LargestClipInfo> GetLargestClips(int limit = 25);

        // Bounded, COM-initialized background WIC worker queue (prevents thread spikes & COM errors)
        void PostBackgroundWork(std::function<void()> task);
        void ClearPendingBackgroundWork();

        // Operations
        HWND ResolvePasteTargetWindow() const;
        bool PasteClip(int64_t clipId, PasteTransform transform, bool sendCtrlV);
        bool PasteMultipleClips(const std::vector<int64_t>& clipIds, const std::wstring& separator, bool sendCtrlV);
        bool PasteMultipleClipsMode(const std::vector<int64_t>& clipIds, const std::wstring& joinMode, const std::wstring& customSep, bool sendCtrlV);
        bool PasteWithCustomTransform(int64_t clipId, const CustomTransformRule& rule, bool sendCtrlV);
        bool PastePlainTextGlobal();
        bool CopyPlainTextToClipboard(const std::wstring& text);
        bool PastePlainTextDirectly(const std::wstring& text, bool sendCtrlV);
        bool CopyImagePngToClipboard(const std::vector<uint8_t>& pngBytes);
        bool UpdateClipImagePng(int64_t clipId, const std::vector<uint8_t>& pngBytes, int width, int height);

        // Sequential Paste Queue (Copy Stack / FIFO)
        bool IsQueueMode() const noexcept { return m_queueMode; }
        void SetQueueMode(bool enabled);
        void EnqueueClip(int64_t clipId);
        void ClearQueue();
        int QueueCount() const;
        std::wstring PeekQueueTitle() const;
        std::vector<std::pair<int64_t, std::wstring>> GetQueueSnapshot() const;
        bool MoveQueueItem(size_t fromIdx, size_t toIdx);
        bool RemoveQueueItem(size_t idx);
        bool PasteNextFromQueue();
        bool TogglePin(int64_t clipId);
        bool ToggleLock(int64_t clipId);
        bool ToggleBurnAfterPaste(int64_t clipId);
        bool SetClipColorTag(int64_t clipId, const std::wstring& colorTag);
        bool ReorderPinnedClip(int64_t draggedId, int64_t targetId);
        int64_t CreateSnippet(const std::wstring& title, const std::wstring& body, const std::wstring& alias, const std::wstring& colorTag = L"");
        bool DeleteClip(int64_t clipId);
        bool UndoLastDelete();
        bool CanUndoDelete() const;
        bool UpdateClip(int64_t clipId, const std::wstring& title, const std::wstring& fullText, const std::wstring& quickPaste);
        bool SetClipHotkey(int64_t clipId, uint32_t mods, uint32_t vk);
        int64_t CreateGroup(const std::wstring& name, int64_t parentId = -1);
        bool MoveClipToGroup(int64_t clipId, int64_t groupId);

        // Custom Transform Pipelines
        std::vector<CustomTransformRule> GetCustomTransforms() const;
        void SaveCustomTransforms(const std::vector<CustomTransformRule>& rules);

        // Enhanced Native OCR (respects language & preprocessing settings, optionally indexes into FTS5)
        std::wstring ExtractClipOcrText(int64_t clipId);
        void QueueBackgroundAutoOcrIfEligible(int64_t clipId);
        void RecordRecentSymbol(const std::wstring& symbol);

        // Rolling Automatic Backups & Cloud Folder Sync
        void TriggerRollingBackupAsync();
        std::vector<std::wstring> ListRollingBackups() const;
        bool RestoreFromRollingBackup(const std::wstring& backupDbPath, std::wstring& outError);
        CloudSyncResult RunCloudSyncNow();
        void TriggerCloudSyncAsync(std::function<void(CloudSyncResult)> cb = nullptr);

        // Portable & DPAPI-encrypted Backup/Restore
        bool ExportBackup(const std::wstring& filePath, bool encryptDpapi, int& outCount, std::wstring& outError);
        bool ImportBackup(const std::wstring& filePath, int& outImported, int& outSkipped, std::wstring& outError);

        // Elevated paste mode (paste into Administrator windows like Windows Clipboard)
        bool IsRunningElevated() const;
        bool RequestRestartElevated(bool showWindowAfter = true);

        // Maintenance & Stats
        PerfStats GetPerfStats() const;
        void ReclaimIdleMemory();
        void TouchActivity();
        void AutoOptimizeIfIdle();
        ImportStats ImportClassicDitto();
        bool VacuumDatabase();
        int PurgeNonPinned();

        // UI notifications
        std::function<void()> onClipsChanged;
        std::function<void()> onSettingsChanged;
        std::function<void()> onQueueChanged;
        std::function<void()> onToggleMainWindow;
        std::function<void(POINT)> onShowTrayFlyout;
        std::function<void()> onOpenSettingsWindow;
        std::function<void()> onOpenAboutUpdates;
        std::function<void(UpdateReleaseInfo)> onUpdateAvailableBanner;
        std::function<void(int64_t, std::wstring)> onOpenGroupFromHotkey;
        std::function<void()> onPasteElevatedHint;
        std::function<void(std::wstring)> onClipDeletedForUndo;
        std::function<void()> onRequestQuit;

        void NotifySettingsChanged();

    private:
        AppController();
        ~AppController();

        SettingsManager m_settings;
        Database m_db;
        std::unique_ptr<ClipboardMonitor> m_clipboard;
        std::unique_ptr<UpdateManager> m_updater;
        std::unique_ptr<LocalAiManager> m_ai;
        ThumbnailCache m_thumbnails;
        TrayAndHotkey m_tray;

        mutable std::mutex m_indexMutex;
        std::vector<ClipMeta> m_index;
        double m_lastSearchMicros = 0.0;
        bool m_initialized = false;

        // Cleanly managed COM worker pool for WIC thumbnails & imports
        std::mutex m_workerMutex;
        std::condition_variable m_workerCv;
        std::deque<std::function<void()>> m_workerQueue;
        std::vector<std::thread> m_workers;
        bool m_workerStop = false;

        // Sequential Paste Queue (FIFO)
        mutable std::mutex m_queueMutex;
        std::deque<int64_t> m_pasteQueue;
        bool m_queueMode = false;

        // Undo Delete stack (bounded to 15 clips)
        mutable std::mutex m_undoMutex;
        std::deque<DeletedClipBackup> m_undoStack;

        // Automatic idle self-optimization timestamps (epoch seconds)
        std::atomic<int64_t> m_lastActivityEpoch{ 0 };
        std::atomic<int64_t> m_lastAutoTrimEpoch{ 0 };
        std::atomic<int64_t> m_lastDbOptimizeEpoch{ 0 };
        std::atomic<int64_t> m_lastCloudSyncEpoch{ 0 };
        std::atomic<bool> m_cloudSyncRunning{ false };
    };
}
