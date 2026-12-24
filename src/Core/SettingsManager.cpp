#include "pch.h"
#include "Core/SettingsManager.h"
#include "Core/StringUtils.h"
#include "Core/TextTransforms.h"

#include <shlobj.h>
#include <wincrypt.h>
#include <fstream>
#include <sstream>
#include <algorithm>
#include <cwctype>

#pragma comment(lib, "crypt32.lib")

namespace DittoFluent::Core
{
    namespace
    {
        std::wstring GetKnownFolder(REFKNOWNFOLDERID id)
        {
            PWSTR raw = nullptr;
            std::wstring result;
            if (SUCCEEDED(SHGetKnownFolderPath(id, 0, nullptr, &raw)) && raw)
            {
                result = raw;
                CoTaskMemFree(raw);
            }
            return result;
        }

        std::wstring Trim(std::wstring s)
        {
            auto notSpace = [](wchar_t ch) { return !std::iswspace(ch); };
            s.erase(s.begin(), std::find_if(s.begin(), s.end(), notSpace));
            s.erase(std::find_if(s.rbegin(), s.rend(), notSpace).base(), s.end());
            return s;
        }

        std::wstring ToLower(std::wstring s)
        {
            std::transform(s.begin(), s.end(), s.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
            return s;
        }

        std::string ProtectStringDpapi(const std::wstring& plain)
        {
            if (plain.empty()) return {};
            std::string utf8 = WideToUtf8(plain);
            DATA_BLOB inBlob{ static_cast<DWORD>(utf8.size()), reinterpret_cast<BYTE*>(utf8.data()) };
            DATA_BLOB outBlob{};
            if (!CryptProtectData(&inBlob, L"DittoFluentSync", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob))
                return {};
            std::string b64 = TextTransforms::Base64EncodeBytes(outBlob.pbData, outBlob.cbData);
            LocalFree(outBlob.pbData);
            return b64;
        }

        std::wstring UnprotectStringDpapi(const std::string& b64)
        {
            if (b64.empty()) return {};
            auto enc = TextTransforms::Base64DecodeBytes(b64);
            if (enc.empty()) return {};
            DATA_BLOB inBlob{ static_cast<DWORD>(enc.size()), enc.data() };
            DATA_BLOB outBlob{};
            if (!CryptUnprotectData(&inBlob, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob))
                return {};
            std::wstring res = Utf8ToWide(reinterpret_cast<const char*>(outBlob.pbData), static_cast<int>(outBlob.cbData));
            SecureZeroMemory(outBlob.pbData, outBlob.cbData);
            LocalFree(outBlob.pbData);
            return res;
        }

        std::wstring GetExeDirectory()
        {
            wchar_t path[MAX_PATH]{};
            DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
            if (n == 0 || n >= MAX_PATH) return {};
            std::wstring s(path, n);
            auto slash = s.find_last_of(L"\\/");
            return (slash != std::wstring::npos) ? s.substr(0, slash) : L"";
        }
    }

    SettingsManager::SettingsManager()
    {
        // Portable mode detection: if portable.flag or portable.txt exists next to DittoFluent.exe, store Data beside exe
        auto exeDir = GetExeDirectory();
        if (!exeDir.empty())
        {
            bool hasFlag =
                (GetFileAttributesW((exeDir + L"\\portable.flag").c_str()) != INVALID_FILE_ATTRIBUTES) ||
                (GetFileAttributesW((exeDir + L"\\portable.txt").c_str()) != INVALID_FILE_ATTRIBUTES);
            if (hasFlag)
            {
                std::wstring portableDir = exeDir + L"\\Data";
                CreateDirectoryW(portableDir.c_str(), nullptr);
                // Verify write access so read-only folders fall back gracefully
                std::wstring probe = portableDir + L"\\.write_probe";
                HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
                if (h != INVALID_HANDLE_VALUE)
                {
                    CloseHandle(h);
                    m_dataDir = portableDir;
                    m_isPortable = true;
                }
            }
        }

        if (m_dataDir.empty())
        {
            auto localAppData = GetKnownFolder(FOLDERID_LocalAppData);
            m_dataDir = localAppData + L"\\DittoFluent";
            CreateDirectoryW(m_dataDir.c_str(), nullptr);
        }
        m_settings.dittoSourceDbPath = DetectClassicDittoDbPath();
    }

    std::wstring SettingsManager::DataDirectory() const { return m_dataDir; }
    std::wstring SettingsManager::BackupsDirectory() const { return m_dataDir + L"\\Backups"; }
    std::wstring SettingsManager::DatabasePath() const { return m_dataDir + L"\\clips.db"; }
    std::wstring SettingsManager::SettingsPath() const { return m_dataDir + L"\\settings.ini"; }

