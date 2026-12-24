#include "pch.h"
#include "Core/SmartTools.h"
#include "Core/ImageUtils.h"
#include "Core/StringUtils.h"
#include "Core/TextTransforms.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <regex>
#include <sstream>

namespace DittoFluent::Core
{
    namespace
    {
        std::wstring TrimWs(const std::wstring& s)
        {
            size_t a = 0;
            while (a < s.size() && std::iswspace(s[a])) ++a;
            size_t b = s.size();
            while (b > a && std::iswspace(s[b - 1])) --b;
            return s.substr(a, b - a);
        }

        // Strict recursive-descent JSON validator (reports exact offset & reason on error)
        class JsonValidator
        {
        public:
            explicit JsonValidator(const std::string& s) : m_s(s) {}

            bool Validate(std::string& outError, int& outTopCount, std::string& outRootKind)
            {
                SkipWs();
                if (m_pos >= m_s.size()) { outError = "Empty input"; return false; }
                char first = m_s[m_pos];
                if (first != '{' && first != '[') { outError = "Root must be { or ["; return false; }
                outRootKind = (first == '{') ? "object" : "array";
                if (!ParseValue(0, &outTopCount))
                {
                    outError = m_err;
                    return false;
                }
                SkipWs();
                if (m_pos != m_s.size())
                {
                    outError = "Unexpected trailing character at offset " + std::to_string(m_pos);
                    return false;
                }
                return true;
            }

        private:
            void SkipWs()
            {
                while (m_pos < m_s.size() && (m_s[m_pos] == ' ' || m_s[m_pos] == '\t' || m_s[m_pos] == '\r' || m_s[m_pos] == '\n'))
                    ++m_pos;
            }

            bool Fail(const std::string& msg)
            {
                if (m_err.empty())
                {
                    int line = 1, col = 1;
                    for (size_t i = 0; i < m_pos && i < m_s.size(); ++i)
                    {
                        if (m_s[i] == '\n') { ++line; col = 1; }
                        else ++col;
                    }
                    m_err = msg + " (line " + std::to_string(line) + ", col " + std::to_string(col) + ")";
                }
                return false;
            }

            bool ParseValue(int depth, int* outCount = nullptr)
            {
                if (depth > 64) return Fail("Nesting too deep");
                SkipWs();
                if (m_pos >= m_s.size()) return Fail("Unexpected end of JSON");
                char c = m_s[m_pos];
                if (c == '{') return ParseObject(depth + 1, outCount);
                if (c == '[') return ParseArray(depth + 1, outCount);
                if (c == '"') return ParseString();
                if (c == '-' || (c >= '0' && c <= '9')) return ParseNumber();
                if (m_s.compare(m_pos, 4, "true") == 0) { m_pos += 4; return true; }
                if (m_s.compare(m_pos, 5, "false") == 0) { m_pos += 5; return true; }
                if (m_s.compare(m_pos, 4, "null") == 0) { m_pos += 4; return true; }
                return Fail("Invalid JSON token");
            }

            bool ParseString()
            {
                if (m_pos >= m_s.size() || m_s[m_pos] != '"') return Fail("Expected '\"'");
                ++m_pos;
                while (m_pos < m_s.size())
                {
                    unsigned char c = static_cast<unsigned char>(m_s[m_pos++]);
                    if (c == '"') return true;
                    if (c < 0x20) return Fail("Unescaped control character in string");
                    if (c == '\\')
                    {
                        if (m_pos >= m_s.size()) return Fail("Unterminated escape");
                        char e = m_s[m_pos++];
                        if (e == '"' || e == '\\' || e == '/' || e == 'b' || e == 'f' || e == 'n' || e == 'r' || e == 't')
                            continue;
                        if (e == 'u')
                        {
                            for (int i = 0; i < 4; ++i)
                            {
                                if (m_pos >= m_s.size() || !std::isxdigit(static_cast<unsigned char>(m_s[m_pos++])))
                                    return Fail("Invalid \\uXXXX escape");
                            }
                            continue;
                        }
                        return Fail("Invalid escape sequence");
                    }
                }
                return Fail("Unterminated string");
            }

            bool ParseNumber()
            {
                if (m_s[m_pos] == '-') ++m_pos;
                if (m_pos >= m_s.size()) return Fail("Invalid number");
                if (m_s[m_pos] == '0') ++m_pos;
                else if (m_s[m_pos] >= '1' && m_s[m_pos] <= '9')
                    while (m_pos < m_s.size() && m_s[m_pos] >= '0' && m_s[m_pos] <= '9') ++m_pos;
                else return Fail("Invalid number");
                if (m_pos < m_s.size() && m_s[m_pos] == '.')
                {
                    ++m_pos;
                    if (m_pos >= m_s.size() || !std::isdigit(static_cast<unsigned char>(m_s[m_pos])))
                        return Fail("Expected digit after '.'");
                    while (m_pos < m_s.size() && std::isdigit(static_cast<unsigned char>(m_s[m_pos]))) ++m_pos;
                }
                if (m_pos < m_s.size() && (m_s[m_pos] == 'e' || m_s[m_pos] == 'E'))
                {
                    ++m_pos;
                    if (m_pos < m_s.size() && (m_s[m_pos] == '+' || m_s[m_pos] == '-')) ++m_pos;
                    if (m_pos >= m_s.size() || !std::isdigit(static_cast<unsigned char>(m_s[m_pos])))
                        return Fail("Expected exponent digits");
                    while (m_pos < m_s.size() && std::isdigit(static_cast<unsigned char>(m_s[m_pos]))) ++m_pos;
                }
                return true;
            }

            bool ParseObject(int depth, int* outCount)
            {
                ++m_pos; // '{'
                SkipWs();
                int count = 0;
                if (m_pos < m_s.size() && m_s[m_pos] == '}') { ++m_pos; if (outCount) *outCount = 0; return true; }
                for (;;)
                {
                    SkipWs();
                    if (!ParseString()) return false;
                    SkipWs();
                    if (m_pos >= m_s.size() || m_s[m_pos] != ':') return Fail("Expected ':' after key");
                    ++m_pos;
                    if (!ParseValue(depth)) return false;
                    ++count;
                    SkipWs();
                    if (m_pos >= m_s.size()) return Fail("Expected ',' or '}'");
                    if (m_s[m_pos] == '}') { ++m_pos; if (outCount) *outCount = count; return true; }
                    if (m_s[m_pos] != ',') return Fail("Expected ',' between object entries");
                    ++m_pos;
                }
            }

