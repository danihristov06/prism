use crate::prism_cli::{find_prism_exe, new_command_no_window, EventEmitter};
use serde_json::{json, Value};
use std::collections::BTreeMap;
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{SystemTime, UNIX_EPOCH};

const CREATE_NO_WINDOW: u32 = 0x0800_0000;
const STAMP_FILE: &str = ".prism_vault_stamp";
const STATE_FILE: &str = ".prism_shelf_state.json";

fn vault_lock() -> &'static Mutex<()> {
    static LOCK: OnceLock<Mutex<()>> = OnceLock::new();
    LOCK.get_or_init(|| Mutex::new(()))
}

fn now_unix_secs() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0)
}

fn vault_json_path() -> PathBuf {
    let appdata = std::env::var("APPDATA").unwrap_or_else(|_| ".".to_string());
    let dir = PathBuf::from(appdata).join("PRISM");
    let _ = std::fs::create_dir_all(&dir);
    dir.join("vault.json")
}

/// Persistent LRU Shelf cache root: `%LOCALAPPDATA%\PRISM\shelf_cache\`.
pub fn shelf_cache_root() -> PathBuf {
    let base = std::env::var("LOCALAPPDATA")
        .or_else(|_| std::env::var("APPDATA"))
        .map(PathBuf::from)
        .unwrap_or_else(|_| std::env::temp_dir());
    let dir = base.join("PRISM").join("shelf_cache");
    let _ = std::fs::create_dir_all(&dir);
    dir
}

fn safe_item_dir_name(item_id: &str) -> String {
    item_id
        .chars()
        .map(|c| {
            if c.is_ascii_alphanumeric() || c == '_' || c == '-' {
                c
            } else {
                '_'
            }
        })
        .collect()
}

fn item_cache_dir(item_id: &str) -> PathBuf {
    shelf_cache_root().join(safe_item_dir_name(item_id))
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

pub fn normalize_media_mode(raw: &str) -> &'static str {
    match raw.trim().to_ascii_lowercase().as_str() {
        "hybrid" => "hybrid",
        "max_space" | "max" | "aggressive" => "max_space",
        _ => "lossless",
    }
}

fn is_internal_cache_meta(path: &Path) -> bool {
    matches!(
        path.file_name().and_then(|n| n.to_str()),
        Some(STAMP_FILE) | Some(STATE_FILE)
    )
}

fn dir_size(path: &Path) -> u64 {
    if path.is_file() {
        return std::fs::metadata(path).map(|m| m.len()).unwrap_or(0);
    }
    let mut total = 0u64;
    for entry in walkdir::WalkDir::new(path).into_iter().flatten() {
        if entry.file_type().is_file() && !is_internal_cache_meta(entry.path()) {
            total = total.saturating_add(entry.metadata().map(|m| m.len()).unwrap_or(0));
        }
    }
    total
}

fn archive_stamp(arch_path: &Path) -> Result<String, String> {
    let meta =
        std::fs::metadata(arch_path).map_err(|e| format!("Failed to stat archive: {}", e))?;
    let mtime = meta
        .modified()
        .ok()
        .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
        .map(|d| d.as_secs())
        .unwrap_or(0);
    Ok(format!("{}_{}", mtime, meta.len()))
}

fn snapshot_cache_files(cache_dir: &Path) -> BTreeMap<String, (u64, u64)> {
    let mut snap = BTreeMap::new();
    for entry in walkdir::WalkDir::new(cache_dir).into_iter().flatten() {
        if !entry.file_type().is_file() || is_internal_cache_meta(entry.path()) {
            continue;
        }
        let rel = entry
            .path()
            .strip_prefix(cache_dir)
            .unwrap_or(entry.path())
            .to_string_lossy()
            .replace('\\', "/");
        let meta = match entry.metadata() {
            Ok(m) => m,
            Err(_) => continue,
        };
        let mtime = meta
            .modified()
            .ok()
            .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
            .map(|d| d.as_nanos() as u64)
            .unwrap_or(0);
        snap.insert(rel, (meta.len(), mtime));
    }
    snap
}

fn write_cache_state(cache_dir: &Path, stamp: &str) {
    let _ = std::fs::write(cache_dir.join(STAMP_FILE), stamp);
    let snap = snapshot_cache_files(cache_dir);
    let state = json!({
        "stamp": stamp,
        "snapshot_ts": now_unix_secs(),
        "files": snap
    });
    if let Ok(s) = serde_json::to_string(&state) {
        let _ = std::fs::write(cache_dir.join(STATE_FILE), s);
    }
}

fn is_cache_dirty(cache_dir: &Path) -> bool {
    if !cache_dir.is_dir() {
        return false;
    }
    let state_path = cache_dir.join(STATE_FILE);
    let Ok(raw) = std::fs::read_to_string(&state_path) else {
        return false;
    };
    let Ok(state) = serde_json::from_str::<Value>(&raw) else {
        return false;
    };
    let Some(expected) = state["files"].as_object() else {
        return false;
    };
    let current = snapshot_cache_files(cache_dir);
    if current.len() != expected.len() {
        return true;
    }
    for (rel, (len, mtime)) in current {
        let Some(arr) = expected.get(&rel).and_then(|v| v.as_array()) else {
            return true;
        };
        let exp_len = arr.first().and_then(|v| v.as_u64()).unwrap_or(u64::MAX);
        let exp_mtime = arr.get(1).and_then(|v| v.as_u64()).unwrap_or(u64::MAX);
        if len != exp_len || mtime != exp_mtime {
            return true;
        }
    }
    false
}

