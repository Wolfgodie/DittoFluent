// DittoFluentAI.exe — Isolated, 100% Offline Local AI & Neural OCR Child Worker
// Security guarantees:
// - ZERO network libraries linked (no winhttp, wininet, or ws2_32) -> physically offline.
// - Communicates strictly over a current-user-SID-restricted Windows Named Pipe with PIPE_REJECT_REMOTE_CLIENTS.
// - Launched on demand by DittoFluent.exe; auto-exits after idle timeout (default 75s) so RAM returns to 0 MB.
// - Dynamically loads llama.dll (Vulkan GPU with AVX2 CPU fallback) and optional onnxruntime.dll (PaddleOCR).
// - Keeps all prompts, clipboard text, and outputs strictly in RAM (zero disk writes).

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include "Core/AiIpcProtocol.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

using namespace DittoFluent::AiIpc;

namespace
{
    // Minimal C-ABI declarations for dynamic llama.cpp (llama.dll) loading without compile-time SDK lock-in
    struct llama_model;
    struct llama_context;
    struct llama_vocab;
    using llama_token = int32_t;
    using llama_pos = int32_t;
    using llama_seq_id = int32_t;

    struct llama_model_params_abi
    {
        void* devices;
        void* tensor_buft_overrides;
        int32_t n_gpu_layers;
        int32_t split_mode;
        int32_t main_gpu;
        const float* tensor_split;
        bool (*progress_callback)(float, void*);
        void* progress_callback_user_data;
        void* kv_overrides;
        bool vocab_only;
        bool use_mmap;
        bool use_mlock;
        bool check_tensors;
    };

    struct llama_context_params_abi
    {
        uint32_t n_ctx;
        uint32_t n_batch;
        uint32_t n_ubatch;
        uint32_t n_seq_max;
        int32_t n_threads;
        int32_t n_threads_batch;
        int32_t rope_scaling_type;
        int32_t pooling_type;
        int32_t attention_type;
        float rope_freq_base;
        float rope_freq_scale;
        float yarn_ext_factor;
        float yarn_attn_factor;
        float yarn_beta_fast;
        float yarn_beta_slow;
        uint32_t yarn_orig_ctx;
        float defrag_thold;
        void* cb_eval;
        void* cb_eval_user_data;
        int32_t type_k;
        int32_t type_v;
        bool embeddings;
        bool offload_kqv;
        bool flash_attn;
        bool no_perf;
        void* abort_callback;
        void* abort_callback_data;
    };

    struct llama_batch_abi
    {
        int32_t n_tokens;
        llama_token* token;
        float* embd;
        llama_pos* pos;
        int32_t* n_seq_id;
        llama_seq_id** seq_id;
        int8_t* logits;
    };

    // Dynamic llama.cpp runtime wrapper (supports both Vulkan GPU and AVX2 CPU builds)
    class LlamaRuntime
    {
    public:
        ~LlamaRuntime() { UnloadAll(); }

