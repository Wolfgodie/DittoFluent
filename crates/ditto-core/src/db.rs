use crate::models::*;
use crate::settings::{dpapi_protect_bytes, dpapi_unprotect_bytes};
use rusqlite::{params, Connection, OptionalExtension};
use serde::{Deserialize, Serialize};
use std::fs;
use std::path::{Path, PathBuf};
use std::sync::Mutex;
use std::time::{SystemTime, UNIX_EPOCH};

pub fn now_epoch() -> i64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0)
}

pub fn compute_crc32(data: &[u8]) -> u32 {
    crc32fast::hash(data)
}

pub fn make_preview_title(text: &str, max_chars: usize) -> String {
    let mut out = String::with_capacity(text.len().min(max_chars * 2));
    let mut last_ws = false;
    let mut count = 0usize;
    for ch in text.trim().chars() {
        if count >= max_chars {
            break;
        }
        if ch == '\r' {
            continue;
        }
        if ch == '\n' || ch == '\t' || ch == ' ' {
            if !last_ws {
                out.push(if ch == '\n' { '\n' } else { ' ' });
                last_ws = true;
                count += 1;
            }
        } else {
            out.push(ch);
            last_ws = false;
            count += 1;
        }
    }
    out.trim_end().to_string()
}

pub fn try_parse_hex_color(raw: &str) -> Option<(u8, u8, u8)> {
    let s: String = raw.chars().filter(|c| !c.is_whitespace()).take(33).collect();
    if s.len() == 7 && s.starts_with('#') {
        let r = u8::from_str_radix(&s[1..3], 16).ok()?;
        let g = u8::from_str_radix(&s[3..5], 16).ok()?;
        let b = u8::from_str_radix(&s[5..7], 16).ok()?;
        return Some((r, g, b));
    }
    if s.len() == 4 && s.starts_with('#') {
        let r = u8::from_str_radix(&s[1..2], 16).ok()? * 17;
        let g = u8::from_str_radix(&s[2..3], 16).ok()? * 17;
        let b = u8::from_str_radix(&s[3..4], 16).ok()? * 17;
        return Some((r, g, b));
    }
    None
}

pub fn classify_clip(text: &str, formats_summary: &str, is_group: bool) -> (ClipKind, Option<(u8, u8, u8)>) {
    if is_group {
        return (ClipKind::Group, None);
    }
    let fmt = formats_summary.to_ascii_lowercase();
    if fmt.contains("cf_hdrop") || fmt.contains("files") {
        return (ClipKind::Files, None);
    }
    let has_img = fmt.contains("png") || fmt.contains("cf_dib");
    let has_text = fmt.contains("cf_unicodetext") || fmt.contains("cf_text") || !text.is_empty();
    if has_img && (!has_text || text == "CF_DIB" || text == "PNG" || text.starts_with("Image")) {
        return (ClipKind::Image, None);
    }
    if !text.is_empty() {
        if let Some(rgb) = try_parse_hex_color(text) {
            return (ClipKind::Color, Some(rgb));
        }
        let trimmed = text.trim_start();
        let low10: String = trimmed.chars().take(10).collect::<String>().to_ascii_lowercase();
        if (low10.starts_with("http://") || low10.starts_with("https://") || low10.starts_with("www."))
            && !trimmed.contains('\n')
        {
            return (ClipKind::Link, None);
        }
        if looks_like_code(text) {
            return (ClipKind::Code, None);
        }
        if fmt.contains("html") || fmt.contains("rtf") {
            return (ClipKind::RichText, None);
        }
    }
    (ClipKind::Text, None)
}

fn looks_like_code(s: &str) -> bool {
    if s.len() < 16 {
        return false;
    }
    let mut score = 0;
    if s.contains('{') && s.contains('}') {
        score += 2;
    }
    if s.contains("->") || s.contains("::") || s.contains("=>") {
        score += 2;
    }
    if ["#include", "function ", "const ", "SELECT ", "import ", "class ", "return ", "def ", "fn ", "pub fn ", "impl "]
        .iter()
        .any(|k| s.contains(k))
    {
        score += 2;
    }
    if s.contains(";\n") || s.contains(";\r") {
        score += 1;
    }
    score >= 3
}

pub struct Database {
    conn: Mutex<Option<Connection>>,
    path: Mutex<PathBuf>,
}

impl Default for Database {
    fn default() -> Self {
        Self::new()
    }
}

impl Database {
    pub fn new() -> Self {
        Self {
            conn: Mutex::new(None),
            path: Mutex::new(PathBuf::new()),
        }
    }

    pub fn open(&self, db_path: &Path) -> Result<(), String> {
        if let Some(parent) = db_path.parent() {
            let _ = fs::create_dir_all(parent);
        }
        let conn = Connection::open(db_path).map_err(|e| e.to_string())?;
        // Ultra-low-memory SQLite pragmas (matches C++ v1.5: bounded 2 MB cache, mmap=0)
        conn.execute_batch(
            "PRAGMA journal_mode = WAL;
             PRAGMA synchronous = NORMAL;
             PRAGMA temp_store = MEMORY;
             PRAGMA cache_size = -2000;
             PRAGMA mmap_size = 0;
             PRAGMA foreign_keys = ON;
             PRAGMA busy_timeout = 3000;",
        )
        .map_err(|e| e.to_string())?;

        Self::init_schema(&conn)?;
        *self.path.lock().unwrap() = db_path.to_path_buf();
        *self.conn.lock().unwrap() = Some(conn);
        Ok(())
    }

    pub fn close(&self) {
        *self.conn.lock().unwrap() = None;
    }

    pub fn db_size_mb(&self) -> f64 {
        let p = self.path.lock().unwrap().clone();
        fs::metadata(&p)
            .map(|m| m.len() as f64 / (1024.0 * 1024.0))
            .unwrap_or(0.0)
    }

