#include "pch.h"
#include "Core/ImageUtils.h"

#include <wincodec.h>
#include <shlwapi.h>
#include <cstring>
#include <algorithm>

#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "shlwapi.lib")

namespace DittoFluent::Core
{
    namespace
    {
        winrt::com_ptr<IWICImagingFactory> CreateWicFactory()
        {
            winrt::com_ptr<IWICImagingFactory> factory;
            CoCreateInstance(CLSID_WICImagingFactory2, nullptr, CLSCTX_INPROC_SERVER,
                IID_PPV_ARGS(factory.put()));
            if (!factory)
            {
                CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                    IID_PPV_ARGS(factory.put()));
            }
            return factory;
        }

        // Prepend 14-byte BITMAPFILEHEADER so WIC BMP decoder can decode CF_DIB natively
        std::vector<uint8_t> WrapDibAsBmp(const uint8_t* dibData, size_t dibSize)
        {
            if (!dibData || dibSize < sizeof(BITMAPINFOHEADER)) return {};

            BITMAPINFOHEADER bih{};
            std::memcpy(&bih, dibData, sizeof(BITMAPINFOHEADER));
            if (bih.biSize < sizeof(BITMAPINFOHEADER) || bih.biSize > dibSize) return {};

            DWORD colorTableBytes = 0;
            if (bih.biBitCount <= 8)
            {
                DWORD colors = bih.biClrUsed ? bih.biClrUsed : (1u << bih.biBitCount);
                colorTableBytes = colors * sizeof(RGBQUAD);
            }
            else if (bih.biCompression == BI_BITFIELDS && bih.biSize == sizeof(BITMAPINFOHEADER))
            {
                colorTableBytes = 3 * sizeof(DWORD);
            }

            BITMAPFILEHEADER bfh{};
            bfh.bfType = 0x4D42; // 'BM'
            bfh.bfSize = static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + dibSize);
            bfh.bfOffBits = static_cast<DWORD>(sizeof(BITMAPFILEHEADER) + bih.biSize + colorTableBytes);

