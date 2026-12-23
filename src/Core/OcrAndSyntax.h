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

    class OcrAndSyntax
    {
    public:
        // Native Windows 11 OCR (Windows.Media.Ocr) on PNG or CF_DIB bytes — zero external deps!
        static std::wstring ExtractTextFromImageBytes(const std::vector<uint8_t>& rawBytes, bool isDib);

        // Detects OTP codes, API keys, JWTs, or secret query-param URLs for smart auto-expiry
        static bool LooksLikeSecretOrOtp(const std::wstring& text);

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
