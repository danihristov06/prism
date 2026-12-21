use crate::prism_cli::EventEmitter;
use serde_json::{json, Value};
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::UNIX_EPOCH;
use walkdir::WalkDir;

const CREATE_NO_WINDOW: u32 = 0x0800_0000;

fn home_dir() -> PathBuf {
    std::env::var("USERPROFILE")
        .map(PathBuf::from)
        .unwrap_or_else(|_| PathBuf::from("C:\\"))
}

fn resolve_known_folder(alias: &str) -> Option<PathBuf> {
    let key = alias.trim().to_lowercase();
    if key.is_empty() {
        return None;
    }
    let home = home_dir();
    let p = match key.as_str() {
        "downloads" | "download" | "dl" => home.join("Downloads"),
        "documents" | "docs" | "doc" | "my documents" => home.join("Documents"),
        "desktop" => home.join("Desktop"),
        "pictures" | "photos" | "pics" | "images" => home.join("Pictures"),
        "videos" | "movies" => home.join("Videos"),
        "music" => home.join("Music"),
        "home" | "user" | "profile" | "~" => home,
        "appdata" | "roaming" => std::env::var("APPDATA")
            .map(PathBuf::from)
            .unwrap_or_else(|_| home.join("AppData").join("Roaming")),
        "localappdata" => std::env::var("LOCALAPPDATA")
            .map(PathBuf::from)
            .unwrap_or_else(|_| home.join("AppData").join("Local")),
        "temp" | "tmp" => std::env::temp_dir(),
        "onedrive" => std::env::var("OneDrive")
            .map(PathBuf::from)
            .unwrap_or_else(|_| home.join("OneDrive")),
        "program files" | "programfiles" => std::env::var("ProgramFiles")
            .map(PathBuf::from)
            .unwrap_or_else(|_| PathBuf::from(r"C:\Program Files")),
        "windows" | "win" => std::env::var("SystemRoot")
            .map(PathBuf::from)
            .unwrap_or_else(|_| PathBuf::from(r"C:\Windows")),
        _ => return None,
    };
    Some(p)
}

