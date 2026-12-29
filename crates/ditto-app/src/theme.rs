use ditto_core::models::{AppThemeMode, BackdropMode};
use ditto_core::settings::{to_wide_null, SettingsManager};
use windows::core::PCWSTR;
use windows::Win32::Foundation::HWND;
use windows::Win32::Graphics::Direct2D::Common::D2D1_COLOR_F;
use windows::Win32::Graphics::Dwm::{
    DwmExtendFrameIntoClientArea, DwmSetWindowAttribute, DWMWA_SYSTEMBACKDROP_TYPE,
    DWMWA_USE_IMMERSIVE_DARK_MODE, DWMWA_WINDOW_CORNER_PREFERENCE, DWMWCP_ROUND,
};
use windows::Win32::System::Registry::{
    RegCloseKey, RegOpenKeyExW, RegQueryValueExW, HKEY, HKEY_CURRENT_USER, KEY_READ,
};
use windows::Win32::UI::Controls::MARGINS;

#[derive(Debug, Clone, Copy)]
pub struct Rgba {
    pub r: f32,
    pub g: f32,
    pub b: f32,
    pub a: f32,
}

impl Rgba {
    pub const fn new(r: f32, g: f32, b: f32, a: f32) -> Self {
        Self { r, g, b, a }
    }

    pub fn from_u8(r: u8, g: u8, b: u8, a: f32) -> Self {
        Self {
            r: r as f32 / 255.0,
            g: g as f32 / 255.0,
            b: b as f32 / 255.0,
            a,
        }
    }

    pub fn with_alpha(self, a: f32) -> Self {
        Self { a, ..self }
    }

    pub fn to_d2d(self) -> D2D1_COLOR_F {
        D2D1_COLOR_F {
            r: self.r,
            g: self.g,
            b: self.b,
            a: self.a,
        }
    }
}

#[derive(Debug, Clone, Copy)]
pub struct FluentTheme {
    pub is_dark: bool,
    pub window_tint: Rgba,
    pub surface_card: Rgba,
    pub surface_card_hover: Rgba,
    pub surface_card_selected: Rgba,
    pub surface_subtle: Rgba,
    pub surface_input: Rgba,
    pub surface_elevated: Rgba,
    pub border_card: Rgba,
    pub divider: Rgba,
    pub text_primary: Rgba,
    pub text_secondary: Rgba,
    pub text_tertiary: Rgba,
    pub text_on_accent: Rgba,
    pub accent: Rgba,
    pub accent_hover: Rgba,
    pub accent_subtle: Rgba,
    pub danger: Rgba,
    pub success: Rgba,
    pub warning: Rgba,
    pub scrollbar_thumb: Rgba,
}

impl FluentTheme {
    pub fn resolve(mode: AppThemeMode, backdrop: BackdropMode) -> Self {
        let is_dark = match mode {
            AppThemeMode::System => SettingsManager::is_system_dark_mode(),
            AppThemeMode::Light => false,
            AppThemeMode::Dark => true,
        };
        let accent = read_windows_accent_color(is_dark);
        let text_on_accent = if (accent.r * 0.299 + accent.g * 0.587 + accent.b * 0.114) > 0.55 {
            Rgba::from_u8(12, 14, 18, 1.0)
        } else {
            Rgba::new(1.0, 1.0, 1.0, 1.0)
        };

        let solid = backdrop == BackdropMode::Solid;
        if is_dark {
            Self {
                is_dark: true,
                window_tint: if solid {
                    Rgba::from_u8(26, 28, 34, 1.0)
                } else {
                    Rgba::from_u8(22, 24, 30, 0.72)
                },
                surface_card: Rgba::from_u8(44, 47, 56, 0.56),
                surface_card_hover: Rgba::from_u8(56, 60, 72, 0.74),
                surface_card_selected: Rgba::from_u8(58, 63, 76, 0.86),
                surface_subtle: Rgba::from_u8(255, 255, 255, 0.06),
                surface_input: Rgba::from_u8(34, 37, 45, 0.82),
                surface_elevated: Rgba::from_u8(36, 39, 48, 0.96),
                border_card: Rgba::new(1.0, 1.0, 1.0, 0.09),
                divider: Rgba::new(1.0, 1.0, 1.0, 0.08),
                text_primary: Rgba::from_u8(245, 247, 250, 1.0),
                text_secondary: Rgba::from_u8(186, 192, 204, 1.0),
                text_tertiary: Rgba::from_u8(136, 143, 158, 1.0),
                text_on_accent,
                accent,
                accent_hover: Rgba::new((accent.r * 1.08).min(1.0), (accent.g * 1.08).min(1.0), (accent.b * 1.08).min(1.0), 1.0),
                accent_subtle: accent.with_alpha(0.16),
                danger: Rgba::from_u8(239, 68, 68, 1.0),
                success: Rgba::from_u8(16, 185, 129, 1.0),
                warning: Rgba::from_u8(245, 158, 11, 1.0),
                scrollbar_thumb: Rgba::new(1.0, 1.0, 1.0, 0.24),
            }
        } else {
            Self {
                is_dark: false,
                window_tint: if solid {
                    Rgba::from_u8(244, 246, 250, 1.0)
                } else {
                    Rgba::from_u8(248, 249, 252, 0.72)
                },
                surface_card: Rgba::from_u8(255, 255, 255, 0.72),
                surface_card_hover: Rgba::from_u8(255, 255, 255, 0.92),
                surface_card_selected: Rgba::from_u8(255, 255, 255, 0.98),
                surface_subtle: Rgba::from_u8(0, 0, 0, 0.045),
                surface_input: Rgba::from_u8(255, 255, 255, 0.88),
                surface_elevated: Rgba::from_u8(252, 253, 255, 0.98),
                border_card: Rgba::new(0.0, 0.0, 0.0, 0.08),
                divider: Rgba::new(0.0, 0.0, 0.0, 0.07),
                text_primary: Rgba::from_u8(24, 27, 34, 1.0),
                text_secondary: Rgba::from_u8(88, 95, 110, 1.0),
                text_tertiary: Rgba::from_u8(130, 138, 154, 1.0),
                text_on_accent,
                accent,
                accent_hover: Rgba::new(accent.r * 0.92, accent.g * 0.92, accent.b * 0.92, 1.0),
                accent_subtle: accent.with_alpha(0.14),
                danger: Rgba::from_u8(220, 38, 38, 1.0),
                success: Rgba::from_u8(5, 150, 105, 1.0),
                warning: Rgba::from_u8(217, 119, 6, 1.0),
                scrollbar_thumb: Rgba::new(0.0, 0.0, 0.0, 0.22),
            }
        }
    }

