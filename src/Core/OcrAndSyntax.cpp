#include "pch.h"
#include "Core/OcrAndSyntax.h"
#include "Core/ImageUtils.h"

#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Storage.Streams.h>
#include <shlobj.h>
#include <cwctype>
#include <unordered_set>

namespace DittoFluent::Core
{
    namespace
    {
        bool IsIdentStart(wchar_t c)
        {
            return (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') || c == L'_' || c == L'#';
        }
        bool IsIdentChar(wchar_t c)
        {
            return IsIdentStart(c) || (c >= L'0' && c <= L'9');
        }
        bool IsDigit(wchar_t c) { return c >= L'0' && c <= L'9'; }

        const std::unordered_set<std::wstring>& Keywords()
        {
            static const std::unordered_set<std::wstring> kw = {
                L"auto", L"bool", L"break", L"case", L"catch", L"char", L"class", L"const",
                L"constexpr", L"continue", L"default", L"def", L"delete", L"do", L"double",
                L"elif", L"else", L"enum", L"export", L"extern", L"false", L"finally", L"float",
                L"for", L"from", L"function", L"if", L"import", L"in", L"int", L"interface",
                L"let", L"long", L"namespace", L"new", L"nil", L"None", L"null", L"nullptr",
                L"override", L"private", L"protected", L"public", L"return", L"short", L"signed",
                L"sizeof", L"static", L"struct", L"switch", L"template", L"this", L"throw",
                L"true", L"try", L"typedef", L"typename", L"unsigned", L"using", L"var",
                L"virtual", L"void", L"while", L"async", L"await", L"co_await", L"co_return",
                L"SELECT", L"FROM", L"WHERE", L"INSERT", L"UPDATE", L"DELETE", L"CREATE",
                L"TABLE", L"INDEX", L"JOIN", L"ORDER", L"GROUP", L"BY", L"LIMIT", L"INTO",
                L"VALUES", L"AND", L"OR", L"NOT", L"AS", L"ON", L"#include", L"#define", L"#pragma"
            };
            return kw;
        }
    }

    std::wstring OcrAndSyntax::ExtractTextFromImageBytes(const std::vector<uint8_t>& rawBytes, bool isDib)
    {
        if (rawBytes.empty()) return {};
        try
        {
            std::vector<uint8_t> pngData;
            const std::vector<uint8_t>* src = &rawBytes;
            if (isDib)
            {
                DecodedImageInfo info;
                if (!ImageUtils::DibToPng(rawBytes.data(), rawBytes.size(), info)) return {};
                pngData = std::move(info.pngBytes);
                src = &pngData;
            }

            winrt::Windows::Storage::Streams::InMemoryRandomAccessStream stream;
            winrt::Windows::Storage::Streams::DataWriter writer(stream);
            writer.WriteBytes(winrt::array_view<uint8_t const>(src->data(), src->data() + src->size()));
            writer.StoreAsync().get();
            writer.DetachStream();
            stream.Seek(0);

            auto decoder = winrt::Windows::Graphics::Imaging::BitmapDecoder::CreateAsync(stream).get();
            auto softBmp = decoder.GetSoftwareBitmapAsync().get();

            auto engine = winrt::Windows::Media::Ocr::OcrEngine::TryCreateFromUserProfileLanguages();
            if (!engine) return {};

            auto result = engine.RecognizeAsync(softBmp).get();
            std::wstring out;
            for (auto const& line : result.Lines())
            {
                if (!out.empty()) out += L"\r\n";
                out += line.Text().c_str();
            }
            return out;
        }
        catch (...)
        {
            return {};
        }
    }

    bool OcrAndSyntax::LooksLikeSecretOrOtp(const std::wstring& text)
    {
        if (text.empty() || text.size() > 2048) return false;

        // Trim whitespace
        size_t s = 0, e = text.size();
        while (s < e && std::iswspace(text[s])) ++s;
        while (e > s && std::iswspace(text[e - 1])) --e;
        std::wstring trimmed = text.substr(s, e - s);
        if (trimmed.empty()) return false;

        // 1. Standalone 6-digit or 8-digit OTP code (optionally with space/dash e.g. "123 456" or "123-456")
        if (trimmed.size() >= 6 && trimmed.size() <= 9)
        {
            int digits = 0;
            bool validOtpChars = true;
            for (wchar_t c : trimmed)
            {
                if (IsDigit(c)) ++digits;
                else if (c != L'-' && c != L' ') { validOtpChars = false; break; }
            }
            if (validOtpChars && (digits == 6 || digits == 8))
                return true;
        }

        // 2. Common API keys / tokens / JWTs (single token with no newlines)
        if (trimmed.find(L'\n') == std::wstring::npos && trimmed.find(L' ') == std::wstring::npos)
        {
            if (trimmed.rfind(L"sk-", 0) == 0 && trimmed.size() >= 24) return true;
            if (trimmed.rfind(L"ghp_", 0) == 0 && trimmed.size() >= 30) return true;
            if (trimmed.rfind(L"gho_", 0) == 0 && trimmed.size() >= 30) return true;
            if (trimmed.rfind(L"github_pat_", 0) == 0 && trimmed.size() >= 30) return true;
            if (trimmed.rfind(L"AKIA", 0) == 0 && trimmed.size() == 20) return true;
            if (trimmed.rfind(L"AIza", 0) == 0 && trimmed.size() >= 35) return true;
            if (trimmed.rfind(L"xoxb-", 0) == 0 || trimmed.rfind(L"xoxp-", 0) == 0) return true;
            if (trimmed.rfind(L"eyJ", 0) == 0 && trimmed.size() >= 40)
            {
                // JWT has two dots
                auto d1 = trimmed.find(L'.');
                if (d1 != std::wstring::npos && trimmed.find(L'.', d1 + 1) != std::wstring::npos)
                    return true;
            }
        }

        // 3. Bearer token or URL with sensitive query parameters
        if (trimmed.rfind(L"Bearer ", 0) == 0 && trimmed.size() >= 24) return true;
        if ((trimmed.rfind(L"http://", 0) == 0 || trimmed.rfind(L"https://", 0) == 0) &&
            (trimmed.find(L"token=") != std::wstring::npos ||
             trimmed.find(L"api_key=") != std::wstring::npos ||
             trimmed.find(L"apikey=") != std::wstring::npos ||
             trimmed.find(L"access_token=") != std::wstring::npos ||
             trimmed.find(L"secret=") != std::wstring::npos))
        {
            return true;
        }

        return false;
    }

