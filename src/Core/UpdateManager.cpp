#include "pch.h"
#include "Core/UpdateManager.h"
#include "Core/SettingsManager.h"
#include "Core/StringUtils.h"

#include <winhttp.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <iomanip>
#include <sstream>

#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "bcrypt.lib")

namespace DittoFluent::Core
{
    namespace
    {
        struct ParsedUrl
        {
            std::wstring host;
            std::wstring path;
            INTERNET_PORT port = INTERNET_DEFAULT_HTTPS_PORT;
            bool isHttps = true;
            bool valid = false;
        };

        ParsedUrl ParseUrl(const std::wstring& url)
        {
            ParsedUrl out;
            URL_COMPONENTS uc{};
            uc.dwStructSize = sizeof(uc);
            wchar_t hostBuf[256]{};
            wchar_t pathBuf[2048]{};
            uc.lpszHostName = hostBuf;
            uc.dwHostNameLength = 256;
            uc.lpszUrlPath = pathBuf;
            uc.dwUrlPathLength = 2048;

            if (WinHttpCrackUrl(url.c_str(), static_cast<DWORD>(url.size()), 0, &uc))
            {
                out.host.assign(uc.lpszHostName, uc.dwHostNameLength);
                out.path.assign(uc.lpszUrlPath, uc.dwUrlPathLength);
                if (uc.dwExtraInfoLength > 0 && uc.lpszExtraInfo)
                    out.path.append(uc.lpszExtraInfo, uc.dwExtraInfoLength);
                out.port = uc.nPort;
                out.isHttps = (uc.nScheme == INTERNET_SCHEME_HTTPS);
                out.valid = !out.host.empty();
            }
            return out;
        }

        // Minimal, rock-solid JSON string extractor for GitHub Releases API responses
        std::string ExtractJsonString(const std::string& json, const std::string& key, size_t startPos = 0, size_t* outEndPos = nullptr)
        {
            std::string pattern = "\"" + key + "\"";
            size_t pos = json.find(pattern, startPos);
            if (pos == std::string::npos) return {};
            pos = json.find(':', pos + pattern.size());
            if (pos == std::string::npos) return {};
            ++pos;
            while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) ++pos;
            if (pos >= json.size() || json[pos] != '"') return {};
            ++pos;

            std::string val;
            while (pos < json.size())
            {
                char c = json[pos++];
                if (c == '"') break;
                if (c == '\\' && pos < json.size())
                {
                    char esc = json[pos++];
                    switch (esc)
                    {
                    case 'n': val.push_back('\n'); break;
                    case 'r': val.push_back('\r'); break;
                    case 't': val.push_back('\t'); break;
                    case '"': val.push_back('"'); break;
                    case '\\': val.push_back('\\'); break;
                    case '/': val.push_back('/'); break;
                    default: val.push_back(esc); break;
                    }
                }
                else
                {
                    val.push_back(c);
                }
            }
            if (outEndPos) *outEndPos = pos;
            return val;
        }

        int64_t ExtractJsonInt(const std::string& json, const std::string& key, size_t startPos = 0)
        {
            std::string pattern = "\"" + key + "\"";
            size_t pos = json.find(pattern, startPos);
            if (pos == std::string::npos) return 0;
            pos = json.find(':', pos + pattern.size());
            if (pos == std::string::npos) return 0;
            ++pos;
            while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t')) ++pos;
            size_t end = pos;
            while (end < json.size() && (json[end] >= '0' && json[end] <= '9')) ++end;
            if (end == pos) return 0;
            try { return std::stoll(json.substr(pos, end - pos)); } catch (...) { return 0; }
        }