    fn init_schema(conn: &Connection) -> Result<(), String> {
        conn.execute_batch(
            "CREATE TABLE IF NOT EXISTS Clips (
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
                color_tag TEXT NOT NULL DEFAULT '',
                ocr_text TEXT NOT NULL DEFAULT ''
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
            CREATE INDEX IF NOT EXISTS idx_clipdata_clip ON ClipData(clip_id, format_name);",
        )
        .map_err(|e| e.to_string())?;

        // Forward-compatible column checks (matches existing v1.0-v1.5 clips.db seamlessly!)
        for (col, def) in [
            ("is_ephemeral", "INTEGER NOT NULL DEFAULT 0"),
            ("expires_at_epoch", "INTEGER NOT NULL DEFAULT 0"),
            ("hotkey_mods", "INTEGER NOT NULL DEFAULT 0"),
            ("hotkey_vk", "INTEGER NOT NULL DEFAULT 0"),
            ("color_tag", "TEXT NOT NULL DEFAULT ''"),
            ("is_locked", "INTEGER NOT NULL DEFAULT 0"),
            ("burn_after_paste", "INTEGER NOT NULL DEFAULT 0"),
            ("ocr_text", "TEXT NOT NULL DEFAULT ''"),
        ] {
            Self::ensure_column(conn, "Clips", col, def);
        }
        let _ = conn.execute_batch(
            "DELETE FROM ClipsFts WHERE rowid NOT IN (SELECT id FROM Clips);
             PRAGMA user_version = 5;",
        );
        Ok(())
    }

    fn ensure_column(conn: &Connection, table: &str, col: &str, def: &str) {
        let mut exists = false;
        if let Ok(mut stmt) = conn.prepare(&format!("PRAGMA table_info({});", table)) {
            if let Ok(rows) = stmt.query_map([], |r| r.get::<_, String>(1)) {
                for name in rows.flatten() {
                    if name.eq_ignore_ascii_case(col) {
                        exists = true;
                        break;
                    }
                }
            }
        }
        if !exists {
            let _ = conn.execute(&format!("ALTER TABLE {} ADD COLUMN {} {};", table, col, def), []);
        }
    }

    fn upsert_fts(conn: &Connection, id: i64, title: &str, body: &str, quick_paste: &str, source_app: &str) {
        let _ = conn.execute("DELETE FROM ClipsFts WHERE rowid = ?1;", params![id]);
        let capped_body: String = body.chars().take(16384).collect();
        let _ = conn.execute(
            "INSERT INTO ClipsFts(rowid, title, body, quick_paste, source_app) VALUES (?1, ?2, ?3, ?4, ?5);",
            params![id, title, capped_body, quick_paste, source_app],
        );
    }

    pub fn load_all_metadata(&self) -> Vec<ClipMeta> {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else {
            return Vec::new();
        };
        let mut out = Vec::new();
        let now = now_epoch();
        let sql = "SELECT id, created_epoch, last_pasted_epoch, parent_id, is_group, is_pinned,
                          is_locked, burn_after_paste, crc, clip_order, sticky_order, total_bytes,
                          image_width, image_height, title, quick_paste, formats_summary, source_app,
                          is_ephemeral, expires_at_epoch, hotkey_mods, hotkey_vk, color_tag, ocr_text
                   FROM Clips
                   WHERE is_ephemeral = 0 OR expires_at_epoch = 0 OR expires_at_epoch > ?1
                   ORDER BY is_group DESC, is_pinned DESC, sticky_order DESC, clip_order DESC;";
        let Ok(mut stmt) = conn.prepare(sql) else {
            return out;
        };
        let Ok(rows) = stmt.query_map(params![now], |r| {
            let is_group = r.get::<_, i64>(4)? != 0;
            let title: String = r.get(14)?;
            let quick_paste: String = r.get(15)?;
            let formats_summary: String = r.get(16)?;
            let source_app: String = r.get(17)?;
            let color_tag: String = r.get(22)?;
            let ocr_text: String = r.get(23)?;
            let (kind, rgb) = classify_clip(&title, &formats_summary, is_group);
            let search_lower = format!("{} {} {} {}", title, quick_paste, source_app, ocr_text).to_lowercase();
            Ok(ClipMeta {
                id: r.get(0)?,
                created_epoch: r.get(1)?,
                last_pasted_epoch: r.get(2)?,
                parent_id: r.get(3)?,
                is_group,
                is_pinned: r.get::<_, i64>(5)? != 0,
                is_locked: r.get::<_, i64>(6)? != 0,
                burn_after_paste: r.get::<_, i64>(7)? != 0,
                crc: r.get::<_, i64>(8)? as u32,
                clip_order: r.get(9)?,
                sticky_order: r.get(10)?,
                total_bytes: r.get(11)?,
                image_width: r.get(12)?,
                image_height: r.get(13)?,
                kind,
                title,
                quick_paste_text: quick_paste,
                formats_summary,
                source_app,
                search_lower,
                match_snippet: String::new(),
                has_color: rgb.is_some(),
                color_r: rgb.map(|c| c.0).unwrap_or(0),
                color_g: rgb.map(|c| c.1).unwrap_or(0),
                color_b: rgb.map(|c| c.2).unwrap_or(0),
                color_a: 255,
                is_ephemeral: r.get::<_, i64>(18)? != 0,
                expires_at_epoch: r.get(19)?,
                hotkey_mods: r.get::<_, i64>(20)? as u32,
                hotkey_vk: r.get::<_, i64>(21)? as u32,
                color_tag,
                ocr_text,
            })
        }) else {
            return out;
        };
        for m in rows.flatten() {
            out.push(m);
        }
        out
    }

