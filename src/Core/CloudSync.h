#pragma once

#include "Core/Database.h"
#include <cstdint>
#include <string>
#include <vector>

namespace DittoFluent::Core
{
    struct CloudSyncResult
    {
        bool ok = false;
        int exportedCount = 0;
        int importedCount = 0;
        std::wstring statusMessage;
    };

    // Zero-server, passphrase-encrypted multi-PC clipboard sync via any local synced folder
    // (OneDrive, Dropbox, Google Drive, Syncthing, SMB). Uses Windows CNG AES-256-GCM + PBKDF2-SHA256.
    class CloudSync
    {
    public:
        static CloudSyncResult SyncFolder(
            Database& db,
            const std::wstring& folderPath,
            const std::wstring& passphrase,
            int maxExportClips = 40);

        // Low-level authenticated encryption helpers (exposed for unit tests)
        static bool EncryptAesGcm(
            const std::vector<uint8_t>& plaintext,
            const std::wstring& passphrase,
            std::vector<uint8_t>& outBlob);

        static bool DecryptAesGcm(
            const std::vector<uint8_t>& blob,
            const std::wstring& passphrase,
            std::vector<uint8_t>& outPlaintext);

        static std::wstring GetMachineSyncId();
    };
}
