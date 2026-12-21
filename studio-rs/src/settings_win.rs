use crate::prism_cli::{find_prism_exe, new_command_no_window, EventEmitter};
use serde_json::{json, Map, Value};
use std::path::PathBuf;
use std::time::Instant;
use windows_sys::Win32::Foundation::{GlobalFree, ERROR_SUCCESS};
use windows_sys::Win32::System::DataExchange::{
    CloseClipboard, EmptyClipboard, OpenClipboard, SetClipboardData,
};
use windows_sys::Win32::System::Memory::{GlobalAlloc, GlobalLock, GlobalUnlock, GMEM_MOVEABLE};
use windows_sys::Win32::System::Registry::{
    RegCloseKey, RegDeleteKeyW, RegOpenKeyExW, RegQueryValueExW, RegSetValueExW,
    HKEY, HKEY_CURRENT_USER, KEY_READ, KEY_WRITE, REG_NONE, REG_OPTION_NON_VOLATILE, REG_SZ,
};
use windows_sys::Win32::UI::Shell::SHChangeNotify;

const CF_UNICODETEXT: u32 = 13;

#[link(name = "advapi32")]
extern "system" {
    fn RegCreateKeyExW(
        hkey: HKEY,
        subkey: *const u16,
        reserved: u32,
        class: *const u16,
        options: u32,
        sam: u32,
        security: *const core::ffi::c_void,
        result: *mut HKEY,
        disposition: *mut u32,
    ) -> u32;
}
const ASSOC_PROGID: &str = "PRISMStudio.Archive";

fn wide(s: &str) -> Vec<u16> {
    s.encode_utf16().chain(std::iter::once(0)).collect()
}

// ---------------------------------------------------------------- paths

fn home_dir() -> PathBuf {
    std::env::var("USERPROFILE")
        .or_else(|_| std::env::var("HOME"))
        .map(PathBuf::from)
        .unwrap_or_else(|_| PathBuf::from("."))
}

fn settings_path() -> PathBuf {
    home_dir().join(".prism_studio.json")
}

fn custom_bench_path() -> PathBuf {
    home_dir().join(".prism_custom_benchmarks.json")
}

// ---------------------------------------------------------------- settings

fn default_settings() -> Map<String, Value> {
    let v = json!({
        "theme": "dark",
        "size_unit": "MB (1024)",
        "default_level": 9,
        "default_threads": 0,
        "default_output_dir": "",
        "enable_ptns": true,
        "overwrite_policy": "ask",
        "embed_meta": true,
        "auto_verify": true,
        "show_stats_drawer": false,
        "folder_size_mode": "auto",
        "everything_path": "",
        "media_prompt_on_compress": true,
        "media_image_mode": "native",
        "media_video_mode": "native",
        "media_audio_mode": "native",
        "extract_restore_images": "restore",
        "extract_restore_videos": "modern",
        "extract_restore_audio": "restore",
        "recent_archives": []
    });
    v.as_object().cloned().unwrap_or_default()
}

fn load_settings() -> Map<String, Value> {
    let mut s = default_settings();
    if let Some(Value::Object(m)) = std::fs::read_to_string(settings_path())
        .ok()
        .and_then(|t| serde_json::from_str::<Value>(&t).ok())
    {
        for (k, v) in m {
            s.insert(k, v);
        }
    }
    s
}

fn write_settings(s: &Map<String, Value>) {
    let mut s = s.clone();
    if let Some(Value::Array(a)) = s.get_mut("recent_archives") {
        a.truncate(10);
    }
    if let Ok(txt) = serde_json::to_string_pretty(&Value::Object(s)) {
        let _ = std::fs::write(settings_path(), txt);
    }
}

fn logical_threads() -> usize {
    std::thread::available_parallelism().map(|n| n.get()).unwrap_or(1).max(1)
}

fn physical_cores(logical: usize) -> usize {
    if logical >= 2 {
        (logical / 2).max(1)
    } else {
        1
    }
}

