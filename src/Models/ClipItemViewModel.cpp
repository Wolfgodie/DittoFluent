#include "pch.h"
#include "Models/ClipItemViewModel.h"
#include "ClipItemViewModel.g.cpp"
#include "Core/OcrAndSyntax.h"
#include "Core/SettingsManager.h"
#include "Core/TextTransforms.h"

#include <chrono>
#include <iomanip>
#include <sstream>

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;

namespace winrt::DittoFluent::implementation
{
    hstring ClipItemViewModel::FormatRelativeTime(int64_t epochSeconds)
    {
        if (epochSeconds <= 0) return L"";
        using namespace std::chrono;
        auto now = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
        int64_t diff = now - epochSeconds;
        if (diff < 0) diff = 0;

        if (diff < 45) return L"Just now";
        if (diff < 3600) return hstring(std::to_wstring(diff / 60) + L"m");
        if (diff < 86400) return hstring(std::to_wstring(diff / 3600) + L"h");
        if (diff < 86400 * 7) return hstring(std::to_wstring(diff / 86400) + L"d");

        std::time_t tt = static_cast<std::time_t>(epochSeconds);
        std::tm localTm{};
        localtime_s(&localTm, &tt);
        wchar_t buf[32]{};
        wcsftime(buf, 32, L"%b %d", &localTm);
        return hstring(buf);
    }

    hstring ClipItemViewModel::FormatExactDateTime(int64_t epochSeconds)
    {
        if (epochSeconds <= 0) return L"Unknown";
        std::time_t tt = static_cast<std::time_t>(epochSeconds);
        std::tm localTm{};
        if (localtime_s(&localTm, &tt) != 0) return L"Unknown";
        wchar_t buf[64]{};
        wcsftime(buf, 64, L"%b %d, %Y · %I:%M:%S %p", &localTm);
        return hstring(buf);
    }

    hstring ClipItemViewModel::FormatByteSize(int64_t bytes)
    {
        if (bytes <= 0) return L"";
        std::wostringstream oss;
        if (bytes < 1024)
            oss << bytes << L" B";
        else if (bytes < 1024 * 1024)
            oss << std::fixed << std::setprecision(1) << (bytes / 1024.0) << L" KB";
        else
            oss << std::fixed << std::setprecision(2) << (bytes / (1024.0 * 1024.0)) << L" MB";
        return hstring(oss.str());
    }

    ClipItemViewModel::ClipItemViewModel(hstring sectionHeaderTitle)
        : m_clipId(-1),
          m_sectionHeaderTitle(std::move(sectionHeaderTitle)),
          m_isSectionHeader(true)
    {
    }

