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
        "fs_folder_sizes" => fs_api::fs_folder_sizes(args),
        "get_quick_folders" => fs_api::get_quick_folders(),
        "inspect_paths" => fs_api::inspect_paths(args),
        "list_folder" => fs_api::list_folder(args),
        "check_conflicts" => fs_api::check_conflicts(args),
        "check_extract_conflicts" => fs_api::check_extract_conflicts(args),
        "pick_files" => fs_api::pick_files(),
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
        "set_prism_association" => settings_win::set_prism_association(),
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
  window.addEventListener('DOMContentLoaded', () => {
    window.dispatchEvent(new Event('pywebviewready'));
  });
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
                    let res = dispatch_api(&parsed.method, parsed.args, &ts, &em);
                    let res_json = serde_json::to_string(&res).unwrap_or_else(|_| "null".to_string());
                    let js = format!("window.__prismIpcResolve({}, true, {});", parsed.id, res_json);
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
