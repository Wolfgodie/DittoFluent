use crate::models::{CustomTransformRule, PasteTransform};
use base64::Engine;
use regex::Regex;
use std::collections::HashSet;
use std::time::{SystemTime, UNIX_EPOCH};

pub fn apply_transform(input: &str, transform: PasteTransform) -> String {
    match transform {
        PasteTransform::Default | PasteTransform::PlainText | PasteTransform::CopyImageAsFile | PasteTransform::CopyImageAsBase64 => {
            input.to_string()
        }
        PasteTransform::Trimmed => input.trim().to_string(),
        PasteTransform::Uppercase => input.to_uppercase(),
        PasteTransform::Lowercase => input.to_lowercase(),
        PasteTransform::SingleLine => {
            let mut out = String::with_capacity(input.len());
            let mut prev_ws = false;
            for ch in input.trim().chars() {
                if ch.is_whitespace() {
                    if !prev_ws {
                        out.push(' ');
                        prev_ws = true;
                    }
                } else {
                    out.push(ch);
                    prev_ws = false;
                }
            }
            out
        }
        PasteTransform::TitleCase => {
            let mut out = String::with_capacity(input.len());
            let mut cap_next = true;
            for ch in input.chars() {
                if ch.is_alphabetic() {
                    if cap_next {
                        for uc in ch.to_uppercase() {
                            out.push(uc);
                        }
                        cap_next = false;
                    } else {
                        for lc in ch.to_lowercase() {
                            out.push(lc);
                        }
                    }
                } else {
                    out.push(ch);
                    cap_next = !ch.is_alphanumeric();
                }
            }
            out
        }
        PasteTransform::CamelCase => {
            let words = split_identifier_words(input);
            let mut out = String::new();
            for (i, w) in words.iter().enumerate() {
                if i == 0 {
                    out.push_str(&w.to_lowercase());
                } else {
                    let mut chars = w.chars();
                    if let Some(first) = chars.next() {
                        for uc in first.to_uppercase() {
                            out.push(uc);
                        }
                        out.push_str(&chars.as_str().to_lowercase());
                    }
                }
            }
            out
        }
        PasteTransform::SnakeCase => split_identifier_words(input)
            .into_iter()
            .map(|w| w.to_lowercase())
            .collect::<Vec<_>>()
            .join("_"),
        PasteTransform::UrlEncode => {
            let mut out = String::with_capacity(input.len() * 2);
            for b in input.as_bytes() {
                if b.is_ascii_alphanumeric() || matches!(*b, b'-' | b'_' | b'.' | b'~') {
                    out.push(*b as char);
                } else {
                    out.push_str(&format!("%{:02X}", b));
                }
            }
            out
        }
        PasteTransform::UrlDecode => {
            let bytes = input.as_bytes();
            let mut out: Vec<u8> = Vec::with_capacity(bytes.len());
            let mut i = 0;
            while i < bytes.len() {
                if bytes[i] == b'%' && i + 2 < bytes.len() {
                    if let Ok(hex) = std::str::from_utf8(&bytes[i + 1..i + 3]) {
                        if let Ok(v) = u8::from_str_radix(hex, 16) {
                            out.push(v);
                            i += 3;
                            continue;
                        }
                    }
                } else if bytes[i] == b'+' {
                    out.push(b' ');
                    i += 1;
                    continue;
                }
                out.push(bytes[i]);
                i += 1;
            }
            String::from_utf8_lossy(&out).into_owned()
        }
        PasteTransform::Base64Encode => base64::engine::general_purpose::STANDARD.encode(input.as_bytes()),
        PasteTransform::Base64Decode => base64::engine::general_purpose::STANDARD
            .decode(input.trim())
            .ok()
            .and_then(|v| String::from_utf8(v).ok())
            .unwrap_or_else(|| input.to_string()),
        PasteTransform::PrettyJson => serde_json::from_str::<serde_json::Value>(input.trim())
            .ok()
            .and_then(|v| serde_json::to_string_pretty(&v).ok())
            .unwrap_or_else(|| input.to_string()),
        PasteTransform::SortUniqueLines => {
            let mut seen = HashSet::new();
            let mut lines: Vec<&str> = input
                .lines()
                .filter(|l| seen.insert(*l))
                .collect();
            lines.sort_unstable();
            lines.join("\r\n")
        }
        PasteTransform::StripBlankLines => input
            .lines()
            .filter(|l| !l.trim().is_empty())
            .collect::<Vec<_>>()
            .join("\r\n"),
        PasteTransform::StripTrackingUrl => strip_url_tracking_params(input),
        PasteTransform::MarkdownLink => format_markdown_link(input),
    }
}