    ClipItemViewModel::ClipItemViewModel(
        const ::DittoFluent::Core::ClipMeta& meta,
        int quickIndex,
        int maxLines,
        double fontSize,
        ::DittoFluent::Core::CardDensity density,
        bool tintColorTagCards)
        : m_clipId(meta.id),
          m_totalBytes(meta.totalBytes),
          m_isPinned(meta.isPinned),
          m_isLocked(meta.isLocked),
          m_burnAfterPaste(meta.burnAfterPaste),
          m_isUltraCompact(density == ::DittoFluent::Core::CardDensity::UltraCompact),
          m_isGroup(meta.isGroup),
          m_isImage(meta.kind == ::DittoFluent::Core::ClipKind::Image),
          m_isCode(meta.kind == ::DittoFluent::Core::ClipKind::Code),
          m_isLink(meta.kind == ::DittoFluent::Core::ClipKind::Link),
          m_isFiles(meta.kind == ::DittoFluent::Core::ClipKind::Files),
          m_isEphemeral(meta.isEphemeral),
          m_hasColor(meta.hasColor),
          m_imageWidth(meta.imageWidth),
          m_imageHeight(meta.imageHeight),
          m_maxLines(density == ::DittoFluent::Core::CardDensity::UltraCompact ? 1 : maxLines),
          m_fontSize(fontSize)
    {
        switch (density)
        {
        case ::DittoFluent::Core::CardDensity::UltraCompact:
            m_cardPadding = { 8, 3, 8, 3 };
            break;
        case ::DittoFluent::Core::CardDensity::Compact:
            m_cardPadding = { 8, 4, 8, 4 };
            break;
        case ::DittoFluent::Core::CardDensity::Cozy:
            m_cardPadding = { 12, 10, 10, 10 };
            break;
        case ::DittoFluent::Core::CardDensity::Comfortable:
        default:
            m_cardPadding = { 10, 7, 8, 7 };
            break;
        }

        m_previewText = hstring(meta.title.empty() ? L"(Empty clip)" : meta.title);
        m_relativeTime = FormatRelativeTime(meta.createdEpoch);
        m_copiedDateTime = FormatExactDateTime(meta.createdEpoch);
        m_lastPastedDateTime = (meta.lastPastedEpoch > 0) ? FormatExactDateTime(meta.lastPastedEpoch) : L"Never pasted";
        m_sourceAppName = hstring(meta.sourceApp.empty() ? L"Unknown" : meta.sourceApp);
        auto friendlyApp = ::DittoFluent::Core::TextTransforms::FriendlyAppName(meta.sourceApp);
        m_friendlySourceApp = hstring(friendlyApp);
        m_formatsSummary = hstring(meta.formatsSummary);
        m_sizeLabel = FormatByteSize(meta.totalBytes);
        m_quickPasteAlias = hstring(meta.quickPasteText);
        m_matchSnippet = hstring(meta.matchSnippet);
        if (m_isLink)
            m_domainBadge = hstring(::DittoFluent::Core::OcrAndSyntax::ExtractDomain(meta.title));

        if (quickIndex >= 1 && quickIndex <= 9)
            m_shortcutLabel = hstring(std::to_wstring(quickIndex));

        if (meta.hotkeyVk != 0)
            m_clipHotkeyLabel = hstring(::DittoFluent::Core::SettingsManager::FormatHotkeyDisplay(meta.hotkeyMods, meta.hotkeyVk));

        if (m_hasColor)
            m_swatchColor = Windows::UI::Color{ meta.colorA, meta.colorR, meta.colorG, meta.colorB };

        if (!meta.colorTag.empty())
        {
            m_hasColorTag = true;
            if (meta.colorTag == L"blue") m_colorTagColor = Windows::UI::Color{ 255, 0, 120, 212 };
            else if (meta.colorTag == L"green") m_colorTagColor = Windows::UI::Color{ 255, 16, 185, 129 };
            else if (meta.colorTag == L"amber") m_colorTagColor = Windows::UI::Color{ 255, 245, 158, 11 };
            else if (meta.colorTag == L"red") m_colorTagColor = Windows::UI::Color{ 255, 239, 68, 68 };
            else if (meta.colorTag == L"purple") m_colorTagColor = Windows::UI::Color{ 255, 168, 85, 247 };
            else m_hasColorTag = false;

            if (m_hasColorTag && tintColorTagCards)
            {
                m_hasCardTint = true;
                m_cardTintColor = Windows::UI::Color{ 24, m_colorTagColor.R, m_colorTagColor.G, m_colorTagColor.B };
            }
        }

        switch (meta.kind)
        {
        case ::DittoFluent::Core::ClipKind::Image:
            m_formatGlyph = L"\uE91B";
            if (meta.imageWidth > 0 && meta.imageHeight > 0)
                m_formatBadge = hstring(std::to_wstring(meta.imageWidth) + L"×" + std::to_wstring(meta.imageHeight));
            else
                m_formatBadge = L"Image";
            break;
        case ::DittoFluent::Core::ClipKind::Link:
            m_formatGlyph = L"\uE71B";
            m_formatBadge = L"Link";
            break;
        case ::DittoFluent::Core::ClipKind::Files:
            m_formatGlyph = L"\uE8B7";
            m_formatBadge = L"Files";
            break;
        case ::DittoFluent::Core::ClipKind::Code:
            m_formatGlyph = L"\uE943";
            m_formatBadge = L"Code";
            break;
        case ::DittoFluent::Core::ClipKind::Color:
            m_formatGlyph = L"\uE790";
            m_formatBadge = L"Color";
            break;
        case ::DittoFluent::Core::ClipKind::RichText:
            m_formatGlyph = L"\uE8A5";
            m_formatBadge = L"Rich";
            break;
        case ::DittoFluent::Core::ClipKind::Group:
            m_formatGlyph = L"\uE8D5";
            m_formatBadge = L"Group";
            break;
        default:
            m_formatGlyph = L"\uE8C8";
            m_formatBadge = L"Text";
            break;
        }

        // Concise metadata line (badge + size + friendly source app)
        std::wstring sub = m_formatBadge.c_str();
        if (!m_sizeLabel.empty() && !m_isGroup)
        {
            sub += L" · ";
            sub += m_sizeLabel.c_str();
        }
        if (!meta.sourceApp.empty() && meta.sourceApp != L"Ditto Import")
        {
            sub += L" · ";
            sub += friendlyApp;
        }
        m_metaSubtitle = hstring(sub);

        // Content preview + metadata fallback tooltip
        std::wostringstream tip;
        if (m_isGroup)
        {
            tip << L"Group: " << m_previewText.c_str()
                << L"\nCreated: " << m_copiedDateTime.c_str();
        }
        else
        {
            std::wstring body = meta.title;
            if (body.size() > 360) body = body.substr(0, 360) + L"…";
            tip << body << L"\n\n"
                << L"Copied: " << m_copiedDateTime.c_str();
            if (meta.lastPastedEpoch > 0)
                tip << L"\nLast pasted: " << m_lastPastedDateTime.c_str();
            if (!meta.sourceApp.empty())
                tip << L"\nSource app: " << friendlyApp;
            if (!meta.formatsSummary.empty())
                tip << L"\nFormats: " << meta.formatsSummary;
            if (!m_sizeLabel.empty())
                tip << L" (" << m_sizeLabel.c_str() << L")";
        }
        m_tooltipSummary = hstring(tip.str());
    }