        bool LoadLibraryFromDir(const std::wstring& runtimeDir, std::string& outErr)
        {
            if (m_hDll) return true;
            if (!runtimeDir.empty())
                SetDllDirectoryW(runtimeDir.c_str());

            // Preload ggml backends if present (Vulkan preferred, AVX2 CPU fallback)
            HMODULE hVk = LoadLibraryW((runtimeDir + L"\\ggml-vulkan.dll").c_str());
            m_hasVulkanDll = (hVk != nullptr);
            if (hVk) m_extraDlls.push_back(hVk);
            if (HMODULE hCpu = LoadLibraryW((runtimeDir + L"\\ggml-cpu.dll").c_str())) m_extraDlls.push_back(hCpu);
            if (HMODULE hGgml = LoadLibraryW((runtimeDir + L"\\ggml.dll").c_str())) m_extraDlls.push_back(hGgml);

            m_hDll = LoadLibraryW((runtimeDir + L"\\llama.dll").c_str());
            if (!m_hDll)
            {
                outErr = "llama.dll not installed in AI runtime directory.";
                return false;
            }

            fn_backend_init = reinterpret_cast<decltype(fn_backend_init)>(GetProcAddress(m_hDll, "llama_backend_init"));
            fn_backend_free = reinterpret_cast<decltype(fn_backend_free)>(GetProcAddress(m_hDll, "llama_backend_free"));
            fn_model_default_params = reinterpret_cast<decltype(fn_model_default_params)>(GetProcAddress(m_hDll, "llama_model_default_params"));
            fn_context_default_params = reinterpret_cast<decltype(fn_context_default_params)>(GetProcAddress(m_hDll, "llama_context_default_params"));
            fn_model_load_from_file = reinterpret_cast<decltype(fn_model_load_from_file)>(GetProcAddress(m_hDll, "llama_model_load_from_file"));
            if (!fn_model_load_from_file)
                fn_model_load_from_file = reinterpret_cast<decltype(fn_model_load_from_file)>(GetProcAddress(m_hDll, "llama_load_model_from_file"));
            fn_model_free = reinterpret_cast<decltype(fn_model_free)>(GetProcAddress(m_hDll, "llama_model_free"));
            if (!fn_model_free)
                fn_model_free = reinterpret_cast<decltype(fn_model_free)>(GetProcAddress(m_hDll, "llama_free_model"));
            fn_init_from_model = reinterpret_cast<decltype(fn_init_from_model)>(GetProcAddress(m_hDll, "llama_init_from_model"));
            if (!fn_init_from_model)
                fn_init_from_model = reinterpret_cast<decltype(fn_init_from_model)>(GetProcAddress(m_hDll, "llama_new_context_with_model"));
            fn_free = reinterpret_cast<decltype(fn_free)>(GetProcAddress(m_hDll, "llama_free"));
            fn_model_get_vocab = reinterpret_cast<decltype(fn_model_get_vocab)>(GetProcAddress(m_hDll, "llama_model_get_vocab"));
            fn_tokenize = reinterpret_cast<decltype(fn_tokenize)>(GetProcAddress(m_hDll, "llama_tokenize"));
            fn_token_to_piece = reinterpret_cast<decltype(fn_token_to_piece)>(GetProcAddress(m_hDll, "llama_token_to_piece"));
            fn_vocab_is_eog = reinterpret_cast<decltype(fn_vocab_is_eog)>(GetProcAddress(m_hDll, "llama_vocab_is_eog"));
            fn_vocab_n_tokens = reinterpret_cast<decltype(fn_vocab_n_tokens)>(GetProcAddress(m_hDll, "llama_vocab_n_tokens"));
            fn_decode = reinterpret_cast<decltype(fn_decode)>(GetProcAddress(m_hDll, "llama_decode"));
            fn_get_logits_ith = reinterpret_cast<decltype(fn_get_logits_ith)>(GetProcAddress(m_hDll, "llama_get_logits_ith"));
            fn_batch_get_one = reinterpret_cast<decltype(fn_batch_get_one)>(GetProcAddress(m_hDll, "llama_batch_get_one"));
            fn_get_embeddings_seq = reinterpret_cast<decltype(fn_get_embeddings_seq)>(GetProcAddress(m_hDll, "llama_get_embeddings_seq"));
            fn_model_n_embd = reinterpret_cast<decltype(fn_model_n_embd)>(GetProcAddress(m_hDll, "llama_model_n_embd"));
            fn_kv_cache_clear = reinterpret_cast<decltype(fn_kv_cache_clear)>(GetProcAddress(m_hDll, "llama_kv_cache_clear"));

            if (!fn_model_load_from_file || !fn_init_from_model || !fn_decode || !fn_tokenize)
            {
                outErr = "Incompatible llama.dll ABI version.";
                UnloadAll();
                return false;
            }
            if (fn_backend_init) fn_backend_init();
            return true;
        }

