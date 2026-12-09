use serde_json::{json, Value};
use std::collections::VecDeque;
use std::io::{BufRead, BufReader};
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::{
    atomic::{AtomicBool, Ordering},
    Arc, Mutex,
};
use std::time::Instant;

const CREATE_NO_WINDOW: u32 = 0x0800_0000;
const NORMAL_PRIORITY_CLASS: u32 = 0x0000_0020;

pub type EventEmitter = Arc<dyn Fn(&str, Value) + Send + Sync>;

#[derive(Default)]
pub struct TaskState {
    pub running: bool,
    pub cancel_flag: Arc<AtomicBool>,
    pub child_pid: Option<u32>,
}

pub fn find_prism_exe() -> Option<PathBuf> {
    if let Ok(exe) = std::env::current_exe() {
        if let Some(dir) = exe.parent() {
            let p = dir.join("prism.exe");
            if p.is_file() {
                return Some(p);
            }
        }
    }
    if let Ok(cwd) = std::env::current_dir() {
        let p = cwd.join("prism.exe");
        if p.is_file() {
            return Some(p);
        }
    }
    None
}

pub fn new_command_no_window(exe: &Path) -> Command {
    let mut cmd = Command::new(exe);
    cmd.creation_flags(CREATE_NO_WINDOW | NORMAL_PRIORITY_CLASS);
    cmd
}

pub fn cancel_task(state: &Arc<Mutex<TaskState>>) -> Value {
    let mut st = state.lock().unwrap();
    st.cancel_flag.store(true, Ordering::SeqCst);
    if let Some(pid) = st.child_pid {
        let _ = Command::new("taskkill")
            .args(["/PID", &pid.to_string(), "/T", "/F"])
            .creation_flags(CREATE_NO_WINDOW)
            .output();
    }
    json!({ "ok": true })
}

