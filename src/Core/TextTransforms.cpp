#include "pch.h"
#include "Core/TextTransforms.h"

#include <wincodec.h>
#include <shellapi.h>
#include <shlwapi.h>
#include <rpc.h>
#include <tlhelp32.h>
#include <algorithm>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <set>
#include <sstream>
#include <unordered_map>

#pragma comment(lib, "rpcrt4.lib")
#pragma comment(lib, "windowscodecs.lib")

namespace DittoFluent::Core
{
    namespace
    {
        std::string WideToUtf8(const std::wstring& w)
        {
            if (w.empty()) return {};
            int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
            if (len <= 0) return {};
            std::string out(len, '\0');
            WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
            return out;
        }

        std::wstring Utf8ToWide(const std::string& s)
        {
            if (s.empty()) return {};
            int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
            if (len <= 0) return {};
            std::wstring out(len, L'\0');
            MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), out.data(), len);
            return out;
        }

        std::wstring ToLowerW(std::wstring s)
        {
            for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
            return s;
        }

        std::wstring GenerateUuidString()
        {
            UUID uuid{};
            UuidCreate(&uuid);
            RPC_WSTR str = nullptr;
            std::wstring out;
            if (UuidToStringW(&uuid, &str) == RPC_S_OK && str)
            {
                out = reinterpret_cast<const wchar_t*>(str);
                RpcStringFreeW(&str);
            }
            return out;
        }

        void ReplaceAll(std::wstring& str, const std::wstring& from, const std::wstring& to)
        {
            if (from.empty()) return;
            size_t pos = 0;
            while ((pos = str.find(from, pos)) != std::wstring::npos)
            {
                str.replace(pos, from.size(), to);
                pos += to.size();
            }
        }

        std::vector<std::wstring> SplitWords(const std::wstring& s)
        {
            std::vector<std::wstring> words;
            std::wstring cur;
            for (size_t i = 0; i < s.size(); ++i)
            {
                wchar_t c = s[i];
                if (std::iswalnum(c))
                {
                    // Split camelCase boundary (lower followed by upper)
                    if (!cur.empty() && std::iswupper(c) && std::iswlower(cur.back()))
                    {
                        words.push_back(cur);
                        cur.clear();
                    }
                    cur.push_back(c);
                }
                else
                {
                    if (!cur.empty()) { words.push_back(cur); cur.clear(); }
                }
            }
            if (!cur.empty()) words.push_back(cur);
            return words;
        }

        std::wstring PrettyPrintJson(const std::wstring& raw)
        {
            std::wstring out;
            out.reserve(raw.size() * 2);
            int indent = 0;
            bool inString = false;
            bool escaped = false;

            auto addIndent = [&]() {
                out.push_back(L'\n');
                for (int i = 0; i < indent * 2; ++i) out.push_back(L' ');
            };

            for (size_t i = 0; i < raw.size(); ++i)
            {
                wchar_t c = raw[i];
                if (inString)
                {
                    out.push_back(c);
                    if (escaped) escaped = false;
                    else if (c == L'\\') escaped = true;
                    else if (c == L'"') inString = false;
                    continue;
                }

                if (std::iswspace(c)) continue;
                if (c == L'"')
                {
                    inString = true;
                    out.push_back(c);
                }
                else if (c == L'{' || c == L'[')
                {
                    out.push_back(c);
                    // Peek ahead for empty {} / []
                    size_t j = i + 1;
                    while (j < raw.size() && std::iswspace(raw[j])) ++j;
                    if (j < raw.size() && ((c == L'{' && raw[j] == L'}') || (c == L'[' && raw[j] == L']')))
                    {
                        out.push_back(raw[j]);
                        i = j;
                    }
                    else
                    {
                        ++indent;
                        addIndent();
                    }
                }
                else if (c == L'}' || c == L']')
                {
                    if (indent > 0) --indent;
                    addIndent();
                    out.push_back(c);
                }
                else if (c == L',')
                {
                    out.push_back(c);
                    addIndent();
                }
                else if (c == L':')
                {
                    out += L": ";
                }
                else
                {
                    out.push_back(c);
                }
            }
            return out.empty() ? raw : out;
        }

        std::wstring ResolveExeFullPath(const std::wstring& exeName)
        {
            if (exeName.empty()) return {};
            auto targetLow = ToLowerW(exeName);

            // 1. Check running processes first (fastest & exact path for open apps!)
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
            if (snap != INVALID_HANDLE_VALUE)
            {
                PROCESSENTRY32W pe{};
                pe.dwSize = sizeof(pe);
                if (Process32FirstW(snap, &pe))
                {
                    do
                    {
                        if (ToLowerW(pe.szExeFile) == targetLow)
                        {
                            HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID);
                            if (hProc)
                            {
                                wchar_t path[MAX_PATH]{};
                                DWORD sz = MAX_PATH;
                                if (QueryFullProcessImageNameW(hProc, 0, path, &sz))
                                {
                                    CloseHandle(hProc);
                                    CloseHandle(snap);
                                    return std::wstring(path, sz);
                                }
                                CloseHandle(hProc);
                            }
                        }
                    } while (Process32NextW(snap, &pe));
                }
                CloseHandle(snap);
            }

            // 2. Check HKLM / HKCU App Paths registry
            const wchar_t* roots[] = {
                L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\",
                L"SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\App Paths\\"
            };
            for (HKEY root : { HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE })
            {
                for (const wchar_t* sub : roots)
                {
                    HKEY hk = nullptr;
                    std::wstring key = std::wstring(sub) + exeName;
                    if (RegOpenKeyExW(root, key.c_str(), 0, KEY_READ, &hk) == ERROR_SUCCESS)
                    {
                        wchar_t buf[MAX_PATH * 2]{};
                        DWORD sz = sizeof(buf);
                        if (RegQueryValueExW(hk, nullptr, nullptr, nullptr, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS)
                        {
                            RegCloseKey(hk);
                            std::wstring p(buf);
                            if (!p.empty() && p.front() == L'"' && p.back() == L'"')
                                p = p.substr(1, p.size() - 2);
                            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES)
                                return p;
                        }
                        else RegCloseKey(hk);
                    }
                }
            }

            // 3. System32 fallback (notepad.exe, cmd.exe, explorer.exe, etc.)
            wchar_t sysDir[MAX_PATH]{};
            if (GetSystemDirectoryW(sysDir, MAX_PATH) > 0)
            {
                std::wstring cand = std::wstring(sysDir) + L"\\" + exeName;
                if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) return cand;
            }
            wchar_t winDir[MAX_PATH]{};
            if (GetWindowsDirectoryW(winDir, MAX_PATH) > 0)
            {
                std::wstring cand = std::wstring(winDir) + L"\\" + exeName;
                if (GetFileAttributesW(cand.c_str()) != INVALID_FILE_ATTRIBUTES) return cand;
            }
            return {};
        }

        bool EncodeHiconToPng(HICON hIcon, std::vector<uint8_t>& outPng)
        {
            if (!hIcon) return false;
            IWICImagingFactory* factory = nullptr;
            HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
            if (FAILED(hr))
                hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
            if (FAILED(hr) || !factory) return false;

            bool ok = false;
            IWICBitmap* bmp = nullptr;
            if (SUCCEEDED(factory->CreateBitmapFromHICON(hIcon, &bmp)) && bmp)
            {
                IStream* stream = nullptr;
                if (SUCCEEDED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) && stream)
                {
                    IWICBitmapEncoder* enc = nullptr;
                    if (SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc)) && enc)
                    {
                        if (SUCCEEDED(enc->Initialize(stream, WICBitmapEncoderNoCache)))
                        {
                            IWICBitmapFrameEncode* frame = nullptr;
                            if (SUCCEEDED(enc->CreateNewFrame(&frame, nullptr)) && frame)
                            {
                                if (SUCCEEDED(frame->Initialize(nullptr)) &&
                                    SUCCEEDED(frame->WriteSource(bmp, nullptr)) &&
                                    SUCCEEDED(frame->Commit()) &&
                                    SUCCEEDED(enc->Commit()))
                                {
                                    HGLOBAL hMem = nullptr;
                                    if (SUCCEEDED(GetHGlobalFromStream(stream, &hMem)) && hMem)
                                    {
                                        SIZE_T sz = GlobalSize(hMem);
                                        if (sz > 0)
                                        {
                                            void* ptr = GlobalLock(hMem);
                                            if (ptr)
                                            {
                                                outPng.resize(sz);
                                                std::memcpy(outPng.data(), ptr, sz);
                                                GlobalUnlock(hMem);
                                                ok = true;
                                            }
                                        }
                                    }
                                }
                                frame->Release();
                            }
                        }
                        enc->Release();
                    }
                    stream->Release();
                }
                bmp->Release();
            }
            factory->Release();
            return ok;
        }
    }

    bool TextTransforms::HasSnippetVariables(const std::wstring& text)
    {
        return text.find(L"{{") != std::wstring::npos && text.find(L"}}") != std::wstring::npos;
    }

    std::wstring TextTransforms::ExpandSnippetVariables(const std::wstring& input, const std::wstring& currentClipboard)
    {
        if (!HasSnippetVariables(input)) return input;

        std::wstring out = input;
        auto now = std::chrono::system_clock::now();
        std::time_t tt = std::chrono::system_clock::to_time_t(now);
        std::tm lt{};
        localtime_s(&lt, &tt);

        wchar_t dateBuf[64]{}, timeBuf[64]{}, dtBuf[96]{}, isoBuf[64]{}, yrBuf[16]{};
        wcsftime(dateBuf, 64, L"%Y-%m-%d", &lt);
        wcsftime(timeBuf, 64, L"%I:%M %p", &lt);
        wcsftime(dtBuf, 96, L"%Y-%m-%d %H:%M:%S", &lt);
        wcsftime(isoBuf, 64, L"%Y-%m-%dT%H:%M:%S", &lt);
        wcsftime(yrBuf, 16, L"%Y", &lt);

        ReplaceAll(out, L"{{date}}", dateBuf);
        ReplaceAll(out, L"{{time}}", timeBuf);
        ReplaceAll(out, L"{{datetime}}", dtBuf);
        ReplaceAll(out, L"{{iso_date}}", isoBuf);
        ReplaceAll(out, L"{{year}}", yrBuf);
        if (out.find(L"{{uuid}}") != std::wstring::npos)
            ReplaceAll(out, L"{{uuid}}", GenerateUuidString());
        if (out.find(L"{{clipboard}}") != std::wstring::npos)
            ReplaceAll(out, L"{{clipboard}}", currentClipboard);

        return out;
    }

    std::vector<std::wstring> TextTransforms::FindInteractivePrompts(const std::wstring& text)
    {
        std::vector<std::wstring> names;
        std::set<std::wstring> seen;
        size_t pos = 0;
        while ((pos = text.find(L"{{input:", pos)) != std::wstring::npos)
        {
            size_t start = pos + 8;
            size_t end = text.find(L"}}", start);
            if (end == std::wstring::npos) break;
            std::wstring label = text.substr(start, end - start);
            if (!label.empty() && label.size() <= 64 && seen.insert(label).second)
                names.push_back(label);
            pos = end + 2;
        }
        return names;
    }

    std::wstring TextTransforms::ApplyInteractivePrompts(const std::wstring& input, const std::vector<std::pair<std::wstring, std::wstring>>& values)
    {
        std::wstring out = input;
        for (const auto& [label, val] : values)
        {
            ReplaceAll(out, L"{{input:" + label + L"}}", val);
        }
        return out;
    }

    std::wstring TextTransforms::StripUrlTrackingParams(const std::wstring& rawUrl)
    {
        std::wstring url = rawUrl;
        size_t s = 0;
        while (s < url.size() && std::iswspace(url[s])) ++s;
        size_t e = url.size();
        while (e > s && std::iswspace(url[e - 1])) --e;
        url = url.substr(s, e - s);

        size_t qPos = url.find(L'?');
        if (qPos == std::wstring::npos) return url;
        size_t hashPos = url.find(L'#', qPos);
        std::wstring base = url.substr(0, qPos);
        std::wstring query = (hashPos == std::wstring::npos) ? url.substr(qPos + 1) : url.substr(qPos + 1, hashPos - qPos - 1);
        std::wstring frag = (hashPos == std::wstring::npos) ? L"" : url.substr(hashPos);

        auto isTracker = [](const std::wstring& keyLow) -> bool {
            if (keyLow.rfind(L"utm_", 0) == 0) return true;
            static const std::set<std::wstring> kBad = {
                L"fbclid", L"gclid", L"dclid", L"msclkid", L"mc_cid", L"mc_eid",
                L"igshid", L"si", L"ref", L"ref_src", L"ref_url", L"spm", L"yclid",
                L"_hsenc", L"_hsmi", L"vero_id", L"mkt_tok"
            };
            return kBad.count(keyLow) > 0;
        };

        std::wstring kept;
        std::wstringstream ss(query);
        std::wstring pair;
        while (std::getline(ss, pair, L'&'))
        {
            if (pair.empty()) continue;
            size_t eq = pair.find(L'=');
            std::wstring key = ToLowerW(eq == std::wstring::npos ? pair : pair.substr(0, eq));
            if (isTracker(key)) continue;
            if (!kept.empty()) kept.push_back(L'&');
            kept += pair;
        }
        return kept.empty() ? (base + frag) : (base + L"?" + kept + frag);
    }

    std::wstring TextTransforms::FormatMarkdownLink(const std::wstring& rawUrl)
    {
        std::wstring clean = StripUrlTrackingParams(rawUrl);
        if (clean.empty()) return {};
        std::wstring label = clean;
        auto scheme = label.find(L"://");
        if (scheme != std::wstring::npos) label = label.substr(scheme + 3);
        if (label.rfind(L"www.", 0) == 0) label = label.substr(4);
        auto slash = label.find(L'/');
        if (slash != std::wstring::npos) label = label.substr(0, slash);
        auto q = label.find(L'?');
        if (q != std::wstring::npos) label = label.substr(0, q);
        if (label.empty()) label = clean;
        return L"[" + label + L"](" + clean + L")";
    }

    std::wstring TextTransforms::FormatColorHex(uint8_t r, uint8_t g, uint8_t b)
    {
        std::wostringstream oss;
        oss << L"#" << std::uppercase << std::hex << std::setfill(L'0')
            << std::setw(2) << static_cast<int>(r)
            << std::setw(2) << static_cast<int>(g)
            << std::setw(2) << static_cast<int>(b);
        return oss.str();
    }

    std::wstring TextTransforms::FormatColorRgb(uint8_t r, uint8_t g, uint8_t b)
    {
        std::wostringstream oss;
        oss << L"rgb(" << static_cast<int>(r) << L", " << static_cast<int>(g) << L", " << static_cast<int>(b) << L")";
        return oss.str();
    }

    std::wstring TextTransforms::FormatColorHsl(uint8_t r, uint8_t g, uint8_t b)
    {
        double rf = r / 255.0, gf = g / 255.0, bf = b / 255.0;
        double mx = (std::max)({ rf, gf, bf });
        double mn = (std::min)({ rf, gf, bf });
        double d = mx - mn;
        double h = 0.0, s = 0.0, l = (mx + mn) * 0.5;
        if (d > 1e-6)
        {
            s = (l > 0.5) ? (d / (2.0 - mx - mn)) : (d / (mx + mn));
            if (mx == rf) h = (gf - bf) / d + (gf < bf ? 6.0 : 0.0);
            else if (mx == gf) h = (bf - rf) / d + 2.0;
            else h = (rf - gf) / d + 4.0;
            h *= 60.0;
        }
        std::wostringstream oss;
        oss << L"hsl(" << static_cast<int>(h + 0.5) << L", " << static_cast<int>(s * 100.0 + 0.5)
            << L"%, " << static_cast<int>(l * 100.0 + 0.5) << L"%)";
        return oss.str();
    }

    std::wstring TextTransforms::BytesToBase64DataUri(const std::vector<uint8_t>& bytes, const std::wstring& mimeType)
    {
        if (bytes.empty()) return {};
        auto b64 = Base64EncodeBytes(bytes.data(), bytes.size());
        return L"data:" + mimeType + L";base64," + Utf8ToWide(b64);
    }

    std::string TextTransforms::Base64EncodeBytes(const uint8_t* data, size_t len)
    {
        static constexpr char kTable[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
        std::string out;
        out.reserve(((len + 2) / 3) * 4);
        for (size_t i = 0; i < len; i += 3)
        {
            uint32_t v = static_cast<uint32_t>(data[i]) << 16;
            if (i + 1 < len) v |= static_cast<uint32_t>(data[i + 1]) << 8;
            if (i + 2 < len) v |= static_cast<uint32_t>(data[i + 2]);
            out.push_back(kTable[(v >> 18) & 0x3F]);
            out.push_back(kTable[(v >> 12) & 0x3F]);
            out.push_back(i + 1 < len ? kTable[(v >> 6) & 0x3F] : '=');
            out.push_back(i + 2 < len ? kTable[v & 0x3F] : '=');
        }
        return out;
    }

    std::vector<uint8_t> TextTransforms::Base64DecodeBytes(const std::string& b64)
    {
        static int rev[256];
        static bool init = false;
        if (!init)
        {
            std::fill(std::begin(rev), std::end(rev), -1);
            const char* t = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            for (int i = 0; i < 64; ++i) rev[static_cast<unsigned char>(t[i])] = i;
            init = true;
        }
        std::vector<uint8_t> out;
        out.reserve((b64.size() * 3) / 4);
        int val = 0, valb = -8;
        for (unsigned char c : b64)
        {
            if (c == '=') break;
            int d = rev[c];
            if (d == -1) continue;
            val = (val << 6) + d;
            valb += 6;
            if (valb >= 0)
            {
                out.push_back(static_cast<uint8_t>((val >> valb) & 0xFF));
                valb -= 8;
            }
        }
        return out;
    }

    std::wstring TextTransforms::ApplyTransform(const std::wstring& input, PasteTransform transform)
    {
        std::wstring s = input;
        switch (transform)
        {
        case PasteTransform::Trimmed:
        {
            auto notSpace = [](wchar_t ch) { return !std::iswspace(ch); };
            s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
            s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
            return s;
        }
        case PasteTransform::Uppercase:
            for (auto& c : s) c = static_cast<wchar_t>(std::towupper(c));
            return s;
        case PasteTransform::Lowercase:
            for (auto& c : s) c = static_cast<wchar_t>(std::towlower(c));
            return s;
        case PasteTransform::SingleLine:
        {
            std::wstring out;
            out.reserve(s.size());
            bool prevSpace = false;
            for (wchar_t c : s)
            {
                if (c == L'\r' || c == L'\n' || c == L'\t' || c == L' ')
                {
                    if (!prevSpace && !out.empty()) { out.push_back(L' '); prevSpace = true; }
                }
                else
                {
                    out.push_back(c);
                    prevSpace = false;
                }
            }
            if (!out.empty() && out.back() == L' ') out.pop_back();
            return out;
        }
        case PasteTransform::TitleCase:
        {
            bool capNext = true;
            for (auto& c : s)
            {
                if (std::iswalpha(c))
                {
                    c = static_cast<wchar_t>(capNext ? std::towupper(c) : std::towlower(c));
                    capNext = false;
                }
                else
                {
                    capNext = std::iswspace(c) || c == L'-' || c == L'_' || c == L'/' || c == L'(';
                }
            }
            return s;
        }
        case PasteTransform::CamelCase:
        {
            auto words = SplitWords(s);
            std::wstring out;
            for (size_t i = 0; i < words.size(); ++i)
            {
                std::wstring w = ToLowerW(words[i]);
                if (i > 0 && !w.empty()) w[0] = static_cast<wchar_t>(std::towupper(w[0]));
                out += w;
            }
            return out.empty() ? s : out;
        }
        case PasteTransform::SnakeCase:
        {
            auto words = SplitWords(s);
            std::wstring out;
            for (size_t i = 0; i < words.size(); ++i)
            {
                if (i > 0) out.push_back(L'_');
                out += ToLowerW(words[i]);
            }
            return out.empty() ? s : out;
        }
        case PasteTransform::UrlEncode:
        {
            auto utf8 = WideToUtf8(s);
            std::ostringstream oss;
            oss << std::uppercase << std::hex;
            for (unsigned char c : utf8)
            {
                if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                    c == '-' || c == '_' || c == '.' || c == '~')
                {
                    oss << static_cast<char>(c);
                }
                else
                {
                    oss << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(c);
                }
            }
            return Utf8ToWide(oss.str());
        }
        case PasteTransform::UrlDecode:
        {
            auto utf8 = WideToUtf8(s);
            std::string dec;
            dec.reserve(utf8.size());
            auto hex = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
                if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
                return -1;
            };
            for (size_t i = 0; i < utf8.size(); ++i)
            {
                if (utf8[i] == '%' && i + 2 < utf8.size())
                {
                    int h1 = hex(utf8[i + 1]), h2 = hex(utf8[i + 2]);
                    if (h1 >= 0 && h2 >= 0)
                    {
                        dec.push_back(static_cast<char>((h1 << 4) | h2));
                        i += 2;
                        continue;
                    }
                }
                else if (utf8[i] == '+')
                {
                    dec.push_back(' ');
                    continue;
                }
                dec.push_back(utf8[i]);
            }
            return Utf8ToWide(dec);
        }
        case PasteTransform::Base64Encode:
        {
            auto utf8 = WideToUtf8(s);
            return Utf8ToWide(Base64EncodeBytes(reinterpret_cast<const uint8_t*>(utf8.data()), utf8.size()));
        }
        case PasteTransform::Base64Decode:
        {
            auto bytes = Base64DecodeBytes(WideToUtf8(s));
            if (bytes.empty()) return s;
            return Utf8ToWide(std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        }
        case PasteTransform::PrettyJson:
            return PrettyPrintJson(s);
        case PasteTransform::SortUniqueLines:
        {
            std::wstringstream ss(s);
            std::wstring line;
            std::vector<std::wstring> lines;
            std::set<std::wstring> seen;
            while (std::getline(ss, line))
            {
                if (!line.empty() && line.back() == L'\r') line.pop_back();
                if (seen.insert(line).second) lines.push_back(line);
            }
            std::sort(lines.begin(), lines.end());
            std::wstring out;
            for (size_t i = 0; i < lines.size(); ++i)
            {
                if (i > 0) out += L"\r\n";
                out += lines[i];
            }
            return out;
        }
        case PasteTransform::StripBlankLines:
        {
            std::wstringstream ss(s);
            std::wstring line;
            std::wstring out;
            while (std::getline(ss, line))
            {
                if (!line.empty() && line.back() == L'\r') line.pop_back();
                bool blank = true;
                for (wchar_t c : line) { if (!std::iswspace(c)) { blank = false; break; } }
                if (!blank)
                {
                    if (!out.empty()) out += L"\r\n";
                    out += line;
                }
            }
            return out;
        }
        case PasteTransform::StripTrackingUrl:
            return StripUrlTrackingParams(s);
        case PasteTransform::MarkdownLink:
            return FormatMarkdownLink(s);
        default:
            return s;
        }
    }

    std::wstring TextTransforms::FriendlyAppName(const std::wstring& exeName)
    {
        if (exeName.empty()) return L"Unknown";
        static const std::unordered_map<std::wstring, std::wstring> kKnown = {
            { L"code.exe", L"Visual Studio Code" },
            { L"cursor.exe", L"Cursor" },
            { L"antigravity.exe", L"Antigravity" },
            { L"devenv.exe", L"Visual Studio" },
            { L"msedge.exe", L"Microsoft Edge" },
            { L"chrome.exe", L"Google Chrome" },
            { L"brave.exe", L"Brave Browser" },
            { L"firefox.exe", L"Firefox" },
            { L"opera.exe", L"Opera" },
            { L"arc.exe", L"Arc Browser" },
            { L"windowsterminal.exe", L"Windows Terminal" },
            { L"pwsh.exe", L"PowerShell" },
            { L"powershell.exe", L"Windows PowerShell" },
            { L"cmd.exe", L"Command Prompt" },
            { L"explorer.exe", L"File Explorer" },
            { L"notepad.exe", L"Notepad" },
            { L"notepad++.exe", L"Notepad++" },
            { L"winword.exe", L"Microsoft Word" },
            { L"excel.exe", L"Microsoft Excel" },
            { L"powerpnt.exe", L"PowerPoint" },
            { L"outlook.exe", L"Microsoft Outlook" },
            { L"olk.exe", L"Outlook" },
            { L"onenote.exe", L"OneNote" },
            { L"slack.exe", L"Slack" },
            { L"discord.exe", L"Discord" },
            { L"ms-teams.exe", L"Microsoft Teams" },
            { L"teams.exe", L"Microsoft Teams" },
            { L"telegram.exe", L"Telegram" },
            { L"whatsapp.exe", L"WhatsApp" },
            { L"notion.exe", L"Notion" },
            { L"obsidian.exe", L"Obsidian" },
            { L"figma.exe", L"Figma" },
            { L"spotify.exe", L"Spotify" },
            { L"postman.exe", L"Postman" },
            { L"rider64.exe", L"JetBrains Rider" },
            { L"idea64.exe", L"IntelliJ IDEA" },
            { L"pycharm64.exe", L"PyCharm" },
            { L"webstorm64.exe", L"WebStorm" },
            { L"dittofluent.exe", L"DittoFluent" },
            { L"ditto import", L"Classic Ditto Import" }
        };

        auto low = ToLowerW(exeName);
        if (auto it = kKnown.find(low); it != kKnown.end()) return it->second;

        // Strip trailing .exe and capitalize first character
        std::wstring clean = exeName;
        if (clean.size() > 4 && ToLowerW(clean.substr(clean.size() - 4)) == L".exe")
            clean.resize(clean.size() - 4);
        if (!clean.empty())
            clean[0] = static_cast<wchar_t>(std::towupper(clean[0]));
        return clean;
    }

    namespace
    {
        std::mutex g_appIconCacheMtx;
        std::unordered_map<std::wstring, std::vector<uint8_t>> g_appIconCache;
    }

    bool TextTransforms::GetAppIconPng(const std::wstring& exeName, std::vector<uint8_t>& outPng)
    {
        if (exeName.empty() || exeName == L"Unknown" || exeName == L"Ditto Import") return false;
        auto key = ToLowerW(exeName);

        {
            std::lock_guard lock(g_appIconCacheMtx);
            if (auto it = g_appIconCache.find(key); it != g_appIconCache.end())
            {
                outPng = it->second;
                return !outPng.empty();
            }
        }

        std::vector<uint8_t> png;
        auto fullPath = ResolveExeFullPath(exeName);
        if (!fullPath.empty())
        {
            SHFILEINFOW sfi{};
            if (SHGetFileInfoW(fullPath.c_str(), 0, &sfi, sizeof(sfi), SHGFI_ICON | SHGFI_SMALLICON) && sfi.hIcon)
            {
                EncodeHiconToPng(sfi.hIcon, png);
                DestroyIcon(sfi.hIcon);
            }
        }

        {
            std::lock_guard lock(g_appIconCacheMtx);
            if (g_appIconCache.size() > 48) g_appIconCache.clear();
            g_appIconCache[key] = png;
        }
        outPng = std::move(png);
        return !outPng.empty();
    }

    void TextTransforms::ClearAppIconCache()
    {
        std::lock_guard lock(g_appIconCacheMtx);
        g_appIconCache.clear();
    }

    std::wstring TextTransforms::WriteTempImageFile(const std::vector<uint8_t>& pngBytes, int64_t clipId)
    {
        if (pngBytes.empty()) return {};
        wchar_t tmp[MAX_PATH]{};
        if (GetTempPathW(MAX_PATH, tmp) == 0) return {};
        std::wstring dir = std::wstring(tmp) + L"DittoFluent_ClipFiles";
        CreateDirectoryW(dir.c_str(), nullptr);
        std::wstring filePath = dir + L"\\clip_" + std::to_wstring(clipId) + L".png";
        std::ofstream out(filePath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return {};
        out.write(reinterpret_cast<const char*>(pngBytes.data()), static_cast<std::streamsize>(pngBytes.size()));
        out.close();
        return filePath;
    }

    void TextTransforms::CleanupTempImageFiles()
    {
        wchar_t tmp[MAX_PATH]{};
        if (GetTempPathW(MAX_PATH, tmp) == 0) return;
        std::wstring dir = std::wstring(tmp) + L"DittoFluent_ClipFiles";
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW((dir + L"\\clip_*.png").c_str(), &fd);
        if (hFind == INVALID_HANDLE_VALUE) return;
        do
        {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
}
