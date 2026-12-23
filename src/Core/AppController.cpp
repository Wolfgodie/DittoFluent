#include "pch.h"
#include "Core/AppController.h"

#include <chrono>
#include <sstream>
#include <unordered_map>

namespace DittoFluent::Core
{
    AppController& AppController::Instance()
    {
        static AppController s_instance;
        return s_instance;
    }

    AppController::AppController()
        : m_thumbnails(48, 8 * 1024 * 1024)
    {
    }

    AppController::~AppController()
    {
        Shutdown();
    }

    bool AppController::Initialize()
    {
        if (m_initialized) return true;

        m_settings.Load();

        // Start 2 lightweight COM-initialized background workers for WIC thumbnails & imports
        m_workerStop = false;
        for (int i = 0; i < 2; ++i)
        {
            m_workers.emplace_back([this]() {
                CoInitializeEx(nullptr, COINIT_MULTITHREADED);
                for (;;)
                {
                    std::function<void()> task;
                    {
                        std::unique_lock lock(m_workerMutex);
                        m_workerCv.wait(lock, [this]() { return m_workerStop || !m_workerQueue.empty(); });
                        if (m_workerStop && m_workerQueue.empty()) break;
                        task = std::move(m_workerQueue.front());
                        m_workerQueue.pop_front();
                    }
                    try
                    {
                        if (task) task();
                    }
                    catch (...) {}
                }
                CoUninitialize();
            });
        }

        if (!m_db.Open(m_settings.DatabasePath()))
            return false;

        m_clipboard = std::make_unique<ClipboardMonitor>(m_db, m_settings);
        m_updater = std::make_unique<UpdateManager>(m_settings.DataDirectory());

        ReloadIndex();

        TrayCallbacks cb;
        cb.onToggleWindow = [this]() {
            if (onToggleMainWindow) onToggleMainWindow();
        };
        cb.onPlainTextPaste = [this]() {
            PastePlainTextGlobal();
        };
        cb.onQueuePaste = [this]() {
            PasteNextFromQueue();
        };
        cb.onShowTrayFlyout = [this](POINT pt) {
            if (onShowTrayFlyout) onShowTrayFlyout(pt);
        };
        cb.onOpenSettings = [this]() {
            if (onOpenSettingsWindow) onOpenSettingsWindow();
        };
        cb.onTogglePause = [this]() {
            auto& s = m_settings.Settings();
            s.capturePaused = !s.capturePaused;
            m_tray.UpdateTrayTooltip(s.capturePaused);
            NotifySettingsChanged();
        };
        cb.onTrimMemory = [this]() {
            ReclaimIdleMemory();
        };
        cb.onQuit = [this]() {
            if (onRequestQuit) onRequestQuit();
        };
        cb.onClipboardUpdated = [this]() {
            int64_t newId = -1;
            if (m_clipboard && m_clipboard->HandleClipboardUpdate(newId))
            {
                if (m_queueMode && newId > 0)
                {
                    EnqueueClip(newId);
                }
                ReloadIndex();
                if (onClipsChanged) onClipsChanged();
            }
        };
        cb.onPeriodicMaintenance = [this]() {
            if (m_db.DeleteExpiredEphemeralClips() > 0)
            {
                ReloadIndex();
                if (onClipsChanged) onClipsChanged();
            }
            CheckUpdatesIfDue();
        };
        cb.isCapturePaused = [this]() {
            return m_settings.Settings().capturePaused;
        };

        m_tray.Initialize(
            cb,
            m_settings.Settings().hotkeyModifiers,
            m_settings.Settings().hotkeyVk,
            m_settings.Settings().plainPasteModifiers,
            m_settings.Settings().plainPasteVk,
            m_settings.Settings().queuePasteModifiers,
            m_settings.Settings().queuePasteVk);
        m_initialized = true;
        return true;
    }

    void AppController::Shutdown()
    {
        if (!m_initialized) return;
        m_initialized = false;
        m_settings.Save();
        m_tray.Shutdown();
        if (m_updater) m_updater->CancelDownload();

        {
            std::lock_guard lock(m_workerMutex);
            m_workerStop = true;
            m_workerQueue.clear();
        }
        m_workerCv.notify_all();
        for (auto& t : m_workers)
        {
            if (t.joinable()) t.join();
        }
        m_workers.clear();

        m_thumbnails.Clear();
        m_db.Close();
    }