    pub fn insert_clip(
        &self,
        title: &str,
        full_text: &str,
        source_app: &str,
        crc: u32,
        formats: &[ClipFormatBlob],
        img_w: i32,
        img_h: i32,
        deduplicate: bool,
        is_ephemeral: bool,
        expires_at: i64,
        parent_id: i64,
    ) -> i64 {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else {
            return -1;
        };
        let now = now_epoch();

        if deduplicate && crc != 0 {
            let existing: Option<i64> = conn
                .query_row(
                    "SELECT id FROM Clips WHERE crc = ?1 AND is_group = 0 LIMIT 1;",
                    params![crc as i64],
                    |r| r.get(0),
                )
                .optional()
                .ok()
                .flatten();
            if let Some(eid) = existing {
                let _ = conn.execute(
                    "UPDATE Clips SET clip_order = ?1, created_epoch = ?2, source_app = CASE WHEN ?3 != '' THEN ?3 ELSE source_app END WHERE id = ?4;",
                    params![now as f64, now, source_app, eid],
                );
                return eid;
            }
        }

        let total_bytes: i64 = formats.iter().map(|f| f.data.len() as i64).sum();
        let summary = formats
            .iter()
            .map(|f| f.format_name.as_str())
            .collect::<Vec<_>>()
            .join(", ");

        let Ok(tx) = conn.unchecked_transaction() else {
            return -1;
        };
        let tx_ok = tx.execute(
            "INSERT INTO Clips (created_epoch, parent_id, is_group, crc, clip_order, total_bytes, image_width, image_height, title, formats_summary, source_app, is_ephemeral, expires_at_epoch)
             VALUES (?1, ?2, 0, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12);",
            params![
                now,
                parent_id,
                crc as i64,
                now as f64,
                total_bytes,
                img_w,
                img_h,
                title,
                summary,
                source_app,
                if is_ephemeral { 1 } else { 0 },
                expires_at
            ],
        );
        if tx_ok.is_err() {
            return -1;
        }
        let id = tx.last_insert_rowid();
        for f in formats {
            if tx
                .execute(
                    "INSERT INTO ClipData (clip_id, format_name, payload) VALUES (?1, ?2, ?3);",
                    params![id, f.format_name, f.data],
                )
                .is_err()
            {
                return -1;
            }
        }
        let body = if full_text.is_empty() { title } else { full_text };
        Self::upsert_fts(&tx, id, title, body, "", source_app);
        if tx.commit().is_err() {
            return -1;
        }
        id
    }

    pub fn insert_manual_snippet(&self, title: &str, body: &str, alias: &str, color_tag: &str) -> i64 {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else {
            return -1;
        };
        let now = now_epoch();
        let utf16: Vec<u8> = body
            .encode_utf16()
            .chain(std::iter::once(0))
            .flat_map(|u| u.to_le_bytes())
            .collect();
        let crc = compute_crc32(&utf16);
        let disp = if title.trim().is_empty() {
            make_preview_title(body, 220)
        } else {
            title.trim().to_string()
        };
        let Ok(tx) = conn.unchecked_transaction() else {
            return -1;
        };
        if tx
            .execute(
                "INSERT INTO Clips (created_epoch, parent_id, is_group, is_pinned, crc, clip_order, sticky_order, total_bytes, title, quick_paste, formats_summary, source_app, color_tag)
                 VALUES (?1, -1, 0, 1, ?2, ?3, ?4, ?5, ?6, ?7, 'CF_UNICODETEXT', 'DittoFluent', ?8);",
                params![now, crc as i64, now as f64, now as f64, utf16.len() as i64, disp, alias, color_tag],
            )
            .is_err()
        {
            return -1;
        }
        let id = tx.last_insert_rowid();
        if tx
            .execute(
                "INSERT INTO ClipData (clip_id, format_name, payload) VALUES (?1, 'CF_UNICODETEXT', ?2);",
                params![id, utf16],
            )
            .is_err()
        {
            return -1;
        }
        Self::upsert_fts(&tx, id, &disp, body, alias, "DittoFluent");
        if tx.commit().is_err() {
            return -1;
        }
        id
    }

    pub fn insert_synced_text_clip(
        &self,
        title: &str,
        body: &str,
        alias: &str,
        source_app: &str,
        color_tag: &str,
        is_pinned: bool,
        crc: u32,
        created_epoch: i64,
    ) -> bool {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else {
            return false;
        };
        if crc != 0 {
            let exists: Option<i64> = conn
                .query_row(
                    "SELECT id FROM Clips WHERE crc = ?1 AND is_group = 0 LIMIT 1;",
                    params![crc as i64],
                    |r| r.get(0),
                )
                .optional()
                .ok()
                .flatten();
            if exists.is_some() {
                return false;
            }
        }
        let utf16: Vec<u8> = body
            .encode_utf16()
            .chain(std::iter::once(0))
            .flat_map(|u| u.to_le_bytes())
            .collect();
        let Ok(tx) = conn.unchecked_transaction() else {
            return false;
        };
        if tx
            .execute(
                "INSERT INTO Clips (created_epoch, parent_id, is_group, is_pinned, crc, clip_order, sticky_order, total_bytes, title, quick_paste, formats_summary, source_app, color_tag)
                 VALUES (?1, -1, 0, ?2, ?3, ?4, ?5, ?6, ?7, ?8, 'CF_UNICODETEXT', ?9, ?10);",
                params![
                    created_epoch,
                    if is_pinned { 1 } else { 0 },
                    crc as i64,
                    created_epoch as f64,
                    if is_pinned { created_epoch as f64 } else { 0.0 },
                    utf16.len() as i64,
                    title,
                    alias,
                    source_app,
                    color_tag
                ],
            )
            .is_err()
        {
            return false;
        }
        let id = tx.last_insert_rowid();
        if tx
            .execute(
                "INSERT INTO ClipData (clip_id, format_name, payload) VALUES (?1, 'CF_UNICODETEXT', ?2);",
                params![id, utf16],
            )
            .is_err()
        {
            return false;
        }
        Self::upsert_fts(&tx, id, title, body, alias, source_app);
        tx.commit().is_ok()
    }

    pub fn get_clip_formats(&self, clip_id: i64) -> Vec<ClipFormatBlob> {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else {
            return Vec::new();
        };
        let Ok(mut stmt) = conn.prepare("SELECT format_name, payload FROM ClipData WHERE clip_id = ?1;") else {
            return Vec::new();
        };
        stmt.query_map(params![clip_id], |r| {
            Ok(ClipFormatBlob {
                format_name: r.get(0)?,
                data: r.get(1)?,
            })
        })
        .ok()
        .map(|rows| rows.flatten().collect())
        .unwrap_or_default()
    }