    std::wstring SettingsManager::DetectClassicDittoDbPath() const
    {
        // 1. Check Ditto Registry key HKCU\Software\Ditto\DBPath3
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Ditto", 0, KEY_READ, &hKey) == ERROR_SUCCESS)
        {
            wchar_t buf[MAX_PATH * 2]{};
            DWORD size = sizeof(buf);
            DWORD type = 0;
            if (RegQueryValueExW(hKey, L"DBPath3", nullptr, &type, reinterpret_cast<LPBYTE>(buf), &size) == ERROR_SUCCESS &&
                (type == REG_SZ || type == REG_EXPAND_SZ))
            {
                RegCloseKey(hKey);
                if (GetFileAttributesW(buf) != INVALID_FILE_ATTRIBUTES)
                {
                    return buf;
                }
            }
            else
            {
                RegCloseKey(hKey);
            }
        }

        // 2. Fallback to %APPDATA%\Ditto\Ditto.db
        auto roaming = GetKnownFolder(FOLDERID_RoamingAppData);
        auto candidate = roaming + L"\\Ditto\\Ditto.db";
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES)
        {
            return candidate;
        }
        return {};
    }

    void SettingsManager::Load()
    {
        std::ifstream in(SettingsPath(), std::ios::binary);
        if (!in.is_open())
        {
            return;
        }

        std::string line;
        while (std::getline(in, line))
        {
            if (line.empty() || line[0] == '#' || line[0] == ';') continue;
            auto eq = line.find('=');
            if (eq == std::string::npos) continue;

            std::string key = line.substr(0, eq);
            std::string val = line.substr(eq + 1);
            if (!val.empty() && val.back() == '\r') val.pop_back();

            auto asBool = [&]() { return val == "1" || val == "true"; };
            auto asInt = [&](int fallback) {
                try { return std::stoi(val); } catch (...) { return fallback; }
            };
            auto asInt64 = [&](int64_t fallback) {
                try { return std::stoll(val); } catch (...) { return fallback; }
            };
            auto parseKb = [&](KeyBinding& kb) {
                auto sep = val.find(':');
                if (sep != std::string::npos)
                {
                    try {
                        kb.mods = static_cast<uint32_t>(std::stoul(val.substr(0, sep)));
                        kb.vk = static_cast<uint32_t>(std::stoul(val.substr(sep + 1)));
                    } catch (...) {}
                }
            };

            if (key == "launchAtStartup") m_settings.launchAtStartup = asBool();
            else if (key == "runElevated") m_settings.runElevated = asBool();
            else if (key == "startMinimized") m_settings.startMinimized = asBool();
            else if (key == "autoPasteOnSelect") m_settings.autoPasteOnSelect = asBool();
            else if (key == "hideOnDeactivate") m_settings.hideOnDeactivate = asBool();
            else if (key == "keepOpenPinned") m_settings.keepOpenPinned = asBool();
            else if (key == "positionMode") m_settings.positionMode = static_cast<PopupPositionMode>(std::clamp(asInt(0), 0, 3));
            else if (key == "hotkeyModifiers") m_settings.hotkeyModifiers = static_cast<uint32_t>(asInt(0x0002));
            else if (key == "hotkeyVk") m_settings.hotkeyVk = static_cast<uint32_t>(asInt(0xC0));
            else if (key == "plainPasteModifiers") m_settings.plainPasteModifiers = static_cast<uint32_t>(asInt(0x0006));
            else if (key == "plainPasteVk") m_settings.plainPasteVk = static_cast<uint32_t>(asInt('V'));
            else if (key == "queuePasteModifiers") m_settings.queuePasteModifiers = static_cast<uint32_t>(asInt(0x0003));
            else if (key == "queuePasteVk") m_settings.queuePasteVk = static_cast<uint32_t>(asInt('V'));
            else if (key == "leftClickAction") m_settings.leftClickAction = static_cast<MouseClickAction>(std::clamp(asInt(0), 0, 8));
            else if (key == "doubleClickAction") m_settings.doubleClickAction = static_cast<MouseClickAction>(std::clamp(asInt(2), 0, 8));
            else if (key == "middleClickAction") m_settings.middleClickAction = static_cast<MouseClickAction>(std::clamp(asInt(3), 0, 8));
            else if (key == "kbPaste") parseKb(m_settings.kbPaste);
            else if (key == "kbPastePlain") parseKb(m_settings.kbPastePlain);
            else if (key == "kbContextualPaste") parseKb(m_settings.kbContextualPaste);
            else if (key == "kbTogglePreview") parseKb(m_settings.kbTogglePreview);
            else if (key == "kbTogglePin") parseKb(m_settings.kbTogglePin);
            else if (key == "kbEditClip") parseKb(m_settings.kbEditClip);
            else if (key == "kbDeleteClip") parseKb(m_settings.kbDeleteClip);
            else if (key == "kbFocusSearch") parseKb(m_settings.kbFocusSearch);
            else if (key == "kbOpenSettings") parseKb(m_settings.kbOpenSettings);
            else if (key == "kbAddToQueue") parseKb(m_settings.kbAddToQueue);
            else if (key == "kbOcrImage") parseKb(m_settings.kbOcrImage);
            else if (key == "kbNewGroup") parseKb(m_settings.kbNewGroup);
            else if (key == "updateFrequency") m_settings.updateFrequency = static_cast<UpdateCheckFrequency>(std::clamp(asInt(2), 0, 5));
            else if (key == "lastUpdateCheckEpoch") m_settings.lastUpdateCheckEpoch = asInt64(0);
            else if (key == "downloadSegments") m_settings.downloadSegments = std::clamp(asInt(8), 1, 16);
            else if (key == "autoDownloadUpdates") m_settings.autoDownloadUpdates = asBool();
            else if (key == "themeMode") m_settings.themeMode = static_cast<AppThemeMode>(std::clamp(asInt(0), 0, 2));
            else if (key == "backdropMode") m_settings.backdropMode = static_cast<BackdropMode>(std::clamp(asInt(0), 0, 3));
            else if (key == "cardDensity") m_settings.cardDensity = static_cast<CardDensity>(std::clamp(asInt(1), 0, 3));
            else if (key == "showThumbnails") m_settings.showThumbnails = asBool();
            else if (key == "showQuickNumbers") m_settings.showQuickNumbers = asBool();
            else if (key == "showPreviewPane") m_settings.showPreviewPane = asBool();
            else if (key == "hoverUpdatesPreview") m_settings.hoverUpdatesPreview = asBool();
            else if (key == "enableEntranceAnimation") m_settings.enableEntranceAnimation = asBool();
            else if (key == "showTimeGroupHeaders") m_settings.showTimeGroupHeaders = asBool();
            else if (key == "tintColorTagCards") m_settings.tintColorTagCards = asBool();
            else if (key == "previewPaneWidth") m_settings.previewPaneWidth = std::clamp(asInt(340), 240, 680);
            else if (key == "previewMaxLines") m_settings.previewMaxLines = std::clamp(asInt(2), 1, 4);
            else if (key == "fontSize") m_settings.fontSize = std::clamp(asInt(13), 11, 18);
            else if (key == "windowWidth") m_settings.windowWidth = std::clamp(asInt(440), 340, 1400);
            else if (key == "windowHeight") m_settings.windowHeight = std::clamp(asInt(620), 360, 1200);
            else if (key == "windowX") m_settings.windowX = asInt(-1);
            else if (key == "windowY") m_settings.windowY = asInt(-1);
            else if (key == "maxClips") m_settings.maxClips = std::clamp(asInt(1000), 50, 25000);
            else if (key == "expireDays") m_settings.expireDays = std::clamp(asInt(90), 0, 3650);
            else if (key == "maxClipSizeMB") m_settings.maxClipSizeMB = std::clamp(asInt(12), 1, 100);
            else if (key == "storePngOnlyForImages") m_settings.storePngOnlyForImages = asBool();
            else if (key == "deduplicateClips") m_settings.deduplicateClips = asBool();
            else if (key == "trimMemoryOnHide") m_settings.trimMemoryOnHide = asBool();
            else if (key == "honorPrivacyFormats") m_settings.honorPrivacyFormats = asBool();
            else if (key == "autoExpireSecrets") m_settings.autoExpireSecrets = asBool();
            else if (key == "secretExpireSeconds") m_settings.secretExpireSeconds = std::clamp(asInt(120), 15, 3600);
            else if (key == "pasteDelayMs") m_settings.pasteDelayMs = std::clamp(asInt(35), 10, 300);
            else if (key == "excludedApps") m_settings.excludedApps = Utf8ToWide(val);
            else if (key == "shiftInsertApps") m_settings.shiftInsertApps = Utf8ToWide(val);
            else if (key == "plainTextApps") m_settings.plainTextApps = Utf8ToWide(val);
            else if (key == "autoGroupRules") m_settings.autoGroupRules = Utf8ToWide(val);
            else if (key == "hasOfferedDittoImport") m_settings.hasOfferedDittoImport = asBool();
            else if (key == "enableAutoBackups") m_settings.enableAutoBackups = asBool();
            else if (key == "enableCloudSync") m_settings.enableCloudSync = asBool();
            else if (key == "syncFolderPath") m_settings.syncFolderPath = Utf8ToWide(val);
            else if (key == "syncPassphraseEnc") m_settings.syncPassphrase = UnprotectStringDpapi(val);
            else if (key == "customTransformsRaw") m_settings.customTransformsRaw = Utf8ToWide(val);
            else if (key == "recentSymbols") m_settings.recentSymbols = Utf8ToWide(val);
            else if (key == "enableEnhancedOcr") m_settings.enableEnhancedOcr = asBool();
            else if (key == "enableAutoOcrIndex") m_settings.enableAutoOcrIndex = asBool();
            else if (key == "ocrLanguageTag") m_settings.ocrLanguageTag = Utf8ToWide(val);
            else if (key == "enableOfflineAi") m_settings.enableOfflineAi = asBool();
            else if (key == "enableSemanticSearch") m_settings.enableSemanticSearch = asBool();
            else if (key == "previewBeforeSmartPaste") m_settings.previewBeforeSmartPaste = asBool();
            else if (key == "preferGpuAcceleration") m_settings.preferGpuAcceleration = asBool();
            else if (key == "aiModelTier") m_settings.aiModelTier = static_cast<AiModelTier>(std::clamp(asInt(1), 0, 4));
            else if (key == "aiIdleUnloadSeconds") m_settings.aiIdleUnloadSeconds = std::clamp(asInt(75), 30, 300);
            else if (key == "aiStoragePath") m_settings.aiStoragePath = Utf8ToWide(val);
            else if (key == "customGgufPath") m_settings.customGgufPath = Utf8ToWide(val);
            else if (key == "dittoSourceDbPath" && !val.empty()) m_settings.dittoSourceDbPath = Utf8ToWide(val);
        }
    }

