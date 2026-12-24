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
        // Dynamic snippet templates: {{date}}, {{time}}, {{datetime}}, {{iso_date}}, {{year}}, {{uuid}}, {{clipboard}}, {{input:Label}}
        static bool HasSnippetVariables(const std::wstring& text);
        static std::wstring ExpandSnippetVariables(const std::wstring& input, const std::wstring& currentClipboard = L"");
        static std::vector<std::wstring> FindInteractivePrompts(const std::wstring& text);
        static std::wstring ApplyInteractivePrompts(const std::wstring& input, const std::vector<std::pair<std::wstring, std::wstring>>& values);

        // Text, URL & Color transforms
        static std::wstring ApplyTransform(const std::wstring& input, PasteTransform transform);
        static std::wstring StripUrlTrackingParams(const std::wstring& rawUrl);
        static std::wstring FormatMarkdownLink(const std::wstring& rawUrl);
        static std::wstring FormatColorHex(uint8_t r, uint8_t g, uint8_t b);
        static std::wstring FormatColorRgb(uint8_t r, uint8_t g, uint8_t b);
        static std::wstring FormatColorHsl(uint8_t r, uint8_t g, uint8_t b);
        static std::wstring BytesToBase64DataUri(const std::vector<uint8_t>& bytes, const std::wstring& mimeType = L"image/png");

        // Friendly Windows application name resolver (e.g., "Code.exe" -> "Visual Studio Code")
        static std::wstring FriendlyAppName(const std::wstring& exeName);

        // Cached 16x16 app icon PNG bytes for UI display (safe on COM-initialized worker threads)
        static bool GetAppIconPng(const std::wstring& exeName, std::vector<uint8_t>& outPng);
        static void ClearAppIconCache();

        // Writes PNG bytes to a temporary file suitable for CF_HDROP ("Copy Image as File")
        static std::wstring WriteTempImageFile(const std::vector<uint8_t>& pngBytes, int64_t clipId);
        static void CleanupTempImageFiles();

        // Base64 helpers (also used for portable JSON bundle export/import)
        static std::string Base64EncodeBytes(const uint8_t* data, size_t len);
        static std::vector<uint8_t> Base64DecodeBytes(const std::string& b64);
    };
}
