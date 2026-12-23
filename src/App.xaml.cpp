#include "pch.h"
#include "App.xaml.h"
#include "Core/AppController.h"
#include <chrono>
#include <fstream>
#include <thread>

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;

namespace winrt::DittoFluent::implementation
{
    App::App()
    {
        // Guard against duplicate instances (skip mutex for standalone --test-updater run)
        std::wstring initCmd = GetCommandLineW();
        bool isSelfTest = (initCmd.find(L"--test-updater") != std::wstring::npos);
        if (!isSelfTest)
        {
            m_singleInstanceMutex = CreateMutexW(nullptr, TRUE, L"Local\\DittoFluent_SingleInstance_v1");
            if (GetLastError() == ERROR_ALREADY_EXISTS)
            {
                m_isDuplicateInstance = true;
                HWND existing = FindWindowW(nullptr, L"DittoFluent");
                if (existing)
                {
                    ShowWindow(existing, SW_RESTORE);
                    SetForegroundWindow(existing);
                }
            }
        }

        // Prevent non-fatal XAML binding/UI exceptions from terminating the app and log them cleanly
        UnhandledException([](IInspectable const&, UnhandledExceptionEventArgs const& e) {
            try
            {
                auto logPath = ::DittoFluent::Core::AppController::Instance().SettingsMgr().DataDirectory() + L"\\crash.log";
                std::wofstream f(logPath, std::ios::app);
                if (f.is_open())
                {
                    f << L"[UnhandledException] hr=0x" << std::hex << static_cast<uint32_t>(e.Exception().value)
                      << L" msg=" << e.Message().c_str() << L"\n";
                }
                e.Handled(true);
            }
            catch (...) {}
        });
    }

    App::~App()
    {
        if (!m_isDuplicateInstance)
        {
            ::DittoFluent::Core::AppController::Instance().Shutdown();
        }
        if (m_singleInstanceMutex)
        {
            CloseHandle(m_singleInstanceMutex);
            m_singleInstanceMutex = nullptr;
        }
    }