            bool ParseArray(int depth, int* outCount)
            {
                ++m_pos; // '['
                SkipWs();
                int count = 0;
                if (m_pos < m_s.size() && m_s[m_pos] == ']') { ++m_pos; if (outCount) *outCount = 0; return true; }
                for (;;)
                {
                    if (!ParseValue(depth)) return false;
                    ++count;
                    SkipWs();
                    if (m_pos >= m_s.size()) return Fail("Expected ',' or ']'");
                    if (m_s[m_pos] == ']') { ++m_pos; if (outCount) *outCount = count; return true; }
                    if (m_s[m_pos] != ',') return Fail("Expected ',' between array items");
                    ++m_pos;
                }
            }

            const std::string& m_s;
            size_t m_pos = 0;
            std::string m_err;
        };

        std::string Base64UrlToStd(std::string s)
        {
            for (char& c : s)
            {
                if (c == '-') c = '+';
                else if (c == '_') c = '/';
            }
            while (s.size() % 4 != 0) s.push_back('=');
            return s;
        }

        std::wstring FormatEpochBoth(int64_t sec)
        {
            time_t tt = static_cast<time_t>(sec);
            tm localTm{};
            tm utcTm{};
            localtime_s(&localTm, &tt);
            gmtime_s(&utcTm, &tt);

            wchar_t localBuf[64]{};
            wchar_t utcBuf[64]{};
            wcsftime(localBuf, 64, L"%Y-%m-%d %H:%M:%S", &localTm);
            wcsftime(utcBuf, 64, L"%Y-%m-%dT%H:%M:%SZ", &utcTm);

            using namespace std::chrono;
            int64_t now = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
            int64_t diff = sec - now;
            int64_t absDiff = diff < 0 ? -diff : diff;
            std::wstring rel;
            if (absDiff < 60) rel = std::to_wstring(absDiff) + L"s";
            else if (absDiff < 3600) rel = std::to_wstring(absDiff / 60) + L"m";
            else if (absDiff < 86400) rel = std::to_wstring(absDiff / 3600) + L"h";
            else rel = std::to_wstring(absDiff / 86400) + L"d";

            std::wstring dir = (diff >= 0) ? (L"in " + rel) : (rel + L" ago");
            return std::wstring(L"Local: ") + localBuf + L"\nUTC:   " + utcBuf + L"\nDelta: " + dir;
        }

        bool IsPrintableUtf8(const std::vector<uint8_t>& bytes)
        {
            if (bytes.empty()) return false;
            int printable = 0;
            for (uint8_t b : bytes)
            {
                if (b == 0) return false;
                if (b >= 0x20 || b == '\n' || b == '\r' || b == '\t') ++printable;
            }
            return (printable * 100 / static_cast<int>(bytes.size())) >= 90;
        }

        // =========================================================================
        // ISO/IEC 18004 QR Code Encoder (Versions 1..10, ECC Level L, Byte Mode)
        // =========================================================================
        struct QrVersionSpec
        {
            int version;
            int size;            // 17 + 4*version
            int totalDataBytes;
            int ecPerBlock;
            int group1Blocks;
            int group1Data;
            int group2Blocks;
            int group2Data;
        };

        // Official ISO/IEC 18004 Table 9 for Error Correction Level L (Versions 1..10)
        constexpr QrVersionSpec kQrSpecsL[10] = {
            {  1, 21,  19,  7, 1, 19, 0,  0 },
            {  2, 25,  34, 10, 1, 34, 0,  0 },
            {  3, 29,  55, 15, 1, 55, 0,  0 },
            {  4, 33,  80, 20, 1, 80, 0,  0 },
            {  5, 37, 108, 26, 1, 108, 0, 0 },
            {  6, 41, 136, 18, 2, 68, 0,  0 },
            {  7, 45, 156, 20, 2, 78, 0,  0 },
            {  8, 49, 194, 24, 2, 97, 0,  0 },
            {  9, 53, 232, 30, 2, 116, 0, 0 },
            { 10, 57, 274, 18, 2, 68, 2, 69 }
        };

        // Alignment pattern center coordinates for Versions 2..10
        std::vector<int> GetAlignmentCoords(int version)
        {
            switch (version)
            {
            case 2: return { 6, 18 };
            case 3: return { 6, 22 };
            case 4: return { 6, 26 };
            case 5: return { 6, 30 };
            case 6: return { 6, 34 };
            case 7: return { 6, 22, 38 };
            case 8: return { 6, 24, 42 };
            case 9: return { 6, 26, 46 };
            case 10: return { 6, 28, 50 };
            default: return {};
            }
        }

        // Precomputed 18-bit Golay(18,6) version info bits for versions 7..10
        constexpr uint32_t kVersionInfo[4] = { 0x07C94, 0x085BC, 0x09A99, 0x0A4D3 };

        uint8_t GfMul(uint8_t x, uint8_t y)
        {
            uint8_t r = 0;
            for (int i = 7; i >= 0; --i)
            {
                r = static_cast<uint8_t>((r << 1) ^ ((r >> 7) * 0x11D));
                r ^= static_cast<uint8_t>(((y >> i) & 1) * x);
            }
            return r;
        }

        std::vector<uint8_t> RsComputeRemainder(const std::vector<uint8_t>& data, int degree)
        {
            std::vector<uint8_t> gen(degree, 0);
            gen[degree - 1] = 1;
            uint8_t root = 1;
            for (int i = 0; i < degree; ++i)
            {
                for (int j = 0; j < degree; ++j)
                {
                    gen[j] = GfMul(gen[j], root);
                    if (j + 1 < degree) gen[j] ^= gen[j + 1];
                }
                root = GfMul(root, 0x02);
            }

            std::vector<uint8_t> rem(degree, 0);
            for (uint8_t b : data)
            {
                uint8_t factor = b ^ rem[0];
                rem.erase(rem.begin());
                rem.push_back(0);
                for (int i = 0; i < degree; ++i)
                    rem[i] ^= GfMul(gen[i], factor);
            }
            return rem;
        }

