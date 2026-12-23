#include "pch.h"
#include "Models/ClipItemViewModel.h"
#include "ClipItemViewModel.g.cpp"
#include "Core/OcrAndSyntax.h"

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

    ClipItemViewModel::ClipItemViewModel(
        const ::DittoFluent::Core::ClipMeta& meta,
        int quickIndex,
        int maxLines,
        double fontSize)
        : m_clipId(meta.id),
          m_isPinned(meta.isPinned),
          m_isGroup(meta.isGroup),
          m_isImage(meta.kind == ::DittoFluent::Core::ClipKind::Image),
          m_isCode(meta.kind == ::DittoFluent::Core::ClipKind::Code),
          m_isLink(meta.kind == ::DittoFluent::Core::ClipKind::Link),
          m_isFiles(meta.kind == ::DittoFluent::Core::ClipKind::Files),
          m_isEphemeral(meta.isEphemeral),
          m_hasColor(meta.hasColor),
          m_maxLines(maxLines),
          m_fontSize(fontSize)
    {
        m_previewText = hstring(meta.title.empty() ? L"(Empty clip)" : meta.title);
        m_relativeTime = FormatRelativeTime(meta.createdEpoch);
        m_quickPasteAlias = hstring(meta.quickPasteText);
        m_matchSnippet = hstring(meta.matchSnippet);
        if (m_isLink)
        {
            m_domainBadge = hstring(::DittoFluent::Core::OcrAndSyntax::ExtractDomain(meta.title));
        }

        if (quickIndex >= 1 && quickIndex <= 9)
        {
            m_shortcutLabel = hstring(std::to_wstring(quickIndex));
        }

        if (m_hasColor)
        {
            m_swatchColor = Windows::UI::Color{ meta.colorA, meta.colorR, meta.colorG, meta.colorB };
        }

        // Segoe Fluent Icons glyph + badge per detected content type
        switch (meta.kind)
        {
        case ::DittoFluent::Core::ClipKind::Image:
            m_formatGlyph = L"\uE91B"; // Photo
            if (meta.imageWidth > 0 && meta.imageHeight > 0)
                m_formatBadge = hstring(std::to_wstring(meta.imageWidth) + L"×" + std::to_wstring(meta.imageHeight));
            else
                m_formatBadge = L"Image";
            break;
        case ::DittoFluent::Core::ClipKind::Link:
            m_formatGlyph = L"\uE71B"; // Link
            m_formatBadge = L"Link";
            break;
        case ::DittoFluent::Core::ClipKind::Files:
            m_formatGlyph = L"\uE8B7"; // Folder
            m_formatBadge = L"Files";
            break;
        case ::DittoFluent::Core::ClipKind::Code:
            m_formatGlyph = L"\uE943"; // Code
            m_formatBadge = L"Code";
            break;
        case ::DittoFluent::Core::ClipKind::Color:
            m_formatGlyph = L"\uE790"; // Color
            m_formatBadge = L"Color";
            break;
        case ::DittoFluent::Core::ClipKind::RichText:
            m_formatGlyph = L"\uE8A5"; // Document
            m_formatBadge = L"Rich";
            break;
        case ::DittoFluent::Core::ClipKind::Group:
            m_formatGlyph = L"\uE8D5"; // FolderOpen / Group
            m_formatBadge = L"Group";
            break;
        default:
            m_formatGlyph = L"\uE8C8"; // Copy / Text
            m_formatBadge = L"Text";
            break;
        }

        // Concise metadata line (badge + size + source app)
        std::wstring sub = m_formatBadge.c_str();
        auto szStr = FormatByteSize(meta.totalBytes);
        if (!szStr.empty() && !m_isGroup)
        {
            sub += L" · ";
            sub += szStr.c_str();
        }
        if (!meta.sourceApp.empty() && meta.sourceApp != L"Ditto Import")
        {
            sub += L" · ";
            sub += meta.sourceApp;
        }
        m_metaSubtitle = hstring(sub);

        // Rich tooltip summary for hover clarity
        std::wstring tip = m_isGroup ? L"Open group" : L"Click or press Enter to paste · Shift+Enter for plain text";
        if (!m_shortcutLabel.empty())
            tip += L" · Alt+" + std::wstring(m_shortcutLabel.c_str());
        if (!meta.formatsSummary.empty() && !m_isGroup)
            tip += L"\nFormats: " + meta.formatsSummary;
        m_tooltipSummary = hstring(tip);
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

    Visibility ClipItemViewModel::PinnedVisibility() const noexcept
    {
        return m_isPinned ? Visibility::Visible : Visibility::Collapsed;
    }

    Visibility ClipItemViewModel::ShortcutVisibility() const noexcept
    {
        return m_shortcutLabel.empty() ? Visibility::Collapsed : Visibility::Visible;
    }

    Visibility ClipItemViewModel::ImageVisibility() const noexcept
    {
        return (m_isImage && m_thumbnail != nullptr) ? Visibility::Visible : Visibility::Collapsed;
    }

    Visibility ClipItemViewModel::ColorSwatchVisibility() const noexcept
    {
        return m_hasColor ? Visibility::Visible : Visibility::Collapsed;
    }

    Visibility ClipItemViewModel::AliasVisibility() const noexcept
    {
        return m_quickPasteAlias.empty() ? Visibility::Collapsed : Visibility::Visible;
    }

    Visibility ClipItemViewModel::MatchSnippetVisibility() const noexcept
    {
        return m_matchSnippet.empty() ? Visibility::Collapsed : Visibility::Visible;
    }

    Visibility ClipItemViewModel::DomainBadgeVisibility() const noexcept
    {
        return m_domainBadge.empty() ? Visibility::Collapsed : Visibility::Visible;
    }

    Visibility ClipItemViewModel::EphemeralVisibility() const noexcept
    {
        return m_isEphemeral ? Visibility::Visible : Visibility::Collapsed;
    }

    Visibility ClipItemViewModel::FormatIconVisibility() const noexcept
    {
        return (m_hasColor || (m_isImage && m_thumbnail != nullptr)) ? Visibility::Collapsed : Visibility::Visible;
    }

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
