#include "pch.h"
#include "UI/MainWindow.xaml.h"
#include "MainWindow.g.cpp"

#include "Core/AppController.h"
#include "Core/ImageUtils.h"
#include "Core/OcrAndSyntax.h"
#include "Core/TextTransforms.h"

#include <winrt/Microsoft.UI.Composition.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <commctrl.h>
#include <commdlg.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <cwctype>
#include <fstream>
#include <iomanip>
#include <sstream>

#pragma comment(lib, "comctl32.lib")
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

        constexpr UINT WM_APP_DISMISS_OUTSIDE = WM_APP + 215;
        MainWindow* g_activeMainWindow = nullptr;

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

        Windows::Foundation::IAsyncOperation<BitmapImage> CreateBitmapFromPngBytesAsync(std::vector<uint8_t> bytes, int decodeWidth = 0)
        {
            InMemoryRandomAccessStream stream;
            DataWriter writer(stream);
            writer.WriteBytes(array_view<uint8_t const>(bytes.data(), bytes.data() + bytes.size()));
            co_await writer.StoreAsync();
            writer.DetachStream();
            stream.Seek(0);

            BitmapImage bmp;
            if (decodeWidth > 0) bmp.DecodePixelWidth(decodeWidth);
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

        // Register PointerPressed & PointerReleased with handledEventsToo=true so WinUI ListViewItem
        // can NEVER swallow Left-Click, Double-Click, or Middle-Click even in WS_EX_NOACTIVATE mode!
        ClipListView().AddHandler(
            UIElement::PointerPressedEvent(),
            box_value(PointerEventHandler(this, &MainWindow::ClipCard_PointerPressed)),
            true);
        ClipListView().AddHandler(
            UIElement::PointerReleasedEvent(),
            box_value(PointerEventHandler(this, &MainWindow::ClipCard_PointerReleased)),
            true);

        ConfigureWindowChrome();
        ApplyAppearanceAndSettings();
        UpdateFilterPillStates();

        AppWindow().Closing([this](auto&&, Microsoft::UI::Windowing::AppWindowClosingEventArgs const& args) {
            if (!m_allowRealClose)
            {
                args.Cancel(true);
                HidePopupWindow();
            }
            else
            {
                RemoveOutsideClickHook();
                RemoveNoActivateHooks();
                if (g_activeMainWindow == this) g_activeMainWindow = nullptr;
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
            // Non-activating floating popup style (like Windows Clipboard Win+V) so target app NEVER loses focus!
            LONG_PTR ex = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
            SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, ex | WS_EX_NOACTIVATE | WS_EX_TOPMOST);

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
            InstallNoActivateHooks();
        }

        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();
        m_previewOpen = s.showPreviewPane;
        PreviewToggleButton().IsChecked(m_previewOpen);
        PinWindowToggleButton().IsChecked(s.keepOpenPinned);
        PinnedPill().Visibility(s.keepOpenPinned ? Visibility::Visible : Visibility::Collapsed);
        PauseCaptureToggleButton().IsChecked(s.capturePaused);

        int initW = s.windowWidth + (m_previewOpen ? (s.previewPaneWidth + 7) : 0);
        appWin.Resize({ initW, s.windowHeight });
        SetPreviewPaneOpen(m_previewOpen);
    }

    bool MainWindow::ShouldAllowMouseActivateAtScreenPoint(POINT screenPt)
    {
        if (m_dialogOpen || !m_hwnd) return true;
        // Allow activation ONLY when clicking inside the SearchBox so typing search queries works smoothly;
        // all clip clicks, double-clicks, middle-clicks, scrolling & preview clicks stay non-activating (MA_NOACTIVATE)!
        try
        {
            POINT clientPt = screenPt;
            ScreenToClient(m_hwnd, &clientPt);
            UINT dpi = GetDpiForWindow(m_hwnd);
            double scale = (dpi > 0) ? (static_cast<double>(dpi) / 96.0) : 1.0;
            auto transform = SearchBox().TransformToVisual(RootGrid());
            auto topLeft = transform.TransformPoint({ 0.0f, 0.0f });
            double x0 = topLeft.X * scale;
            double y0 = topLeft.Y * scale;
            double x1 = (topLeft.X + SearchBox().ActualWidth() - 130.0) * scale;
            double y1 = (topLeft.Y + SearchBox().ActualHeight()) * scale;
            if (clientPt.x >= x0 && clientPt.x <= x1 && clientPt.y >= y0 && clientPt.y <= y1)
                return true;
        }
        catch (...) {}
        return false;
    }

    LRESULT CALLBACK MainWindow::NoActivateSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData)
    {
        if (msg == WM_NCDESTROY)
        {
            RemoveWindowSubclass(hwnd, &MainWindow::NoActivateSubclassProc, uIdSubclass);
            auto* self = reinterpret_cast<MainWindow*>(dwRefData);
            if (self && hwnd == self->m_hwnd && g_activeMainWindow == self)
                g_activeMainWindow = nullptr;
            return DefSubclassProc(hwnd, msg, wParam, lParam);
        }
        auto* self = reinterpret_cast<MainWindow*>(dwRefData);
        if (msg == WM_MOUSEACTIVATE && self)
        {
            POINT pt{};
            GetCursorPos(&pt);
            if (!self->ShouldAllowMouseActivateAtScreenPoint(pt))
                return MA_NOACTIVATE;
            return MA_ACTIVATE;
        }
        if (msg == WM_EXITSIZEMOVE && self && hwnd == self->m_hwnd)
        {
            LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
            // If dragging/resizing a pinned window activated DittoFluent, immediately return focus to the user's app!
            if (GetForegroundWindow() == self->m_hwnd)
            {
                HWND target = ::DittoFluent::Core::AppController::Instance().ResolvePasteTargetWindow();
                if (target && IsWindow(target))
                    SetForegroundWindow(target);
            }
            return res;
        }
        if (msg == WM_DPICHANGED && self && hwnd == self->m_hwnd && lParam)
        {
            const auto* suggested = reinterpret_cast<const RECT*>(lParam);
            SetWindowPos(hwnd, HWND_TOPMOST,
                suggested->left, suggested->top,
                suggested->right - suggested->left,
                suggested->bottom - suggested->top,
                SWP_NOACTIVATE | SWP_NOZORDER);
            self->EnsureNonActivatingTopmost();
            return 0;
        }
        if (msg == WM_APP_DISMISS_OUTSIDE && self && hwnd == self->m_hwnd)
        {
            auto& s = ::DittoFluent::Core::AppController::Instance().Settings();
            if (self->IsWindowVisibleNow() && s.hideOnDeactivate && !s.keepOpenPinned && !self->m_dialogOpen)
                self->HidePopupWindow();
            return 0;
        }
        return DefSubclassProc(hwnd, msg, wParam, lParam);
    }

    LRESULT CALLBACK MainWindow::OutsideClickMouseHookProc(int nCode, WPARAM wParam, LPARAM lParam)
    {
        if (nCode == HC_ACTION && g_activeMainWindow &&
            (wParam == WM_LBUTTONDOWN || wParam == WM_RBUTTONDOWN || wParam == WM_MBUTTONDOWN))
        {
            auto* ms = reinterpret_cast<MSLLHOOKSTRUCT*>(lParam);
            HWND mainHwnd = g_activeMainWindow->m_hwnd;
            if (mainHwnd && IsWindowVisible(mainHwnd))
            {
                RECT rc{};
                GetWindowRect(mainHwnd, &rc);
                bool insideMain = PtInRect(&rc, ms->pt) != FALSE;
                if (!insideMain)
                {
                    // Don't dismiss if clicking on a DittoFluent context menu, tooltip, or Settings window
                    HWND hit = WindowFromPoint(ms->pt);
                    DWORD hitPid = 0;
                    if (hit) GetWindowThreadProcessId(hit, &hitPid);
                    if (hitPid != GetCurrentProcessId())
                    {
                        PostMessageW(mainHwnd, WM_APP_DISMISS_OUTSIDE, 0, 0);
                    }
                }
            }
        }
        return CallNextHookEx(nullptr, nCode, wParam, lParam);
    }

    void MainWindow::EnsureNonActivatingTopmost()
    {
        if (!m_hwnd) return;
        LONG_PTR ex = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
        LONG_PTR desired = ex | WS_EX_NOACTIVATE | WS_EX_TOPMOST;
        if (desired != ex)
            SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, desired);
        SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        InstallNoActivateHooks();
    }

    void MainWindow::InstallNoActivateHooks()
    {
        if (!m_hwnd) return;
        g_activeMainWindow = this;
        SetWindowSubclass(m_hwnd, &MainWindow::NoActivateSubclassProc, 1, reinterpret_cast<DWORD_PTR>(this));

        // Subclass ALL WinUI child/bridge windows (DesktopChildSiteBridge, InputSite, etc.) so clicks NEVER activate DittoFluent
        EnumChildWindows(m_hwnd, [](HWND child, LPARAM lp) -> BOOL {
            auto* self = reinterpret_cast<MainWindow*>(lp);
            if (child && self)
                SetWindowSubclass(child, &MainWindow::NoActivateSubclassProc, 2, reinterpret_cast<DWORD_PTR>(self));
            return TRUE;
        }, reinterpret_cast<LPARAM>(this));
    }

    void MainWindow::RemoveNoActivateHooks()
    {
        if (!m_hwnd) return;
        EnumChildWindows(m_hwnd, [](HWND child, LPARAM) -> BOOL {
            if (child) RemoveWindowSubclass(child, &MainWindow::NoActivateSubclassProc, 2);
            return TRUE;
        }, 0);
        RemoveWindowSubclass(m_hwnd, &MainWindow::NoActivateSubclassProc, 1);
    }

    void MainWindow::InstallOutsideClickHook()
    {
        if (!m_outsideClickHook)
        {
            g_activeMainWindow = this;
            m_outsideClickHook = SetWindowsHookExW(WH_MOUSE_LL, &MainWindow::OutsideClickMouseHookProc, GetModuleHandleW(nullptr), 0);
        }
    }

    void MainWindow::RemoveOutsideClickHook()
    {
        if (m_outsideClickHook)
        {
            UnhookWindowsHookEx(m_outsideClickHook);
            m_outsideClickHook = nullptr;
        }
    }

    void MainWindow::UpdateDynamicShortcutToolTips()
    {
        const auto& s = ::DittoFluent::Core::AppController::Instance().Settings();
        auto fmt = [](const ::DittoFluent::Core::KeyBinding& kb) -> std::wstring {
            if (kb.vk == 0) return L"";
            return L" (" + ::DittoFluent::Core::SettingsManager::FormatHotkeyDisplay(kb.mods, kb.vk) + L")";
        };
        auto fmtGlobal = [](uint32_t m, uint32_t vk) -> std::wstring {
            if (vk == 0) return L"";
            return L" (" + ::DittoFluent::Core::SettingsManager::FormatHotkeyDisplay(m, vk) + L")";
        };

        ToolTipService::SetToolTip(QueueModeToggleButton(), box_value(hstring(L"Sequential Paste Queue mode" + fmtGlobal(s.queuePasteModifiers, s.queuePasteVk))));
        ToolTipService::SetToolTip(PreviewToggleButton(), box_value(hstring(L"Toggle live preview pane" + fmt(s.kbTogglePreview))));
        ToolTipService::SetToolTip(NewGroupButton(), box_value(hstring(L"Create a new clip group" + fmt(s.kbNewGroup))));
        ToolTipService::SetToolTip(SettingsButton(), box_value(hstring(L"Open Settings" + fmt(s.kbOpenSettings))));
        ToolTipService::SetToolTip(PreviewPasteBtn(), box_value(hstring(L"Paste into active app" + fmt(s.kbPaste))));
        ToolTipService::SetToolTip(PreviewPastePlainBtn(), box_value(hstring(L"Paste as plain unformatted text" + fmt(s.kbPastePlain))));
        ToolTipService::SetToolTip(PreviewEditBtn(), box_value(hstring(L"Edit clip text, alias & hotkey" + fmt(s.kbEditClip))));
        ToolTipService::SetToolTip(PreviewPinBtn(), box_value(hstring(L"Pin or unpin clip" + fmt(s.kbTogglePin))));
        ToolTipService::SetToolTip(PreviewDeleteBtn(), box_value(hstring(L"Delete clip" + fmt(s.kbDeleteClip))));
        SearchBox().PlaceholderText(hstring(L"Search clips, app:code, date:7d..." + fmt(s.kbFocusSearch)));
    }

    void MainWindow::ApplyAppearanceAndSettings()
    {
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();

        ElementTheme theme = ElementTheme::Default;
        if (s.themeMode == ::DittoFluent::Core::AppThemeMode::Light) theme = ElementTheme::Light;
        else if (s.themeMode == ::DittoFluent::Core::AppThemeMode::Dark) theme = ElementTheme::Dark;
        RootGrid().RequestedTheme(theme);

        int desiredBackdrop = static_cast<int>(s.backdropMode);
        if (desiredBackdrop != m_appliedBackdropMode)
        {
            m_appliedBackdropMode = desiredBackdrop;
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
        }

        // Keep popup non-activating & topmost via Win32 SetWindowPos (avoid OverlappedPresenter mutating WS_EX_NOACTIVATE!)
        EnsureNonActivatingTopmost();

        PinWindowToggleButton().IsChecked(s.keepOpenPinned);
        PinnedPill().Visibility(s.keepOpenPinned ? Visibility::Visible : Visibility::Collapsed);
        if (s.keepOpenPinned) RemoveOutsideClickHook();
        else if (IsWindowVisibleNow()) InstallOutsideClickHook();
        PauseCaptureToggleButton().IsChecked(s.capturePaused);
        PausedPill().Visibility(s.capturePaused ? Visibility::Visible : Visibility::Collapsed);
        PauseCaptureIcon().Glyph(s.capturePaused ? L"\uE768" : L"\uE769");
        UpdateDynamicShortcutToolTips();

        // Only rebuild ClipListView if card visual properties actually changed (avoids pointless rebuilds on non-visual setting edits!)
        uint64_t visSig =
            (static_cast<uint64_t>(s.cardDensity) & 0xFu) |
            ((static_cast<uint64_t>(s.fontSize) & 0xFFu) << 4) |
            ((static_cast<uint64_t>(s.previewMaxLines) & 0xFu) << 12) |
            ((s.showThumbnails ? 1ull : 0ull) << 16) |
            ((s.showQuickNumbers ? 1ull : 0ull) << 17);
        if (visSig != m_visualListSignature)
        {
            m_visualListSignature = visSig;
            if (IsWindowVisibleNow()) PopulateList();
            else m_dirtyWhileHidden = true;
        }
    }

    void MainWindow::PositionPopupWindow()
    {
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();
        auto appWin = AppWindow();
        auto sz = appWin.Size();

        POINT anchor{};
        GetCursorPos(&anchor);

        // True Caret-Anchored positioning (Win+V style) using GetGUIThreadInfo, with automatic cursor fallback
        if (s.positionMode == ::DittoFluent::Core::PopupPositionMode::AtCaret)
        {
            HWND target = ::DittoFluent::Core::AppController::Instance().ResolvePasteTargetWindow();
            if (target && IsWindow(target))
            {
                DWORD tid = GetWindowThreadProcessId(target, nullptr);
                GUITHREADINFO gti{};
                gti.cbSize = sizeof(gti);
                if (tid && GetGUIThreadInfo(tid, &gti) && gti.hwndCaret && IsWindow(gti.hwndCaret))
                {
                    POINT caretPt{ gti.rcCaret.left, gti.rcCaret.bottom };
                    if (ClientToScreen(gti.hwndCaret, &caretPt) && (caretPt.x != 0 || caretPt.y != 0))
                    {
                        anchor = caretPt;
                    }
                }
            }
        }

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
        else if (s.positionMode == ::DittoFluent::Core::PopupPositionMode::AtCaret)
        {
            x = anchor.x;
            y = anchor.y + 8;
            if (y + sz.Height > work.bottom) y = anchor.y - sz.Height - 24;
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
        s.windowWidth = std::clamp<int>(sz.Width - (m_previewOpen ? (s.previewPaneWidth + 7) : 0), 340, 1100);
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
        ::DittoFluent::Core::AppController::Instance().TouchActivity();
        PositionPopupWindow();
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

        if (m_items.Size() > 0 && ClipListView().SelectedIndex() < 0)
            ClipListView().SelectedIndex(0);

        if (m_hwnd)
        {
            // Ensure WS_EX_NOACTIVATE + WS_EX_TOPMOST + all bridge children subclassed, then show WITHOUT stealing focus!
            EnsureNonActivatingTopmost();
            SetWindowPos(m_hwnd, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            ShowWindow(m_hwnd, SW_SHOWNOACTIVATE);
            PlayEntranceAnimation();
        }
        if (::DittoFluent::Core::AppController::Instance().Settings().keepOpenPinned)
            RemoveOutsideClickHook();
        else
            InstallOutsideClickHook();
    }

    void MainWindow::PlayEntranceAnimation()
    {
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();
        if (!s.enableEntranceAnimation) return;
        BOOL animEnabled = TRUE;
        SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &animEnabled, 0);
        if (!animEnabled) return;

        try
        {
            auto visual = Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(RootGrid());
            auto comp = visual.Compositor();
            auto anim = comp.CreateScalarKeyFrameAnimation();
            anim.InsertKeyFrame(0.0f, 0.0f);
            anim.InsertKeyFrame(1.0f, 1.0f);
            anim.Duration(std::chrono::milliseconds(110));
            visual.StartAnimation(L"Opacity", anim);
        }
        catch (...) {}
    }

    void MainWindow::HidePopupWindow()
    {
        RemoveOutsideClickHook();
        m_middlePressedClipId = -1;
        m_leftPressedClipId = -1;
        m_lastClickedClipId = -1;
        m_lastClickTick = 0;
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
            m_appIconCache.clear();
            m_lastSelectedVm = nullptr;
            m_dirtyWhileHidden = true;
            ctrl.ReclaimIdleMemory();
        }
    }

    void MainWindow::ClearPreviewSurfaces()
    {
        PreviewImageControl().Source(nullptr);
        PreviewSourceAppIcon().Source(nullptr);
        PreviewBodyText().Text(L"");
        PreviewCodeBlock().Blocks().Clear();
    }

    bool MainWindow::TryIncrementalListRefresh()
    {
        if (m_activeFilter != ::DittoFluent::Core::FilterMode::All || m_activeGroupId >= 0 ||
            !SearchBox().Text().empty() || m_dateFilterDays != 0 || m_items.Size() == 0)
            return false;

        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto& s = ctrl.Settings();
        double searchMicros = 0.0;
        ::DittoFluent::Core::SearchOptions opts;
        auto clips = ctrl.QueryClips(L"", m_activeFilter, m_activeGroupId, searchMicros, opts);
        if (clips.size() != static_cast<size_t>(m_items.Size()) + 1) return false;

        // Find the single inserted clip index (typically right after pinned clips)
        size_t insertIdx = clips.size();
        for (size_t i = 0; i < clips.size(); ++i)
        {
            if (i >= m_items.Size() || clips[i].id != m_items.GetAt(static_cast<uint32_t>(i)).ClipId())
            {
                insertIdx = i;
                break;
            }
        }
        if (insertIdx >= clips.size()) return false;

        // Verify all remaining items match identically so scroll & selection remain untouched!
        for (size_t i = insertIdx; i < m_items.Size(); ++i)
        {
            if (clips[i + 1].id != m_items.GetAt(static_cast<uint32_t>(i)).ClipId())
                return false;
        }

        const auto& meta = clips[insertIdx];
        int quickNum = (s.showQuickNumbers && !meta.isGroup && insertIdx < 9) ? static_cast<int>(insertIdx + 1) : 0;
        auto vm = make<ClipItemViewModel>(meta, quickNum, s.previewMaxLines, static_cast<double>(s.fontSize), s.cardDensity);
        m_items.InsertAt(static_cast<uint32_t>(insertIdx), vm);
        SearchCountText().Text(hstring(std::to_wstring(m_items.Size())));
        UpdateStatusBar(searchMicros);
        return true;
    }

    void MainWindow::RefreshClipsFromController()
    {
        if (!IsWindowVisibleNow())
        {
            m_dirtyWhileHidden = true;
            return;
        }
        if (!TryIncrementalListRefresh())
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
            hdr << L"Sequential Paste Queue · " << count << (count == 1 ? L" item left" : L" items left")
                << (mode ? L" (Recording copies)" : L"");
            QueueHeaderText().Text(hstring(hdr.str()));

            auto nextTitle = ctrl.PeekQueueTitle();
            if (!nextTitle.empty())
                QueueNextText().Text(hstring(L"Press " + hk + L" to paste #1: " + nextTitle));
            else
                QueueNextText().Text(hstring(L"Copy items (#1, #2, #3…), then press " + hk + L" in each field to paste in order"));
        }
    }

    void MainWindow::ShowToast(hstring const& title, hstring const& message, InfoBarSeverity severity, bool showUndo)
    {
        ToastInfoBar().Title(title);
        ToastInfoBar().Message(message);
        ToastInfoBar().Severity(severity);
        m_toastActionMode = showUndo ? 1 : 0;
        ToastUndoButton().Content(box_value(L"Undo"));
        ToastUndoButton().Visibility(showUndo ? Visibility::Visible : Visibility::Collapsed);
        ToastInfoBar().IsOpen(true);
    }

    void MainWindow::ShowUndoDeleteToast(std::wstring const& deletedTitle)
    {
        std::wstring shortTitle = deletedTitle.size() > 48 ? deletedTitle.substr(0, 48) + L"…" : deletedTitle;
        ShowToast(L"Clip deleted", hstring(L"\"" + shortTitle + L"\" removed — press Ctrl+Z or click Undo to restore."), InfoBarSeverity::Informational, true);
    }

    void MainWindow::ShowElevatedPasteHint()
    {
        ToastInfoBar().Title(L"Target app runs as Administrator");
        ToastInfoBar().Message(L"Clip copied — press Ctrl+V manually, or enable Elevated Mode to paste automatically into all Admin apps.");
        ToastInfoBar().Severity(InfoBarSeverity::Informational);
        m_toastActionMode = 2;
        ToastUndoButton().Content(box_value(L"Restart as Admin"));
        ToastUndoButton().Visibility(Visibility::Visible);
        ToastInfoBar().IsOpen(true);
    }

    void MainWindow::OpenGroupFromHotkey(int64_t groupId, std::wstring const& groupName)
    {
        m_activeGroupId = groupId;
        m_activeGroupName = groupName;
        m_activeFilter = ::DittoFluent::Core::FilterMode::All;
        UpdateFilterPillStates();
        ShowPopupWindow();
        PopulateList();
    }

    void MainWindow::ToastUndoButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_toastActionMode == 2)
        {
            ToastInfoBar().IsOpen(false);
            ::DittoFluent::Core::AppController::Instance().RequestRestartElevated(true);
            return;
        }
        if (::DittoFluent::Core::AppController::Instance().UndoLastDelete())
        {
            ShowToast(L"Clip restored", L"Deleted clip has been restored to your history.", InfoBarSeverity::Success, false);
        }
    }

    void MainWindow::RegexSearchToggleButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_regexSearch = RegexSearchToggleButton().IsChecked().GetBoolean();
        PopulateList();
    }

    void MainWindow::DateFilterButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_dateFilterDays == 0) { m_dateFilterDays = 1; DateFilterButton().Content(box_value(L"Today")); }
        else if (m_dateFilterDays == 1) { m_dateFilterDays = 7; DateFilterButton().Content(box_value(L"7d")); }
        else if (m_dateFilterDays == 7) { m_dateFilterDays = 30; DateFilterButton().Content(box_value(L"30d")); }
        else { m_dateFilterDays = 0; DateFilterButton().Content(box_value(L"Any")); }
        PopulateList();
    }

    void MainWindow::PreviewSplitter_PointerPressed(IInspectable const& sender, PointerRoutedEventArgs const& e)
    {
        if (!m_previewOpen) return;
        if (auto el = sender.try_as<UIElement>())
        {
            m_splitterDragging = true;
            m_splitterStartX = e.GetCurrentPoint(RootGrid()).Position().X;
            m_splitterStartWidth = ::DittoFluent::Core::AppController::Instance().Settings().previewPaneWidth;
            el.CapturePointer(e.Pointer());
            e.Handled(true);
        }
    }

    void MainWindow::PreviewSplitter_PointerMoved(IInspectable const&, PointerRoutedEventArgs const& e)
    {
        if (!m_splitterDragging || !m_previewOpen) return;
        double curX = e.GetCurrentPoint(RootGrid()).Position().X;
        double delta = m_splitterStartX - curX; // dragging left widens preview pane!
        int newW = std::clamp<int>(m_splitterStartWidth + static_cast<int>(delta), 240, 640);
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();
        if (newW != s.previewPaneWidth)
        {
            s.previewPaneWidth = newW;
            PreviewPaneColumn().Width({ static_cast<double>(newW), GridUnitType::Pixel });
        }
        e.Handled(true);
    }

    void MainWindow::PreviewSplitter_PointerReleased(IInspectable const& sender, PointerRoutedEventArgs const& e)
    {
        if (!m_splitterDragging) return;
        m_splitterDragging = false;
        if (auto el = sender.try_as<UIElement>()) el.ReleasePointerCapture(e.Pointer());
        ::DittoFluent::Core::AppController::Instance().SettingsMgr().Save();
        e.Handled(true);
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
        ::DittoFluent::Core::SearchOptions opts;
        opts.regexMode = m_regexSearch;
        opts.dateFilterDays = m_dateFilterDays;
        auto clips = ctrl.QueryClips(query, m_activeFilter, m_activeGroupId, searchMicros, opts);

        m_lastSelectedVm = nullptr;
        m_items.Clear();
        int quickNum = 1;
        for (const auto& meta : clips)
        {
            int idx = (s.showQuickNumbers && !meta.isGroup && quickNum <= 9) ? quickNum++ : 0;
            auto vm = make<ClipItemViewModel>(meta, idx, s.previewMaxLines, static_cast<double>(s.fontSize), s.cardDensity);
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

    void MainWindow::UpdateStatusBar(double)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto stats = ctrl.GetPerfStats();

        std::wostringstream left;
        left << stats.totalClips << (stats.totalClips == 1 ? L" clip" : L" clips");
        if (stats.pinnedClips > 0) left << L" · " << stats.pinnedClips << L" pinned";
        StatusLeftText().Text(hstring(left.str()));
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
            ctrl.PasteMultipleClips(ids, L"\r\n", ctrl.Settings().autoPasteOnSelect);
            if (!ctrl.Settings().keepOpenPinned) HidePopupWindow();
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

    void MainWindow::ExecutePasteById(int64_t clipId, ::DittoFluent::Core::PasteTransform transform, bool keepOpenOverride)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        // Check for interactive {{input:Label}} snippet prompts before pasting
        if (transform != ::DittoFluent::Core::PasteTransform::CopyImageAsFile &&
            transform != ::DittoFluent::Core::PasteTransform::CopyImageAsBase64)
        {
            auto rawText = ctrl.Db().GetClipPlainText(clipId);
            auto prompts = ::DittoFluent::Core::TextTransforms::FindInteractivePrompts(rawText);
            if (!prompts.empty())
            {
                ShowPromptAndPasteAsync(clipId, std::move(rawText), std::move(prompts), transform, keepOpenOverride);
                return;
            }
        }

        bool autoPaste = ctrl.Settings().autoPasteOnSelect;
        // Paste FIRST (restores focus synchronously if needed while we still hold rights), THEN dismiss popup!
        ctrl.PasteClip(clipId, transform, autoPaste);
        if (!keepOpenOverride && !ctrl.Settings().keepOpenPinned) HidePopupWindow();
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
        if ((MatchesKeyBinding(s.kbFocusSearch, mods, vk) && allowedWhileTyping(s.kbFocusSearch, false)) ||
            (!typingInSearch && !hasNonShiftModifier && vk == VK_OEM_2))
        {
            if (m_hwnd) SetForegroundWindow(m_hwnd);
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
        // Ctrl+Z undoes last clip delete when not typing inside SearchBox
        if (ctrlDown && !altDown && !shiftDown && e.Key() == VirtualKey::Z && !typingInSearch && ctrl.CanUndoDelete())
        {
            if (ctrl.UndoLastDelete())
                ShowToast(L"Clip restored", L"Deleted clip has been restored to your history.", InfoBarSeverity::Success, false);
            e.Handled(true);
            return;
        }
    }

    void MainWindow::SearchBox_TextChanged(IInspectable const&, TextChangedEventArgs const&)
    {
        if (!m_initialized) return;
        if (SearchBox().Text().empty())
        {
            if (m_searchDebounceTimer) m_searchDebounceTimer.Stop();
            PopulateList();
            return;
        }
        if (!m_searchDebounceTimer)
        {
            m_searchDebounceTimer = DispatcherQueue().CreateTimer();
            m_searchDebounceTimer.Interval(std::chrono::milliseconds(55));
            m_searchDebounceTimer.IsRepeating(false);
            auto weak = get_weak();
            m_searchDebounceTimer.Tick([weak](auto&&, auto&&) {
                if (auto self = weak.get())
                    self->PopulateList();
            });
        }
        m_searchDebounceTimer.Stop();
        m_searchDebounceTimer.Start();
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
        FilterSnippetsBtn().IsChecked(active == 7);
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
        ctrl.PasteNextFromQueue();
        if (!ctrl.Settings().keepOpenPinned) HidePopupWindow();
    }

    void MainWindow::QueueManageButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        ShowQueueManagerDialogAsync();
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
        ctrl.PasteMultipleClips(ids, L"\r\n", ctrl.Settings().autoPasteOnSelect);
        if (!ctrl.Settings().keepOpenPinned) HidePopupWindow();
    }

    void MainWindow::MultiPasteComma_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto ids = GetSelectedClipIds();
        if (ids.empty()) return;
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        ctrl.PasteMultipleClips(ids, L", ", ctrl.Settings().autoPasteOnSelect);
        if (!ctrl.Settings().keepOpenPinned) HidePopupWindow();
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
        int paneW = std::clamp<int>(s.previewPaneWidth, 240, 640);

        PreviewSplitter().Visibility(open ? Visibility::Visible : Visibility::Collapsed);
        PreviewPaneBorder().Visibility(open ? Visibility::Visible : Visibility::Collapsed);
        PreviewPaneColumn().Width(open ? GridLength{ static_cast<double>(paneW), GridUnitType::Pixel } : GridLength{ 0.0, GridUnitType::Pixel });

        int targetW = s.windowWidth + (open ? (paneW + 7) : 0);
        AppWindow().Resize({ targetW, AppWindow().Size().Height });

        if (open) UpdatePreviewPane(SelectedClip());
        else ClearPreviewSurfaces();
    }

    void MainWindow::PreviewToggleButton_Click(IInspectable const&, RoutedEventArgs const&) { SetPreviewPaneOpen(!m_previewOpen); }

    void MainWindow::PinWindowToggleButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        bool pinned = PinWindowToggleButton().IsChecked().GetBoolean();
        ctrl.Settings().keepOpenPinned = pinned;
        ctrl.SettingsMgr().Save();
        PinnedPill().Visibility(pinned ? Visibility::Visible : Visibility::Collapsed);

        EnsureNonActivatingTopmost();
        if (pinned)
        {
            RemoveOutsideClickHook();
            if (m_hwnd && GetForegroundWindow() == m_hwnd)
            {
                HWND target = ctrl.ResolvePasteTargetWindow();
                if (target && IsWindow(target))
                    SetForegroundWindow(target);
            }
        }
        else if (IsWindowVisibleNow())
        {
            InstallOutsideClickHook();
        }
    }

    void MainWindow::PauseCaptureToggleButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        bool paused = PauseCaptureToggleButton().IsChecked().GetBoolean();
        ctrl.Settings().capturePaused = paused;
        ctrl.Tray().UpdateTrayTooltip(paused);
        ctrl.NotifySettingsChanged();
    }

    void MainWindow::NewSnippetButton_Click(IInspectable const&, RoutedEventArgs const&) { ShowNewSnippetDialogAsync(); }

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

    void MainWindow::ClipCard_PointerPressed(IInspectable const&, PointerRoutedEventArgs const& e)
    {
        auto orig = e.OriginalSource().try_as<DependencyObject>();
        if (orig && IsDescendantOfButton(orig, ClipListView())) return;

        DependencyObject cur = orig;
        winrt::DittoFluent::ClipItemViewModel vm{ nullptr };
        while (cur && !vm)
        {
            if (auto fe = cur.try_as<FrameworkElement>())
                vm = fe.DataContext().try_as<winrt::DittoFluent::ClipItemViewModel>();
            if (!vm) cur = VisualTreeHelper::GetParent(cur);
        }
        if (!vm) return;

        auto props = e.GetCurrentPoint(ClipListView()).Properties();
        if (props.IsMiddleButtonPressed())
        {
            m_middlePressedClipId = vm.ClipId();
            m_leftPressedClipId = -1;
            e.Handled(true);
            return;
        }
        if (props.IsLeftButtonPressed())
        {
            // Allow Shift+Double-Click (Paste & Keep Open) and Ctrl+Double-Click (Paste Plain Text)
            // while still letting single Ctrl/Shift+Click on different items build multi-selection cleanly!
            uint64_t nowTick = GetTickCount64();
            uint64_t dblMs = static_cast<uint64_t>(GetDoubleClickTime());
            if (dblMs < 250 || dblMs > 1200) dblMs = 500;
            bool isModifier = IsKeyDownNow(VirtualKey::Control) || IsKeyDownNow(VirtualKey::Shift);
            if (isModifier && !(vm.ClipId() == m_lastClickedClipId && (nowTick - m_lastClickTick) <= dblMs))
            {
                m_lastClickedClipId = vm.ClipId();
                m_lastClickTick = nowTick;
                m_leftPressedClipId = -1;
                return;
            }
            m_leftPressedClipId = vm.ClipId();
        }
    }

    void MainWindow::ClipCard_PointerReleased(IInspectable const&, PointerRoutedEventArgs const& e)
    {
        auto orig = e.OriginalSource().try_as<DependencyObject>();
        if (orig && IsDescendantOfButton(orig, ClipListView()))
        {
            m_middlePressedClipId = -1;
            m_leftPressedClipId = -1;
            return;
        }

        DependencyObject cur = orig;
        winrt::DittoFluent::ClipItemViewModel vm{ nullptr };
        while (cur && !vm)
        {
            if (auto fe = cur.try_as<FrameworkElement>())
                vm = fe.DataContext().try_as<winrt::DittoFluent::ClipItemViewModel>();
            if (!vm) cur = VisualTreeHelper::GetParent(cur);
        }
        if (!vm)
        {
            m_middlePressedClipId = -1;
            m_leftPressedClipId = -1;
            return;
        }

        // 1. Middle-Click release -> execute middleClickAction (default: PastePlainText)
        if (m_middlePressedClipId == vm.ClipId())
        {
            m_middlePressedClipId = -1;
            auto action = ::DittoFluent::Core::AppController::Instance().Settings().middleClickAction;
            ExecuteMouseAction(action, vm);
            e.Handled(true);
            return;
        }

        // 2. Left-Click release -> detect Double-Click vs Single Left-Click deterministically!
        if (m_leftPressedClipId == vm.ClipId())
        {
            m_leftPressedClipId = -1;
            uint64_t nowTick = GetTickCount64();
            uint64_t dblMs = static_cast<uint64_t>(GetDoubleClickTime());
            if (dblMs < 250 || dblMs > 1200) dblMs = 500;

            if (vm.ClipId() == m_lastClickedClipId && (nowTick - m_lastClickTick) <= dblMs)
            {
                m_lastClickedClipId = -1;
                m_lastClickTick = 0;
                bool shiftHeld = IsKeyDownNow(VirtualKey::Shift);
                bool ctrlHeld = IsKeyDownNow(VirtualKey::Control);
                if (ctrlHeld && !vm.IsGroup())
                {
                    ExecutePasteById(vm.ClipId(), ::DittoFluent::Core::PasteTransform::PlainText, shiftHeld);
                }
                else if (shiftHeld && !vm.IsGroup())
                {
                    // Shift + Double-Click: Paste & Keep Open (even when unpinned!)
                    ExecutePasteById(vm.ClipId(), ::DittoFluent::Core::PasteTransform::Default, true);
                }
                else
                {
                    auto dblAction = ::DittoFluent::Core::AppController::Instance().Settings().doubleClickAction;
                    ExecuteMouseAction(dblAction, vm);
                }
                e.Handled(true);
                return;
            }

            m_lastClickedClipId = vm.ClipId();
            m_lastClickTick = nowTick;
            auto leftAction = ::DittoFluent::Core::AppController::Instance().Settings().leftClickAction;
            ExecuteMouseAction(leftAction, vm);
        }
    }

    void MainWindow::UpdateSelectedCardAccent()
    {
        auto cur = SelectedClip();
        if (m_lastSelectedVm && m_lastSelectedVm != cur)
            m_lastSelectedVm.IsSelectedCard(false);
        if (cur)
            cur.IsSelectedCard(true);
        m_lastSelectedVm = cur;
    }

    void MainWindow::ClipListView_SelectionChanged(IInspectable const&, SelectionChangedEventArgs const&)
    {
        if (!m_initialized) return;
        ::DittoFluent::Core::AppController::Instance().TouchActivity();
        UpdateSelectedCardAccent();
        UpdateMultiSelectBar();
        if (m_previewOpen) UpdatePreviewPane(SelectedClip());
    }

    void MainWindow::ClipListView_ContainerContentChanging(ListViewBase const&, ContainerContentChangingEventArgs const& args)
    {
        // Always reset hover actions on recycled containers so fast scrolling never leaves stale pills!
        if (auto container = args.ItemContainer())
        {
            if (auto hover = FindDescendantByName(container, L"CardHoverActions")) hover.Visibility(Visibility::Collapsed);
            if (auto badges = FindDescendantByName(container, L"CardBadgesPanel")) badges.Visibility(Visibility::Visible);
        }

        if (args.InRecycleQueue())
        {
            // Release off-screen decoded image thumbnails to prevent RAM spikes while scrolling
            if (auto vm = args.Item().try_as<winrt::DittoFluent::ClipItemViewModel>(); vm && vm.IsImage())
                vm.ThumbnailSource(nullptr);
            return;
        }
        auto& s = ::DittoFluent::Core::AppController::Instance().Settings();

        if (auto vm = args.Item().try_as<winrt::DittoFluent::ClipItemViewModel>())
        {
            if (s.showThumbnails && vm.IsImage() && vm.ThumbnailSource() == nullptr)
                LoadThumbnailAsync(vm);
            if (!vm.IsGroup() && vm.AppIconSource() == nullptr && !vm.SourceAppName().empty() && vm.SourceAppName() != L"Unknown")
                LoadAppIconAsync(vm);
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
        e.Data().Properties().Insert(L"DittoClipPinned", box_value(vm.IsPinned()));

        if (vm.IsImage())
        {
            // Deferred async bitmap provider: zero UI-thread blocking (.get() avoided!) and zero wasted RAM if drag is cancelled
            e.Data().SetDataProvider(StandardDataFormats::Bitmap(), [clipId](DataProviderRequest request) -> winrt::fire_and_forget {
                auto deferral = request.GetDeferral();
                try
                {
                    std::vector<uint8_t> png;
                    if (::DittoFluent::Core::AppController::Instance().Db().GetClipPrimaryImagePng(clipId, png))
                    {
                        InMemoryRandomAccessStream stream;
                        DataWriter w(stream);
                        w.WriteBytes(array_view<uint8_t const>(png.data(), png.data() + png.size()));
                        co_await w.StoreAsync();
                        w.DetachStream();
                        stream.Seek(0);
                        request.SetData(RandomAccessStreamReference::CreateFromStream(stream));
                    }
                }
                catch (...) {}
                deferral.Complete();
            });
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
            if (auto vm = fe.DataContext().try_as<winrt::DittoFluent::ClipItemViewModel>())
            {
                if (e.DataView().Properties().HasKey(L"DittoClipId"))
                {
                    if (vm.IsGroup())
                    {
                        e.AcceptedOperation(DataPackageOperation::Move);
                    }
                    else if (vm.IsPinned() && e.DataView().Properties().HasKey(L"DittoClipPinned") &&
                             unbox_value<bool>(e.DataView().Properties().Lookup(L"DittoClipPinned")))
                    {
                        int64_t draggedId = unbox_value<int64_t>(e.DataView().Properties().Lookup(L"DittoClipId"));
                        if (draggedId != vm.ClipId())
                            e.AcceptedOperation(DataPackageOperation::Move);
                    }
                }
            }
        }
    }

    void MainWindow::ClipCard_Drop(IInspectable const& sender, DragEventArgs const& e)
    {
        if (auto fe = sender.try_as<FrameworkElement>())
        {
            if (auto targetVm = fe.DataContext().try_as<winrt::DittoFluent::ClipItemViewModel>())
            {
                if (e.DataView().Properties().HasKey(L"DittoClipId"))
                {
                    int64_t clipId = unbox_value<int64_t>(e.DataView().Properties().Lookup(L"DittoClipId"));
                    if (targetVm.IsGroup())
                    {
                        ::DittoFluent::Core::AppController::Instance().MoveClipToGroup(clipId, targetVm.ClipId());
                        ShowToast(L"Moved to group", L"Clip moved into " + targetVm.PreviewText(), InfoBarSeverity::Success);
                    }
                    else if (targetVm.IsPinned() && e.DataView().Properties().HasKey(L"DittoClipPinned") &&
                             unbox_value<bool>(e.DataView().Properties().Lookup(L"DittoClipPinned")) &&
                             clipId != targetVm.ClipId())
                    {
                        if (::DittoFluent::Core::AppController::Instance().ReorderPinnedClip(clipId, targetVm.ClipId()))
                            ShowToast(L"Pinned order updated", L"Pinned clip moved cleanly.", InfoBarSeverity::Success);
                    }
                }
            }
        }
    }

    void MainWindow::BuildRichHoverToolTip(FrameworkElement const& fe, winrt::DittoFluent::ClipItemViewModel const& vm)
    {
        if (!fe || !vm) return;
        try
        {
            // Encode ClipId + thumbnail/icon readiness in Tag so tooltip automatically upgrades once async thumbnail finishes!
            int64_t cacheKey = (vm.ClipId() << 2) | (vm.ThumbnailSource() != nullptr ? 1 : 0) | (vm.AppIconSource() != nullptr ? 2 : 0);
            if (auto existing = ToolTipService::GetToolTip(fe).try_as<ToolTip>())
            {
                if (unbox_value_or<int64_t>(existing.Tag(), -1) == cacheKey)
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
                bool loadLargeAsync = false;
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
                else if (vm.TotalBytes() > 32768)
                {
                    // Avoid blocking UI thread on huge multi-MB clips — show instant preview and enrich asynchronously!
                    previewBody = vm.PreviewText().c_str();
                    loadLargeAsync = true;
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

                if (loadLargeAsync)
                {
                    int64_t clipId = vm.ClipId();
                    auto dispatcher = DispatcherQueue();
                    auto weakBody = make_weak(body);
                    ::DittoFluent::Core::AppController::Instance().PostBackgroundWork([clipId, weakBody, dispatcher]() {
                        auto full = ::DittoFluent::Core::AppController::Instance().Db().GetClipPlainText(clipId);
                        if (full.size() > 640) full = full.substr(0, 640) + L"…";
                        if (full.empty()) return;
                        dispatcher.TryEnqueue([weakBody, full = std::move(full)]() {
                            if (auto tb = weakBody.get()) tb.Text(hstring(full));
                        });
                    });
                }

                // 2. Subtle Fluent divider
                Border div;
                div.Height(1);
                div.Opacity(0.18);
                div.Background(SolidColorBrush(Microsoft::UI::Colors::Gray()));
                div.Margin({ 0, 2, 0, 2 });
                root.Children().Append(div);

                // 3. Structured metadata block (Date & Time, Last Pasted, Friendly Source App + Icon, Formats & Size)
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

                StackPanel appRow;
                appRow.Orientation(Orientation::Horizontal);
                appRow.Spacing(5);
                if (vm.AppIconSource() != nullptr)
                {
                    Image appImg;
                    appImg.Source(vm.AppIconSource());
                    appImg.Width(12);
                    appImg.Height(12);
                    appImg.VerticalAlignment(VerticalAlignment::Center);
                    appRow.Children().Append(appImg);
                }
                TextBlock appTb;
                appTb.Text(L"Source app: " + vm.FriendlySourceApp());
                appTb.FontSize(11);
                appTb.Opacity(0.78);
                appRow.Children().Append(appTb);
                metaStack.Children().Append(appRow);

                std::wstring typeSize = vm.FormatBadge().c_str();
                if (!vm.SizeLabel().empty())
                    typeSize += L" · " + std::wstring(vm.SizeLabel().c_str());
                if (!vm.FormatsSummary().empty())
                    typeSize += L" · " + std::wstring(vm.FormatsSummary().c_str());
                addMetaRow(L"Details", typeSize);

                if (!vm.ClipHotkeyLabel().empty())
                    addMetaRow(L"Global shortcut", vm.ClipHotkeyLabel().c_str());

                root.Children().Append(metaStack);
            }

            ToolTip tip;
            tip.Content(root);
            tip.Tag(box_value(cacheKey));
            ToolTipService::SetToolTip(fe, tip);
        }
        catch (...) {}
    }

    void MainWindow::ClipCard_PointerEntered(IInspectable const& sender, PointerRoutedEventArgs const&)
    {
        if (auto fe = sender.try_as<FrameworkElement>())
        {
            auto vm = fe.DataContext().try_as<winrt::DittoFluent::ClipItemViewModel>();
            if (vm)
            {
                BuildRichHoverToolTip(fe, vm);
                if (m_previewOpen && ::DittoFluent::Core::AppController::Instance().Settings().hoverUpdatesPreview)
                    UpdatePreviewPane(vm);
            }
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
            auto bmp = co_await CreateBitmapFromPngBytesAsync(std::move(bytes), 96);
            if (item && bmp) item.ThumbnailSource(bmp);
        }
        catch (...) {}
    }

    winrt::fire_and_forget MainWindow::ApplyAppIconBytesAsync(
        winrt::weak_ref<MainWindow> weakWin,
        std::wstring exeKey,
        winrt::DittoFluent::ClipItemViewModel item,
        std::vector<uint8_t> bytes)
    {
        try
        {
            if (!item || bytes.empty()) co_return;
            auto bmp = co_await CreateBitmapFromPngBytesAsync(std::move(bytes), 16);
            if (!bmp) co_return;
            if (auto self = weakWin.get())
            {
                if (self->m_appIconCache.size() < 48)
                    self->m_appIconCache[exeKey] = bmp;
            }
            if (item) item.AppIconSource(bmp);
        }
        catch (...) {}
    }

    void MainWindow::LoadAppIconAsync(winrt::DittoFluent::ClipItemViewModel const& item)
    {
        if (!item) return;
        std::wstring exeName(item.SourceAppName().c_str());
        if (exeName.empty() || exeName == L"Unknown" || exeName == L"Ditto Import") return;

        // Instant zero-allocation cache hit: share 1 tiny BitmapImage across all clips from the same app!
        auto key = ::DittoFluent::Core::Database::ToLowerFast(exeName);
        if (auto it = m_appIconCache.find(key); it != m_appIconCache.end())
        {
            item.AppIconSource(it->second);
            return;
        }

        uint64_t gen = m_listGeneration;
        auto dispatcher = DispatcherQueue();
        auto weakWin = get_weak();
        winrt::DittoFluent::ClipItemViewModel itemCopy = item;

        ::DittoFluent::Core::AppController::Instance().PostBackgroundWork([exeName, key, gen, itemCopy, weakWin, dispatcher]() mutable {
            std::vector<uint8_t> png;
            if (!::DittoFluent::Core::TextTransforms::GetAppIconPng(exeName, png) || png.empty()) return;
            dispatcher.TryEnqueue([weakWin, gen, key, itemCopy, bytes = std::move(png)]() mutable {
                if (auto self = weakWin.get())
                {
                    if (self->m_listGeneration != gen) return;
                    if (auto it = self->m_appIconCache.find(key); it != self->m_appIconCache.end())
                    {
                        itemCopy.AppIconSource(it->second);
                        return;
                    }
                    MainWindow::ApplyAppIconBytesAsync(weakWin, std::move(key), std::move(itemCopy), std::move(bytes));
                }
            });
        });
    }

    winrt::fire_and_forget MainWindow::ApplyPreviewBytesAsync(
        winrt::weak_ref<MainWindow> weakWin,
        int64_t clipId,
        std::vector<uint8_t> bytes)
    {
        try
        {
            if (bytes.empty()) co_return;
            auto bmp = co_await CreateBitmapFromPngBytesAsync(std::move(bytes), 520);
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

    void MainWindow::RenderSearchHighlightedText(const std::wstring& text, const std::wstring& query)
    {
        PreviewCodeBlock().Blocks().Clear();
        PreviewCodeBlock().FontFamily(FontFamily(L"Segoe UI Variable Text, Segoe UI"));
        PreviewCodeBlock().FontSize(13.0);
        Paragraph para;

        std::wstring lowText = ::DittoFluent::Core::Database::ToLowerFast(text);
        std::wstring lowQuery = ::DittoFluent::Core::Database::ToLowerFast(query);
        // Strip smart operators like app:foo / date:7d when picking highlight needle
        std::wstring needle;
        {
            std::wstringstream ss(lowQuery);
            std::wstring tok;
            while (ss >> tok)
            {
                if (tok.rfind(L"app:", 0) == 0 || tok.rfind(L"date:", 0) == 0) continue;
                needle = tok;
                break;
            }
        }

        SolidColorBrush accentBrush(Windows::UI::Color{ 255, 0, 120, 212 });
        try
        {
            auto res = Application::Current().Resources();
            if (res.HasKey(box_value(L"AccentTextFillColorPrimaryBrush")))
                accentBrush = res.Lookup(box_value(L"AccentTextFillColorPrimaryBrush")).as<SolidColorBrush>();
        }
        catch (...) {}

        if (needle.empty())
        {
            Run r; r.Text(hstring(text)); para.Inlines().Append(r);
            PreviewCodeBlock().Blocks().Append(para);
            return;
        }

        size_t pos = 0;
        int matchCount = 0;
        while (pos < text.size() && matchCount < 80)
        {
            size_t found = lowText.find(needle, pos);
            if (found == std::wstring::npos) break;
            if (found > pos)
            {
                Run pre; pre.Text(hstring(text.substr(pos, found - pos)));
                para.Inlines().Append(pre);
            }
            Run hit;
            hit.Text(hstring(text.substr(found, needle.size())));
            hit.Foreground(accentBrush);
            hit.FontWeight(Windows::UI::Text::FontWeight{ 700 });
            para.Inlines().Append(hit);
            pos = found + needle.size();
            ++matchCount;
        }
        if (pos < text.size())
        {
            Run tail; tail.Text(hstring(text.substr(pos)));
            para.Inlines().Append(tail);
        }
        PreviewCodeBlock().Blocks().Append(para);
    }

    void MainWindow::UpdatePreviewPane(winrt::DittoFluent::ClipItemViewModel const& item)
    {
        PreviewOcrButton().Visibility(Visibility::Collapsed);
        PreviewSaveImageButton().Visibility(Visibility::Collapsed);
        PreviewCopyFileButton().Visibility(Visibility::Collapsed);
        PreviewCopyBase64Button().Visibility(Visibility::Collapsed);
        PreviewOpenLinkButton().Visibility(Visibility::Collapsed);
        PreviewCopyMarkdownLinkButton().Visibility(Visibility::Collapsed);
        PreviewCleanUrlButton().Visibility(Visibility::Collapsed);
        PreviewRevealFileButton().Visibility(Visibility::Collapsed);
        PreviewTypeActionsPanel().Visibility(Visibility::Collapsed);
        PreviewColorButtonsPanel().Visibility(Visibility::Collapsed);
        PreviewCodeBlock().Visibility(Visibility::Collapsed);
        PreviewBodyText().Visibility(Visibility::Visible);
        PreviewSourceAppIcon().Visibility(Visibility::Collapsed);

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
        PreviewMetaSourceText().Text(item.FriendlySourceApp());
        if (item.AppIconSource() != nullptr)
        {
            PreviewSourceAppIcon().Source(item.AppIconSource());
            PreviewSourceAppIcon().Visibility(Visibility::Visible);
        }
        PreviewMetaFormatsText().Text(item.FormatsSummary().empty() ? item.FormatBadge() : item.FormatsSummary());
        std::wstring detailsLine = item.SizeLabel().empty() ? L"—" : std::wstring(item.SizeLabel().c_str());

        if (item.ColorSwatchVisibility() == Visibility::Visible)
        {
            auto col = item.SwatchColor();
            PreviewColorBanner().Visibility(Visibility::Visible);
            PreviewColorBanner().Background(SolidColorBrush(col));
            PreviewColorButtonsPanel().Visibility(Visibility::Visible);
            PreviewCopyHexBtn().Content(box_value(hstring(::DittoFluent::Core::TextTransforms::FormatColorHex(col.R, col.G, col.B))));
            PreviewCopyRgbBtn().Content(box_value(L"RGB"));
            PreviewCopyHslBtn().Content(box_value(L"HSL"));
        }
        else
        {
            PreviewColorBanner().Visibility(Visibility::Collapsed);
            PreviewColorButtonsPanel().Visibility(Visibility::Collapsed);
        }

        if (item.IsImage())
        {
            PreviewImageContainer().Visibility(Visibility::Visible);
            PreviewTypeActionsPanel().Visibility(Visibility::Visible);
            PreviewOcrButton().Visibility(Visibility::Visible);
            PreviewSaveImageButton().Visibility(Visibility::Visible);
            PreviewCopyFileButton().Visibility(Visibility::Visible);
            PreviewCopyBase64Button().Visibility(Visibility::Visible);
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
                PreviewCopyMarkdownLinkButton().Visibility(Visibility::Visible);
                PreviewCleanUrlButton().Visibility(Visibility::Visible);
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
                PreviewCodeBlock().FontFamily(FontFamily(L"Cascadia Mono, Consolas, Courier New"));
                PreviewCodeBlock().FontSize(12.0);
                PreviewCodeBlock().Visibility(Visibility::Visible);
                RenderSyntaxHighlightedCode(full);
            }
            else if (!SearchBox().Text().empty() && !m_regexSearch)
            {
                PreviewBodyText().Visibility(Visibility::Collapsed);
                PreviewCodeBlock().Visibility(Visibility::Visible);
                RenderSearchHighlightedText(full, SearchBox().Text().c_str());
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
        std::vector<uint8_t> png;
        if (!::DittoFluent::Core::AppController::Instance().Db().GetClipPrimaryImagePng(clipId, png))
            return;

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

    void MainWindow::PreviewCopyFileButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (auto item = SelectedClip(); item && item.IsImage())
        {
            if (::DittoFluent::Core::AppController::Instance().PasteClip(item.ClipId(), ::DittoFluent::Core::PasteTransform::CopyImageAsFile, false))
                ShowToast(L"Image copied as PNG file", L"Paste into File Explorer or any file upload dialog with Ctrl+V.", InfoBarSeverity::Success);
        }
    }

    void MainWindow::PreviewCopyBase64Button_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (auto item = SelectedClip(); item && item.IsImage())
        {
            if (::DittoFluent::Core::AppController::Instance().PasteClip(item.ClipId(), ::DittoFluent::Core::PasteTransform::CopyImageAsBase64, false))
                ShowToast(L"Base64 Data URI copied", L"Ready to paste into HTML, CSS, or JSON.", InfoBarSeverity::Success);
        }
    }

    void MainWindow::PreviewOpenLinkButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (auto item = SelectedClip(); item && item.IsLink()) OpenLinkClip(item.ClipId());
    }

    void MainWindow::PreviewCopyMarkdownLinkButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (auto item = SelectedClip(); item && item.IsLink())
        {
            auto raw = ::DittoFluent::Core::AppController::Instance().Db().GetClipPlainText(item.ClipId());
            auto md = ::DittoFluent::Core::TextTransforms::FormatMarkdownLink(raw);
            if (!md.empty() && ::DittoFluent::Core::AppController::Instance().CopyPlainTextToClipboard(md))
                ShowToast(L"Markdown link copied", hstring(md), InfoBarSeverity::Success);
        }
    }

    void MainWindow::PreviewCleanUrlButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (auto item = SelectedClip(); item && item.IsLink())
        {
            auto raw = ::DittoFluent::Core::AppController::Instance().Db().GetClipPlainText(item.ClipId());
            auto clean = ::DittoFluent::Core::TextTransforms::StripUrlTrackingParams(raw);
            if (!clean.empty() && ::DittoFluent::Core::AppController::Instance().CopyPlainTextToClipboard(clean))
                ShowToast(L"Clean URL copied", hstring(clean), InfoBarSeverity::Success);
        }
    }

    void MainWindow::PreviewCopyColor_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        auto item = SelectedClip();
        auto btn = sender.try_as<Button>();
        if (!item || !btn || item.ColorSwatchVisibility() != Visibility::Visible) return;
        auto col = item.SwatchColor();
        auto tag = unbox_value_or<hstring>(btn.Tag(), L"hex");
        std::wstring out;
        if (tag == L"rgb") out = ::DittoFluent::Core::TextTransforms::FormatColorRgb(col.R, col.G, col.B);
        else if (tag == L"hsl") out = ::DittoFluent::Core::TextTransforms::FormatColorHsl(col.R, col.G, col.B);
        else out = ::DittoFluent::Core::TextTransforms::FormatColorHex(col.R, col.G, col.B);

        if (::DittoFluent::Core::AppController::Instance().CopyPlainTextToClipboard(out))
            ShowToast(L"Color copied", hstring(out), InfoBarSeverity::Success);
    }

    void MainWindow::PreviewImage_Tapped(IInspectable const&, TappedRoutedEventArgs const&)
    {
        if (auto item = SelectedClip(); item && item.IsImage())
            ShowImageLightboxAsync(item.ClipId());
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

            MenuFlyoutItem grpHk;
            grpHk.Text(L"Set Global Hotkey…");
            grpHk.Icon(makeIcon(L"\uE765"));
            grpHk.Click([this, clipId, title = item.PreviewText()](auto&&, auto&&) {
                ShowClipHotkeyDialogAsync(clipId, title);
            });
            menu.Items().Append(grpHk);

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
            addTransform(L"Title Case", ::DittoFluent::Core::PasteTransform::TitleCase);
            addTransform(L"camelCase", ::DittoFluent::Core::PasteTransform::CamelCase);
            addTransform(L"snake_case", ::DittoFluent::Core::PasteTransform::SnakeCase);
            addTransform(L"Join into Single Line", ::DittoFluent::Core::PasteTransform::SingleLine);
            transformSub.Items().Append(MenuFlyoutSeparator());
            addTransform(L"Pretty-Print JSON", ::DittoFluent::Core::PasteTransform::PrettyJson);
            addTransform(L"URL Encode", ::DittoFluent::Core::PasteTransform::UrlEncode);
            addTransform(L"URL Decode", ::DittoFluent::Core::PasteTransform::UrlDecode);
            addTransform(L"Base64 Encode", ::DittoFluent::Core::PasteTransform::Base64Encode);
            addTransform(L"Base64 Decode", ::DittoFluent::Core::PasteTransform::Base64Decode);
            transformSub.Items().Append(MenuFlyoutSeparator());
            addTransform(L"Sort & Deduplicate Lines", ::DittoFluent::Core::PasteTransform::SortUniqueLines);
            addTransform(L"Strip Blank Lines", ::DittoFluent::Core::PasteTransform::StripBlankLines);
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

                MenuFlyoutItem copyFile;
                copyFile.Text(L"Copy Image as PNG File");
                copyFile.Icon(makeIcon(L"\uE8B7"));
                copyFile.Click([this, clipId](auto&&, auto&&) {
                    if (::DittoFluent::Core::AppController::Instance().PasteClip(clipId, ::DittoFluent::Core::PasteTransform::CopyImageAsFile, false))
                        ShowToast(L"Image copied as PNG file", L"Paste into File Explorer or file upload dialog with Ctrl+V.", InfoBarSeverity::Success);
                });
                menu.Items().Append(copyFile);

                MenuFlyoutItem copyB64;
                copyB64.Text(L"Copy Image as Base64 Data URI");
                copyB64.Icon(makeIcon(L"\uE943"));
                copyB64.Click([this, clipId](auto&&, auto&&) {
                    if (::DittoFluent::Core::AppController::Instance().PasteClip(clipId, ::DittoFluent::Core::PasteTransform::CopyImageAsBase64, false))
                        ShowToast(L"Base64 Data URI copied", L"Ready to paste into HTML/CSS/JSON.", InfoBarSeverity::Success);
                });
                menu.Items().Append(copyB64);
            }
            else if (item.IsLink())
            {
                menu.Items().Append(MenuFlyoutSeparator());
                MenuFlyoutItem openLink;
                openLink.Text(L"Open Link in Browser");
                openLink.Icon(makeIcon(L"\uE774"));
                openLink.Click([this, clipId](auto&&, auto&&) { OpenLinkClip(clipId); });
                menu.Items().Append(openLink);

                MenuFlyoutItem mdLink;
                mdLink.Text(L"Copy as Markdown Link");
                mdLink.Icon(makeIcon(L"\uE71B"));
                mdLink.Click([this, clipId](auto&&, auto&&) {
                    auto raw = ::DittoFluent::Core::AppController::Instance().Db().GetClipPlainText(clipId);
                    auto md = ::DittoFluent::Core::TextTransforms::FormatMarkdownLink(raw);
                    if (!md.empty() && ::DittoFluent::Core::AppController::Instance().CopyPlainTextToClipboard(md))
                        ShowToast(L"Markdown link copied", hstring(md), InfoBarSeverity::Success);
                });
                menu.Items().Append(mdLink);

                MenuFlyoutItem stripUrl;
                stripUrl.Text(L"Copy Clean URL (Strip Tracking)");
                stripUrl.Icon(makeIcon(L"\uE74D"));
                stripUrl.Click([this, clipId](auto&&, auto&&) {
                    auto raw = ::DittoFluent::Core::AppController::Instance().Db().GetClipPlainText(clipId);
                    auto clean = ::DittoFluent::Core::TextTransforms::StripUrlTrackingParams(raw);
                    if (!clean.empty() && ::DittoFluent::Core::AppController::Instance().CopyPlainTextToClipboard(clean))
                        ShowToast(L"Clean URL copied", hstring(clean), InfoBarSeverity::Success);
                });
                menu.Items().Append(stripUrl);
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
            editItem.Text(L"Edit Clip, Alias & Hotkey...");
            editItem.Icon(makeIcon(L"\uE70F"));
            editItem.KeyboardAcceleratorTextOverride(fmtKb(st.kbEditClip));
            editItem.Click([this, clipId](auto&&, auto&&) { ShowEditClipDialogAsync(clipId); });
            menu.Items().Append(editItem);

            MenuFlyoutItem clipHkItem;
            clipHkItem.Text(L"Set Dedicated Global Hotkey…");
            clipHkItem.Icon(makeIcon(L"\uE765"));
            clipHkItem.Click([this, clipId, title = item.PreviewText()](auto&&, auto&&) {
                ShowClipHotkeyDialogAsync(clipId, title);
            });
            menu.Items().Append(clipHkItem);

            // Custom Color Tag submenu
            MenuFlyoutSubItem tagSub;
            tagSub.Text(L"Color Tag");
            tagSub.Icon(makeIcon(L"\uE8EC"));
            auto addTagOpt = [&](wchar_t const* label, wchar_t const* tagKey) {
                MenuFlyoutItem mi;
                mi.Text(label);
                mi.Click([clipId, key = std::wstring(tagKey)](auto&&, auto&&) {
                    ::DittoFluent::Core::AppController::Instance().SetClipColorTag(clipId, key);
                });
                tagSub.Items().Append(mi);
            };
            addTagOpt(L"None", L"");
            addTagOpt(L"Blue (Work)", L"blue");
            addTagOpt(L"Green (Personal)", L"green");
            addTagOpt(L"Amber (Important)", L"amber");
            addTagOpt(L"Red (Urgent)", L"red");
            addTagOpt(L"Purple (Code)", L"purple");
            menu.Items().Append(tagSub);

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
        bodyBox.Header(box_value(L"Clip Content (supports {{date}}, {{time}}, {{iso_date}}, {{uuid}}, {{clipboard}})"));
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

    winrt::fire_and_forget MainWindow::ShowClipHotkeyDialogAsync(int64_t clipId, hstring title)
    {
        if (m_dialogOpen) co_return;
        auto xamlRoot = RootGrid().XamlRoot();
        if (!xamlRoot) co_return;

        auto strong = get_strong();
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        uint32_t recMods = 0, recVk = 0;
        if (auto m = ctrl.FindMetaById(clipId))
        {
            recMods = m->hotkeyMods;
            recVk = m->hotkeyVk;
        }

        auto state = std::make_shared<std::pair<uint32_t, uint32_t>>(recMods, recVk);

        StackPanel panel;
        panel.Spacing(10);
        panel.MinWidth(320);

        TextBlock desc;
        desc.Text(L"Press any modifier + key combo (e.g. Ctrl+Alt+1) to paste or open \"" + title + L"\" from anywhere in Windows.");
        desc.TextWrapping(TextWrapping::Wrap);
        desc.Opacity(0.8);

        Button recBtn;
        recBtn.HorizontalAlignment(HorizontalAlignment::Stretch);
        recBtn.CornerRadius({ 6, 6, 6, 6 });
        recBtn.Content(box_value(hstring(recVk != 0
            ? ::DittoFluent::Core::SettingsManager::FormatHotkeyDisplay(recMods, recVk)
            : L"Click here and press shortcut…")));

        recBtn.KeyDown([state, recBtn](IInspectable const&, KeyRoutedEventArgs const& e) {
            uint32_t vk = static_cast<uint32_t>(e.Key());
            if (vk == VK_CONTROL || vk == VK_LCONTROL || vk == VK_RCONTROL ||
                vk == VK_SHIFT || vk == VK_LSHIFT || vk == VK_RSHIFT ||
                vk == VK_MENU || vk == VK_LMENU || vk == VK_RMENU ||
                vk == VK_LWIN || vk == VK_RWIN || vk == VK_ESCAPE)
                return;

            uint32_t mods = 0;
            if (GetAsyncKeyState(VK_CONTROL) & 0x8000) mods |= MOD_CONTROL;
            if (GetAsyncKeyState(VK_MENU) & 0x8000) mods |= MOD_ALT;
            if (GetAsyncKeyState(VK_SHIFT) & 0x8000) mods |= MOD_SHIFT;
            if ((GetAsyncKeyState(VK_LWIN) & 0x8000) || (GetAsyncKeyState(VK_RWIN) & 0x8000)) mods |= MOD_WIN;
            if (mods == 0 && !(vk >= VK_F1 && vk <= VK_F12)) return;

            state->first = mods;
            state->second = vk;
            recBtn.Content(box_value(hstring(::DittoFluent::Core::SettingsManager::FormatHotkeyDisplay(mods, vk))));
            e.Handled(true);
        });

        panel.Children().Append(desc);
        panel.Children().Append(recBtn);

        ContentDialog dlg;
        dlg.XamlRoot(xamlRoot);
        dlg.Title(box_value(L"Dedicated Global Hotkey"));
        dlg.Content(panel);
        dlg.PrimaryButtonText(L"Save Shortcut");
        dlg.SecondaryButtonText(L"Clear");
        dlg.CloseButtonText(L"Cancel");
        dlg.DefaultButton(ContentDialogButton::Primary);

        m_dialogOpen = true;
        ContentDialogResult res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;

        if (res == ContentDialogResult::Primary)
        {
            ctrl.SetClipHotkey(clipId, state->first, state->second);
            ShowToast(L"Global shortcut saved", hstring(::DittoFluent::Core::SettingsManager::FormatHotkeyDisplay(state->first, state->second)), InfoBarSeverity::Success);
        }
        else if (res == ContentDialogResult::Secondary)
        {
            ctrl.SetClipHotkey(clipId, 0, 0);
            ShowToast(L"Global shortcut cleared", L"Dedicated shortcut removed.", InfoBarSeverity::Informational);
        }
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

    winrt::fire_and_forget MainWindow::ShowPromptAndPasteAsync(
        int64_t clipId,
        std::wstring rawText,
        std::vector<std::wstring> prompts,
        ::DittoFluent::Core::PasteTransform transform,
        bool keepOpenOverride)
    {
        if (m_dialogOpen) co_return;
        auto xamlRoot = RootGrid().XamlRoot();
        if (!xamlRoot) co_return;

        auto strong = get_strong();
        if (m_hwnd) SetForegroundWindow(m_hwnd);

        StackPanel panel;
        panel.Spacing(10);
        panel.MinWidth(320);

        std::vector<std::pair<std::wstring, TextBox>> boxes;
        for (const auto& label : prompts)
        {
            TextBox tb;
            tb.Header(box_value(hstring(label)));
            tb.PlaceholderText(hstring(L"Enter " + label + L"..."));
            tb.CornerRadius({ 6, 6, 6, 6 });
            panel.Children().Append(tb);
            boxes.emplace_back(label, tb);
        }

        ContentDialog dlg;
        dlg.XamlRoot(xamlRoot);
        dlg.Title(box_value(L"Fill Snippet Fields"));
        dlg.Content(panel);
        dlg.PrimaryButtonText(L"Paste");
        dlg.CloseButtonText(L"Cancel");
        dlg.DefaultButton(ContentDialogButton::Primary);

        m_dialogOpen = true;
        ContentDialogResult res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;

        if (res == ContentDialogResult::Primary)
        {
            std::vector<std::pair<std::wstring, std::wstring>> vals;
            for (const auto& [lbl, tb] : boxes)
                vals.emplace_back(lbl, tb.Text().c_str());

            std::wstring filled = ::DittoFluent::Core::TextTransforms::ApplyInteractivePrompts(rawText, vals);
            filled = ::DittoFluent::Core::TextTransforms::ExpandSnippetVariables(filled);
            if (transform != ::DittoFluent::Core::PasteTransform::Default &&
                transform != ::DittoFluent::Core::PasteTransform::PlainText)
            {
                filled = ::DittoFluent::Core::TextTransforms::ApplyTransform(filled, transform);
            }

            auto& ctrl = ::DittoFluent::Core::AppController::Instance();
            ctrl.Db().TouchLastPasted(clipId);
            ctrl.PastePlainTextDirectly(filled, ctrl.Settings().autoPasteOnSelect);
            if (!keepOpenOverride && !ctrl.Settings().keepOpenPinned) HidePopupWindow();
        }
    }

    winrt::fire_and_forget MainWindow::ShowNewSnippetDialogAsync()
    {
        if (m_dialogOpen) co_return;
        auto xamlRoot = RootGrid().XamlRoot();
        if (!xamlRoot) co_return;

        auto strong = get_strong();
        if (m_hwnd) SetForegroundWindow(m_hwnd);

        StackPanel panel;
        panel.Spacing(10);
        panel.MinWidth(360);

        TextBox titleBox;
        titleBox.Header(box_value(L"Snippet Title"));
        titleBox.PlaceholderText(L"e.g. Email Signature");
        titleBox.CornerRadius({ 6, 6, 6, 6 });

        TextBox aliasBox;
        aliasBox.Header(box_value(L"Quick Alias (optional)"));
        aliasBox.PlaceholderText(L"e.g. ;sig");
        aliasBox.CornerRadius({ 6, 6, 6, 6 });

        TextBox bodyBox;
        bodyBox.Header(box_value(L"Template Body (supports {{date}}, {{uuid}}, {{input:Name}})"));
        bodyBox.PlaceholderText(L"Hi {{input:Name}},\nSent on {{date}}");
        bodyBox.AcceptsReturn(true);
        bodyBox.TextWrapping(TextWrapping::Wrap);
        bodyBox.MinHeight(110);
        bodyBox.MaxHeight(220);
        bodyBox.CornerRadius({ 6, 6, 6, 6 });

        ComboBox tagBox;
        tagBox.Header(box_value(L"Color Tag"));
        tagBox.HorizontalAlignment(HorizontalAlignment::Stretch);
        tagBox.CornerRadius({ 6, 6, 6, 6 });
        for (wchar_t const* lbl : { L"None", L"Blue (Work)", L"Green (Personal)", L"Amber (Important)", L"Red (Urgent)", L"Purple (Code)" })
        {
            ComboBoxItem ci;
            ci.Content(box_value(lbl));
            tagBox.Items().Append(ci);
        }
        tagBox.SelectedIndex(0);

        panel.Children().Append(titleBox);
        panel.Children().Append(aliasBox);
        panel.Children().Append(bodyBox);
        panel.Children().Append(tagBox);

        ContentDialog dlg;
        dlg.XamlRoot(xamlRoot);
        dlg.Title(box_value(L"New Reusable Snippet"));
        dlg.Content(panel);
        dlg.PrimaryButtonText(L"Save Snippet");
        dlg.CloseButtonText(L"Cancel");
        dlg.DefaultButton(ContentDialogButton::Primary);

        m_dialogOpen = true;
        ContentDialogResult res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;

        if (res == ContentDialogResult::Primary && !bodyBox.Text().empty())
        {
            static constexpr wchar_t const* kTags[] = { L"", L"blue", L"green", L"amber", L"red", L"purple" };
            int ti = std::clamp<int>(tagBox.SelectedIndex(), 0, 5);
            int64_t id = ::DittoFluent::Core::AppController::Instance().CreateSnippet(
                titleBox.Text().c_str(), bodyBox.Text().c_str(), aliasBox.Text().c_str(), kTags[ti]);
            if (id > 0)
                ShowToast(L"Snippet saved", L"Pinned and available under the Snippets filter.", InfoBarSeverity::Success);
        }
    }

    winrt::fire_and_forget MainWindow::ShowQueueManagerDialogAsync()
    {
        if (m_dialogOpen) co_return;
        auto xamlRoot = RootGrid().XamlRoot();
        if (!xamlRoot) co_return;

        auto strong = get_strong();
        if (m_hwnd) SetForegroundWindow(m_hwnd);

        ScrollViewer sv;
        sv.MaxHeight(340);
        sv.MinWidth(380);
        StackPanel listPanel;
        listPanel.Spacing(6);
        sv.Content(listPanel);

        auto rebuild = std::make_shared<std::function<void()>>();
        *rebuild = [this, listPanel, rebuild]() {
            listPanel.Children().Clear();
            auto snap = ::DittoFluent::Core::AppController::Instance().GetQueueSnapshot();
            if (snap.empty())
            {
                TextBlock emptyTb;
                emptyTb.Text(L"Queue is empty. Add clips via hover Queue icon or turn on Queue Mode.");
                emptyTb.Opacity(0.7);
                emptyTb.TextWrapping(TextWrapping::Wrap);
                listPanel.Children().Append(emptyTb);
                return;
            }
            for (size_t i = 0; i < snap.size(); ++i)
            {
                Border card;
                card.CornerRadius({ 6, 6, 6, 6 });
                card.Padding({ 8, 6, 6, 6 });
                card.BorderThickness({ 1, 1, 1, 1 });

                Grid row;
                row.ColumnSpacing(6);
                ColumnDefinition c0, c1, c2;
                c0.Width(GridLength{ 24.0, GridUnitType::Pixel });
                c1.Width(GridLength{ 1.0, GridUnitType::Star });
                c2.Width(GridLength{ 1.0, GridUnitType::Auto });
                row.ColumnDefinitions().Append(c0);
                row.ColumnDefinitions().Append(c1);
                row.ColumnDefinitions().Append(c2);

                TextBlock numTb;
                numTb.Text(hstring(L"#" + std::to_wstring(i + 1)));
                numTb.FontWeight(Windows::UI::Text::FontWeight{ 600 });
                numTb.VerticalAlignment(VerticalAlignment::Center);
                Grid::SetColumn(numTb, 0);

                TextBlock titleTb;
                titleTb.Text(hstring(snap[i].second));
                titleTb.MaxLines(1);
                titleTb.TextTrimming(TextTrimming::CharacterEllipsis);
                titleTb.VerticalAlignment(VerticalAlignment::Center);
                Grid::SetColumn(titleTb, 1);

                StackPanel btns;
                btns.Orientation(Orientation::Horizontal);
                btns.Spacing(2);

                Button upBtn;
                upBtn.Content(box_value(L"▲"));
                upBtn.Padding({ 6, 2, 6, 2 });
                upBtn.FontSize(10);
                upBtn.IsEnabled(i > 0);
                upBtn.Click([this, i, rebuild](auto&&, auto&&) {
                    ::DittoFluent::Core::AppController::Instance().MoveQueueItem(i, i - 1);
                    RefreshQueueBanner();
                    (*rebuild)();
                });

                Button dnBtn;
                dnBtn.Content(box_value(L"▼"));
                dnBtn.Padding({ 6, 2, 6, 2 });
                dnBtn.FontSize(10);
                dnBtn.IsEnabled(i + 1 < snap.size());
                dnBtn.Click([this, i, rebuild](auto&&, auto&&) {
                    ::DittoFluent::Core::AppController::Instance().MoveQueueItem(i, i + 1);
                    RefreshQueueBanner();
                    (*rebuild)();
                });

                Button rmBtn;
                rmBtn.Content(box_value(L"✕"));
                rmBtn.Padding({ 6, 2, 6, 2 });
                rmBtn.FontSize(10);
                rmBtn.Click([this, i, rebuild](auto&&, auto&&) {
                    ::DittoFluent::Core::AppController::Instance().RemoveQueueItem(i);
                    RefreshQueueBanner();
                    (*rebuild)();
                });

                btns.Children().Append(upBtn);
                btns.Children().Append(dnBtn);
                btns.Children().Append(rmBtn);
                Grid::SetColumn(btns, 2);

                row.Children().Append(numTb);
                row.Children().Append(titleTb);
                row.Children().Append(btns);
                card.Child(row);
                listPanel.Children().Append(card);
            }
        };
        (*rebuild)();

        ContentDialog dlg;
        dlg.XamlRoot(xamlRoot);
        dlg.Title(box_value(L"Sequential Paste Queue Order"));
        dlg.Content(sv);
        dlg.CloseButtonText(L"Done");
        dlg.DefaultButton(ContentDialogButton::Close);

        m_dialogOpen = true;
        try { co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;
    }

    winrt::fire_and_forget MainWindow::ShowImageLightboxAsync(int64_t clipId)
    {
        if (m_dialogOpen) co_return;
        auto xamlRoot = RootGrid().XamlRoot();
        if (!xamlRoot) co_return;

        auto strong = get_strong();
        std::vector<uint8_t> png;
        if (!::DittoFluent::Core::AppController::Instance().Db().GetClipPrimaryImagePng(clipId, png)) co_return;

        BitmapImage bmp{ nullptr };
        try { bmp = co_await CreateBitmapFromPngBytesAsync(std::move(png), 1200); } catch (...) { co_return; }
        if (!bmp) co_return;

        ScrollViewer sv;
        sv.ZoomMode(ZoomMode::Enabled);
        sv.MinZoomFactor(0.5f);
        sv.MaxZoomFactor(4.0f);
        sv.HorizontalScrollBarVisibility(ScrollBarVisibility::Auto);
        sv.VerticalScrollBarVisibility(ScrollBarVisibility::Auto);
        sv.MaxHeight(520);
        sv.MaxWidth(760);

        Image img;
        img.Source(bmp);
        img.Stretch(Stretch::Uniform);
        sv.Content(img);

        ContentDialog dlg;
        dlg.XamlRoot(xamlRoot);
        dlg.Title(box_value(L"Image Preview (Ctrl + Scroll to Zoom)"));
        dlg.Content(sv);
        dlg.PrimaryButtonText(L"Save PNG…");
        dlg.SecondaryButtonText(L"Copy Text (OCR)");
        dlg.CloseButtonText(L"Close");

        m_dialogOpen = true;
        ContentDialogResult res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;

        if (res == ContentDialogResult::Primary) SaveImageClipAsPng(clipId);
        else if (res == ContentDialogResult::Secondary) RunOcrOnClip(clipId);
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
