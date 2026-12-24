#include "pch.h"
#include "Core/OcrAndSyntax.h"
#include "Core/ImageUtils.h"

#include <winrt/Windows.Globalization.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Ocr.h>
#include <winrt/Windows.Storage.Streams.h>
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <cwctype>
#include <regex>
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
        struct OcrWordBox
        {
            double x = 0.0;
            double y = 0.0;
            double w = 0.0;
            double h = 0.0;
            std::wstring text;
        };

        std::wstring ReconstructLayoutFromOcrResult(winrt::Windows::Media::Ocr::OcrResult const& result)
        {
            std::vector<OcrWordBox> words;
            std::vector<double> heights;
            for (auto const& line : result.Lines())
            {
                for (auto const& word : line.Words())
                {
                    auto r = word.BoundingRect();
                    OcrWordBox wb;
                    wb.x = r.X;
                    wb.y = r.Y;
                    wb.w = r.Width;
                    wb.h = r.Height;
                    wb.text = word.Text().c_str();
                    if (!wb.text.empty())
                    {
                        heights.push_back(wb.h);
                        words.push_back(std::move(wb));
                    }
                }
            }
            if (words.empty()) return {};

            // Median line height for robust visual row clustering
            std::sort(heights.begin(), heights.end());
            double medH = (std::max)(8.0, heights[heights.size() / 2]);
            double rowTol = medH * 0.55;

            // Sort top-to-bottom first, then cluster into visual rows
            std::sort(words.begin(), words.end(), [](const OcrWordBox& a, const OcrWordBox& b) {
                return a.y < b.y;
            });

            std::vector<std::vector<OcrWordBox>> rows;
            std::vector<double> rowCenterY;
            for (const auto& wb : words)
            {
                double cy = wb.y + wb.h * 0.5;
                int bestRow = -1;
                double bestDist = rowTol;
                for (size_t i = 0; i < rowCenterY.size(); ++i)
                {
                    double d = std::abs(cy - rowCenterY[i]);
                    if (d <= bestDist) { bestDist = d; bestRow = static_cast<int>(i); }
                }
                if (bestRow >= 0)
                {
                    rows[bestRow].push_back(wb);
                    rowCenterY[bestRow] = (rowCenterY[bestRow] * (rows[bestRow].size() - 1) + cy) / rows[bestRow].size();
                }
                else
                {
                    rows.push_back({ wb });
                    rowCenterY.push_back(cy);
                }
            }

            // Sort rows top-to-bottom by average Y
            std::vector<size_t> order(rows.size());
            for (size_t i = 0; i < order.size(); ++i) order[i] = i;
            std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return rowCenterY[a] < rowCenterY[b]; });

            // Estimate average character width for column/tab detection
            double totalChars = 0.0, totalCharW = 0.0;
            for (const auto& wb : words)
            {
                totalChars += static_cast<double>(wb.text.size());
                totalCharW += wb.w;
            }
            double avgCharW = (totalChars > 0.0) ? (std::max)(4.0, totalCharW / totalChars) : (medH * 0.5);

            std::wstring out;
            double prevRowY = -1.0;
            for (size_t oi = 0; oi < order.size(); ++oi)
            {
                auto& row = rows[order[oi]];
                std::sort(row.begin(), row.end(), [](const OcrWordBox& a, const OcrWordBox& b) { return a.x < b.x; });

                if (!out.empty())
                {
                    // Preserve paragraph break when vertical gap exceeds 1.75x median height
                    if (prevRowY >= 0.0 && (rowCenterY[order[oi]] - prevRowY) > medH * 1.9)
                        out += L"\r\n\r\n";
                    else
                        out += L"\r\n";
                }
                prevRowY = rowCenterY[order[oi]];

                for (size_t wi = 0; wi < row.size(); ++wi)
                {
                    if (wi > 0)
                    {
                        double gap = row[wi].x - (row[wi - 1].x + row[wi - 1].w);
                        if (gap > avgCharW * 2.2)
                            out += L"\t";
                        else
                            out += L" ";
                    }
                    out += row[wi].text;
                }
            }
            return out;
        }

        int ScoreOcrTextQuality(const std::wstring& s)
        {
            int alnum = 0, weird = 0;
            for (wchar_t c : s)
            {
                if (std::iswalnum(c)) ++alnum;
                else if (!std::iswspace(c) && std::wstring(L".,:;!?()[]{}-_/@#$%&*+='\"\\|<>~").find(c) == std::wstring::npos)
                    ++weird;
            }
            return alnum * 3 - weird * 2;
        }

        std::wstring RunSingleOcrPass(
            winrt::Windows::Media::Ocr::OcrEngine const& engine,
            const std::vector<uint8_t>& pngBytes)
        {
            if (pngBytes.empty()) return {};
            winrt::Windows::Storage::Streams::InMemoryRandomAccessStream stream;
            winrt::Windows::Storage::Streams::DataWriter writer(stream);
            writer.WriteBytes(winrt::array_view<uint8_t const>(pngBytes.data(), pngBytes.data() + pngBytes.size()));
            writer.StoreAsync().get();
            writer.DetachStream();
            stream.Seek(0);

            auto decoder = winrt::Windows::Graphics::Imaging::BitmapDecoder::CreateAsync(stream).get();
            auto softBmp = decoder.GetSoftwareBitmapAsync().get();
            auto result = engine.RecognizeAsync(softBmp).get();
            return ReconstructLayoutFromOcrResult(result);
        }

        bool PassesLuhnCheck(const std::wstring& digits)
        {
            if (digits.size() < 13 || digits.size() > 19) return false;
            int sum = 0;
            bool dbl = false;
            for (size_t i = digits.size(); i-- > 0;)
            {
                int d = digits[i] - L'0';
                if (d < 0 || d > 9) return false;
                if (dbl) { d *= 2; if (d > 9) d -= 9; }
                sum += d;
                dbl = !dbl;
            }
            return (sum % 10) == 0;
        }
    }

    std::vector<OcrLanguageInfo> OcrAndSyntax::GetInstalledOcrLanguages()
    {
        std::vector<OcrLanguageInfo> list;
        try
        {
            auto langs = winrt::Windows::Media::Ocr::OcrEngine::AvailableRecognizerLanguages();
            for (auto const& l : langs)
            {
                list.push_back({ l.LanguageTag().c_str(), l.DisplayName().c_str() });
            }
        }
        catch (...) {}
        return list;
    }

    std::wstring OcrAndSyntax::ExtractTextFromImageBytes(
        const std::vector<uint8_t>& rawBytes,
        bool isDib,
        const std::wstring& languageTag,
        bool enhancedPreprocess)
    {
        if (rawBytes.empty()) return {};
        try
        {
            winrt::Windows::Media::Ocr::OcrEngine engine{ nullptr };
            if (!languageTag.empty())
            {
                try
                {
                    winrt::Windows::Globalization::Language lang(languageTag);
                    if (winrt::Windows::Media::Ocr::OcrEngine::IsLanguageSupported(lang))
                        engine = winrt::Windows::Media::Ocr::OcrEngine::TryCreateFromLanguage(lang);
                }
                catch (...) {}
            }
            if (!engine)
                engine = winrt::Windows::Media::Ocr::OcrEngine::TryCreateFromUserProfileLanguages();
            if (!engine) return {};

            if (!enhancedPreprocess)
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
                return RunSingleOcrPass(engine, *src);
            }

            // Pass 1: Enhanced preprocessing (2x-3x upscale, auto dark-mode invert, contrast stretch, unsharp-mask, 24px white padding)
            std::wstring bestText;
            int bestScore = -1;
            std::vector<uint8_t> pass1Png;
            if (ImageUtils::PreprocessForOcr(rawBytes, isDib, false, pass1Png))
            {
                bestText = RunSingleOcrPass(engine, pass1Png);
                bestScore = ScoreOcrTextQuality(bestText);
            }

            // Pass 2 fallback (only when Pass 1 was empty or low-confidence -> keeps fast path instantaneous!)
            if (bestScore < 24)
            {
                std::vector<uint8_t> pass2Png;
                if (ImageUtils::PreprocessForOcr(rawBytes, isDib, true, pass2Png))
                {
                    auto txt2 = RunSingleOcrPass(engine, pass2Png);
                    int sc2 = ScoreOcrTextQuality(txt2);
                    if (sc2 > bestScore)
                    {
                        bestText = std::move(txt2);
                        bestScore = sc2;
                    }
                }
                // Also try raw image as final safety fallback if binarized pass still scored low
                if (bestScore < 12)
                {
                    std::vector<uint8_t> rawPng;
                    const std::vector<uint8_t>* rawPtr = &rawBytes;
                    if (isDib)
                    {
                        DecodedImageInfo info;
                        if (ImageUtils::DibToPng(rawBytes.data(), rawBytes.size(), info))
                        {
                            rawPng = std::move(info.pngBytes);
                            rawPtr = &rawPng;
                        }
                    }
                    auto txt3 = RunSingleOcrPass(engine, *rawPtr);
                    if (ScoreOcrTextQuality(txt3) > bestScore)
                        bestText = std::move(txt3);
                }
            }
            return bestText;
        }
        catch (...)
        {
            return {};
        }
    }

    bool OcrAndSyntax::ContainsSensitiveSecret(const std::wstring& text)
    {
        if (text.empty()) return false;
        if (LooksLikeSecretOrOtp(text)) return true;

        // PEM private keys
        if (text.find(L"-----BEGIN") != std::wstring::npos && text.find(L"PRIVATE KEY-----") != std::wstring::npos)
            return true;

        // Embedded API keys / JWTs / AWS keys / connection passwords anywhere inside multi-line text
        try
        {
            static const std::wregex kSecretRe(
                LR"(\b(sk-[A-Za-z0-9_\-]{20,}|gh[po]_[A-Za-z0-9]{28,}|github_pat_[A-Za-z0-9_]{28,}|AKIA[0-9A-Z]{16}|AIza[0-9A-Za-z\-_]{35}|xox[bp]-[0-9A-Za-z\-]{20,}|eyJ[A-Za-z0-9_\-]{10,}\.eyJ[A-Za-z0-9_\-]{10,}\.[A-Za-z0-9_\-]{8,})\b)");
            if (std::regex_search(text, kSecretRe)) return true;

            static const std::wregex kSsnRe(LR"(\b\d{3}-\d{2}-\d{4}\b)");
            if (std::regex_search(text, kSsnRe)) return true;

            // Check for Luhn-valid credit card numbers (13-19 digits with optional spaces/dashes)
            static const std::wregex kCardRe(LR"(\b(?:\d[ \-]?){13,19}\b)");
            for (auto it = std::wsregex_iterator(text.begin(), text.end(), kCardRe); it != std::wsregex_iterator(); ++it)
            {
                std::wstring digits;
                for (wchar_t c : it->str()) if (IsDigit(c)) digits.push_back(c);
                if (PassesLuhnCheck(digits)) return true;
            }
        }
        catch (...) {}
        return false;
    }

    std::wstring OcrAndSyntax::RedactPiiAndSecrets(const std::wstring& text, int* outRedactedCount)
    {
        if (outRedactedCount) *outRedactedCount = 0;
        if (text.empty()) return text;

        std::wstring out = text;
        int count = 0;
        auto applyRule = [&](const std::wregex& re, const wchar_t* tag) {
            std::wstring res;
            size_t last = 0;
            for (auto it = std::wsregex_iterator(out.begin(), out.end(), re); it != std::wsregex_iterator(); ++it)
            {
                res.append(out, last, static_cast<size_t>(it->position()) - last);
                res += tag;
                last = static_cast<size_t>(it->position() + it->length());
                ++count;
            }
            if (last > 0)
            {
                res.append(out, last, std::wstring::npos);
                out = std::move(res);
            }
        };

        try
        {
            // 1. PEM Private Keys
            static const std::wregex kPemRe(LR"(-----BEGIN [A-Z0-9 ]*PRIVATE KEY-----[\s\S]*?-----END [A-Z0-9 ]*PRIVATE KEY-----)");
            applyRule(kPemRe, L"[REDACTED_PRIVATE_KEY]");

            // 2. JWTs
            static const std::wregex kJwtRe(LR"(\beyJ[A-Za-z0-9_\-]{10,}\.eyJ[A-Za-z0-9_\-]{10,}\.[A-Za-z0-9_\-]{8,}\b)");
            applyRule(kJwtRe, L"[REDACTED_JWT]");

            // 3. API Keys & Bearer Tokens
            static const std::wregex kApiKeyRe(LR"(\b(sk-[A-Za-z0-9_\-]{20,}|gh[po]_[A-Za-z0-9]{28,}|github_pat_[A-Za-z0-9_]{28,}|AKIA[0-9A-Z]{16}|AIza[0-9A-Za-z\-_]{35}|xox[bp]-[0-9A-Za-z\-]{20,})\b)");
            applyRule(kApiKeyRe, L"[REDACTED_API_KEY]");

            static const std::wregex kBearerRe(LR"(\bBearer\s+[A-Za-z0-9_\-\.=]{16,})");
            applyRule(kBearerRe, L"Bearer [REDACTED_TOKEN]");

            // 4. Connection string / key=value passwords & secrets
            static const std::wregex kKvSecretRe(LR"(\b(password|passwd|pwd|api_key|apikey|access_token|secret|client_secret)\s*([=:])\s*[^\s&;'",]+)", std::regex_constants::icase);
            {
                std::wstring res;
                size_t last = 0;
                for (auto it = std::wsregex_iterator(out.begin(), out.end(), kKvSecretRe); it != std::wsregex_iterator(); ++it)
                {
                    res.append(out, last, static_cast<size_t>(it->position()) - last);
                    res += (*it)[1].str() + (*it)[2].str() + L"[REDACTED]";
                    last = static_cast<size_t>(it->position() + it->length());
                    ++count;
                }
                if (last > 0) { res.append(out, last, std::wstring::npos); out = std::move(res); }
            }

            // 5. Credit card numbers (Luhn-verified only, avoids false positives on IDs!)
            static const std::wregex kCardRe(LR"(\b(?:\d[ \-]?){13,19}\b)");
            {
                std::wstring res;
                size_t last = 0;
                for (auto it = std::wsregex_iterator(out.begin(), out.end(), kCardRe); it != std::wsregex_iterator(); ++it)
                {
                    std::wstring digits;
                    for (wchar_t c : it->str()) if (IsDigit(c)) digits.push_back(c);
                    if (PassesLuhnCheck(digits))
                    {
                        res.append(out, last, static_cast<size_t>(it->position()) - last);
                        res += L"[REDACTED_CARD]";
                        last = static_cast<size_t>(it->position() + it->length());
                        ++count;
                    }
                }
                if (last > 0) { res.append(out, last, std::wstring::npos); out = std::move(res); }
            }

            // 6. SSNs
            static const std::wregex kSsnRe(LR"(\b\d{3}-\d{2}-\d{4}\b)");
            applyRule(kSsnRe, L"[REDACTED_SSN]");

            // 7. Email addresses
            static const std::wregex kEmailRe(LR"(\b[A-Za-z0-9._%+\-]+@[A-Za-z0-9.\-]+\.[A-Za-z]{2,}\b)");
            applyRule(kEmailRe, L"[REDACTED_EMAIL]");

            // 8. Phone numbers (US/international formats)
            static const std::wregex kPhoneRe(LR"((?:\+\d{1,3}[\s\-]?)?(?:\(\d{3}\)|\b\d{3})[\s\-\.]\d{3}[\s\-\.]\d{4}\b)");
            applyRule(kPhoneRe, L"[REDACTED_PHONE]");

            // 9. IPv4 addresses
            static const std::wregex kIpRe(LR"(\b(?:(?:25[0-5]|2[0-4]\d|1?\d\d?)\.){3}(?:25[0-5]|2[0-4]\d|1?\d\d?)\b)");
            applyRule(kIpRe, L"[REDACTED_IP]");
        }
        catch (...) {}

        if (outRedactedCount) *outRedactedCount = count;
        return out;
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