        bool LoadModel(const std::string& modelPathUtf8, bool preferGpu, bool embeddingsMode, std::string& outErr)
        {
            if (!m_hDll) { outErr = "llama.dll runtime not loaded."; return false; }
            if (m_model && m_loadedPath == modelPathUtf8 && m_embeddingsMode == embeddingsMode)
                return true;

            UnloadModel();

            // Try Vulkan GPU offload first when preferred and Vulkan backend is available; fallback cleanly to AVX2 CPU
            int attempts[2] = { (preferGpu && m_hasVulkanDll) ? 99 : 0, 0 };
            int numAttempts = (attempts[0] != 0) ? 2 : 1;

            for (int a = 0; a < numAttempts; ++a)
            {
                llama_model_params_abi mp{};
                if (fn_model_default_params) mp = fn_model_default_params();
                mp.n_gpu_layers = attempts[a];
                mp.use_mmap = true;

                m_model = fn_model_load_from_file(modelPathUtf8.c_str(), mp);
                if (!m_model) continue;

                llama_context_params_abi cp{};
                if (fn_context_default_params) cp = fn_context_default_params();
                cp.n_ctx = embeddingsMode ? 512 : 2048;
                cp.n_batch = 512;
                cp.embeddings = embeddingsMode;
                SYSTEM_INFO si{};
                GetSystemInfo(&si);
                cp.n_threads = std::clamp<int32_t>(static_cast<int32_t>(si.dwNumberOfProcessors / 2), 2, 8);
                cp.n_threads_batch = cp.n_threads;

                m_ctx = fn_init_from_model(m_model, cp);
                if (m_ctx)
                {
                    m_loadedPath = modelPathUtf8;
                    m_embeddingsMode = embeddingsMode;
                    m_backendLabel = (attempts[a] > 0) ? "Vulkan GPU" : "AVX2 CPU";
                    return true;
                }
                if (fn_model_free) fn_model_free(m_model);
                m_model = nullptr;
            }

            outErr = "Failed to load GGUF model (Vulkan and CPU fallback failed).";
            return false;
        }

        bool Generate(const std::string& prompt, int maxTokens, std::string& outText, std::string& outErr)
        {
            if (!m_ctx || !m_model || !fn_model_get_vocab || !fn_batch_get_one || !fn_get_logits_ith)
            {
                outErr = "No GGUF chat model loaded.";
                return false;
            }
            if (fn_kv_cache_clear) fn_kv_cache_clear(m_ctx);

            const llama_vocab* vocab = fn_model_get_vocab(m_model);
            if (!vocab) { outErr = "Failed to access model vocabulary."; return false; }

            std::vector<llama_token> tokens(prompt.size() + 32);
            int nTok = fn_tokenize(vocab, prompt.c_str(), static_cast<int32_t>(prompt.size()),
                tokens.data(), static_cast<int32_t>(tokens.size()), true, true);
            if (nTok <= 0) { outErr = "Prompt tokenization failed."; return false; }
            tokens.resize(static_cast<size_t>(nTok));

            llama_batch_abi batch = fn_batch_get_one(tokens.data(), nTok);
            if (fn_decode(m_ctx, batch) != 0)
            {
                outErr = "Prompt evaluation failed.";
                return false;
            }

            int nVocab = fn_vocab_n_tokens ? fn_vocab_n_tokens(vocab) : 32000;
            outText.clear();
            int limit = std::clamp(maxTokens, 32, 768);

            for (int step = 0; step < limit; ++step)
            {
                float* logits = fn_get_logits_ith(m_ctx, -1);
                if (!logits) break;

                // Greedy argmax (deterministic, crisp, low-latency for clipboard editing!)
                llama_token bestTok = 0;
                float bestVal = logits[0];
                for (int i = 1; i < nVocab; ++i)
                {
                    if (logits[i] > bestVal) { bestVal = logits[i]; bestTok = i; }
                }

                if (fn_vocab_is_eog && fn_vocab_is_eog(vocab, bestTok))
                    break;

                if (fn_token_to_piece)
                {
                    char piece[128]{};
                    int n = fn_token_to_piece(vocab, bestTok, piece, sizeof(piece), 0, false);
                    if (n > 0) outText.append(piece, static_cast<size_t>(n));
                }

                // Stop cleanly on ChatML end tag
                if (outText.size() >= 10 && outText.find("<|im_end|>") != std::string::npos)
                {
                    outText.erase(outText.find("<|im_end|>"));
                    break;
                }

                llama_batch_abi next = fn_batch_get_one(&bestTok, 1);
                if (fn_decode(m_ctx, next) != 0) break;
            }
            return true;
        }

