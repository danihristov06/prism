use crate::prism_cli::{find_prism_exe, new_command_no_window};
use serde_json::{json, Value};
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::{Mutex, OnceLock};
use std::time::{SystemTime, UNIX_EPOCH};

const CREATE_NO_WINDOW: u32 = 0x0800_0000;

fn vault_lock() -> &'static Mutex<()> {
    static LOCK: OnceLock<Mutex<()>> = OnceLock::new();
    LOCK.get_or_init(|| Mutex::new(()))
}

fn vault_json_path() -> PathBuf {
    let appdata = std::env::var("APPDATA").unwrap_or_else(|_| ".".to_string());
    let dir = PathBuf::from(appdata).join("PRISM");
    let _ = std::fs::create_dir_all(&dir);
    dir.join("vault.json")
}

fn read_vault_items() -> Vec<Value> {
    let p = vault_json_path();
    std::fs::read_to_string(p)
        .ok()
        .and_then(|s| serde_json::from_str::<Vec<Value>>(&s).ok())
        .unwrap_or_default()
}

fn write_vault_items(items: &[Value]) -> Result<(), String> {
    let p = vault_json_path();
    let s = serde_json::to_string_pretty(items)
        .map_err(|e| format!("Failed to serialize vault metadata: {}", e))?;
    let tmp = p.with_extension("json.tmp");
    std::fs::write(&tmp, s)
        .map_err(|e| format!("Failed to write vault metadata temp file: {}", e))?;
    std::fs::rename(&tmp, &p)
        .map_err(|e| format!("Failed to commit vault metadata: {}", e))
}

pub fn normalize_src_path(raw: &str) -> String {
    let trimmed = raw.trim();
    if trimmed.len() <= 3 && trimmed.as_bytes().get(1) == Some(&b':') {
        return trimmed.to_string();
    }
    trimmed.trim_end_matches(['\\', '/']).to_string()
}

fn dir_size(path: &Path) -> u64 {
    if path.is_file() {
        return std::fs::metadata(path).map(|m| m.len()).unwrap_or(0);
    }
    let mut total = 0u64;
    for entry in walkdir::WalkDir::new(path).into_iter().flatten() {
        if entry.file_type().is_file() {
            total = total.saturating_add(entry.metadata().map(|m| m.len()).unwrap_or(0));
        }
    }
    total
}

fn make_item_id(src: &str) -> String {
    let ts = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    let mut hash: u64 = 0xcbf29ce484222325;
    for b in src.as_bytes() {
        hash ^= *b as u64;
        hash = hash.wrapping_mul(0x100000001b3);
    }
    format!("v-{:x}-{:x}", ts, hash)
}

fn delete_original(path: &Path, recycle: bool, permanent: bool) -> Result<(), String> {
    if permanent {
        if path.is_dir() {
            std::fs::remove_dir_all(path)
                .map_err(|e| format!("Failed to delete folder '{}': {}", path.display(), e))?;
        } else {
            std::fs::remove_file(path)
                .map_err(|e| format!("Failed to delete file '{}': {}", path.display(), e))?;
        }
        Ok(())
    } else if recycle {
        let p_str = path.to_string_lossy().replace('\'', "''");
        let ps = format!(
            "$ErrorActionPreference = 'Stop'; Add-Type -AssemblyName Microsoft.VisualBasic; if (Test-Path -LiteralPath '{p}' -PathType Container) {{ [Microsoft.VisualBasic.FileIO.FileSystem]::DeleteDirectory('{p}', 'OnlyErrorDialogs', 'SendToRecycleBin') }} else {{ [Microsoft.VisualBasic.FileIO.FileSystem]::DeleteFile('{p}', 'OnlyErrorDialogs', 'SendToRecycleBin') }}",
            p = p_str
        );
        let out = Command::new("powershell")
            .args(["-NoProfile", "-Command", &ps])
            .creation_flags(CREATE_NO_WINDOW)
            .output()
            .map_err(|e| format!("Failed to launch recycle helper for '{}': {}", path.display(), e))?;
        if !out.status.success() {
            let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
            return Err(format!(
                "Failed to recycle '{}': {}",
                path.display(),
                if err.is_empty() { "unknown error".to_string() } else { err }
            ));
        }
        Ok(())
    } else {
        Ok(())
    }
}

