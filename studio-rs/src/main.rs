#![windows_subsystem = "windows"]

mod fs_api;
mod media_repack;
mod prism_cli;
mod scanner;
mod settings_win;
mod vault;

use prism_cli::{EventEmitter, TaskState};
use serde::Deserialize;
use serde_json::{json, Value};
use std::sync::{Arc, Mutex};
use tao::dpi::LogicalSize;
use tao::event::{Event, WindowEvent};
use tao::event_loop::{ControlFlow, EventLoopBuilder, EventLoopProxy};
use tao::window::WindowBuilder;
use wry::http::{header::CONTENT_TYPE, Response};
use wry::WebViewBuilder;

const INDEX_HTML: &[u8] = include_bytes!("../../gui/ui/index.html");
const APP_JS: &[u8] = include_bytes!("../../gui/ui/app.js");
const STYLES_CSS: &[u8] = include_bytes!("../../gui/ui/styles.css");
const PRISM_ICO: &[u8] = include_bytes!("../../gui/assets/prism.ico");

#[derive(Debug)]
enum UserEvent {
    EvalJs(String),
}

#[derive(Deserialize)]
struct IpcRequest {
    id: u64,
    method: String,
    #[serde(default)]
    args: Vec<Value>,
}

fn disable_win_ecoqos() {
    use windows_sys::Win32::System::Power::{
        SetThreadExecutionState, ES_CONTINUOUS, ES_SYSTEM_REQUIRED,
    };
    use windows_sys::Win32::System::Threading::{
        GetCurrentProcess, ProcessPowerThrottling, SetPriorityClass, SetProcessInformation,
        NORMAL_PRIORITY_CLASS, PROCESS_POWER_THROTTLING_CURRENT_VERSION,
        PROCESS_POWER_THROTTLING_EXECUTION_SPEED, PROCESS_POWER_THROTTLING_STATE,
    };
    unsafe {
        let proc = GetCurrentProcess();
        SetPriorityClass(proc, NORMAL_PRIORITY_CLASS);
        let state = PROCESS_POWER_THROTTLING_STATE {
            Version: PROCESS_POWER_THROTTLING_CURRENT_VERSION,
            ControlMask: PROCESS_POWER_THROTTLING_EXECUTION_SPEED,
            StateMask: 0,
        };
        SetProcessInformation(
            proc,
            ProcessPowerThrottling,
            &state as *const _ as *const _,
            std::mem::size_of::<PROCESS_POWER_THROTTLING_STATE>() as u32,
        );
        SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
    }
}

