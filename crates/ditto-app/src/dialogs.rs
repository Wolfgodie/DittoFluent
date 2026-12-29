use ditto_core::settings::to_wide_null;
use std::path::PathBuf;
use windows::core::{PCWSTR, PWSTR};
use windows::Win32::Foundation::{HWND, LPARAM, LRESULT, RECT, WPARAM};
use windows::Win32::Graphics::Dwm::{
    DwmSetWindowAttribute, DWMWA_USE_IMMERSIVE_DARK_MODE, DWMWA_WINDOW_CORNER_PREFERENCE,
    DWMWCP_ROUND,
};
use windows::Win32::Graphics::Gdi::{
    CreateFontW, CreateSolidBrush, DeleteObject, GetStockObject, SetBkColor, SetTextColor,
    DEFAULT_GUI_FONT, HBRUSH, HFONT,
};
use windows::Win32::System::Com::{CoCreateInstance, CoTaskMemFree, CLSCTX_ALL};
use windows::Win32::System::LibraryLoader::GetModuleHandleW;
use windows::Win32::UI::Controls::Dialogs::{
    GetOpenFileNameW, GetSaveFileNameW, OFN_FILEMUSTEXIST, OFN_OVERWRITEPROMPT, OFN_PATHMUSTEXIST,
    OPENFILENAMEW,
};
use windows::Win32::UI::HiDpi::GetDpiForWindow;
use windows::Win32::UI::Input::KeyboardAndMouse::{EnableWindow, SetFocus};
use windows::Win32::UI::Shell::{FileOpenDialog, IFileDialog, FOS_PICKFOLDERS, SIGDN_FILESYSPATH};
use windows::Win32::UI::WindowsAndMessaging::{
    CreateWindowExW, DefWindowProcW, DestroyWindow, DispatchMessageW, GetMessageW,
    GetWindowLongPtrW, GetWindowRect, GetWindowTextLengthW, GetWindowTextW, IsDialogMessageW,
    IsWindow, MessageBoxW, RegisterClassExW, SendMessageW, SetForegroundWindow, SetWindowLongPtrW,
    SetWindowPos, ShowWindow, TranslateMessage, BS_DEFPUSHBUTTON, BS_PUSHBUTTON, CS_HREDRAW,
    CS_VREDRAW, ES_AUTOHSCROLL, ES_AUTOVSCROLL, ES_MULTILINE, ES_WANTRETURN, GWLP_USERDATA, HMENU,
    HWND_TOPMOST, MB_ICONINFORMATION, MB_OK, MSG, SWP_NOSIZE, SW_SHOW, WINDOW_STYLE, WM_CLOSE,
    WM_COMMAND, WM_CTLCOLORBTN, WM_CTLCOLOREDIT, WM_CTLCOLORSTATIC, WM_DESTROY, WM_SETFONT,
    WNDCLASSEXW, WS_BORDER, WS_CAPTION, WS_CHILD, WS_EX_DLGMODALFRAME, WS_EX_TOPMOST, WS_POPUP,
    WS_SYSMENU, WS_TABSTOP, WS_VISIBLE, WS_VSCROLL,
};

pub fn pick_folder(owner: HWND, title: &str) -> Option<PathBuf> {
    unsafe {
        let dialog: IFileDialog = CoCreateInstance(&FileOpenDialog, None, CLSCTX_ALL).ok()?;
        let mut opts = dialog.GetOptions().ok()?;
        opts |= FOS_PICKFOLDERS;
        dialog.SetOptions(opts).ok()?;
        let wtitle = to_wide_null(title);
        let _ = dialog.SetTitle(PCWSTR(wtitle.as_ptr()));
        dialog.Show(owner).ok()?;
        let item = dialog.GetResult().ok()?;
        let pw = item.GetDisplayName(SIGDN_FILESYSPATH).ok()?;
        let path_str = pw.to_string().ok()?;
        CoTaskMemFree(Some(pw.0 as _));
        Some(PathBuf::from(path_str))
    }
}

