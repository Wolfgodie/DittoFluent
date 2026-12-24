#pragma once

#include "MainWindow.g.h"
#include "Models/ClipModels.h"
#include "Models/ClipItemViewModel.h"
#include "Core/SmartTools.h"
#include "Core/UpdateManager.h"
#include <unordered_map>

namespace winrt::DittoFluent::implementation
{
    struct MainWindow : MainWindowT<MainWindow>
    {
        MainWindow();

        // Lifecycle / Visibility controlled by App + TrayAndHotkey
        void ShowPopupWindow();
        void HidePopupWindow();
        void PrepareHiddenWindow();
        void AllowRealClose() noexcept { m_allowRealClose = true; }
        bool IsWindowVisibleNow() const noexcept;
        HWND GetHwnd() const noexcept { return m_hwnd; }

        void RefreshClipsFromController();
        void RefreshQueueBanner();
        void ApplyAppearanceAndSettings();
        void ShowUpdateAvailableBanner(::DittoFluent::Core::UpdateReleaseInfo const& info);
        void ShowUndoDeleteToast(std::wstring const& deletedTitle);
        void ShowElevatedPasteHint();
        void OpenGroupFromHotkey(int64_t groupId, std::wstring const& groupName);

        // XAML event handlers
        void RootGrid_KeyDown(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e);
        void SearchBox_GotFocus(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void SearchBox_LostFocus(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void SearchBox_TextChanged(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Controls::TextChangedEventArgs const& e);
        void SearchBox_KeyDown(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Input::KeyRoutedEventArgs const& e);
        void ClearSearchButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void RegexSearchToggleButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void SemanticSearchToggleButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void DateFilterButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void ToastUndoButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);

        void PreviewSplitter_PointerPressed(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e);
        void PreviewSplitter_PointerMoved(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e);
        void PreviewSplitter_PointerReleased(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e);

        void FilterPill_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void TagFilterPill_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void SymbolCategory_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void BackToAllGroupsBtn_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);

        void QueueModeToggleButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void QueuePasteNextButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void QueueManageButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void QueueClearButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);