fn run_prism_task(
    state: Arc<Mutex<TaskState>>,
    emit: EventEmitter,
    task_name: String,
    args: Vec<String>,
    total_bytes_hint: u64,
) {
    let prism_exe = match find_prism_exe() {
        Some(p) => p,
        None => {
            emit("task_done", json!({ "ok": false, "task": task_name, "error": "prism.exe not found" }));
            return;
        }
    };

    let cancel_flag = {
        let mut st = state.lock().unwrap();
        if st.running {
            emit("task_done", json!({ "ok": false, "task": task_name, "error": "Another task is already running" }));
            return;
        }
        st.running = true;
        st.cancel_flag.store(false, Ordering::SeqCst);
        st.child_pid = None;
        st.cancel_flag.clone()
    };

    emit("task_start", json!({ "task": task_name, "total_bytes": total_bytes_hint }));
    emit("log", json!({ "line": format!("[PRISM] {} {:?} ...", task_name, args) }));

    let mut cmd = new_command_no_window(&prism_exe);
    cmd.args(&args)
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());

    let mut child: Child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => {
            let mut st = state.lock().unwrap();
            st.running = false;
            emit("task_done", json!({ "ok": false, "task": task_name, "error": e.to_string() }));
            return;
        }
    };

    {
        let mut st = state.lock().unwrap();
        st.child_pid = Some(child.id());
    }

    let stderr_handle = child.stderr.take().map(|err| {
        let emit_err = emit.clone();
        std::thread::spawn(move || {
            let reader = BufReader::new(err);
            let mut lines = Vec::new();
            for line in reader.lines().map_while(Result::ok) {
                emit_err("log", json!({ "line": line }));
                lines.push(line);
            }
            lines.join("\n")
        })
    });

    let start = Instant::now();
    let mut samples: VecDeque<(Instant, u64)> = VecDeque::new();
    let mut last_done: u64 = 0;

    if let Some(stdout) = child.stdout.take() {
        let reader = BufReader::new(stdout);
        for line in reader.lines().map_while(Result::ok) {
            if cancel_flag.load(Ordering::SeqCst) {
                let _ = child.kill();
                break;
            }
            if let Some(rest) = line.strip_prefix("[PROGRESS]") {
                let parts: Vec<&str> = rest.trim().split_whitespace().collect();
                if parts.len() >= 3 {
                    let phase = parts[0];
                    let done: u64 = parts[1].parse().unwrap_or(last_done);
                    let total: u64 = parts[2].parse().unwrap_or(total_bytes_hint.max(1));
                    last_done = done;
                    let now = Instant::now();
                    samples.push_back((now, done));
                    while let Some((t0, _)) = samples.front() {
                        if now.duration_since(*t0).as_secs_f64() > 6.0 {
                            samples.pop_front();
                        } else {
                            break;
                        }
                    }
                    let speed_bps = if samples.len() >= 2 {
                        let (t0, d0) = samples.front().unwrap();
                        let dt = now.duration_since(*t0).as_secs_f64();
                        if dt > 0.05 && done >= *d0 {
                            (done - *d0) as f64 / dt
                        } else {
                            0.0
                        }
                    } else {
                        let dt = now.duration_since(start).as_secs_f64();
                        if dt > 0.1 { done as f64 / dt } else { 0.0 }
                    };
                    let eta_s = if speed_bps > 1.0 && total > done {
                        (total - done) as f64 / speed_bps
                    } else {
                        0.0
                    };
                    let pct = if total > 0 {
                        ((done as f64 / total as f64) * 100.0).clamp(0.0, 100.0)
                    } else {
                        0.0
                    };
                    emit(
                        "progress",
                        json!({
                            "phase": phase,
                            "done": done,
                            "total": total,
                            "pct": pct,
                            "speed_bps": speed_bps,
                            "eta_s": eta_s,
                            "elapsed_s": now.duration_since(start).as_secs_f64()
                        }),
                    );
                }
            } else if !line.trim().is_empty() {
                emit("log", json!({ "line": line }));
            }
        }
    }

    let status = child.wait();
    let stderr_text = stderr_handle
        .and_then(|h| h.join().ok())
        .unwrap_or_default();

    {
        let mut st = state.lock().unwrap();
        st.running = false;
        st.child_pid = None;
    }

    let cancelled = cancel_flag.load(Ordering::SeqCst);
    let ok = !cancelled && status.map(|s| s.success()).unwrap_or(false);
    let err_msg = if cancelled {
        "Cancelled by user".to_string()
    } else if !ok {
        if stderr_text.trim().is_empty() {
            "PRISM process failed".to_string()
        } else {
            stderr_text
        }
    } else {
        String::new()
    };

    emit(
        "task_done",
        json!({
            "ok": ok,
            "task": task_name,
            "cancelled": cancelled,
            "error": err_msg,
            "elapsed_s": start.elapsed().as_secs_f64()
        }),
    );
}

pub fn start_compress(state: Arc<Mutex<TaskState>>, emit: EventEmitter, args: Vec<Value>) -> Value {
    let sources: Vec<String> = args
        .first()
        .and_then(|v| v.as_array())
        .map(|arr| {
            arr.iter()
                .filter_map(|x| x.as_str().map(|s| s.to_string()))
                .collect()
        })
        .unwrap_or_default();
    let out_path = args.get(1).and_then(|v| v.as_str()).unwrap_or("").to_string();
    let mode = args.get(2).and_then(|v| v.as_str()).unwrap_or("normal").to_string();
    let threads = args.get(3).and_then(|v| v.as_u64()).unwrap_or(0);

    if sources.is_empty() || out_path.is_empty() {
        return json!({ "ok": false, "error": "Missing sources or output path" });
    }

    let mut cli_args = vec!["c".to_string(), sources[0].clone(), out_path];
    match mode.as_str() {
        "fast" => cli_args.push("--fast".to_string()),
        "ultra" => cli_args.push("--ultra".to_string()),
        _ => {}
    }
    if threads > 0 {
        cli_args.push("--threads".to_string());
        cli_args.push(threads.to_string());
    }

    std::thread::spawn(move || {
        run_prism_task(state, emit, "compress".to_string(), cli_args, 0);
    });
    json!({ "ok": true })
}

