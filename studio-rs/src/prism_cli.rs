use serde_json::{json, Map, Value};
use std::io::{BufRead, BufReader};
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::{
    atomic::{AtomicBool, Ordering},
    Arc, Mutex, OnceLock,
};
use std::time::{Duration, Instant};

const CREATE_NO_WINDOW: u32 = 0x0800_0000;
const NORMAL_PRIORITY_CLASS: u32 = 0x0000_0020;

pub type EventEmitter = Arc<dyn Fn(&str, Value) + Send + Sync>;

#[derive(Default)]
pub struct TaskState {
    pub running: bool,
    pub cancel_flag: Arc<AtomicBool>,
    pub child_pid: Option<u32>,
}

#[derive(Default, Clone)]
struct ArchiveEntry {
    path: String,
    size: u64,
    kind: String,
}

#[derive(Default)]
struct ArchiveState {
    archive: String,
    entries: Vec<ArchiveEntry>,
}

fn archive_state() -> &'static Mutex<ArchiveState> {
    static S: OnceLock<Mutex<ArchiveState>> = OnceLock::new();
    S.get_or_init(|| Mutex::new(ArchiveState::default()))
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
    let st = state.lock().unwrap();
    st.cancel_flag.store(true, Ordering::SeqCst);
    if let Some(pid) = st.child_pid {
        let _ = Command::new("taskkill")
            .args(["/PID", &pid.to_string(), "/T", "/F"])
            .creation_flags(CREATE_NO_WINDOW)
            .output();
    }
    json!({ "ok": true })
}

fn r2(x: f64) -> f64 {
    (x * 100.0).round() / 100.0
}

fn arg_str(args: &[Value], i: usize) -> String {
    args.get(i).and_then(|v| v.as_str()).unwrap_or("").to_string()
}

fn arg_i64(args: &[Value], i: usize, d: i64) -> i64 {
    args.get(i).and_then(|v| v.as_i64().or_else(|| v.as_f64().map(|f| f as i64))).unwrap_or(d)
}

fn arg_bool(args: &[Value], i: usize, d: bool) -> bool {
    args.get(i).and_then(|v| v.as_bool()).unwrap_or(d)
}

fn path_size(p: &Path) -> u64 {
    match std::fs::metadata(p) {
        Ok(m) if m.is_file() => m.len(),
        Ok(m) if m.is_dir() => std::fs::read_dir(p)
            .map(|rd| rd.flatten().map(|e| path_size(&e.path())).sum())
            .unwrap_or(0),
        _ => 0,
    }
}

fn default_threads() -> u64 {
    let n = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(2) as u64;
    n.saturating_sub(1).max(1)
}

/// Run `prism meta <archive>` and parse JSON.
fn read_metadata(archive: &str) -> Value {
    if let Some(exe) = find_prism_exe() {
        if let Ok(o) = new_command_no_window(&exe).args(["meta", archive]).output() {
            if o.status.success() {
                if let Ok(v) = serde_json::from_slice::<Value>(&o.stdout) {
                    if v.is_object() {
                        return v;
                    }
                }
            }
        }
    }
    json!({})
}

// ---------------------------------------------------------------- task runner

struct Prog {
    pct: i64,
    msg: String,
    phase: String,
    phase_t0: Instant,
    done: u64,
    total: u64,
    comp: u64,
    has_real: bool,
    samples: Vec<(Instant, u64)>,
    last_speed_bps: f64,
}

struct TaskCtx {
    emit: EventEmitter,
    task: String,
    t0: Instant,
    orig_bytes: u64,
    archive_bytes: u64,
    level: i64,
    output_path: String,
}

