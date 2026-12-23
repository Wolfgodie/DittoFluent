#pragma once

#include "TrayFlyoutWindow.g.h"

namespace winrt::DittoFluent::implementation
{
    struct TrayFlyoutWindow : TrayFlyoutWindowT<TrayFlyoutWindow>
    {
        TrayFlyoutWindow();

        void ShowAtCursor(POINT pt);
        void HideFlyout();
        void AllowRealClose() noexcept { m_allowRealClose = true; }
        void ApplyTheme();

        void FlyoutRoot_KeyDown(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e);
        void OpenMain_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ToggleQueue_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void TogglePause_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void TrimRam_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void OpenSettings_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ElevateApp_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void OpenAboutUpdates_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void QuitApp_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);

    private:
        void RefreshState();

        HWND m_hwnd = nullptr;
        bool m_allowRealClose = false;
    };
}

namespace winrt::DittoFluent::factory_implementation
{
    struct TrayFlyoutWindow : TrayFlyoutWindowT<TrayFlyoutWindow, implementation::TrayFlyoutWindow>
    {
    };
}