fn split_identifier_words(input: &str) -> Vec<String> {
    let mut words = Vec::new();
    let mut cur = String::new();
    let mut prev_lower = false;
    for ch in input.chars() {
        if !ch.is_alphanumeric() {
            if !cur.is_empty() {
                words.push(std::mem::take(&mut cur));
            }
            prev_lower = false;
        } else {
            if ch.is_uppercase() && prev_lower && !cur.is_empty() {
                words.push(std::mem::take(&mut cur));
            }
            prev_lower = ch.is_lowercase();
            cur.push(ch);
        }
    }
    if !cur.is_empty() {
        words.push(cur);
    }
    words
}

pub fn strip_url_tracking_params(url: &str) -> String {
    let trimmed = url.trim();
    let Some((base_and_q, frag)) = trimmed.split_once('#').map(|(a, b)| (a, Some(b))).or(Some((trimmed, None))) else {
        return trimmed.to_string();
    };
    let Some((base, query)) = base_and_q.split_once('?') else {
        return trimmed.to_string();
    };
    let kept: Vec<&str> = query
        .split('&')
        .filter(|kv| {
            let k = kv.split('=').next().unwrap_or("").to_ascii_lowercase();
            !(k.starts_with("utm_")
                || matches!(
                    k.as_str(),
                    "fbclid" | "gclid" | "dclid" | "msclkid" | "mc_cid" | "mc_eid"
                        | "ref" | "ref_src" | "igshid" | "si" | "spm" | "yclid"
                ))
        })
        .collect();
    let mut out = base.to_string();
    if !kept.is_empty() {
        out.push('?');
        out.push_str(&kept.join("&"));
    }
    if let Some(f) = frag {
        out.push('#');
        out.push_str(f);
    }
    out
}

pub fn format_markdown_link(url: &str) -> String {
    let clean = strip_url_tracking_params(url);
    let after_scheme = clean
        .split_once("://")
        .map(|(_, rest)| rest)
        .unwrap_or(&clean);
    let host = after_scheme
        .split(['/', '?', '#'])
        .next()
        .unwrap_or("link")
        .trim_start_matches("www.");
    format!("[{}]({})", if host.is_empty() { "link" } else { host }, clean)
}

pub fn format_color_hex(r: u8, g: u8, b: u8) -> String {
    format!("#{:02X}{:02X}{:02X}", r, g, b)
}

pub fn format_color_rgb(r: u8, g: u8, b: u8) -> String {
    format!("rgb({}, {}, {})", r, g, b)
}

pub fn format_color_hsl(r: u8, g: u8, b: u8) -> String {
    let rf = r as f64 / 255.0;
    let gf = g as f64 / 255.0;
    let bf = b as f64 / 255.0;
    let max = rf.max(gf).max(bf);
    let min = rf.min(gf).min(bf);
    let l = (max + min) / 2.0;
    let d = max - min;
    let (h, s) = if d.abs() < 1e-6 {
        (0.0, 0.0)
    } else {
        let s = if l > 0.5 { d / (2.0 - max - min) } else { d / (max + min) };
        let mut h = if (max - rf).abs() < 1e-6 {
            (gf - bf) / d + if gf < bf { 6.0 } else { 0.0 }
        } else if (max - gf).abs() < 1e-6 {
            (bf - rf) / d + 2.0
        } else {
            (rf - gf) / d + 4.0
        };
        h *= 60.0;
        (h, s)
    };
    format!("hsl({}, {}%, {}%)", h.round() as i32, (s * 100.0).round() as i32, (l * 100.0).round() as i32)
}

