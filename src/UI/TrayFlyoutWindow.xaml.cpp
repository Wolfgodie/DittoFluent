#include "pch.h"
#include "UI/TrayFlyoutWindow.xaml.h"
#include "TrayFlyoutWindow.g.cpp"

#include "Core/AppController.h"
#include <dwmapi.h>
#include <iomanip>
#include <sstream>

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Input;
using namespace winrt::Microsoft::UI::Xaml::Media;
using namespace winrt::Windows::System;

namespace winrt::DittoFluent::implementation
{
    TrayFlyoutWindow::TrayFlyoutWindow()
    {
        InitializeComponent();

        if (auto native = this->try_as<::IWindowNative>())
            native->get_WindowHandle(&m_hwnd);

        ExtendsContentIntoTitleBar(true);
        SystemBackdrop(DesktopAcrylicBackdrop());

        auto appWin = AppWindow();
        appWin.IsShownInSwitchers(false);
        appWin.Resize({ 260, 326 });
        if (auto presenter = appWin.Presenter().try_as<Microsoft::UI::Windowing::OverlappedPresenter>())
        {
            presenter.IsResizable(false);
            presenter.IsMaximizable(false);
            presenter.IsMinimizable(false);
            presenter.IsAlwaysOnTop(true);
            presenter.SetBorderAndTitleBar(true, false);
        }

        if (m_hwnd)
        {
            DWM_WINDOW_CORNER_PREFERENCE pref = DWMWCP_ROUND;
            DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));
        }

        appWin.Closing([this](auto&&, Microsoft::UI::Windowing::AppWindowClosingEventArgs const& args) {
            if (!m_allowRealClose)
            {
                args.Cancel(true);
                HideFlyout();
            }
        });

        this->Activated([this](auto&&, WindowActivatedEventArgs const& args) {
            if (args.WindowActivationState() == WindowActivationState::Deactivated)
                HideFlyout();
        });

        ApplyTheme();
    }

    void TrayFlyoutWindow::ApplyTheme()
    {
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();
        ElementTheme theme = ElementTheme::Default;
        if (s.themeMode == ::DittoFluent::Core::AppThemeMode::Light) theme = ElementTheme::Light;
        else if (s.themeMode == ::DittoFluent::Core::AppThemeMode::Dark) theme = ElementTheme::Dark;
        FlyoutRoot().RequestedTheme(theme);
    }

    void TrayFlyoutWindow::RefreshState()
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto stats = ctrl.GetPerfStats();
        std::wostringstream ram;
        ram << std::fixed << std::setprecision(1) << stats.workingSetMB << L" MB";
        TrayRamText().Text(hstring(ram.str()));

        TrayHotkeyText().Text(hstring(::DittoFluent::Core::SettingsManager::FormatHotkeyDisplay(
            ctrl.Settings().hotkeyModifiers, ctrl.Settings().hotkeyVk)));

        bool qOn = ctrl.IsQueueMode();
        int qCnt = ctrl.QueueCount();
        TrayQueueState().Text(hstring(qOn ? (L"On (" + std::to_wstring(qCnt) + L")") : (qCnt > 0 ? std::to_wstring(qCnt) : L"Off")));

        bool paused = ctrl.Settings().capturePaused;
        TrayPauseIcon().Glyph(paused ? L"\uE768" : L"\uE769");
        TrayPauseLabel().Text(paused ? L"Resume Capture" : L"Pause Capture");

        bool isElev = ctrl.IsRunningElevated();
        TrayAdminBadge().Visibility(isElev ? Visibility::Visible : Visibility::Collapsed);
        TrayElevateButton().Visibility(isElev ? Visibility::Collapsed : Visibility::Visible);
        AppWindow().Resize({ 260, isElev ? 326 : 362 });
    }

    void TrayFlyoutWindow::ShowAtCursor(POINT pt)
    {
        ApplyTheme();
        RefreshState();

        auto sz = AppWindow().Size();
        HMONITOR hMon = MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(hMon, &mi);
        RECT work = mi.rcWork;

        int x = std::clamp<int>(pt.x - sz.Width + 16, work.left + 8, std::max<int>(work.left + 8, work.right - sz.Width - 8));
        int y = std::clamp<int>(pt.y - sz.Height - 10, work.top + 8, std::max<int>(work.top + 8, work.bottom - sz.Height - 8));

        AppWindow().Move({ x, y });
        if (m_hwnd)
        {
            ShowWindow(m_hwnd, SW_SHOW);
            SetForegroundWindow(m_hwnd);
        }
        Activate();
    }

    void TrayFlyoutWindow::HideFlyout()
    {
        if (m_hwnd) ShowWindow(m_hwnd, SW_HIDE);
    }

    void TrayFlyoutWindow::FlyoutRoot_KeyDown(IInspectable const&, KeyRoutedEventArgs const& e)
    {
        if (e.Key() == VirtualKey::Escape) { HideFlyout(); e.Handled(true); }
    }

    void TrayFlyoutWindow::OpenMain_Click(IInspectable const&, RoutedEventArgs const&)
    {
        HideFlyout();
        if (auto cb = ::DittoFluent::Core::AppController::Instance().onToggleMainWindow) cb();
    }

    void TrayFlyoutWindow::ToggleQueue_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        ctrl.SetQueueMode(!ctrl.IsQueueMode());
        HideFlyout();
    }

    void TrayFlyoutWindow::TogglePause_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        ctrl.Settings().capturePaused = !ctrl.Settings().capturePaused;
        ctrl.Tray().UpdateTrayTooltip(ctrl.Settings().capturePaused);
        ctrl.NotifySettingsChanged();
        HideFlyout();
    }

    void TrayFlyoutWindow::TrimRam_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ::DittoFluent::Core::AppController::Instance().ReclaimIdleMemory();
        HideFlyout();
    }

    void TrayFlyoutWindow::OpenSettings_Click(IInspectable const&, RoutedEventArgs const&)
    {
        HideFlyout();
        if (auto cb = ::DittoFluent::Core::AppController::Instance().onOpenSettingsWindow) cb();
    }

    void TrayFlyoutWindow::ElevateApp_Click(IInspectable const&, RoutedEventArgs const&)
    {
        HideFlyout();
        ::DittoFluent::Core::AppController::Instance().RequestRestartElevated(false);
    }

    void TrayFlyoutWindow::OpenAboutUpdates_Click(IInspectable const&, RoutedEventArgs const&)
    {
        HideFlyout();
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        if (ctrl.onOpenAboutUpdates) ctrl.onOpenAboutUpdates();
        else if (ctrl.onOpenSettingsWindow) ctrl.onOpenSettingsWindow();
    }

    void TrayFlyoutWindow::QuitApp_Click(IInspectable const&, RoutedEventArgs const&)
    {
        HideFlyout();
        if (auto cb = ::DittoFluent::Core::AppController::Instance().onRequestQuit) cb();
    }
}