        uint32_t ComputeFormatBitsL(int mask)
        {
            // ECC Level L = 01
            uint32_t data = (0x01u << 3) | static_cast<uint32_t>(mask & 7);
            uint32_t rem = data;
            for (int i = 0; i < 10; ++i)
                rem = (rem << 1) ^ ((rem >> 9) * 0x537u);
            return ((data << 10) | rem) ^ 0x5412u;
        }

        bool BuildQrMatrix(const std::string& utf8, int& outSize, std::vector<uint8_t>& outModules)
        {
            // Pick smallest version 1..10 that fits byte mode: 4-bit mode + (8 or 16)-bit len + data + 4-bit terminator
            const QrVersionSpec* spec = nullptr;
            for (const auto& s : kQrSpecsL)
            {
                int countBits = (s.version <= 9) ? 8 : 16;
                size_t neededBytes = (4 + countBits + utf8.size() * 8 + 7) / 8;
                if (neededBytes <= static_cast<size_t>(s.totalDataBytes))
                {
                    spec = &s;
                    break;
                }
            }
            if (!spec) return false;

            // Bit buffer
            std::vector<uint8_t> bits;
            auto pushBits = [&](uint32_t val, int len) {
                for (int i = len - 1; i >= 0; --i) bits.push_back(static_cast<uint8_t>((val >> i) & 1));
            };
            pushBits(0x4, 4); // Byte mode indicator
            pushBits(static_cast<uint32_t>(utf8.size()), spec->version <= 9 ? 8 : 16);
            for (unsigned char c : utf8) pushBits(c, 8);

            size_t capBits = static_cast<size_t>(spec->totalDataBytes) * 8;
            int term = static_cast<int>((std::min<size_t>)(4, capBits - bits.size()));
            pushBits(0, term);
            while (bits.size() % 8 != 0) bits.push_back(0);

            std::vector<uint8_t> dataBytes;
            dataBytes.reserve(spec->totalDataBytes);
            for (size_t i = 0; i < bits.size(); i += 8)
            {
                uint8_t b = 0;
                for (int k = 0; k < 8; ++k) b = static_cast<uint8_t>((b << 1) | bits[i + k]);
                dataBytes.push_back(b);
            }
            const uint8_t pad[2] = { 0xEC, 0x11 };
            int pIdx = 0;
            while (dataBytes.size() < static_cast<size_t>(spec->totalDataBytes))
            {
                dataBytes.push_back(pad[pIdx]);
                pIdx ^= 1;
            }

            // Split blocks & compute RS ECC
            std::vector<std::vector<uint8_t>> dBlocks, eBlocks;
            size_t offset = 0;
            for (int i = 0; i < spec->group1Blocks; ++i)
            {
                std::vector<uint8_t> blk(dataBytes.begin() + offset, dataBytes.begin() + offset + spec->group1Data);
                offset += spec->group1Data;
                eBlocks.push_back(RsComputeRemainder(blk, spec->ecPerBlock));
                dBlocks.push_back(std::move(blk));
            }
            for (int i = 0; i < spec->group2Blocks; ++i)
            {
                std::vector<uint8_t> blk(dataBytes.begin() + offset, dataBytes.begin() + offset + spec->group2Data);
                offset += spec->group2Data;
                eBlocks.push_back(RsComputeRemainder(blk, spec->ecPerBlock));
                dBlocks.push_back(std::move(blk));
            }

            // Interleave codewords
            std::vector<uint8_t> finalBytes;
            size_t maxDataLen = (std::max)(spec->group1Data, spec->group2Data);
            for (size_t i = 0; i < maxDataLen; ++i)
                for (const auto& blk : dBlocks)
                    if (i < blk.size()) finalBytes.push_back(blk[i]);
            for (int i = 0; i < spec->ecPerBlock; ++i)
                for (const auto& blk : eBlocks)
                    finalBytes.push_back(blk[i]);

            int sz = spec->size;
            outSize = sz;
            std::vector<uint8_t> mod(static_cast<size_t>(sz) * sz, 0);
            std::vector<uint8_t> isFunc(static_cast<size_t>(sz) * sz, 0);
            auto setFunc = [&](int x, int y, bool dark) {
                if (x < 0 || y < 0 || x >= sz || y >= sz) return;
                mod[static_cast<size_t>(y) * sz + x] = dark ? 1 : 0;
                isFunc[static_cast<size_t>(y) * sz + x] = 1;
            };

            // Timing patterns
            for (int i = 0; i < sz; ++i)
            {
                setFunc(6, i, (i % 2) == 0);
                setFunc(i, 6, (i % 2) == 0);
            }

            // Finder patterns + separators
            auto drawFinder = [&](int cx, int cy) {
                for (int dy = -4; dy <= 4; ++dy)
                {
                    for (int dx = -4; dx <= 4; ++dx)
                    {
                        int d = (std::max)(std::abs(dx), std::abs(dy));
                        bool dark = (d != 2 && d != 4);
                        setFunc(cx + dx, cy + dy, dark);
                    }
                }
            };
            drawFinder(3, 3);
            drawFinder(sz - 4, 3);
            drawFinder(3, sz - 4);

            // Alignment patterns
            auto align = GetAlignmentCoords(spec->version);
            for (size_t i = 0; i < align.size(); ++i)
            {
                for (size_t j = 0; j < align.size(); ++j)
                {
                    if ((i == 0 && j == 0) || (i == 0 && j == align.size() - 1) || (i == align.size() - 1 && j == 0))
                        continue;
                    int cx = align[i], cy = align[j];
                    for (int dy = -2; dy <= 2; ++dy)
                        for (int dx = -2; dx <= 2; ++dx)
                            setFunc(cx + dx, cy + dy, (std::max)(std::abs(dx), std::abs(dy)) != 1);
                }
            }

            // Reserve format info strips + dark module
            auto drawFormat = [&](int mask, std::vector<uint8_t>& grid) {
                uint32_t fb = ComputeFormatBitsL(mask);
                auto put = [&](int x, int y, uint8_t v) {
                    grid[static_cast<size_t>(y) * sz + x] = v;
                    isFunc[static_cast<size_t>(y) * sz + x] = 1;
                };
                for (int i = 0; i <= 5; ++i) put(8, i, static_cast<uint8_t>((fb >> i) & 1));
                put(8, 7, static_cast<uint8_t>((fb >> 6) & 1));
                put(8, 8, static_cast<uint8_t>((fb >> 7) & 1));
                put(7, 8, static_cast<uint8_t>((fb >> 8) & 1));
                for (int i = 9; i < 15; ++i) put(14 - i, 8, static_cast<uint8_t>((fb >> i) & 1));
                for (int i = 0; i < 8; ++i) put(sz - 1 - i, 8, static_cast<uint8_t>((fb >> i) & 1));
                for (int i = 8; i < 15; ++i) put(8, sz - 15 + i, static_cast<uint8_t>((fb >> i) & 1));
                put(8, sz - 8, 1); // Dark module
            };
            drawFormat(0, mod);

            // Version info for versions 7..10
            if (spec->version >= 7)
            {
                uint32_t vi = kVersionInfo[spec->version - 7];
                for (int i = 0; i < 18; ++i)
                {
                    bool bit = ((vi >> i) & 1) != 0;
                    int a = sz - 11 + (i % 3);
                    int b = i / 3;
                    setFunc(a, b, bit);
                    setFunc(b, a, bit);
                }
            }

            // Place data bits in zig-zag columns
            size_t bitIdx = 0;
            size_t totalBits = finalBytes.size() * 8;
            for (int right = sz - 1; right >= 1; right -= 2)
            {
                if (right == 6) right = 5;
                for (int vert = 0; vert < sz; ++vert)
                {
                    for (int j = 0; j < 2; ++j)
                    {
                        int x = right - j;
                        bool upward = (((right + 1) & 2) == 0);
                        int y = upward ? (sz - 1 - vert) : vert;
                        if (!isFunc[static_cast<size_t>(y) * sz + x] && bitIdx < totalBits)
                        {
                            uint8_t bit = (finalBytes[bitIdx >> 3] >> (7 - (bitIdx & 7))) & 1;
                            mod[static_cast<size_t>(y) * sz + x] = bit;
                            ++bitIdx;
                        }
                    }
                }
            }

            // Evaluate all 8 masks and choose lowest penalty
            int bestMask = 0;
            int bestPenalty = INT_MAX;
            std::vector<uint8_t> bestGrid;

            for (int mask = 0; mask < 8; ++mask)
            {
                std::vector<uint8_t> cand = mod;
                for (int y = 0; y < sz; ++y)
                {
                    for (int x = 0; x < sz; ++x)
                    {
                        if (isFunc[static_cast<size_t>(y) * sz + x]) continue;
                        bool inv = false;
                        switch (mask)
                        {
                        case 0: inv = ((x + y) % 2) == 0; break;
                        case 1: inv = (y % 2) == 0; break;
                        case 2: inv = (x % 3) == 0; break;
                        case 3: inv = ((x + y) % 3) == 0; break;
                        case 4: inv = (((y / 2) + (x / 3)) % 2) == 0; break;
                        case 5: inv = ((x * y) % 2 + (x * y) % 3) == 0; break;
                        case 6: inv = (((x * y) % 2 + (x * y) % 3) % 2) == 0; break;
                        case 7: inv = (((x + y) % 2 + (x * y) % 3) % 2) == 0; break;
                        }
                        if (inv) cand[static_cast<size_t>(y) * sz + x] ^= 1;
                    }
                }
                drawFormat(mask, cand);

                // Simplified ISO penalty (runs + 2x2 blocks + dark/light balance)
                int penalty = 0;
                int darkCount = 0;
                for (int y = 0; y < sz; ++y)
                {
                    int runLen = 1;
                    uint8_t prev = cand[static_cast<size_t>(y) * sz];
                    darkCount += prev;
                    for (int x = 1; x < sz; ++x)
                    {
                        uint8_t cur = cand[static_cast<size_t>(y) * sz + x];
                        darkCount += cur;
                        if (cur == prev) ++runLen;
                        else { if (runLen >= 5) penalty += 3 + (runLen - 5); prev = cur; runLen = 1; }
                    }
                    if (runLen >= 5) penalty += 3 + (runLen - 5);
                }
                for (int x = 0; x < sz; ++x)
                {
                    int runLen = 1;
                    uint8_t prev = cand[x];
                    for (int y = 1; y < sz; ++y)
                    {
                        uint8_t cur = cand[static_cast<size_t>(y) * sz + x];
                        if (cur == prev) ++runLen;
                        else { if (runLen >= 5) penalty += 3 + (runLen - 5); prev = cur; runLen = 1; }
                    }
                    if (runLen >= 5) penalty += 3 + (runLen - 5);
                }
                for (int y = 0; y + 1 < sz; ++y)
                {
                    for (int x = 0; x + 1 < sz; ++x)
                    {
                        uint8_t v = cand[static_cast<size_t>(y) * sz + x];
                        if (v == cand[static_cast<size_t>(y) * sz + x + 1] &&
                            v == cand[static_cast<size_t>(y + 1) * sz + x] &&
                            v == cand[static_cast<size_t>(y + 1) * sz + x + 1])
                            penalty += 3;
                    }
                }
                int pctDiff = std::abs(darkCount * 20 - sz * sz * 10) / (sz * sz);
                penalty += pctDiff * 10;

                if (penalty < bestPenalty)
                {
                    bestPenalty = penalty;
                    bestMask = mask;
                    bestGrid = std::move(cand);
                }
            }
            (void)bestMask;
            outModules = std::move(bestGrid);
            return true;
        }

