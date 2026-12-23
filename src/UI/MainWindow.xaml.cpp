#include "pch.h"
#include "UI/MainWindow.xaml.h"
#include "MainWindow.g.cpp"

#include "Core/AppController.h"
#include "Core/ImageUtils.h"
#include "Core/OcrAndSyntax.h"

#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <cwctype>
#include <fstream>
#include <iomanip>
#include <sstream>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "comdlg32.lib")

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;
using namespace winrt::Microsoft::UI::Xaml::Controls;
using namespace winrt::Microsoft::UI::Xaml::Documents;
using namespace winrt::Microsoft::UI::Xaml::Input;
using namespace winrt::Microsoft::UI::Xaml::Media;
using namespace winrt::Microsoft::UI::Xaml::Media::Imaging;
using namespace winrt::Windows::ApplicationModel::DataTransfer;
using namespace winrt::Windows::Storage::Streams;
using namespace winrt::Windows::System;

namespace winrt::DittoFluent::implementation
{
    namespace
    {
        bool IsKeyDownNow(VirtualKey key)
        {
            auto state = Microsoft::UI::Input::InputKeyboardSource::GetKeyStateForCurrentThread(key);
            return (state & Windows::UI::Core::CoreVirtualKeyStates::Down) == Windows::UI::Core::CoreVirtualKeyStates::Down;
        }

        bool MatchesKeyBinding(const ::DittoFluent::Core::KeyBinding& kb, uint32_t mods, uint32_t vk)
        {
            return kb.vk != 0 && kb.vk == vk && kb.mods == mods;
        }

        bool IsDescendantOfButton(DependencyObject obj, DependencyObject stopAt)
        {
            while (obj && obj != stopAt)
            {
                if (obj.try_as<Primitives::ButtonBase>()) return true;
                obj = VisualTreeHelper::GetParent(obj);
            }
            return false;
        }

        void CountTextStats(const std::wstring& text, size_t& outChars, size_t& outWords, size_t& outLines)
        {
            outChars = text.size();
            outWords = 0;
            outLines = text.empty() ? 0 : 1;
            bool inWord = false;
            for (wchar_t ch : text)
            {
                if (ch == L'\n') ++outLines;
                if (std::iswspace(ch))
                {
                    inWord = false;
                }
                else if (!inWord)
                {
                    inWord = true;
                    ++outWords;
                }
            }
        }

        Windows::Foundation::IAsyncOperation<BitmapImage> CreateBitmapFromPngBytesAsync(std::vector<uint8_t> bytes)
        {
            InMemoryRandomAccessStream stream;
            DataWriter writer(stream);
            writer.WriteBytes(array_view<uint8_t const>(bytes.data(), bytes.data() + bytes.size()));
            co_await writer.StoreAsync();
            writer.DetachStream();
            stream.Seek(0);

            BitmapImage bmp;
            co_await bmp.SetSourceAsync(stream);
            co_return bmp;
        }

        FrameworkElement FindDescendantByName(DependencyObject const& root, hstring const& name)
        {
            if (!root) return nullptr;
            int count = VisualTreeHelper::GetChildrenCount(root);
            for (int i = 0; i < count; ++i)
            {
                auto child = VisualTreeHelper::GetChild(root, i);
                if (auto fe = child.try_as<FrameworkElement>())
                {
                    if (fe.Name() == name) return fe;
                }
                if (auto found = FindDescendantByName(child, name)) return found;
            }
            return nullptr;
        }
    }

    MainWindow::MainWindow()
    {
        InitializeComponent();

        auto windowNative = this->try_as<::IWindowNative>();
        if (windowNative)
        {
            windowNative->get_WindowHandle(&m_hwnd);
        }

        m_items = single_threaded_observable_vector<winrt::DittoFluent::ClipItemViewModel>();
        ClipListView().ItemsSource(m_items);

        ConfigureWindowChrome();
        ApplyAppearanceAndSettings();
        UpdateFilterPillStates();

        AppWindow().Closing([this](auto&&, Microsoft::UI::Windowing::AppWindowClosingEventArgs const& args) {
            if (!m_allowRealClose)
            {
                args.Cancel(true);
                HidePopupWindow();
            }
        });

        this->Activated([this](auto&&, WindowActivatedEventArgs const& args) {
            auto& s = ::DittoFluent::Core::AppController::Instance().Settings();
            if (args.WindowActivationState() == WindowActivationState::Deactivated)
            {
                if (s.hideOnDeactivate && !s.keepOpenPinned && !m_dialogOpen)
                {
                    HidePopupWindow();
                }
            }
        });

        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto stats = ctrl.GetPerfStats();
        if (stats.totalClips == 0 && !ctrl.Settings().dittoSourceDbPath.empty() && !ctrl.Settings().hasOfferedDittoImport)
        {
            DittoImportBanner().IsOpen(true);
        }

        m_dirtyWhileHidden = true;
        m_initialized = true;
    }

    void MainWindow::ConfigureWindowChrome()
    {
        ExtendsContentIntoTitleBar(true);
        SetTitleBar(TitleBarDragRegion());

        auto appWin = AppWindow();
        if (auto presenter = appWin.Presenter().try_as<Microsoft::UI::Windowing::OverlappedPresenter>())
        {
            presenter.IsMaximizable(false);
            presenter.IsMinimizable(false);
            presenter.IsResizable(true);
            presenter.SetBorderAndTitleBar(true, false);
        }

        if (m_hwnd)
        {
            DWM_WINDOW_CORNER_PREFERENCE pref = DWMWCP_ROUND;
            DwmSetWindowAttribute(m_hwnd, DWMWA_WINDOW_CORNER_PREFERENCE, &pref, sizeof(pref));

            wchar_t exePath[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exePath, MAX_PATH);
            std::wstring dir(exePath);
            auto pos = dir.find_last_of(L"\\/");
            if (pos != std::wstring::npos)
            {
                auto ico = dir.substr(0, pos) + L"\\Assets\\app.ico";
                if (GetFileAttributesW(ico.c_str()) != INVALID_FILE_ATTRIBUTES)
                    appWin.SetIcon(ico);
            }
        }

        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();
        m_previewOpen = s.showPreviewPane;
        PreviewToggleButton().IsChecked(m_previewOpen);
        PinWindowToggleButton().IsChecked(s.keepOpenPinned);
        PauseCaptureToggleButton().IsChecked(s.capturePaused);

        int initW = s.windowWidth + (m_previewOpen ? 320 : 0);
        appWin.Resize({ initW, s.windowHeight });
        SetPreviewPaneOpen(m_previewOpen);
    }

    void MainWindow::ApplyAppearanceAndSettings()
    {
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();

        ElementTheme theme = ElementTheme::Default;
        if (s.themeMode == ::DittoFluent::Core::AppThemeMode::Light) theme = ElementTheme::Light;
        else if (s.themeMode == ::DittoFluent::Core::AppThemeMode::Dark) theme = ElementTheme::Dark;
        RootGrid().RequestedTheme(theme);

        switch (s.backdropMode)
        {
        case ::DittoFluent::Core::BackdropMode::MicaAlt:
        {
            MicaBackdrop backdrop;
            backdrop.Kind(Microsoft::UI::Composition::SystemBackdrops::MicaKind::BaseAlt);
            SystemBackdrop(backdrop);
            RootGrid().Background(SolidColorBrush(Microsoft::UI::Colors::Transparent()));
            break;
        }
        case ::DittoFluent::Core::BackdropMode::Mica:
        {
            MicaBackdrop backdrop;
            backdrop.Kind(Microsoft::UI::Composition::SystemBackdrops::MicaKind::Base);
            SystemBackdrop(backdrop);
            RootGrid().Background(SolidColorBrush(Microsoft::UI::Colors::Transparent()));
            break;
        }
        case ::DittoFluent::Core::BackdropMode::Acrylic:
        {
            DesktopAcrylicBackdrop backdrop;
            SystemBackdrop(backdrop);
            RootGrid().Background(SolidColorBrush(Microsoft::UI::Colors::Transparent()));
            break;
        }
        case ::DittoFluent::Core::BackdropMode::Solid:
        default:
            SystemBackdrop(nullptr);
            try
            {
                auto res = Application::Current().Resources();
                if (res.HasKey(box_value(L"SolidBackgroundFillColorBaseBrush")))
                    RootGrid().Background(res.Lookup(box_value(L"SolidBackgroundFillColorBaseBrush")).as<Brush>());
                else
                    RootGrid().ClearValue(Panel::BackgroundProperty());
            }
            catch (...) { RootGrid().ClearValue(Panel::BackgroundProperty()); }
            break;
        }

        if (auto presenter = AppWindow().Presenter().try_as<Microsoft::UI::Windowing::OverlappedPresenter>())
            presenter.IsAlwaysOnTop(s.keepOpenPinned);

        PinWindowToggleButton().IsChecked(s.keepOpenPinned);
        PauseCaptureToggleButton().IsChecked(s.capturePaused);
        PausedPill().Visibility(s.capturePaused ? Visibility::Visible : Visibility::Collapsed);
        PauseCaptureIcon().Glyph(s.capturePaused ? L"\uE768" : L"\uE769");

        if (IsWindowVisibleNow()) PopulateList();
        else m_dirtyWhileHidden = true;
    }

    void MainWindow::PositionPopupWindow()
    {
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();
        auto appWin = AppWindow();
        auto sz = appWin.Size();

        POINT anchor{};
        GetCursorPos(&anchor);
        HMONITOR hMon = MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST);
        MONITORINFO mi{};
        mi.cbSize = sizeof(mi);
        GetMonitorInfoW(hMon, &mi);
        RECT work = mi.rcWork;

