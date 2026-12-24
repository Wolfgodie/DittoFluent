#pragma once

#include "Models/ClipModels.h"
#include "Core/Database.h"
#include "Core/SettingsManager.h"
#include "Core/UpdateManager.h"

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace DittoFluent::Core
{
    struct AiAssetInfo
    {
        std::wstring id;          // "runtime_llama", "tier_embed", "tier_fast", "tier_quality", "tier_neural_ocr"
        std::wstring displayName;
        std::wstring description;
        std::wstring fileName;
        std::wstring downloadUrl;
        std::wstring expectedSha256; // Optional pinned SHA-256 (verified whenever present)
        int64_t approxSizeBytes = 0;
        bool isRuntimeZip = false;
        AiModelTier tier = AiModelTier::Fast;
    };

    struct AiActionResult
    {
        bool ok = false;
        bool blockedByPrivacy = false;
        std::wstring outputText;
        std::wstring backendUsed;
        std::wstring errorMessage;
    };

    struct AiStatusSnapshot
    {
        bool workerRunning = false;
        bool hasLlamaRuntime = false;
        bool hasNeuralOcrRuntime = false;
        bool hasActiveModel = false;
        std::wstring activeModelName;
        std::wstring backendLabel;
        double diskUsageMB = 0.0;
    };

    class LocalAiManager
    {
    public:
        LocalAiManager(Database& db, SettingsManager& settings);
        ~LocalAiManager();

        LocalAiManager(const LocalAiManager&) = delete;
        LocalAiManager& operator=(const LocalAiManager&) = delete;

        // Directories under %LOCALAPPDATA%\DittoFluent\AI (or custom user storage folder)
        std::wstring AiRootDir() const;
        std::wstring RuntimeDir() const;
        std::wstring ModelsDir() const;
        bool SetStorageLocation(const std::wstring& newDir, std::wstring& outError);

        // Model & Runtime Catalog (opt-in on-demand downloads, NEVER bundled in installer)
        static std::vector<AiAssetInfo> GetCatalog();
        bool IsAssetInstalled(const std::wstring& assetId) const;
        bool IsTierReady(AiModelTier tier) const;
        std::wstring ResolveActiveChatModelPath() const;
        std::wstring ResolveEmbeddingModelPath() const;
        AiStatusSnapshot GetStatusSnapshot() const;

        // Guided 1-Click Setup (automatically downloads engine + chosen model in sequence!)
        void StartGuidedSetup(AiModelTier tier, int segments = 8);
        std::wstring ActiveSetupStepLabel() const;

        // Multi-segment Download lifecycle (reuses UpdateManager's Range downloader!)
        bool StartAssetDownload(const std::wstring& assetId, int segments = 8);
        void PauseAssetDownload();
        bool ResumeAssetDownload();
        void CancelAssetDownload();
        UpdateProgress GetDownloadProgress() const;
        std::wstring ActiveDownloadAssetId() const;
        std::function<void(UpdateProgress)> onDownloadProgress;

        // One-click complete cleanup (stops worker, clears embeddings, deletes AI folder)
        bool DeleteRuntimeAndModels(std::wstring& outError);

        // Strict Privacy Guardrail Gate (audited single entry point)
        bool IsClipAllowedForAi(
            const ClipMeta& meta,
            const std::wstring& plainText,
            AiActionKind action,
            std::wstring& outBlockedReason) const;

        bool IsClipAllowedForAutoOcr(const ClipMeta& meta) const;

        // Isolated Worker Lifecycle (on-demand launch, auto-exits after idle timeout -> 0 MB RAM)
        bool EnsureWorkerConnected(std::wstring& outError);
        void ShutdownWorker();
        bool PingWorker(std::wstring& outBackend, std::wstring& outLoadedModel);

        // Explicit User-Triggered Offline AI Actions (prompts & outputs strictly in RAM)
        AiActionResult RunAiAction(
            AiActionKind action,
            const ClipMeta& meta,
            const std::wstring& plainText);

        // Offline Contextual Paste: adapts a clip to the active target app (process + window title only)
        static PasteTargetContext DetectTargetContext(
            const std::wstring& exeName,
            const std::wstring& windowTitle);
        static PasteTargetContext DetectTargetContextForWindow(HWND targetHwnd);
        static std::wstring CleanContextualOutput(PasteContextKind kind, const std::wstring& rawOutput);

        AiActionResult RunContextualPaste(
            const ClipMeta& meta,
            const std::wstring& plainText,
            const PasteTargetContext& target);

        AiActionResult RunMultiClipSynthesis(
            const std::vector<ClipMeta>& metas,
            const std::vector<std::wstring>& texts);

        // Offline Semantic Search (local embeddings stored in ClipEmbeddings)
        bool ComputeEmbeddingForText(const std::wstring& text, std::vector<float>& outVec, std::string& outModelId);
        void IndexClipEmbeddingIfAllowed(const ClipMeta& meta, const std::wstring& plainText);
        std::vector<std::pair<int64_t, float>> SearchSemantic(const std::wstring& query, int maxResults = 50);

        static float CosineSimilarity(const std::vector<float>& a, const std::vector<float>& b);
        static std::wstring FormatActionName(AiActionKind action);

    private:
        std::wstring FindWorkerExecutable() const;
        bool SendWorkerRequest(
            uint32_t op,
            const std::vector<uint8_t>& reqPayload,
            uint32_t reqFlags,
            uint32_t& outOp,
            std::vector<uint8_t>& outPayload,
            uint32_t* outFlags = nullptr);
        void HandleDownloadCompleted(const std::wstring& assetId, const std::wstring& localPath);
        void InitDownloaderForCurrentDir();
        bool ResolveLatestLlamaRuntimeUrl(bool preferVulkan, std::wstring& outUrl, std::wstring& outFileName, int64_t& outSize) const;
        static double ComputeDirectorySizeMB(const std::wstring& dir);
        static bool DeleteDirectoryRecursive(const std::wstring& dir);

        Database& m_db;
        SettingsManager& m_settings;
        std::unique_ptr<UpdateManager> m_downloader;

        mutable std::mutex m_dlMutex;
        std::wstring m_activeAssetId;
        std::wstring m_pendingNextAssetId;
        std::wstring m_setupStepLabel;
        int m_pendingSegments = 8;
        std::thread m_setupResolveThread;

        mutable std::mutex m_ipcMutex;
        HANDLE m_hWorkerProcess = nullptr;
        HANDLE m_hPipe = INVALID_HANDLE_VALUE;
        std::wstring m_pipeName;
        std::wstring m_lastBackendLabel = L"Idle (0 MB RAM)";
    };
}
