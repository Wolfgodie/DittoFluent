use image::imageops::FilterType;
use image::{DynamicImage, ImageFormat, Rgba, RgbaImage};
use std::io::Cursor;

pub fn decode_clip_image(raw: &[u8], is_dib: bool) -> Option<RgbaImage> {
    if raw.is_empty() {
        return None;
    }
    if !is_dib {
        return image::load_from_memory(raw).ok().map(|i| i.to_rgba8());
    }
    // Prepend 14-byte BITMAPFILEHEADER so `image` BMP decoder reads raw CF_DIB cleanly
    if raw.len() < 40 {
        return None;
    }
    let header_size = u32::from_le_bytes(raw[0..4].try_into().ok()?);
    let bpp = u16::from_le_bytes(raw[14..16].try_into().ok()?);
    let compression = u32::from_le_bytes(raw[16..20].try_into().ok()?);
    let colors_used = u32::from_le_bytes(raw[32..36].try_into().ok()?);
    let palette_bytes = if bpp <= 8 {
        let count = if colors_used > 0 { colors_used } else { 1u32 << bpp };
        count * 4
    } else if compression == 3 && header_size == 40 {
        12 // BI_BITFIELDS masks
    } else {
        0
    };
    let pixel_offset = 14u32.saturating_add(header_size).saturating_add(palette_bytes);
    let file_size = 14u32.saturating_add(raw.len() as u32);

    let mut bmp = Vec::with_capacity(14 + raw.len());
    bmp.extend_from_slice(b"BM");
    bmp.extend_from_slice(&file_size.to_le_bytes());
    bmp.extend_from_slice(&0u32.to_le_bytes());
    bmp.extend_from_slice(&pixel_offset.to_le_bytes());
    bmp.extend_from_slice(raw);
    image::load_from_memory_with_format(&bmp, ImageFormat::Bmp)
        .ok()
        .map(|i| i.to_rgba8())
}

pub fn encode_rgba_to_png(img: &RgbaImage) -> Option<Vec<u8>> {
    let mut out = Vec::new();
    let mut cur = Cursor::new(&mut out);
    DynamicImage::ImageRgba8(img.clone())
        .write_to(&mut cur, ImageFormat::Png)
        .ok()?;
    Some(out)
}

pub fn encode_dib_to_png(dib: &[u8]) -> Option<(Vec<u8>, i32, i32)> {
    let rgba = decode_clip_image(dib, true)?;
    let (w, h) = rgba.dimensions();
    let png = encode_rgba_to_png(&rgba)?;
    Some((png, w as i32, h as i32))
}

pub fn png_to_cf_dib(png: &[u8]) -> Option<Vec<u8>> {
    let rgba = decode_clip_image(png, false)?;
    let (w, h) = rgba.dimensions();
    let mut out = Vec::with_capacity(40 + (w as usize) * (h as usize) * 4);
    out.extend_from_slice(&40u32.to_le_bytes()); // biSize
    out.extend_from_slice(&(w as i32).to_le_bytes()); // biWidth
    out.extend_from_slice(&(-(h as i32)).to_le_bytes()); // top-down biHeight
    out.extend_from_slice(&1u16.to_le_bytes()); // biPlanes
    out.extend_from_slice(&32u16.to_le_bytes()); // biBitCount
    out.extend_from_slice(&0u32.to_le_bytes()); // BI_RGB
    out.extend_from_slice(&(w * h * 4).to_le_bytes());
    out.extend_from_slice(&[0u8; 16]);
    for p in rgba.pixels() {
        out.extend_from_slice(&[p[2], p[1], p[0], p[3]]); // BGRA
    }
    Some(out)
}

pub fn peek_dimensions(raw: &[u8], is_dib: bool) -> Option<(i32, i32)> {
    if is_dib {
        if raw.len() < 12 {
            return None;
        }
        let w = i32::from_le_bytes(raw[4..8].try_into().ok()?);
        let h = i32::from_le_bytes(raw[8..12].try_into().ok()?).abs();
        if w > 0 && h > 0 {
            return Some((w, h));
        }
        return None;
    }
    if raw.len() >= 24 && &raw[0..8] == b"\x89PNG\r\n\x1a\n" {
        let w = u32::from_be_bytes(raw[16..20].try_into().ok()?) as i32;
        let h = u32::from_be_bytes(raw[20..24].try_into().ok()?) as i32;
        if w > 0 && h > 0 {
            return Some((w, h));
        }
    }
    decode_clip_image(raw, false).map(|img| (img.width() as i32, img.height() as i32))
}

pub fn make_thumbnail_rgba(raw: &[u8], is_dib: bool, max_w: u32, max_h: u32) -> Option<RgbaImage> {
    let img = decode_clip_image(raw, is_dib)?;
    let (w, h) = img.dimensions();
    if w <= max_w && h <= max_h {
        return Some(img);
    }
    Some(DynamicImage::ImageRgba8(img).thumbnail(max_w, max_h).to_rgba8())
}

