#include "pch.h"
#include "UI/SettingsWindow.xaml.h"
#include "SettingsWindow.g.cpp"

#include "Core/AppController.h"
#include "Core/OcrAndSyntax.h"
#include "Models/ClipItemViewModel.h"

#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shobjidl.h>
#include <winrt/Microsoft.UI.Composition.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <iomanip>
#include <sstream>

#pragma comment(lib, "comdlg32.lib")

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Media;

namespace winrt::DittoFluent::implementation
{
    namespace
    {
        int SegmentsToComboIndex(int segs)
        {
            if (segs <= 4) return 0;
            if (segs <= 8) return 1;
            if (segs <= 12) return 2;
            return 3;
        }

        int ComboIndexToSegments(int idx)
        {
            switch (idx)
            {
            case 0: return 4;
            case 1: return 8;
            case 2: return 12;
            default: return 16;
            }
        }

        std::wstring FormatBytesPretty(int64_t bytes)
        {
            std::wostringstream oss;
            if (bytes < 1024)
                oss << bytes << L" B";
            else if (bytes < 1024 * 1024)
                oss << std::fixed << std::setprecision(1) << (bytes / 1024.0) << L" KB";
            else
                oss << std::fixed << std::setprecision(2) << (bytes / (1024.0 * 1024.0)) << L" MB";
            return oss.str();
        }

        std::wstring FormatEtaPretty(double secs)
        {
            if (secs <= 0.0 || secs > 86400.0) return L"";
            int s = static_cast<int>(secs + 0.5);
            if (s < 60) return std::to_wstring(s) + L"s";
            int m = s / 60;
            int r = s % 60;
            return std::to_wstring(m) + L"m " + std::to_wstring(r) + L"s";
        }
    }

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

