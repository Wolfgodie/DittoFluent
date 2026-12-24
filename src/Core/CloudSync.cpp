#include "pch.h"
#include "Core/CloudSync.h"
#include "Core/StringUtils.h"
#include "Core/TextTransforms.h"

#include <bcrypt.h>
#include <algorithm>
#include <cstring>
#include <cwctype>
#include <fstream>
#include <sstream>
#include <unordered_set>

#pragma comment(lib, "bcrypt.lib")

namespace DittoFluent::Core
{
    namespace
    {
        constexpr uint8_t kSyncMagic[4] = { 'D', 'F', 'S', '1' };
        constexpr size_t kSaltLen = 16;
        constexpr size_t kNonceLen = 12;
        constexpr size_t kTagLen = 16;
        constexpr size_t kKeyLen = 32; // AES-256
        constexpr ULONGLONG kPbkdf2Iterations = 100000;

        bool DeriveKey(const std::wstring& passphrase, const uint8_t* salt, size_t saltLen, uint8_t outKey[kKeyLen])
        {
            std::string pw = WideToUtf8(passphrase);
            if (pw.empty()) return false;

            BCRYPT_ALG_HANDLE hPrf = nullptr;
            if (BCryptOpenAlgorithmProvider(&hPrf, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) != 0)
                return false;

            NTSTATUS st = BCryptDeriveKeyPBKDF2(
                hPrf,
                reinterpret_cast<PUCHAR>(pw.data()),
                static_cast<ULONG>(pw.size()),
                const_cast<PUCHAR>(salt),
                static_cast<ULONG>(saltLen),
                kPbkdf2Iterations,
                outKey,
                static_cast<ULONG>(kKeyLen),
                0);

            BCryptCloseAlgorithmProvider(hPrf, 0);
            SecureZeroMemory(pw.data(), pw.size());
            return st == 0;
        }

        void AppendU32(std::vector<uint8_t>& buf, uint32_t v)
        {
            buf.push_back(static_cast<uint8_t>(v & 0xFF));
            buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
            buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
            buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
        }

        void AppendU64(std::vector<uint8_t>& buf, uint64_t v)
        {
            for (int i = 0; i < 8; ++i) buf.push_back(static_cast<uint8_t>((v >> (i * 8)) & 0xFF));
        }

        bool ReadU32(const std::vector<uint8_t>& buf, size_t& pos, uint32_t& out)
        {
            if (pos + 4 > buf.size()) return false;
            out = static_cast<uint32_t>(buf[pos]) |
                  (static_cast<uint32_t>(buf[pos + 1]) << 8) |
                  (static_cast<uint32_t>(buf[pos + 2]) << 16) |
                  (static_cast<uint32_t>(buf[pos + 3]) << 24);
            pos += 4;
            return true;
        }

        bool ReadU64(const std::vector<uint8_t>& buf, size_t& pos, uint64_t& out)
        {
            if (pos + 8 > buf.size()) return false;
            out = 0;
            for (int i = 0; i < 8; ++i) out |= (static_cast<uint64_t>(buf[pos + i]) << (i * 8));
            pos += 8;
            return true;
        }

        void AppendStr(std::vector<uint8_t>& buf, const std::wstring& s)
        {
            std::string u = WideToUtf8(s);
            AppendU32(buf, static_cast<uint32_t>(u.size()));
            buf.insert(buf.end(), u.begin(), u.end());
        }

        bool ReadStr(const std::vector<uint8_t>& buf, size_t& pos, std::wstring& out)
        {
            uint32_t len = 0;
            if (!ReadU32(buf, pos, len) || pos + len > buf.size() || len > 4 * 1024 * 1024)
                return false;
            out = Utf8ToWide(reinterpret_cast<const char*>(buf.data() + pos), static_cast<int>(len));
            pos += len;
            return true;
        }
    }

    std::wstring CloudSync::GetMachineSyncId()
    {
        wchar_t comp[MAX_COMPUTERNAME_LENGTH + 1]{};
        DWORD sz = MAX_COMPUTERNAME_LENGTH + 1;
        std::wstring raw = GetComputerNameW(comp, &sz) ? std::wstring(comp, sz) : L"PC";
        std::wstring clean;
        for (wchar_t c : raw)
        {
            if (std::iswalnum(c) || c == L'-' || c == L'_') clean.push_back(c);
        }
        return clean.empty() ? L"PC" : clean;
    }

