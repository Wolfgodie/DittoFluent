use crate::db::Database;
use aes_gcm::aead::{Aead, KeyInit};
use aes_gcm::{Aes256Gcm, Nonce};
use hmac::Hmac;
use pbkdf2::pbkdf2;
use serde::{Deserialize, Serialize};
use sha2::Sha256;
use std::fs;
use std::path::Path;
use std::time::{SystemTime, UNIX_EPOCH};

use windows::Win32::Security::Cryptography::{
    BCryptGenRandom, BCRYPT_ALG_HANDLE, BCRYPT_USE_SYSTEM_PREFERRED_RNG,
};

const MAGIC: &[u8; 4] = b"DFS1";
const SALT_LEN: usize = 16;
const NONCE_LEN: usize = 12;
const PBKDF2_ITERS: u32 = 100_000;
const MAX_REMOTE_DELTA_BYTES: u64 = 16 * 1024 * 1024;

#[derive(Debug, Clone, Default)]
pub struct CloudSyncResult {
    pub ok: bool,
    pub pushed: usize,
    pub pulled: usize,
    pub message: String,
}

#[derive(Debug, Serialize, Deserialize)]
struct SyncClipItem {
    created_epoch: i64,
    crc: u32,
    is_pinned: bool,
    title: String,
    quick_paste: String,
    source_app: String,
    color_tag: String,
    plain_text: String,
}

#[derive(Debug, Serialize, Deserialize)]
struct SyncDelta {
    device: String,
    timestamp: i64,
    clips: Vec<SyncClipItem>,
}

pub(crate) fn fill_random(buf: &mut [u8]) -> Result<(), String> {
    if buf.is_empty() {
        return Ok(());
    }
    let status = unsafe {
        BCryptGenRandom(
            BCRYPT_ALG_HANDLE::default(),
            buf,
            BCRYPT_USE_SYSTEM_PREFERRED_RNG,
        )
    };
    if status.is_ok() {
        Ok(())
    } else {
        Err(format!("OS CSPRNG (BCryptGenRandom) failed: {:?}", status))
    }
}

pub fn encrypt_aes256_gcm(plaintext: &[u8], passphrase: &str) -> Result<Vec<u8>, String> {
    if passphrase.len() < 4 {
        return Err("Passphrase must be at least 4 characters.".into());
    }
    let mut salt = [0u8; SALT_LEN];
    let mut nonce_bytes = [0u8; NONCE_LEN];
    fill_random(&mut salt)?;
    fill_random(&mut nonce_bytes)?;

    let mut key = [0u8; 32];
    let _ = pbkdf2::<Hmac<Sha256>>(passphrase.as_bytes(), &salt, PBKDF2_ITERS, &mut key);
    let cipher = Aes256Gcm::new_from_slice(&key).map_err(|_| "Cipher init failed")?;
    let ct = cipher
        .encrypt(Nonce::from_slice(&nonce_bytes), plaintext)
        .map_err(|_| "AES-256-GCM encryption failed")?;

    let mut out = Vec::with_capacity(4 + SALT_LEN + NONCE_LEN + ct.len());
    out.extend_from_slice(MAGIC);
    out.extend_from_slice(&salt);
    out.extend_from_slice(&nonce_bytes);
    out.extend_from_slice(&ct);
    Ok(out)
}

pub fn decrypt_aes256_gcm(blob: &[u8], passphrase: &str) -> Result<Vec<u8>, String> {
    if blob.len() < 4 + SALT_LEN + NONCE_LEN + 16 || &blob[0..4] != MAGIC {
        return Err("Invalid encrypted sync envelope.".into());
    }
    let salt = &blob[4..4 + SALT_LEN];
    let nonce_bytes = &blob[4 + SALT_LEN..4 + SALT_LEN + NONCE_LEN];
    let ct = &blob[4 + SALT_LEN + NONCE_LEN..];

    let mut key = [0u8; 32];
    let _ = pbkdf2::<Hmac<Sha256>>(passphrase.as_bytes(), salt, PBKDF2_ITERS, &mut key);
    let cipher = Aes256Gcm::new_from_slice(&key).map_err(|_| "Cipher init failed")?;
    cipher
        .decrypt(Nonce::from_slice(nonce_bytes), ct)
        .map_err(|_| "Decryption failed (wrong passphrase or corrupted file)".into())
}