fn emit_progress(c: &TaskCtx, p: &mut Prog) {
    let now = Instant::now();
    let elapsed = now.duration_since(c.t0).as_secs_f64().max(0.01);
    let pct = p.pct.clamp(0, 99);
    let total = if p.total > 0 { p.total } else { c.orig_bytes };
    let processed = if p.has_real {
        if total > 0 { p.done.min(total) } else { p.done }
    } else {
        0
    };
    while p.samples.len() > 1 && now.duration_since(p.samples[0].0).as_secs_f64() > 6.0 {
        p.samples.remove(0);
    }
    let avg_speed_bps = if processed > 0 {
        processed as f64 / now.duration_since(c.t0).as_secs_f64().max(0.5)
    } else {
        0.0
    };
    let ph_low = p.phase.to_lowercase();
    let finalizing = ph_low.contains("final") || ph_low.contains("writ") || ph_low.contains("verif") || p.pct >= 99 || (total > 0 && processed >= total);
    let mut speed = if finalizing {
        if p.last_speed_bps > 0.0 { p.last_speed_bps } else { avg_speed_bps }
    } else if p.samples.len() >= 2 && p.has_real {
        if let Some(&(ot, ob)) = p.samples.iter().rev().find(|s| now.duration_since(s.0).as_secs_f64() >= 0.5) {
            let dt = now.duration_since(ot).as_secs_f64();
            if dt >= 0.5 && processed >= ob {
                (processed - ob) as f64 / dt
            } else {
                0.0
            }
        } else {
            0.0
        }
    } else {
        0.0
    };
    if speed <= 0.0 {
        speed = avg_speed_bps;
    }
    if avg_speed_bps > 0.0 && speed > avg_speed_bps * 10.0 {
        speed = avg_speed_bps * 10.0;
    }
    if speed > 0.0 && !finalizing {
        p.last_speed_bps = speed;
    }
    let eta = if speed > 0.0 && total > processed { (total - processed) as f64 / speed } else { 0.0 };
    let disk_out = if c.output_path.is_empty() {
        0
    } else {
        std::fs::metadata(&c.output_path).map(|m| m.len()).unwrap_or(0)
    };
    let mut out_bytes = disk_out.max(p.comp);
    let ratio;
    if c.task == "extract" && out_bytes == 0 && processed > 0 {
        out_bytes = processed;
        ratio = if c.archive_bytes > 0 && total > 0 {
            r2((c.archive_bytes as f64 / total as f64 * 100.0).max(0.01))
        } else {
            100.0
        };
    } else {
        ratio = if processed > 0 && out_bytes > 0 {
            r2((out_bytes as f64 / processed as f64 * 100.0).max(0.01))
        } else {
            0.0
        };
    }
    (c.emit)(
        "task_progress",
        json!({
            "task": c.task, "pct": pct, "msg": p.msg, "elapsed": r2(elapsed),
            "orig_bytes": total, "processed_bytes": processed, "out_bytes": out_bytes,
            "ratio_pct": ratio, "speed_bps": speed, "avg_speed_bps": avg_speed_bps, "eta_sec": (eta * 10.0).round() / 10.0,
            "level": c.level,
        }),
    );
}

/// Parse `[PROGRESS] <pct> <msg...> [done total [comp]]`
fn parse_progress(s: &str) -> Option<(i64, String, Option<(u64, u64, Option<u64>)>)> {
    let rest = s.strip_prefix("[PROGRESS]")?;
    let toks: Vec<&str> = rest.split_whitespace().collect();
    let pct: i64 = toks.first()?.parse().ok()?;
    let mut body: Vec<&str> = toks[1..].to_vec();
    let is_num = |t: &&str| !t.is_empty() && t.chars().all(|c| c.is_ascii_digit());
    let mut nums: Vec<u64> = Vec::new();
    while nums.len() < 3 && body.last().map(|t| is_num(t)).unwrap_or(false) {
        nums.insert(0, body.pop().unwrap().parse().unwrap_or(0));
    }
    if nums.len() == 1 {
        // single trailing number is part of the message, not a byte pair
        return Some((pct, toks[1..].join(" "), None));
    }
    let bytes = match nums.len() {
        2 => Some((nums[0], nums[1], None)),
        3 => Some((nums[0], nums[1], Some(nums[2]))),
        _ => None,
    };
    Some((pct, body.join(" "), bytes))
}

fn claim(state: &Arc<Mutex<TaskState>>) -> Result<Arc<AtomicBool>, Value> {
    let mut st = state.lock().unwrap();
    if st.running {
        return Err(json!({ "ok": false, "error": "Another task is already running" }));
    }
    if find_prism_exe().is_none() {
        return Err(json!({ "ok": false, "error": "prism.exe not found" }));
    }
    st.running = true;
    st.cancel_flag.store(false, Ordering::SeqCst);
    st.child_pid = None;
    Ok(st.cancel_flag.clone())
}