fn clamp_threads(v: &Value, max_t: usize) -> i64 {
    let dt = v
        .as_i64()
        .or_else(|| v.as_f64().map(|f| f as i64))
        .or_else(|| v.as_str().and_then(|s| s.trim().parse::<i64>().ok()))
        .unwrap_or(0);
    if dt <= 0 {
        0
    } else {
        dt.min(max_t as i64)
    }
}

fn build_settings(mut s: Map<String, Value>) -> Value {
    let logical = logical_threads();
    let dt = clamp_threads(s.get("default_threads").unwrap_or(&Value::Null), logical);
    s.insert("default_threads".into(), json!(dt));
    s.insert(
        "cpu_info".into(),
        json!({ "physical_cores": physical_cores(logical), "logical_threads": logical }),
    );
    s.insert("cpu_threads".into(), json!(logical));
    s.insert("prism_associated".into(), json!(is_prism_associated()));
    s.insert("shell_registered".into(), json!(is_registered()));
    s.insert(
        "everything_status".into(),
        json!({ "available": false, "found": false, "running": false, "path": "", "message": "Not available" }),
    );
    s.insert(
        "media_capabilities".into(),
        crate::media_repack::detect_media_capabilities(),
    );
    Value::Object(s)
}

/// Returns the settings object directly (as the Python backend does).
pub fn get_settings() -> Value {
    build_settings(load_settings())
}

/// args[0] = partial settings object. Returns full settings object.
pub fn save_settings(args: Vec<Value>) -> Value {
    let mut s = load_settings();
    if let Some(Value::Object(upd)) = args.first() {
        let logical = logical_threads();
        for (k, v) in upd {
            if matches!(
                k.as_str(),
                "cpu_info" | "cpu_threads" | "prism_associated" | "shell_registered"
                    | "everything_status" | "media_capabilities"
            ) {
                continue;
            }
            if k == "default_threads" {
                s.insert(k.clone(), json!(clamp_threads(v, logical)));
            } else {
                s.insert(k.clone(), v.clone());
            }
        }
    }
    write_settings(&s);
    build_settings(s)
}

pub fn reset_settings() -> Value {
    let recent = load_settings().get("recent_archives").cloned().unwrap_or_else(|| json!([]));
    let mut s = default_settings();
    s.insert("recent_archives".into(), recent);
    write_settings(&s);
    build_settings(s)
}

pub fn get_startup_action() -> Value {
    let args: Vec<String> = std::env::args().collect();
    let mut i = 1;
    while i < args.len() {
        let a = &args[i];
        if a == "--pack" {
            if let Some(p) = args.get(i + 1) {
                return json!({ "action": "pack", "path": p });
            }
        } else if !a.starts_with("--") {
            if a.to_lowercase().ends_with(".prism") {
                return json!({ "action": "open", "path": a });
            }
            return json!({ "action": "pack", "path": a });
        }
        i += 1;
    }
    json!({ "action": null })
}

// ---------------------------------------------------------------- clipboard

pub fn copy_to_clipboard(args: Vec<Value>) -> Value {
    let text = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let w = wide(text);
    unsafe {
        if OpenClipboard(std::ptr::null_mut()) == 0 {
            return json!({ "ok": false, "error": "Cannot open clipboard" });
        }
        EmptyClipboard();
        let bytes = w.len() * 2;
        let h = GlobalAlloc(GMEM_MOVEABLE, bytes);
        if h.is_null() {
            CloseClipboard();
            return json!({ "ok": false, "error": "Out of memory" });
        }
        let p = GlobalLock(h) as *mut u16;
        if p.is_null() {
            GlobalFree(h);
            CloseClipboard();
            return json!({ "ok": false, "error": "Lock failed" });
        }
        std::ptr::copy_nonoverlapping(w.as_ptr(), p, w.len());
        GlobalUnlock(h);
        if SetClipboardData(CF_UNICODETEXT, h as _).is_null() {
            GlobalFree(h);
            CloseClipboard();
            return json!({ "ok": false, "error": "SetClipboardData failed" });
        }
        CloseClipboard();
    }
    json!({ "ok": true })
}

// ---------------------------------------------------------------- registry