    bool CloudSync::EncryptAesGcm(
        const std::vector<uint8_t>& plaintext,
        const std::wstring& passphrase,
        std::vector<uint8_t>& outBlob)
    {
        if (passphrase.empty()) return false;

        uint8_t salt[kSaltLen]{};
        uint8_t nonce[kNonceLen]{};
        uint8_t tag[kTagLen]{};
        uint8_t key[kKeyLen]{};

        if (BCryptGenRandom(nullptr, salt, kSaltLen, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return false;
        if (BCryptGenRandom(nullptr, nonce, kNonceLen, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return false;
        if (!DeriveKey(passphrase, salt, kSaltLen, key)) return false;

        BCRYPT_ALG_HANDLE hAlg = nullptr;
        BCRYPT_KEY_HANDLE hKey = nullptr;
        bool ok = false;

        if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0) == 0)
        {
            if (BCryptSetProperty(hAlg, BCRYPT_CHAINING_MODE,
                reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_GCM)), 0) == 0 &&
                BCryptGenerateSymmetricKey(hAlg, &hKey, nullptr, 0, key, kKeyLen, 0) == 0)
            {
                BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO authInfo;
                BCRYPT_INIT_AUTH_MODE_INFO(authInfo);
                authInfo.pbNonce = nonce;
                authInfo.cbNonce = kNonceLen;
                authInfo.pbAuthData = const_cast<uint8_t*>(kSyncMagic);
                authInfo.cbAuthData = sizeof(kSyncMagic);
                authInfo.pbTag = tag;
                authInfo.cbTag = kTagLen;

                std::vector<uint8_t> cipher(plaintext.size());
                ULONG cbResult = 0;
                NTSTATUS st = BCryptEncrypt(
                    hKey,
                    const_cast<PUCHAR>(plaintext.data()),
                    static_cast<ULONG>(plaintext.size()),
                    &authInfo,
                    nullptr, 0,
                    cipher.data(),
                    static_cast<ULONG>(cipher.size()),
                    &cbResult,
                    0);
                if (st == 0)
                {
                    outBlob.clear();
                    outBlob.reserve(sizeof(kSyncMagic) + kSaltLen + kNonceLen + kTagLen + cbResult);
                    outBlob.insert(outBlob.end(), kSyncMagic, kSyncMagic + sizeof(kSyncMagic));
                    outBlob.insert(outBlob.end(), salt, salt + kSaltLen);
                    outBlob.insert(outBlob.end(), nonce, nonce + kNonceLen);
                    outBlob.insert(outBlob.end(), tag, tag + kTagLen);
                    outBlob.insert(outBlob.end(), cipher.begin(), cipher.begin() + cbResult);
                    ok = true;
                }
            }
            if (hKey) BCryptDestroyKey(hKey);
            BCryptCloseAlgorithmProvider(hAlg, 0);
        }

        SecureZeroMemory(key, sizeof(key));
        return ok;
    }