fn inspect_item_cache(item: &Value) -> (bool, String, u64, bool) {
    let item_id = item["id"].as_str().unwrap_or("");
    if item_id.is_empty() {
        return (false, String::new(), 0, false);
    }
    let cache_dir = item_cache_dir(item_id);
    if !cache_dir.is_dir() {
        return (false, String::new(), 0, false);
    }
    let bytes = dir_size(&cache_dir);
    let dirty = is_cache_dirty(&cache_dir);
    (true, cache_dir.to_string_lossy().to_string(), bytes, dirty)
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
            .map_err(|e| {
                format!(
                    "Failed to launch recycle helper for '{}': {}",
                    path.display(),
                    e
                )
            })?;
        if !out.status.success() {
            let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
            return Err(format!(
                "Failed to recycle '{}': {}",
                path.display(),
                if err.is_empty() {
                    "unknown error".to_string()
                } else {
                    err
                }
            ));
        }
        Ok(())
    } else {
        Ok(())
    }
}

/// Crash-window recovery for `vault_sync_back`: if `arch_path` is missing while
/// `<arch_path>.sync.bak` exists, restore the backup back into place.
fn recover_sync_bak_if_needed(arch_path: &Path) -> bool {
    if arch_path.as_os_str().is_empty() || arch_path.exists() {
        return false;
    }
    let bak_path = PathBuf::from(format!("{}.sync.bak", arch_path.to_string_lossy()));
    if bak_path.exists() {
        return std::fs::rename(&bak_path, arch_path).is_ok();
    }
    false
}

pub fn vault_list() -> Value {
    let _g = vault_lock().lock().unwrap();
    let items = read_vault_items();
    let mut total_cache_bytes = 0u64;
    let mut total_saved_bytes = 0u64;
    let mut cache_info = Vec::with_capacity(items.len());
    for it in &items {
        let archive = it["archive_path"]
            .as_str()
            .or_else(|| it["archive"].as_str())
            .unwrap_or("");
        if !archive.is_empty() {
            let _ = recover_sync_bak_if_needed(Path::new(archive));
        }
        let (cached, cache_path, cache_bytes, dirty) = inspect_item_cache(it);
        total_cache_bytes = total_cache_bytes.saturating_add(cache_bytes);
        total_saved_bytes = total_saved_bytes.saturating_add(it["saved_bytes"].as_u64().unwrap_or(0));
        cache_info.push((cached, cache_path, cache_bytes, dirty));
    }
    let out: Vec<Value> = items
        .into_iter()
        .zip(cache_info)
        .map(|(mut it, (cached, cache_path, cache_bytes, dirty))| {
            let media_mode = normalize_media_mode(it["media_mode"].as_str().unwrap_or("lossless"));
            let pinned = it["pinned"].as_bool().unwrap_or(false);
            let last_opened_ts = it["last_opened_ts"].as_u64().unwrap_or(0);
            if let Some(map) = it.as_object_mut() {
                map.insert("media_mode".to_string(), json!(media_mode));
                map.insert("cached".to_string(), json!(cached));
                map.insert("cache_path".to_string(), json!(cache_path));
                map.insert("cache_bytes".to_string(), json!(cache_bytes));
                map.insert("pinned".to_string(), json!(pinned));
                map.insert("dirty".to_string(), json!(dirty));
                map.insert("last_opened_ts".to_string(), json!(last_opened_ts));
                map.insert("total_cache_bytes".to_string(), json!(total_cache_bytes));
                map.insert("total_saved_bytes".to_string(), json!(total_saved_bytes));
            }
            it
        })
        .collect();
    Value::Array(out)
}