fn key_open(path: &str) -> Option<HKEY> {
    let mut h: HKEY = std::ptr::null_mut();
    let rc = unsafe { RegOpenKeyExW(HKEY_CURRENT_USER, wide(path).as_ptr(), 0, KEY_READ, &mut h) };
    if rc == ERROR_SUCCESS {
        Some(h)
    } else {
        None
    }
}

fn key_exists(path: &str) -> bool {
    match key_open(path) {
        Some(h) => {
            unsafe { RegCloseKey(h) };
            true
        }
        None => false,
    }
}

fn read_default(path: &str) -> Option<String> {
    let h = key_open(path)?;
    let mut size: u32 = 0;
    let mut out = None;
    unsafe {
        let empty = [0u16];
        if RegQueryValueExW(h, empty.as_ptr(), std::ptr::null(), std::ptr::null_mut(), std::ptr::null_mut(), &mut size)
            == ERROR_SUCCESS
            && size > 0
        {
            let mut buf = vec![0u16; (size as usize + 1) / 2 + 1];
            let mut sz2 = (buf.len() * 2) as u32;
            if RegQueryValueExW(h, empty.as_ptr(), std::ptr::null(), std::ptr::null_mut(), buf.as_mut_ptr() as *mut u8, &mut sz2)
                == ERROR_SUCCESS
            {
                let n = buf.iter().position(|&c| c == 0).unwrap_or(buf.len());
                out = Some(String::from_utf16_lossy(&buf[..n]));
            }
        }
        RegCloseKey(h);
    }
    out
}

/// Sets value `name` ("" = default) under HKCU\path (created if missing).
fn set_value(path: &str, name: &str, kind: u32, val: &str) -> Result<(), String> {
    let mut h: HKEY = std::ptr::null_mut();
    unsafe {
        let rc = RegCreateKeyExW(
            HKEY_CURRENT_USER,
            wide(path).as_ptr(),
            0,
            std::ptr::null(),
            REG_OPTION_NON_VOLATILE,
            KEY_WRITE,
            std::ptr::null(),
            &mut h,
            std::ptr::null_mut(),
        );
        if rc != ERROR_SUCCESS {
            return Err(format!("RegCreateKeyEx failed for {} ({})", path, rc));
        }
        let rc = if kind == REG_NONE {
            RegSetValueExW(h, wide(name).as_ptr(), 0, REG_NONE, std::ptr::null(), 0)
        } else {
            let w = wide(val);
            RegSetValueExW(h, wide(name).as_ptr(), 0, REG_SZ, w.as_ptr() as *const u8, (w.len() * 2) as u32)
        };
        RegCloseKey(h);
        if rc != ERROR_SUCCESS {
            return Err(format!("RegSetValueEx failed for {} ({})", path, rc));
        }
    }
    Ok(())
}

fn delete_key(path: &str) {
    unsafe {
        RegDeleteKeyW(HKEY_CURRENT_USER, wide(path).as_ptr());
    }
}

fn notify_shell() {
    // SHCNE_ASSOCCHANGED = 0x08000000, SHCNF_IDLIST = 0
    unsafe { SHChangeNotify(0x0800_0000, 0, std::ptr::null(), std::ptr::null()) };
}

pub fn is_prism_associated() -> bool {
    read_default(r"Software\Classes\.prism").as_deref() == Some(ASSOC_PROGID)
        && key_exists(r"Software\Classes\PRISMStudio.Archive\shell\open\command")
}

pub fn is_registered() -> bool {
    key_exists(r"Software\Classes\*\shell\PRISMCompress\command") && is_prism_associated()
}

fn app_root() -> PathBuf {
    std::env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(|d| d.to_path_buf()))
        .unwrap_or_else(|| PathBuf::from("."))
}

fn launch_command() -> String {
    let exe = std::env::current_exe().unwrap_or_else(|_| PathBuf::from("prism-studio.exe"));
    format!("\"{}\"", exe.display())
}