    bool CloudSync::DecryptAesGcm(
        const std::vector<uint8_t>& blob,
        const std::wstring& passphrase,
        std::vector<uint8_t>& outPlaintext)
    {
        constexpr size_t headerSize = sizeof(kSyncMagic) + kSaltLen + kNonceLen + kTagLen;
        if (passphrase.empty() || blob.size() < headerSize) return false;
        if (std::memcmp(blob.data(), kSyncMagic, sizeof(kSyncMagic)) != 0) return false;

        const uint8_t* salt = blob.data() + sizeof(kSyncMagic);
        const uint8_t* nonce = salt + kSaltLen;
        const uint8_t* tag = nonce + kNonceLen;
        const uint8_t* cipher = tag + kTagLen;
        size_t cipherLen = blob.size() - headerSize;

        uint8_t key[kKeyLen]{};
        if (!DeriveKey(passphrase, salt, kSaltLen, key)) return false;

        BCRYPT_ALG_HANDLE hAlg = nullptr;
        BCRYPT_KEY_HANDLE hKey = nullptr;
        bool ok = false;

        if (BCryptOpenAlgorithmProvider(&hAlg, BCRYPT_AES_ALGORITHM, nullptr, 0) == 0)
        {
            if (BCryptSetProperty(hAlg, BCRYPT_CHAINING_MODE,
                reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(BCRYPT_CHAIN_MODE_GCM)),
                static_cast<ULONG>(sizeof(BCRYPT_CHAIN_MODE_GCM)), 0) == 0 &&
                BCryptGenerateSymmetricKey(hAlg, &hKey, nullptr, 0, key, kKeyLen, 0) == 0)
            {
                BCRYPT_AUTHENTICATED_CIPHER_MODE_INFO authInfo;
                BCRYPT_INIT_AUTH_MODE_INFO(authInfo);
                authInfo.pbNonce = const_cast<PUCHAR>(nonce);
                authInfo.cbNonce = kNonceLen;
                authInfo.pbAuthData = const_cast<uint8_t*>(kSyncMagic);
                authInfo.cbAuthData = sizeof(kSyncMagic);
                authInfo.pbTag = const_cast<PUCHAR>(tag);
                authInfo.cbTag = kTagLen;

                outPlaintext.resize(cipherLen);
                ULONG cbResult = 0;
                NTSTATUS st = BCryptDecrypt(
                    hKey,
                    const_cast<PUCHAR>(cipher),
                    static_cast<ULONG>(cipherLen),
                    &authInfo,
                    nullptr, 0,
                    outPlaintext.data(),
                    static_cast<ULONG>(outPlaintext.size()),
                    &cbResult,
                    0);
                if (st == 0)
                {
                    outPlaintext.resize(cbResult);
                    ok = true;
                }
                else
                {
                    outPlaintext.clear();
                }
            }
            if (hKey) BCryptDestroyKey(hKey);
            BCryptCloseAlgorithmProvider(hAlg, 0);
        }