        // Inline markdown parser (**bold**, *italic*, `code`, [label](url))
        std::vector<FormattedRun> ParseInlineMarkdown(const std::wstring& line)
        {
            std::vector<FormattedRun> runs;
            std::wstring plain;
            auto flushPlain = [&]() {
                if (!plain.empty()) { runs.push_back({ plain, InlineStyle::Plain }); plain.clear(); }
            };

            size_t i = 0;
            while (i < line.size())
            {
                if (line[i] == L'`')
                {
                    auto end = line.find(L'`', i + 1);
                    if (end != std::wstring::npos && end > i + 1)
                    {
                        flushPlain();
                        runs.push_back({ line.substr(i + 1, end - i - 1), InlineStyle::Code });
                        i = end + 1;
                        continue;
                    }
                }
                if (i + 1 < line.size() && line[i] == L'*' && line[i + 1] == L'*')
                {
                    auto end = line.find(L"**", i + 2);
                    if (end != std::wstring::npos && end > i + 2)
                    {
                        flushPlain();
                        runs.push_back({ line.substr(i + 2, end - i - 2), InlineStyle::Bold });
                        i = end + 2;
                        continue;
                    }
                }
                if (line[i] == L'*' && (i + 1 < line.size() && line[i + 1] != L' '))
                {
                    auto end = line.find(L'*', i + 1);
                    if (end != std::wstring::npos && end > i + 1)
                    {
                        flushPlain();
                        runs.push_back({ line.substr(i + 1, end - i - 1), InlineStyle::Italic });
                        i = end + 1;
                        continue;
                    }
                }
                if (line[i] == L'[')
                {
                    auto rb = line.find(L"](", i + 1);
                    if (rb != std::wstring::npos)
                    {
                        auto rp = line.find(L')', rb + 2);
                        if (rp != std::wstring::npos)
                        {
                            flushPlain();
                            runs.push_back({ line.substr(i + 1, rb - i - 1), InlineStyle::Link });
                            i = rp + 1;
                            continue;
                        }
                    }
                }
                plain.push_back(line[i++]);
            }
            flushPlain();
            return runs;
        }

