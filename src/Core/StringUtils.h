#pragma once

#include <Windows.h>
#include <string>

namespace DittoFluent::Core
{
    inline std::string WideToUtf8(const std::wstring& w)
    {
        if (w.empty()) return {};
        int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), nullptr, 0, nullptr, nullptr);
        if (len <= 0) return {};
        std::string out(static_cast<size_t>(len), '\0');
        WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()), out.data(), len, nullptr, nullptr);
        return out;
    }

    inline std::wstring Utf8ToWide(const char* s, int bytes = -1)
    {
        if (!s) return {};
        if (bytes == 0) return {};
        int len = MultiByteToWideChar(CP_UTF8, 0, s, bytes, nullptr, 0);
        if (len <= 0) return {};
        size_t outLen = (bytes == -1) ? static_cast<size_t>(len - 1) : static_cast<size_t>(len);
        std::wstring out(outLen, L'\0');
        MultiByteToWideChar(CP_UTF8, 0, s, bytes, out.data(), len);
        return out;
    }

    inline std::wstring Utf8ToWide(const std::string& s)
    {
        if (s.empty()) return {};
        return Utf8ToWide(s.data(), static_cast<int>(s.size()));
    }
}
