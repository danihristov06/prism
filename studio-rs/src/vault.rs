use crate::prism_cli::{find_prism_exe, new_command_no_window};
use serde_json::{json, Value};
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::Command;

const CREATE_NO_WINDOW: u32 = 0x0800_0000;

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

fn write_vault_items(items: &[Value]) {
    let p = vault_json_path();
    if let Ok(s) = serde_json::to_string_pretty(items) {
        let _ = std::fs::write(p, s);
    }
}

pub fn vault_list() -> Value {
    json!({ "ok": true, "items": read_vault_items() })
}

pub fn vault_add(args: Vec<Value>) -> Value {
    let src = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let Some(prism_exe) = find_prism_exe() else {
        return json!({ "ok": false, "error": "prism.exe not found" });
    };
    let archive_path = format!("{}.prism", src);
    let out = new_command_no_window(&prism_exe)
        .args(["c", src, &archive_path])
        .output();
    match out {
        Ok(o) if o.status.success() => {
            let mut items = read_vault_items();
            let comp_size = std::fs::metadata(&archive_path).map(|m| m.len()).unwrap_or(0);
            items.push(json!({
                "source": src,
                "archive": archive_path,
                "compressed_size": comp_size
            }));
            write_vault_items(&items);
            json!({ "ok": true, "items": items })
        }
        Ok(o) => json!({ "ok": false, "error": String::from_utf8_lossy(&o.stderr).to_string() }),
        Err(e) => json!({ "ok": false, "error": e.to_string() }),
    }
}

pub fn vault_open(args: Vec<Value>) -> Value {
    let archive = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let _ = Command::new("explorer")
        .args(["/select,", archive])
        .creation_flags(CREATE_NO_WINDOW)
        .spawn();
    json!({ "ok": true })
}

pub fn vault_restore(args: Vec<Value>) -> Value {
    let archive = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let target = args.get(1).and_then(|v| v.as_str()).unwrap_or("");
    let Some(prism_exe) = find_prism_exe() else {
        return json!({ "ok": false, "error": "prism.exe not found" });
    };
    let out_dir = if target.is_empty() {
        Path::new(archive)
            .parent()
            .unwrap_or(Path::new("."))
            .to_string_lossy()
            .to_string()
    } else {
        target.to_string()
    };
    let out = new_command_no_window(&prism_exe)
        .args(["d", archive, &out_dir])
        .output();
    match out {
        Ok(o) if o.status.success() => json!({ "ok": true }),
        Ok(o) => json!({ "ok": false, "error": String::from_utf8_lossy(&o.stderr).to_string() }),
        Err(e) => json!({ "ok": false, "error": e.to_string() }),
    }
}

pub fn vault_remove(args: Vec<Value>) -> Value {
    let archive = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let mut items = read_vault_items();
    items.retain(|it| it["archive"].as_str().unwrap_or("") != archive);
    write_vault_items(&items);
    json!({ "ok": true, "items": items })
}