    void AppController::PostBackgroundWork(std::function<void()> task)
    {
        if (!m_initialized || !task) return;
        {
            std::lock_guard lock(m_workerMutex);
            if (m_workerStop) return;
            // Cap pending queue to prevent backlog on rapid scroll
            if (m_workerQueue.size() > 64)
                m_workerQueue.pop_front();
            m_workerQueue.push_back(std::move(task));
        }
        m_workerCv.notify_one();
    }

    void AppController::ClearPendingBackgroundWork()
    {
        std::lock_guard lock(m_workerMutex);
        m_workerQueue.clear();
    }

    void AppController::ReloadIndex()
    {
        auto fresh = m_db.LoadAllMetadata();
        std::lock_guard lock(m_indexMutex);
        m_index = std::move(fresh);
    }

    std::vector<ClipMeta> AppController::QueryClips(
        const std::wstring& searchQuery,
        FilterMode filter,
        int64_t activeGroupId,
        double& outSearchMicros)
    {
        auto t0 = std::chrono::steady_clock::now();

        // Split query into lowercase space-separated tokens + query SQLite FTS5 for full-body matches!
        std::vector<std::wstring> tokens;
        std::unordered_map<int64_t, std::wstring> ftsSnippets;
        if (!searchQuery.empty())
        {
            auto low = Database::ToLowerFast(searchQuery);
            std::wstringstream ss(low);
            std::wstring tok;
            while (ss >> tok)
            {
                if (!tok.empty()) tokens.push_back(std::move(tok));
            }
            auto ftsHits = m_db.SearchFullTextFts(searchQuery, 250);
            for (auto& [id, snip] : ftsHits)
                ftsSnippets[id] = std::move(snip);
        }

        std::vector<ClipMeta> result;
        {
            std::lock_guard lock(m_indexMutex);
            result.reserve((std::min)(m_index.size(), size_t{ 256 }));

            for (const auto& item : m_index)
            {
                // Group scoping: when not searching, scope to activeGroupId; when searching, search everywhere!
                if (tokens.empty())
                {
                    if (filter == FilterMode::Groups)
                    {
                        if (!item.isGroup) continue;
                    }
                    else if (activeGroupId >= 0)
                    {
                        if (item.parentId != activeGroupId) continue;
                    }
                    else
                    {
                        if (item.isGroup && filter != FilterMode::All) continue;
                    }
                }
                else
                {
                    if (item.isGroup && filter != FilterMode::Groups) continue;
                }

                // Category filter
                switch (filter)
                {
                case FilterMode::Pinned:
                    if (!item.isPinned) continue;
                    break;
                case FilterMode::Text:
                    if (item.isGroup || item.kind == ClipKind::Image || item.kind == ClipKind::Files) continue;
                    break;
                case FilterMode::Images:
                    if (item.kind != ClipKind::Image) continue;
                    break;
                case FilterMode::Links:
                    if (item.kind != ClipKind::Link) continue;
                    break;
                case FilterMode::Files:
                    if (item.kind != ClipKind::Files) continue;
                    break;
                case FilterMode::Groups:
                    if (!item.isGroup) continue;
                    break;
                case FilterMode::All:
                default:
                    if (item.isGroup && activeGroupId < 0) continue;
                    break;
                }

                // Sub-millisecond multi-token substring match OR full-body FTS5 match!
                if (!tokens.empty())
                {
                    bool titleMatch = true;
                    for (const auto& t : tokens)
                    {
                        if (item.searchLower.find(t) == std::wstring::npos)
                        {
                            titleMatch = false;
                            break;
                        }
                    }
                    auto ftsIt = ftsSnippets.find(item.id);
                    if (!titleMatch && ftsIt == ftsSnippets.end()) continue;

                    ClipMeta copy = item;
                    if (ftsIt != ftsSnippets.end() && !ftsIt->second.empty())
                        copy.matchSnippet = ftsIt->second;
                    result.push_back(std::move(copy));
                    continue;
                }

                result.push_back(item);
            }
        }

        auto t1 = std::chrono::steady_clock::now();
        outSearchMicros = std::chrono::duration<double, std::micro>(t1 - t0).count();
        m_lastSearchMicros = outSearchMicros;
        return result;
    }

