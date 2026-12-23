#include "pch.h"
#include "UI/SettingsWindow.xaml.h"
#include "SettingsWindow.g.cpp"

#include "Core/AppController.h"

#include <dwmapi.h>
#include <shellapi.h>
#include <iomanip>
#include <sstream>
#include <thread>

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Media;

namespace winrt::DittoFluent::implementation
{
    SettingsWindow::SettingsWindow()
    {
        InitializeComponent();

        auto windowNative = this->try_as<::IWindowNative>();
        if (windowNative)
        {
            windowNative->get_WindowHandle(&m_hwnd);
        }

        ExtendsContentIntoTitleBar(true);
        SetTitleBar(SettingsTitleBar());

        AppWindow().Resize({ 880, 620 });
        if (m_hwnd)
        {
            DWM_WINDOW_CORNER_PREFERENCE pref = DWMWCP_ROUND;
            DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));
        }

        LoadFromSettings();
        ApplyAppearance();
        RefreshMetrics();
    }

    void SettingsWindow::ApplyAppearance()
    {
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();

        ElementTheme theme = ElementTheme::Default;
        if (s.themeMode == ::DittoFluent::Core::AppThemeMode::Light) theme = ElementTheme::Light;
        else if (s.themeMode == ::DittoFluent::Core::AppThemeMode::Dark) theme = ElementTheme::Dark;
        SettingsRootGrid().RequestedTheme(theme);

        switch (s.backdropMode)
        {
        case ::DittoFluent::Core::BackdropMode::MicaAlt:
        {
            MicaBackdrop b;
            b.Kind(Microsoft::UI::Composition::SystemBackdrops::MicaKind::BaseAlt);
            SystemBackdrop(b);
            break;
        }
        case ::DittoFluent::Core::BackdropMode::Mica:
        {
            MicaBackdrop b;
            b.Kind(Microsoft::UI::Composition::SystemBackdrops::MicaKind::Base);
            SystemBackdrop(b);
            break;
        }
        case ::DittoFluent::Core::BackdropMode::Acrylic:
            SystemBackdrop(DesktopAcrylicBackdrop());
            break;
        default:
            SystemBackdrop(nullptr);
            break;
        }
    }

    void SettingsWindow::RefreshHotkeyButtons()
    {
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();
        auto fmt = [](uint32_t m, uint32_t vk) -> hstring {
            if (vk == 0) return L"Disabled";
            return hstring(::DittoFluent::Core::SettingsManager::FormatHotkeyDisplay(m, vk));
        };
        RecordOpenHotkeyBtn().Content(box_value(m_recordingTarget == L"open" ? L"Press keys…" : fmt(s.hotkeyModifiers, s.hotkeyVk)));
        RecordPlainHotkeyBtn().Content(box_value(m_recordingTarget == L"plain" ? L"Press keys…" : fmt(s.plainPasteModifiers, s.plainPasteVk)));
        RecordQueueHotkeyBtn().Content(box_value(m_recordingTarget == L"queue" ? L"Press keys…" : fmt(s.queuePasteModifiers, s.queuePasteVk)));
    }

    void SettingsWindow::LoadFromSettings()
    {
        m_loading = true;
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();

        RefreshHotkeyButtons();

        PositionModeCombo().SelectedIndex(static_cast<int>(s.positionMode));
        AutoPasteSwitch().IsOn(s.autoPasteOnSelect);
        HideOnDeactivateSwitch().IsOn(s.hideOnDeactivate);
        StartupSwitch().IsOn(s.launchAtStartup);

        ThemeModeCombo().SelectedIndex(static_cast<int>(s.themeMode));
        BackdropModeCombo().SelectedIndex(static_cast<int>(s.backdropMode));
        FontSizeSlider().Value(static_cast<double>(s.fontSize));
        FontSizeValueText().Text(hstring(std::to_wstring(s.fontSize) + L"px"));
        PreviewLinesBox().Value(static_cast<double>(s.previewMaxLines));
        ShowThumbnailsSwitch().IsOn(s.showThumbnails);
        ShowQuickNumbersSwitch().IsOn(s.showQuickNumbers);

        TrimMemorySwitch().IsOn(s.trimMemoryOnHide);
        PngOnlySwitch().IsOn(s.storePngOnlyForImages);
        DeduplicateSwitch().IsOn(s.deduplicateClips);
        MaxClipsBox().Value(static_cast<double>(s.maxClips));
        ExpireDaysBox().Value(static_cast<double>(s.expireDays));

        PrivacyFormatsSwitch().IsOn(s.honorPrivacyFormats);
        AutoExpireSecretsSwitch().IsOn(s.autoExpireSecrets);
        SecretExpireSecondsBox().Value(static_cast<double>(s.secretExpireSeconds));
        ExcludedAppsBox().Text(hstring(s.excludedApps));
        DittoPathBox().Text(hstring(s.dittoSourceDbPath));

        m_loading = false;
    }

    void SettingsWindow::SaveFromControls()
    {
        if (m_loading || !RecordOpenHotkeyBtn() || !FontSizeValueText() || !DittoPathBox() || !AutoExpireSecretsSwitch()) return;
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto& s = ctrl.Settings();

        s.positionMode = static_cast<::DittoFluent::Core::PopupPositionMode>((std::max)(0, PositionModeCombo().SelectedIndex()));
        s.autoPasteOnSelect = AutoPasteSwitch().IsOn();
        s.hideOnDeactivate = HideOnDeactivateSwitch().IsOn();

        bool wantStartup = StartupSwitch().IsOn();
        if (wantStartup != s.launchAtStartup)
        {
            s.launchAtStartup = wantStartup;
            ctrl.SettingsMgr().ApplyStartupRegistration(wantStartup);
        }

        s.themeMode = static_cast<::DittoFluent::Core::AppThemeMode>((std::max)(0, ThemeModeCombo().SelectedIndex()));
        s.backdropMode = static_cast<::DittoFluent::Core::BackdropMode>((std::max)(0, BackdropModeCombo().SelectedIndex()));
        s.fontSize = static_cast<int>(FontSizeSlider().Value());
        FontSizeValueText().Text(hstring(std::to_wstring(s.fontSize) + L"px"));

        if (!std::isnan(PreviewLinesBox().Value()))
            s.previewMaxLines = std::clamp<int>(static_cast<int>(PreviewLinesBox().Value()), 1, 4);
        s.showThumbnails = ShowThumbnailsSwitch().IsOn();
        s.showQuickNumbers = ShowQuickNumbersSwitch().IsOn();

        s.trimMemoryOnHide = TrimMemorySwitch().IsOn();
        s.storePngOnlyForImages = PngOnlySwitch().IsOn();
        s.deduplicateClips = DeduplicateSwitch().IsOn();
        if (!std::isnan(MaxClipsBox().Value()))
            s.maxClips = std::clamp<int>(static_cast<int>(MaxClipsBox().Value()), 50, 25000);
        if (!std::isnan(ExpireDaysBox().Value()))
            s.expireDays = std::clamp<int>(static_cast<int>(ExpireDaysBox().Value()), 0, 3650);

        s.honorPrivacyFormats = PrivacyFormatsSwitch().IsOn();
        s.autoExpireSecrets = AutoExpireSecretsSwitch().IsOn();
        if (!std::isnan(SecretExpireSecondsBox().Value()))
            s.secretExpireSeconds = std::clamp<int>(static_cast<int>(SecretExpireSecondsBox().Value()), 15, 3600);
        s.excludedApps = ExcludedAppsBox().Text().c_str();
        s.dittoSourceDbPath = DittoPathBox().Text().c_str();

        ctrl.NotifySettingsChanged();
    }

    void SettingsWindow::RecordHotkeyBtn_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (auto btn = sender.try_as<Button>())
        {
            auto tag = unbox_value_or<hstring>(btn.Tag(), L"open");
            m_recordingTarget = (m_recordingTarget == tag.c_str()) ? L"" : std::wstring(tag.c_str());
            RefreshHotkeyButtons();
        }
    }

    void SettingsWindow::ClearHotkeyBtn_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (auto btn = sender.try_as<Button>())
        {
            auto tag = std::wstring(unbox_value_or<hstring>(btn.Tag(), L"open").c_str());
            auto& ctrl = ::DittoFluent::Core::AppController::Instance();
            auto& s = ctrl.Settings();
            if (tag == L"open") { s.hotkeyModifiers = 0; s.hotkeyVk = 0; ctrl.Tray().UpdateHotkey(0, 0); OpenHotkeyStatusText().Text(L"Disabled"); }
            else if (tag == L"plain") { s.plainPasteModifiers = 0; s.plainPasteVk = 0; ctrl.Tray().UpdatePlainPasteHotkey(0, 0); PlainHotkeyStatusText().Text(L"Disabled"); }
            else if (tag == L"queue") { s.queuePasteModifiers = 0; s.queuePasteVk = 0; ctrl.Tray().UpdateQueuePasteHotkey(0, 0); QueueHotkeyStatusText().Text(L"Disabled"); }
            m_recordingTarget.clear();
            RefreshHotkeyButtons();
            ctrl.NotifySettingsChanged();
        }
    }

    void SettingsWindow::HotkeyRecorder_KeyDown(IInspectable const&, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e)
    {
        if (m_recordingTarget.empty()) return;

        uint32_t vk = static_cast<uint32_t>(e.Key());
        if (vk == VK_ESCAPE)
        {
            m_recordingTarget.clear();
            RefreshHotkeyButtons();
            e.Handled(true);
            return;
        }
        // Ignore pure modifier presses until main key is pressed
        if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
            vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
            vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
            vk == VK_LWIN || vk == VK_RWIN)
        {
            e.Handled(true);
            return;
        }

        uint32_t mods = 0;
        if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
        if (GetAsyncKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
        if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;
        if ((GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000)) mods |= MOD_WIN;

        // Require at least one modifier unless it's a Function key F1-F12
        if (mods == 0 && !(vk >= VK_F1 && vk <= VK_F12))
        {
            e.Handled(true);
            return;
        }

        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto& s = ctrl.Settings();
        bool ok = false;
        if (m_recordingTarget == L"open")
        {
            ok = ctrl.Tray().UpdateHotkey(mods, vk);
            if (ok) { s.hotkeyModifiers = mods; s.hotkeyVk = vk; }
            OpenHotkeyStatusText().Text(ok ? L"Registered successfully" : L"Conflict — shortcut already in use by another app or Windows");
        }
        else if (m_recordingTarget == L"plain")
        {
            ok = ctrl.Tray().UpdatePlainPasteHotkey(mods, vk);
            if (ok) { s.plainPasteModifiers = mods; s.plainPasteVk = vk; }
            PlainHotkeyStatusText().Text(ok ? L"Registered successfully" : L"Conflict — shortcut already in use");
        }
        else if (m_recordingTarget == L"queue")
        {
            ok = ctrl.Tray().UpdateQueuePasteHotkey(mods, vk);
            if (ok) { s.queuePasteModifiers = mods; s.queuePasteVk = vk; }
            QueueHotkeyStatusText().Text(ok ? L"Registered successfully" : L"Conflict — shortcut already in use");
        }

        m_recordingTarget.clear();
        RefreshHotkeyButtons();
        if (ok) ctrl.NotifySettingsChanged();
        e.Handled(true);
    }

    void SettingsWindow::PopulateLargestClips()
    {
        if (!LargestClipsPanel()) return;
        LargestClipsPanel().Children().Clear();

        auto largest = ::DittoFluent::Core::AppController::Instance().GetLargestClips(12);
        if (largest.empty())
        {
            TextBlock empty;
            empty.Text(L"No clips stored yet.");
            empty.Opacity(0.7);
            LargestClipsPanel().Children().Append(empty);
            return;
        }

        for (const auto& item : largest)
        {
            Border row;
            row.CornerRadius({ 6, 6, 6, 6 });
            row.Padding({ 10, 6, 8, 6 });
            row.Background(Application::Current().Resources().HasKey(box_value(L"ControlFillColorSecondaryBrush"))
                ? Application::Current().Resources().Lookup(box_value(L"ControlFillColorSecondaryBrush")).as<Brush>()
                : SolidColorBrush(Microsoft::UI::Colors::Transparent()));

            Grid g;
            ColumnDefinition c0; c0.Width({ 1.0, GridUnitType::Star });
            ColumnDefinition c1; c1.Width(GridLengthHelper::Auto());
            ColumnDefinition c2; c2.Width(GridLengthHelper::Auto());
            g.ColumnDefinitions().Append(c0);
            g.ColumnDefinitions().Append(c1);
            g.ColumnDefinitions().Append(c2);

            StackPanel info;
            info.VerticalAlignment(VerticalAlignment::Center);
            TextBlock title;
            title.Text(hstring(item.title.size() > 54 ? item.title.substr(0, 54) + L"…" : item.title));
            title.FontSize(12);
            title.TextTrimming(TextTrimming::CharacterEllipsis);

            TextBlock fmt;
            fmt.Text(hstring(item.formats));
            fmt.FontSize(10);
            fmt.Opacity(0.7);

            info.Children().Append(title);
            info.Children().Append(fmt);
            Grid::SetColumn(info, 0);

            std::wostringstream sz;
            if (item.bytes >= 1024 * 1024)
                sz << std::fixed << std::setprecision(2) << (item.bytes / (1024.0 * 1024.0)) << L" MB";
            else
                sz << std::fixed << std::setprecision(1) << (item.bytes / 1024.0) << L" KB";

            TextBlock sizeTxt;
            sizeTxt.Text(hstring(sz.str()));
            sizeTxt.FontSize(12);
            sizeTxt.VerticalAlignment(VerticalAlignment::Center);
            sizeTxt.Margin({ 10, 0, 10, 0 });
            Grid::SetColumn(sizeTxt, 1);

            Button delBtn;
            delBtn.Content(box_value(L"Delete"));
            delBtn.CornerRadius({ 5, 5, 5, 5 });
            delBtn.Padding({ 8, 3, 8, 3 });
            delBtn.FontSize(11);
            int64_t id = item.id;
            auto weakWin = get_weak();
            delBtn.Click([weakWin, id](auto&&, auto&&) {
                ::DittoFluent::Core::AppController::Instance().DeleteClip(id);
                if (auto self = weakWin.get())
                {
                    self->PopulateLargestClips();
                    self->RefreshMetrics();
                }
            });
            Grid::SetColumn(delBtn, 2);

            g.Children().Append(info);
            g.Children().Append(sizeTxt);
            g.Children().Append(delBtn);
            row.Child(g);
            LargestClipsPanel().Children().Append(row);
        }
    }

    void SettingsWindow::RefreshLargestButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        PopulateLargestClips();
    }

    void SettingsWindow::RefreshMetrics()
    {
        auto stats = ::DittoFluent::Core::AppController::Instance().GetPerfStats();
        std::wostringstream ram, db, srch;
        ram << std::fixed << std::setprecision(1) << stats.workingSetMB << L" MB";
        db << std::fixed << std::setprecision(2) << stats.databaseSizeMB << L" MB";
        if (stats.lastSearchMicros < 1000.0)
            srch << static_cast<int>(stats.lastSearchMicros) << L" µs";
        else
            srch << std::fixed << std::setprecision(2) << (stats.lastSearchMicros / 1000.0) << L" ms";

        StatRamText().Text(hstring(ram.str()));
        StatDbSizeText().Text(hstring(db.str()));
        StatClipsText().Text(hstring(std::to_wstring(stats.totalClips)));
        StatSearchText().Text(hstring(srch.str()));
    }

    void SettingsWindow::SettingsNav_SelectionChanged(NavigationView const&, NavigationViewSelectionChangedEventArgs const& args)
    {
        if (m_loading || !SectionGeneral()) return;
        auto item = args.SelectedItemContainer().try_as<NavigationViewItem>();
        if (!item) return;
        auto tag = unbox_value_or<hstring>(item.Tag(), L"general");

        SectionGeneral().Visibility(tag == L"general" ? Visibility::Visible : Visibility::Collapsed);
        SectionAppearance().Visibility(tag == L"appearance" ? Visibility::Visible : Visibility::Collapsed);
        SectionPerformance().Visibility(tag == L"performance" ? Visibility::Visible : Visibility::Collapsed);
        SectionPrivacy().Visibility(tag == L"privacy" ? Visibility::Visible : Visibility::Collapsed);
        SectionData().Visibility(tag == L"data" ? Visibility::Visible : Visibility::Collapsed);
        SectionShortcuts().Visibility(tag == L"shortcuts" ? Visibility::Visible : Visibility::Collapsed);

        if (tag == L"performance")
        {
            RefreshMetrics();
            PopulateLargestClips();
        }
    }

    void SettingsWindow::SettingControl_Changed(IInspectable const&, IInspectable const&) { SaveFromControls(); }
    void SettingsWindow::SliderSetting_Changed(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const&) { SaveFromControls(); }
    void SettingsWindow::NumberSetting_Changed(NumberBox const&, NumberBoxValueChangedEventArgs const&) { SaveFromControls(); }
    void SettingsWindow::ExcludedAppsBox_TextChanged(IInspectable const&, TextChangedEventArgs const&) { SaveFromControls(); }

    void SettingsWindow::RefreshStatsButton_Click(IInspectable const&, RoutedEventArgs const&) { RefreshMetrics(); }

    void SettingsWindow::TrimMemoryButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ::DittoFluent::Core::AppController::Instance().ReclaimIdleMemory();
        RefreshMetrics();
    }

    void SettingsWindow::VacuumDbButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ::DittoFluent::Core::AppController::Instance().VacuumDatabase();
        RefreshMetrics();
    }

    void SettingsWindow::ImportDittoButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        SaveFromControls();
        ImportDittoButton().IsEnabled(false);
        ImportDittoButton().Content(box_value(L"Importing..."));
        ImportResultBar().IsOpen(false);

        auto dispatcher = DispatcherQueue();
        auto weakWin = get_weak();
        ::DittoFluent::Core::AppController::Instance().PostBackgroundWork([weakWin, dispatcher]() {
            auto stats = ::DittoFluent::Core::AppController::Instance().ImportClassicDitto();
            dispatcher.TryEnqueue([weakWin, stats]() {
                if (auto self = weakWin.get())
                {
                    self->ImportDittoButton().IsEnabled(true);
                    self->ImportDittoButton().Content(box_value(L"Import from Ditto.db"));

                    if (!stats.errorMessage.empty())
                    {
                        self->ImportResultBar().Severity(InfoBarSeverity::Error);
                        self->ImportResultBar().Title(L"Import failed");
                        self->ImportResultBar().Message(hstring(stats.errorMessage));
                    }
                    else
                    {
                        std::wostringstream msg;
                        msg << L"Imported " << stats.clipsImported << L" clips and " << stats.groupsImported << L" groups";
                        if (stats.skippedDuplicates > 0)
                            msg << L" (" << stats.skippedDuplicates << L" duplicates skipped)";
                        if (stats.bytesSavedByDedup > 0)
                            msg << L". Saved " << std::fixed << std::setprecision(1)
                                << (stats.bytesSavedByDedup / (1024.0 * 1024.0)) << L" MB by PNG optimization!";

                        self->ImportResultBar().Severity(InfoBarSeverity::Success);
                        self->ImportResultBar().Title(L"Import complete");
                        self->ImportResultBar().Message(hstring(msg.str()));
                    }
                    self->ImportResultBar().IsOpen(true);
                    self->RefreshMetrics();
                }
            });
        });
    }

    void SettingsWindow::OpenDataFolderButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto dir = ::DittoFluent::Core::AppController::Instance().SettingsMgr().DataDirectory();
        ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void SettingsWindow::PurgeHistoryButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ::DittoFluent::Core::AppController::Instance().PurgeNonPinned();
        RefreshMetrics();
    }
}