pub fn start_extract(state: Arc<Mutex<TaskState>>, emit: EventEmitter, args: Vec<Value>) -> Value {
    let archive = args.first().and_then(|v| v.as_str()).unwrap_or("").to_string();
    let out_dir = args.get(1).and_then(|v| v.as_str()).unwrap_or("").to_string();
    let threads = args.get(2).and_then(|v| v.as_u64()).unwrap_or(0);

    if archive.is_empty() || out_dir.is_empty() {
        return json!({ "ok": false, "error": "Missing archive or output directory" });
    }

    let mut cli_args = vec!["d".to_string(), archive, out_dir];
    if threads > 0 {
        cli_args.push("--threads".to_string());
        cli_args.push(threads.to_string());
    }

    std::thread::spawn(move || {
        run_prism_task(state, emit, "extract".to_string(), cli_args, 0);
    });
    json!({ "ok": true })
}

pub fn start_verify(state: Arc<Mutex<TaskState>>, emit: EventEmitter, args: Vec<Value>) -> Value {
    let archive = args.first().and_then(|v| v.as_str()).unwrap_or("").to_string();
    if archive.is_empty() {
        return json!({ "ok": false, "error": "Missing archive path" });
    }
    let cli_args = vec!["t".to_string(), archive];
    std::thread::spawn(move || {
        run_prism_task(state, emit, "verify".to_string(), cli_args, 0);
    });
    json!({ "ok": true })
}

pub fn open_archive(args: Vec<Value>) -> Value {
    let archive = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let prism_exe = match find_prism_exe() {
        Some(p) => p,
        None => return json!({ "ok": false, "error": "prism.exe not found" }),
    };
    let out = new_command_no_window(&prism_exe)
        .args(["l", archive])
        .output();

    match out {
        Ok(o) if o.status.success() => {
            let stdout = String::from_utf8_lossy(&o.stdout);
            let mut entries = Vec::new();
            for line in stdout.lines() {
                if let Some(rest) = line.strip_prefix("[LIST]") {
                    let cols: Vec<&str> = rest.trim().split('\t').collect();
                    if cols.len() >= 2 {
                        let size: u64 = cols[1].parse().unwrap_or(0);
                        entries.push(json!({
                            "path": cols[0],
                            "size": size,
                            "is_dir": false
                        }));
                    }
                }
            }
            let comp_size = std::fs::metadata(archive).map(|m| m.len()).unwrap_or(0);
            json!({
                "ok": true,
                "archive": archive,
                "compressed_size": comp_size,
                "entries": entries
            })
        }
        Ok(o) => json!({
            "ok": false,
            "error": String::from_utf8_lossy(&o.stderr).to_string()
        }),
        Err(e) => json!({ "ok": false, "error": e.to_string() }),
    }
}

pub fn open_entry_direct(args: Vec<Value>) -> Value {
    let archive = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let entry_path = args.get(1).and_then(|v| v.as_str()).unwrap_or("");
    let prism_exe = match find_prism_exe() {
        Some(p) => p,
        None => return json!({ "ok": false, "error": "prism.exe not found" }),
    };
    let tmp_dir = std::env::temp_dir().join("prism_direct_open");
    let _ = std::fs::create_dir_all(&tmp_dir);
    let out = new_command_no_window(&prism_exe)
        .args(["d", archive, tmp_dir.to_string_lossy().as_ref()])
        .output();
    match out {
        Ok(o) if o.status.success() => {
            let target = tmp_dir.join(entry_path.replace('/', "\\"));
            if target.exists() {
                let _ = Command::new("cmd")
                    .args(["/C", "start", "", target.to_string_lossy().as_ref()])
                    .creation_flags(CREATE_NO_WINDOW)
                    .spawn();
                json!({ "ok": true, "path": target.to_string_lossy() })
            } else {
                json!({ "ok": false, "error": "Entry not found after extract" })
            }
        }
        Ok(o) => json!({ "ok": false, "error": String::from_utf8_lossy(&o.stderr).to_string() }),
        Err(e) => json!({ "ok": false, "error": e.to_string() }),
    }
}