    std::optional<ClipMeta> AppController::FindMetaById(int64_t clipId) const
    {
        std::lock_guard lock(m_indexMutex);
        for (const auto& m : m_index)
        {
            if (m.id == clipId) return m;
        }
        return std::nullopt;
    }

    std::vector<GroupInfo> AppController::GetGroups()
    {
        return m_db.LoadGroups();
    }

    std::vector<LargestClipInfo> AppController::GetLargestClips(int limit)
    {
        return m_db.GetLargestClips(limit);
    }

    bool AppController::PasteClip(int64_t clipId, PasteTransform transform, bool sendCtrlV)
    {
        if (!m_clipboard) return false;
        return m_clipboard->PasteClip(clipId, transform, m_tray.LastExternalForeground(), sendCtrlV);
    }

    bool AppController::PasteMultipleClips(const std::vector<int64_t>& clipIds, const std::wstring& separator, bool sendCtrlV)
    {
        if (!m_clipboard || clipIds.empty()) return false;
        std::wstring joined;
        for (size_t i = 0; i < clipIds.size(); ++i)
        {
            auto txt = m_db.GetClipPlainText(clipIds[i]);
            if (txt.empty()) continue;
            if (!joined.empty()) joined += separator;
            joined += txt;
        }
        return m_clipboard->PastePlainTextString(joined, m_tray.LastExternalForeground(), sendCtrlV);
    }

    bool AppController::PastePlainTextGlobal()
    {
        if (!m_clipboard) return false;
        return m_clipboard->PasteCurrentClipboardAsPlainText(GetForegroundWindow());
    }

    bool AppController::CopyPlainTextToClipboard(const std::wstring& text)
    {
        if (!m_clipboard) return false;
        return m_clipboard->PastePlainTextString(text, nullptr, false);
    }

    void AppController::SetQueueMode(bool enabled)
    {
        m_queueMode = enabled;
        if (onQueueChanged) onQueueChanged();
    }

    void AppController::EnqueueClip(int64_t clipId)
    {
        {
            std::lock_guard lock(m_queueMutex);
            m_pasteQueue.push_back(clipId);
        }
        if (onQueueChanged) onQueueChanged();
    }

    void AppController::ClearQueue()
    {
        {
            std::lock_guard lock(m_queueMutex);
            m_pasteQueue.clear();
        }
        if (onQueueChanged) onQueueChanged();
    }

    int AppController::QueueCount() const
    {
        std::lock_guard lock(m_queueMutex);
        return static_cast<int>(m_pasteQueue.size());
    }

    std::wstring AppController::PeekQueueTitle() const
    {
        int64_t frontId = -1;
        {
            std::lock_guard lock(m_queueMutex);
            if (m_pasteQueue.empty()) return {};
            frontId = m_pasteQueue.front();
        }
        if (auto m = FindMetaById(frontId)) return m->title;
        return {};
    }

    bool AppController::PasteNextFromQueue()
    {
        int64_t nextId = -1;
        {
            std::lock_guard lock(m_queueMutex);
            if (m_pasteQueue.empty()) return false;
            nextId = m_pasteQueue.front();
            m_pasteQueue.pop_front();
        }
        if (onQueueChanged) onQueueChanged();
        if (!m_clipboard) return false;
        return m_clipboard->PasteClip(nextId, PasteTransform::Default, GetForegroundWindow(), true);
    }

    bool AppController::TogglePin(int64_t clipId)
    {
        bool currentlyPinned = false;
        {
            std::lock_guard lock(m_indexMutex);
            for (const auto& m : m_index)
            {
                if (m.id == clipId) { currentlyPinned = m.isPinned; break; }
            }
        }
        if (m_db.SetPinned(clipId, !currentlyPinned))
        {
            ReloadIndex();
            if (onClipsChanged) onClipsChanged();
            return true;
        }
        return false;
    }

    bool AppController::DeleteClip(int64_t clipId)
    {
        if (m_db.DeleteClip(clipId))
        {
            ReloadIndex();
            if (onClipsChanged) onClipsChanged();
            return true;
        }
        return false;
    }