pub fn sync_folder_now(db: &Database, folder: &Path, passphrase: &str, excluded: &str) -> CloudSyncResult {
    if folder.as_os_str().is_empty() || passphrase.len() < 4 {
        return CloudSyncResult {
            ok: false,
            message: "Configure a sync folder and passphrase first.".into(),
            ..Default::default()
        };
    }
    if fs::create_dir_all(folder).is_err() {
        return CloudSyncResult {
            ok: false,
            message: "Could not access sync folder.".into(),
            ..Default::default()
        };
    }

    let device = std::env::var("COMPUTERNAME").unwrap_or_else(|_| "PC".into());
    let now = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs() as i64)
        .unwrap_or(0);

    // 1. Export recent non-ephemeral, non-burn, non-locked text clips into device delta file
    let all = db.load_all_metadata();
    let mut export_items = Vec::new();
    for m in all.iter().take(120) {
        if crate::settings::SettingsManager::is_process_in_list(excluded, &m.source_app)
            || m.is_group
            || m.is_ephemeral
            || m.burn_after_paste
            || m.is_locked
            || m.kind == crate::models::ClipKind::Image
            || m.kind == crate::models::ClipKind::Files
        {
            continue;
        }
        let text = db.get_clip_plain_text(m.id);
        if text.is_empty() || crate::ocr::contains_sensitive_secret(&text) {
            continue;
        }
        export_items.push(SyncClipItem {
            created_epoch: m.created_epoch,
            crc: m.crc,
            is_pinned: m.is_pinned,
            title: m.title.clone(),
            quick_paste: m.quick_paste_text.clone(),
            source_app: m.source_app.clone(),
            color_tag: m.color_tag.clone(),
            plain_text: text,
        });
    }

    let pushed = export_items.len();
    let delta = SyncDelta { device: device.clone(), timestamp: now, clips: export_items };
    let Ok(json) = serde_json::to_vec(&delta) else {
        return CloudSyncResult { ok: false, message: "Sync serialization failed.".into(), ..Default::default() };
    };
    let enc = match encrypt_aes256_gcm(&json, passphrase) {
        Ok(b) => b,
        Err(e) => return CloudSyncResult { ok: false, message: e, ..Default::default() },
    };

    let dev_hash = crc32fast::hash(device.as_bytes());
    let dev_safe = device.replace(|c: char| !c.is_alphanumeric(), "_");
    let own_file = folder.join(format!("delta_{}_{:08x}.dfsync", dev_safe, dev_hash));
    if crate::settings::atomic_write_file(&own_file, &enc).is_err() {
        return CloudSyncResult { ok: false, message: "Failed to write encrypted sync delta.".into(), ..Default::default() };
    }

    // 2. Pull deltas from other PCs (deduplicated by CRC32)
    let mut pulled = 0usize;
    if let Ok(entries) = fs::read_dir(folder) {
        for ent in entries.flatten() {
            let path = ent.path();
            if path == own_file || path.extension().and_then(|s| s.to_str()) != Some("dfsync") {
                continue;
            }
            if let Ok(meta) = fs::metadata(&path) {
                if meta.len() > MAX_REMOTE_DELTA_BYTES {
                    continue;
                }
            }
            if let Ok(raw) = fs::read(&path) {
                if let Ok(plain) = decrypt_aes256_gcm(&raw, passphrase) {
                    if let Ok(remote) = serde_json::from_slice::<SyncDelta>(&plain) {
                        for item in remote.clips {
                            if crate::settings::SettingsManager::is_process_in_list(excluded, &item.source_app)
                                || crate::ocr::contains_sensitive_secret(&item.plain_text)
                            {
                                continue;
                            }
                            if db.insert_synced_text_clip(
                                &item.title,
                                &item.plain_text,
                                &item.quick_paste,
                                &item.source_app,
                                &item.color_tag,
                                item.is_pinned,
                                item.crc,
                                item.created_epoch,
                            ) {
                                pulled += 1;
                            }
                        }
                    }
                }
            }
        }
    }

    CloudSyncResult {
        ok: true,
        pushed,
        pulled,
        message: format!("Encrypted sync complete · pushed {}, pulled {} new clip(s).", pushed, pulled),
    }
}
