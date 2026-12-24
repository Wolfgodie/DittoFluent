#include "pch.h"
#include "App.xaml.h"
#include "Core/AppController.h"
#include "Core/CloudSync.h"
#include "Core/ImageUtils.h"
#include "Core/LocalAiManager.h"
#include "Core/OcrAndSyntax.h"
#include "Core/SmartTools.h"
#include "Core/TextTransforms.h"
#include <chrono>
#include <fstream>
#include <thread>

using namespace winrt;
using namespace winrt::Microsoft::UI::Xaml;

namespace winrt::DittoFluent::implementation
{
    App::App()
    {
        // Guard against duplicate instances (skip mutex for standalone self-test runs)
        std::wstring initCmd = GetCommandLineW();
        // If relaunched via --wait-pid <pid> (e.g. switching to elevated mode), wait cleanly for previous process to release mutex
        auto wpPos = initCmd.find(L"--wait-pid ");
        if (wpPos != std::wstring::npos)
        {
            try
            {
                DWORD oldPid = static_cast<DWORD>(std::stoul(initCmd.substr(wpPos + 11)));
                if (oldPid != 0 && oldPid != GetCurrentProcessId())
                {
                    if (HANDLE hOld = OpenProcess(SYNCHRONIZE, FALSE, oldPid))
                    {
                        WaitForSingleObject(hOld, 6000);
                        CloseHandle(hOld);
                    }
                }
            }
            catch (...) {}
        }

        bool isSelfTest = (initCmd.find(L"--test-updater") != std::wstring::npos) ||
                          (initCmd.find(L"--test-v12") != std::wstring::npos) ||
                          (initCmd.find(L"--test-v13") != std::wstring::npos) ||
                          (initCmd.find(L"--test-v14") != std::wstring::npos) ||
                          (initCmd.find(L"--test-v15") != std::wstring::npos);
        if (!isSelfTest)
        {
            m_singleInstanceMutex = CreateMutexW(nullptr, TRUE, L"Local\\DittoFluent_SingleInstance_v1");
            if (GetLastError() == ERROR_ALREADY_EXISTS)
            {
                m_isDuplicateInstance = true;
                // Send custom registered message to existing tray window so ShowPopupWindow() runs cleanly
                HWND trayWnd = FindWindowW(L"DittoFluentHiddenTrayWnd", nullptr);
                if (trayWnd)
                {
                    PostMessageW(trayWnd, ::DittoFluent::Core::TrayAndHotkey::ActivateExistingMessage(), 0, 0);
                }
                else if (HWND existing = FindWindowW(nullptr, L"DittoFluent"))
                {
                    ShowWindow(existing, SW_RESTORE);
                    SetForegroundWindow(existing);
                }
            }
        }

        // Prevent non-fatal XAML binding/UI exceptions from terminating the app and log them cleanly
        UnhandledException([](IInspectable const&, UnhandledExceptionEventArgs const& e) {
            try
            {
                auto logPath = ::DittoFluent::Core::AppController::Instance().SettingsMgr().DataDirectory() + L"\\crash.log";
                std::wofstream f(logPath, std::ios::app);
                if (f.is_open())
                {
                    f << L"[UnhandledException] hr=0x" << std::hex << static_cast<uint32_t>(e.Exception().value)
                      << L" msg=" << e.Message().c_str() << L"\n";
                }
                e.Handled(true);
            }
            catch (...) {}
        });
    }

    App::~App()
    {
        if (!m_isDuplicateInstance)
        {
            ::DittoFluent::Core::AppController::Instance().Shutdown();
        }
        if (m_singleInstanceMutex)
        {
            CloseHandle(m_singleInstanceMutex);
            m_singleInstanceMutex = nullptr;
        }
    }