    void ClipItemViewModel::TooltipSummary(hstring const& value)
    {
        if (m_tooltipSummary != value)
        {
            m_tooltipSummary = value;
            RaisePropertyChanged(L"TooltipSummary");
        }
    }

    void ClipItemViewModel::IsPinned(bool value)
    {
        if (m_isPinned != value)
        {
            m_isPinned = value;
            RaisePropertyChanged(L"IsPinned");
            RaisePropertyChanged(L"PinnedVisibility");
        }
    }

    void ClipItemViewModel::IsLocked(bool value)
    {
        if (m_isLocked != value)
        {
            m_isLocked = value;
            RaisePropertyChanged(L"IsLocked");
            RaisePropertyChanged(L"LockedVisibility");
        }
    }

    void ClipItemViewModel::BurnAfterPaste(bool value)
    {
        if (m_burnAfterPaste != value)
        {
            m_burnAfterPaste = value;
            RaisePropertyChanged(L"BurnAfterPaste");
            RaisePropertyChanged(L"BurnVisibility");
        }
    }

    void ClipItemViewModel::IsSelectedCard(bool value)
    {
        if (m_isSelectedCard != value)
        {
            m_isSelectedCard = value;
            RaisePropertyChanged(L"IsSelectedCard");
            RaisePropertyChanged(L"SelectedAccentVisibility");
        }
    }

    void ClipItemViewModel::MaxPreviewLines(int32_t value)
    {
        if (m_maxLines != value)
        {
            m_maxLines = value;
            RaisePropertyChanged(L"MaxPreviewLines");
        }
    }

    void ClipItemViewModel::ItemFontSize(double value)
    {
        if (m_fontSize != value)
        {
            m_fontSize = value;
            RaisePropertyChanged(L"ItemFontSize");
        }
    }

    void ClipItemViewModel::ThumbnailSource(Microsoft::UI::Xaml::Media::ImageSource const& value)
    {
        m_thumbnail = value;
        RaisePropertyChanged(L"ThumbnailSource");
        RaisePropertyChanged(L"ImageVisibility");
        RaisePropertyChanged(L"FormatIconVisibility");
    }

