use crate::image_ops::preprocess_for_ocr;
use regex::Regex;
use std::sync::OnceLock;
use windows::core::HSTRING;
use windows::Globalization::Language;
use windows::Graphics::Imaging::{BitmapDecoder, BitmapPixelFormat};
use windows::Media::Ocr::OcrEngine;
use windows::Storage::Streams::{DataWriter, InMemoryRandomAccessStream};

pub fn get_installed_ocr_languages() -> Vec<(String, String)> {
    let mut out = Vec::new();
    if let Ok(langs) = OcrEngine::AvailableRecognizerLanguages() {
        for lang in langs {
            if let (Ok(tag), Ok(name)) = (lang.LanguageTag(), lang.DisplayName()) {
                out.push((tag.to_string(), name.to_string()));
            }
        }
    }
    out
}

fn run_single_ocr_pass(png_bytes: &[u8], lang_tag: &str) -> Option<String> {
    let engine = if !lang_tag.is_empty() {
        Language::CreateLanguage(&HSTRING::from(lang_tag))
            .ok()
            .and_then(|l| OcrEngine::TryCreateFromLanguage(&l).ok())
            .or_else(|| OcrEngine::TryCreateFromUserProfileLanguages().ok())?
    } else {
        OcrEngine::TryCreateFromUserProfileLanguages().ok()?
    };

    let stream = InMemoryRandomAccessStream::new().ok()?;
    let writer = DataWriter::CreateDataWriter(&stream).ok()?;
    writer.WriteBytes(png_bytes).ok()?;
    writer.StoreAsync().ok()?.get().ok()?;
    writer.FlushAsync().ok()?.get().ok()?;
    let _ = writer.DetachStream();
    stream.Seek(0).ok()?;

    let decoder = BitmapDecoder::CreateAsync(&stream).ok()?.get().ok()?;
    let bmp = decoder.GetSoftwareBitmapAsync().ok()?.get().ok()?;
    let bmp = if bmp.BitmapPixelFormat().ok() != Some(BitmapPixelFormat::Bgra8) {
        windows::Graphics::Imaging::SoftwareBitmap::Convert(&bmp, BitmapPixelFormat::Bgra8).ok()?
    } else {
        bmp
    };

    let result = engine.RecognizeAsync(&bmp).ok()?.get().ok()?;
    let lines = result.Lines().ok()?;

    // Layout-preserving reconstruction using OcrWord bounding boxes (preserves rows & columns)
    struct WordBox {
        x: f32,
        y: f32,
        w: f32,
        h: f32,
        text: String,
    }
    let mut words: Vec<WordBox> = Vec::new();
    for line in lines {
        if let Ok(wlist) = line.Words() {
            for w in wlist {
                if let (Ok(r), Ok(t)) = (w.BoundingRect(), w.Text()) {
                    let s = t.to_string();
                    if !s.is_empty() {
                        words.push(WordBox { x: r.X, y: r.Y, w: r.Width, h: r.Height, text: s });
                    }
                }
            }
        }
    }
    if words.is_empty() {
        return result.Text().ok().map(|t| t.to_string()).filter(|s| !s.trim().is_empty());
    }

    words.sort_by(|a, b| a.y.total_cmp(&b.y));
    let mut rows: Vec<Vec<WordBox>> = Vec::new();
    for wb in words {
        let mid_y = wb.y + wb.h * 0.5;
        let placed = rows.iter_mut().find(|row| {
            let ref_y = row[0].y + row[0].h * 0.5;
            let tol = (row[0].h.max(wb.h) * 0.55).max(8.0);
            (mid_y - ref_y).abs() <= tol
        });
        if let Some(row) = placed {
            row.push(wb);
        } else {
            rows.push(vec![wb]);
        }
    }

    let mut out = String::new();
    for (ri, mut row) in rows.into_iter().enumerate() {
        if ri > 0 {
            out.push('\n');
        }
        row.sort_by(|a, b| a.x.total_cmp(&b.x));
        for (wi, wb) in row.iter().enumerate() {
            if wi > 0 {
                let prev = &row[wi - 1];
                let gap = wb.x - (prev.x + prev.w);
                let char_w = (prev.h * 0.45).max(6.0);
                if gap > char_w * 2.5 {
                    out.push('\t');
                } else {
                    out.push(' ');
                }
            }
            out.push_str(&wb.text);
        }
    }
    Some(out)
}

/// Enhanced Native Windows 11 OCR with preprocessing + dual-pass fallback
pub fn extract_text_from_image_bytes(
    raw: &[u8],
    is_dib: bool,
    lang_tag: &str,
    enhanced: bool,
) -> String {
    if raw.is_empty() {
        return String::new();
    }
    if !enhanced {
        if let Some(png) = if is_dib {
            crate::image_ops::encode_dib_to_png(raw).map(|(p, _, _)| p)
        } else {
            Some(raw.to_vec())
        } {
            return run_single_ocr_pass(&png, lang_tag).unwrap_or_default();
        }
        return String::new();
    }

    // Pass 1: Enhanced upscale + dark-mode invert + contrast + unsharp + padding
    let pass1 = preprocess_for_ocr(raw, is_dib, false)
        .and_then(|(png, _, _, _)| run_single_ocr_pass(&png, lang_tag))
        .unwrap_or_default();

    // Pass 2 fallback: Otsu binarized pass if pass 1 returned sparse/empty text
    if pass1.trim().len() < 12 {
        let pass2 = preprocess_for_ocr(raw, is_dib, true)
            .and_then(|(png, _, _, _)| run_single_ocr_pass(&png, lang_tag))
            .unwrap_or_default();
        if pass2.trim().len() > pass1.trim().len() {
            return pass2;
        }
    }
    pass1
}