        SecureZeroMemory(key, sizeof(key));
        return ok;
    }

    CloudSyncResult CloudSync::SyncFolder(
        Database& db,
        const std::wstring& folderPath,
        const std::wstring& passphrase,
        int maxExportClips)
    {
        CloudSyncResult res;
        if (folderPath.empty() || passphrase.empty())
        {
            res.statusMessage = L"Configure a sync folder and passphrase first.";
            return res;
        }
        DWORD attrs = GetFileAttributesW(folderPath.c_str());
        if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
        {
            res.statusMessage = L"Sync folder does not exist.";
            return res;
        }

        std::wstring myId = GetMachineSyncId();
        std::wstring myFileName = L"dittofluent-sync-" + myId + L".dfsync";

        // 1. Gather existing CRCs so peer imports deduplicate cleanly
        auto allMeta = db.LoadAllMetadata();
        std::unordered_set<uint32_t> existingCrcs;
        for (const auto& m : allMeta)
            if (!m.isGroup && m.crc != 0) existingCrcs.insert(m.crc);

        // 2. Serialize up to maxExportClips recent non-ephemeral, non-burn text/snippet clips (<= 256 KB each)
        std::vector<uint8_t> payload;
        AppendU32(payload, 1); // format version 1
        std::vector<size_t> toExport;
        for (size_t i = 0; i < allMeta.size() && static_cast<int>(toExport.size()) < maxExportClips; ++i)
        {
            const auto& m = allMeta[i];
            if (m.isGroup || m.isEphemeral || m.burnAfterPaste) continue;
            if (m.kind == ClipKind::Image || m.kind == ClipKind::Files) continue;
            if (m.totalBytes > 256 * 1024) continue;
            toExport.push_back(i);
        }
        AppendU32(payload, static_cast<uint32_t>(toExport.size()));
        for (size_t idx : toExport)
        {
            const auto& m = allMeta[idx];
            std::wstring text = db.GetClipPlainText(m.id);
            AppendU64(payload, static_cast<uint64_t>(m.createdEpoch));
            AppendU32(payload, m.crc);
            AppendU32(payload, (m.isPinned ? 1u : 0u) | (m.isLocked ? 2u : 0u));
            AppendStr(payload, m.title);
            AppendStr(payload, text);
            AppendStr(payload, m.quickPasteText);
            AppendStr(payload, m.sourceApp);
            AppendStr(payload, m.colorTag);
            res.exportedCount++;
        }

        // Encrypt & atomically write local machine delta file
        std::vector<uint8_t> encrypted;
        if (!EncryptAesGcm(payload, passphrase, encrypted))
        {
            res.statusMessage = L"Encryption failed.";
            return res;
        }
        std::wstring dstPath = folderPath + L"\\" + myFileName;
        std::wstring tmpPath = dstPath + L".tmp";
        {
            std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
            if (!out.is_open())
            {
                res.statusMessage = L"Could not write to sync folder.";
                return res;
            }
            out.write(reinterpret_cast<const char*>(encrypted.data()), static_cast<std::streamsize>(encrypted.size()));
        }
        MoveFileExW(tmpPath.c_str(), dstPath.c_str(), MOVEFILE_REPLACE_EXISTING);

        // 3. Import peer delta files (dittofluent-sync-*.dfsync except our own)
        std::wstring pattern = folderPath + L"\\dittofluent-sync-*.dfsync";
        WIN32_FIND_DATAW fd{};
        HANDLE hFind = FindFirstFileW(pattern.c_str(), &fd);
        int decryptFailures = 0;
        if (hFind != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                std::wstring fname = fd.cFileName;
                if (_wcsicmp(fname.c_str(), myFileName.c_str()) == 0) continue;

                std::wstring peerPath = folderPath + L"\\" + fname;
                std::ifstream in(peerPath, std::ios::binary);
                if (!in.is_open()) continue;
                std::vector<uint8_t> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                std::vector<uint8_t> plain;
                if (!DecryptAesGcm(raw, passphrase, plain))
                {
                    decryptFailures++;
                    continue;
                }

                size_t pos = 0;
                uint32_t ver = 0, count = 0;
                if (!ReadU32(plain, pos, ver) || ver != 1 || !ReadU32(plain, pos, count))
                    continue;

                for (uint32_t i = 0; i < count && i < 200; ++i)
                {
                    uint64_t created = 0;
                    uint32_t crc = 0, flags = 0;
                    std::wstring title, text, qp, app, tag;
                    if (!ReadU64(plain, pos, created) || !ReadU32(plain, pos, crc) || !ReadU32(plain, pos, flags) ||
                        !ReadStr(plain, pos, title) || !ReadStr(plain, pos, text) ||
                        !ReadStr(plain, pos, qp) || !ReadStr(plain, pos, app) || !ReadStr(plain, pos, tag))
                        break;

                    if (text.empty()) continue;
                    size_t byteLen = (text.size() + 1) * sizeof(wchar_t);
                    if (crc == 0)
                        crc = Database::ComputeCrc32(reinterpret_cast<const uint8_t*>(text.c_str()), byteLen);
                    if (existingCrcs.count(crc)) continue;

                    ClipMeta meta;
                    meta.createdEpoch = static_cast<int64_t>(created);
                    meta.clipOrder = static_cast<double>(created);
                    meta.isPinned = (flags & 1u) != 0;
                    meta.isLocked = (flags & 2u) != 0;
                    meta.stickyOrder = meta.isPinned ? static_cast<double>(created) : 0.0;
                    meta.crc = crc;
                    meta.totalBytes = static_cast<int64_t>(byteLen);
                    meta.title = title.empty() ? Database::MakePreviewTitle(text) : title;
                    meta.quickPasteText = qp;
                    meta.formatsSummary = L"CF_UNICODETEXT";
                    meta.sourceApp = app.empty() ? L"Synced" : app;
                    meta.colorTag = tag;

                    ClipFormatBlob blob;
                    blob.formatName = L"CF_UNICODETEXT";
                    blob.data.resize(byteLen);
                    std::memcpy(blob.data.data(), text.c_str(), byteLen);

                    if (db.RestoreClip(meta, { blob }) > 0)
                    {
                        existingCrcs.insert(crc);
                        res.importedCount++;
                    }
                }
            } while (FindNextFileW(hFind, &fd));
            FindClose(hFind);
        }

        res.ok = true;
        if (decryptFailures > 0)
            res.statusMessage = L"Synced (" + std::to_wstring(res.importedCount) + L" imported, " + std::to_wstring(decryptFailures) + L" peer file(s) had a different passphrase).";
        else
            res.statusMessage = L"Synced " + std::to_wstring(res.exportedCount) + L" local clip(s), imported " + std::to_wstring(res.importedCount) + L" peer clip(s).";
        return res;
    }
}