pub fn vault_stats() -> Value {
    let _g = vault_lock().lock().unwrap();
    let items = read_vault_items();
    let mut total_cache_bytes = 0u64;
    let mut total_saved_bytes = 0u64;
    let mut cached_count = 0u64;
    let mut pinned_count = 0u64;
    let mut dirty_count = 0u64;
    for it in &items {
        let (cached, _, cache_bytes, dirty) = inspect_item_cache(it);
        if cached {
            cached_count += 1;
            total_cache_bytes = total_cache_bytes.saturating_add(cache_bytes);
        }
        if dirty {
            dirty_count += 1;
        }
        if it["pinned"].as_bool().unwrap_or(false) {
            pinned_count += 1;
        }
        total_saved_bytes = total_saved_bytes.saturating_add(it["saved_bytes"].as_u64().unwrap_or(0));
    }
    json!({
        "total_items": items.len(),
        "cached_count": cached_count,
        "pinned_count": pinned_count,
        "dirty_count": dirty_count,
        "total_cache_bytes": total_cache_bytes,
        "total_saved_bytes": total_saved_bytes,
        "cache_root": shelf_cache_root().to_string_lossy().to_string(),
    })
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
    let media_mode = normalize_media_mode(
        args.get(4)
            .and_then(|v| v.as_str())
            .unwrap_or("lossless"),
    );

    let Some(prism_exe) = find_prism_exe() else {
        return json!({ "ok": false, "error": "prism.exe not found" });
    };

    let mut added = Vec::new();
    let mut errors = Vec::new();
    let lvl_str = level.to_string();
    let noop_emit: EventEmitter = Arc::new(|_, _| {});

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

        // Optional Shelf Media Mode staging before compression
        let staged = match media_mode {
            "hybrid" => crate::media_repack::prepare_media_stage(
                &[src.clone()],
                "hybrid",
                "off",
                "off",
                &noop_emit,
            ),
            "max_space" => crate::media_repack::prepare_media_stage(
                &[src.clone()],
                "webp",
                "visual_lossless",
                "flac",
                &noop_emit,
            ),
            _ => None,
        };
        let compress_target = staged
            .as_ref()
            .and_then(|(_, srcs)| srcs.first().cloned())
            .unwrap_or_else(|| src.clone());

        let mut c_cmd = new_command_no_window(&prism_exe);
        c_cmd.args([
            "c",
            &compress_target,
            &archive_path,
            "--level",
            &lvl_str,
            "--threads",
            "4",
        ]);
        crate::settings_win::append_device_arg(&mut c_cmd);
        let out = c_cmd.output();

        if let Some((stage_dir, _)) = staged {
            let _ = std::fs::remove_dir_all(stage_dir);
        }

        let comp_ok = match out {
            Ok(o) if o.status.success() => true,
            Ok(o) => {
                let err = String::from_utf8_lossy(&o.stderr).trim().to_string();
                errors.push(format!(
                    "Compression failed for '{}': {}",
                    src,
                    if err.is_empty() {
                        "unknown error".to_string()
                    } else {
                        err
                    }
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
        let mut v_cmd = new_command_no_window(&prism_exe);
        v_cmd.args(["t", &archive_path, "--sha256"]);
        crate::settings_win::append_device_arg(&mut v_cmd);
        let verify_ok = match v_cmd.output() {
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

        let comp_bytes = std::fs::metadata(&archive_path)
            .map(|m| m.len())
            .unwrap_or(0);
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
            "media_mode": media_mode,
            "cached": false,
            "cache_path": "",
            "cache_bytes": 0,
            "pinned": false,
            "dirty": false,
            "last_opened_ts": 0,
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

fn resolve_cached_target(cache_dir: &Path, name: &str, is_dir: bool) -> PathBuf {
    let target_out = if is_dir {
        cache_dir.to_path_buf()
    } else {
        cache_dir.join(name)
    };
    if !is_dir && target_out.exists() {
        return target_out;
    }
    if !name.is_empty() {
        let named = cache_dir.join(name);
        if named.exists() {
            return named;
        }
    }
    if let Ok(rd) = std::fs::read_dir(cache_dir) {
        let entries: Vec<PathBuf> = rd
            .filter_map(|e| e.ok().map(|x| x.path()))
            .filter(|p| !is_internal_cache_meta(p))
            .collect();
        if entries.len() == 1 {
            return entries[0].clone();
        }
    }
    cache_dir.to_path_buf()
}

/// Returns `(extracted_path, cache_hit)`. On cache hit, returns instantaneously without extraction!
fn extract_vault_item_to_cache_with_hit(item: &Value) -> Result<(PathBuf, bool), String> {
    let item_id = item["id"].as_str().unwrap_or("item");
    let archive = item["archive_path"]
        .as_str()
        .or_else(|| item["archive"].as_str())
        .unwrap_or("");
    let arch_path = Path::new(archive);
    if archive.is_empty() || !arch_path.exists() {
        return Err(format!("Vault archive not found: {}", archive));
    }
    let stamp = archive_stamp(arch_path)?;
    let cache_dir = item_cache_dir(item_id);
    let stamp_file = cache_dir.join(STAMP_FILE);
    let name = item["name"].as_str().unwrap_or("item");
    let is_dir = item["is_dir"].as_bool().unwrap_or(false);

    let up_to_date = cache_dir.is_dir()
        && std::fs::read_to_string(&stamp_file)
            .map(|s| s.trim() == stamp)
            .unwrap_or(false);

    if up_to_date {
        let target = resolve_cached_target(&cache_dir, name, is_dir);
        if target.exists() {
            return Ok((target, true));
        }
    }

    let Some(prism_exe) = find_prism_exe() else {
        return Err("prism.exe not found".to_string());
    };
    if cache_dir.exists() {
        if is_cache_dirty(&cache_dir) {
            return Err("Unsynced local edits detected in shelf cache; run Sync Back first".to_string());
        }
        let _ = std::fs::remove_dir_all(&cache_dir);
    }
    std::fs::create_dir_all(&cache_dir)
        .map_err(|e| format!("Failed to create Shelf cache folder: {}", e))?;

    let target_out = if is_dir {
        cache_dir.clone()
    } else {
        cache_dir.join(name)
    };
    let mut d_cmd = new_command_no_window(&prism_exe);
    d_cmd.args(["d", archive, target_out.to_string_lossy().as_ref(), "-y"]);
    crate::settings_win::append_device_arg(&mut d_cmd);
    let out = d_cmd
        .output()
        .map_err(|e| format!("Failed to run prism.exe: {}", e))?;
    if !out.status.success() {
        let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
        return Err(format!(
            "Failed to extract vault item: {}",
            if err.is_empty() {
                "unknown error".to_string()
            } else {
                err
            }
        ));
    }
    write_cache_state(&cache_dir, &stamp);
    let resolved = resolve_cached_target(&cache_dir, name, is_dir);
    Ok((resolved, false))
}

#[allow(dead_code)]
fn extract_vault_item_to_cache(item: &Value) -> Result<PathBuf, String> {
    extract_vault_item_to_cache_with_hit(item).map(|(p, _)| p)
}

fn spawn_shell_cmd(program: &str, args: &[&str]) -> Result<(), String> {
    Command::new(program)
        .args(args)
        .creation_flags(CREATE_NO_WINDOW)
        .spawn()
        .map(|_| ())
        .map_err(|e| format!("Failed to launch '{}': {}", program, e))
}

pub fn vault_open(args: Vec<Value>) -> Value {
    let item_id = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let launch = args.get(1).and_then(|v| v.as_bool()).unwrap_or(true);
    let item = {
        let _g = vault_lock().lock().unwrap();
        read_vault_items()
            .into_iter()
            .find(|it| it["id"].as_str() == Some(item_id))
    };
    let Some(item) = item else {
        return json!({ "ok": false, "error": "Vault item not found" });
    };
    let archive = item["archive_path"]
        .as_str()
        .or_else(|| item["archive"].as_str())
        .unwrap_or("");
    if !archive.is_empty() {
        let _ = recover_sync_bak_if_needed(Path::new(archive));
    }
    if !launch {
        if !Path::new(archive).exists() {
            return json!({ "ok": false, "error": format!("Archive not found: {}", archive) });
        }
        if let Err(e) = spawn_shell_cmd("explorer", &["/select,", archive]) {
            return json!({ "ok": false, "error": e });
        }
        return json!({ "ok": true, "revealed_path": archive });
    }
    match extract_vault_item_to_cache_with_hit(&item) {
        Ok((target, cache_hit)) => {
            let opened_ts = now_unix_secs();
            let cache_dir = item_cache_dir(item_id);
            let cache_bytes = dir_size(&cache_dir);
            {
                let _g = vault_lock().lock().unwrap();
                let mut items = read_vault_items();
                if let Some(it) = items
                    .iter_mut()
                    .find(|x| x["id"].as_str() == Some(item_id))
                {
                    if let Some(m) = it.as_object_mut() {
                        m.insert("last_opened_ts".to_string(), json!(opened_ts));
                        m.insert("cached".to_string(), json!(true));
                        m.insert("cache_path".to_string(), json!(cache_dir.to_string_lossy().to_string()));
                        m.insert("cache_bytes".to_string(), json!(cache_bytes));
                    }
                    let _ = write_vault_items(&items);
                }
            }
            let tstr = target.to_string_lossy().to_string();
            let spawn_res = if target.is_dir() {
                spawn_shell_cmd("explorer", &[&tstr])
            } else {
                spawn_shell_cmd("cmd", &["/C", "start", "", &tstr])
            };
            match spawn_res {
                Ok(()) => json!({
                    "ok": true,
                    "opened_path": tstr,
                    "cache_hit": cache_hit,
                    "cache_bytes": cache_bytes,
                    "last_opened_ts": opened_ts
                }),
                Err(e) => json!({ "ok": false, "error": e }),
            }
        }
        Err(e) => json!({ "ok": false, "error": e }),
    }
}

/// Toggle or explicitly set `pinned` on a Shelf item so LRU eviction keeps hot items cached.
pub fn vault_pin_cache(args: Vec<Value>) -> Value {
    let item_id = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let explicit = args.get(1).and_then(|v| v.as_bool());
    let _g = vault_lock().lock().unwrap();
    let mut items = read_vault_items();
    let Some(item) = items
        .iter_mut()
        .find(|it| it["id"].as_str() == Some(item_id))
    else {
        return json!({ "ok": false, "error": "Vault item not found" });
    };
    let current = item["pinned"].as_bool().unwrap_or(false);
    let new_pinned = explicit.unwrap_or(!current);
    if let Some(m) = item.as_object_mut() {
        m.insert("pinned".to_string(), json!(new_pinned));
    }
    if let Err(e) = write_vault_items(&items) {
        return json!({ "ok": false, "error": e });
    }
    json!({ "ok": true, "id": item_id, "pinned": new_pinned })
}

/// Evict persistent cache for a single Shelf item (by id) or all non-pinned items
/// (when id is empty or `"*"`), reclaiming disk space while keeping `.prism` archives intact!
pub fn vault_evict_cache(args: Vec<Value>) -> Value {
    let target_id = args.first().and_then(|v| v.as_str()).unwrap_or("").trim();
    let force = args.get(1).and_then(|v| v.as_bool()).unwrap_or(false);
    let evict_all = target_id.is_empty() || target_id == "*";

    let _g = vault_lock().lock().unwrap();
    let mut items = read_vault_items();
    let mut evicted_count = 0u64;
    let mut reclaimed_bytes = 0u64;
    let mut skipped_pinned = 0u64;
    let mut skipped_dirty = 0u64;
    let mut found = false;

    for it in &mut items {
        let id = it["id"].as_str().unwrap_or("").to_string();
        if !evict_all && id != target_id {
            continue;
        }
        found = true;
        let pinned = it["pinned"].as_bool().unwrap_or(false);
        if pinned && !force {
            skipped_pinned += 1;
            continue;
        }
        let cache_dir = item_cache_dir(&id);
        if cache_dir.is_dir() && is_cache_dirty(&cache_dir) && !force {
            skipped_dirty += 1;
            continue;
        }
        if cache_dir.is_dir() {
            let sz = dir_size(&cache_dir);
            if std::fs::remove_dir_all(&cache_dir).is_ok() {
                evicted_count += 1;
                reclaimed_bytes = reclaimed_bytes.saturating_add(sz);
            }
        }
        if let Some(m) = it.as_object_mut() {
            m.insert("cached".to_string(), json!(false));
            m.insert("cache_path".to_string(), json!(""));
            m.insert("cache_bytes".to_string(), json!(0));
            m.insert("dirty".to_string(), json!(false));
        }
    }

    if !evict_all && !found {
        return json!({ "ok": false, "error": "Vault item not found" });
    }
    if let Err(e) = write_vault_items(&items) {
        return json!({ "ok": false, "error": e });
    }
    json!({
        "ok": true,
        "evicted_count": evicted_count,
        "reclaimed_bytes": reclaimed_bytes,
        "skipped_pinned": skipped_pinned,
        "skipped_dirty": skipped_dirty
    })
}

/// Safely re-pack modified cached files back into the `.prism` archive via
/// atomic temp-swap + SHA-256 verification.
pub fn vault_sync_back(args: Vec<Value>) -> Value {
    let item_id = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let level = args.get(1).and_then(|v| v.as_u64()).unwrap_or(5);
    let item = {
        let _g = vault_lock().lock().unwrap();
        read_vault_items()
            .into_iter()
            .find(|it| it["id"].as_str() == Some(item_id))
    };
    let Some(item) = item else {
        return json!({ "ok": false, "error": "Vault item not found" });
    };
    let archive = item["archive_path"]
        .as_str()
        .or_else(|| item["archive"].as_str())
        .unwrap_or("");
    if archive.is_empty() {
        return json!({ "ok": false, "error": "Archive path missing" });
    }
    let cache_dir = item_cache_dir(item_id);
    if !cache_dir.is_dir() {
        return json!({ "ok": false, "error": "Item is not currently cached" });
    }
    let Some(prism_exe) = find_prism_exe() else {
        return json!({ "ok": false, "error": "prism.exe not found" });
    };

    let name = item["name"].as_str().unwrap_or("item");
    let is_dir = item["is_dir"].as_bool().unwrap_or(false);

    // Prepare a clean source path excluding internal cache metadata files
    let (pack_src, cleanup_dir): (PathBuf, Option<PathBuf>) = if !is_dir {
        let single = resolve_cached_target(&cache_dir, name, false);
        if !single.is_file() {
            return json!({ "ok": false, "error": "Cached file not found" });
        }
        (single, None)
    } else {
        let stage = std::env::temp_dir().join(format!(
            "prism_shelf_sync_{}_{}",
            safe_item_dir_name(item_id),
            std::process::id()
        ));
        let _ = std::fs::remove_dir_all(&stage);
        if let Err(e) = std::fs::create_dir_all(&stage) {
            return json!({ "ok": false, "error": format!("Failed to create sync stage: {}", e) });
        }
        for entry in walkdir::WalkDir::new(&cache_dir).into_iter().flatten() {
            if is_internal_cache_meta(entry.path()) {
                continue;
            }
            let Ok(rel) = entry.path().strip_prefix(&cache_dir) else {
                continue;
            };
            if rel.as_os_str().is_empty() {
                continue;
            }
            let dst = stage.join(rel);
            if entry.file_type().is_dir() {
                let _ = std::fs::create_dir_all(&dst);
            } else if entry.file_type().is_file() {
                if let Some(p) = dst.parent() {
                    let _ = std::fs::create_dir_all(p);
                }
                if std::fs::copy(entry.path(), &dst).is_err() {
                    let _ = std::fs::remove_dir_all(&stage);
                    return json!({ "ok": false, "error": "Failed to stage cached files for sync" });
                }
            }
        }
        (stage.clone(), Some(stage))
    };

    let tmp_archive = format!("{}.sync.tmp", archive);
    let backup_archive = format!("{}.sync.bak", archive);
    let lvl_str = level.to_string();

    let mut c_cmd = new_command_no_window(&prism_exe);
    c_cmd.args([
        "c",
        pack_src.to_string_lossy().as_ref(),
        &tmp_archive,
        "--level",
        &lvl_str,
        "--threads",
        "4",
    ]);
    crate::settings_win::append_device_arg(&mut c_cmd);
    let comp_out = c_cmd.output();

    if let Some(dir) = cleanup_dir {
        let _ = std::fs::remove_dir_all(dir);
    }

    match comp_out {
        Ok(o) if o.status.success() => {}
        Ok(o) => {
            let _ = std::fs::remove_file(&tmp_archive);
            let err = String::from_utf8_lossy(&o.stderr).trim().to_string();
            return json!({
                "ok": false,
                "error": format!("Sync compression failed: {}", if err.is_empty() { "unknown error" } else { &err })
            });
        }
        Err(e) => {
            let _ = std::fs::remove_file(&tmp_archive);
            return json!({ "ok": false, "error": format!("Sync compression failed: {}", e) });
        }
    }

    // Verify new archive SHA-256 before swapping over existing archive
    let mut v_cmd = new_command_no_window(&prism_exe);
    v_cmd.args(["t", &tmp_archive, "--sha256"]);
    crate::settings_win::append_device_arg(&mut v_cmd);
    let verify_ok = v_cmd.output().map(|o| o.status.success()).unwrap_or(false);
    if !verify_ok {
        let _ = std::fs::remove_file(&tmp_archive);
        return json!({
            "ok": false,
            "error": "SHA-256 verification failed on synced archive; original archive preserved"
        });
    }

    // Atomic backup-swap replacement
    let arch_path = Path::new(archive);
    let had_existing = arch_path.exists();
    if had_existing {
        let _ = std::fs::remove_file(&backup_archive);
        if let Err(e) = std::fs::rename(arch_path, &backup_archive) {
            let _ = std::fs::remove_file(&tmp_archive);
            return json!({ "ok": false, "error": format!("Failed to prepare atomic swap: {}", e) });
        }
    }
    if let Err(e) = std::fs::rename(&tmp_archive, arch_path) {
        if had_existing {
            let _ = std::fs::rename(&backup_archive, arch_path);
        }
        let _ = std::fs::remove_file(&tmp_archive);
        return json!({ "ok": false, "error": format!("Failed to commit synced archive: {}", e) });
    }
    if had_existing {
        let _ = std::fs::remove_file(&backup_archive);
    }

    let new_orig_bytes = dir_size(&cache_dir);
    let new_comp_bytes = std::fs::metadata(arch_path).map(|m| m.len()).unwrap_or(0);
    let new_saved_bytes = new_orig_bytes.saturating_sub(new_comp_bytes);
    if let Ok(new_stamp) = archive_stamp(arch_path) {
        write_cache_state(&cache_dir, &new_stamp);
    }

    {
        let _g = vault_lock().lock().unwrap();
        let mut items = read_vault_items();
        if let Some(it) = items
            .iter_mut()
            .find(|x| x["id"].as_str() == Some(item_id))
        {
            if let Some(m) = it.as_object_mut() {
                m.insert("orig_bytes".to_string(), json!(new_orig_bytes));
                m.insert("comp_bytes".to_string(), json!(new_comp_bytes));
                m.insert("saved_bytes".to_string(), json!(new_saved_bytes));
                m.insert("cache_bytes".to_string(), json!(new_orig_bytes));
                m.insert("dirty".to_string(), json!(false));
                m.insert("verified".to_string(), json!(true));
            }
            let _ = write_vault_items(&items);
        }
    }

    json!({
        "ok": true,
        "id": item_id,
        "archive_path": archive,
        "orig_bytes": new_orig_bytes,
        "comp_bytes": new_comp_bytes,
        "saved_bytes": new_saved_bytes,
        "verified": true,
        "dirty": false
    })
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
    if !archive.is_empty() {
        let _ = recover_sync_bak_if_needed(Path::new(archive));
    }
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
    let mut r_cmd = new_command_no_window(&prism_exe);
    r_cmd.args(["d", archive, &out_dir, ow_flag]);
    crate::settings_win::append_device_arg(&mut r_cmd);
    let out = r_cmd.output();
    match out {
        Ok(o) if o.status.success() => json!({ "ok": true }),
        Ok(o) => json!({ "ok": false, "error": String::from_utf8_lossy(&o.stderr).to_string() }),
        Err(e) => json!({ "ok": false, "error": e.to_string() }),
    }
}

pub fn vault_remove(args: Vec<Value>) -> Value {
    let item_id = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let force = args.get(1).and_then(|v| v.as_bool()).unwrap_or(false);
    let _g = vault_lock().lock().unwrap();
    let mut items = read_vault_items();
    if let Some(pos) = items
        .iter()
        .position(|it| it["id"].as_str() == Some(item_id))
    {
        let cache_dir = item_cache_dir(item_id);
        if cache_dir.is_dir() && is_cache_dirty(&cache_dir) && !force {
            return json!({
                "ok": false,
                "error": "Unsynced local edits detected in shelf cache; run Sync Back first or pass force=true"
            });
        }
        let removed = items.remove(pos);
        // Persist manifest removal BEFORE deleting the archive file or cache dir.
        if let Err(e) = write_vault_items(&items) {
            return json!({ "ok": false, "error": e });
        }
        if let Some(archive) = removed["archive_path"]
            .as_str()
            .or_else(|| removed["archive"].as_str())
        {
            let p = Path::new(archive);
            if p.exists() {
                if let Err(e) = std::fs::remove_file(p) {
                    return json!({ "ok": false, "error": format!("Failed to delete archive '{}': {}", archive, e) });
                }
            }
        }
        // Clean up any persistent Shelf cache for the removed item
        if cache_dir.is_dir() {
            let _ = std::fs::remove_dir_all(&cache_dir);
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
    fn normalize_media_mode_handles_known_and_default_values() {
        assert_eq!(normalize_media_mode("lossless"), "lossless");
        assert_eq!(normalize_media_mode("HYBRID"), "hybrid");
        assert_eq!(normalize_media_mode("max_space"), "max_space");
        assert_eq!(normalize_media_mode("aggressive"), "max_space");
        assert_eq!(normalize_media_mode("unknown"), "lossless");
        assert_eq!(normalize_media_mode(""), "lossless");
    }

    #[test]
    fn delete_original_reports_missing_file_error() {
        let missing = std::env::temp_dir().join("prism_vault_nonexistent_file_12345.tmp");
        let res = delete_original(&missing, false, true);
        assert!(res.is_err());
    }

    #[test]
    fn spawn_shell_cmd_propagates_spawn_error() {
        let res = spawn_shell_cmd("prism_nonexistent_shell_helper_xyz_99999.exe", &[]);
        assert!(
            res.is_err(),
            "expected Err when spawning nonexistent executable"
        );
        let msg = res.unwrap_err();
        assert!(
            msg.contains("Failed to launch"),
            "unexpected error message: {}",
            msg
        );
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
    fn shelf_cache_hit_dirty_pin_evict_and_sync_back_roundtrip() {
        let Some(prism_exe) = find_prism_exe() else {
            return;
        };
        let pid = std::process::id();
        let tmp = std::env::temp_dir().join(format!("prism_shelf_ut_{}", pid));
        let _ = std::fs::remove_dir_all(&tmp);
        std::fs::create_dir_all(&tmp).unwrap();

        let src = tmp.join("note.txt");
        let arc = tmp.join("note.txt.prism");
        std::fs::write(&src, b"Hello PRISM Shelf v1!").unwrap();
        let ok = new_command_no_window(&prism_exe)
            .args([
                "c",
                src.to_string_lossy().as_ref(),
                arc.to_string_lossy().as_ref(),
                "--level",
                "1",
            ])
            .output()
            .map(|o| o.status.success())
            .unwrap_or(false);
        assert!(ok, "prism compress failed");

        let item_id = format!("shelf_ut_{}", pid);
        let item = json!({
            "id": item_id,
            "name": "note.txt",
            "is_dir": false,
            "original_path": src.to_string_lossy(),
            "archive_path": arc.to_string_lossy(),
            "orig_bytes": 21,
            "comp_bytes": std::fs::metadata(&arc).unwrap().len(),
            "saved_bytes": 0,
            "media_mode": "lossless",
            "pinned": false,
            "last_opened_ts": 0,
            "verified": true
        });

        // 1) First extract is a cache miss; second extract is an instant cache hit
        let (extracted, hit1) = extract_vault_item_to_cache_with_hit(&item).expect("extract failed");
        assert!(!hit1, "first extract should be a cache miss");
        assert!(extracted.exists());
        assert_eq!(std::fs::read(&extracted).unwrap(), b"Hello PRISM Shelf v1!");
        let cache_dir = item_cache_dir(&item_id);
        assert!(!is_cache_dirty(&cache_dir), "freshly extracted cache must not be dirty");

        let (extracted2, hit2) = extract_vault_item_to_cache_with_hit(&item).expect("second extract failed");
        assert!(hit2, "second extract should be an instant cache hit");
        assert_eq!(extracted, extracted2);

        // 2) Modifying the cached file marks cache as dirty
        std::fs::write(&extracted, b"Hello PRISM Shelf v2 - EDITED!").unwrap();
        assert!(is_cache_dirty(&cache_dir), "modified cache file must be detected as dirty");

        // 3) Register item in vault.json temporarily to test pin, evict, sync_back, and list enrichment
        let backup_items = {
            let _g = vault_lock().lock().unwrap();
            let prev = read_vault_items();
            let mut next = prev.clone();
            next.retain(|x| x["id"].as_str() != Some(item_id.as_str()));
            next.push(item.clone());
            write_vault_items(&next).unwrap();
            prev
        };

        // Pin toggle ON
        let pin_res = vault_pin_cache(vec![json!(item_id)]);
        assert_eq!(pin_res["ok"], json!(true));
        assert_eq!(pin_res["pinned"], json!(true));

        // Evict without force must skip pinned item
        let ev_skip = vault_evict_cache(vec![json!(item_id), json!(false)]);
        assert_eq!(ev_skip["ok"], json!(true));
        assert_eq!(ev_skip["skipped_pinned"], json!(1));
        assert!(cache_dir.is_dir(), "pinned cache must not be evicted without force");

        // Enriched vault_list exposes all new Shelf fields
        let list = vault_list();
        let listed = list
            .as_array()
            .unwrap()
            .iter()
            .find(|x| x["id"].as_str() == Some(item_id.as_str()))
            .expect("item missing from vault_list");
        assert_eq!(listed["media_mode"], json!("lossless"));
        assert_eq!(listed["cached"], json!(true));
        assert_eq!(listed["pinned"], json!(true));
        assert_eq!(listed["dirty"], json!(true));
        assert!(listed["total_cache_bytes"].as_u64().unwrap() > 0);

        // Sync back modified file -> atomic swap + SHA-256 verify -> dirty cleared
        let sync_res = vault_sync_back(vec![json!(item_id), json!(1)]);
        assert_eq!(sync_res["ok"], json!(true), "sync_back failed: {}", sync_res);
        assert_eq!(sync_res["verified"], json!(true));
        assert_eq!(sync_res["dirty"], json!(false));
        assert!(!is_cache_dirty(&cache_dir), "dirty flag must clear after sync_back");

        // Evict with force removes cache while keeping .prism archive intact
        let ev_ok = vault_evict_cache(vec![json!(item_id), json!(true)]);
        assert_eq!(ev_ok["ok"], json!(true));
        assert_eq!(ev_ok["evicted_count"], json!(1));
        assert!(!cache_dir.exists(), "cache dir should be removed after evict");
        assert!(arc.exists(), ".prism archive must stay intact after cache eviction");

        // Re-extract verifies synced v2 content persisted inside the archive!
        let (re_extracted, hit3) = extract_vault_item_to_cache_with_hit(&item).expect("re-extract failed");
        assert!(!hit3);
        assert_eq!(std::fs::read(&re_extracted).unwrap(), b"Hello PRISM Shelf v2 - EDITED!");

        // Cleanup
        let _ = std::fs::remove_dir_all(&cache_dir);
        let _ = std::fs::remove_dir_all(&tmp);
        let _g = vault_lock().lock().unwrap();
        let _ = write_vault_items(&backup_items);
    }

    #[test]
    fn recover_sync_bak_restores_missing_archive() {
        let tmp = std::env::temp_dir().join(format!("prism_bak_test_{}", now_unix_secs()));
        let _ = std::fs::create_dir_all(&tmp);
        let arch = tmp.join("sample.prism");
        let bak = PathBuf::from(format!("{}.sync.bak", arch.to_string_lossy()));
        std::fs::write(&bak, b"backup-bytes").unwrap();
        assert!(!arch.exists());

        assert!(recover_sync_bak_if_needed(&arch));
        assert!(arch.exists());
        assert!(!bak.exists());
        assert_eq!(std::fs::read(&arch).unwrap(), b"backup-bytes");

        let _ = std::fs::remove_dir_all(&tmp);
    }

    #[test]
    fn evict_skips_dirty_and_extract_refuses_dirty_overwrite() {
        let tmp = std::env::temp_dir().join(format!("prism_dirty_test_{}", now_unix_secs()));
        let _ = std::fs::create_dir_all(&tmp);
        let arch = tmp.join("dummy.prism");
        std::fs::write(&arch, b"dummy-archive-v1").unwrap();
        let item_id = format!("__test_dirty_{}", now_unix_secs());
        let cache_dir = item_cache_dir(&item_id);
        let _ = std::fs::create_dir_all(&cache_dir);
        let cached_file = cache_dir.join("note.txt");
        std::fs::write(&cached_file, b"original").unwrap();
        // Write stale stamp & modify file so cache is both stale and dirty.
        write_cache_state(&cache_dir, "stale-stamp");
        std::thread::sleep(std::time::Duration::from_millis(20));
        std::fs::write(&cached_file, b"unsynced local edit").unwrap();
        assert!(is_cache_dirty(&cache_dir));

        let item = json!({
            "id": item_id,
            "name": "note.txt",
            "archive_path": arch.to_string_lossy(),
            "is_dir": false,
            "pinned": false
        });

        // Register item temporarily in manifest
        let backup_items = {
            let _g = vault_lock().lock().unwrap();
            let prev = read_vault_items();
            let mut next = prev.clone();
            next.retain(|x| x["id"].as_str() != Some(item_id.as_str()));
            next.push(item.clone());
            write_vault_items(&next).unwrap();
            prev
        };

        // 1. vault_evict_cache without force must skip dirty item
        let ev_skip = vault_evict_cache(vec![json!(item_id), json!(false)]);
        assert_eq!(ev_skip["ok"], json!(true));
        assert!(ev_skip["skipped_dirty"].as_u64().unwrap_or(0) >= 1);
        assert!(cached_file.exists(), "dirty cache must not be evicted without force");

        // 2. extract_vault_item_to_cache_with_hit must refuse overwriting dirty cache
        let ext_res = extract_vault_item_to_cache_with_hit(&item);
        assert!(ext_res.is_err(), "extract must refuse overwriting dirty cache");
        assert!(
            ext_res.unwrap_err().contains("Unsynced local edits"),
            "error message should mention unsynced local edits"
        );
        assert_eq!(std::fs::read(&cached_file).unwrap(), b"unsynced local edit");

        // Cleanup
        let _ = std::fs::remove_dir_all(&cache_dir);
        let _ = std::fs::remove_dir_all(&tmp);
        let _g = vault_lock().lock().unwrap();
        let _ = write_vault_items(&backup_items);
    }
}
