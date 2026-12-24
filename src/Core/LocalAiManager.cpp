#include "pch.h"
#include "Core/LocalAiManager.h"
#include "Core/AiIpcProtocol.h"
#include "Core/OcrAndSyntax.h"
#include "Core/StringUtils.h"

#include <shellapi.h>
#include <shlobj.h>
#include <winhttp.h>
#include <algorithm>
#include <cmath>
#include <sstream>

#pragma comment(lib, "winhttp.lib")

namespace DittoFluent::Core
{
    using namespace DittoFluent::AiIpc;

    namespace
    {
        std::wstring GetExeDir()
        {
            wchar_t path[MAX_PATH]{};
            DWORD n = GetModuleFileNameW(nullptr, path, MAX_PATH);
            if (n == 0 || n >= MAX_PATH) return {};
            std::wstring s(path, n);
            auto slash = s.find_last_of(L"\\/");
            return (slash != std::wstring::npos) ? s.substr(0, slash) : L"";
        }

        bool FileExists(const std::wstring& path)
        {
            DWORD a = GetFileAttributesW(path.c_str());
            return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
        }

        std::string BuildChatMlPrompt(AiActionKind action, const std::string& inputUtf8)
        {
            const char* sys = "You are a concise, accurate offline clipboard assistant. Return ONLY the transformed result without preamble or commentary.";
            switch (action)
            {
            case AiActionKind::FixGrammar:
                sys = "Fix spelling, grammar, and punctuation while preserving the original meaning and tone. Return ONLY the corrected text.";
                break;
            case AiActionKind::MakeConcise:
                sys = "Rewrite the text to be clear, tight, and concise while preserving all key facts. Return ONLY the concise text.";
                break;
            case AiActionKind::RewriteFormal:
                sys = "Rewrite the text in a polished, professional, formal tone. Return ONLY the rewritten text.";
                break;
            case AiActionKind::RewriteCasual:
                sys = "Rewrite the text in a friendly, natural, casual tone. Return ONLY the rewritten text.";
                break;
            case AiActionKind::Summarize:
                sys = "Provide a brief TL;DR summary with key bullet points. Return ONLY the summary.";
                break;
            case AiActionKind::SmartFormat:
                sys = "Format the following raw content cleanly as structured Markdown (table, clean bullet list, or formatted JSON if data-like). Return ONLY the formatted output.";
                break;
            case AiActionKind::ExplainCode:
                sys = "Briefly explain what this code or error message means, identify the root cause if it is an error, and suggest a concise fix.";
                break;
            case AiActionKind::FixOcrTypos:
                sys = "Repair OCR recognition errors (broken words, l/I/1/0/O confusions, stray line breaks) while faithfully preserving the exact original meaning. Return ONLY the cleaned text.";
                break;
            case AiActionKind::SynthesizeMulti:
                sys = "Synthesize the following clipboard snippets into one clear, cohesive, well-structured summary removing duplication. Return ONLY the synthesized result.";
                break;
            default:
                break;
            }

            std::string capped = inputUtf8.size() > 6000 ? inputUtf8.substr(0, 6000) : inputUtf8;
            return std::string("<|im_start|>system\n") + sys +
                   "<|im_end|>\n<|im_start|>user\n" + capped +
                   "<|im_end|>\n<|im_start|>assistant\n";
        }

        std::string BuildContextualPastePrompt(const PasteTargetContext& target, const std::string& inputUtf8)
        {
            const char* sys = "Rewrite the clipboard text so it is clean, clear, and well-formatted for pasting. Preserve all facts, names, dates, and numbers. Return ONLY the adapted text with no preamble or commentary.";
            switch (target.kind)
            {
            case PasteContextKind::Email:
                sys = "Adapt the clipboard text into a polished, natural, polite email body ready to paste into an email message. Preserve every fact, date, name, and number. Do not add a Subject line unless already present, and do not add commentary. Return ONLY the email-ready text.";
                break;
            case PasteContextKind::Chat:
                sys = "Adapt the clipboard text into a concise, natural, friendly chat message ready to send in a team chat app. Keep key facts intact, avoid stiff corporate phrasing or markdown headers, and return ONLY the message text.";
                break;
            case PasteContextKind::Spreadsheet:
                sys = "Convert the clipboard text into clean tab-separated values (TSV) ready to paste directly into spreadsheet cells: separate columns with a single TAB character and rows with newlines. Do not wrap in markdown code fences and do not add commentary. Return ONLY the raw TSV.";
                break;
            case PasteContextKind::Terminal:
                sys = "Extract or adapt the clipboard text into clean, directly runnable terminal command(s). Remove prose, explanations, markdown code fences, and shell prompt prefixes like '$' or 'PS>'. Return ONLY the runnable command(s).";
                break;
            case PasteContextKind::CodeEditor:
                sys = "Strip surrounding prose or explanations and return ONLY the clean code, configuration, or formatted JSON ready to paste into a code editor. Do not wrap in markdown triple-backtick fences and do not add commentary.";
                break;
            case PasteContextKind::Document:
                sys = "Format the clipboard text cleanly for a document or notes app using clear concise headings and bullet points where helpful, preserving all facts. Return ONLY the formatted content with no preamble.";
                break;
            default:
                break;
            }

            std::string capped = inputUtf8.size() > 6000 ? inputUtf8.substr(0, 6000) : inputUtf8;
            return std::string("<|im_start|>system\n") + sys +
                   "<|im_end|>\n<|im_start|>user\nTarget app: " + WideToUtf8(target.friendlyAppName) +
                   "\nClipboard text:\n" + capped +
                   "<|im_end|>\n<|im_start|>assistant\n";
        }

        std::wstring ToLower(std::wstring s)
        {
            for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
            return s;
        }

        std::wstring Trim(const std::wstring& s)
        {
            size_t b = 0, e = s.size();
            while (b < e && iswspace(s[b])) ++b;
            while (e > b && iswspace(s[e - 1])) --e;
            return s.substr(b, e - b);
        }

        std::wstring PrettyExeStem(const std::wstring& exeName)
        {
            if (exeName.empty()) return L"Active App";
            std::wstring s = exeName;
            auto slash = s.find_last_of(L"\\/");
            if (slash != std::wstring::npos) s = s.substr(slash + 1);
            auto dot = s.rfind(L'.');
            if (dot != std::wstring::npos) s = s.substr(0, dot);
            if (s.empty()) return L"Active App";
            s[0] = static_cast<wchar_t>(towupper(s[0]));
            return s;
        }
    }

    LocalAiManager::LocalAiManager(Database& db, SettingsManager& settings)
        : m_db(db), m_settings(settings)
    {
        InitDownloaderForCurrentDir();
    }

    LocalAiManager::~LocalAiManager()
    {
        if (m_setupResolveThread.joinable()) m_setupResolveThread.join();
        ShutdownWorker();
        if (m_downloader)
        {
            auto st = m_downloader->GetProgress().state;
            if (st == UpdateDownloadState::Downloading) m_downloader->PauseDownload();
        }
    }