pub fn pick_open_file(owner: HWND, filter_pairs: &[(&str, &str)], title: &str) -> Option<PathBuf> {
    let mut filter_w: Vec<u16> = Vec::new();
    for (desc, pat) in filter_pairs {
        filter_w.extend(desc.encode_utf16());
        filter_w.push(0);
        filter_w.extend(pat.encode_utf16());
        filter_w.push(0);
    }
    filter_w.push(0);
    let mut file_buf = vec![0u16; 1024];
    let wtitle = to_wide_null(title);
    let mut ofn = OPENFILENAMEW {
        lStructSize: std::mem::size_of::<OPENFILENAMEW>() as u32,
        hwndOwner: owner,
        lpstrFilter: PCWSTR(filter_w.as_ptr()),
        lpstrFile: PWSTR(file_buf.as_mut_ptr()),
        nMaxFile: file_buf.len() as u32,
        lpstrTitle: PCWSTR(wtitle.as_ptr()),
        Flags: OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST,
        ..Default::default()
    };
    unsafe {
        if GetOpenFileNameW(&mut ofn).as_bool() {
            let end = file_buf.iter().position(|&c| c == 0).unwrap_or(file_buf.len());
            Some(PathBuf::from(String::from_utf16_lossy(&file_buf[..end])))
        } else {
            None
        }
    }
}

pub fn pick_save_file(
    owner: HWND,
    default_name: &str,
    filter_pairs: &[(&str, &str)],
    def_ext: &str,
) -> Option<PathBuf> {
    let mut filter_w: Vec<u16> = Vec::new();
    for (desc, pat) in filter_pairs {
        filter_w.extend(desc.encode_utf16());
        filter_w.push(0);
        filter_w.extend(pat.encode_utf16());
        filter_w.push(0);
    }
    filter_w.push(0);
    let mut file_buf = vec![0u16; 1024];
    for (i, u) in default_name.encode_utf16().enumerate().take(1020) {
        file_buf[i] = u;
    }
    let wext = to_wide_null(def_ext);
    let mut ofn = OPENFILENAMEW {
        lStructSize: std::mem::size_of::<OPENFILENAMEW>() as u32,
        hwndOwner: owner,
        lpstrFilter: PCWSTR(filter_w.as_ptr()),
        lpstrFile: PWSTR(file_buf.as_mut_ptr()),
        nMaxFile: file_buf.len() as u32,
        lpstrDefExt: PCWSTR(wext.as_ptr()),
        Flags: OFN_OVERWRITEPROMPT | OFN_PATHMUSTEXIST,
        ..Default::default()
    };
    unsafe {
        if GetSaveFileNameW(&mut ofn).as_bool() {
            let end = file_buf.iter().position(|&c| c == 0).unwrap_or(file_buf.len());
            Some(PathBuf::from(String::from_utf16_lossy(&file_buf[..end])))
        } else {
            None
        }
    }
}

#[allow(dead_code)]
pub fn show_info_box(owner: HWND, title: &str, body: &str) {
    let wt = to_wide_null(title);
    let wb = to_wide_null(body);
    unsafe {
        let _ = MessageBoxW(
            owner,
            PCWSTR(wb.as_ptr()),
            PCWSTR(wt.as_ptr()),
            MB_OK | MB_ICONINFORMATION,
        );
    }
}