fn dispatch_api(
    method: &str,
    args: Vec<Value>,
    task_state: &Arc<Mutex<TaskState>>,
    emit: &EventEmitter,
) -> Value {
    match method {
        "cancel_task" => prism_cli::cancel_task(task_state),
        "start_compress" => prism_cli::start_compress(task_state.clone(), emit.clone(), args),
        "start_extract" => prism_cli::start_extract(task_state.clone(), emit.clone(), args),
        "start_verify" => prism_cli::start_verify(task_state.clone(), emit.clone(), args),
        "open_archive" => prism_cli::open_archive(args),
        "open_entry_direct" => prism_cli::open_entry_direct(args),

        "fs_list" => fs_api::fs_list(args),
        "fs_resolve_path" => fs_api::fs_resolve_path(args),
        "fs_create_folder" => fs_api::fs_create_folder(args),
        "fs_open_in_explorer" => fs_api::fs_open_in_explorer(args),
        "fs_open_os" => fs_api::fs_open_os(args),
        "fs_folder_sizes" => fs_api::fs_folder_sizes(emit.clone(), args),
        "get_quick_folders" => fs_api::get_quick_folders(),
        "inspect_paths" => fs_api::inspect_paths(args),
        "list_folder" => prism_cli::list_folder(args),
        "check_conflicts" => fs_api::check_conflicts(args),
        "check_extract_conflicts" => fs_api::check_extract_conflicts(args),
        "pick_files" => fs_api::pick_files(args),
        "pick_folder" => fs_api::pick_folder(),
        "pick_save_archive" => fs_api::pick_save_archive(args),

        "get_disk_status" => scanner::get_disk_status(args),
        "start_cold_scan" => scanner::start_cold_scan(emit.clone(), args),
        "compress_cold_items" => scanner::compress_cold_items(emit.clone(), args),
        "compress_cold_together" => scanner::compress_cold_together(emit.clone(), args),

        "vault_list" => vault::vault_list(),
        "vault_add" => vault::vault_add(args),
        "vault_open" => vault::vault_open(args),
        "vault_restore" => vault::vault_restore(args),
        "vault_remove" => vault::vault_remove(args),

        "scan_media_in_sources" => media_repack::scan_media_in_sources(args),
        "inspect_archive_media" => media_repack::inspect_archive_media(args),
        "get_media_preview" => media_repack::get_media_preview(args),
        "start_media_reencode" => media_repack::start_media_reencode(emit.clone(), args),
        "start_media_restore" => media_repack::start_media_restore(emit.clone(), args),
        "reencode_optimizer_items" => media_repack::reencode_optimizer_items(emit.clone(), args),
        "install_native_media_tool" => media_repack::install_native_media_tool(args),
        "uninstall_native_media_tool" => media_repack::uninstall_native_media_tool(args),
        "inspect_repack_archive" => media_repack::inspect_repack_archive(args),
        "start_repack_archive" => media_repack::start_repack_archive(emit.clone(), args),

        "get_settings" => settings_win::get_settings(),
        "save_settings" => settings_win::save_settings(args),
        "reset_settings" => settings_win::reset_settings(),
        "get_startup_action" => settings_win::get_startup_action(),
        "copy_to_clipboard" => settings_win::copy_to_clipboard(args),
        "register_shell" => settings_win::register_shell(),
        "unregister_shell" => settings_win::unregister_shell(),
        "set_prism_association" => settings_win::set_prism_association(args),
        "get_benchmark_data" => settings_win::get_benchmark_data(),
        "get_custom_benchmarks" => settings_win::get_custom_benchmarks(),
        "start_custom_benchmark" => settings_win::start_custom_benchmark(emit.clone(), args),
        "delete_custom_benchmark" => settings_win::delete_custom_benchmark(args),
        "clear_custom_benchmarks" => settings_win::clear_custom_benchmarks(),

        _ => json!({ "ok": false, "error": format!("Unknown method: {}", method) }),
    }
}

const INIT_BRIDGE_JS: &str = r#"
(() => {
  const pending = new Map();
  let nextId = 1;
  window.__prismIpcResolve = (id, ok, payload) => {
    const p = pending.get(id);
    if (!p) return;
    pending.delete(id);
    if (ok) p.resolve(payload);
    else p.reject(new Error(typeof payload === 'string' ? payload : JSON.stringify(payload)));
  };
  window.pywebview = {
    api: new Proxy({}, {
      get(_target, prop) {
        return (...args) => new Promise((resolve, reject) => {
          const id = nextId++;
          pending.set(id, { resolve, reject });
          window.ipc.postMessage(JSON.stringify({ id, method: String(prop), args }));
        });
      }
    })
  };
  const fire = () => window.dispatchEvent(new Event('pywebviewready'));
  if (document.readyState === 'loading') window.addEventListener('DOMContentLoaded', fire);
  else fire();
})();
"#;

