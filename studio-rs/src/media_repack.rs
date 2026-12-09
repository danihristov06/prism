use crate::prism_cli::EventEmitter;
use serde_json::{json, Value};
use walkdir::WalkDir;

pub fn scan_media_in_sources(args: Vec<Value>) -> Value {
    let sources: Vec<String> = args
        .first()
        .and_then(|v| v.as_array())
        .map(|a| {
            a.iter()
                .filter_map(|x| x.as_str().map(|s| s.to_string()))
                .collect()
        })
        .unwrap_or_default();
    let mut media = Vec::new();
    for src in sources {
        for e in WalkDir::new(src).into_iter().flatten() {
            if e.file_type().is_file() {
                let ext = e
                    .path()
                    .extension()
                    .and_then(|s| s.to_str())
                    .unwrap_or("")
                    .to_lowercase();
                if matches!(
                    ext.as_str(),
                    "png" | "jpg" | "jpeg" | "bmp" | "webp" | "mp4" | "mkv" | "mov" | "wav" | "flac"
                ) {
                    media.push(json!({
                        "path": e.path().to_string_lossy(),
                        "ext": ext,
                        "size": e.metadata().map(|m| m.len()).unwrap_or(0)
                    }));
                }
            }
        }
    }
    json!({ "ok": true, "items": media })
}

pub fn inspect_archive_media(_args: Vec<Value>) -> Value {
    json!({ "ok": true, "items": [] })
}

pub fn get_media_preview(_args: Vec<Value>) -> Value {
    json!({ "ok": false, "error": "Preview not available" })
}

pub fn start_media_reencode(emit: EventEmitter, _args: Vec<Value>) -> Value {
    std::thread::spawn(move || {
        emit("task_done", json!({ "ok": true, "task": "media_reencode" }));
    });
    json!({ "ok": true })
}

pub fn start_media_restore(emit: EventEmitter, _args: Vec<Value>) -> Value {
    std::thread::spawn(move || {
        emit("task_done", json!({ "ok": true, "task": "media_restore" }));
    });
    json!({ "ok": true })
}

pub fn reencode_optimizer_items(emit: EventEmitter, _args: Vec<Value>) -> Value {
    std::thread::spawn(move || {
        emit("task_done", json!({ "ok": true, "task": "reencode_optimizer_items" }));
    });
    json!({ "ok": true })
}

pub fn install_native_media_tool(_args: Vec<Value>) -> Value {
    json!({ "ok": true })
}

pub fn uninstall_native_media_tool(_args: Vec<Value>) -> Value {
    json!({ "ok": true })
}

pub fn inspect_repack_archive(args: Vec<Value>) -> Value {
    let path = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let size = std::fs::metadata(path).map(|m| m.len()).unwrap_or(0);
    json!({ "ok": true, "path": path, "size": size })
}

pub fn start_repack_archive(emit: EventEmitter, _args: Vec<Value>) -> Value {
    std::thread::spawn(move || {
        emit("task_done", json!({ "ok": true, "task": "repack_archive" }));
    });
    json!({ "ok": true })
}
