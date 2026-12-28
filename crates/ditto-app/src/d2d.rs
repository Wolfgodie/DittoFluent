use crate::theme::Rgba;
use ditto_core::settings::to_wide_null;
use std::collections::HashMap;
use windows::core::{Interface, PCWSTR};
use windows::Win32::Foundation::HWND;
use windows::Win32::Graphics::Direct2D::Common::{
    D2D1_ALPHA_MODE_PREMULTIPLIED, D2D1_PIXEL_FORMAT, D2D_POINT_2F, D2D_RECT_F,
};
use windows::Win32::Graphics::Direct2D::{
    D2D1CreateFactory, ID2D1Bitmap1, ID2D1Device, ID2D1DeviceContext, ID2D1Factory1,
    ID2D1SolidColorBrush, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
    D2D1_BITMAP_OPTIONS_TARGET, D2D1_BITMAP_PROPERTIES1, D2D1_DEVICE_CONTEXT_OPTIONS_NONE,
    D2D1_DRAW_TEXT_OPTIONS_CLIP, D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT,
    D2D1_FACTORY_TYPE_SINGLE_THREADED, D2D1_INTERPOLATION_MODE_LINEAR, D2D1_ROUNDED_RECT,
};
use windows::Win32::Graphics::Direct3D::{
    D3D_DRIVER_TYPE_HARDWARE, D3D_DRIVER_TYPE_WARP, D3D_FEATURE_LEVEL_11_0,
};
use windows::Win32::Graphics::Direct3D11::{
    D3D11CreateDevice, ID3D11Device, D3D11_CREATE_DEVICE_BGRA_SUPPORT, D3D11_SDK_VERSION,
};
use windows::Win32::Graphics::DirectComposition::{
    DCompositionCreateDevice, IDCompositionDevice, IDCompositionTarget, IDCompositionVisual,
};
use windows::Win32::Graphics::DirectWrite::{
    DWriteCreateFactory, IDWriteFactory, IDWriteTextFormat, DWRITE_FACTORY_TYPE_SHARED,
    DWRITE_FONT_STRETCH_NORMAL, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_WEIGHT_BOLD,
    DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
    DWRITE_PARAGRAPH_ALIGNMENT_NEAR, DWRITE_TEXT_ALIGNMENT_CENTER, DWRITE_TEXT_ALIGNMENT_LEADING,
    DWRITE_TEXT_ALIGNMENT_TRAILING, DWRITE_TRIMMING, DWRITE_TRIMMING_GRANULARITY_CHARACTER,
    DWRITE_WORD_WRAPPING_NO_WRAP, DWRITE_WORD_WRAPPING_WRAP,
};
use windows::Win32::Graphics::Dxgi::Common::{
    DXGI_ALPHA_MODE_PREMULTIPLIED, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_SAMPLE_DESC,
};
use windows::Win32::Graphics::Dxgi::{
    CreateDXGIFactory2, IDXGIDevice, IDXGIFactory2, IDXGISurface, IDXGISwapChain1,
    DXGI_CREATE_FACTORY_FLAGS, DXGI_PRESENT, DXGI_SCALING_STRETCH, DXGI_SWAP_CHAIN_DESC1,
    DXGI_SWAP_CHAIN_FLAG, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, DXGI_USAGE_RENDER_TARGET_OUTPUT,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
pub enum FontKind {
    Regular,
    SemiBold,
    Bold,
    Mono,
    Icon,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum HAlign {
    Left,
    Center,
    Right,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum VAlign {
    Top,
    Center,
}

pub struct D2dSurface {
    _d3d: ID3D11Device,
    _d2d_factory: ID2D1Factory1,
    _d2d_device: ID2D1Device,
    pub ctx: ID2D1DeviceContext,
    pub dwrite: IDWriteFactory,
    swap_chain: IDXGISwapChain1,
    dcomp: IDCompositionDevice,
    _target: IDCompositionTarget,
    _visual: IDCompositionVisual,
    brush: ID2D1SolidColorBrush,
    fonts: HashMap<(FontKind, u32, bool), IDWriteTextFormat>,
    bitmaps: HashMap<i64, ID2D1Bitmap1>,
    width_px: u32,
    height_px: u32,
    dpi: f32,
}

impl D2dSurface {
    pub fn new(hwnd: HWND, width_px: u32, height_px: u32, dpi: f32) -> Result<Self, String> {
        let w = width_px.max(1);
        let h = height_px.max(1);
        unsafe {
            let mut d3d_opt: Option<ID3D11Device> = None;
            let levels = [D3D_FEATURE_LEVEL_11_0];
            let hr = D3D11CreateDevice(
                None,
                D3D_DRIVER_TYPE_HARDWARE,
                None,
                D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                Some(&levels),
                D3D11_SDK_VERSION,
                Some(&mut d3d_opt),
                None,
                None,
            );
            if hr.is_err() {
                D3D11CreateDevice(
                    None,
                    D3D_DRIVER_TYPE_WARP,
                    None,
                    D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                    Some(&levels),
                    D3D11_SDK_VERSION,
                    Some(&mut d3d_opt),
                    None,
                    None,
                )
                .map_err(|e| format!("D3D11CreateDevice failed: {}", e))?;
            }
            let d3d = d3d_opt.ok_or("D3D11 device missing")?;
            let dxgi_dev: IDXGIDevice = d3d.cast().map_err(|e| e.to_string())?;
            let dxgi_factory: IDXGIFactory2 = CreateDXGIFactory2(DXGI_CREATE_FACTORY_FLAGS(0)).map_err(|e| e.to_string())?;

            let desc = DXGI_SWAP_CHAIN_DESC1 {
                Width: w,
                Height: h,
                Format: DXGI_FORMAT_B8G8R8A8_UNORM,
                Stereo: false.into(),
                SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
                BufferUsage: DXGI_USAGE_RENDER_TARGET_OUTPUT,
                BufferCount: 2,
                Scaling: DXGI_SCALING_STRETCH,
                SwapEffect: DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL,
                AlphaMode: DXGI_ALPHA_MODE_PREMULTIPLIED,
                Flags: 0,
            };
            let swap_chain = dxgi_factory
                .CreateSwapChainForComposition(&d3d, &desc, None)
                .map_err(|e| format!("CreateSwapChainForComposition failed: {}", e))?;

            let d2d_factory: ID2D1Factory1 =
                D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, None).map_err(|e| e.to_string())?;
            let d2d_device = d2d_factory.CreateDevice(&dxgi_dev).map_err(|e| e.to_string())?;
            let ctx = d2d_device
                .CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE)
                .map_err(|e| e.to_string())?;
            let dwrite: IDWriteFactory =
                DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED).map_err(|e| e.to_string())?;

            let dcomp: IDCompositionDevice = DCompositionCreateDevice(&dxgi_dev).map_err(|e| e.to_string())?;
            let target = dcomp.CreateTargetForHwnd(hwnd, true).map_err(|e| e.to_string())?;
            let visual = dcomp.CreateVisual().map_err(|e| e.to_string())?;
            visual.SetContent(&swap_chain).map_err(|e| e.to_string())?;
            target.SetRoot(&visual).map_err(|e| e.to_string())?;
            dcomp.Commit().map_err(|e| e.to_string())?;

            let brush = ctx
                .CreateSolidColorBrush(&Rgba::new(1.0, 1.0, 1.0, 1.0).to_d2d(), None)
                .map_err(|e| e.to_string())?;

            let mut surf = Self {
                _d3d: d3d,
                _d2d_factory: d2d_factory,
                _d2d_device: d2d_device,
                ctx,
                dwrite,
                swap_chain,
                dcomp,
                _target: target,
                _visual: visual,
                brush,
                fonts: HashMap::new(),
                bitmaps: HashMap::new(),
                width_px: w,
                height_px: h,
                dpi,
            };
            surf.bind_backbuffer()?;
            Ok(surf)
        }
    }

    fn bind_backbuffer(&mut self) -> Result<(), String> {
        unsafe {
            self.ctx.SetTarget(None);
            let surface: IDXGISurface = self.swap_chain.GetBuffer(0).map_err(|e| e.to_string())?;
            let props = D2D1_BITMAP_PROPERTIES1 {
                pixelFormat: D2D1_PIXEL_FORMAT {
                    format: DXGI_FORMAT_B8G8R8A8_UNORM,
                    alphaMode: D2D1_ALPHA_MODE_PREMULTIPLIED,
                },
                dpiX: self.dpi,
                dpiY: self.dpi,
                bitmapOptions: D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                ..Default::default()
            };
            let bmp = self
                .ctx
                .CreateBitmapFromDxgiSurface(&surface, Some(&props))
                .map_err(|e| e.to_string())?;
            self.ctx.SetTarget(&bmp);
            self.ctx.SetDpi(self.dpi, self.dpi);
            self.ctx.SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
            Ok(())
        }
    }

    pub fn resize(&mut self, width_px: u32, height_px: u32, dpi: f32) {
        let w = width_px.max(1);
        let h = height_px.max(1);
        if w == self.width_px && h == self.height_px && (dpi - self.dpi).abs() < 0.1 {
            return;
        }
        unsafe {
            self.ctx.SetTarget(None);
            if self.swap_chain.ResizeBuffers(2, w, h, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_SWAP_CHAIN_FLAG(0)).is_ok() {
                self.width_px = w;
                self.height_px = h;
                self.dpi = dpi;
                let _ = self.bind_backbuffer();
                let _ = self.dcomp.Commit();
            } else {
                let _ = self.bind_backbuffer();
            }
        }
    }

    pub fn clear_bitmap_cache(&mut self) {
        self.bitmaps.clear();
    }

    pub fn upload_rgba_bitmap(&mut self, key: i64, w: u32, h: u32, rgba: &[u8]) {
        if w == 0 || h == 0 || rgba.len() < (w * h * 4) as usize {
            return;
        }
        // Convert RGBA -> premultiplied BGRA for Direct2D
        let mut bgra = vec![0u8; (w * h * 4) as usize];
        for i in 0..(w * h) as usize {
            let r = rgba[i * 4] as u32;
            let g = rgba[i * 4 + 1] as u32;
            let b = rgba[i * 4 + 2] as u32;
            let a = rgba[i * 4 + 3] as u32;
            bgra[i * 4] = ((b * a) / 255) as u8;
            bgra[i * 4 + 1] = ((g * a) / 255) as u8;
            bgra[i * 4 + 2] = ((r * a) / 255) as u8;
            bgra[i * 4 + 3] = a as u8;
        }
        let props = D2D1_BITMAP_PROPERTIES1 {
            pixelFormat: D2D1_PIXEL_FORMAT {
                format: DXGI_FORMAT_B8G8R8A8_UNORM,
                alphaMode: D2D1_ALPHA_MODE_PREMULTIPLIED,
            },
            dpiX: 96.0,
            dpiY: 96.0,
            ..Default::default()
        };
        let size = windows::Win32::Graphics::Direct2D::Common::D2D_SIZE_U { width: w, height: h };
        unsafe {
            if let Ok(bmp) = self.ctx.CreateBitmap(size, Some(bgra.as_ptr() as *const _), w * 4, &props) {
                if self.bitmaps.len() > 80 {
                    self.bitmaps.clear();
                }
                self.bitmaps.insert(key, bmp);
            }
        }
    }

    pub fn has_bitmap(&self, key: i64) -> bool {
        self.bitmaps.contains_key(&key)
    }

    pub fn draw_bitmap(&self, key: i64, rect: D2D_RECT_F, radius: f32) {
        let Some(bmp) = self.bitmaps.get(&key) else {
            return;
        };
        unsafe {
            if radius > 0.5 {
                let _ = radius;
            }
            self.ctx.DrawBitmap(
                bmp,
                Some(&rect),
                1.0,
                D2D1_INTERPOLATION_MODE_LINEAR,
                None,
                None,
            );
        }
    }

    pub fn begin_draw(&self, clear_color: Rgba) {
        unsafe {
            self.ctx.BeginDraw();
            self.ctx.Clear(Some(&clear_color.to_d2d()));
        }
    }

    pub fn end_draw(&self) -> bool {
        unsafe {
            let end_res = self.ctx.EndDraw(None, None);
            let pres_res = self.swap_chain.Present(1, DXGI_PRESENT(0));
            if let Err(e) = end_res {
                let code = e.code().0 as u32;
                if code == 0x8899_000C /* D2DERR_RECREATE_TARGET */ {
                    return false;
                }
            }
            let pres_code = pres_res.0 as u32;
            if pres_code == 0x887A_0005 /* DXGI_ERROR_DEVICE_REMOVED */
                || pres_code == 0x887A_0007 /* DXGI_ERROR_DEVICE_RESET */
            {
                return false;
            }
            true
        }
    }

    pub fn fill_rounded_rect(&self, rect: D2D_RECT_F, radius: f32, color: Rgba) {
        unsafe {
            self.brush.SetColor(&color.to_d2d());
            let rr = D2D1_ROUNDED_RECT { rect, radiusX: radius, radiusY: radius };
            self.ctx.FillRoundedRectangle(&rr, &self.brush);
        }
    }

    pub fn stroke_rounded_rect(&self, rect: D2D_RECT_F, radius: f32, width: f32, color: Rgba) {
        unsafe {
            self.brush.SetColor(&color.to_d2d());
            let rr = D2D1_ROUNDED_RECT { rect, radiusX: radius, radiusY: radius };
            self.ctx.DrawRoundedRectangle(&rr, &self.brush, width, None);
        }
    }

    pub fn draw_line(&self, x0: f32, y0: f32, x1: f32, y1: f32, width: f32, color: Rgba) {
        unsafe {
            self.brush.SetColor(&color.to_d2d());
            self.ctx.DrawLine(D2D_POINT_2F { x: x0, y: y0 }, D2D_POINT_2F { x: x1, y: y1 }, &self.brush, width, None);
        }
    }

    pub fn push_clip(&self, rect: D2D_RECT_F) {
        unsafe {
            self.ctx.PushAxisAlignedClip(&rect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
        }
    }

    pub fn pop_clip(&self) {
        unsafe {
            self.ctx.PopAxisAlignedClip();
        }
    }

    fn get_font(&mut self, kind: FontKind, size_px: f32, wrap: bool) -> Option<IDWriteTextFormat> {
        let key = (kind, (size_px * 10.0) as u32, wrap);
        if let Some(f) = self.fonts.get(&key) {
            return Some(f.clone());
        }
        let (family, weight) = match kind {
            FontKind::Regular => ("Segoe UI Variable Text", DWRITE_FONT_WEIGHT_NORMAL),
            FontKind::SemiBold => ("Segoe UI Variable Text", DWRITE_FONT_WEIGHT_SEMI_BOLD),
            FontKind::Bold => ("Segoe UI Variable Display", DWRITE_FONT_WEIGHT_BOLD),
            FontKind::Mono => ("Cascadia Mono", DWRITE_FONT_WEIGHT_NORMAL),
            FontKind::Icon => ("Segoe Fluent Icons", DWRITE_FONT_WEIGHT_NORMAL),
        };
        let wfam = to_wide_null(family);
        let wloc = to_wide_null("en-us");
        unsafe {
            let fmt = self
                .dwrite
                .CreateTextFormat(
                    PCWSTR(wfam.as_ptr()),
                    None,
                    weight,
                    DWRITE_FONT_STYLE_NORMAL,
                    DWRITE_FONT_STRETCH_NORMAL,
                    size_px,
                    PCWSTR(wloc.as_ptr()),
                )
                .ok()?;
            let _ = fmt.SetWordWrapping(if wrap { DWRITE_WORD_WRAPPING_WRAP } else { DWRITE_WORD_WRAPPING_NO_WRAP });
            if !wrap {
                if let Ok(ellipsis) = self.dwrite.CreateEllipsisTrimmingSign(&fmt) {
                    let trim = DWRITE_TRIMMING {
                        granularity: DWRITE_TRIMMING_GRANULARITY_CHARACTER,
                        delimiter: 0,
                        delimiterCount: 0,
                    };
                    let _ = fmt.SetTrimming(&trim, &ellipsis);
                }
            }
            self.fonts.insert(key, fmt.clone());
            Some(fmt)
        }
    }

    pub fn draw_text(
        &mut self,
        text: &str,
        rect: D2D_RECT_F,
        kind: FontKind,
        size: f32,
        color: Rgba,
        halign: HAlign,
        valign: VAlign,
        wrap: bool,
    ) {
        if text.is_empty() || rect.right <= rect.left || rect.bottom <= rect.top {
            return;
        }
        let Some(fmt) = self.get_font(kind, size, wrap) else {
            return;
        };
        let utf16: Vec<u16> = text.encode_utf16().collect();
        unsafe {
            let _ = fmt.SetTextAlignment(match halign {
                HAlign::Left => DWRITE_TEXT_ALIGNMENT_LEADING,
                HAlign::Center => DWRITE_TEXT_ALIGNMENT_CENTER,
                HAlign::Right => DWRITE_TEXT_ALIGNMENT_TRAILING,
            });
            let _ = fmt.SetParagraphAlignment(match valign {
                VAlign::Top => DWRITE_PARAGRAPH_ALIGNMENT_NEAR,
                VAlign::Center => DWRITE_PARAGRAPH_ALIGNMENT_CENTER,
            });
            self.brush.SetColor(&color.to_d2d());
            self.ctx.DrawText(
                &utf16,
                &fmt,
                &rect,
                &self.brush,
                D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT,
                windows::Win32::Graphics::DirectWrite::DWRITE_MEASURING_MODE_NATURAL,
            );
        }
    }
}

pub fn rect(x: f32, y: f32, w: f32, h: f32) -> D2D_RECT_F {
    D2D_RECT_F { left: x, top: y, right: x + w, bottom: y + h }
}

pub fn pt_in_rect(px: f32, py: f32, r: D2D_RECT_F) -> bool {
    px >= r.left && px <= r.right && py >= r.top && py <= r.bottom
}
