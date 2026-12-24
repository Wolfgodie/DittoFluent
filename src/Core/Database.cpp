#include "pch.h"
#include "Core/Database.h"
#include "Core/ImageUtils.h"
#include "Core/StringUtils.h"
#include "Core/TextTransforms.h"

#include <wincrypt.h>
#include <algorithm>
#include <chrono>
#include <cwctype>
#include <fstream>
#include <unordered_map>
#include <sstream>

#pragma comment(lib, "crypt32.lib")

namespace DittoFluent::Core
{
    namespace
    {
        int64_t NowEpoch()
        {
            using namespace std::chrono;
            return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
        }

        int HexVal(wchar_t c)
        {
            if (c >= L'0' && c <= L'9') return c - L'0';
            if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
            if (c >= L'A' && c <= L'F') return 10 + (c - L'A');
            return -1;
        }

        bool TryParseColor(const std::wstring& raw, uint8_t& r, uint8_t& g, uint8_t& b)
        {
            std::wstring s;
            s.reserve(raw.size());
            for (wchar_t c : raw)
            {
                if (!std::iswspace(c)) s.push_back(c);
                if (s.size() > 32) return false;
            }
            if (s.size() == 7 && s[0] == L'#')
            {
                int r1 = HexVal(s[1]), r2 = HexVal(s[2]);
                int g1 = HexVal(s[3]), g2 = HexVal(s[4]);
                int b1 = HexVal(s[5]), b2 = HexVal(s[6]);
                if (r1 >= 0 && r2 >= 0 && g1 >= 0 && g2 >= 0 && b1 >= 0 && b2 >= 0)
                {
                    r = static_cast<uint8_t>((r1 << 4) | r2);
                    g = static_cast<uint8_t>((g1 << 4) | g2);
                    b = static_cast<uint8_t>((b1 << 4) | b2);
                    return true;
                }
            }
            else if (s.size() == 4 && s[0] == L'#')
            {
                int r1 = HexVal(s[1]), g1 = HexVal(s[2]), b1 = HexVal(s[3]);
                if (r1 >= 0 && g1 >= 0 && b1 >= 0)
                {
                    r = static_cast<uint8_t>((r1 << 4) | r1);
                    g = static_cast<uint8_t>((g1 << 4) | g1);
                    b = static_cast<uint8_t>((b1 << 4) | b1);
                    return true;
                }
            }
            return false;
        }

        bool LooksLikeUrl(const std::wstring& s)
        {
            size_t start = 0;
            while (start < s.size() && std::iswspace(s[start])) ++start;
            auto rest = s.substr(start, 10);
            auto low = Database::ToLowerFast(rest);
            if (low.rfind(L"http://", 0) == 0 || low.rfind(L"https://", 0) == 0 || low.rfind(L"www.", 0) == 0)
            {
                // Single-line URL check
                return s.find(L'\n', start) == std::wstring::npos;
            }
            return false;
        }

        bool LooksLikeCode(const std::wstring& s)
        {
            if (s.size() < 16) return false;
            int score = 0;
            if (s.find(L"{") != std::wstring::npos && s.find(L"}") != std::wstring::npos) score += 2;
            if (s.find(L"->") != std::wstring::npos || s.find(L"::") != std::wstring::npos || s.find(L"=>") != std::wstring::npos) score += 2;
            if (s.find(L"#include") != std::wstring::npos || s.find(L"function ") != std::wstring::npos ||
                s.find(L"const ") != std::wstring::npos || s.find(L"SELECT ") != std::wstring::npos ||
                s.find(L"import ") != std::wstring::npos || s.find(L"class ") != std::wstring::npos ||
                s.find(L"return ") != std::wstring::npos || s.find(L"def ") != std::wstring::npos) score += 2;
            if (s.find(L";\n") != std::wstring::npos || s.find(L";\r") != std::wstring::npos) score += 1;
            return score >= 3;
        }
    }

    Database::Database() = default;
    Database::~Database() { Close(); }