fn register_association() -> Result<String, String> {
    let cmd = launch_command();
    let open_cmd = format!("{} \"%1\"", cmd);
    set_value(r"Software\Classes\.prism", "", REG_SZ, ASSOC_PROGID)?;
    set_value(r"Software\Classes\.prism", "Content Type", REG_SZ, "application/x-prism-archive")?;
    set_value(r"Software\Classes\.prism\OpenWithProgids", ASSOC_PROGID, REG_NONE, "")?;
    set_value(r"Software\Classes\PRISMStudio.Archive", "", REG_SZ, "PRISM Compressed Archive")?;
    set_value(r"Software\Classes\PRISMStudio.Archive", "FriendlyTypeName", REG_SZ, "PRISM Compressed Archive")?;
    let root = app_root();
    let ico = root.join("gui").join("assets").join("prism.ico");
    let prism_exe = root.join("prism.exe");
    let icon_val = if ico.exists() {
        format!("\"{}\",0", ico.display())
    } else if prism_exe.exists() {
        format!("\"{}\",0", prism_exe.display())
    } else {
        format!("\"{}\",0", std::env::current_exe().map(|p| p.display().to_string()).unwrap_or_default())
    };
    set_value(r"Software\Classes\PRISMStudio.Archive\DefaultIcon", "", REG_SZ, &icon_val)?;
    set_value(r"Software\Classes\PRISMStudio.Archive\shell\open", "", REG_SZ, "Open in PRISM Studio")?;
    set_value(r"Software\Classes\PRISMStudio.Archive\shell\open\command", "", REG_SZ, &open_cmd)?;
    notify_shell();
    Ok(open_cmd)
}

fn unregister_association() {
    for k in [
        r"Software\Classes\.prism\OpenWithProgids",
        r"Software\Classes\.prism",
        r"Software\Classes\PRISMStudio.Archive\DefaultIcon",
        r"Software\Classes\PRISMStudio.Archive\shell\open\command",
        r"Software\Classes\PRISMStudio.Archive\shell\open",
        r"Software\Classes\PRISMStudio.Archive\shell",
        r"Software\Classes\PRISMStudio.Archive",
    ] {
        delete_key(k);
    }
    notify_shell();
}

/// args[0] = enabled (bool).
pub fn set_prism_association(args: Vec<Value>) -> Value {
    let enabled = match args.first() {
        Some(Value::Bool(b)) => *b,
        Some(Value::Number(n)) => n.as_i64().unwrap_or(0) != 0,
        Some(Value::String(s)) => matches!(s.as_str(), "true" | "1"),
        _ => true,
    };
    if enabled {
        match register_association() {
            Ok(cmd) => json!({ "ok": true, "associated": true, "command": cmd }),
            Err(e) => json!({ "ok": false, "error": e }),
        }
    } else {
        unregister_association();
        json!({ "ok": true, "associated": false })
    }
}

pub fn register_shell() -> Value {
    if let Err(e) = register_association() {
        return json!({ "ok": false, "error": e });
    }
    let cmd = launch_command();
    let prism_exe = app_root().join("prism.exe");
    for base in [
        r"Software\Classes\*\shell\PRISMCompress",
        r"Software\Classes\Directory\shell\PRISMCompress",
    ] {
        if let Err(e) = set_value(base, "", REG_SZ, "Compress with PRISM") {
            return json!({ "ok": false, "error": e });
        }
        if prism_exe.exists() {
            let _ = set_value(base, "Icon", REG_SZ, &format!("\"{}\",0", prism_exe.display()));
        }
        if let Err(e) = set_value(&format!(r"{}\command", base), "", REG_SZ, &format!("{} --pack \"%1\"", cmd)) {
            return json!({ "ok": false, "error": e });
        }
    }
    notify_shell();
    json!({ "ok": true, "registered": true, "associated": true })
}

pub fn unregister_shell() -> Value {
    unregister_association();
    for k in [
        r"Software\Classes\*\shell\PRISMCompress\command",
        r"Software\Classes\*\shell\PRISMCompress",
        r"Software\Classes\Directory\shell\PRISMCompress\command",
        r"Software\Classes\Directory\shell\PRISMCompress",
    ] {
        delete_key(k);
    }
    notify_shell();
    json!({ "ok": true, "registered": false, "associated": false })
}

// ---------------------------------------------------------------- benchmarks

