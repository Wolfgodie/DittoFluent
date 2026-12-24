#include "pch.h"
#include "Core/AppController.h"
#include "Core/OcrAndSyntax.h"
#include "Core/TextTransforms.h"

#include <chrono>
#include <regex>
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
        : m_thumbnails(20, 3 * 1024 * 1024)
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
        m_ai = std::make_unique<LocalAiManager>(m_db, m_settings);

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
        cb.onClipHotkey = [this](int64_t clipId, bool isGroup) {
            if (isGroup)
            {
                std::wstring gName;
                if (auto m = FindMetaById(clipId)) gName = m->title;
                if (onOpenGroupFromHotkey) onOpenGroupFromHotkey(clipId, gName);
            }
            else if (m_clipboard)
            {
                bool elevated = false;
                m_clipboard->PasteClip(clipId, PasteTransform::Default, ResolvePasteTargetWindow(), true, &elevated);
                if (elevated && onPasteElevatedHint) onPasteElevatedHint();
            }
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
                if (newId > 0)
                {
                    if (m_settings.Settings().enableAutoOcrIndex)
                        QueueBackgroundAutoOcrIfEligible(newId);
                    if (m_settings.Settings().enableOfflineAi && m_settings.Settings().enableSemanticSearch)
                    {
                        PostBackgroundWork([this, newId]() {
                            if (auto m = FindMetaById(newId); m && !m->isGroup && m->kind != ClipKind::Image)
                            {
                                auto txt = m_db.GetClipPlainText(newId);
                                if (!txt.empty() && m_ai) m_ai->IndexClipEmbeddingIfAllowed(*m, txt);
                            }
                        });
                    }
                }
                if (m_settings.Settings().enableCloudSync)
                    TriggerCloudSyncAsync();
            }
        };
        cb.onPeriodicMaintenance = [this]() {
            if (m_db.DeleteExpiredEphemeralClips() > 0)
            {
                ReloadIndex();
                if (onClipsChanged) onClipsChanged();
            }
            AutoOptimizeIfIdle();
            CheckUpdatesIfDue();
            if (m_settings.Settings().enableCloudSync)
            {
                using namespace std::chrono;
                int64_t now = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
                if (now - m_lastCloudSyncEpoch.load(std::memory_order_relaxed) >= 90)
                    TriggerCloudSyncAsync();
            }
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
        SyncClipHotkeys();
        m_initialized = true;
        if (m_settings.Settings().enableAutoBackups)
            TriggerRollingBackupAsync();
        if (m_settings.Settings().enableCloudSync)
            TriggerCloudSyncAsync();
        return true;
    }

    void AppController::Shutdown()
    {
        if (!m_initialized) return;
        m_initialized = false;
        m_settings.Save();
        m_tray.Shutdown();
        // Preserve paused downloads cleanly across app restarts (only stop worker threads, don't delete .part)
        if (m_ai)
            m_ai->ShutdownWorker();
        if (m_updater)
        {
            auto st = m_updater->GetProgress().state;
            if (st == UpdateDownloadState::Downloading) m_updater->PauseDownload();
        }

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

    void AppController::SyncClipHotkeys()
    {
        std::vector<ClipHotkeyEntry> entries;
        {
            std::lock_guard lock(m_indexMutex);
            for (const auto& m : m_index)
            {
                if (m.hotkeyVk != 0)
                    entries.push_back({ m.id, m.isGroup, m.hotkeyMods, m.hotkeyVk });
            }
        }
        m_tray.SyncClipHotkeys(entries);
    }

    std::vector<ClipMeta> AppController::QueryClips(
        const std::wstring& searchQuery,
        FilterMode filter,
        int64_t activeGroupId,
        double& outSearchMicros,
        const SearchOptions& opts)
    {
        auto t0 = std::chrono::steady_clock::now();

        // Parse inline smart operators: app:<name>, tag:<color>, date:today/7d/30d
        std::wstring effectiveAppFilter = Database::ToLowerFast(opts.appFilter);
        std::wstring effectiveTagFilter = Database::ToLowerFast(opts.colorTagFilter);
        int effectiveDateDays = opts.dateFilterDays;
        std::vector<std::wstring> tokens;
        std::wstring cleanQueryForFts;

        if (!searchQuery.empty() && !opts.regexMode)
        {
            auto low = Database::ToLowerFast(searchQuery);
            std::wstringstream ss(low);
            std::wstring tok;
            while (ss >> tok)
            {
                if (tok.rfind(L"app:", 0) == 0 && tok.size() > 4)
                {
                    effectiveAppFilter = tok.substr(4);
                }
                else if (tok.rfind(L"tag:", 0) == 0 && tok.size() > 4)
                {
                    effectiveTagFilter = tok.substr(4);
                }
                else if (tok == L"date:today")
                {
                    effectiveDateDays = 1;
                }
                else if (tok == L"date:7d" || tok == L"date:week")
                {
                    effectiveDateDays = 7;
                }
                else if (tok == L"date:30d" || tok == L"date:month")
                {
                    effectiveDateDays = 30;
                }
                else if (!tok.empty())
                {
                    tokens.push_back(tok);
                    if (!cleanQueryForFts.empty()) cleanQueryForFts += L" ";
                    cleanQueryForFts += tok;
                }
            }
        }

        // Optional regex compilation (safe against invalid patterns while typing)
        bool hasValidRegex = false;
        std::wregex re;
        if (opts.regexMode && !searchQuery.empty())
        {
            try
            {
                re = std::wregex(searchQuery, std::regex_constants::icase | std::regex_constants::ECMAScript);
                hasValidRegex = true;
            }
            catch (...) { hasValidRegex = false; }
        }

        std::unordered_map<int64_t, std::wstring> ftsSnippets;
        std::unordered_map<int64_t, float> semanticScores;
        if (opts.semanticMode && !searchQuery.empty() && m_ai)
        {
            auto semHits = m_ai->SearchSemantic(searchQuery, 120);
            for (const auto& [id, score] : semHits)
                semanticScores[id] = score;
        }
        else if (!cleanQueryForFts.empty())
        {
            auto ftsHits = m_db.SearchFullTextFts(cleanQueryForFts, 250);
            for (auto& [id, snip] : ftsHits)
                ftsSnippets[id] = std::move(snip);
        }

        int64_t minCreatedEpoch = 0;
        if (effectiveDateDays > 0)
        {
            using namespace std::chrono;
            int64_t now = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
            minCreatedEpoch = now - static_cast<int64_t>(effectiveDateDays) * 86400LL;
        }

        bool isSearching = !tokens.empty() || (opts.regexMode && !searchQuery.empty()) ||
            !effectiveAppFilter.empty() || !effectiveTagFilter.empty() || effectiveDateDays > 0;

        std::vector<ClipMeta> result;
        {
            std::lock_guard lock(m_indexMutex);
            result.reserve(std::min<size_t>(m_index.size(), 256));

            for (const auto& item : m_index)
            {
                if (!isSearching)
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
                case FilterMode::Snippets:
                    if (item.isGroup) continue;
                    if (item.quickPasteText.empty() && !TextTransforms::HasSnippetVariables(item.title)) continue;
                    break;
                case FilterMode::All:
                default:
                    if (item.isGroup && activeGroupId < 0) continue;
                    break;
                }

                // Color tag filter (from tag pill or inline tag:<color>)
                if (!effectiveTagFilter.empty())
                {
                    if (Database::ToLowerFast(item.colorTag) != effectiveTagFilter) continue;
                }

                // Date filter
                if (minCreatedEpoch > 0 && item.createdEpoch < minCreatedEpoch)
                    continue;

                // Source app filter (matches either raw exe or friendly app name)
                if (!effectiveAppFilter.empty())
                {
                    auto appLow = Database::ToLowerFast(item.sourceApp + L" " + TextTransforms::FriendlyAppName(item.sourceApp));
                    if (appLow.find(effectiveAppFilter) == std::wstring::npos) continue;
                }

                // Regex search mode
                if (opts.regexMode && !searchQuery.empty())
                {
                    if (!hasValidRegex) continue;
                    if (!std::regex_search(item.title, re) && !std::regex_search(item.quickPasteText, re))
                        continue;
                    result.push_back(item);
                    continue;
                }

                // Offline Semantic Search mode
                if (opts.semanticMode && !searchQuery.empty())
                {
                    auto semIt = semanticScores.find(item.id);
                    if (semIt == semanticScores.end()) continue;
                    ClipMeta copy = item;
                    int pct = static_cast<int>(std::clamp(semIt->second * 100.0f, 1.0f, 99.0f));
                    copy.matchSnippet = L"Semantic match · " + std::to_wstring(pct) + L"%";
                    result.push_back(std::move(copy));
                    continue;
                }

                // Sub-millisecond multi-token substring match OR full-body FTS5 match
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

        if (opts.semanticMode && !semanticScores.empty() && result.size() > 1)
        {
            std::stable_sort(result.begin(), result.end(), [&](const ClipMeta& a, const ClipMeta& b) {
                float sa = semanticScores.count(a.id) ? semanticScores[a.id] : 0.0f;
                float sb = semanticScores.count(b.id) ? semanticScores[b.id] : 0.0f;
                return sa > sb;
            });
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

    HWND AppController::ResolvePasteTargetWindow() const
    {
        HWND fg = GetForegroundWindow();
        if (TrayAndHotkey::IsRealExternalTargetWindow(fg))
            return fg;
        HWND last = m_tray.LastExternalForeground();
        if (TrayAndHotkey::IsRealExternalTargetWindow(last))
            return last;
        return nullptr;
    }

    bool AppController::PasteClip(int64_t clipId, PasteTransform transform, bool sendCtrlV)
    {
        if (!m_clipboard) return false;
        auto meta = FindMetaById(clipId);
        bool shouldBurn = (meta && meta->burnAfterPaste && !meta->isLocked);
        bool elevated = false;
        bool ok = m_clipboard->PasteClip(clipId, transform, ResolvePasteTargetWindow(), sendCtrlV, &elevated);
        if (elevated && onPasteElevatedHint) onPasteElevatedHint();
        if (ok && shouldBurn)
        {
            if (m_db.DeleteClip(clipId, false))
            {
                ReloadIndex();
                SyncClipHotkeys();
                if (onClipsChanged) onClipsChanged();
            }
        }
        return ok;
    }

    bool AppController::PasteMultipleClips(const std::vector<int64_t>& clipIds, const std::wstring& separator, bool sendCtrlV)
    {
        return PasteMultipleClipsMode(clipIds, L"custom", separator, sendCtrlV);
    }

    bool AppController::PasteMultipleClipsMode(const std::vector<int64_t>& clipIds, const std::wstring& joinMode, const std::wstring& customSep, bool sendCtrlV)
    {
        if (!m_clipboard || clipIds.empty()) return false;
        std::vector<std::wstring> parts;
        parts.reserve(clipIds.size());
        for (int64_t id : clipIds)
        {
            auto txt = m_db.GetClipPlainText(id);
            if (!txt.empty()) parts.push_back(std::move(txt));
        }
        if (parts.empty()) return false;

        std::wstring joined;
        if (joinMode == L"bullets")
        {
            for (size_t i = 0; i < parts.size(); ++i)
            {
                if (i > 0) joined += L"\r\n";
                joined += L"- " + parts[i];
            }
        }
        else if (joinMode == L"json")
        {
            joined = L"[\r\n";
            for (size_t i = 0; i < parts.size(); ++i)
            {
                joined += L"  \"";
                for (wchar_t c : parts[i])
                {
                    if (c == L'\\') joined += L"\\\\";
                    else if (c == L'"') joined += L"\\\"";
                    else if (c == L'\n') joined += L"\\n";
                    else if (c == L'\r') joined += L"\\r";
                    else if (c == L'\t') joined += L"\\t";
                    else joined.push_back(c);
                }
                joined += (i + 1 < parts.size()) ? L"\",\r\n" : L"\"\r\n";
            }
            joined += L"]";
        }
        else
        {
            std::wstring sep = customSep;
            if (joinMode == L"newline") sep = L"\r\n";
            else if (joinMode == L"comma") sep = L", ";
            else if (joinMode == L"space") sep = L" ";
            else if (joinMode == L"tab") sep = L"\t";
            else if (joinMode == L"semicolon") sep = L"; ";
            for (size_t i = 0; i < parts.size(); ++i)
            {
                if (i > 0) joined += sep;
                joined += parts[i];
            }
        }

        bool elevated = false;
        bool ok = m_clipboard->PastePlainTextString(joined, ResolvePasteTargetWindow(), sendCtrlV, &elevated);
        if (elevated && onPasteElevatedHint) onPasteElevatedHint();
        return ok;
    }

    bool AppController::PasteWithCustomTransform(int64_t clipId, const CustomTransformRule& rule, bool sendCtrlV)
    {
        auto raw = m_db.GetClipPlainText(clipId);
        if (raw.empty()) return false;
        auto transformed = SmartTools::ApplyCustomTransform(raw, rule);
        return PastePlainTextDirectly(transformed, sendCtrlV);
    }

    bool AppController::CopyImagePngToClipboard(const std::vector<uint8_t>& pngBytes)
    {
        if (pngBytes.empty()) return false;
        std::vector<uint8_t> dibBytes;
        ImageUtils::PngToDib(pngBytes.data(), pngBytes.size(), dibBytes);

        if (!OpenClipboard(nullptr)) return false;
        EmptyClipboard();
        UINT cfPng = RegisterClipboardFormatW(L"PNG");
        auto putFmt = [](UINT fmt, const std::vector<uint8_t>& data) {
            if (data.empty()) return;
            HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, data.size());
            if (!hMem) return;
            if (void* p = GlobalLock(hMem))
            {
                std::memcpy(p, data.data(), data.size());
                GlobalUnlock(hMem);
                if (!SetClipboardData(fmt, hMem)) GlobalFree(hMem);
            }
            else GlobalFree(hMem);
        };
        if (cfPng) putFmt(cfPng, pngBytes);
        if (!dibBytes.empty()) putFmt(CF_DIB, dibBytes);
        CloseClipboard();
        return true;
    }

    bool AppController::UpdateClipImagePng(int64_t clipId, const std::vector<uint8_t>& pngBytes, int width, int height)
    {
        if (m_db.UpdateClipImagePng(clipId, pngBytes, width, height))
        {
            m_thumbnails.Clear();
            ReloadIndex();
            if (onClipsChanged) onClipsChanged();
            return true;
        }
        return false;
    }

    bool AppController::PastePlainTextGlobal()
    {
        if (!m_clipboard) return false;
        return m_clipboard->PasteCurrentClipboardAsPlainText(ResolvePasteTargetWindow());
    }

    bool AppController::CopyPlainTextToClipboard(const std::wstring& text)
    {
        if (!m_clipboard) return false;
        return m_clipboard->PastePlainTextString(text, nullptr, false);
    }

    bool AppController::PastePlainTextDirectly(const std::wstring& text, bool sendCtrlV)
    {
        if (!m_clipboard) return false;
        bool elevated = false;
        bool ok = m_clipboard->PastePlainTextString(text, ResolvePasteTargetWindow(), sendCtrlV, &elevated);
        if (elevated && onPasteElevatedHint) onPasteElevatedHint();
        return ok;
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

    std::vector<std::pair<int64_t, std::wstring>> AppController::GetQueueSnapshot() const
    {
        std::vector<int64_t> ids;
        {
            std::lock_guard lock(m_queueMutex);
            ids.assign(m_pasteQueue.begin(), m_pasteQueue.end());
        }
        std::vector<std::pair<int64_t, std::wstring>> out;
        out.reserve(ids.size());
        for (int64_t id : ids)
        {
            auto m = FindMetaById(id);
            out.emplace_back(id, m ? m->title : L"(Deleted clip)");
        }
        return out;
    }

    bool AppController::MoveQueueItem(size_t fromIdx, size_t toIdx)
    {
        {
            std::lock_guard lock(m_queueMutex);
            if (fromIdx >= m_pasteQueue.size() || toIdx >= m_pasteQueue.size() || fromIdx == toIdx) return false;
            int64_t id = m_pasteQueue[fromIdx];
            m_pasteQueue.erase(m_pasteQueue.begin() + static_cast<ptrdiff_t>(fromIdx));
            m_pasteQueue.insert(m_pasteQueue.begin() + static_cast<ptrdiff_t>(toIdx), id);
        }
        if (onQueueChanged) onQueueChanged();
        return true;
    }

    bool AppController::RemoveQueueItem(size_t idx)
    {
        {
            std::lock_guard lock(m_queueMutex);
            if (idx >= m_pasteQueue.size()) return false;
            m_pasteQueue.erase(m_pasteQueue.begin() + static_cast<ptrdiff_t>(idx));
        }
        if (onQueueChanged) onQueueChanged();
        return true;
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
        HWND target = ResolvePasteTargetWindow();
        bool elevated = false;
        bool ok = m_clipboard->PasteClip(nextId, PasteTransform::Default, target, true, &elevated);
        if (elevated && onPasteElevatedHint) onPasteElevatedHint();
        return ok;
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

    bool AppController::ToggleLock(int64_t clipId)
    {
        auto m = FindMetaById(clipId);
        if (!m) return false;
        if (m_db.SetLocked(clipId, !m->isLocked))
        {
            ReloadIndex();
            if (onClipsChanged) onClipsChanged();
            return true;
        }
        return false;
    }

    bool AppController::ToggleBurnAfterPaste(int64_t clipId)
    {
        auto m = FindMetaById(clipId);
        if (!m) return false;
        if (m_db.SetBurnAfterPaste(clipId, !m->burnAfterPaste))
        {
            ReloadIndex();
            if (onClipsChanged) onClipsChanged();
            return true;
        }
        return false;
    }

    bool AppController::SetClipColorTag(int64_t clipId, const std::wstring& colorTag)
    {
        if (m_db.SetClipColorTag(clipId, colorTag))
        {
            ReloadIndex();
            if (onClipsChanged) onClipsChanged();
            return true;
        }
        return false;
    }

    bool AppController::ReorderPinnedClip(int64_t draggedId, int64_t targetId)
    {
        if (m_db.ReorderPinnedClip(draggedId, targetId))
        {
            ReloadIndex();
            if (onClipsChanged) onClipsChanged();
            return true;
        }
        return false;
    }

    int64_t AppController::CreateSnippet(const std::wstring& title, const std::wstring& body, const std::wstring& alias, const std::wstring& colorTag)
    {
        int64_t id = m_db.InsertManualSnippet(title, body, alias, colorTag);
        if (id > 0)
        {
            ReloadIndex();
            if (onClipsChanged) onClipsChanged();
        }
        return id;
    }

    bool AppController::DeleteClip(int64_t clipId)
    {
        // Snapshot clip before deleting so user can 1-click Undo!
        auto metaOpt = FindMetaById(clipId);
        if (metaOpt && metaOpt->isLocked)
            return false;
        std::wstring deletedTitle;
        if (metaOpt)
        {
            deletedTitle = metaOpt->title;
            // Cap undo RAM footprint: only snapshot clips <= 4 MB and keep total undo buffer <= 5 items / 8 MB
            if (metaOpt->totalBytes <= 4LL * 1024 * 1024)
            {
                DeletedClipBackup bak;
                bak.meta = *metaOpt;
                if (!bak.meta.isGroup)
                    bak.formats = m_db.GetClipFormats(clipId);
                std::lock_guard lock(m_undoMutex);
                m_undoStack.push_back(std::move(bak));
                auto calcBytes = [&]() {
                    size_t sum = 0;
                    for (const auto& item : m_undoStack)
                        for (const auto& f : item.formats) sum += f.data.size();
                    return sum;
                };
                while (m_undoStack.size() > 5 || (m_undoStack.size() > 1 && calcBytes() > 8ull * 1024 * 1024))
                    m_undoStack.pop_front();
            }
        }

        if (m_db.DeleteClip(clipId))
        {
            ReloadIndex();
            SyncClipHotkeys();
            if (onClipsChanged) onClipsChanged();
            if (!deletedTitle.empty() && onClipDeletedForUndo) onClipDeletedForUndo(deletedTitle);
            return true;
        }
        return false;
    }

    bool AppController::UndoLastDelete()
    {
        DeletedClipBackup bak;
        {
            std::lock_guard lock(m_undoMutex);
            if (m_undoStack.empty()) return false;
            bak = std::move(m_undoStack.back());
            m_undoStack.pop_back();
        }
        if (m_db.RestoreClip(bak.meta, bak.formats) > 0)
        {
            ReloadIndex();
            SyncClipHotkeys();
            if (onClipsChanged) onClipsChanged();
            return true;
        }
        return false;
    }

    bool AppController::CanUndoDelete() const
    {
        std::lock_guard lock(m_undoMutex);
        return !m_undoStack.empty();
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

    bool AppController::SetClipHotkey(int64_t clipId, uint32_t mods, uint32_t vk)
    {
        if (m_db.SetClipHotkey(clipId, mods, vk))
        {
            ReloadIndex();
            SyncClipHotkeys();
            if (onClipsChanged) onClipsChanged();
            return true;
        }
        return false;
    }

    bool AppController::ExportBackup(const std::wstring& filePath, bool encryptDpapi, int& outCount, std::wstring& outError)
    {
        return m_db.ExportBackup(filePath, encryptDpapi, outCount, outError);
    }

    bool AppController::ImportBackup(const std::wstring& filePath, int& outImported, int& outSkipped, std::wstring& outError)
    {
        bool ok = m_db.ImportBackup(filePath, outImported, outSkipped, outError);
        if (ok)
        {
            ReloadIndex();
            SyncClipHotkeys();
            if (onClipsChanged) onClipsChanged();
        }
        return ok;
    }

    bool AppController::IsRunningElevated() const
    {
        return TrayAndHotkey::IsCurrentProcessElevated();
    }

    bool AppController::RequestRestartElevated(bool showWindowAfter)
    {
        if (IsRunningElevated())
        {
            m_settings.Settings().runElevated = true;
            if (m_settings.Settings().launchAtStartup)
                m_settings.ApplyStartupRegistration(true, true);
            m_settings.Save();
            return true;
        }

        bool prev = m_settings.Settings().runElevated;
        m_settings.Settings().runElevated = true;
        m_settings.Save();

        if (TrayAndHotkey::RelaunchElevated(showWindowAfter))
        {
            if (onRequestQuit) onRequestQuit();
            return true;
        }

        // User cancelled UAC prompt — restore previous preference cleanly
        m_settings.Settings().runElevated = prev;
        m_settings.Save();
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
        TextTransforms::ClearAppIconCache();
        m_db.ShrinkMemory();
        TrayAndHotkey::TrimWorkingSet();
        m_tray.ScheduleDelayedTrim(8000);
    }

    void AppController::TouchActivity()
    {
        using namespace std::chrono;
        int64_t now = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
        m_lastActivityEpoch.store(now, std::memory_order_relaxed);
    }

    void AppController::AutoOptimizeIfIdle()
    {
        using namespace std::chrono;
        int64_t now = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
        int64_t lastAct = m_lastActivityEpoch.load(std::memory_order_relaxed);
        int64_t lastTrim = m_lastAutoTrimEpoch.load(std::memory_order_relaxed);
        int64_t lastDbOpt = m_lastDbOptimizeEpoch.load(std::memory_order_relaxed);

        // After 20s of inactivity, gently reclaim cached thumbnails, icon cache, SQLite cache, heap, and OS working set
        if ((now - lastAct) >= 20 && (now - lastTrim) >= 20)
        {
            m_lastAutoTrimEpoch.store(now, std::memory_order_relaxed);
            m_thumbnails.Clear();
            TextTransforms::ClearAppIconCache();
            if ((now - lastAct) >= 300)
            {
                std::lock_guard lock(m_undoMutex);
                m_undoStack.clear();
            }
            m_db.ShrinkMemory();
            TrayAndHotkey::TrimWorkingSet();
        }

        // Every 6 hours, run quiet database optimization + passive WAL checkpoint + temp PNG cleanup + history limit cleanup
        if ((now - lastDbOpt) >= 6 * 3600)
        {
            m_lastDbOptimizeEpoch.store(now, std::memory_order_relaxed);
            TextTransforms::CleanupTempImageFiles();
            m_db.EnforceLimits(m_settings.Settings().maxClips, m_settings.Settings().expireDays);
            m_db.OptimizeQuietly();
            if (m_settings.Settings().enableAutoBackups)
                TriggerRollingBackupAsync();
            TrayAndHotkey::TrimWorkingSet();
        }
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
            if (info.checkSucceeded && info.updateAvailable)
            {
                if (m_settings.Settings().autoDownloadUpdates && !info.assetDownloadUrl.empty())
                {
                    auto curState = m_updater->GetProgress().state;
                    if (curState != UpdateDownloadState::Downloading && curState != UpdateDownloadState::ReadyToInstall)
                    {
                        m_updater->StartDownload(info, m_settings.Settings().downloadSegments);
                    }
                }
                if (onUpdateAvailableBanner)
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

    std::vector<CustomTransformRule> AppController::GetCustomTransforms() const
    {
        return SmartTools::ParseCustomTransforms(m_settings.Settings().customTransformsRaw);
    }

    void AppController::SaveCustomTransforms(const std::vector<CustomTransformRule>& rules)
    {
        m_settings.Settings().customTransformsRaw = SmartTools::SerializeCustomTransforms(rules);
        NotifySettingsChanged();
    }

    std::wstring AppController::ExtractClipOcrText(int64_t clipId)
    {
        std::vector<uint8_t> raw;
        bool isDib = false;
        if (!m_db.GetClipPrimaryImage(clipId, raw, isDib) || raw.empty())
            return {};
        const auto& s = m_settings.Settings();
        auto text = OcrAndSyntax::ExtractTextFromImageBytes(raw, isDib, s.ocrLanguageTag, s.enableEnhancedOcr);
        if (!text.empty())
        {
            if (auto m = FindMetaById(clipId); m && m_ai && m_ai->IsClipAllowedForAutoOcr(*m) &&
                !OcrAndSyntax::ContainsSensitiveSecret(text))
            {
                m_db.SetClipOcrText(clipId, text);
            }
        }
        return text;
    }

    void AppController::QueueBackgroundAutoOcrIfEligible(int64_t clipId)
    {
        auto meta = FindMetaById(clipId);
        if (!meta || meta->kind != ClipKind::Image || !m_ai || !m_ai->IsClipAllowedForAutoOcr(*meta))
            return;

        PostBackgroundWork([this, clipId]() {
            std::vector<uint8_t> raw;
            bool isDib = false;
            if (!m_db.GetClipPrimaryImage(clipId, raw, isDib) || raw.empty()) return;
            const auto& s = m_settings.Settings();
            auto ocrText = OcrAndSyntax::ExtractTextFromImageBytes(raw, isDib, s.ocrLanguageTag, s.enableEnhancedOcr);
            if (ocrText.empty()) return;
            // Strict privacy guardrail: never index screenshots containing detected secrets/OTPs/JWTs!
            if (OcrAndSyntax::ContainsSensitiveSecret(ocrText)) return;
            if (m_db.SetClipOcrText(clipId, ocrText))
            {
                ReloadIndex();
                if (onClipsChanged) onClipsChanged();
            }
        });
    }

    void AppController::RecordRecentSymbol(const std::wstring& symbol)
    {
        if (symbol.empty()) return;
        std::vector<std::wstring> list;
        list.push_back(symbol);
        std::wstringstream ss(m_settings.Settings().recentSymbols);
        std::wstring tok;
        while (std::getline(ss, tok, L'\t'))
        {
            if (!tok.empty() && tok != symbol && list.size() < 24)
                list.push_back(tok);
        }
        std::wstring joined;
        for (size_t i = 0; i < list.size(); ++i)
        {
            if (i > 0) joined += L"\t";
            joined += list[i];
        }
        m_settings.Settings().recentSymbols = std::move(joined);
        m_settings.Save();
    }

    void AppController::TriggerRollingBackupAsync()
    {
        if (!m_settings.Settings().enableAutoBackups) return;
        auto dir = m_settings.BackupsDirectory();
        PostBackgroundWork([this, dir]() {
            m_db.EnsureRollingBackup(dir, 3);
        });
    }

    std::vector<std::wstring> AppController::ListRollingBackups() const
    {
        return Database::ListRollingBackups(m_settings.BackupsDirectory());
    }

    bool AppController::RestoreFromRollingBackup(const std::wstring& backupDbPath, std::wstring& outError)
    {
        bool ok = m_db.RestoreFromDatabaseFile(backupDbPath, outError);
        if (ok)
        {
            m_thumbnails.Clear();
            ReloadIndex();
            SyncClipHotkeys();
            if (onClipsChanged) onClipsChanged();
        }
        return ok;
    }

    CloudSyncResult AppController::RunCloudSyncNow()
    {
        using namespace std::chrono;
        m_lastCloudSyncEpoch.store(duration_cast<seconds>(system_clock::now().time_since_epoch()).count(), std::memory_order_relaxed);
        auto res = CloudSync::SyncFolder(m_db, m_settings.Settings().syncFolderPath, m_settings.Settings().syncPassphrase);
        if (res.ok && res.importedCount > 0)
        {
            ReloadIndex();
            SyncClipHotkeys();
            if (onClipsChanged) onClipsChanged();
        }
        return res;
    }

    void AppController::TriggerCloudSyncAsync(std::function<void(CloudSyncResult)> cb)
    {
        if (!m_settings.Settings().enableCloudSync) return;
        if (m_settings.Settings().syncFolderPath.empty() || m_settings.Settings().syncPassphrase.empty()) return;
        bool expected = false;
        if (!m_cloudSyncRunning.compare_exchange_strong(expected, true)) return;

        PostBackgroundWork([this, cb = std::move(cb)]() {
            auto res = RunCloudSyncNow();
            m_cloudSyncRunning.store(false, std::memory_order_release);
            if (cb) cb(std::move(res));
        });
    }

    void AppController::NotifySettingsChanged()
    {
        m_settings.Save();
        if (onSettingsChanged) onSettingsChanged();
    }
}