pub fn bytes_to_base64_data_uri(png_bytes: &[u8]) -> String {
    format!(
        "data:image/png;base64,{}",
        base64::engine::general_purpose::STANDARD.encode(png_bytes)
    )
}

pub fn has_snippet_variables(text: &str) -> bool {
    text.contains("{{date}}")
        || text.contains("{{time}}")
        || text.contains("{{datetime}}")
        || text.contains("{{uuid}}")
        || text.contains("{{clipboard}}")
        || text.contains("{{input:")
}

pub fn expand_snippet_variables(template: &str, current_clipboard: &str) -> String {
    if !has_snippet_variables(template) {
        return template.to_string();
    }
    let now_secs = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    let (y, mo, d, h, mi, s) = epoch_to_utc_ymd_hms(now_secs as i64);
    let date = format!("{:04}-{:02}-{:02}", y, mo, d);
    let time = format!("{:02}:{:02}:{:02}", h, mi, s);
    let datetime = format!("{} {}", date, time);
    let uuid = generate_v4_uuid();

    template
        .replace("{{date}}", &date)
        .replace("{{time}}", &time)
        .replace("{{datetime}}", &datetime)
        .replace("{{uuid}}", &uuid)
        .replace("{{clipboard}}", current_clipboard)
}

pub fn find_interactive_prompts(template: &str) -> Vec<String> {
    let mut labels = Vec::new();
    let mut rest = template;
    while let Some(idx) = rest.find("{{input:") {
        let after = &rest[idx + 8..];
        if let Some(end) = after.find("}}") {
            let label = after[..end].trim().to_string();
            if !label.is_empty() && !labels.contains(&label) {
                labels.push(label);
            }
            rest = &after[end + 2..];
        } else {
            break;
        }
    }
    labels
}

pub fn apply_interactive_prompts(template: &str, values: &[(String, String)]) -> String {
    let mut out = template.to_string();
    for (k, v) in values {
        out = out.replace(&format!("{{{{input:{}}}}}", k), v);
    }
    out
}

pub fn parse_custom_transforms(raw: &str) -> Vec<CustomTransformRule> {
    if raw.trim().is_empty() {
        return Vec::new();
    }
    serde_json::from_str::<Vec<CustomTransformRule>>(raw).unwrap_or_else(|_| {
        // Fallback pipe-delimited format compatible with C++ v1.4/v1.5 settings.ini
        raw.split('\n')
            .filter_map(|line| {
                let parts: Vec<&str> = line.split('\t').collect();
                if parts.len() >= 4 && !parts[0].trim().is_empty() {
                    Some(CustomTransformRule {
                        name: parts[0].to_string(),
                        pattern: parts[1].to_string(),
                        replacement: parts[2].to_string(),
                        chain_steps: parts[3].to_string(),
                    })
                } else {
                    None
                }
            })
            .collect()
    })
}

pub fn serialize_custom_transforms(rules: &[CustomTransformRule]) -> String {
    serde_json::to_string(rules).unwrap_or_default()
}