        std::wstring DecodeHtmlEntities(const std::wstring& s)
        {
            std::wstring out;
            out.reserve(s.size());
            for (size_t i = 0; i < s.size(); ++i)
            {
                if (s[i] == L'&')
                {
                    auto semi = s.find(L';', i + 1);
                    if (semi != std::wstring::npos && semi - i <= 8)
                    {
                        auto ent = s.substr(i + 1, semi - i - 1);
                        if (ent == L"amp") { out.push_back(L'&'); i = semi; continue; }
                        if (ent == L"lt") { out.push_back(L'<'); i = semi; continue; }
                        if (ent == L"gt") { out.push_back(L'>'); i = semi; continue; }
                        if (ent == L"quot") { out.push_back(L'"'); i = semi; continue; }
                        if (ent == L"apos" || ent == L"#39") { out.push_back(L'\''); i = semi; continue; }
                        if (ent == L"nbsp") { out.push_back(L' '); i = semi; continue; }
                    }
                }
                out.push_back(s[i]);
            }
            return out;
        }
    }

    SmartInspection SmartTools::InspectText(const std::wstring& rawText)
    {
        SmartInspection info;
        std::wstring s = TrimWs(rawText);
        if (s.empty() || s.size() > 65536) return info;

        // 1. JWT Token (eyJ... . eyJ... . sig)
        if (s.find(L'\n') == std::wstring::npos && s.size() >= 32)
        {
            auto d1 = s.find(L'.');
            auto d2 = (d1 != std::wstring::npos) ? s.find(L'.', d1 + 1) : std::wstring::npos;
            auto d3 = (d2 != std::wstring::npos) ? s.find(L'.', d2 + 1) : std::wstring::npos;
            if (d1 != std::wstring::npos && d2 != std::wstring::npos && d3 == std::wstring::npos &&
                d1 >= 8 && (d2 - d1) >= 8 && (s.size() - d2) >= 8)
            {
                auto hdrBytes = TextTransforms::Base64DecodeBytes(Base64UrlToStd(WideToUtf8(s.substr(0, d1))));
                auto payBytes = TextTransforms::Base64DecodeBytes(Base64UrlToStd(WideToUtf8(s.substr(d1 + 1, d2 - d1 - 1))));
                if (!hdrBytes.empty() && !payBytes.empty() && hdrBytes[0] == '{' && payBytes[0] == '{')
                {
                    std::wstring hdrW = TextTransforms::ApplyTransform(Utf8ToWide(reinterpret_cast<const char*>(hdrBytes.data()), static_cast<int>(hdrBytes.size())), PasteTransform::PrettyJson);
                    std::wstring payW = TextTransforms::ApplyTransform(Utf8ToWide(reinterpret_cast<const char*>(payBytes.data()), static_cast<int>(payBytes.size())), PasteTransform::PrettyJson);

                    // Check "exp" claim
                    std::wstring badge = L"JWT Token";
                    std::wsmatch m;
                    std::wregex expRe(LR"("exp"\s*:\s*(\d{9,11}))");
                    if (std::regex_search(payW, m, expRe))
                    {
                        try
                        {
                            int64_t exp = std::stoll(m[1].str());
                            using namespace std::chrono;
                            int64_t now = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
                            if (exp < now)
                            {
                                badge = L"JWT Token \x00B7 Expired";
                                info.isWarning = true;
                            }
                            else
                            {
                                int64_t rem = exp - now;
                                badge = L"JWT Token \x00B7 Valid (" +
                                    (rem >= 86400 ? std::to_wstring(rem / 86400) + L"d" :
                                     rem >= 3600 ? std::to_wstring(rem / 3600) + L"h" :
                                     std::to_wstring(rem / 60) + L"m") + L" left)";
                            }
                        }
                        catch (...) {}
                    }
                    info.kind = SmartInspectKind::Jwt;
                    info.badgeTitle = badge;
                    info.decodedDisplay = L"// Header\n" + hdrW + L"\n\n// Payload\n" + payW;
                    info.copyPayload = payW;
                    return info;
                }
            }
        }

        // 2. Unix Timestamp (10-digit seconds or 13-digit milliseconds between 2000-01-01 and 2100-01-01)
        if (s.size() == 10 || s.size() == 13)
        {
            bool allDigits = std::all_of(s.begin(), s.end(), [](wchar_t c) { return c >= L'0' && c <= L'9'; });
            if (allDigits)
            {
                try
                {
                    int64_t raw = std::stoll(s);
                    int64_t sec = (s.size() == 13) ? (raw / 1000) : raw;
                    if (sec >= 946684800LL && sec <= 4102444800LL)
                    {
                        info.kind = SmartInspectKind::UnixTimestamp;
                        info.badgeTitle = (s.size() == 13) ? L"Unix Timestamp (ms)" : L"Unix Timestamp (sec)";
                        info.decodedDisplay = FormatEpochBoth(sec);
                        info.copyPayload = info.decodedDisplay;
                        return info;
                    }
                }
                catch (...) {}
            }
        }

        // 3. JSON Validator & Pretty Formatter
        if ((s.front() == L'{' && s.back() == L'}') || (s.front() == L'[' && s.back() == L']'))
        {
            std::string u8 = WideToUtf8(s);
            JsonValidator val(u8);
            std::string err, rootKind;
            int topCount = 0;
            if (val.Validate(err, topCount, rootKind))
            {
                info.kind = SmartInspectKind::JsonValid;
                info.badgeTitle = L"Valid JSON \x00B7 " + Utf8ToWide(rootKind) + L" (" + std::to_wstring(topCount) +
                    (rootKind == "object" ? L" keys)" : L" items)");
                info.decodedDisplay = TextTransforms::ApplyTransform(s, PasteTransform::PrettyJson);
                info.copyPayload = info.decodedDisplay;
            }
            else
            {
                info.kind = SmartInspectKind::JsonInvalid;
                info.badgeTitle = L"Invalid JSON";
                info.decodedDisplay = Utf8ToWide(err);
                info.copyPayload = info.decodedDisplay;
                info.isWarning = true;
            }
            return info;
        }

        // 4. Base64 String Decoder (single-line, multiple of 4, >= 16 chars, contains non-alpha or '=' or uppercase+digits)
        if (s.size() >= 16 && s.size() <= 8192 && (s.size() % 4 == 0) && s.find(L'\n') == std::wstring::npos)
        {
            bool validChars = true;
            bool hasSignal = false;
            for (wchar_t c : s)
            {
                if ((c >= L'A' && c <= L'Z') || (c >= L'a' && c <= L'z') || (c >= L'0' && c <= L'9') || c == L'+' || c == L'/' || c == L'=')
                {
                    if (c == L'=' || c == L'+' || c == L'/' || (c >= L'0' && c <= L'9')) hasSignal = true;
                }
                else
                {
                    validChars = false;
                    break;
                }
            }
            if (validChars && hasSignal)
            {
                auto decoded = TextTransforms::Base64DecodeBytes(WideToUtf8(s));
                if (decoded.size() >= 4 && IsPrintableUtf8(decoded))
                {
                    std::wstring decodedW = Utf8ToWide(reinterpret_cast<const char*>(decoded.data()), static_cast<int>(decoded.size()));
                    if (!decodedW.empty())
                    {
                        info.kind = SmartInspectKind::Base64;
                        info.badgeTitle = L"Base64 Decoded (" + std::to_wstring(decoded.size()) + L" bytes)";
                        info.decodedDisplay = decodedW;
                        info.copyPayload = decodedW;
                        return info;
                    }
                }
            }
        }

        return info;
    }