    pub fn color_tag_tint(&self, tag: &str) -> Option<Rgba> {
        let a = if self.is_dark { 0.14 } else { 0.11 };
        match tag {
            "blue" => Some(Rgba::from_u8(0, 120, 212, a)),
            "green" => Some(Rgba::from_u8(16, 185, 129, a)),
            "amber" => Some(Rgba::from_u8(245, 158, 11, a)),
            "red" => Some(Rgba::from_u8(239, 68, 68, a)),
            "purple" => Some(Rgba::from_u8(168, 85, 247, a)),
            _ => None,
        }
    }

    pub fn color_tag_dot(tag: &str) -> Option<Rgba> {
        match tag {
            "blue" => Some(Rgba::from_u8(0, 120, 212, 1.0)),
            "green" => Some(Rgba::from_u8(16, 185, 129, 1.0)),
            "amber" => Some(Rgba::from_u8(245, 158, 11, 1.0)),
            "red" => Some(Rgba::from_u8(239, 68, 68, 1.0)),
            "purple" => Some(Rgba::from_u8(168, 85, 247, 1.0)),
            _ => None,
        }
    }
}

fn read_windows_accent_color(is_dark: bool) -> Rgba {
    let subkey = to_wide_null("Software\\Microsoft\\Windows\\DWM");
    let value = to_wide_null("AccentColor");
    unsafe {
        let mut hkey = HKEY::default();
        if RegOpenKeyExW(HKEY_CURRENT_USER, PCWSTR(subkey.as_ptr()), 0, KEY_READ, &mut hkey).is_ok() {
            let mut abgr: u32 = 0;
            let mut sz: u32 = 4;
            let ok = RegQueryValueExW(
                hkey,
                PCWSTR(value.as_ptr()),
                None,
                None,
                Some(&mut abgr as *mut u32 as *mut u8),
                Some(&mut sz),
            )
            .is_ok();
            let _ = RegCloseKey(hkey);
            if ok && abgr != 0 {
                let r = (abgr & 0xFF) as u8;
                let g = ((abgr >> 8) & 0xFF) as u8;
                let b = ((abgr >> 16) & 0xFF) as u8;
                return Rgba::from_u8(r, g, b, 1.0);
            }
        }
    }
    if is_dark {
        Rgba::from_u8(0, 224, 200, 1.0)
    } else {
        Rgba::from_u8(0, 120, 212, 1.0)
    }
}

