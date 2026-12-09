use crate::prism_cli::{find_prism_exe, new_command_no_window, EventEmitter};
use serde_json::{json, Value};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};
use walkdir::WalkDir;
use windows_sys::Win32::Storage::FileSystem::GetDiskFreeSpaceExW;

pub fn get_disk_status(args: Vec<Value>) -> Value {
    let path_str = args
        .first()
        .and_then(|v| v.as_str())
        .filter(|s| !s.is_empty())
        .unwrap_or("C:\\");
    let drive = path_str
        .chars()
        .take(2)
        .collect::<String>();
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
        "drive": drive,
        "total_bytes": total_bytes,
        "free_bytes": free_avail,
        "used_bytes": total_bytes.saturating_sub(free_avail)
    })
}

pub fn start_cold_scan(emit: EventEmitter, args: Vec<Value>) -> Value {
    let roots: Vec<String> = match args.first() {
        Some(Value::Array(arr)) => arr
            .iter()
            .filter_map(|v| v.as_str().map(|s| s.to_string()))
            .collect(),
        Some(Value::String(s)) if !s.is_empty() => vec![s.clone()],
        _ => vec!["C:\\".to_string()],
    };
    let min_age_days = args.get(1).and_then(|v| v.as_u64()).unwrap_or(30);
    let min_size_mb = args.get(2).and_then(|v| v.as_f64()).unwrap_or(5.0);
    let _include_archives = args.get(3).and_then(|v| v.as_bool()).unwrap_or(true);
    let _scan_folders = args.get(4).and_then(|v| v.as_bool()).unwrap_or(true);
    let _include_media = args.get(5).and_then(|v| v.as_bool()).unwrap_or(true);

    std::thread::spawn(move || {
        let now_secs = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let cutoff_secs = now_secs.saturating_sub(min_age_days * 86400);
        let min_bytes = (min_size_mb * 1024.0 * 1024.0) as u64;
        let mut items = Vec::new();
        let mut scanned: u64 = 0;
        let mut scanned_bytes: u64 = 0;
        let t_start = std::time::Instant::now();

        for root in &roots {
            for entry in WalkDir::new(root).max_depth(6).into_iter().flatten() {
                if entry.file_type().is_file() {
                    scanned += 1;
                    if let Ok(meta) = entry.metadata() {
                        let sz = meta.len();
                        scanned_bytes += sz;
                        if sz >= min_bytes {
                            let mtime = meta
                                .modified()
                                .ok()
                                .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
                                .map(|d| d.as_secs())
                                .unwrap_or(now_secs);
                            if mtime <= cutoff_secs {
                                let est_saved = sz / 3;
                                items.push(json!({
                                    "path": entry.path().to_string_lossy(),
                                    "name": entry.file_name().to_string_lossy(),
                                    "size": sz,
                                    "size_bytes": sz,
                                    "est_saved_bytes": est_saved,
                                    "mtime": mtime,
                                    "age_days": (now_secs.saturating_sub(mtime)) / 86400
                                }));
                            }
                        }
                    }
                    if scanned % 500 == 0 {
                        emit(
                            "scan_progress",
                            json!({ "scanned": scanned, "found": items.len(), "scanned_files": scanned,
                                "files_per_sec": scanned as f64 / t_start.elapsed().as_secs_f64().max(0.01),
                                "scanned_bytes": scanned_bytes, "current_dir": entry.path().parent().map(|p| p.to_string_lossy().to_string()).unwrap_or_default(),
                                "pct": 0, "phase": "scan", "probed": 0, "total_to_probe": 0 }),
                        );
                    }
                }
            }
        }
        items.sort_by(|a, b| {
            b["size_bytes"]
                .as_u64()
                .unwrap_or(0)
                .cmp(&a["size_bytes"].as_u64().unwrap_or(0))
        });
        items.truncate(500);
        emit(
            "scan_done",
            json!({ "ok": true, "total_candidates": items.len(), "candidates": items, "items": items }),
        );
    });
    json!({ "ok": true })
}

