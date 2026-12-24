#pragma once

#include <Windows.h>
#include <sddl.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#pragma comment(lib, "advapi32.lib")

namespace DittoFluent::AiIpc
{
    inline constexpr uint32_t kFrameMagic = 0x49414644u; // 'DFAI'
    inline constexpr uint32_t kMaxFrameBytes = 16u * 1024u * 1024u;

    enum class OpCode : uint32_t
    {
        Ping = 1,
        LoadModel = 2,
        Generate = 3,
        Embed = 4,
        NeuralOcr = 5,
        Shutdown = 6,
        ResponseOk = 100,
        ResponseError = 101
    };

    struct FrameHeader
    {
        uint32_t magic = kFrameMagic;
        uint32_t op = 0;
        uint32_t payloadSize = 0;
        uint32_t flags = 0;
    };

    // Builds an explicit SECURITY_DESCRIPTOR granting GENERIC_ALL ONLY to the current user's SID.
    // Caller must LocalFree(outSd) when done.
    inline bool CreateCurrentUserOnlySecurityDescriptor(PSECURITY_DESCRIPTOR* outSd)
    {
        if (!outSd) return false;
        *outSd = nullptr;

        HANDLE hToken = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken))
            return false;

        DWORD len = 0;
        GetTokenInformation(hToken, TokenUser, nullptr, 0, &len);
        std::vector<uint8_t> buf(len);
        bool ok = false;
        if (len > 0 && GetTokenInformation(hToken, TokenUser, buf.data(), len, &len))
        {
            auto* tu = reinterpret_cast<TOKEN_USER*>(buf.data());
            LPWSTR sidStr = nullptr;
            if (ConvertSidToStringSidW(tu->User.Sid, &sidStr) && sidStr)
            {
                std::wstring sddl = L"D:P(A;;GA;;;" + std::wstring(sidStr) + L")";
                LocalFree(sidStr);
                ok = ConvertStringSecurityDescriptorToSecurityDescriptorW(
                    sddl.c_str(), SDDL_REVISION_1, outSd, nullptr) != FALSE;
            }
        }
        CloseHandle(hToken);
        return ok;
    }

    inline bool WriteExact(HANDLE hPipe, const void* data, DWORD len)
    {
        const uint8_t* ptr = static_cast<const uint8_t*>(data);
        DWORD remaining = len;
        while (remaining > 0)
        {
            DWORD written = 0;
            if (!WriteFile(hPipe, ptr, remaining, &written, nullptr) || written == 0)
                return false;
            ptr += written;
            remaining -= written;
        }
        return true;
    }

    inline bool ReadExact(HANDLE hPipe, void* data, DWORD len)
    {
        uint8_t* ptr = static_cast<uint8_t*>(data);
        DWORD remaining = len;
        while (remaining > 0)
        {
            DWORD got = 0;
            if (!ReadFile(hPipe, ptr, remaining, &got, nullptr) || got == 0)
                return false;
            ptr += got;
            remaining -= got;
        }
        return true;
    }

    inline bool SendFrame(HANDLE hPipe, OpCode op, const void* payload, uint32_t payloadLen, uint32_t flags = 0)
    {
        if (payloadLen > kMaxFrameBytes) return false;
        FrameHeader hdr{ kFrameMagic, static_cast<uint32_t>(op), payloadLen, flags };
        if (!WriteExact(hPipe, &hdr, sizeof(hdr))) return false;
        if (payloadLen > 0 && payload)
            return WriteExact(hPipe, payload, payloadLen);
        return true;
    }

    inline bool RecvFrame(HANDLE hPipe, OpCode& outOp, std::vector<uint8_t>& outPayload, uint32_t* outFlags = nullptr)
    {
        FrameHeader hdr{};
        if (!ReadExact(hPipe, &hdr, sizeof(hdr))) return false;
        if (hdr.magic != kFrameMagic || hdr.payloadSize > kMaxFrameBytes) return false;
        outOp = static_cast<OpCode>(hdr.op);
        if (outFlags) *outFlags = hdr.flags;
        outPayload.resize(hdr.payloadSize);
        if (hdr.payloadSize > 0)
            return ReadExact(hPipe, outPayload.data(), hdr.payloadSize);
        return true;
    }

    // Minimal length-prefixed UTF-8 string packer for binary IPC payloads
    inline void PackString(std::vector<uint8_t>& buf, const std::string& s)
    {
        uint32_t n = static_cast<uint32_t>(s.size());
        size_t pos = buf.size();
        buf.resize(pos + 4 + n);
        std::memcpy(buf.data() + pos, &n, 4);
        if (n > 0) std::memcpy(buf.data() + pos + 4, s.data(), n);
    }

    inline bool UnpackString(const std::vector<uint8_t>& buf, size_t& pos, std::string& out)
    {
        if (pos + 4 > buf.size()) return false;
        uint32_t n = 0;
        std::memcpy(&n, buf.data() + pos, 4);
        pos += 4;
        if (pos + n > buf.size()) return false;
        out.assign(reinterpret_cast<const char*>(buf.data() + pos), n);
        pos += n;
        return true;
    }
}
