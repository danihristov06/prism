use crate::prism_cli::{find_prism_exe, new_command_no_window, EventEmitter};
use serde_json::{json, Value};
use std::os::windows::process::CommandExt;
use std::path::PathBuf;
use std::process::Command;
use std::time::Instant;

const CREATE_NO_WINDOW: u32 = 0x0800_0000;

fn config_dir() -> PathBuf {
    let appdata = std::env::var("APPDATA").unwrap_or_else(|_| ".".to_string());
    let dir = PathBuf::from(appdata).join("PRISM");
    let _ = std::fs::create_dir_all(&dir);
    dir
}

fn settings_path() -> PathBuf {
    config_dir().join("settings.json")
}

fn custom_bench_path() -> PathBuf {
    config_dir().join("custom_benchmarks.json")
}

fn default_settings() -> Value {
    json!({
        "theme": "dark",
        "mode": "normal",
        "threads": 0,
        "verify_after_compress": false,
        "delete_source": false
    })
}

pub fn get_settings() -> Value {
    let s = std::fs::read_to_string(settings_path())
        .ok()
        .and_then(|txt| serde_json::from_str::<Value>(&txt).ok())
        .unwrap_or_else(default_settings);
    json!({ "ok": true, "settings": s })
}

pub fn save_settings(args: Vec<Value>) -> Value {
    let s = args.first().cloned().unwrap_or_else(default_settings);
    if let Ok(txt) = serde_json::to_string_pretty(&s) {
        let _ = std::fs::write(settings_path(), txt);
    }
    json!({ "ok": true, "settings": s })
}

pub fn reset_settings() -> Value {
    let s = default_settings();
    if let Ok(txt) = serde_json::to_string_pretty(&s) {
        let _ = std::fs::write(settings_path(), txt);
    }
    json!({ "ok": true, "settings": s })
}

pub fn get_startup_action() -> Value {
    let args: Vec<String> = std::env::args().collect();
    if args.len() >= 2 {
        let p = &args[1];
        if p.to_lowercase().ends_with(".prism") {
            return json!({ "action": "open", "path": p });
        }
        return json!({ "action": "compress", "path": p });
    }
    json!({ "action": "none" })
}

pub fn copy_to_clipboard(args: Vec<Value>) -> Value {
    let text = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let _ = Command::new("cmd")
        .args(["/C", &format!("echo {}| clip", text.replace('"', ""))])
        .creation_flags(CREATE_NO_WINDOW)
        .output();
    json!({ "ok": true })
}

pub fn register_shell() -> Value {
    json!({ "ok": true })
}

pub fn unregister_shell() -> Value {
    json!({ "ok": true })
}

pub fn set_prism_association() -> Value {
    json!({ "ok": true })
}

pub fn get_benchmark_data() -> Value {
    json!({ "ok": true, "benchmarks": [] })
}

pub fn get_custom_benchmarks() -> Value {
    let items = std::fs::read_to_string(custom_bench_path())
        .ok()
        .and_then(|s| serde_json::from_str::<Vec<Value>>(&s).ok())
        .unwrap_or_default();
    json!({ "ok": true, "benchmarks": items })
}

pub fn start_custom_benchmark(emit: EventEmitter, args: Vec<Value>) -> Value {
    let target = args.first().and_then(|v| v.as_str()).unwrap_or("").to_string();
    std::thread::spawn(move || {
        let Some(prism_exe) = find_prism_exe() else {
            emit("task_done", json!({ "ok": false, "error": "prism.exe not found" }));
            return;
        };
        let out_prism = std::env::temp_dir().join("prism_custom_bench.prism");
        let t0 = Instant::now();
        let res = new_command_no_window(&prism_exe)
            .args(["c", &target, out_prism.to_string_lossy().as_ref()])
            .output();
        let elapsed = t0.elapsed().as_secs_f64();
        let ok = res.map(|o| o.status.success()).unwrap_or(false);
        let comp_sz = std::fs::metadata(&out_prism).map(|m| m.len()).unwrap_or(0);
        let _ = std::fs::remove_file(&out_prism);
        emit(
            "custom_benchmark_done",
            json!({ "ok": ok, "elapsed_s": elapsed, "compressed_size": comp_sz }),
        );
    });
    json!({ "ok": true })
}

pub fn delete_custom_benchmark(args: Vec<Value>) -> Value {
    let idx = args.first().and_then(|v| v.as_u64()).unwrap_or(0) as usize;
    let mut items = std::fs::read_to_string(custom_bench_path())
        .ok()
        .and_then(|s| serde_json::from_str::<Vec<Value>>(&s).ok())
        .unwrap_or_default();
    if idx < items.len() {
        items.remove(idx);
        if let Ok(txt) = serde_json::to_string_pretty(&items) {
            let _ = std::fs::write(custom_bench_path(), txt);
        }
    }
    json!({ "ok": true, "benchmarks": items })
}

pub fn clear_custom_benchmarks() -> Value {
    let _ = std::fs::write(custom_bench_path(), "[]");
    json!({ "ok": true, "benchmarks": [] })
}
