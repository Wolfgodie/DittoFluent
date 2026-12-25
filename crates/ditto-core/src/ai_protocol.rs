use windows::Win32::Foundation::HANDLE;
use windows::Win32::Storage::FileSystem::{ReadFile, WriteFile};

pub const IPC_MAGIC: u32 = 0x4941_4644; // "DFAI"
pub const IPC_MAX_PAYLOAD: u32 = 16 * 1024 * 1024;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(u32)]
pub enum OpCode {
    Ping = 1,
    LoadModel = 2,
    Generate = 3,
    Embed = 4,
    Unload = 5,
    Shutdown = 6,
    ResponseOk = 100,
    ResponseErr = 101,
}

impl OpCode {
    pub fn from_u32(v: u32) -> Option<Self> {
        match v {
            1 => Some(Self::Ping),
            2 => Some(Self::LoadModel),
            3 => Some(Self::Generate),
            4 => Some(Self::Embed),
            5 => Some(Self::Unload),
            6 => Some(Self::Shutdown),
            100 => Some(Self::ResponseOk),
            101 => Some(Self::ResponseErr),
            _ => None,
        }
    }
}

pub fn pack_string(buf: &mut Vec<u8>, s: &str) {
    let bytes = s.as_bytes();
    buf.extend_from_slice(&(bytes.len() as u32).to_le_bytes());
    buf.extend_from_slice(bytes);
}

pub fn unpack_string(buf: &[u8], pos: &mut usize) -> Option<String> {
    if *pos + 4 > buf.len() {
        return None;
    }
    let len = u32::from_le_bytes(buf[*pos..*pos + 4].try_into().ok()?) as usize;
    *pos += 4;
    if *pos + len > buf.len() {
        return None;
    }
    let out = String::from_utf8_lossy(&buf[*pos..*pos + len]).into_owned();
    *pos += len;
    Some(out)
}

fn read_exact_handle(h: HANDLE, out: &mut [u8]) -> bool {
    let mut done = 0usize;
    while done < out.len() {
        let mut got = 0u32;
        let ok = unsafe { ReadFile(h, Some(&mut out[done..]), Some(&mut got), None).is_ok() };
        if !ok || got == 0 {
            return false;
        }
        done += got as usize;
    }
    true
}

fn write_all_handle(h: HANDLE, data: &[u8]) -> bool {
    let mut done = 0usize;
    while done < data.len() {
        let mut written = 0u32;
        let ok = unsafe { WriteFile(h, Some(&data[done..]), Some(&mut written), None).is_ok() };
        if !ok || written == 0 {
            return false;
        }
        done += written as usize;
    }
    true
}

pub fn send_frame(h: HANDLE, op: u32, flags: u32, payload: &[u8]) -> bool {
    let mut hdr = [0u8; 16];
    hdr[0..4].copy_from_slice(&IPC_MAGIC.to_le_bytes());
    hdr[4..8].copy_from_slice(&op.to_le_bytes());
    hdr[8..12].copy_from_slice(&(payload.len() as u32).to_le_bytes());
    hdr[12..16].copy_from_slice(&flags.to_le_bytes());
    if !write_all_handle(h, &hdr) {
        return false;
    }
    if !payload.is_empty() && !write_all_handle(h, payload) {
        return false;
    }
    true
}

pub fn recv_frame(h: HANDLE) -> Option<(u32, u32, Vec<u8>)> {
    let mut hdr = [0u8; 16];
    if !read_exact_handle(h, &mut hdr) {
        return None;
    }
    let magic = u32::from_le_bytes(hdr[0..4].try_into().ok()?);
    if magic != IPC_MAGIC {
        return None;
    }
    let op = u32::from_le_bytes(hdr[4..8].try_into().ok()?);
    let len = u32::from_le_bytes(hdr[8..12].try_into().ok()?);
    let flags = u32::from_le_bytes(hdr[12..16].try_into().ok()?);
    if len > IPC_MAX_PAYLOAD {
        return None;
    }
    let mut payload = vec![0u8; len as usize];
    if len > 0 && !read_exact_handle(h, &mut payload) {
        return None;
    }
    Some((op, flags, payload))
}