type DoneHook = Box<dyn FnOnce() -> Map<String, Value> + Send>;

struct TaskSpec {
    task: String,
    args: Vec<String>,
    orig_bytes: u64,
    archive_bytes: u64,
    level: i64,
    output_path: String,
    on_done: Option<DoneHook>,
    cleanup: Option<PathBuf>,
}

fn run_prism_task(state: Arc<Mutex<TaskState>>, emit: EventEmitter, cancel: Arc<AtomicBool>, spec: TaskSpec) {
    let t0 = Instant::now();
    let task = spec.task.clone();
    let finish_err = |state: &Arc<Mutex<TaskState>>, emit: &EventEmitter, msg: String| {
        {
            let mut st = state.lock().unwrap();
            st.running = false;
            st.child_pid = None;
        }
        emit("task_done", json!({ "task": task, "ok": false, "error": msg, "elapsed": r2(t0.elapsed().as_secs_f64()) }));
    };
    let exe = match find_prism_exe() {
        Some(p) => p,
        None => return finish_err(&state, &emit, "prism.exe not found".into()),
    };

    emit("task_start", json!({ "task": spec.task, "orig_bytes": spec.orig_bytes, "level": spec.level }));

    let mut cmd = new_command_no_window(&exe);
    cmd.args(&spec.args).stdout(Stdio::piped()).stderr(Stdio::piped());
    let mut child: Child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => {
            if let Some(d) = &spec.cleanup {
                let _ = std::fs::remove_dir_all(d);
            }
            return finish_err(&state, &emit, e.to_string());
        }
    };
    state.lock().unwrap().child_pid = Some(child.id());

    let lines_tail: Arc<Mutex<Vec<String>>> = Arc::new(Mutex::new(Vec::new()));
    let stderr_handle = child.stderr.take().map(|err| {
        let emit_err = emit.clone();
        let tail = lines_tail.clone();
        std::thread::spawn(move || {
            for line in BufReader::new(err).lines().map_while(Result::ok) {
                let s = line.trim().to_string();
                if s.is_empty() {
                    continue;
                }
                emit_err("log", json!({ "line": s }));
                tail.lock().unwrap().push(s);
            }
        })
    });

    let ctx = Arc::new(TaskCtx {
        emit: emit.clone(),
        task: spec.task.clone(),
        t0,
        orig_bytes: spec.orig_bytes,
        archive_bytes: spec.archive_bytes,
        level: spec.level,
        output_path: spec.output_path.clone(),
    });
    let prog = Arc::new(Mutex::new(Prog {
        pct: 5,
        msg: spec.task.clone(),
        phase: String::new(),
        phase_t0: t0,
        done: 0,
        total: spec.orig_bytes,
        comp: 0,
        has_real: false,
        samples: Vec::new(),
        last_speed_bps: 0.0,
    }));
    let stop_hb = Arc::new(AtomicBool::new(false));
    let hb = {
        let (c, p, stop) = (ctx.clone(), prog.clone(), stop_hb.clone());
        std::thread::spawn(move || {
            while !stop.load(Ordering::SeqCst) {
                std::thread::sleep(Duration::from_millis(500));
                if stop.load(Ordering::SeqCst) {
                    break;
                }
                emit_progress(&c, &mut p.lock().unwrap());
            }
        })
    };

    if let Some(stdout) = child.stdout.take() {
        for line in BufReader::new(stdout).lines().map_while(Result::ok) {
            let s = line.trim();
            if s.starts_with("[PROGRESS]") {
                if let Some((pct, msg, bytes)) = parse_progress(s) {
                    let mut p = prog.lock().unwrap();
                    let msg = if msg.is_empty() { spec.task.clone() } else { msg };
                    p.pct = pct;
                    if msg != p.phase {
                        let prev = std::mem::replace(&mut p.phase, msg.clone());
                        p.phase_t0 = Instant::now();
                        p.samples.clear();
                        if (msg == "Preconditioning" || msg == "Compressing")
                            && matches!(prev.as_str(), "" | "Scanning/Packing" | "Packing" | "Preconditioning")
                        {
                            p.done = 0;
                            p.has_real = false;
                        }
                    }
                    p.msg = msg;
                    if let Some((d, t, comp)) = bytes {
                        if let Some(c) = comp {
                            p.comp = c;
                        }
                        p.done = d;
                        if t > 0 {
                            p.total = t;
                        }
                        p.has_real = true;
                        p.samples.push((Instant::now(), d));
                        while p.samples.len() > 2 && p.samples[0].0.elapsed().as_secs_f64() > 6.0 {
                            p.samples.remove(0);
                        }
                    }
                    emit_progress(&ctx, &mut p);
                }
            } else if !s.is_empty() {
                lines_tail.lock().unwrap().push(s.to_string());
                emit("log", json!({ "line": s }));
            }
        }
    }

    let status = child.wait();
    stop_hb.store(true, Ordering::SeqCst);
    let _ = hb.join();
    if let Some(h) = stderr_handle {
        let _ = h.join();
    }

    let cancelled = cancel.load(Ordering::SeqCst);
    let rc_ok = status.as_ref().map(|s| s.success()).unwrap_or(false);
    let ok = rc_ok && !cancelled;
    let elapsed = r2(t0.elapsed().as_secs_f64().max(0.01));

    let mut extra = Map::new();
    if ok {
        if let Some(h) = spec.on_done {
            extra = h();
        }
    }
    if let Some(d) = &spec.cleanup {
        let _ = std::fs::remove_dir_all(d);
    }
    {
        let mut st = state.lock().unwrap();
        st.running = false;
        st.child_pid = None;
    }

    let out_bytes = extra
        .get("out_bytes")
        .or_else(|| extra.get("archive_bytes"))
        .and_then(|v| v.as_u64())
        .unwrap_or(0);
    let ratio = extra
        .get("ratio_pct")
        .and_then(|v| v.as_f64())
        .unwrap_or_else(|| if spec.orig_bytes > 0 && out_bytes > 0 { out_bytes as f64 / spec.orig_bytes as f64 * 100.0 } else { 0.0 });
    let savings = if ratio > 0.0 { 100.0 - ratio } else { 0.0 };
    let avg = if spec.orig_bytes > 0 { spec.orig_bytes as f64 / elapsed } else { 0.0 };
    let error = if ok {
        String::new()
    } else if cancelled {
        "Cancelled".to_string()
    } else {
        let t = lines_tail.lock().unwrap();
        let tail: Vec<String> = t.iter().rev().take(5).rev().cloned().collect();
        if tail.is_empty() {
            format!("Exit code {}", status.ok().and_then(|s| s.code()).unwrap_or(-1))
        } else {
            tail.join("\n")
        }
    };

    let mut payload = Map::new();
    payload.insert("task".into(), json!(spec.task));
    payload.insert("ok".into(), json!(ok));
    payload.insert("cancelled".into(), json!(cancelled));
    payload.insert("elapsed".into(), json!(elapsed));
    payload.insert("orig_bytes".into(), json!(spec.orig_bytes));
    payload.insert("out_bytes".into(), json!(out_bytes));
    payload.insert("ratio_pct".into(), json!(r2(ratio)));
    payload.insert("savings_pct".into(), json!(r2(savings)));
    payload.insert("avg_speed_bps".into(), json!(avg));
    payload.insert("error".into(), json!(error));
    for (k, v) in extra {
        payload.insert(k, v);
    }
    emit("task_done", Value::Object(payload));
}