pub fn vault_list() -> Value {
    let _g = vault_lock().lock().unwrap();
    Value::Array(read_vault_items())
}

pub fn vault_add(args: Vec<Value>) -> Value {
    let paths: Vec<String> = match args.first() {
        Some(Value::Array(arr)) => arr
            .iter()
            .filter_map(|v| v.as_str().map(|s| s.to_string()))
            .collect(),
        Some(Value::String(s)) => vec![s.clone()],
        _ => Vec::new(),
    };
    let level = args.get(1).and_then(|v| v.as_u64()).unwrap_or(5);
    let recycle_originals = args.get(2).and_then(|v| v.as_bool()).unwrap_or(true);
    let permanent_delete = args.get(3).and_then(|v| v.as_bool()).unwrap_or(false);

    let Some(prism_exe) = find_prism_exe() else {
        return json!({ "ok": false, "error": "prism.exe not found" });
    };

    let mut added = Vec::new();
    let mut errors = Vec::new();
    let lvl_str = level.to_string();

    for raw_src in paths {
        let src = normalize_src_path(&raw_src);
        if src.is_empty() {
            continue;
        }
        let src_path = Path::new(&src);
        let orig_bytes = dir_size(src_path);
        let name = src_path
            .file_name()
            .and_then(|n| n.to_str())
            .unwrap_or(&src)
            .to_string();
        let archive_path = format!("{}.prism", src);

        let out = new_command_no_window(&prism_exe)
            .args(["c", &src, &archive_path, "--level", &lvl_str, "--threads", "4"])
            .output();

        let comp_ok = match out {
            Ok(o) if o.status.success() => true,
            Ok(o) => {
                let err = String::from_utf8_lossy(&o.stderr).trim().to_string();
                errors.push(format!(
                    "Compression failed for '{}': {}",
                    src,
                    if err.is_empty() { "unknown error".to_string() } else { err }
                ));
                false
            }
            Err(e) => {
                errors.push(format!("Compression failed for '{}': {}", src, e));
                false
            }
        };

        if !comp_ok {
            let _ = std::fs::remove_file(&archive_path);
            continue;
        }

        // Verify SHA-256 before deleting originals or adding to vault
        let verify_ok = match new_command_no_window(&prism_exe)
            .args(["t", &archive_path, "--sha256"])
            .output()
        {
            Ok(o) => o.status.success(),
            Err(_) => false,
        };
        if !verify_ok {
            let _ = std::fs::remove_file(&archive_path);
            errors.push(format!(
                "SHA-256 verification failed for '{}'; original preserved",
                archive_path
            ));
            continue;
        }

        let comp_bytes = std::fs::metadata(&archive_path).map(|m| m.len()).unwrap_or(0);
        let saved_bytes = orig_bytes.saturating_sub(comp_bytes);
        let item = json!({
            "id": make_item_id(&src),
            "name": name,
            "is_dir": src_path.is_dir(),
            "original_path": src,
            "archive_path": archive_path,
            "orig_bytes": orig_bytes,
            "comp_bytes": comp_bytes,
            "saved_bytes": saved_bytes,
            "verified": true
        });
        {
            let _g = vault_lock().lock().unwrap();
            let mut items = read_vault_items();
            items.push(item.clone());
            if let Err(e) = write_vault_items(&items) {
                errors.push(e);
                continue;
            }
        }
        added.push(item);

        if permanent_delete || recycle_originals {
            if let Err(e) = delete_original(src_path, recycle_originals, permanent_delete) {
                errors.push(e);
            }
        }
    }

    if errors.is_empty() {
        json!({ "ok": true, "added": added, "errors": [] })
    } else {
        json!({
            "ok": false,
            "added": added,
            "errors": errors,
            "error": errors.join("; ")
        })
    }
}