    bool SmartTools::GenerateQrPng(const std::wstring& text, int scalePx, std::vector<uint8_t>& outPng)
    {
        std::string u8 = WideToUtf8(text);
        if (u8.empty() || u8.size() > 270) return false;

        int modSize = 0;
        std::vector<uint8_t> modules;
        if (!BuildQrMatrix(u8, modSize, modules)) return false;

        int scale = std::clamp(scalePx, 2, 16);
        constexpr int quiet = 4;
        uint32_t imgDim = static_cast<uint32_t>((modSize + quiet * 2) * scale);
        std::vector<uint8_t> bgra(static_cast<size_t>(imgDim) * imgDim * 4, 255); // Pure white background

        for (int my = 0; my < modSize; ++my)
        {
            for (int mx = 0; mx < modSize; ++mx)
            {
                if (!modules[static_cast<size_t>(my) * modSize + mx]) continue;
                int px0 = (mx + quiet) * scale;
                int py0 = (my + quiet) * scale;
                for (int dy = 0; dy < scale; ++dy)
                {
                    uint8_t* row = bgra.data() + (static_cast<size_t>(py0 + dy) * imgDim + px0) * 4;
                    for (int dx = 0; dx < scale; ++dx)
                    {
                        row[dx * 4 + 0] = 0x16;
                        row[dx * 4 + 1] = 0x16;
                        row[dx * 4 + 2] = 0x16;
                        row[dx * 4 + 3] = 0xFF;
                    }
                }
            }
        }
        return ImageUtils::EncodeBgraToPng(imgDim, imgDim, bgra.data(), outPng);
    }

    DiffResult SmartTools::ComputeLineDiff(const std::wstring& leftText, const std::wstring& rightText)
    {
        auto splitLines = [](const std::wstring& txt) {
            std::vector<std::wstring> out;
            std::wstringstream ss(txt);
            std::wstring line;
            while (std::getline(ss, line))
            {
                if (!line.empty() && line.back() == L'\r') line.pop_back();
                out.push_back(std::move(line));
            }
            return out;
        };

        auto a = splitLines(leftText);
        auto b = splitLines(rightText);

        DiffResult res;
        constexpr size_t kMaxDiffLines = 600;
        if (a.size() > kMaxDiffLines) { a.resize(kMaxDiffLines); res.truncated = true; }
        if (b.size() > kMaxDiffLines) { b.resize(kMaxDiffLines); res.truncated = true; }

        size_t n = a.size(), m = b.size();
        // Flat DP table for LCS: (n+1) x (m+1) uint16_t (~720 KB worst case, stack-free)
        std::vector<uint16_t> dp((n + 1) * (m + 1), 0);
        auto at = [&](size_t i, size_t j) -> uint16_t& { return dp[i * (m + 1) + j]; };

        for (size_t i = n; i-- > 0;)
        {
            for (size_t j = m; j-- > 0;)
            {
                if (a[i] == b[j]) at(i, j) = static_cast<uint16_t>(at(i + 1, j + 1) + 1);
                else at(i, j) = (std::max)(at(i + 1, j), at(i, j + 1));
            }
        }

        size_t i = 0, j = 0;
        while (i < n || j < m)
        {
            if (i < n && j < m && a[i] == b[j])
            {
                res.lines.push_back({ DiffLineKind::Same, static_cast<int>(i + 1), static_cast<int>(j + 1), a[i] });
                res.unchangedCount++;
                ++i; ++j;
            }
            else if (j < m && (i == n || at(i, j + 1) >= at(i + 1, j)))
            {
                res.lines.push_back({ DiffLineKind::Added, 0, static_cast<int>(j + 1), b[j] });
                res.addedCount++;
                ++j;
            }
            else
            {
                res.lines.push_back({ DiffLineKind::Removed, static_cast<int>(i + 1), 0, a[i] });
                res.removedCount++;
                ++i;
            }
        }
        return res;
    }

