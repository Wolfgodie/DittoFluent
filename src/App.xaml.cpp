#include "pch.h"
#include "App.xaml.h"
#include "Core/AppController.h"
#include <fstream>

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;

namespace winrt::DittoFluent::implementation
{
    App::App()
    {
        // Guard against duplicate instances; if already running, bring existing window to front!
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

        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        ctrl.Initialize();

        // Support automated one-shot migration of classic Ditto settings & database
        std::wstring cmdLine = GetCommandLineW();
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

    void App::OpenSettingsWindow()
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
        m_settingsWindow.Activate();
    }

    void App::RequestQuit()
    {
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