pub fn apply_dwm_backdrop(hwnd: HWND, backdrop: BackdropMode, is_dark: bool) {
    unsafe {
        let dark_val: i32 = if is_dark { 1 } else { 0 };
        let _ = DwmSetWindowAttribute(
            hwnd,
            DWMWA_USE_IMMERSIVE_DARK_MODE,
            &dark_val as *const _ as *const _,
            4,
        );
        let corner = DWMWCP_ROUND;
        let _ = DwmSetWindowAttribute(
            hwnd,
            DWMWA_WINDOW_CORNER_PREFERENCE,
            &corner as *const _ as *const _,
            4,
        );
        // DWM_SYSTEMBACKDROP_TYPE: 1=None, 2=Mica, 3=Acrylic, 4=Tabbed (Mica Alt)
        let bd: i32 = match backdrop {
            BackdropMode::MicaAlt => 4,
            BackdropMode::Mica => 2,
            BackdropMode::Acrylic => 3,
            BackdropMode::Solid => 1,
        };
        let _ = DwmSetWindowAttribute(
            hwnd,
            DWMWA_SYSTEMBACKDROP_TYPE,
            &bd as *const _ as *const _,
            4,
        );
        let margins = MARGINS {
            cxLeftWidth: -1,
            cxRightWidth: -1,
            cyTopHeight: -1,
            cyBottomHeight: -1,
        };
        let _ = DwmExtendFrameIntoClientArea(hwnd, &margins);
    }
}

/// Enables native Windows 11 Dark / Light mode for Win32 popup context menus (uxtheme.dll ordinals 135 & 136)
pub fn enable_dark_mode_menus(is_dark: bool) {
    use windows::Win32::System::LibraryLoader::{GetProcAddress, LoadLibraryW};
    unsafe {
        let wux = to_wide_null("uxtheme.dll");
        if let Ok(hux) = LoadLibraryW(PCWSTR(wux.as_ptr())) {
            // Ordinal 135: SetPreferredAppMode (1=AllowDark, 2=ForceDark, 3=ForceLight)
            if let Some(p135) = GetProcAddress(hux, windows::core::PCSTR(135usize as *const u8)) {
                let f: extern "system" fn(i32) -> i32 = std::mem::transmute(p135);
                f(if is_dark { 2 } else { 3 });
            }
            // Ordinal 136: FlushMenuThemes
            if let Some(p136) = GetProcAddress(hux, windows::core::PCSTR(136usize as *const u8)) {
                let f: extern "system" fn() = std::mem::transmute(p136);
                f();
            }
        }
    }
}

/// Loads crisp 32x32 (big) and 16x16 (small) app icons from Assets\app.ico or embedded resource #1
pub fn load_app_icons() -> (windows::Win32::UI::WindowsAndMessaging::HICON, windows::Win32::UI::WindowsAndMessaging::HICON) {
    use windows::Win32::System::LibraryLoader::GetModuleHandleW;
    use windows::Win32::UI::WindowsAndMessaging::{LoadImageW, HICON, IMAGE_ICON, LR_LOADFROMFILE};
    unsafe {
        if let Ok(exe) = std::env::current_exe() {
            if let Some(dir) = exe.parent() {
                for cand in [dir.join("Assets").join("app.ico"), dir.join("app.ico")] {
                    if cand.exists() {
                        let wp = to_wide_null(&cand.to_string_lossy());
                        let big = LoadImageW(None, PCWSTR(wp.as_ptr()), IMAGE_ICON, 32, 32, LR_LOADFROMFILE)
                            .map(|h| HICON(h.0))
                            .unwrap_or_default();
                        let small = LoadImageW(None, PCWSTR(wp.as_ptr()), IMAGE_ICON, 16, 16, LR_LOADFROMFILE)
                            .map(|h| HICON(h.0))
                            .unwrap_or(big);
                        if !big.is_invalid() {
                            return (big, small);
                        }
                    }
                }
            }
        }
        let hinst = GetModuleHandleW(None).unwrap_or_default();
        let big = LoadImageW(hinst, PCWSTR(std::ptr::without_provenance(1)), IMAGE_ICON, 32, 32, Default::default())
            .map(|h| HICON(h.0))
            .unwrap_or_default();
        let small = LoadImageW(hinst, PCWSTR(std::ptr::without_provenance(1)), IMAGE_ICON, 16, 16, Default::default())
            .map(|h| HICON(h.0))
            .unwrap_or(big);
        (big, small)
    }
}

pub fn apply_window_icons(hwnd: HWND) {
    use windows::Win32::Foundation::{LPARAM, WPARAM};
    use windows::Win32::UI::WindowsAndMessaging::{SendMessageW, ICON_BIG, ICON_SMALL, WM_SETICON};
    let (big, small) = load_app_icons();
    unsafe {
        if !big.is_invalid() {
            let _ = SendMessageW(hwnd, WM_SETICON, WPARAM(ICON_BIG as usize), LPARAM(big.0 as isize));
        }
        if !small.is_invalid() {
            let _ = SendMessageW(hwnd, WM_SETICON, WPARAM(ICON_SMALL as usize), LPARAM(small.0 as isize));
        }
    }
}