    std::vector<CustomTransformRule> SmartTools::ParseCustomTransforms(const std::wstring& raw)
    {
        std::vector<CustomTransformRule> out;
        if (raw.empty()) return out;

        // Format: Base64-encoded UTF-8 lines or simple "Name||Pattern||Replace||Steps" separated by ";;;"
        size_t pos = 0;
        while (pos < raw.size())
        {
            size_t next = raw.find(L";;;", pos);
            std::wstring entry = (next == std::wstring::npos) ? raw.substr(pos) : raw.substr(pos, next - pos);
            pos = (next == std::wstring::npos) ? raw.size() : next + 3;
            if (entry.empty()) continue;

            std::vector<std::wstring> parts;
            size_t p = 0;
            for (int k = 0; k < 3; ++k)
            {
                size_t sep = entry.find(L"||", p);
                if (sep == std::wstring::npos) break;
                parts.push_back(entry.substr(p, sep - p));
                p = sep + 2;
            }
            parts.push_back(entry.substr(p));
            if (parts.size() >= 4 && !parts[0].empty())
            {
                out.push_back({ parts[0], parts[1], parts[2], parts[3] });
            }
        }
        return out;
    }

    std::wstring SmartTools::SerializeCustomTransforms(const std::vector<CustomTransformRule>& rules)
    {
        auto sanitize = [](std::wstring s) {
            // Strip delimiters to preserve serialization integrity
            size_t p = 0;
            while ((p = s.find(L";;;", p)) != std::wstring::npos) s.erase(p, 3);
            p = 0;
            while ((p = s.find(L"||", p)) != std::wstring::npos) s.erase(p, 2);
            for (wchar_t& c : s) if (c == L'\r' || c == L'\n') c = L' ';
            return s;
        };

        std::wstring out;
        for (size_t i = 0; i < rules.size(); ++i)
        {
            if (i > 0) out += L";;;";
            out += sanitize(rules[i].name) + L"||" + sanitize(rules[i].pattern) + L"||" +
                   sanitize(rules[i].replacement) + L"||" + sanitize(rules[i].chainSteps);
        }
        return out;
    }

    std::wstring SmartTools::ApplyCustomTransform(const std::wstring& input, const CustomTransformRule& rule, std::wstring* outError)
    {
        std::wstring result = input;

        // 1. Run built-in chain steps first (comma-separated)
        if (!rule.chainSteps.empty())
        {
            size_t pos = 0;
            while (pos < rule.chainSteps.size())
            {
                size_t comma = rule.chainSteps.find(L',', pos);
                std::wstring rawStep = (comma == std::wstring::npos)
                    ? rule.chainSteps.substr(pos)
                    : rule.chainSteps.substr(pos, comma - pos);
                pos = (comma == std::wstring::npos) ? rule.chainSteps.size() : comma + 1;
                size_t lead = 0;
                while (lead < rawStep.size() && std::iswspace(rawStep[lead])) ++lead;
                std::wstring ltrim = rawStep.substr(lead);
                std::wstring step = TrimWs(ltrim);
                if (step.empty()) continue;

                std::wstring low = step;
                std::transform(low.begin(), low.end(), low.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });

                if (low == L"trim") result = TextTransforms::ApplyTransform(result, PasteTransform::Trimmed);
                else if (low == L"strip_blank") result = TextTransforms::ApplyTransform(result, PasteTransform::StripBlankLines);
                else if (low == L"sort_unique") result = TextTransforms::ApplyTransform(result, PasteTransform::SortUniqueLines);
                else if (low == L"upper") result = TextTransforms::ApplyTransform(result, PasteTransform::Uppercase);
                else if (low == L"lower") result = TextTransforms::ApplyTransform(result, PasteTransform::Lowercase);
                else if (low == L"title") result = TextTransforms::ApplyTransform(result, PasteTransform::TitleCase);
                else if (low == L"single_line") result = TextTransforms::ApplyTransform(result, PasteTransform::SingleLine);
                else if (low.rfind(L"prefix:", 0) == 0)
                {
                    std::wstring pref = ltrim.substr(7);
                    std::wstringstream ss(result);
                    std::wstring line, out;
                    bool first = true;
                    while (std::getline(ss, line))
                    {
                        if (!line.empty() && line.back() == L'\r') line.pop_back();
                        if (!first) out += L"\n";
                        out += pref + line;
                        first = false;
                    }
                    result = std::move(out);
                }
                else if (low.rfind(L"suffix:", 0) == 0)
                {
                    std::wstring suf = ltrim.substr(7);
                    std::wstringstream ss(result);
                    std::wstring line, out;
                    bool first = true;
                    while (std::getline(ss, line))
                    {
                        if (!line.empty() && line.back() == L'\r') line.pop_back();
                        if (!first) out += L"\n";
                        out += line + suf;
                        first = false;
                    }
                    result = std::move(out);
                }
            }
        }

        // 2. Apply optional Regex find-and-replace
        if (!rule.pattern.empty())
        {
            try
            {
                std::wregex re(rule.pattern, std::regex_constants::ECMAScript);
                result = std::regex_replace(result, re, rule.replacement);
            }
            catch (const std::exception& ex)
            {
                if (outError) *outError = Utf8ToWide(ex.what());
            }
        }