/// Enhanced OCR preprocessing pipeline:
/// - 2x–3x cubic upscaling for small/low-res clips
/// - Automatic dark-mode detection & inversion (dark bg -> black text on crisp white)
/// - 2%–98% percentile contrast stretch
/// - 3x3 unsharp-mask sharpening
/// - Optional Otsu binarization pass for blurry/low-quality fallback
/// - 24px white edge padding so border characters never clip
pub fn preprocess_for_ocr(raw: &[u8], is_dib: bool, binarize_pass: bool) -> Option<(Vec<u8>, bool, u32, u32)> {
    let src = decode_clip_image(raw, is_dib)?;
    let (sw, sh) = src.dimensions();
    if sw == 0 || sh == 0 {
        return None;
    }

    let scale: u32 = if sw < 400 || sh < 120 {
        3
    } else if sw < 900 || sh < 300 {
        2
    } else {
        1
    };
    let scaled = if scale > 1 {
        DynamicImage::ImageRgba8(src)
            .resize_exact(sw * scale, sh * scale, FilterType::CatmullRom)
            .to_rgba8()
    } else {
        src
    };

    let (w, h) = scaled.dimensions();
    let n = (w as usize) * (h as usize);
    let mut luma = vec![0u8; n];
    let mut sum_luma: u64 = 0;

    for (idx, p) in scaled.pixels().enumerate() {
        // Composite over dark/light alpha cleanly
        let a = p[3] as u32;
        let r = (p[0] as u32 * a + 255 * (255 - a)) / 255;
        let g = (p[1] as u32 * a + 255 * (255 - a)) / 255;
        let b = (p[2] as u32 * a + 255 * (255 - a)) / 255;
        let y = ((r * 77 + g * 150 + b * 29) >> 8) as u8;
        luma[idx] = y;
        sum_luma += y as u64;
    }

    // Automatic dark-mode detection & inversion
    let mean = sum_luma / (n.max(1) as u64);
    let was_dark = mean < 120;
    if was_dark {
        for v in &mut luma {
            *v = 255 - *v;
        }
    }

    // 2%–98% histogram contrast stretch
    let mut hist = [0u32; 256];
    for &v in &luma {
        hist[v as usize] += 1;
    }
    let lo_target = (n as u32) / 50;
    let hi_target = (n as u32).saturating_sub(lo_target);
    let mut acc = 0u32;
    let mut lo = 0u8;
    let mut hi = 255u8;
    for (i, &c) in hist.iter().enumerate() {
        acc += c;
        if acc >= lo_target {
            lo = i as u8;
            break;
        }
    }
    acc = 0;
    for (i, &c) in hist.iter().enumerate() {
        acc += c;
        if acc >= hi_target {
            hi = i as u8;
            break;
        }
    }
    if hi > lo + 10 {
        let range = (hi - lo) as f32;
        for v in &mut luma {
            let clamped = (*v).clamp(lo, hi);
            *v = (((clamped - lo) as f32 * 255.0) / range).round().clamp(0.0, 255.0) as u8;
        }
    }

    // 3x3 unsharp-mask sharpening
    let mut sharp = luma.clone();
    let wi = w as usize;
    let hi_u = h as usize;
    if wi >= 3 && hi_u >= 3 {
        for y in 1..hi_u - 1 {
            for x in 1..wi - 1 {
                let c = luma[y * wi + x] as i32;
                let blur = (luma[(y - 1) * wi + x - 1] as i32
                    + luma[(y - 1) * wi + x] as i32
                    + luma[(y - 1) * wi + x + 1] as i32
                    + luma[y * wi + x - 1] as i32
                    + c
                    + luma[y * wi + x + 1] as i32
                    + luma[(y + 1) * wi + x - 1] as i32
                    + luma[(y + 1) * wi + x] as i32
                    + luma[(y + 1) * wi + x + 1] as i32)
                    / 9;
                let out = c + ((c - blur) * 3) / 4;
                sharp[y * wi + x] = out.clamp(0, 255) as u8;
            }
        }
    }

    // Optional Otsu binarization fallback pass
    if binarize_pass {
        let mut h2 = [0u64; 256];
        for &v in &sharp {
            h2[v as usize] += 1;
        }
        let total = n as f64;
        let sum_all: f64 = h2.iter().enumerate().map(|(i, &c)| i as f64 * c as f64).sum();
        let (mut sum_b, mut w_b, mut max_var, mut thresh) = (0.0, 0.0, -1.0, 128u8);
        for (t, &c) in h2.iter().enumerate() {
            w_b += c as f64;
            if w_b == 0.0 {
                continue;
            }
            let w_f = total - w_b;
            if w_f == 0.0 {
                break;
            }
            sum_b += t as f64 * c as f64;
            let m_b = sum_b / w_b;
            let m_f = (sum_all - sum_b) / w_f;
            let var = w_b * w_f * (m_b - m_f) * (m_b - m_f);
            if var > max_var {
                max_var = var;
                thresh = t as u8;
            }
        }
        for v in &mut sharp {
            *v = if *v >= thresh { 255 } else { 0 };
        }
    }

    // 24px crisp white edge padding
    let pad = 24u32;
    let pw = w + pad * 2;
    let ph = h + pad * 2;
    let mut padded = RgbaImage::from_pixel(pw, ph, Rgba([255, 255, 255, 255]));
    for y in 0..h {
        for x in 0..w {
            let v = sharp[(y as usize) * wi + (x as usize)];
            padded.put_pixel(x + pad, y + pad, Rgba([v, v, v, 255]));
        }
    }

    let png = encode_rgba_to_png(&padded)?;
    Some((png, was_dark, pw, ph))
}

