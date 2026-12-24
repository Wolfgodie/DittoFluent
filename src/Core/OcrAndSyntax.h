#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace DittoFluent::Core
{
    enum class SyntaxTokenKind : uint8_t
    {
        Plain = 0,
        Keyword = 1,
        String = 2,
        Comment = 3,
        Number = 4
    };

    struct SyntaxSpan
    {
        std::wstring text;
        SyntaxTokenKind kind = SyntaxTokenKind::Plain;
    };

    struct OcrLanguageInfo
    {
        std::wstring tag;         // e.g. "en-US"
        std::wstring displayName; // e.g. "English (United States)"
    };

    class OcrAndSyntax
    {
    public:
        // Lists installed Windows OCR language packs
        static std::vector<OcrLanguageInfo> GetInstalledOcrLanguages();

        // Enhanced Native Windows 11 OCR (WIC 2x-3x upscale, auto dark-mode invert, contrast, unsharp-mask,
        // white edge padding, dual-pass fallback, and bounding-box line/column layout preservation)
        static std::wstring ExtractTextFromImageBytes(
            const std::vector<uint8_t>& rawBytes,
            bool isDib,
            const std::wstring& languageTag = L"",
            bool enhancedPreprocess = true);

        // Detects OTP codes, API keys, JWTs, private keys, SSNs, credit cards, or secret URLs
        static bool LooksLikeSecretOrOtp(const std::wstring& text);
        static bool ContainsSensitiveSecret(const std::wstring& text);

        // Deterministic 100% local in-RAM PII & Secret redactor (never touches network or disk)
        static std::wstring RedactPiiAndSecrets(const std::wstring& text, int* outRedactedCount = nullptr);

        // Lightweight code syntax tokenizer for preview drawer (C++, C#, JS/TS, Python, SQL, JSON)
        static std::vector<SyntaxSpan> TokenizeCode(const std::wstring& code);

        // Extracts clean host/domain from a URL for Link badges
        static std::wstring ExtractDomain(const std::wstring& url);

        // Parses CF_HDROP blob into file paths + human-readable sizes
        struct FileEntry
        {
            std::wstring path;
            std::wstring name;
            int64_t bytes = -1;
            bool isDir = false;
        };
        static std::vector<FileEntry> ParseHdropFiles(const std::vector<uint8_t>& hdropBytes);
    };
}