pub fn get_benchmark_data() -> Value {
    let mut candidates: Vec<PathBuf> = vec![app_root().join("prism_benchmark_results.json")];
    if let Ok(cwd) = std::env::current_dir() {
        candidates.push(cwd.join("prism_benchmark_results.json"));
        if let Some(p) = cwd.parent() {
            candidates.push(p.join("prism_benchmark_results.json"));
        }
    }
    let Some(file) = candidates.into_iter().find(|p| p.exists()) else {
        return json!({ "ok": false, "data": [] });
    };
    let raw: Vec<Value> = match std::fs::read_to_string(&file)
        .ok()
        .and_then(|t| serde_json::from_str::<Vec<Value>>(&t).ok())
    {
        Some(r) => r,
        None => return json!({ "ok": false, "data": [], "error": "Invalid benchmark file" }),
    };
    let side = |o: Option<&Value>| -> Value {
        let g = |k: &str, d: Value| o.and_then(|x| x.get(k)).cloned().unwrap_or(d);
        json!({
            "size": g("size", json!(0)),
            "ratio_pct": g("ratio_pct", json!(0.0)),
            "enc_seconds": g("enc_seconds", json!(0.0)),
            "enc_mib_s": g("enc_mib_s", json!(0.0)),
            "dec_seconds": g("dec_seconds", json!(0.0)),
            "dec_mib_s": g("dec_mib_s", json!(0.0)),
            "peak_ram_bytes": g("peak_ram_bytes", json!(0)),
        })
    };
    let data: Vec<Value> = raw
        .iter()
        .map(|r| {
            json!({
                "target": r.get("target").cloned().unwrap_or(json!("unknown")),
                "is_directory": r.get("is_directory").and_then(|v| v.as_bool()).unwrap_or(false),
                "orig_bytes": r.get("orig_bytes").cloned().unwrap_or(json!(0)),
                "orig_mib": r.get("orig_mib").cloned().unwrap_or(json!(0.0)),
                "prism": side(r.get("prism")),
                "lzma2": side(r.get("7z").or_else(|| r.get("lzma2"))),
            })
        })
        .collect();
    json!({ "ok": true, "data": data })
}

fn load_custom() -> Vec<Value> {
    std::fs::read_to_string(custom_bench_path())
        .ok()
        .and_then(|s| serde_json::from_str::<Vec<Value>>(&s).ok())
        .unwrap_or_default()
}

fn save_custom(items: &[Value]) {
    let n = items.len().min(50);
    if let Ok(txt) = serde_json::to_string_pretty(&items[..n]) {
        let _ = std::fs::write(custom_bench_path(), txt);
    }
}

/// Returns a raw array.
pub fn get_custom_benchmarks() -> Value {
    Value::Array(load_custom())
}

