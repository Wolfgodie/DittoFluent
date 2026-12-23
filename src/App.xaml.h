#pragma once

#include "App.xaml.g.h"
#include "UI/MainWindow.xaml.h"
#include "UI/SettingsWindow.xaml.h"
#include "UI/TrayFlyoutWindow.xaml.h"

namespace winrt::DittoFluent::implementation
{
    struct App : AppT<App>
    {
        App();
        ~App();

        void OnLaunched(Microsoft::UI::Xaml::LaunchActivatedEventArgs const&);

        void ToggleMainWindow();
        void ShowTrayFlyout(POINT pt);
        void OpenSettingsWindow();
        void RequestQuit();

    private:
        winrt::DittoFluent::MainWindow m_mainWindow{ nullptr };
        winrt::DittoFluent::SettingsWindow m_settingsWindow{ nullptr };
        winrt::DittoFluent::TrayFlyoutWindow m_trayFlyout{ nullptr };
        HANDLE m_singleInstanceMutex = nullptr;
        bool m_isDuplicateInstance = false;
    };
}