fn spawn_task(state: Arc<Mutex<TaskState>>, emit: EventEmitter, cancel: Arc<AtomicBool>, spec: TaskSpec) {
    std::thread::spawn(move || run_prism_task(state, emit, cancel, spec));
}

// ---------------------------------------------------------------- start_*

fn stage_copy(src: &Path, dst: &Path) {
    if src.is_dir() {
        let _ = std::fs::create_dir_all(dst);
        if let Ok(rd) = std::fs::read_dir(src) {
            for e in rd.flatten() {
                stage_copy(&e.path(), &dst.join(e.file_name()));
            }
        }
    } else if std::fs::hard_link(src, dst).is_err() {
        let _ = std::fs::copy(src, dst);
    }
}

fn unique_tag() -> String {
    let n = std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map(|d| d.as_nanos())
        .unwrap_or(0);
    format!("{:x}", n & 0xffff_ffff_ffff)
}

/// args: sources[], output_archive, level=5, overwrite_mode="overwrite", embed_meta=true,
/// auto_verify=true, image_mode, video_mode, threads=0, audio_mode, enable_ptns=true
pub fn start_compress(state: Arc<Mutex<TaskState>>, emit: EventEmitter, args: Vec<Value>) -> Value {
    let sources: Vec<String> = args
        .first()
        .and_then(|v| v.as_array())
        .map(|a| a.iter().filter_map(|x| x.as_str().map(String::from)).collect())
        .unwrap_or_default();
    let out_path = arg_str(&args, 1);
    let level = arg_i64(&args, 2, 5).clamp(0, 9);
    let overwrite = if args.get(3).and_then(|v| v.as_str()).unwrap_or("overwrite").is_empty() {
        "overwrite".to_string()
    } else {
        arg_str(&args, 3)
    };
    let embed_meta = arg_bool(&args, 4, true);
    let auto_verify = arg_bool(&args, 5, true);
    let threads_arg = arg_i64(&args, 8, 0).max(0) as u64;
    let enable_ptns = arg_bool(&args, 10, true);
    let mode_arg = |i: usize| {
        let s = arg_str(&args, i);
        if s.is_empty() { "off".to_string() } else { s }
    };
    let (img_mode, vid_mode, aud_mode) = (mode_arg(6), mode_arg(7), mode_arg(9));

    if sources.is_empty() {
        return json!({ "ok": false, "error": "No input files or folders selected" });
    }
    if out_path.is_empty() {
        return json!({ "ok": false, "error": "Missing output archive path" });
    }
    let cancel = match claim(&state) {
        Ok(c) => c,
        Err(e) => return e,
    };
    let threads = if threads_arg > 0 { threads_arg } else { default_threads() };
    let orig_bytes: u64 = sources.iter().map(|s| path_size(Path::new(s))).sum();

    let on_done: DoneHook = {
        let out = out_path.clone();
        let em = emit.clone();
        Box::new(move || {
            let mut m = Map::new();
            m.insert("output_archive".into(), json!(out));
            if auto_verify {
                em("log", json!({ "line": format!("[PRISM] Auto-verifying {} ...", out) }));
            }
            m
        })
    };

    let emit_bg = emit.clone();
    std::thread::spawn(move || {
        let mut cleanup = None;
        let staged = crate::media_repack::prepare_media_stage(&sources, &img_mode, &vid_mode, &aud_mode, &emit_bg);
        let src = if let Some((stage_dir, _)) = staged {
            cleanup = Some(stage_dir.clone());
            stage_dir.to_string_lossy().to_string()
        } else if sources.len() > 1 {
            let stage = std::env::temp_dir().join("prism_studio").join(format!("pack_{}", unique_tag()));
            let _ = std::fs::create_dir_all(&stage);
            for s in &sources {
                let sp = Path::new(s);
                if let Some(name) = sp.file_name() {
                    stage_copy(sp, &stage.join(name));
                }
            }
            cleanup = Some(stage.clone());
            stage.to_string_lossy().to_string()
        } else {
            sources[0].clone()
        };

        let mut cli = vec![
            "c".to_string(), src, out_path.clone(),
            "--level".into(), level.to_string(),
            "--threads".into(), threads.to_string(),
            if overwrite == "skip" { "-n".into() } else { "-y".into() },
        ];
        if embed_meta {
            cli.push("--meta".into());
        }
        if !enable_ptns {
            cli.push("--no-ptns".into());
        }

        run_prism_task(
            state,
            emit_bg,
            cancel,
            TaskSpec {
                task: "compress".into(),
                args: cli,
                orig_bytes,
                archive_bytes: 0,
                level,
                output_path: out_path,
                on_done: Some(on_done),
                cleanup,
            },
        );
    });
    json!({ "ok": true })
}

