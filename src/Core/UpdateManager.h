#pragma once

#include "Models/ClipModels.h"
#include <atomic>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace DittoFluent::Core
{
    enum class UpdateDownloadState : uint8_t
    {
        Idle = 0,
        Checking = 1,
        UpToDate = 2,
        UpdateAvailable = 3,
        Downloading = 4,
        Paused = 5,
        ReadyToInstall = 6,
        Installing = 7,
        Cancelled = 8,
        Error = 9
    };

    struct UpdateReleaseInfo
    {
        bool checkSucceeded = false;
        bool updateAvailable = false;
        std::wstring latestVersion;     // e.g. "1.2.0"
        std::wstring tagName;           // e.g. "v1.2.0"
        std::wstring releaseTitle;
        std::wstring releaseNotes;
        std::wstring releasePageUrl;
        std::wstring assetName;         // e.g. "DittoFluent-v1.2.0-win-x64.zip"
        std::wstring assetDownloadUrl;
        int64_t assetSizeBytes = 0;
        std::wstring expectedSha256;
        std::wstring errorMessage;
    };

    struct UpdateProgress
    {
        UpdateDownloadState state = UpdateDownloadState::Idle;
        int64_t downloadedBytes = 0;
        int64_t totalBytes = 0;
        double speedBytesPerSec = 0.0;
        int activeSegments = 0;
        double etaSeconds = 0.0;
        std::wstring statusText;
        std::wstring localZipPath;
    };

    class UpdateManager
    {
    public:
        explicit UpdateManager(const std::wstring& dataDir);
        ~UpdateManager();

        UpdateManager(const UpdateManager&) = delete;
        UpdateManager& operator=(const UpdateManager&) = delete;

        // Async check against GitHub Releases API
        void CheckForUpdatesAsync(std::function<void(UpdateReleaseInfo)> onComplete);
        UpdateReleaseInfo CheckForUpdatesSync();

        // Multi-segment parallel HTTP Range downloader with true Pause / Resume / Cancel
        bool StartDownload(const UpdateReleaseInfo& info, int segmentCount = 8);
        void PauseDownload();
        bool ResumeDownload();
        void CancelDownload();

        // Seamless zero-input atomic updater (no UAC unless install dir requires admin)
        bool LaunchInstallerAndPrepareQuit(std::wstring& outError);

        UpdateProgress GetProgress() const;
        UpdateReleaseInfo GetLastReleaseInfo() const;
        bool IsUpdateDue(UpdateCheckFrequency freq, int64_t lastCheckEpoch) const;

        static int CompareSemVer(const std::wstring& a, const std::wstring& b);
        static bool IsDirectoryWritable(const std::wstring& dir);
        static std::wstring ComputeFileSha256(const std::wstring& filePath);
        static std::wstring ExtractSha256FromText(const std::wstring& text);
        static std::wstring EscapePowerShellSingleQuoted(const std::wstring& s);

        std::function<void(UpdateProgress)> onProgressChanged;

    private:
        struct Segment
        {
            int64_t start = 0;
            int64_t end = 0;
            int64_t current = 0;
        };

        void SpawnDownloadCoordinator(bool isResume);
        void StopWorkers(bool deletePartialFile);
        void SaveDownloadState();
        void LoadPersistedDownloadState();
        void ClearDownloadState();
        void EmitProgress(UpdateDownloadState state, const std::wstring& statusText, double speedBps = 0.0, int activeSegs = 0);
        bool ProbeDownloadUrl(const std::wstring& url, int64_t& outTotalBytes, bool& outSupportsRange, std::wstring& outFinalUrl);
        bool DownloadSegmentRange(size_t segIndex, const std::wstring& url);

        std::wstring m_updatesDir;
        mutable std::mutex m_mutex;
        UpdateReleaseInfo m_lastInfo;
        UpdateProgress m_progress;
        std::vector<Segment> m_segments;
        std::wstring m_activeUrl;
        std::wstring m_partPath;
        std::wstring m_finalZipPath;
        int m_requestedSegments = 8;
        bool m_supportsRange = false;

        std::atomic<bool> m_pauseRequested{ false };
        std::atomic<bool> m_cancelRequested{ false };
        std::atomic<int64_t> m_downloadedAtomic{ 0 };
        std::atomic<int> m_activeWorkers{ 0 };

        std::mutex m_handlesMutex;
        std::vector<void*> m_activeHandles; // HINTERNET handles closed immediately on Pause/Cancel

        std::atomic<bool> m_shuttingDown{ false };
        std::mutex m_checkThreadMutex;
        std::thread m_checkThread;
        std::thread m_coordinatorThread;
    };
}