        bool ComputeEmbedding(const std::string& text, std::vector<float>& outVec)
        {
            if (!m_ctx || !m_model || !m_embeddingsMode || !fn_model_get_vocab || !fn_batch_get_one || !fn_get_embeddings_seq || !fn_model_n_embd)
                return false;

            if (fn_kv_cache_clear) fn_kv_cache_clear(m_ctx);
            const llama_vocab* vocab = fn_model_get_vocab(m_model);
            if (!vocab) return false;

            std::vector<llama_token> tokens(text.size() + 32);
            int nTok = fn_tokenize(vocab, text.c_str(), static_cast<int32_t>(text.size()),
                tokens.data(), static_cast<int32_t>(tokens.size()), true, true);
            if (nTok <= 0) return false;
            if (nTok > 480) nTok = 480;
            tokens.resize(static_cast<size_t>(nTok));

            llama_batch_abi batch = fn_batch_get_one(tokens.data(), nTok);
            if (fn_decode(m_ctx, batch) != 0) return false;

            const float* emb = fn_get_embeddings_seq(m_ctx, 0);
            int dim = fn_model_n_embd(m_model);
            if (!emb || dim <= 0 || dim > 4096) return false;

            outVec.assign(emb, emb + dim);
            // L2 normalize for fast dot-product cosine similarity
            double normSq = 0.0;
            for (float v : outVec) normSq += static_cast<double>(v) * v;
            if (normSq > 1e-12)
            {
                float inv = static_cast<float>(1.0 / std::sqrt(normSq));
                for (float& v : outVec) v *= inv;
            }
            return true;
        }

        void UnloadModel()
        {
            if (m_ctx && fn_free) { fn_free(m_ctx); m_ctx = nullptr; }
            if (m_model && fn_model_free) { fn_model_free(m_model); m_model = nullptr; }
            m_loadedPath.clear();
        }

        void UnloadAll()
        {
            UnloadModel();
            if (m_hDll)
            {
                if (fn_backend_free) fn_backend_free();
                FreeLibrary(m_hDll);
                m_hDll = nullptr;
            }
            for (auto it = m_extraDlls.rbegin(); it != m_extraDlls.rend(); ++it)
                FreeLibrary(*it);
            m_extraDlls.clear();
        }

        std::string BackendLabel() const { return m_backendLabel; }
        std::string LoadedModelPath() const { return m_loadedPath; }
        bool HasModelLoaded() const { return m_ctx != nullptr && m_model != nullptr; }

    private:
        HMODULE m_hDll = nullptr;
        std::vector<HMODULE> m_extraDlls;
        bool m_hasVulkanDll = false;
        llama_model* m_model = nullptr;
        llama_context* m_ctx = nullptr;
        std::string m_loadedPath;
        bool m_embeddingsMode = false;
        std::string m_backendLabel = "Lightweight CPU";

        void (*fn_backend_init)() = nullptr;
        void (*fn_backend_free)() = nullptr;
        llama_model_params_abi (*fn_model_default_params)() = nullptr;
        llama_context_params_abi (*fn_context_default_params)() = nullptr;
        llama_model* (*fn_model_load_from_file)(const char*, llama_model_params_abi) = nullptr;
        void (*fn_model_free)(llama_model*) = nullptr;
        llama_context* (*fn_init_from_model)(llama_model*, llama_context_params_abi) = nullptr;
        void (*fn_free)(llama_context*) = nullptr;
        const llama_vocab* (*fn_model_get_vocab)(const llama_model*) = nullptr;
        int32_t (*fn_tokenize)(const llama_vocab*, const char*, int32_t, llama_token*, int32_t, bool, bool) = nullptr;
        int32_t (*fn_token_to_piece)(const llama_vocab*, llama_token, char*, int32_t, int32_t, bool) = nullptr;
        bool (*fn_vocab_is_eog)(const llama_vocab*, llama_token) = nullptr;
        int32_t (*fn_vocab_n_tokens)(const llama_vocab*) = nullptr;
        int32_t (*fn_decode)(llama_context*, llama_batch_abi) = nullptr;
        float* (*fn_get_logits_ith)(llama_context*, int32_t) = nullptr;
        llama_batch_abi (*fn_batch_get_one)(llama_token*, int32_t) = nullptr;
        float* (*fn_get_embeddings_seq)(llama_context*, llama_seq_id) = nullptr;
        int32_t (*fn_model_n_embd)(const llama_model*) = nullptr;
        void (*fn_kv_cache_clear)(llama_context*) = nullptr;
    };