pub fn start_extract(state: Arc<Mutex<TaskState>>, emit: EventEmitter, args: Vec<Value>) -> Value {
    let archive = arg_str(&args, 0);
    let out_dir = arg_str(&args, 1);
    let entries: Vec<String> = args
        .get(2)
        .and_then(|v| v.as_array())
        .map(|a| a.iter().filter_map(|x| x.as_str().map(String::from)).collect())
        .unwrap_or_default();
    let overwrite = arg_str(&args, 3);
    let create_sub = arg_bool(&args, 4, false);

    if archive.is_empty() || out_dir.is_empty() {
        return json!({ "ok": false, "error": "Missing archive or output directory" });
    }
    let cancel = match claim(&state) {
        Ok(c) => c,
        Err(e) => return e,
    };

    // _resolve_extract_dir
    let base = std::path::absolute(&out_dir).unwrap_or_else(|_| PathBuf::from(&out_dir));
    let single_dir = entries.len() == 1 && entries[0].ends_with('/');
    let target_dir: PathBuf = if single_dir {
        base.clone()
    } else if create_sub {
        let stem = Path::new(&archive).file_stem().map(|s| s.to_string_lossy().to_string()).filter(|s| !s.is_empty()).unwrap_or("extracted".into());
        base.join(stem)
    } else {
        base.clone()
    };
    // _resolve_strip_prefix
    let strip_prefix = if single_dir {
        if create_sub {
            let t = entries[0].trim_end_matches('/');
            match t.rfind('/') {
                Some(i) => format!("{}/", &t[..i]),
                None => String::new(),
            }
        } else {
            entries[0].clone()
        }
    } else {
        String::new()
    };

    let meta = read_metadata(&archive);
    let mut orig_bytes = meta.get("orig_bytes").and_then(|v| v.as_u64()).unwrap_or(0);
    let mut arc_bytes = meta.get("archive_bytes").and_then(|v| v.as_u64()).unwrap_or(0);
    if arc_bytes == 0 {
        arc_bytes = std::fs::metadata(&archive).map(|m| m.len()).unwrap_or(0);
    }
    if !entries.is_empty() {
        let st = archive_state().lock().unwrap();
        let abs = std::path::absolute(&archive).map(|p| p.to_string_lossy().to_string()).unwrap_or_default();
        if st.archive == abs && !st.entries.is_empty() {
            let sel: u64 = st
                .entries
                .iter()
                .filter(|e| entries.iter().any(|w| &e.path == w || (w.ends_with('/') && e.path.starts_with(w.as_str()))))
                .map(|e| e.size)
                .sum();
            if sel > 0 {
                orig_bytes = sel;
            }
        }
    }

    let ow = if overwrite == "skip" { "-n" } else { "-y" };
    let target_s = target_dir.to_string_lossy().to_string();
    let cli: Vec<String> = if !entries.is_empty() {
        let mut v = vec!["xm".to_string(), archive.clone(), target_s.clone()];
        v.extend(entries.iter().cloned());
        v.push(ow.into());
        if !strip_prefix.is_empty() {
            v.push("--strip-prefix".into());
            v.push(strip_prefix);
        }
        v
    } else if meta.get("is_dir").and_then(|v| v.as_bool()) == Some(false) {
        let _ = std::fs::create_dir_all(&target_dir);
        let pmet_src = meta
            .get("pmet")
            .and_then(|p| p.get("source_name"))
            .and_then(|v| v.as_str())
            .or_else(|| meta.get("source_name").and_then(|v| v.as_str()))
            .unwrap_or("");
        let mut name = Path::new(pmet_src).file_name().map(|s| s.to_string_lossy().to_string()).unwrap_or_default();
        if name.is_empty() {
            name = Path::new(&archive).file_stem().map(|s| s.to_string_lossy().to_string()).unwrap_or("extracted".into());
        }
        vec!["d".into(), archive.clone(), target_dir.join(name).to_string_lossy().to_string(), ow.into()]
    } else {
        vec!["d".into(), archive.clone(), target_s.clone(), ow.into()]
    };

    let restore_img = if arg_bool(&args, 5, false) { "restore" } else { "keep" };
    let restore_vid = if arg_bool(&args, 6, false) { "restore" } else { "keep" };
    let emit_r = emit.clone();
    let restore_dir = target_dir.clone();
    let on_done: DoneHook = Box::new(move || {
        crate::media_repack::restore_extracted_media(&restore_dir, restore_img, restore_vid, &emit_r);
        let ratio = if arc_bytes > 0 && orig_bytes > 0 { r2((arc_bytes as f64 / orig_bytes as f64 * 100.0).max(0.01)) } else { 100.0 };
        let mut m = Map::new();
        m.insert("out_dir".into(), json!(target_s));
        m.insert("out_bytes".into(), json!(orig_bytes));
        m.insert("ratio_pct".into(), json!(ratio));
        m
    });
    spawn_task(
        state,
        emit,
        cancel,
        TaskSpec {
            task: "extract".into(),
            args: cli,
            orig_bytes,
            archive_bytes: arc_bytes,
            level: 5,
            output_path: String::new(),
            on_done: Some(on_done),
            cleanup: None,
        },
    );
    json!({ "ok": true })
}