        AppWindow().Resize({ 980, 700 });
        if (m_hwnd)
        {
            DWM_WINDOW_CORNER_PREFERENCE pref = DWMWCP_ROUND;
            DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));

            wchar_t exePath[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exePath, MAX_PATH);
            std::wstring p(exePath);
            auto pos = p.find_last_of(L"\\/");
            if (pos != std::wstring::npos)
            {
                m_installDir = p.substr(0, pos);
                auto ico = m_installDir + L"\\Assets\\app.ico";
                if (GetFileAttributesW(ico.c_str()) != INVALID_FILE_ATTRIBUTES)
                    AppWindow().SetIcon(ico);
            }
        }

        // Hook live multi-segment download progress updates onto our UI thread
        auto dispatcher = DispatcherQueue();
        auto weakWin = get_weak();
        ::DittoFluent::Core::AppController::Instance().Updater().onProgressChanged =
            [weakWin, dispatcher](const ::DittoFluent::Core::UpdateProgress& prog) {
                dispatcher.TryEnqueue([weakWin, prog]() {
                    if (auto self = weakWin.get())
                        self->ApplyUpdateProgressUi(prog);
                });
            };
        ::DittoFluent::Core::AppController::Instance().Ai().onDownloadProgress =
            [weakWin, dispatcher](const ::DittoFluent::Core::UpdateProgress& prog) {
                dispatcher.TryEnqueue([weakWin, prog]() {
                    if (auto self = weakWin.get())
                        self->ApplyAiDownloadProgressUi(prog);
                });
            };

        Closed([this](auto&&, auto&&) {
            if (m_textSaveTimer && m_textSaveTimer.IsRunning())
            {
                m_textSaveTimer.Stop();
                SaveFromControls();
            }
            ::DittoFluent::Core::AppController::Instance().Updater().onProgressChanged = nullptr;
            ::DittoFluent::Core::AppController::Instance().Ai().onDownloadProgress = nullptr;
        });

        PopulateOcrLanguages();
        LoadFromSettings();
        PopulateAboutSection();
        RefreshAiSectionUi();
        ApplyAppearance();
        RefreshMetrics();
        RefreshUpdateUiFromState();
    }

    void SettingsWindow::SelectSection(hstring const& tag)
    {
        if (!SettingsNav()) return;
        if (tag == L"general") SettingsNav().SelectedItem(NavGeneral());
        else if (tag == L"shortcuts") SettingsNav().SelectedItem(NavShortcuts());
        else if (tag == L"appearance") SettingsNav().SelectedItem(NavAppearance());
        else if (tag == L"performance") SettingsNav().SelectedItem(NavPerformance());
        else if (tag == L"privacy") SettingsNav().SelectedItem(NavPrivacy());
        else if (tag == L"data") SettingsNav().SelectedItem(NavData());
        else if (tag == L"ai") SettingsNav().SelectedItem(NavAi());
        else if (tag == L"about") SettingsNav().SelectedItem(NavAbout());
    }

    void SettingsWindow::ApplyAppearance()
    {
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();

        ElementTheme theme = ElementTheme::Default;
        if (s.themeMode == ::DittoFluent::Core::AppThemeMode::Light) theme = ElementTheme::Light;
        else if (s.themeMode == ::DittoFluent::Core::AppThemeMode::Dark) theme = ElementTheme::Dark;
        SettingsRootGrid().RequestedTheme(theme);

        int desiredBackdrop = static_cast<int>(s.backdropMode);
        if (desiredBackdrop == m_appliedBackdropMode) return;
        m_appliedBackdropMode = desiredBackdrop;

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
        auto setBtn = [&](Button const& btn, const wchar_t* tag, uint32_t m, uint32_t vk) {
            if (!btn) return;
            btn.Content(box_value(m_recordingTarget == tag ? L"Press keys…" : fmt(m, vk)));
        };

        setBtn(RecordOpenHotkeyBtn(), L"open", s.hotkeyModifiers, s.hotkeyVk);
        setBtn(RecordPlainHotkeyBtn(), L"plain", s.plainPasteModifiers, s.plainPasteVk);
        setBtn(RecordQueueHotkeyBtn(), L"queue", s.queuePasteModifiers, s.queuePasteVk);

        setBtn(RecordKbPasteBtn(), L"kb_paste", s.kbPaste.mods, s.kbPaste.vk);
        setBtn(RecordKbPastePlainBtn(), L"kb_paste_plain", s.kbPastePlain.mods, s.kbPastePlain.vk);
        setBtn(RecordKbPreviewBtn(), L"kb_preview", s.kbTogglePreview.mods, s.kbTogglePreview.vk);
        setBtn(RecordKbPinBtn(), L"kb_pin", s.kbTogglePin.mods, s.kbTogglePin.vk);
        setBtn(RecordKbEditBtn(), L"kb_edit", s.kbEditClip.mods, s.kbEditClip.vk);
        setBtn(RecordKbDeleteBtn(), L"kb_delete", s.kbDeleteClip.mods, s.kbDeleteClip.vk);
        setBtn(RecordKbSearchBtn(), L"kb_search", s.kbFocusSearch.mods, s.kbFocusSearch.vk);
        setBtn(RecordKbSettingsBtn(), L"kb_settings", s.kbOpenSettings.mods, s.kbOpenSettings.vk);
        setBtn(RecordKbQueueBtn(), L"kb_queue", s.kbAddToQueue.mods, s.kbAddToQueue.vk);
        setBtn(RecordKbOcrBtn(), L"kb_ocr", s.kbOcrImage.mods, s.kbOcrImage.vk);
        setBtn(RecordKbGroupBtn(), L"kb_group", s.kbNewGroup.mods, s.kbNewGroup.vk);
    }

    void SettingsWindow::LoadFromSettings()
    {
        m_loading = true;
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();

        RefreshHotkeyButtons();

        PositionModeCombo().SelectedIndex(std::clamp<int>(static_cast<int>(s.positionMode), 0, 3));
        AutoPasteSwitch().IsOn(s.autoPasteOnSelect);
        PasteDelayBox().Value(static_cast<double>(s.pasteDelayMs));
        HideOnDeactivateSwitch().IsOn(s.hideOnDeactivate);
        StartupSwitch().IsOn(s.launchAtStartup);

        bool isElev = ::DittoFluent::Core::AppController::Instance().IsRunningElevated();
        RunElevatedSwitch().IsOn(isElev || s.runElevated);
        ElevatedModeBadge().Visibility(isElev ? Visibility::Visible : Visibility::Collapsed);
        if (isElev)
        {
            ElevatedStatusText().Text(
                L"Active — running as Administrator. DittoFluent can paste automatically into every Windows app, including Admin terminals, Task Manager & Registry Editor.");
        }
        else
        {
            ElevatedStatusText().Text(
                L"Enable to paste automatically into Administrator apps just like Windows Clipboard. Approves UAC once and registers a zero-UAC elevated login task.");
        }

        LeftClickActionCombo().SelectedIndex(std::clamp<int>(static_cast<int>(s.leftClickAction), 0, 8));
        DoubleClickActionCombo().SelectedIndex(std::clamp<int>(static_cast<int>(s.doubleClickAction), 0, 8));
        MiddleClickActionCombo().SelectedIndex(std::clamp<int>(static_cast<int>(s.middleClickAction), 0, 8));

        ThemeModeCombo().SelectedIndex(static_cast<int>(s.themeMode));
        BackdropModeCombo().SelectedIndex(static_cast<int>(s.backdropMode));
        CardDensityCombo().SelectedIndex(std::clamp<int>(static_cast<int>(s.cardDensity), 0, 3));
        FontSizeSlider().Value(static_cast<double>(s.fontSize));
        FontSizeValueText().Text(hstring(std::to_wstring(s.fontSize) + L"px"));
        PreviewLinesBox().Value(static_cast<double>(s.previewMaxLines));
        ShowThumbnailsSwitch().IsOn(s.showThumbnails);
        ShowQuickNumbersSwitch().IsOn(s.showQuickNumbers);
        HoverPreviewSwitch().IsOn(s.hoverUpdatesPreview);
        EntranceAnimSwitch().IsOn(s.enableEntranceAnimation);
        TimeGroupHeadersSwitch().IsOn(s.showTimeGroupHeaders);
        TintColorTagCardsSwitch().IsOn(s.tintColorTagCards);

        TrimMemorySwitch().IsOn(s.trimMemoryOnHide);
        PngOnlySwitch().IsOn(s.storePngOnlyForImages);
        DeduplicateSwitch().IsOn(s.deduplicateClips);
        MaxClipsBox().Value(static_cast<double>(s.maxClips));
        ExpireDaysBox().Value(static_cast<double>(s.expireDays));

        PrivacyFormatsSwitch().IsOn(s.honorPrivacyFormats);
        AutoExpireSecretsSwitch().IsOn(s.autoExpireSecrets);
        SecretExpireSecondsBox().Value(static_cast<double>(s.secretExpireSeconds));
        ExcludedAppsBox().Text(hstring(s.excludedApps));
        PlainTextAppsBox().Text(hstring(s.plainTextApps));
        ShiftInsertAppsBox().Text(hstring(s.shiftInsertApps));
        AutoGroupRulesBox().Text(hstring(s.autoGroupRules));
        DittoPathBox().Text(hstring(s.dittoSourceDbPath));
        AutoBackupsSwitch().IsOn(s.enableAutoBackups);
        EnableCloudSyncSwitch().IsOn(s.enableCloudSync);
        SyncFolderPathBox().Text(hstring(s.syncFolderPath));
        SyncPassphraseBox().Password(hstring(s.syncPassphrase));
        bool portable = ::DittoFluent::Core::AppController::Instance().SettingsMgr().IsPortableMode();
        PortableModeStatusText().Text(portable
            ? hstring(L"Portable Mode ACTIVE — storing database & settings in " + ::DittoFluent::Core::AppController::Instance().SettingsMgr().DataDirectory())
            : L"Standard install mode · Place an empty portable.flag file beside DittoFluent.exe for self-contained USB portable mode.");

        UpdateFrequencyCombo().SelectedIndex(std::clamp<int>(static_cast<int>(s.updateFrequency), 0, 5));
        DownloadSegmentsCombo().SelectedIndex(SegmentsToComboIndex(s.downloadSegments));
        AutoDownloadUpdatesSwitch().IsOn(s.autoDownloadUpdates);

        // Enhanced OCR & Offline AI controls
        EnhancedOcrSwitch().IsOn(s.enableEnhancedOcr);
        AutoOcrIndexSwitch().IsOn(s.enableAutoOcrIndex);
        int langSelIdx = 0;
        for (size_t i = 0; i < m_ocrLangTags.size(); ++i)
            if (m_ocrLangTags[i] == s.ocrLanguageTag) { langSelIdx = static_cast<int>(i); break; }
        if (OcrLanguageCombo().Items().Size() > 0)
            OcrLanguageCombo().SelectedIndex(langSelIdx);

        EnableOfflineAiSwitch().IsOn(s.enableOfflineAi);
        EnableSemanticSearchSwitch().IsOn(s.enableSemanticSearch);
        PreviewBeforeSmartPasteSwitch().IsOn(s.previewBeforeSmartPaste);
        PreferGpuSwitch().IsOn(s.preferGpuAcceleration);
        AiIdleUnloadBox().Value(static_cast<double>(s.aiIdleUnloadSeconds));
        int tierComboIdx = (s.aiModelTier == ::DittoFluent::Core::AiModelTier::CustomGguf) ? 3
            : std::clamp<int>(static_cast<int>(s.aiModelTier), 0, 2);
        AiModelTierCombo().SelectedIndex(tierComboIdx);
        CustomGgufPathBox().Text(hstring(s.customGgufPath));
        AiStoragePathBox().Text(hstring(::DittoFluent::Core::AppController::Instance().Ai().AiRootDir()));

        m_loading = false;
    }

    void SettingsWindow::SaveFromControls()
    {
        if (m_loading || !RecordOpenHotkeyBtn() || !FontSizeValueText() || !DittoPathBox() ||
            !AutoExpireSecretsSwitch() || !LeftClickActionCombo() || !UpdateFrequencyCombo() ||
            !DownloadSegmentsCombo() || !CardDensityCombo() || !AutoDownloadUpdatesSwitch() ||
            !PasteDelayBox() || !HoverPreviewSwitch() || !AutoGroupRulesBox() ||
            !TimeGroupHeadersSwitch() || !TintColorTagCardsSwitch() || !AutoBackupsSwitch() ||
            !EnableCloudSyncSwitch() || !SyncFolderPathBox() || !SyncPassphraseBox() ||
            !EnhancedOcrSwitch() || !OcrLanguageCombo() || !EnableOfflineAiSwitch() || !AiModelTierCombo())
            return;

        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto& s = ctrl.Settings();

        s.positionMode = static_cast<::DittoFluent::Core::PopupPositionMode>(std::clamp<int>(PositionModeCombo().SelectedIndex(), 0, 3));
        s.autoPasteOnSelect = AutoPasteSwitch().IsOn();
        if (!std::isnan(PasteDelayBox().Value()))
            s.pasteDelayMs = std::clamp<int>(static_cast<int>(PasteDelayBox().Value()), 10, 300);
        s.hideOnDeactivate = HideOnDeactivateSwitch().IsOn();

        bool wantStartup = StartupSwitch().IsOn();
        if (wantStartup != s.launchAtStartup)
        {
            s.launchAtStartup = wantStartup;
            ctrl.SettingsMgr().ApplyStartupRegistration(wantStartup, s.runElevated && ctrl.IsRunningElevated());
        }

        s.leftClickAction = static_cast<::DittoFluent::Core::MouseClickAction>(std::clamp<int>(LeftClickActionCombo().SelectedIndex(), 0, 8));
        s.doubleClickAction = static_cast<::DittoFluent::Core::MouseClickAction>(std::clamp<int>(DoubleClickActionCombo().SelectedIndex(), 0, 8));
        s.middleClickAction = static_cast<::DittoFluent::Core::MouseClickAction>(std::clamp<int>(MiddleClickActionCombo().SelectedIndex(), 0, 8));

        s.themeMode = static_cast<::DittoFluent::Core::AppThemeMode>(std::max<int>(0, ThemeModeCombo().SelectedIndex()));
        s.backdropMode = static_cast<::DittoFluent::Core::BackdropMode>(std::max<int>(0, BackdropModeCombo().SelectedIndex()));
        s.cardDensity = static_cast<::DittoFluent::Core::CardDensity>(std::clamp<int>(CardDensityCombo().SelectedIndex(), 0, 3));
        s.fontSize = static_cast<int>(FontSizeSlider().Value());
        FontSizeValueText().Text(hstring(std::to_wstring(s.fontSize) + L"px"));

        if (!std::isnan(PreviewLinesBox().Value()))
            s.previewMaxLines = std::clamp<int>(static_cast<int>(PreviewLinesBox().Value()), 1, 4);
        s.showThumbnails = ShowThumbnailsSwitch().IsOn();
        s.showQuickNumbers = ShowQuickNumbersSwitch().IsOn();
        s.hoverUpdatesPreview = HoverPreviewSwitch().IsOn();
        s.enableEntranceAnimation = EntranceAnimSwitch().IsOn();
        s.showTimeGroupHeaders = TimeGroupHeadersSwitch().IsOn();
        s.tintColorTagCards = TintColorTagCardsSwitch().IsOn();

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
        s.plainTextApps = PlainTextAppsBox().Text().c_str();
        s.shiftInsertApps = ShiftInsertAppsBox().Text().c_str();
        s.autoGroupRules = AutoGroupRulesBox().Text().c_str();
        s.dittoSourceDbPath = DittoPathBox().Text().c_str();
        s.enableAutoBackups = AutoBackupsSwitch().IsOn();
        s.enableCloudSync = EnableCloudSyncSwitch().IsOn();
        s.syncFolderPath = SyncFolderPathBox().Text().c_str();
        s.syncPassphrase = SyncPassphraseBox().Password().c_str();

        s.updateFrequency = static_cast<::DittoFluent::Core::UpdateCheckFrequency>(std::clamp<int>(UpdateFrequencyCombo().SelectedIndex(), 0, 5));
        s.downloadSegments = ComboIndexToSegments(DownloadSegmentsCombo().SelectedIndex());
        s.autoDownloadUpdates = AutoDownloadUpdatesSwitch().IsOn();

        s.enableEnhancedOcr = EnhancedOcrSwitch().IsOn();
        s.enableAutoOcrIndex = AutoOcrIndexSwitch().IsOn();
        int ocrIdx = OcrLanguageCombo().SelectedIndex();
        if (ocrIdx >= 0 && static_cast<size_t>(ocrIdx) < m_ocrLangTags.size())
            s.ocrLanguageTag = m_ocrLangTags[static_cast<size_t>(ocrIdx)];
        s.enableOfflineAi = EnableOfflineAiSwitch().IsOn();
        s.enableSemanticSearch = EnableSemanticSearchSwitch().IsOn();
        s.previewBeforeSmartPaste = PreviewBeforeSmartPasteSwitch().IsOn();
        s.preferGpuAcceleration = PreferGpuSwitch().IsOn();
        if (!std::isnan(AiIdleUnloadBox().Value()))
            s.aiIdleUnloadSeconds = std::clamp<int>(static_cast<int>(AiIdleUnloadBox().Value()), 30, 300);
        int rawTierIdx = std::clamp<int>(AiModelTierCombo().SelectedIndex(), 0, 3);
        s.aiModelTier = (rawTierIdx == 3)
            ? ::DittoFluent::Core::AiModelTier::CustomGguf
            : static_cast<::DittoFluent::Core::AiModelTier>(rawTierIdx);
        s.customGgufPath = CustomGgufPathBox().Text().c_str();

        ctrl.NotifySettingsChanged();
        RefreshAiSectionUi();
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
            else if (tag == L"kb_paste") s.kbPaste = { 0, 0 };
            else if (tag == L"kb_paste_plain") s.kbPastePlain = { 0, 0 };
            else if (tag == L"kb_preview") s.kbTogglePreview = { 0, 0 };
            else if (tag == L"kb_pin") s.kbTogglePin = { 0, 0 };
            else if (tag == L"kb_edit") s.kbEditClip = { 0, 0 };
            else if (tag == L"kb_delete") s.kbDeleteClip = { 0, 0 };
            else if (tag == L"kb_search") s.kbFocusSearch = { 0, 0 };
            else if (tag == L"kb_settings") s.kbOpenSettings = { 0, 0 };
            else if (tag == L"kb_queue") s.kbAddToQueue = { 0, 0 };
            else if (tag == L"kb_ocr") s.kbOcrImage = { 0, 0 };
            else if (tag == L"kb_group") s.kbNewGroup = { 0, 0 };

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

        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto& s = ctrl.Settings();

        bool isGlobal = (m_recordingTarget == L"open" || m_recordingTarget == L"plain" || m_recordingTarget == L"queue");
        if (isGlobal)
        {
            // Global hotkeys require at least one modifier unless F1-F12
            if (mods == 0 && !(vk >= VK_F1 && vk <= VK_F12))
            {
                e.Handled(true);
                return;
            }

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
            return;
        }

        // In-app keyboard shortcuts allow single keys (Enter, Space, Delete, F1..F12) OR any modifier combo
        // Detect and automatically resolve conflicts with other in-app shortcuts!
        ::DittoFluent::Core::KeyBinding kb{ mods, vk };
        struct Slot { const wchar_t* tag; const wchar_t* label; ::DittoFluent::Core::KeyBinding* ptr; };
        Slot slots[] = {
            { L"kb_paste", L"Paste selected clip", &s.kbPaste },
            { L"kb_paste_plain", L"Paste as plain text", &s.kbPastePlain },
            { L"kb_preview", L"Toggle preview side panel", &s.kbTogglePreview },
            { L"kb_pin", L"Pin or unpin clip", &s.kbTogglePin },
            { L"kb_edit", L"Edit clip & alias", &s.kbEditClip },
            { L"kb_delete", L"Delete selected clip(s)", &s.kbDeleteClip },
            { L"kb_search", L"Focus search bar", &s.kbFocusSearch },
            { L"kb_settings", L"Open Settings", &s.kbOpenSettings },
            { L"kb_queue", L"Add selected clip(s) to queue", &s.kbAddToQueue },
            { L"kb_ocr", L"Extract text from image (OCR)", &s.kbOcrImage },
            { L"kb_group", L"Create new clip group", &s.kbNewGroup }
        };

        std::wstring targetLabel, conflictLabel;
        for (auto& sl : slots)
        {
            if (m_recordingTarget == sl.tag)
            {
                targetLabel = sl.label;
                *sl.ptr = kb;
            }
            else if (sl.ptr->vk == kb.vk && sl.ptr->mods == kb.mods)
            {
                conflictLabel = sl.label;
                *sl.ptr = { 0, 0 };
            }
        }

        if (!conflictLabel.empty())
        {
            auto disp = ::DittoFluent::Core::SettingsManager::FormatHotkeyDisplay(mods, vk);
            ShortcutConflictInfoBar().Title(L"Shortcut conflict resolved");
            ShortcutConflictInfoBar().Message(hstring(disp + L" was reassigned from \"" + conflictLabel + L"\" to \"" + targetLabel + L"\"."));
            ShortcutConflictInfoBar().IsOpen(true);
        }
        else
        {
            ShortcutConflictInfoBar().IsOpen(false);
        }

        m_recordingTarget.clear();
        RefreshHotkeyButtons();
        ctrl.NotifySettingsChanged();
        e.Handled(true);
    }

    void SettingsWindow::ResetShortcutsButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        ctrl.SettingsMgr().ResetShortcutsToDefaults();
        const auto& s = ctrl.Settings();
        ctrl.Tray().UpdateHotkey(s.hotkeyModifiers, s.hotkeyVk);
        ctrl.Tray().UpdatePlainPasteHotkey(s.plainPasteModifiers, s.plainPasteVk);
        ctrl.Tray().UpdateQueuePasteHotkey(s.queuePasteModifiers, s.queuePasteVk);
        m_recordingTarget.clear();
        LoadFromSettings();
        OpenHotkeyStatusText().Text(L"Restored to default");
        PlainHotkeyStatusText().Text(L"Restored to default");
        QueueHotkeyStatusText().Text(L"Restored to default");
        ctrl.NotifySettingsChanged();
    }

    void SettingsWindow::PopulateAboutSection()
    {
        if (!AboutVersionBadgeText()) return;
        AboutVersionBadgeText().Text(hstring(std::wstring(L"v") + ::DittoFluent::Core::kAppVersion));
        AboutPublisherText().Text(::DittoFluent::Core::kAppPublisher);
        AboutVersionDetailText().Text(hstring(std::wstring(::DittoFluent::Core::kAppVersion) + L" (x64 · Native C++20 / C++/WinRT)"));
        AboutLicenseText().Text(::DittoFluent::Core::kAppLicense);
        AboutInstallPathText().Text(hstring(m_installDir.empty() ? L"Unknown" : m_installDir));
        AboutDataPathText().Text(hstring(::DittoFluent::Core::AppController::Instance().SettingsMgr().DataDirectory()));

        bool writable = !m_installDir.empty() && ::DittoFluent::Core::UpdateManager::IsDirectoryWritable(m_installDir);
        if (writable)
        {
            UpdateElevationHintText().Text(
                L"Seamless install: Installed in a user-writable folder, so updates install and restart automatically with zero UAC prompts.");
        }
        else
        {
            UpdateElevationHintText().Text(
                L"Protected install folder detected: Installing an update will request Windows administrator approval before restarting automatically.");
        }
    }

    void SettingsWindow::RefreshUpdateUiFromState()
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        int64_t lastCheck = ctrl.Settings().lastUpdateCheckEpoch;
        if (lastCheck > 0)
        {
            LastUpdateCheckText().Text(L"Last checked: " + ClipItemViewModel::FormatExactDateTime(lastCheck));
        }
        else
        {
            LastUpdateCheckText().Text(L"Last checked: Never");
        }

        auto info = ctrl.Updater().GetLastReleaseInfo();
        if (info.checkSucceeded)
            ApplyReleaseInfoUi(info);

        auto prog = ctrl.Updater().GetProgress();
        if (prog.state != ::DittoFluent::Core::UpdateDownloadState::Idle)
            ApplyUpdateProgressUi(prog);
    }

    void SettingsWindow::ApplyReleaseInfoUi(const ::DittoFluent::Core::UpdateReleaseInfo& info)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        int64_t lastCheck = ctrl.Settings().lastUpdateCheckEpoch;
        if (lastCheck > 0)
            LastUpdateCheckText().Text(L"Last checked: " + ClipItemViewModel::FormatExactDateTime(lastCheck));

        if (!info.checkSucceeded)
        {
            UpdateReleasePanel().Visibility(Visibility::Collapsed);
            UpdateStatusInfoBar().Severity(InfoBarSeverity::Error);
            UpdateStatusInfoBar().Title(L"Update check failed");
            UpdateStatusInfoBar().Message(hstring(info.errorMessage.empty() ? L"Could not reach GitHub Releases." : info.errorMessage));
            UpdateStatusInfoBar().IsOpen(true);
            return;
        }

        if (!info.updateAvailable)
        {
            UpdateReleasePanel().Visibility(Visibility::Collapsed);
            UpdateStatusInfoBar().Severity(InfoBarSeverity::Success);
            UpdateStatusInfoBar().Title(L"You're up to date");
            UpdateStatusInfoBar().Message(hstring(L"DittoFluent v" + std::wstring(::DittoFluent::Core::kAppVersion) + L" is the latest release (latest on GitHub: v" + info.latestVersion + L")."));
            UpdateStatusInfoBar().IsOpen(true);
            return;
        }

        UpdateStatusInfoBar().Severity(InfoBarSeverity::Informational);
        UpdateStatusInfoBar().Title(hstring(L"New version available: v" + info.latestVersion));
        UpdateStatusInfoBar().Message(L"Click Download Update to fetch the release using multi-segment acceleration.");
        UpdateStatusInfoBar().IsOpen(true);

        UpdateReleaseTitleText().Text(hstring(info.releaseTitle.empty() ? (L"DittoFluent v" + info.latestVersion) : info.releaseTitle));
        std::wstring meta = info.assetName;
        if (info.assetSizeBytes > 0) meta += L" · " + FormatBytesPretty(info.assetSizeBytes);
        UpdateReleaseMetaText().Text(hstring(meta));
        UpdateReleaseNotesText().Text(hstring(info.releaseNotes.empty() ? L"See GitHub Releases for full changelog." : info.releaseNotes));
        UpdateReleasePanel().Visibility(Visibility::Visible);
    }

    void SettingsWindow::ApplyUpdateProgressUi(const ::DittoFluent::Core::UpdateProgress& prog)
    {
        using S = ::DittoFluent::Core::UpdateDownloadState;

        if (prog.state == S::Checking)
        {
            CheckUpdatesButton().IsEnabled(false);
            CheckUpdatesButton().Content(box_value(L"Checking…"));
            return;
        }
        CheckUpdatesButton().IsEnabled(true);
        CheckUpdatesButton().Content(box_value(L"Check for Updates"));

        if (prog.state == S::Idle || prog.state == S::UpToDate || prog.state == S::UpdateAvailable)
        {
            UpdateDownloadPanel().Visibility(Visibility::Collapsed);
            return;
        }

        if (prog.state == S::Cancelled)
        {
            UpdateDownloadPanel().Visibility(Visibility::Collapsed);
            DownloadUpdateButton().IsEnabled(true);
            UpdateStatusInfoBar().Severity(InfoBarSeverity::Warning);
            UpdateStatusInfoBar().Title(L"Download cancelled");
            UpdateStatusInfoBar().Message(L"Partial update files have been removed.");
            UpdateStatusInfoBar().IsOpen(true);
            return;
        }

        if (prog.state == S::Error)
        {
            UpdateDownloadPanel().Visibility(Visibility::Visible);
            UpdateProgressStatusText().Text(hstring(prog.statusText.empty() ? L"Download error" : prog.statusText));
            PauseResumeDownloadButton().Content(box_value(L"Resume"));
            PauseResumeDownloadButton().Visibility(Visibility::Visible);
            CancelDownloadButton().Visibility(Visibility::Visible);
            InstallUpdateButton().Visibility(Visibility::Collapsed);
            DownloadUpdateButton().IsEnabled(true);
            return;
        }

        UpdateDownloadPanel().Visibility(Visibility::Visible);
        UpdateProgressStatusText().Text(hstring(prog.statusText));

        double pct = 0.0;
        if (prog.totalBytes > 0)
            pct = std::clamp<double>((static_cast<double>(prog.downloadedBytes) * 100.0) / static_cast<double>(prog.totalBytes), 0.0, 100.0);
        UpdateProgressBar().IsIndeterminate(prog.totalBytes <= 0 && prog.state == S::Downloading);
        UpdateProgressBar().Value(pct);

        std::wostringstream pctTxt;
        pctTxt << std::fixed << std::setprecision(1) << pct << L"%";
        UpdateProgressPercentText().Text(hstring(pctTxt.str()));

        std::wostringstream det;
        det << FormatBytesPretty(prog.downloadedBytes);
        if (prog.totalBytes > 0) det << L" / " << FormatBytesPretty(prog.totalBytes);
        if (prog.state == S::Downloading && prog.speedBytesPerSec > 1024.0)
        {
            det << L" · " << FormatBytesPretty(static_cast<int64_t>(prog.speedBytesPerSec)) << L"/s";
            if (prog.activeSegments > 0) det << L" · " << prog.activeSegments << L" streams";
            auto eta = FormatEtaPretty(prog.etaSeconds);
            if (!eta.empty()) det << L" · ETA " << eta;
        }
        UpdateProgressDetailsText().Text(hstring(det.str()));

        if (prog.state == S::Downloading)
        {
            DownloadUpdateButton().IsEnabled(false);
            PauseResumeDownloadButton().Content(box_value(L"Pause"));
            PauseResumeDownloadButton().Visibility(Visibility::Visible);
            CancelDownloadButton().Visibility(Visibility::Visible);
            InstallUpdateButton().Visibility(Visibility::Collapsed);
        }
        else if (prog.state == S::Paused)
        {
            DownloadUpdateButton().IsEnabled(false);
            PauseResumeDownloadButton().Content(box_value(L"Resume"));
            PauseResumeDownloadButton().Visibility(Visibility::Visible);
            CancelDownloadButton().Visibility(Visibility::Visible);
            InstallUpdateButton().Visibility(Visibility::Collapsed);
        }
        else if (prog.state == S::ReadyToInstall)
        {
            DownloadUpdateButton().IsEnabled(false);
            PauseResumeDownloadButton().Visibility(Visibility::Collapsed);
            CancelDownloadButton().Visibility(Visibility::Visible);
            InstallUpdateButton().Visibility(Visibility::Visible);
            UpdateStatusInfoBar().Severity(InfoBarSeverity::Success);
            UpdateStatusInfoBar().Title(L"Update ready to install");
            UpdateStatusInfoBar().Message(L"Click Install & Restart Now to apply the update seamlessly.");
            UpdateStatusInfoBar().IsOpen(true);
        }
        else if (prog.state == S::Installing)
        {
            PauseResumeDownloadButton().Visibility(Visibility::Collapsed);
            CancelDownloadButton().Visibility(Visibility::Collapsed);
            InstallUpdateButton().IsEnabled(false);
            InstallUpdateButton().Content(box_value(L"Restarting…"));
        }
    }

    void SettingsWindow::OpenRepoButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShellExecuteW(nullptr, L"open", ::DittoFluent::Core::kAppRepoUrl, nullptr, nullptr, SW_SHOWNORMAL);
    }

    void SettingsWindow::OpenReleasesButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        std::wstring url = std::wstring(::DittoFluent::Core::kAppRepoUrl) + L"/releases";
        ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void SettingsWindow::OpenIssuesButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        std::wstring url = std::wstring(::DittoFluent::Core::kAppRepoUrl) + L"/issues";
        ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void SettingsWindow::OpenInstallFolderButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_installDir.empty())
            ShellExecuteW(nullptr, L"open", m_installDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void SettingsWindow::CheckUpdatesButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        CheckUpdatesButton().IsEnabled(false);
        CheckUpdatesButton().Content(box_value(L"Checking…"));
        UpdateStatusInfoBar().IsOpen(false);

        auto dispatcher = DispatcherQueue();
        auto weakWin = get_weak();
        ::DittoFluent::Core::AppController::Instance().TriggerManualUpdateCheck(
            [weakWin, dispatcher](::DittoFluent::Core::UpdateReleaseInfo info) {
                dispatcher.TryEnqueue([weakWin, info]() {
                    if (auto self = weakWin.get())
                    {
                        self->CheckUpdatesButton().IsEnabled(true);
                        self->CheckUpdatesButton().Content(box_value(L"Check for Updates"));
                        self->ApplyReleaseInfoUi(info);
                    }
                });
            });
    }

    void SettingsWindow::DownloadUpdateButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto info = ctrl.Updater().GetLastReleaseInfo();
        if (info.assetDownloadUrl.empty()) return;
        DownloadUpdateButton().IsEnabled(false);
        ctrl.Updater().StartDownload(info, ctrl.Settings().downloadSegments);
    }

    void SettingsWindow::PauseResumeDownloadButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& upd = ::DittoFluent::Core::AppController::Instance().Updater();
        auto st = upd.GetProgress().state;
        if (st == ::DittoFluent::Core::UpdateDownloadState::Downloading)
        {
            upd.PauseDownload();
        }
        else if (st == ::DittoFluent::Core::UpdateDownloadState::Paused || st == ::DittoFluent::Core::UpdateDownloadState::Error)
        {
            upd.ResumeDownload();
        }
    }

    void SettingsWindow::CancelDownloadButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ::DittoFluent::Core::AppController::Instance().Updater().CancelDownload();
    }

    void SettingsWindow::InstallUpdateButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        std::wstring err;
        if (ctrl.Updater().LaunchInstallerAndPrepareQuit(err))
        {
            if (ctrl.onRequestQuit) ctrl.onRequestQuit();
        }
        else
        {
            UpdateStatusInfoBar().Severity(InfoBarSeverity::Error);
            UpdateStatusInfoBar().Title(L"Install could not start");
            UpdateStatusInfoBar().Message(hstring(err.empty() ? L"Failed to launch updater script." : err));
            UpdateStatusInfoBar().IsOpen(true);
        }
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

            TextBlock sizeTxt;
            sizeTxt.Text(hstring(FormatBytesPretty(item.bytes)));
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

    void SettingsWindow::RefreshLargestButton_Click(IInspectable const&, RoutedEventArgs const&) { PopulateLargestClips(); }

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
        SectionShortcuts().Visibility(tag == L"shortcuts" ? Visibility::Visible : Visibility::Collapsed);
        SectionAppearance().Visibility(tag == L"appearance" ? Visibility::Visible : Visibility::Collapsed);
        SectionPerformance().Visibility(tag == L"performance" ? Visibility::Visible : Visibility::Collapsed);
        SectionPrivacy().Visibility(tag == L"privacy" ? Visibility::Visible : Visibility::Collapsed);
        SectionData().Visibility(tag == L"data" ? Visibility::Visible : Visibility::Collapsed);
        SectionAi().Visibility(tag == L"ai" ? Visibility::Visible : Visibility::Collapsed);
        SectionAbout().Visibility(tag == L"about" ? Visibility::Visible : Visibility::Collapsed);

        if (SettingsScrollViewer())
            SettingsScrollViewer().ChangeView(nullptr, 0.0, nullptr, true);

        UIElement activeSection{ nullptr };
        if (tag == L"general") activeSection = SectionGeneral();
        else if (tag == L"shortcuts") activeSection = SectionShortcuts();
        else if (tag == L"appearance") activeSection = SectionAppearance();
        else if (tag == L"performance") activeSection = SectionPerformance();
        else if (tag == L"privacy") activeSection = SectionPrivacy();
        else if (tag == L"data") activeSection = SectionData();
        else if (tag == L"ai") activeSection = SectionAi();
        else if (tag == L"about") activeSection = SectionAbout();
        if (activeSection) AnimateSectionEntrance(activeSection);

        if (tag == L"performance")
        {
            RefreshMetrics();
            PopulateLargestClips();
        }
        else if (tag == L"ai")
        {
            RefreshAiSectionUi();
        }
        else if (tag == L"about")
        {
            PopulateAboutSection();
            RefreshUpdateUiFromState();
        }
    }

    void SettingsWindow::SettingControl_Changed(IInspectable const&, IInspectable const&) { SaveFromControls(); }

    void SettingsWindow::RunElevatedSwitch_Toggled(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_loading || !RunElevatedSwitch()) return;
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto& s = ctrl.Settings();
        bool wantElevated = RunElevatedSwitch().IsOn();

        if (wantElevated)
        {
            if (ctrl.IsRunningElevated())
            {
                s.runElevated = true;
                if (s.launchAtStartup) ctrl.SettingsMgr().ApplyStartupRegistration(true, true);
                ElevatedModeBadge().Visibility(Visibility::Visible);
                ElevatedStatusText().Text(L"Active — running as Administrator with elevated paste access across all Windows apps.");
                ctrl.NotifySettingsChanged();
            }
            else
            {
                // Request official Windows UAC elevation and seamlessly hand off to elevated instance
                if (!ctrl.RequestRestartElevated(true))
                {
                    m_loading = true;
                    RunElevatedSwitch().IsOn(false);
                    m_loading = false;
                    ElevatedStatusText().Text(L"Administrator authorization was cancelled. Toggle On anytime to enable elevated paste access.");
                }
            }
        }
        else
        {
            s.runElevated = false;
            if (s.launchAtStartup) ctrl.SettingsMgr().ApplyStartupRegistration(true, false);
            else ctrl.SettingsMgr().ApplyStartupRegistration(false, false);
            ctrl.NotifySettingsChanged();
            ElevatedStatusText().Text(ctrl.IsRunningElevated()
                ? L"Elevated startup disabled — standard mode will take effect on next restart."
                : L"Standard mode active. Toggle On anytime to paste into Administrator apps.");
        }
    }
    void SettingsWindow::SliderSetting_Changed(IInspectable const&, Primitives::RangeBaseValueChangedEventArgs const&) { SaveFromControls(); }
    void SettingsWindow::NumberSetting_Changed(NumberBox const&, NumberBoxValueChangedEventArgs const&) { SaveFromControls(); }
    void SettingsWindow::ExcludedAppsBox_TextChanged(IInspectable const&, TextChangedEventArgs const&)
    {
        if (m_loading) return;
        if (!m_textSaveTimer)
        {
            m_textSaveTimer = DispatcherQueue().CreateTimer();
            m_textSaveTimer.Interval(std::chrono::milliseconds(250));
            m_textSaveTimer.IsRepeating(false);
            auto weak = get_weak();
            m_textSaveTimer.Tick([weak](auto&&, auto&&) {
                if (auto self = weak.get())
                    self->SaveFromControls();
            });
        }
        m_textSaveTimer.Stop();
        m_textSaveTimer.Start();
    }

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

    void SettingsWindow::RunExportBackup(bool encrypted)
    {
        wchar_t fileBuf[MAX_PATH]{};
        wcscpy_s(fileBuf, encrypted ? L"DittoFluent-encrypted.dfbak" : L"DittoFluent-backup.dfjson");
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = m_hwnd;
        ofn.lpstrFilter = encrypted
            ? L"DittoFluent Encrypted Backup (*.dfbak)\0*.dfbak\0All Files (*.*)\0*.*\0"
            : L"DittoFluent Portable Backup (*.dfjson)\0*.dfjson\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = fileBuf;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrDefExt = encrypted ? L"dfbak" : L"dfjson";
        ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;

        if (!GetSaveFileNameW(&ofn)) return;

        int count = 0;
        std::wstring err;
        bool ok = ::DittoFluent::Core::AppController::Instance().ExportBackup(fileBuf, encrypted, count, err);
        BackupResultBar().Severity(ok ? InfoBarSeverity::Success : InfoBarSeverity::Error);
        BackupResultBar().Title(ok ? (encrypted ? L"Encrypted backup exported" : L"Portable backup exported") : L"Export failed");
        BackupResultBar().Message(hstring(ok
            ? (L"Exported " + std::to_wstring(count) + (encrypted ? L" DPAPI-encrypted clips to " : L" clips to ") + std::wstring(fileBuf))
            : err));
        BackupResultBar().IsOpen(true);
    }

    void SettingsWindow::ExportPortableBackup_Click(IInspectable const&, RoutedEventArgs const&) { RunExportBackup(false); }
    void SettingsWindow::ExportEncryptedBackup_Click(IInspectable const&, RoutedEventArgs const&) { RunExportBackup(true); }

    void SettingsWindow::ImportBackup_Click(IInspectable const&, RoutedEventArgs const&)
    {
        wchar_t fileBuf[MAX_PATH]{};
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = m_hwnd;
        ofn.lpstrFilter = L"DittoFluent Backups (*.dfjson;*.dfbak)\0*.dfjson;*.dfbak\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = fileBuf;
        ofn.nMaxFile = MAX_PATH;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;

        if (!GetOpenFileNameW(&ofn)) return;

        int imported = 0, skipped = 0;
        std::wstring err;
        bool ok = ::DittoFluent::Core::AppController::Instance().ImportBackup(fileBuf, imported, skipped, err);
        BackupResultBar().Severity(ok ? InfoBarSeverity::Success : InfoBarSeverity::Error);
        BackupResultBar().Title(ok ? L"Backup imported" : L"Import failed");
        if (ok)
        {
            BackupResultBar().Message(hstring(
                L"Imported " + std::to_wstring(imported) + L" clips (" + std::to_wstring(skipped) + L" duplicates skipped)."));
            RefreshMetrics();
        }
        else
        {
            BackupResultBar().Message(hstring(err));
        }
        BackupResultBar().IsOpen(true);
    }

    void SettingsWindow::OpenBackupsFolder_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto dir = ::DittoFluent::Core::AppController::Instance().SettingsMgr().BackupsDirectory();
        CreateDirectoryW(dir.c_str(), nullptr);
        ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void SettingsWindow::RestoreRollingBackup_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto backupsDir = ::DittoFluent::Core::AppController::Instance().SettingsMgr().BackupsDirectory();
        CreateDirectoryW(backupsDir.c_str(), nullptr);

        wchar_t fileBuf[MAX_PATH]{};
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = m_hwnd;
        ofn.lpstrInitialDir = backupsDir.c_str();
        ofn.lpstrFilter = L"DittoFluent Database Snapshot (*.db)\0*.db\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = fileBuf;
        ofn.nMaxFile = MAX_PATH;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
        if (!GetOpenFileNameW(&ofn)) return;

        std::wstring err;
        bool ok = ::DittoFluent::Core::AppController::Instance().RestoreFromRollingBackup(fileBuf, err);
        BackupResultBar().Severity(ok ? InfoBarSeverity::Success : InfoBarSeverity::Error);
        BackupResultBar().Title(ok ? L"Rolling backup restored" : L"Restore failed");
        BackupResultBar().Message(hstring(ok ? (L"Restored clipboard history from " + std::wstring(fileBuf)) : err));
        BackupResultBar().IsOpen(true);
        if (ok) RefreshMetrics();
    }

    void SettingsWindow::BrowseSyncFolder_Click(IInspectable const&, RoutedEventArgs const&)
    {
        winrt::com_ptr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.put()))))
            return;
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        dlg->SetTitle(L"Select Cloud-Synced Folder (OneDrive, Dropbox, Google Drive, etc.)");
        if (SUCCEEDED(dlg->Show(m_hwnd)))
        {
            winrt::com_ptr<IShellItem> item;
            if (SUCCEEDED(dlg->GetResult(item.put())))
            {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path)
                {
                    SyncFolderPathBox().Text(path);
                    CoTaskMemFree(path);
                    SaveFromControls();
                }
            }
        }
    }

    void SettingsWindow::SyncPassphrase_Changed(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_loading) return;
        ExcludedAppsBox_TextChanged(nullptr, nullptr);
    }

    void SettingsWindow::SyncNowButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        SaveFromControls();
        SyncNowButton().IsEnabled(false);
        SyncNowButton().Content(box_value(L"Syncing…"));
        SyncStatusBar().IsOpen(false);

        auto dispatcher = DispatcherQueue();
        auto weakWin = get_weak();
        ::DittoFluent::Core::AppController::Instance().PostBackgroundWork([weakWin, dispatcher]() {
            auto res = ::DittoFluent::Core::AppController::Instance().RunCloudSyncNow();
            dispatcher.TryEnqueue([weakWin, res]() {
                if (auto self = weakWin.get())
                {
                    self->SyncNowButton().IsEnabled(true);
                    self->SyncNowButton().Content(box_value(L"Sync Now"));
                    self->SyncStatusBar().Severity(res.ok ? InfoBarSeverity::Success : InfoBarSeverity::Error);
                    self->SyncStatusBar().Title(res.ok ? L"Sync complete" : L"Sync error");
                    self->SyncStatusBar().Message(hstring(res.statusMessage));
                    self->SyncStatusBar().IsOpen(true);
                    if (res.ok) self->RefreshMetrics();
                }
            });
        });
    }

    void SettingsWindow::AnimateSectionEntrance(UIElement const& section)
    {
        if (!section) return;
        BOOL animEnabled = TRUE;
        SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animEnabled, 0);
        if (!animEnabled) return;

        try
        {
            auto visual = Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(section);
            auto compositor = visual.Compositor();
            auto easing = compositor.CreateCubicBezierEasingFunction({ 0.1f, 0.9f }, { 0.2f, 1.0f });

            auto fade = compositor.CreateScalarKeyFrameAnimation();
            fade.InsertKeyFrame(0.0f, 0.0f);
            fade.InsertKeyFrame(1.0f, 1.0f, easing);
            fade.Duration(std::chrono::milliseconds(150));

            auto slide = compositor.CreateVector3KeyFrameAnimation();
            slide.InsertKeyFrame(0.0f, { 0.0f, 10.0f, 0.0f });
            slide.InsertKeyFrame(1.0f, { 0.0f, 0.0f, 0.0f }, easing);
            slide.Duration(std::chrono::milliseconds(170));

            visual.StartAnimation(L"Opacity", fade);
            visual.StartAnimation(L"Offset", slide);
        }
        catch (...) {}
    }

    void SettingsWindow::PopulateOcrLanguages()
    {
        if (!OcrLanguageCombo()) return;
        OcrLanguageCombo().Items().Clear();
        m_ocrLangTags.clear();

        m_ocrLangTags.push_back(L"");
        ComboBoxItem autoItem;
        autoItem.Content(box_value(L"Auto (System Profile)"));
        OcrLanguageCombo().Items().Append(autoItem);

        auto langs = ::DittoFluent::Core::OcrAndSyntax::GetInstalledOcrLanguages();
        for (const auto& l : langs)
        {
            m_ocrLangTags.push_back(l.tag);
            ComboBoxItem ci;
            ci.Content(box_value(hstring(l.displayName + L" (" + l.tag + L")")));
            OcrLanguageCombo().Items().Append(ci);
        }
    }

    void SettingsWindow::RefreshAiSectionUi()
    {
        if (!AiStatusSummaryText()) return;
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto& ai = ctrl.Ai();
        auto snap = ai.GetStatusSnapshot();
        auto selTier = ctrl.Settings().aiModelTier;
        bool ready = ai.IsTierReady(selTier);

        AiStoragePathBox().Text(hstring(ai.AiRootDir()));

        if (ready)
        {
            AiStatusSummaryText().Text(hstring(
                L"Ready to use · Right-click any clip → Offline AI (using " + snap.activeModelName + L")"));
            AiQuickSetupBtn().Content(box_value(L"Ready to Use ✓"));
        }
        else if (snap.hasLlamaRuntime)
        {
            AiStatusSummaryText().Text(L"AI engine installed · Click Set Up Offline AI to download the selected AI size.");
            AiQuickSetupBtn().Content(box_value(L"Download Selected AI"));
        }
        else
        {
            AiStatusSummaryText().Text(L"Not set up yet · Pick an AI size below and click Set Up Offline AI (one-time download).");
            AiQuickSetupBtn().Content(box_value(L"Set Up Offline AI"));
        }

        std::wostringstream s2;
        s2 << L"Storage used: " << std::fixed << std::setprecision(1) << snap.diskUsageMB
           << L" MB · Memory: " << snap.backendLabel;
        AiDiskUsageText().Text(hstring(s2.str()));

        auto prog = ai.GetDownloadProgress();
        if (prog.state == ::DittoFluent::Core::UpdateDownloadState::Downloading ||
            prog.state == ::DittoFluent::Core::UpdateDownloadState::Paused)
        {
            ApplyAiDownloadProgressUi(prog);
        }
    }

    void SettingsWindow::ApplyAiDownloadProgressUi(const ::DittoFluent::Core::UpdateProgress& prog)
    {
        using S = ::DittoFluent::Core::UpdateDownloadState;
        if (!AiDownloadPanel()) return;

        auto& ai = ::DittoFluent::Core::AppController::Instance().Ai();
        if (prog.state == S::Downloading || prog.state == S::Paused)
        {
            AiDownloadPanel().Visibility(Visibility::Visible);
            AiQuickSetupBtn().IsEnabled(false);
            double pct = (prog.totalBytes > 0) ? (static_cast<double>(prog.downloadedBytes) * 100.0 / static_cast<double>(prog.totalBytes)) : 0.0;
            AiDownloadProgressBar().Value(std::clamp(pct, 0.0, 100.0));
            std::wostringstream st;
            auto stepLbl = ai.ActiveSetupStepLabel();
            if (!stepLbl.empty()) st << stepLbl << L"  ";
            else st << (prog.state == S::Paused ? L"Paused · " : L"Downloading · ");
            if (prog.downloadedBytes > 0)
            {
                st << FormatBytesPretty(prog.downloadedBytes);
                if (prog.totalBytes > 0) st << L" / " << FormatBytesPretty(prog.totalBytes);
                if (prog.speedBytesPerSec > 0.0) st << L" (" << FormatBytesPretty(static_cast<int64_t>(prog.speedBytesPerSec)) << L"/s)";
            }
            else if (!prog.statusText.empty())
            {
                st << prog.statusText;
            }
            AiDownloadStatusText().Text(hstring(st.str()));
            AiPauseResumeBtn().Content(box_value(prog.state == S::Paused ? L"Resume" : L"Pause"));
        }
        else if (prog.state == S::ReadyToInstall)
        {
            AiDownloadPanel().Visibility(Visibility::Collapsed);
            AiQuickSetupBtn().IsEnabled(true);
            m_loading = true;
            EnableOfflineAiSwitch().IsOn(::DittoFluent::Core::AppController::Instance().Settings().enableOfflineAi);
            EnableSemanticSearchSwitch().IsOn(::DittoFluent::Core::AppController::Instance().Settings().enableSemanticSearch);
            m_loading = false;
            AiFeedbackBar().Severity(InfoBarSeverity::Success);
            AiFeedbackBar().Title(L"Offline AI is ready!");
            AiFeedbackBar().Message(L"Right-click any text clip → Offline AI, or toggle ✦ in the search bar to search by meaning.");
            AiFeedbackBar().IsOpen(true);
            RefreshAiSectionUi();
        }
        else if (prog.state == S::Cancelled)
        {
            AiDownloadPanel().Visibility(Visibility::Collapsed);
            AiQuickSetupBtn().IsEnabled(true);
            AiFeedbackBar().Severity(InfoBarSeverity::Warning);
            AiFeedbackBar().Title(L"Setup cancelled");
            AiFeedbackBar().Message(L"Partial download files were cleaned up.");
            AiFeedbackBar().IsOpen(true);
        }
        else if (prog.state == S::Error)
        {
            AiDownloadPanel().Visibility(Visibility::Collapsed);
            AiQuickSetupBtn().IsEnabled(true);
            AiFeedbackBar().Severity(InfoBarSeverity::Error);
            AiFeedbackBar().Title(L"Setup could not complete");
            AiFeedbackBar().Message(hstring(prog.statusText.empty() ? L"Could not download AI files. Check your internet connection and try again." : prog.statusText));
            AiFeedbackBar().IsOpen(true);
        }
    }

    void SettingsWindow::TestAiWorkerBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto dispatcher = DispatcherQueue();
        auto weakWin = get_weak();
        ::DittoFluent::Core::AppController::Instance().PostBackgroundWork([weakWin, dispatcher]() {
            std::wstring bk, mdl;
            bool ok = ::DittoFluent::Core::AppController::Instance().Ai().PingWorker(bk, mdl);
            dispatcher.TryEnqueue([weakWin, ok, bk]() {
                if (auto self = weakWin.get())
                {
                    self->AiFeedbackBar().Severity(ok ? InfoBarSeverity::Success : InfoBarSeverity::Warning);
                    self->AiFeedbackBar().Title(ok ? L"Offline AI connection healthy" : L"Not set up yet");
                    self->AiFeedbackBar().Message(hstring(ok
                        ? (L"Private offline worker responded cleanly (" + bk + L"). Zero internet access.")
                        : L"Click Set Up Offline AI above to finish setup."));
                    self->AiFeedbackBar().IsOpen(true);
                    self->RefreshAiSectionUi();
                }
            });
        });
    }

    void SettingsWindow::UnloadAiWorkerBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ::DittoFluent::Core::AppController::Instance().Ai().ShutdownWorker();
        AiFeedbackBar().Severity(InfoBarSeverity::Informational);
        AiFeedbackBar().Title(L"AI memory freed");
        AiFeedbackBar().Message(L"Background AI process stopped — memory usage is now 0 MB.");
        AiFeedbackBar().IsOpen(true);
        RefreshAiSectionUi();
    }

    void SettingsWindow::AiQuickSetupBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        SaveFromControls();
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto tier = ctrl.Settings().aiModelTier;
        if (tier == ::DittoFluent::Core::AiModelTier::CustomGguf && ctrl.Settings().customGgufPath.empty())
        {
            AiFeedbackBar().Severity(InfoBarSeverity::Informational);
            AiFeedbackBar().Title(L"Pick your .gguf file first");
            AiFeedbackBar().Message(L"Open Advanced AI options below and choose your downloaded .gguf file, then click Set Up Offline AI to install the engine.");
            AiFeedbackBar().IsOpen(true);
            return;
        }
        AiFeedbackBar().IsOpen(false);
        ctrl.Ai().StartGuidedSetup(tier, ctrl.Settings().downloadSegments);
    }

    void SettingsWindow::BrowseAiStorageBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        winrt::com_ptr<IFileOpenDialog> dlg;
        if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(dlg.put()))))
            return;
        DWORD opts = 0;
        dlg->GetOptions(&opts);
        dlg->SetOptions(opts | FOS_PICKFOLDERS | FOS_FORCEFILESYSTEM);
        dlg->SetTitle(L"Choose Folder for Offline AI Models & Engine");
        if (SUCCEEDED(dlg->Show(m_hwnd)))
        {
            winrt::com_ptr<IShellItem> item;
            if (SUCCEEDED(dlg->GetResult(item.put())))
            {
                PWSTR path = nullptr;
                if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &path)) && path)
                {
                    std::wstring err;
                    bool ok = ::DittoFluent::Core::AppController::Instance().Ai().SetStorageLocation(path, err);
                    CoTaskMemFree(path);
                    AiFeedbackBar().Severity(ok ? InfoBarSeverity::Success : InfoBarSeverity::Error);
                    AiFeedbackBar().Title(ok ? L"AI storage location updated" : L"Could not use folder");
                    AiFeedbackBar().Message(hstring(ok ? L"Future downloads and models will be stored in this folder." : err));
                    AiFeedbackBar().IsOpen(true);
                    RefreshAiSectionUi();
                }
            }
        }
    }

    void SettingsWindow::OpenAiStorageBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto dir = ::DittoFluent::Core::AppController::Instance().Ai().AiRootDir();
        CreateDirectoryW(dir.c_str(), nullptr);
        ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void SettingsWindow::AiPauseResumeDownload_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& ai = ::DittoFluent::Core::AppController::Instance().Ai();
        if (ai.GetDownloadProgress().state == ::DittoFluent::Core::UpdateDownloadState::Paused)
            ai.ResumeAssetDownload();
        else
            ai.PauseAssetDownload();
    }

    void SettingsWindow::AiCancelDownload_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ::DittoFluent::Core::AppController::Instance().Ai().CancelAssetDownload();
    }

    void SettingsWindow::BrowseGgufBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        wchar_t fileBuf[MAX_PATH]{};
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = m_hwnd;
        ofn.lpstrFilter = L"Local AI Model Files (*.gguf)\0*.gguf\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = fileBuf;
        ofn.nMaxFile = MAX_PATH;
        ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
        if (!GetOpenFileNameW(&ofn)) return;

        CustomGgufPathBox().Text(fileBuf);
        AiModelTierCombo().SelectedIndex(3);
        SaveFromControls();
        RefreshAiSectionUi();
    }

    void SettingsWindow::DeleteAiAssetsBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        std::wstring err;
        bool ok = ::DittoFluent::Core::AppController::Instance().Ai().DeleteRuntimeAndModels(err);
        m_loading = true;
        EnableOfflineAiSwitch().IsOn(false);
        m_loading = false;
        AiFeedbackBar().Severity(ok ? InfoBarSeverity::Success : InfoBarSeverity::Warning);
        AiFeedbackBar().Title(ok ? L"AI files removed" : L"Partial cleanup");
        AiFeedbackBar().Message(hstring(ok ? L"All downloaded AI models and runtime files were deleted (0 MB used)." : err));
        AiFeedbackBar().IsOpen(true);
        RefreshAiSectionUi();
    }
}