    void App::OnLaunched(LaunchActivatedEventArgs const&)
    {
        if (m_isDuplicateInstance)
        {
            Exit();
            return;
        }

        std::wstring cmdLine = GetCommandLineW();
        if (cmdLine.find(L"--test-updater") != std::wstring::npos)
        {
            wchar_t tempDir[MAX_PATH]{};
            GetTempPathW(MAX_PATH, tempDir);
            std::wstring testDir = std::wstring(tempDir) + L"DittoFluent_UpdaterTest";
            CreateDirectoryW(testDir.c_str(), nullptr);

            std::wofstream log(testDir + L"\\updater_test.log", std::ios::trunc);
            ::DittoFluent::Core::UpdateManager mgr(testDir);

            // 1. Live GitHub Releases API check
            auto info = mgr.CheckForUpdatesSync();
            log << L"API_CHECK_OK=" << (info.checkSucceeded ? 1 : 0)
                << L" LATEST=" << info.latestVersion
                << L" ASSET=" << info.assetName
                << L" SIZE=" << info.assetSizeBytes
                << L" ERR=" << info.errorMessage << L"\n";

            // 2. Test multi-segment download + Pause + Resume against live release zip
            if (info.checkSucceeded && !info.assetDownloadUrl.empty())
            {
                auto t0 = std::chrono::steady_clock::now();
                bool started = mgr.StartDownload(info, 8);
                log << L"START_OK=" << (started ? 1 : 0) << L"\n";

                bool pausedOnce = false;
                int64_t bytesAtPause = 0;
                int64_t bytesAfterResume = 0;
                double peakSpeed = 0.0;
                int peakSegs = 0;
                bool finished = false;
                for (int i = 0; i < 1200; ++i)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    auto p = mgr.GetProgress();
                    if (p.speedBytesPerSec > peakSpeed) peakSpeed = p.speedBytesPerSec;
                    if (p.activeSegments > peakSegs) peakSegs = p.activeSegments;

                    if (!pausedOnce && p.state == ::DittoFluent::Core::UpdateDownloadState::Downloading &&
                        p.downloadedBytes > 1024 * 512)
                    {
                        pausedOnce = true;
                        mgr.PauseDownload();
                        std::this_thread::sleep_for(std::chrono::milliseconds(400));
                        auto pp = mgr.GetProgress();
                        bytesAtPause = pp.downloadedBytes;
                        log << L"PAUSED_STATE=" << static_cast<int>(pp.state)
                            << L" BYTES_AT_PAUSE=" << bytesAtPause << L"\n";
                        bool resOk = mgr.ResumeDownload();
                        log << L"RESUME_OK=" << (resOk ? 1 : 0) << L"\n";
                    }
                    if (pausedOnce && bytesAfterResume == 0 && p.downloadedBytes > bytesAtPause + 1024 * 512)
                    {
                        bytesAfterResume = p.downloadedBytes;
                        log << L"RESUMED_ADVANCED_TO=" << bytesAfterResume << L"\n";
                    }
                    if (p.state == ::DittoFluent::Core::UpdateDownloadState::ReadyToInstall ||
                        p.state == ::DittoFluent::Core::UpdateDownloadState::Error)
                    {
                        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0).count();
                        log << L"FINAL_STATE=" << static_cast<int>(p.state)
                            << L" DOWNLOADED=" << p.downloadedBytes
                            << L" TOTAL=" << p.totalBytes
                            << L" PEAK_MBPS=" << (peakSpeed / (1024.0 * 1024.0))
                            << L" PEAK_SEGS=" << peakSegs
                            << L" ELAPSED_MS=" << ms
                            << L" STATUS=" << p.statusText << L"\n";
                        finished = (p.state == ::DittoFluent::Core::UpdateDownloadState::ReadyToInstall);
                        if (finished && !p.localZipPath.empty()) DeleteFileW(p.localZipPath.c_str());
                        break;
                    }
                }
                if (!finished)
                {
                    auto p = mgr.GetProgress();
                    log << L"TIMED_OUT STATE=" << static_cast<int>(p.state)
                        << L" DOWNLOADED=" << p.downloadedBytes
                        << L" TOTAL=" << p.totalBytes
                        << L" PEAK_MBPS=" << (peakSpeed / (1024.0 * 1024.0))
                        << L" PEAK_SEGS=" << peakSegs << L"\n";
                }

                // 3. Test Cancel cleanup
                mgr.StartDownload(info, 8);
                std::this_thread::sleep_for(std::chrono::milliseconds(350));
                mgr.CancelDownload();
                auto pc = mgr.GetProgress();
                log << L"CANCEL_STATE=" << static_cast<int>(pc.state) << L"\n";
            }