fn extract_vault_item_to_cache(item: &Value) -> Result<PathBuf, String> {
    let item_id = item["id"].as_str().unwrap_or("item");
    let archive = item["archive_path"]
        .as_str()
        .or_else(|| item["archive"].as_str())
        .unwrap_or("");
    let arch_path = Path::new(archive);
    if archive.is_empty() || !arch_path.exists() {
        return Err(format!("Vault archive not found: {}", archive));
    }
    let meta = std::fs::metadata(arch_path).map_err(|e| format!("Failed to stat archive: {}", e))?;
    let mtime = meta
        .modified()
        .ok()
        .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
        .map(|d| d.as_secs())
        .unwrap_or(0);
    let stamp = format!("{}_{}", mtime, meta.len());

    let safe_id: String = item_id
        .chars()
        .map(|c| if c.is_ascii_alphanumeric() || c == '_' || c == '-' { c } else { '_' })
        .collect();
    let cache_dir = std::env::temp_dir().join("PRISM_Vault_Open").join(safe_id);
    let stamp_file = cache_dir.join(".prism_vault_stamp");
    let up_to_date = cache_dir.is_dir()
        && std::fs::read_to_string(&stamp_file)
            .map(|s| s.trim() == stamp)
            .unwrap_or(false);

    let name = item["name"].as_str().unwrap_or("item");
    let is_dir = item["is_dir"].as_bool().unwrap_or(false);
    let target_out = if is_dir {
        cache_dir.clone()
    } else {
        cache_dir.join(name)
    };

    if !up_to_date {
        let Some(prism_exe) = find_prism_exe() else {
            return Err("prism.exe not found".to_string());
        };
        if cache_dir.exists() {
            let _ = std::fs::remove_dir_all(&cache_dir);
        }
        std::fs::create_dir_all(&cache_dir)
            .map_err(|e| format!("Failed to create temp vault folder: {}", e))?;
        let out = new_command_no_window(&prism_exe)
            .args(["d", archive, target_out.to_string_lossy().as_ref(), "-y"])
            .output()
            .map_err(|e| format!("Failed to run prism.exe: {}", e))?;
        if !out.status.success() {
            let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
            return Err(format!(
                "Failed to extract vault item: {}",
                if err.is_empty() { "unknown error".to_string() } else { err }
            ));
        }
        let _ = std::fs::write(&stamp_file, &stamp);
    }

    if !is_dir && target_out.exists() {
        return Ok(target_out);
    }
    if !name.is_empty() {
        let named = cache_dir.join(name);
        if named.exists() {
            return Ok(named);
        }
    }
    if let Ok(rd) = std::fs::read_dir(&cache_dir) {
        let entries: Vec<PathBuf> = rd
            .filter_map(|e| e.ok().map(|x| x.path()))
            .filter(|p| p.file_name().and_then(|n| n.to_str()) != Some(".prism_vault_stamp"))
            .collect();
        if entries.len() == 1 {
            return Ok(entries[0].clone());
        }
    }
    Ok(cache_dir)
}

pub fn vault_open(args: Vec<Value>) -> Value {
    let item_id = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let launch = args.get(1).and_then(|v| v.as_bool()).unwrap_or(true);
    let items = {
        let _g = vault_lock().lock().unwrap();
        read_vault_items()
    };
    let Some(item) = items.iter().find(|it| it["id"].as_str() == Some(item_id)) else {
        return json!({ "ok": false, "error": "Vault item not found" });
    };
    let archive = item["archive_path"]
        .as_str()
        .or_else(|| item["archive"].as_str())
        .unwrap_or("");
    if !launch {
        if !Path::new(archive).exists() {
            return json!({ "ok": false, "error": format!("Archive not found: {}", archive) });
        }
        let _ = Command::new("explorer")
            .args(["/select,", archive])
            .creation_flags(CREATE_NO_WINDOW)
            .spawn();
        return json!({ "ok": true, "revealed_path": archive });
    }
    match extract_vault_item_to_cache(item) {
        Ok(target) => {
            let tstr = target.to_string_lossy().to_string();
            if target.is_dir() {
                let _ = Command::new("explorer")
                    .arg(&tstr)
                    .creation_flags(CREATE_NO_WINDOW)
                    .spawn();
            } else {
                let _ = Command::new("cmd")
                    .args(["/C", "start", "", &tstr])
                    .creation_flags(CREATE_NO_WINDOW)
                    .spawn();
            }
            json!({ "ok": true, "opened_path": tstr })
        }
        Err(e) => json!({ "ok": false, "error": e }),
    }
}