            std::vector<uint8_t> bmp(sizeof(BITMAPFILEHEADER) + dibSize);
            std::memcpy(bmp.data(), &bfh, sizeof(BITMAPFILEHEADER));
            std::memcpy(bmp.data() + sizeof(BITMAPFILEHEADER), dibData, dibSize);
            return bmp;
        }

        bool EncodeSourceToPng(IWICImagingFactory* factory, IWICBitmapSource* source, std::vector<uint8_t>& outPng)
        {
            winrt::com_ptr<IStream> memStream;
            memStream.attach(SHCreateMemStream(nullptr, 0));
            if (!memStream) return false;

            winrt::com_ptr<IWICBitmapEncoder> encoder;
            if (FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, encoder.put()))) return false;
            if (FAILED(encoder->Initialize(memStream.get(), WICBitmapEncoderNoCache))) return false;

            winrt::com_ptr<IWICBitmapFrameEncode> frame;
            if (FAILED(encoder->CreateNewFrame(frame.put(), nullptr))) return false;
            if (FAILED(frame->Initialize(nullptr))) return false;

            UINT w = 0, h = 0;
            source->GetSize(&w, &h);
            frame->SetSize(w, h);

            WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
            frame->SetPixelFormat(&fmt);
            if (FAILED(frame->WriteSource(source, nullptr))) return false;
            if (FAILED(frame->Commit())) return false;
            if (FAILED(encoder->Commit())) return false;

            STATSTG stat{};
            if (FAILED(memStream->Stat(&stat, STATFLAG_NONAME))) return false;
            size_t total = static_cast<size_t>(stat.cbSize.QuadPart);
            if (total == 0) return false;

            LARGE_INTEGER zero{};
            memStream->Seek(zero, STREAM_SEEK_SET, nullptr);
            outPng.resize(total);
            ULONG read = 0;
            return SUCCEEDED(memStream->Read(outPng.data(), static_cast<ULONG>(total), &read)) && read == total;
        }
    }

    bool ImageUtils::PeekDimensions(const uint8_t* data, size_t size, bool isDib, int& width, int& height)
    {
        width = 0;
        height = 0;
        if (!data) return false;

        if (!isDib && size >= 24 &&
            data[0] == 0x89 && data[1] == 0x50 && data[2] == 0x4E && data[3] == 0x47)
        {
            // PNG IHDR big-endian width/height at offsets 16..23
            width = (data[16] << 24) | (data[17] << 16) | (data[18] << 8) | data[19];
            height = (data[20] << 24) | (data[21] << 16) | (data[22] << 8) | data[23];
            return width > 0 && height > 0;
        }

        if (isDib && size >= sizeof(BITMAPINFOHEADER))
        {
            BITMAPINFOHEADER bih{};
            std::memcpy(&bih, data, sizeof(BITMAPINFOHEADER));
            width = bih.biWidth;
            height = bih.biHeight < 0 ? -bih.biHeight : bih.biHeight;
            return width > 0 && height > 0;
        }

        return false;
    }

    bool ImageUtils::DibToPng(const uint8_t* dibData, size_t dibSize, DecodedImageInfo& outInfo)
    {
        auto bmp = WrapDibAsBmp(dibData, dibSize);
        if (bmp.empty()) return false;

        auto factory = CreateWicFactory();
        if (!factory) return false;

        winrt::com_ptr<IWICStream> stream;
        if (FAILED(factory->CreateStream(stream.put()))) return false;
        if (FAILED(stream->InitializeFromMemory(bmp.data(), static_cast<DWORD>(bmp.size())))) return false;

        winrt::com_ptr<IWICBitmapDecoder> decoder;
        if (FAILED(factory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnDemand, decoder.put())))
            return false;

        winrt::com_ptr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(0, frame.put()))) return false;

        UINT w = 0, h = 0;
        frame->GetSize(&w, &h);
        outInfo.width = static_cast<int>(w);
        outInfo.height = static_cast<int>(h);

        return EncodeSourceToPng(factory.get(), frame.get(), outInfo.pngBytes);
    }

    bool ImageUtils::MakeThumbnailPng(
        const uint8_t* rawData,
        size_t rawSize,
        bool isDib,
        uint32_t maxDim,
        DecodedImageInfo& outThumb,
        int* outOrigW,
        int* outOrigH)
    {
        if (!rawData || rawSize == 0) return false;

        std::vector<uint8_t> wrapped;
        const uint8_t* srcPtr = rawData;
        size_t srcSize = rawSize;
        if (isDib)
        {
            wrapped = WrapDibAsBmp(rawData, rawSize);
            if (wrapped.empty()) return false;
            srcPtr = wrapped.data();
            srcSize = wrapped.size();
        }

        auto factory = CreateWicFactory();
        if (!factory) return false;

        winrt::com_ptr<IWICStream> stream;
        if (FAILED(factory->CreateStream(stream.put()))) return false;
        if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(srcPtr), static_cast<DWORD>(srcSize)))) return false;

        winrt::com_ptr<IWICBitmapDecoder> decoder;
        if (FAILED(factory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnDemand, decoder.put())))
            return false;

        winrt::com_ptr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(0, frame.put()))) return false;

        UINT origW = 0, origH = 0;
        frame->GetSize(&origW, &origH);
        if (origW == 0 || origH == 0) return false;
        if (outOrigW) *outOrigW = static_cast<int>(origW);
        if (outOrigH) *outOrigH = static_cast<int>(origH);

        UINT dstW = origW;
        UINT dstH = origH;
        if (origW > maxDim || origH > maxDim)
        {
            double scale = static_cast<double>(maxDim) / static_cast<double>((std::max)(origW, origH));
            dstW = (std::max)(1u, static_cast<UINT>(origW * scale));
            dstH = (std::max)(1u, static_cast<UINT>(origH * scale));
        }

        winrt::com_ptr<IWICBitmapSource> sourceToEncode = frame;
        if (dstW != origW || dstH != origH)
        {
            winrt::com_ptr<IWICBitmapScaler> scaler;
            if (SUCCEEDED(factory->CreateBitmapScaler(scaler.put())) &&
                SUCCEEDED(scaler->Initialize(frame.get(), dstW, dstH, WICBitmapInterpolationModeFant)))
            {
                sourceToEncode = scaler;
            }
        }

        outThumb.width = static_cast<int>(dstW);
        outThumb.height = static_cast<int>(dstH);
        return EncodeSourceToPng(factory.get(), sourceToEncode.get(), outThumb.pngBytes);
    }

    bool ImageUtils::PngToDib(const uint8_t* pngData, size_t pngSize, std::vector<uint8_t>& outDib)
    {
        if (!pngData || pngSize == 0) return false;
        auto factory = CreateWicFactory();
        if (!factory) return false;

        winrt::com_ptr<IWICStream> stream;
        if (FAILED(factory->CreateStream(stream.put()))) return false;
        if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(pngData), static_cast<DWORD>(pngSize)))) return false;

        winrt::com_ptr<IWICBitmapDecoder> decoder;
        if (FAILED(factory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnDemand, decoder.put())))
            return false;

        winrt::com_ptr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(0, frame.put()))) return false;

        winrt::com_ptr<IWICFormatConverter> conv;
        if (FAILED(factory->CreateFormatConverter(conv.put()))) return false;
        if (FAILED(conv->Initialize(frame.get(), GUID_WICPixelFormat32bppBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
            return false;

        UINT w = 0, h = 0;
        conv->GetSize(&w, &h);
        if (w == 0 || h == 0) return false;

        uint32_t stride = w * 4;
        uint32_t imgBytes = stride * h;

        BITMAPINFOHEADER bih{};
        bih.biSize = sizeof(BITMAPINFOHEADER);
        bih.biWidth = static_cast<LONG>(w);
        bih.biHeight = -static_cast<LONG>(h); // Top-down DIB
        bih.biPlanes = 1;
        bih.biBitCount = 32;
        bih.biCompression = BI_RGB;
        bih.biSizeImage = imgBytes;

        outDib.resize(sizeof(BITMAPINFOHEADER) + imgBytes);
        std::memcpy(outDib.data(), &bih, sizeof(BITMAPINFOHEADER));
        return SUCCEEDED(conv->CopyPixels(nullptr, stride, imgBytes, outDib.data() + sizeof(BITMAPINFOHEADER)));
    }

    ThumbnailCache::ThumbnailCache(size_t maxEntries, size_t maxBytes)
        : m_maxEntries(maxEntries), m_maxBytes(maxBytes)
    {
    }

    bool ThumbnailCache::TryGet(int64_t clipId, std::vector<uint8_t>& outPng)
    {
        std::lock_guard lock(m_mutex);
        auto it = m_map.find(clipId);
        if (it == m_map.end()) return false;
        m_lru.splice(m_lru.begin(), m_lru, it->second);
        outPng = it->second->bytes;
        return true;
    }

    void ThumbnailCache::Put(int64_t clipId, std::vector<uint8_t> pngBytes)
    {
        std::lock_guard lock(m_mutex);
        auto it = m_map.find(clipId);
        if (it != m_map.end())
        {
            m_currentBytes -= it->second->bytes.size();
            m_lru.erase(it->second);
            m_map.erase(it);
        }

        size_t sz = pngBytes.size();
        while (!m_lru.empty() && (m_lru.size() >= m_maxEntries || m_currentBytes + sz > m_maxBytes))
        {
            m_currentBytes -= m_lru.back().bytes.size();
            m_map.erase(m_lru.back().id);
            m_lru.pop_back();
        }

        m_lru.push_front(Entry{ clipId, std::move(pngBytes) });
        m_map[clipId] = m_lru.begin();
        m_currentBytes += sz;
    }

    void ThumbnailCache::Clear()
    {
        std::lock_guard lock(m_mutex);
        m_lru.clear();
        m_map.clear();
        m_currentBytes = 0;
    }

    int ThumbnailCache::Count() const
    {
        std::lock_guard lock(m_mutex);
        return static_cast<int>(m_lru.size());
    }
}
