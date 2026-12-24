#pragma once

#include "ClipItemViewModel.g.h"
#include "Models/ClipModels.h"

namespace winrt::DittoFluent::implementation
{
    struct ClipItemViewModel : ClipItemViewModelT<ClipItemViewModel>
    {
        ClipItemViewModel() = default;
        explicit ClipItemViewModel(hstring sectionHeaderTitle);
        ClipItemViewModel(
            const ::DittoFluent::Core::ClipMeta& meta,
            int quickIndex,
            int maxLines,
            double fontSize,
            ::DittoFluent::Core::CardDensity density = ::DittoFluent::Core::CardDensity::Comfortable,
            bool tintColorTagCards = true);

        int64_t ClipId() const noexcept { return m_clipId; }
        int64_t TotalBytes() const noexcept { return m_totalBytes; }
        hstring PreviewText() const noexcept { return m_previewText; }
        hstring MetaSubtitle() const noexcept { return m_metaSubtitle; }
        hstring RelativeTime() const noexcept { return m_relativeTime; }
        hstring CopiedDateTime() const noexcept { return m_copiedDateTime; }
        hstring LastPastedDateTime() const noexcept { return m_lastPastedDateTime; }
        hstring SourceAppName() const noexcept { return m_sourceAppName; }
        hstring FriendlySourceApp() const noexcept { return m_friendlySourceApp; }
        hstring FormatsSummary() const noexcept { return m_formatsSummary; }
        hstring SizeLabel() const noexcept { return m_sizeLabel; }
        hstring FormatGlyph() const noexcept { return m_formatGlyph; }
        hstring FormatBadge() const noexcept { return m_formatBadge; }
        hstring ShortcutLabel() const noexcept { return m_shortcutLabel; }
        hstring ClipHotkeyLabel() const noexcept { return m_clipHotkeyLabel; }
        hstring QuickPasteAlias() const noexcept { return m_quickPasteAlias; }
        hstring MatchSnippet() const noexcept { return m_matchSnippet; }
        hstring DomainBadge() const noexcept { return m_domainBadge; }

        hstring TooltipSummary() const noexcept { return m_tooltipSummary; }
        void TooltipSummary(hstring const& value);

        bool IsPinned() const noexcept { return m_isPinned; }
        void IsPinned(bool value);

        bool IsLocked() const noexcept { return m_isLocked; }
        void IsLocked(bool value);

        bool BurnAfterPaste() const noexcept { return m_burnAfterPaste; }
        void BurnAfterPaste(bool value);

        bool IsSectionHeader() const noexcept { return m_isSectionHeader; }
        hstring SectionHeaderTitle() const noexcept { return m_sectionHeaderTitle; }

        bool IsSelectedCard() const noexcept { return m_isSelectedCard; }
        void IsSelectedCard(bool value);

        bool IsGroup() const noexcept { return m_isGroup; }
        bool IsImage() const noexcept { return m_isImage; }
        bool IsCode() const noexcept { return m_isCode; }
        bool IsLink() const noexcept { return m_isLink; }
        bool IsFiles() const noexcept { return m_isFiles; }
        bool IsEphemeral() const noexcept { return m_isEphemeral; }

        int32_t ImageWidth() const noexcept { return m_imageWidth; }
        int32_t ImageHeight() const noexcept { return m_imageHeight; }

        int32_t MaxPreviewLines() const noexcept { return m_maxLines; }
        void MaxPreviewLines(int32_t value);

        double ItemFontSize() const noexcept { return m_fontSize; }
        void ItemFontSize(double value);

        Microsoft::UI::Xaml::Thickness CardPadding() const noexcept { return m_cardPadding; }

        Microsoft::UI::Xaml::Visibility PinnedVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility LockedVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility BurnVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility SectionHeaderVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility ClipCardVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility StandardMetaVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility CardTintVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility SelectedAccentVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility ShortcutVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility ClipHotkeyVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility ImageVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility AppIconVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility ColorSwatchVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility AliasVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility MatchSnippetVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility DomainBadgeVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility EphemeralVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility FormatIconVisibility() const noexcept;
        Microsoft::UI::Xaml::Visibility ColorTagVisibility() const noexcept;

        Windows::UI::Color SwatchColor() const noexcept { return m_swatchColor; }
        Windows::UI::Color ColorTagColor() const noexcept { return m_colorTagColor; }
        Windows::UI::Color CardTintColor() const noexcept { return m_cardTintColor; }

        Microsoft::UI::Xaml::Media::ImageSource ThumbnailSource() const noexcept { return m_thumbnail; }
        void ThumbnailSource(Microsoft::UI::Xaml::Media::ImageSource const& value);

        Microsoft::UI::Xaml::Media::ImageSource AppIconSource() const noexcept { return m_appIcon; }
        void AppIconSource(Microsoft::UI::Xaml::Media::ImageSource const& value);

        event_token PropertyChanged(Microsoft::UI::Xaml::Data::PropertyChangedEventHandler const& handler);
        void PropertyChanged(event_token const& token) noexcept;

        static hstring FormatRelativeTime(int64_t epochSeconds);
        static hstring FormatExactDateTime(int64_t epochSeconds);
        static hstring FormatByteSize(int64_t bytes);

    private:
        void RaisePropertyChanged(hstring const& name);

        int64_t m_clipId = 0;
        int64_t m_totalBytes = 0;
        hstring m_previewText;
        hstring m_metaSubtitle;
        hstring m_relativeTime;
        hstring m_copiedDateTime;
        hstring m_lastPastedDateTime;
        hstring m_sourceAppName;
        hstring m_friendlySourceApp;
        hstring m_formatsSummary;
        hstring m_sizeLabel;
        hstring m_formatGlyph;
        hstring m_formatBadge;
        hstring m_shortcutLabel;
        hstring m_clipHotkeyLabel;
        hstring m_quickPasteAlias;
        hstring m_matchSnippet;
        hstring m_domainBadge;
        hstring m_tooltipSummary;
        hstring m_sectionHeaderTitle;

        bool m_isPinned = false;
        bool m_isLocked = false;
        bool m_burnAfterPaste = false;
        bool m_isSectionHeader = false;
        bool m_isUltraCompact = false;
        bool m_hasCardTint = false;
        bool m_isSelectedCard = false;
        bool m_isGroup = false;
        bool m_isImage = false;
        bool m_isCode = false;
        bool m_isLink = false;
        bool m_isFiles = false;
        bool m_isEphemeral = false;
        bool m_hasColor = false;
        bool m_hasColorTag = false;
        int32_t m_imageWidth = 0;
        int32_t m_imageHeight = 0;
        int32_t m_maxLines = 2;
        double m_fontSize = 13.0;
        Microsoft::UI::Xaml::Thickness m_cardPadding{ 10, 7, 8, 7 };

        Windows::UI::Color m_swatchColor{ 255, 0, 120, 212 };
        Windows::UI::Color m_colorTagColor{ 255, 0, 120, 212 };
        Windows::UI::Color m_cardTintColor{ 0, 0, 0, 0 };
        Microsoft::UI::Xaml::Media::ImageSource m_thumbnail{ nullptr };
        Microsoft::UI::Xaml::Media::ImageSource m_appIcon{ nullptr };
        event<Microsoft::UI::Xaml::Data::PropertyChangedEventHandler> m_propertyChanged;
    };
}

namespace winrt::DittoFluent::factory_implementation
{
    struct ClipItemViewModel : ClipItemViewModelT<ClipItemViewModel, implementation::ClipItemViewModel>
    {
    };
}