/// args: archive_path
pub fn start_verify(state: Arc<Mutex<TaskState>>, emit: EventEmitter, args: Vec<Value>) -> Value {
    let archive = arg_str(&args, 0);
    if archive.is_empty() {
        return json!({ "ok": false, "error": "Missing archive path" });
    }
    let cancel = match claim(&state) {
        Ok(c) => c,
        Err(e) => return e,
    };
    let orig_bytes = read_metadata(&archive).get("orig_bytes").and_then(|v| v.as_u64()).unwrap_or(0);
    spawn_task(
        state,
        emit,
        cancel,
        TaskSpec {
            task: "verify".into(),
            args: vec!["t".into(), archive, "--sha256".into()],
            orig_bytes,
            archive_bytes: 0,
            level: 5,
            output_path: String::new(),
            on_done: None,
            cleanup: None,
        },
    );
    json!({ "ok": true })
}

// ---------------------------------------------------------------- explorer

/// args: archive_path -> { ok, meta, total_entries }
pub fn open_archive(args: Vec<Value>) -> Value {
    let archive = arg_str(&args, 0);
    if archive.is_empty() || !Path::new(&archive).exists() {
        return json!({ "ok": false, "error": format!("File not found: {}", archive) });
    }
    let exe = match find_prism_exe() {
        Some(p) => p,
        None => return json!({ "ok": false, "error": "prism.exe not found" }),
    };
    let abs = std::path::absolute(&archive).unwrap_or_else(|_| PathBuf::from(&archive));
    let abs_s = abs.to_string_lossy().to_string();
    let out = match new_command_no_window(&exe).args(["l", &abs_s]).output() {
        Ok(o) => o,
        Err(e) => return json!({ "ok": false, "error": e.to_string() }),
    };
    if !out.status.success() {
        let msg = format!("{}{}", String::from_utf8_lossy(&out.stderr), String::from_utf8_lossy(&out.stdout));
        return json!({ "ok": false, "error": if msg.trim().is_empty() { "prism l failed".to_string() } else { msg.trim().to_string() } });
    }
    let text = String::from_utf8_lossy(&out.stdout);
    let mut entries = Vec::new();
    for line in text.lines() {
        if line.starts_with("ENTRY\t") {
            let p: Vec<&str> = line.trim_end_matches('\r').split('\t').collect();
            if p.len() >= 4 {
                entries.push(ArchiveEntry { path: p[1].to_string(), size: p[2].parse().unwrap_or(0), kind: p[3].to_string() });
            }
        }
    }
    let mut meta = read_metadata(&abs_s);
    if let Some(m) = meta.as_object_mut() {
        let ab = std::fs::metadata(&abs).map(|x| x.len()).unwrap_or(0);
        let ob = m.get("orig_bytes").and_then(|v| v.as_u64()).unwrap_or(0);
        let ob = if ob == 0 { entries.iter().map(|e| e.size).sum() } else { ob };
        m.entry("archive_bytes").or_insert(json!(ab));
        m.entry("orig_bytes").or_insert(json!(ob));
        if m.get("archive_bytes").and_then(|v| v.as_u64()).unwrap_or(0) == 0 {
            m.insert("archive_bytes".into(), json!(ab));
        }
        if m.get("orig_bytes").and_then(|v| v.as_u64()).unwrap_or(0) == 0 {
            m.insert("orig_bytes".into(), json!(ob));
        }
        let ab = m.get("archive_bytes").and_then(|v| v.as_u64()).unwrap_or(0);
        let ob = m.get("orig_bytes").and_then(|v| v.as_u64()).unwrap_or(0);
        m.entry("savings_pct").or_insert(json!(if ob > 0 { r2(100.0 - ab as f64 / ob as f64 * 100.0) } else { 0.0 }));
        m.entry("algorithm").or_insert(json!("PRISM"));
    }
    let total = entries.len();
    {
        let mut st = archive_state().lock().unwrap();
        st.archive = abs_s;
        st.entries = entries;
    }
    json!({ "ok": true, "meta": meta, "total_entries": total })
}