pub fn vault_restore(args: Vec<Value>) -> Value {
    let item_id = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let overwrite = args.get(1).and_then(|v| v.as_bool()).unwrap_or(false);
    let items = {
        let _g = vault_lock().lock().unwrap();
        read_vault_items()
    };
    let Some(item) = items.iter().find(|it| it["id"].as_str() == Some(item_id)) else {
        return json!({ "ok": false, "error": "Vault item not found" });
    };
    let archive = item["archive_path"]
        .as_str()
        .or_else(|| item["archive"].as_str())
        .unwrap_or("");
    let orig = item["original_path"]
        .as_str()
        .or_else(|| item["source"].as_str())
        .unwrap_or("");
    let Some(prism_exe) = find_prism_exe() else {
        return json!({ "ok": false, "error": "prism.exe not found" });
    };
    let out_dir = Path::new(orig)
        .parent()
        .or_else(|| Path::new(archive).parent())
        .unwrap_or(Path::new("."))
        .to_string_lossy()
        .to_string();
    let ow_flag = if overwrite { "-y" } else { "-n" };
    let out = new_command_no_window(&prism_exe)
        .args(["d", archive, &out_dir, ow_flag])
        .output();
    match out {
        Ok(o) if o.status.success() => json!({ "ok": true }),
        Ok(o) => json!({ "ok": false, "error": String::from_utf8_lossy(&o.stderr).to_string() }),
        Err(e) => json!({ "ok": false, "error": e.to_string() }),
    }
}

pub fn vault_remove(args: Vec<Value>) -> Value {
    let item_id = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let _g = vault_lock().lock().unwrap();
    let mut items = read_vault_items();
    if let Some(pos) = items.iter().position(|it| it["id"].as_str() == Some(item_id)) {
        let removed = items.remove(pos);
        if let Some(archive) = removed["archive_path"].as_str().or_else(|| removed["archive"].as_str()) {
            let p = Path::new(archive);
            if p.exists() {
                if let Err(e) = std::fs::remove_file(p) {
                    return json!({ "ok": false, "error": format!("Failed to delete archive '{}': {}", archive, e) });
                }
            }
        }
        if let Err(e) = write_vault_items(&items) {
            return json!({ "ok": false, "error": e });
        }
        json!({ "ok": true })
    } else {
        json!({ "ok": false, "error": "Vault item not found" })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn normalize_src_path_strips_trailing_separators() {
        assert_eq!(normalize_src_path(r"C:\data\folder\"), r"C:\data\folder");
        assert_eq!(normalize_src_path("C:/data/folder///"), "C:/data/folder");
        assert_eq!(normalize_src_path(r"C:\"), r"C:\");
        assert_eq!(normalize_src_path("  D:\\photos\\  "), r"D:\photos");
    }

    #[test]
    fn delete_original_reports_missing_file_error() {
        let missing = std::env::temp_dir().join("prism_vault_nonexistent_file_12345.tmp");
        let res = delete_original(&missing, false, true);
        assert!(res.is_err());
    }

    #[test]
    fn extract_vault_item_reports_missing_archive() {
        let item = json!({
            "id": "missing_test",
            "name": "gone.txt",
            "archive_path": r"C:\nonexistent\prism_vault_gone.prism"
        });
        assert!(extract_vault_item_to_cache(&item).is_err());
    }

    #[test]
    fn extract_vault_item_roundtrip_temp_file() {
        let Some(prism_exe) = find_prism_exe() else { return; };
        let tmp = std::env::temp_dir().join(format!("prism_vault_ut_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&tmp);
        std::fs::create_dir_all(&tmp).unwrap();
        let src = tmp.join("note.txt");
        let arc = tmp.join("note.txt.prism");
        std::fs::write(&src, b"Hello Direct-Use Vault roundtrip!").unwrap();
        let ok = new_command_no_window(&prism_exe)
            .args(["c", src.to_string_lossy().as_ref(), arc.to_string_lossy().as_ref(), "--level", "1"])
            .output()
            .map(|o| o.status.success())
            .unwrap_or(false);
        assert!(ok, "prism compress failed");
        let item = json!({
            "id": format!("ut_{}", std::process::id()),
            "name": "note.txt",
            "archive_path": arc.to_string_lossy()
        });
        let extracted = extract_vault_item_to_cache(&item).expect("extract failed");
        assert!(extracted.exists());
        assert_eq!(std::fs::read(&extracted).unwrap(), b"Hello Direct-Use Vault roundtrip!");
        if let Some(parent) = extracted.parent() {
            let _ = std::fs::remove_dir_all(parent);
        }
        let _ = std::fs::remove_dir_all(&tmp);
    }
}