#[derive(Debug, Clone)]
pub struct TextDialogResult {
    pub action: DialogAction,
    pub field1: String,
    pub field2: String,
    pub field3: String,
    pub body: String,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum DialogAction {
    Cancelled,
    Primary,
    Secondary,
}

struct ModalState {
    dark: bool,
    bg_brush: HBRUSH,
    edit_brush: HBRUSH,
    edit1: HWND,
    edit2: HWND,
    edit3: HWND,
    body_edit: HWND,
    result: std::cell::Cell<Option<TextDialogResult>>,
    done: std::cell::Cell<bool>,
}

const ID_PRIMARY: usize = 1001;
const ID_SECONDARY: usize = 1002;
const ID_CANCEL: usize = 1003;
const ID_WIN_CANCEL: usize = 2; // IDCANCEL emitted by IsDialogMessageW on Esc

fn read_hwnd_text(h: HWND) -> String {
    if h.0.is_null() {
        return String::new();
    }
    unsafe {
        let len = GetWindowTextLengthW(h);
        if len <= 0 {
            return String::new();
        }
        let mut buf = vec![0u16; (len + 1) as usize];
        let got = GetWindowTextW(h, &mut buf);
        String::from_utf16_lossy(&buf[..got as usize])
    }
}

#[allow(clippy::too_many_arguments)]
pub fn show_text_modal(
    owner: HWND,
    dark: bool,
    window_title: &str,
    label1: Option<&str>,
    init1: &str,
    label2: Option<&str>,
    init2: &str,
    body_label: Option<&str>,
    init_body: &str,
    primary_btn: &str,
    secondary_btn: Option<&str>,
) -> TextDialogResult {
    show_text_modal_4(
        owner,
        dark,
        window_title,
        label1,
        init1,
        label2,
        init2,
        None,
        "",
        body_label,
        init_body,
        primary_btn,
        secondary_btn,
    )
}

/// Reusable dark/light-aware, DPI-scaled native modal dialog with full Tab/Esc/Enter support.
#[allow(clippy::too_many_arguments)]
pub fn show_text_modal_4(
    owner: HWND,
    dark: bool,
    window_title: &str,
    label1: Option<&str>,
    init1: &str,
    label2: Option<&str>,
    init2: &str,
    label3: Option<&str>,
    init3: &str,
    body_label: Option<&str>,
    init_body: &str,
    primary_btn: &str,
    secondary_btn: Option<&str>,
) -> TextDialogResult {
    unsafe {
        let hinst = GetModuleHandleW(None).unwrap_or_default();
        let cls_name = to_wide_null("DittoFluentModalDlg");
        let wc = WNDCLASSEXW {
            cbSize: std::mem::size_of::<WNDCLASSEXW>() as u32,
            style: CS_HREDRAW | CS_VREDRAW,
            lpfnWndProc: Some(modal_wnd_proc),
            hInstance: hinst.into(),
            lpszClassName: PCWSTR(cls_name.as_ptr()),
            ..Default::default()
        };
        let _ = RegisterClassExW(&wc);

        let dpi = if !owner.0.is_null() && IsWindow(owner).as_bool() {
            GetDpiForWindow(owner).max(96) as i32
        } else {
            96
        };
        let s = |v: i32| -> i32 { (v * dpi + 48) / 96 };

        let has_body = body_label.is_some();
        let w = s(492);
        let h = s(
            98 + if label1.is_some() { 60 } else { 0 }
                + if label2.is_some() { 60 } else { 0 }
                + if label3.is_some() { 60 } else { 0 }
                + if has_body { 215 } else { 0 },
        );

        let mut x = s(220);
        let mut y = s(160);
        if !owner.0.is_null() && IsWindow(owner).as_bool() {
            let mut rc = RECT::default();
            if GetWindowRect(owner, &mut rc).is_ok() {
                x = rc.left + ((rc.right - rc.left) - w) / 2;
                y = rc.top + ((rc.bottom - rc.top) - h) / 2;
            }
        }

        let wtitle = to_wide_null(window_title);
        let hwnd = CreateWindowExW(
            WS_EX_DLGMODALFRAME | WS_EX_TOPMOST,
            PCWSTR(cls_name.as_ptr()),
            PCWSTR(wtitle.as_ptr()),
            WS_POPUP | WS_CAPTION | WS_SYSMENU,
            x.max(24),
            y.max(24),
            w,
            h,
            owner,
            None,
            hinst,
            None,
        )
        .unwrap_or_default();

        if hwnd.0.is_null() {
            return TextDialogResult {
                action: DialogAction::Cancelled,
                field1: String::new(),
                field2: String::new(),
                field3: String::new(),
                body: String::new(),
            };
        }

        let dark_i: i32 = if dark { 1 } else { 0 };
        crate::theme::apply_window_icons(hwnd);
        let _ = DwmSetWindowAttribute(
            hwnd,
            DWMWA_USE_IMMERSIVE_DARK_MODE,
            &dark_i as *const _ as *const _,
            4,
        );
        let corner = DWMWCP_ROUND;
        let _ = DwmSetWindowAttribute(
            hwnd,
            DWMWA_WINDOW_CORNER_PREFERENCE,
            &corner as *const _ as *const _,
            4,
        );

        let bg_brush = CreateSolidBrush(windows::Win32::Foundation::COLORREF(if dark {
            0x0024_201C
        } else {
            0x00FA_F8F6
        }));
        let edit_brush = CreateSolidBrush(windows::Win32::Foundation::COLORREF(if dark {
            0x0030_2B26
        } else {
            0x00FF_FFFF
        }));

        let font_name = to_wide_null("Segoe UI");
        let hfont = CreateFontW(
            -s(15),
            0,
            0,
            0,
            400,
            0,
            0,
            0,
            0,
            0,
            0,
            5,
            0,
            PCWSTR(font_name.as_ptr()),
        );
        let font_to_use = if hfont.0.is_null() {
            HFONT(GetStockObject(DEFAULT_GUI_FONT).0)
        } else {
            hfont
        };

        let apply_font = |ctrl: HWND| {
            let _ = SendMessageW(ctrl, WM_SETFONT, WPARAM(font_to_use.0 as usize), LPARAM(1));
        };

        let pad_x = s(18);
        let inner_w = w - s(52);
        let mut cy = s(14);
        let mut edit1 = HWND::default();
        let mut edit2 = HWND::default();
        let mut edit3 = HWND::default();
        let mut body_edit = HWND::default();
        let mut first_focus = HWND::default();

        let cls_static = to_wide_null("STATIC");
        let cls_edit = to_wide_null("EDIT");
        let cls_btn = to_wide_null("BUTTON");

        let make_single_line = |lbl: &str, init: &str, cy_ref: &mut i32, first: &mut HWND| -> HWND {
            let wl = to_wide_null(lbl);
            let st = CreateWindowExW(
                Default::default(),
                PCWSTR(cls_static.as_ptr()),
                PCWSTR(wl.as_ptr()),
                WS_CHILD | WS_VISIBLE,
                pad_x,
                *cy_ref,
                inner_w,
                s(20),
                hwnd,
                None,
                hinst,
                None,
            )
            .unwrap_or_default();
            apply_font(st);
            *cy_ref += s(22);
            let wi = to_wide_null(init);
            let ed = CreateWindowExW(
                Default::default(),
                PCWSTR(cls_edit.as_ptr()),
                PCWSTR(wi.as_ptr()),
                WS_CHILD | WS_VISIBLE | WS_BORDER | WS_TABSTOP | WINDOW_STYLE(ES_AUTOHSCROLL as u32),
                pad_x,
                *cy_ref,
                inner_w,
                s(28),
                hwnd,
                None,
                hinst,
                None,
            )
            .unwrap_or_default();
            apply_font(ed);
            *cy_ref += s(38);
            if first.0.is_null() {
                *first = ed;
            }
            ed
        };

        if let Some(lbl) = label1 {
            edit1 = make_single_line(lbl, init1, &mut cy, &mut first_focus);
        }
        if let Some(lbl) = label2 {
            edit2 = make_single_line(lbl, init2, &mut cy, &mut first_focus);
        }
        if let Some(lbl) = label3 {
            edit3 = make_single_line(lbl, init3, &mut cy, &mut first_focus);
        }

        if let Some(lbl) = body_label {
            let wl = to_wide_null(lbl);
            let st = CreateWindowExW(
                Default::default(),
                PCWSTR(cls_static.as_ptr()),
                PCWSTR(wl.as_ptr()),
                WS_CHILD | WS_VISIBLE,
                pad_x,
                cy,
                inner_w,
                s(20),
                hwnd,
                None,
                hinst,
                None,
            )
            .unwrap_or_default();
            apply_font(st);
            cy += s(22);
            let crlf = init_body.replace("\r\n", "\n").replace('\n', "\r\n");
            let wi = to_wide_null(&crlf);
            body_edit = CreateWindowExW(
                Default::default(),
                PCWSTR(cls_edit.as_ptr()),
                PCWSTR(wi.as_ptr()),
                WS_CHILD
                    | WS_VISIBLE
                    | WS_BORDER
                    | WS_TABSTOP
                    | WS_VSCROLL
                    | WINDOW_STYLE((ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN) as u32),
                pad_x,
                cy,
                inner_w,
                s(178),
                hwnd,
                None,
                hinst,
                None,
            )
            .unwrap_or_default();
            apply_font(body_edit);
            cy += s(190);
            if first_focus.0.is_null() {
                first_focus = body_edit;
            }
        }

        // Action buttons right-aligned
        let mut bx = w - s(34);
        let btn_h = s(30);
        let wcancel = to_wide_null("Cancel");
        bx -= s(86);
        let b_cancel = CreateWindowExW(
            Default::default(),
            PCWSTR(cls_btn.as_ptr()),
            PCWSTR(wcancel.as_ptr()),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | WINDOW_STYLE(BS_PUSHBUTTON as u32),
            bx,
            cy + s(4),
            s(86),
            btn_h,
            hwnd,
            HMENU(ID_CANCEL as _),
            hinst,
            None,
        )
        .unwrap_or_default();
        apply_font(b_cancel);

        if let Some(sec) = secondary_btn {
            let wsec = to_wide_null(sec);
            bx -= s(96);
            let b_sec = CreateWindowExW(
                Default::default(),
                PCWSTR(cls_btn.as_ptr()),
                PCWSTR(wsec.as_ptr()),
                WS_CHILD | WS_VISIBLE | WS_TABSTOP | WINDOW_STYLE(BS_PUSHBUTTON as u32),
                bx,
                cy + s(4),
                s(88),
                btn_h,
                hwnd,
                HMENU(ID_SECONDARY as _),
                hinst,
                None,
            )
            .unwrap_or_default();
            apply_font(b_sec);
        }

        let wpri = to_wide_null(primary_btn);
        bx -= s(108);
        let b_pri = CreateWindowExW(
            Default::default(),
            PCWSTR(cls_btn.as_ptr()),
            PCWSTR(wpri.as_ptr()),
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | WINDOW_STYLE(BS_DEFPUSHBUTTON as u32),
            bx,
            cy + s(4),
            s(100),
            btn_h,
            hwnd,
            HMENU(ID_PRIMARY as _),
            hinst,
            None,
        )
        .unwrap_or_default();
        apply_font(b_pri);

        let state = Box::new(ModalState {
            dark,
            bg_brush,
            edit_brush,
            edit1,
            edit2,
            edit3,
            body_edit,
            result: std::cell::Cell::new(None),
            done: std::cell::Cell::new(false),
        });
        let state_ptr = &*state as *const ModalState;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, state_ptr as isize);

        if !owner.0.is_null() {
            let _ = EnableWindow(owner, false);
        }
        let _ = SetWindowPos(hwnd, HWND_TOPMOST, x.max(24), y.max(24), 0, 0, SWP_NOSIZE);
        let _ = ShowWindow(hwnd, SW_SHOW);
        if !first_focus.0.is_null() {
            let _ = SetFocus(first_focus);
        }

        let mut msg = MSG::default();
        while !state.done.get() {
            let status = GetMessageW(&mut msg, HWND::default(), 0, 0).0;
            if status <= 0 {
                if status == 0 {
                    windows::Win32::UI::WindowsAndMessaging::PostQuitMessage(msg.wParam.0 as i32);
                }
                if !state.done.get() {
                    SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                    let _ = DestroyWindow(hwnd);
                }
                break;
            }
            // GetMessageW may itself dispatch a synchronous destruction.
            if state.done.get() {
                let _ = TranslateMessage(&msg);
                DispatchMessageW(&msg);
                break;
            }
            if !IsDialogMessageW(hwnd, &msg).as_bool() {
                let _ = TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }

        if !owner.0.is_null() && IsWindow(owner).as_bool() {
            let _ = EnableWindow(owner, true);
            let _ = SetForegroundWindow(owner);
        }
        let _ = DeleteObject(bg_brush);
        let _ = DeleteObject(edit_brush);
        if !hfont.0.is_null() {
            let _ = DeleteObject(hfont);
        }

        state.result.take().unwrap_or(TextDialogResult {
            action: DialogAction::Cancelled,
            field1: String::new(),
            field2: String::new(),
            field3: String::new(),
            body: String::new(),
        })
    }
}

unsafe extern "system" fn modal_wnd_proc(
    hwnd: HWND,
    msg: u32,
    wparam: WPARAM,
    lparam: LPARAM,
) -> LRESULT {
    let ptr = GetWindowLongPtrW(hwnd, GWLP_USERDATA) as *const ModalState;
    if !ptr.is_null() {
        // Shared access is safe across synchronous control messages.
        let st = &*ptr;
        match msg {
            WM_CTLCOLORSTATIC | WM_CTLCOLORBTN => {
                let hdc = windows::Win32::Graphics::Gdi::HDC(wparam.0 as _);
                SetTextColor(
                    hdc,
                    windows::Win32::Foundation::COLORREF(if st.dark {
                        0x00F2_F4F8
                    } else {
                        0x001C_1E24
                    }),
                );
                SetBkColor(
                    hdc,
                    windows::Win32::Foundation::COLORREF(if st.dark {
                        0x0024_201C
                    } else {
                        0x00FA_F8F6
                    }),
                );
                return LRESULT(st.bg_brush.0 as isize);
            }
            WM_CTLCOLOREDIT => {
                let hdc = windows::Win32::Graphics::Gdi::HDC(wparam.0 as _);
                SetTextColor(
                    hdc,
                    windows::Win32::Foundation::COLORREF(if st.dark {
                        0x00F5_F7FA
                    } else {
                        0x0018_1B22
                    }),
                );
                SetBkColor(
                    hdc,
                    windows::Win32::Foundation::COLORREF(if st.dark {
                        0x0030_2B26
                    } else {
                        0x00FF_FFFF
                    }),
                );
                return LRESULT(st.edit_brush.0 as isize);
            }
            WM_COMMAND => {
                let id = wparam.0 & 0xFFFF;
                if id == ID_PRIMARY || id == ID_SECONDARY || id == ID_CANCEL || id == ID_WIN_CANCEL
                {
                    st.result.set(Some(TextDialogResult {
                        action: match id {
                            ID_PRIMARY => DialogAction::Primary,
                            ID_SECONDARY => DialogAction::Secondary,
                            _ => DialogAction::Cancelled,
                        },
                        field1: read_hwnd_text(st.edit1),
                        field2: read_hwnd_text(st.edit2),
                        field3: read_hwnd_text(st.edit3),
                        body: read_hwnd_text(st.body_edit).replace("\r\n", "\n"),
                    }));
                    if !st.done.get() { let _ = DestroyWindow(hwnd); }
                    return LRESULT(0);
                }
                if id == 1 /* IDOK emitted by IsDialogMessageW on Enter */ {
                    st.result.set(Some(TextDialogResult {
                        action: DialogAction::Primary,
                        field1: read_hwnd_text(st.edit1),
                        field2: read_hwnd_text(st.edit2),
                        field3: read_hwnd_text(st.edit3),
                        body: read_hwnd_text(st.body_edit).replace("\r\n", "\n"),
                    }));
                    if !st.done.get() { let _ = DestroyWindow(hwnd); }
                    return LRESULT(0);
                }
            }
            WM_CLOSE => {
                let _ = DestroyWindow(hwnd);
                return LRESULT(0);
            }
            WM_DESTROY => {
                SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
                st.done.set(true);
                return LRESULT(0);
            }
            _ => {}
        }
    }
    DefWindowProcW(hwnd, msg, wparam, lparam)
}