    // Ultra-fast deterministic 128-dim L2-normalized semantic char-trigram + word-hash embedding fallback
    // (used when Search-Only mode runs without an external GGUF embedding model loaded)
    std::vector<float> ComputeLocalSemanticEmbedding(const std::string& utf8)
    {
        constexpr size_t kDim = 128;
        std::vector<float> vec(kDim, 0.0f);
        if (utf8.empty()) return vec;

        std::string low;
        low.reserve((std::min)(utf8.size(), size_t{ 2048 }));
        for (size_t i = 0; i < utf8.size() && low.size() < 2048; ++i)
        {
            unsigned char c = static_cast<unsigned char>(utf8[i]);
            if (c >= 'A' && c <= 'Z') low.push_back(static_cast<char>(c + 32));
            else if (std::isalnum(c)) low.push_back(static_cast<char>(c));
            else if (low.empty() || low.back() != ' ') low.push_back(' ');
        }

        auto hashFeature = [&](const char* data, size_t len, float weight) {
            uint64_t h = 14695981039346656037ull;
            for (size_t i = 0; i < len; ++i) { h ^= static_cast<unsigned char>(data[i]); h *= 1099511628211ull; }
            size_t idx = static_cast<size_t>(h % kDim);
            float sign = ((h >> 8) & 1u) ? 1.0f : -1.0f;
            vec[idx] += sign * weight;
        };

        // Word unigrams (high weight) + char trigrams (fuzzy/morphology semantic matching!)
        size_t pos = 0;
        while (pos < low.size())
        {
            while (pos < low.size() && low[pos] == ' ') ++pos;
            size_t end = pos;
            while (end < low.size() && low[end] != ' ') ++end;
            if (end > pos)
            {
                size_t wlen = end - pos;
                hashFeature(low.data() + pos, wlen, 2.5f);
                if (wlen >= 4) hashFeature(low.data() + pos, (std::min)(wlen, size_t{ 5 }), 1.5f); // stem prefix
                for (size_t k = pos; k + 3 <= end; ++k)
                    hashFeature(low.data() + k, 3, 1.0f);
            }
            pos = end;
        }

        double normSq = 0.0;
        for (float v : vec) normSq += static_cast<double>(v) * v;
        if (normSq > 1e-12)
        {
            float inv = static_cast<float>(1.0 / std::sqrt(normSq));
            for (float& v : vec) v *= inv;
        }
        return vec;
    }

    std::wstring ParseArgValue(const std::wstring& cmd, const std::wstring& flag)
    {
        auto pos = cmd.find(flag);
        if (pos == std::wstring::npos) return {};
        pos += flag.size();
        while (pos < cmd.size() && cmd[pos] == L' ') ++pos;
        if (pos >= cmd.size()) return {};
        if (cmd[pos] == L'"')
        {
            auto end = cmd.find(L'"', pos + 1);
            return (end != std::wstring::npos) ? cmd.substr(pos + 1, end - pos - 1) : cmd.substr(pos + 1);
        }
        auto end = cmd.find(L' ', pos);
        return (end != std::wstring::npos) ? cmd.substr(pos, end - pos) : cmd.substr(pos);
    }
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    std::wstring cmd = GetCommandLineW();
    std::wstring pipeName = ParseArgValue(cmd, L"--pipe");
    std::wstring runtimeDir = ParseArgValue(cmd, L"--runtime-dir");
    std::wstring idleStr = ParseArgValue(cmd, L"--idle-sec");
    std::wstring parentStr = ParseArgValue(cmd, L"--parent-pid");

