use serde_json::{json, Map, Value};
use std::io::{BufRead, BufReader};
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::{
    atomic::{AtomicBool, AtomicU64, Ordering},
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

/// Validates a relative archive/manifest path contains strictly `Component::Normal`
/// segments (rejecting empty paths, NUL bytes, `.`, `..`, root slashes, and drive/ADS `:`).
pub fn safe_rel_subpath(rel: &str) -> Option<PathBuf> {
    if rel.is_empty() || rel.contains('\0') {
        return None;
    }
    let mut out = PathBuf::new();
    for seg in rel.split(['/', '\\']) {
        if seg.is_empty() || seg == "." || seg == ".." || seg.contains(':') {
            return None;
        }
        out.push(seg);
    }
    if out.as_os_str().is_empty() {
        return None;
    }
    for c in out.components() {
        if !matches!(c, std::path::Component::Normal(_)) {
            return None;
        }
    }
    Some(out)
}

pub struct TaskRunGuard(Arc<Mutex<TaskState>>);

impl Drop for TaskRunGuard {
    fn drop(&mut self) {
        if let Ok(mut st) = self.0.lock() {
            st.running = false;
            st.child_pid = None;
        }
    }
}

/// Attempts to claim exclusive execution on `TaskState`.
/// Returns `None` if another task is already running.
pub fn try_begin_task(state: &Arc<Mutex<TaskState>>) -> Option<TaskRunGuard> {
    let mut st = state.lock().unwrap();
    if st.running {
        return None;
    }
    st.running = true;
    st.cancel_flag.store(false, Ordering::SeqCst);
    st.child_pid = None;
    Some(TaskRunGuard(state.clone()))
}

pub fn is_task_cancelled(state: &Arc<Mutex<TaskState>>) -> bool {
    state
        .lock()
        .map(|st| st.cancel_flag.load(Ordering::SeqCst))
        .unwrap_or(false)
}

#[derive(Debug, PartialEq, Eq)]
pub enum TrackedStatus {
    Exited(i32),
    Cancelled,
    SpawnError(String),
}

/// Spawns `cmd` with stdio nulled, registers `child_pid` in `TaskState` for `cancel_task`,
/// and distinguishes cancellation, process exit code, and spawn errors.
pub fn run_command_tracked(state: &Arc<Mutex<TaskState>>, mut cmd: Command) -> TrackedStatus {
    if is_task_cancelled(state) {
        return TrackedStatus::Cancelled;
    }
    let mut child = match cmd.stdout(Stdio::null()).stderr(Stdio::null()).spawn() {
        Ok(c) => c,
        Err(e) => return TrackedStatus::SpawnError(e.to_string()),
    };
    let pid = child.id();
    let cancelled_during_spawn = if let Ok(mut st) = state.lock() {
        if st.cancel_flag.load(Ordering::SeqCst) {
            true
        } else {
            st.child_pid = Some(pid);
            false
        }
    } else {
        false
    };
    if cancelled_during_spawn {
        let _ = child.kill();
        let _ = child.wait();
        return TrackedStatus::Cancelled;
    }
    let code = child.wait().ok().and_then(|s| s.code()).unwrap_or(1);
    if let Ok(mut st) = state.lock() {
        st.child_pid = None;
    }
    if is_task_cancelled(state) {
        TrackedStatus::Cancelled
    } else {
        TrackedStatus::Exited(code)
    }
}

pub fn cancel_task(state: &Arc<Mutex<TaskState>>) -> Value {
    let pid = {
        let st = state.lock().unwrap();
        st.cancel_flag.store(true, Ordering::SeqCst);
        st.child_pid
    };
    if let Some(pid) = pid {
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

/// Monotonic task sequence. `task_start` allocates a new value; every other
/// `task_*` event is stamped with the current one so the UI can drop stale events.
static TASK_SEQ: AtomicU64 = AtomicU64::new(0);

pub fn current_task_seq() -> u64 {
    TASK_SEQ.load(Ordering::SeqCst)
}

/// Stamp `task_seq` onto `task_*` events (allocating a new seq on `task_start`).
pub fn stamp_task_seq(ev: &str, data: &mut Value) {
    if !ev.starts_with("task_") {
        return;
    }
    let seq = if ev == "task_start" { TASK_SEQ.fetch_add(1, Ordering::SeqCst) + 1 } else { TASK_SEQ.load(Ordering::SeqCst) };
    if let Some(o) = data.as_object_mut() {
        o.insert("task_seq".into(), json!(seq));
    }
}

/// Canonical phase from a display message; `None` = message does not change phase.
pub fn canonical_phase(msg: &str) -> Option<&'static str> {
    let m = msg.to_lowercase();
    if m.contains("verif") || m.starts_with("test") {
        Some("Verifying")
    } else if m.contains("media") {
        Some("Media")
    } else if m.contains("precond") {
        Some("Preconditioning")
    } else if m.contains("extract") || m.contains("decompress") || m.contains("restor") {
        Some("Extracting")
    } else if m.contains("writ") || m.contains("final") {
        Some("Writing")
    } else if m.contains("compress") {
        Some("Compressing")
    } else if m.contains("scan") || m.contains("pack") {
        Some("Packing")
    } else {
        None
    }
}

#[derive(Debug, Clone, Default, PartialEq)]
pub struct Snapshot {
    pub pct: i64,
    pub processed: u64,
    pub total: u64,
    pub out_bytes: u64,
    pub speed_bps: f64,
    pub avg_speed_bps: f64,
    pub eta_sec: f64,
}

/// Pure, deterministic progress/telemetry math. The clock is injected (`now_secs`).
#[derive(Debug, Clone)]
pub struct ProgressTracker {
    pub pct: i64,
    pub msg: String,
    pub phase: String,
    phase_t0: f64,
    done: u64,
    total: u64,
    comp: u64,
    has_real: bool,
    samples: Vec<(f64, u64)>,
    ema_bps: f64,
    last_advance: f64,
    t0: f64,
}

const WINDOW_SECS: f64 = 6.0;
const EMA_ALPHA: f64 = 0.3;
const STALL_SECS: f64 = 2.0;

impl ProgressTracker {
    pub fn new(now_secs: f64, total: u64, msg: &str) -> Self {
        ProgressTracker {
            pct: 5,
            msg: msg.to_string(),
            phase: String::new(),
            phase_t0: now_secs,
            done: 0,
            total,
            comp: 0,
            has_real: false,
            samples: Vec::new(),
            ema_bps: 0.0,
            last_advance: now_secs,
            t0: now_secs,
        }
    }

    pub fn phase_elapsed(&self, now_secs: f64) -> f64 {
        (now_secs - self.phase_t0).max(0.0)
    }

    /// Feed one parsed `[PROGRESS]` line.
    pub fn update(&mut self, now_secs: f64, pct: i64, msg: &str, bytes: Option<(u64, u64, Option<u64>)>) {
        let prev_pct = self.pct;
        self.pct = pct.clamp(0, 99).max(if pct < 0 { prev_pct } else { 0 });
        if !msg.is_empty() {
            self.msg = msg.to_string();
        }
        let mut phase_changed = false;
        if let Some(newp) = canonical_phase(msg) {
            if newp != self.phase {
                let prev = std::mem::replace(&mut self.phase, newp.to_string());
                phase_changed = true;
                self.phase_t0 = now_secs;
                self.samples.clear();
                self.ema_bps = 0.0;
                self.last_advance = now_secs;
                if matches!(newp, "Preconditioning" | "Compressing") && matches!(prev.as_str(), "" | "Packing" | "Preconditioning" | "Media") {
                    self.done = 0;
                    self.has_real = false;
                }
            }
        }
        if let Some((d, t, comp)) = bytes {
            if let Some(c) = comp {
                self.comp = c;
            }
            if t > 0 {
                self.total = t;
            }
            // monotonic within a phase
            let d = if phase_changed || !self.has_real { d } else { d.max(self.done) };
            let advanced = d > self.done || !self.has_real;
            self.done = d;
            self.has_real = true;
            if advanced {
                self.last_advance = now_secs;
            }
            self.samples.push((now_secs, d));
            while self.samples.len() > 2 && now_secs - self.samples[0].0 > WINDOW_SECS {
                self.samples.remove(0);
            }
            // EMA of sliding-window instantaneous speed
            if let (Some(&(t0, b0)), Some(&(t1, b1))) = (self.samples.first(), self.samples.last()) {
                let dt = t1 - t0;
                if dt >= 0.5 && b1 >= b0 {
                    let inst = (b1 - b0) as f64 / dt;
                    self.ema_bps = if self.ema_bps > 0.0 { EMA_ALPHA * inst + (1.0 - EMA_ALPHA) * self.ema_bps } else { inst };
                }
            }
        }
    }

    pub fn snapshot(&self, now_secs: f64, fallback_total: u64, disk_out: u64) -> Snapshot {
        let total = if self.total > 0 { self.total } else { fallback_total };
        let processed = if !self.has_real {
            0
        } else if total > 0 {
            self.done.min(total)
        } else {
            self.done
        };
        let elapsed = (now_secs - self.t0).max(0.0);
        let avg = if processed > 0 { processed as f64 / elapsed.max(0.5) } else { 0.0 };
        let stall = now_secs - self.last_advance;
        let mut speed = self.ema_bps;
        if stall > STALL_SECS {
            speed *= (-(stall - STALL_SECS) / 2.0).exp();
            if speed < 1.0 {
                speed = 0.0;
            }
        }
        if avg > 0.0 && speed > avg * 10.0 {
            speed = avg * 10.0;
        }
        if !speed.is_finite() || speed < 0.0 {
            speed = 0.0;
        }
        let eta = if speed > 0.0 && total > processed { (total - processed) as f64 / speed } else { 0.0 };
        Snapshot {
            pct: self.pct.clamp(0, 99),
            processed,
            total,
            out_bytes: disk_out.max(self.comp),
            speed_bps: speed,
            avg_speed_bps: avg,
            eta_sec: if eta.is_finite() { eta } else { 0.0 },
        }
    }
}

/// Total size of an archive on disk, summing split parts `<out>.001..NNN`.
pub fn archive_total_size(out: &str) -> u64 {
    let mut total = std::fs::metadata(out).map(|m| m.len()).unwrap_or(0);
    let mut i = 1u32;
    loop {
        match std::fs::metadata(format!("{}.{:03}", out, i)) {
            Ok(m) => total += m.len(),
            Err(_) => break,
        }
        i += 1;
    }
    total
}

/// (ratio_pct, savings_pct), both finite and savings clamped 0..100.
pub fn ratio_and_savings(orig: u64, out: u64) -> (f64, f64) {
    if orig == 0 || out == 0 {
        return (0.0, 0.0);
    }
    let ratio = out as f64 / orig as f64 * 100.0;
    (r2(ratio), r2((100.0 - ratio).clamp(0.0, 100.0)))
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

fn emit_progress(c: &TaskCtx, p: &mut ProgressTracker) {
    let now = c.t0.elapsed().as_secs_f64();
    let disk_out = if c.output_path.is_empty() || c.task != "compress" { 0 } else { archive_total_size(&c.output_path) };
    let s = p.snapshot(now, c.orig_bytes, disk_out);
    let mut out_bytes = s.out_bytes;
    let ratio;
    if c.task == "extract" && out_bytes == 0 && s.processed > 0 {
        out_bytes = s.processed;
        ratio = if c.archive_bytes > 0 && s.total > 0 { r2((c.archive_bytes as f64 / s.total as f64 * 100.0).max(0.01)) } else { 100.0 };
    } else {
        ratio = if s.processed > 0 && out_bytes > 0 { r2((out_bytes as f64 / s.processed as f64 * 100.0).max(0.01)) } else { 0.0 };
    }
    (c.emit)(
        "task_progress",
        json!({
            "task": c.task, "pct": s.pct, "phase": p.phase, "msg": p.msg, "elapsed": r2(now.max(0.01)),
            "orig_bytes": s.total, "processed_bytes": s.processed, "out_bytes": out_bytes,
            "ratio_pct": ratio, "speed_bps": s.speed_bps, "avg_speed_bps": s.avg_speed_bps,
            "eta_sec": (s.eta_sec * 10.0).round() / 10.0, "level": c.level,
        }),
    );
}

#[cfg(test)]
mod tracker_tests {
    use super::*;

    #[test]
    fn phase_mapping() {
        assert_eq!(canonical_phase("Compressing"), Some("Compressing"));
        assert_eq!(canonical_phase("Scanning/Packing"), Some("Packing"));
        assert_eq!(canonical_phase("Verifying SHA-256"), Some("Verifying"));
        assert_eq!(canonical_phase("hello"), None);
    }

    #[test]
    fn minor_msg_keeps_samples() {
        let mut t = ProgressTracker::new(0.0, 1000, "compress");
        t.update(1.0, 10, "Compressing", Some((100, 1000, None)));
        t.update(2.0, 20, "Compressing", Some((200, 1000, None)));
        t.update(2.5, 21, "Compressing block 3", Some((250, 1000, None)));
        assert_eq!(t.phase, "Compressing");
        assert!(t.samples.len() >= 3);
        assert_eq!(t.msg, "Compressing block 3");
    }

    #[test]
    fn monotonic_and_clamped() {
        let mut t = ProgressTracker::new(0.0, 1000, "x");
        t.update(1.0, 150, "Compressing", Some((500, 1000, None)));
        t.update(2.0, 50, "Compressing", Some((400, 1000, None)));
        let s = t.snapshot(2.0, 1000, 0);
        assert_eq!(s.processed, 500);
        assert_eq!(s.pct, 50);
        t.update(3.0, 100, "Compressing", Some((5000, 1000, None)));
        let s = t.snapshot(3.0, 1000, 0);
        assert_eq!(s.pct, 99);
        assert_eq!(s.processed, 1000);
    }

    #[test]
    fn speed_and_stall_decay() {
        let mut t = ProgressTracker::new(0.0, 10_000_000, "x");
        for i in 0..=6 {
            t.update(i as f64, 10, "Compressing", Some((i * 1_000_000, 10_000_000, None)));
        }
        let s = t.snapshot(6.0, 0, 0);
        assert!((s.speed_bps - 1_000_000.0).abs() < 1.0, "{}", s.speed_bps);
        assert!((s.eta_sec - 4.0).abs() < 0.01);
        let s2 = t.snapshot(12.0, 0, 0);
        assert!(s2.speed_bps < s.speed_bps * 0.2);
        let s3 = t.snapshot(60.0, 0, 0);
        assert_eq!(s3.speed_bps, 0.0);
        assert_eq!(s3.eta_sec, 0.0);
    }

    #[test]
    fn no_nan_when_empty() {
        let t = ProgressTracker::new(0.0, 0, "x");
        let s = t.snapshot(0.0, 0, 0);
        assert_eq!(s.speed_bps, 0.0);
        assert_eq!(s.avg_speed_bps, 0.0);
        assert!(s.eta_sec.is_finite());
    }

    #[test]
    fn ratio_savings() {
        assert_eq!(ratio_and_savings(1000, 250), (25.0, 75.0));
        assert_eq!(ratio_and_savings(1000, 2000), (200.0, 0.0));
        assert_eq!(ratio_and_savings(0, 5), (0.0, 0.0));
    }

    #[test]
    fn split_parts_summed() {
        let d = std::env::temp_dir().join(format!("prism_ut_{}", std::process::id()));
        let _ = std::fs::create_dir_all(&d);
        let base = d.join("a.prism");
        std::fs::write(format!("{}.001", base.display()), vec![0u8; 10]).unwrap();
        std::fs::write(format!("{}.002", base.display()), vec![0u8; 7]).unwrap();
        assert_eq!(archive_total_size(&base.to_string_lossy()), 17);
        std::fs::write(&base, vec![0u8; 5]).unwrap();
        assert_eq!(archive_total_size(&base.to_string_lossy()), 22);
        let _ = std::fs::remove_dir_all(&d);
    }

    #[test]
    fn seq_stamp() {
        let mut a = json!({});
        stamp_task_seq("task_start", &mut a);
        let s1 = a["task_seq"].as_u64().unwrap();
        let mut b = json!({});
        stamp_task_seq("task_progress", &mut b);
        assert_eq!(b["task_seq"].as_u64().unwrap(), current_task_seq());
        assert!(current_task_seq() >= s1);
        let mut c = json!({});
        stamp_task_seq("log", &mut c);
        assert!(c.get("task_seq").is_none());
    }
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
    let finish_err = |state: &Arc<Mutex<TaskState>>, emit: &EventEmitter, msg: String, cancelled: bool| {
        {
            let mut st = state.lock().unwrap();
            st.running = false;
            st.child_pid = None;
        }
        emit("task_done", json!({ "task": task, "ok": false, "cancelled": cancelled, "error": msg, "elapsed": r2(t0.elapsed().as_secs_f64()) }));
    };
    if cancel.load(Ordering::SeqCst) {
        if let Some(d) = &spec.cleanup {
            let _ = std::fs::remove_dir_all(d);
        }
        return finish_err(&state, &emit, "Cancelled".into(), true);
    }
    let exe = match find_prism_exe() {
        Some(p) => p,
        None => {
            if let Some(d) = &spec.cleanup {
                let _ = std::fs::remove_dir_all(d);
            }
            return finish_err(&state, &emit, "prism.exe not found".into(), false);
        }
    };

    emit("task_start", json!({ "task": spec.task, "orig_bytes": spec.orig_bytes, "level": spec.level }));

    let mut cmd = new_command_no_window(&exe);
    cmd.args(&spec.args);
    crate::settings_win::append_device_arg(&mut cmd);
    cmd.stdout(Stdio::piped()).stderr(Stdio::piped());
    let mut child: Child = match cmd.spawn() {
        Ok(c) => c,
        Err(e) => {
            if let Some(d) = &spec.cleanup {
                let _ = std::fs::remove_dir_all(d);
            }
            return finish_err(&state, &emit, e.to_string(), false);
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
    let prog = Arc::new(Mutex::new(ProgressTracker::new(0.0, spec.orig_bytes, &spec.task)));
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
                    p.update(t0.elapsed().as_secs_f64(), pct, &msg, bytes);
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

    let mut cancelled = cancel.load(Ordering::SeqCst);
    let rc_ok = status.as_ref().map(|s| s.success()).unwrap_or(false);
    let mut ok = rc_ok && !cancelled;
    let mut extra = Map::new();
    if ok {
        if let Some(h) = spec.on_done {
            extra = h();
        }
    }
    if cancel.load(Ordering::SeqCst) || extra.get("cancelled").and_then(|v| v.as_bool()) == Some(true) {
        cancelled = true;
        ok = false;
    }
    let elapsed = r2(t0.elapsed().as_secs_f64().max(0.01));
    let verify_failed = extra.get("ok").and_then(|v| v.as_bool()) == Some(false);
    if cancelled && spec.task == "compress" && !spec.output_path.is_empty() {
        let out_p = Path::new(&spec.output_path);
        if out_p.is_file() {
            let _ = std::fs::remove_file(out_p);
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

    let mut out_bytes = extra
        .get("out_bytes")
        .or_else(|| extra.get("archive_bytes"))
        .and_then(|v| v.as_u64())
        .unwrap_or(0);
    if out_bytes == 0 && spec.task == "compress" && !spec.output_path.is_empty() {
        out_bytes = archive_total_size(&spec.output_path);
    }
    let (ratio, savings) = ratio_and_savings(spec.orig_bytes, out_bytes);
    let avg = if spec.orig_bytes > 0 { spec.orig_bytes as f64 / elapsed } else { 0.0 };
    if verify_failed {
        ok = false;
    }
    let error = if let Some(e) = extra.get("error").and_then(|v| v.as_str()).filter(|_| verify_failed) {
        e.to_string()
    } else if ok {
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
    payload.insert("phase".into(), json!(if ok { "Done" } else { "Failed" }));
    payload.insert("pct".into(), json!(if ok { 100 } else { 0 }));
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

fn stage_copy(src: &Path, dst: &Path) -> Result<(), String> {
    if src.is_dir() {
        std::fs::create_dir_all(dst)
            .map_err(|e| format!("Failed to create staging dir '{}': {}", dst.display(), e))?;
        let rd = std::fs::read_dir(src)
            .map_err(|e| format!("Failed to read dir '{}': {}", src.display(), e))?;
        for e in rd {
            let entry = e.map_err(|err| format!("Failed to read dir entry in '{}': {}", src.display(), err))?;
            stage_copy(&entry.path(), &dst.join(entry.file_name()))?;
        }
        Ok(())
    } else if std::fs::hard_link(src, dst).is_err() {
        std::fs::copy(src, dst)
            .map(|_| ())
            .map_err(|e| format!("Failed to copy '{}' to '{}': {}", src.display(), dst.display(), e))
    } else {
        Ok(())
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
        let st_v = state.clone();
        let cancel_v = cancel.clone();
        Box::new(move || {
            let mut m = Map::new();
            m.insert("output_archive".into(), json!(out));
            m.insert("out_bytes".into(), json!(archive_total_size(&out)));
            if auto_verify {
                if cancel_v.load(Ordering::SeqCst) {
                    m.insert("ok".into(), json!(false));
                    m.insert("cancelled".into(), json!(true));
                    m.insert("error".into(), json!("Cancelled"));
                    return m;
                }
                em("log", json!({ "line": format!("[PRISM] Verifying SHA-256: {} ...", out) }));
                em("task_progress", json!({ "task": "compress", "pct": 99, "phase": "Verifying", "msg": "Verifying SHA-256", "orig_bytes": orig_bytes, "processed_bytes": orig_bytes, "out_bytes": archive_total_size(&out) }));
                let vok = match find_prism_exe() {
                    Some(exe) => {
                        let mut vcmd = new_command_no_window(&exe);
                        vcmd.args(["t", out.as_str(), "--sha256"]);
                        crate::settings_win::append_device_arg(&mut vcmd);
                        match vcmd
                            .stdout(Stdio::null())
                            .stderr(Stdio::null())
                            .spawn()
                        {
                            Ok(mut child) => {
                                st_v.lock().unwrap().child_pid = Some(child.id());
                                let res = child.wait().map(|s| s.success()).unwrap_or(false);
                                st_v.lock().unwrap().child_pid = None;
                                res
                            }
                            Err(_) => false,
                        }
                    }
                    None => false,
                };
                if cancel_v.load(Ordering::SeqCst) {
                    m.insert("ok".into(), json!(false));
                    m.insert("cancelled".into(), json!(true));
                    m.insert("error".into(), json!("Cancelled"));
                    return m;
                }
                m.insert("verified".into(), json!(vok));
                if !vok {
                    m.insert("ok".into(), json!(false));
                    m.insert("error".into(), json!("SHA-256 verification FAILED - archive may be corrupt"));
                }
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
            if cancel.load(Ordering::SeqCst) {
                let mut st = state.lock().unwrap();
                st.running = false;
                st.child_pid = None;
                drop(st);
                emit_bg("task_done", json!({ "task": "compress", "ok": false, "cancelled": true, "error": "Cancelled", "elapsed": 0.0 }));
                return;
            }
            let stage = std::env::temp_dir().join("prism_studio").join(format!("pack_{}", unique_tag()));
            if let Err(e) = std::fs::create_dir_all(&stage) {
                let mut st = state.lock().unwrap();
                st.running = false;
                st.child_pid = None;
                drop(st);
                emit_bg("task_done", json!({ "task": "compress", "ok": false, "error": format!("Failed to create staging dir: {}", e), "elapsed": 0.0 }));
                return;
            }
            for s in &sources {
                if cancel.load(Ordering::SeqCst) {
                    let _ = std::fs::remove_dir_all(&stage);
                    let mut st = state.lock().unwrap();
                    st.running = false;
                    st.child_pid = None;
                    drop(st);
                    emit_bg("task_done", json!({ "task": "compress", "ok": false, "cancelled": true, "error": "Cancelled", "elapsed": 0.0 }));
                    return;
                }
                let sp = Path::new(s);
                if let Some(name) = sp.file_name() {
                    if let Err(e) = stage_copy(sp, &stage.join(name)) {
                        let _ = std::fs::remove_dir_all(&stage);
                        let mut st = state.lock().unwrap();
                        st.running = false;
                        st.child_pid = None;
                        drop(st);
                        emit_bg("task_done", json!({ "task": "compress", "ok": false, "error": e, "elapsed": 0.0 }));
                        return;
                    }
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
    let trimmed = entry_path.trim_start_matches(['/', '\\']);
    let Some(clean) = safe_rel_subpath(trimmed) else {
        return json!({ "ok": false, "error": "Invalid archive entry path" });
    };
    let view_root = std::env::temp_dir().join("prism_studio").join("view");
    let out_file = view_root.join(&clean);
    if !out_file.starts_with(&view_root) {
        return json!({ "ok": false, "error": "Invalid archive entry path" });
    }
    if let Some(parent) = out_file.parent() {
        let _ = std::fs::create_dir_all(parent);
    }
    let mut xcmd = new_command_no_window(&exe);
    xcmd.args(["x1", &archive, &entry_path, out_file.to_string_lossy().as_ref()]);
    crate::settings_win::append_device_arg(&mut xcmd);
    let out = xcmd.output();
    match out {
        Ok(o) if o.status.success() => {
            if launch && !crate::fs_api::shell_open_path(&out_file) {
                return json!({ "ok": false, "error": "Failed to open extracted file", "path": out_file.to_string_lossy() });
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

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn safe_rel_subpath_rejects_traversal_and_prefixes() {
        for bad in [
            "",
            ".",
            "..",
            "../evil.exe",
            "..\\evil.exe",
            "a/../../evil.exe",
            "a\\..\\b.txt",
            "/etc/passwd",
            "\\Windows\\System32\\cmd.exe",
            "C:\\Windows\\win.ini",
            "C:evil.txt",
            "stream:ads",
            "a//b",
            "a/./b",
            "bad\0name.txt",
        ] {
            assert!(safe_rel_subpath(bad).is_none(), "expected reject for {:?}", bad);
        }
        assert_eq!(safe_rel_subpath("file.txt"), Some(PathBuf::from("file.txt")));
        assert_eq!(
            safe_rel_subpath("dir/sub/file.txt"),
            Some(PathBuf::from("dir").join("sub").join("file.txt"))
        );
        assert_eq!(
            safe_rel_subpath("dir\\sub\\file.txt"),
            Some(PathBuf::from("dir").join("sub").join("file.txt"))
        );
    }

    #[test]
    fn open_entry_direct_rejects_traversal_path() {
        if find_prism_exe().is_none() {
            return;
        }
        let res = open_entry_direct(vec![json!("dummy.prism"), json!("../../evil.exe"), json!(false)]);
        assert_eq!(res["ok"], json!(false));
        assert!(res["error"].as_str().unwrap_or("").contains("Invalid archive entry path"));
    }

    #[test]
    fn stage_copy_propagates_missing_source_error() {
        let missing = std::env::temp_dir().join("prism_missing_stage_src_12345.bin");
        let dst = std::env::temp_dir().join("prism_missing_stage_dst_12345.bin");
        let _ = std::fs::remove_file(&dst);
        assert!(stage_copy(&missing, &dst).is_err());
    }
}