    void ClipItemViewModel::AppIconSource(Microsoft::UI::Xaml::Media::ImageSource const& value)
    {
        m_appIcon = value;
        RaisePropertyChanged(L"AppIconSource");
        RaisePropertyChanged(L"AppIconVisibility");
    }

    Visibility ClipItemViewModel::PinnedVisibility() const noexcept { return m_isPinned ? Visibility::Visible : Visibility::Collapsed; }
    Visibility ClipItemViewModel::LockedVisibility() const noexcept { return m_isLocked ? Visibility::Visible : Visibility::Collapsed; }
    Visibility ClipItemViewModel::BurnVisibility() const noexcept { return m_burnAfterPaste ? Visibility::Visible : Visibility::Collapsed; }
    Visibility ClipItemViewModel::SectionHeaderVisibility() const noexcept { return m_isSectionHeader ? Visibility::Visible : Visibility::Collapsed; }
    Visibility ClipItemViewModel::ClipCardVisibility() const noexcept { return m_isSectionHeader ? Visibility::Collapsed : Visibility::Visible; }
    Visibility ClipItemViewModel::StandardMetaVisibility() const noexcept { return m_isUltraCompact ? Visibility::Collapsed : Visibility::Visible; }
    Visibility ClipItemViewModel::CardTintVisibility() const noexcept { return m_hasCardTint ? Visibility::Visible : Visibility::Collapsed; }
    Visibility ClipItemViewModel::SelectedAccentVisibility() const noexcept { return (!m_isSectionHeader && m_isSelectedCard) ? Visibility::Visible : Visibility::Collapsed; }
    Visibility ClipItemViewModel::ShortcutVisibility() const noexcept { return (!m_isUltraCompact && !m_shortcutLabel.empty()) ? Visibility::Visible : Visibility::Collapsed; }
    Visibility ClipItemViewModel::ClipHotkeyVisibility() const noexcept { return m_clipHotkeyLabel.empty() ? Visibility::Collapsed : Visibility::Visible; }
    Visibility ClipItemViewModel::ImageVisibility() const noexcept { return (!m_isUltraCompact && m_isImage && m_thumbnail != nullptr) ? Visibility::Visible : Visibility::Collapsed; }
    Visibility ClipItemViewModel::AppIconVisibility() const noexcept { return m_appIcon != nullptr ? Visibility::Visible : Visibility::Collapsed; }
    Visibility ClipItemViewModel::ColorSwatchVisibility() const noexcept { return (!m_isUltraCompact && m_hasColor) ? Visibility::Visible : Visibility::Collapsed; }
    Visibility ClipItemViewModel::AliasVisibility() const noexcept { return m_quickPasteAlias.empty() ? Visibility::Collapsed : Visibility::Visible; }
    Visibility ClipItemViewModel::MatchSnippetVisibility() const noexcept { return (!m_isUltraCompact && !m_matchSnippet.empty()) ? Visibility::Visible : Visibility::Collapsed; }
    Visibility ClipItemViewModel::DomainBadgeVisibility() const noexcept { return m_domainBadge.empty() ? Visibility::Collapsed : Visibility::Visible; }
    Visibility ClipItemViewModel::EphemeralVisibility() const noexcept { return m_isEphemeral ? Visibility::Visible : Visibility::Collapsed; }
    Visibility ClipItemViewModel::FormatIconVisibility() const noexcept { return (!m_isUltraCompact && !m_hasColor && !(m_isImage && m_thumbnail != nullptr)) ? Visibility::Visible : Visibility::Collapsed; }
    Visibility ClipItemViewModel::ColorTagVisibility() const noexcept { return m_hasColorTag ? Visibility::Visible : Visibility::Collapsed; }

    event_token ClipItemViewModel::PropertyChanged(Microsoft::UI::Xaml::Data::PropertyChangedEventHandler const& handler)
    {
        return m_propertyChanged.add(handler);
    }

    void ClipItemViewModel::PropertyChanged(event_token const& token) noexcept
    {
        m_propertyChanged.remove(token);
    }

    void ClipItemViewModel::RaisePropertyChanged(hstring const& name)
    {
        m_propertyChanged(*this, Microsoft::UI::Xaml::Data::PropertyChangedEventArgs(name));
    }
}
