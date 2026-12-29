use crate::transforms::epoch_to_utc_ymd_hms;
use base64::Engine;
use qrcode::QrCode;
use std::collections::HashSet;

#[derive(Debug, Clone)]
pub struct SmartDecodeResult {
    pub badge_label: String,
    pub summary: String,
    pub decoded_body: String,
    pub copy_payload: String,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DiffLineKind {
    Same,
    Removed,
    Added,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct DiffLine {
    pub kind: DiffLineKind,
    pub text: String,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum FormattedBlockKind {
    Heading1,
    Heading2,
    Bullet,
    Code,
    Quote,
    Paragraph,
}

#[derive(Debug, Clone)]
pub struct FormattedBlock {
    pub kind: FormattedBlockKind,
    pub text: String,
}

#[derive(Debug, Clone)]
pub struct SymbolEntry {
    pub symbol: &'static str,
    pub name: &'static str,
    pub category: &'static str,
}

pub fn try_smart_decode(input: &str) -> Option<SmartDecodeResult> {
    let t = input.trim();
    if t.is_empty() || t.len() > 64 * 1024 {
        return None;
    }

    // 1. JWT Decoder (3 base64url segments starting with eyJ)
    if !t.contains(char::is_whitespace) && t.starts_with("eyJ") {
        let parts: Vec<&str> = t.split('.').collect();
        if parts.len() == 3 && !parts[0].is_empty() && !parts[1].is_empty() {
            if let (Some(hdr), Some(pay)) = (decode_b64url_json(parts[0]), decode_b64url_json(parts[1])) {
                let mut summary = String::from("Valid JWT token");
                if let Some(exp) = pay.get("exp").and_then(|v| v.as_i64()) {
                    let (y, m, d, hh, mm, ss) = epoch_to_utc_ymd_hms(exp);
                    summary = format!("JWT · Expires {:04}-{:02}-{:02} {:02}:{:02}:{:02} UTC", y, m, d, hh, mm, ss);
                }
                let pretty_hdr = serde_json::to_string_pretty(&hdr).unwrap_or_default();
                let pretty_pay = serde_json::to_string_pretty(&pay).unwrap_or_default();
                let body = format!("Header:\n{}\n\nPayload:\n{}", pretty_hdr, pretty_pay);
                return Some(SmartDecodeResult {
                    badge_label: "JWT Decoded".into(),
                    summary,
                    decoded_body: body,
                    copy_payload: pretty_pay,
                });
            }
        }
    }

    // 2. Unix Timestamp (10-digit seconds or 13-digit milliseconds)
    if (t.len() == 10 || t.len() == 13) && t.bytes().all(|b| b.is_ascii_digit()) {
        if let Ok(raw) = t.parse::<i64>() {
            let secs = if t.len() == 13 { raw / 1000 } else { raw };
            if (946_684_800..=4_102_444_800).contains(&secs) {
                let (y, m, d, hh, mm, ss) = epoch_to_utc_ymd_hms(secs);
                let iso = format!("{:04}-{:02}-{:02}T{:02}:{:02}:{:02}Z", y, m, d, hh, mm, ss);
                return Some(SmartDecodeResult {
                    badge_label: if t.len() == 13 { "Unix ms" } else { "Unix Timestamp" }.into(),
                    summary: iso.clone(),
                    decoded_body: format!("UTC ISO-8601: {}\nEpoch seconds: {}", iso, secs),
                    copy_payload: iso,
                });
            }
        }
    }

    // 3. JSON Validator & Pretty-Printer
    if (t.starts_with('{') && (t.ends_with('}') || t.contains("\":"))) || (t.starts_with('[') && t.ends_with(']')) {
        match serde_json::from_str::<serde_json::Value>(t) {
            Ok(v) => {
                let pretty = serde_json::to_string_pretty(&v).unwrap_or_else(|_| t.to_string());
                let kind = match &v {
                    serde_json::Value::Object(m) => format!("Valid JSON object ({} keys)", m.len()),
                    serde_json::Value::Array(a) => format!("Valid JSON array ({} items)", a.len()),
                    _ => "Valid JSON".into(),
                };
                return Some(SmartDecodeResult {
                    badge_label: "JSON Valid".into(),
                    summary: kind,
                    decoded_body: pretty.clone(),
                    copy_payload: pretty,
                });
            }
            Err(e) => {
                return Some(SmartDecodeResult {
                    badge_label: "JSON Invalid".into(),
                    summary: format!("Syntax error: {}", e),
                    decoded_body: format!("JSON Parse Error:\n{}", e),
                    copy_payload: t.to_string(),
                });
            }
        }
    }

    // 4. Base64 UTF-8 Auto-Decoder
    if t.len() >= 12 && t.len() % 4 == 0 && !t.contains(char::is_whitespace)
        && t.bytes().all(|b| b.is_ascii_alphanumeric() || matches!(b, b'+' | b'/' | b'='))
    {
        if let Ok(bytes) = base64::engine::general_purpose::STANDARD.decode(t) {
            if let Ok(decoded) = String::from_utf8(bytes) {
                let printable = decoded.chars().all(|c| !c.is_control() || matches!(c, '\n' | '\r' | '\t'));
                if printable && !decoded.trim().is_empty() && decoded != t {
                    return Some(SmartDecodeResult {
                        badge_label: "Base64 Decoded".into(),
                        summary: format!("{} UTF-8 bytes decoded", decoded.len()),
                        decoded_body: decoded.clone(),
                        copy_payload: decoded,
                    });
                }
            }
        }
    }

    None
}

fn decode_b64url_json(seg: &str) -> Option<serde_json::Value> {
    let bytes = base64::engine::general_purpose::URL_SAFE_NO_PAD
        .decode(seg)
        .or_else(|_| base64::engine::general_purpose::URL_SAFE.decode(seg))
        .ok()?;
    serde_json::from_slice(&bytes).ok()
}

pub fn compute_line_diff(text_a: &str, text_b: &str) -> Vec<DiffLine> {
    let a: Vec<&str> = text_a.lines().take(400).collect();
    let b: Vec<&str> = text_b.lines().take(400).collect();
    let n = a.len();
    let m = b.len();

    // Classic LCS DP table (capped at 400x400 -> < 0.6 MB transient RAM, sub-ms)
    let mut dp = vec![vec![0u16; m + 1]; n + 1];
    for i in (0..n).rev() {
        for j in (0..m).rev() {
            dp[i][j] = if a[i] == b[j] {
                dp[i + 1][j + 1] + 1
            } else {
                dp[i + 1][j].max(dp[i][j + 1])
            };
        }
    }

    let mut out = Vec::with_capacity(n + m);
    let (mut i, mut j) = (0, 0);
    while i < n && j < m {
        if a[i] == b[j] {
            out.push(DiffLine { kind: DiffLineKind::Same, text: a[i].to_string() });
            i += 1;
            j += 1;
        } else if dp[i + 1][j] >= dp[i][j + 1] {
            out.push(DiffLine { kind: DiffLineKind::Removed, text: a[i].to_string() });
            i += 1;
        } else {
            out.push(DiffLine { kind: DiffLineKind::Added, text: b[j].to_string() });
            j += 1;
        }
    }
    while i < n {
        out.push(DiffLine { kind: DiffLineKind::Removed, text: a[i].to_string() });
        i += 1;
    }
    while j < m {
        out.push(DiffLine { kind: DiffLineKind::Added, text: b[j].to_string() });
        j += 1;
    }
    out
}

/// Pure-Rust ISO/IEC 18004 QR Code generator -> RGBA pixels + encoded PNG bytes
pub fn generate_qr_png(text: &str, module_px: u32) -> Option<(u32, u32, Vec<u8>)> {
    if text.is_empty() || text.len() > 2048 {
        return None;
    }
    let code = QrCode::new(text.as_bytes()).ok()?;
    let width = code.width() as u32;
    let quiet = 4u32;
    let total_modules = width + quiet * 2;
    let scale = module_px.clamp(2, 12);
    let img_dim = total_modules * scale;

    let mut img = image::RgbaImage::from_pixel(img_dim, img_dim, image::Rgba([255, 255, 255, 255]));
    for y in 0..width {
        for x in 0..width {
            if code[(x as usize, y as usize)] == qrcode::Color::Dark {
                let px0 = (x + quiet) * scale;
                let py0 = (y + quiet) * scale;
                for dy in 0..scale {
                    for dx in 0..scale {
                        img.put_pixel(px0 + dx, py0 + dy, image::Rgba([16, 16, 20, 255]));
                    }
                }
            }
        }
    }

    let mut png = Vec::new();
    let mut cursor = std::io::Cursor::new(&mut png);
    image::DynamicImage::ImageRgba8(img)
        .write_to(&mut cursor, image::ImageFormat::Png)
        .ok()?;
    Some((img_dim, img_dim, png))
}

pub fn parse_formatted_preview(text: &str) -> Vec<FormattedBlock> {
    let mut blocks = Vec::new();
    let mut in_code = false;
    let mut code_buf = String::new();

    for line in text.lines() {
        let trimmed = line.trim();
        if trimmed.starts_with("```") {
            if in_code {
                blocks.push(FormattedBlock {
                    kind: FormattedBlockKind::Code,
                    text: std::mem::take(&mut code_buf),
                });
                in_code = false;
            } else {
                in_code = true;
            }
            continue;
        }
        if in_code {
            if !code_buf.is_empty() {
                code_buf.push('\n');
            }
            code_buf.push_str(line);
            continue;
        }
        if trimmed.is_empty() {
            continue;
        }
        if let Some(h) = trimmed.strip_prefix("# ") {
            blocks.push(FormattedBlock { kind: FormattedBlockKind::Heading1, text: h.trim().to_string() });
        } else if let Some(h) = trimmed.strip_prefix("## ").or_else(|| trimmed.strip_prefix("### ")) {
            blocks.push(FormattedBlock { kind: FormattedBlockKind::Heading2, text: h.trim().to_string() });
        } else if let Some(b) = trimmed.strip_prefix("- ").or_else(|| trimmed.strip_prefix("* ")).or_else(|| trimmed.strip_prefix("• ")) {
            blocks.push(FormattedBlock { kind: FormattedBlockKind::Bullet, text: b.trim().to_string() });
        } else if let Some(q) = trimmed.strip_prefix("> ") {
            blocks.push(FormattedBlock { kind: FormattedBlockKind::Quote, text: q.trim().to_string() });
        } else {
            blocks.push(FormattedBlock { kind: FormattedBlockKind::Paragraph, text: line.to_string() });
        }
    }
    if in_code && !code_buf.is_empty() {
        blocks.push(FormattedBlock { kind: FormattedBlockKind::Code, text: code_buf });
    }
    blocks
}

pub fn symbol_catalog() -> &'static [SymbolEntry] {
    &[
        // Punctuation & Typography
        SymbolEntry { symbol: "—", name: "Em Dash", category: "punct" },
        SymbolEntry { symbol: "–", name: "En Dash", category: "punct" },
        SymbolEntry { symbol: "…", name: "Ellipsis", category: "punct" },
        SymbolEntry { symbol: "•", name: "Bullet", category: "punct" },
        SymbolEntry { symbol: "·", name: "Middle Dot", category: "punct" },
        SymbolEntry { symbol: "§", name: "Section", category: "punct" },
        SymbolEntry { symbol: "©", name: "Copyright", category: "punct" },
        SymbolEntry { symbol: "®", name: "Registered", category: "punct" },
        SymbolEntry { symbol: "™", name: "Trademark", category: "punct" },
        SymbolEntry { symbol: "°", name: "Degree", category: "punct" },
        SymbolEntry { symbol: "«", name: "Left Guillemet", category: "punct" },
        SymbolEntry { symbol: "»", name: "Right Guillemet", category: "punct" },
        // Arrows
        SymbolEntry { symbol: "→", name: "Right Arrow", category: "arrows" },
        SymbolEntry { symbol: "←", name: "Left Arrow", category: "arrows" },
        SymbolEntry { symbol: "↑", name: "Up Arrow", category: "arrows" },
        SymbolEntry { symbol: "↓", name: "Down Arrow", category: "arrows" },
        SymbolEntry { symbol: "↔", name: "Left-Right Arrow", category: "arrows" },
        SymbolEntry { symbol: "⇒", name: "Double Right Arrow", category: "arrows" },
        SymbolEntry { symbol: "↵", name: "Return Arrow", category: "arrows" },
        SymbolEntry { symbol: "⌘", name: "Command", category: "arrows" },
        // Math & Greek
        SymbolEntry { symbol: "×", name: "Multiply", category: "math" },
        SymbolEntry { symbol: "÷", name: "Divide", category: "math" },
        SymbolEntry { symbol: "±", name: "Plus-Minus", category: "math" },
        SymbolEntry { symbol: "≠", name: "Not Equal", category: "math" },
        SymbolEntry { symbol: "≤", name: "Less or Equal", category: "math" },
        SymbolEntry { symbol: "≥", name: "Greater or Equal", category: "math" },
        SymbolEntry { symbol: "≈", name: "Approximately", category: "math" },
        SymbolEntry { symbol: "∞", name: "Infinity", category: "math" },
        SymbolEntry { symbol: "√", name: "Square Root", category: "math" },
        SymbolEntry { symbol: "π", name: "Pi", category: "math" },
        SymbolEntry { symbol: "µ", name: "Micro", category: "math" },
        SymbolEntry { symbol: "Ω", name: "Omega", category: "math" },
        // Currency
        SymbolEntry { symbol: "$", name: "Dollar", category: "currency" },
        SymbolEntry { symbol: "€", name: "Euro", category: "currency" },
        SymbolEntry { symbol: "£", name: "Pound", category: "currency" },
        SymbolEntry { symbol: "¥", name: "Yen", category: "currency" },
        SymbolEntry { symbol: "₹", name: "Rupee", category: "currency" },
        SymbolEntry { symbol: "₿", name: "Bitcoin", category: "currency" },
        SymbolEntry { symbol: "¢", name: "Cent", category: "currency" },
        // Emoji & Status
        SymbolEntry { symbol: "✅", name: "Check Mark", category: "emoji" },
        SymbolEntry { symbol: "❌", name: "Cross Mark", category: "emoji" },
        SymbolEntry { symbol: "⚠️", name: "Warning", category: "emoji" },
        SymbolEntry { symbol: "🔥", name: "Fire", category: "emoji" },
        SymbolEntry { symbol: "🚀", name: "Rocket", category: "emoji" },
        SymbolEntry { symbol: "✨", name: "Sparkles", category: "emoji" },
        SymbolEntry { symbol: "📌", name: "Pushpin", category: "emoji" },
        SymbolEntry { symbol: "🔒", name: "Lock", category: "emoji" },
        SymbolEntry { symbol: "💡", name: "Idea", category: "emoji" },
        SymbolEntry { symbol: "👍", name: "Thumbs Up", category: "emoji" },
        SymbolEntry { symbol: "🎉", name: "Party", category: "emoji" },
        SymbolEntry { symbol: "📋", name: "Clipboard", category: "emoji" },
    ]
}

pub fn time_group_label(created_epoch: i64, now_epoch: i64) -> &'static str {
    let diff = (now_epoch - created_epoch).max(0);
    if diff < 86_400 {
        "Today"
    } else if diff < 86_400 * 2 {
        "Yesterday"
    } else if diff < 86_400 * 7 {
        "This Week"
    } else if diff < 86_400 * 30 {
        "This Month"
    } else {
        "Older"
    }
}

pub fn format_relative_time(created_epoch: i64, now_epoch: i64) -> String {
    let diff = (now_epoch - created_epoch).max(0);
    if diff < 60 {
        "Just now".into()
    } else if diff < 3600 {
        format!("{}m", diff / 60)
    } else if diff < 86_400 {
        format!("{}h", diff / 3600)
    } else if diff < 86_400 * 30 {
        format!("{}d", diff / 86_400)
    } else {
        let (y, m, d, _, _, _) = epoch_to_utc_ymd_hms(created_epoch);
        format!("{:04}-{:02}-{:02}", y, m, d)
    }
}

pub fn format_bytes_pretty(bytes: i64) -> String {
    let b = bytes.max(0) as f64;
    if b < 1024.0 {
        format!("{} B", bytes.max(0))
    } else if b < 1024.0 * 1024.0 {
        format!("{:.1} KB", b / 1024.0)
    } else {
        format!("{:.2} MB", b / (1024.0 * 1024.0))
    }
}

pub fn parse_hdrop_files(data: &[u8]) -> Vec<(String, bool)> {
    // DROPFILES header is 20 bytes: pFiles(u32), pt(i32,i32), fNC(u32), fWide(u32)
    if data.len() < 22 {
        return Vec::new();
    }
    let offset = u32::from_le_bytes(data[0..4].try_into().unwrap_or([20, 0, 0, 0])) as usize;
    let is_wide = u32::from_le_bytes(data[16..20].try_into().unwrap_or([1, 0, 0, 0])) != 0;
    if offset >= data.len() {
        return Vec::new();
    }
    let body = &data[offset..];
    let mut out = Vec::new();
    let mut seen = HashSet::new();
    if is_wide {
        let u16s: Vec<u16> = body
            .as_chunks::<2>().0.iter()
            .map(|c| u16::from_le_bytes([c[0], c[1]]))
            .collect();
        for slice in u16s.split(|&c| c == 0) {
            if slice.is_empty() {
                break;
            }
            let path = String::from_utf16_lossy(slice);
            if seen.insert(path.clone()) {
                let is_dir = std::path::Path::new(&path).is_dir();
                out.push((path, is_dir));
            }
        }
    } else {
        for slice in body.split(|&b| b == 0) {
            if slice.is_empty() {
                break;
            }
            let path = String::from_utf8_lossy(slice).into_owned();
            if seen.insert(path.clone()) {
                let is_dir = std::path::Path::new(&path).is_dir();
                out.push((path, is_dir));
            }
        }
    }
    out
}
