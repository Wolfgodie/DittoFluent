#include "pch.h"
#include "Core/ClipboardMonitor.h"
#include "Core/ImageUtils.h"
#include "Core/OcrAndSyntax.h"
#include "Core/TextTransforms.h"
#include "Core/TrayAndHotkey.h"
#include <shlobj.h>
#include <chrono>

#include <shellapi.h>
#include <psapi.h>
#include <algorithm>
#include <cwctype>
#include <thread>

namespace DittoFluent::Core
{
    namespace
    {
        UINT GetRegisteredFormat(const wchar_t* name)
        {
            return RegisterClipboardFormatW(name);
        }

        bool OpenClipboardWithRetry(HWND owner = nullptr)
        {
            for (int i = 0; i < 8; ++i)
            {
                if (OpenClipboard(owner)) return true;
                Sleep(15);
            }
            return false;
        }

        bool CopyGlobalData(HANDLE hMem, std::vector<uint8_t>& out, size_t maxBytes)
        {
            if (!hMem) return false;
            SIZE_T sz = GlobalSize(hMem);
            if (sz == 0 || sz > maxBytes) return false;
            void* ptr = GlobalLock(hMem);
            if (!ptr) return false;
            out.resize(sz);
            std::memcpy(out.data(), ptr, sz);
            GlobalUnlock(hMem);
            return true;
        }