    pub fn get_clip_plain_text(&self, clip_id: i64) -> String {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else {
            return String::new();
        };
        // Prefer CF_UNICODETEXT (UTF-16LE), fallback to CF_TEXT, fallback to title
        if let Ok(Some(blob)) = conn
            .query_row(
                "SELECT payload FROM ClipData WHERE clip_id = ?1 AND format_name = 'CF_UNICODETEXT' LIMIT 1;",
                params![clip_id],
                |r| r.get::<_, Vec<u8>>(0),
            )
            .optional()
        {
            let u16s: Vec<u16> = blob
                .as_chunks::<2>().0.iter()
                .map(|c| u16::from_le_bytes([c[0], c[1]]))
                .take_while(|&u| u != 0)
                .collect();
            return String::from_utf16_lossy(&u16s);
        }
        if let Ok(Some(blob)) = conn
            .query_row(
                "SELECT payload FROM ClipData WHERE clip_id = ?1 AND format_name = 'CF_TEXT' LIMIT 1;",
                params![clip_id],
                |r| r.get::<_, Vec<u8>>(0),
            )
            .optional()
        {
            let end = blob.iter().position(|&b| b == 0).unwrap_or(blob.len());
            return String::from_utf8_lossy(&blob[..end]).into_owned();
        }
        conn.query_row("SELECT title FROM Clips WHERE id = ?1;", params![clip_id], |r| r.get::<_, String>(0))
            .unwrap_or_default()
    }

    pub fn get_clip_primary_image(&self, clip_id: i64) -> Option<(Vec<u8>, bool)> {
        let guard = self.conn.lock().unwrap();
        let conn = guard.as_ref()?;
        if let Ok(Some(png)) = conn
            .query_row(
                "SELECT payload FROM ClipData WHERE clip_id = ?1 AND format_name = 'PNG' LIMIT 1;",
                params![clip_id],
                |r| r.get::<_, Vec<u8>>(0),
            )
            .optional()
        {
            return Some((png, false));
        }
        if let Ok(Some(dib)) = conn
            .query_row(
                "SELECT payload FROM ClipData WHERE clip_id = ?1 AND format_name = 'CF_DIB' LIMIT 1;",
                params![clip_id],
                |r| r.get::<_, Vec<u8>>(0),
            )
            .optional()
        {
            return Some((dib, true));
        }
        None
    }

    pub fn update_clip_image_png(&self, clip_id: i64, png: &[u8], w: i32, h: i32) -> bool {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else {
            return false;
        };
        let crc = compute_crc32(png);
        let title = format!("Image {} × {}", w, h);
        let Ok(tx) = conn.unchecked_transaction() else {
            return false;
        };
        if tx
            .execute(
                "DELETE FROM ClipData WHERE clip_id = ?1 AND format_name IN ('PNG', 'CF_DIB');",
                params![clip_id],
            )
            .is_err()
            || tx
                .execute(
                    "INSERT INTO ClipData (clip_id, format_name, payload) VALUES (?1, 'PNG', ?2);",
                    params![clip_id, png],
                )
                .is_err()
            || tx
                .execute(
                    "UPDATE Clips SET title = ?1, image_width = ?2, image_height = ?3, total_bytes = ?4, crc = ?5, formats_summary = 'PNG' WHERE id = ?6;",
                    params![title, w, h, png.len() as i64, crc as i64, clip_id],
                )
                .is_err()
        {
            return false;
        }
        tx.commit().is_ok()
    }

    pub fn set_clip_ocr_text(&self, clip_id: i64, ocr_text: &str) -> bool {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else {
            return false;
        };
        if conn
            .execute("UPDATE Clips SET ocr_text = ?1 WHERE id = ?2;", params![ocr_text, clip_id])
            .is_err()
        {
            return false;
        }
        if let Ok((title, qp, app)) = conn.query_row(
            "SELECT title, quick_paste, source_app FROM Clips WHERE id = ?1;",
            params![clip_id],
            |r| Ok((r.get::<_, String>(0)?, r.get::<_, String>(1)?, r.get::<_, String>(2)?)),
        ) {
            // Combine existing text body (if any) with OCR text so FTS never clobbers plain text
            let existing_text: String = conn
                .query_row(
                    "SELECT payload FROM ClipData WHERE clip_id = ?1 AND format_name = 'CF_UNICODETEXT' LIMIT 1;",
                    params![clip_id],
                    |r| r.get::<_, Vec<u8>>(0),
                )
                .ok()
                .map(|b| {
                    let u16s: Vec<u16> = b
                        .as_chunks::<2>().0.iter()
                        .map(|c| u16::from_le_bytes([c[0], c[1]]))
                        .take_while(|&u| u != 0)
                        .collect();
                    String::from_utf16_lossy(&u16s)
                })
                .unwrap_or_default();
            let combined = if existing_text.is_empty() {
                ocr_text.to_string()
            } else if ocr_text.is_empty() {
                existing_text
            } else {
                format!("{}\n{}", existing_text, ocr_text)
            };
            Self::upsert_fts(conn, clip_id, &title, &combined, &qp, &app);
        }
        true
    }

    pub fn search_full_text_fts(&self, query: &str, limit: usize) -> Vec<(i64, String)> {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else {
            return Vec::new();
        };
        // Split on non-alphanumeric separators so "foo-bar" or "a.b" match unicode61 tokens
        let tokens: Vec<String> = query
            .split(|c: char| !(c.is_alphanumeric() || c == '_'))
            .filter(|tok| !tok.is_empty())
            .map(|tok| format!("\"{}\"*", tok))
            .collect();
        if tokens.is_empty() {
            return Vec::new();
        }
        let fts_q = tokens.join(" ");
        let Ok(mut stmt) = conn.prepare(
            "SELECT rowid, snippet(ClipsFts, 1, '', '', '…', 14) FROM ClipsFts WHERE ClipsFts MATCH ?1 ORDER BY bm25(ClipsFts) LIMIT ?2;",
        ) else {
            return Vec::new();
        };
        stmt.query_map(params![fts_q, limit as i64], |r| {
            Ok((r.get::<_, i64>(0)?, r.get::<_, String>(1).unwrap_or_default()))
        })
        .ok()
        .map(|rows| rows.flatten().collect())
        .unwrap_or_default()
    }