    uint32_t Database::ComputeCrc32(const uint8_t* data, size_t len)
    {
        static uint32_t table[256]{};
        static bool init = false;
        if (!init)
        {
            for (uint32_t i = 0; i < 256; ++i)
            {
                uint32_t c = i;
                for (int k = 0; k < 8; ++k)
                    c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
                table[i] = c;
            }
            init = true;
        }
        uint32_t crc = 0xFFFFFFFFu;
        for (size_t i = 0; i < len; ++i)
            crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8);
        return crc ^ 0xFFFFFFFFu;
    }

    std::wstring Database::ToLowerFast(const std::wstring& s)
    {
        std::wstring out = s;
        for (auto& c : out)
        {
            if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c + 32);
            else if (c > 127) c = static_cast<wchar_t>(std::towlower(c));
        }
        return out;
    }

    std::wstring Database::MakePreviewTitle(const std::wstring& text, size_t maxChars)
    {
        std::wstring out;
        out.reserve((std::min)(text.size(), maxChars));
        bool lastSpace = false;
        size_t i = 0;
        while (i < text.size() && std::iswspace(text[i])) ++i;
        for (; i < text.size() && out.size() < maxChars; ++i)
        {
            wchar_t c = text[i];
            if (c == L'\r') continue;
            if (c == L'\n' || c == L'\t')
            {
                if (!lastSpace) { out.push_back(c == L'\n' ? L'\n' : L' '); lastSpace = true; }
            }
            else if (c == L' ')
            {
                if (!lastSpace) { out.push_back(L' '); lastSpace = true; }
            }
            else
            {
                out.push_back(c);
                lastSpace = false;
            }
        }
        while (!out.empty() && std::iswspace(out.back())) out.pop_back();
        return out;
    }

    ClipKind Database::ClassifyClip(
        const std::wstring& text,
        const std::wstring& formatsSummary,
        bool isGroup,
        bool& hasColor,
        uint8_t& r, uint8_t& g, uint8_t& b)
    {
        hasColor = false;
        if (isGroup) return ClipKind::Group;

        auto fmtLow = ToLowerFast(formatsSummary);
        if (fmtLow.find(L"cf_hdrop") != std::wstring::npos || fmtLow.find(L"files") != std::wstring::npos)
            return ClipKind::Files;

        bool hasImg = (fmtLow.find(L"png") != std::wstring::npos || fmtLow.find(L"cf_dib") != std::wstring::npos);
        bool hasText = (fmtLow.find(L"cf_unicodetext") != std::wstring::npos || fmtLow.find(L"cf_text") != std::wstring::npos || !text.empty());

        if (hasImg && (!hasText || text == L"CF_DIB" || text == L"PNG" || text.rfind(L"Image", 0) == 0))
            return ClipKind::Image;

        if (!text.empty())
        {
            if (TryParseColor(text, r, g, b))
            {
                hasColor = true;
                return ClipKind::Color;
            }
            if (LooksLikeUrl(text))
                return ClipKind::Link;
            if (LooksLikeCode(text))
                return ClipKind::Code;
        }

        if (hasImg) return ClipKind::Image;
        if (fmtLow.find(L"html") != std::wstring::npos || fmtLow.find(L"rich text") != std::wstring::npos)
            return ClipKind::RichText;

        return ClipKind::Text;
    }

    bool Database::Open(const std::wstring& dbPath)
    {
        std::lock_guard lock(m_mutex);
        if (m_db) Close();

        m_dbPath = dbPath;
        int rc = sqlite3_open_v2(
            WideToUtf8(dbPath).c_str(),
            &m_db,
            SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
            nullptr);

        if (rc != SQLITE_OK)
        {
            if (m_db) { sqlite3_close(m_db); m_db = nullptr; }
            return false;
        }

        // High-performance, ultra-low-memory SQLite pragmas (no 64 MB mmap working-set bloat!)
        ExecSql("PRAGMA journal_mode = WAL;");
        ExecSql("PRAGMA synchronous = NORMAL;");
        ExecSql("PRAGMA temp_store = MEMORY;");
        ExecSql("PRAGMA cache_size = -2000;");      // Bounded 2 MB page cache
        ExecSql("PRAGMA mmap_size = 0;");           // Keep BLOB pages out of process Working Set
        ExecSql("PRAGMA foreign_keys = ON;");
        ExecSql("PRAGMA busy_timeout = 3000;");

        return InitSchema();
    }

    void Database::Close()
    {
        std::lock_guard lock(m_mutex);
        if (m_db)
        {
            sqlite3_close(m_db);
            m_db = nullptr;
        }
    }

    void Database::ExecSql(const char* sql)
    {
        if (!m_db) return;
        sqlite3_exec(m_db, sql, nullptr, nullptr, nullptr);
    }

    void Database::EnsureColumn(const char* table, const char* col, const char* definition)
    {
        if (!m_db || !table || !col || !definition) return;
        std::string pragma = std::string("PRAGMA table_info(") + table + ");";
        bool exists = false;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(m_db, pragma.c_str(), -1, &st, nullptr) == SQLITE_OK)
        {
            while (sqlite3_step(st) == SQLITE_ROW)
            {
                const char* name = reinterpret_cast<const char*>(sqlite3_column_text(st, 1));
                if (name && _stricmp(name, col) == 0)
                {
                    exists = true;
                    break;
                }
            }
            sqlite3_finalize(st);
        }
        if (!exists)
        {
            std::string sql = std::string("ALTER TABLE ") + table + " ADD COLUMN " + col + " " + definition + ";";
            ExecSql(sql.c_str());
        }
    }

    bool Database::InitSchema()
    {
        const char* ddl = R"SQL(
            CREATE TABLE IF NOT EXISTS Clips (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                created_epoch INTEGER NOT NULL,
                last_pasted_epoch INTEGER NOT NULL DEFAULT 0,
                parent_id INTEGER NOT NULL DEFAULT -1,
                is_group INTEGER NOT NULL DEFAULT 0,
                is_pinned INTEGER NOT NULL DEFAULT 0,
                is_locked INTEGER NOT NULL DEFAULT 0,
                burn_after_paste INTEGER NOT NULL DEFAULT 0,
                crc INTEGER NOT NULL DEFAULT 0,
                clip_order REAL NOT NULL DEFAULT 0,
                sticky_order REAL NOT NULL DEFAULT 0,
                total_bytes INTEGER NOT NULL DEFAULT 0,
                image_width INTEGER NOT NULL DEFAULT 0,
                image_height INTEGER NOT NULL DEFAULT 0,
                title TEXT NOT NULL DEFAULT '',
                quick_paste TEXT NOT NULL DEFAULT '',
                formats_summary TEXT NOT NULL DEFAULT '',
                source_app TEXT NOT NULL DEFAULT '',
                is_ephemeral INTEGER NOT NULL DEFAULT 0,
                expires_at_epoch INTEGER NOT NULL DEFAULT 0,
                hotkey_mods INTEGER NOT NULL DEFAULT 0,
                hotkey_vk INTEGER NOT NULL DEFAULT 0,
                color_tag TEXT NOT NULL DEFAULT ''
            );

            CREATE TABLE IF NOT EXISTS ClipData (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                clip_id INTEGER NOT NULL,
                format_name TEXT NOT NULL,
                payload BLOB NOT NULL,
                FOREIGN KEY(clip_id) REFERENCES Clips(id) ON DELETE CASCADE
            );

            CREATE TABLE IF NOT EXISTS ClipEmbeddings (
                clip_id INTEGER PRIMARY KEY,
                model_id TEXT NOT NULL,
                dim INTEGER NOT NULL,
                vector BLOB NOT NULL,
                FOREIGN KEY(clip_id) REFERENCES Clips(id) ON DELETE CASCADE
            );

            CREATE VIRTUAL TABLE IF NOT EXISTS ClipsFts USING fts5(
                title,
                body,
                quick_paste,
                source_app,
                tokenize='unicode61 remove_diacritics 2'
            );

            CREATE INDEX IF NOT EXISTS idx_clips_order ON Clips(is_pinned DESC, sticky_order DESC, clip_order DESC);
            CREATE INDEX IF NOT EXISTS idx_clips_parent ON Clips(parent_id, is_group DESC, clip_order DESC);
            CREATE INDEX IF NOT EXISTS idx_clips_crc ON Clips(crc);
            CREATE INDEX IF NOT EXISTS idx_clipdata_clip ON ClipData(clip_id, format_name);
        )SQL";

        if (sqlite3_exec(m_db, ddl, nullptr, nullptr, nullptr) != SQLITE_OK)
            return false;

        // Forward-compatible idempotent schema migrations (safe across any v1.0 -> v1.4+ upgrade)
        EnsureColumn("Clips", "is_ephemeral", "INTEGER NOT NULL DEFAULT 0");
        EnsureColumn("Clips", "expires_at_epoch", "INTEGER NOT NULL DEFAULT 0");
        EnsureColumn("Clips", "hotkey_mods", "INTEGER NOT NULL DEFAULT 0");
        EnsureColumn("Clips", "hotkey_vk", "INTEGER NOT NULL DEFAULT 0");
        EnsureColumn("Clips", "color_tag", "TEXT NOT NULL DEFAULT ''");
        EnsureColumn("Clips", "is_locked", "INTEGER NOT NULL DEFAULT 0");
        EnsureColumn("Clips", "burn_after_paste", "INTEGER NOT NULL DEFAULT 0");
        EnsureColumn("Clips", "ocr_text", "TEXT NOT NULL DEFAULT ''");
        ExecSql("PRAGMA user_version = 5;");
        // Self-heal any legacy mojibake multiplication sign in previously captured image titles
        ExecSql("UPDATE Clips SET title = REPLACE(title, '\xC3\x83\xE2\x80\x94', '\xC3\x97') WHERE title LIKE '%\xC3\x83\xE2\x80\x94%';");
        BackfillFtsIfNeeded();
        return true;
    }

    void Database::UpsertFtsRow(int64_t clipId, const std::wstring& title, const std::wstring& body, const std::wstring& quickPaste, const std::wstring& sourceApp)
    {
        if (!m_db) return;
        DeleteFtsRow(clipId);

        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(m_db,
            "INSERT INTO ClipsFts(rowid, title, body, quick_paste, source_app) VALUES (?, ?, ?, ?, ?);",
            -1, &st, nullptr) == SQLITE_OK)
        {
            auto t8 = WideToUtf8(title);
            // Cap indexed body per clip to 32KB to keep FTS index razor-fast & tiny
            auto b8 = WideToUtf8(body.size() > 16384 ? body.substr(0, 16384) : body);
            auto q8 = WideToUtf8(quickPaste);
            auto a8 = WideToUtf8(sourceApp);
            sqlite3_bind_int64(st, 1, clipId);
            sqlite3_bind_text(st, 2, t8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 3, b8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 4, q8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(st, 5, a8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_step(st);
            sqlite3_finalize(st);
        }
    }

    void Database::DeleteFtsRow(int64_t clipId)
    {
        if (!m_db) return;
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(m_db, "DELETE FROM ClipsFts WHERE rowid = ?;", -1, &st, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_int64(st, 1, clipId);
            sqlite3_step(st);
            sqlite3_finalize(st);
        }
    }

    void Database::BackfillFtsIfNeeded()
    {
        if (!m_db) return;
        int clipCount = 0, ftsCount = 0;
        sqlite3_stmt* s = nullptr;
        if (sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM Clips;", -1, &s, nullptr) == SQLITE_OK)
        {
            if (sqlite3_step(s) == SQLITE_ROW) clipCount = sqlite3_column_int(s, 0);
            sqlite3_finalize(s);
        }
        if (sqlite3_prepare_v2(m_db, "SELECT COUNT(*) FROM ClipsFts;", -1, &s, nullptr) == SQLITE_OK)
        {
            if (sqlite3_step(s) == SQLITE_ROW) ftsCount = sqlite3_column_int(s, 0);
            sqlite3_finalize(s);
        }
        if (clipCount == 0 || ftsCount >= clipCount) return;

        ExecSql("BEGIN IMMEDIATE;");
        ExecSql("DELETE FROM ClipsFts;");

        const char* sql =
            "SELECT c.id, c.title, c.quick_paste, c.source_app, "
            "(SELECT d.payload FROM ClipData d WHERE d.clip_id = c.id AND d.format_name = 'CF_UNICODETEXT' LIMIT 1) "
            "FROM Clips c;";

        sqlite3_stmt* sel = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &sel, nullptr) == SQLITE_OK)
        {
            while (sqlite3_step(sel) == SQLITE_ROW)
            {
                int64_t id = sqlite3_column_int64(sel, 0);
                std::wstring title = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(sel, 1)));
                std::wstring qp = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(sel, 2)));
                std::wstring app = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(sel, 3)));
                std::wstring body;
                const uint8_t* blob = static_cast<const uint8_t*>(sqlite3_column_blob(sel, 4));
                int blen = sqlite3_column_bytes(sel, 4);
                if (blob && blen >= 2)
                {
                    size_t wlen = static_cast<size_t>(blen) / sizeof(wchar_t);
                    const wchar_t* wptr = reinterpret_cast<const wchar_t*>(blob);
                    while (wlen > 0 && wptr[wlen - 1] == L'\0') --wlen;
                    body.assign(wptr, (std::min)(wlen, size_t{ 16384 }));
                }
                UpsertFtsRow(id, title, body, qp, app);
            }
            sqlite3_finalize(sel);
        }
        ExecSql("COMMIT;");
    }

    std::vector<std::pair<int64_t, std::wstring>> Database::SearchFullTextFts(const std::wstring& query, int limit)
    {
        std::lock_guard lock(m_mutex);
        std::vector<std::pair<int64_t, std::wstring>> results;
        if (!m_db || query.empty()) return results;

        // Build safe FTS5 prefix query: quote each alphanumeric token and append *
        std::wstring ftsExpr;
        std::wstring cur;
        auto flushToken = [&]() {
            if (cur.empty()) return;
            if (!ftsExpr.empty()) ftsExpr += L" AND ";
            ftsExpr += L"\"";
            ftsExpr += cur;
            ftsExpr += L"\"*";
            cur.clear();
        };
        for (wchar_t c : query)
        {
            if (std::iswalnum(c) || c == L'_') cur.push_back(c);
            else flushToken();
        }
        flushToken();
        if (ftsExpr.empty()) return results;

        const char* sql =
            "SELECT rowid, snippet(ClipsFts, 1, '[', ']', '…', 14) "
            "FROM ClipsFts WHERE ClipsFts MATCH ? ORDER BY bm25(ClipsFts) LIMIT ?;";

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) == SQLITE_OK)
        {
            auto q8 = WideToUtf8(ftsExpr);
            sqlite3_bind_text(stmt, 1, q8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(stmt, 2, limit);
            while (sqlite3_step(stmt) == SQLITE_ROW)
            {
                int64_t id = sqlite3_column_int64(stmt, 0);
                std::wstring snip = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1)));
                results.emplace_back(id, std::move(snip));
            }
            sqlite3_finalize(stmt);
        }
        return results;
    }

    std::vector<LargestClipInfo> Database::GetLargestClips(int limit)
    {
        std::lock_guard lock(m_mutex);
        std::vector<LargestClipInfo> out;
        if (!m_db) return out;

        const char* sql =
            "SELECT id, title, formats_summary, total_bytes, is_pinned "
            "FROM Clips WHERE is_group = 0 ORDER BY total_bytes DESC LIMIT ?;";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_int(stmt, 1, limit);
            while (sqlite3_step(stmt) == SQLITE_ROW)
            {
                LargestClipInfo info;
                info.id = sqlite3_column_int64(stmt, 0);
                info.title = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1)));
                info.formats = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2)));
                info.bytes = sqlite3_column_int64(stmt, 3);
                info.isPinned = sqlite3_column_int(stmt, 4) != 0;
                out.push_back(std::move(info));
            }
            sqlite3_finalize(stmt);
        }
        return out;
    }

    int Database::DeleteExpiredEphemeralClips()
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return 0;

        int64_t now = NowEpoch();
        std::vector<int64_t> expiredIds;
        sqlite3_stmt* sel = nullptr;
        if (sqlite3_prepare_v2(m_db,
            "SELECT id FROM Clips WHERE is_ephemeral = 1 AND is_pinned = 0 AND expires_at_epoch > 0 AND expires_at_epoch <= ?;",
            -1, &sel, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_int64(sel, 1, now);
            while (sqlite3_step(sel) == SQLITE_ROW)
                expiredIds.push_back(sqlite3_column_int64(sel, 0));
            sqlite3_finalize(sel);
        }

        if (expiredIds.empty()) return 0;

        ExecSql("BEGIN IMMEDIATE;");
        sqlite3_stmt* del = nullptr;
        if (sqlite3_prepare_v2(m_db, "DELETE FROM Clips WHERE id = ?;", -1, &del, nullptr) == SQLITE_OK)
        {
            for (int64_t id : expiredIds)
            {
                sqlite3_reset(del);
                sqlite3_bind_int64(del, 1, id);
                sqlite3_step(del);
                DeleteFtsRow(id);
            }
            sqlite3_finalize(del);
        }
        ExecSql("COMMIT;");
        return static_cast<int>(expiredIds.size());
    }

    std::vector<ClipMeta> Database::LoadAllMetadata()
    {
        std::lock_guard lock(m_mutex);
        std::vector<ClipMeta> items;
        if (!m_db) return items;

        // Zero BLOB reads — pure lightweight metadata table scan
        const char* sql =
            "SELECT id, created_epoch, last_pasted_epoch, parent_id, is_group, is_pinned, "
            "crc, clip_order, sticky_order, total_bytes, image_width, image_height, "
            "title, quick_paste, formats_summary, source_app, is_ephemeral, expires_at_epoch, "
            "hotkey_mods, hotkey_vk, color_tag, is_locked, burn_after_paste, ocr_text "
            "FROM Clips "
            "ORDER BY is_pinned DESC, sticky_order DESC, is_group DESC, clip_order DESC, id DESC;";

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) return items;

        while (sqlite3_step(stmt) == SQLITE_ROW)
        {
            ClipMeta m;
            m.id = sqlite3_column_int64(stmt, 0);
            m.createdEpoch = sqlite3_column_int64(stmt, 1);
            m.lastPastedEpoch = sqlite3_column_int64(stmt, 2);
            m.parentId = sqlite3_column_int64(stmt, 3);
            m.isGroup = sqlite3_column_int(stmt, 4) != 0;
            m.isPinned = sqlite3_column_int(stmt, 5) != 0;
            m.crc = static_cast<uint32_t>(sqlite3_column_int64(stmt, 6));
            m.clipOrder = sqlite3_column_double(stmt, 7);
            m.stickyOrder = sqlite3_column_double(stmt, 8);
            m.totalBytes = sqlite3_column_int64(stmt, 9);
            m.imageWidth = sqlite3_column_int(stmt, 10);
            m.imageHeight = sqlite3_column_int(stmt, 11);
            m.title = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 12)));
            m.quickPasteText = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 13)));
            m.formatsSummary = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 14)));
            m.sourceApp = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 15)));
            m.isEphemeral = sqlite3_column_int(stmt, 16) != 0;
            m.expiresAtEpoch = sqlite3_column_int64(stmt, 17);
            m.hotkeyMods = static_cast<uint32_t>(sqlite3_column_int(stmt, 18));
            m.hotkeyVk = static_cast<uint32_t>(sqlite3_column_int(stmt, 19));
            m.colorTag = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 20)));
            m.isLocked = sqlite3_column_int(stmt, 21) != 0;
            m.burnAfterPaste = sqlite3_column_int(stmt, 22) != 0;
            m.ocrText = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 23)));

            m.kind = ClassifyClip(m.title, m.formatsSummary, m.isGroup, m.hasColor, m.colorR, m.colorG, m.colorB);
            m.searchLower = ToLowerFast(m.title + L" " + m.quickPasteText + L" " + m.sourceApp + L" " + TextTransforms::FriendlyAppName(m.sourceApp) + L" " + m.colorTag + L" " + m.ocrText);
            items.push_back(std::move(m));
        }

        sqlite3_finalize(stmt);
        return items;
    }

    std::vector<GroupInfo> Database::LoadGroups()
    {
        std::lock_guard lock(m_mutex);
        std::vector<GroupInfo> groups;
        if (!m_db) return groups;

        const char* sql =
            "SELECT g.id, g.parent_id, g.title, "
            "(SELECT COUNT(*) FROM Clips c WHERE c.parent_id = g.id AND c.is_group = 0) "
            "FROM Clips g WHERE g.is_group = 1 ORDER BY g.title COLLATE NOCASE ASC;";

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) return groups;

        while (sqlite3_step(stmt) == SQLITE_ROW)
        {
            GroupInfo g;
            g.id = sqlite3_column_int64(stmt, 0);
            g.parentId = sqlite3_column_int64(stmt, 1);
            g.name = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 2)));
            g.clipCount = sqlite3_column_int(stmt, 3);
            groups.push_back(std::move(g));
        }
        sqlite3_finalize(stmt);
        return groups;
    }

    std::vector<ClipFormatBlob> Database::GetClipFormats(int64_t clipId)
    {
        std::lock_guard lock(m_mutex);
        std::vector<ClipFormatBlob> out;
        if (!m_db) return out;

        const char* sql = "SELECT format_name, payload FROM ClipData WHERE clip_id = ?;";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) return out;

        sqlite3_bind_int64(stmt, 1, clipId);
        while (sqlite3_step(stmt) == SQLITE_ROW)
        {
            ClipFormatBlob blob;
            blob.formatName = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)));
            const void* ptr = sqlite3_column_blob(stmt, 1);
            int sz = sqlite3_column_bytes(stmt, 1);
            if (ptr && sz > 0)
            {
                blob.data.resize(static_cast<size_t>(sz));
                std::memcpy(blob.data.data(), ptr, static_cast<size_t>(sz));
            }
            out.push_back(std::move(blob));
        }
        sqlite3_finalize(stmt);
        return out;
    }

    bool Database::GetClipPrimaryImage(int64_t clipId, std::vector<uint8_t>& outBytes, bool& outIsDib)
    {
        std::lock_guard lock(m_mutex);
        outBytes.clear();
        outIsDib = false;
        if (!m_db) return false;

        // Prefer PNG over CF_DIB
        const char* sql =
            "SELECT format_name, payload FROM ClipData "
            "WHERE clip_id = ? AND (format_name = 'PNG' OR format_name = 'CF_DIB') "
            "ORDER BY CASE WHEN format_name = 'PNG' THEN 0 ELSE 1 END LIMIT 1;";

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
        sqlite3_bind_int64(stmt, 1, clipId);

        bool found = false;
        if (sqlite3_step(stmt) == SQLITE_ROW)
        {
            auto fmt = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)));
            const void* ptr = sqlite3_column_blob(stmt, 1);
            int sz = sqlite3_column_bytes(stmt, 1);
            if (ptr && sz > 0)
            {
                outBytes.resize(static_cast<size_t>(sz));
                std::memcpy(outBytes.data(), ptr, static_cast<size_t>(sz));
                outIsDib = (fmt == L"CF_DIB");
                found = true;
            }
        }
        sqlite3_finalize(stmt);
        return found;
    }

    bool Database::GetClipPrimaryImagePng(int64_t clipId, std::vector<uint8_t>& outPng)
    {
        outPng.clear();
        std::vector<uint8_t> raw;
        bool isDib = false;
        if (!GetClipPrimaryImage(clipId, raw, isDib)) return false;
        if (isDib)
        {
            DecodedImageInfo info;
            if (!ImageUtils::DibToPng(raw.data(), raw.size(), info)) return false;
            outPng = std::move(info.pngBytes);
            return !outPng.empty();
        }
        outPng = std::move(raw);
        return !outPng.empty();
    }

    std::wstring Database::GetClipPlainText(int64_t clipId)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return {};

        const char* sql =
            "SELECT format_name, payload FROM ClipData "
            "WHERE clip_id = ? AND (format_name = 'CF_UNICODETEXT' OR format_name = 'CF_TEXT') "
            "ORDER BY CASE WHEN format_name = 'CF_UNICODETEXT' THEN 0 ELSE 1 END LIMIT 1;";

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) return {};
        sqlite3_bind_int64(stmt, 1, clipId);

        std::wstring text;
        if (sqlite3_step(stmt) == SQLITE_ROW)
        {
            auto fmt = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)));
            const uint8_t* ptr = static_cast<const uint8_t*>(sqlite3_column_blob(stmt, 1));
            int sz = sqlite3_column_bytes(stmt, 1);
            if (ptr && sz > 0)
            {
                if (fmt == L"CF_UNICODETEXT")
                {
                    size_t wlen = static_cast<size_t>(sz) / sizeof(wchar_t);
                    const wchar_t* wptr = reinterpret_cast<const wchar_t*>(ptr);
                    while (wlen > 0 && wptr[wlen - 1] == L'\0') --wlen;
                    text.assign(wptr, wlen);
                }
                else
                {
                    size_t len = static_cast<size_t>(sz);
                    while (len > 0 && ptr[len - 1] == '\0') --len;
                    int wlen = MultiByteToWideChar(CP_ACP, 0, reinterpret_cast<const char*>(ptr), static_cast<int>(len), nullptr, 0);
                    if (wlen > 0)
                    {
                        text.resize(wlen);
                        MultiByteToWideChar(CP_ACP, 0, reinterpret_cast<const char*>(ptr), static_cast<int>(len), text.data(), wlen);
                    }
                }
            }
        }
        sqlite3_finalize(stmt);

        if (text.empty())
        {
            // Fallback to stored title
            const char* sql2 = "SELECT title FROM Clips WHERE id = ?;";
            if (sqlite3_prepare_v2(m_db, sql2, -1, &stmt, nullptr) == SQLITE_OK)
            {
                sqlite3_bind_int64(stmt, 1, clipId);
                if (sqlite3_step(stmt) == SQLITE_ROW)
                    text = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)));
                sqlite3_finalize(stmt);
            }
        }
        return text;
    }

    std::wstring Database::GetClipHtml(int64_t clipId)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return {};

        const char* sql =
            "SELECT payload FROM ClipData "
            "WHERE clip_id = ? AND (format_name = 'HTML Format' OR format_name = 'CF_HTML') LIMIT 1;";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) return {};
        sqlite3_bind_int64(stmt, 1, clipId);

        std::wstring html;
        if (sqlite3_step(stmt) == SQLITE_ROW)
        {
            const char* ptr = reinterpret_cast<const char*>(sqlite3_column_blob(stmt, 0));
            int sz = sqlite3_column_bytes(stmt, 0);
            if (ptr && sz > 0)
            {
                while (sz > 0 && ptr[sz - 1] == '\0') --sz;
                html = Utf8ToWide(ptr, sz);
            }
        }
        sqlite3_finalize(stmt);
        return html;
    }

    int64_t Database::InsertClip(
        const std::wstring& title,
        const std::wstring& plainText,
        const std::wstring& sourceApp,
        uint32_t crc,
        const std::vector<ClipFormatBlob>& formats,
        int imgW,
        int imgH,
        bool deduplicate,
        bool isEphemeral,
        int64_t expiresAtEpoch)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db || formats.empty()) return -1;

        int64_t now = NowEpoch();
        double orderVal = static_cast<double>(now);

        // Ensure strictly monotonic clip_order even within same second
        {
            sqlite3_stmt* maxStmt = nullptr;
            if (sqlite3_prepare_v2(m_db, "SELECT COALESCE(MAX(clip_order), 0) FROM Clips;", -1, &maxStmt, nullptr) == SQLITE_OK)
            {
                if (sqlite3_step(maxStmt) == SQLITE_ROW)
                {
                    double maxOrd = sqlite3_column_double(maxStmt, 0);
                    if (orderVal <= maxOrd) orderVal = maxOrd + 1.0;
                }
                sqlite3_finalize(maxStmt);
            }
        }

        // Deduplicate by CRC if enabled: bump existing clip to top instead of duplicating BLOBs
        if (deduplicate && crc != 0)
        {
            sqlite3_stmt* findStmt = nullptr;
            if (sqlite3_prepare_v2(m_db, "SELECT id FROM Clips WHERE crc = ? AND is_group = 0 LIMIT 1;", -1, &findStmt, nullptr) == SQLITE_OK)
            {
                sqlite3_bind_int64(findStmt, 1, static_cast<int64_t>(crc));
                if (sqlite3_step(findStmt) == SQLITE_ROW)
                {
                    int64_t existingId = sqlite3_column_int64(findStmt, 0);
                    sqlite3_finalize(findStmt);

                    sqlite3_stmt* upd = nullptr;
                    if (sqlite3_prepare_v2(m_db, "UPDATE Clips SET created_epoch = ?, clip_order = ? WHERE id = ?;", -1, &upd, nullptr) == SQLITE_OK)
                    {
                        sqlite3_bind_int64(upd, 1, now);
                        sqlite3_bind_double(upd, 2, orderVal);
                        sqlite3_bind_int64(upd, 3, existingId);
                        sqlite3_step(upd);
                        sqlite3_finalize(upd);
                    }
                    return existingId;
                }
                sqlite3_finalize(findStmt);
            }
        }

        int64_t totalBytes = 0;
        std::wstring fmtSummary;
        for (size_t i = 0; i < formats.size(); ++i)
        {
            totalBytes += static_cast<int64_t>(formats[i].data.size());
            if (i > 0) fmtSummary += L", ";
            fmtSummary += formats[i].formatName;
        }

        ExecSql("BEGIN IMMEDIATE;");

        sqlite3_stmt* ins = nullptr;
        const char* insSql =
            "INSERT INTO Clips (created_epoch, last_pasted_epoch, parent_id, is_group, is_pinned, crc, clip_order, "
            "sticky_order, total_bytes, image_width, image_height, title, quick_paste, formats_summary, source_app, is_ephemeral, expires_at_epoch) "
            "VALUES (?, 0, -1, 0, 0, ?, ?, 0, ?, ?, ?, ?, '', ?, ?, ?, ?);";

        int64_t newId = -1;
        if (sqlite3_prepare_v2(m_db, insSql, -1, &ins, nullptr) == SQLITE_OK)
        {
            auto titleUtf8 = WideToUtf8(title);
            auto fmtUtf8 = WideToUtf8(fmtSummary);
            auto appUtf8 = WideToUtf8(sourceApp);

            sqlite3_bind_int64(ins, 1, now);
            sqlite3_bind_int64(ins, 2, static_cast<int64_t>(crc));
            sqlite3_bind_double(ins, 3, orderVal);
            sqlite3_bind_int64(ins, 4, totalBytes);
            sqlite3_bind_int(ins, 5, imgW);
            sqlite3_bind_int(ins, 6, imgH);
            sqlite3_bind_text(ins, 7, titleUtf8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 8, fmtUtf8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 9, appUtf8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(ins, 10, isEphemeral ? 1 : 0);
            sqlite3_bind_int64(ins, 11, expiresAtEpoch);

            if (sqlite3_step(ins) == SQLITE_DONE)
            {
                newId = sqlite3_last_insert_rowid(m_db);
            }
            sqlite3_finalize(ins);
        }

        if (newId > 0)
        {
            sqlite3_stmt* dataStmt = nullptr;
            if (sqlite3_prepare_v2(m_db, "INSERT INTO ClipData (clip_id, format_name, payload) VALUES (?, ?, ?);", -1, &dataStmt, nullptr) == SQLITE_OK)
            {
                for (const auto& blob : formats)
                {
                    auto fname = WideToUtf8(blob.formatName);
                    sqlite3_reset(dataStmt);
                    sqlite3_bind_int64(dataStmt, 1, newId);
                    sqlite3_bind_text(dataStmt, 2, fname.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_bind_blob(dataStmt, 3, blob.data.data(), static_cast<int>(blob.data.size()), SQLITE_TRANSIENT);
                    sqlite3_step(dataStmt);
                }
                sqlite3_finalize(dataStmt);
            }
            UpsertFtsRow(newId, title, plainText, L"", sourceApp);
            ExecSql("COMMIT;");
        }
        else
        {
            ExecSql("ROLLBACK;");
        }

        return newId;
    }

    bool Database::UpdateClipText(int64_t clipId, const std::wstring& newTitle, const std::wstring& newPlainText, const std::wstring& quickPasteText)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return false;

        ExecSql("BEGIN IMMEDIATE;");
        auto titleUtf8 = WideToUtf8(newTitle.empty() ? MakePreviewTitle(newPlainText) : newTitle);
        auto qpUtf8 = WideToUtf8(quickPasteText);

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE Clips SET title = ?, quick_paste = ? WHERE id = ?;", -1, &stmt, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_text(stmt, 1, titleUtf8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(stmt, 2, qpUtf8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int64(stmt, 3, clipId);
            sqlite3_step(stmt);
            sqlite3_finalize(stmt);
        }

        if (!newPlainText.empty())
        {
            // Update CF_UNICODETEXT payload (with null terminator)
            size_t byteLen = (newPlainText.size() + 1) * sizeof(wchar_t);
            sqlite3_stmt* del = nullptr;
            if (sqlite3_prepare_v2(m_db, "DELETE FROM ClipData WHERE clip_id = ? AND (format_name = 'CF_UNICODETEXT' OR format_name = 'CF_TEXT');", -1, &del, nullptr) == SQLITE_OK)
            {
                sqlite3_bind_int64(del, 1, clipId);
                sqlite3_step(del);
                sqlite3_finalize(del);
            }

            sqlite3_stmt* ins = nullptr;
            if (sqlite3_prepare_v2(m_db, "INSERT INTO ClipData (clip_id, format_name, payload) VALUES (?, 'CF_UNICODETEXT', ?);", -1, &ins, nullptr) == SQLITE_OK)
            {
                sqlite3_bind_int64(ins, 1, clipId);
                sqlite3_bind_blob(ins, 2, newPlainText.c_str(), static_cast<int>(byteLen), SQLITE_TRANSIENT);
                sqlite3_step(ins);
                sqlite3_finalize(ins);
            }
            UpsertFtsRow(clipId, newTitle.empty() ? MakePreviewTitle(newPlainText) : newTitle, newPlainText, quickPasteText, L"");
        }

        ExecSql("COMMIT;");
        return true;
    }

    bool Database::SetClipHotkey(int64_t clipId, uint32_t mods, uint32_t vk)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return false;
        // Clear any other clip using the exact same shortcut to avoid ambiguity
        if (vk != 0)
        {
            sqlite3_stmt* clr = nullptr;
            if (sqlite3_prepare_v2(m_db, "UPDATE Clips SET hotkey_mods = 0, hotkey_vk = 0 WHERE hotkey_mods = ? AND hotkey_vk = ? AND id != ?;", -1, &clr, nullptr) == SQLITE_OK)
            {
                sqlite3_bind_int(clr, 1, static_cast<int>(mods));
                sqlite3_bind_int(clr, 2, static_cast<int>(vk));
                sqlite3_bind_int64(clr, 3, clipId);
                sqlite3_step(clr);
                sqlite3_finalize(clr);
            }
        }
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE Clips SET hotkey_mods = ?, hotkey_vk = ? WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
            return false;
        sqlite3_bind_int(stmt, 1, static_cast<int>(mods));
        sqlite3_bind_int(stmt, 2, static_cast<int>(vk));
        sqlite3_bind_int64(stmt, 3, clipId);
        bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
        sqlite3_finalize(stmt);
        return ok;
    }

    bool Database::UpdateClipImagePng(int64_t clipId, const std::vector<uint8_t>& pngBytes, int width, int height)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db || pngBytes.empty()) return false;

        uint32_t crc = ComputeCrc32(pngBytes.data(), pngBytes.size());
        std::wstring title = L"Image " + std::to_wstring(width) + L" \x00D7 " + std::to_wstring(height);
        auto t8 = WideToUtf8(title);

        ExecSql("BEGIN IMMEDIATE;");
        sqlite3_stmt* del = nullptr;
        if (sqlite3_prepare_v2(m_db, "DELETE FROM ClipData WHERE clip_id = ? AND (format_name = 'PNG' OR format_name = 'CF_DIB');", -1, &del, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_int64(del, 1, clipId);
            sqlite3_step(del);
            sqlite3_finalize(del);
        }

        sqlite3_stmt* ins = nullptr;
        bool inserted = false;
        if (sqlite3_prepare_v2(m_db, "INSERT INTO ClipData (clip_id, format_name, payload) VALUES (?, 'PNG', ?);", -1, &ins, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_int64(ins, 1, clipId);
            sqlite3_bind_blob(ins, 2, pngBytes.data(), static_cast<int>(pngBytes.size()), SQLITE_TRANSIENT);
            inserted = (sqlite3_step(ins) == SQLITE_DONE);
            sqlite3_finalize(ins);
        }

        sqlite3_stmt* upd = nullptr;
        if (inserted && sqlite3_prepare_v2(m_db,
            "UPDATE Clips SET title = ?, image_width = ?, image_height = ?, total_bytes = ?, crc = ?, formats_summary = 'PNG' WHERE id = ?;",
            -1, &upd, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_text(upd, 1, t8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(upd, 2, width);
            sqlite3_bind_int(upd, 3, height);
            sqlite3_bind_int64(upd, 4, static_cast<int64_t>(pngBytes.size()));
            sqlite3_bind_int64(upd, 5, static_cast<int64_t>(crc));
            sqlite3_bind_int64(upd, 6, clipId);
            sqlite3_step(upd);
            sqlite3_finalize(upd);
        }

        ExecSql(inserted ? "COMMIT;" : "ROLLBACK;");
        return inserted;
    }

    bool Database::SetLocked(int64_t clipId, bool locked)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return false;
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE Clips SET is_locked = ? WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
            return false;
        sqlite3_bind_int(stmt, 1, locked ? 1 : 0);
        sqlite3_bind_int64(stmt, 2, clipId);
        bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
        sqlite3_finalize(stmt);
        return ok;
    }

    bool Database::SetBurnAfterPaste(int64_t clipId, bool burn)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return false;
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE Clips SET burn_after_paste = ? WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
            return false;
        sqlite3_bind_int(stmt, 1, burn ? 1 : 0);
        sqlite3_bind_int64(stmt, 2, clipId);
        bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
        sqlite3_finalize(stmt);
        return ok;
    }

    bool Database::SetClipOcrText(int64_t clipId, const std::wstring& ocrText)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return false;

        std::wstring capped = ocrText.size() > 8192 ? ocrText.substr(0, 8192) : ocrText;
        auto ocr8 = WideToUtf8(capped);

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE Clips SET ocr_text = ? WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
            return false;
        sqlite3_bind_text(stmt, 1, ocr8.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, clipId);
        bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
        sqlite3_finalize(stmt);
        if (!ok) return false;

        // Fetch title, quick_paste, source_app to index OCR text straight into SQLite FTS5
        sqlite3_stmt* sel = nullptr;
        if (sqlite3_prepare_v2(m_db, "SELECT title, quick_paste, source_app FROM Clips WHERE id = ?;", -1, &sel, nullptr) == SQLITE_OK)
        {
            sqlite3_bind_int64(sel, 1, clipId);
            if (sqlite3_step(sel) == SQLITE_ROW)
            {
                std::wstring title = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(sel, 0)));
                std::wstring qp = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(sel, 1)));
                std::wstring app = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(sel, 2)));
                UpsertFtsRow(clipId, title, capped, qp, app);
            }
            sqlite3_finalize(sel);
        }
        return true;
    }

    bool Database::UpsertClipEmbedding(int64_t clipId, const std::string& modelId, const std::vector<float>& vec)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db || vec.empty() || modelId.empty()) return false;
        sqlite3_stmt* stmt = nullptr;
        const char* sql = "INSERT OR REPLACE INTO ClipEmbeddings (clip_id, model_id, dim, vector) VALUES (?, ?, ?, ?);";
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK) return false;
        sqlite3_bind_int64(stmt, 1, clipId);
        sqlite3_bind_text(stmt, 2, modelId.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int(stmt, 3, static_cast<int>(vec.size()));
        sqlite3_bind_blob(stmt, 4, vec.data(), static_cast<int>(vec.size() * sizeof(float)), SQLITE_TRANSIENT);
        bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
        sqlite3_finalize(stmt);
        return ok;
    }

    std::vector<std::pair<int64_t, std::vector<float>>> Database::LoadEmbeddingsForModel(const std::string& modelId)
    {
        std::lock_guard lock(m_mutex);
        std::vector<std::pair<int64_t, std::vector<float>>> out;
        if (!m_db || modelId.empty()) return out;
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "SELECT clip_id, dim, vector FROM ClipEmbeddings WHERE model_id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
            return out;
        sqlite3_bind_text(stmt, 1, modelId.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(stmt) == SQLITE_ROW)
        {
            int64_t id = sqlite3_column_int64(stmt, 0);
            int dim = sqlite3_column_int(stmt, 1);
            const void* blob = sqlite3_column_blob(stmt, 2);
            int bytes = sqlite3_column_bytes(stmt, 2);
            if (blob && dim > 0 && bytes == dim * static_cast<int>(sizeof(float)))
            {
                std::vector<float> v(static_cast<size_t>(dim));
                std::memcpy(v.data(), blob, static_cast<size_t>(bytes));
                out.emplace_back(id, std::move(v));
            }
        }
        sqlite3_finalize(stmt);
        return out;
    }

    void Database::ClearAllEmbeddings()
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return;
        ExecSql("DELETE FROM ClipEmbeddings;");
    }

    bool Database::SetClipColorTag(int64_t clipId, const std::wstring& colorTag)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return false;
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE Clips SET color_tag = ? WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
            return false;
        auto tag8 = WideToUtf8(colorTag);
        sqlite3_bind_text(stmt, 1, tag8.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, clipId);
        bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
        sqlite3_finalize(stmt);
        return ok;
    }

    bool Database::ReorderPinnedClip(int64_t draggedClipId, int64_t targetClipId)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db || draggedClipId == targetClipId) return false;

        std::vector<int64_t> pinnedIds;
        sqlite3_stmt* sel = nullptr;
        if (sqlite3_prepare_v2(m_db,
            "SELECT id FROM Clips WHERE is_pinned = 1 AND is_group = 0 ORDER BY sticky_order DESC, clip_order DESC, id DESC;",
            -1, &sel, nullptr) == SQLITE_OK)
        {
            while (sqlite3_step(sel) == SQLITE_ROW)
                pinnedIds.push_back(sqlite3_column_int64(sel, 0));
            sqlite3_finalize(sel);
        }

        auto itDrag = std::find(pinnedIds.begin(), pinnedIds.end(), draggedClipId);
        auto itTgt = std::find(pinnedIds.begin(), pinnedIds.end(), targetClipId);
        if (itDrag == pinnedIds.end() || itTgt == pinnedIds.end()) return false;

        pinnedIds.erase(itDrag);
        itTgt = std::find(pinnedIds.begin(), pinnedIds.end(), targetClipId);
        pinnedIds.insert(itTgt, draggedClipId);

        ExecSql("BEGIN IMMEDIATE;");
        sqlite3_stmt* upd = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE Clips SET sticky_order = ? WHERE id = ?;", -1, &upd, nullptr) == SQLITE_OK)
        {
            double order = static_cast<double>(NowEpoch()) + static_cast<double>(pinnedIds.size()) * 10.0;
            for (int64_t id : pinnedIds)
            {
                sqlite3_reset(upd);
                sqlite3_bind_double(upd, 1, order);
                sqlite3_bind_int64(upd, 2, id);
                sqlite3_step(upd);
                order -= 10.0;
            }
            sqlite3_finalize(upd);
        }
        ExecSql("COMMIT;");
        return true;
    }

    int64_t Database::InsertManualSnippet(const std::wstring& title, const std::wstring& body, const std::wstring& alias, const std::wstring& colorTag)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db || body.empty()) return -1;

        int64_t now = NowEpoch();
        std::wstring effTitle = title.empty() ? MakePreviewTitle(body) : title;
        size_t byteLen = (body.size() + 1) * sizeof(wchar_t);
        uint32_t crc = ComputeCrc32(reinterpret_cast<const uint8_t*>(body.c_str()), byteLen);

        ExecSql("BEGIN IMMEDIATE;");
        int64_t newId = -1;
        sqlite3_stmt* ins = nullptr;
        const char* sql =
            "INSERT INTO Clips (created_epoch, last_pasted_epoch, parent_id, is_group, is_pinned, crc, clip_order, sticky_order, "
            "total_bytes, image_width, image_height, title, quick_paste, formats_summary, source_app, color_tag) "
            "VALUES (?, 0, -1, 0, 1, ?, ?, ?, ?, 0, 0, ?, ?, 'CF_UNICODETEXT', 'DittoFluent', ?);";
        if (sqlite3_prepare_v2(m_db, sql, -1, &ins, nullptr) == SQLITE_OK)
        {
            auto t8 = WideToUtf8(effTitle);
            auto a8 = WideToUtf8(alias);
            auto c8 = WideToUtf8(colorTag);
            sqlite3_bind_int64(ins, 1, now);
            sqlite3_bind_int64(ins, 2, static_cast<int64_t>(crc));
            sqlite3_bind_double(ins, 3, static_cast<double>(now));
            sqlite3_bind_double(ins, 4, static_cast<double>(now));
            sqlite3_bind_int64(ins, 5, static_cast<int64_t>(byteLen));
            sqlite3_bind_text(ins, 6, t8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 7, a8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 8, c8.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(ins) == SQLITE_DONE)
                newId = sqlite3_last_insert_rowid(m_db);
            sqlite3_finalize(ins);
        }

        if (newId > 0)
        {
            sqlite3_stmt* ds = nullptr;
            if (sqlite3_prepare_v2(m_db, "INSERT INTO ClipData (clip_id, format_name, payload) VALUES (?, 'CF_UNICODETEXT', ?);", -1, &ds, nullptr) == SQLITE_OK)
            {
                sqlite3_bind_int64(ds, 1, newId);
                sqlite3_bind_blob(ds, 2, body.c_str(), static_cast<int>(byteLen), SQLITE_TRANSIENT);
                sqlite3_step(ds);
                sqlite3_finalize(ds);
            }
            UpsertFtsRow(newId, effTitle, body, alias, L"DittoFluent");
            ExecSql("COMMIT;");
        }
        else
        {
            ExecSql("ROLLBACK;");
        }
        return newId;
    }

    int64_t Database::FindOrCreateGroupByName(const std::wstring& name)
    {
        if (name.empty()) return -1;
        {
            std::lock_guard lock(m_mutex);
            if (!m_db) return -1;
            sqlite3_stmt* sel = nullptr;
            if (sqlite3_prepare_v2(m_db, "SELECT id FROM Clips WHERE is_group = 1 AND title = ? COLLATE NOCASE LIMIT 1;", -1, &sel, nullptr) == SQLITE_OK)
            {
                auto n8 = WideToUtf8(name);
                sqlite3_bind_text(sel, 1, n8.c_str(), -1, SQLITE_TRANSIENT);
                int64_t found = -1;
                if (sqlite3_step(sel) == SQLITE_ROW) found = sqlite3_column_int64(sel, 0);
                sqlite3_finalize(sel);
                if (found > 0) return found;
            }
        }
        return CreateGroup(name, -1);
    }

    int64_t Database::RestoreClip(const ClipMeta& meta, const std::vector<ClipFormatBlob>& formats)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return -1;

        ExecSql("BEGIN IMMEDIATE;");
        const char* insSql =
            "INSERT INTO Clips (created_epoch, last_pasted_epoch, parent_id, is_group, is_pinned, crc, clip_order, "
            "sticky_order, total_bytes, image_width, image_height, title, quick_paste, formats_summary, source_app, "
            "is_ephemeral, expires_at_epoch, hotkey_mods, hotkey_vk, color_tag, is_locked, burn_after_paste) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?);";

        int64_t newId = -1;
        sqlite3_stmt* ins = nullptr;
        if (sqlite3_prepare_v2(m_db, insSql, -1, &ins, nullptr) == SQLITE_OK)
        {
            auto t8 = WideToUtf8(meta.title);
            auto q8 = WideToUtf8(meta.quickPasteText);
            auto f8 = WideToUtf8(meta.formatsSummary);
            auto a8 = WideToUtf8(meta.sourceApp);
            auto c8 = WideToUtf8(meta.colorTag);

            sqlite3_bind_int64(ins, 1, meta.createdEpoch > 0 ? meta.createdEpoch : NowEpoch());
            sqlite3_bind_int64(ins, 2, meta.lastPastedEpoch);
            sqlite3_bind_int64(ins, 3, meta.parentId);
            sqlite3_bind_int(ins, 4, meta.isGroup ? 1 : 0);
            sqlite3_bind_int(ins, 5, meta.isPinned ? 1 : 0);
            sqlite3_bind_int64(ins, 6, static_cast<int64_t>(meta.crc));
            sqlite3_bind_double(ins, 7, meta.clipOrder > 0 ? meta.clipOrder : static_cast<double>(NowEpoch()));
            sqlite3_bind_double(ins, 8, meta.stickyOrder);
            sqlite3_bind_int64(ins, 9, meta.totalBytes);
            sqlite3_bind_int(ins, 10, meta.imageWidth);
            sqlite3_bind_int(ins, 11, meta.imageHeight);
            sqlite3_bind_text(ins, 12, t8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 13, q8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 14, f8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_text(ins, 15, a8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(ins, 16, meta.isEphemeral ? 1 : 0);
            sqlite3_bind_int64(ins, 17, meta.expiresAtEpoch);
            sqlite3_bind_int(ins, 18, static_cast<int>(meta.hotkeyMods));
            sqlite3_bind_int(ins, 19, static_cast<int>(meta.hotkeyVk));
            sqlite3_bind_text(ins, 20, c8.c_str(), -1, SQLITE_TRANSIENT);
            sqlite3_bind_int(ins, 21, meta.isLocked ? 1 : 0);
            sqlite3_bind_int(ins, 22, meta.burnAfterPaste ? 1 : 0);

            if (sqlite3_step(ins) == SQLITE_DONE)
                newId = sqlite3_last_insert_rowid(m_db);
            sqlite3_finalize(ins);
        }

        if (newId > 0)
        {
            std::wstring plainBody;
            sqlite3_stmt* ds = nullptr;
            if (sqlite3_prepare_v2(m_db, "INSERT INTO ClipData (clip_id, format_name, payload) VALUES (?, ?, ?);", -1, &ds, nullptr) == SQLITE_OK)
            {
                for (const auto& b : formats)
                {
                    auto fn = WideToUtf8(b.formatName);
                    sqlite3_reset(ds);
                    sqlite3_bind_int64(ds, 1, newId);
                    sqlite3_bind_text(ds, 2, fn.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_bind_blob(ds, 3, b.data.data(), static_cast<int>(b.data.size()), SQLITE_TRANSIENT);
                    sqlite3_step(ds);
                    if (b.formatName == L"CF_UNICODETEXT" && b.data.size() >= 2)
                    {
                        size_t wlen = b.data.size() / sizeof(wchar_t);
                        const wchar_t* wp = reinterpret_cast<const wchar_t*>(b.data.data());
                        while (wlen > 0 && wp[wlen - 1] == L'\0') --wlen;
                        plainBody.assign(wp, wlen);
                    }
                }
                sqlite3_finalize(ds);
            }
            UpsertFtsRow(newId, meta.title, plainBody, meta.quickPasteText, meta.sourceApp);
            ExecSql("COMMIT;");
        }
        else
        {
            ExecSql("ROLLBACK;");
        }
        return newId;
    }

    bool Database::SetPinned(int64_t clipId, bool pinned)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return false;

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE Clips SET is_pinned = ?, sticky_order = ? WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
            return false;

        sqlite3_bind_int(stmt, 1, pinned ? 1 : 0);
        sqlite3_bind_double(stmt, 2, pinned ? static_cast<double>(NowEpoch()) : 0.0);
        sqlite3_bind_int64(stmt, 3, clipId);
        bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
        sqlite3_finalize(stmt);
        return ok;
    }

    bool Database::TouchLastPasted(int64_t clipId)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return false;

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE Clips SET last_pasted_epoch = ? WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
            return false;

        sqlite3_bind_int64(stmt, 1, NowEpoch());
        sqlite3_bind_int64(stmt, 2, clipId);
        bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
        sqlite3_finalize(stmt);
        return ok;
    }

    bool Database::DeleteClip(int64_t clipId, bool allowLocked)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return false;

        const char* sql = allowLocked
            ? "DELETE FROM Clips WHERE id = ?;"
            : "DELETE FROM Clips WHERE id = ? AND is_locked = 0;";
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) != SQLITE_OK)
            return false;

        sqlite3_bind_int64(stmt, 1, clipId);
        bool ok = (sqlite3_step(stmt) == SQLITE_DONE) && (sqlite3_changes(m_db) > 0);
        sqlite3_finalize(stmt);
        if (ok) DeleteFtsRow(clipId);
        return ok;
    }

    int Database::DeleteNonPinnedClips()
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return 0;
        ExecSql("DELETE FROM Clips WHERE is_pinned = 0 AND is_locked = 0 AND is_group = 0;");
        int n = sqlite3_changes(m_db);
        ExecSql("DELETE FROM ClipsFts WHERE rowid NOT IN (SELECT id FROM Clips);");
        return n;
    }

    std::vector<std::wstring> Database::ListRollingBackups(const std::wstring& backupsDir)
    {
        std::vector<std::wstring> files;
        if (backupsDir.empty()) return files;
        std::wstring pattern = backupsDir + L"\\clips-*.db";
        WIN32_FIND_DATAW fd{};
        HANDLE h = FindFirstFileW(pattern.c_str(), &fd);
        if (h == INVALID_HANDLE_VALUE) return files;
        do
        {
            if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
                files.push_back(backupsDir + L"\\" + fd.cFileName);
        } while (FindNextFileW(h, &fd));
        FindClose(h);
        // Lexicographical descending -> newest YYYY-MM-DD first
        std::sort(files.begin(), files.end(), std::greater<std::wstring>());
        return files;
    }

    bool Database::EnsureRollingBackup(const std::wstring& backupsDir, int keepDays)
    {
        if (backupsDir.empty()) return false;
        CreateDirectoryW(backupsDir.c_str(), nullptr);

        SYSTEMTIME st{};
        GetLocalTime(&st);
        wchar_t dateBuf[32]{};
        swprintf_s(dateBuf, L"clips-%04u-%02u-%02u.db", st.wYear, st.wMonth, st.wDay);
        std::wstring targetPath = backupsDir + L"\\" + dateBuf;
        if (GetFileAttributesW(targetPath.c_str()) != INVALID_FILE_ATTRIBUTES)
            return true; // Today's backup already exists

        std::wstring tmpPath = targetPath + L".tmp";
        DeleteFileW(tmpPath.c_str());

        bool ok = false;
        {
            std::lock_guard lock(m_mutex);
            if (!m_db) return false;

            sqlite3* dstDb = nullptr;
            if (sqlite3_open_v2(WideToUtf8(tmpPath).c_str(), &dstDb,
                SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr) == SQLITE_OK)
            {
                if (sqlite3_backup* bak = sqlite3_backup_init(dstDb, "main", m_db, "main"))
                {
                    int rc = sqlite3_backup_step(bak, -1);
                    sqlite3_backup_finish(bak);
                    ok = (rc == SQLITE_DONE);
                }
                sqlite3_close(dstDb);
            }
        }

        if (ok)
        {
            if (!MoveFileExW(tmpPath.c_str(), targetPath.c_str(), MOVEFILE_REPLACE_EXISTING))
            {
                DeleteFileW(tmpPath.c_str());
                return false;
            }
            auto all = ListRollingBackups(backupsDir);
            int limit = (std::max)(1, keepDays);
            for (size_t i = static_cast<size_t>(limit); i < all.size(); ++i)
                DeleteFileW(all[i].c_str());
        }
        else
        {
            DeleteFileW(tmpPath.c_str());
        }
        return ok;
    }

    bool Database::RestoreFromDatabaseFile(const std::wstring& backupDbPath, std::wstring& outError)
    {
        if (backupDbPath.empty() || GetFileAttributesW(backupDbPath.c_str()) == INVALID_FILE_ATTRIBUTES)
        {
            outError = L"Backup file not found.";
            return false;
        }

        sqlite3* srcDb = nullptr;
        if (sqlite3_open_v2(WideToUtf8(backupDbPath).c_str(), &srcDb, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK)
        {
            if (srcDb) sqlite3_close(srcDb);
            outError = L"Could not open backup database.";
            return false;
        }

        // Verify Clips table exists before touching live database
        bool valid = false;
        sqlite3_stmt* chk = nullptr;
        if (sqlite3_prepare_v2(srcDb, "SELECT name FROM sqlite_master WHERE type='table' AND name='Clips';", -1, &chk, nullptr) == SQLITE_OK)
        {
            valid = (sqlite3_step(chk) == SQLITE_ROW);
            sqlite3_finalize(chk);
        }
        if (!valid)
        {
            sqlite3_close(srcDb);
            outError = L"Selected file is not a valid DittoFluent database backup.";
            return false;
        }

        bool ok = false;
        {
            std::lock_guard lock(m_mutex);
            if (m_db)
            {
                if (sqlite3_backup* bak = sqlite3_backup_init(m_db, "main", srcDb, "main"))
                {
                    int rc = sqlite3_backup_step(bak, -1);
                    sqlite3_backup_finish(bak);
                    ok = (rc == SQLITE_DONE);
                }
                if (ok)
                    InitSchema();
            }
        }
        sqlite3_close(srcDb);
        if (!ok) outError = L"Database restore failed.";
        return ok;
    }

    int64_t Database::CreateGroup(const std::wstring& name, int64_t parentId)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db || name.empty()) return -1;

        sqlite3_stmt* stmt = nullptr;
        const char* sql =
            "INSERT INTO Clips (created_epoch, parent_id, is_group, is_pinned, clip_order, title, formats_summary) "
            "VALUES (?, ?, 1, 0, ?, ?, 'Group');";

        int64_t id = -1;
        if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) == SQLITE_OK)
        {
            int64_t now = NowEpoch();
            auto utf8 = WideToUtf8(name);
            sqlite3_bind_int64(stmt, 1, now);
            sqlite3_bind_int64(stmt, 2, parentId);
            sqlite3_bind_double(stmt, 3, static_cast<double>(now));
            sqlite3_bind_text(stmt, 4, utf8.c_str(), -1, SQLITE_TRANSIENT);
            if (sqlite3_step(stmt) == SQLITE_DONE)
                id = sqlite3_last_insert_rowid(m_db);
            sqlite3_finalize(stmt);
        }
        return id;
    }

    bool Database::RenameGroup(int64_t groupId, const std::wstring& newName)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db || newName.empty()) return false;

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE Clips SET title = ? WHERE id = ? AND is_group = 1;", -1, &stmt, nullptr) != SQLITE_OK)
            return false;

        auto utf8 = WideToUtf8(newName);
        sqlite3_bind_text(stmt, 1, utf8.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_int64(stmt, 2, groupId);
        bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
        sqlite3_finalize(stmt);
        return ok;
    }

    bool Database::MoveClipToGroup(int64_t clipId, int64_t groupId)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return false;

        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(m_db, "UPDATE Clips SET parent_id = ? WHERE id = ?;", -1, &stmt, nullptr) != SQLITE_OK)
            return false;

        sqlite3_bind_int64(stmt, 1, groupId);
        sqlite3_bind_int64(stmt, 2, clipId);
        bool ok = (sqlite3_step(stmt) == SQLITE_DONE);
        sqlite3_finalize(stmt);
        return ok;
    }

    void Database::EnforceLimits(int maxClips, int expireDays)
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return;

        if (expireDays > 0)
        {
            int64_t cutoff = NowEpoch() - static_cast<int64_t>(expireDays) * 86400;
            sqlite3_stmt* stmt = nullptr;
            if (sqlite3_prepare_v2(m_db, "DELETE FROM Clips WHERE is_pinned = 0 AND is_locked = 0 AND is_group = 0 AND created_epoch < ?;", -1, &stmt, nullptr) == SQLITE_OK)
            {
                sqlite3_bind_int64(stmt, 1, cutoff);
                sqlite3_step(stmt);
                sqlite3_finalize(stmt);
            }
        }

        if (maxClips > 0)
        {
            sqlite3_stmt* stmt = nullptr;
            const char* sql =
                "DELETE FROM Clips WHERE id IN ("
                "SELECT id FROM Clips WHERE is_pinned = 0 AND is_locked = 0 AND is_group = 0 "
                "ORDER BY clip_order DESC, id DESC LIMIT -1 OFFSET ?);";
            if (sqlite3_prepare_v2(m_db, sql, -1, &stmt, nullptr) == SQLITE_OK)
            {
                sqlite3_bind_int(stmt, 1, maxClips);
                sqlite3_step(stmt);
                sqlite3_finalize(stmt);
            }
        }
    }

    bool Database::VacuumAndOptimize()
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return false;
        ExecSql("PRAGMA wal_checkpoint(TRUNCATE);");
        bool ok = (sqlite3_exec(m_db, "VACUUM;", nullptr, nullptr, nullptr) == SQLITE_OK);
        ExecSql("PRAGMA optimize;");
        return ok;
    }

    void Database::OptimizeQuietly()
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return;
        ExecSql("PRAGMA wal_checkpoint(PASSIVE);");
        ExecSql("PRAGMA optimize;");
        ExecSql("PRAGMA shrink_memory;");
    }

    void Database::ShrinkMemory()
    {
        std::lock_guard lock(m_mutex);
        if (!m_db) return;
        ExecSql("PRAGMA wal_checkpoint(PASSIVE);");
        ExecSql("PRAGMA shrink_memory;");
    }

    double Database::GetDatabaseSizeMB() const
    {
        WIN32_FILE_ATTRIBUTE_DATA fad{};
        if (!GetFileAttributesExW(m_dbPath.c_str(), GetFileExInfoStandard, &fad)) return 0.0;
        ULONGLONG bytes = (static_cast<ULONGLONG>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
        return static_cast<double>(bytes) / (1024.0 * 1024.0);
    }

    ImportStats Database::ImportFromClassicDitto(const std::wstring& classicDbPath, bool optimizeImagesToPng)
    {
        ImportStats stats;
        if (classicDbPath.empty() || GetFileAttributesW(classicDbPath.c_str()) == INVALID_FILE_ATTRIBUTES)
        {
            stats.errorMessage = L"Classic Ditto database file not found.";
            return stats;
        }

        sqlite3* src = nullptr;
        int rc = sqlite3_open_v2(WideToUtf8(classicDbPath).c_str(), &src, SQLITE_OPEN_READONLY, nullptr);
        if (rc != SQLITE_OK || !src)
        {
            stats.errorMessage = L"Unable to open Ditto.db in read-only mode.";
            if (src) sqlite3_close(src);
            return stats;
        }

        std::lock_guard lock(m_mutex);
        if (!m_db)
        {
            sqlite3_close(src);
            stats.errorMessage = L"Local database is not open.";
            return stats;
        }

        // Collect existing CRCs to skip duplicates cleanly
        std::unordered_map<uint32_t, bool> existingCrcs;
        {
            sqlite3_stmt* s = nullptr;
            if (sqlite3_prepare_v2(m_db, "SELECT crc FROM Clips WHERE crc != 0 AND is_group = 0;", -1, &s, nullptr) == SQLITE_OK)
            {
                while (sqlite3_step(s) == SQLITE_ROW)
                    existingCrcs[static_cast<uint32_t>(sqlite3_column_int64(s, 0))] = true;
                sqlite3_finalize(s);
            }
        }

        ExecSql("BEGIN IMMEDIATE;");

        // Pass 1: Import Groups so we can map old lID -> new group id
        std::unordered_map<int64_t, int64_t> groupMap;
        {
            sqlite3_stmt* gstmt = nullptr;
            const char* gsql = "SELECT lID, lDate, mText, lParentID, clipOrder FROM Main WHERE bIsGroup = 1 ORDER BY lID ASC;";
            if (sqlite3_prepare_v2(src, gsql, -1, &gstmt, nullptr) == SQLITE_OK)
            {
                sqlite3_stmt* ins = nullptr;
                sqlite3_prepare_v2(m_db,
                    "INSERT INTO Clips (created_epoch, parent_id, is_group, is_pinned, clip_order, title, formats_summary) "
                    "VALUES (?, ?, 1, 0, ?, ?, 'Group');", -1, &ins, nullptr);

                while (sqlite3_step(gstmt) == SQLITE_ROW)
                {
                    int64_t oldId = sqlite3_column_int64(gstmt, 0);
                    int64_t dt = sqlite3_column_int64(gstmt, 1);
                    const char* txt = reinterpret_cast<const char*>(sqlite3_column_text(gstmt, 2));
                    int64_t oldParent = sqlite3_column_int64(gstmt, 3);
                    double ord = sqlite3_column_double(gstmt, 4);

                    int64_t newParent = (oldParent > 0 && groupMap.count(oldParent)) ? groupMap[oldParent] : -1;
                    sqlite3_reset(ins);
                    sqlite3_bind_int64(ins, 1, dt > 0 ? dt : NowEpoch());
                    sqlite3_bind_int64(ins, 2, newParent);
                    sqlite3_bind_double(ins, 3, ord);
                    sqlite3_bind_text(ins, 4, txt ? txt : "Group", -1, SQLITE_TRANSIENT);
                    if (sqlite3_step(ins) == SQLITE_DONE)
                    {
                        groupMap[oldId] = sqlite3_last_insert_rowid(m_db);
                        stats.groupsImported++;
                    }
                }
                if (ins) sqlite3_finalize(ins);
                sqlite3_finalize(gstmt);
            }
        }

        // Pass 2: Import Clips + Data BLOBs (with smart PNG optimization to crush 143MB bloat!)
        {
            sqlite3_stmt* cstmt = nullptr;
            const char* csql =
                "SELECT lID, lDate, mText, lDontAutoDelete, CRC, lParentID, QuickPasteText, "
                "clipOrder, lastPasteDate, stickyClipOrder "
                "FROM Main WHERE bIsGroup = 0 ORDER BY lID ASC;";

            sqlite3_stmt* dstmt = nullptr;
            sqlite3_prepare_v2(src, "SELECT strClipBoardFormat, ooData FROM Data WHERE lParentID = ?;", -1, &dstmt, nullptr);

            sqlite3_stmt* insClip = nullptr;
            sqlite3_prepare_v2(m_db,
                "INSERT INTO Clips (created_epoch, last_pasted_epoch, parent_id, is_group, is_pinned, crc, clip_order, "
                "sticky_order, total_bytes, image_width, image_height, title, quick_paste, formats_summary, source_app) "
                "VALUES (?, ?, ?, 0, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, 'Ditto Import');",
                -1, &insClip, nullptr);

            sqlite3_stmt* insData = nullptr;
            sqlite3_prepare_v2(m_db, "INSERT INTO ClipData (clip_id, format_name, payload) VALUES (?, ?, ?);", -1, &insData, nullptr);

            if (sqlite3_prepare_v2(src, csql, -1, &cstmt, nullptr) == SQLITE_OK)
            {
                while (sqlite3_step(cstmt) == SQLITE_ROW)
                {
                    int64_t oldId = sqlite3_column_int64(cstmt, 0);
                    int64_t created = sqlite3_column_int64(cstmt, 1);
                    std::wstring rawText = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(cstmt, 2)));
                    bool dontAutoDel = sqlite3_column_int(cstmt, 3) != 0;
                    uint32_t crc = static_cast<uint32_t>(sqlite3_column_int64(cstmt, 4));
                    int64_t oldParent = sqlite3_column_int64(cstmt, 5);
                    std::wstring qp = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(cstmt, 6)));
                    double clipOrd = sqlite3_column_double(cstmt, 7);
                    int64_t lastPaste = sqlite3_column_int64(cstmt, 8);
                    double stickyOrd = sqlite3_column_double(cstmt, 9);
                    bool pinned = dontAutoDel || (stickyOrd > 0.0);

                    if (crc != 0 && existingCrcs.count(crc))
                    {
                        stats.skippedDuplicates++;
                        continue;
                    }

                    // Fetch all formats for this clip
                    std::vector<ClipFormatBlob> blobs;
                    bool hasPng = false;
                    sqlite3_reset(dstmt);
                    sqlite3_bind_int64(dstmt, 1, oldId);
                    while (sqlite3_step(dstmt) == SQLITE_ROW)
                    {
                        ClipFormatBlob b;
                        b.formatName = Utf8ToWide(reinterpret_cast<const char*>(sqlite3_column_text(dstmt, 0)));
                        const void* p = sqlite3_column_blob(dstmt, 1);
                        int sz = sqlite3_column_bytes(dstmt, 1);
                        if (p && sz > 0)
                        {
                            b.data.resize(static_cast<size_t>(sz));
                            std::memcpy(b.data.data(), p, static_cast<size_t>(sz));
                            if (b.formatName == L"PNG") hasPng = true;
                            blobs.push_back(std::move(b));
                        }
                    }

                    if (blobs.empty()) continue;

                    // Smart deduplication: drop huge uncompressed CF_DIB if PNG exists, or convert CF_DIB -> PNG!
                    int imgW = 0, imgH = 0;
                    std::vector<ClipFormatBlob> finalBlobs;
                    finalBlobs.reserve(blobs.size());

                    for (auto& b : blobs)
                    {
                        if (optimizeImagesToPng && b.formatName == L"CF_DIB")
                        {
                            if (hasPng)
                            {
                                stats.bytesSavedByDedup += static_cast<int64_t>(b.data.size());
                                continue; // PNG already carries identical lossless image at ~10% the size!
                            }
                            else
                            {
                                DecodedImageInfo pngInfo;
                                if (ImageUtils::DibToPng(b.data.data(), b.data.size(), pngInfo))
                                {
                                    if (b.data.size() > pngInfo.pngBytes.size())
                                        stats.bytesSavedByDedup += static_cast<int64_t>(b.data.size() - pngInfo.pngBytes.size());
                                    imgW = pngInfo.width;
                                    imgH = pngInfo.height;
                                    b.formatName = L"PNG";
                                    b.data = std::move(pngInfo.pngBytes);
                                    hasPng = true;
                                }
                            }
                        }
                        if (b.formatName == L"PNG" && imgW == 0)
                        {
                            ImageUtils::PeekDimensions(b.data.data(), b.data.size(), false, imgW, imgH);
                        }
                        else if (b.formatName == L"CF_DIB" && imgW == 0)
                        {
                            ImageUtils::PeekDimensions(b.data.data(), b.data.size(), true, imgW, imgH);
                        }
                        finalBlobs.push_back(std::move(b));
                    }

                    int64_t totalBytes = 0;
                    std::wstring fmtSummary;
                    for (size_t i = 0; i < finalBlobs.size(); ++i)
                    {
                        totalBytes += static_cast<int64_t>(finalBlobs[i].data.size());
                        if (i > 0) fmtSummary += L", ";
                        fmtSummary += finalBlobs[i].formatName;
                    }

                    std::wstring title = MakePreviewTitle(rawText);
                    if ((title.empty() || title == L"CF_DIB" || title == L"PNG") && imgW > 0)
                    {
                        title = L"Image " + std::to_wstring(imgW) + L" × " + std::to_wstring(imgH);
                    }

                    int64_t newParent = (oldParent > 0 && groupMap.count(oldParent)) ? groupMap[oldParent] : -1;
                    auto titleUtf8 = WideToUtf8(title);
                    auto qpUtf8 = WideToUtf8(qp);
                    auto fmtUtf8 = WideToUtf8(fmtSummary);

                    sqlite3_reset(insClip);
                    sqlite3_bind_int64(insClip, 1, created > 0 ? created : NowEpoch());
                    sqlite3_bind_int64(insClip, 2, lastPaste);
                    sqlite3_bind_int64(insClip, 3, newParent);
                    sqlite3_bind_int(insClip, 4, pinned ? 1 : 0);
                    sqlite3_bind_int64(insClip, 5, static_cast<int64_t>(crc));
                    sqlite3_bind_double(insClip, 6, clipOrd);
                    sqlite3_bind_double(insClip, 7, stickyOrd);
                    sqlite3_bind_int64(insClip, 8, totalBytes);
                    sqlite3_bind_int(insClip, 9, imgW);
                    sqlite3_bind_int(insClip, 10, imgH);
                    sqlite3_bind_text(insClip, 11, titleUtf8.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(insClip, 12, qpUtf8.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(insClip, 13, fmtUtf8.c_str(), -1, SQLITE_TRANSIENT);

                    if (sqlite3_step(insClip) == SQLITE_DONE)
                    {
                        int64_t newClipId = sqlite3_last_insert_rowid(m_db);
                        for (const auto& b : finalBlobs)
                        {
                            auto fn = WideToUtf8(b.formatName);
                            sqlite3_reset(insData);
                            sqlite3_bind_int64(insData, 1, newClipId);
                            sqlite3_bind_text(insData, 2, fn.c_str(), -1, SQLITE_TRANSIENT);
                            sqlite3_bind_blob(insData, 3, b.data.data(), static_cast<int>(b.data.size()), SQLITE_TRANSIENT);
                            sqlite3_step(insData);
                        }
                        if (crc != 0) existingCrcs[crc] = true;
                        stats.clipsImported++;
                    }
                }
                sqlite3_finalize(cstmt);
            }

            if (dstmt) sqlite3_finalize(dstmt);
            if (insClip) sqlite3_finalize(insClip);
            if (insData) sqlite3_finalize(insData);
        }

        ExecSql("COMMIT;");
        BackfillFtsIfNeeded();
        ExecSql("PRAGMA optimize;");
        sqlite3_close(src);

        // Immediately checkpoint WAL & compact so disk usage stays minimal right after import
        ExecSql("PRAGMA wal_checkpoint(TRUNCATE);");
        ExecSql("VACUUM;");
        ExecSql("PRAGMA shrink_memory;");
        return stats;
    }

    namespace
    {
        std::string JsonEscape(const std::string& in)
        {
            std::string out;
            out.reserve(in.size() + 8);
            for (unsigned char c : in)
            {
                switch (c)
                {
                case '"': out += "\\\""; break;
                case '\\': out += "\\\\"; break;
                case '\b': out += "\\b"; break;
                case '\f': out += "\\f"; break;
                case '\n': out += "\\n"; break;
                case '\r': out += "\\r"; break;
                case '\t': out += "\\t"; break;
                default:
                    if (c < 0x20)
                    {
                        char buf[8];
                        snprintf(buf, sizeof(buf), "\\u%04x", c);
                        out += buf;
                    }
                    else out.push_back(static_cast<char>(c));
                }
            }
            return out;
        }

        // Line-oriented backup format (fast, streaming, zero JSON depth limits):
        // Header: DFJSON2
        // Each clip record is one compact JSON-like line:
        // C|<created>|<lastPasted>|<pinned>|<crc>|<imgW>|<imgH>|<hkMods>|<hkVk>|<b64(title)>|<b64(quickPaste)>|<b64(sourceApp)>|<fmtCount>|<fmtName1>:<b64(data1)>|...
        // Each group record:
        // G|<id>|<b64(name)>
    }

    bool Database::ExportBackup(const std::wstring& filePath, bool encryptDpapi, int& outCount, std::wstring& outError)
    {
        outCount = 0;
        std::lock_guard lock(m_mutex);
        if (!m_db) { outError = L"Database is not open."; return false; }

        std::ostringstream payload;
        payload << "DFBACKUP2\n";

        auto b64Str = [](const std::string& s) {
            return TextTransforms::Base64EncodeBytes(reinterpret_cast<const uint8_t*>(s.data()), s.size());
        };

        // Export clips + formats
        const char* sql =
            "SELECT id, created_epoch, last_pasted_epoch, is_group, is_pinned, crc, image_width, image_height, "
            "hotkey_mods, hotkey_vk, title, quick_paste, source_app FROM Clips ORDER BY is_group DESC, id ASC;";
        sqlite3_stmt* st = nullptr;
        sqlite3_stmt* ds = nullptr;
        if (sqlite3_prepare_v2(m_db, sql, -1, &st, nullptr) != SQLITE_OK)
        {
            outError = L"Failed to query clips for export.";
            return false;
        }
        sqlite3_prepare_v2(m_db, "SELECT format_name, payload FROM ClipData WHERE clip_id = ?;", -1, &ds, nullptr);

        while (sqlite3_step(st) == SQLITE_ROW)
        {
            int64_t id = sqlite3_column_int64(st, 0);
            int64_t created = sqlite3_column_int64(st, 1);
            int64_t lastP = sqlite3_column_int64(st, 2);
            int isGroup = sqlite3_column_int(st, 3);
            int pinned = sqlite3_column_int(st, 4);
            int64_t crc = sqlite3_column_int64(st, 5);
            int imgW = sqlite3_column_int(st, 6);
            int imgH = sqlite3_column_int(st, 7);
            int hkM = sqlite3_column_int(st, 8);
            int hkV = sqlite3_column_int(st, 9);
            std::string title = reinterpret_cast<const char*>(sqlite3_column_text(st, 10) ? sqlite3_column_text(st, 10) : reinterpret_cast<const unsigned char*>(""));
            std::string qp = reinterpret_cast<const char*>(sqlite3_column_text(st, 11) ? sqlite3_column_text(st, 11) : reinterpret_cast<const unsigned char*>(""));
            std::string app = reinterpret_cast<const char*>(sqlite3_column_text(st, 12) ? sqlite3_column_text(st, 12) : reinterpret_cast<const unsigned char*>(""));

            if (isGroup)
            {
                payload << "G|" << id << "|" << b64Str(title) << "\n";
                continue;
            }

            std::vector<std::pair<std::string, std::string>> fmts;
            if (ds)
            {
                sqlite3_reset(ds);
                sqlite3_bind_int64(ds, 1, id);
                while (sqlite3_step(ds) == SQLITE_ROW)
                {
                    const char* fn = reinterpret_cast<const char*>(sqlite3_column_text(ds, 0));
                    const uint8_t* blob = static_cast<const uint8_t*>(sqlite3_column_blob(ds, 1));
                    int blen = sqlite3_column_bytes(ds, 1);
                    if (fn && blob && blen > 0)
                        fmts.emplace_back(fn, TextTransforms::Base64EncodeBytes(blob, static_cast<size_t>(blen)));
                }
            }
            if (fmts.empty()) continue;

            payload << "C|" << created << "|" << lastP << "|" << pinned << "|" << crc << "|"
                    << imgW << "|" << imgH << "|" << hkM << "|" << hkV << "|"
                    << b64Str(title) << "|" << b64Str(qp) << "|" << b64Str(app) << "|" << fmts.size();
            for (const auto& [fn, b64] : fmts)
                payload << "|" << b64Str(fn) << ":" << b64;
            payload << "\n";
            ++outCount;
        }
        sqlite3_finalize(st);
        if (ds) sqlite3_finalize(ds);

        std::string raw = payload.str();
        std::ofstream out(filePath, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) { outError = L"Cannot write backup file."; return false; }

        if (encryptDpapi)
        {
            DATA_BLOB inBlob{ static_cast<DWORD>(raw.size()), reinterpret_cast<BYTE*>(raw.data()) };
            DATA_BLOB outBlob{};
            if (!CryptProtectData(&inBlob, L"DittoFluent Backup", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob))
            {
                outError = L"Windows DPAPI encryption failed.";
                return false;
            }
            const char magic[8] = { 'D', 'F', 'B', 'A', 'K', '1', '\0', '\0' };
            out.write(magic, 8);
            out.write(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData);
            LocalFree(outBlob.pbData);
        }
        else
        {
            out.write(raw.data(), static_cast<std::streamsize>(raw.size()));
        }
        return true;
    }

    bool Database::ImportBackup(const std::wstring& filePath, int& outImported, int& outSkipped, std::wstring& outError)
    {
        outImported = 0;
        outSkipped = 0;
        std::ifstream in(filePath, std::ios::binary);
        if (!in.is_open()) { outError = L"Unable to open backup file."; return false; }

        std::string raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        in.close();
        if (raw.size() < 8) { outError = L"Backup file is empty or invalid."; return false; }

        if (std::memcmp(raw.data(), "DFBAK1\0\0", 8) == 0)
        {
            DATA_BLOB inBlob{ static_cast<DWORD>(raw.size() - 8), reinterpret_cast<BYTE*>(raw.data() + 8) };
            DATA_BLOB outBlob{};
            if (!CryptUnprotectData(&inBlob, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &outBlob))
            {
                outError = L"Unable to decrypt DPAPI backup (must be decrypted on the same Windows account).";
                return false;
            }
            raw.assign(reinterpret_cast<const char*>(outBlob.pbData), outBlob.cbData);
            LocalFree(outBlob.pbData);
        }

        std::istringstream ss(raw);
        std::string header;
        if (!std::getline(ss, header)) { outError = L"Invalid backup header."; return false; }
        if (!header.empty() && header.back() == '\r') header.pop_back();
        if (header != "DFBACKUP2") { outError = L"Unrecognized DittoFluent backup format."; return false; }

        auto decStr = [](const std::string& b64) -> std::wstring {
            auto bytes = TextTransforms::Base64DecodeBytes(b64);
            if (bytes.empty()) return {};
            return Utf8ToWide(reinterpret_cast<const char*>(bytes.data()), static_cast<int>(bytes.size()));
        };

        std::unordered_map<uint32_t, bool> existingCrcs;
        {
            std::lock_guard lock(m_mutex);
            sqlite3_stmt* s = nullptr;
            if (sqlite3_prepare_v2(m_db, "SELECT crc FROM Clips WHERE is_group = 0;", -1, &s, nullptr) == SQLITE_OK)
            {
                while (sqlite3_step(s) == SQLITE_ROW)
                    existingCrcs[static_cast<uint32_t>(sqlite3_column_int64(s, 0))] = true;
                sqlite3_finalize(s);
            }
        }

        std::string line;
        while (std::getline(ss, line))
        {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.size() < 3) continue;

            std::vector<std::string> parts;
            size_t start = 0;
            while (start <= line.size())
            {
                size_t bar = line.find('|', start);
                if (bar == std::string::npos) { parts.push_back(line.substr(start)); break; }
                parts.push_back(line.substr(start, bar - start));
                start = bar + 1;
            }

            if (parts[0] == "G" && parts.size() >= 3)
            {
                auto name = decStr(parts[2]);
                if (!name.empty()) CreateGroup(name, -1);
                continue;
            }
            if (parts[0] != "C" || parts.size() < 13) continue;

            try
            {
                ClipMeta m;
                m.createdEpoch = std::stoll(parts[1]);
                m.lastPastedEpoch = std::stoll(parts[2]);
                m.isPinned = (parts[3] == "1");
                m.crc = static_cast<uint32_t>(std::stoll(parts[4]));
                m.imageWidth = std::stoi(parts[5]);
                m.imageHeight = std::stoi(parts[6]);
                m.hotkeyMods = static_cast<uint32_t>(std::stoul(parts[7]));
                m.hotkeyVk = static_cast<uint32_t>(std::stoul(parts[8]));
                m.title = decStr(parts[9]);
                m.quickPasteText = decStr(parts[10]);
                m.sourceApp = decStr(parts[11]);
                m.clipOrder = static_cast<double>(m.createdEpoch);
                if (m.isPinned) m.stickyOrder = static_cast<double>(m.createdEpoch);

                if (m.crc != 0 && existingCrcs.count(m.crc))
                {
                    ++outSkipped;
                    continue;
                }

                int fmtCount = std::stoi(parts[12]);
                std::vector<ClipFormatBlob> blobs;
                int64_t totalBytes = 0;
                std::wstring fmtSum;
                for (int i = 0; i < fmtCount && (13 + i) < static_cast<int>(parts.size()); ++i)
                {
                    const auto& fp = parts[13 + i];
                    auto col = fp.find(':');
                    if (col == std::string::npos) continue;
                    ClipFormatBlob b;
                    b.formatName = decStr(fp.substr(0, col));
                    b.data = TextTransforms::Base64DecodeBytes(fp.substr(col + 1));
                    if (!b.formatName.empty() && !b.data.empty())
                    {
                        totalBytes += static_cast<int64_t>(b.data.size());
                        if (!fmtSum.empty()) fmtSum += L", ";
                        fmtSum += b.formatName;
                        blobs.push_back(std::move(b));
                    }
                }
                if (blobs.empty()) continue;
                m.totalBytes = totalBytes;
                m.formatsSummary = fmtSum;

                if (RestoreClip(m, blobs) > 0)
                {
                    if (m.crc != 0) existingCrcs[m.crc] = true;
                    ++outImported;
                }
            }
            catch (...) {}
        }
        return true;
    }
}