    void LocalAiManager::InitDownloaderForCurrentDir()
    {
        CreateDirectoryW(AiRootDir().c_str(), nullptr);
        CreateDirectoryW(RuntimeDir().c_str(), nullptr);
        CreateDirectoryW(ModelsDir().c_str(), nullptr);

        // Reuse UpdateManager's battle-tested multi-segment HTTP Range downloader!
        m_downloader = std::make_unique<UpdateManager>(AiRootDir());
        m_downloader->onProgressChanged = [this](UpdateProgress prog) {
            if (prog.state == UpdateDownloadState::ReadyToInstall && !prog.localZipPath.empty())
            {
                std::wstring aid, nextAid;
                int segs = 8;
                {
                    std::lock_guard lock(m_dlMutex);
                    aid = m_activeAssetId;
                    nextAid = m_pendingNextAssetId;
                    segs = m_pendingSegments;
                    m_pendingNextAssetId.clear();
                }
                HandleDownloadCompleted(aid, prog.localZipPath);

                // Automatically chain Step 2 (model download) right after Step 1 (engine download) completes!
                if (!nextAid.empty())
                {
                    {
                        std::lock_guard lock(m_dlMutex);
                        m_setupStepLabel = L"Step 2 of 2 · Downloading AI model…";
                    }
                    if (onDownloadProgress)
                    {
                        UpdateProgress p;
                        p.state = UpdateDownloadState::Downloading;
                        p.statusText = L"Step 2 of 2 · Starting AI model download…";
                        onDownloadProgress(p);
                    }
                    std::thread([this, nextAid, segs]() {
                        StartAssetDownload(nextAid, segs);
                    }).detach();
                    return;
                }
                else
                {
                    {
                        std::lock_guard lock(m_dlMutex);
                        m_setupStepLabel.clear();
                    }
                    // Auto-enable Offline AI once guided setup finishes cleanly!
                    m_settings.Settings().enableOfflineAi = true;
                    m_settings.Settings().enableSemanticSearch = true;
                    m_settings.Save();
                }
            }
            else if (prog.state == UpdateDownloadState::Error || prog.state == UpdateDownloadState::Cancelled)
            {
                std::lock_guard lock(m_dlMutex);
                m_pendingNextAssetId.clear();
                m_setupStepLabel.clear();
            }
            if (onDownloadProgress) onDownloadProgress(std::move(prog));
        };
    }

    std::wstring LocalAiManager::AiRootDir() const
    {
        const auto& custom = m_settings.Settings().aiStoragePath;
        if (!custom.empty())
        {
            std::wstring p = custom;
            while (p.size() > 3 && (p.back() == L'\\' || p.back() == L'/')) p.pop_back();
            return p;
        }
        return m_settings.DataDirectory() + L"\\AI";
    }
    std::wstring LocalAiManager::RuntimeDir() const { return AiRootDir() + L"\\runtime"; }
    std::wstring LocalAiManager::ModelsDir() const { return AiRootDir() + L"\\models"; }