pub fn apply_custom_transform(input: &str, rule: &CustomTransformRule) -> String {
    let mut cur = input.to_string();
    if !rule.pattern.is_empty() {
        if let Ok(re) = Regex::new(&rule.pattern) {
            cur = re.replace_all(&cur, rule.replacement.as_str()).into_owned();
        }
    }
    for raw_step in rule.chain_steps.split(',') {
        let step = raw_step.trim();
        if step.is_empty() {
            continue;
        }
        if let Some(pref) = step.strip_prefix("prefix:") {
            cur = cur.lines().map(|l| format!("{}{}", pref, l)).collect::<Vec<_>>().join("\r\n");
        } else if let Some(suff) = step.strip_prefix("suffix:") {
            cur = cur.lines().map(|l| format!("{}{}", l, suff)).collect::<Vec<_>>().join("\r\n");
        } else {
            cur = match step {
                "trim" => apply_transform(&cur, PasteTransform::Trimmed),
                "upper" => apply_transform(&cur, PasteTransform::Uppercase),
                "lower" => apply_transform(&cur, PasteTransform::Lowercase),
                "single_line" => apply_transform(&cur, PasteTransform::SingleLine),
                "strip_blank" => apply_transform(&cur, PasteTransform::StripBlankLines),
                "sort_unique" => apply_transform(&cur, PasteTransform::SortUniqueLines),
                "title" => apply_transform(&cur, PasteTransform::TitleCase),
                "camel" => apply_transform(&cur, PasteTransform::CamelCase),
                "snake" => apply_transform(&cur, PasteTransform::SnakeCase),
                _ => cur,
            };
        }
    }
    cur
}

pub fn friendly_app_name(exe_name: &str) -> String {
    let stem = std::path::Path::new(exe_name)
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or(exe_name)
        .to_ascii_lowercase();
    match stem.as_str() {
        "code.exe" | "code - insiders.exe" => "Visual Studio Code".into(),
        "chrome.exe" => "Google Chrome".into(),
        "msedge.exe" => "Microsoft Edge".into(),
        "firefox.exe" => "Firefox".into(),
        "brave.exe" => "Brave".into(),
        "windowsterminal.exe" | "wt.exe" => "Windows Terminal".into(),
        "powershell.exe" | "pwsh.exe" => "PowerShell".into(),
        "cmd.exe" => "Command Prompt".into(),
        "explorer.exe" => "File Explorer".into(),
        "notepad.exe" => "Notepad".into(),
        "winword.exe" => "Microsoft Word".into(),
        "excel.exe" => "Microsoft Excel".into(),
        "outlook.exe" | "olk.exe" => "Microsoft Outlook".into(),
        "snippingtool.exe" => "Snipping Tool".into(),
        "slack.exe" => "Slack".into(),
        "discord.exe" => "Discord".into(),
        "ms-teams.exe" | "teams.exe" => "Microsoft Teams".into(),
        _ => {
            let base = stem.trim_end_matches(".exe");
            let mut chars = base.chars();
            match chars.next() {
                Some(c) => format!("{}{}", c.to_uppercase(), chars.as_str()),
                None => "Unknown".into(),
            }
        }
    }
}

pub fn epoch_to_utc_ymd_hms(epoch: i64) -> (i64, u32, u32, u32, u32, u32) {
    let secs_of_day = epoch.rem_euclid(86_400) as u32;
    let days = epoch.div_euclid(86_400);
    // Howard Hinnant civil_from_days algorithm
    let z = days + 719_468;
    let era = if z >= 0 { z } else { z - 146_096 } / 146_097;
    let doe = (z - era * 146_097) as u64;
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146_096) / 365;
    let y = yoe as i64 + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = (doy - (153 * mp + 2) / 5 + 1) as u32;
    let m = (if mp < 10 { mp + 3 } else { mp - 9 }) as u32;
    let year = y + if m <= 2 { 1 } else { 0 };
    (year, m, d, secs_of_day / 3600, (secs_of_day % 3600) / 60, secs_of_day % 60)
}

fn generate_v4_uuid() -> String {
    let nanos = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let mut x = (nanos as u64) ^ 0x9E37_79B9_7F4A_7C15;
    let mut next = || {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        x
    };
    let a = next();
    let b = next();
    format!(
        "{:08x}-{:04x}-4{:03x}-{:04x}-{:012x}",
        (a >> 32) as u32,
        ((a >> 16) & 0xFFFF) as u16,
        (a & 0x0FFF) as u16,
        (((b >> 48) as u16) & 0x3FFF) | 0x8000,
        b & 0xFFFF_FFFF_FFFF
    )
}