        int x = 0, y = 0;
        if (s.positionMode == ::DittoFluent::Core::PopupPositionMode::LastPosition && s.windowX >= 0 && s.windowY >= 0)
        {
            x = s.windowX;
            y = s.windowY;
        }
        else if (s.positionMode == ::DittoFluent::Core::PopupPositionMode::CenterScreen)
        {
            x = work.left + ((work.right - work.left) - sz.Width) / 2;
            y = work.top + ((work.bottom - work.top) - sz.Height) / 2;
        }
        else
        {
            x = anchor.x - sz.Width / 4;
            y = anchor.y + 14;
            if (y + sz.Height > work.bottom) y = anchor.y - sz.Height - 14;
        }

        x = std::clamp<int>(x, work.left + 8, std::max<int>(work.left + 8, work.right - sz.Width - 8));
        y = std::clamp<int>(y, work.top + 8, std::max<int>(work.top + 8, work.bottom - sz.Height - 8));
        appWin.Move({ x, y });
    }

    void MainWindow::SaveCurrentGeometry()
    {
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();
        auto pos = AppWindow().Position();
        auto sz = AppWindow().Size();
        s.windowX = pos.X;
        s.windowY = pos.Y;
        s.windowWidth = std::clamp<int>(sz.Width - (m_previewOpen ? 320 : 0), 340, 1100);
        s.windowHeight = std::clamp<int>(sz.Height, 360, 1100);
    }

    void MainWindow::PrepareHiddenWindow()
    {
        if (m_hwnd) ShowWindow(m_hwnd, SW_HIDE);
        m_dirtyWhileHidden = true;
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        if (ctrl.Settings().trimMemoryOnHide) ctrl.ReclaimIdleMemory();
    }

    bool MainWindow::IsWindowVisibleNow() const noexcept
    {
        return m_hwnd && IsWindowVisible(m_hwnd) != FALSE;
    }

    void MainWindow::ShowPopupWindow()
    {
        PositionPopupWindow();
        if (m_hwnd)
        {
            ShowWindow(m_hwnd, SW_SHOW);
            SetForegroundWindow(m_hwnd);
        }
        Activate();
        if (m_dirtyWhileHidden || m_items.Size() == 0)
        {
            m_dirtyWhileHidden = false;
            PopulateList();
        }
        else
        {
            UpdateStatusBar(0.0);
        }
        RefreshQueueBanner();

        SearchBox().Focus(FocusState::Programmatic);
        SearchBox().SelectAll();

        if (m_items.Size() > 0 && ClipListView().SelectedIndex() < 0)
            ClipListView().SelectedIndex(0);
    }

    void MainWindow::HidePopupWindow()
    {
        SaveCurrentGeometry();
        ClearPreviewSurfaces();
        ToastInfoBar().IsOpen(false);
        ::DittoFluent::Core::AppController::Instance().ClearPendingBackgroundWork();
        if (m_hwnd) ShowWindow(m_hwnd, SW_HIDE);

        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        ctrl.SettingsMgr().Save();

        if (ctrl.Settings().trimMemoryOnHide)
        {
            m_items.Clear();
            m_dirtyWhileHidden = true;
            ctrl.ReclaimIdleMemory();
        }
    }

    void MainWindow::ClearPreviewSurfaces()
    {
        PreviewImageControl().Source(nullptr);
    }

    void MainWindow::RefreshClipsFromController()
    {
        if (!IsWindowVisibleNow())
        {
            m_dirtyWhileHidden = true;
            return;
        }
        PopulateList();
    }

    void MainWindow::RefreshQueueBanner()
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        bool mode = ctrl.IsQueueMode();
        int count = ctrl.QueueCount();
        QueueModeToggleButton().IsChecked(mode);

        bool show = mode || count > 0;
        PasteQueueBar().Visibility(show ? Visibility::Visible : Visibility::Collapsed);
        if (show)
        {
            auto hk = ::DittoFluent::Core::SettingsManager::FormatHotkeyDisplay(
                ctrl.Settings().queuePasteModifiers, ctrl.Settings().queuePasteVk);
            std::wostringstream hdr;
            hdr << L"Paste Queue · " << count << (count == 1 ? L" item" : L" items")
                << (mode ? L" (Recording copies)" : L"");
            QueueHeaderText().Text(hstring(hdr.str()));

            auto nextTitle = ctrl.PeekQueueTitle();
            if (!nextTitle.empty())
                QueueNextText().Text(hstring(L"Next (" + hk + L"): " + nextTitle));
            else
                QueueNextText().Text(hstring(L"Copy items in order, then press " + hk + L" to paste one-by-one"));
        }
    }

    void MainWindow::ShowToast(hstring const& title, hstring const& message, InfoBarSeverity severity)
    {
        ToastInfoBar().Title(title);
        ToastInfoBar().Message(message);
        ToastInfoBar().Severity(severity);
        ToastInfoBar().IsOpen(true);
    }

    void MainWindow::ShowUpdateAvailableBanner(::DittoFluent::Core::UpdateReleaseInfo const& info)
    {
        if (!info.updateAvailable) return;
        UpdateAvailableBanner().Title(hstring(L"DittoFluent v" + info.latestVersion + L" is available"));
        std::wstring msg = info.releaseTitle.empty()
            ? L"A new version is ready for fast multi-segment download and seamless install."
            : info.releaseTitle;
        UpdateAvailableBanner().Message(hstring(msg));
        UpdateAvailableBanner().IsOpen(true);
    }

    void MainWindow::PopulateList()
    {
        ++m_listGeneration;
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        ctrl.ClearPendingBackgroundWork();
        auto& s = ctrl.Settings();

        std::wstring query(SearchBox().Text().c_str());
        double searchMicros = 0.0;
        auto clips = ctrl.QueryClips(query, m_activeFilter, m_activeGroupId, searchMicros);

        m_items.Clear();
        int quickNum = 1;
        for (const auto& meta : clips)
        {
            int idx = (s.showQuickNumbers && !meta.isGroup && quickNum <= 9) ? quickNum++ : 0;
            auto vm = make<ClipItemViewModel>(meta, idx, s.previewMaxLines, static_cast<double>(s.fontSize));
            m_items.Append(vm);
        }

        SearchCountText().Text(hstring(std::to_wstring(m_items.Size())));
        ClearSearchButton().Visibility(query.empty() ? Visibility::Collapsed : Visibility::Visible);

        bool empty = (m_items.Size() == 0);
        EmptyStatePanel().Visibility(empty ? Visibility::Visible : Visibility::Collapsed);
        if (empty)
        {
            EmptyStateTitle().Text(query.empty() ? L"No clips here yet" : L"No matching clips");
            EmptyStateSubtitle().Text(query.empty()
                ? L"Copy anything with Ctrl+C, or import your existing Ditto.db history."
                : L"Try a different keyword or switch back to the All filter.");
        }
        else
        {
            ClipListView().SelectedIndex(0);
        }

        GroupBreadcrumbBar().Visibility(m_activeGroupId >= 0 ? Visibility::Visible : Visibility::Collapsed);
        if (m_activeGroupId >= 0)
            ActiveGroupTitleText().Text(hstring(L"Group · " + m_activeGroupName));

        UpdateMultiSelectBar();
        UpdateStatusBar(searchMicros);
    }

    void MainWindow::UpdateStatusBar(double searchMicros)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto stats = ctrl.GetPerfStats();
        auto hk = ::DittoFluent::Core::SettingsManager::FormatHotkeyDisplay(
            ctrl.Settings().hotkeyModifiers, ctrl.Settings().hotkeyVk);

        std::wostringstream left;
        left << stats.totalClips << L" clips";
        if (stats.pinnedClips > 0) left << L" · " << stats.pinnedClips << L" pinned";
        left << L" · " << hk;
        StatusLeftText().Text(hstring(left.str()));

        std::wostringstream perf;
        perf << std::fixed << std::setprecision(1) << stats.workingSetMB << L" MB RAM";
        if (searchMicros > 0.0)
        {
            if (searchMicros < 1000.0) perf << L" · " << static_cast<int>(searchMicros) << L" µs";
            else perf << L" · " << std::setprecision(2) << (searchMicros / 1000.0) << L" ms";
        }
        StatusPerfText().Text(hstring(perf.str()));
    }

    winrt::DittoFluent::ClipItemViewModel MainWindow::SelectedClip()
    {
        auto sel = ClipListView().SelectedItem();
        if (!sel) return nullptr;
        return sel.try_as<winrt::DittoFluent::ClipItemViewModel>();
    }

    std::vector<int64_t> MainWindow::GetSelectedClipIds()
    {
        std::vector<int64_t> ids;
        auto selItems = ClipListView().SelectedItems();
        for (uint32_t i = 0; i < selItems.Size(); ++i)
        {
            if (auto vm = selItems.GetAt(i).try_as<winrt::DittoFluent::ClipItemViewModel>(); vm && !vm.IsGroup())
                ids.push_back(vm.ClipId());
        }
        return ids;
    }

    void MainWindow::UpdateMultiSelectBar()
    {
        auto ids = GetSelectedClipIds();
        if (ids.size() >= 2)
        {
            MultiSelectCountText().Text(hstring(std::to_wstring(ids.size()) + L" clips selected"));
            MultiSelectBar().Visibility(Visibility::Visible);
        }
        else
        {
            MultiSelectBar().Visibility(Visibility::Collapsed);
        }
    }

    void MainWindow::ExecutePasteSelected(::DittoFluent::Core::PasteTransform transform)
    {
        auto ids = GetSelectedClipIds();
        if (ids.size() >= 2)
        {
            auto& ctrl = ::DittoFluent::Core::AppController::Instance();
            if (!ctrl.Settings().keepOpenPinned) HidePopupWindow();
            ctrl.PasteMultipleClips(ids, L"\r\n", ctrl.Settings().autoPasteOnSelect);
            return;
        }

        auto item = SelectedClip();
        if (!item) return;

        if (item.IsGroup())
        {
            m_activeGroupId = item.ClipId();
            m_activeGroupName = item.PreviewText().c_str();
            m_activeFilter = ::DittoFluent::Core::FilterMode::All;
            UpdateFilterPillStates();
            PopulateList();
            return;
        }

        ExecutePasteById(item.ClipId(), transform);
    }

    void MainWindow::ExecutePasteById(int64_t clipId, ::DittoFluent::Core::PasteTransform transform)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        bool autoPaste = ctrl.Settings().autoPasteOnSelect;
        if (!ctrl.Settings().keepOpenPinned) HidePopupWindow();
        ctrl.PasteClip(clipId, transform, autoPaste);
    }

    void MainWindow::RootGrid_KeyDown(IInspectable const&, KeyRoutedEventArgs const& e)
    {
        if (m_dialogOpen) return;
        bool ctrlDown = IsKeyDownNow(VirtualKey::Control);
        bool shiftDown = IsKeyDownNow(VirtualKey::Shift);
        bool altDown = IsKeyDownNow(VirtualKey::Menu);
        bool winDown = IsKeyDownNow(VirtualKey::LeftWindows) || IsKeyDownNow(VirtualKey::RightWindows);

        uint32_t mods = 0;
        if (ctrlDown) mods |= MOD_CONTROL;
        if (altDown) mods |= MOD_ALT;
        if (shiftDown) mods |= MOD_SHIFT;
        if (winDown) mods |= MOD_WIN;
        uint32_t vk = static_cast<uint32_t>(e.Key());

        auto xamlRoot = RootGrid().XamlRoot();
        bool typingInSearch = xamlRoot && (FocusManager::GetFocusedElement(xamlRoot) == SearchBox());
        bool hasNonShiftModifier = (ctrlDown || altDown || winDown);

        // Quick-paste top 9 clips with Alt+1..9 (Shift+Alt+1..9 for plain text)
        if (altDown && !ctrlDown && e.Key() >= VirtualKey::Number1 && e.Key() <= VirtualKey::Number9)
        {
            uint32_t idx = static_cast<uint32_t>(e.Key()) - static_cast<uint32_t>(VirtualKey::Number1);
            if (idx < m_items.Size())
            {
                auto vm = m_items.GetAt(idx);
                if (!vm.IsGroup())
                {
                    ExecutePasteById(vm.ClipId(), shiftDown
                        ? ::DittoFluent::Core::PasteTransform::PlainText
                        : ::DittoFluent::Core::PasteTransform::Default);
                    e.Handled(true);
                    return;
                }
            }
        }

        // Escape always clears search -> exits group -> hides to tray
        if (e.Key() == VirtualKey::Escape)
        {
            if (!SearchBox().Text().empty())
            {
                SearchBox().Text(L"");
                e.Handled(true);
            }
            else if (m_activeGroupId >= 0)
            {
                m_activeGroupId = -1;
                m_activeGroupName.clear();
                PopulateList();
                e.Handled(true);
            }
            else
            {
                HidePopupWindow();
                e.Handled(true);
            }
            return;
        }

        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        const auto& s = ctrl.Settings();

        auto allowedWhileTyping = [&](const ::DittoFluent::Core::KeyBinding& kb, bool allowReturn) -> bool {
            if (!typingInSearch) return true;
            if (hasNonShiftModifier) return true;
            if (allowReturn && kb.vk == VK_RETURN) return true;
            if (kb.vk >= VK_F1 && kb.vk <= VK_F12) return true;
            return false;
        };

        if (MatchesKeyBinding(s.kbPastePlain, mods, vk) && allowedWhileTyping(s.kbPastePlain, true))
        {
            ExecutePasteSelected(::DittoFluent::Core::PasteTransform::PlainText);
            e.Handled(true);
            return;
        }
        if (MatchesKeyBinding(s.kbPaste, mods, vk) && allowedWhileTyping(s.kbPaste, true))
        {
            ExecutePasteSelected(::DittoFluent::Core::PasteTransform::Default);
            e.Handled(true);
            return;
        }
        if (MatchesKeyBinding(s.kbFocusSearch, mods, vk) && allowedWhileTyping(s.kbFocusSearch, false))
        {
            SearchBox().Focus(FocusState::Programmatic);
            SearchBox().SelectAll();
            e.Handled(true);
            return;
        }
        if (MatchesKeyBinding(s.kbTogglePreview, mods, vk) && allowedWhileTyping(s.kbTogglePreview, false))
        {
            SetPreviewPaneOpen(!m_previewOpen);
            e.Handled(true);
            return;
        }
        if (MatchesKeyBinding(s.kbTogglePin, mods, vk) && allowedWhileTyping(s.kbTogglePin, false))
        {
            if (auto item = SelectedClip())
            {
                ctrl.TogglePin(item.ClipId());
                e.Handled(true);
            }
            return;
        }
        if (MatchesKeyBinding(s.kbEditClip, mods, vk) && allowedWhileTyping(s.kbEditClip, false))
        {
            if (auto item = SelectedClip(); item && !item.IsGroup())
            {
                ShowEditClipDialogAsync(item.ClipId());
                e.Handled(true);
            }
            return;
        }
        if (MatchesKeyBinding(s.kbDeleteClip, mods, vk) && allowedWhileTyping(s.kbDeleteClip, false))
        {
            auto ids = GetSelectedClipIds();
            if (!ids.empty())
            {
                for (int64_t id : ids) ctrl.DeleteClip(id);
                e.Handled(true);
            }
            return;
        }
        if (MatchesKeyBinding(s.kbOpenSettings, mods, vk) && allowedWhileTyping(s.kbOpenSettings, false))
        {
            if (auto cb = ctrl.onOpenSettingsWindow) cb();
            e.Handled(true);
            return;
        }
        if (MatchesKeyBinding(s.kbAddToQueue, mods, vk) && allowedWhileTyping(s.kbAddToQueue, false))
        {
            auto ids = GetSelectedClipIds();
            if (!ids.empty())
            {
                for (int64_t id : ids) ctrl.EnqueueClip(id);
                RefreshQueueBanner();
                ShowToast(L"Added to Paste Queue", hstring(std::to_wstring(ids.size()) + (ids.size() == 1 ? L" clip queued." : L" clips queued.")), InfoBarSeverity::Informational);
                e.Handled(true);
            }
            return;
        }
        if (MatchesKeyBinding(s.kbOcrImage, mods, vk) && allowedWhileTyping(s.kbOcrImage, false))
        {
            if (auto item = SelectedClip(); item && item.IsImage())
            {
                RunOcrOnClip(item.ClipId());
                e.Handled(true);
            }
            return;
        }
        if (MatchesKeyBinding(s.kbNewGroup, mods, vk) && allowedWhileTyping(s.kbNewGroup, false))
        {
            ShowNewGroupDialogAsync();
            e.Handled(true);
            return;
        }
    }

    void MainWindow::SearchBox_TextChanged(IInspectable const&, TextChangedEventArgs const&)
    {
        if (!m_initialized) return;
        PopulateList();
    }

    void MainWindow::SearchBox_KeyDown(IInspectable const&, KeyRoutedEventArgs const& e)
    {
        if (m_items.Size() == 0) return;

        int idx = ClipListView().SelectedIndex();
        if (e.Key() == VirtualKey::Down)
        {
            int next = std::min<int>(static_cast<int>(m_items.Size()) - 1, idx + 1);
            ClipListView().SelectedIndex(next);
            ClipListView().ScrollIntoView(m_items.GetAt(next));
            e.Handled(true);
        }
        else if (e.Key() == VirtualKey::Up)
        {
            int prev = std::max<int>(0, idx - 1);
            ClipListView().SelectedIndex(prev);
            ClipListView().ScrollIntoView(m_items.GetAt(prev));
            e.Handled(true);
        }
    }

    void MainWindow::ClearSearchButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        SearchBox().Text(L"");
        SearchBox().Focus(FocusState::Programmatic);
    }

    void MainWindow::UpdateFilterPillStates()
    {
        int active = static_cast<int>(m_activeFilter);
        FilterAllBtn().IsChecked(active == 0);
        FilterPinnedBtn().IsChecked(active == 1);
        FilterTextBtn().IsChecked(active == 2);
        FilterImagesBtn().IsChecked(active == 3);
        FilterLinksBtn().IsChecked(active == 4);
        FilterFilesBtn().IsChecked(active == 5);
        FilterGroupsBtn().IsChecked(active == 6);
    }

    void MainWindow::FilterPill_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (auto btn = sender.try_as<Primitives::ToggleButton>())
        {
            auto tagStr = unbox_value_or<hstring>(btn.Tag(), L"0");
            m_activeFilter = static_cast<::DittoFluent::Core::FilterMode>(std::stoi(tagStr.c_str()));
            if (m_activeFilter == ::DittoFluent::Core::FilterMode::Groups)
            {
                m_activeGroupId = -1;
                m_activeGroupName.clear();
            }
            UpdateFilterPillStates();
            PopulateList();
        }
    }

    void MainWindow::BackToAllGroupsBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_activeGroupId = -1;
        m_activeGroupName.clear();
        PopulateList();
    }

    void MainWindow::QueueModeToggleButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        bool on = QueueModeToggleButton().IsChecked().GetBoolean();
        ::DittoFluent::Core::AppController::Instance().SetQueueMode(on);
        RefreshQueueBanner();
    }

    void MainWindow::QueuePasteNextButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        if (!ctrl.Settings().keepOpenPinned) HidePopupWindow();
        ctrl.PasteNextFromQueue();
    }

    void MainWindow::QueueClearButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ::DittoFluent::Core::AppController::Instance().ClearQueue();
        RefreshQueueBanner();
    }

    void MainWindow::MultiPasteNewline_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto ids = GetSelectedClipIds();
        if (ids.empty()) return;
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        if (!ctrl.Settings().keepOpenPinned) HidePopupWindow();
        ctrl.PasteMultipleClips(ids, L"\r\n", ctrl.Settings().autoPasteOnSelect);
    }

    void MainWindow::MultiPasteComma_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto ids = GetSelectedClipIds();
        if (ids.empty()) return;
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        if (!ctrl.Settings().keepOpenPinned) HidePopupWindow();
        ctrl.PasteMultipleClips(ids, L", ", ctrl.Settings().autoPasteOnSelect);
    }

    void MainWindow::MultiQueueAll_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto ids = GetSelectedClipIds();
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        for (int64_t id : ids) ctrl.EnqueueClip(id);
        RefreshQueueBanner();
        ShowToast(L"Added to Paste Queue", hstring(std::to_wstring(ids.size()) + L" clips queued for FIFO paste."), InfoBarSeverity::Informational);
    }

    void MainWindow::MultiDeleteAll_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto ids = GetSelectedClipIds();
        for (int64_t id : ids) ::DittoFluent::Core::AppController::Instance().DeleteClip(id);
    }

    void MainWindow::SetPreviewPaneOpen(bool open)
    {
        m_previewOpen = open;
        PreviewToggleButton().IsChecked(open);
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();
        s.showPreviewPane = open;

        PreviewPaneBorder().Visibility(open ? Visibility::Visible : Visibility::Collapsed);
        PreviewPaneColumn().Width(open ? GridLength{ 320.0, GridUnitType::Pixel } : GridLength{ 0.0, GridUnitType::Pixel });

        int targetW = s.windowWidth + (open ? 320 : 0);
        AppWindow().Resize({ targetW, AppWindow().Size().Height });

        if (open) UpdatePreviewPane(SelectedClip());
        else ClearPreviewSurfaces();
    }

    void MainWindow::PreviewToggleButton_Click(IInspectable const&, RoutedEventArgs const&) { SetPreviewPaneOpen(!m_previewOpen); }

    void MainWindow::PinWindowToggleButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        ctrl.Settings().keepOpenPinned = PinWindowToggleButton().IsChecked().GetBoolean();
        ctrl.NotifySettingsChanged();
    }

    void MainWindow::PauseCaptureToggleButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        bool paused = PauseCaptureToggleButton().IsChecked().GetBoolean();
        ctrl.Settings().capturePaused = paused;
        ctrl.Tray().UpdateTrayTooltip(paused);
        ctrl.NotifySettingsChanged();
    }

    void MainWindow::NewGroupButton_Click(IInspectable const&, RoutedEventArgs const&) { ShowNewGroupDialogAsync(); }

    void MainWindow::SettingsButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (auto cb = ::DittoFluent::Core::AppController::Instance().onOpenSettingsWindow) cb();
    }

    void MainWindow::CloseToTrayButton_Click(IInspectable const&, RoutedEventArgs const&) { HidePopupWindow(); }

    void MainWindow::BannerImportButton_Click(IInspectable const&, RoutedEventArgs const&) { RunDittoImportAsync(); }

    void MainWindow::BannerOpenUpdateButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        UpdateAvailableBanner().IsOpen(false);
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        if (ctrl.onOpenAboutUpdates) ctrl.onOpenAboutUpdates();
        else if (ctrl.onOpenSettingsWindow) ctrl.onOpenSettingsWindow();
    }

    void MainWindow::RunDittoImportAsync()
    {
        BannerImportButton().IsEnabled(false);
        BannerImportButton().Content(box_value(L"Importing..."));

        auto dispatcher = DispatcherQueue();
        auto weakWin = get_weak();
        ::DittoFluent::Core::AppController::Instance().PostBackgroundWork([weakWin, dispatcher]() {
            auto stats = ::DittoFluent::Core::AppController::Instance().ImportClassicDitto();
            dispatcher.TryEnqueue([weakWin, stats]() {
                if (auto self = weakWin.get())
                {
                    self->BannerImportButton().IsEnabled(true);
                    self->BannerImportButton().Content(box_value(L"Import Now"));
                    if (stats.errorMessage.empty())
                    {
                        std::wostringstream msg;
                        msg << L"Imported " << stats.clipsImported << L" clips";
                        if (stats.groupsImported > 0) msg << L" & " << stats.groupsImported << L" groups";
                        if (stats.bytesSavedByDedup > 0)
                            msg << L" · Saved " << std::fixed << std::setprecision(1)
                                << (stats.bytesSavedByDedup / (1024.0 * 1024.0)) << L" MB via PNG compression!";
                        self->DittoImportBanner().Severity(InfoBarSeverity::Success);
                        self->DittoImportBanner().Title(L"Ditto history imported");
                        self->DittoImportBanner().Message(hstring(msg.str()));
                        self->DittoImportBanner().ActionButton(nullptr);
                    }
                    else
                    {
                        self->DittoImportBanner().Severity(InfoBarSeverity::Error);
                        self->DittoImportBanner().Title(L"Import failed");
                        self->DittoImportBanner().Message(hstring(stats.errorMessage));
                    }
                    self->PopulateList();
                }
            });
        });
    }

    void MainWindow::ExecuteMouseAction(::DittoFluent::Core::MouseClickAction action, winrt::DittoFluent::ClipItemViewModel const& vm)
    {
        if (!vm) return;
        using MA = ::DittoFluent::Core::MouseClickAction;

        if (vm.IsGroup())
        {
            if (action == MA::PasteDefault || action == MA::PastePlainText)
            {
                m_activeGroupId = vm.ClipId();
                m_activeGroupName = vm.PreviewText().c_str();
                m_activeFilter = ::DittoFluent::Core::FilterMode::All;
                UpdateFilterPillStates();
                PopulateList();
            }
            else if (action == MA::SelectAndPreview)
            {
                ClipListView().SelectedItem(vm);
                if (!m_previewOpen) SetPreviewPaneOpen(true);
                else UpdatePreviewPane(vm);
            }
            else if (action == MA::SelectOnly)
            {
                ClipListView().SelectedItem(vm);
            }
            else if (action == MA::DeleteClip)
            {
                ::DittoFluent::Core::AppController::Instance().DeleteClip(vm.ClipId());
            }
            return;
        }

        switch (action)
        {
        case MA::SelectOnly:
            ClipListView().SelectedItem(vm);
            if (m_previewOpen) UpdatePreviewPane(vm);
            break;
        case MA::SelectAndPreview:
            ClipListView().SelectedItem(vm);
            if (!m_previewOpen) SetPreviewPaneOpen(true);
            else UpdatePreviewPane(vm);
            break;
        case MA::PasteDefault:
            ExecutePasteById(vm.ClipId(), ::DittoFluent::Core::PasteTransform::Default);
            break;
        case MA::PastePlainText:
            ExecutePasteById(vm.ClipId(), ::DittoFluent::Core::PasteTransform::PlainText);
            break;
        case MA::EditClip:
            ShowEditClipDialogAsync(vm.ClipId());
            break;
        case MA::TogglePin:
            ::DittoFluent::Core::AppController::Instance().TogglePin(vm.ClipId());
            break;
        case MA::AddToQueue:
            ::DittoFluent::Core::AppController::Instance().EnqueueClip(vm.ClipId());
            RefreshQueueBanner();
            ShowToast(L"Added to Paste Queue", vm.PreviewText(), InfoBarSeverity::Informational);
            break;
        case MA::DeleteClip:
            ::DittoFluent::Core::AppController::Instance().DeleteClip(vm.ClipId());
            break;
        case MA::None:
        default:
            break;
        }
    }

    void MainWindow::ClipListView_ItemClick(IInspectable const&, ItemClickEventArgs const& e)
    {
        // Let Ctrl+Click / Shift+Click build multi-selection cleanly
        if (IsKeyDownNow(VirtualKey::Control) || IsKeyDownNow(VirtualKey::Shift))
            return;

        if (auto vm = e.ClickedItem().try_as<winrt::DittoFluent::ClipItemViewModel>())
        {
            auto action = ::DittoFluent::Core::AppController::Instance().Settings().leftClickAction;
            ExecuteMouseAction(action, vm);
        }
    }

    void MainWindow::ClipListView_DoubleTapped(IInspectable const&, DoubleTappedRoutedEventArgs const& e)
    {
        auto orig = e.OriginalSource().try_as<DependencyObject>();
        if (orig && IsDescendantOfButton(orig, ClipListView())) return;

        auto fe = e.OriginalSource().try_as<FrameworkElement>();
        winrt::DittoFluent::ClipItemViewModel vm{ nullptr };
        while (fe && !vm)
        {
            vm = fe.DataContext().try_as<winrt::DittoFluent::ClipItemViewModel>();
            if (!vm) fe = VisualTreeHelper::GetParent(fe).try_as<FrameworkElement>();
        }
        if (!vm) return;

        auto action = ::DittoFluent::Core::AppController::Instance().Settings().doubleClickAction;
        ExecuteMouseAction(action, vm);
        e.Handled(true);
    }

    void MainWindow::ClipCard_PointerPressed(IInspectable const& sender, PointerRoutedEventArgs const& e)
    {
        auto fe = sender.try_as<FrameworkElement>();
        if (!fe) return;
        auto pt = e.GetCurrentPoint(fe);
        if (!pt.Properties().IsMiddleButtonPressed()) return;

        if (auto vm = fe.DataContext().try_as<winrt::DittoFluent::ClipItemViewModel>())
        {
            auto action = ::DittoFluent::Core::AppController::Instance().Settings().middleClickAction;
            ExecuteMouseAction(action, vm);
            e.Handled(true);
        }
    }

    void MainWindow::ClipListView_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (!m_initialized) return;
        UpdateMultiSelectBar();
        if (m_previewOpen) UpdatePreviewPane(SelectedClip());
    }

    void MainWindow::ClipListView_ContainerContentChanging(ListViewBase const&, ContainerContentChangingEventArgs const& args)
    {
        if (args.InRecycleQueue()) return;
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();
        if (!s.showThumbnails) return;

        if (auto vm = args.Item().try_as<winrt::DittoFluent::ClipItemViewModel>())
        {
            if (vm.IsImage() && vm.ThumbnailSource() == nullptr)
                LoadThumbnailAsync(vm);
        }
    }

    void MainWindow::ClipListView_DragItemsStarting(IInspectable const&, DragItemsStartingEventArgs const& e)
    {
        if (e.Items().Size() == 0) return;
        auto vm = e.Items().GetAt(0).try_as<winrt::DittoFluent::ClipItemViewModel>();
        if (!vm || vm.IsGroup()) return;

        int64_t clipId = vm.ClipId();
        e.Data().RequestedOperation(DataPackageOperation::Copy | DataPackageOperation::Move);
        e.Data().Properties().Insert(L"DittoClipId", box_value(clipId));

        if (vm.IsImage())
        {
            std::vector<uint8_t> raw;
            bool isDib = false;
            if (::DittoFluent::Core::AppController::Instance().Db().GetClipPrimaryImage(clipId, raw, isDib))
            {
                std::vector<uint8_t> png;
                if (isDib)
                {
                    ::DittoFluent::Core::DecodedImageInfo info;
                    if (::DittoFluent::Core::ImageUtils::DibToPng(raw.data(), raw.size(), info))
                        png = std::move(info.pngBytes);
                }
                else png = std::move(raw);

                if (!png.empty())
                {
                    InMemoryRandomAccessStream stream;
                    DataWriter w(stream);
                    w.WriteBytes(array_view<uint8_t const>(png.data(), png.data() + png.size()));
                    w.StoreAsync().get();
                    w.DetachStream();
                    stream.Seek(0);
                    e.Data().SetBitmap(RandomAccessStreamReference::CreateFromStream(stream));
                }
            }
        }
        else
        {
            auto txt = ::DittoFluent::Core::AppController::Instance().Db().GetClipPlainText(clipId);
            if (!txt.empty()) e.Data().SetText(hstring(txt));
        }
    }

    void MainWindow::ClipCard_DragOver(IInspectable const& sender, DragEventArgs const& e)
    {
        if (auto fe = sender.try_as<FrameworkElement>())
        {
            if (auto vm = fe.DataContext().try_as<winrt::DittoFluent::ClipItemViewModel>(); vm && vm.IsGroup())
            {
                if (e.DataView().Properties().HasKey(L"DittoClipId"))
                    e.AcceptedOperation(DataPackageOperation::Move);
            }
        }
    }

    void MainWindow::ClipCard_Drop(IInspectable const& sender, DragEventArgs const& e)
    {
        if (auto fe = sender.try_as<FrameworkElement>())
        {
            if (auto groupVm = fe.DataContext().try_as<winrt::DittoFluent::ClipItemViewModel>(); groupVm && groupVm.IsGroup())
            {
                if (e.DataView().Properties().HasKey(L"DittoClipId"))
                {
                    int64_t clipId = unbox_value<int64_t>(e.DataView().Properties().Lookup(L"DittoClipId"));
                    ::DittoFluent::Core::AppController::Instance().MoveClipToGroup(clipId, groupVm.ClipId());
                    ShowToast(L"Moved to group", L"Clip moved into " + groupVm.PreviewText(), InfoBarSeverity::Success);
                }
            }
        }
    }

    void MainWindow::BuildRichHoverToolTip(FrameworkElement const& fe, winrt::DittoFluent::ClipItemViewModel const& vm)
    {
        if (!fe || !vm) return;
        try
        {
            if (auto existing = ToolTipService::GetToolTip(fe).try_as<ToolTip>())
            {
                if (unbox_value_or<int64_t>(existing.Tag(), -1) == vm.ClipId())
                    return;
            }

            StackPanel root;
            root.Spacing(6);
            root.MaxWidth(360);

            if (vm.IsGroup())
            {
                TextBlock title;
                title.Text(L"Group · " + vm.PreviewText());
                title.FontWeight(Windows::UI::Text::FontWeight{ 600 });
                title.TextWrapping(TextWrapping::Wrap);
                root.Children().Append(title);

                TextBlock created;
                created.Text(L"Created: " + vm.CopiedDateTime());
                created.FontSize(11);
                created.Opacity(0.75);
                root.Children().Append(created);
            }
            else
            {
                // 1. Actual clip content preview (image thumbnail OR full text / file list snippet)
                if (vm.IsImage() && vm.ThumbnailSource() != nullptr)
                {
                    Border imgWrap;
                    imgWrap.CornerRadius({ 6, 6, 6, 6 });
                    imgWrap.MaxWidth(260);
                    imgWrap.MaxHeight(150);
                    Image img;
                    img.Source(vm.ThumbnailSource());
                    img.Stretch(Stretch::Uniform);
                    img.MaxWidth(260);
                    img.MaxHeight(150);
                    imgWrap.Child(img);
                    root.Children().Append(imgWrap);
                }

                std::wstring previewBody;
                if (vm.IsFiles())
                {
                    auto formats = ::DittoFluent::Core::AppController::Instance().Db().GetClipFormats(vm.ClipId());
                    std::wostringstream oss;
                    int shown = 0;
                    for (const auto& f : formats)
                    {
                        if (f.formatName == L"CF_HDROP")
                        {
                            auto files = ::DittoFluent::Core::OcrAndSyntax::ParseHdropFiles(f.data);
                            for (const auto& fi : files)
                            {
                                if (shown >= 8) { oss << L"… +" << (files.size() - shown) << L" more"; break; }
                                oss << (fi.isDir ? L"[Folder] " : L"[File] ") << fi.path << L"\n";
                                ++shown;
                            }
                            break;
                        }
                    }
                    previewBody = oss.str();
                    if (previewBody.empty()) previewBody = vm.PreviewText().c_str();
                }
                else if (vm.IsImage())
                {
                    std::wostringstream oss;
                    oss << L"Image";
                    if (vm.ImageWidth() > 0 && vm.ImageHeight() > 0)
                        oss << L" (" << vm.ImageWidth() << L" × " << vm.ImageHeight() << L" px)";
                    previewBody = oss.str();
                }
                else
                {
                    previewBody = ::DittoFluent::Core::AppController::Instance().Db().GetClipPlainText(vm.ClipId());
                    if (previewBody.empty()) previewBody = vm.PreviewText().c_str();
                    if (previewBody.size() > 640) previewBody = previewBody.substr(0, 640) + L"…";
                }

                TextBlock body;
                body.Text(hstring(previewBody));
                body.TextWrapping(TextWrapping::Wrap);
                body.MaxLines(12);
                body.TextTrimming(TextTrimming::CharacterEllipsis);
                body.FontSize(12);
                if (vm.IsCode())
                    body.FontFamily(FontFamily(L"Cascadia Mono, Consolas, Courier New"));
                root.Children().Append(body);

                // 2. Subtle Fluent divider
                Border div;
                div.Height(1);
                div.Opacity(0.18);
                div.Background(SolidColorBrush(Microsoft::UI::Colors::Gray()));
                div.Margin({ 0, 2, 0, 2 });
                root.Children().Append(div);

                // 3. Structured metadata block (Date & Time, Last Pasted, Source App, Formats & Size)
                StackPanel metaStack;
                metaStack.Spacing(2);
                auto addMetaRow = [&](const wchar_t* label, const std::wstring& val) {
                    if (val.empty()) return;
                    TextBlock tb;
                    tb.Text(hstring(std::wstring(label) + L": " + val));
                    tb.FontSize(11);
                    tb.Opacity(0.78);
                    tb.TextWrapping(TextWrapping::Wrap);
                    metaStack.Children().Append(tb);
                };

                std::wstring copiedVal = vm.CopiedDateTime().c_str();
                if (!vm.RelativeTime().empty())
                    copiedVal += L" (" + std::wstring(vm.RelativeTime().c_str()) + L")";
                addMetaRow(L"Copied", copiedVal);

                std::wstring pastedVal = vm.LastPastedDateTime().c_str();
                if (!pastedVal.empty() && pastedVal != L"Never pasted")
                    addMetaRow(L"Last pasted", pastedVal);

                addMetaRow(L"Source app", vm.SourceAppName().c_str());

                std::wstring typeSize = vm.FormatBadge().c_str();
                if (!vm.SizeLabel().empty())
                    typeSize += L" · " + std::wstring(vm.SizeLabel().c_str());
                if (!vm.FormatsSummary().empty())
                    typeSize += L" · " + std::wstring(vm.FormatsSummary().c_str());
                addMetaRow(L"Details", typeSize);

                root.Children().Append(metaStack);
            }

            ToolTip tip;
            tip.Content(root);
            tip.Tag(box_value(vm.ClipId()));
            ToolTipService::SetToolTip(fe, tip);
        }
        catch (...) {}
    }

    void MainWindow::ClipCard_PointerEntered(IInspectable const& sender, PointerRoutedEventArgs const&)
    {
        if (auto fe = sender.try_as<FrameworkElement>())
        {
            auto vm = fe.DataContext().try_as<winrt::DittoFluent::ClipItemViewModel>();
            if (vm) BuildRichHoverToolTip(fe, vm);
            if (vm && vm.IsGroup()) return;
            if (auto hover = FindDescendantByName(fe, L"CardHoverActions")) hover.Visibility(Visibility::Visible);
            if (auto badges = FindDescendantByName(fe, L"CardBadgesPanel")) badges.Visibility(Visibility::Collapsed);
        }
    }

    void MainWindow::ClipCard_PointerExited(IInspectable const& sender, PointerRoutedEventArgs const&)
    {
        if (auto fe = sender.try_as<FrameworkElement>())
        {
            if (auto hover = FindDescendantByName(fe, L"CardHoverActions")) hover.Visibility(Visibility::Collapsed);
            if (auto badges = FindDescendantByName(fe, L"CardBadgesPanel")) badges.Visibility(Visibility::Visible);
        }
    }

    void MainWindow::HoverPastePlain_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (auto btn = sender.try_as<Button>())
            ExecutePasteById(unbox_value<int64_t>(btn.Tag()), ::DittoFluent::Core::PasteTransform::PlainText);
    }

    void MainWindow::HoverPin_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (auto btn = sender.try_as<Button>())
            ::DittoFluent::Core::AppController::Instance().TogglePin(unbox_value<int64_t>(btn.Tag()));
    }

    void MainWindow::HoverQueue_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (auto btn = sender.try_as<Button>())
        {
            ::DittoFluent::Core::AppController::Instance().EnqueueClip(unbox_value<int64_t>(btn.Tag()));
            RefreshQueueBanner();
        }
    }

    void MainWindow::HoverDelete_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (auto btn = sender.try_as<Button>())
            ::DittoFluent::Core::AppController::Instance().DeleteClip(unbox_value<int64_t>(btn.Tag()));
    }

    winrt::fire_and_forget MainWindow::ApplyThumbnailBytesAsync(
        winrt::DittoFluent::ClipItemViewModel item,
        std::vector<uint8_t> bytes)
    {
        try
        {
            if (!item || bytes.empty()) co_return;
            auto bmp = co_await CreateBitmapFromPngBytesAsync(std::move(bytes));
            if (item && bmp) item.ThumbnailSource(bmp);
        }
        catch (...) {}
    }

    winrt::fire_and_forget MainWindow::ApplyPreviewBytesAsync(
        winrt::weak_ref<MainWindow> weakWin,
        int64_t clipId,
        std::vector<uint8_t> bytes)
    {
        try
        {
            if (bytes.empty()) co_return;
            auto bmp = co_await CreateBitmapFromPngBytesAsync(std::move(bytes));
            if (auto self = weakWin.get())
            {
                auto cur = self->SelectedClip();
                if (cur && cur.ClipId() == clipId && bmp)
                    self->PreviewImageControl().Source(bmp);
            }
        }
        catch (...) {}
    }

    void MainWindow::LoadThumbnailAsync(winrt::DittoFluent::ClipItemViewModel const& item)
    {
        if (!item) return;
        int64_t id = item.ClipId();
        uint64_t gen = m_listGeneration;
        auto dispatcher = DispatcherQueue();
        auto weakWin = get_weak();
        winrt::DittoFluent::ClipItemViewModel itemCopy = item;

        ::DittoFluent::Core::AppController::Instance().PostBackgroundWork([id, gen, itemCopy, weakWin, dispatcher]() mutable {
            auto& ctrl = ::DittoFluent::Core::AppController::Instance();
            std::vector<uint8_t> thumbPng;
            if (!ctrl.Thumbnails().TryGet(id, thumbPng))
            {
                std::vector<uint8_t> raw;
                bool isDib = false;
                if (ctrl.Db().GetClipPrimaryImage(id, raw, isDib))
                {
                    ::DittoFluent::Core::DecodedImageInfo info;
                    if (::DittoFluent::Core::ImageUtils::MakeThumbnailPng(raw.data(), raw.size(), isDib, 96, info))
                    {
                        thumbPng = std::move(info.pngBytes);
                        ctrl.Thumbnails().Put(id, thumbPng);
                    }
                }
            }
            if (thumbPng.empty()) return;

            dispatcher.TryEnqueue([weakWin, gen, itemCopy, bytes = std::move(thumbPng)]() mutable {
                if (auto self = weakWin.get())
                {
                    if (self->m_listGeneration != gen) return;
                    MainWindow::ApplyThumbnailBytesAsync(std::move(itemCopy), std::move(bytes));
                }
            });
        });
    }

    void MainWindow::RenderSyntaxHighlightedCode(const std::wstring& code)
    {
        PreviewCodeBlock().Blocks().Clear();
        Paragraph para;
        bool isDark = (RootGrid().ActualTheme() == ElementTheme::Dark);

        SolidColorBrush kwBrush(isDark ? Windows::UI::Color{ 255, 86, 156, 214 } : Windows::UI::Color{ 255, 0, 92, 197 });
        SolidColorBrush strBrush(isDark ? Windows::UI::Color{ 255, 206, 145, 120 } : Windows::UI::Color{ 255, 163, 21, 21 });
        SolidColorBrush cmtBrush(isDark ? Windows::UI::Color{ 255, 106, 153, 85 } : Windows::UI::Color{ 255, 0, 128, 0 });
        SolidColorBrush numBrush(isDark ? Windows::UI::Color{ 255, 181, 206, 168 } : Windows::UI::Color{ 255, 9, 134, 88 });

        auto spans = ::DittoFluent::Core::OcrAndSyntax::TokenizeCode(code);
        for (const auto& sp : spans)
        {
            Run r;
            r.Text(hstring(sp.text));
            switch (sp.kind)
            {
            case ::DittoFluent::Core::SyntaxTokenKind::Keyword: r.Foreground(kwBrush); break;
            case ::DittoFluent::Core::SyntaxTokenKind::String: r.Foreground(strBrush); break;
            case ::DittoFluent::Core::SyntaxTokenKind::Comment: r.Foreground(cmtBrush); break;
            case ::DittoFluent::Core::SyntaxTokenKind::Number: r.Foreground(numBrush); break;
            default: break;
            }
            para.Inlines().Append(r);
        }
        PreviewCodeBlock().Blocks().Append(para);
    }

    void MainWindow::UpdatePreviewPane(winrt::DittoFluent::ClipItemViewModel const& item)
    {
        PreviewOcrButton().Visibility(Visibility::Collapsed);
        PreviewSaveImageButton().Visibility(Visibility::Collapsed);
        PreviewOpenLinkButton().Visibility(Visibility::Collapsed);
        PreviewRevealFileButton().Visibility(Visibility::Collapsed);
        PreviewTypeActionsPanel().Visibility(Visibility::Collapsed);
        PreviewCodeBlock().Visibility(Visibility::Collapsed);
        PreviewBodyText().Visibility(Visibility::Visible);

        if (!item)
        {
            PreviewHeaderTitle().Text(L"No clip selected");
            PreviewMetaText().Text(L"");
            PreviewBodyText().Text(L"");
            PreviewImageContainer().Visibility(Visibility::Collapsed);
            PreviewColorBanner().Visibility(Visibility::Collapsed);
            PreviewMetaCard().Visibility(Visibility::Collapsed);
            return;
        }

        PreviewHeaderTitle().Text(item.IsGroup() ? L"Clip Group" : item.FormatBadge());
        PreviewMetaText().Text(item.MetaSubtitle() + L" · " + item.RelativeTime());

        // Populate rich metadata details card in Preview Side Panel
        PreviewMetaCard().Visibility(Visibility::Visible);
        PreviewMetaCopiedText().Text(item.CopiedDateTime());
        PreviewMetaPastedText().Text(item.LastPastedDateTime());
        PreviewMetaSourceText().Text(item.SourceAppName());
        PreviewMetaFormatsText().Text(item.FormatsSummary().empty() ? item.FormatBadge() : item.FormatsSummary());
        std::wstring detailsLine = item.SizeLabel().empty() ? L"—" : std::wstring(item.SizeLabel().c_str());

        if (item.ColorSwatchVisibility() == Visibility::Visible)
        {
            PreviewColorBanner().Visibility(Visibility::Visible);
            PreviewColorBanner().Background(SolidColorBrush(item.SwatchColor()));
        }
        else
        {
            PreviewColorBanner().Visibility(Visibility::Collapsed);
        }

        if (item.IsImage())
        {
            PreviewImageContainer().Visibility(Visibility::Visible);
            PreviewTypeActionsPanel().Visibility(Visibility::Visible);
            PreviewOcrButton().Visibility(Visibility::Visible);
            PreviewSaveImageButton().Visibility(Visibility::Visible);
            PreviewBodyText().Text(item.PreviewText());
            if (item.ImageWidth() > 0 && item.ImageHeight() > 0)
            {
                detailsLine = std::to_wstring(item.ImageWidth()) + L" × " + std::to_wstring(item.ImageHeight()) + L" px";
                if (!item.SizeLabel().empty()) detailsLine += L" · " + std::wstring(item.SizeLabel().c_str());
            }
            PreviewMetaDetailsText().Text(hstring(detailsLine));
            LoadPreviewImageAsync(item.ClipId());
        }
        else if (item.IsFiles())
        {
            PreviewImageContainer().Visibility(Visibility::Collapsed);
            PreviewImageControl().Source(nullptr);
            PreviewTypeActionsPanel().Visibility(Visibility::Visible);
            PreviewRevealFileButton().Visibility(Visibility::Visible);

            auto formats = ::DittoFluent::Core::AppController::Instance().Db().GetClipFormats(item.ClipId());
            std::wostringstream oss;
            size_t fileCount = 0;
            for (const auto& f : formats)
            {
                if (f.formatName == L"CF_HDROP")
                {
                    auto files = ::DittoFluent::Core::OcrAndSyntax::ParseHdropFiles(f.data);
                    fileCount = files.size();
                    for (const auto& fe : files)
                    {
                        oss << (fe.isDir ? L"[Folder] " : L"[File] ") << fe.name;
                        if (fe.bytes >= 0) oss << L"  (" << ClipItemViewModel::FormatByteSize(fe.bytes).c_str() << L")";
                        oss << L"\n" << fe.path << L"\n\n";
                    }
                    break;
                }
            }
            auto str = oss.str();
            PreviewBodyText().Text(hstring(str.empty() ? item.PreviewText().c_str() : str));
            if (fileCount > 0)
                detailsLine = std::to_wstring(fileCount) + (fileCount == 1 ? L" path" : L" paths") + (item.SizeLabel().empty() ? L"" : L" · " + std::wstring(item.SizeLabel().c_str()));
            PreviewMetaDetailsText().Text(hstring(detailsLine));
        }
        else
        {
            PreviewImageContainer().Visibility(Visibility::Collapsed);
            PreviewImageControl().Source(nullptr);

            if (item.IsLink())
            {
                PreviewTypeActionsPanel().Visibility(Visibility::Visible);
                PreviewOpenLinkButton().Visibility(Visibility::Visible);
            }

            auto full = ::DittoFluent::Core::AppController::Instance().Db().GetClipPlainText(item.ClipId());
            if (!full.empty() && !item.IsGroup())
            {
                size_t chars = 0, words = 0, lines = 0;
                CountTextStats(full, chars, words, lines);
                std::wostringstream stat;
                if (!item.SizeLabel().empty()) stat << item.SizeLabel().c_str() << L" · ";
                stat << chars << L" chars · " << words << L" words · " << lines << (lines == 1 ? L" line" : L" lines");
                detailsLine = stat.str();
            }
            PreviewMetaDetailsText().Text(hstring(detailsLine));

            if (full.size() > 8192)
                full = full.substr(0, 8192) + L"\n\n... (preview truncated for performance)";

            if (item.IsCode())
            {
                PreviewBodyText().Visibility(Visibility::Collapsed);
                PreviewCodeBlock().Visibility(Visibility::Visible);
                RenderSyntaxHighlightedCode(full);
            }
            else
            {
                PreviewBodyText().FontFamily(FontFamily(L"Segoe UI Variable Text, Segoe UI"));
                PreviewBodyText().Text(hstring(full));
            }
        }
    }

    void MainWindow::LoadPreviewImageAsync(int64_t clipId)
    {
        auto dispatcher = DispatcherQueue();
        auto weakWin = get_weak();
        ::DittoFluent::Core::AppController::Instance().PostBackgroundWork([weakWin, clipId, dispatcher]() {
            std::vector<uint8_t> raw;
            bool isDib = false;
            if (!::DittoFluent::Core::AppController::Instance().Db().GetClipPrimaryImage(clipId, raw, isDib)) return;

            ::DittoFluent::Core::DecodedImageInfo info;
            if (!::DittoFluent::Core::ImageUtils::MakeThumbnailPng(raw.data(), raw.size(), isDib, 640, info)) return;

            dispatcher.TryEnqueue([weakWin, clipId, bytes = std::move(info.pngBytes)]() mutable {
                MainWindow::ApplyPreviewBytesAsync(weakWin, clipId, std::move(bytes));
            });
        });
    }

    void MainWindow::RunOcrOnClip(int64_t clipId)
    {
        auto dispatcher = DispatcherQueue();
        auto weakWin = get_weak();
        ShowToast(L"Running Windows 11 OCR…", L"Extracting text from screenshot", InfoBarSeverity::Informational);

        ::DittoFluent::Core::AppController::Instance().PostBackgroundWork([weakWin, clipId, dispatcher]() {
            std::vector<uint8_t> raw;
            bool isDib = false;
            std::wstring extracted;
            if (::DittoFluent::Core::AppController::Instance().Db().GetClipPrimaryImage(clipId, raw, isDib))
            {
                extracted = ::DittoFluent::Core::OcrAndSyntax::ExtractTextFromImageBytes(raw, isDib);
            }
            if (!extracted.empty())
            {
                ::DittoFluent::Core::AppController::Instance().CopyPlainTextToClipboard(extracted);
            }
            dispatcher.TryEnqueue([weakWin, extracted]() {
                if (auto self = weakWin.get())
                {
                    if (!extracted.empty())
                    {
                        self->ShowToast(
                            L"OCR text copied to clipboard",
                            hstring(std::to_wstring(extracted.size()) + L" characters extracted."),
                            InfoBarSeverity::Success);
                    }
                    else
                    {
                        self->ShowToast(L"No text found", L"Windows OCR did not detect readable text in this image.", InfoBarSeverity::Warning);
                    }
                }
            });
        });
    }

    void MainWindow::SaveImageClipAsPng(int64_t clipId)
    {
        std::vector<uint8_t> raw;
        bool isDib = false;
        if (!::DittoFluent::Core::AppController::Instance().Db().GetClipPrimaryImage(clipId, raw, isDib))
            return;

        std::vector<uint8_t> png;
        if (isDib)
        {
            ::DittoFluent::Core::DecodedImageInfo info;
            if (!::DittoFluent::Core::ImageUtils::DibToPng(raw.data(), raw.size(), info)) return;
            png = std::move(info.pngBytes);
        }
        else png = std::move(raw);

        wchar_t fileBuf[MAX_PATH] = L"clip_image.png";
        OPENFILENAMEW ofn{};
        ofn.lStructSize = sizeof(ofn);
        ofn.hwndOwner = m_hwnd;
        ofn.lpstrFilter = L"PNG Image (*.png)\0*.png\0All Files (*.*)\0*.*\0";
        ofn.lpstrFile = fileBuf;
        ofn.nMaxFile = MAX_PATH;
        ofn.lpstrDefExt = L"png";
        ofn.Flags = OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST;

        m_dialogOpen = true;
        bool saved = (GetSaveFileNameW(&ofn) != FALSE);
        m_dialogOpen = false;

        if (saved)
        {
            std::ofstream out(fileBuf, std::ios::binary | std::ios::trunc);
            if (out.is_open())
            {
                out.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
                ShowToast(L"Image saved", hstring(fileBuf), InfoBarSeverity::Success);
            }
        }
    }

    void MainWindow::OpenLinkClip(int64_t clipId)
    {
        auto url = ::DittoFluent::Core::AppController::Instance().Db().GetClipPlainText(clipId);
        if (url.empty()) return;
        size_t s = 0;
        while (s < url.size() && std::iswspace(url[s])) ++s;
        url = url.substr(s);
        if (url.rfind(L"www.", 0) == 0) url = L"https://" + url;
        ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    }

    void MainWindow::RevealFirstFileClip(int64_t clipId)
    {
        auto formats = ::DittoFluent::Core::AppController::Instance().Db().GetClipFormats(clipId);
        for (const auto& f : formats)
        {
            if (f.formatName == L"CF_HDROP")
            {
                auto files = ::DittoFluent::Core::OcrAndSyntax::ParseHdropFiles(f.data);
                if (!files.empty())
                {
                    std::wstring arg = L"/select,\"" + files.front().path + L"\"";
                    ShellExecuteW(nullptr, L"open", L"explorer.exe", arg.c_str(), nullptr, SW_SHOWNORMAL);
                }
                break;
            }
        }
    }

    void MainWindow::PreviewOcrButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (auto item = SelectedClip(); item && item.IsImage()) RunOcrOnClip(item.ClipId());
    }

    void MainWindow::PreviewSaveImageButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (auto item = SelectedClip(); item && item.IsImage()) SaveImageClipAsPng(item.ClipId());
    }

    void MainWindow::PreviewOpenLinkButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (auto item = SelectedClip(); item && item.IsLink()) OpenLinkClip(item.ClipId());
    }

    void MainWindow::PreviewRevealFileButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (auto item = SelectedClip(); item && item.IsFiles()) RevealFirstFileClip(item.ClipId());
    }

    void MainWindow::ClipListView_RightTapped(IInspectable const&, RightTappedRoutedEventArgs const& e)
    {
        auto fe = e.OriginalSource().try_as<FrameworkElement>();
        winrt::DittoFluent::ClipItemViewModel item{ nullptr };
        while (fe && !item)
        {
            item = fe.DataContext().try_as<winrt::DittoFluent::ClipItemViewModel>();
            if (!item) fe = VisualTreeHelper::GetParent(fe).try_as<FrameworkElement>();
        }
        if (!item) return;

        if (ClipListView().SelectedItems().Size() <= 1)
            ClipListView().SelectedItem(item);
        ShowClipContextMenu(item, e.GetPosition(ClipListView()));
    }

    void MainWindow::ShowClipContextMenu(winrt::DittoFluent::ClipItemViewModel const& item, Windows::Foundation::Point const& pt)
    {
        MenuFlyout menu;
        auto makeIcon = [](wchar_t const* glyph) {
            FontIcon ic;
            ic.FontFamily(FontFamily(L"Segoe Fluent Icons, Segoe MDL2 Assets"));
            ic.Glyph(glyph);
            return ic;
        };

        int64_t clipId = item.ClipId();

        if (item.IsGroup())
        {
            MenuFlyoutItem openItem;
            openItem.Text(L"Open Group");
            openItem.Icon(makeIcon(L"\uE8D5"));
            openItem.Click([this, clipId, name = std::wstring(item.PreviewText().c_str())](auto&&, auto&&) {
                m_activeGroupId = clipId;
                m_activeGroupName = name;
                m_activeFilter = ::DittoFluent::Core::FilterMode::All;
                UpdateFilterPillStates();
                PopulateList();
            });
            menu.Items().Append(openItem);

            MenuFlyoutItem delItem;
            delItem.Text(L"Delete Group");
            delItem.Icon(makeIcon(L"\uE74D"));
            delItem.Click([clipId](auto&&, auto&&) {
                ::DittoFluent::Core::AppController::Instance().DeleteClip(clipId);
            });
            menu.Items().Append(delItem);
        }
        else
        {
            const auto& st = ::DittoFluent::Core::AppController::Instance().Settings();
            auto fmtKb = [](const ::DittoFluent::Core::KeyBinding& kb) -> hstring {
                if (kb.vk == 0) return L"";
                return hstring(::DittoFluent::Core::SettingsManager::FormatHotkeyDisplay(kb.mods, kb.vk));
            };

            MenuFlyoutItem pasteItem;
            pasteItem.Text(L"Paste");
            pasteItem.Icon(makeIcon(L"\uE77F"));
            pasteItem.KeyboardAcceleratorTextOverride(fmtKb(st.kbPaste));
            pasteItem.Click([this, clipId](auto&&, auto&&) {
                ExecutePasteById(clipId, ::DittoFluent::Core::PasteTransform::Default);
            });
            menu.Items().Append(pasteItem);

            MenuFlyoutItem plainItem;
            plainItem.Text(L"Paste as Plain Text");
            plainItem.Icon(makeIcon(L"\uE8D2"));
            plainItem.KeyboardAcceleratorTextOverride(fmtKb(st.kbPastePlain));
            plainItem.Click([this, clipId](auto&&, auto&&) {
                ExecutePasteById(clipId, ::DittoFluent::Core::PasteTransform::PlainText);
            });
            menu.Items().Append(plainItem);

            MenuFlyoutSubItem transformSub;
            transformSub.Text(L"Transform & Paste");
            transformSub.Icon(makeIcon(L"\uE8AC"));
            auto addTransform = [&](wchar_t const* label, ::DittoFluent::Core::PasteTransform t) {
                MenuFlyoutItem mi;
                mi.Text(label);
                mi.Click([this, clipId, t](auto&&, auto&&) { ExecutePasteById(clipId, t); });
                transformSub.Items().Append(mi);
            };
            addTransform(L"Trim Whitespace", ::DittoFluent::Core::PasteTransform::Trimmed);
            addTransform(L"UPPERCASE", ::DittoFluent::Core::PasteTransform::Uppercase);
            addTransform(L"lowercase", ::DittoFluent::Core::PasteTransform::Lowercase);
            addTransform(L"Join into Single Line", ::DittoFluent::Core::PasteTransform::SingleLine);
            menu.Items().Append(transformSub);

            // Type-specific smart actions right in context menu!
            if (item.IsImage())
            {
                menu.Items().Append(MenuFlyoutSeparator());
                MenuFlyoutItem ocrItem;
                ocrItem.Text(L"Copy Text from Image (OCR)");
                ocrItem.Icon(makeIcon(L"\uE8D3"));
                ocrItem.Click([this, clipId](auto&&, auto&&) { RunOcrOnClip(clipId); });
                menu.Items().Append(ocrItem);

                MenuFlyoutItem saveImg;
                saveImg.Text(L"Save Image as PNG...");
                saveImg.Icon(makeIcon(L"\uE74E"));
                saveImg.Click([this, clipId](auto&&, auto&&) { SaveImageClipAsPng(clipId); });
                menu.Items().Append(saveImg);
            }
            else if (item.IsLink())
            {
                menu.Items().Append(MenuFlyoutSeparator());
                MenuFlyoutItem openLink;
                openLink.Text(L"Open Link in Browser");
                openLink.Icon(makeIcon(L"\uE774"));
                openLink.Click([this, clipId](auto&&, auto&&) { OpenLinkClip(clipId); });
                menu.Items().Append(openLink);
            }
            else if (item.IsFiles())
            {
                menu.Items().Append(MenuFlyoutSeparator());
                MenuFlyoutItem revealFile;
                revealFile.Text(L"Reveal in File Explorer");
                revealFile.Icon(makeIcon(L"\uE8B7"));
                revealFile.Click([this, clipId](auto&&, auto&&) { RevealFirstFileClip(clipId); });
                menu.Items().Append(revealFile);
            }

            menu.Items().Append(MenuFlyoutSeparator());

            MenuFlyoutItem queueItem;
            queueItem.Text(L"Add to Sequential Paste Queue");
            queueItem.Icon(makeIcon(L"\uE8FD"));
            queueItem.KeyboardAcceleratorTextOverride(fmtKb(st.kbAddToQueue));
            queueItem.Click([this, clipId](auto&&, auto&&) {
                ::DittoFluent::Core::AppController::Instance().EnqueueClip(clipId);
                RefreshQueueBanner();
            });
            menu.Items().Append(queueItem);

            MenuFlyoutItem pinItem;
            pinItem.Text(item.IsPinned() ? L"Unpin Clip" : L"Pin to Top");
            pinItem.Icon(makeIcon(item.IsPinned() ? L"\uE77A" : L"\uE718"));
            pinItem.KeyboardAcceleratorTextOverride(fmtKb(st.kbTogglePin));
            pinItem.Click([clipId](auto&&, auto&&) {
                ::DittoFluent::Core::AppController::Instance().TogglePin(clipId);
            });
            menu.Items().Append(pinItem);

            MenuFlyoutItem editItem;
            editItem.Text(L"Edit Clip & Alias...");
            editItem.Icon(makeIcon(L"\uE70F"));
            editItem.KeyboardAcceleratorTextOverride(fmtKb(st.kbEditClip));
            editItem.Click([this, clipId](auto&&, auto&&) { ShowEditClipDialogAsync(clipId); });
            menu.Items().Append(editItem);

            auto groups = ::DittoFluent::Core::AppController::Instance().GetGroups();
            MenuFlyoutSubItem moveSub;
            moveSub.Text(L"Move to Group");
            moveSub.Icon(makeIcon(L"\uE8DE"));

            MenuFlyoutItem rootOpt;
            rootOpt.Text(L"All Clips (No Group)");
            rootOpt.Click([clipId](auto&&, auto&&) {
                ::DittoFluent::Core::AppController::Instance().MoveClipToGroup(clipId, -1);
            });
            moveSub.Items().Append(rootOpt);

            for (const auto& g : groups)
            {
                MenuFlyoutItem gi;
                gi.Text(hstring(g.name));
                int64_t gid = g.id;
                gi.Click([clipId, gid](auto&&, auto&&) {
                    ::DittoFluent::Core::AppController::Instance().MoveClipToGroup(clipId, gid);
                });
                moveSub.Items().Append(gi);
            }
            menu.Items().Append(moveSub);

            menu.Items().Append(MenuFlyoutSeparator());

            MenuFlyoutItem delItem;
            delItem.Text(L"Delete");
            delItem.Icon(makeIcon(L"\uE74D"));
            delItem.KeyboardAcceleratorTextOverride(fmtKb(st.kbDeleteClip));
            delItem.Click([clipId](auto&&, auto&&) {
                ::DittoFluent::Core::AppController::Instance().DeleteClip(clipId);
            });
            menu.Items().Append(delItem);
        }

        menu.ShowAt(ClipListView(), pt);
    }

    winrt::fire_and_forget MainWindow::ShowEditClipDialogAsync(int64_t clipId)
    {
        if (m_dialogOpen) co_return;
        auto xamlRoot = RootGrid().XamlRoot();
        if (!xamlRoot) co_return;

        auto strong = get_strong();
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        std::wstring fullText = ctrl.Db().GetClipPlainText(clipId);
        std::wstring curTitle, curAlias;
        if (auto meta = ctrl.FindMetaById(clipId))
        {
            curTitle = meta->title;
            curAlias = meta->quickPasteText;
        }

        StackPanel panel;
        panel.Spacing(10);
        panel.MinWidth(340);

        TextBox titleBox;
        titleBox.Header(box_value(L"Display Title"));
        titleBox.Text(hstring(curTitle));
        titleBox.CornerRadius({ 6, 6, 6, 6 });

        TextBox aliasBox;
        aliasBox.Header(box_value(L"Quick-Paste Alias (optional keyword)"));
        aliasBox.PlaceholderText(L"e.g. sig, email, addr");
        aliasBox.Text(hstring(curAlias));
        aliasBox.CornerRadius({ 6, 6, 6, 6 });

        TextBox bodyBox;
        bodyBox.Header(box_value(L"Clip Content"));
        bodyBox.AcceptsReturn(true);
        bodyBox.TextWrapping(TextWrapping::Wrap);
        bodyBox.Height(160);
        bodyBox.Text(hstring(fullText));
        bodyBox.CornerRadius({ 6, 6, 6, 6 });

        panel.Children().Append(titleBox);
        panel.Children().Append(aliasBox);
        panel.Children().Append(bodyBox);

        ContentDialog dlg;
        dlg.XamlRoot(xamlRoot);
        dlg.Title(box_value(L"Edit Clip"));
        dlg.Content(panel);
        dlg.PrimaryButtonText(L"Save");
        dlg.CloseButtonText(L"Cancel");
        dlg.DefaultButton(ContentDialogButton::Primary);

        m_dialogOpen = true;
        ContentDialogResult res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;

        if (res == ContentDialogResult::Primary)
            ctrl.UpdateClip(clipId, titleBox.Text().c_str(), bodyBox.Text().c_str(), aliasBox.Text().c_str());
    }

    winrt::fire_and_forget MainWindow::ShowNewGroupDialogAsync()
    {
        if (m_dialogOpen) co_return;
        auto xamlRoot = RootGrid().XamlRoot();
        if (!xamlRoot) co_return;

        auto strong = get_strong();
        TextBox nameBox;
        nameBox.Header(box_value(L"Group Name"));
        nameBox.PlaceholderText(L"e.g. Work Snippets, SQL Queries");
        nameBox.CornerRadius({ 6, 6, 6, 6 });
        nameBox.MinWidth(280);

        ContentDialog dlg;
        dlg.XamlRoot(xamlRoot);
        dlg.Title(box_value(L"Create Clip Group"));
        dlg.Content(nameBox);
        dlg.PrimaryButtonText(L"Create");
        dlg.CloseButtonText(L"Cancel");
        dlg.DefaultButton(ContentDialogButton::Primary);

        m_dialogOpen = true;
        ContentDialogResult res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;

        if (res == ContentDialogResult::Primary && !nameBox.Text().empty())
            ::DittoFluent::Core::AppController::Instance().CreateGroup(nameBox.Text().c_str(), m_activeGroupId);
    }

    void MainWindow::PreviewPasteButton_Click(IInspectable const&, RoutedEventArgs const&) { ExecutePasteSelected(::DittoFluent::Core::PasteTransform::Default); }
    void MainWindow::PreviewPastePlainButton_Click(IInspectable const&, RoutedEventArgs const&) { ExecutePasteSelected(::DittoFluent::Core::PasteTransform::PlainText); }
    void MainWindow::PreviewEditButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (auto item = SelectedClip(); item && !item.IsGroup()) ShowEditClipDialogAsync(item.ClipId());
    }
    void MainWindow::PreviewPinButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (auto item = SelectedClip()) ::DittoFluent::Core::AppController::Instance().TogglePin(item.ClipId());
    }
    void MainWindow::PreviewDeleteButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (auto item = SelectedClip()) ::DittoFluent::Core::AppController::Instance().DeleteClip(item.ClipId());
    }
}