/// args: prefix="", query="", page=0, page_size=200 -> { items, total, prefix }
/// Browses the virtual folders of the archive opened via `open_archive`.
pub fn list_folder(args: Vec<Value>) -> Value {
    let prefix = arg_str(&args, 0);
    let query = arg_str(&args, 1).trim().to_lowercase();
    let page = arg_i64(&args, 2, 0).max(0) as usize;
    let page_size = arg_i64(&args, 3, 200).max(1) as usize;

    let st = archive_state().lock().unwrap();
    if st.archive.is_empty() {
        return json!({ "items": [], "total": 0, "prefix": prefix });
    }
    let mut folders: std::collections::BTreeMap<String, (String, u64, u64)> = Default::default();
    let mut files: Vec<(String, Value)> = Vec::new();
    let base = |p: &str| p.rsplit('/').next().unwrap_or(p).to_string();
    if !query.is_empty() {
        for e in &st.entries {
            if e.path.to_lowercase().contains(&query) {
                let n = base(&e.path);
                files.push((n.to_lowercase(), json!({ "is_dir": false, "name": n, "path": e.path, "size": e.size, "kind": e.kind })));
            }
        }
    } else {
        for e in &st.entries {
            if !prefix.is_empty() && !e.path.starts_with(&prefix) {
                continue;
            }
            let rest = &e.path[prefix.len()..];
            if let Some((fname, _)) = rest.split_once('/') {
                let fpath = format!("{}{}/", prefix, fname);
                let ent = folders.entry(fpath).or_insert((fname.to_string(), 0, 0));
                ent.1 += e.size;
                ent.2 += 1;
            } else {
                files.push((rest.to_lowercase(), json!({ "is_dir": false, "name": rest, "path": e.path, "size": e.size, "kind": e.kind })));
            }
        }
    }
    let mut fl: Vec<(String, Value)> = folders
        .into_iter()
        .map(|(p, (n, size, count))| (n.to_lowercase(), json!({ "is_dir": true, "name": n, "path": p, "size": size, "count": count })))
        .collect();
    fl.sort_by(|a, b| a.0.cmp(&b.0));
    files.sort_by(|a, b| a.0.cmp(&b.0));
    let combined: Vec<Value> = fl.into_iter().chain(files).map(|x| x.1).collect();
    let total = combined.len();
    let items: Vec<Value> = combined.into_iter().skip(page * page_size).take(page_size).collect();
    json!({ "items": items, "total": total, "prefix": prefix })
}