            // 4. Test writability detection on install dir
            wchar_t exePath[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exePath, MAX_PATH);
            std::wstring exeDir(exePath);
            auto slash = exeDir.find_last_of(L"\\/");
            if (slash != std::wstring::npos) exeDir = exeDir.substr(0, slash);
            log << L"INSTALL_DIR_WRITABLE=" << (::DittoFluent::Core::UpdateManager::IsDirectoryWritable(exeDir) ? 1 : 0) << L"\n";
            log.flush();
            Exit();
            return;
        }

        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        ctrl.Initialize();

        // Support automated one-shot migration of classic Ditto settings & database
        if (cmdLine.find(L"--migrate-ditto") != std::wstring::npos)
        {
            ctrl.SettingsMgr().ImportClassicDittoSettings();
            ctrl.Settings().launchAtStartup = true;
            ctrl.SettingsMgr().ApplyStartupRegistration(true);
            ctrl.SettingsMgr().Save();
            ctrl.ImportClassicDitto();
            ctrl.VacuumDatabase();
            ctrl.Shutdown();
            Exit();
            return;
        }

        m_mainWindow = make<MainWindow>();
        auto mainImpl = get_self<MainWindow>(m_mainWindow);

        auto dispatcher = m_mainWindow.DispatcherQueue();

        ctrl.onToggleMainWindow = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() { ToggleMainWindow(); });
        };
        ctrl.onShowTrayFlyout = [this, dispatcher](POINT pt) {
            dispatcher.TryEnqueue([this, pt]() { ShowTrayFlyout(pt); });
        };
        ctrl.onOpenSettingsWindow = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() { OpenSettingsWindow(); });
        };
        ctrl.onOpenAboutUpdates = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() { OpenSettingsWindow(L"about"); });
        };
        ctrl.onUpdateAvailableBanner = [this, dispatcher](::DittoFluent::Core::UpdateReleaseInfo info) {
            dispatcher.TryEnqueue([this, info]() {
                if (m_mainWindow)
                    get_self<MainWindow>(m_mainWindow)->ShowUpdateAvailableBanner(info);
            });
        };
        ctrl.onRequestQuit = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() { RequestQuit(); });
        };
        ctrl.onClipsChanged = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() {
                if (m_mainWindow)
                    get_self<MainWindow>(m_mainWindow)->RefreshClipsFromController();
            });
        };
        ctrl.onQueueChanged = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() {
                if (m_mainWindow)
                    get_self<MainWindow>(m_mainWindow)->RefreshQueueBanner();
            });
        };
        ctrl.onSettingsChanged = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() {
                if (m_mainWindow)
                    get_self<MainWindow>(m_mainWindow)->ApplyAppearanceAndSettings();
                if (m_settingsWindow)
                    get_self<SettingsWindow>(m_settingsWindow)->ApplyAppearance();
                if (m_trayFlyout)
                    get_self<TrayFlyoutWindow>(m_trayFlyout)->ApplyTheme();
            });
        };

        // Check command line for --minimized
        bool startMinimized = ctrl.Settings().startMinimized ||
            (cmdLine.find(L"--minimized") != std::wstring::npos);

        if (!startMinimized)
        {
            mainImpl->ShowPopupWindow();
        }
        else
        {
            // Activate briefly off-screen or keep hidden in tray with low working set
            mainImpl->PrepareHiddenWindow();
        }

        // Quietly check for scheduled updates ~12 seconds after launch (honors user frequency)
        m_startupUpdateTimer = dispatcher.CreateTimer();
        m_startupUpdateTimer.Interval(std::chrono::seconds(12));
        m_startupUpdateTimer.IsRepeating(false);
        m_startupUpdateTimer.Tick([](auto&&, auto&&) {
            ::DittoFluent::Core::AppController::Instance().CheckUpdatesIfDue();
        });
        m_startupUpdateTimer.Start();
    }

    void App::ToggleMainWindow()
    {
        if (!m_mainWindow) return;
        auto mainImpl = get_self<MainWindow>(m_mainWindow);
        HWND settingsHwnd = m_settingsWindow ? get_self<SettingsWindow>(m_settingsWindow)->GetHwnd() : nullptr;

        if (mainImpl->IsWindowVisibleNow())
        {
            mainImpl->HidePopupWindow();
        }
        else
        {
            ::DittoFluent::Core::AppController::Instance().Tray().CaptureExternalForeground(
                mainImpl->GetHwnd(), settingsHwnd);
            mainImpl->ShowPopupWindow();
        }
    }

    void App::ShowTrayFlyout(POINT pt)
    {
        if (!m_trayFlyout)
        {
            m_trayFlyout = make<TrayFlyoutWindow>();
        }
        get_self<TrayFlyoutWindow>(m_trayFlyout)->ShowAtCursor(pt);
    }

    void App::OpenSettingsWindow(hstring const& sectionTag)
    {
        if (!m_settingsWindow)
        {
            m_settingsWindow = make<SettingsWindow>();
            m_settingsWindow.Closed([this](auto&&, auto&&) {
                m_settingsWindow = nullptr;
            });
        }
        auto settingsImpl = get_self<SettingsWindow>(m_settingsWindow);
        settingsImpl->RefreshMetrics();
        if (!sectionTag.empty())
            settingsImpl->SelectSection(sectionTag);
        m_settingsWindow.Activate();
    }

    void App::RequestQuit()
    {
        if (m_startupUpdateTimer)
        {
            m_startupUpdateTimer.Stop();
            m_startupUpdateTimer = nullptr;
        }
        if (m_trayFlyout)
        {
            get_self<TrayFlyoutWindow>(m_trayFlyout)->AllowRealClose();
            m_trayFlyout.Close();
            m_trayFlyout = nullptr;
        }
        if (m_settingsWindow)
        {
            m_settingsWindow.Close();
            m_settingsWindow = nullptr;
        }
        if (m_mainWindow)
        {
            get_self<MainWindow>(m_mainWindow)->AllowRealClose();
            m_mainWindow.Close();
            m_mainWindow = nullptr;
        }
        ::DittoFluent::Core::AppController::Instance().Shutdown();
        Exit();
    }
}