        bool SetClipboardBlob(UINT format, const void* data, size_t size)
        {
            if (!data || size == 0) return false;
            HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, size);
            if (!hMem) return false;
            void* dst = GlobalLock(hMem);
            if (!dst) { GlobalFree(hMem); return false; }
            std::memcpy(dst, data, size);
            GlobalUnlock(hMem);
            if (!SetClipboardData(format, hMem))
            {
                GlobalFree(hMem);
                return false;
            }
            return true;
        }
    }

    ClipboardMonitor::ClipboardMonitor(Database& db, SettingsManager& settings)
        : m_db(db), m_settings(settings)
    {
    }

    std::wstring ClipboardMonitor::GetProcessExeNameForHwnd(HWND hwnd)
    {
        if (!hwnd || !IsWindow(hwnd)) return {};
        DWORD pid = 0;
        GetWindowThreadProcessId(hwnd, &pid);
        if (!pid) return {};
        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!hProc) return {};
        wchar_t path[MAX_PATH]{};
        DWORD sz = MAX_PATH;
        std::wstring exeName;
        if (QueryFullProcessImageNameW(hProc, 0, path, &sz))
        {
            std::wstring full(path, sz);
            auto slash = full.find_last_of(L"\\/");
            exeName = (slash != std::wstring::npos) ? full.substr(slash + 1) : full;
        }
        CloseHandle(hProc);
        return exeName;
    }

    std::wstring ClipboardMonitor::GetClipboardOwnerExeName() const
    {
        HWND owner = GetClipboardOwner();
        if (!owner) owner = GetForegroundWindow();
        return GetProcessExeNameForHwnd(owner);
    }

    bool ClipboardMonitor::ShouldIgnoreCurrentClipboard() const
    {
        if (!m_settings.Settings().honorPrivacyFormats) return false;

        // Honor Windows Cloud Clipboard & Password Manager exclusion formats!
        static const UINT fmtExcludeMonitor = GetRegisteredFormat(L"ExcludeClipboardContentFromMonitorProcessing");
        static const UINT fmtCanIncludeHistory = GetRegisteredFormat(L"CanIncludeInClipboardHistory");
        static const UINT fmtIgnoreDitto = GetRegisteredFormat(L"Clipboard Viewer Ignore");

        if (IsClipboardFormatAvailable(fmtExcludeMonitor) || IsClipboardFormatAvailable(fmtIgnoreDitto))
            return true;

        if (IsClipboardFormatAvailable(fmtCanIncludeHistory))
        {
            HANDLE h = GetClipboardData(fmtCanIncludeHistory);
            if (h && GlobalSize(h) >= sizeof(DWORD))
            {
                auto* val = static_cast<DWORD*>(GlobalLock(h));
                bool block = (val && *val == 0);
                GlobalUnlock(h);
                if (block) return true;
            }
        }
        return false;
    }

    bool ClipboardMonitor::HandleClipboardUpdate(int64_t& outNewClipId)
    {
        outNewClipId = -1;
        if (m_settings.Settings().capturePaused) return false;
        if (m_isSelfWriting.load()) return false;

        DWORD seq = GetClipboardSequenceNumber();
        if (seq != 0 && seq == m_ignoreSeqNumber.load()) return false;

        auto sourceApp = GetClipboardOwnerExeName();
        if (m_settings.IsProcessExcluded(sourceApp)) return false;

        if (!OpenClipboardWithRetry()) return false;

        struct ScopedClose { ~ScopedClose() { CloseClipboard(); } } closeGuard;

        if (ShouldIgnoreCurrentClipboard()) return false;

        static const UINT fmtPng = GetRegisteredFormat(L"PNG");
        static const UINT fmtHtml = GetRegisteredFormat(L"HTML Format");
        static const UINT fmtRtf = GetRegisteredFormat(L"Rich Text Format");

        size_t maxBytes = static_cast<size_t>(m_settings.Settings().maxClipSizeMB) * 1024ull * 1024ull;
        std::vector<ClipFormatBlob> formats;
        std::wstring plainText;
        std::wstring title;
        int imgW = 0, imgH = 0;

        // 1. Files (CF_HDROP)
        if (IsClipboardFormatAvailable(CF_HDROP))
        {
            HANDLE hDrop = GetClipboardData(CF_HDROP);
            std::vector<uint8_t> raw;
            if (CopyGlobalData(hDrop, raw, maxBytes))
            {
                UINT count = DragQueryFileW(reinterpret_cast<HDROP>(hDrop), 0xFFFFFFFF, nullptr, 0);
                std::wstring filesDesc;
                for (UINT i = 0; i < count && i < 6; ++i)
                {
                    wchar_t fpath[MAX_PATH]{};
                    if (DragQueryFileW(reinterpret_cast<HDROP>(hDrop), i, fpath, MAX_PATH) > 0)
                    {
                        if (!filesDesc.empty()) filesDesc += L"\n";
                        filesDesc += fpath;
                    }
                }
                if (count > 6)
                    filesDesc += L"\n+" + std::to_wstring(count - 6) + L" more files";
                title = filesDesc;
                plainText = filesDesc;
                formats.push_back({ L"CF_HDROP", std::move(raw) });
            }
        }

        // 2. Unicode Text
        if (IsClipboardFormatAvailable(CF_UNICODETEXT))
        {
            HANDLE hTxt = GetClipboardData(CF_UNICODETEXT);
            std::vector<uint8_t> raw;
            if (CopyGlobalData(hTxt, raw, maxBytes))
            {
                const wchar_t* wptr = reinterpret_cast<const wchar_t*>(raw.data());
                size_t wlen = raw.size() / sizeof(wchar_t);
                while (wlen > 0 && wptr[wlen - 1] == L'\0') --wlen;
                plainText.assign(wptr, wlen);
                if (title.empty()) title = Database::MakePreviewTitle(plainText);
                formats.push_back({ L"CF_UNICODETEXT", std::move(raw) });
            }
        }

        // 3. HTML Format
        if (IsClipboardFormatAvailable(fmtHtml))
        {
            std::vector<uint8_t> raw;
            if (CopyGlobalData(GetClipboardData(fmtHtml), raw, maxBytes))
                formats.push_back({ L"HTML Format", std::move(raw) });
        }

        // 4. Rich Text Format
        if (IsClipboardFormatAvailable(fmtRtf))
        {
            std::vector<uint8_t> raw;
            if (CopyGlobalData(GetClipboardData(fmtRtf), raw, maxBytes))
                formats.push_back({ L"Rich Text Format", std::move(raw) });
        }

        // 5. Images: prefer compressed PNG; convert CF_DIB -> PNG to keep DB ultra-small!
        bool capturedPng = false;
        if (IsClipboardFormatAvailable(fmtPng))
        {
            std::vector<uint8_t> raw;
            if (CopyGlobalData(GetClipboardData(fmtPng), raw, maxBytes))
            {
                ImageUtils::PeekDimensions(raw.data(), raw.size(), false, imgW, imgH);
                formats.push_back({ L"PNG", std::move(raw) });
                capturedPng = true;
            }
        }

        if (!capturedPng && IsClipboardFormatAvailable(CF_DIB))
        {
            std::vector<uint8_t> dib;
            if (CopyGlobalData(GetClipboardData(CF_DIB), dib, maxBytes * 4))
            {
                if (m_settings.Settings().storePngOnlyForImages)
                {
                    DecodedImageInfo pngInfo;
                    if (ImageUtils::DibToPng(dib.data(), dib.size(), pngInfo) && pngInfo.pngBytes.size() <= maxBytes)
                    {
                        imgW = pngInfo.width;
                        imgH = pngInfo.height;
                        formats.push_back({ L"PNG", std::move(pngInfo.pngBytes) });
                        capturedPng = true;
                    }
                }
                if (!capturedPng && dib.size() <= maxBytes)
                {
                    ImageUtils::PeekDimensions(dib.data(), dib.size(), true, imgW, imgH);
                    formats.push_back({ L"CF_DIB", std::move(dib) });
                }
            }
        }

        if (formats.empty()) return false;

        if (title.empty())
        {
            if (imgW > 0 && imgH > 0)
                title = L"Image " + std::to_wstring(imgW) + L" × " + std::to_wstring(imgH);
            else
                title = formats.front().formatName;
        }

        // Compute CRC over primary payload for instant deduplication
        uint32_t crc = 0;
        if (!plainText.empty())
        {
            crc = Database::ComputeCrc32(
                reinterpret_cast<const uint8_t*>(plainText.data()),
                plainText.size() * sizeof(wchar_t));
        }
        else
        {
            crc = Database::ComputeCrc32(formats.front().data.data(), formats.front().data.size());
        }

        bool isEphemeral = false;
        int64_t expiresAt = 0;
        if (m_settings.Settings().autoExpireSecrets && !plainText.empty() && OcrAndSyntax::LooksLikeSecretOrOtp(plainText))
        {
            isEphemeral = true;
            using namespace std::chrono;
            int64_t now = duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
            expiresAt = now + (std::max)(15, m_settings.Settings().secretExpireSeconds);
        }

        outNewClipId = m_db.InsertClip(
            title,
            plainText,
            sourceApp,
            crc,
            formats,
            imgW,
            imgH,
            m_settings.Settings().deduplicateClips,
            isEphemeral,
            expiresAt);

        if (outNewClipId > 0)
        {
            // Smart Auto-Group Rule (e.g. "Code.exe=VS Code")
            auto autoGroup = m_settings.MatchAutoGroupRule(sourceApp);
            if (!autoGroup.empty())
            {
                int64_t gid = m_db.FindOrCreateGroupByName(autoGroup);
                if (gid > 0) m_db.MoveClipToGroup(outNewClipId, gid);
            }
            m_db.EnforceLimits(m_settings.Settings().maxClips, m_settings.Settings().expireDays);
            return true;
        }
        return false;
    }

    std::wstring ClipboardMonitor::TransformText(const std::wstring& input, PasteTransform transform)
    {
        return TextTransforms::ApplyTransform(input, transform);
    }

    bool ClipboardMonitor::PasteClip(int64_t clipId, PasteTransform transform, HWND targetHwnd, bool sendCtrlV, bool* outTargetElevated)
    {
        if (outTargetElevated) *outTargetElevated = false;
        auto formats = m_db.GetClipFormats(clipId);
        if (formats.empty()) return false;

        // Grab existing clipboard text first in case clip uses {{clipboard}} variable
        std::wstring currentClipboardText;
        std::wstring rawPlain = m_db.GetClipPlainText(clipId);
        bool hasVars = (transform != PasteTransform::CopyImageAsFile) && TextTransforms::HasSnippetVariables(rawPlain);
        if (hasVars && rawPlain.find(L"{{clipboard}}") != std::wstring::npos)
        {
            if (OpenClipboardWithRetry())
            {
                if (IsClipboardFormatAvailable(CF_UNICODETEXT))
                {
                    HANDLE hTxt = GetClipboardData(CF_UNICODETEXT);
                    if (hTxt)
                    {
                        SIZE_T sz = GlobalSize(hTxt);
                        if (sz >= sizeof(wchar_t))
                        {
                            const wchar_t* wp = static_cast<const wchar_t*>(GlobalLock(hTxt));
                            if (wp)
                            {
                                size_t wl = sz / sizeof(wchar_t);
                                while (wl > 0 && wp[wl - 1] == L'\0') --wl;
                                currentClipboardText.assign(wp, wl);
                                GlobalUnlock(hTxt);
                            }
                        }
                    }
                }
                CloseClipboard();
            }
        }

        // Handle "Copy Image as Base64 Data URI"
        if (transform == PasteTransform::CopyImageAsBase64)
        {
            std::vector<uint8_t> rawImg;
            bool isDib = false;
            if (!m_db.GetClipPrimaryImage(clipId, rawImg, isDib)) return false;
            std::vector<uint8_t> png;
            if (isDib)
            {
                DecodedImageInfo info;
                if (!ImageUtils::DibToPng(rawImg.data(), rawImg.size(), info)) return false;
                png = std::move(info.pngBytes);
            }
            else png = std::move(rawImg);

            auto uri = TextTransforms::BytesToBase64DataUri(png, L"image/png");
            if (uri.empty()) return false;
            bool ok = PastePlainTextString(uri, targetHwnd, sendCtrlV, outTargetElevated);
            if (ok) m_db.TouchLastPasted(clipId);
            return ok;
        }

        // Per-app auto plain-text rule (e.g. always paste unformatted into Word/Outlook)
        HWND resolvedForRule = (targetHwnd && IsWindow(targetHwnd)) ? targetHwnd : GetForegroundWindow();
        std::wstring targetExe = GetProcessExeNameForHwnd(resolvedForRule);
        if (transform == PasteTransform::Default && !rawPlain.empty() && m_settings.ShouldForcePlainText(targetExe))
            transform = PasteTransform::PlainText;

        // Handle "Copy Image as File" (CF_HDROP pointing to temp PNG file)
        if (transform == PasteTransform::CopyImageAsFile)
        {
            std::vector<uint8_t> rawImg;
            bool isDib = false;
            if (!m_db.GetClipPrimaryImage(clipId, rawImg, isDib)) return false;
            std::vector<uint8_t> png;
            if (isDib)
            {
                DecodedImageInfo info;
                if (!ImageUtils::DibToPng(rawImg.data(), rawImg.size(), info)) return false;
                png = std::move(info.pngBytes);
            }
            else png = std::move(rawImg);

            std::wstring tmpPath = TextTransforms::WriteTempImageFile(png, clipId);
            if (tmpPath.empty()) return false;

            size_t totalBytes = sizeof(DROPFILES) + (tmpPath.size() + 2) * sizeof(wchar_t);
            std::vector<uint8_t> dropBuf(totalBytes, 0);
            auto* df = reinterpret_cast<DROPFILES*>(dropBuf.data());
            df->pFiles = sizeof(DROPFILES);
            df->fWide = TRUE;
            std::memcpy(dropBuf.data() + sizeof(DROPFILES), tmpPath.c_str(), tmpPath.size() * sizeof(wchar_t));

            m_isSelfWriting.store(true);
            bool wrote = false;
            if (OpenClipboardWithRetry())
            {
                EmptyClipboard();
                wrote = SetClipboardBlob(CF_HDROP, dropBuf.data(), dropBuf.size());
                CloseClipboard();
                m_ignoreSeqNumber.store(GetClipboardSequenceNumber());
            }
            m_isSelfWriting.store(false);
            if (wrote) m_db.TouchLastPasted(clipId);
            return wrote;
        }

        m_isSelfWriting.store(true);
        bool wroteAny = false;

        if (OpenClipboardWithRetry())
        {
            EmptyClipboard();

            // If user requested PlainText/Transform on a clip that has text, paste transformed plain text;
            // if the clip is an image/file with no plain text, gracefully fall back to pasting its native formats!
            bool useTextPath = (transform != PasteTransform::Default || hasVars) && !rawPlain.empty();
            if (useTextPath)
            {
                std::wstring expanded = hasVars
                    ? TextTransforms::ExpandSnippetVariables(rawPlain, currentClipboardText)
                    : rawPlain;
                std::wstring plain = (transform != PasteTransform::Default)
                    ? TransformText(expanded, transform)
                    : expanded;
                if (!plain.empty())
                {
                    wroteAny = SetClipboardBlob(CF_UNICODETEXT, plain.c_str(), (plain.size() + 1) * sizeof(wchar_t));
                }
            }
            else
            {
                static const UINT fmtPng = GetRegisteredFormat(L"PNG");
                static const UINT fmtHtml = GetRegisteredFormat(L"HTML Format");
                static const UINT fmtRtf = GetRegisteredFormat(L"Rich Text Format");

                bool hasDib = false;
                const ClipFormatBlob* pngBlob = nullptr;

                for (const auto& b : formats)
                {
                    if (b.formatName == L"CF_DIB") hasDib = true;
                    if (b.formatName == L"PNG") pngBlob = &b;

                    UINT fmtId = 0;
                    if (b.formatName == L"CF_UNICODETEXT") fmtId = CF_UNICODETEXT;
                    else if (b.formatName == L"CF_TEXT") fmtId = CF_TEXT;
                    else if (b.formatName == L"CF_DIB") fmtId = CF_DIB;
                    else if (b.formatName == L"CF_HDROP") fmtId = CF_HDROP;
                    else if (b.formatName == L"PNG") fmtId = fmtPng;
                    else if (b.formatName == L"HTML Format") fmtId = fmtHtml;
                    else if (b.formatName == L"Rich Text Format") fmtId = fmtRtf;
                    else fmtId = GetRegisteredFormat(b.formatName.c_str());

                    if (fmtId != 0 && SetClipboardBlob(fmtId, b.data.data(), b.data.size()))
                        wroteAny = true;
                }

                // Synthesize CF_DIB from PNG on the fly for legacy Win32 apps!
                if (pngBlob && !hasDib)
                {
                    std::vector<uint8_t> dib;
                    if (ImageUtils::PngToDib(pngBlob->data.data(), pngBlob->data.size(), dib))
                    {
                        SetClipboardBlob(CF_DIB, dib.data(), dib.size());
                    }
                }
            }

            CloseClipboard();
            m_ignoreSeqNumber.store(GetClipboardSequenceNumber());
        }

        m_isSelfWriting.store(false);

        if (!wroteAny) return false;
        m_db.TouchLastPasted(clipId);

        if (sendCtrlV)
        {
            HWND effectiveTarget = (targetHwnd && IsWindow(targetHwnd)) ? targetHwnd : GetForegroundWindow();
            if (!effectiveTarget || !IsWindow(effectiveTarget)) return true;

            DWORD targetPid = 0;
            GetWindowThreadProcessId(effectiveTarget, &targetPid);
            if (targetPid == GetCurrentProcessId()) return true;

            if (!TrayAndHotkey::IsCurrentProcessElevated() && TrayAndHotkey::IsWindowElevated(effectiveTarget))
            {
                if (outTargetElevated) *outTargetElevated = true;
                return true;
            }

            auto forceFocusTarget = [](HWND target) {
                if (!target || !IsWindow(target) || GetForegroundWindow() == target) return;
                AllowSetForegroundWindow(ASFW_ANY);
                DWORD curThread = GetCurrentThreadId();
                DWORD fgThread = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
                DWORD targetThread = GetWindowThreadProcessId(target, nullptr);
                if (fgThread && fgThread != curThread) AttachThreadInput(curThread, fgThread, TRUE);
                if (targetThread && targetThread != curThread) AttachThreadInput(curThread, targetThread, TRUE);

                if (IsIconic(target)) ShowWindow(target, SW_RESTORE);
                BringWindowToTop(target);
                SetForegroundWindow(target);

                if (targetThread && targetThread != curThread) AttachThreadInput(curThread, targetThread, FALSE);
                if (fgThread && fgThread != curThread) AttachThreadInput(curThread, fgThread, FALSE);
            };

            // If target window is NOT already foreground (e.g. user focused SearchBox or dragged pinned window), restore focus synchronously!
            forceFocusTarget(effectiveTarget);

            // Inject Ctrl+V (or Shift+Insert for legacy terminals) after configurable delay; re-verify focus on worker thread too!
            bool useShiftInsert = m_settings.ShouldUseShiftInsert(GetProcessExeNameForHwnd(effectiveTarget));
            DWORD delayMs = static_cast<DWORD>(std::clamp(m_settings.Settings().pasteDelayMs, 10, 300));
            std::thread([effectiveTarget, forceFocusTarget, useShiftInsert, delayMs]() {
                Sleep(delayMs);
                if (effectiveTarget && IsWindow(effectiveTarget))
                {
                    for (int i = 0; i < 12 && GetForegroundWindow() != effectiveTarget; ++i)
                    {
                        forceFocusTarget(effectiveTarget);
                        Sleep(15);
                    }
                }
                ClipboardMonitor::SendPasteInput(useShiftInsert);
            }).detach();
        }
        return true;
    }

    bool ClipboardMonitor::PasteCurrentClipboardAsPlainText(HWND targetHwnd)
    {
        std::wstring plain;
        if (OpenClipboardWithRetry())
        {
            if (IsClipboardFormatAvailable(CF_UNICODETEXT))
            {
                HANDLE hTxt = GetClipboardData(CF_UNICODETEXT);
                if (hTxt)
                {
                    SIZE_T sz = GlobalSize(hTxt);
                    if (sz >= sizeof(wchar_t))
                    {
                        const wchar_t* wptr = static_cast<const wchar_t*>(GlobalLock(hTxt));
                        if (wptr)
                        {
                            size_t wlen = sz / sizeof(wchar_t);
                            while (wlen > 0 && wptr[wlen - 1] == L'\0') --wlen;
                            plain.assign(wptr, wlen);
                            GlobalUnlock(hTxt);
                        }
                    }
                }
            }
            CloseClipboard();
        }

        if (plain.empty()) return false;

        m_isSelfWriting.store(true);
        bool ok = false;
        if (OpenClipboardWithRetry())
        {
            EmptyClipboard();
            ok = SetClipboardBlob(CF_UNICODETEXT, plain.c_str(), (plain.size() + 1) * sizeof(wchar_t));
            CloseClipboard();
            m_ignoreSeqNumber.store(GetClipboardSequenceNumber());
        }
        m_isSelfWriting.store(false);

        if (!ok) return false;

        bool useShiftInsert = m_settings.ShouldUseShiftInsert(GetProcessExeNameForHwnd(targetHwnd));
        DWORD delayMs = static_cast<DWORD>(std::clamp(m_settings.Settings().pasteDelayMs, 10, 300));
        std::thread([targetHwnd, useShiftInsert, delayMs]() {
            if (targetHwnd && IsWindow(targetHwnd))
                SetForegroundWindow(targetHwnd);
            Sleep(delayMs);
            ClipboardMonitor::SendPasteInput(useShiftInsert);
        }).detach();
        return true;
    }

    bool ClipboardMonitor::PastePlainTextString(const std::wstring& text, HWND targetHwnd, bool sendCtrlV, bool* outTargetElevated)
    {
        if (outTargetElevated) *outTargetElevated = false;
        if (text.empty()) return false;
        m_isSelfWriting.store(true);
        bool ok = false;
        if (OpenClipboardWithRetry())
        {
            EmptyClipboard();
            ok = SetClipboardBlob(CF_UNICODETEXT, text.c_str(), (text.size() + 1) * sizeof(wchar_t));
            CloseClipboard();
            m_ignoreSeqNumber.store(GetClipboardSequenceNumber());
        }
        m_isSelfWriting.store(false);
        if (!ok) return false;

        if (sendCtrlV)
        {
            HWND effectiveTarget = (targetHwnd && IsWindow(targetHwnd)) ? targetHwnd : GetForegroundWindow();
            if (!effectiveTarget || !IsWindow(effectiveTarget)) return true;

            DWORD targetPid = 0;
            GetWindowThreadProcessId(effectiveTarget, &targetPid);
            if (targetPid == GetCurrentProcessId()) return true;

            if (!TrayAndHotkey::IsCurrentProcessElevated() && TrayAndHotkey::IsWindowElevated(effectiveTarget))
            {
                if (outTargetElevated) *outTargetElevated = true;
                return true;
            }

            auto forceFocusTarget = [](HWND target) {
                if (!target || !IsWindow(target) || GetForegroundWindow() == target) return;
                AllowSetForegroundWindow(ASFW_ANY);
                DWORD curThread = GetCurrentThreadId();
                DWORD fgThread = GetWindowThreadProcessId(GetForegroundWindow(), nullptr);
                DWORD targetThread = GetWindowThreadProcessId(target, nullptr);
                if (fgThread && fgThread != curThread) AttachThreadInput(curThread, fgThread, TRUE);
                if (targetThread && targetThread != curThread) AttachThreadInput(curThread, targetThread, TRUE);
                if (IsIconic(target)) ShowWindow(target, SW_RESTORE);
                BringWindowToTop(target);
                SetForegroundWindow(target);
                if (targetThread && targetThread != curThread) AttachThreadInput(curThread, targetThread, FALSE);
                if (fgThread && fgThread != curThread) AttachThreadInput(curThread, fgThread, FALSE);
            };

            bool useShiftInsert = m_settings.ShouldUseShiftInsert(GetProcessExeNameForHwnd(effectiveTarget));
            DWORD delayMs = static_cast<DWORD>(std::clamp(m_settings.Settings().pasteDelayMs, 10, 300));
            forceFocusTarget(effectiveTarget);
            std::thread([effectiveTarget, forceFocusTarget, useShiftInsert, delayMs]() {
                Sleep(delayMs);
                if (effectiveTarget && IsWindow(effectiveTarget))
                {
                    for (int i = 0; i < 12 && GetForegroundWindow() != effectiveTarget; ++i)
                    {
                        forceFocusTarget(effectiveTarget);
                        Sleep(15);
                    }
                }
                ClipboardMonitor::SendPasteInput(useShiftInsert);
            }).detach();
        }
        return true;
    }

    void ClipboardMonitor::SendPasteInput(bool useShiftInsert)
    {
        // Release ALL currently held left/right modifier keys (critical when triggered via Ctrl+Alt+V, Ctrl+Shift+V, Shift+Enter, Alt+1..9)
        std::vector<INPUT> inputs;
        auto addKey = [&](WORD vk, DWORD flags) {
            INPUT in{};
            in.type = INPUT_KEYBOARD;
            in.ki.wVk = vk;
            in.ki.wScan = static_cast<WORD>(MapVirtualKeyW(vk, MAPVK_VK_TO_VSC));
            in.ki.dwFlags = flags;
            inputs.push_back(in);
        };

        const WORD heldMods[] = {
            VK_LSHIFT, VK_RSHIFT, VK_SHIFT,
            VK_LMENU, VK_RMENU, VK_MENU,
            VK_LWIN, VK_RWIN,
            VK_LCONTROL, VK_RCONTROL, VK_CONTROL
        };
        for (WORD mod : heldMods)
        {
            if (GetAsyncKeyState(mod) & 0x8000)
                addKey(mod, KEYEVENTF_KEYUP);
        }

        // Wait briefly if user is still releasing hotkey chord, then send clean paste shortcut
        if (!inputs.empty())
        {
            SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
            inputs.clear();
            Sleep(25);
        }

        if (useShiftInsert)
        {
            addKey(VK_SHIFT, 0);
            addKey(VK_INSERT, KEYEVENTF_EXTENDEDKEY);
            addKey(VK_INSERT, KEYEVENTF_EXTENDEDKEY | KEYEVENTF_KEYUP);
            addKey(VK_SHIFT, KEYEVENTF_KEYUP);
        }
        else
        {
            addKey(VK_CONTROL, 0);
            addKey('V', 0);
            addKey('V', KEYEVENTF_KEYUP);
            addKey(VK_CONTROL, KEYEVENTF_KEYUP);
        }

        SendInput(static_cast<UINT>(inputs.size()), inputs.data(), sizeof(INPUT));
    }
}
