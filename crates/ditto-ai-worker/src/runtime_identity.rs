//! Generated manifest inputs are hashes of native files from the two verified
//! b13751 archives. Files stay open read-only for the lifetime of the engine.
use sha2::{Digest, Sha256};
use std::fs::{self, File, OpenOptions};
use std::os::windows::fs::OpenOptionsExt;
use std::path::Path;

const CPU: &str = include_str!("b13751-cpu.sha256");
const VULKAN: &str = include_str!("b13751-vulkan.sha256");
const MISMATCH: &str = "Unrecognized llama.cpp runtime. Use Set Up Offline AI for a separate verified b13751 copy. Existing runtimes and models are preserved.";

pub fn verify(dir: &Path) -> Result<(Vec<File>, bool), String> {
    if !cfg!(all(target_arch = "x86_64", target_os = "windows")) {
        return Err("This AI runtime requires Windows x64.".into());
    }
    let manifest = if dir.join("ggml-vulkan.dll").exists() {
        VULKAN
    } else {
        CPU
    };
    check_files(dir, manifest).map_err(|_| MISMATCH.to_owned())
}

fn check_files(dir: &Path, manifest: &str) -> Result<(Vec<File>, bool), ()> {
    if !dir.is_absolute()
        || dir
            .symlink_metadata()
            .map_err(|_| ())?
            .file_type()
            .is_symlink()
    {
        return Err(());
    }
    let mut files = Vec::new();
    let mut names = Vec::new();
    for entry in fs::read_dir(dir).map_err(|_| ())? {
        let entry = entry.map_err(|_| ())?;
        let name = entry
            .file_name()
            .into_string()
            .map_err(|_| ())?
            .to_ascii_lowercase();
        if !name.ends_with(".dll") && name != "llama-cli.exe" {
            continue;
        }
        if !entry.file_type().map_err(|_| ())?.is_file() {
            return Err(());
        }
        let expected = manifest
            .lines()
            .filter_map(|line| line.split_once(' '))
            .find(|(file, _)| file.eq_ignore_ascii_case(&name))
            .ok_or(())?
            .1;
        // FILE_SHARE_READ denies writers and delete/replace while the DLL is in use.
        let mut file = OpenOptions::new()
            .read(true)
            .share_mode(1)
            .open(entry.path())
            .map_err(|_| ())?;
        let mut hash = Sha256::new();
        std::io::copy(&mut file, &mut hash).map_err(|_| ())?;
        if !format!("{:x}", hash.finalize()).eq_ignore_ascii_case(expected) {
            return Err(());
        }
        names.push(name);
        files.push(file);
    }
    // The CLI is optional. Require the native loader and its private dependencies.
    for name in ["llama.dll", "ggml.dll", "ggml-base.dll"] {
        if !names.iter().any(|n| n == name) {
            return Err(());
        }
    }
    Ok((files, names.iter().any(|n| n == "llama-cli.exe")))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    #[ignore = "Requires the verified b13751 archive fixtures"]
    fn official_archives() {
        for kind in ["cpu", "vulkan"] {
            let dir = Path::new(env!("CARGO_MANIFEST_DIR"))
                .join("../../target/abi-b13751")
                .join(kind)
                .canonicalize()
                .unwrap();
            let (files, cli) = verify(&dir).unwrap();
            assert!(cli);
            assert_eq!(files.len(), if kind == "cpu" { 30 } else { 31 });
        }
    }

    #[test]
    fn identity_gate_never_loads_the_fixture() {
        let dir = std::env::temp_dir().join(format!("DittoRuntimeGate-{}", std::process::id()));
        fs::create_dir(&dir).unwrap();
        let mut manifest = String::new();
        let names = ["llama.dll", "ggml.dll", "ggml-base.dll", "llama-cli.exe"];
        for name in names {
            fs::write(dir.join(name), name).unwrap();
            manifest.push_str(&format!("{name} {:x}\n", Sha256::digest(name.as_bytes())));
        }
        assert!(verify(&dir).is_err());
        let guard = check_files(&dir, &manifest).unwrap();
        assert!(fs::write(dir.join("llama.dll"), "change").is_err());
        drop(guard);
        fs::remove_file(dir.join("llama-cli.exe")).unwrap();
        assert!(check_files(&dir, &manifest).is_ok());
        fs::write(dir.join("extra.dll"), "extra").unwrap();
        assert!(check_files(&dir, &manifest).is_err());
        fs::remove_file(dir.join("extra.dll")).unwrap();
        fs::write(dir.join("llama.dll"), "change").unwrap();
        assert!(check_files(&dir, &manifest).is_err());
        for name in &names[..3] {
            fs::remove_file(dir.join(name)).unwrap();
        }
        assert!(check_files(&dir, &manifest).is_err());
        fs::remove_dir(dir).unwrap();
    }
}