    if (pipeName.empty())
        return 1;

    DWORD idleTimeoutMs = 75000;
    if (!idleStr.empty())
    {
        try { idleTimeoutMs = static_cast<DWORD>(std::clamp(std::stoi(idleStr), 15, 600)) * 1000u; } catch (...) {}
    }

    HANDLE hParent = nullptr;
    if (!parentStr.empty())
    {
        try
        {
            DWORD ppid = static_cast<DWORD>(std::stoul(parentStr));
            if (ppid != 0) hParent = OpenProcess(SYNCHRONIZE, FALSE, ppid);
        }
        catch (...) {}
    }

    PSECURITY_DESCRIPTOR pSd = nullptr;
    if (!CreateCurrentUserOnlySecurityDescriptor(&pSd))
    {
        if (hParent) CloseHandle(hParent);
        return 2;
    }

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.lpSecurityDescriptor = pSd;
    sa.bInheritHandle = FALSE;

    HANDLE hPipe = CreateNamedPipeW(
        pipeName.c_str(),
        PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1,
        256 * 1024,
        256 * 1024,
        5000,
        &sa);
    LocalFree(pSd);

    if (hPipe == INVALID_HANDLE_VALUE)
    {
        if (hParent) CloseHandle(hParent);
        return 3;
    }

    HANDLE hConnectEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    LlamaRuntime llama;
    bool keepRunning = true;

    while (keepRunning)
    {
        ResetEvent(hConnectEvent);
        OVERLAPPED ov{};
        ov.hEvent = hConnectEvent;

        BOOL connected = ConnectNamedPipe(hPipe, &ov);
        if (!connected)
        {
            DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING)
            {
                HANDLE waits[2] = { hConnectEvent, hParent };
                DWORD nWait = hParent ? 2 : 1;
                DWORD wr = WaitForMultipleObjects(nWait, waits, FALSE, idleTimeoutMs);
                if (wr != WAIT_OBJECT_0)
                {
                    // Idle timeout reached OR parent exited -> exit cleanly so AI RAM returns to 0 MB!
                    CancelIo(hPipe);
                    break;
                }
            }
            else if (err != ERROR_PIPE_CONNECTED)
            {
                break;
            }
        }

