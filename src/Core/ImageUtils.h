#pragma once

#include <cstdint>
#include <vector>
#include <list>
#include <unordered_map>
#include <mutex>

namespace DittoFluent::Core
{
    struct DecodedImageInfo
    {
        int width = 0;
        int height = 0;
        std::vector<uint8_t> pngBytes;
    };

    class ImageUtils
    {
    public:
        // Converts a raw Windows CF_DIB (BITMAPINFOHEADER + pixels) into a compressed PNG + dimensions.
        static bool DibToPng(const uint8_t* dibData, size_t dibSize, DecodedImageInfo& outInfo);

        // Decodes PNG or CF_DIB into a small PNG thumbnail (max height/width) via WIC for ultra-low RAM display.
        static bool MakeThumbnailPng(
            const uint8_t* rawData,
            size_t rawSize,
            bool isDib,
            uint32_t maxDim,
            DecodedImageInfo& outThumb,
            int* outOrigW = nullptr,
            int* outOrigH = nullptr);

        // Decodes PNG bytes back to CF_DIB bytes for pasting into legacy Win32 apps alongside PNG format.
        static bool PngToDib(const uint8_t* pngData, size_t pngSize, std::vector<uint8_t>& outDib);

        // Reads original dimensions from PNG header (fast 24-byte check, zero decode!) or DIB header.
        static bool PeekDimensions(const uint8_t* data, size_t size, bool isDib, int& width, int& height);

        // Encodes top-down 32bpp BGRA pixel buffer to PNG bytes via WIC.
        static bool EncodeBgraToPng(uint32_t width, uint32_t height, const uint8_t* bgraPixels, std::vector<uint8_t>& outPng);

        // Native WIC Screenshot Quick-Edit operations (zero external dependencies)
        static bool RotatePng90(const std::vector<uint8_t>& pngBytes, bool clockwise, std::vector<uint8_t>& outPng, int& outW, int& outH);
        static bool CropPng(const std::vector<uint8_t>& pngBytes, double normX, double normY, double normW, double normH, std::vector<uint8_t>& outPng, int& outW, int& outH);
        static bool BlurRectPng(const std::vector<uint8_t>& pngBytes, double normX, double normY, double normW, double normH, int blockSize, std::vector<uint8_t>& outPng);

        // Enhanced OCR Preprocessing: 2x-3x upscale, auto dark-mode inversion, contrast stretch,
        // unsharp-mask sharpening, optional high-contrast binarize pass, and 24px white edge padding.
        static bool PreprocessForOcr(
            const std::vector<uint8_t>& rawBytes,
            bool isDib,
            bool highContrastBinarize,
            std::vector<uint8_t>& outPng,
            bool* outWasDarkInverted = nullptr);
    };

    // Bounded LRU thumbnail cache (stores tiny pre-scaled PNG bytes, capped by entry count & bytes)
    class ThumbnailCache
    {
    public:
        explicit ThumbnailCache(size_t maxEntries = 48, size_t maxBytes = 8 * 1024 * 1024);

        bool TryGet(int64_t clipId, std::vector<uint8_t>& outPng);
        void Put(int64_t clipId, std::vector<uint8_t> pngBytes);
        void Clear();
        int Count() const;

    private:
        struct Entry
        {
            int64_t id;
            std::vector<uint8_t> bytes;
        };

        size_t m_maxEntries;
        size_t m_maxBytes;
        size_t m_currentBytes = 0;
        mutable std::mutex m_mutex;
        std::list<Entry> m_lru;
        std::unordered_map<int64_t, std::list<Entry>::iterator> m_map;
    };
}