fn clean_path_str(p: &Path) -> String {
    p.to_string_lossy().trim_start_matches(r"\\?\").to_string()
}

pub fn fs_resolve_path(args: Vec<Value>) -> Value {
    let raw = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let s = raw.trim().trim_matches('"');
    let lower = s.to_lowercase();
    if s.is_empty() || matches!(lower.as_str(), "drives" | "my computer" | "this pc") {
        return json!({ "ok": true, "kind": "drives", "path": "" });
    }

    let mut expanded = if let Some(known) = resolve_known_folder(s) {
        known
    } else {
        let sep_idx = s.find(['\\', '/']).unwrap_or(s.len());
        let head = &s[..sep_idx];
        let tail = if sep_idx < s.len() { &s[sep_idx + 1..] } else { "" };
        if let Some(known_head) = resolve_known_folder(head) {
            if tail.is_empty() {
                known_head
            } else {
                known_head.join(tail)
            }
        } else {
            PathBuf::from(s)
        }
    };

    let exp_str = expanded.to_string_lossy().to_string();
    if exp_str.len() == 2 && exp_str.as_bytes()[1] == b':' {
        expanded = PathBuf::from(format!("{}\\", exp_str));
    }

    let abs_p = expanded.canonicalize().unwrap_or(expanded);
    let abs_str = clean_path_str(&abs_p);
    if !abs_p.exists() {
        return json!({ "ok": false, "error": format!("Path not found: {}", abs_str) });
    }
    if abs_p.is_dir() {
        return json!({ "ok": true, "kind": "dir", "path": abs_str });
    }
    if abs_str.to_lowercase().ends_with(".prism") {
        return json!({ "ok": true, "kind": "prism", "path": abs_str });
    }
    json!({ "ok": true, "kind": "file", "path": abs_str })
}

pub fn fs_list(args: Vec<Value>) -> Value {
    let raw = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let query = args.get(1).and_then(|v| v.as_str()).unwrap_or("").trim().to_lowercase();

    if raw.is_empty() {
        let mut items = Vec::new();
        for letter in b'A'..=b'Z' {
            let root = format!("{}:\\", letter as char);
            if Path::new(&root).exists() {
                items.push(json!({
                    "name": root,
                    "path": root,
                    "is_dir": true,
                    "is_prism": false,
                    "size": 0,
                    "mtime": 0,
                }));
            }
        }
        return json!({ "path": "", "parent": "", "items": items });
    }

    let dir = PathBuf::from(raw);
    let abs_dir = dir.canonicalize().unwrap_or(dir);
    let abs_str = clean_path_str(&abs_dir);
    let parent = abs_dir
        .parent()
        .map(clean_path_str)
        .filter(|p| p != &abs_str)
        .unwrap_or_default();

    let rd = match std::fs::read_dir(&abs_dir) {
        Ok(rd) => rd,
        Err(e) => {
            return json!({
                "path": abs_str,
                "parent": parent,
                "items": [],
                "error": e.to_string()
            });
        }
    };

    let mut dirs = Vec::new();
    let mut files = Vec::new();
    for entry in rd.flatten() {
        let name = entry.file_name().to_string_lossy().to_string();
        if !query.is_empty() && !name.to_lowercase().contains(&query) {
            continue;
        }
        let path = entry.path();
        let meta = match entry.metadata() {
            Ok(m) => m,
            Err(_) => continue,
        };
        let is_dir = meta.is_dir();
        let size: i64 = if is_dir { -1 } else { meta.len() as i64 };
        let mtime = meta
            .modified()
            .ok()
            .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let is_prism = !is_dir && name.to_lowercase().ends_with(".prism");
        let rec = json!({
            "name": name,
            "path": clean_path_str(&path),
            "is_dir": is_dir,
            "is_prism": is_prism,
            "size": size,
            "size_source": "",
            "mtime": mtime,
        });
        if is_dir {
            dirs.push(rec);
        } else {
            files.push(rec);
        }
    }

    let by_name = |a: &Value, b: &Value| {
        a["name"]
            .as_str()
            .unwrap_or("")
            .to_lowercase()
            .cmp(&b["name"].as_str().unwrap_or("").to_lowercase())
    };
    dirs.sort_by(by_name);
    files.sort_by(by_name);
    dirs.extend(files);

    json!({
        "path": abs_str,
        "parent": parent,
        "items": dirs
    })
}

pub fn fs_create_folder(args: Vec<Value>) -> Value {
    let parent_dir = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let name = args.get(1).and_then(|v| v.as_str()).unwrap_or("");
    let clean = name.trim();
    if clean.is_empty() || clean.chars().any(|c| matches!(c, '\\' | '/' | ':' | '*' | '?' | '"' | '<' | '>' | '|')) {
        return json!({ "ok": false, "error": "Invalid folder name" });
    }
    if parent_dir.is_empty() || !Path::new(parent_dir).is_dir() {
        return json!({ "ok": false, "error": "Invalid parent directory" });
    }
    let target = Path::new(parent_dir).join(clean);
    if target.exists() {
        return json!({ "ok": false, "error": "Folder already exists" });
    }
    match std::fs::create_dir_all(&target) {
        Ok(_) => json!({ "ok": true, "path": clean_path_str(&target) }),
        Err(e) => json!({ "ok": false, "error": e.to_string() }),
    }
}

pub fn fs_open_in_explorer(args: Vec<Value>) -> Value {
    let path = args.first().and_then(|v| v.as_str()).unwrap_or("");
    if path.is_empty() {
        let _ = Command::new("explorer.exe")
            .arg("shell:MyComputerFolder")
            .creation_flags(CREATE_NO_WINDOW)
            .spawn();
        return json!({ "ok": true });
    }
    let p = Path::new(path);
    if !p.exists() {
        return json!({ "ok": false, "error": "Path not found" });
    }
    let abs_p = p.canonicalize().unwrap_or_else(|_| p.to_path_buf());
    let abs_str = clean_path_str(&abs_p);
    if abs_p.is_file() {
        let _ = Command::new("explorer.exe")
            .arg(format!("/select,{}", abs_str))
            .creation_flags(CREATE_NO_WINDOW)
            .spawn();
    } else {
        let _ = Command::new("explorer.exe")
            .arg(&abs_str)
            .creation_flags(CREATE_NO_WINDOW)
            .spawn();
    }
    json!({ "ok": true })
}

pub fn shell_open_path(path: &Path) -> bool {
    use std::os::windows::ffi::OsStrExt;
    use windows_sys::Win32::UI::Shell::ShellExecuteW;
    use windows_sys::Win32::UI::WindowsAndMessaging::SW_SHOWNORMAL;

    let verb: Vec<u16> = "open\0".encode_utf16().collect();
    let mut target: Vec<u16> = path.as_os_str().encode_wide().collect();
    target.push(0);
    let res = unsafe {
        ShellExecuteW(
            std::ptr::null_mut(),
            verb.as_ptr(),
            target.as_ptr(),
            std::ptr::null(),
            std::ptr::null(),
            SW_SHOWNORMAL,
        )
    };
    (res as isize) > 32
}

pub fn fs_open_os(args: Vec<Value>) -> Value {
    let path = args.first().and_then(|v| v.as_str()).unwrap_or("");
    if path.is_empty() || !Path::new(path).exists() {
        return json!({ "ok": false, "error": "Not found" });
    }
    if shell_open_path(Path::new(path)) {
        json!({ "ok": true })
    } else {
        json!({ "ok": false, "error": "Failed to open path" })
    }
}

pub fn fs_folder_sizes(emit: EventEmitter, args: Vec<Value>) -> Value {
    let request_id = args.first().and_then(|v| v.as_i64()).unwrap_or(0);
    let paths: Vec<String> = args
        .get(1)
        .and_then(|v| v.as_array())
        .map(|arr| {
            arr.iter()
                .filter_map(|x| x.as_str().map(|s| s.to_string()))
                .collect()
        })
        .unwrap_or_default();

    std::thread::spawn(move || {
        for p in paths {
            let mut total: u64 = 0;
            for e in WalkDir::new(&p).into_iter().flatten() {
                if e.file_type().is_file() {
                    total += e.metadata().map(|m| m.len()).unwrap_or(0);
                }
            }
            emit(
                "folder_size",
                json!({
                    "request_id": request_id,
                    "path": p,
                    "size": total,
                    "source": "walk"
                }),
            );
        }
        emit("folder_sizes_done", json!({ "request_id": request_id }));
    });

    json!({ "ok": true })
}

pub fn get_quick_folders() -> Value {
    let hp = home_dir();
    let mut folders = Vec::new();
    let candidates = [
        ("Downloads", hp.join("Downloads")),
        ("Pictures", hp.join("Pictures")),
        ("Videos", hp.join("Videos")),
        ("Documents", hp.join("Documents")),
        ("Desktop", hp.join("Desktop")),
        ("Games", PathBuf::from(r"C:\games")),
    ];
    for (label, p) in candidates {
        if p.exists() {
            folders.push(json!({ "label": label, "path": clean_path_str(&p) }));
        }
    }
    for letter in b'A'..=b'Z' {
        let root = format!("{}:\\", letter as char);
        if Path::new(&root).exists() {
            folders.push(json!({ "label": format!("Drive {}", root), "path": root }));
        }
    }
    Value::Array(folders)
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

    let mut out = Vec::new();
    for p in paths {
        let path = Path::new(&p);
        let abs_p = path.canonicalize().unwrap_or_else(|_| path.to_path_buf());
        let abs_str = clean_path_str(&abs_p);
        let name = abs_p
            .file_name()
            .map(|n| n.to_string_lossy().to_string())
            .unwrap_or_else(|| abs_str.clone());
        if abs_p.is_dir() {
            out.push(json!({ "path": abs_str, "name": name, "is_dir": true, "size": -1 }));
        } else if abs_p.is_file() {
            let sz = abs_p.metadata().map(|m| m.len()).unwrap_or(0);
            out.push(json!({ "path": abs_str, "name": name, "is_dir": false, "size": sz }));
        }
    }
    Value::Array(out)
}

pub fn list_folder(args: Vec<Value>) -> Value {
    fs_list(args)
}

pub fn check_conflicts(args: Vec<Value>) -> Value {
    let target_paths: Vec<String> = args
        .first()
        .and_then(|v| v.as_array())
        .map(|arr| {
            arr.iter()
                .filter_map(|x| x.as_str().map(|s| s.to_string()))
                .collect()
        })
        .unwrap_or_default();
    let conflicts: Vec<String> = target_paths
        .into_iter()
        .filter(|p| Path::new(p).is_file())
        .collect();
    let total = conflicts.len();
    let limited: Vec<String> = conflicts.into_iter().take(50).collect();
    json!({
        "has_conflicts": total > 0,
        "conflicts": limited,
        "total_conflicts": total
    })
}

pub fn check_extract_conflicts(args: Vec<Value>) -> Value {
    let archive_path = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let out_dir = args.get(1).and_then(|v| v.as_str()).unwrap_or("");
    let entries: Vec<String> = args
        .get(2)
        .and_then(|v| v.as_array())
        .map(|arr| {
            arr.iter()
                .filter_map(|x| x.as_str().map(|s| s.to_string()))
                .collect()
        })
        .unwrap_or_default();
    let create_subfolder = args.get(3).and_then(|v| v.as_bool()).unwrap_or(false);

    let mut target_root = PathBuf::from(out_dir);
    if create_subfolder && !(entries.len() == 1 && entries[0].ends_with('/')) {
        let stem = Path::new(archive_path)
            .file_stem()
            .and_then(|s| s.to_str())
            .filter(|s| !s.is_empty())
            .unwrap_or("extracted");
        target_root = target_root.join(stem);
    }

    if !target_root.exists() {
        return json!({ "has_conflicts": false, "conflicts": [], "total_conflicts": 0 });
    }

    let mut conflicts = Vec::new();
    let mut total: usize = 0;
    for rel_raw in &entries {
        let trimmed = rel_raw.trim_start_matches(['/', '\\']);
        let Some(rel) = crate::prism_cli::safe_rel_subpath(trimmed) else {
            continue;
        };
        let target = target_root.join(&rel);
        if target.is_file() {
            total += 1;
            if conflicts.len() < 50 {
                let existing_bytes = target.metadata().map(|m| m.len()).unwrap_or(0);
                conflicts.push(json!({
                    "rel": rel_raw,
                    "target": clean_path_str(&target),
                    "existing_bytes": existing_bytes,
                    "archive_bytes": 0
                }));
            }
        }
    }

    json!({
        "has_conflicts": total > 0,
        "conflicts": conflicts,
        "total_conflicts": total
    })
}

pub fn pick_files(args: Vec<Value>) -> Value {
    let multiple = args.first().and_then(|v| v.as_bool()).unwrap_or(true);
    let filter_prism = args.get(1).and_then(|v| v.as_bool()).unwrap_or(false);
    let mut dialog = rfd::FileDialog::new();
    if filter_prism {
        dialog = dialog.add_filter("PRISM Archives", &["prism"]);
    }
    let files: Vec<Value> = if multiple {
        dialog
            .pick_files()
            .unwrap_or_default()
            .into_iter()
            .map(|p| Value::String(p.to_string_lossy().to_string()))
            .collect()
    } else {
        dialog
            .pick_file()
            .map(|p| vec![Value::String(p.to_string_lossy().to_string())])
            .unwrap_or_default()
    };
    Value::Array(files)
}

pub fn pick_folder() -> Value {
    let folder = rfd::FileDialog::new()
        .pick_folder()
        .map(|p| p.to_string_lossy().to_string())
        .unwrap_or_default();
    Value::String(folder)
}

pub fn pick_save_archive(args: Vec<Value>) -> Value {
    let default_name = args
        .first()
        .and_then(|v| v.as_str())
        .unwrap_or("archive.prism");
    let file = rfd::FileDialog::new()
        .add_filter("PRISM Archives", &["prism"])
        .set_file_name(default_name)
        .save_file()
        .map(|p| p.to_string_lossy().to_string())
        .unwrap_or_default();
    Value::String(file)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn check_extract_conflicts_ignores_traversal_entries() {
        let base = std::env::temp_dir().join(format!("prism_conflict_sec_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&base);
        let out_dir = base.join("out");
        std::fs::create_dir_all(&out_dir).unwrap();
        let outside = base.join("secret.txt");
        std::fs::write(&outside, b"secret").unwrap();
        let inside = out_dir.join("normal.txt");
        std::fs::write(&inside, b"ok").unwrap();

        let res = check_extract_conflicts(vec![
            json!("archive.prism"),
            json!(out_dir.to_string_lossy()),
            json!(["../secret.txt", "C:\\Windows\\win.ini", "normal.txt"]),
            json!(false),
        ]);
        assert_eq!(res["total_conflicts"], json!(1), "{}", res);
        assert_eq!(res["conflicts"][0]["rel"], json!("normal.txt"));
        let _ = std::fs::remove_dir_all(&base);
    }
}