        std::wstring NormalizeVersion(std::wstring v)
        {
            if (!v.empty() && (v[0] == L'v' || v[0] == L'V')) v.erase(v.begin());
            auto dash = v.find(L'-');
            if (dash != std::wstring::npos) v = v.substr(0, dash);
            return v;
        }
    }

    UpdateManager::UpdateManager(const std::wstring& dataDir)
        : m_updatesDir(dataDir + L"\\Updates")
    {
        CreateDirectoryW(m_updatesDir.c_str(), nullptr);
        LoadPersistedDownloadState();
    }

    UpdateManager::~UpdateManager()
    {
        m_shuttingDown.store(true);
        StopWorkers(false);
        std::lock_guard lock(m_checkThreadMutex);
        if (m_checkThread.joinable()) m_checkThread.join();
    }

    std::wstring UpdateManager::EscapePowerShellSingleQuoted(const std::wstring& s)
    {
        std::wstring out;
        out.reserve(s.size() + 8);
        for (wchar_t c : s)
        {
            out.push_back(c);
            if (c == L'\'') out.push_back(L'\'');
        }
        return out;
    }

    std::wstring UpdateManager::ComputeFileSha256(const std::wstring& filePath)
    {
        std::ifstream in(filePath, std::ios::binary);
        if (!in.is_open()) return {};

        BCRYPT_ALG_HANDLE hAlg = nullptr;
        BCRYPT_HASH_HANDLE hHash = nullptr;
        DWORD hashObjSize = 0, hashLen = 0, cbData = 0;

        if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) != 0)
            return {};
        if (BCryptGetProperty(hAlg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hashObjSize), sizeof(DWORD), &cbData, 0) != 0 ||
            BCryptGetProperty(hAlg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&hashLen), sizeof(DWORD), &cbData, 0) != 0)
        {
            BCryptCloseAlgorithmProvider(hAlg, 0);
            return {};
        }

        std::vector<UCHAR> hashObj(hashObjSize);
        std::vector<UCHAR> hashVal(hashLen);
        std::wstring hexOut;

        if (BCryptCreateHash(hAlg, &hHash, hashObj.data(), hashObjSize, nullptr, 0, 0) == 0)
        {
            std::vector<char> buf(65536);
            while (in.good())
            {
                in.read(buf.data(), static_cast<std::streamsize>(buf.size()));
                std::streamsize n = in.gcount();
                if (n > 0)
                    BCryptHashData(hHash, reinterpret_cast<PUCHAR>(buf.data()), static_cast<ULONG>(n), 0);
            }
            if (BCryptFinishHash(hHash, hashVal.data(), hashLen, 0) == 0)
            {
                std::wostringstream oss;
                oss << std::uppercase << std::hex;
                for (UCHAR b : hashVal)
                    oss << std::setw(2) << std::setfill(L'0') << static_cast<int>(b);
                hexOut = oss.str();
            }
            BCryptDestroyHash(hHash);
        }
        BCryptCloseAlgorithmProvider(hAlg, 0);
        return hexOut;
    }

    std::wstring UpdateManager::ExtractSha256FromText(const std::wstring& text)
    {
        if (text.empty()) return {};
        // Look for any contiguous 64-char hex string (especially near "sha256" / "sha-256")
        std::wstring low = text;
        for (auto& c : low) c = static_cast<wchar_t>(std::towlower(c));

        auto scanFrom = [&](size_t start) -> std::wstring {
            for (size_t i = start; i + 64 <= text.size(); ++i)
            {
                bool allHex = true;
                for (size_t k = 0; k < 64; ++k)
                {
                    wchar_t ch = low[i + k];
                    if (!((ch >= L'0' && ch <= L'9') || (ch >= L'a' && ch <= L'f')))
                    {
                        allHex = false;
                        i += k;
                        break;
                    }
                }
                if (allHex)
                {
                    bool leftBound = (i == 0 || !std::iswalnum(low[i - 1]));
                    bool rightBound = (i + 64 == text.size() || !std::iswalnum(low[i + 64]));
                    if (leftBound && rightBound)
                    {
                        std::wstring h = text.substr(i, 64);
                        for (auto& c : h) c = static_cast<wchar_t>(std::towupper(c));
                        return h;
                    }
                }
            }
            return {};
        };

        size_t hint = low.find(L"sha-256");
        if (hint == std::wstring::npos) hint = low.find(L"sha256");
        if (hint != std::wstring::npos)
        {
            auto found = scanFrom(hint);
            if (!found.empty()) return found;
        }
        return scanFrom(0);
    }

    void UpdateManager::SaveDownloadState()
    {
        std::lock_guard lock(m_mutex);
        if (m_segments.empty() || m_partPath.empty()) return;
        std::wstring statePath = m_updatesDir + L"\\download.state";
        std::ofstream out(statePath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return;
        out << "url=" << WideToUtf8(m_lastInfo.assetDownloadUrl) << "\n"
            << "version=" << WideToUtf8(m_lastInfo.latestVersion) << "\n"
            << "title=" << WideToUtf8(m_lastInfo.releaseTitle) << "\n"
            << "asset=" << WideToUtf8(m_lastInfo.assetName) << "\n"
            << "sha256=" << WideToUtf8(m_lastInfo.expectedSha256) << "\n"
            << "part=" << WideToUtf8(m_partPath) << "\n"
            << "final=" << WideToUtf8(m_finalZipPath) << "\n"
            << "total=" << m_progress.totalBytes << "\n"
            << "range=" << (m_supportsRange ? 1 : 0) << "\n";
        for (const auto& s : m_segments)
            out << "seg=" << s.start << ":" << s.end << ":" << s.current << "\n";
    }

    void UpdateManager::ClearDownloadState()
    {
        std::wstring statePath = m_updatesDir + L"\\download.state";
        DeleteFileW(statePath.c_str());
    }

    void UpdateManager::LoadPersistedDownloadState()
    {
        std::wstring statePath = m_updatesDir + L"\\download.state";
        std::ifstream in(statePath, std::ios::binary);
        if (!in.is_open()) return;

        UpdateReleaseInfo info;
        std::wstring partPath, finalPath;
        int64_t totalBytes = 0;
        bool supportsRange = false;
        std::vector<Segment> segs;

        std::string line;
        while (std::getline(in, line))
        {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string k = line.substr(0, eq);
            std::string v = line.substr(eq + 1);
            if (k == "url") info.assetDownloadUrl = Utf8ToWide(v);
            else if (k == "version") info.latestVersion = Utf8ToWide(v);
            else if (k == "title") info.releaseTitle = Utf8ToWide(v);
            else if (k == "asset") info.assetName = Utf8ToWide(v);
            else if (k == "sha256") info.expectedSha256 = Utf8ToWide(v);
            else if (k == "part") partPath = Utf8ToWide(v);
            else if (k == "final") finalPath = Utf8ToWide(v);
            else if (k == "total") { try { totalBytes = std::stoll(v); } catch (...) {} }
            else if (k == "range") supportsRange = (v == "1");
            else if (k == "seg")
            {
                auto p1 = v.find(':');
                auto p2 = (p1 != std::string::npos) ? v.find(':', p1 + 1) : std::string::npos;
                if (p1 != std::string::npos && p2 != std::string::npos)
                {
                    try {
                        Segment s;
                        s.start = std::stoll(v.substr(0, p1));
                        s.end = std::stoll(v.substr(p1 + 1, p2 - p1 - 1));
                        s.current = std::stoll(v.substr(p2 + 1));
                        segs.push_back(s);
                    } catch (...) {}
                }
            }
        }

        if (partPath.empty() || segs.empty() || GetFileAttributesW(partPath.c_str()) == INVALID_FILE_ATTRIBUTES)
        {
            ClearDownloadState();
            return;
        }

        // Only restore if this update is still newer than currently running version
        if (!info.latestVersion.empty() && CompareSemVer(info.latestVersion, kAppVersion) <= 0)
        {
            DeleteFileW(partPath.c_str());
            ClearDownloadState();
            return;
        }

        int64_t downloaded = 0;
        for (const auto& s : segs)
            downloaded += std::max<int64_t>(0, s.current - s.start);

        info.checkSucceeded = true;
        info.updateAvailable = true;
        info.assetSizeBytes = totalBytes;

        std::lock_guard lock(m_mutex);
        m_lastInfo = info;
        m_activeUrl = info.assetDownloadUrl;
        m_partPath = partPath;
        m_finalZipPath = finalPath;
        m_supportsRange = supportsRange;
        m_segments = std::move(segs);
        m_downloadedAtomic.store(downloaded);
        m_progress.state = UpdateDownloadState::Paused;
        m_progress.downloadedBytes = downloaded;
        m_progress.totalBytes = totalBytes;
        m_progress.statusText = L"Paused download restored — click Resume to continue";
    }

    int UpdateManager::CompareSemVer(const std::wstring& aRaw, const std::wstring& bRaw)
    {
        auto parse = [](const std::wstring& raw) -> std::array<int, 3> {
            std::array<int, 3> parts{ 0, 0, 0 };
            std::wstringstream ss(NormalizeVersion(raw));
            std::wstring tok;
            int idx = 0;
            while (std::getline(ss, tok, L'.') && idx < 3)
            {
                try { parts[idx++] = std::stoi(tok); } catch (...) { parts[idx++] = 0; }
            }
            return parts;
        };
        auto va = parse(aRaw);
        auto vb = parse(bRaw);
        for (int i = 0; i < 3; ++i)
        {
            if (va[i] != vb[i]) return va[i] < vb[i] ? -1 : 1;
        }
        return 0;
    }

    bool UpdateManager::IsUpdateDue(UpdateCheckFrequency freq, int64_t lastCheckEpoch) const
    {
        int64_t interval = SettingsManager::UpdateIntervalSeconds(freq);
        if (interval <= 0) return false; // ManualOnly
        using namespace std::chrono;
        int64_t now = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
        return (now - lastCheckEpoch) >= interval;
    }

    bool UpdateManager::IsDirectoryWritable(const std::wstring& dir)
    {
        std::wstring probe = dir + L"\\.dittofluent_write_test";
        HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
            FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
        if (h == INVALID_HANDLE_VALUE) return false;
        CloseHandle(h);
        return true;
    }

    UpdateReleaseInfo UpdateManager::CheckForUpdatesSync()
    {
        UpdateReleaseInfo info;
        EmitProgress(UpdateDownloadState::Checking, L"Checking GitHub for updates…");

        HINTERNET hSession = WinHttpOpen(L"DittoFluent-Updater/1.1",
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession)
        {
            info.errorMessage = L"Unable to initialize WinHTTP session.";
            EmitProgress(UpdateDownloadState::Error, info.errorMessage);
            return info;
        }

        WinHttpSetTimeouts(hSession, 8000, 10000, 10000, 15000);
        HINTERNET hConnect = WinHttpConnect(hSession, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
        std::wstring apiPath = std::wstring(L"/repos/") + kAppRepoOwner + L"/" + kAppRepoName + L"/releases/latest";
        HINTERNET hReq = hConnect
            ? WinHttpOpenRequest(hConnect, L"GET", apiPath.c_str(), nullptr, WINHTTP_NO_REFERER,
                WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
            : nullptr;

        std::string body;
        DWORD statusCode = 0;

        if (hReq)
        {
            const wchar_t* hdrs = L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n";
            if (WinHttpSendRequest(hReq, hdrs, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hReq, nullptr))
            {
                DWORD sz = sizeof(statusCode);
                WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                    WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &sz, WINHTTP_NO_HEADER_INDEX);

                DWORD avail = 0;
                while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0)
                {
                    size_t oldSz = body.size();
                    body.resize(oldSz + avail);
                    DWORD read = 0;
                    if (!WinHttpReadData(hReq, body.data() + oldSz, avail, &read) || read == 0)
                    {
                        body.resize(oldSz);
                        break;
                    }
                    body.resize(oldSz + read);
                    if (body.size() > 512 * 1024) break;
                }
            }
        }

        if (hReq) WinHttpCloseHandle(hReq);
        if (hConnect) WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);

        if (statusCode != 200 || body.empty())
        {
            info.errorMessage = statusCode == 403
                ? L"GitHub API rate limit reached. Try again later."
                : (L"Could not reach GitHub Releases (HTTP " + std::to_wstring(statusCode) + L").");
            {
                std::lock_guard lock(m_mutex);
                m_lastInfo = info;
            }
            EmitProgress(UpdateDownloadState::Error, info.errorMessage);
            return info;
        }

        info.checkSucceeded = true;
        info.tagName = Utf8ToWide(ExtractJsonString(body, "tag_name"));
        info.latestVersion = NormalizeVersion(info.tagName);
        info.releaseTitle = Utf8ToWide(ExtractJsonString(body, "name"));
        info.releaseNotes = Utf8ToWide(ExtractJsonString(body, "body"));
        info.releasePageUrl = Utf8ToWide(ExtractJsonString(body, "html_url"));
        info.expectedSha256 = ExtractSha256FromText(info.releaseNotes);

        // Prefer Windows Installer (.exe) asset inside "assets", falling back to portable .zip
        size_t assetsPos = body.find("\"assets\"");
        if (assetsPos != std::string::npos)
        {
            std::wstring exeUrl, exeName, zipUrl, zipName;
            int64_t exeSize = 0, zipSize = 0;

            size_t cur = assetsPos;
            while (cur < body.size())
            {
                size_t nextPos = cur;
                std::string dlUrl = ExtractJsonString(body, "browser_download_url", cur, &nextPos);
                if (dlUrl.empty()) break;

                std::string lowUrl = dlUrl;
                for (auto& ch : lowUrl) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                size_t lookBack = (cur > 600) ? (cur - 600) : assetsPos;
                int64_t sz = ExtractJsonInt(body, "size", lookBack);

                if (lowUrl.size() >= 4 && lowUrl.substr(lowUrl.size() - 4) == ".exe" && exeUrl.empty())
                {
                    exeUrl = Utf8ToWide(dlUrl);
                    auto slash = exeUrl.find_last_of(L'/');
                    exeName = (slash != std::wstring::npos) ? exeUrl.substr(slash + 1) : L"DittoFluent-Setup.exe";
                    exeSize = sz;
                }
                else if (lowUrl.size() >= 4 && lowUrl.substr(lowUrl.size() - 4) == ".zip" && zipUrl.empty())
                {
                    zipUrl = Utf8ToWide(dlUrl);
                    auto slash = zipUrl.find_last_of(L'/');
                    zipName = (slash != std::wstring::npos) ? zipUrl.substr(slash + 1) : L"DittoFluent-update.zip";
                    zipSize = sz;
                }
                cur = nextPos;
            }

            if (!exeUrl.empty())
            {
                info.assetDownloadUrl = std::move(exeUrl);
                info.assetName = std::move(exeName);
                info.assetSizeBytes = exeSize;
            }
            else if (!zipUrl.empty())
            {
                info.assetDownloadUrl = std::move(zipUrl);
                info.assetName = std::move(zipName);
                info.assetSizeBytes = zipSize;
            }
        }

        info.updateAvailable = !info.latestVersion.empty() && (CompareSemVer(info.latestVersion, kAppVersion) > 0);

        {
            std::lock_guard lock(m_mutex);
            m_lastInfo = info;
        }

        if (info.updateAvailable)
        {
            EmitProgress(UpdateDownloadState::UpdateAvailable,
                L"Update available: v" + info.latestVersion + L" (you have v" + kAppVersion + L")");
        }
        else
        {
            EmitProgress(UpdateDownloadState::UpToDate,
                L"You're up to date (v" + std::wstring(kAppVersion) + L")");
        }
        return info;
    }

    void UpdateManager::CheckForUpdatesAsync(std::function<void(UpdateReleaseInfo)> onComplete)
    {
        if (m_shuttingDown.load()) return;
        std::lock_guard lock(m_checkThreadMutex);
        if (m_checkThread.joinable()) m_checkThread.join();
        m_checkThread = std::thread([this, cb = std::move(onComplete)]() {
            if (m_shuttingDown.load()) return;
            auto info = CheckForUpdatesSync();
            if (!m_shuttingDown.load() && cb) cb(info);
        });
    }

    bool UpdateManager::ProbeDownloadUrl(const std::wstring& url, int64_t& outTotalBytes, bool& outSupportsRange, std::wstring& outFinalUrl)
    {
        outTotalBytes = 0;
        outSupportsRange = false;
        outFinalUrl = url;

        auto parsed = ParseUrl(url);
        if (!parsed.valid) return false;

        HINTERNET hSession = WinHttpOpen(L"DittoFluent-Updater/1.1",
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) return false;

        WinHttpSetTimeouts(hSession, 8000, 10000, 10000, 15000);
        DWORD redirPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redirPolicy, sizeof(redirPolicy));

        HINTERNET hConnect = WinHttpConnect(hSession, parsed.host.c_str(), parsed.port, 0);
        HINTERNET hReq = hConnect
            ? WinHttpOpenRequest(hConnect, L"GET", parsed.path.c_str(), nullptr, WINHTTP_NO_REFERER,
                WINHTTP_DEFAULT_ACCEPT_TYPES, parsed.isHttps ? WINHTTP_FLAG_SECURE : 0)
            : nullptr;

        bool ok = false;
        if (hReq)
        {
            const wchar_t* rangeHdr = L"Range: bytes=0-0\r\n";
            if (WinHttpSendRequest(hReq, rangeHdr, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hReq, nullptr))
            {
                DWORD status = 0;
                DWORD sz = sizeof(status);
                WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                    WINHTTP_HEADER_NAME_BY_INDEX, &status, &sz, WINHTTP_NO_HEADER_INDEX);

                // Grab final redirected CDN URL so all 8 segments hit CDN directly without 8x redirects!
                wchar_t urlBuf[2048]{};
                DWORD urlLen = sizeof(urlBuf);
                if (WinHttpQueryOption(hReq, WINHTTP_OPTION_URL, urlBuf, &urlLen) && urlLen > 0)
                {
                    outFinalUrl = urlBuf;
                }

                if (status == 206)
                {
                    outSupportsRange = true;
                    wchar_t crBuf[256]{};
                    DWORD crLen = sizeof(crBuf);
                    if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_RANGE, WINHTTP_HEADER_NAME_BY_INDEX, crBuf, &crLen, WINHTTP_NO_HEADER_INDEX))
                    {
                        std::wstring cr(crBuf);
                        auto slash = cr.find(L'/');
                        if (slash != std::wstring::npos)
                        {
                            try { outTotalBytes = std::stoll(cr.substr(slash + 1)); } catch (...) {}
                        }
                    }
                    ok = (outTotalBytes > 0);
                }
                else if (status == 200)
                {
                    outSupportsRange = false;
                    wchar_t clBuf[64]{};
                    DWORD clLen = sizeof(clBuf);
                    if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, clBuf, &clLen, WINHTTP_NO_HEADER_INDEX))
                    {
                        try { outTotalBytes = std::stoll(clBuf); } catch (...) {}
                    }
                    ok = true;
                }
            }
        }

        if (hReq) WinHttpCloseHandle(hReq);
        if (hConnect) WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);
        return ok;
    }

    bool UpdateManager::StartDownload(const UpdateReleaseInfo& info, int segmentCount)
    {
        if (info.assetDownloadUrl.empty()) return false;
        StopWorkers(true);

        {
            std::lock_guard lock(m_mutex);
            m_lastInfo = info;
            m_activeUrl = info.assetDownloadUrl;
            m_requestedSegments = std::clamp(segmentCount, 1, 16);
            std::wstring fname = info.assetName.empty() ? L"DittoFluent-update.zip" : info.assetName;
            m_finalZipPath = m_updatesDir + L"\\" + fname;
            m_partPath = m_finalZipPath + L".part";
            m_segments.clear();
            m_progress = {};
            m_progress.state = UpdateDownloadState::Downloading;
            m_progress.totalBytes = info.assetSizeBytes;
        }

        m_pauseRequested.store(false);
        m_cancelRequested.store(false);
        m_downloadedAtomic.store(0);
        SpawnDownloadCoordinator(false);
        return true;
    }

    void UpdateManager::PauseDownload()
    {
        m_pauseRequested.store(true);
        {
            std::lock_guard lock(m_handlesMutex);
            for (void* h : m_activeHandles)
            {
                if (h) WinHttpCloseHandle(static_cast<HINTERNET>(h));
            }
            m_activeHandles.clear();
        }
        if (m_coordinatorThread.joinable()) m_coordinatorThread.join();

        SaveDownloadState();

        std::lock_guard lock(m_mutex);
        if (m_progress.state == UpdateDownloadState::Downloading || m_progress.state == UpdateDownloadState::Paused)
        {
            m_progress.state = UpdateDownloadState::Paused;
            m_progress.speedBytesPerSec = 0.0;
            m_progress.activeSegments = 0;
            m_progress.statusText = L"Download paused — click Resume to continue seamlessly";
            auto snap = m_progress;
            if (onProgressChanged) onProgressChanged(snap);
        }
    }

    bool UpdateManager::ResumeDownload()
    {
        {
            std::lock_guard lock(m_mutex);
            if ((m_progress.state != UpdateDownloadState::Paused && m_progress.state != UpdateDownloadState::Error) || m_segments.empty())
                return false;
            m_progress.state = UpdateDownloadState::Downloading;
            m_progress.statusText = L"Resuming multi-segment download…";
        }
        if (m_coordinatorThread.joinable()) m_coordinatorThread.join();
        m_pauseRequested.store(false);
        m_cancelRequested.store(false);
        EmitProgress(UpdateDownloadState::Downloading, L"Resuming multi-segment download…");
        SpawnDownloadCoordinator(true);
        return true;
    }

    void UpdateManager::CancelDownload()
    {
        StopWorkers(true);
        EmitProgress(UpdateDownloadState::Cancelled, L"Download cancelled");
    }

    void UpdateManager::StopWorkers(bool deletePartialFile)
    {
        m_cancelRequested.store(true);
        m_pauseRequested.store(false);
        {
            std::lock_guard lock(m_handlesMutex);
            for (void* h : m_activeHandles)
            {
                if (h) WinHttpCloseHandle(static_cast<HINTERNET>(h));
            }
            m_activeHandles.clear();
        }
        if (m_coordinatorThread.joinable()) m_coordinatorThread.join();

        if (deletePartialFile)
        {
            ClearDownloadState();
            std::lock_guard lock(m_mutex);
            if (!m_partPath.empty()) DeleteFileW(m_partPath.c_str());
            m_segments.clear();
            m_downloadedAtomic.store(0);
        }
    }

    bool UpdateManager::DownloadSegmentRange(size_t segIndex, const std::wstring& url)
    {
        int64_t curPos = 0, endPos = 0;
        bool useRange = false;
        std::wstring partPath;
        {
            std::lock_guard lock(m_mutex);
            if (segIndex >= m_segments.size()) return false;
            curPos = m_segments[segIndex].current;
            endPos = m_segments[segIndex].end;
            useRange = m_supportsRange;
            partPath = m_partPath;
        }

        if (useRange && curPos > endPos) return true; // Segment already finished before pause!

        auto parsed = ParseUrl(url);
        if (!parsed.valid) return false;

        HINTERNET hSession = WinHttpOpen(L"DittoFluent-Updater/1.1",
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) return false;

        WinHttpSetTimeouts(hSession, 10000, 15000, 15000, 30000);
        DWORD maxConns = 32;
        WinHttpSetOption(hSession, WINHTTP_OPTION_MAX_CONNS_PER_SERVER, &maxConns, sizeof(maxConns));
        DWORD redirPolicy = WINHTTP_OPTION_REDIRECT_POLICY_ALWAYS;
        WinHttpSetOption(hSession, WINHTTP_OPTION_REDIRECT_POLICY, &redirPolicy, sizeof(redirPolicy));

        HINTERNET hConnect = WinHttpConnect(hSession, parsed.host.c_str(), parsed.port, 0);
        HINTERNET hReq = hConnect
            ? WinHttpOpenRequest(hConnect, L"GET", parsed.path.c_str(), nullptr, WINHTTP_NO_REFERER,
                WINHTTP_DEFAULT_ACCEPT_TYPES, parsed.isHttps ? WINHTTP_FLAG_SECURE : 0)
            : nullptr;

        if (!hReq)
        {
            if (hConnect) WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
            return false;
        }

        {
            std::lock_guard lock(m_handlesMutex);
            m_activeHandles.push_back(hReq);
        }

        auto cleanup = [&]() {
            bool needClose = false;
            {
                std::lock_guard lock(m_handlesMutex);
                auto it = std::find(m_activeHandles.begin(), m_activeHandles.end(), hReq);
                if (it != m_activeHandles.end())
                {
                    m_activeHandles.erase(it);
                    needClose = true;
                }
            }
            if (needClose) WinHttpCloseHandle(hReq);
            if (hConnect) WinHttpCloseHandle(hConnect);
            WinHttpCloseHandle(hSession);
        };

        std::wstring headers;
        if (useRange)
        {
            headers = L"Range: bytes=" + std::to_wstring(curPos) + L"-" + std::to_wstring(endPos) + L"\r\n";
        }

        bool sent = WinHttpSendRequest(hReq,
            headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(),
            headers.empty() ? 0 : static_cast<DWORD>(-1),
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
            WinHttpReceiveResponse(hReq, nullptr);

        if (!sent || m_pauseRequested.load() || m_cancelRequested.load())
        {
            cleanup();
            return false;
        }

        // Verify HTTP 206 (or 200 for non-range) before writing bytes so error pages never corrupt .part
        DWORD httpStatus = 0;
        DWORD stSz = sizeof(httpStatus);
        if (WinHttpQueryHeaders(hReq, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &httpStatus, &stSz, WINHTTP_NO_HEADER_INDEX))
        {
            if (useRange && httpStatus != 206)
            {
                cleanup();
                return false;
            }
            if (!useRange && httpStatus != 200)
            {
                cleanup();
                return false;
            }
        }

        HANDLE hFile = CreateFileW(partPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (hFile == INVALID_HANDLE_VALUE)
        {
            cleanup();
            return false;
        }

        LARGE_INTEGER li{};
        li.QuadPart = curPos;
        SetFilePointerEx(hFile, li, nullptr, FILE_BEGIN);

        std::vector<uint8_t> buf(65536); // 64 KB fast streaming buffer per segment
        bool segmentOk = true;
        while (!m_pauseRequested.load() && !m_cancelRequested.load())
        {
            DWORD bytesRead = 0;
            if (!WinHttpReadData(hReq, buf.data(), static_cast<DWORD>(buf.size()), &bytesRead))
            {
                if (!m_pauseRequested.load() && !m_cancelRequested.load()) segmentOk = false;
                break;
            }
            if (bytesRead == 0) break;

            DWORD toWrite = bytesRead;
            if (useRange && curPos + toWrite - 1 > endPos)
                toWrite = static_cast<DWORD>(endPos - curPos + 1);

            DWORD written = 0;
            if (!WriteFile(hFile, buf.data(), toWrite, &written, nullptr) || written != toWrite)
            {
                segmentOk = false;
                break;
            }

            curPos += written;
            m_downloadedAtomic.fetch_add(written, std::memory_order_relaxed);
            {
                std::lock_guard lock(m_mutex);
                m_segments[segIndex].current = curPos;
            }

            if (useRange && curPos > endPos) break;
        }

        CloseHandle(hFile);
        cleanup();

        if (m_pauseRequested.load() || m_cancelRequested.load()) return false;
        return segmentOk && (!useRange || curPos > endPos);
    }

    void UpdateManager::SpawnDownloadCoordinator(bool isResume)
    {
        m_coordinatorThread = std::thread([this, isResume]() {
            std::wstring url, partPath, finalPath;
            int segCount = 8;
            {
                std::lock_guard lock(m_mutex);
                url = m_activeUrl;
                partPath = m_partPath;
                finalPath = m_finalZipPath;
                segCount = m_requestedSegments;
            }

            int64_t totalBytes = 0;
            if (!isResume)
            {
                EmitProgress(UpdateDownloadState::Downloading, L"Connecting & probing multi-segment streams…");
                bool supportsRange = false;
                std::wstring finalCdnUrl;
                if (!ProbeDownloadUrl(url, totalBytes, supportsRange, finalCdnUrl))
                {
                    EmitProgress(UpdateDownloadState::Error, L"Failed to connect to update download server.");
                    return;
                }

                if (!supportsRange || totalBytes < 1024 * 1024) segCount = 1;

                // Pre-allocate .part file on disk so parallel segments write lock-free!
                HANDLE hInit = CreateFileW(partPath.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (hInit == INVALID_HANDLE_VALUE)
                {
                    EmitProgress(UpdateDownloadState::Error, L"Unable to create update download file.");
                    return;
                }
                if (totalBytes > 0)
                {
                    LARGE_INTEGER szLi{};
                    szLi.QuadPart = totalBytes;
                    SetFilePointerEx(hInit, szLi, nullptr, FILE_BEGIN);
                    SetEndOfFile(hInit);
                }
                CloseHandle(hInit);

                std::lock_guard lock(m_mutex);
                m_activeUrl = finalCdnUrl.empty() ? url : finalCdnUrl;
                url = m_activeUrl;
                m_supportsRange = supportsRange;
                m_progress.totalBytes = totalBytes;
                m_segments.clear();

                if (segCount == 1)
                {
                    m_segments.push_back({ 0, totalBytes > 0 ? totalBytes - 1 : 0, 0 });
                }
                else
                {
                    int64_t chunk = totalBytes / segCount;
                    for (int i = 0; i < segCount; ++i)
                    {
                        int64_t s = i * chunk;
                        int64_t e = (i == segCount - 1) ? (totalBytes - 1) : ((i + 1) * chunk - 1);
                        m_segments.push_back({ s, e, s });
                    }
                }
            }
            else
            {
                std::wstring origUrl;
                {
                    std::lock_guard lock(m_mutex);
                    totalBytes = m_progress.totalBytes;
                    segCount = static_cast<int>(m_segments.size());
                    origUrl = m_lastInfo.assetDownloadUrl;
                }
                // Re-probe fresh signed CDN URL outside m_mutex so GetProgress() never blocks!
                int64_t dummy = 0;
                bool sr = false;
                std::wstring refreshedUrl;
                if (!origUrl.empty() && ProbeDownloadUrl(origUrl, dummy, sr, refreshedUrl) && !refreshedUrl.empty())
                {
                    std::lock_guard lock(m_mutex);
                    m_activeUrl = refreshedUrl;
                    url = refreshedUrl;
                }
            }

            // Launch N parallel segment threads
            std::atomic<bool> anyFailed{ false };
            std::vector<std::thread> workers;
            m_activeWorkers.store(0);

            for (size_t i = 0; i < static_cast<size_t>(segCount); ++i)
            {
                m_activeWorkers.fetch_add(1);
                workers.emplace_back([this, i, url, &anyFailed]() {
                    bool ok = DownloadSegmentRange(i, url);
                    if (!ok && !m_pauseRequested.load() && !m_cancelRequested.load())
                    {
                        // One clean automatic retry per segment for transient network hiccups
                        Sleep(400);
                        ok = DownloadSegmentRange(i, url);
                        if (!ok) anyFailed.store(true);
                    }
                    m_activeWorkers.fetch_sub(1);
                });
            }

            // Progress telemetry loop (updates speed & ETA smoothly every 120ms)
            auto lastTime = std::chrono::steady_clock::now();
            int64_t lastBytes = m_downloadedAtomic.load(std::memory_order_relaxed);
            double smoothSpeed = 0.0;

            while (m_activeWorkers.load() > 0)
            {
                Sleep(120);
                auto now = std::chrono::steady_clock::now();
                double dt = std::chrono::duration<double>(now - lastTime).count();
                int64_t curBytes = m_downloadedAtomic.load(std::memory_order_relaxed);
                if (dt > 0.05)
                {
                    double instSpeed = static_cast<double>(curBytes - lastBytes) / dt;
                    smoothSpeed = (smoothSpeed <= 0.1) ? instSpeed : (smoothSpeed * 0.65 + instSpeed * 0.35);
                    lastTime = now;
                    lastBytes = curBytes;
                }

                if (!m_pauseRequested.load() && !m_cancelRequested.load())
                {
                    int act = m_activeWorkers.load();
                    std::wostringstream st;
                    st << L"Downloading (" << act << (act == 1 ? L" stream" : L" parallel streams") << L")";
                    EmitProgress(UpdateDownloadState::Downloading, st.str(), smoothSpeed, act);
                }
            }

            for (auto& w : workers)
            {
                if (w.joinable()) w.join();
            }

            if (m_cancelRequested.load() || m_pauseRequested.load()) return;

            if (anyFailed.load())
            {
                EmitProgress(UpdateDownloadState::Error, L"Download interrupted by network error. Click Retry to resume.");
                return;
            }

            // Verify file magic header cleanly by extension (.exe = MZ, .zip = PK\x03\x04, .gguf = GGUF, others = non-HTML)
            auto endsWithI = [](const std::wstring& p, const std::wstring& suffix) -> bool {
                if (p.size() < suffix.size()) return false;
                std::wstring tail = p.substr(p.size() - suffix.size());
                for (auto& c : tail) c = static_cast<wchar_t>(std::towlower(c));
                return tail == suffix;
            };
            bool expectExe = endsWithI(finalPath, L".exe");
            bool expectZip = endsWithI(finalPath, L".zip");
            bool expectGguf = endsWithI(finalPath, L".gguf");
            bool validHeader = false;
            std::wstring failReason = L"The downloaded file appears incomplete or corrupted. Please try again.";
            {
                std::ifstream check(partPath, std::ios::binary);
                char sig[16]{};
                std::streamsize nRead = check.read(sig, sizeof(sig)).gcount();
                if (nRead >= 4)
                {
                    if (expectExe)
                    {
                        validHeader = (sig[0] == 'M' && sig[1] == 'Z');
                        failReason = L"Downloaded file failed integrity check (invalid Windows installer).";
                    }
                    else if (expectZip)
                    {
                        validHeader = (sig[0] == 'P' && sig[1] == 'K' && sig[2] == 3 && sig[3] == 4);
                        failReason = L"Downloaded file was not a valid ZIP archive (the server may have returned an error page).";
                    }
                    else if (expectGguf)
                    {
                        validHeader = (sig[0] == 'G' && sig[1] == 'G' && sig[2] == 'U' && sig[3] == 'F');
                        failReason = L"Downloaded AI model file was incomplete or invalid (expected GGUF format).";
                    }
                    else
                    {
                        // Generic binary file: reject obvious HTML error pages
                        std::string head(sig, static_cast<size_t>(nRead));
                        for (auto& ch : head) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                        validHeader = (head.find("<!doc") == std::string::npos && head.find("<html") == std::string::npos);
                    }
                }
            }
            if (!validHeader)
            {
                DeleteFileW(partPath.c_str());
                ClearDownloadState();
                EmitProgress(UpdateDownloadState::Error, failReason);
                return;
            }

            // Verify SHA-256 checksum if published in the release notes
            std::wstring expectedHash;
            {
                std::lock_guard lock(m_mutex);
                expectedHash = m_lastInfo.expectedSha256;
            }
            if (!expectedHash.empty())
            {
                EmitProgress(UpdateDownloadState::Downloading, L"Verifying SHA-256 checksum…");
                std::wstring actualHash = ComputeFileSha256(partPath);
                if (!actualHash.empty() && actualHash != expectedHash)
                {
                    DeleteFileW(partPath.c_str());
                    ClearDownloadState();
                    EmitProgress(UpdateDownloadState::Error, L"Security check failed: SHA-256 checksum mismatch.");
                    return;
                }
            }

            MoveFileExW(partPath.c_str(), finalPath.c_str(), MOVEFILE_REPLACE_EXISTING);
            ClearDownloadState();
            {
                std::lock_guard lock(m_mutex);
                m_progress.localZipPath = finalPath;
            }
            EmitProgress(UpdateDownloadState::ReadyToInstall, L"Verified & ready to install & restart");
        });
    }

    bool UpdateManager::LaunchInstallerAndPrepareQuit(std::wstring& outError)
    {
        std::wstring zipPath;
        {
            std::lock_guard lock(m_mutex);
            zipPath = m_progress.localZipPath;
        }
        if (zipPath.empty() || GetFileAttributesW(zipPath.c_str()) == INVALID_FILE_ATTRIBUTES)
        {
            outError = L"Update package file not found.";
            return false;
        }

        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::wstring exeFull(exePath);
        auto slash = exeFull.find_last_of(L"\\/");
        if (slash == std::wstring::npos) { outError = L"Unable to resolve install directory."; return false; }
        std::wstring installDir = exeFull.substr(0, slash);
        bool needsAdmin = !IsDirectoryWritable(installDir);

        DWORD pid = GetCurrentProcessId();
        std::wstring scriptPath = m_updatesDir + L"\\apply_update.ps1";

        std::wofstream ps(scriptPath, std::ios::trunc);
        if (!ps.is_open()) { outError = L"Unable to write updater script."; return false; }

        std::wstring psPkg = EscapePowerShellSingleQuoted(zipPath);
        std::wstring psDst = EscapePowerShellSingleQuoted(installDir);
        std::wstring psStage = EscapePowerShellSingleQuoted(m_updatesDir + L"\\_extract");

        bool isExeInstaller = false;
        if (zipPath.size() >= 4)
        {
            std::wstring ext = zipPath.substr(zipPath.size() - 4);
            for (auto& c : ext) c = static_cast<wchar_t>(std::towlower(c));
            isExeInstaller = (ext == L".exe");
        }

        if (isExeInstaller)
        {
            ps << L"$ErrorActionPreference = 'SilentlyContinue'\n"
               << L"try { Wait-Process -Id " << pid << L" -Timeout 12 } catch {}\n"
               << L"Start-Sleep -Milliseconds 350\n"
               << L"$pkg = '" << psPkg << L"'\n"
               << L"$dst = '" << psDst << L"'\n"
               << L"$args = @('/VERYSILENT', '/SUPPRESSMSGBOXES', '/NORESTART', '/CLOSEAPPLICATIONS', '/SP-', \"/DIR=$dst\")\n"
               << L"Start-Process -FilePath $pkg -ArgumentList $args -Wait\n"
               << L"Start-Sleep -Milliseconds 300\n"
               << L"$elevTask = $false\n"
               << L"try { schtasks /Query /TN 'DittoFluent' 2>$null | Out-Null; if ($LASTEXITCODE -eq 0) { $elevTask = $true } } catch {}\n"
               << L"if ($elevTask) {\n"
               << L"    Get-Process DittoFluent -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue\n"
               << L"    Start-Sleep -Milliseconds 250\n"
               << L"    schtasks /Run /TN 'DittoFluent' | Out-Null\n"
               << L"} elseif (-not (Get-Process DittoFluent -ErrorAction SilentlyContinue)) {\n"
               << L"    Start-Process -FilePath (Join-Path $dst 'DittoFluent.exe')\n"
               << L"}\n"
               << L"Remove-Item $pkg -Force -ErrorAction SilentlyContinue\n"
               << L"Remove-Item $MyInvocation.MyCommand.Path -Force -ErrorAction SilentlyContinue\n";
        }
        else
        {
            ps << L"$ErrorActionPreference = 'SilentlyContinue'\n"
               << L"try { Wait-Process -Id " << pid << L" -Timeout 12 } catch {}\n"
               << L"Start-Sleep -Milliseconds 350\n"
               << L"$zip = '" << psPkg << L"'\n"
               << L"$dst = '" << psDst << L"'\n"
               << L"$stage = '" << psStage << L"'\n"
               << L"Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue\n"
               << L"Expand-Archive -Path $zip -DestinationPath $stage -Force\n"
               << L"for ($i = 0; $i -lt 6; $i++) {\n"
               << L"    robocopy $stage $dst /E /NFL /NDL /NJH /NJS /NC /NS /R:2 /W:1 | Out-Null\n"
               << L"    if ($LASTEXITCODE -lt 8) { break }\n"
               << L"    Start-Sleep -Milliseconds 400\n"
               << L"}\n"
               << L"$elevTask = $false\n"
               << L"try { schtasks /Query /TN 'DittoFluent' 2>$null | Out-Null; if ($LASTEXITCODE -eq 0) { $elevTask = $true } } catch {}\n"
               << L"if ($elevTask) { schtasks /Run /TN 'DittoFluent' | Out-Null }\n"
               << L"else { Start-Process -FilePath (Join-Path $dst 'DittoFluent.exe') }\n"
               << L"Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue\n"
               << L"Remove-Item $zip -Force -ErrorAction SilentlyContinue\n"
               << L"Remove-Item $MyInvocation.MyCommand.Path -Force -ErrorAction SilentlyContinue\n";
        }
        ps.close();

        std::wstring args = L"-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \"" + scriptPath + L"\"";

        if (!needsAdmin)
        {
            // Zero UAC prompt! Silent background handoff & automatic relaunch.
            std::wstring cmdLine = L"powershell.exe " + args;
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi{};
            if (!CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, FALSE,
                CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi))
            {
                outError = L"Failed to launch seamless updater.";
                return false;
            }
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
        }
        else
        {
            // Only prompt UAC if user manually installed DittoFluent in a protected admin folder (e.g. Program Files)
            HINSTANCE hRes = ShellExecuteW(nullptr, L"runas", L"powershell.exe", args.c_str(), nullptr, SW_HIDE);
            if (reinterpret_cast<INT_PTR>(hRes) <= 32)
            {
                outError = L"Administrator authorization was declined.";
                return false;
            }
        }

        EmitProgress(UpdateDownloadState::Installing, L"Installing update & restarting DittoFluent…");
        return true;
    }

    void UpdateManager::EmitProgress(UpdateDownloadState state, const std::wstring& statusText, double speedBps, int activeSegs)
    {
        UpdateProgress snap;
        {
            std::lock_guard lock(m_mutex);
            m_progress.state = state;
            m_progress.downloadedBytes = m_downloadedAtomic.load(std::memory_order_relaxed);
            m_progress.speedBytesPerSec = speedBps;
            m_progress.activeSegments = activeSegs;
            m_progress.statusText = statusText;
            if (speedBps > 1.0 && m_progress.totalBytes > m_progress.downloadedBytes)
                m_progress.etaSeconds = static_cast<double>(m_progress.totalBytes - m_progress.downloadedBytes) / speedBps;
            else
                m_progress.etaSeconds = 0.0;
            snap = m_progress;
        }
        if (onProgressChanged) onProgressChanged(snap);
    }

    UpdateProgress UpdateManager::GetProgress() const
    {
        std::lock_guard lock(m_mutex);
        return m_progress;
    }

    UpdateReleaseInfo UpdateManager::GetLastReleaseInfo() const
    {
        std::lock_guard lock(m_mutex);
        return m_lastInfo;
    }
}
