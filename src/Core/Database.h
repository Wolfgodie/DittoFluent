#pragma once

#include "Models/ClipModels.h"
#include <sqlite3.h>
#include <mutex>
#include <string>
#include <vector>
#include <functional>

namespace DittoFluent::Core
{
    class Database
    {
    public:
        Database();
        ~Database();

        Database(const Database&) = delete;
        Database& operator=(const Database&) = delete;

        bool Open(const std::wstring& dbPath);
        void Close();
        bool IsOpen() const noexcept { return m_db != nullptr; }

        // Fast zero-BLOB queries
        std::vector<ClipMeta> LoadAllMetadata();
        std::vector<GroupInfo> LoadGroups();
        std::vector<LargestClipInfo> GetLargestClips(int limit = 25);

        // Full-body SQLite FTS5 search (returns clipId -> matched snippet)
        std::vector<std::pair<int64_t, std::wstring>> SearchFullTextFts(const std::wstring& query, int limit = 200);
        int DeleteExpiredEphemeralClips();

        // Lazy BLOB fetches (only called on thumbnail render, preview open, or paste)
        std::vector<ClipFormatBlob> GetClipFormats(int64_t clipId);
        bool GetClipPrimaryImage(int64_t clipId, std::vector<uint8_t>& outBytes, bool& outIsDib);
        bool GetClipPrimaryImagePng(int64_t clipId, std::vector<uint8_t>& outPng);
        std::wstring GetClipPlainText(int64_t clipId);
        std::wstring GetClipHtml(int64_t clipId);

        // Mutations
        int64_t InsertClip(
            const std::wstring& title,
            const std::wstring& plainText,
            const std::wstring& sourceApp,
            uint32_t crc,
            const std::vector<ClipFormatBlob>& formats,
            int imgW,
            int imgH,
            bool deduplicate,
            bool isEphemeral = false,
            int64_t expiresAtEpoch = 0);

        bool UpdateClipText(int64_t clipId, const std::wstring& newTitle, const std::wstring& newPlainText, const std::wstring& quickPasteText);
        bool UpdateClipImagePng(int64_t clipId, const std::vector<uint8_t>& pngBytes, int width, int height);
        bool SetClipHotkey(int64_t clipId, uint32_t mods, uint32_t vk);
        bool SetClipColorTag(int64_t clipId, const std::wstring& colorTag);
        bool SetLocked(int64_t clipId, bool locked);
        bool SetBurnAfterPaste(int64_t clipId, bool burn);
        bool SetClipOcrText(int64_t clipId, const std::wstring& ocrText);

        // Local Offline Semantic Search embeddings storage
        bool UpsertClipEmbedding(int64_t clipId, const std::string& modelId, const std::vector<float>& vec);
        std::vector<std::pair<int64_t, std::vector<float>>> LoadEmbeddingsForModel(const std::string& modelId);
        void ClearAllEmbeddings();
        bool ReorderPinnedClip(int64_t draggedClipId, int64_t targetClipId);
        int64_t InsertManualSnippet(const std::wstring& title, const std::wstring& body, const std::wstring& alias, const std::wstring& colorTag = L"");
        int64_t FindOrCreateGroupByName(const std::wstring& name);
        int64_t RestoreClip(const ClipMeta& meta, const std::vector<ClipFormatBlob>& formats);
        bool SetPinned(int64_t clipId, bool pinned);
        bool TouchLastPasted(int64_t clipId);
        bool DeleteClip(int64_t clipId, bool allowLocked = false);
        int DeleteNonPinnedClips();

        // Crash-safe rolling local DB backups (SQLite Online Backup API)
        bool EnsureRollingBackup(const std::wstring& backupsDir, int keepDays = 3);
        bool RestoreFromDatabaseFile(const std::wstring& backupDbPath, std::wstring& outError);
        static std::vector<std::wstring> ListRollingBackups(const std::wstring& backupsDir);

        // Portable JSON & Windows DPAPI-encrypted backup/restore
        bool ExportBackup(const std::wstring& filePath, bool encryptDpapi, int& outCount, std::wstring& outError);
        bool ImportBackup(const std::wstring& filePath, int& outImported, int& outSkipped, std::wstring& outError);

        int64_t CreateGroup(const std::wstring& name, int64_t parentId = -1);
        bool RenameGroup(int64_t groupId, const std::wstring& newName);
        bool MoveClipToGroup(int64_t clipId, int64_t groupId);

        // Maintenance & Performance
        void EnforceLimits(int maxClips, int expireDays);
        bool VacuumAndOptimize();
        void OptimizeQuietly();
        void ShrinkMemory();
        double GetDatabaseSizeMB() const;

        // Classic Ditto.db safe read-only importer
        ImportStats ImportFromClassicDitto(const std::wstring& classicDbPath, bool optimizeImagesToPng);

        // Content classification helpers (also used for live capture)
        static ClipKind ClassifyClip(
            const std::wstring& text,
            const std::wstring& formatsSummary,
            bool isGroup,
            bool& hasColor,
            uint8_t& r, uint8_t& g, uint8_t& b);

        static std::wstring ToLowerFast(const std::wstring& s);
        static uint32_t ComputeCrc32(const uint8_t* data, size_t len);
        static std::wstring MakePreviewTitle(const std::wstring& text, size_t maxChars = 260);

    private:
        bool InitSchema();
        void EnsureColumn(const char* table, const char* col, const char* definition);
        void BackfillFtsIfNeeded();
        void UpsertFtsRow(int64_t clipId, const std::wstring& title, const std::wstring& body, const std::wstring& quickPaste, const std::wstring& sourceApp);
        void DeleteFtsRow(int64_t clipId);
        void ExecSql(const char* sql);

        sqlite3* m_db = nullptr;
        std::wstring m_dbPath;
        mutable std::mutex m_mutex;
    };
}