/// args: archive_path, entry_path, launch=true
pub fn open_entry_direct(args: Vec<Value>) -> Value {
    let archive = arg_str(&args, 0);
    let entry_path = arg_str(&args, 1);
    let launch = arg_bool(&args, 2, true);
    let exe = match find_prism_exe() {
        Some(p) => p,
        None => return json!({ "ok": false, "error": "prism.exe not found" }),
    };
    let clean = entry_path.trim_start_matches(['/', '\\']).replace('/', "\\");
    let out_file = std::env::temp_dir().join("prism_studio").join("view").join(&clean);
    if let Some(parent) = out_file.parent() {
        let _ = std::fs::create_dir_all(parent);
    }
    let out = new_command_no_window(&exe)
        .args(["x1", &archive, &entry_path, out_file.to_string_lossy().as_ref()])
        .output();
    match out {
        Ok(o) if o.status.success() => {
            if launch {
                let _ = Command::new("cmd")
                    .args(["/C", "start", "", out_file.to_string_lossy().as_ref()])
                    .creation_flags(CREATE_NO_WINDOW)
                    .spawn();
            }
            json!({ "ok": true, "path": out_file.to_string_lossy() })
        }
        Ok(o) => {
            let e = String::from_utf8_lossy(&o.stderr).to_string();
            let e = if e.trim().is_empty() { String::from_utf8_lossy(&o.stdout).to_string() } else { e };
            json!({ "ok": false, "error": if e.trim().is_empty() { "Extraction failed".to_string() } else { e } })
        }
        Err(e) => json!({ "ok": false, "error": e.to_string() }),
    }
}
