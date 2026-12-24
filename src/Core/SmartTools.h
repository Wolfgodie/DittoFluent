#pragma once

#include "Models/ClipModels.h"
#include <cstdint>
#include <string>
#include <vector>

namespace DittoFluent::Core
{
    enum class SmartInspectKind : uint8_t
    {
        None = 0,
        Jwt = 1,
        UnixTimestamp = 2,
        Base64 = 3,
        JsonValid = 4,
        JsonInvalid = 5
    };

    struct SmartInspection
    {
        SmartInspectKind kind = SmartInspectKind::None;
        std::wstring badgeTitle;     // e.g. "JWT Token · Valid (2h left)" or "Unix Timestamp (ms)"
        std::wstring decodedDisplay; // Human-readable decoded content
        std::wstring copyPayload;    // Clean payload copied when user clicks "Copy Decoded"
        bool isWarning = false;      // True for expired JWT or invalid JSON
    };

    enum class DiffLineKind : uint8_t
    {
        Same = 0,
        Added = 1,
        Removed = 2
    };

    struct DiffLine
    {
        DiffLineKind kind = DiffLineKind::Same;
        int oldLine = 0;
        int newLine = 0;
        std::wstring text;
    };

    struct DiffResult
    {
        std::vector<DiffLine> lines;
        int addedCount = 0;
        int removedCount = 0;
        int unchangedCount = 0;
        bool truncated = false;
    };

    enum class FormattedBlockKind : uint8_t
    {
        Paragraph = 0,
        Heading1 = 1,
        Heading2 = 2,
        Heading3 = 3,
        Bullet = 4,
        Quote = 5,
        CodeBlock = 6
    };

    enum class InlineStyle : uint8_t
    {
        Plain = 0,
        Bold = 1,
        Italic = 2,
        Code = 3,
        Link = 4
    };

    struct FormattedRun
    {
        std::wstring text;
        InlineStyle style = InlineStyle::Plain;
    };

    struct FormattedBlock
    {
        FormattedBlockKind kind = FormattedBlockKind::Paragraph;
        std::vector<FormattedRun> runs;
    };

    class SmartTools
    {
    public:
        // 1. Smart Auto-Decoders (JWT, Unix Timestamp, Base64, JSON Validator/Formatter)
        static SmartInspection InspectText(const std::wstring& rawText);

        // 2. Pure C++ ISO/IEC 18004 QR Code Generator (Versions 1-10, ECC-L, renders crisp PNG via WIC)
        static bool GenerateQrPng(const std::wstring& text, int scalePx, std::vector<uint8_t>& outPng);

        // 3. 2-Clip Line Diff Engine
        static DiffResult ComputeLineDiff(const std::wstring& leftText, const std::wstring& rightText);

        // 4. Custom Regex & Chained Transforms
        static std::vector<CustomTransformRule> ParseCustomTransforms(const std::wstring& raw);
        static std::wstring SerializeCustomTransforms(const std::vector<CustomTransformRule>& rules);
        static std::wstring ApplyCustomTransform(const std::wstring& input, const CustomTransformRule& rule, std::wstring* outError = nullptr);

        // 5. Formatted Markdown & CF_HTML Parser (renders natively via WinUI 3 RichTextBlock, zero WebView2 RAM!)
        static bool LooksLikeMarkdown(const std::wstring& text);
        static std::vector<FormattedBlock> ParseMarkdown(const std::wstring& text);
        static std::vector<FormattedBlock> ParseHtmlFragment(const std::wstring& cfHtml);
    };
}