        void MultiDiffButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void MultiSynthesizeButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void MultiPasteNewline_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void MultiJoinMode_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void MultiQueueAll_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void MultiDeleteAll_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);

        void PreviewToggleButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PinWindowToggleButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PauseCaptureToggleButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void NewSnippetButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void NewGroupButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void SettingsButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void CloseToTrayButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void BannerImportButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void BannerOpenUpdateButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);

        void ClipListView_SelectionChanged(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Controls::SelectionChangedEventArgs const& e);
        void ClipListView_ContainerContentChanging(Microsoft::UI::Xaml::Controls::ListViewBase const& sender, Microsoft::UI::Xaml::Controls::ContainerContentChangingEventArgs const& args);
        void ClipListView_RightTapped(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Input::RightTappedRoutedEventArgs const& e);
        void ClipListView_DragItemsStarting(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Controls::DragItemsStartingEventArgs const& e);

        void ClipCard_PointerEntered(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e);
        void ClipCard_PointerExited(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e);
        void ClipCard_PointerPressed(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e);
        void ClipCard_PointerReleased(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Input::PointerRoutedEventArgs const& e);
        void ClipCard_DragOver(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::DragEventArgs const& e);
        void ClipCard_Drop(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::DragEventArgs const& e);

        void HoverPastePlain_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void HoverPin_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void HoverQueue_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void HoverDelete_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);

        void PreviewQrButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewAiFlyout_Opening(Windows::Foundation::IInspectable const& sender, Windows::Foundation::IInspectable const& e);
        void PreviewSmartPaste_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewAiAction_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewCopyQrButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewSmartCopyBtn_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewRenderMode_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewOcrButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewSaveImageButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewCopyFileButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewCopyBase64Button_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewOpenLinkButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewCopyMarkdownLinkButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewCleanUrlButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewRevealFileButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewCopyColor_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewImage_Tapped(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::Input::TappedRoutedEventArgs const& e);

        void PreviewPasteButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewPastePlainButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewEditButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewPinButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);
        void PreviewDeleteButton_Click(Windows::Foundation::IInspectable const& sender, Microsoft::UI::Xaml::RoutedEventArgs const& e);

    private:
        void ConfigureWindowChrome();
        void EnsureNonActivatingTopmost();
        void EnterTextInputMode(bool activateWindow = true);
        void ExitTextInputMode(bool restoreExternalFocus);
        void InstallNoActivateHooks();
        void RemoveNoActivateHooks();
        void InstallOutsideClickHook();
        void RemoveOutsideClickHook();
        bool ShouldAllowMouseActivateAtScreenPoint(POINT screenPt);
        static LRESULT CALLBACK NoActivateSubclassProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, UINT_PTR uIdSubclass, DWORD_PTR dwRefData);
        static LRESULT CALLBACK OutsideClickMouseHookProc(int nCode, WPARAM wParam, LPARAM lParam);
        void PositionPopupWindow();
        void SaveCurrentGeometry();
        void PopulateList();
        void PopulateSymbolsGrid();
        void UpdatePreviewPane(winrt::DittoFluent::ClipItemViewModel const& item);
        void RenderFormattedBlocks(const std::vector<::DittoFluent::Core::FormattedBlock>& blocks);
        void RenderTwoClipDiff(int64_t clipIdA, int64_t clipIdB);
        void RenderSyntaxHighlightedCode(const std::wstring& code);
        void RenderSearchHighlightedText(const std::wstring& text, const std::wstring& query);
        winrt::fire_and_forget ShowCustomSeparatorDialogAsync(std::vector<int64_t> ids);
        winrt::fire_and_forget ShowCustomTransformsDialogAsync();
        void RunAiActionOnClip(int64_t clipId, ::DittoFluent::Core::AiActionKind action);
        void RunContextualPasteOnClip(int64_t clipId);
        void RunMultiClipSynthesis(std::vector<int64_t> clipIds);
        winrt::fire_and_forget ShowAiResultDialogAsync(std::wstring title, std::wstring backend, std::wstring outputText);
        void UpdateDynamicShortcutToolTips();
        void UpdateSelectedCardAccent();
        void RunOcrOnClip(int64_t clipId);
        void SaveImageClipAsPng(int64_t clipId);
        void OpenLinkClip(int64_t clipId);
        void RevealFirstFileClip(int64_t clipId);
        void ShowToast(hstring const& title, hstring const& message, Microsoft::UI::Xaml::Controls::InfoBarSeverity severity, bool showUndo = false);
        void UpdateMultiSelectBar();
        std::vector<int64_t> GetSelectedClipIds();
        void SetPreviewPaneOpen(bool open);
        void LoadThumbnailAsync(winrt::DittoFluent::ClipItemViewModel const& item);
        void LoadAppIconAsync(winrt::DittoFluent::ClipItemViewModel const& item);
        void LoadPreviewImageAsync(int64_t clipId);
        static winrt::fire_and_forget ApplyThumbnailBytesAsync(
            winrt::DittoFluent::ClipItemViewModel item,
            std::vector<uint8_t> bytes);
        static winrt::fire_and_forget ApplyAppIconBytesAsync(
            winrt::weak_ref<MainWindow> weakWin,
            std::wstring exeKey,
            winrt::DittoFluent::ClipItemViewModel item,
            std::vector<uint8_t> bytes);
        static winrt::fire_and_forget ApplyPreviewBytesAsync(
            winrt::weak_ref<MainWindow> weakWin,
            int64_t clipId,
            std::vector<uint8_t> bytes);
        void ExecutePasteSelected(::DittoFluent::Core::PasteTransform transform);
        void ExecutePasteById(int64_t clipId, ::DittoFluent::Core::PasteTransform transform, bool keepOpenOverride = false);
        void ExecuteMouseAction(::DittoFluent::Core::MouseClickAction action, winrt::DittoFluent::ClipItemViewModel const& vm);
        void PlayEntranceAnimation();
        bool TryIncrementalListRefresh();
        winrt::fire_and_forget ShowPromptAndPasteAsync(int64_t clipId, std::wstring rawText, std::vector<std::wstring> prompts, ::DittoFluent::Core::PasteTransform transform, bool keepOpenOverride);
        winrt::fire_and_forget ShowNewSnippetDialogAsync();
        winrt::fire_and_forget ShowQueueManagerDialogAsync();
        winrt::fire_and_forget ShowImageLightboxAsync(int64_t clipId);
        void BuildRichHoverToolTip(Microsoft::UI::Xaml::FrameworkElement const& fe, winrt::DittoFluent::ClipItemViewModel const& vm);
        void ShowClipContextMenu(winrt::DittoFluent::ClipItemViewModel const& item, Windows::Foundation::Point const& pt);
        winrt::fire_and_forget ShowEditClipDialogAsync(int64_t clipId);
        winrt::fire_and_forget ShowClipHotkeyDialogAsync(int64_t clipId, hstring title);
        winrt::fire_and_forget ShowNewGroupDialogAsync();
        void RunDittoImportAsync();
        void UpdateStatusBar(double searchMicros);
        void UpdateFilterPillStates();
        void ClearPreviewSurfaces();
        winrt::DittoFluent::ClipItemViewModel SelectedClip();

        HWND m_hwnd = nullptr;
        HHOOK m_outsideClickHook = nullptr;
        int m_appliedBackdropMode = -1;
        uint64_t m_visualListSignature = 0;
        Microsoft::UI::Dispatching::DispatcherQueueTimer m_searchDebounceTimer{ nullptr };
        int64_t m_middlePressedClipId = -1;
        int64_t m_leftPressedClipId = -1;
        int64_t m_lastClickedClipId = -1;
        uint64_t m_lastClickTick = 0;
        bool m_initialized = false;
        bool m_allowRealClose = false;
        bool m_dialogOpen = false;
        bool m_textInputActive = false;
        bool m_pendingExitTextInput = false;
        bool m_previewOpen = false;
        bool m_dirtyWhileHidden = false;
        bool m_regexSearch = false;
        bool m_semanticSearch = false;
        int m_dateFilterDays = 0;
        int m_toastActionMode = 0; // 0=none, 1=undoDelete, 2=restartElevated
        bool m_splitterDragging = false;
        double m_splitterStartX = 0.0;
        int m_splitterStartWidth = 340;
        uint64_t m_listGeneration = 0;
        ::DittoFluent::Core::FilterMode m_activeFilter = ::DittoFluent::Core::FilterMode::All;
        std::wstring m_activeColorTag;
        std::wstring m_activeSymbolCategory = L"punct";
        bool m_previewFormattedMode = true;
        bool m_qrVisible = false;
        std::wstring m_lastSmartCopyPayload;
        std::vector<uint8_t> m_lastQrPng;
        int64_t m_activeGroupId = -1;
        std::wstring m_activeGroupName;
        winrt::DittoFluent::ClipItemViewModel m_lastSelectedVm{ nullptr };
        std::unordered_map<std::wstring, Microsoft::UI::Xaml::Media::Imaging::BitmapImage> m_appIconCache;

        Windows::Foundation::Collections::IObservableVector<winrt::DittoFluent::ClipItemViewModel> m_items{ nullptr };
    };
}

namespace winrt::DittoFluent::factory_implementation
{
    struct MainWindow : MainWindowT<MainWindow, implementation::MainWindow>
    {
    };
}
