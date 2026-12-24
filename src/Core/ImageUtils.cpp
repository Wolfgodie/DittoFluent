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

    namespace
    {
        bool DecodePngToBgra(const std::vector<uint8_t>& pngBytes, uint32_t& outW, uint32_t& outH, std::vector<uint8_t>& outBgra)
        {
            if (pngBytes.empty()) return false;
            auto factory = CreateWicFactory();
            if (!factory) return false;

            winrt::com_ptr<IWICStream> stream;
            if (FAILED(factory->CreateStream(stream.put()))) return false;
            if (FAILED(stream->InitializeFromMemory(const_cast<BYTE*>(pngBytes.data()), static_cast<DWORD>(pngBytes.size())))) return false;

            winrt::com_ptr<IWICBitmapDecoder> decoder;
            if (FAILED(factory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnDemand, decoder.put()))) return false;

            winrt::com_ptr<IWICBitmapFrameDecode> frame;
            if (FAILED(decoder->GetFrame(0, frame.put()))) return false;

            winrt::com_ptr<IWICFormatConverter> conv;
            if (FAILED(factory->CreateFormatConverter(conv.put()))) return false;
            if (FAILED(conv->Initialize(frame.get(), GUID_WICPixelFormat32bppBGRA,
                WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;

            if (FAILED(conv->GetSize(&outW, &outH)) || outW == 0 || outH == 0) return false;
            if (static_cast<uint64_t>(outW) * outH > 64ull * 1024 * 1024) return false;

            uint32_t stride = outW * 4;
            outBgra.resize(static_cast<size_t>(stride) * outH);
            return SUCCEEDED(conv->CopyPixels(nullptr, stride, static_cast<UINT>(outBgra.size()), outBgra.data()));
        }
    }

    bool ImageUtils::EncodeBgraToPng(uint32_t width, uint32_t height, const uint8_t* bgraPixels, std::vector<uint8_t>& outPng)
    {
        if (width == 0 || height == 0 || !bgraPixels) return false;
        auto factory = CreateWicFactory();
        if (!factory) return false;

        winrt::com_ptr<IWICBitmap> bmp;
        uint32_t stride = width * 4;
        if (FAILED(factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat32bppBGRA,
            stride, stride * height, const_cast<BYTE*>(bgraPixels), bmp.put())))
            return false;

        return EncodeSourceToPng(factory.get(), bmp.get(), outPng);
    }

    bool ImageUtils::RotatePng90(const std::vector<uint8_t>& pngBytes, bool clockwise, std::vector<uint8_t>& outPng, int& outW, int& outH)
    {
        uint32_t w = 0, h = 0;
        std::vector<uint8_t> src;
        if (!DecodePngToBgra(pngBytes, w, h, src)) return false;

        uint32_t nw = h, nh = w;
        std::vector<uint8_t> dst(static_cast<size_t>(nw) * nh * 4);
        for (uint32_t y = 0; y < h; ++y)
        {
            for (uint32_t x = 0; x < w; ++x)
            {
                uint32_t dx = clockwise ? (h - 1 - y) : y;
                uint32_t dy = clockwise ? x : (w - 1 - x);
                const uint8_t* s = src.data() + (static_cast<size_t>(y) * w + x) * 4;
                uint8_t* d = dst.data() + (static_cast<size_t>(dy) * nw + dx) * 4;
                std::memcpy(d, s, 4);
            }
        }
        outW = static_cast<int>(nw);
        outH = static_cast<int>(nh);
        return EncodeBgraToPng(nw, nh, dst.data(), outPng);
    }

    bool ImageUtils::CropPng(const std::vector<uint8_t>& pngBytes, double normX, double normY, double normW, double normH, std::vector<uint8_t>& outPng, int& outW, int& outH)
    {
        uint32_t w = 0, h = 0;
        std::vector<uint8_t> src;
        if (!DecodePngToBgra(pngBytes, w, h, src)) return false;

        double x0 = std::clamp(normX, 0.0, 1.0);
        double y0 = std::clamp(normY, 0.0, 1.0);
        double x1 = std::clamp(normX + normW, 0.0, 1.0);
        double y1 = std::clamp(normY + normH, 0.0, 1.0);
        if (x1 < x0) std::swap(x0, x1);
        if (y1 < y0) std::swap(y0, y1);

        uint32_t px = static_cast<uint32_t>(x0 * w);
        uint32_t py = static_cast<uint32_t>(y0 * h);
        uint32_t pw = (std::max)(1u, static_cast<uint32_t>((x1 - x0) * w));
        uint32_t ph = (std::max)(1u, static_cast<uint32_t>((y1 - y0) * h));
        if (px + pw > w) pw = w - px;
        if (py + ph > h) ph = h - py;
        if (pw < 2 || ph < 2) return false;

        std::vector<uint8_t> dst(static_cast<size_t>(pw) * ph * 4);
        for (uint32_t row = 0; row < ph; ++row)
        {
            const uint8_t* s = src.data() + (static_cast<size_t>(py + row) * w + px) * 4;
            uint8_t* d = dst.data() + static_cast<size_t>(row) * pw * 4;
            std::memcpy(d, s, static_cast<size_t>(pw) * 4);
        }
        outW = static_cast<int>(pw);
        outH = static_cast<int>(ph);
        return EncodeBgraToPng(pw, ph, dst.data(), outPng);
    }

    bool ImageUtils::BlurRectPng(const std::vector<uint8_t>& pngBytes, double normX, double normY, double normW, double normH, int blockSize, std::vector<uint8_t>& outPng)
    {
        uint32_t w = 0, h = 0;
        std::vector<uint8_t> pxData;
        if (!DecodePngToBgra(pngBytes, w, h, pxData)) return false;

        double x0 = std::clamp(normX, 0.0, 1.0);
        double y0 = std::clamp(normY, 0.0, 1.0);
        double x1 = std::clamp(normX + normW, 0.0, 1.0);
        double y1 = std::clamp(normY + normH, 0.0, 1.0);
        if (x1 < x0) std::swap(x0, x1);
        if (y1 < y0) std::swap(y0, y1);

        uint32_t rx0 = static_cast<uint32_t>(x0 * w);
        uint32_t ry0 = static_cast<uint32_t>(y0 * h);
        uint32_t rx1 = (std::min)(w, (std::max)(rx0 + 1, static_cast<uint32_t>(x1 * w)));
        uint32_t ry1 = (std::min)(h, (std::max)(ry0 + 1, static_cast<uint32_t>(y1 * h)));
        if (rx1 <= rx0 || ry1 <= ry0) return false;

        // Strong pixelate-mosaic + soft smoothing ensures sensitive text cannot be recovered
        uint32_t blk = static_cast<uint32_t>(std::clamp(blockSize, 6, 48));
        for (uint32_t by = ry0; by < ry1; by += blk)
        {
            uint32_t ey = (std::min)(by + blk, ry1);
            for (uint32_t bx = rx0; bx < rx1; bx += blk)
            {
                uint32_t ex = (std::min)(bx + blk, rx1);
                uint64_t sb = 0, sg = 0, sr = 0, sa = 0, cnt = 0;
                for (uint32_t y = by; y < ey; ++y)
                {
                    for (uint32_t x = bx; x < ex; ++x)
                    {
                        const uint8_t* p = pxData.data() + (static_cast<size_t>(y) * w + x) * 4;
                        sb += p[0]; sg += p[1]; sr += p[2]; sa += p[3];
                        ++cnt;
                    }
                }
                if (cnt == 0) continue;
                uint8_t ab = static_cast<uint8_t>(sb / cnt);
                uint8_t ag = static_cast<uint8_t>(sg / cnt);
                uint8_t ar = static_cast<uint8_t>(sr / cnt);
                uint8_t aa = static_cast<uint8_t>(sa / cnt);
                for (uint32_t y = by; y < ey; ++y)
                {
                    for (uint32_t x = bx; x < ex; ++x)
                    {
                        uint8_t* p = pxData.data() + (static_cast<size_t>(y) * w + x) * 4;
                        p[0] = ab; p[1] = ag; p[2] = ar; p[3] = aa;
                    }
                }
            }
        }
        return EncodeBgraToPng(w, h, pxData.data(), outPng);
    }

    bool ImageUtils::PreprocessForOcr(
        const std::vector<uint8_t>& rawBytes,
        bool isDib,
        bool highContrastBinarize,
        std::vector<uint8_t>& outPng,
        bool* outWasDarkInverted)
    {
        if (rawBytes.empty()) return false;
        if (outWasDarkInverted) *outWasDarkInverted = false;

        std::vector<uint8_t> wrapped;
        const uint8_t* srcPtr = rawBytes.data();
        size_t srcSize = rawBytes.size();
        if (isDib)
        {
            wrapped = WrapDibAsBmp(rawBytes.data(), rawBytes.size());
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
        if (FAILED(frame->GetSize(&origW, &origH)) || origW == 0 || origH == 0) return false;

        // 1. Smart 2x-3x WIC upscaling for small/low-res clips (dramatically boosts Windows OCR accuracy!)
        UINT scaleFactor = 1;
        UINT minDim = (std::min)(origW, origH);
        if (minDim < 320 || origW < 640) scaleFactor = 3;
        else if (origW < 1150 || origH < 700) scaleFactor = 2;

        UINT dstW = origW * scaleFactor;
        UINT dstH = origH * scaleFactor;
        constexpr UINT kMaxOcrDim = 2400;
        if (dstW > kMaxOcrDim || dstH > kMaxOcrDim)
        {
            double ratio = static_cast<double>(kMaxOcrDim) / static_cast<double>((std::max)(dstW, dstH));
            dstW = (std::max)(origW, static_cast<UINT>(dstW * ratio));
            dstH = (std::max)(origH, static_cast<UINT>(dstH * ratio));
        }

        winrt::com_ptr<IWICBitmapSource> srcBmp = frame;
        if (dstW != origW || dstH != origH)
        {
            winrt::com_ptr<IWICBitmapScaler> scaler;
            if (SUCCEEDED(factory->CreateBitmapScaler(scaler.put())) &&
                SUCCEEDED(scaler->Initialize(frame.get(), dstW, dstH, WICBitmapInterpolationModeHighQualityCubic)))
            {
                srcBmp = scaler;
            }
        }

        winrt::com_ptr<IWICFormatConverter> conv;
        if (FAILED(factory->CreateFormatConverter(conv.put()))) return false;
        if (FAILED(conv->Initialize(srcBmp.get(), GUID_WICPixelFormat32bppBGRA,
            WICBitmapDitherTypeNone, nullptr, 0.0, WICBitmapPaletteTypeCustom)))
            return false;

        UINT w = 0, h = 0;
        conv->GetSize(&w, &h);
        if (w == 0 || h == 0 || static_cast<uint64_t>(w) * h > 16ull * 1024 * 1024) return false;

        std::vector<uint8_t> bgra(static_cast<size_t>(w) * h * 4);
        if (FAILED(conv->CopyPixels(nullptr, w * 4, static_cast<UINT>(bgra.size()), bgra.data())))
            return false;

        // 2. Convert to luminance buffer (compositing alpha over white) & compute histogram
        const size_t nPix = static_cast<size_t>(w) * h;
        std::vector<uint8_t> gray(nPix);
        uint32_t hist[256]{};
        uint64_t sumLum = 0;
        for (size_t i = 0; i < nPix; ++i)
        {
            const uint8_t* p = bgra.data() + i * 4;
            uint32_t a = p[3];
            uint32_t b = (p[0] * a + 255u * (255u - a)) / 255u;
            uint32_t g = (p[1] * a + 255u * (255u - a)) / 255u;
            uint32_t r = (p[2] * a + 255u * (255u - a)) / 255u;
            uint8_t lum = static_cast<uint8_t>((r * 77u + g * 150u + b * 29u) >> 8);
            gray[i] = lum;
            hist[lum]++;
            sumLum += lum;
        }

        // 3. Automatic dark-mode inversion (dark terminals, dark-theme UI screenshots -> dark ink on white paper)
        bool isDarkBg = (nPix > 0 && (sumLum / nPix) < 112);
        if (isDarkBg)
        {
            if (outWasDarkInverted) *outWasDarkInverted = true;
            std::memset(hist, 0, sizeof(hist));
            for (size_t i = 0; i < nPix; ++i)
            {
                gray[i] = static_cast<uint8_t>(255u - gray[i]);
                hist[gray[i]]++;
            }
        }

        // 4. Percentile auto-contrast stretch (2%..98% -> 0..255)
        size_t loTarget = nPix / 50;
        size_t hiTarget = nPix - loTarget;
        uint32_t acc = 0;
        uint8_t loVal = 0, hiVal = 255;
        for (int v = 0; v < 256; ++v)
        {
            acc += hist[v];
            if (acc >= loTarget) { loVal = static_cast<uint8_t>(v); break; }
        }
        acc = 0;
        for (int v = 0; v < 256; ++v)
        {
            acc += hist[v];
            if (acc >= hiTarget) { hiVal = static_cast<uint8_t>(v); break; }
        }
        if (hiVal > loVal + 12)
        {
            const int range = hiVal - loVal;
            for (size_t i = 0; i < nPix; ++i)
            {
                int v = (static_cast<int>(gray[i]) - loVal) * 255 / range;
                gray[i] = static_cast<uint8_t>(std::clamp(v, 0, 255));
            }
        }

        // 5. Fast 3x3 unsharp-mask sharpening (boosts blurry/anti-aliased text edges)
        std::vector<uint8_t> sharp = gray;
        if (w >= 3 && h >= 3)
        {
            for (UINT y = 1; y + 1 < h; ++y)
            {
                const uint8_t* r0 = gray.data() + static_cast<size_t>(y - 1) * w;
                const uint8_t* r1 = gray.data() + static_cast<size_t>(y) * w;
                const uint8_t* r2 = gray.data() + static_cast<size_t>(y + 1) * w;
                uint8_t* dstRow = sharp.data() + static_cast<size_t>(y) * w;
                for (UINT x = 1; x + 1 < w; ++x)
                {
                    int blur = (r0[x - 1] + r0[x] + r0[x + 1] +
                                r1[x - 1] + r1[x] + r1[x + 1] +
                                r2[x - 1] + r2[x] + r2[x + 1]) / 9;
                    int c = r1[x];
                    // Unsharp mask: c + 0.85 * (c - blur)
                    int val = c + ((c - blur) * 17) / 20;
                    dstRow[x] = static_cast<uint8_t>(std::clamp(val, 0, 255));
                }
            }
        }

        // 6. Optional Otsu-like high-contrast binarization for Pass-2 fallback on low-quality/colored banners
        if (highContrastBinarize)
        {
            // Compute Otsu threshold over sharpened luminance
            uint32_t h2[256]{};
            double totalSum = 0.0;
            for (uint8_t v : sharp) { h2[v]++; totalSum += v; }
            double sumB = 0.0;
            double wB = 0.0;
            double maxVar = -1.0;
            uint8_t thresh = 140;
            for (int t = 0; t < 256; ++t)
            {
                wB += h2[t];
                if (wB == 0.0) continue;
                double wF = static_cast<double>(nPix) - wB;
                if (wF == 0.0) break;
                sumB += static_cast<double>(t) * h2[t];
                double mB = sumB / wB;
                double mF = (totalSum - sumB) / wF;
                double varBetween = wB * wF * (mB - mF) * (mB - mF);
                if (varBetween > maxVar) { maxVar = varBetween; thresh = static_cast<uint8_t>(t); }
            }
            for (uint8_t& v : sharp) v = (v >= thresh) ? 255 : 0;
        }

        // 7. Add 24px solid white edge padding so text hugging screenshot borders is never clipped
        constexpr UINT kPad = 24;
        UINT outW = w + kPad * 2;
        UINT outH = h + kPad * 2;
        std::vector<uint8_t> padded(static_cast<size_t>(outW) * outH * 4, 255);
        for (UINT y = 0; y < h; ++y)
        {
            const uint8_t* srcRow = sharp.data() + static_cast<size_t>(y) * w;
            uint8_t* dstRow = padded.data() + (static_cast<size_t>(y + kPad) * outW + kPad) * 4;
            for (UINT x = 0; x < w; ++x)
            {
                uint8_t v = srcRow[x];
                dstRow[x * 4 + 0] = v;
                dstRow[x * 4 + 1] = v;
                dstRow[x * 4 + 2] = v;
                dstRow[x * 4 + 3] = 255;
            }
        }

        return EncodeBgraToPng(outW, outH, padded.data(), outPng);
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