    pub fn touch_last_pasted(&self, clip_id: i64) {
        let guard = self.conn.lock().unwrap();
        if let Some(conn) = guard.as_ref() {
            let now = now_epoch();
            let _ = conn.execute(
                "UPDATE Clips SET last_pasted_epoch = ?1 WHERE id = ?2;",
                params![now, clip_id],
            );
        }
    }

    pub fn toggle_pin(&self, clip_id: i64) -> bool {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return false; };
        let cur: i64 = conn
            .query_row("SELECT is_pinned FROM Clips WHERE id = ?1;", params![clip_id], |r| r.get(0))
            .unwrap_or(0);
        let next = if cur == 0 { 1 } else { 0 };
        let sticky = if next == 1 { now_epoch() as f64 } else { 0.0 };
        conn.execute(
            "UPDATE Clips SET is_pinned = ?1, sticky_order = ?2 WHERE id = ?3;",
            params![next, sticky, clip_id],
        )
        .is_ok()
    }

    pub fn toggle_lock(&self, clip_id: i64) -> bool {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return false; };
        conn.execute(
            "UPDATE Clips SET is_locked = CASE WHEN is_locked = 0 THEN 1 ELSE 0 END WHERE id = ?1;",
            params![clip_id],
        )
        .is_ok()
    }

    pub fn toggle_burn_after_paste(&self, clip_id: i64) -> bool {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return false; };
        conn.execute(
            "UPDATE Clips SET burn_after_paste = CASE WHEN burn_after_paste = 0 THEN 1 ELSE 0 END WHERE id = ?1;",
            params![clip_id],
        )
        .is_ok()
    }

    pub fn set_clip_color_tag(&self, clip_id: i64, tag: &str) -> bool {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return false; };
        conn.execute("UPDATE Clips SET color_tag = ?1 WHERE id = ?2;", params![tag, clip_id])
            .is_ok()
    }

    pub fn set_clip_hotkey(&self, clip_id: i64, mods: u32, vk: u32) -> bool {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return false; };
        conn.execute(
            "UPDATE Clips SET hotkey_mods = ?1, hotkey_vk = ?2 WHERE id = ?3;",
            params![mods as i64, vk as i64, clip_id],
        )
        .is_ok()
    }

    pub fn update_clip_text(&self, clip_id: i64, title: &str, full_text: &str, alias: &str) -> bool {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return false; };
        let utf16: Vec<u8> = full_text
            .encode_utf16()
            .chain(std::iter::once(0))
            .flat_map(|u| u.to_le_bytes())
            .collect();
        let crc = compute_crc32(&utf16);
        let disp = if title.trim().is_empty() {
            make_preview_title(full_text, 220)
        } else {
            title.trim().to_string()
        };
        let (existing_app, existing_ocr): (String, String) = conn
            .query_row(
                "SELECT source_app, ocr_text FROM Clips WHERE id = ?1;",
                params![clip_id],
                |r| Ok((r.get(0)?, r.get(1)?)),
            )
            .unwrap_or_default();
        let Ok(tx) = conn.unchecked_transaction() else {
            return false;
        };
        if tx
            .execute(
                "DELETE FROM ClipData WHERE clip_id = ?1 AND format_name IN ('CF_UNICODETEXT', 'CF_TEXT');",
                params![clip_id],
            )
            .is_err()
            || tx
                .execute(
                    "INSERT INTO ClipData (clip_id, format_name, payload) VALUES (?1, 'CF_UNICODETEXT', ?2);",
                    params![clip_id, utf16],
                )
                .is_err()
            || tx
                .execute(
                    "UPDATE Clips SET title = ?1, quick_paste = ?2, crc = ?3, total_bytes = ?4 WHERE id = ?5;",
                    params![disp, alias, crc as i64, utf16.len() as i64, clip_id],
                )
                .is_err()
        {
            return false;
        }
        let combined = if existing_ocr.is_empty() {
            full_text.to_string()
        } else {
            format!("{}\n{}", full_text, existing_ocr)
        };
        Self::upsert_fts(&tx, clip_id, &disp, &combined, alias, &existing_app);
        tx.commit().is_ok()
    }

    pub fn delete_clip(&self, clip_id: i64, respect_lock: bool) -> bool {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return false; };
        if respect_lock {
            let locked: i64 = conn
                .query_row("SELECT is_locked FROM Clips WHERE id = ?1;", params![clip_id], |r| r.get(0))
                .unwrap_or(0);
            if locked != 0 {
                return false;
            }
        }
        let Ok(tx) = conn.unchecked_transaction() else {
            return false;
        };
        let _ = tx.execute("DELETE FROM ClipsFts WHERE rowid = ?1;", params![clip_id]);
        let _ = tx.execute("DELETE FROM ClipEmbeddings WHERE clip_id = ?1;", params![clip_id]);
        let deleted = tx
            .execute("DELETE FROM Clips WHERE id = ?1;", params![clip_id])
            .map(|n| n > 0)
            .unwrap_or(false);
        if !deleted {
            return false;
        }
        tx.commit().is_ok()
    }

    pub fn restore_deleted_clip(&self, backup: &DeletedClipBackup) -> i64 {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else {
            return -1;
        };
        let m = &backup.meta;
        let full = backup
            .formats
            .iter()
            .find(|f| f.format_name == "CF_UNICODETEXT")
            .map(|f| {
                let u16s: Vec<u16> = f
                    .data
                    .as_chunks::<2>().0.iter()
                    .map(|c| u16::from_le_bytes([c[0], c[1]]))
                    .take_while(|&u| u != 0)
                    .collect();
                String::from_utf16_lossy(&u16s)
            })
            .unwrap_or_else(|| m.title.clone());
        let total_bytes: i64 = backup.formats.iter().map(|f| f.data.len() as i64).sum();
        let Ok(tx) = conn.unchecked_transaction() else {
            return -1;
        };
        let ins_ok = tx.execute(
            "INSERT INTO Clips (created_epoch, last_pasted_epoch, parent_id, is_group, is_pinned, is_locked, burn_after_paste, crc, clip_order, sticky_order, total_bytes, image_width, image_height, title, quick_paste, formats_summary, source_app, is_ephemeral, expires_at_epoch, hotkey_mods, hotkey_vk, color_tag, ocr_text)
             VALUES (?1, ?2, ?3, 0, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13, ?14, ?15, ?16, ?17, ?18, ?19, ?20, ?21, ?22);",
            params![
                m.created_epoch,
                m.last_pasted_epoch,
                m.parent_id,
                if m.is_pinned { 1 } else { 0 },
                if m.is_locked { 1 } else { 0 },
                if m.burn_after_paste { 1 } else { 0 },
                m.crc as i64,
                m.clip_order,
                m.sticky_order,
                total_bytes,
                m.image_width,
                m.image_height,
                m.title,
                m.quick_paste_text,
                m.formats_summary,
                m.source_app,
                if m.is_ephemeral { 1 } else { 0 },
                m.expires_at_epoch,
                m.hotkey_mods as i64,
                m.hotkey_vk as i64,
                m.color_tag,
                m.ocr_text,
            ],
        );
        if ins_ok.is_err() {
            return -1;
        }
        let id = tx.last_insert_rowid();
        for f in &backup.formats {
            if tx
                .execute(
                    "INSERT INTO ClipData (clip_id, format_name, payload) VALUES (?1, ?2, ?3);",
                    params![id, f.format_name, f.data],
                )
                .is_err()
            {
                return -1;
            }
        }
        let body = if m.ocr_text.is_empty() {
            full
        } else {
            format!("{}\n{}", full, m.ocr_text)
        };
        Self::upsert_fts(&tx, id, &m.title, &body, &m.quick_paste_text, &m.source_app);
        if tx.commit().is_err() {
            return -1;
        }
        id
    }

    pub fn create_group(&self, name: &str, parent_id: i64) -> i64 {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return -1; };
        let now = now_epoch();
        if conn
            .execute(
                "INSERT INTO Clips (created_epoch, parent_id, is_group, clip_order, title) VALUES (?1, ?2, 1, ?3, ?4);",
                params![now, parent_id, now as f64, name.trim()],
            )
            .is_err()
        {
            return -1;
        }
        conn.last_insert_rowid()
    }

    pub fn find_or_create_group_by_name(&self, name: &str) -> i64 {
        let trimmed = name.trim();
        if trimmed.is_empty() {
            return -1;
        }
        {
            let guard = self.conn.lock().unwrap();
            if let Some(conn) = guard.as_ref() {
                if let Ok(Some(id)) = conn
                    .query_row(
                        "SELECT id FROM Clips WHERE is_group = 1 AND lower(title) = lower(?1) LIMIT 1;",
                        params![trimmed],
                        |r| r.get::<_, i64>(0),
                    )
                    .optional()
                {
                    return id;
                }
            }
        }
        self.create_group(trimmed, -1)
    }

    pub fn move_clip_to_group(&self, clip_id: i64, group_id: i64) -> bool {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return false; };
        conn.execute("UPDATE Clips SET parent_id = ?1 WHERE id = ?2;", params![group_id, clip_id])
            .is_ok()
    }

    pub fn reorder_pinned_clip(&self, dragged_id: i64, target_id: i64) -> bool {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return false; };
        let target_order: f64 = conn
            .query_row("SELECT sticky_order FROM Clips WHERE id = ?1;", params![target_id], |r| r.get(0))
            .unwrap_or(0.0);
        conn.execute(
            "UPDATE Clips SET sticky_order = ?1 WHERE id = ?2;",
            params![target_order + 1.0, dragged_id],
        )
        .is_ok()
    }

    pub fn get_largest_clips(&self, limit: usize) -> Vec<LargestClipInfo> {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return Vec::new(); };
        let Ok(mut stmt) = conn.prepare(
            "SELECT id, title, formats_summary, total_bytes, is_pinned FROM Clips WHERE is_group = 0 ORDER BY total_bytes DESC LIMIT ?1;",
        ) else {
            return Vec::new();
        };
        stmt.query_map(params![limit as i64], |r| {
            Ok(LargestClipInfo {
                id: r.get(0)?,
                title: r.get(1)?,
                formats: r.get(2)?,
                bytes: r.get(3)?,
                is_pinned: r.get::<_, i64>(4)? != 0,
            })
        })
        .ok()
        .map(|rows| rows.flatten().collect())
        .unwrap_or_default()
    }

    pub fn enforce_limits(&self, max_clips: i32, expire_days: i32) -> usize {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return 0; };
        let now = now_epoch();
        let mut removed = 0usize;

        // 1. Purge expired ephemeral secrets immediately
        removed += conn
            .execute(
                "DELETE FROM Clips WHERE is_ephemeral = 1 AND expires_at_epoch > 0 AND expires_at_epoch <= ?1;",
                params![now],
            )
            .unwrap_or(0);

        // 2. Purge clips older than expire_days (never pinned or locked)
        if expire_days > 0 {
            let cutoff = now - (expire_days as i64) * 86_400;
            removed += conn
                .execute(
                    "DELETE FROM Clips WHERE is_group = 0 AND is_pinned = 0 AND is_locked = 0 AND created_epoch < ?1;",
                    params![cutoff],
                )
                .unwrap_or(0);
        }

        // 3. Enforce max_clips cap (never pinned or locked)
        if max_clips > 0 {
            removed += conn
                .execute(
                    "DELETE FROM Clips WHERE id IN (
                        SELECT id FROM Clips WHERE is_group = 0 AND is_pinned = 0 AND is_locked = 0
                        ORDER BY clip_order DESC LIMIT -1 OFFSET ?1
                     );",
                    params![max_clips],
                )
                .unwrap_or(0);
        }
        // Always purge orphaned FTS entries (including expired ephemeral secrets!)
        if removed > 0 {
            let _ = conn.execute("DELETE FROM ClipsFts WHERE rowid NOT IN (SELECT id FROM Clips);", []);
            let _ = conn.execute("DELETE FROM ClipEmbeddings WHERE clip_id NOT IN (SELECT id FROM Clips);", []);
        }
        removed
    }

    pub fn purge_non_pinned(&self) -> usize {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return 0; };
        let n = conn
            .execute("DELETE FROM Clips WHERE is_group = 0 AND is_pinned = 0 AND is_locked = 0;", [])
            .unwrap_or(0);
        let _ = conn.execute("DELETE FROM ClipsFts WHERE rowid NOT IN (SELECT id FROM Clips);", []);
        n
    }

    pub fn vacuum(&self) -> bool {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return false; };
        conn.execute_batch("PRAGMA optimize; VACUUM;").is_ok()
    }

    // Embeddings persistence (ClipEmbeddings table)
    pub fn upsert_clip_embedding(&self, clip_id: i64, model_id: &str, vec: &[f32]) -> bool {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return false; };
        let mut bytes = Vec::with_capacity(vec.len() * 4);
        for &f in vec {
            bytes.extend_from_slice(&f.to_le_bytes());
        }
        conn.execute(
            "INSERT OR REPLACE INTO ClipEmbeddings (clip_id, model_id, dim, vector) VALUES (?1, ?2, ?3, ?4);",
            params![clip_id, model_id, vec.len() as i64, bytes],
        )
        .is_ok()
    }

    pub fn load_all_embeddings(&self, model_id: &str) -> Vec<(i64, Vec<f32>)> {
        let guard = self.conn.lock().unwrap();
        let Some(conn) = guard.as_ref() else { return Vec::new(); };
        let Ok(mut stmt) = conn.prepare("SELECT clip_id, vector FROM ClipEmbeddings WHERE model_id = ?1;") else {
            return Vec::new();
        };
        stmt.query_map(params![model_id], |r| {
            let id: i64 = r.get(0)?;
            let raw: Vec<u8> = r.get(1)?;
            let vec: Vec<f32> = raw
                .as_chunks::<4>().0.iter()
                .map(|c| f32::from_le_bytes([c[0], c[1], c[2], c[3]]))
                .collect();
            Ok((id, vec))
        })
        .ok()
        .map(|rows| rows.flatten().collect())
        .unwrap_or_default()
    }

    pub fn clear_all_embeddings(&self) {
        let guard = self.conn.lock().unwrap();
        if let Some(conn) = guard.as_ref() {
            let _ = conn.execute("DELETE FROM ClipEmbeddings;", []);
        }
    }

    // 3-Day Rolling Crash-Safe Online Backups (VACUUM INTO tmp -> atomic replace)
    pub fn create_rolling_backup(&self, backups_dir: &Path) -> Result<PathBuf, String> {
        fs::create_dir_all(backups_dir).map_err(|e| e.to_string())?;
        let (y, m, d, _, _, _) = crate::transforms::epoch_to_utc_ymd_hms(now_epoch());
        let dst = backups_dir.join(format!("clips_backup_{:04}-{:02}-{:02}.db", y, m, d));
        let tmp = backups_dir.join(format!("clips_backup_{:04}-{:02}-{:02}.db.tmp", y, m, d));
        let _ = fs::remove_file(&tmp);
        {
            let guard = self.conn.lock().unwrap();
            let conn = guard.as_ref().ok_or("Database not open")?;
            let escaped = tmp.to_string_lossy().replace('\'', "''");
            conn.execute_batch(&format!("VACUUM INTO '{}';", escaped))
                .map_err(|e| {
                    let _ = fs::remove_file(&tmp);
                    e.to_string()
                })?;
        }
        let wtmp = crate::settings::to_wide_null(&tmp.to_string_lossy());
        let wdst = crate::settings::to_wide_null(&dst.to_string_lossy());
        let moved = unsafe {
            windows::Win32::Storage::FileSystem::MoveFileExW(
                windows::core::PCWSTR(wtmp.as_ptr()),
                windows::core::PCWSTR(wdst.as_ptr()),
                windows::Win32::Storage::FileSystem::MOVEFILE_REPLACE_EXISTING
                    | windows::Win32::Storage::FileSystem::MOVEFILE_WRITE_THROUGH,
            )
        };
        if moved.is_err() {
            let _ = fs::remove_file(&tmp);
            return Err("Failed to atomically replace daily backup snapshot.".into());
        }
        // Keep only the 3 newest daily snapshots
        let mut files: Vec<PathBuf> = fs::read_dir(backups_dir)
            .ok()
            .into_iter()
            .flatten()
            .flatten()
            .map(|e| e.path())
            .filter(|p| p.extension().and_then(|s| s.to_str()) == Some("db"))
            .collect();
        files.sort();
        while files.len() > 3 {
            let oldest = files.remove(0);
            let _ = fs::remove_file(oldest);
        }
        Ok(dst)
    }

    pub fn restore_from_backup_db(&self, backup_path: &Path) -> Result<(), String> {
        if !backup_path.exists() {
            return Err("Backup file does not exist.".into());
        }
        // Validate backup integrity read-only BEFORE closing live DB
        let chk_conn = Connection::open_with_flags(
            backup_path,
            rusqlite::OpenFlags::SQLITE_OPEN_READ_ONLY,
        )
        .map_err(|e| format!("Invalid backup DB: {}", e))?;
        let ok: String = chk_conn
            .query_row("PRAGMA quick_check;", [], |r| r.get(0))
            .map_err(|e| format!("Backup integrity check failed: {}", e))?;
        drop(chk_conn);
        if !ok.eq_ignore_ascii_case("ok") {
            return Err(format!("Backup integrity check failed: {}", ok));
        }

        let target = self.path.lock().unwrap().clone();
        let stage = target.with_extension("db.restore_tmp");
        fs::copy(backup_path, &stage).map_err(|e| e.to_string())?;
        let prev = target.with_extension("db.prev_tmp");
        self.close();
        let _ = fs::remove_file(&prev);
        let moved_prev = target.exists() && fs::rename(&target, &prev).is_ok();
        if let Err(e) = fs::rename(&stage, &target) {
            if moved_prev {
                let _ = fs::rename(&prev, &target);
            }
            let _ = fs::remove_file(&stage);
            let _ = self.open(&target);
            return Err(format!("Failed to swap restored DB: {}", e));
        }
        let _ = fs::remove_file(target.with_extension("db-wal"));
        let _ = fs::remove_file(target.with_extension("db-shm"));
        match self.open(&target) {
            Ok(()) => {
                let _ = fs::remove_file(&prev);
                Ok(())
            }
            Err(e) => {
                if moved_prev {
                    let _ = fs::remove_file(&target);
                    let _ = fs::rename(&prev, &target);
                    let _ = self.open(&target);
                }
                Err(e)
            }
        }
    }

    // Classic Ditto.db Importer (read-only)
    pub fn import_classic_ditto(&self, ditto_db_path: &Path) -> ImportStats {
        let mut stats = ImportStats::default();
        if !ditto_db_path.exists() {
            stats.error_message = "Classic Ditto database not found.".into();
            return stats;
        }
        let Ok(src) = Connection::open_with_flags(
            ditto_db_path,
            rusqlite::OpenFlags::SQLITE_OPEN_READ_ONLY,
        ) else {
            stats.error_message = "Could not open Classic Ditto database.".into();
            return stats;
        };
        let Ok(mut stmt) = src.prepare("SELECT lID, mText, lDate, CRC, bIsGroup, QuickPasteText FROM Main ORDER BY lDate DESC LIMIT 5000;") else {
            stats.error_message = "Unrecognized Classic Ditto schema.".into();
            return stats;
        };
        let rows = stmt.query_map([], |r| {
            Ok((
                r.get::<_, i64>(0)?,
                r.get::<_, String>(1).unwrap_or_default(),
                r.get::<_, i64>(2).unwrap_or(0),
                r.get::<_, i64>(3).unwrap_or(0) as u32,
                r.get::<_, i64>(4).unwrap_or(0) != 0,
                r.get::<_, String>(5).unwrap_or_default(),
            ))
        });
        match rows {
            Ok(iter) => {
                for row_res in iter {
                    match row_res {
                        Ok((_lid, text, epoch, crc, is_grp, qp)) => {
                            if is_grp {
                                self.find_or_create_group_by_name(&text);
                                stats.groups_imported += 1;
                            } else if !text.is_empty() {
                                let title = make_preview_title(&text, 220);
                                if self.insert_synced_text_clip(
                                    &title,
                                    &text,
                                    &qp,
                                    "Classic Ditto",
                                    "",
                                    false,
                                    crc,
                                    epoch,
                                ) {
                                    stats.clips_imported += 1;
                                } else {
                                    stats.skipped_duplicates += 1;
                                }
                            }
                        }
                        Err(e) => {
                            stats.error_message = format!("Row read error: {}", e);
                            break;
                        }
                    }
                }
            }
            Err(e) => {
                stats.error_message = format!("Query failed: {}", e);
            }
        }
        stats
    }

    // Portable (.dfjson) & DPAPI-Encrypted (.dfbak) Backup Export / Import
    pub fn export_portable_backup(&self, file_path: &Path, encrypt_dpapi: bool) -> Result<usize, String> {
        #[derive(Serialize)]
        struct BackupEntry {
            title: String,
            plain_text: String,
            quick_paste: String,
            source_app: String,
            color_tag: String,
            is_pinned: bool,
            crc: u32,
            created_epoch: i64,
        }
        let metas = self.load_all_metadata();
        let mut entries = Vec::new();
        for m in metas {
            if m.is_group
                || m.is_ephemeral
                || m.kind == ClipKind::Image
                || m.kind == ClipKind::Files
            {
                continue;
            }
            let text = self.get_clip_plain_text(m.id);
            if text.is_empty() {
                continue;
            }
            entries.push(BackupEntry {
                title: m.title,
                plain_text: text,
                quick_paste: m.quick_paste_text,
                source_app: m.source_app,
                color_tag: m.color_tag,
                is_pinned: m.is_pinned,
                crc: m.crc,
                created_epoch: m.created_epoch,
            });
        }
        let count = entries.len();
        let json = serde_json::to_vec_pretty(&entries).map_err(|e| e.to_string())?;
        let payload = if encrypt_dpapi {
            let mut out = b"DFDP".to_vec();
            let enc = dpapi_protect_bytes(&json).ok_or("DPAPI encryption failed")?;
            out.extend_from_slice(&enc);
            out
        } else {
            json
        };
        crate::settings::atomic_write_file(file_path, &payload).map_err(|e| e.to_string())?;
        Ok(count)
    }

    pub fn import_portable_backup(&self, file_path: &Path) -> Result<(usize, usize), String> {
        #[derive(Deserialize)]
        struct BackupEntry {
            title: String,
            plain_text: String,
            #[serde(default)]
            quick_paste: String,
            #[serde(default)]
            source_app: String,
            #[serde(default)]
            color_tag: String,
            #[serde(default)]
            is_pinned: bool,
            #[serde(default)]
            crc: u32,
            #[serde(default)]
            created_epoch: i64,
        }
        let raw = fs::read(file_path).map_err(|e| e.to_string())?;
        let json = if raw.starts_with(b"DFDP") {
            dpapi_unprotect_bytes(&raw[4..]).ok_or("DPAPI decryption failed")?
        } else {
            raw
        };
        let entries: Vec<BackupEntry> = serde_json::from_slice(&json).map_err(|e| e.to_string())?;
        let (mut imported, mut skipped) = (0usize, 0usize);
        for e in entries {
            let crc = if e.crc != 0 {
                e.crc
            } else {
                let utf16: Vec<u8> = e
                    .plain_text
                    .encode_utf16()
                    .chain(std::iter::once(0))
                    .flat_map(|u| u.to_le_bytes())
                    .collect();
                compute_crc32(&utf16)
            };
            if self.insert_synced_text_clip(
                &e.title,
                &e.plain_text,
                &e.quick_paste,
                &e.source_app,
                &e.color_tag,
                e.is_pinned,
                crc,
                e.created_epoch,
            ) {
                imported += 1;
            } else {
                skipped += 1;
            }
        }
        Ok((imported, skipped))
    }
}