        return result;
    }

    bool SmartTools::LooksLikeMarkdown(const std::wstring& text)
    {
        if (text.size() < 8) return false;
        int score = 0;
        if (text.find(L"\n# ") != std::wstring::npos || text.rfind(L"# ", 0) == 0 ||
            text.find(L"\n## ") != std::wstring::npos || text.rfind(L"## ", 0) == 0 ||
            text.find(L"\n### ") != std::wstring::npos || text.rfind(L"### ", 0) == 0) score += 2;
        if (text.find(L"**") != std::wstring::npos) score += 2;
        if (text.find(L"```") != std::wstring::npos) score += 2;
        if (text.find(L"](") != std::wstring::npos) score += 2;
        if (text.find(L"\n- ") != std::wstring::npos || text.find(L"\n* ") != std::wstring::npos ||
            text.rfind(L"- ", 0) == 0) score += 1;
        if (text.find(L"\n> ") != std::wstring::npos || text.rfind(L"> ", 0) == 0) score += 1;
        return score >= 2;
    }

    std::vector<FormattedBlock> SmartTools::ParseMarkdown(const std::wstring& text)
    {
        std::vector<FormattedBlock> blocks;
        std::wstringstream ss(text);
        std::wstring line;
        bool inCode = false;
        std::wstring codeAcc;

        while (std::getline(ss, line))
        {
            if (!line.empty() && line.back() == L'\r') line.pop_back();
            if (blocks.size() > 160) break;

            if (line.rfind(L"```", 0) == 0)
            {
                if (inCode)
                {
                    blocks.push_back({ FormattedBlockKind::CodeBlock, { { codeAcc, InlineStyle::Code } } });
                    codeAcc.clear();
                    inCode = false;
                }
                else
                {
                    inCode = true;
                }
                continue;
            }
            if (inCode)
            {
                if (!codeAcc.empty()) codeAcc += L"\n";
                codeAcc += line;
                continue;
            }

            std::wstring trimmed = TrimWs(line);
            if (trimmed.empty()) continue;

            if (trimmed.rfind(L"### ", 0) == 0)
                blocks.push_back({ FormattedBlockKind::Heading3, ParseInlineMarkdown(trimmed.substr(4)) });
            else if (trimmed.rfind(L"## ", 0) == 0)
                blocks.push_back({ FormattedBlockKind::Heading2, ParseInlineMarkdown(trimmed.substr(3)) });
            else if (trimmed.rfind(L"# ", 0) == 0)
                blocks.push_back({ FormattedBlockKind::Heading1, ParseInlineMarkdown(trimmed.substr(2)) });
            else if (trimmed.rfind(L"- ", 0) == 0 || trimmed.rfind(L"* ", 0) == 0)
                blocks.push_back({ FormattedBlockKind::Bullet, ParseInlineMarkdown(trimmed.substr(2)) });
            else if (trimmed.rfind(L"> ", 0) == 0)
                blocks.push_back({ FormattedBlockKind::Quote, ParseInlineMarkdown(trimmed.substr(2)) });
            else
                blocks.push_back({ FormattedBlockKind::Paragraph, ParseInlineMarkdown(trimmed) });
        }

        if (inCode && !codeAcc.empty())
            blocks.push_back({ FormattedBlockKind::CodeBlock, { { codeAcc, InlineStyle::Code } } });

        return blocks;
    }

    std::vector<FormattedBlock> SmartTools::ParseHtmlFragment(const std::wstring& cfHtml)
    {
        std::vector<FormattedBlock> blocks;
        if (cfHtml.empty()) return blocks;

        // Extract StartFragment..EndFragment if present (standard Windows CF_HTML)
        std::wstring body = cfHtml;
        auto sf = body.find(L"<!--StartFragment-->");
        auto ef = body.find(L"<!--EndFragment-->");
        if (sf != std::wstring::npos)
        {
            sf += 20;
            body = (ef != std::wstring::npos && ef > sf) ? body.substr(sf, ef - sf) : body.substr(sf);
        }
        else
        {
            auto lt = body.find(L'<');
            if (lt != std::wstring::npos) body = body.substr(lt);
        }

        FormattedBlock cur;
        cur.kind = FormattedBlockKind::Paragraph;
        bool bold = false, italic = false, code = false, link = false, skipContent = false;
        std::wstring buf;

        auto flushBuf = [&]() {
            auto decoded = DecodeHtmlEntities(buf);
            buf.clear();
            if (decoded.empty()) return;
            InlineStyle st = code ? InlineStyle::Code : link ? InlineStyle::Link : bold ? InlineStyle::Bold : italic ? InlineStyle::Italic : InlineStyle::Plain;
            cur.runs.push_back({ std::move(decoded), st });
        };
        auto flushBlock = [&]() {
            flushBuf();
            if (!cur.runs.empty() && blocks.size() < 160)
                blocks.push_back(std::move(cur));
            cur = FormattedBlock{};
            cur.kind = FormattedBlockKind::Paragraph;
        };

        for (size_t i = 0; i < body.size(); ++i)
        {
            if (body[i] == L'<')
            {
                auto close = body.find(L'>', i + 1);
                if (close == std::wstring::npos) break;
                std::wstring tag = body.substr(i + 1, close - i - 1);
                i = close;

                // Extract lowercase tag name
                bool isClose = (!tag.empty() && tag[0] == L'/');
                size_t start = isClose ? 1 : 0;
                while (start < tag.size() && std::iswspace(tag[start])) ++start;
                size_t end = start;
                while (end < tag.size() && !std::iswspace(tag[end]) && tag[end] != L'/') ++end;
                std::wstring name = tag.substr(start, end - start);
                std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });

                if (name == L"style" || name == L"script" || name == L"head") { skipContent = !isClose; continue; }
                if (skipContent) continue;

                if (name == L"b" || name == L"strong") { flushBuf(); bold = !isClose; }
                else if (name == L"i" || name == L"em") { flushBuf(); italic = !isClose; }
                else if (name == L"code" || name == L"pre") { flushBuf(); code = !isClose; }
                else if (name == L"a") { flushBuf(); link = !isClose; }
                else if (name == L"br") { flushBlock(); }
                else if (name == L"h1") { flushBlock(); if (!isClose) cur.kind = FormattedBlockKind::Heading1; }
                else if (name == L"h2") { flushBlock(); if (!isClose) cur.kind = FormattedBlockKind::Heading2; }
                else if (name == L"h3" || name == L"h4") { flushBlock(); if (!isClose) cur.kind = FormattedBlockKind::Heading3; }
                else if (name == L"li") { flushBlock(); if (!isClose) cur.kind = FormattedBlockKind::Bullet; }
                else if (name == L"blockquote") { flushBlock(); if (!isClose) cur.kind = FormattedBlockKind::Quote; }
                else if (name == L"p" || name == L"div" || name == L"tr") { flushBlock(); }
            }
            else if (!skipContent)
            {
                wchar_t c = body[i];
                if (c == L'\r' || c == L'\n' || c == L'\t') c = L' ';
                if (c == L' ' && (buf.empty() || buf.back() == L' ')) continue;
                buf.push_back(c);
            }
        }
        flushBlock();
        return blocks;
    }
}