    std::vector<SyntaxSpan> OcrAndSyntax::TokenizeCode(const std::wstring& code)
    {
        std::vector<SyntaxSpan> out;
        if (code.empty()) return out;

        const auto& kws = Keywords();
        auto push = [&](SyntaxTokenKind k, std::wstring txt) {
            if (txt.empty()) return;
            if (!out.empty() && out.back().kind == k)
                out.back().text += txt;
            else
                out.push_back({ std::move(txt), k });
        };

        size_t i = 0;
        const size_t n = (std::min)(code.size(), size_t{ 8192 });
        while (i < n)
        {
            wchar_t c = code[i];

            // Line comments: // or -- or # (when followed by space)
            if ((c == L'/' && i + 1 < n && code[i + 1] == L'/') ||
                (c == L'-' && i + 1 < n && code[i + 1] == L'-'))
            {
                size_t start = i;
                while (i < n && code[i] != L'\n') ++i;
                push(SyntaxTokenKind::Comment, code.substr(start, i - start));
                continue;
            }

            // Block comments: /* ... */
            if (c == L'/' && i + 1 < n && code[i + 1] == L'*')
            {
                size_t start = i;
                i += 2;
                while (i + 1 < n && !(code[i] == L'*' && code[i + 1] == L'/')) ++i;
                if (i + 1 < n) i += 2;
                push(SyntaxTokenKind::Comment, code.substr(start, i - start));
                continue;
            }

            // Strings: "...", '...', `...`
            if (c == L'"' || c == L'\'' || c == L'`')
            {
                wchar_t q = c;
                size_t start = i++;
                while (i < n && code[i] != q && code[i] != L'\n')
                {
                    if (code[i] == L'\\' && i + 1 < n) ++i;
                    ++i;
                }
                if (i < n && code[i] == q) ++i;
                push(SyntaxTokenKind::String, code.substr(start, i - start));
                continue;
            }

            // Numbers
            if (IsDigit(c) && (i == 0 || !IsIdentChar(code[i - 1])))
            {
                size_t start = i++;
                while (i < n && (IsDigit(code[i]) || code[i] == L'.' || code[i] == L'x' || code[i] == L'X' ||
                    (code[i] >= L'a' && code[i] <= L'f') || (code[i] >= L'A' && code[i] <= L'F')))
                    ++i;
                push(SyntaxTokenKind::Number, code.substr(start, i - start));
                continue;
            }

            // Identifiers & Keywords
            if (IsIdentStart(c))
            {
                size_t start = i++;
                while (i < n && IsIdentChar(code[i])) ++i;
                std::wstring word = code.substr(start, i - start);
                push(kws.count(word) ? SyntaxTokenKind::Keyword : SyntaxTokenKind::Plain, std::move(word));
                continue;
            }

            push(SyntaxTokenKind::Plain, std::wstring(1, c));
            ++i;
        }
        return out;
    }

    std::wstring OcrAndSyntax::ExtractDomain(const std::wstring& url)
    {
        size_t s = 0;
        while (s < url.size() && std::iswspace(url[s])) ++s;
        auto pos = url.find(L"://", s);
        size_t hostStart = (pos != std::wstring::npos) ? pos + 3 : s;
        size_t hostEnd = url.find_first_of(L"/?#:\r\n ", hostStart);
        std::wstring host = (hostEnd == std::wstring::npos)
            ? url.substr(hostStart)
            : url.substr(hostStart, hostEnd - hostStart);
        if (host.rfind(L"www.", 0) == 0) host = host.substr(4);
        return host;
    }

    std::vector<OcrAndSyntax::FileEntry> OcrAndSyntax::ParseHdropFiles(const std::vector<uint8_t>& hdropBytes)
    {
        std::vector<FileEntry> files;
        if (hdropBytes.size() < sizeof(DROPFILES)) return files;

        DROPFILES df{};
        std::memcpy(&df, hdropBytes.data(), sizeof(DROPFILES));
        if (df.pFiles >= hdropBytes.size()) return files;

        if (df.fWide)
        {
            const wchar_t* cur = reinterpret_cast<const wchar_t*>(hdropBytes.data() + df.pFiles);
            const wchar_t* end = reinterpret_cast<const wchar_t*>(hdropBytes.data() + hdropBytes.size());
            while (cur < end && *cur != L'\0')
            {
                const wchar_t* s = cur;
                while (cur < end && *cur != L'\0') ++cur;
                std::wstring path(s, cur - s);
                if (cur < end) ++cur;

                FileEntry fe;
                fe.path = path;
                auto slash = path.find_last_of(L"\\/");
                fe.name = (slash != std::wstring::npos) ? path.substr(slash + 1) : path;

                WIN32_FILE_ATTRIBUTE_DATA fad{};
                if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
                {
                    fe.isDir = (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    if (!fe.isDir)
                        fe.bytes = (static_cast<int64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
                }
                files.push_back(std::move(fe));
                if (files.size() >= 64) break;
            }
        }
        return files;
    }
}
