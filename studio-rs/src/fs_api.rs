use serde_json::{json, Value};
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::UNIX_EPOCH;
use walkdir::WalkDir;

const CREATE_NO_WINDOW: u32 = 0x0800_0000;

pub fn fs_resolve_path(args: Vec<Value>) -> Value {
    let raw = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let p = if raw.is_empty() {
        std::env::var("USERPROFILE")
            .map(PathBuf::from)
            .unwrap_or_else(|_| PathBuf::from("C:\\"))
    } else {
        PathBuf::from(raw)
    };
    let resolved = p.canonicalize().unwrap_or(p);
    json!({
        "ok": resolved.exists(),
        "path": resolved.to_string_lossy().trim_start_matches(r"\\?\")
    })
}

pub fn fs_list(args: Vec<Value>) -> Value {
    let raw = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let dir = if raw.is_empty() {
        std::env::var("USERPROFILE")
            .map(PathBuf::from)
            .unwrap_or_else(|_| PathBuf::from("C:\\"))
    } else {
        PathBuf::from(raw)
    };

    let mut items = Vec::new();
    if let Ok(rd) = std::fs::read_dir(&dir) {
        for entry in rd.flatten() {
            let path = entry.path();
            let name = entry.file_name().to_string_lossy().to_string();
            let meta = entry.metadata().ok();
            let is_dir = meta.as_ref().map(|m| m.is_dir()).unwrap_or(false);
            let size = if is_dir {
                0
            } else {
                meta.as_ref().map(|m| m.len()).unwrap_or(0)
            };
            let mtime = meta
                .as_ref()
                .and_then(|m| m.modified().ok())
                .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
                .map(|d| d.as_secs())
                .unwrap_or(0);
            items.push(json!({
                "name": name,
                "path": path.to_string_lossy(),
                "is_dir": is_dir,
                "size": size,
                "mtime": mtime,
            }));
        }
    }
    items.sort_by(|a, b| {
        let da = a["is_dir"].as_bool().unwrap_or(false);
        let db = b["is_dir"].as_bool().unwrap_or(false);
        db.cmp(&da).then_with(|| {
            a["name"]
                .as_str()
                .unwrap_or("")
                .to_lowercase()
                .cmp(&b["name"].as_str().unwrap_or("").to_lowercase())
        })
    });

    let parent = dir
        .parent()
        .map(|p| p.to_string_lossy().to_string())
        .unwrap_or_default();

    json!({
        "ok": true,
        "path": dir.to_string_lossy(),
        "parent": parent,
        "items": items
    })
}

pub fn fs_create_folder(args: Vec<Value>) -> Value {
    let parent = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let name = args.get(1).and_then(|v| v.as_str()).unwrap_or("");
    let target = Path::new(parent).join(name);
    match std::fs::create_dir_all(&target) {
        Ok(_) => json!({ "ok": true, "path": target.to_string_lossy() }),
        Err(e) => json!({ "ok": false, "error": e.to_string() }),
    }
}

pub fn fs_open_in_explorer(args: Vec<Value>) -> Value {
    let path = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let _ = Command::new("explorer")
        .args(["/select,", path])
        .creation_flags(CREATE_NO_WINDOW)
        .spawn();
    json!({ "ok": true })
}

pub fn fs_open_os(args: Vec<Value>) -> Value {
    let path = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let _ = Command::new("cmd")
        .args(["/C", "start", "", path])
        .creation_flags(CREATE_NO_WINDOW)
        .spawn();
    json!({ "ok": true })
}

pub fn fs_folder_sizes(args: Vec<Value>) -> Value {
    let paths: Vec<String> = args
        .first()
        .and_then(|v| v.as_array())
        .map(|arr| {
            arr.iter()
                .filter_map(|x| x.as_str().map(|s| s.to_string()))
                .collect()
        })
        .unwrap_or_default();
    let mut map = serde_json::Map::new();
    for p in paths {
        let mut total: u64 = 0;
        for e in WalkDir::new(&p).into_iter().flatten() {
            if e.file_type().is_file() {
                total += e.metadata().map(|m| m.len()).unwrap_or(0);
            }
        }
        map.insert(p, json!(total));
    }
    json!({ "ok": true, "sizes": map })
}

pub fn get_quick_folders() -> Value {
    let home = std::env::var("USERPROFILE").unwrap_or_else(|_| "C:\\".to_string());
    let hp = Path::new(&home);
    let mut folders = Vec::new();
    for name in ["Desktop", "Downloads", "Documents", "Pictures", "Videos"] {
        let p = hp.join(name);
        if p.exists() {
            folders.push(json!({ "name": name, "path": p.to_string_lossy() }));
        }
    }
    for letter in b'C'..=b'Z' {
        let root = format!("{}:\\", letter as char);
        if Path::new(&root).exists() {
            folders.push(json!({ "name": root.clone(), "path": root }));
        }
    }
    json!({ "ok": true, "folders": folders })
}

pub fn inspect_paths(args: Vec<Value>) -> Value {
    let paths: Vec<String> = args
        .first()
        .and_then(|v| v.as_array())
        .map(|arr| {
            arr.iter()
                .filter_map(|x| x.as_str().map(|s| s.to_string()))
                .collect()
        })
        .unwrap_or_default();
    let mut total_size: u64 = 0;
    let mut file_count: u64 = 0;
    for p in &paths {
        let path = Path::new(p);
        if path.is_file() {
            file_count += 1;
            total_size += path.metadata().map(|m| m.len()).unwrap_or(0);
        } else if path.is_dir() {
            for e in WalkDir::new(path).into_iter().flatten() {
                if e.file_type().is_file() {
                    file_count += 1;
                    total_size += e.metadata().map(|m| m.len()).unwrap_or(0);
                }
            }
        }
    }
    json!({ "ok": true, "total_size": total_size, "file_count": file_count, "paths": paths })
}

pub fn list_folder(args: Vec<Value>) -> Value {
    fs_list(args)
}

pub fn check_conflicts(args: Vec<Value>) -> Value {
    let out_path = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let exists = !out_path.is_empty() && Path::new(out_path).exists();
    json!({ "ok": true, "exists": exists, "conflicts": if exists { vec![out_path] } else { vec![] } })
}

pub fn check_extract_conflicts(args: Vec<Value>) -> Value {
    let out_dir = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let non_empty = std::fs::read_dir(out_dir)
        .map(|mut rd| rd.next().is_some())
        .unwrap_or(false);
    json!({ "ok": true, "has_conflicts": non_empty })
}

pub fn pick_files() -> Value {
    let files = rfd::FileDialog::new()
        .pick_files()
        .unwrap_or_default()
        .into_iter()
        .map(|p| p.to_string_lossy().to_string())
        .collect::<Vec<_>>();
    json!({ "ok": !files.is_empty(), "paths": files })
}

pub fn pick_folder() -> Value {
    let folder = rfd::FileDialog::new()
        .pick_folder()
        .map(|p| p.to_string_lossy().to_string());
    json!({ "ok": folder.is_some(), "path": folder.unwrap_or_default() })
}

pub fn pick_save_archive(args: Vec<Value>) -> Value {
    let default_name = args
        .first()
        .and_then(|v| v.as_str())
        .unwrap_or("archive.prism");
    let file = rfd::FileDialog::new()
        .add_filter("PRISM Archive", &["prism"])
        .set_file_name(default_name)
        .save_file()
        .map(|p| p.to_string_lossy().to_string());
    json!({ "ok": file.is_some(), "path": file.unwrap_or_default() })
}