pub fn compress_cold_items(emit: EventEmitter, args: Vec<Value>) -> Value {
    let items: Vec<String> = args
        .first()
        .and_then(|v| v.as_array())
        .map(|a| {
            a.iter()
                .filter_map(|x| {
                    x.as_str()
                        .map(|s| s.to_string())
                        .or_else(|| x["path"].as_str().map(|s| s.to_string()))
                })
                .collect()
        })
        .unwrap_or_default();
    let level = args.get(1).and_then(|v| v.as_u64()).unwrap_or(5);
    let _recycle_originals = args.get(2).and_then(|v| v.as_bool()).unwrap_or(true);
    let _permanent_delete = args.get(3).and_then(|v| v.as_bool()).unwrap_or(false);
    let _image_mode = args.get(4).and_then(|v| v.as_str()).unwrap_or("off");
    let _video_mode = args.get(5).and_then(|v| v.as_str()).unwrap_or("off");

    if items.is_empty() {
        return json!({ "ok": false, "error": "No items selected", "results": [] });
    }
    let Some(prism_exe) = find_prism_exe() else {
        return json!({ "ok": false, "error": "prism.exe not found", "results": [] });
    };

    let t_all = std::time::Instant::now();
    let lvl_str = level.to_string();
    let mut results = Vec::new();
    for (idx, item) in items.iter().enumerate() {
        let out = format!("{}.prism", item);
        let status = new_command_no_window(&prism_exe)
            .args(["c", item, &out, "-l", &lvl_str])
            .output();
        let ok = matches!(status, Ok(ref o) if o.status.success());
        emit(
            "log",
            json!({ "line": format!("[ColdCompress] {}/{} -> {} (ok={})", idx + 1, items.len(), out, ok) }),
        );
        results.push(json!({
            "ok": ok,
            "path": item,
            "archive": out
        }));
    }
    emit("task_done", json!({ "ok": true, "task": "compress_cold_items", "elapsed": t_all.elapsed().as_secs_f64() }));
    json!({ "ok": true, "results": results })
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
    let out_arg = args.get(1).and_then(|v| v.as_str()).unwrap_or("");
    let level = args.get(2).and_then(|v| v.as_u64()).unwrap_or(5);
    let _recycle_originals = args.get(3).and_then(|v| v.as_bool()).unwrap_or(true);
    let _permanent_delete = args.get(4).and_then(|v| v.as_bool()).unwrap_or(false);
    let _image_mode = args.get(5).and_then(|v| v.as_str()).unwrap_or("off");
    let _video_mode = args.get(6).and_then(|v| v.as_str()).unwrap_or("off");

    if items.is_empty() {
        return json!({ "ok": false, "error": "No items selected" });
    }
    let Some(prism_exe) = find_prism_exe() else {
        return json!({ "ok": false, "error": "prism.exe not found" });
    };

    let out_path = if out_arg.is_empty() {
        let parent = PathBuf::from(&items[0])
            .parent()
            .unwrap_or(Path::new("."))
            .to_path_buf();
        parent.join("cold_archive.prism").to_string_lossy().to_string()
    } else {
        out_arg.to_string()
    };

    let lvl_str = level.to_string();
    let mut cmd_args = vec!["c".to_string()];
    for item in &items {
        cmd_args.push(item.clone());
    }
    cmd_args.push(out_path.clone());
    cmd_args.push("-l".to_string());
    cmd_args.push(lvl_str);

    let t_all = std::time::Instant::now();
    let out = new_command_no_window(&prism_exe).args(&cmd_args).output();
    let ok = matches!(out, Ok(ref o) if o.status.success());
    emit("task_done", json!({ "ok": ok, "task": "compress_cold_together", "elapsed": t_all.elapsed().as_secs_f64(),
        "error": if ok { "" } else { "Compression failed" } }));
    if ok {
        json!({ "ok": true, "archive": out_path })
    } else {
        json!({ "ok": false, "error": "Compression failed" })
    }
}