    void App::OnLaunched(LaunchActivatedEventArgs const&)
    {
        if (m_isDuplicateInstance)
        {
            Exit();
            return;
        }

        std::wstring cmdLine = GetCommandLineW();
        if (cmdLine.find(L"--test-v15") != std::wstring::npos)
        {
            HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            wchar_t tempDir[MAX_PATH]{};
            GetTempPathW(MAX_PATH, tempDir);
            std::wstring testDir = std::wstring(tempDir) + L"DittoFluent_V15Test";
            CreateDirectoryW(testDir.c_str(), nullptr);
            std::wofstream log(testDir + L"\\v15_test.log", std::ios::trunc);

            using IU = ::DittoFluent::Core::ImageUtils;
            using OS = ::DittoFluent::Core::OcrAndSyntax;

            // 1. Enhanced Native OCR Preprocessing: dark-mode inversion, 3x upscale, white edge padding, binarize fallback
            constexpr uint32_t srcW = 120, srcH = 40;
            std::vector<uint8_t> darkBgra(srcW * srcH * 4, 24);
            for (size_t i = 0; i < srcW * srcH; ++i) darkBgra[i * 4 + 3] = 255;
            for (uint32_t y = 10; y < 30; ++y)
                for (uint32_t x = 15; x < 105; ++x)
                    if ((x / 4) % 2 == 0) { darkBgra[(y * srcW + x) * 4 + 0] = 230; darkBgra[(y * srcW + x) * 4 + 1] = 230; darkBgra[(y * srcW + x) * 4 + 2] = 230; }
            std::vector<uint8_t> darkPng, prep1, prep2;
            bool encOk = IU::EncodeBgraToPng(srcW, srcH, darkBgra.data(), darkPng);
            bool wasDark = false;
            bool p1Ok = encOk && IU::PreprocessForOcr(darkPng, false, false, prep1, &wasDark);
            int pw = 0, ph = 0;
            bool tOcrPrep = p1Ok && wasDark && IU::PeekDimensions(prep1.data(), prep1.size(), false, pw, ph) &&
                pw == static_cast<int>(srcW * 3 + 48) && ph == static_cast<int>(srcH * 3 + 48) &&
                IU::PreprocessForOcr(darkPng, false, true, prep2) && !prep2.empty();

            auto langs = OS::GetInstalledOcrLanguages();
            bool tOcrLangs = true; // succeeds cleanly even if 0 optional packs installed

            // 2. Strict Privacy Guardrails & One-Click PII/Secret Redaction
            bool tSecDetect =
                OS::ContainsSensitiveSecret(L"482910") &&
                OS::ContainsSensitiveSecret(L"token sk-proj-abcdef1234567890abcdef123456") &&
                OS::ContainsSensitiveSecret(L"-----BEGIN RSA PRIVATE KEY-----\nMIIE\n-----END RSA PRIVATE KEY-----") &&
                OS::ContainsSensitiveSecret(L"SSN: 123-45-6789") &&
                !OS::ContainsSensitiveSecret(L"Meeting notes for Tuesday afternoon");

            int redCount = 0;
            auto scrubbed = OS::RedactPiiAndSecrets(
                L"Email alice@example.com, phone 555-867-5309, ip 192.168.1.42, password=MySecret123, ssn 123-45-6789", &redCount);
            bool tRedact = (redCount >= 5) &&
                scrubbed.find(L"[REDACTED_EMAIL]") != std::wstring::npos &&
                scrubbed.find(L"[REDACTED_PHONE]") != std::wstring::npos &&
                scrubbed.find(L"[REDACTED_IP]") != std::wstring::npos &&
                scrubbed.find(L"[REDACTED_SSN]") != std::wstring::npos &&
                scrubbed.find(L"MySecret123") == std::wstring::npos;

            // 3. DB Auto-OCR FTS5 Indexing & Privacy Gate
            std::wstring dbPath = testDir + L"\\v15.db";
            DeleteFileW(dbPath.c_str());
            ::DittoFluent::Core::Database db;
            bool tDb = db.Open(dbPath);
            ::DittoFluent::Core::ClipFormatBlob imgBlob{ L"PNG", darkPng };
            int64_t imgId = db.InsertClip(L"Image 120 × 40", L"", L"SnippingTool.exe", 998877, { imgBlob }, 120, 40, false);
            bool ocrIdxOk = db.SetClipOcrText(imgId, L"Quarterly Invoice 4299 USD");
            auto ftsHits = db.SearchFullTextFts(L"Invoice", 10);
            bool tOcrFts = tDb && ocrIdxOk && !ftsHits.empty() && ftsHits[0].first == imgId;

            ::DittoFluent::Core::SettingsManager sm;
            sm.Settings().enableOfflineAi = true;
            sm.Settings().enableSemanticSearch = true;
            ::DittoFluent::Core::LocalAiManager ai(db, sm);

            ::DittoFluent::Core::ClipMeta mExcl; mExcl.sourceApp = L"KeePass.exe";
            ::DittoFluent::Core::ClipMeta mLock; mLock.sourceApp = L"Code.exe"; mLock.isLocked = true;
            ::DittoFluent::Core::ClipMeta mBurn; mBurn.sourceApp = L"Code.exe"; mBurn.burnAfterPaste = true;
            ::DittoFluent::Core::ClipMeta mOk;   mOk.sourceApp = L"Code.exe";
            std::wstring reason;
            bool tGuard =
                !ai.IsClipAllowedForAi(mExcl, L"hello", ::DittoFluent::Core::AiActionKind::Summarize, reason) &&
                !ai.IsClipAllowedForAi(mLock, L"hello", ::DittoFluent::Core::AiActionKind::Summarize, reason) &&
                !ai.IsClipAllowedForAi(mBurn, L"hello", ::DittoFluent::Core::AiActionKind::Summarize, reason) &&
                !ai.IsClipAllowedForAi(mOk, L"key sk-proj-abcdef1234567890abcdef123456", ::DittoFluent::Core::AiActionKind::Summarize, reason) &&
                ai.IsClipAllowedForAi(mOk, L"key sk-proj-abcdef1234567890abcdef123456", ::DittoFluent::Core::AiActionKind::RedactPii, reason) &&
                ai.IsClipAllowedForAi(mOk, L"normal text", ::DittoFluent::Core::AiActionKind::Summarize, reason);

            // 4. Isolated DittoFluentAI.exe Child Worker + User-SID Named Pipe IPC + Semantic Search + Clean Exit
            std::wstring bk, mdl;
            bool tWorkerPing = ai.PingWorker(bk, mdl);

            int64_t c1 = db.InsertManualSnippet(L"Quarterly financial budget forecast Q4", L"Quarterly financial budget forecast Q4", L"");
            int64_t c2 = db.InsertManualSnippet(L"Python asyncio socket timeout exception", L"Python asyncio socket timeout exception", L"");
            int64_t c3 = db.InsertManualSnippet(L"Classic Italian pasta carbonara recipe", L"Classic Italian pasta carbonara recipe", L"");
            auto allM = db.LoadAllMetadata();
            for (const auto& cm : allM)
                if (cm.id == c1 || cm.id == c2 || cm.id == c3)
                    ai.IndexClipEmbeddingIfAllowed(cm, cm.title);
            auto semRes = ai.SearchSemantic(L"financial budget forecast", 5);
            bool tSemantic = !semRes.empty() && semRes[0].first == c1;

            // 5. Offline Contextual Paste context detection, output hygiene & target-app privacy guardrails
            using LAI = ::DittoFluent::Core::LocalAiManager;
            using PCK = ::DittoFluent::Core::PasteContextKind;
            auto cMail = LAI::DetectTargetContext(L"chrome.exe", L"Compose - Gmail - Google Chrome");
            auto cSheet = LAI::DetectTargetContext(L"msedge.exe", L"Q4 Budget - Google Sheets - Edge");
            auto cExcel = LAI::DetectTargetContext(L"EXCEL.EXE", L"Book1 - Excel");
            auto cTerm = LAI::DetectTargetContext(L"WindowsTerminal.exe", L"PowerShell");
            auto cCode = LAI::DetectTargetContext(L"Code.exe", L"main.cpp - Visual Studio Code");
            auto cChat = LAI::DetectTargetContext(L"Slack.exe", L"Slack - #general");
            auto cDoc = LAI::DetectTargetContext(L"Obsidian.exe", L"Notes - Obsidian");
            bool tCtxDetect =
                (cMail.kind == PCK::Email && cMail.friendlyAppName == L"Gmail") &&
                (cSheet.kind == PCK::Spreadsheet && cSheet.friendlyAppName == L"Google Sheets") &&
                (cExcel.kind == PCK::Spreadsheet && cExcel.friendlyAppName == L"Excel") &&
                (cTerm.kind == PCK::Terminal) &&
                (cCode.kind == PCK::CodeEditor && cCode.friendlyAppName == L"VS Code") &&
                (cChat.kind == PCK::Chat && cChat.friendlyAppName == L"Slack") &&
                (cDoc.kind == PCK::Document && cDoc.friendlyAppName == L"Obsidian");

            bool tCtxClean =
                (LAI::CleanContextualOutput(PCK::Terminal, L"```bash\n$ git status\n```") == L"git status") &&
                (LAI::CleanContextualOutput(PCK::CodeEditor, L"```json\n{\"ok\":true}\n```") == L"{\"ok\":true}");

            auto cKeepass = LAI::DetectTargetContext(L"KeePassXC.exe", L"Database - KeePassXC");
            auto rExclTarget = ai.RunContextualPaste(mOk, L"hello world", cKeepass);
            auto rSecretCtx = ai.RunContextualPaste(mOk, L"sk-proj-abcdef1234567890abcdef123456", cMail);
            bool tCtxGuard = rExclTarget.blockedByPrivacy && !rExclTarget.ok && rSecretCtx.blockedByPrivacy && !rSecretCtx.ok;

            ai.ShutdownWorker();
            auto snapAfter = ai.GetStatusSnapshot();
            bool tWorkerCleanExit = !snapAfter.workerRunning;

            log << L"OCR_PREP=" << tOcrPrep << L" OCR_LANGS=" << (tOcrLangs ? langs.size() : 0)
                << L" SEC_DET=" << tSecDetect << L" REDACT=" << tRedact
                << L" OCR_FTS=" << tOcrFts << L" GUARD=" << tGuard
                << L" WORKER_IPC=" << tWorkerPing << L" SEMANTIC=" << tSemantic
                << L" CTX_DETECT=" << tCtxDetect << L" CTX_CLEAN=" << tCtxClean
                << L" CTX_GUARD=" << tCtxGuard << L" WORKER_EXIT=" << tWorkerCleanExit << L"\n";
            log.flush();
            db.Close();
            if (SUCCEEDED(hrCom)) CoUninitialize();
            Exit();
            return;
        }
        if (cmdLine.find(L"--test-v14") != std::wstring::npos)
        {
            HRESULT hrCom = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            wchar_t tempDir[MAX_PATH]{};
            GetTempPathW(MAX_PATH, tempDir);
            std::wstring testDir = std::wstring(tempDir) + L"DittoFluent_V14Test";
            CreateDirectoryW(testDir.c_str(), nullptr);
            std::wofstream log(testDir + L"\\v14_test.log", std::ios::trunc);

            using ST = ::DittoFluent::Core::SmartTools;
            using CS = ::DittoFluent::Core::CloudSync;
            using IU = ::DittoFluent::Core::ImageUtils;

            // 1. Smart Decoders: JWT, Unix timestamp, JSON valid/invalid, Base64
            auto iJwt = ST::InspectText(L"eyJhbGciOiJIUzI1NiIsInR5cCI6IkpXVCJ9.eyJzdWIiOiIxMjM0NTY3ODkwIiwibmFtZSI6IkFsaWNlIiwiZXhwIjo0MTAyNDQ0ODAwfQ.sig12345678");
            bool tJwt = (iJwt.kind == ::DittoFluent::Core::SmartInspectKind::Jwt && !iJwt.isWarning && iJwt.copyPayload.find(L"Alice") != std::wstring::npos);
            auto iTs = ST::InspectText(L"1735000000000");
            bool tTs = (iTs.kind == ::DittoFluent::Core::SmartInspectKind::UnixTimestamp && iTs.decodedDisplay.find(L"UTC:") != std::wstring::npos);
            auto iJsonOk = ST::InspectText(L"{\"a\":1,\"b\":[true,null]}");
            bool tJsonOk = (iJsonOk.kind == ::DittoFluent::Core::SmartInspectKind::JsonValid && iJsonOk.badgeTitle.find(L"2 keys") != std::wstring::npos);
            auto iJsonBad = ST::InspectText(L"{\"a\":1,}");
            bool tJsonBad = (iJsonBad.kind == ::DittoFluent::Core::SmartInspectKind::JsonInvalid && iJsonBad.isWarning);
            auto iB64 = ST::InspectText(L"SGVsbG8gRGl0dG9GbHVlbnQgdjEuNA==");
            bool tB64 = (iB64.kind == ::DittoFluent::Core::SmartInspectKind::Base64 && iB64.copyPayload == L"Hello DittoFluent v1.4");

            // 2. Pure C++ QR Code PNG generation + WIC Image Quick-Edit (Rotate, Crop, Blur)
            std::vector<uint8_t> qrPng;
            bool tQr = ST::GenerateQrPng(L"https://github.com/Wolfgodie/DittoFluent", 4, qrPng);
            int qw = 0, qh = 0;
            bool tQrDims = tQr && IU::PeekDimensions(qrPng.data(), qrPng.size(), false, qw, qh) && qw > 100 && qw == qh;

            std::vector<uint8_t> rotPng, cropPng, blurPng;
            int rw = 0, rh = 0, cw = 0, ch = 0;
            bool tImgEdit = tQrDims &&
                IU::RotatePng90(qrPng, true, rotPng, rw, rh) && rw == qh && rh == qw &&
                IU::CropPng(rotPng, 0.1, 0.1, 0.5, 0.5, cropPng, cw, ch) && cw > 10 && ch > 10 &&
                IU::BlurRectPng(cropPng, 0.2, 0.2, 0.6, 0.6, 8, blurPng) && !blurPng.empty();

            // 3. 2-Clip Line Diff
            auto diff = ST::ComputeLineDiff(L"line1\nline2\nline3", L"line1\nline2_mod\nline3\nline4");
            bool tDiff = (diff.addedCount == 2 && diff.removedCount == 1 && diff.unchangedCount == 2);

            // 4. Custom Regex & Chained Transforms
            std::vector<::DittoFluent::Core::CustomTransformRule> rules = {
                { L"CleanQuote", L"\\b\\d{4}\\b", L"XXXX", L"trim,strip_blank,prefix:> " }
            };
            auto rtRules = ST::ParseCustomTransforms(ST::SerializeCustomTransforms(rules));
            bool tRuleSer = (rtRules.size() == 1 && rtRules[0].name == L"CleanQuote");
            auto xformOut = tRuleSer ? ST::ApplyCustomTransform(L"  code 1234\n\n  ok  ", rtRules[0]) : L"";
            bool tRuleRun = (xformOut == L"> code XXXX\n>   ok");

            // 5. Markdown & CF_HTML parsing
            bool tMdDetect = ST::LooksLikeMarkdown(L"# Hello\n- **Bold** item\n`code`");
            auto mdBlocks = ST::ParseMarkdown(L"# Title\n- **Bold** and *italic*\n> Quote");
            auto htmlBlocks = ST::ParseHtmlFragment(L"<!--StartFragment--><h2>Header</h2><p><b>Hi</b> &amp; <i>there</i></p><!--EndFragment-->");
            bool tRichParse = tMdDetect && mdBlocks.size() == 3 && htmlBlocks.size() == 2;

            // 6. DB Lock, Burn-After-Paste & Rolling Online Backup/Restore
            std::wstring dbPath = testDir + L"\\v14.db";
            std::wstring bakDir = testDir + L"\\Backups";
            DeleteFileW(dbPath.c_str());
            ::DittoFluent::Core::Database db;
            bool tDb = db.Open(dbPath);
            int64_t idLocked = db.InsertManualSnippet(L"Locked Secret", L"Keep me", L";keep", L"amber");
            int64_t idBurn = db.InsertManualSnippet(L"One-Time Code", L"987654", L";otp", L"red");
            db.SetLocked(idLocked, true);
            db.SetBurnAfterPaste(idBurn, true);
            bool blockedDel = !db.DeleteClip(idLocked, false);
            bool tBak = db.EnsureRollingBackup(bakDir, 3);
            auto baks = ::DittoFluent::Core::Database::ListRollingBackups(bakDir);
            db.DeleteClip(idBurn, false);
            std::wstring restErr;
            bool tRestore = !baks.empty() && db.RestoreFromDatabaseFile(baks[0], restErr);
            auto metaRestored = db.LoadAllMetadata();
            bool tLockAndBak = tDb && blockedDel && tBak && tRestore && metaRestored.size() == 2;

            // 7. Encrypted AES-256-GCM CloudSync round-trip & wrong-passphrase rejection
            std::vector<uint8_t> pt = { 'H', 'i', ' ', 'S', 'y', 'n', 'c' };
            std::vector<uint8_t> enc, dec, badDec;
            bool tAes = CS::EncryptAesGcm(pt, L"MyStrongPass!14", enc) &&
                        CS::DecryptAesGcm(enc, L"MyStrongPass!14", dec) && dec == pt &&
                        !CS::DecryptAesGcm(enc, L"WrongPass", badDec);

            std::wstring syncDir = testDir + L"\\SyncFolder";
            CreateDirectoryW(syncDir.c_str(), nullptr);
            auto s1 = CS::SyncFolder(db, syncDir, L"SharedPass!2026");
            // Rename our exported file as a peer machine and import into a fresh DB2
            std::wstring myFile = syncDir + L"\\dittofluent-sync-" + CS::GetMachineSyncId() + L".dfsync";
            std::wstring peerFile = syncDir + L"\\dittofluent-sync-PEERPC.dfsync";
            CopyFileW(myFile.c_str(), peerFile.c_str(), FALSE);
            DeleteFileW(myFile.c_str());
            std::wstring db2Path = testDir + L"\\v14_peer.db";
            DeleteFileW(db2Path.c_str());
            ::DittoFluent::Core::Database db2;
            db2.Open(db2Path);
            auto s2 = CS::SyncFolder(db2, syncDir, L"SharedPass!2026");
            bool tSync = s1.ok && s1.exportedCount == 1 && s2.ok && s2.importedCount == 1; // burn clip excluded!

            log << L"JWT=" << tJwt << L" TS=" << tTs << L" JSON_OK=" << tJsonOk << L" JSON_BAD=" << tJsonBad
                << L" B64=" << tB64 << L" QR=" << tQrDims << L" IMG_EDIT=" << tImgEdit
                << L" DIFF=" << tDiff << L" XFORM=" << (tRuleSer && tRuleRun) << L" RICH=" << tRichParse
                << L" LOCK_BAK=" << tLockAndBak << L" AES=" << tAes << L" SYNC=" << tSync << L"\n";
            log.flush();
            db2.Close();
            db.Close();
            if (SUCCEEDED(hrCom)) CoUninitialize();
            Exit();
            return;
        }
        if (cmdLine.find(L"--test-v13") != std::wstring::npos)
        {
            wchar_t tempDir[MAX_PATH]{};
            GetTempPathW(MAX_PATH, tempDir);
            std::wstring testDir = std::wstring(tempDir) + L"DittoFluent_V13Test";
            CreateDirectoryW(testDir.c_str(), nullptr);
            std::wofstream log(testDir + L"\\v13_test.log", std::ios::trunc);

            using TT = ::DittoFluent::Core::TextTransforms;
            bool tStripUrl = (TT::StripUrlTrackingParams(L"https://example.com/page?id=42&utm_source=x&fbclid=abc#top") == L"https://example.com/page?id=42#top");
            bool tMdLink = (TT::FormatMarkdownLink(L"https://www.github.com/Wolfgodie/DittoFluent?utm_medium=social") == L"[github.com](https://www.github.com/Wolfgodie/DittoFluent)");
            bool tHex = (TT::FormatColorHex(0, 120, 212) == L"#0078D4");
            bool tRgb = (TT::FormatColorRgb(0, 120, 212) == L"rgb(0, 120, 212)");
            bool tHsl = (TT::FormatColorHsl(0, 120, 212).rfind(L"hsl(", 0) == 0);
            std::vector<uint8_t> sampleBytes = { 0x89, 0x50, 0x4E, 0x47 };
            bool tB64Uri = (TT::BytesToBase64DataUri(sampleBytes).rfind(L"data:image/png;base64,", 0) == 0);
            auto prompts = TT::FindInteractivePrompts(L"Hello {{input:Name}}, project {{input:Project}} ({{input:Name}})");
            bool tPrompts = (prompts.size() == 2 && prompts[0] == L"Name" && prompts[1] == L"Project");
            auto filled = TT::ApplyInteractivePrompts(L"Hi {{input:Name}}!", { { L"Name", L"Alex" } });
            bool tPromptApply = (filled == L"Hi Alex!");

            // Test Settings rules
            ::DittoFluent::Core::SettingsManager sm;
            sm.Settings().plainTextApps = L"WINWORD.EXE;notepad.exe";
            sm.Settings().autoGroupRules = L"Code.exe=VS Code;chrome.exe=Browser";
            bool tShiftIns = sm.ShouldUseShiftInsert(L"mintty.exe") && !sm.ShouldUseShiftInsert(L"notepad.exe");
            bool tPlainRule = sm.ShouldForcePlainText(L"winword.exe") && !sm.ShouldForcePlainText(L"Code.exe");
            bool tAutoGrp = (sm.MatchAutoGroupRule(L"code.exe") == L"VS Code");

            // Test DB v1.3 features: color tags, manual snippets, pinned drag-reorder, FindOrCreateGroupByName
            std::wstring dbPath = testDir + L"\\v13.db";
            DeleteFileW(dbPath.c_str());
            ::DittoFluent::Core::Database db;
            bool dbOk = db.Open(dbPath);
            int64_t s1 = db.InsertManualSnippet(L"Sig 1", L"Best, {{input:Name}}", L";sig1", L"blue");
            int64_t s2 = db.InsertManualSnippet(L"Sig 2", L"Thanks!", L";sig2", L"green");
            bool tagOk = db.SetClipColorTag(s2, L"purple");
            auto mBefore = db.LoadAllMetadata();
            bool orderBefore = (mBefore.size() == 2);
            int64_t firstBefore = orderBefore ? mBefore[0].id : -1;
            int64_t secondBefore = orderBefore ? mBefore[1].id : -1;
            bool reorderOk = db.ReorderPinnedClip(secondBefore, firstBefore);
            auto mAfter = db.LoadAllMetadata();
            bool orderAfter = (mAfter.size() == 2 && mAfter[0].id == secondBefore && mAfter[1].id == firstBefore);
            bool tagLoaded = false;
            for (const auto& m : mAfter) if (m.id == s2 && m.colorTag == L"purple") tagLoaded = true;
            int64_t g1 = db.FindOrCreateGroupByName(L"VS Code");
            int64_t g2 = db.FindOrCreateGroupByName(L"vs code");
            bool grpDedup = (g1 > 0 && g1 == g2);

            log << L"STRIP_URL=" << tStripUrl << L" MD_LINK=" << tMdLink
                << L" COLOR=" << (tHex && tRgb && tHsl) << L" B64_URI=" << tB64Uri
                << L" PROMPTS=" << (tPrompts && tPromptApply)
                << L" RULES=" << (tShiftIns && tPlainRule && tAutoGrp)
                << L" DB=" << dbOk << L" SNIPPETS=" << (s1 > 0 && s2 > 0)
                << L" COLOR_TAG=" << (tagOk && tagLoaded)
                << L" PIN_REORDER=" << (reorderOk && orderAfter)
                << L" AUTO_GRP=" << grpDedup << L"\n";
            log.flush();
            db.Close();
            Exit();
            return;
        }
        if (cmdLine.find(L"--test-v12") != std::wstring::npos)
        {
            wchar_t tempDir[MAX_PATH]{};
            GetTempPathW(MAX_PATH, tempDir);
            std::wstring testDir = std::wstring(tempDir) + L"DittoFluent_V12Test";
            CreateDirectoryW(testDir.c_str(), nullptr);
            std::wofstream log(testDir + L"\\v12_test.log", std::ios::trunc);

            using TT = ::DittoFluent::Core::TextTransforms;
            using PT = ::DittoFluent::Core::PasteTransform;
            using UM = ::DittoFluent::Core::UpdateManager;

            bool tTitle = (TT::ApplyTransform(L"hello world_test", PT::TitleCase) == L"Hello World_Test");
            bool tCamel = (TT::ApplyTransform(L"hello_world test", PT::CamelCase) == L"helloWorldTest");
            bool tSnake = (TT::ApplyTransform(L"helloWorldTest", PT::SnakeCase) == L"hello_world_test");
            bool tUrl = (TT::ApplyTransform(TT::ApplyTransform(L"a b&c=1", PT::UrlEncode), PT::UrlDecode) == L"a b&c=1");
            bool tB64 = (TT::ApplyTransform(TT::ApplyTransform(L"DittoFluent v1.2!", PT::Base64Encode), PT::Base64Decode) == L"DittoFluent v1.2!");
            bool tJson = (TT::ApplyTransform(L"{\"a\":1,\"b\":[2,3]}", PT::PrettyJson).find(L"\n  \"a\": 1") != std::wstring::npos);
            bool tSort = (TT::ApplyTransform(L"b\na\nb\nc", PT::SortUniqueLines) == L"a\r\nb\r\nc");
            bool tStrip = (TT::ApplyTransform(L"a\n\n  \nb", PT::StripBlankLines) == L"a\r\nb");
            auto expanded = TT::ExpandSnippetVariables(L"Date={{date}} UUID={{uuid}} Clip={{clipboard}}", L"MYCLIP");
            bool tVars = (expanded.find(L"{{") == std::wstring::npos && expanded.find(L"MYCLIP") != std::wstring::npos && expanded.size() > 45);
            bool tAppName = (TT::FriendlyAppName(L"Code.exe") == L"Visual Studio Code");
            bool tPsEsc = (UM::EscapePowerShellSingleQuoted(L"C:\\Users\\O'Connor\\App") == L"C:\\Users\\O''Connor\\App");
            auto sampleNotes = L"SHA-256: `36089BC2028E4BFDFB08C16F1A3C8726B4B7236E5EF3CE2AE02072F8B4E027C6`";
            bool tShaExt = (UM::ExtractSha256FromText(sampleNotes) == L"36089BC2028E4BFDFB08C16F1A3C8726B4B7236E5EF3CE2AE02072F8B4E027C6");

            // Test SHA-256 hashing + Database hotkeys, undo restore, portable + encrypted backup round-trip on scratch DB
            std::wstring db1 = testDir + L"\\test1.db";
            std::wstring db2 = testDir + L"\\test2.db";
            std::wstring bakPlain = testDir + L"\\bak.dfjson";
            std::wstring bakEnc = testDir + L"\\bak.dfbak";
            DeleteFileW(db1.c_str()); DeleteFileW(db2.c_str());

            ::DittoFluent::Core::Database d1, d2;
            bool dbOk = d1.Open(db1) && d2.Open(db2);
            std::wstring sample = L"Hello Backup Clip {{date}}";
            std::vector<::DittoFluent::Core::ClipFormatBlob> blobs;
            blobs.push_back({ L"CF_UNICODETEXT", std::vector<uint8_t>(reinterpret_cast<const uint8_t*>(sample.c_str()), reinterpret_cast<const uint8_t*>(sample.c_str()) + (sample.size() + 1) * sizeof(wchar_t)) });
            int64_t cid = d1.InsertClip(L"Hello Backup", sample, L"Code.exe", 123456, blobs, 0, 0, true);
            bool hkOk = d1.SetClipHotkey(cid, MOD_CONTROL | MOD_ALT, '9');
            auto metaList = d1.LoadAllMetadata();
            bool hkLoaded = (!metaList.empty() && metaList[0].hotkeyVk == '9' && metaList[0].hotkeyMods == (MOD_CONTROL | MOD_ALT));

            // Undo delete restore test
            auto savedMeta = metaList[0];
            auto savedBlobs = d1.GetClipFormats(cid);
            d1.DeleteClip(cid);
            int64_t restoredId = d1.RestoreClip(savedMeta, savedBlobs);
            bool undoOk = (restoredId > 0 && d1.LoadAllMetadata().size() == 1);

            // Portable & DPAPI Encrypted backup/restore round-trip
            int expCnt = 0, encCnt = 0, imp1 = 0, skp1 = 0, imp2 = 0, skp2 = 0;
            std::wstring err;
            bool expPlainOk = d1.ExportBackup(bakPlain, false, expCnt, err);
            bool expEncOk = d1.ExportBackup(bakEnc, true, encCnt, err);
            bool shaFileOk = (UM::ComputeFileSha256(bakPlain).size() == 64);
            bool impPlainOk = d2.ImportBackup(bakPlain, imp1, skp1, err);
            bool impEncOk = d2.ImportBackup(bakEnc, imp2, skp2, err); // should skip duplicate cleanly!

            log << L"TRANSFORMS=" << (tTitle && tCamel && tSnake && tUrl && tB64 && tJson && tSort && tStrip)
                << L" VARS=" << tVars << L" APPNAME=" << tAppName << L" PS_ESC=" << tPsEsc
                << L" SHA_EXT=" << tShaExt << L" SHA_FILE=" << shaFileOk
                << L" DB=" << dbOk << L" HOTKEY=" << (hkOk && hkLoaded) << L" UNDO=" << undoOk
                << L" EXP_PLAIN=" << (expPlainOk && expCnt == 1) << L" EXP_ENC=" << (expEncOk && encCnt == 1)
                << L" IMP_PLAIN=" << (impPlainOk && imp1 == 1) << L" IMP_ENC_DEDUP=" << (impEncOk && skp2 == 1) << L"\n";
            log.flush();
            d1.Close(); d2.Close();
            Exit();
            return;
        }
        if (cmdLine.find(L"--test-updater") != std::wstring::npos)
        {
            wchar_t tempDir[MAX_PATH]{};
            GetTempPathW(MAX_PATH, tempDir);
            std::wstring testDir = std::wstring(tempDir) + L"DittoFluent_UpdaterTest";
            CreateDirectoryW(testDir.c_str(), nullptr);

            std::wofstream log(testDir + L"\\updater_test.log", std::ios::trunc);
            ::DittoFluent::Core::UpdateManager mgr(testDir);

            // 1. Live GitHub Releases API check
            auto info = mgr.CheckForUpdatesSync();
            log << L"API_CHECK_OK=" << (info.checkSucceeded ? 1 : 0)
                << L" LATEST=" << info.latestVersion
                << L" ASSET=" << info.assetName
                << L" SIZE=" << info.assetSizeBytes
                << L" ERR=" << info.errorMessage << L"\n";

            // 2. Test multi-segment download + Pause + Resume against live release zip
            if (info.checkSucceeded && !info.assetDownloadUrl.empty())
            {
                auto t0 = std::chrono::steady_clock::now();
                bool started = mgr.StartDownload(info, 8);
                log << L"START_OK=" << (started ? 1 : 0) << L"\n";

                bool pausedOnce = false;
                int64_t bytesAtPause = 0;
                int64_t bytesAfterResume = 0;
                double peakSpeed = 0.0;
                int peakSegs = 0;
                bool finished = false;
                for (int i = 0; i < 1200; ++i)
                {
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    auto p = mgr.GetProgress();
                    if (p.speedBytesPerSec > peakSpeed) peakSpeed = p.speedBytesPerSec;
                    if (p.activeSegments > peakSegs) peakSegs = p.activeSegments;

                    if (!pausedOnce && p.state == ::DittoFluent::Core::UpdateDownloadState::Downloading &&
                        p.downloadedBytes > 1024 * 512)
                    {
                        pausedOnce = true;
                        mgr.PauseDownload();
                        std::this_thread::sleep_for(std::chrono::milliseconds(400));
                        auto pp = mgr.GetProgress();
                        bytesAtPause = pp.downloadedBytes;
                        log << L"PAUSED_STATE=" << static_cast<int>(pp.state)
                            << L" BYTES_AT_PAUSE=" << bytesAtPause << L"\n";
                        bool resOk = mgr.ResumeDownload();
                        log << L"RESUME_OK=" << (resOk ? 1 : 0) << L"\n";
                    }
                    if (pausedOnce && bytesAfterResume == 0 && p.downloadedBytes > bytesAtPause + 1024 * 512)
                    {
                        bytesAfterResume = p.downloadedBytes;
                        log << L"RESUMED_ADVANCED_TO=" << bytesAfterResume << L"\n";
                    }
                    if (p.state == ::DittoFluent::Core::UpdateDownloadState::ReadyToInstall ||
                        p.state == ::DittoFluent::Core::UpdateDownloadState::Error)
                    {
                        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - t0).count();
                        log << L"FINAL_STATE=" << static_cast<int>(p.state)
                            << L" DOWNLOADED=" << p.downloadedBytes
                            << L" TOTAL=" << p.totalBytes
                            << L" PEAK_MBPS=" << (peakSpeed / (1024.0 * 1024.0))
                            << L" PEAK_SEGS=" << peakSegs
                            << L" ELAPSED_MS=" << ms
                            << L" STATUS=" << p.statusText << L"\n";
                        finished = (p.state == ::DittoFluent::Core::UpdateDownloadState::ReadyToInstall);
                        if (finished && !p.localZipPath.empty()) DeleteFileW(p.localZipPath.c_str());
                        break;
                    }
                }
                if (!finished)
                {
                    auto p = mgr.GetProgress();
                    log << L"TIMED_OUT STATE=" << static_cast<int>(p.state)
                        << L" DOWNLOADED=" << p.downloadedBytes
                        << L" TOTAL=" << p.totalBytes
                        << L" PEAK_MBPS=" << (peakSpeed / (1024.0 * 1024.0))
                        << L" PEAK_SEGS=" << peakSegs << L"\n";
                }

                // 3. Test Cancel cleanup
                mgr.StartDownload(info, 8);
                std::this_thread::sleep_for(std::chrono::milliseconds(350));
                mgr.CancelDownload();
                auto pc = mgr.GetProgress();
                log << L"CANCEL_STATE=" << static_cast<int>(pc.state) << L"\n";
            }

            // 4. Test writability detection on install dir
            wchar_t exePath[MAX_PATH]{};
            GetModuleFileNameW(nullptr, exePath, MAX_PATH);
            std::wstring exeDir(exePath);
            auto slash = exeDir.find_last_of(L"\\/");
            if (slash != std::wstring::npos) exeDir = exeDir.substr(0, slash);
            log << L"INSTALL_DIR_WRITABLE=" << (::DittoFluent::Core::UpdateManager::IsDirectoryWritable(exeDir) ? 1 : 0) << L"\n";
            log.flush();
            Exit();
            return;
        }