fn main() {
    std::env::set_var(
        "WEBVIEW2_ADDITIONAL_BROWSER_ARGUMENTS",
        "--disable-background-timer-throttling --disable-backgrounding-occluded-windows --disable-renderer-backgrounding --disable-gpu --disable-gpu-compositing",
    );
    disable_win_ecoqos();

    let event_loop = EventLoopBuilder::<UserEvent>::with_user_event().build();
    let proxy: EventLoopProxy<UserEvent> = event_loop.create_proxy();

    let window = WindowBuilder::new()
        .with_title("PRISM Studio")
        .with_inner_size(LogicalSize::new(1240.0, 800.0))
        .with_min_inner_size(LogicalSize::new(960.0, 620.0))
        .build(&event_loop)
        .expect("Failed to create window");

    let task_state = Arc::new(Mutex::new(TaskState::default()));
    let emit_proxy = proxy.clone();
    let emit: EventEmitter = Arc::new(move |ev: &str, data: Value| {
        let ev_json = serde_json::to_string(ev).unwrap_or_else(|_| "\"\"".to_string());
        let data_json = serde_json::to_string(&data).unwrap_or_else(|_| "{}".to_string());
        let js = format!("if(window.__prismEvent)window.__prismEvent({},{});", ev_json, data_json);
        let _ = emit_proxy.send_event(UserEvent::EvalJs(js));
    });

    let ipc_task_state = task_state.clone();
    let ipc_emit = emit.clone();
    let ipc_proxy = proxy.clone();

    let webview = WebViewBuilder::new()
        .with_initialization_script(INIT_BRIDGE_JS)
        .with_custom_protocol("prism".into(), |_id, request| {
            let path = request.uri().path();
            let (body, mime): (&[u8], &str) = match path {
                "/" | "/index.html" => (INDEX_HTML, "text/html; charset=utf-8"),
                "/app.js" => (APP_JS, "application/javascript; charset=utf-8"),
                "/styles.css" => (STYLES_CSS, "text/css; charset=utf-8"),
                "/prism.ico" => (PRISM_ICO, "image/x-icon"),
                _ => (b"Not Found", "text/plain"),
            };
            Response::builder()
                .header(CONTENT_TYPE, mime)
                .body(body.to_vec().into())
                .unwrap()
        })
        .with_ipc_handler(move |req| {
            let body = req.body();
            if let Ok(parsed) = serde_json::from_str::<IpcRequest>(body) {
                let ts = ipc_task_state.clone();
                let em = ipc_emit.clone();
                let px = ipc_proxy.clone();
                std::thread::spawn(move || {
                    let r = std::panic::catch_unwind(std::panic::AssertUnwindSafe(|| {
                        dispatch_api(&parsed.method, parsed.args, &ts, &em)
                    }));
                    let js = match r {
                        Ok(res) => {
                            let res_json = serde_json::to_string(&res).unwrap_or_else(|_| "null".to_string());
                            format!("window.__prismIpcResolve({}, true, {});", parsed.id, res_json)
                        }
                        Err(_) => format!(
                            "window.__prismIpcResolve({}, false, \"internal error in {}\");",
                            parsed.id,
                            parsed.method.replace(['"', '\\'], "")
                        ),
                    };
                    let _ = px.send_event(UserEvent::EvalJs(js));
                });
            }
        })
        .with_url("prism://localhost/index.html")
        .build(&window)
        .expect("Failed to build WebView2");

    event_loop.run(move |event, _, control_flow| {
        *control_flow = ControlFlow::Wait;
        match event {
            Event::UserEvent(UserEvent::EvalJs(js)) => {
                let _ = webview.evaluate_script(&js);
            }
            Event::WindowEvent {
                event: WindowEvent::CloseRequested,
                ..
            } => *control_flow = ControlFlow::Exit,
            _ => {}
        }
    });
}

#[cfg(test)]
mod tests {
    use super::*;

    fn env() -> (Arc<Mutex<TaskState>>, EventEmitter) {
        let em: EventEmitter = Arc::new(|_: &str, _: Value| {});
        (Arc::new(Mutex::new(TaskState::default())), em)
    }

    fn call(m: &str, args: Vec<Value>) -> Value {
        let (ts, em) = env();
        dispatch_api(m, args, &ts, &em)
    }

    fn not_unknown(v: &Value) -> bool {
        !v.get("error").and_then(|e| e.as_str()).map_or(false, |e| e.starts_with("Unknown method"))
    }

    #[test]
    fn unknown_method_reports_error() {
        let v = call("nope_nope", vec![]);
        assert_eq!(v["ok"], json!(false));
        assert!(!not_unknown(&v));
    }