// =========================================================================
// Strict Privacy Guardrail: Secret Detection & One-Click PII/Secret Redaction
// =========================================================================

fn luhn_valid(digits: &str) -> bool {
    let d: Vec<u32> = digits.chars().filter_map(|c| c.to_digit(10)).collect();
    if !(13..=19).contains(&d.len()) {
        return false;
    }
    let mut sum = 0u32;
    let mut dbl = false;
    for &n in d.iter().rev() {
        let mut v = n;
        if dbl {
            v *= 2;
            if v > 9 {
                v -= 9;
            }
        }
        sum += v;
        dbl = !dbl;
    }
    sum % 10 == 0
}

pub fn contains_sensitive_secret(text: &str) -> bool {
    let t = text.trim();
    if t.is_empty() {
        return false;
    }
    // 6-8 digit standalone OTP code
    if (6..=8).contains(&t.len()) && t.bytes().all(|b| b.is_ascii_digit()) {
        return true;
    }
    static RE_SECRET: OnceLock<Regex> = OnceLock::new();
    let re = RE_SECRET.get_or_init(|| {
        Regex::new(
            r"(?i)(-----BEGIN [A-Z ]*PRIVATE KEY-----|eyJ[A-Za-z0-9_\-]{10,}\.[A-Za-z0-9_\-]{10,}\.[A-Za-z0-9_\-]{8,}|sk-[A-Za-z0-9_\-]{18,}|ghp_[A-Za-z0-9]{20,}|AKIA[0-9A-Z]{16}|AIza[0-9A-Za-z_\-]{25,}|xox[baprs]-[0-9A-Za-z\-]{15,}|\b\d{3}-\d{2}-\d{4}\b|\b(?:password|passwd|pwd|secret|token|api_key)\s*[:=]\s*\S+)",
        )
        .unwrap()
    });
    if re.is_match(t) {
        return true;
    }
    // Luhn-verified payment card check
    static RE_CARD: OnceLock<Regex> = OnceLock::new();
    let re_card = RE_CARD.get_or_init(|| Regex::new(r"\b(?:\d[ -]*?){13,19}\b").unwrap());
    for m in re_card.find_iter(t) {
        if luhn_valid(m.as_str()) {
            return true;
        }
    }
    false
}

pub fn redact_pii_and_secrets(text: &str) -> (String, usize) {
    let mut count = 0usize;
    let mut out = text.to_string();

    static RE_PATTERNS: OnceLock<Vec<(Regex, &'static str)>> = OnceLock::new();
    let compiled = RE_PATTERNS.get_or_init(|| {
        let specs: &[(&str, &str)] = &[
            (r"-----BEGIN [A-Z ]*PRIVATE KEY-----[\s\S]*?-----END [A-Z ]*PRIVATE KEY-----", "[REDACTED_PRIVATE_KEY]"),
            (r"eyJ[A-Za-z0-9_\-]{10,}\.[A-Za-z0-9_\-]{10,}\.[A-Za-z0-9_\-]{8,}", "[REDACTED_JWT]"),
            (r"\b(?:sk-[A-Za-z0-9_\-]{18,}|ghp_[A-Za-z0-9]{20,}|AKIA[0-9A-Z]{16}|AIza[0-9A-Za-z_\-]{25,}|xox[baprs]-[0-9A-Za-z\-]{15,})\b", "[REDACTED_API_KEY]"),
            (r"(?i)\b(password|passwd|pwd|secret|token|api_key)\s*[:=]\s*\S+", "$1=[REDACTED_SECRET]"),
            (r"\b\d{3}-\d{2}-\d{4}\b", "[REDACTED_SSN]"),
            (r"(?i)\b[A-Z0-9._%+\-]+@[A-Z0-9.\-]+\.[A-Z]{2,}\b", "[REDACTED_EMAIL]"),
            (r"\b(?:\+?1[-.\s]?)?\(?\d{3}\)?[-.\s]\d{3}[-.\s]\d{4}\b", "[REDACTED_PHONE]"),
            (r"\b(?:\d{1,3}\.){3}\d{1,3}\b", "[REDACTED_IP]"),
        ];
        specs
            .iter()
            .filter_map(|&(pat, rep)| Regex::new(pat).ok().map(|r| (r, rep)))
            .collect()
    });

    for (re, rep) in compiled {
        let hits = re.find_iter(&out).count();
        if hits > 0 {
            count += hits;
            out = re.replace_all(&out, *rep).into_owned();
        }
    }

    // Luhn-verified credit card redaction
    static RE_CARD: OnceLock<Regex> = OnceLock::new();
    let re_card = RE_CARD.get_or_init(|| Regex::new(r"\b(?:\d[ -]*?){13,19}\b").unwrap());
    let mut rebuilt = String::with_capacity(out.len());
    let mut last = 0;
    for m in re_card.find_iter(&out) {
        if luhn_valid(m.as_str()) {
            rebuilt.push_str(&out[last..m.start()]);
            rebuilt.push_str("[REDACTED_CARD]");
            last = m.end();
            count += 1;
        }
    }
    if last > 0 {
        rebuilt.push_str(&out[last..]);
        out = rebuilt;
    }

    (out, count)
}