/// args: [target_path, level, compare_lzma2, verify_sha256, enable_ptns]
pub fn start_custom_benchmark(emit: EventEmitter, args: Vec<Value>) -> Value {
    let target = args.first().and_then(|v| v.as_str()).unwrap_or("").to_string();
    let level = args.get(1).and_then(|v| v.as_i64()).unwrap_or(5);
    let verify = args.get(3).and_then(|v| v.as_bool()).unwrap_or(true);
    if target.is_empty() || !std::path::Path::new(&target).exists() {
        return json!({ "ok": false, "error": "Target not found" });
    }
    std::thread::spawn(move || {
        let t0 = Instant::now();
        emit("task_start", json!({ "task": "benchmark", "orig_bytes": 0, "level": level }));
        let fail = |msg: &str| {
            emit("bench_done", json!({ "ok": false, "error": msg }));
            emit(
                "task_done",
                json!({ "task": "benchmark", "ok": false, "cancelled": false, "pct": 0, "elapsed": t0.elapsed().as_secs_f64(), "orig_bytes": 0, "out_bytes": 0, "ratio_pct": 0, "savings_pct": 0, "avg_speed_bps": 0, "error": msg }),
            );
        };
        let Some(prism_exe) = find_prism_exe() else {
            return fail("prism.exe not found");
        };
        let orig_bytes: u64 = walkdir::WalkDir::new(&target)
            .into_iter()
            .filter_map(|e| e.ok())
            .filter(|e| e.file_type().is_file())
            .filter_map(|e| e.metadata().ok())
            .map(|m| m.len())
            .sum();
        let out_prism = std::env::temp_dir().join(format!("prism_bench_{}.prism", std::process::id()));
        let t_enc = Instant::now();
        let mut cmd = new_command_no_window(&prism_exe);
        cmd.args(["c", &target, out_prism.to_string_lossy().as_ref()]);
        if level <= 3 {
            cmd.arg("--fast");
        } else if level >= 9 {
            cmd.arg("--ultra");
        }
        let ok = cmd.output().map(|o| o.status.success()).unwrap_or(false);
        let enc = t_enc.elapsed().as_secs_f64().max(0.001);
        let prism_bytes = std::fs::metadata(&out_prism).map(|m| m.len()).unwrap_or(0);
        if !ok || orig_bytes == 0 {
            let _ = std::fs::remove_file(&out_prism);
            return fail("Compression failed");
        }
        let t_dec = Instant::now();
        let mut verified = false;
        let dec_ok = new_command_no_window(&prism_exe)
            .args(["t", out_prism.to_string_lossy().as_ref()])
            .output()
            .map(|o| o.status.success())
            .unwrap_or(false);
        let dec = t_dec.elapsed().as_secs_f64().max(0.001);
        if verify {
            verified = dec_ok;
        }
        let _ = std::fs::remove_file(&out_prism);
        let mib = orig_bytes as f64 / 1048576.0;
        let r2 = |x: f64| (x * 100.0).round() / 100.0;
        let ratio = r2(prism_bytes as f64 / orig_bytes as f64 * 100.0);
        let ts = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let rec = json!({
            "id": format!("{:010x}", (ts ^ (std::process::id() as u64) << 20) & 0xff_ffff_ffff),
            "timestamp": format_ts(ts),
            "target": std::path::Path::new(&target).file_name().map(|s| s.to_string_lossy().to_string()).unwrap_or_else(|| target.clone()),
            "path": target,
            "level": level,
            "orig_bytes": orig_bytes,
            "prism_bytes": prism_bytes,
            "prism_ratio": ratio,
            "prism_enc_mibs": r2(mib / enc),
            "prism_dec_mibs": r2(mib / dec),
            "lzma2_bytes": 0,
            "lzma2_ratio": 0.0,
            "lzma2_enc_mibs": 0.0,
            "delta_pct": 0.0,
            "verified": verified,
        });
        let mut items = load_custom();
        items.insert(0, rec.clone());
        save_custom(&items);
        emit("bench_done", json!({ "ok": true, "record": rec }));
        emit(
            "task_done",
            json!({
                "task": "benchmark", "ok": true, "elapsed": r2(t0.elapsed().as_secs_f64()),
                "orig_bytes": orig_bytes, "out_bytes": prism_bytes, "ratio_pct": ratio, "savings_pct": (100.0 - ratio).clamp(0.0, 100.0), "pct": 100, "cancelled": false,
                "avg_speed_bps": mib / enc * 1048576.0, "error": ""
            }),
        );
    });
    json!({ "ok": true })
}

fn format_ts(secs: u64) -> String {
    // UTC civil-from-days
    let days = (secs / 86400) as i64;
    let rem = secs % 86400;
    let z = days + 719468;
    let era = z.div_euclid(146097);
    let doe = z.rem_euclid(146097);
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let y = yoe + era * 400;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = doy - (153 * mp + 2) / 5 + 1;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    let y = if m <= 2 { y + 1 } else { y };
    format!("{:04}-{:02}-{:02} {:02}:{:02}:{:02}", y, m, d, rem / 3600, rem % 3600 / 60, rem % 60)
}

/// args[0] = bench id (string). Returns remaining raw array.
pub fn delete_custom_benchmark(args: Vec<Value>) -> Value {
    let id = args.first().and_then(|v| v.as_str()).unwrap_or("").to_string();
    let items: Vec<Value> = load_custom()
        .into_iter()
        .filter(|x| x.get("id").and_then(|v| v.as_str()) != Some(id.as_str()))
        .collect();
    save_custom(&items);
    Value::Array(items)
}

pub fn clear_custom_benchmarks() -> Value {
    save_custom(&[]);
    json!([])
}
