#pragma once

#include "Models/ClipModels.h"
#include <string>
#include <vector>

namespace DittoFluent::Core
{
    class SettingsManager
    {
    public:
        SettingsManager();

        void Load();
        void Save() const;

        AppSettings& Settings() noexcept { return m_settings; }
        const AppSettings& Settings() const noexcept { return m_settings; }

        std::wstring DataDirectory() const;
        std::wstring BackupsDirectory() const;
        std::wstring DatabasePath() const;
        std::wstring SettingsPath() const;
        bool IsPortableMode() const noexcept { return m_isPortable; }
        std::wstring DetectClassicDittoDbPath() const;

        bool ApplyStartupRegistration(bool enable, bool elevated = false) const;
        bool ImportClassicDittoSettings();
        bool IsProcessExcluded(const std::wstring& exeName) const;
        bool ShouldUseShiftInsert(const std::wstring& exeName) const;
        bool ShouldForcePlainText(const std::wstring& exeName) const;
        std::wstring MatchAutoGroupRule(const std::wstring& exeName) const;
        void ResetShortcutsToDefaults();

        static std::wstring FormatHotkeyDisplay(uint32_t mods, uint32_t vk);
        static void DecodeDittoHotkeyWord(uint32_t dittoWord, uint32_t& outMods, uint32_t& outVk);
        static int64_t UpdateIntervalSeconds(UpdateCheckFrequency freq);

    private:
        AppSettings m_settings;
        std::wstring m_dataDir;
        bool m_isPortable = false;
    };
}
