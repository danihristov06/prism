use crate::prism_cli::{find_prism_exe, new_command_no_window, EventEmitter};
use serde_json::{json, Value};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};
use walkdir::WalkDir;
use windows_sys::Win32::Storage::FileSystem::GetDiskFreeSpaceExW;

pub fn get_disk_status(args: Vec<Value>) -> Value {
    let path_str = args.first().and_then(|v| v.as_str()).unwrap_or("C:\\");
    let wide: Vec<u16> = path_str.encode_utf16().chain(std::iter::once(0)).collect();
    let mut free_avail: u64 = 0;
    let mut total_bytes: u64 = 0;
    let mut total_free: u64 = 0;
    let ok = unsafe {
        GetDiskFreeSpaceExW(
            wide.as_ptr(),
            &mut free_avail,
            &mut total_bytes,
            &mut total_free,
        ) != 0
    };
    json!({
        "ok": ok,
        "path": path_str,
        "total_bytes": total_bytes,
        "free_bytes": free_avail,
        "used_bytes": total_bytes.saturating_sub(free_avail)
    })
}

pub fn start_cold_scan(emit: EventEmitter, args: Vec<Value>) -> Value {
    let root = args
        .first()
        .and_then(|v| v.as_str())
        .unwrap_or("C:\\")
        .to_string();
    let min_age_days = args.get(1).and_then(|v| v.as_u64()).unwrap_or(30);
    let min_size_mb = args.get(2).and_then(|v| v.as_u64()).unwrap_or(10);

    std::thread::spawn(move || {
        let now_secs = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let cutoff_secs = now_secs.saturating_sub(min_age_days * 86400);
        let min_bytes = min_size_mb * 1024 * 1024;
        let mut items = Vec::new();
        let mut scanned: u64 = 0;

        for entry in WalkDir::new(&root).max_depth(6).into_iter().flatten() {
            if entry.file_type().is_file() {
                scanned += 1;
                if let Ok(meta) = entry.metadata() {
                    let sz = meta.len();
                    if sz >= min_bytes {
                        let mtime = meta
                            .modified()
                            .ok()
                            .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
                            .map(|d| d.as_secs())
                            .unwrap_or(now_secs);
                        if mtime <= cutoff_secs {
                            items.push(json!({
                                "path": entry.path().to_string_lossy(),
                                "size": sz,
                                "mtime": mtime,
                                "age_days": (now_secs.saturating_sub(mtime)) / 86400
                            }));
                        }
                    }
                }
                if scanned % 500 == 0 {
                    emit(
                        "cold_scan_progress",
                        json!({ "scanned": scanned, "found": items.len() }),
                    );
                }
            }
        }
        items.sort_by(|a, b| {
            b["size"]
                .as_u64()
                .unwrap_or(0)
                .cmp(&a["size"].as_u64().unwrap_or(0))
        });
        items.truncate(500);
        emit("cold_scan_done", json!({ "ok": true, "items": items }));
    });
    json!({ "ok": true })
}

pub fn compress_cold_items(emit: EventEmitter, args: Vec<Value>) -> Value {
    let items: Vec<String> = args
        .first()
        .and_then(|v| v.as_array())
        .map(|a| {
            a.iter()
                .filter_map(|x| x.as_str().map(|s| s.to_string()))
                .collect()
        })
        .unwrap_or_default();
    std::thread::spawn(move || {
        let Some(prism_exe) = find_prism_exe() else {
            emit("task_done", json!({ "ok": false, "error": "prism.exe not found" }));
            return;
        };
        let mut done = 0usize;
        for item in &items {
            let out = format!("{}.prism", item);
            let _ = new_command_no_window(&prism_exe)
                .args(["c", item, &out])
                .output();
            done += 1;
            emit("log", json!({ "line": format!("[ColdCompress] {}/{} -> {}", done, items.len(), out) }));
        }
        emit("task_done", json!({ "ok": true, "task": "compress_cold_items" }));
    });
    json!({ "ok": true })
}

pub fn compress_cold_together(emit: EventEmitter, args: Vec<Value>) -> Value {
    let items: Vec<String> = args
        .first()
        .and_then(|v| v.as_array())
        .map(|a| {
            a.iter()
                .filter_map(|x| x.as_str().map(|s| s.to_string()))
                .collect()
        })
        .unwrap_or_default();
    let out_path = args
        .get(1)
        .and_then(|v| v.as_str())
        .unwrap_or("cold_archive.prism")
        .to_string();
    std::thread::spawn(move || {
        let Some(prism_exe) = find_prism_exe() else {
            emit("task_done", json!({ "ok": false, "error": "prism.exe not found" }));
            return;
        };
        if let Some(first) = items.first() {
            let stage = PathBuf::from(first).parent().unwrap_or(Path::new(".")).to_path_buf();
            let _ = stage;
            let _ = new_command_no_window(&prism_exe)
                .args(["c", first, &out_path])
                .output();
        }
        emit("task_done", json!({ "ok": true, "task": "compress_cold_together" }));
    });
    json!({ "ok": true })
}