    void SettingsManager::Save() const
    {
        std::ofstream out(SettingsPath(), std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return;

        auto writeKV = [&](const char* k, const std::string& v) {
            out << k << "=" << v << "\n";
        };
        auto b = [](bool v) -> std::string { return v ? "1" : "0"; };

        out << "# DittoFluent Settings\n";
        writeKV("settingsVersion", "3");
        writeKV("launchAtStartup", b(m_settings.launchAtStartup));
        writeKV("runElevated", b(m_settings.runElevated));
        writeKV("startMinimized", b(m_settings.startMinimized));
        writeKV("autoPasteOnSelect", b(m_settings.autoPasteOnSelect));
        writeKV("hideOnDeactivate", b(m_settings.hideOnDeactivate));
        writeKV("keepOpenPinned", b(m_settings.keepOpenPinned));
        writeKV("positionMode", std::to_string(static_cast<int>(m_settings.positionMode)));
        writeKV("hotkeyModifiers", std::to_string(m_settings.hotkeyModifiers));
        writeKV("hotkeyVk", std::to_string(m_settings.hotkeyVk));
        writeKV("plainPasteModifiers", std::to_string(m_settings.plainPasteModifiers));
        writeKV("plainPasteVk", std::to_string(m_settings.plainPasteVk));
        auto fmtKb = [](const KeyBinding& kb) {
            return std::to_string(kb.mods) + ":" + std::to_string(kb.vk);
        };
        writeKV("queuePasteModifiers", std::to_string(m_settings.queuePasteModifiers));
        writeKV("queuePasteVk", std::to_string(m_settings.queuePasteVk));
        writeKV("leftClickAction", std::to_string(static_cast<int>(m_settings.leftClickAction)));
        writeKV("doubleClickAction", std::to_string(static_cast<int>(m_settings.doubleClickAction)));
        writeKV("middleClickAction", std::to_string(static_cast<int>(m_settings.middleClickAction)));
        writeKV("kbPaste", fmtKb(m_settings.kbPaste));
        writeKV("kbPastePlain", fmtKb(m_settings.kbPastePlain));
        writeKV("kbContextualPaste", fmtKb(m_settings.kbContextualPaste));
        writeKV("kbTogglePreview", fmtKb(m_settings.kbTogglePreview));
        writeKV("kbTogglePin", fmtKb(m_settings.kbTogglePin));
        writeKV("kbEditClip", fmtKb(m_settings.kbEditClip));
        writeKV("kbDeleteClip", fmtKb(m_settings.kbDeleteClip));
        writeKV("kbFocusSearch", fmtKb(m_settings.kbFocusSearch));
        writeKV("kbOpenSettings", fmtKb(m_settings.kbOpenSettings));
        writeKV("kbAddToQueue", fmtKb(m_settings.kbAddToQueue));
        writeKV("kbOcrImage", fmtKb(m_settings.kbOcrImage));
        writeKV("kbNewGroup", fmtKb(m_settings.kbNewGroup));
        writeKV("updateFrequency", std::to_string(static_cast<int>(m_settings.updateFrequency)));
        writeKV("lastUpdateCheckEpoch", std::to_string(m_settings.lastUpdateCheckEpoch));
        writeKV("downloadSegments", std::to_string(m_settings.downloadSegments));
        writeKV("autoDownloadUpdates", b(m_settings.autoDownloadUpdates));
        writeKV("themeMode", std::to_string(static_cast<int>(m_settings.themeMode)));
        writeKV("backdropMode", std::to_string(static_cast<int>(m_settings.backdropMode)));
        writeKV("cardDensity", std::to_string(static_cast<int>(m_settings.cardDensity)));
        writeKV("showThumbnails", b(m_settings.showThumbnails));
        writeKV("showQuickNumbers", b(m_settings.showQuickNumbers));
        writeKV("showPreviewPane", b(m_settings.showPreviewPane));
        writeKV("hoverUpdatesPreview", b(m_settings.hoverUpdatesPreview));
        writeKV("enableEntranceAnimation", b(m_settings.enableEntranceAnimation));
        writeKV("showTimeGroupHeaders", b(m_settings.showTimeGroupHeaders));
        writeKV("tintColorTagCards", b(m_settings.tintColorTagCards));
        writeKV("previewPaneWidth", std::to_string(m_settings.previewPaneWidth));
        writeKV("previewMaxLines", std::to_string(m_settings.previewMaxLines));
        writeKV("fontSize", std::to_string(m_settings.fontSize));
        writeKV("windowWidth", std::to_string(m_settings.windowWidth));
        writeKV("windowHeight", std::to_string(m_settings.windowHeight));
        writeKV("windowX", std::to_string(m_settings.windowX));
        writeKV("windowY", std::to_string(m_settings.windowY));
        writeKV("maxClips", std::to_string(m_settings.maxClips));
        writeKV("expireDays", std::to_string(m_settings.expireDays));
        writeKV("maxClipSizeMB", std::to_string(m_settings.maxClipSizeMB));
        writeKV("storePngOnlyForImages", b(m_settings.storePngOnlyForImages));
        writeKV("deduplicateClips", b(m_settings.deduplicateClips));
        writeKV("trimMemoryOnHide", b(m_settings.trimMemoryOnHide));
        writeKV("honorPrivacyFormats", b(m_settings.honorPrivacyFormats));
        writeKV("autoExpireSecrets", b(m_settings.autoExpireSecrets));
        writeKV("secretExpireSeconds", std::to_string(m_settings.secretExpireSeconds));
        writeKV("pasteDelayMs", std::to_string(m_settings.pasteDelayMs));
        writeKV("excludedApps", WideToUtf8(m_settings.excludedApps));
        writeKV("shiftInsertApps", WideToUtf8(m_settings.shiftInsertApps));
        writeKV("plainTextApps", WideToUtf8(m_settings.plainTextApps));
        writeKV("autoGroupRules", WideToUtf8(m_settings.autoGroupRules));
        writeKV("hasOfferedDittoImport", b(m_settings.hasOfferedDittoImport));
        writeKV("enableAutoBackups", b(m_settings.enableAutoBackups));
        writeKV("enableCloudSync", b(m_settings.enableCloudSync));
        writeKV("syncFolderPath", WideToUtf8(m_settings.syncFolderPath));
        writeKV("syncPassphraseEnc", ProtectStringDpapi(m_settings.syncPassphrase));
        writeKV("customTransformsRaw", WideToUtf8(m_settings.customTransformsRaw));
        writeKV("recentSymbols", WideToUtf8(m_settings.recentSymbols));
        writeKV("enableEnhancedOcr", b(m_settings.enableEnhancedOcr));
        writeKV("enableAutoOcrIndex", b(m_settings.enableAutoOcrIndex));
        writeKV("ocrLanguageTag", WideToUtf8(m_settings.ocrLanguageTag));
        writeKV("enableOfflineAi", b(m_settings.enableOfflineAi));
        writeKV("enableSemanticSearch", b(m_settings.enableSemanticSearch));
        writeKV("previewBeforeSmartPaste", b(m_settings.previewBeforeSmartPaste));
        writeKV("preferGpuAcceleration", b(m_settings.preferGpuAcceleration));
        writeKV("aiModelTier", std::to_string(static_cast<int>(m_settings.aiModelTier)));
        writeKV("aiIdleUnloadSeconds", std::to_string(m_settings.aiIdleUnloadSeconds));
        writeKV("aiStoragePath", WideToUtf8(m_settings.aiStoragePath));
        writeKV("customGgufPath", WideToUtf8(m_settings.customGgufPath));
        writeKV("dittoSourceDbPath", WideToUtf8(m_settings.dittoSourceDbPath));
    }

    void SettingsManager::DecodeDittoHotkeyWord(uint32_t dittoWord, uint32_t& outMods, uint32_t& outVk)
    {
        outMods = 0;
        outVk = dittoWord & 0xFFu;
        uint32_t hkFlags = (dittoWord >> 8) & 0xFFu;
        // MFC CHotKeyCtrl / Ditto flags: HOTKEYF_SHIFT=1, HOTKEYF_CONTROL=2, HOTKEYF_ALT=4, HOTKEYF_EXT=8 (Win)
        if (hkFlags & 0x01u) outMods |= MOD_SHIFT;
        if (hkFlags & 0x02u) outMods |= MOD_CONTROL;
        if (hkFlags & 0x04u) outMods |= MOD_ALT;
        if (hkFlags & 0x08u) outMods |= MOD_WIN;
    }

    bool SettingsManager::ImportClassicDittoSettings()
    {
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Ditto", 0, KEY_READ, &hKey) != ERROR_SUCCESS)
            return false;

        auto readDword = [&](const wchar_t* name, DWORD& val) -> bool {
            DWORD sz = sizeof(DWORD);
            DWORD type = 0;
            return RegQueryValueExW(hKey, name, nullptr, &type, reinterpret_cast<LPBYTE>(&val), &sz) == ERROR_SUCCESS && type == REG_DWORD;
        };

        auto readStr = [&](const wchar_t* name, std::wstring& out) -> bool {
            wchar_t buf[1024]{};
            DWORD sz = sizeof(buf);
            DWORD type = 0;
            if (RegQueryValueExW(hKey, name, nullptr, &type, reinterpret_cast<LPBYTE>(buf), &sz) == ERROR_SUCCESS &&
                (type == REG_SZ || type == REG_EXPAND_SZ))
            {
                out = buf;
                return true;
            }
            return false;
        };

        DWORD dw = 0;
        if (readDword(L"DittoHotKey", dw) && dw != 0)
        {
            uint32_t mods = 0, vk = 0;
            DecodeDittoHotkeyWord(dw, mods, vk);
            if (vk != 0)
            {
                m_settings.hotkeyModifiers = mods;
                m_settings.hotkeyVk = vk;
            }
        }
        if (readDword(L"TextOnlyPaste", dw))
        {
            if (dw == 0)
            {
                m_settings.plainPasteModifiers = 0;
                m_settings.plainPasteVk = 0;
            }
            else
            {
                uint32_t mods = 0, vk = 0;
                DecodeDittoHotkeyWord(dw, mods, vk);
                if (vk != 0)
                {
                    m_settings.plainPasteModifiers = mods;
                    m_settings.plainPasteVk = vk;
                }
            }
        }
        if (readDword(L"MaxEntries", dw) && dw >= 50)
            m_settings.maxClips = std::clamp<int>(static_cast<int>(dw), 50, 25000);
        if (readDword(L"ExpiredEntries", dw))
            m_settings.expireDays = std::clamp<int>(static_cast<int>(dw), 0, 3650);
        if (readDword(L"ShowPersistent", dw))
            m_settings.keepOpenPinned = (dw != 0);

        std::wstring dbPath;
        if (readStr(L"DBPath3", dbPath) && !dbPath.empty() && GetFileAttributesW(dbPath.c_str()) != INVALID_FILE_ATTRIBUTES)
            m_settings.dittoSourceDbPath = dbPath;

        std::wstring excl;
        if (readStr(L"CopyAppExclude", excl) && !excl.empty())
        {
            if (!m_settings.excludedApps.empty() && m_settings.excludedApps.back() != L';')
                m_settings.excludedApps += L';';
            m_settings.excludedApps += excl;
        }

        RegCloseKey(hKey);
        return true;
    }

    bool SettingsManager::ApplyStartupRegistration(bool enable, bool elevated) const
    {
        auto runHiddenProcess = [](std::wstring cmdLine) -> bool {
            STARTUPINFOW si{};
            si.cb = sizeof(si);
            si.dwFlags = STARTF_USESHOWWINDOW;
            si.wShowWindow = SW_HIDE;
            PROCESS_INFORMATION pi{};
            if (!CreateProcessW(nullptr, cmdLine.data(), nullptr, nullptr, FALSE,
                CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
                return false;
            WaitForSingleObject(pi.hProcess, 8000);
            DWORD exitCode = 1;
            GetExitCodeProcess(pi.hProcess, &exitCode);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            return exitCode == 0;
        };

        auto xmlEscape = [](const std::wstring& s) -> std::wstring {
            std::wstring out;
            out.reserve(s.size() + 8);
            for (wchar_t c : s)
            {
                if (c == L'&') out += L"&amp;";
                else if (c == L'<') out += L"&lt;";
                else if (c == L'>') out += L"&gt;";
                else if (c == L'"') out += L"&quot;";
                else out.push_back(c);
            }
            return out;
        };

        auto removeRegRun = []() -> bool {
            HKEY hKey = nullptr;
            if (RegOpenKeyExW(HKEY_CURRENT_USER,
                L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
                0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS)
                return false;
            LSTATUS st = RegDeleteValueW(hKey, L"DittoFluent");
            RegCloseKey(hKey);
            return (st == ERROR_SUCCESS || st == ERROR_FILE_NOT_FOUND);
        };

        auto removeScheduledTask = [&]() {
            runHiddenProcess(L"schtasks.exe /Delete /TN \"DittoFluent\" /F");
        };

        wchar_t exePath[MAX_PATH]{};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::wstring exeStr(exePath);
        std::wstring workDir = exeStr;
        if (auto sl = workDir.find_last_of(L"\\/"); sl != std::wstring::npos)
            workDir = workDir.substr(0, sl);

        if (!enable)
        {
            removeRegRun();
            removeScheduledTask();
            return true;
        }

        if (elevated)
        {
            // Register a Windows Task Scheduler logon task with RunLevel=HighestAvailable
            // (zero UAC prompt at Windows logon, runs on battery, never times out)
            wchar_t userBuf[256]{};
            DWORD userLen = 256;
            std::wstring userId;
            if (GetUserNameW(userBuf, &userLen) && userLen > 1)
                userId = userBuf;

            std::wstring xmlPath = m_dataDir + L"\\elevated_startup_task.xml";
            {
                std::ofstream xf(xmlPath, std::ios::binary | std::ios::trunc);
                if (!xf.is_open()) return false;
                std::wostringstream xml;
                xml << L"<?xml version=\"1.0\" encoding=\"UTF-16\"?>\r\n"
                    << L"<Task version=\"1.2\" xmlns=\"http://schemas.microsoft.com/windows/2004/02/mit/task\">\r\n"
                    << L"  <RegistrationInfo>\r\n"
                    << L"    <Description>Starts DittoFluent silently in the system tray with elevated paste access.</Description>\r\n"
                    << L"  </RegistrationInfo>\r\n"
                    << L"  <Triggers>\r\n"
                    << L"    <LogonTrigger>\r\n"
                    << L"      <Enabled>true</Enabled>\r\n";
                if (!userId.empty())
                    xml << L"      <UserId>" << xmlEscape(userId) << L"</UserId>\r\n";
                xml << L"    </LogonTrigger>\r\n"
                    << L"  </Triggers>\r\n"
                    << L"  <Principals>\r\n"
                    << L"    <Principal id=\"Author\">\r\n"
                    << L"      <LogonType>InteractiveToken</LogonType>\r\n"
                    << L"      <RunLevel>HighestAvailable</RunLevel>\r\n"
                    << L"    </Principal>\r\n"
                    << L"  </Principals>\r\n"
                    << L"  <Settings>\r\n"
                    << L"    <MultipleInstancesPolicy>IgnoreNew</MultipleInstancesPolicy>\r\n"
                    << L"    <DisallowStartIfOnBatteries>false</DisallowStartIfOnBatteries>\r\n"
                    << L"    <StopIfGoingOnBatteries>false</StopIfGoingOnBatteries>\r\n"
                    << L"    <AllowHardTerminate>true</AllowHardTerminate>\r\n"
                    << L"    <StartWhenAvailable>true</StartWhenAvailable>\r\n"
                    << L"    <RunOnlyIfNetworkAvailable>false</RunOnlyIfNetworkAvailable>\r\n"
                    << L"    <AllowStartOnDemand>true</AllowStartOnDemand>\r\n"
                    << L"    <Enabled>true</Enabled>\r\n"
                    << L"    <Hidden>false</Hidden>\r\n"
                    << L"    <ExecutionTimeLimit>PT0S</ExecutionTimeLimit>\r\n"
                    << L"    <Priority>7</Priority>\r\n"
                    << L"  </Settings>\r\n"
                    << L"  <Actions Context=\"Author\">\r\n"
                    << L"    <Exec>\r\n"
                    << L"      <Command>" << xmlEscape(exeStr) << L"</Command>\r\n"
                    << L"      <Arguments>--minimized</Arguments>\r\n"
                    << L"      <WorkingDirectory>" << xmlEscape(workDir) << L"</WorkingDirectory>\r\n"
                    << L"    </Exec>\r\n"
                    << L"  </Actions>\r\n"
                    << L"</Task>\r\n";
                std::wstring wxml = xml.str();
                // Write UTF-16 LE with BOM as expected by schtasks /XML
                const unsigned char bom[2] = { 0xFF, 0xFE };
                xf.write(reinterpret_cast<const char*>(bom), 2);
                xf.write(reinterpret_cast<const char*>(wxml.data()), static_cast<std::streamsize>(wxml.size() * sizeof(wchar_t)));
            }

            bool taskOk = runHiddenProcess(L"schtasks.exe /Create /TN \"DittoFluent\" /XML \"" + xmlPath + L"\" /F");
            DeleteFileW(xmlPath.c_str());
            if (taskOk)
            {
                // Avoid double-launch from standard Run key
                removeRegRun();
                return true;
            }
            return false;
        }

        // Standard (non-elevated) startup via HKCU\Run
        removeScheduledTask();
        HKEY hKey = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Run",
            0, KEY_SET_VALUE, &hKey) != ERROR_SUCCESS)
            return false;

        std::wstring cmd = L"\"" + exeStr + L"\" --minimized";
        bool ok = RegSetValueExW(hKey, L"DittoFluent", 0, REG_SZ,
            reinterpret_cast<const BYTE*>(cmd.c_str()),
            static_cast<DWORD>((cmd.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
        RegCloseKey(hKey);
        return ok;
    }

    namespace
    {
        bool MatchesExeInList(const std::wstring& exeName, const std::wstring& semicolonList)
        {
            if (exeName.empty() || semicolonList.empty()) return false;
            auto target = ToLower(exeName);
            std::wstringstream ss(semicolonList);
            std::wstring token;
            while (std::getline(ss, token, L';'))
            {
                auto trimmed = ToLower(Trim(token));
                if (!trimmed.empty() && trimmed == target)
                    return true;
            }
            return false;
        }
    }

    bool SettingsManager::IsProcessExcluded(const std::wstring& exeName) const
    {
        return MatchesExeInList(exeName, m_settings.excludedApps);
    }

    bool SettingsManager::ShouldUseShiftInsert(const std::wstring& exeName) const
    {
        return MatchesExeInList(exeName, m_settings.shiftInsertApps);
    }

    bool SettingsManager::ShouldForcePlainText(const std::wstring& exeName) const
    {
        return MatchesExeInList(exeName, m_settings.plainTextApps);
    }

    std::wstring SettingsManager::MatchAutoGroupRule(const std::wstring& exeName) const
    {
        if (exeName.empty() || m_settings.autoGroupRules.empty()) return {};
        auto target = ToLower(exeName);
        std::wstringstream ss(m_settings.autoGroupRules);
        std::wstring entry;
        while (std::getline(ss, entry, L';'))
        {
            auto eq = entry.find(L'=');
            if (eq == std::wstring::npos) continue;
            auto ruleExe = ToLower(Trim(entry.substr(0, eq)));
            auto groupName = Trim(entry.substr(eq + 1));
            if (!ruleExe.empty() && !groupName.empty() && ruleExe == target)
                return groupName;
        }
        return {};
    }

    void SettingsManager::ResetShortcutsToDefaults()
    {
        AppSettings defaults;
        m_settings.leftClickAction = defaults.leftClickAction;
        m_settings.doubleClickAction = defaults.doubleClickAction;
        m_settings.middleClickAction = defaults.middleClickAction;
        m_settings.kbPaste = defaults.kbPaste;
        m_settings.kbPastePlain = defaults.kbPastePlain;
        m_settings.kbContextualPaste = defaults.kbContextualPaste;
        m_settings.kbTogglePreview = defaults.kbTogglePreview;
        m_settings.kbTogglePin = defaults.kbTogglePin;
        m_settings.kbEditClip = defaults.kbEditClip;
        m_settings.kbDeleteClip = defaults.kbDeleteClip;
        m_settings.kbFocusSearch = defaults.kbFocusSearch;
        m_settings.kbOpenSettings = defaults.kbOpenSettings;
        m_settings.kbAddToQueue = defaults.kbAddToQueue;
        m_settings.kbOcrImage = defaults.kbOcrImage;
        m_settings.kbNewGroup = defaults.kbNewGroup;
    }

    int64_t SettingsManager::UpdateIntervalSeconds(UpdateCheckFrequency freq)
    {
        switch (freq)
        {
        case UpdateCheckFrequency::Daily:       return 86400LL;
        case UpdateCheckFrequency::Every3Days:  return 86400LL * 3;
        case UpdateCheckFrequency::Weekly:      return 86400LL * 7;
        case UpdateCheckFrequency::Every2Weeks: return 86400LL * 14;
        case UpdateCheckFrequency::Monthly:     return 86400LL * 30;
        case UpdateCheckFrequency::ManualOnly:
        default:                                return 0LL;
        }
    }

    std::wstring SettingsManager::FormatHotkeyDisplay(uint32_t mods, uint32_t vk)
    {
        if (vk == 0) return L"Disabled";
        std::wstring out;
        if (mods & MOD_CONTROL) out += L"Ctrl + ";
        if (mods & MOD_ALT) out += L"Alt + ";
        if (mods & MOD_SHIFT) out += L"Shift + ";
        if (mods & MOD_WIN) out += L"Win + ";

        if (vk == VK_OEM_3) out += L"`";
        else if (vk == VK_RETURN) out += L"Enter";
        else if (vk == VK_SPACE) out += L"Space";
        else if (vk == VK_DELETE) out += L"Delete";
        else if (vk == VK_BACK) out += L"Backspace";
        else if (vk == VK_TAB) out += L"Tab";
        else if (vk == VK_OEM_COMMA) out += L",";
        else if (vk == VK_OEM_PERIOD) out += L".";
        else if (vk >= 'A' && vk <= 'Z') out += static_cast<wchar_t>(vk);
        else if (vk >= '0' && vk <= '9') out += static_cast<wchar_t>(vk);
        else if (vk >= VK_F1 && vk <= VK_F12) out += L"F" + std::to_wstring(vk - VK_F1 + 1);
        else
        {
            UINT scan = MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
            wchar_t name[64]{};
            if (GetKeyNameTextW(static_cast<LONG>(scan << 16), name, 64) > 0)
            {
                out += name;
            }
            else
            {
                out += L"Key " + std::to_wstring(vk);
            }
        }
        return out;
    }
}
