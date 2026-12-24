#include "pch.h"
#include "UI/MainWindow.xaml.h"
#include "MainWindow.g.cpp"

#include "Core/AppController.h"
#include "Core/ImageUtils.h"
#include "Core/OcrAndSyntax.h"
#include "Core/SmartTools.h"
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
        constexpr UINT WM_APP_ACTIVATE_SEARCH = WM_APP + 219;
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

        // Guarantee clicking anywhere inside SearchBox text area temporarily suspends WS_EX_NOACTIVATE
        // and transfers real Win32 keyboard focus even if SearchBox already held logical XAML focus.
        SearchBox().AddHandler(
            UIElement::PointerPressedEvent(),
            box_value(PointerEventHandler([this](IInspectable const&, PointerRoutedEventArgs const& e) {
                auto pt = e.GetCurrentPoint(SearchBox()).Position();
                double maxTextX = SearchBox().ActualWidth();
                if (SearchRightControls())
                {
                    auto rcLeft = SearchRightControls().TransformToVisual(SearchBox()).TransformPoint({ 0.0f, 0.0f }).X;
                    if (rcLeft > 24.0) maxTextX = rcLeft - 2.0;
                }
                if (pt.X <= maxTextX)
                    EnterTextInputMode(true);
            })),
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
                if (m_textInputActive && !m_dialogOpen)
                {
                    ExitTextInputMode(false);
                    if (auto xr = RootGrid().XamlRoot(); xr && FocusManager::GetFocusedElement(xr) == SearchBox())
                        ClipListView().Focus(FocusState::Programmatic);
                }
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
        PauseCaptureToggleButton().IsChecked(s.capturePaused);

        int initW = s.windowWidth + (m_previewOpen ? (s.previewPaneWidth + 7) : 0);
        appWin.Resize({ initW, s.windowHeight });
        SetPreviewPaneOpen(m_previewOpen);
    }

    bool MainWindow::ShouldAllowMouseActivateAtScreenPoint(POINT screenPt)
    {
        if (m_dialogOpen || !m_hwnd) return true;
        // Allow activation ONLY when clicking inside the SearchBox text area so typing search queries works smoothly;
        // all clip clicks, double-clicks, middle-clicks, scrolling & preview clicks stay strictly non-activating!
        try
        {
            POINT clientPt = screenPt;
            ScreenToClient(m_hwnd, &clientPt);
            UINT dpi = GetDpiForWindow(m_hwnd);
            double scale = (dpi > 0) ? (static_cast<double>(dpi) / 96.0) : 1.0;
            auto transform = SearchBox().TransformToVisual(RootGrid());
            auto topLeft = transform.TransformPoint({ 0.0f, 0.0f });
            double rightEdgeLogical = topLeft.X + SearchBox().ActualWidth();
            if (SearchRightControls())
            {
                auto rcLeft = SearchRightControls().TransformToVisual(RootGrid()).TransformPoint({ 0.0f, 0.0f }).X;
                if (rcLeft > topLeft.X + 24.0) rightEdgeLogical = rcLeft - 2.0;
            }
            double x0 = topLeft.X * scale;
            double y0 = topLeft.Y * scale;
            double x1 = rightEdgeLogical * scale;
            double y1 = (topLeft.Y + SearchBox().ActualHeight()) * scale;
            if (clientPt.x >= x0 && clientPt.x <= x1 && clientPt.y >= y0 && clientPt.y <= y1)
                return true;
        }
        catch (...) {}
        return false;
    }

    void MainWindow::EnterTextInputMode(bool activateWindow)
    {
        if (!m_hwnd) return;
        // Remember the user's current external app BEFORE temporarily taking keyboard focus
        ::DittoFluent::Core::AppController::Instance().Tray().CaptureExternalForeground(m_hwnd, nullptr);

        LONG_PTR ex = GetWindowLongPtrW(m_hwnd, GWL_EXSTYLE);
        if (ex & WS_EX_NOACTIVATE)
        {
            SetWindowLongPtrW(m_hwnd, GWL_EXSTYLE, (ex & ~WS_EX_NOACTIVATE) | WS_EX_TOPMOST);
        }
        m_textInputActive = true;
        m_pendingExitTextInput = false;

        if (activateWindow && GetForegroundWindow() != m_hwnd)
        {
            HWND fg = GetForegroundWindow();
            DWORD fgTid = fg ? GetWindowThreadProcessId(fg, nullptr) : 0;
            DWORD curTid = GetCurrentThreadId();
            bool attached = (fgTid != 0 && fgTid != curTid && AttachThreadInput(fgTid, curTid, TRUE) != FALSE);
            SetForegroundWindow(m_hwnd);
            SetActiveWindow(m_hwnd);
            if (attached) AttachThreadInput(fgTid, curTid, FALSE);
        }
    }

    void MainWindow::ExitTextInputMode(bool restoreExternalFocus)
    {
        if (!m_hwnd) return;
        bool wasActive = m_textInputActive;
        m_textInputActive = false;
        m_pendingExitTextInput = false;
        EnsureNonActivatingTopmost();

        if (restoreExternalFocus && wasActive && !m_dialogOpen && GetForegroundWindow() == m_hwnd)
        {
            HWND target = ::DittoFluent::Core::AppController::Instance().ResolvePasteTargetWindow();
            if (target && IsWindow(target))
                SetForegroundWindow(target);
        }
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
            // Temporarily suspend WS_EX_NOACTIVATE synchronously so Windows actually grants keyboard focus to SearchBox!
            self->EnterTextInputMode(false);
            PostMessageW(self->m_hwnd, WM_APP_ACTIVATE_SEARCH, 0, 0);
            return MA_ACTIVATE;
        }
        if (msg == WM_APP_ACTIVATE_SEARCH && self && hwnd == self->m_hwnd)
        {
            if (self->m_textInputActive || self->m_dialogOpen)
            {
                if (GetForegroundWindow() != self->m_hwnd)
                    self->EnterTextInputMode(true);
                if (!self->m_dialogOpen)
                    self->SearchBox().Focus(FocusState::Programmatic);
            }
            return 0;
        }
        if ((msg == WM_LBUTTONUP || msg == WM_RBUTTONUP || msg == WM_MBUTTONUP) && self && self->m_pendingExitTextInput)
        {
            LRESULT res = DefSubclassProc(hwnd, msg, wParam, lParam);
            auto weak = self->get_weak();
            self->DispatcherQueue().TryEnqueue([weak]() {
                if (auto s = weak.get())
                {
                    if (s->m_pendingExitTextInput && !s->m_dialogOpen)
                    {
                        auto xr = s->RootGrid().XamlRoot();
                        if (!xr || FocusManager::GetFocusedElement(xr) != s->SearchBox())
                            s->ExitTextInputMode(true);
                        else
                            s->m_pendingExitTextInput = false;
                    }
                }
            });
            return res;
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
        if (s.keepOpenPinned) RemoveOutsideClickHook();
        else if (IsWindowVisibleNow()) InstallOutsideClickHook();
        PauseCaptureToggleButton().IsChecked(s.capturePaused);
        PauseCaptureIcon().Glyph(s.capturePaused ? L"\uE768" : L"\uE769");
        UpdateDynamicShortcutToolTips();

        // Only rebuild ClipListView if card visual properties actually changed (avoids pointless rebuilds on non-visual setting edits!)
        uint64_t visSig =
            (static_cast<uint64_t>(s.cardDensity) & 0xFu) |
            ((static_cast<uint64_t>(s.fontSize) & 0xFFu) << 4) |
            ((static_cast<uint64_t>(s.previewMaxLines) & 0xFu) << 12) |
            ((s.showThumbnails ? 1ull : 0ull) << 16) |
            ((s.showQuickNumbers ? 1ull : 0ull) << 17) |
            ((s.showTimeGroupHeaders ? 1ull : 0ull) << 18) |
            ((s.tintColorTagCards ? 1ull : 0ull) << 19);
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
        ExitTextInputMode(true);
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
        PreviewQrImage().Source(nullptr);
        PreviewBodyText().Text(L"");
        PreviewCodeBlock().Blocks().Clear();
        PreviewFormattedBlock().Blocks().Clear();
        PreviewDiffBlock().Blocks().Clear();
        m_lastQrPng.clear();
        m_qrVisible = false;
    }

    bool MainWindow::TryIncrementalListRefresh()
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto& s = ctrl.Settings();
        if (m_activeFilter != ::DittoFluent::Core::FilterMode::All || m_activeGroupId >= 0 ||
            !m_activeColorTag.empty() || s.showTimeGroupHeaders ||
            !SearchBox().Text().empty() || m_dateFilterDays != 0 || m_items.Size() == 0)
            return false;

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
        auto vm = make<ClipItemViewModel>(meta, quickNum, s.previewMaxLines, static_cast<double>(s.fontSize), s.cardDensity, s.tintColorTagCards);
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
        if (m_regexSearch) { m_semanticSearch = false; SemanticSearchToggleButton().IsChecked(false); }
        PopulateList();
    }

    void MainWindow::SemanticSearchToggleButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        m_semanticSearch = SemanticSearchToggleButton().IsChecked().GetBoolean();
        if (m_semanticSearch) { m_regexSearch = false; RegexSearchToggleButton().IsChecked(false); }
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

        // Symbols & Emoji picker tab (Win+V replacement)
        if (m_activeFilter == ::DittoFluent::Core::FilterMode::Symbols)
        {
            ClipListView().Visibility(Visibility::Collapsed);
            EmptyStatePanel().Visibility(Visibility::Collapsed);
            GroupBreadcrumbBar().Visibility(Visibility::Collapsed);
            MultiSelectBar().Visibility(Visibility::Collapsed);
            SymbolsPanel().Visibility(Visibility::Visible);
            PopulateSymbolsGrid();
            return;
        }
        SymbolsPanel().Visibility(Visibility::Collapsed);
        ClipListView().Visibility(Visibility::Visible);

        std::wstring query(SearchBox().Text().c_str());
        double searchMicros = 0.0;
        ::DittoFluent::Core::SearchOptions opts;
        opts.regexMode = m_regexSearch;
        opts.semanticMode = m_semanticSearch;
        opts.dateFilterDays = m_dateFilterDays;
        opts.colorTagFilter = m_activeColorTag;
        auto clips = ctrl.QueryClips(query, m_activeFilter, m_activeGroupId, searchMicros, opts);

        // Compute local midnight boundaries for crisp Time-Group Headers
        bool useHeaders = s.showTimeGroupHeaders && m_activeFilter != ::DittoFluent::Core::FilterMode::Groups && !clips.empty();
        int64_t todayStart = 0, yesterdayStart = 0, weekStart = 0;
        if (useHeaders)
        {
            std::time_t nowT = std::time(nullptr);
            std::tm localTm{};
            localtime_s(&localTm, &nowT);
            localTm.tm_hour = 0; localTm.tm_min = 0; localTm.tm_sec = 0;
            todayStart = static_cast<int64_t>(std::mktime(&localTm));
            yesterdayStart = todayStart - 86400;
            weekStart = todayStart - 6 * 86400;
        }

        auto bucketFor = [&](const ::DittoFluent::Core::ClipMeta& m) -> std::wstring {
            if (m.isPinned) return L"Pinned";
            if (m.createdEpoch >= todayStart) return L"Today";
            if (m.createdEpoch >= yesterdayStart) return L"Yesterday";
            if (m.createdEpoch >= weekStart) return L"This Week";
            return L"Older";
        };

        m_lastSelectedVm = nullptr;
        m_items.Clear();
        int quickNum = 1;
        int32_t firstSelectableIdx = -1;
        std::wstring lastBucket;
        for (const auto& meta : clips)
        {
            if (useHeaders)
            {
                std::wstring b = bucketFor(meta);
                if (b != lastBucket)
                {
                    lastBucket = b;
                    m_items.Append(make<ClipItemViewModel>(hstring(b)));
                }
            }
            int idx = (s.showQuickNumbers && !meta.isGroup && quickNum <= 9) ? quickNum++ : 0;
            auto vm = make<ClipItemViewModel>(meta, idx, s.previewMaxLines, static_cast<double>(s.fontSize), s.cardDensity, s.tintColorTagCards);
            if (firstSelectableIdx < 0) firstSelectableIdx = static_cast<int32_t>(m_items.Size());
            m_items.Append(vm);
        }

        SearchCountText().Text(hstring(std::to_wstring(clips.size())));
        ClearSearchButton().Visibility(query.empty() ? Visibility::Collapsed : Visibility::Visible);

        bool empty = clips.empty();
        EmptyStatePanel().Visibility(empty ? Visibility::Visible : Visibility::Collapsed);
        if (empty)
        {
            EmptyStateTitle().Text(query.empty() && m_activeColorTag.empty() ? L"No clips here yet" : L"No matching clips");
            EmptyStateSubtitle().Text(query.empty() && m_activeColorTag.empty()
                ? L"Copy anything with Ctrl+C, or import your existing Ditto.db history."
                : L"Try a different keyword, clear the tag filter, or switch back to All.");
        }
        else if (firstSelectableIdx >= 0)
        {
            ClipListView().SelectedIndex(firstSelectableIdx);
        }

        GroupBreadcrumbBar().Visibility(m_activeGroupId >= 0 ? Visibility::Visible : Visibility::Collapsed);
        if (m_activeGroupId >= 0)
            ActiveGroupTitleText().Text(hstring(L"Group · " + m_activeGroupName));

        UpdateMultiSelectBar();
        UpdateStatusBar(searchMicros);
    }

    void MainWindow::PopulateSymbolsGrid()
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        std::wstring query = ::DittoFluent::Core::Database::ToLowerFast(SearchBox().Text().c_str());

        SymCatRecentBtn().IsChecked(m_activeSymbolCategory == L"recent");
        SymCatPunctBtn().IsChecked(m_activeSymbolCategory == L"punct");
        SymCatArrowsBtn().IsChecked(m_activeSymbolCategory == L"arrows");
        SymCatMathBtn().IsChecked(m_activeSymbolCategory == L"math");
        SymCatMiscBtn().IsChecked(m_activeSymbolCategory == L"misc");
        SymCatEmojiBtn().IsChecked(m_activeSymbolCategory == L"emoji");

        struct SymEntry { const wchar_t* glyph; const wchar_t* name; const wchar_t* cat; };
        static const SymEntry kCatalog[] = {
            // Punctuation & Typography
            { L"—", L"em dash", L"punct" }, { L"–", L"en dash", L"punct" }, { L"…", L"ellipsis", L"punct" },
            { L"•", L"bullet", L"punct" }, { L"·", L"middle dot", L"punct" }, { L"«", L"left guillemet", L"punct" },
            { L"»", L"right guillemet", L"punct" }, { L"“", L"left quote", L"punct" }, { L"”", L"right quote", L"punct" },
            { L"‘", L"left single quote", L"punct" }, { L"’", L"apostrophe", L"punct" }, { L"†", L"dagger", L"punct" },
            { L"‡", L"double dagger", L"punct" }, { L"§", L"section", L"punct" }, { L"¶", L"pilcrow paragraph", L"punct" },
            { L"‰", L"per mille", L"punct" }, { L"′", L"prime feet", L"punct" }, { L"″", L"double prime inches", L"punct" },
            // Arrows
            { L"→", L"right arrow", L"arrows" }, { L"←", L"left arrow", L"arrows" }, { L"↑", L"up arrow", L"arrows" },
            { L"↓", L"down arrow", L"arrows" }, { L"↔", L"left right arrow", L"arrows" }, { L"↕", L"up down arrow", L"arrows" },
            { L"⇒", L"double right arrow", L"arrows" }, { L"⇐", L"double left arrow", L"arrows" }, { L"⇔", L"iff double arrow", L"arrows" },
            { L"↗", L"north east arrow", L"arrows" }, { L"↘", L"south east arrow", L"arrows" }, { L"↩", L"return enter arrow", L"arrows" },
            { L"↪", L"forward arrow", L"arrows" }, { L"↻", L"clockwise refresh", L"arrows" }, { L"↺", L"counterclockwise undo", L"arrows" },
            // Math & Currency
            { L"×", L"multiply times", L"math" }, { L"÷", L"divide", L"math" }, { L"±", L"plus minus", L"math" },
            { L"≈", L"approximately", L"math" }, { L"≠", L"not equal", L"math" }, { L"≤", L"less equal", L"math" },
            { L"≥", L"greater equal", L"math" }, { L"∞", L"infinity", L"math" }, { L"√", L"square root", L"math" },
            { L"π", L"pi", L"math" }, { L"Δ", L"delta", L"math" }, { L"Ω", L"omega ohm", L"math" },
            { L"µ", L"micro mu", L"math" }, { L"°", L"degree", L"math" }, { L"²", L"squared", L"math" }, { L"³", L"cubed", L"math" },
            { L"€", L"euro", L"math" }, { L"£", L"pound sterling", L"math" }, { L"¥", L"yen yuan", L"math" },
            { L"₹", L"rupee", L"math" }, { L"₩", L"won", L"math" }, { L"₿", L"bitcoin", L"math" }, { L"¢", L"cent", L"math" },
            // Symbols
            { L"©", L"copyright", L"misc" }, { L"®", L"registered", L"misc" }, { L"™", L"trademark", L"misc" },
            { L"✓", L"check", L"misc" }, { L"✔", L"heavy check", L"misc" }, { L"✗", L"cross x", L"misc" },
            { L"★", L"star filled", L"misc" }, { L"☆", L"star outline", L"misc" }, { L"♥", L"heart", L"misc" },
            { L"⌘", L"command", L"misc" }, { L"⌥", L"option", L"misc" }, { L"⇧", L"shift", L"misc" },
            { L"⌃", L"control", L"misc" }, { L"⌫", L"backspace", L"misc" }, { L"⚠", L"warning", L"misc" },
            { L"⚡", L"lightning bolt", L"misc" }, { L"🔒", L"lock", L"misc" }, { L"📌", L"pin", L"misc" },
            // Common Emojis
            { L"👍", L"thumbs up ok", L"emoji" }, { L"👏", L"clap", L"emoji" }, { L"🙏", L"thanks please", L"emoji" },
            { L"🔥", L"fire hot", L"emoji" }, { L"✨", L"sparkles", L"emoji" }, { L"🎉", L"party tada", L"emoji" },
            { L"🚀", L"rocket launch", L"emoji" }, { L"💡", L"idea bulb", L"emoji" }, { L"✅", L"green check done", L"emoji" },
            { L"❌", L"red cross", L"emoji" }, { L"⚠️", L"warning alert", L"emoji" }, { L"😊", L"smile happy", L"emoji" },
            { L"😂", L"laugh joy", L"emoji" }, { L"🤔", L"thinking", L"emoji" }, { L"🙌", L"celebrate", L"emoji" },
            { L"❤️", L"red heart love", L"emoji" }, { L"💻", L"laptop code", L"emoji" }, { L"📋", L"clipboard", L"emoji" },
            { L"🐛", L"bug", L"emoji" }, { L"🛠️", L"tools fix", L"emoji" }, { L"📦", L"package box", L"emoji" },
            { L"🎯", L"target goal", L"emoji" }, { L"⏱️", L"timer fast", L"emoji" }, { L"👀", L"eyes look", L"emoji" }
        };

        std::vector<std::pair<std::wstring, std::wstring>> items;
        if (!query.empty())
        {
            for (const auto& e : kCatalog)
            {
                std::wstring nm(e.name);
                if (nm.find(query) != std::wstring::npos || std::wstring(e.glyph).find(query) != std::wstring::npos)
                    items.emplace_back(e.glyph, e.name);
            }
        }
        else if (m_activeSymbolCategory == L"recent")
        {
            std::wstringstream ss(ctrl.Settings().recentSymbols);
            std::wstring tok;
            while (std::getline(ss, tok, L'\t'))
                if (!tok.empty()) items.emplace_back(tok, L"Recently used");
            if (items.empty())
            {
                for (const auto& e : kCatalog)
                    if (std::wstring(e.cat) == L"punct") items.emplace_back(e.glyph, e.name);
            }
        }
        else
        {
            for (const auto& e : kCatalog)
                if (m_activeSymbolCategory == e.cat) items.emplace_back(e.glyph, e.name);
        }

        auto host = SymbolsGridHost();
        host.Children().Clear();
        SearchCountText().Text(hstring(std::to_wstring(items.size())));
        ClearSearchButton().Visibility(query.empty() ? Visibility::Collapsed : Visibility::Visible);

        constexpr size_t kCols = 7;
        for (size_t i = 0; i < items.size(); i += kCols)
        {
            StackPanel row;
            row.Orientation(Orientation::Horizontal);
            row.Spacing(4);
            for (size_t c = 0; c < kCols && (i + c) < items.size(); ++c)
            {
                auto [glyph, label] = items[i + c];
                Button tile;
                tile.Content(box_value(hstring(glyph)));
                tile.Width(48);
                tile.Height(40);
                tile.FontSize(17);
                tile.Padding({ 0, 0, 0, 0 });
                tile.CornerRadius({ 7, 7, 7, 7 });
                ToolTipService::SetToolTip(tile, box_value(hstring(label + L" — click to paste")));
                tile.Click([this, glyph](auto&&, auto&&) {
                    auto& cRef = ::DittoFluent::Core::AppController::Instance();
                    cRef.RecordRecentSymbol(glyph);
                    cRef.PastePlainTextDirectly(glyph, cRef.Settings().autoPasteOnSelect);
                    if (!cRef.Settings().keepOpenPinned) HidePopupWindow();
                });
                row.Children().Append(tile);
            }
            host.Children().Append(row);
        }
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
        auto vm = sel.try_as<winrt::DittoFluent::ClipItemViewModel>();
        if (!vm || vm.IsSectionHeader()) return nullptr;
        return vm;
    }

    std::vector<int64_t> MainWindow::GetSelectedClipIds()
    {
        std::vector<int64_t> ids;
        auto selItems = ClipListView().SelectedItems();
        for (uint32_t i = 0; i < selItems.Size(); ++i)
        {
            if (auto vm = selItems.GetAt(i).try_as<winrt::DittoFluent::ClipItemViewModel>(); vm && !vm.IsSectionHeader() && !vm.IsGroup())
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
            MultiDiffButton().Visibility(ids.size() == 2 ? Visibility::Visible : Visibility::Collapsed);
        }
        else
        {
            MultiSelectBar().Visibility(Visibility::Collapsed);
            MultiDiffButton().Visibility(Visibility::Collapsed);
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
        if (!item || item.IsSectionHeader()) return;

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
        // Restore strict WS_EX_NOACTIVATE before pasting into the target app
        ExitTextInputMode(false);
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

        // Quick-paste top 9 clips with Alt+1..9 (Shift+Alt+1..9 for plain text), skipping time-group section headers
        if (altDown && !ctrlDown && e.Key() >= VirtualKey::Number1 && e.Key() <= VirtualKey::Number9)
        {
            uint32_t targetRank = static_cast<uint32_t>(e.Key()) - static_cast<uint32_t>(VirtualKey::Number1);
            uint32_t seen = 0;
            for (uint32_t i = 0; i < m_items.Size(); ++i)
            {
                auto vm = m_items.GetAt(i);
                if (vm.IsSectionHeader() || vm.IsGroup()) continue;
                if (seen == targetRank)
                {
                    ExecutePasteById(vm.ClipId(), shiftDown
                        ? ::DittoFluent::Core::PasteTransform::PlainText
                        : ::DittoFluent::Core::PasteTransform::Default);
                    e.Handled(true);
                    return;
                }
                ++seen;
            }
        }

        // Escape clears search -> exits group -> exits search focus (if pinned) or hides to tray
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
            else if (m_textInputActive && ::DittoFluent::Core::AppController::Instance().Settings().keepOpenPinned)
            {
                ExitTextInputMode(true);
                ClipListView().Focus(FocusState::Programmatic);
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

        if (MatchesKeyBinding(s.kbContextualPaste, mods, vk) && allowedWhileTyping(s.kbContextualPaste, true))
        {
            if (auto item = SelectedClip(); item && !item.IsSectionHeader() && !item.IsGroup() && !item.IsImage() && !item.IsFiles())
            {
                RunContextualPasteOnClip(item.ClipId());
                e.Handled(true);
                return;
            }
        }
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
            EnterTextInputMode(true);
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

    void MainWindow::SearchBox_GotFocus(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_initialized || m_dialogOpen) return;
        EnterTextInputMode(true);
    }

    void MainWindow::SearchBox_LostFocus(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_initialized || m_dialogOpen || !m_textInputActive) return;

        // NEVER deactivate the window synchronously during mouse-down — that aborts button Click events!
        // Wait for mouse-up to finish dispatching the clicked button/card before restoring WS_EX_NOACTIVATE.
        if ((GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0 ||
            (GetAsyncKeyState(VK_RBUTTON) & 0x8000) != 0 ||
            (GetAsyncKeyState(VK_MBUTTON) & 0x8000) != 0)
        {
            m_pendingExitTextInput = true;
            return;
        }

        auto weak = get_weak();
        DispatcherQueue().TryEnqueue([weak]() {
            if (auto self = weak.get())
            {
                if (!self->m_dialogOpen && self->m_textInputActive)
                {
                    auto xr = self->RootGrid().XamlRoot();
                    if (!xr || FocusManager::GetFocusedElement(xr) != self->SearchBox())
                        self->ExitTextInputMode(true);
                }
            }
        });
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
        FilterSymbolsBtn().IsChecked(active == 8);

        TagFilterBlueBtn().IsChecked(m_activeColorTag == L"blue");
        TagFilterGreenBtn().IsChecked(m_activeColorTag == L"green");
        TagFilterAmberBtn().IsChecked(m_activeColorTag == L"amber");
        TagFilterRedBtn().IsChecked(m_activeColorTag == L"red");
        TagFilterPurpleBtn().IsChecked(m_activeColorTag == L"purple");
    }

    void MainWindow::FilterPill_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (auto btn = sender.try_as<Primitives::ToggleButton>())
        {
            auto tagStr = unbox_value_or<hstring>(btn.Tag(), L"0");
            m_activeFilter = static_cast<::DittoFluent::Core::FilterMode>(std::stoi(tagStr.c_str()));
            if (m_activeFilter == ::DittoFluent::Core::FilterMode::Groups || m_activeFilter == ::DittoFluent::Core::FilterMode::Symbols)
            {
                m_activeGroupId = -1;
                m_activeGroupName.clear();
            }
            UpdateFilterPillStates();
            PopulateList();
        }
    }

    void MainWindow::TagFilterPill_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (auto btn = sender.try_as<Primitives::ToggleButton>())
        {
            std::wstring tag(unbox_value_or<hstring>(btn.Tag(), L"").c_str());
            m_activeColorTag = (m_activeColorTag == tag) ? L"" : tag;
            if (m_activeFilter == ::DittoFluent::Core::FilterMode::Symbols)
                m_activeFilter = ::DittoFluent::Core::FilterMode::All;
            UpdateFilterPillStates();
            PopulateList();
        }
    }

    void MainWindow::SymbolCategory_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (auto btn = sender.try_as<Primitives::ToggleButton>())
        {
            m_activeSymbolCategory = unbox_value_or<hstring>(btn.Tag(), L"punct").c_str();
            PopulateSymbolsGrid();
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

    void MainWindow::MultiDiffButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto ids = GetSelectedClipIds();
        if (ids.size() != 2) return;
        if (!m_previewOpen) SetPreviewPaneOpen(true);
        RenderTwoClipDiff(ids[0], ids[1]);
    }

    void MainWindow::MultiSynthesizeButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto ids = GetSelectedClipIds();
        if (ids.size() < 2) return;
        RunMultiClipSynthesis(std::move(ids));
    }

    void MainWindow::MultiPasteNewline_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto ids = GetSelectedClipIds();
        if (ids.empty()) return;
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        ctrl.PasteMultipleClipsMode(ids, L"newline", L"", ctrl.Settings().autoPasteOnSelect);
        if (!ctrl.Settings().keepOpenPinned) HidePopupWindow();
    }

    void MainWindow::MultiJoinMode_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        auto ids = GetSelectedClipIds();
        if (ids.empty()) return;
        auto mi = sender.try_as<MenuFlyoutItem>();
        if (!mi) return;
        std::wstring mode(unbox_value_or<hstring>(mi.Tag(), L"comma").c_str());
        if (mode == L"custom")
        {
            ShowCustomSeparatorDialogAsync(std::move(ids));
            return;
        }
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        ctrl.PasteMultipleClipsMode(ids, mode, L"", ctrl.Settings().autoPasteOnSelect);
        if (!ctrl.Settings().keepOpenPinned) HidePopupWindow();
    }

    winrt::fire_and_forget MainWindow::ShowCustomSeparatorDialogAsync(std::vector<int64_t> ids)
    {
        if (m_dialogOpen || ids.empty()) co_return;
        auto xamlRoot = RootGrid().XamlRoot();
        if (!xamlRoot) co_return;

        TextBox sepBox;
        sepBox.Header(box_value(L"Separator (use \\n for newline, \\t for tab)"));
        sepBox.PlaceholderText(L"e.g.  |  or  \\n---\\n");
        sepBox.Text(L" | ");

        ContentDialog dlg;
        dlg.XamlRoot(xamlRoot);
        dlg.Title(box_value(L"Paste with Custom Separator"));
        dlg.Content(sepBox);
        dlg.PrimaryButtonText(L"Paste");
        dlg.CloseButtonText(L"Cancel");
        dlg.DefaultButton(ContentDialogButton::Primary);

        m_dialogOpen = true;
        EnterTextInputMode(true);
        auto res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;
        ExitTextInputMode(res != ContentDialogResult::Primary);

        if (res == ContentDialogResult::Primary)
        {
            std::wstring raw(sepBox.Text().c_str());
            std::wstring sep;
            for (size_t i = 0; i < raw.size(); ++i)
            {
                if (raw[i] == L'\\' && i + 1 < raw.size())
                {
                    if (raw[i + 1] == L'n') { sep += L"\r\n"; ++i; continue; }
                    if (raw[i + 1] == L't') { sep += L"\t"; ++i; continue; }
                }
                sep.push_back(raw[i]);
            }
            auto& ctrl = ::DittoFluent::Core::AppController::Instance();
            ctrl.PasteMultipleClipsMode(ids, L"custom", sep, ctrl.Settings().autoPasteOnSelect);
            if (!ctrl.Settings().keepOpenPinned) HidePopupWindow();
        }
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
        if (!vm || vm.IsSectionHeader())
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
            if (auto container = args.ItemContainer())
            {
                bool isHdr = vm.IsSectionHeader();
                container.IsHitTestVisible(!isHdr);
                container.IsTabStop(!isHdr);
            }
            if (vm.IsSectionHeader()) return;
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
        if (!vm || vm.IsSectionHeader() || vm.IsGroup()) return;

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
            if (auto vm = fe.DataContext().try_as<winrt::DittoFluent::ClipItemViewModel>(); vm && !vm.IsSectionHeader())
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
            if (auto targetVm = fe.DataContext().try_as<winrt::DittoFluent::ClipItemViewModel>(); targetVm && !targetVm.IsSectionHeader())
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
            if (!vm || vm.IsSectionHeader()) return;
            BuildRichHoverToolTip(fe, vm);
            if (m_previewOpen && ::DittoFluent::Core::AppController::Instance().Settings().hoverUpdatesPreview)
                UpdatePreviewPane(vm);
            if (vm.IsGroup()) return;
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
        if (!item || item.IsSectionHeader()) return;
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
        if (!item || item.IsSectionHeader()) return;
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

    void MainWindow::RenderFormattedBlocks(const std::vector<::DittoFluent::Core::FormattedBlock>& blocks)
    {
        PreviewFormattedBlock().Blocks().Clear();
        bool isDark = (RootGrid().ActualTheme() == ElementTheme::Dark);
        SolidColorBrush accentBrush(isDark ? Windows::UI::Color{ 255, 96, 205, 255 } : Windows::UI::Color{ 255, 0, 103, 192 });
        SolidColorBrush codeBrush(isDark ? Windows::UI::Color{ 255, 206, 145, 120 } : Windows::UI::Color{ 255, 163, 21, 21 });
        SolidColorBrush quoteBrush(isDark ? Windows::UI::Color{ 255, 170, 178, 190 } : Windows::UI::Color{ 255, 95, 105, 118 });
        FontFamily monoFont(L"Cascadia Mono, Consolas, Courier New");

        for (const auto& blk : blocks)
        {
            Paragraph para;
            para.Margin({ 0, 0, 0, 6 });

            switch (blk.kind)
            {
            case ::DittoFluent::Core::FormattedBlockKind::Heading1:
                para.FontSize(17.0);
                para.FontWeight(Windows::UI::Text::FontWeight{ 700 });
                break;
            case ::DittoFluent::Core::FormattedBlockKind::Heading2:
                para.FontSize(15.0);
                para.FontWeight(Windows::UI::Text::FontWeight{ 600 });
                break;
            case ::DittoFluent::Core::FormattedBlockKind::Heading3:
                para.FontSize(13.5);
                para.FontWeight(Windows::UI::Text::FontWeight{ 600 });
                break;
            case ::DittoFluent::Core::FormattedBlockKind::Bullet:
            {
                Run b; b.Text(L"•  "); b.Foreground(accentBrush);
                para.Inlines().Append(b);
                break;
            }
            case ::DittoFluent::Core::FormattedBlockKind::Quote:
            {
                Run q; q.Text(L"│  "); q.Foreground(accentBrush);
                para.Inlines().Append(q);
                para.Foreground(quoteBrush);
                break;
            }
            case ::DittoFluent::Core::FormattedBlockKind::CodeBlock:
                para.FontFamily(monoFont);
                para.FontSize(11.5);
                para.Foreground(codeBrush);
                break;
            default:
                break;
            }

            for (const auto& rn : blk.runs)
            {
                Run r;
                r.Text(hstring(rn.text));
                switch (rn.style)
                {
                case ::DittoFluent::Core::InlineStyle::Bold:
                    r.FontWeight(Windows::UI::Text::FontWeight{ 700 });
                    break;
                case ::DittoFluent::Core::InlineStyle::Italic:
                    r.FontStyle(Windows::UI::Text::FontStyle::Italic);
                    break;
                case ::DittoFluent::Core::InlineStyle::Code:
                    r.FontFamily(monoFont);
                    r.Foreground(codeBrush);
                    break;
                case ::DittoFluent::Core::InlineStyle::Link:
                    r.Foreground(accentBrush);
                    r.TextDecorations(Windows::UI::Text::TextDecorations::Underline);
                    break;
                default:
                    break;
                }
                para.Inlines().Append(r);
            }
            PreviewFormattedBlock().Blocks().Append(para);
        }
    }

    void MainWindow::RenderTwoClipDiff(int64_t clipIdA, int64_t clipIdB)
    {
        auto& db = ::DittoFluent::Core::AppController::Instance().Db();
        auto txtA = db.GetClipPlainText(clipIdA);
        auto txtB = db.GetClipPlainText(clipIdB);
        auto diff = ::DittoFluent::Core::SmartTools::ComputeLineDiff(txtA, txtB);

        PreviewSmartCard().Visibility(Visibility::Collapsed);
        PreviewQrPanel().Visibility(Visibility::Collapsed);
        PreviewRenderModeBar().Visibility(Visibility::Collapsed);
        PreviewColorBanner().Visibility(Visibility::Collapsed);
        PreviewColorButtonsPanel().Visibility(Visibility::Collapsed);
        PreviewImageContainer().Visibility(Visibility::Collapsed);
        PreviewTypeActionsPanel().Visibility(Visibility::Collapsed);
        PreviewCodeBlock().Visibility(Visibility::Collapsed);
        PreviewFormattedBlock().Visibility(Visibility::Collapsed);
        PreviewBodyText().Visibility(Visibility::Collapsed);
        PreviewMetaCard().Visibility(Visibility::Collapsed);

        PreviewHeaderTitle().Text(L"Compare Clips (Diff)");
        PreviewMetaText().Text(L"Clip #1 vs Clip #2");
        std::wstring sum = L"+" + std::to_wstring(diff.addedCount) + L" added  ·  -" +
                           std::to_wstring(diff.removedCount) + L" removed  ·  " +
                           std::to_wstring(diff.unchangedCount) + L" unchanged";
        if (diff.truncated) sum += L" (first 600 lines)";
        PreviewDiffSummaryText().Text(hstring(sum));

        PreviewDiffBlock().Blocks().Clear();
        bool isDark = (RootGrid().ActualTheme() == ElementTheme::Dark);
        SolidColorBrush addBrush(isDark ? Windows::UI::Color{ 255, 74, 222, 128 } : Windows::UI::Color{ 255, 21, 128, 61 });
        SolidColorBrush remBrush(isDark ? Windows::UI::Color{ 255, 248, 113, 113 } : Windows::UI::Color{ 255, 185, 28, 28 });
        SolidColorBrush sameBrush(isDark ? Windows::UI::Color{ 255, 185, 192, 202 } : Windows::UI::Color{ 255, 90, 98, 110 });

        Paragraph para;
        for (const auto& dl : diff.lines)
        {
            Run r;
            if (dl.kind == ::DittoFluent::Core::DiffLineKind::Added)
            {
                r.Text(hstring(L"+ " + dl.text + L"\n"));
                r.Foreground(addBrush);
            }
            else if (dl.kind == ::DittoFluent::Core::DiffLineKind::Removed)
            {
                r.Text(hstring(L"- " + dl.text + L"\n"));
                r.Foreground(remBrush);
            }
            else
            {
                r.Text(hstring(L"  " + dl.text + L"\n"));
                r.Foreground(sameBrush);
            }
            para.Inlines().Append(r);
        }
        PreviewDiffBlock().Blocks().Append(para);
        PreviewDiffPanel().Visibility(Visibility::Visible);
    }

    void MainWindow::PreviewSmartCopyBtn_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_lastSmartCopyPayload.empty() && ::DittoFluent::Core::AppController::Instance().CopyPlainTextToClipboard(m_lastSmartCopyPayload))
            ShowToast(L"Decoded value copied", L"Copied inspector output to clipboard.", InfoBarSeverity::Success);
    }

    void MainWindow::PreviewRenderMode_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        if (auto btn = sender.try_as<Primitives::ToggleButton>())
        {
            m_previewFormattedMode = (unbox_value_or<hstring>(btn.Tag(), L"formatted") == L"formatted");
            UpdatePreviewPane(SelectedClip());
        }
    }

    void MainWindow::PreviewQrButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (m_qrVisible)
        {
            m_qrVisible = false;
            PreviewQrPanel().Visibility(Visibility::Collapsed);
            PreviewQrImage().Source(nullptr);
            m_lastQrPng.clear();
            return;
        }
        auto item = SelectedClip();
        if (!item || item.IsImage() || item.IsGroup()) return;
        auto full = ::DittoFluent::Core::AppController::Instance().Db().GetClipPlainText(item.ClipId());
        if (full.empty()) return;

        std::vector<uint8_t> qrPng;
        if (!::DittoFluent::Core::SmartTools::GenerateQrPng(full, 6, qrPng))
        {
            ShowToast(L"Too long for QR", L"QR codes support up to ~270 characters.", InfoBarSeverity::Warning);
            return;
        }
        m_lastQrPng = qrPng;
        m_qrVisible = true;
        PreviewQrPanel().Visibility(Visibility::Visible);
        [](winrt::weak_ref<MainWindow> weakWin, std::vector<uint8_t> png) -> winrt::fire_and_forget {
            try
            {
                auto bmp = co_await CreateBitmapFromPngBytesAsync(std::move(png), 240);
                if (auto self = weakWin.get(); self && self->m_qrVisible && bmp)
                    self->PreviewQrImage().Source(bmp);
            }
            catch (...) {}
        }(get_weak(), std::move(qrPng));
    }

    void MainWindow::PreviewCopyQrButton_Click(IInspectable const&, RoutedEventArgs const&)
    {
        if (!m_lastQrPng.empty() && ::DittoFluent::Core::AppController::Instance().CopyImagePngToClipboard(m_lastQrPng))
            ShowToast(L"QR image copied", L"Ready to paste anywhere.", InfoBarSeverity::Success);
    }

    void MainWindow::UpdatePreviewPane(winrt::DittoFluent::ClipItemViewModel const& item)
    {
        PreviewOcrButton().Visibility(Visibility::Collapsed);
        PreviewSaveImageButton().Visibility(Visibility::Collapsed);
        PreviewCopyFileButton().Visibility(Visibility::Collapsed);
        PreviewCopyBase64Button().Visibility(Visibility::Collapsed);
        PreviewQrButton().Visibility(Visibility::Collapsed);
        PreviewAiButton().Visibility(Visibility::Collapsed);
        PreviewOpenLinkButton().Visibility(Visibility::Collapsed);
        PreviewCopyMarkdownLinkButton().Visibility(Visibility::Collapsed);
        PreviewCleanUrlButton().Visibility(Visibility::Collapsed);
        PreviewRevealFileButton().Visibility(Visibility::Collapsed);
        PreviewTypeActionsPanel().Visibility(Visibility::Collapsed);
        PreviewColorButtonsPanel().Visibility(Visibility::Collapsed);
        PreviewSmartCard().Visibility(Visibility::Collapsed);
        PreviewQrPanel().Visibility(Visibility::Collapsed);
        PreviewRenderModeBar().Visibility(Visibility::Collapsed);
        PreviewDiffPanel().Visibility(Visibility::Collapsed);
        PreviewFormattedBlock().Visibility(Visibility::Collapsed);
        PreviewCodeBlock().Visibility(Visibility::Collapsed);
        PreviewBodyText().Visibility(Visibility::Visible);
        PreviewSourceAppIcon().Visibility(Visibility::Collapsed);
        m_qrVisible = false;
        m_lastQrPng.clear();
        m_lastSmartCopyPayload.clear();

        if (!item || item.IsSectionHeader())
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

                // Always expose Offline AI & One-Click PII Redaction for text clips
                PreviewTypeActionsPanel().Visibility(Visibility::Visible);
                PreviewAiButton().Visibility(Visibility::Visible);

                // Offer 1-click QR Code for any URL or short text (<= 270 UTF-8 bytes)
                if (full.size() <= 270)
                {
                    PreviewQrButton().Visibility(Visibility::Visible);
                }

                // Smart Auto-Decoders: JWT, Unix Timestamp, JSON Validator, Base64
                auto inspect = ::DittoFluent::Core::SmartTools::InspectText(full);
                if (inspect.kind != ::DittoFluent::Core::SmartInspectKind::None)
                {
                    m_lastSmartCopyPayload = inspect.copyPayload;
                    PreviewSmartBadgeText().Text(hstring(inspect.badgeTitle));
                    std::wstring disp = inspect.decodedDisplay;
                    if (disp.size() > 1600) disp = disp.substr(0, 1600) + L"\n…";
                    PreviewSmartBodyText().Text(hstring(disp));
                    PreviewSmartCard().Visibility(Visibility::Visible);
                }
            }
            PreviewMetaDetailsText().Text(hstring(detailsLine));

            // Rich HTML or Markdown Formatted Preview toggle
            std::wstring rawHtml;
            if (!item.IsGroup() && item.FormatsSummary().c_str() &&
                ::DittoFluent::Core::Database::ToLowerFast(item.FormatsSummary().c_str()).find(L"html") != std::wstring::npos)
            {
                rawHtml = ::DittoFluent::Core::AppController::Instance().Db().GetClipHtml(item.ClipId());
            }
            bool canFormatHtml = !rawHtml.empty();
            bool canFormatMd = !canFormatHtml && !item.IsCode() && ::DittoFluent::Core::SmartTools::LooksLikeMarkdown(full);

            if (full.size() > 8192)
                full = full.substr(0, 8192) + L"\n\n... (preview truncated for performance)";

            if (canFormatHtml || canFormatMd)
            {
                PreviewRenderModeBar().Visibility(Visibility::Visible);
                PreviewFormattedBtn().IsChecked(m_previewFormattedMode);
                PreviewRawBtn().IsChecked(!m_previewFormattedMode);
                if (m_previewFormattedMode)
                {
                    auto blocks = canFormatHtml
                        ? ::DittoFluent::Core::SmartTools::ParseHtmlFragment(rawHtml)
                        : ::DittoFluent::Core::SmartTools::ParseMarkdown(full);
                    if (!blocks.empty())
                    {
                        PreviewBodyText().Visibility(Visibility::Collapsed);
                        PreviewFormattedBlock().Visibility(Visibility::Visible);
                        RenderFormattedBlocks(blocks);
                        return;
                    }
                }
            }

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
        ShowToast(L"Running Enhanced Windows OCR…", L"Upscaling, enhancing contrast & extracting text", InfoBarSeverity::Informational);

        ::DittoFluent::Core::AppController::Instance().PostBackgroundWork([weakWin, clipId, dispatcher]() {
            auto extracted = ::DittoFluent::Core::AppController::Instance().ExtractClipOcrText(clipId);
            if (!extracted.empty())
                ::DittoFluent::Core::AppController::Instance().CopyPlainTextToClipboard(extracted);
            dispatcher.TryEnqueue([weakWin, extracted]() {
                if (auto self = weakWin.get())
                {
                    if (!extracted.empty())
                    {
                        self->ShowToast(
                            L"OCR text copied to clipboard",
                            hstring(std::to_wstring(extracted.size()) + L" characters extracted (layout preserved)."),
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

    void MainWindow::PreviewAiFlyout_Opening(IInspectable const&, IInspectable const&)
    {
        if (!PreviewSmartPasteItem()) return;
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto targetCtx = ::DittoFluent::Core::LocalAiManager::DetectTargetContextForWindow(ctrl.ResolvePasteTargetWindow());
        std::wstring label = L"Smart Paste for " + targetCtx.friendlyAppName;
        auto kb = ctrl.Settings().kbContextualPaste;
        if (kb.vk != 0)
            label += L" (" + ::DittoFluent::Core::SettingsManager::FormatHotkeyDisplay(kb.mods, kb.vk) + L")";
        PreviewSmartPasteItem().Text(hstring(label));
    }

    void MainWindow::PreviewSmartPaste_Click(IInspectable const&, RoutedEventArgs const&)
    {
        auto item = SelectedClip();
        if (!item || item.IsGroup() || item.IsImage() || item.IsFiles()) return;
        RunContextualPasteOnClip(item.ClipId());
    }

    void MainWindow::PreviewAiAction_Click(IInspectable const& sender, RoutedEventArgs const&)
    {
        auto item = SelectedClip();
        if (!item || item.IsGroup() || item.IsImage()) return;
        if (auto mi = sender.try_as<MenuFlyoutItem>())
        {
            int idx = std::stoi(unbox_value_or<hstring>(mi.Tag(), L"8").c_str());
            RunAiActionOnClip(item.ClipId(), static_cast<::DittoFluent::Core::AiActionKind>(idx));
        }
    }

    void MainWindow::RunAiActionOnClip(int64_t clipId, ::DittoFluent::Core::AiActionKind action)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto metaOpt = ctrl.FindMetaById(clipId);
        if (!metaOpt) return;
        auto actionName = ::DittoFluent::Core::LocalAiManager::FormatActionName(action);

        if (action != ::DittoFluent::Core::AiActionKind::RedactPii)
            ShowToast(hstring(L"Offline AI · " + actionName), L"Running locally in isolated worker (in RAM only)…", InfoBarSeverity::Informational);

        auto dispatcher = DispatcherQueue();
        auto weakWin = get_weak();
        auto meta = *metaOpt;
        ctrl.PostBackgroundWork([weakWin, clipId, meta, action, actionName, dispatcher]() {
            auto& c = ::DittoFluent::Core::AppController::Instance();
            auto plain = c.Db().GetClipPlainText(clipId);
            auto res = c.Ai().RunAiAction(action, meta, plain);
            dispatcher.TryEnqueue([weakWin, actionName, res]() {
                if (auto self = weakWin.get())
                {
                    if (!res.ok)
                    {
                        self->ShowToast(
                            res.blockedByPrivacy ? L"Privacy Guardrail Active" : L"Offline AI",
                            hstring(res.errorMessage),
                            res.blockedByPrivacy ? InfoBarSeverity::Warning : InfoBarSeverity::Error);
                    }
                    else
                    {
                        self->ShowAiResultDialogAsync(actionName, res.backendUsed, res.outputText);
                    }
                }
            });
        });
    }

    void MainWindow::RunContextualPasteOnClip(int64_t clipId)
    {
        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        auto metaOpt = ctrl.FindMetaById(clipId);
        if (!metaOpt || metaOpt->isGroup || metaOpt->kind == ::DittoFluent::Core::ClipKind::Image || metaOpt->kind == ::DittoFluent::Core::ClipKind::Files)
            return;

        HWND targetHwnd = ctrl.ResolvePasteTargetWindow();
        auto targetCtx = ::DittoFluent::Core::LocalAiManager::DetectTargetContextForWindow(targetHwnd);
        bool previewFirst = ctrl.Settings().previewBeforeSmartPaste;
        auto meta = *metaOpt;

        ShowToast(
            hstring(L"Smart Paste · " + targetCtx.friendlyAppName),
            hstring(L"Adapting clip offline for " + targetCtx.friendlyAppName + L" (" + targetCtx.profileLabel + L")…"),
            InfoBarSeverity::Informational);

        auto dispatcher = DispatcherQueue();
        auto weakWin = get_weak();
        ctrl.PostBackgroundWork([weakWin, clipId, meta, targetCtx, previewFirst, dispatcher]() {
            auto& c = ::DittoFluent::Core::AppController::Instance();
            auto plain = c.Db().GetClipPlainText(clipId);
            auto res = c.Ai().RunContextualPaste(meta, plain, targetCtx);
            dispatcher.TryEnqueue([weakWin, targetCtx, previewFirst, res]() {
                if (auto self = weakWin.get())
                {
                    if (!res.ok)
                    {
                        self->ShowToast(
                            res.blockedByPrivacy ? L"Privacy Guardrail Active" : L"Smart Paste",
                            hstring(res.errorMessage),
                            res.blockedByPrivacy ? InfoBarSeverity::Warning : InfoBarSeverity::Informational);
                        return;
                    }

                    if (previewFirst)
                    {
                        self->ShowAiResultDialogAsync(
                            L"Smart Paste · " + targetCtx.friendlyAppName,
                            res.backendUsed + L" · " + targetCtx.profileLabel,
                            res.outputText);
                    }
                    else
                    {
                        auto& ac = ::DittoFluent::Core::AppController::Instance();
                        self->ExitTextInputMode(false);
                        ac.PastePlainTextDirectly(res.outputText, ac.Settings().autoPasteOnSelect);
                        if (!ac.Settings().keepOpenPinned)
                            self->HidePopupWindow();
                    }
                }
            });
        });
    }

    void MainWindow::RunMultiClipSynthesis(std::vector<int64_t> clipIds)
    {
        ShowToast(L"Offline AI · Synthesize Clips", L"Combining selected clips locally in RAM…", InfoBarSeverity::Informational);
        auto dispatcher = DispatcherQueue();
        auto weakWin = get_weak();
        ::DittoFluent::Core::AppController::Instance().PostBackgroundWork([weakWin, clipIds = std::move(clipIds), dispatcher]() {
            auto& c = ::DittoFluent::Core::AppController::Instance();
            std::vector<::DittoFluent::Core::ClipMeta> metas;
            std::vector<std::wstring> texts;
            for (int64_t id : clipIds)
            {
                if (auto m = c.FindMetaById(id))
                {
                    auto t = c.Db().GetClipPlainText(id);
                    if (!t.empty()) { metas.push_back(*m); texts.push_back(std::move(t)); }
                }
            }
            auto res = c.Ai().RunMultiClipSynthesis(metas, texts);
            dispatcher.TryEnqueue([weakWin, res]() {
                if (auto self = weakWin.get())
                {
                    if (!res.ok)
                    {
                        self->ShowToast(
                            res.blockedByPrivacy ? L"Privacy Guardrail Active" : L"Offline AI Synthesis",
                            hstring(res.errorMessage),
                            res.blockedByPrivacy ? InfoBarSeverity::Warning : InfoBarSeverity::Error);
                    }
                    else
                    {
                        self->ShowAiResultDialogAsync(L"Multi-Clip Synthesis", res.backendUsed, res.outputText);
                    }
                }
            });
        });
    }

    winrt::fire_and_forget MainWindow::ShowAiResultDialogAsync(std::wstring title, std::wstring backend, std::wstring outputText)
    {
        if (m_dialogOpen) co_return;
        auto xamlRoot = RootGrid().XamlRoot();
        if (!xamlRoot) co_return;

        StackPanel panel;
        panel.Spacing(8);
        panel.MinWidth(440);

        TextBlock metaLbl;
        metaLbl.Text(hstring(L"100% Offline · " + backend + L" · Kept strictly in RAM"));
        metaLbl.FontSize(11);
        metaLbl.Opacity(0.75);

        TextBox outBox;
        outBox.AcceptsReturn(true);
        outBox.TextWrapping(TextWrapping::Wrap);
        outBox.MinHeight(180);
        outBox.MaxHeight(340);
        outBox.Text(hstring(outputText));

        panel.Children().Append(metaLbl);
        panel.Children().Append(outBox);

        ContentDialog dlg;
        dlg.XamlRoot(xamlRoot);
        dlg.Title(box_value(hstring(L"Offline AI · " + title)));
        dlg.Content(panel);
        dlg.PrimaryButtonText(L"Paste");
        dlg.SecondaryButtonText(L"Copy");
        dlg.CloseButtonText(L"Close");
        dlg.DefaultButton(ContentDialogButton::Primary);

        m_dialogOpen = true;
        EnterTextInputMode(true);
        auto res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;
        ExitTextInputMode(res != ContentDialogResult::Primary);

        std::wstring finalTxt(outBox.Text().c_str());
        if (res == ContentDialogResult::Primary && !finalTxt.empty())
        {
            auto& ctrl = ::DittoFluent::Core::AppController::Instance();
            ctrl.PastePlainTextDirectly(finalTxt, ctrl.Settings().autoPasteOnSelect);
            if (!ctrl.Settings().keepOpenPinned) HidePopupWindow();
        }
        else if (res == ContentDialogResult::Secondary && !finalTxt.empty())
        {
            ::DittoFluent::Core::AppController::Instance().CopyPlainTextToClipboard(finalTxt);
            ShowToast(L"Copied to clipboard", L"Offline AI result copied cleanly.", InfoBarSeverity::Success);
        }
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
        if (!item || item.IsSectionHeader()) return;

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

            // Saved Custom Regex & Chained Transforms
            auto customRules = ::DittoFluent::Core::AppController::Instance().GetCustomTransforms();
            transformSub.Items().Append(MenuFlyoutSeparator());
            for (const auto& rule : customRules)
            {
                MenuFlyoutItem ci;
                ci.Text(hstring(rule.name));
                ci.Click([this, clipId, rule](auto&&, auto&&) {
                    auto& ctrl = ::DittoFluent::Core::AppController::Instance();
                    ctrl.PasteWithCustomTransform(clipId, rule, ctrl.Settings().autoPasteOnSelect);
                    if (!ctrl.Settings().keepOpenPinned) HidePopupWindow();
                });
                transformSub.Items().Append(ci);
            }
            MenuFlyoutItem manageCustom;
            manageCustom.Text(L"Manage Custom Transforms…");
            manageCustom.Icon(makeIcon(L"\uE713"));
            manageCustom.Click([this](auto&&, auto&&) { ShowCustomTransformsDialogAsync(); });
            transformSub.Items().Append(manageCustom);
            menu.Items().Append(transformSub);

            // Offline AI & Privacy Redaction Submenu (strictly explicit user click, RAM-only)
            if (!item.IsImage() && !item.IsFiles())
            {
                auto targetCtx = ::DittoFluent::Core::LocalAiManager::DetectTargetContextForWindow(
                    ::DittoFluent::Core::AppController::Instance().ResolvePasteTargetWindow());

                MenuFlyoutSubItem aiSub;
                aiSub.Text(L"Offline AI & Privacy");
                aiSub.Icon(makeIcon(L"\uE99A"));

                MenuFlyoutItem smartPasteItem;
                smartPasteItem.Text(hstring(L"Smart Paste for " + targetCtx.friendlyAppName));
                smartPasteItem.Icon(makeIcon(L"\uE945"));
                smartPasteItem.KeyboardAcceleratorTextOverride(fmtKb(st.kbContextualPaste));
                smartPasteItem.Click([this, clipId](auto&&, auto&&) { RunContextualPasteOnClip(clipId); });
                aiSub.Items().Append(smartPasteItem);
                aiSub.Items().Append(MenuFlyoutSeparator());

                auto addAi = [&](wchar_t const* label, ::DittoFluent::Core::AiActionKind act) {
                    MenuFlyoutItem mi;
                    mi.Text(label);
                    mi.Click([this, clipId, act](auto&&, auto&&) { RunAiActionOnClip(clipId, act); });
                    aiSub.Items().Append(mi);
                };
                addAi(L"Redact PII & Secrets (Instant Local)", ::DittoFluent::Core::AiActionKind::RedactPii);
                aiSub.Items().Append(MenuFlyoutSeparator());
                addAi(L"Fix Grammar", ::DittoFluent::Core::AiActionKind::FixGrammar);
                addAi(L"Make Concise", ::DittoFluent::Core::AiActionKind::MakeConcise);
                addAi(L"Formal Rewrite", ::DittoFluent::Core::AiActionKind::RewriteFormal);
                addAi(L"Casual Rewrite", ::DittoFluent::Core::AiActionKind::RewriteCasual);
                addAi(L"Summarize / TL;DR", ::DittoFluent::Core::AiActionKind::Summarize);
                addAi(L"Smart Format (Table / JSON / Bullets)", ::DittoFluent::Core::AiActionKind::SmartFormat);
                addAi(L"Explain Code / Error", ::DittoFluent::Core::AiActionKind::ExplainCode);
                addAi(L"Fix OCR Typos", ::DittoFluent::Core::AiActionKind::FixOcrTypos);
                menu.Items().Append(aiSub);
            }

            // Type-specific smart actions right in context menu!
            if (item.IsImage())
            {
                menu.Items().Append(MenuFlyoutSeparator());
                MenuFlyoutItem editImgItem;
                editImgItem.Text(L"Quick-Edit Image (Crop / Rotate / Blur)…");
                editImgItem.Icon(makeIcon(L"\uE7A8"));
                editImgItem.Click([this, clipId](auto&&, auto&&) { ShowImageLightboxAsync(clipId); });
                menu.Items().Append(editImgItem);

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

            MenuFlyoutItem lockItem;
            lockItem.Text(item.IsLocked() ? L"Unlock Clip" : L"Lock Clip (Protect from Delete)");
            lockItem.Icon(makeIcon(item.IsLocked() ? L"\uE785" : L"\uE72E"));
            lockItem.Click([clipId](auto&&, auto&&) {
                ::DittoFluent::Core::AppController::Instance().ToggleLock(clipId);
            });
            menu.Items().Append(lockItem);

            MenuFlyoutItem burnItem;
            burnItem.Text(item.BurnAfterPaste() ? L"Disable Burn After Paste" : L"Burn After Paste (Auto-Delete on 1st Paste)");
            burnItem.Icon(makeIcon(L"\uE7E7"));
            burnItem.Click([clipId](auto&&, auto&&) {
                ::DittoFluent::Core::AppController::Instance().ToggleBurnAfterPaste(clipId);
            });
            menu.Items().Append(burnItem);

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
        EnterTextInputMode(true);
        ContentDialogResult res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;
        ExitTextInputMode(true);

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
        EnterTextInputMode(true);
        ContentDialogResult res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;
        ExitTextInputMode(true);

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
        EnterTextInputMode(true);
        ContentDialogResult res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;
        ExitTextInputMode(true);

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
        EnterTextInputMode(true);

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
        EnterTextInputMode(true);
        ContentDialogResult res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;
        ExitTextInputMode(true);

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
        EnterTextInputMode(true);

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
        EnterTextInputMode(true);
        ContentDialogResult res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;
        ExitTextInputMode(true);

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
        EnterTextInputMode(true);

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

    winrt::fire_and_forget MainWindow::ShowCustomTransformsDialogAsync()
    {
        if (m_dialogOpen) co_return;
        auto xamlRoot = RootGrid().XamlRoot();
        if (!xamlRoot) co_return;

        auto strong = get_strong();
        auto rules = std::make_shared<std::vector<::DittoFluent::Core::CustomTransformRule>>(
            ::DittoFluent::Core::AppController::Instance().GetCustomTransforms());

        StackPanel root;
        root.Spacing(10);
        root.MinWidth(440);

        StackPanel listHost;
        listHost.Spacing(5);
        ScrollViewer sv;
        sv.MaxHeight(160);
        sv.Content(listHost);

        auto rebuildList = [rules, listHost]() {
            listHost.Children().Clear();
            if (rules->empty())
            {
                TextBlock empty;
                empty.Text(L"No custom transforms saved yet. Add one below.");
                empty.Opacity(0.65);
                empty.FontSize(12);
                listHost.Children().Append(empty);
                return;
            }
            for (size_t i = 0; i < rules->size(); ++i)
            {
                const auto& r = (*rules)[i];
                Grid row;
                ColumnDefinition c0, c1;
                c0.Width({ 1.0, GridUnitType::Star });
                c1.Width(GridLengthHelper::Auto());
                row.ColumnDefinitions().Append(c0);
                row.ColumnDefinitions().Append(c1);

                StackPanel info;
                TextBlock nm; nm.Text(hstring(r.name)); nm.FontWeight(Windows::UI::Text::FontWeight{ 600 }); nm.FontSize(12);
                std::wstring desc;
                if (!r.chainSteps.empty()) desc += L"Steps: " + r.chainSteps;
                if (!r.pattern.empty()) { if (!desc.empty()) desc += L" · "; desc += L"Regex: /" + r.pattern + L"/ → " + r.replacement; }
                TextBlock sub; sub.Text(hstring(desc)); sub.Opacity(0.7); sub.FontSize(11); sub.TextTrimming(TextTrimming::CharacterEllipsis);
                info.Children().Append(nm);
                info.Children().Append(sub);
                Grid::SetColumn(info, 0);
                row.Children().Append(info);

                Button del;
                del.Content(box_value(L"Remove"));
                del.FontSize(11);
                del.Padding({ 8, 2, 8, 2 });
                del.Click([rules, i, listHost](auto&&, auto&&) {
                    if (i < rules->size())
                    {
                        rules->erase(rules->begin() + static_cast<ptrdiff_t>(i));
                        ::DittoFluent::Core::AppController::Instance().SaveCustomTransforms(*rules);
                        // Rebuild inline
                        listHost.Children().Clear();
                        for (const auto& rr : *rules)
                        {
                            TextBlock tb; tb.Text(hstring(rr.name + L" (saved)")); tb.FontSize(12);
                            listHost.Children().Append(tb);
                        }
                    }
                });
                Grid::SetColumn(del, 1);
                row.Children().Append(del);
                listHost.Children().Append(row);
            }
        };
        rebuildList();

        TextBox nameBox; nameBox.Header(box_value(L"Transform Name")); nameBox.PlaceholderText(L"e.g. Quote Lines / Strip Emails");
        TextBox stepsBox; stepsBox.Header(box_value(L"Chained Steps (comma-separated, optional)"));
        stepsBox.PlaceholderText(L"trim, strip_blank, sort_unique, upper, lower, single_line, prefix:> , suffix:;");
        TextBox patBox; patBox.Header(box_value(L"Regex Find Pattern (optional)")); patBox.PlaceholderText(L"e.g. \\b\\d{4}\\b");
        TextBox repBox; repBox.Header(box_value(L"Regex Replacement")); repBox.PlaceholderText(L"e.g. XXXX");

        root.Children().Append(sv);
        root.Children().Append(nameBox);
        root.Children().Append(stepsBox);
        root.Children().Append(patBox);
        root.Children().Append(repBox);

        ContentDialog dlg;
        dlg.XamlRoot(xamlRoot);
        dlg.Title(box_value(L"Custom Transforms & Regex Pipelines"));
        dlg.Content(root);
        dlg.PrimaryButtonText(L"Add Transform");
        dlg.CloseButtonText(L"Done");
        dlg.DefaultButton(ContentDialogButton::Primary);

        m_dialogOpen = true;
        EnterTextInputMode(true);
        auto res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;
        ExitTextInputMode(res != ContentDialogResult::Primary);

        if (res == ContentDialogResult::Primary)
        {
            std::wstring nm(nameBox.Text().c_str());
            if (!nm.empty())
            {
                rules->push_back({ nm, patBox.Text().c_str(), repBox.Text().c_str(), stepsBox.Text().c_str() });
                ::DittoFluent::Core::AppController::Instance().SaveCustomTransforms(*rules);
                ShowToast(L"Transform saved", hstring(L"Added \"" + nm + L"\" to Transform & Paste menu."), InfoBarSeverity::Success);
            }
        }
    }

    winrt::fire_and_forget MainWindow::ShowImageLightboxAsync(int64_t clipId)
    {
        if (m_dialogOpen) co_return;
        auto xamlRoot = RootGrid().XamlRoot();
        if (!xamlRoot) co_return;

        auto strong = get_strong();
        std::vector<uint8_t> initPng;
        if (!::DittoFluent::Core::AppController::Instance().Db().GetClipPrimaryImagePng(clipId, initPng)) co_return;

        struct EditState
        {
            std::vector<std::vector<uint8_t>> history;
            int width = 0;
            int height = 0;
            int toolMode = 0; // 0 = view, 1 = crop, 2 = blur redact
            bool dragging = false;
            Windows::Foundation::Point startPt{ 0, 0 };
            Windows::Foundation::Point endPt{ 0, 0 };
            bool modified = false;
        };
        auto st = std::make_shared<EditState>();
        ::DittoFluent::Core::ImageUtils::PeekDimensions(initPng.data(), initPng.size(), false, st->width, st->height);
        st->history.push_back(std::move(initPng));

        StackPanel root;
        root.Spacing(8);

        // Quick-Edit Toolbar
        StackPanel toolbar;
        toolbar.Orientation(Orientation::Horizontal);
        toolbar.Spacing(5);

        TextBlock statusText;
        statusText.FontSize(11);
        statusText.Opacity(0.75);
        statusText.VerticalAlignment(VerticalAlignment::Center);
        auto updateDimsLabel = [st, statusText]() {
            std::wstring hint = std::to_wstring(st->width) + L" × " + std::to_wstring(st->height) + L" px";
            if (st->toolMode == 1) hint += L"  ·  Drag over image to Crop";
            else if (st->toolMode == 2) hint += L"  ·  Drag over sensitive region to Blur-Redact";
            statusText.Text(hstring(hint));
        };
        updateDimsLabel();

        Image img;
        img.Stretch(Stretch::Uniform);
        img.MaxWidth(700);
        img.MaxHeight(430);

        // Interactive overlay canvas for Crop / Blur drag rectangle
        Canvas overlayCanvas;
        overlayCanvas.Background(SolidColorBrush(Microsoft::UI::Colors::Transparent()));
        Border selRect;
        selRect.Visibility(Visibility::Collapsed);
        selRect.BorderThickness({ 2, 2, 2, 2 });
        selRect.CornerRadius({ 3, 3, 3, 3 });
        selRect.BorderBrush(SolidColorBrush(Windows::UI::Color{ 255, 0, 120, 212 }));
        selRect.Background(SolidColorBrush(Windows::UI::Color{ 48, 0, 120, 212 }));
        overlayCanvas.Children().Append(selRect);

        Grid imgHost;
        imgHost.HorizontalAlignment(HorizontalAlignment::Center);
        imgHost.Children().Append(img);
        imgHost.Children().Append(overlayCanvas);

        auto refreshPreview = [st, img, updateDimsLabel]() -> winrt::fire_and_forget {
            if (st->history.empty()) co_return;
            auto bytes = st->history.back();
            ::DittoFluent::Core::ImageUtils::PeekDimensions(bytes.data(), bytes.size(), false, st->width, st->height);
            updateDimsLabel();
            try
            {
                auto bmp = co_await CreateBitmapFromPngBytesAsync(std::move(bytes), 1200);
                if (bmp) img.Source(bmp);
            }
            catch (...) {}
        };
        refreshPreview();

        Button rotLeftBtn; rotLeftBtn.Content(box_value(L"↶ Rotate L")); rotLeftBtn.FontSize(11); rotLeftBtn.Padding({ 8, 3, 8, 3 });
        Button rotRightBtn; rotRightBtn.Content(box_value(L"↷ Rotate R")); rotRightBtn.FontSize(11); rotRightBtn.Padding({ 8, 3, 8, 3 });
        Primitives::ToggleButton cropBtn; cropBtn.Content(box_value(L"Crop")); cropBtn.FontSize(11); cropBtn.Padding({ 8, 3, 8, 3 });
        Primitives::ToggleButton blurBtn; blurBtn.Content(box_value(L"Blur Redact")); blurBtn.FontSize(11); blurBtn.Padding({ 8, 3, 8, 3 });
        Button undoBtn; undoBtn.Content(box_value(L"Undo")); undoBtn.FontSize(11); undoBtn.Padding({ 8, 3, 8, 3 });
        Button copyEditedBtn; copyEditedBtn.Content(box_value(L"Copy Edited")); copyEditedBtn.FontSize(11); copyEditedBtn.Padding({ 8, 3, 8, 3 });

        rotLeftBtn.Click([st, refreshPreview](auto&&, auto&&) {
            std::vector<uint8_t> out; int nw = 0, nh = 0;
            if (::DittoFluent::Core::ImageUtils::RotatePng90(st->history.back(), false, out, nw, nh))
            {
                st->history.push_back(std::move(out));
                st->modified = true;
                refreshPreview();
            }
        });
        rotRightBtn.Click([st, refreshPreview](auto&&, auto&&) {
            std::vector<uint8_t> out; int nw = 0, nh = 0;
            if (::DittoFluent::Core::ImageUtils::RotatePng90(st->history.back(), true, out, nw, nh))
            {
                st->history.push_back(std::move(out));
                st->modified = true;
                refreshPreview();
            }
        });
        cropBtn.Click([st, cropBtn, blurBtn, selRect, updateDimsLabel](auto&&, auto&&) {
            bool on = cropBtn.IsChecked().GetBoolean();
            st->toolMode = on ? 1 : 0;
            if (on) blurBtn.IsChecked(false);
            selRect.BorderBrush(SolidColorBrush(Windows::UI::Color{ 255, 0, 120, 212 }));
            selRect.Background(SolidColorBrush(Windows::UI::Color{ 40, 0, 120, 212 }));
            updateDimsLabel();
        });
        blurBtn.Click([st, cropBtn, blurBtn, selRect, updateDimsLabel](auto&&, auto&&) {
            bool on = blurBtn.IsChecked().GetBoolean();
            st->toolMode = on ? 2 : 0;
            if (on) cropBtn.IsChecked(false);
            selRect.BorderBrush(SolidColorBrush(Windows::UI::Color{ 255, 245, 158, 11 }));
            selRect.Background(SolidColorBrush(Windows::UI::Color{ 55, 245, 158, 11 }));
            updateDimsLabel();
        });
        undoBtn.Click([st, refreshPreview](auto&&, auto&&) {
            if (st->history.size() > 1)
            {
                st->history.pop_back();
                refreshPreview();
            }
        });
        copyEditedBtn.Click([this, st](auto&&, auto&&) {
            if (!st->history.empty() && ::DittoFluent::Core::AppController::Instance().CopyImagePngToClipboard(st->history.back()))
                ShowToast(L"Edited image copied", L"Ready to paste with Ctrl+V.", InfoBarSeverity::Success);
        });

        overlayCanvas.PointerPressed([st, overlayCanvas, selRect](IInspectable const&, PointerRoutedEventArgs const& e) {
            if (st->toolMode == 0) return;
            auto pt = e.GetCurrentPoint(overlayCanvas).Position();
            st->dragging = true;
            st->startPt = pt;
            st->endPt = pt;
            overlayCanvas.CapturePointer(e.Pointer());
            Canvas::SetLeft(selRect, pt.X);
            Canvas::SetTop(selRect, pt.Y);
            selRect.Width(1);
            selRect.Height(1);
            selRect.Visibility(Visibility::Visible);
        });
        overlayCanvas.PointerMoved([st, overlayCanvas, selRect](IInspectable const&, PointerRoutedEventArgs const& e) {
            if (!st->dragging) return;
            auto pt = e.GetCurrentPoint(overlayCanvas).Position();
            double cw = (std::max)(1.0, overlayCanvas.ActualWidth());
            double ch = (std::max)(1.0, overlayCanvas.ActualHeight());
            pt.X = static_cast<float>(std::clamp<double>(pt.X, 0.0, cw));
            pt.Y = static_cast<float>(std::clamp<double>(pt.Y, 0.0, ch));
            st->endPt = pt;
            double x0 = (std::min)(static_cast<double>(st->startPt.X), static_cast<double>(pt.X));
            double y0 = (std::min)(static_cast<double>(st->startPt.Y), static_cast<double>(pt.Y));
            selRect.Width((std::max)(2.0, static_cast<double>(std::abs(pt.X - st->startPt.X))));
            selRect.Height((std::max)(2.0, static_cast<double>(std::abs(pt.Y - st->startPt.Y))));
            Canvas::SetLeft(selRect, x0);
            Canvas::SetTop(selRect, y0);
        });
        overlayCanvas.PointerReleased([st, overlayCanvas, selRect, refreshPreview](IInspectable const&, PointerRoutedEventArgs const& e) {
            if (!st->dragging) return;
            st->dragging = false;
            overlayCanvas.ReleasePointerCapture(e.Pointer());
            selRect.Visibility(Visibility::Collapsed);

            double cw = overlayCanvas.ActualWidth();
            double ch = overlayCanvas.ActualHeight();
            if (cw < 4.0 || ch < 4.0) return;
            double x0 = (std::min)(st->startPt.X, st->endPt.X) / cw;
            double y0 = (std::min)(st->startPt.Y, st->endPt.Y) / ch;
            double nw = std::abs(st->endPt.X - st->startPt.X) / cw;
            double nh = std::abs(st->endPt.Y - st->startPt.Y) / ch;
            if (nw < 0.02 || nh < 0.02) return;

            std::vector<uint8_t> out;
            if (st->toolMode == 1)
            {
                int ow = 0, oh = 0;
                if (::DittoFluent::Core::ImageUtils::CropPng(st->history.back(), x0, y0, nw, nh, out, ow, oh))
                {
                    st->history.push_back(std::move(out));
                    st->modified = true;
                    refreshPreview();
                }
            }
            else if (st->toolMode == 2)
            {
                if (::DittoFluent::Core::ImageUtils::BlurRectPng(st->history.back(), x0, y0, nw, nh, 14, out))
                {
                    st->history.push_back(std::move(out));
                    st->modified = true;
                    refreshPreview();
                }
            }
        });

        toolbar.Children().Append(rotLeftBtn);
        toolbar.Children().Append(rotRightBtn);
        toolbar.Children().Append(cropBtn);
        toolbar.Children().Append(blurBtn);
        toolbar.Children().Append(undoBtn);
        toolbar.Children().Append(copyEditedBtn);

        root.Children().Append(toolbar);
        root.Children().Append(statusText);
        root.Children().Append(imgHost);

        ContentDialog dlg;
        dlg.XamlRoot(xamlRoot);
        dlg.Title(box_value(L"Screenshot Quick-Edit & Preview"));
        dlg.Content(root);
        dlg.PrimaryButtonText(L"Save to Clip");
        dlg.SecondaryButtonText(L"Save PNG…");
        dlg.CloseButtonText(L"Close");

        m_dialogOpen = true;
        EnterTextInputMode(true);
        ContentDialogResult res = ContentDialogResult::None;
        try { res = co_await dlg.ShowAsync(); } catch (...) {}
        m_dialogOpen = false;
        ExitTextInputMode(true);

        if (res == ContentDialogResult::Primary && st->modified && !st->history.empty())
        {
            if (::DittoFluent::Core::AppController::Instance().UpdateClipImagePng(clipId, st->history.back(), st->width, st->height))
                ShowToast(L"Clip image updated", L"Saved your edited screenshot to clipboard history.", InfoBarSeverity::Success);
        }
        else if (res == ContentDialogResult::Secondary)
        {
            SaveImageClipAsPng(clipId);
        }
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
