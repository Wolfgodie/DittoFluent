#pragma once

#include "Models/ClipModels.h"
#include <cstdint>
#include <string>
#include <vector>

namespace DittoFluent::Core
{
    class TextTransforms
    {
    public:
        // Dynamic snippet templates: {{date}}, {{time}}, {{datetime}}, {{iso_date}}, {{year}}, {{uuid}}, {{clipboard}}
        static bool HasSnippetVariables(const std::wstring& text);
        static std::wstring ExpandSnippetVariables(const std::wstring& input, const std::wstring& currentClipboard = L"");

        // All 15 text transforms (Trim, Case, JSON, Base64, URL, Sort/Dedupe, Strip blank lines)
        static std::wstring ApplyTransform(const std::wstring& input, PasteTransform transform);

        // Friendly Windows application name resolver (e.g., "Code.exe" -> "Visual Studio Code")
        static std::wstring FriendlyAppName(const std::wstring& exeName);

        // Cached 16x16 app icon PNG bytes for UI display (safe on COM-initialized worker threads)
        static bool GetAppIconPng(const std::wstring& exeName, std::vector<uint8_t>& outPng);

        // Writes PNG bytes to a temporary file suitable for CF_HDROP ("Copy Image as File")
        static std::wstring WriteTempImageFile(const std::vector<uint8_t>& pngBytes, int64_t clipId);

        // Base64 helpers (also used for portable JSON bundle export/import)
        static std::string Base64EncodeBytes(const uint8_t* data, size_t len);
        static std::vector<uint8_t> Base64DecodeBytes(const std::string& b64);
    };
}