/// Lightbox Quick-Edit: Rotate 90 degrees clockwise
pub fn rotate_90_cw_png(png: &[u8]) -> Option<(Vec<u8>, i32, i32)> {
    let img = decode_clip_image(png, false)?;
    let rot = DynamicImage::ImageRgba8(img).rotate90().to_rgba8();
    let (w, h) = rot.dimensions();
    let out = encode_rgba_to_png(&rot)?;
    Some((out, w as i32, h as i32))
}

/// Lightbox Quick-Edit: Crop normalized rectangle [x0, y0, x1, y1] in 0.0..=1.0
pub fn crop_normalized_png(png: &[u8], x0: f32, y0: f32, x1: f32, y1: f32) -> Option<(Vec<u8>, i32, i32)> {
    let img = decode_clip_image(png, false)?;
    let (w, h) = img.dimensions();
    let lx = ((x0.min(x1).clamp(0.0, 1.0)) * w as f32).round() as u32;
    let ty = ((y0.min(y1).clamp(0.0, 1.0)) * h as f32).round() as u32;
    let rx = ((x0.max(x1).clamp(0.0, 1.0)) * w as f32).round() as u32;
    let by = ((y0.max(y1).clamp(0.0, 1.0)) * h as f32).round() as u32;
    let cw = rx.saturating_sub(lx).max(4).min(w.saturating_sub(lx));
    let ch = by.saturating_sub(ty).max(4).min(h.saturating_sub(ty));
    let cropped = DynamicImage::ImageRgba8(img).crop_imm(lx, ty, cw, ch).to_rgba8();
    let out = encode_rgba_to_png(&cropped)?;
    Some((out, cw as i32, ch as i32))
}

/// Lightbox Quick-Edit: Pixelate / Box-Blur Redact sensitive region
pub fn redact_blur_region_png(png: &[u8], x0: f32, y0: f32, x1: f32, y1: f32) -> Option<(Vec<u8>, i32, i32)> {
    let mut img = decode_clip_image(png, false)?;
    let (w, h) = img.dimensions();
    let lx = ((x0.min(x1).clamp(0.0, 1.0)) * w as f32).round() as u32;
    let ty = ((y0.min(y1).clamp(0.0, 1.0)) * h as f32).round() as u32;
    let rx = ((x0.max(x1).clamp(0.0, 1.0)) * w as f32).round() as u32;
    let by = ((y0.max(y1).clamp(0.0, 1.0)) * h as f32).round() as u32;
    let block = (w.min(h) / 48).clamp(8, 24);
    let mut y = ty;
    while y < by.min(h) {
        let mut x = lx;
        while x < rx.min(w) {
            let (mut sr, mut sg, mut sb, mut sa, mut cnt) = (0u32, 0u32, 0u32, 0u32, 0u32);
            for dy in 0..block {
                if y + dy >= by.min(h) {
                    break;
                }
                for dx in 0..block {
                    if x + dx >= rx.min(w) {
                        break;
                    }
                    let p = img.get_pixel(x + dx, y + dy);
                    sr += p[0] as u32;
                    sg += p[1] as u32;
                    sb += p[2] as u32;
                    sa += p[3] as u32;
                    cnt += 1;
                }
            }
            if let Some(count) = std::num::NonZeroU32::new(cnt) {
                let avg = Rgba([sr, sg, sb, sa].map(|sum| (sum / count) as u8));
                for dy in 0..block {
                    if y + dy >= by.min(h) {
                        break;
                    }
                    for dx in 0..block {
                        if x + dx >= rx.min(w) {
                            break;
                        }
                        img.put_pixel(x + dx, y + dy, avg);
                    }
                }
            }
            x += block;
        }
        y += block;
    }
    let out = encode_rgba_to_png(&img)?;
    Some((out, w as i32, h as i32))
}