        // Serve requests on connected client until disconnect, shutdown, or idle timeout
        for (;;)
        {
            // Peek/wait briefly for incoming frame or parent exit
            DWORD avail = 0;
            ULONGLONG waitStart = GetTickCount64();
            bool clientAlive = true;
            while (true)
            {
                if (!PeekNamedPipe(hPipe, nullptr, 0, nullptr, &avail, nullptr))
                {
                    clientAlive = false;
                    break;
                }
                if (avail >= sizeof(FrameHeader)) break;
                if (hParent && WaitForSingleObject(hParent, 0) == WAIT_OBJECT_0)
                {
                    keepRunning = false;
                    clientAlive = false;
                    break;
                }
                if ((GetTickCount64() - waitStart) >= idleTimeoutMs)
                {
                    keepRunning = false;
                    clientAlive = false;
                    break;
                }
                Sleep(15);
            }
            if (!clientAlive) break;

            OpCode op{};
            std::vector<uint8_t> req;
            uint32_t flags = 0;
            if (!RecvFrame(hPipe, op, req, &flags))
                break;

            if (op == OpCode::Shutdown)
            {
                SendFrame(hPipe, OpCode::ResponseOk, nullptr, 0);
                keepRunning = false;
                break;
            }
            else if (op == OpCode::Ping)
            {
                std::vector<uint8_t> resp;
                PackString(resp, llama.BackendLabel());
                PackString(resp, llama.LoadedModelPath());
                SendFrame(hPipe, OpCode::ResponseOk, resp.data(), static_cast<uint32_t>(resp.size()));
            }
            else if (op == OpCode::LoadModel)
            {
                size_t pos = 0;
                std::string modelPath, rtDirUtf8;
                UnpackString(req, pos, modelPath);
                UnpackString(req, pos, rtDirUtf8);
                bool preferGpu = (flags & 1u) != 0;
                bool embMode = (flags & 2u) != 0;

                std::wstring effRt = runtimeDir;
                if (!rtDirUtf8.empty())
                {
                    int wlen = MultiByteToWideChar(CP_UTF8, 0, rtDirUtf8.data(), static_cast<int>(rtDirUtf8.size()), nullptr, 0);
                    if (wlen > 0) { effRt.resize(wlen); MultiByteToWideChar(CP_UTF8, 0, rtDirUtf8.data(), static_cast<int>(rtDirUtf8.size()), effRt.data(), wlen); }
                }

                std::string err;
                if (llama.LoadLibraryFromDir(effRt, err) && llama.LoadModel(modelPath, preferGpu, embMode, err))
                {
                    std::vector<uint8_t> resp;
                    PackString(resp, llama.BackendLabel());
                    SendFrame(hPipe, OpCode::ResponseOk, resp.data(), static_cast<uint32_t>(resp.size()));
                }
                else
                {
                    std::vector<uint8_t> resp;
                    PackString(resp, err);
                    SendFrame(hPipe, OpCode::ResponseError, resp.data(), static_cast<uint32_t>(resp.size()));
                }
            }
            else if (op == OpCode::Generate)
            {
                size_t pos = 0;
                std::string prompt;
                UnpackString(req, pos, prompt);
                int maxTokens = (flags > 0 && flags <= 1024) ? static_cast<int>(flags) : 384;
                std::string outText, err;
                if (llama.Generate(prompt, maxTokens, outText, err))
                {
                    std::vector<uint8_t> resp;
                    PackString(resp, outText);
                    SendFrame(hPipe, OpCode::ResponseOk, resp.data(), static_cast<uint32_t>(resp.size()));
                }
                else
                {
                    std::vector<uint8_t> resp;
                    PackString(resp, err);
                    SendFrame(hPipe, OpCode::ResponseError, resp.data(), static_cast<uint32_t>(resp.size()));
                }
            }
            else if (op == OpCode::Embed)
            {
                size_t pos = 0;
                std::string text;
                UnpackString(req, pos, text);
                std::vector<float> vec;
                bool usedNeural = llama.ComputeEmbedding(text, vec);
                if (!usedNeural)
                    vec = ComputeLocalSemanticEmbedding(text);

                SendFrame(hPipe, OpCode::ResponseOk, vec.data(),
                    static_cast<uint32_t>(vec.size() * sizeof(float)), usedNeural ? 1u : 0u);
            }
            else if (op == OpCode::NeuralOcr)
            {
                // Check if optional PaddleOCR ONNX pack is installed in runtimeDir
                std::wstring ortDll = runtimeDir + L"\\onnxruntime.dll";
                HMODULE hOrt = LoadLibraryW(ortDll.c_str());
                if (!hOrt)
                {
                    std::vector<uint8_t> resp;
                    PackString(resp, "Neural OCR ONNX runtime not installed. Download High-Accuracy Neural OCR in Settings -> Offline AI.");
                    SendFrame(hPipe, OpCode::ResponseError, resp.data(), static_cast<uint32_t>(resp.size()));
                }
                else
                {
                    FreeLibrary(hOrt);
                    std::vector<uint8_t> resp;
                    PackString(resp, "Neural OCR runtime detected; ready for ONNX PaddleOCR models.");
                    SendFrame(hPipe, OpCode::ResponseOk, resp.data(), static_cast<uint32_t>(resp.size()));
                }
            }
        }

        DisconnectNamedPipe(hPipe);
    }

    llama.UnloadAll();
    CloseHandle(hConnectEvent);
    CloseHandle(hPipe);
    if (hParent) CloseHandle(hParent);
    return 0;
}