        auto& ctrl = ::DittoFluent::Core::AppController::Instance();
        ctrl.Initialize();

        // When launched elevated with startup enabled, ensure zero-UAC Task Scheduler logon task is active
        if (ctrl.IsRunningElevated() && ctrl.Settings().runElevated && ctrl.Settings().launchAtStartup)
        {
            ctrl.SettingsMgr().ApplyStartupRegistration(true, true);
        }

        // Support automated one-shot migration of classic Ditto settings & database
        if (cmdLine.find(L"--migrate-ditto") != std::wstring::npos)
        {
            ctrl.SettingsMgr().ImportClassicDittoSettings();
            ctrl.Settings().launchAtStartup = true;
            ctrl.SettingsMgr().ApplyStartupRegistration(true);
            ctrl.SettingsMgr().Save();
            ctrl.ImportClassicDitto();
            ctrl.VacuumDatabase();
            ctrl.Shutdown();
            Exit();
            return;
        }

        m_mainWindow = make<MainWindow>();
        auto mainImpl = get_self<MainWindow>(m_mainWindow);

        auto dispatcher = m_mainWindow.DispatcherQueue();

        ctrl.onToggleMainWindow = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() { ToggleMainWindow(); });
        };
        ctrl.onShowTrayFlyout = [this, dispatcher](POINT pt) {
            dispatcher.TryEnqueue([this, pt]() { ShowTrayFlyout(pt); });
        };
        ctrl.onOpenSettingsWindow = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() { OpenSettingsWindow(); });
        };
        ctrl.onOpenAboutUpdates = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() { OpenSettingsWindow(L"about"); });
        };
        ctrl.onUpdateAvailableBanner = [this, dispatcher](::DittoFluent::Core::UpdateReleaseInfo info) {
            dispatcher.TryEnqueue([this, info]() {
                if (m_mainWindow)
                    get_self<MainWindow>(m_mainWindow)->ShowUpdateAvailableBanner(info);
            });
        };
        ctrl.onOpenGroupFromHotkey = [this, dispatcher](int64_t groupId, std::wstring groupName) {
            dispatcher.TryEnqueue([this, groupId, groupName = std::move(groupName)]() {
                if (m_mainWindow)
                    get_self<MainWindow>(m_mainWindow)->OpenGroupFromHotkey(groupId, groupName);
            });
        };
        ctrl.onPasteElevatedHint = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() {
                if (m_mainWindow)
                    get_self<MainWindow>(m_mainWindow)->ShowElevatedPasteHint();
            });
        };
        ctrl.onClipDeletedForUndo = [this, dispatcher](std::wstring deletedTitle) {
            dispatcher.TryEnqueue([this, deletedTitle = std::move(deletedTitle)]() {
                if (m_mainWindow)
                    get_self<MainWindow>(m_mainWindow)->ShowUndoDeleteToast(deletedTitle);
            });
        };
        ctrl.onRequestQuit = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() { RequestQuit(); });
        };
        ctrl.onClipsChanged = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() {
                if (m_mainWindow)
                    get_self<MainWindow>(m_mainWindow)->RefreshClipsFromController();
            });
        };
        ctrl.onQueueChanged = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() {
                if (m_mainWindow)
                    get_self<MainWindow>(m_mainWindow)->RefreshQueueBanner();
            });
        };
        ctrl.onSettingsChanged = [this, dispatcher]() {
            dispatcher.TryEnqueue([this]() {
                if (m_mainWindow)
                    get_self<MainWindow>(m_mainWindow)->ApplyAppearanceAndSettings();
                if (m_settingsWindow)
                    get_self<SettingsWindow>(m_settingsWindow)->ApplyAppearance();
                if (m_trayFlyout)
                    get_self<TrayFlyoutWindow>(m_trayFlyout)->ApplyTheme();
            });
        };

        // Check command line for --minimized
        bool startMinimized = ctrl.Settings().startMinimized ||
            (cmdLine.find(L"--minimized") != std::wstring::npos);

        if (!startMinimized)
        {
            mainImpl->ShowPopupWindow();
        }
        else
        {
            // Activate briefly off-screen or keep hidden in tray with low working set
            mainImpl->PrepareHiddenWindow();
        }

        // Quietly check for scheduled updates ~12 seconds after launch (honors user frequency)
        m_startupUpdateTimer = dispatcher.CreateTimer();
        m_startupUpdateTimer.Interval(std::chrono::seconds(12));
        m_startupUpdateTimer.IsRepeating(false);
        m_startupUpdateTimer.Tick([](auto&&, auto&&) {
            ::DittoFluent::Core::AppController::Instance().CheckUpdatesIfDue();
        });
        m_startupUpdateTimer.Start();
    }

    void App::ToggleMainWindow()
    {
        if (!m_mainWindow) return;
        auto mainImpl = get_self<MainWindow>(m_mainWindow);
        HWND settingsHwnd = m_settingsWindow ? get_self<SettingsWindow>(m_settingsWindow)->GetHwnd() : nullptr;

        if (mainImpl->IsWindowVisibleNow())
        {
            mainImpl->HidePopupWindow();
        }
        else
        {
            ::DittoFluent::Core::AppController::Instance().Tray().CaptureExternalForeground(
                mainImpl->GetHwnd(), settingsHwnd);
            mainImpl->ShowPopupWindow();
        }
    }

    void App::ShowTrayFlyout(POINT pt)
    {
        if (!m_trayFlyout)
        {
            m_trayFlyout = make<TrayFlyoutWindow>();
        }
        get_self<TrayFlyoutWindow>(m_trayFlyout)->ShowAtCursor(pt);
    }

    void App::OpenSettingsWindow(hstring const& sectionTag)
    {
        if (!m_settingsWindow)
        {
            m_settingsWindow = make<SettingsWindow>();
            m_settingsWindow.Closed([this](auto&&, auto&&) {
                m_settingsWindow = nullptr;
            });
        }
        auto settingsImpl = get_self<SettingsWindow>(m_settingsWindow);
        settingsImpl->RefreshMetrics();
        if (!sectionTag.empty())
            settingsImpl->SelectSection(sectionTag);
        m_settingsWindow.Activate();
    }

    void App::RequestQuit()
    {
        if (m_startupUpdateTimer)
        {
            m_startupUpdateTimer.Stop();
            m_startupUpdateTimer = nullptr;
        }
        if (m_trayFlyout)
        {
            get_self<TrayFlyoutWindow>(m_trayFlyout)->AllowRealClose();
            m_trayFlyout.Close();
            m_trayFlyout = nullptr;
        }
        if (m_settingsWindow)
        {
            m_settingsWindow.Close();
            m_settingsWindow = nullptr;
        }
        if (m_mainWindow)
        {
            get_self<MainWindow>(m_mainWindow)->AllowRealClose();
            m_mainWindow.Close();
            m_mainWindow = nullptr;
        }
        ::DittoFluent::Core::AppController::Instance().Shutdown();
        Exit();
    }
}