    bool AppController::UpdateClip(int64_t clipId, const std::wstring& title, const std::wstring& fullText, const std::wstring& quickPaste)
    {
        if (m_db.UpdateClipText(clipId, title, fullText, quickPaste))
        {
            ReloadIndex();
            if (onClipsChanged) onClipsChanged();
            return true;
        }
        return false;
    }

    int64_t AppController::CreateGroup(const std::wstring& name, int64_t parentId)
    {
        int64_t id = m_db.CreateGroup(name, parentId);
        if (id > 0)
        {
            ReloadIndex();
            if (onClipsChanged) onClipsChanged();
        }
        return id;
    }

    bool AppController::MoveClipToGroup(int64_t clipId, int64_t groupId)
    {
        if (m_db.MoveClipToGroup(clipId, groupId))
        {
            ReloadIndex();
            if (onClipsChanged) onClipsChanged();
            return true;
        }
        return false;
    }

    PerfStats AppController::GetPerfStats() const
    {
        PerfStats st;
        TrayAndHotkey::GetProcessMemoryMB(st.workingSetMB, st.privateBytesMB);
        st.databaseSizeMB = m_db.GetDatabaseSizeMB();
        st.cachedThumbnails = m_thumbnails.Count();
        st.lastSearchMicros = m_lastSearchMicros;
        st.capturePaused = m_settings.Settings().capturePaused;

        std::lock_guard lock(m_indexMutex);
        for (const auto& m : m_index)
        {
            if (!m.isGroup)
            {
                st.totalClips++;
                if (m.isPinned) st.pinnedClips++;
            }
        }
        return st;
    }

    void AppController::ReclaimIdleMemory()
    {
        m_thumbnails.Clear();
        m_db.ShrinkMemory();
        TrayAndHotkey::TrimWorkingSet();
        m_tray.ScheduleDelayedTrim(8000);
    }

    ImportStats AppController::ImportClassicDitto()
    {
        HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        auto path = m_settings.Settings().dittoSourceDbPath;
        if (path.empty()) path = m_settings.DetectClassicDittoDbPath();
        auto stats = m_db.ImportFromClassicDitto(path, m_settings.Settings().storePngOnlyForImages);
        m_settings.Settings().hasOfferedDittoImport = true;
        m_settings.Save();
        ReloadIndex();
        if (SUCCEEDED(hrCom)) CoUninitialize();
        if (onClipsChanged) onClipsChanged();
        return stats;
    }

    bool AppController::VacuumDatabase()
    {
        bool ok = m_db.VacuumAndOptimize();
        m_db.ShrinkMemory();
        return ok;
    }

    int AppController::PurgeNonPinned()
    {
        int n = m_db.DeleteNonPinnedClips();
        m_db.VacuumAndOptimize();
        ReloadIndex();
        if (onClipsChanged) onClipsChanged();
        return n;
    }

    void AppController::CheckUpdatesIfDue()
    {
        if (!m_updater) return;
        auto& s = m_settings.Settings();
        if (!m_updater->IsUpdateDue(s.updateFrequency, s.lastUpdateCheckEpoch)) return;

        // Stamp immediately so concurrent 15s ticks don't double-check
        using namespace std::chrono;
        s.lastUpdateCheckEpoch = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
        m_settings.Save();

        m_updater->CheckForUpdatesAsync([this](UpdateReleaseInfo info) {
            if (info.checkSucceeded && info.updateAvailable && onUpdateAvailableBanner)
            {
                onUpdateAvailableBanner(info);
            }
        });
    }

    void AppController::TriggerManualUpdateCheck(std::function<void(UpdateReleaseInfo)> cb)
    {
        if (!m_updater) return;
        m_updater->CheckForUpdatesAsync([this, cb = std::move(cb)](UpdateReleaseInfo info) {
            using namespace std::chrono;
            m_settings.Settings().lastUpdateCheckEpoch = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
            m_settings.Save();
            if (cb) cb(info);
        });
    }

    void AppController::NotifySettingsChanged()
    {
        m_settings.Save();
        if (onSettingsChanged) onSettingsChanged();
    }
}