    bool LocalAiManager::SetStorageLocation(const std::wstring& newDir, std::wstring& outError)
    {
        std::wstring oldRt = RuntimeDir();
        if (!newDir.empty())
        {
            // Verify target folder exists or can be created (including nested folders) and is writable
            SHCreateDirectoryExW(nullptr, newDir.c_str(), nullptr);
            DWORD attrs = GetFileAttributesW(newDir.c_str());
            if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY))
            {
                outError = L"Could not create or access the selected storage folder.";
                return false;
            }
            std::wstring probe = newDir + L"\\.df_write_test";
            HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_HIDDEN | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            if (h == INVALID_HANDLE_VALUE)
            {
                outError = L"Selected folder is not writable. Please pick a folder your user account can write to.";
                return false;
            }
            CloseHandle(h);
        }

        CancelAssetDownload();
        ShutdownWorker();
        m_settings.Settings().aiStoragePath = newDir;
        m_settings.Save();
        InitDownloaderForCurrentDir();

        // Carry over DittoFluentAI.exe worker if present in old runtime folder so worker stays immediately ready
        std::wstring oldWorker = oldRt + L"\\DittoFluentAI.exe";
        std::wstring newWorker = RuntimeDir() + L"\\DittoFluentAI.exe";
        if (oldWorker != newWorker && FileExists(oldWorker) && !FileExists(newWorker))
            CopyFileW(oldWorker.c_str(), newWorker.c_str(), FALSE);
        return true;
    }

    bool LocalAiManager::IsTierReady(AiModelTier tier) const
    {
        if (!IsAssetInstalled(L"runtime_llama")) return false;
        switch (tier)
        {
        case AiModelTier::SearchOnly: return IsAssetInstalled(L"tier_embed");
        case AiModelTier::Fast:       return IsAssetInstalled(L"tier_fast");
        case AiModelTier::Quality:    return IsAssetInstalled(L"tier_quality");
        case AiModelTier::CustomGguf: return !m_settings.Settings().customGgufPath.empty() && FileExists(m_settings.Settings().customGgufPath);
        default: return false;
        }
    }

    std::wstring LocalAiManager::ActiveSetupStepLabel() const
    {
        std::lock_guard lock(m_dlMutex);
        return m_setupStepLabel;
    }

    bool LocalAiManager::ResolveLatestLlamaRuntimeUrl(bool preferVulkan, std::wstring& outUrl, std::wstring& outFileName, int64_t& outSize) const
    {
        // Query ggml-org/llama.cpp GitHub Releases API to find the current valid Windows x64 zip
        HINTERNET hSession = WinHttpOpen(L"DittoFluent/1.5",
            WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
        if (!hSession) return false;
        WinHttpSetTimeouts(hSession, 8000, 10000, 10000, 15000);

        HINTERNET hConnect = WinHttpConnect(hSession, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
        HINTERNET hReq = hConnect
            ? WinHttpOpenRequest(hConnect, L"GET", L"/repos/ggml-org/llama.cpp/releases?per_page=5",
                nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
            : nullptr;

        std::string body;
        if (hReq)
        {
            const wchar_t* hdrs = L"Accept: application/vnd.github+json\r\n";
            if (WinHttpSendRequest(hReq, hdrs, static_cast<DWORD>(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
                WinHttpReceiveResponse(hReq, nullptr))
            {
                DWORD avail = 0;
                while (WinHttpQueryDataAvailable(hReq, &avail) && avail > 0 && body.size() < 2 * 1024 * 1024)
                {
                    size_t old = body.size();
                    body.resize(old + avail);
                    DWORD got = 0;
                    if (!WinHttpReadData(hReq, body.data() + old, avail, &got) || got == 0) { body.resize(old); break; }
                    body.resize(old + got);
                }
            }
            WinHttpCloseHandle(hReq);
        }
        if (hConnect) WinHttpCloseHandle(hConnect);
        WinHttpCloseHandle(hSession);

        if (body.empty()) return false;

        // Scan browser_download_url entries for Windows x64 Vulkan (preferred) or CPU zip
        std::string vulkanUrl, cpuUrl;
        size_t pos = 0;
        const std::string key = "\"browser_download_url\"";
        while ((pos = body.find(key, pos)) != std::string::npos)
        {
            size_t q1 = body.find('"', pos + key.size() + 1);
            if (q1 == std::string::npos) break;
            size_t q2 = body.find('"', q1 + 1);
            if (q2 == std::string::npos) break;
            std::string url = body.substr(q1 + 1, q2 - q1 - 1);
            pos = q2 + 1;

            std::string low = url;
            for (auto& c : low) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (low.find("cudart-") != std::string::npos) continue;
            if (low.find("-bin-win-vulkan-x64.zip") != std::string::npos && vulkanUrl.empty())
                vulkanUrl = url;
            else if (low.find("-bin-win-cpu-x64.zip") != std::string::npos && cpuUrl.empty())
                cpuUrl = url;
        }

        std::string chosen = (preferVulkan && !vulkanUrl.empty()) ? vulkanUrl : (!cpuUrl.empty() ? cpuUrl : vulkanUrl);
        if (chosen.empty()) return false;

        outUrl = Utf8ToWide(chosen);
        auto slash = outUrl.find_last_of(L'/');
        outFileName = (slash != std::wstring::npos) ? outUrl.substr(slash + 1) : L"llama-runtime-win-x64.zip";
        outSize = 30LL * 1024 * 1024;
        return true;
    }

    void LocalAiManager::StartGuidedSetup(AiModelTier tier, int segments)
    {
        if (m_setupResolveThread.joinable()) m_setupResolveThread.join();

        std::wstring modelAsset;
        if (tier == AiModelTier::SearchOnly) modelAsset = L"tier_embed";
        else if (tier == AiModelTier::Fast) modelAsset = L"tier_fast";
        else if (tier == AiModelTier::Quality) modelAsset = L"tier_quality";

        bool needRuntime = !IsAssetInstalled(L"runtime_llama");
        bool needModel = (!modelAsset.empty() && !IsAssetInstalled(modelAsset));

        if (!needRuntime && !needModel)
        {
            m_settings.Settings().aiModelTier = tier;
            m_settings.Settings().enableOfflineAi = true;
            m_settings.Settings().enableSemanticSearch = true;
            m_settings.Save();
            if (onDownloadProgress)
            {
                UpdateProgress done;
                done.state = UpdateDownloadState::ReadyToInstall;
                done.statusText = L"Already installed and ready to use!";
                onDownloadProgress(done);
            }
            return;
        }

        m_settings.Settings().aiModelTier = tier;
        m_settings.Save();

        if (!needRuntime && needModel)
        {
            {
                std::lock_guard lock(m_dlMutex);
                m_pendingNextAssetId.clear();
                m_setupStepLabel = L"Downloading AI model…";
            }
            StartAssetDownload(modelAsset, segments);
            return;
        }

        // Step 1: resolve live llama.cpp Windows x64 runtime zip & download, then auto-chain Step 2 (model)!
        {
            std::lock_guard lock(m_dlMutex);
            m_pendingNextAssetId = needModel ? modelAsset : L"";
            m_pendingSegments = segments;
            m_setupStepLabel = needModel
                ? L"Step 1 of 2 · Downloading AI engine (~27 MB)…"
                : L"Downloading AI engine (~27 MB)…";
        }
        if (onDownloadProgress)
        {
            UpdateProgress p;
            p.state = UpdateDownloadState::Downloading;
            p.statusText = L"Finding latest offline AI engine…";
            onDownloadProgress(p);
        }

        bool preferGpu = m_settings.Settings().preferGpuAcceleration;
        m_setupResolveThread = std::thread([this, preferGpu, segments]() {
            std::wstring url, fname;
            int64_t approxSz = 0;
            if (!ResolveLatestLlamaRuntimeUrl(preferGpu, url, fname, approxSz))
            {
                std::lock_guard lock(m_dlMutex);
                m_pendingNextAssetId.clear();
                m_setupStepLabel.clear();
                if (onDownloadProgress)
                {
                    UpdateProgress err;
                    err.state = UpdateDownloadState::Error;
                    err.statusText = L"Could not reach GitHub to fetch the AI engine. Check your internet connection and try again.";
                    onDownloadProgress(err);
                }
                return;
            }
            {
                std::lock_guard lock(m_dlMutex);
                m_activeAssetId = L"runtime_llama";
            }
            UpdateReleaseInfo info;
            info.checkSucceeded = true;
            info.updateAvailable = true;
            info.assetName = fname;
            info.assetDownloadUrl = url;
            info.assetSizeBytes = approxSz;
            m_downloader->StartDownload(info, std::clamp(segments, 1, 16));
        });
    }

    std::vector<AiAssetInfo> LocalAiManager::GetCatalog()
    {
        return {
            {
                L"runtime_llama",
                L"llama.cpp Runtime (Vulkan GPU + AVX2 CPU)",
                L"Isolated offline inference engine (~45 MB). Uses Vulkan GPU when available with automatic AVX2 CPU fallback.",
                L"llama-runtime-win-x64.zip",
                L"https://github.com/ggml-org/llama.cpp/releases/latest/download/llama-bin-win-vulkan-x64.zip",
                L"",
                45LL * 1024 * 1024,
                true,
                AiModelTier::Fast
            },
            {
                L"tier_embed",
                L"Search-Only Tier · Nomic Embed v1.5 (Q4_K_M)",
                L"Compact local semantic search embeddings model (~84 MB). Ultra-fast clipboard meaning search.",
                L"nomic-embed-text-v1.5.Q4_K_M.gguf",
                L"https://huggingface.co/nomic-ai/nomic-embed-text-v1.5-GGUF/resolve/main/nomic-embed-text-v1.5.Q4_K_M.gguf",
                L"",
                84LL * 1024 * 1024,
                false,
                AiModelTier::SearchOnly
            },
            {
                L"tier_fast",
                L"Fast / Balanced Tier · Qwen 2.5 1.5B Instruct (Q4_K_M)",
                L"Recommended everyday model (~1.1 GB). Snappy grammar fixes, rewrites, summaries, OCR cleanup & code explanations.",
                L"qwen2.5-1.5b-instruct-q4_k_m.gguf",
                L"https://huggingface.co/Qwen/Qwen2.5-1.5B-Instruct-GGUF/resolve/main/qwen2.5-1.5b-instruct-q4_k_m.gguf",
                L"",
                1120LL * 1024 * 1024,
                false,
                AiModelTier::Fast
            },
            {
                L"tier_quality",
                L"Quality Tier · Qwen 2.5 3B Instruct (Q4_K_M)",
                L"Higher-accuracy model (~2.0 GB). Best for deep code/error explanations, smart formatting & multi-clip synthesis.",
                L"qwen2.5-3b-instruct-q4_k_m.gguf",
                L"https://huggingface.co/Qwen/Qwen2.5-3B-Instruct-GGUF/resolve/main/qwen2.5-3b-instruct-q4_k_m.gguf",
                L"",
                2050LL * 1024 * 1024,
                false,
                AiModelTier::Quality
            },
            {
                L"tier_neural_ocr",
                L"High-Accuracy Neural OCR · PaddleOCR v4 ONNX Pack",
                L"Optional lightweight ONNX neural OCR (~18 MB) for blurry, skewed, or low-contrast screenshots.",
                L"paddleocr-v4-mobile-onnx.zip",
                L"https://github.com/Wolfgodie/DittoFluent/releases/download/ai-assets-v1/paddleocr-v4-mobile-onnx.zip",
                L"",
                18LL * 1024 * 1024,
                true,
                AiModelTier::NeuralOcr
            }
        };
    }

    bool LocalAiManager::IsAssetInstalled(const std::wstring& assetId) const
    {
        if (assetId == L"runtime_llama")
            return FileExists(RuntimeDir() + L"\\llama.dll");
        if (assetId == L"tier_neural_ocr")
            return FileExists(RuntimeDir() + L"\\onnxruntime.dll");
        for (const auto& a : GetCatalog())
        {
            if (a.id == assetId)
                return FileExists(ModelsDir() + L"\\" + a.fileName);
        }
        return false;
    }

    std::wstring LocalAiManager::ResolveActiveChatModelPath() const
    {
        const auto& s = m_settings.Settings();
        if (s.aiModelTier == AiModelTier::CustomGguf && !s.customGgufPath.empty() && FileExists(s.customGgufPath))
            return s.customGgufPath;

        if (s.aiModelTier == AiModelTier::Quality)
        {
            std::wstring q = ModelsDir() + L"\\qwen2.5-3b-instruct-q4_k_m.gguf";
            if (FileExists(q)) return q;
        }
        std::wstring f = ModelsDir() + L"\\qwen2.5-1.5b-instruct-q4_k_m.gguf";
        if (FileExists(f)) return f;
        std::wstring q = ModelsDir() + L"\\qwen2.5-3b-instruct-q4_k_m.gguf";
        if (FileExists(q)) return q;
        if (!s.customGgufPath.empty() && FileExists(s.customGgufPath))
            return s.customGgufPath;
        return {};
    }

    std::wstring LocalAiManager::ResolveEmbeddingModelPath() const
    {
        std::wstring emb = ModelsDir() + L"\\nomic-embed-text-v1.5.Q4_K_M.gguf";
        if (FileExists(emb)) return emb;
        return {};
    }

    AiStatusSnapshot LocalAiManager::GetStatusSnapshot() const
    {
        AiStatusSnapshot st;
        st.hasLlamaRuntime = IsAssetInstalled(L"runtime_llama");
        st.hasNeuralOcrRuntime = IsAssetInstalled(L"tier_neural_ocr");
        auto chatPath = ResolveActiveChatModelPath();
        st.hasActiveModel = !chatPath.empty();
        if (st.hasActiveModel)
        {
            auto slash = chatPath.find_last_of(L"\\/");
            st.activeModelName = (slash != std::wstring::npos) ? chatPath.substr(slash + 1) : chatPath;
        }
        else if (IsAssetInstalled(L"tier_embed"))
        {
            st.activeModelName = L"nomic-embed-text-v1.5 (Search-Only)";
        }
        else
        {
            st.activeModelName = L"None installed";
        }

        {
            std::lock_guard lock(m_ipcMutex);
            st.workerRunning = (m_hWorkerProcess != nullptr && WaitForSingleObject(m_hWorkerProcess, 0) == WAIT_TIMEOUT);
            st.backendLabel = st.workerRunning ? m_lastBackendLabel : L"Idle (0 MB AI RAM)";
        }
        st.diskUsageMB = ComputeDirectorySizeMB(AiRootDir());
        return st;
    }

    bool LocalAiManager::StartAssetDownload(const std::wstring& assetId, int segments)
    {
        if (!m_downloader) return false;
        auto cat = GetCatalog();
        const AiAssetInfo* target = nullptr;
        for (const auto& a : cat)
            if (a.id == assetId) { target = &a; break; }
        if (!target) return false;

        {
            std::lock_guard lock(m_dlMutex);
            m_activeAssetId = assetId;
        }

        UpdateReleaseInfo info;
        info.checkSucceeded = true;
        info.updateAvailable = true;
        info.assetName = target->fileName;
        info.assetDownloadUrl = target->downloadUrl;
        info.assetSizeBytes = target->approxSizeBytes;
        info.expectedSha256 = target->expectedSha256;
        return m_downloader->StartDownload(info, std::clamp(segments, 1, 16));
    }

    void LocalAiManager::PauseAssetDownload() { if (m_downloader) m_downloader->PauseDownload(); }
    bool LocalAiManager::ResumeAssetDownload() { return m_downloader ? m_downloader->ResumeDownload() : false; }
    void LocalAiManager::CancelAssetDownload() { if (m_downloader) m_downloader->CancelDownload(); }
    UpdateProgress LocalAiManager::GetDownloadProgress() const { return m_downloader ? m_downloader->GetProgress() : UpdateProgress{}; }
    std::wstring LocalAiManager::ActiveDownloadAssetId() const { std::lock_guard lock(m_dlMutex); return m_activeAssetId; }

    void LocalAiManager::HandleDownloadCompleted(const std::wstring& assetId, const std::wstring& localPath)
    {
        if (assetId.empty() || !FileExists(localPath)) return;
        for (const auto& a : GetCatalog())
        {
            if (a.id != assetId) continue;
            if (a.isRuntimeZip)
            {
                // Extract runtime zip into a staging folder and flatten all *.dll files cleanly into RuntimeDir
                std::wstring stage = AiRootDir() + L"\\_rt_stage";
                std::wstring ps = L"-NoProfile -WindowStyle Hidden -Command \""
                    L"Remove-Item -LiteralPath '" + UpdateManager::EscapePowerShellSingleQuoted(stage) + L"' -Recurse -Force -ErrorAction SilentlyContinue; "
                    L"Expand-Archive -LiteralPath '" + UpdateManager::EscapePowerShellSingleQuoted(localPath) + L"' -DestinationPath '" +
                    UpdateManager::EscapePowerShellSingleQuoted(stage) + L"' -Force; "
                    L"Get-ChildItem -LiteralPath '" + UpdateManager::EscapePowerShellSingleQuoted(stage) + L"' -Recurse -Filter '*.dll' | Copy-Item -Destination '" +
                    UpdateManager::EscapePowerShellSingleQuoted(RuntimeDir()) + L"' -Force; "
                    L"Remove-Item -LiteralPath '" + UpdateManager::EscapePowerShellSingleQuoted(stage) + L"' -Recurse -Force -ErrorAction SilentlyContinue\"";
                SHELLEXECUTEINFOW sei{};
                sei.cbSize = sizeof(sei);
                sei.fMask = SEE_MASK_NOCLOSEPROCESS;
                sei.lpFile = L"powershell.exe";
                sei.lpParameters = ps.c_str();
                sei.nShow = SW_HIDE;
                if (ShellExecuteExW(&sei) && sei.hProcess)
                {
                    WaitForSingleObject(sei.hProcess, 60000);
                    CloseHandle(sei.hProcess);
                }
                DeleteFileW(localPath.c_str());
            }
            else
            {
                std::wstring dst = ModelsDir() + L"\\" + a.fileName;
                MoveFileExW(localPath.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
            }
            break;
        }
    }

    bool LocalAiManager::DeleteRuntimeAndModels(std::wstring& outError)
    {
        CancelAssetDownload();
        ShutdownWorker();
        m_db.ClearAllEmbeddings();

        // Preserve DittoFluentAI.exe worker binary (58 KB) if present so re-setup works anytime cleanly
        std::wstring workerPath = RuntimeDir() + L"\\DittoFluentAI.exe";
        std::wstring workerTmp = m_settings.DataDirectory() + L"\\_worker_keep.exe";
        bool savedWorker = FileExists(workerPath) && CopyFileW(workerPath.c_str(), workerTmp.c_str(), FALSE);

        bool ok = DeleteDirectoryRecursive(AiRootDir());
        InitDownloaderForCurrentDir();

        if (savedWorker)
        {
            std::wstring dstWorker = RuntimeDir() + L"\\DittoFluentAI.exe";
            MoveFileExW(workerTmp.c_str(), dstWorker.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED);
        }
        m_settings.Settings().enableOfflineAi = false;
        m_settings.Save();
        if (!ok) outError = L"Some files were in use; retry in a moment.";
        return ok;
    }

    bool LocalAiManager::IsClipAllowedForAutoOcr(const ClipMeta& meta) const
    {
        if (meta.isGroup || meta.isLocked || meta.isEphemeral || meta.burnAfterPaste) return false;
        if (m_settings.IsProcessExcluded(meta.sourceApp)) return false;
        return true;
    }

    bool LocalAiManager::IsClipAllowedForAi(
        const ClipMeta& meta,
        const std::wstring& plainText,
        AiActionKind action,
        std::wstring& outBlockedReason) const
    {
        outBlockedReason.clear();
        if (meta.isGroup)
        {
            outBlockedReason = L"AI actions apply to clips, not folders/groups.";
            return false;
        }
        if (m_settings.IsProcessExcluded(meta.sourceApp))
        {
            outBlockedReason = L"Blocked by privacy guardrail: clip came from an excluded app (" + meta.sourceApp + L").";
            return false;
        }
        if (meta.isLocked)
        {
            outBlockedReason = L"Blocked by privacy guardrail: locked clips are never sent to AI.";
            return false;
        }
        if (meta.isEphemeral)
        {
            outBlockedReason = L"Blocked by privacy guardrail: auto-expiring secret/OTP clips are never sent to AI.";
            return false;
        }
        if (meta.burnAfterPaste)
        {
            outBlockedReason = L"Blocked by privacy guardrail: burn-after-paste clips are never sent to AI.";
            return false;
        }

        // RedactPii runs 100% deterministic local regex/Luhn scrubbing in RAM (never sent to any LLM!)
        if (action == AiActionKind::RedactPii)
            return true;

        if (OcrAndSyntax::ContainsSensitiveSecret(plainText))
        {
            outBlockedReason = L"Blocked by privacy guardrail: detected OTP, JWT, API key, private key, SSN, or payment card. Use One-Click PII Redaction first.";
            return false;
        }
        return true;
    }

    std::wstring LocalAiManager::FindWorkerExecutable() const
    {
        std::wstring inRuntime = RuntimeDir() + L"\\DittoFluentAI.exe";
        if (FileExists(inRuntime)) return inRuntime;
        std::wstring besideExe = GetExeDir() + L"\\DittoFluentAI.exe";
        if (FileExists(besideExe)) return besideExe;
        return {};
    }

    bool LocalAiManager::EnsureWorkerConnected(std::wstring& outError)
    {
        std::lock_guard lock(m_ipcMutex);
        if (m_hPipe != INVALID_HANDLE_VALUE && m_hWorkerProcess != nullptr &&
            WaitForSingleObject(m_hWorkerProcess, 0) == WAIT_TIMEOUT)
        {
            return true;
        }

        // Clean stale handles
        if (m_hPipe != INVALID_HANDLE_VALUE) { CloseHandle(m_hPipe); m_hPipe = INVALID_HANDLE_VALUE; }
        if (m_hWorkerProcess) { CloseHandle(m_hWorkerProcess); m_hWorkerProcess = nullptr; }

        std::wstring workerExe = FindWorkerExecutable();
        if (workerExe.empty())
        {
            outError = L"DittoFluentAI.exe worker not found. Install the AI Runtime in Settings → Offline AI.";
            return false;
        }

        // Unique per-session user-SID-restricted pipe name
        wchar_t pipeBuf[128]{};
        swprintf_s(pipeBuf, L"\\\\.\\pipe\\DittoFluentAI_%lu_%llx",
            GetCurrentProcessId(), static_cast<unsigned long long>(GetTickCount64()));
        m_pipeName = pipeBuf;

        int idleSec = std::clamp(m_settings.Settings().aiIdleUnloadSeconds, 30, 300);
        std::wstring cmdLine = L"\"" + workerExe + L"\" --pipe \"" + m_pipeName +
            L"\" --runtime-dir \"" + RuntimeDir() +
            L"\" --idle-sec " + std::to_wstring(idleSec) +
            L" --parent-pid " + std::to_wstring(GetCurrentProcessId());

        STARTUPINFOW si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESHOWWINDOW;
        si.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION pi{};

        std::vector<wchar_t> cmdMutable(cmdLine.begin(), cmdLine.end());
        cmdMutable.push_back(L'\0');

        if (!CreateProcessW(workerExe.c_str(), cmdMutable.data(), nullptr, nullptr, FALSE,
            CREATE_NO_WINDOW | BELOW_NORMAL_PRIORITY_CLASS, nullptr, nullptr, &si, &pi))
        {
            outError = L"Failed to launch isolated DittoFluentAI.exe worker process.";
            return false;
        }
        CloseHandle(pi.hThread);
        m_hWorkerProcess = pi.hProcess;

        // Wait up to 4 seconds for worker pipe to come online
        for (int attempt = 0; attempt < 80; ++attempt)
        {
            if (WaitForSingleObject(m_hWorkerProcess, 0) != WAIT_TIMEOUT)
            {
                outError = L"DittoFluentAI.exe worker exited unexpectedly.";
                CloseHandle(m_hWorkerProcess);
                m_hWorkerProcess = nullptr;
                return false;
            }
            HANDLE hp = CreateFileW(m_pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (hp != INVALID_HANDLE_VALUE)
            {
                m_hPipe = hp;
                m_lastBackendLabel = L"Connected (Isolated Worker)";
                return true;
            }
            Sleep(50);
        }

        outError = L"Timed out connecting to isolated DittoFluentAI.exe Named Pipe.";
        TerminateProcess(m_hWorkerProcess, 1);
        CloseHandle(m_hWorkerProcess);
        m_hWorkerProcess = nullptr;
        return false;
    }

    void LocalAiManager::ShutdownWorker()
    {
        std::lock_guard lock(m_ipcMutex);
        if (m_hPipe != INVALID_HANDLE_VALUE)
        {
            SendFrame(m_hPipe, OpCode::Shutdown, nullptr, 0);
            CloseHandle(m_hPipe);
            m_hPipe = INVALID_HANDLE_VALUE;
        }
        if (m_hWorkerProcess)
        {
            if (WaitForSingleObject(m_hWorkerProcess, 1500) != WAIT_OBJECT_0)
                TerminateProcess(m_hWorkerProcess, 0);
            CloseHandle(m_hWorkerProcess);
            m_hWorkerProcess = nullptr;
        }
        m_lastBackendLabel = L"Idle (0 MB AI RAM)";
    }

    bool LocalAiManager::SendWorkerRequest(
        uint32_t op,
        const std::vector<uint8_t>& reqPayload,
        uint32_t reqFlags,
        uint32_t& outOp,
        std::vector<uint8_t>& outPayload,
        uint32_t* outFlags)
    {
        std::wstring err;
        if (!EnsureWorkerConnected(err)) return false;

        std::lock_guard lock(m_ipcMutex);
        if (m_hPipe == INVALID_HANDLE_VALUE) return false;
        if (!SendFrame(m_hPipe, static_cast<OpCode>(op), reqPayload.data(), static_cast<uint32_t>(reqPayload.size()), reqFlags))
        {
            CloseHandle(m_hPipe);
            m_hPipe = INVALID_HANDLE_VALUE;
            return false;
        }
        OpCode respOp{};
        if (!RecvFrame(m_hPipe, respOp, outPayload, outFlags))
        {
            CloseHandle(m_hPipe);
            m_hPipe = INVALID_HANDLE_VALUE;
            return false;
        }
        outOp = static_cast<uint32_t>(respOp);
        return true;
    }

    bool LocalAiManager::PingWorker(std::wstring& outBackend, std::wstring& outLoadedModel)
    {
        uint32_t respOp = 0;
        std::vector<uint8_t> resp;
        if (!SendWorkerRequest(static_cast<uint32_t>(OpCode::Ping), {}, 0, respOp, resp))
            return false;
        if (respOp != static_cast<uint32_t>(OpCode::ResponseOk)) return false;
        size_t pos = 0;
        std::string b, m;
        UnpackString(resp, pos, b);
        UnpackString(resp, pos, m);
        outBackend = Utf8ToWide(b);
        outLoadedModel = Utf8ToWide(m);
        {
            std::lock_guard lock(m_ipcMutex);
            m_lastBackendLabel = outBackend;
        }
        return true;
    }

    AiActionResult LocalAiManager::RunAiAction(
        AiActionKind action,
        const ClipMeta& meta,
        const std::wstring& plainText)
    {
        AiActionResult res;
        if (plainText.empty())
        {
            res.errorMessage = L"Selected clip has no text to process.";
            return res;
        }

        // Strict privacy guardrail gate
        std::wstring blockReason;
        if (!IsClipAllowedForAi(meta, plainText, action, blockReason))
        {
            res.blockedByPrivacy = true;
            res.errorMessage = blockReason;
            return res;
        }

        // 1. One-Click PII & Secret Redaction: 100% deterministic local in-RAM scrubber (instant, 0 MB AI RAM!)
        if (action == AiActionKind::RedactPii)
        {
            int count = 0;
            res.outputText = OcrAndSyntax::RedactPiiAndSecrets(plainText, &count);
            res.ok = true;
            res.backendUsed = L"Local Privacy Scrubber (" + std::to_wstring(count) + L" item(s) redacted)";
            return res;
        }

        if (!m_settings.Settings().enableOfflineAi)
        {
            res.errorMessage = L"Offline AI is disabled. Enable it in Settings → Offline AI.";
            return res;
        }

        // 2. Load selected GGUF model in isolated worker (Vulkan GPU with AVX2 CPU fallback)
        auto modelPath = ResolveActiveChatModelPath();
        if (modelPath.empty() || !IsAssetInstalled(L"runtime_llama"))
        {
            res.errorMessage = L"Offline AI runtime or GGUF model not installed yet. Download a model tier or pick your own .gguf in Settings → Offline AI.";
            return res;
        }

        std::vector<uint8_t> loadReq;
        PackString(loadReq, WideToUtf8(modelPath));
        PackString(loadReq, WideToUtf8(RuntimeDir()));
        uint32_t loadFlags = m_settings.Settings().preferGpuAcceleration ? 1u : 0u;
        uint32_t respOp = 0;
        std::vector<uint8_t> resp;
        if (!SendWorkerRequest(static_cast<uint32_t>(OpCode::LoadModel), loadReq, loadFlags, respOp, resp) ||
            respOp != static_cast<uint32_t>(OpCode::ResponseOk))
        {
            size_t pos = 0;
            std::string errUtf8;
            UnpackString(resp, pos, errUtf8);
            res.errorMessage = errUtf8.empty() ? L"Could not load GGUF model in AI worker." : Utf8ToWide(errUtf8);
            return res;
        }
        {
            size_t pos = 0;
            std::string bk;
            if (UnpackString(resp, pos, bk))
            {
                res.backendUsed = Utf8ToWide(bk);
                std::lock_guard lock(m_ipcMutex);
                m_lastBackendLabel = res.backendUsed;
            }
        }

        // 3. Execute prompt strictly in RAM inside isolated worker
        std::vector<uint8_t> genReq;
        PackString(genReq, BuildChatMlPrompt(action, WideToUtf8(plainText)));
        resp.clear();
        if (!SendWorkerRequest(static_cast<uint32_t>(OpCode::Generate), genReq, 420, respOp, resp) ||
            respOp != static_cast<uint32_t>(OpCode::ResponseOk))
        {
            size_t pos = 0;
            std::string errUtf8;
            UnpackString(resp, pos, errUtf8);
            res.errorMessage = errUtf8.empty() ? L"Local AI generation failed." : Utf8ToWide(errUtf8);
            return res;
        }

        size_t pos = 0;
        std::string outUtf8;
        UnpackString(resp, pos, outUtf8);
        res.outputText = Utf8ToWide(outUtf8);
        res.ok = !res.outputText.empty();
        if (!res.ok) res.errorMessage = L"Model returned empty output.";
        return res;
    }

    PasteTargetContext LocalAiManager::DetectTargetContext(
        const std::wstring& exeName,
        const std::wstring& windowTitle)
    {
        PasteTargetContext ctx;
        ctx.exeName = exeName;
        ctx.windowTitle = windowTitle;

        std::wstring exe = ToLower(exeName);
        auto slash = exe.find_last_of(L"\\/");
        if (slash != std::wstring::npos) exe = exe.substr(slash + 1);
        std::wstring title = ToLower(windowTitle);

        auto has = [](const std::wstring& hay, const wchar_t* needle) {
            return hay.find(needle) != std::wstring::npos;
        };

        // 1. Web browsers: infer context from window title only (never reads page DOM/contents)
        bool isBrowser = (exe == L"chrome.exe" || exe == L"msedge.exe" || exe == L"firefox.exe" ||
                          exe == L"brave.exe" || exe == L"opera.exe" || exe == L"vivaldi.exe" ||
                          exe == L"arc.exe" || exe == L"zen.exe" || exe == L"waterfox.exe");
        if (isBrowser)
        {
            if (has(title, L"gmail") || has(title, L"mail - ") || has(title, L"outlook") ||
                has(title, L"proton mail") || has(title, L"yahoo mail") || has(title, L"fastmail") ||
                has(title, L"roundcube"))
            {
                ctx.kind = PasteContextKind::Email;
                ctx.friendlyAppName = has(title, L"gmail") ? L"Gmail" :
                                      has(title, L"outlook") ? L"Outlook Web" :
                                      has(title, L"proton") ? L"Proton Mail" : L"Webmail";
                ctx.profileLabel = L"Email";
                return ctx;
            }
            if (has(title, L"google sheets") || has(title, L"excel"))
            {
                ctx.kind = PasteContextKind::Spreadsheet;
                ctx.friendlyAppName = has(title, L"google sheets") ? L"Google Sheets" : L"Excel Web";
                ctx.profileLabel = L"Spreadsheet (TSV)";
                return ctx;
            }
            if (has(title, L"slack") || has(title, L"discord") || has(title, L"whatsapp") ||
                has(title, L"telegram") || has(title, L"microsoft teams") || has(title, L"messenger"))
            {
                ctx.kind = PasteContextKind::Chat;
                ctx.friendlyAppName = has(title, L"slack") ? L"Slack" :
                                      has(title, L"discord") ? L"Discord" :
                                      has(title, L"whatsapp") ? L"WhatsApp" :
                                      has(title, L"telegram") ? L"Telegram" :
                                      has(title, L"teams") ? L"Teams" : L"Chat";
                ctx.profileLabel = L"Chat Message";
                return ctx;
            }
            if (has(title, L"google docs") || has(title, L"notion") || has(title, L"confluence") || has(title, L"coda"))
            {
                ctx.kind = PasteContextKind::Document;
                ctx.friendlyAppName = has(title, L"google docs") ? L"Google Docs" :
                                      has(title, L"notion") ? L"Notion" :
                                      has(title, L"confluence") ? L"Confluence" : L"Docs";
                ctx.profileLabel = L"Document";
                return ctx;
            }
            if (has(title, L"github") || has(title, L"gitlab") || has(title, L"stack overflow") ||
                has(title, L"codepen") || has(title, L"replit"))
            {
                ctx.kind = PasteContextKind::CodeEditor;
                ctx.friendlyAppName = has(title, L"github") ? L"GitHub" :
                                      has(title, L"gitlab") ? L"GitLab" :
                                      has(title, L"stack overflow") ? L"Stack Overflow" : L"Web IDE";
                ctx.profileLabel = L"Code";
                return ctx;
            }
            ctx.kind = PasteContextKind::General;
            ctx.friendlyAppName = (exe == L"chrome.exe") ? L"Chrome" :
                                  (exe == L"msedge.exe") ? L"Edge" :
                                  (exe == L"firefox.exe") ? L"Firefox" :
                                  (exe == L"brave.exe") ? L"Brave" : PrettyExeStem(exe);
            ctx.profileLabel = L"Clean Text";
            return ctx;
        }

        // 2. Native desktop apps by process executable name
        if (exe == L"outlook.exe" || exe == L"olk.exe" || exe == L"thunderbird.exe" ||
            exe == L"hxmail.exe" || exe == L"mailspring.exe" || exe == L"mailclient.exe")
        {
            ctx.kind = PasteContextKind::Email;
            ctx.friendlyAppName = (exe == L"thunderbird.exe") ? L"Thunderbird" :
                                  (exe == L"hxmail.exe") ? L"Windows Mail" : L"Outlook";
            ctx.profileLabel = L"Email";
            return ctx;
        }
        if (exe == L"slack.exe" || exe == L"teams.exe" || exe == L"ms-teams.exe" ||
            exe == L"discord.exe" || exe == L"whatsapp.exe" || exe == L"telegram.exe" ||
            exe == L"signal.exe" || exe == L"element.exe")
        {
            ctx.kind = PasteContextKind::Chat;
            ctx.friendlyAppName = (exe == L"ms-teams.exe" || exe == L"teams.exe") ? L"Teams" : PrettyExeStem(exe);
            ctx.profileLabel = L"Chat Message";
            return ctx;
        }
        if (exe == L"excel.exe" || exe == L"scalc.exe")
        {
            ctx.kind = PasteContextKind::Spreadsheet;
            ctx.friendlyAppName = (exe == L"scalc.exe") ? L"LibreOffice Calc" : L"Excel";
            ctx.profileLabel = L"Spreadsheet (TSV)";
            return ctx;
        }
        if (exe == L"windowsterminal.exe" || exe == L"wt.exe" || exe == L"powershell.exe" ||
            exe == L"pwsh.exe" || exe == L"cmd.exe" || exe == L"mintty.exe" ||
            exe == L"alacritty.exe" || exe == L"wezterm-gui.exe" || exe == L"conemu64.exe")
        {
            ctx.kind = PasteContextKind::Terminal;
            ctx.friendlyAppName = (exe == L"windowsterminal.exe" || exe == L"wt.exe") ? L"Terminal" :
                                  (exe == L"powershell.exe" || exe == L"pwsh.exe") ? L"PowerShell" :
                                  (exe == L"cmd.exe") ? L"Command Prompt" : PrettyExeStem(exe);
            ctx.profileLabel = L"Command";
            return ctx;
        }
        if (exe == L"code.exe" || exe == L"code - insiders.exe" || exe == L"devenv.exe" ||
            exe == L"cursor.exe" || exe == L"windsurf.exe" || exe == L"notepad++.exe" ||
            exe == L"sublime_text.exe" || exe == L"zed.exe" ||
            exe == L"rider64.exe" || exe == L"idea64.exe" || exe == L"pycharm64.exe" ||
            exe == L"clion64.exe" || exe == L"webstorm64.exe")
        {
            ctx.kind = PasteContextKind::CodeEditor;
            ctx.friendlyAppName = (exe == L"code.exe" || exe == L"code - insiders.exe") ? L"VS Code" :
                                  (exe == L"devenv.exe") ? L"Visual Studio" :
                                  (exe == L"notepad++.exe") ? L"Notepad++" : PrettyExeStem(exe);
            ctx.profileLabel = L"Code";
            return ctx;
        }
        if (exe == L"winword.exe" || exe == L"swriter.exe" || exe == L"obsidian.exe" ||
            exe == L"notion.exe" || exe == L"onenote.exe" || exe == L"logseq.exe" ||
            exe == L"typora.exe" || exe == L"joplin.exe")
        {
            ctx.kind = PasteContextKind::Document;
            ctx.friendlyAppName = (exe == L"winword.exe") ? L"Word" :
                                  (exe == L"swriter.exe") ? L"LibreOffice Writer" :
                                  (exe == L"onenote.exe") ? L"OneNote" : PrettyExeStem(exe);
            ctx.profileLabel = L"Document";
            return ctx;
        }

        ctx.kind = PasteContextKind::General;
        ctx.friendlyAppName = PrettyExeStem(exe);
        ctx.profileLabel = L"Clean Text";
        return ctx;
    }

    PasteTargetContext LocalAiManager::DetectTargetContextForWindow(HWND targetHwnd)
    {
        if (!targetHwnd || !IsWindow(targetHwnd))
            return DetectTargetContext(L"", L"");

        std::wstring exeName;
        DWORD pid = 0;
        GetWindowThreadProcessId(targetHwnd, &pid);
        if (pid != 0)
        {
            HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (hProc)
            {
                wchar_t path[MAX_PATH]{};
                DWORD sz = MAX_PATH;
                if (QueryFullProcessImageNameW(hProc, 0, path, &sz) && sz > 0)
                {
                    std::wstring full(path, sz);
                    auto slash = full.find_last_of(L"\\/");
                    exeName = (slash != std::wstring::npos) ? full.substr(slash + 1) : full;
                }
                CloseHandle(hProc);
            }
        }

        wchar_t titleBuf[256]{};
        int tLen = GetWindowTextW(targetHwnd, titleBuf, 255);
        std::wstring title = (tLen > 0) ? std::wstring(titleBuf, static_cast<size_t>(tLen)) : L"";
        return DetectTargetContext(exeName, title);
    }

    std::wstring LocalAiManager::CleanContextualOutput(PasteContextKind kind, const std::wstring& rawOutput)
    {
        std::wstring s = Trim(rawOutput);
        if (s.empty()) return s;

        if (kind == PasteContextKind::Terminal || kind == PasteContextKind::CodeEditor || kind == PasteContextKind::Spreadsheet)
        {
            // Strip accidental markdown triple-backtick fences (```lang\n...\n```)
            if (s.rfind(L"```", 0) == 0)
            {
                auto firstNl = s.find(L'\n');
                if (firstNl != std::wstring::npos)
                {
                    s = s.substr(firstNl + 1);
                    auto endFence = s.rfind(L"```");
                    if (endFence != std::wstring::npos)
                        s = s.substr(0, endFence);
                    s = Trim(s);
                }
            }
            // Strip accidental single backtick wrapper on a 1-line terminal command
            if (kind == PasteContextKind::Terminal && s.size() >= 2 && s.front() == L'`' && s.back() == L'`' && s.find(L'\n') == std::wstring::npos)
            {
                s = Trim(s.substr(1, s.size() - 2));
            }
            if (kind == PasteContextKind::Terminal && s.find(L'\n') == std::wstring::npos)
            {
                if (s.rfind(L"$ ", 0) == 0) s = Trim(s.substr(2));
                else if (s.rfind(L"PS> ", 0) == 0) s = Trim(s.substr(4));
            }
        }
        return s;
    }

    AiActionResult LocalAiManager::RunContextualPaste(
        const ClipMeta& meta,
        const std::wstring& plainText,
        const PasteTargetContext& target)
    {
        AiActionResult res;
        if (plainText.empty())
        {
            res.errorMessage = L"Selected clip has no text to adapt.";
            return res;
        }

        // Strict privacy guardrails: check BOTH the source clip AND the target app!
        std::wstring blockReason;
        if (!IsClipAllowedForAi(meta, plainText, AiActionKind::ContextualPaste, blockReason))
        {
            res.blockedByPrivacy = true;
            res.errorMessage = blockReason;
            return res;
        }
        if (!target.exeName.empty() && m_settings.IsProcessExcluded(target.exeName))
        {
            res.blockedByPrivacy = true;
            res.errorMessage = L"Blocked by privacy guardrail: " + target.friendlyAppName + L" is in your excluded apps list.";
            return res;
        }

        if (!m_settings.Settings().enableOfflineAi)
        {
            res.errorMessage = L"Offline AI isn't turned on yet. Open Settings → Offline AI & OCR to set it up in one click.";
            return res;
        }

        auto modelPath = ResolveActiveChatModelPath();
        if (modelPath.empty() || !IsAssetInstalled(L"runtime_llama"))
        {
            res.errorMessage = L"Offline AI model isn't downloaded yet. Click 'Set Up Offline AI' in Settings → Offline AI & OCR.";
            return res;
        }

        std::vector<uint8_t> loadReq;
        PackString(loadReq, WideToUtf8(modelPath));
        PackString(loadReq, WideToUtf8(RuntimeDir()));
        uint32_t loadFlags = m_settings.Settings().preferGpuAcceleration ? 1u : 0u;
        uint32_t respOp = 0;
        std::vector<uint8_t> resp;
        if (!SendWorkerRequest(static_cast<uint32_t>(OpCode::LoadModel), loadReq, loadFlags, respOp, resp) ||
            respOp != static_cast<uint32_t>(OpCode::ResponseOk))
        {
            size_t pos = 0;
            std::string errUtf8;
            UnpackString(resp, pos, errUtf8);
            res.errorMessage = errUtf8.empty() ? L"Could not load the local AI model." : Utf8ToWide(errUtf8);
            return res;
        }
        {
            size_t pos = 0;
            std::string bk;
            if (UnpackString(resp, pos, bk))
            {
                res.backendUsed = Utf8ToWide(bk);
                std::lock_guard lock(m_ipcMutex);
                m_lastBackendLabel = res.backendUsed;
            }
        }

        std::vector<uint8_t> genReq;
        PackString(genReq, BuildContextualPastePrompt(target, WideToUtf8(plainText)));
        resp.clear();
        if (!SendWorkerRequest(static_cast<uint32_t>(OpCode::Generate), genReq, 420, respOp, resp) ||
            respOp != static_cast<uint32_t>(OpCode::ResponseOk))
        {
            size_t pos = 0;
            std::string errUtf8;
            UnpackString(resp, pos, errUtf8);
            res.errorMessage = errUtf8.empty() ? L"Smart Paste generation failed." : Utf8ToWide(errUtf8);
            return res;
        }

        size_t pos = 0;
        std::string outUtf8;
        UnpackString(resp, pos, outUtf8);
        res.outputText = CleanContextualOutput(target.kind, Utf8ToWide(outUtf8));
        res.ok = !res.outputText.empty();
        if (!res.ok) res.errorMessage = L"Local AI returned empty output.";
        return res;
    }

    AiActionResult LocalAiManager::RunMultiClipSynthesis(
        const std::vector<ClipMeta>& metas,
        const std::vector<std::wstring>& texts)
    {
        AiActionResult res;
        if (metas.size() < 2 || metas.size() != texts.size())
        {
            res.errorMessage = L"Select at least 2 text clips to synthesize.";
            return res;
        }

        std::wstring combined;
        for (size_t i = 0; i < metas.size(); ++i)
        {
            std::wstring reason;
            if (!IsClipAllowedForAi(metas[i], texts[i], AiActionKind::SynthesizeMulti, reason))
            {
                res.blockedByPrivacy = true;
                res.errorMessage = reason;
                return res;
            }
            combined += L"--- Clip " + std::to_wstring(i + 1) + L" ---\n" + texts[i] + L"\n\n";
        }
        ClipMeta synthMeta;
        synthMeta.sourceApp = L"DittoFluent";
        return RunAiAction(AiActionKind::SynthesizeMulti, synthMeta, combined);
    }

    bool LocalAiManager::ComputeEmbeddingForText(const std::wstring& text, std::vector<float>& outVec, std::string& outModelId)
    {
        if (text.empty()) return false;

        // If nomic-embed GGUF + llama.dll are installed, load embedding model in isolated worker
        auto embPath = ResolveEmbeddingModelPath();
        if (!embPath.empty() && IsAssetInstalled(L"runtime_llama"))
        {
            std::vector<uint8_t> loadReq;
            PackString(loadReq, WideToUtf8(embPath));
            PackString(loadReq, WideToUtf8(RuntimeDir()));
            uint32_t loadFlags = (m_settings.Settings().preferGpuAcceleration ? 1u : 0u) | 2u; // bit 2 = embeddings mode
            uint32_t op = 0;
            std::vector<uint8_t> resp;
            SendWorkerRequest(static_cast<uint32_t>(OpCode::LoadModel), loadReq, loadFlags, op, resp);
        }

        std::vector<uint8_t> req;
        PackString(req, WideToUtf8(text));
        uint32_t respOp = 0;
        uint32_t respFlags = 0;
        std::vector<uint8_t> resp;
        if (!SendWorkerRequest(static_cast<uint32_t>(OpCode::Embed), req, 0, respOp, resp, &respFlags) ||
            respOp != static_cast<uint32_t>(OpCode::ResponseOk) || resp.empty() || (resp.size() % sizeof(float)) != 0)
        {
            return false;
        }

        outVec.resize(resp.size() / sizeof(float));
        std::memcpy(outVec.data(), resp.data(), resp.size());
        outModelId = (respFlags & 1u) ? "nomic-embed-v1.5" : "local-semantic-128";
        return true;
    }

    void LocalAiManager::IndexClipEmbeddingIfAllowed(const ClipMeta& meta, const std::wstring& plainText)
    {
        if (!m_settings.Settings().enableOfflineAi || !m_settings.Settings().enableSemanticSearch) return;
        std::wstring reason;
        if (!IsClipAllowedForAi(meta, plainText, AiActionKind::Summarize, reason)) return;
        std::vector<float> vec;
        std::string modelId;
        if (ComputeEmbeddingForText(plainText, vec, modelId))
            m_db.UpsertClipEmbedding(meta.id, modelId, vec);
    }

    float LocalAiManager::CosineSimilarity(const std::vector<float>& a, const std::vector<float>& b)
    {
        if (a.empty() || a.size() != b.size()) return 0.0f;
        double dot = 0.0, na = 0.0, nb = 0.0;
        for (size_t i = 0; i < a.size(); ++i)
        {
            dot += static_cast<double>(a[i]) * b[i];
            na += static_cast<double>(a[i]) * a[i];
            nb += static_cast<double>(b[i]) * b[i];
        }
        double denom = std::sqrt(na) * std::sqrt(nb);
        return (denom > 1e-12) ? static_cast<float>(dot / denom) : 0.0f;
    }

    std::vector<std::pair<int64_t, float>> LocalAiManager::SearchSemantic(const std::wstring& query, int maxResults)
    {
        std::vector<std::pair<int64_t, float>> ranked;
        if (query.empty()) return ranked;

        std::vector<float> qVec;
        std::string modelId;
        if (!ComputeEmbeddingForText(query, qVec, modelId)) return ranked;

        auto stored = m_db.LoadEmbeddingsForModel(modelId);
        // On-the-fly index recent non-private clips if embedding table is sparse
        if (stored.size() < 5)
        {
            auto allMeta = m_db.LoadAllMetadata();
            int indexed = 0;
            for (const auto& m : allMeta)
            {
                if (indexed >= 60) break;
                if (m.isGroup || m.isLocked || m.isEphemeral || m.burnAfterPaste) continue;
                if (m_settings.IsProcessExcluded(m.sourceApp)) continue;
                std::wstring body = m.ocrText.empty() ? m.title : (m.title + L" " + m.ocrText);
                if (body.size() < 4 || OcrAndSyntax::ContainsSensitiveSecret(body)) continue;
                std::vector<float> cv;
                std::string cm;
                if (ComputeEmbeddingForText(body, cv, cm) && cm == modelId)
                {
                    m_db.UpsertClipEmbedding(m.id, cm, cv);
                    stored.emplace_back(m.id, std::move(cv));
                    ++indexed;
                }
            }
        }

        ranked.reserve(stored.size());
        for (const auto& [id, vec] : stored)
        {
            float sim = CosineSimilarity(qVec, vec);
            if (sim > 0.12f) ranked.emplace_back(id, sim);
        }
        std::sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
        if (static_cast<int>(ranked.size()) > maxResults)
            ranked.resize(static_cast<size_t>(maxResults));
        return ranked;
    }

    std::wstring LocalAiManager::FormatActionName(AiActionKind action)
    {
        switch (action)
        {
        case AiActionKind::FixGrammar: return L"Fix Grammar";
        case AiActionKind::MakeConcise: return L"Make Concise";
        case AiActionKind::RewriteFormal: return L"Formal Rewrite";
        case AiActionKind::RewriteCasual: return L"Casual Rewrite";
        case AiActionKind::Summarize: return L"Summarize / TL;DR";
        case AiActionKind::SmartFormat: return L"Smart Format";
        case AiActionKind::ExplainCode: return L"Explain Code / Error";
        case AiActionKind::FixOcrTypos: return L"Fix OCR Typos";
        case AiActionKind::RedactPii: return L"Redact PII & Secrets";
        case AiActionKind::SynthesizeMulti: return L"Synthesize Clips";
        case AiActionKind::ContextualPaste: return L"Smart Paste";
        default: return L"Offline AI";
        }
    }

    double LocalAiManager::ComputeDirectorySizeMB(const std::wstring& dir)
    {
        uint64_t total = 0;
        std::vector<std::wstring> stack = { dir };
        while (!stack.empty())
        {
            std::wstring cur = std::move(stack.back());
            stack.pop_back();
            WIN32_FIND_DATAW fd{};
            HANDLE h = FindFirstFileW((cur + L"\\*").c_str(), &fd);
            if (h == INVALID_HANDLE_VALUE) continue;
            do
            {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                std::wstring full = cur + L"\\" + fd.cFileName;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) stack.push_back(std::move(full));
                else total += (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | fd.nFileSizeLow;
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        return static_cast<double>(total) / (1024.0 * 1024.0);
    }

    bool LocalAiManager::DeleteDirectoryRecursive(const std::wstring& dir)
    {
        bool allOk = true;
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
        if (h != INVALID_HANDLE_VALUE)
        {
            do
            {
                if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
                std::wstring full = dir + L"\\" + fd.cFileName;
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                {
                    if (!DeleteDirectoryRecursive(full)) allOk = false;
                }
                else
                {
                    SetFileAttributesW(full.c_str(), FILE_ATTRIBUTE_NORMAL);
                    if (!DeleteFileW(full.c_str())) allOk = false;
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
        if (!RemoveDirectoryW(dir.c_str())) allOk = false;
        return allOk;
    }
}