    #[test]
    fn all_52_methods_are_wired() {
        // Safe, side-effect-free-ish methods only; interactive/destructive ones are checked by source scan.
        let src = include_str!("main.rs");
        let methods = [
            "cancel_task","start_compress","start_extract","start_verify","open_archive","open_entry_direct",
            "fs_list","fs_resolve_path","fs_create_folder","fs_open_in_explorer","fs_open_os","fs_folder_sizes",
            "get_quick_folders","inspect_paths","list_folder","check_conflicts","check_extract_conflicts",
            "pick_files","pick_folder","pick_save_archive","get_disk_status","start_cold_scan",
            "compress_cold_items","compress_cold_together","vault_list","vault_add","vault_open",
            "vault_restore","vault_remove","scan_media_in_sources","inspect_archive_media","get_media_preview",
            "start_media_reencode","start_media_restore","reencode_optimizer_items","install_native_media_tool",
            "uninstall_native_media_tool","inspect_repack_archive","start_repack_archive","get_settings",
            "save_settings","reset_settings","get_startup_action","copy_to_clipboard","register_shell",
            "unregister_shell","set_prism_association","get_benchmark_data","get_custom_benchmarks",
            "start_custom_benchmark","delete_custom_benchmark","clear_custom_benchmarks",
        ];
        assert_eq!(methods.len(), 52);
        for m in methods {
            assert!(src.contains(&format!("\"{}\" =>", m)), "method {} not wired", m);
        }
    }

    #[test]
    fn settings_cpu_threads_and_association_shape() {
        let s = call("get_settings", vec![]);
        assert!(s["cpu_threads"].as_u64().unwrap_or(0) > 1, "cpu_threads: {}", s);
        assert!(s["prism_associated"].is_boolean());
        assert!(s["shell_registered"].is_boolean());
    }

    #[test]
    fn association_toggle_roundtrip() {
        let orig = settings_win::is_prism_associated();
        call("set_prism_association", vec![json!(!orig)]);
        assert_eq!(settings_win::is_prism_associated(), !orig);
        call("set_prism_association", vec![json!(orig)]);
        assert_eq!(settings_win::is_prism_associated(), orig);
    }

    #[test]
    fn fs_list_resolve_create() {
        let dir = std::env::temp_dir().join(format!("prism_bridge_test_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let d = dir.to_string_lossy().to_string();
        let r = call("fs_create_folder", vec![json!(d), json!("newdir")]);
        assert!(not_unknown(&r), "{}", r);
        assert!(dir.join("newdir").is_dir(), "create result: {}", r);
        let l = call("fs_list", vec![json!(d)]);
        assert!(l.to_string().contains("newdir"), "{}", l);
        let rp = call("fs_resolve_path", vec![json!(d)]);
        assert!(not_unknown(&rp));
        let _ = std::fs::remove_dir_all(&dir);
    }

    #[test]
    fn vault_disk_benchmarks_and_lists() {
        assert!(call("vault_list", vec![]).is_array());
        assert!(not_unknown(&call("get_disk_status", vec![])));
        assert!(not_unknown(&call("get_benchmark_data", vec![])));
        assert!(call("get_custom_benchmarks", vec![]).is_array());
        assert!(not_unknown(&call("get_quick_folders", vec![])));
        assert!(not_unknown(&call("get_startup_action", vec![])));
    }

    #[test]
    fn compress_verify_extract_open_list() {
        let prism = std::env::var("PRISM_EXE").ok().map(std::path::PathBuf::from);
        let found = prism.filter(|p| p.exists()).is_some()
            || std::path::Path::new("../prism.exe").exists()
            || std::path::Path::new("prism.exe").exists();
        if !found {
            eprintln!("prism.exe not found; skipping archive round-trip");
            return;
        }
        let dir = std::env::temp_dir().join(format!("prism_bridge_rt_{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&dir);
        std::fs::create_dir_all(&dir).unwrap();
        let src = dir.join("a.txt");
        std::fs::write(&src, "hello prism ".repeat(1000)).unwrap();
        let out = dir.join("a.prism");
        let r = call("start_compress", vec![json!([src.to_string_lossy()]), json!(out.to_string_lossy())]);
        assert!(not_unknown(&r), "{}", r);
        for _ in 0..100 {
            if out.exists() { break; }
            std::thread::sleep(std::time::Duration::from_millis(100));
        }
        if out.exists() {
            let o = call("open_archive", vec![json!(out.to_string_lossy())]);
            assert!(not_unknown(&o), "{}", o);
            let l = call("list_folder", vec![json!("")]);
            assert!(not_unknown(&l), "{}", l);
            assert!(not_unknown(&call("start_verify", vec![json!(out.to_string_lossy())])));
            let xd = dir.join("x");
            assert!(not_unknown(&call("start_extract", vec![json!(out.to_string_lossy()), json!(xd.to_string_lossy())])));
        }
        let _ = std::fs::remove_dir_all(&dir);
    }
}
