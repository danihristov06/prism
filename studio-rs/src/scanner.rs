use crate::prism_cli::{find_prism_exe, new_command_no_window, EventEmitter, TaskState};
use serde_json::{json, Value};
use std::collections::HashMap;
use std::fs::{self, File, OpenOptions};
use std::io::Read;
use std::os::windows::ffi::OsStrExt;
use std::path::{Path, PathBuf};
use std::sync::atomic::Ordering;
use std::sync::{Arc, Mutex};
use std::time::{SystemTime, UNIX_EPOCH};
use walkdir::WalkDir;
use windows_sys::Win32::Storage::FileSystem::GetDiskFreeSpaceExW;
use windows_sys::Win32::UI::Shell::{
    SHFileOperationW, FOF_ALLOWUNDO, FOF_NOCONFIRMATION, FOF_SILENT, FO_DELETE, SHFILEOPSTRUCTW,
};

const SAMPLE_BYTES: usize = 64 * 1024;
const MIN_SAVINGS_PCT: f64 = 8.0;

const SYSTEM_DIR_NAMES: &[&str] = &[
    "windows",
    "system32",
    "syswow64",
    "programdata",
    "recovery",
    "$recycle.bin",
    "system volume information",
    "boot",
    "efi",
];

const SYSTEM_FILE_NAMES: &[&str] = &["hiberfil.sys", "pagefile.sys", "swapfile.sys"];

const INSTALLED_SOFTWARE_DIRS: &[&str] = &[
    "program files",
    "program files (x86)",
    ".rustup",
    ".cargo",
    ".vscode",
    ".nuget",
    "nodejs",
];

const VCS_DIR_NAMES: &[&str] = &[".git", ".svn", ".hg"];

const GAME_ROOT_NAMES: &[&str] = &[
    "steam",
    "steamapps",
    "epic games",
    "gog games",
    "xboxgames",
    "ubisoft",
    "ea games",
    "origin games",
    "riot games",
    "battle.net",
    "games",
];

const GAME_ASSET_EXTS: &[&str] = &[
    "pak", "vpk", "bsa", "ba2", "pck", "assets", "unity3d", "uasset", "ucas", "utoc", "rpf",
    "forge", "wad",
];

const ACTIVE_DB_EXTS: &[&str] = &["db", "sqlite", "sqlite3", "mdf", "ldf", "vmdk", "vhdx", "vhd"];
const ENCRYPTED_EXTS: &[&str] = &["hc", "kdbx", "gpg", "pgp", "tc"];
const REPACK_ARCHIVE_EXTS: &[&str] = &["zip", "tar", "gz"];
const PERSONAL_USER_DIRS: &[&str] = &[
    "pictures",
    "videos",
    "downloads",
    "desktop",
    "documents",
    "music",
];

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum GameAppKind {
    GameRoot,
    GameSubtree,
    SourceProject,
    InstalledApp,
}

pub fn get_disk_status(args: Vec<Value>) -> Value {
    let path_str = args
        .first()
        .and_then(|v| v.as_str())
        .filter(|s| !s.is_empty())
        .unwrap_or("C:\\");
    let drive = path_str.chars().take(2).collect::<String>();
    let wide: Vec<u16> = path_str.encode_utf16().chain(std::iter::once(0)).collect();
    let mut free_avail: u64 = 0;
    let mut total_bytes: u64 = 0;
    let mut total_free: u64 = 0;
    let ok = unsafe {
        GetDiskFreeSpaceExW(
            wide.as_ptr(),
            &mut free_avail,
            &mut total_bytes,
            &mut total_free,
        ) != 0
    };
    json!({
        "ok": ok,
        "path": path_str,
        "drive": drive,
        "total_bytes": total_bytes,
        "free_bytes": free_avail,
        "used_bytes": total_bytes.saturating_sub(free_avail)
    })
}

/// Defense-in-depth hard exclusions: returns `Some(reason)` if the path must NEVER be recommended.
pub fn is_hard_excluded_path(path: &Path) -> Option<&'static str> {
    let comps: Vec<String> = path
        .components()
        .filter_map(|c| c.as_os_str().to_str().map(|s| s.to_ascii_lowercase()))
        .collect();

    if let Some(fname) = path.file_name().and_then(|s| s.to_str()) {
        let fl = fname.to_ascii_lowercase();
        if SYSTEM_FILE_NAMES.contains(&fl.as_str()) {
            return Some("Windows system file");
        }
    }

    for (i, comp) in comps.iter().enumerate() {
        if SYSTEM_DIR_NAMES.contains(&comp.as_str()) {
            return Some("Windows OS or system directory");
        }
        if INSTALLED_SOFTWARE_DIRS.contains(&comp.as_str()) || comp.starts_with("python") {
            return Some("Installed software or runtime directory");
        }
        if comp == "appdata"
            && comps.get(i + 1).map(|s| s.as_str()) == Some("local")
            && comps.get(i + 2).map(|s| s.as_str()) == Some("programs")
        {
            return Some("Installed user programs directory");
        }
        if VCS_DIR_NAMES.contains(&comp.as_str()) {
            return Some("Version control repository metadata");
        }
    }

    if let Some(ext) = path.extension().and_then(|e| e.to_str()) {
        let el = ext.to_ascii_lowercase();
        if el == "prism" {
            return Some("Already a PRISM archive");
        }
        if ACTIVE_DB_EXTS.contains(&el.as_str()) {
            return Some("Active database or virtual disk image");
        }
        if ENCRYPTED_EXTS.contains(&el.as_str()) {
            return Some("Encrypted container");
        }
    }

    None
}

/// Checks if a file is currently locked/open by another process (Windows sharing violation).
pub fn is_file_locked(path: &Path) -> bool {
    if !path.is_file() {
        return false;
    }
    match OpenOptions::new().read(true).write(true).open(path) {
        Ok(_) => false,
        Err(e) => matches!(e.raw_os_error(), Some(32) | Some(33)),
    }
}

/// Detects whether a directory is a game root, game subtree, installed app, or active source project.
pub fn detect_game_or_app_dir(dir: &Path) -> Option<GameAppKind> {
    for comp in dir.components() {
        if let Some(s) = comp.as_os_str().to_str() {
            let sl = s.to_ascii_lowercase();
            if GAME_ROOT_NAMES.contains(&sl.as_str()) {
                return Some(GameAppKind::GameRoot);
            }
            if INSTALLED_SOFTWARE_DIRS.contains(&sl.as_str()) || sl.starts_with("python") {
                return Some(GameAppKind::InstalledApp);
            }
        }
    }

    // Structural heuristic: directory subtree containing .exe/.dll alongside game asset files
    let mut has_exe_or_dll = false;
    let mut has_game_asset = false;
    if let Ok(entries) = fs::read_dir(dir) {
        for entry in entries.flatten().take(200) {
            let name = entry.file_name().to_string_lossy().to_ascii_lowercase();
            if name.starts_with("steam_api") && name.ends_with(".dll")
                || name == "unityplayer.dll"
                || (name.starts_with("unreal") && name.ends_with(".dll"))
            {
                return Some(GameAppKind::GameSubtree);
            }
            if let Some(ext) = entry.path().extension().and_then(|e| e.to_str()) {
                let el = ext.to_ascii_lowercase();
                if el == "exe" || el == "dll" {
                    has_exe_or_dll = true;
                } else if GAME_ASSET_EXTS.contains(&el.as_str()) {
                    has_game_asset = true;
                }
            }
            if has_exe_or_dll && has_game_asset {
                return Some(GameAppKind::GameSubtree);
            }
        }
    }

    // Check ancestors for active source-code project markers
    let mut cur = Some(dir);
    let mut depth = 0;
    while let Some(p) = cur {
        if depth > 4 {
            break;
        }
        if p.join(".git").exists()
            || p.join("Cargo.toml").is_file()
            || p.join("package.json").is_file()
            || p.join("pyproject.toml").is_file()
            || p.join("CMakeLists.txt").is_file()
        {
            return Some(GameAppKind::SourceProject);
        }
        cur = p.parent();
        depth += 1;
    }

    None
}

fn is_in_personal_user_dir(path: &Path) -> bool {
    path.components().any(|c| {
        c.as_os_str()
            .to_str()
            .map(|s| PERSONAL_USER_DIRS.contains(&s.to_ascii_lowercase().as_str()))
            .unwrap_or(false)
    })
}

fn is_explicit_games_root(root: &Path) -> bool {
    root.file_name()
        .and_then(|s| s.to_str())
        .map(|s| GAME_ROOT_NAMES.contains(&s.to_ascii_lowercase().as_str()))
        .unwrap_or(false)
}

/// Computes Shannon entropy (0.0..=8.0 bits/byte) of a byte slice.
pub fn compute_shannon_entropy(data: &[u8]) -> f64 {
    if data.is_empty() {
        return 8.0;
    }
    let mut counts = [0u64; 256];
    for &b in data {
        counts[b as usize] += 1;
    }
    let len = data.len() as f64;
    let mut entropy = 0.0;
    for &c in &counts {
        if c > 0 {
            let p = c as f64 / len;
            entropy -= p * p.log2();
        }
    }
    entropy
}

/// Content-aware savings estimator: samples up to 64 KiB, computes entropy + format heuristics.
/// Returns `(est_saved_bytes, savings_pct)`.
pub fn estimate_savings_from_sample(sample: &[u8], total_size: u64, ext: &str) -> (u64, f64) {
    if total_size == 0 {
        return (0, 0.0);
    }
    let el = ext.to_ascii_lowercase();
    let entropy = compute_shannon_entropy(sample);
    let entropy_ratio = (1.0 - (entropy / 8.0)).clamp(0.0, 0.88);

    let pct = match el.as_str() {
        "zip" | "tar" | "gz" => 14.0,
        "7z" | "rar" | "zst" | "xz" | "br" => 2.0,
        "bmp" | "wav" | "tiff" | "tif" | "tga" | "raw" => (entropy_ratio * 100.0).max(38.0).min(75.0),
        "png" | "jpg" | "jpeg" | "webp" => 12.0,
        "mp4" | "mkv" | "avi" | "mov" | "webm" => 28.0,
        "txt" | "log" | "json" | "xml" | "csv" | "svg" | "html" | "md" => {
            (entropy_ratio * 100.0).max(45.0).min(85.0)
        }
        _ => entropy_ratio * 100.0,
    };

    let saved = ((total_size as f64) * (pct / 100.0)).round() as u64;
    (saved, (pct * 10.0).round() / 10.0)
}

pub fn estimate_file_savings(path: &Path, total_size: u64, ext: &str) -> (u64, f64) {
    let mut buf = vec![0u8; SAMPLE_BYTES.min(total_size as usize)];
    if !buf.is_empty() {
        if let Ok(mut f) = File::open(path) {
            let n = f.read(&mut buf).unwrap_or(0);
            buf.truncate(n);
        } else {
            buf.clear();
        }
    }
    estimate_savings_from_sample(&buf, total_size, ext)
}

#[derive(Debug, Clone)]
pub struct Classification {
    pub action_type: &'static str,
    pub safety_tier: &'static str,
    pub safety_reason: String,
    pub category: &'static str,
}

/// Classifies a candidate file into `(action_type, safety_tier, safety_reason, category)`,
/// or `None` if it should not be recommended.
pub fn classify_candidate_file(
    path: &Path,
    ext: &str,
    in_game_or_app: bool,
    include_archives: bool,
    include_media: bool,
    image_mode: &str,
    video_mode: &str,
) -> Option<Classification> {
    if is_hard_excluded_path(path).is_some() {
        return None;
    }
    // STRICT GAME/APP RULE: never recommend individual file compression/re-encoding inside game/app/project dirs.
    if in_game_or_app {
        return None;
    }

    let el = ext.to_ascii_lowercase();
    if REPACK_ARCHIVE_EXTS.contains(&el.as_str()) {
        if !include_archives {
            return None;
        }
        return Some(Classification {
            action_type: "repack_prism",
            safety_tier: "safe",
            safety_reason: "Lossless repack to .prism with SHA-256 verification before recycling original".to_string(),
            category: "archive",
        });
    }

    let is_image = matches!(el.as_str(), "jpg" | "jpeg" | "png" | "bmp" | "tiff" | "tif" | "webp");
    let is_audio = matches!(el.as_str(), "wav" | "flac");
    let is_video = matches!(el.as_str(), "mp4" | "mkv" | "avi" | "mov" | "webm");

    if is_image || is_audio || is_video {
        if !include_media {
            return None;
        }
        if is_video {
            if video_mode == "off" {
                return None;
            }
            return Some(Classification {
                action_type: "media_lossless",
                safety_tier: "review",
                safety_reason: "Video re-encode requires review before replacing original".to_string(),
                category: "video",
            });
        }
        if image_mode == "off" && is_image {
            return None;
        }
        if is_in_personal_user_dir(path) {
            return Some(Classification {
                action_type: "media_native",
                safety_tier: "safe",
                safety_reason: "Personal media in user folder; native lossless optimization keeps exact extension".to_string(),
                category: if is_image { "image" } else { "audio" },
            });
        }
        return Some(Classification {
            action_type: "media_lossless",
            safety_tier: "review",
            safety_reason: "Media outside standard user folders; review before optimizing".to_string(),
            category: if is_image { "image" } else { "audio" },
        });
    }

    Some(Classification {
        action_type: "archive_prism",
        safety_tier: "safe",
        safety_reason: "Cold standalone file; lossless .prism archive with SHA-256 verification + Recycle Bin".to_string(),
        category: "file",
    })
}

pub fn start_cold_scan(emit: EventEmitter, args: Vec<Value>) -> Value {
    let roots: Vec<String> = match args.first() {
        Some(Value::Array(arr)) => arr
            .iter()
            .filter_map(|v| v.as_str().map(|s| s.to_string()))
            .collect(),
        Some(Value::String(s)) if !s.is_empty() => vec![s.clone()],
        _ => vec!["C:\\".to_string()],
    };
    let min_age_days = args.get(1).and_then(|v| v.as_u64()).unwrap_or(30);
    let min_size_mb = args.get(2).and_then(|v| v.as_f64()).unwrap_or(5.0);
    let include_archives = args.get(3).and_then(|v| v.as_bool()).unwrap_or(true);
    let scan_folders = args.get(4).and_then(|v| v.as_bool()).unwrap_or(true);
    let include_media = args.get(5).and_then(|v| v.as_bool()).unwrap_or(true);
    let image_mode = args
        .get(6)
        .and_then(|v| v.as_str())
        .unwrap_or("native")
        .to_string();
    let video_mode = args
        .get(7)
        .and_then(|v| v.as_str())
        .unwrap_or("off")
        .to_string();

    std::thread::spawn(move || {
        let now_secs = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let cutoff_secs = now_secs.saturating_sub(min_age_days * 86400);
        let min_bytes = (min_size_mb * 1024.0 * 1024.0) as u64;
        let mut items = Vec::new();
        let mut scanned: u64 = 0;
        let mut scanned_bytes: u64 = 0;
        let t_start = std::time::Instant::now();
        let mut dir_cache: HashMap<PathBuf, Option<GameAppKind>> = HashMap::new();

        for root in &roots {
            let root_path = Path::new(root);
            let explicit_games = is_explicit_games_root(root_path);

            for entry in WalkDir::new(root).max_depth(6).into_iter().flatten() {
                let p = entry.path();
                if is_hard_excluded_path(p).is_some() {
                    continue;
                }

                if entry.file_type().is_dir() {
                    if scan_folders {
                        let dname = entry.file_name().to_string_lossy().to_ascii_lowercase();
                        if dname == "node_modules" || dname == "target" {
                            items.push(json!({
                                "path": p.to_string_lossy(),
                                "name": entry.file_name().to_string_lossy(),
                                "size": 0,
                                "size_bytes": 0,
                                "est_saved_bytes": 0,
                                "savings_pct": 65.0,
                                "action_type": "archive_prism",
                                "safety_tier": "review",
                                "safety_reason": "Build artifact folder (node_modules/target); review before archiving",
                                "category": "build_artifacts",
                                "is_dir": true
                            }));
                        } else if explicit_games && p != root_path && entry.depth() == 1 {
                            items.push(json!({
                                "path": p.to_string_lossy(),
                                "name": entry.file_name().to_string_lossy(),
                                "size": 0,
                                "size_bytes": 0,
                                "est_saved_bytes": 0,
                                "savings_pct": 25.0,
                                "action_type": "archive_prism",
                                "safety_tier": "review",
                                "safety_reason": "Cold game folder: whole-folder reversible .prism archive. Must extract before playing.",
                                "category": "game_folder",
                                "is_dir": true
                            }));
                        }
                    }
                    continue;
                }

                if entry.file_type().is_file() {
                    scanned += 1;
                    if let Ok(meta) = entry.metadata() {
                        let sz = meta.len();
                        scanned_bytes += sz;
                        if sz >= min_bytes {
                            let mtime = meta
                                .modified()
                                .ok()
                                .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
                                .map(|d| d.as_secs())
                                .unwrap_or(now_secs);
                            if mtime <= cutoff_secs && !is_file_locked(p) {
                                let parent = p.parent().unwrap_or(Path::new(".")).to_path_buf();
                                let kind = *dir_cache
                                    .entry(parent.clone())
                                    .or_insert_with(|| detect_game_or_app_dir(&parent));
                                let in_game_or_app = kind.is_some();
                                let ext = p.extension().and_then(|e| e.to_str()).unwrap_or("");

                                if let Some(cls) = classify_candidate_file(
                                    p,
                                    ext,
                                    in_game_or_app,
                                    include_archives,
                                    include_media,
                                    &image_mode,
                                    &video_mode,
                                ) {
                                    let (est_saved, savings_pct) = estimate_file_savings(p, sz, ext);
                                    if savings_pct >= MIN_SAVINGS_PCT {
                                        items.push(json!({
                                            "path": p.to_string_lossy(),
                                            "name": entry.file_name().to_string_lossy(),
                                            "size": sz,
                                            "size_bytes": sz,
                                            "est_saved_bytes": est_saved,
                                            "savings_pct": savings_pct,
                                            "action_type": cls.action_type,
                                            "safety_tier": cls.safety_tier,
                                            "safety_reason": cls.safety_reason,
                                            "category": cls.category,
                                            "mtime": mtime,
                                            "age_days": (now_secs.saturating_sub(mtime)) / 86400
                                        }));
                                    }
                                }
                            }
                        }
                    }
                    if scanned % 500 == 0 {
                        emit(
                            "scan_progress",
                            json!({ "scanned": scanned, "found": items.len(), "scanned_files": scanned,
                                "files_per_sec": scanned as f64 / t_start.elapsed().as_secs_f64().max(0.01),
                                "scanned_bytes": scanned_bytes, "current_dir": p.parent().map(|pp| pp.to_string_lossy().to_string()).unwrap_or_default(),
                                "pct": 0, "phase": "scan", "probed": 0, "total_to_probe": 0 }),
                        );
                    }
                }
            }
        }
        items.sort_by(|a, b| {
            b["est_saved_bytes"]
                .as_u64()
                .unwrap_or(0)
                .cmp(&a["est_saved_bytes"].as_u64().unwrap_or(0))
        });
        items.truncate(500);
        emit(
            "scan_done",
            json!({ "ok": true, "total_candidates": items.len(), "candidates": items, "items": items }),
        );
    });
    json!({ "ok": true })
}

/// Moves a file or directory to the Windows Recycle Bin using `SHFileOperationW`.
pub fn move_to_recycle_bin(path: &Path) -> bool {
    let mut wide: Vec<u16> = path.as_os_str().encode_wide().collect();
    wide.push(0);
    wide.push(0); // double-null terminated
    let mut op = SHFILEOPSTRUCTW {
        hwnd: std::ptr::null_mut(),
        wFunc: FO_DELETE,
        pFrom: wide.as_ptr(),
        pTo: std::ptr::null(),
        fFlags: (FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT) as u16,
        fAnyOperationsAborted: 0,
        hNameMappings: std::ptr::null_mut(),
        lpszProgressTitle: std::ptr::null(),
    };
    let res = unsafe { SHFileOperationW(&mut op) };
    res == 0 && op.fAnyOperationsAborted == 0
}

fn verify_prism_sha256(prism_exe: &Path, archive_path: &str) -> bool {
    let out = new_command_no_window(prism_exe)
        .args(["t", archive_path, "--sha256"])
        .output();
    matches!(out, Ok(ref o) if o.status.success())
}

fn dispose_original(path: &Path, recycle_originals: bool, permanent_delete: bool) -> bool {
    if permanent_delete {
        if path.is_dir() {
            fs::remove_dir_all(path).is_ok()
        } else {
            fs::remove_file(path).is_ok()
        }
    } else if recycle_originals {
        move_to_recycle_bin(path)
    } else {
        true
    }
}

struct RunningGuard(Arc<Mutex<TaskState>>);

impl Drop for RunningGuard {
    fn drop(&mut self) {
        if let Ok(mut st) = self.0.lock() {
            st.running = false;
            st.child_pid = None;
        }
    }
}

fn run_prism_tracked(task_state: &Arc<Mutex<TaskState>>, prism_exe: &Path, args: &[&str]) -> Option<bool> {
    if task_state
        .lock()
        .map(|st| st.cancel_flag.load(Ordering::SeqCst))
        .unwrap_or(false)
    {
        return None;
    }
    let mut child = new_command_no_window(prism_exe)
        .args(args)
        .stdout(std::process::Stdio::null())
        .stderr(std::process::Stdio::null())
        .spawn()
        .ok()?;
    if let Ok(mut st) = task_state.lock() {
        st.child_pid = Some(child.id());
    }
    let ok = child.wait().map(|s| s.success()).unwrap_or(false);
    if let Ok(mut st) = task_state.lock() {
        st.child_pid = None;
    }
    if task_state
        .lock()
        .map(|st| st.cancel_flag.load(Ordering::SeqCst))
        .unwrap_or(false)
    {
        return None;
    }
    Some(ok)
}

/// Executes selected Storage Analyzer recommendations in a background thread with
/// mandatory `prism t --sha256` verification and size-gain check before recycling originals.
pub fn execute_recommended_actions(
    task_state: Arc<Mutex<TaskState>>,
    emit: EventEmitter,
    args: Vec<Value>,
) -> Value {
    let items: Vec<Value> = args
        .first()
        .and_then(|v| v.as_array())
        .cloned()
        .unwrap_or_default();
    let level = args.get(1).and_then(|v| v.as_u64()).unwrap_or(5);
    let recycle_originals = args.get(2).and_then(|v| v.as_bool()).unwrap_or(true);
    let permanent_delete = args.get(3).and_then(|v| v.as_bool()).unwrap_or(false);
    let _image_mode = args.get(4).and_then(|v| v.as_str()).unwrap_or("native").to_string();
    let _video_mode = args.get(5).and_then(|v| v.as_str()).unwrap_or("off").to_string();

    if items.is_empty() {
        return json!({ "ok": false, "error": "No items selected" });
    }
    let Some(prism_exe) = find_prism_exe() else {
        return json!({ "ok": false, "error": "prism.exe not found" });
    };

    {
        let mut st = task_state.lock().unwrap();
        if st.running {
            return json!({ "ok": false, "error": "Another task is already running" });
        }
        st.running = true;
        st.cancel_flag.store(false, Ordering::SeqCst);
        st.child_pid = None;
    }

    std::thread::spawn(move || {
        let _guard = RunningGuard(task_state.clone());
        let t_all = std::time::Instant::now();
        let total = items.len();
        let lvl_str = level.to_string();
        let mut completed = 0usize;
        let mut failed = 0usize;
        let mut saved_bytes: u64 = 0;

        emit(
            "task_start",
            json!({ "task": "execute_recommended_actions", "total": total, "level": level }),
        );

        for (idx, item) in items.iter().enumerate() {
            if task_state
                .lock()
                .map(|st| st.cancel_flag.load(Ordering::SeqCst))
                .unwrap_or(false)
            {
                emit(
                    "task_done",
                    json!({
                        "ok": false,
                        "task": "execute_recommended_actions",
                        "cancelled": true,
                        "completed": completed,
                        "failed": failed,
                        "saved_bytes": saved_bytes,
                        "elapsed": t_all.elapsed().as_secs_f64()
                    }),
                );
                return;
            }

            let path_str = item
                .as_str()
                .or_else(|| item["path"].as_str())
                .unwrap_or("");
            if path_str.is_empty() {
                failed += 1;
                continue;
            }

            let src_path = Path::new(path_str);
            let orig_size = fs::metadata(src_path).map(|m| m.len()).unwrap_or(0);
            let out_archive = format!("{}.prism", path_str);

            let pct = ((idx * 100) / total.max(1)) as u64;
            emit(
                "task_progress",
                json!({
                    "task": "execute_recommended_actions",
                    "pct": pct,
                    "current": idx + 1,
                    "total": total,
                    "msg": format!("Processing {}", src_path.file_name().and_then(|s| s.to_str()).unwrap_or(path_str))
                }),
            );

            let comp_res = run_prism_tracked(&task_state, &prism_exe, &["c", path_str, &out_archive, "-l", &lvl_str]);
            let Some(comp_ok) = comp_res else {
                let _ = fs::remove_file(&out_archive);
                emit(
                    "task_done",
                    json!({
                        "ok": false,
                        "task": "execute_recommended_actions",
                        "cancelled": true,
                        "completed": completed,
                        "failed": failed,
                        "saved_bytes": saved_bytes,
                        "elapsed": t_all.elapsed().as_secs_f64()
                    }),
                );
                return;
            };

            let out_size = fs::metadata(&out_archive).map(|m| m.len()).unwrap_or(u64::MAX);
            let smaller = orig_size == 0 || out_size < orig_size;
            let verified = if comp_ok && smaller {
                match run_prism_tracked(&task_state, &prism_exe, &["t", &out_archive, "--sha256"]) {
                    Some(v) => v,
                    None => {
                        let _ = fs::remove_file(&out_archive);
                        emit(
                            "task_done",
                            json!({
                                "ok": false,
                                "task": "execute_recommended_actions",
                                "cancelled": true,
                                "completed": completed,
                                "failed": failed,
                                "saved_bytes": saved_bytes,
                                "elapsed": t_all.elapsed().as_secs_f64()
                            }),
                        );
                        return;
                    }
                }
            } else {
                false
            };

            if verified {
                if dispose_original(src_path, recycle_originals, permanent_delete) {
                    completed += 1;
                    saved_bytes += orig_size.saturating_sub(out_size);
                } else {
                    failed += 1;
                }
            } else {
                let _ = fs::remove_file(&out_archive);
                failed += 1;
            }
        }

        emit(
            "task_done",
            json!({
                "ok": failed == 0,
                "task": "execute_recommended_actions",
                "completed": completed,
                "failed": failed,
                "saved_bytes": saved_bytes,
                "elapsed": t_all.elapsed().as_secs_f64()
            }),
        );
    });

    json!({ "ok": true })
}

pub fn compress_cold_items(emit: EventEmitter, args: Vec<Value>) -> Value {
    let items: Vec<String> = args
        .first()
        .and_then(|v| v.as_array())
        .map(|a| {
            a.iter()
                .filter_map(|x| {
                    x.as_str()
                        .map(|s| s.to_string())
                        .or_else(|| x["path"].as_str().map(|s| s.to_string()))
                })
                .collect()
        })
        .unwrap_or_default();
    let level = args.get(1).and_then(|v| v.as_u64()).unwrap_or(5);
    let recycle_originals = args.get(2).and_then(|v| v.as_bool()).unwrap_or(true);
    let permanent_delete = args.get(3).and_then(|v| v.as_bool()).unwrap_or(false);
    let _image_mode = args.get(4).and_then(|v| v.as_str()).unwrap_or("off");
    let _video_mode = args.get(5).and_then(|v| v.as_str()).unwrap_or("off");

    if items.is_empty() {
        return json!({ "ok": false, "error": "No items selected", "results": [] });
    }
    let Some(prism_exe) = find_prism_exe() else {
        return json!({ "ok": false, "error": "prism.exe not found", "results": [] });
    };

    let t_all = std::time::Instant::now();
    let lvl_str = level.to_string();
    let mut results = Vec::new();
    for (idx, item) in items.iter().enumerate() {
        let out = format!("{}.prism", item);
        let src_path = Path::new(item);
        let orig_size = fs::metadata(src_path).map(|m| m.len()).unwrap_or(0);
        let status = new_command_no_window(&prism_exe)
            .args(["c", item, &out, "-l", &lvl_str])
            .output();
        let comp_ok = matches!(status, Ok(ref o) if o.status.success());
        let out_size = fs::metadata(&out).map(|m| m.len()).unwrap_or(u64::MAX);
        let ok = comp_ok && (orig_size == 0 || out_size < orig_size) && verify_prism_sha256(&prism_exe, &out);
        if ok {
            let _ = dispose_original(src_path, recycle_originals, permanent_delete);
        } else {
            let _ = fs::remove_file(&out);
        }
        emit(
            "log",
            json!({ "line": format!("[ColdCompress] {}/{} -> {} (ok={})", idx + 1, items.len(), out, ok) }),
        );
        results.push(json!({
            "ok": ok,
            "path": item,
            "archive": out
        }));
    }
    emit(
        "task_done",
        json!({ "ok": true, "task": "compress_cold_items", "elapsed": t_all.elapsed().as_secs_f64() }),
    );
    json!({ "ok": true, "results": results })
}

pub fn compress_cold_together(emit: EventEmitter, args: Vec<Value>) -> Value {
    let items: Vec<String> = args
        .first()
        .and_then(|v| v.as_array())
        .map(|a| {
            a.iter()
                .filter_map(|x| x.as_str().map(|s| s.to_string()))
                .collect()
        })
        .unwrap_or_default();
    let out_arg = args.get(1).and_then(|v| v.as_str()).unwrap_or("");
    let level = args.get(2).and_then(|v| v.as_u64()).unwrap_or(5);
    let recycle_originals = args.get(3).and_then(|v| v.as_bool()).unwrap_or(true);
    let permanent_delete = args.get(4).and_then(|v| v.as_bool()).unwrap_or(false);
    let _image_mode = args.get(5).and_then(|v| v.as_str()).unwrap_or("off");
    let _video_mode = args.get(6).and_then(|v| v.as_str()).unwrap_or("off");

    if items.is_empty() {
        return json!({ "ok": false, "error": "No items selected" });
    }
    let Some(prism_exe) = find_prism_exe() else {
        return json!({ "ok": false, "error": "prism.exe not found" });
    };

    let out_path = if out_arg.is_empty() {
        let parent = PathBuf::from(&items[0])
            .parent()
            .unwrap_or(Path::new("."))
            .to_path_buf();
        parent.join("cold_archive.prism").to_string_lossy().to_string()
    } else {
        out_arg.to_string()
    };

    let lvl_str = level.to_string();
    let mut cmd_args = vec!["c".to_string()];
    for item in &items {
        cmd_args.push(item.clone());
    }
    cmd_args.push(out_path.clone());
    cmd_args.push("-l".to_string());
    cmd_args.push(lvl_str);

    let t_all = std::time::Instant::now();
    let out = new_command_no_window(&prism_exe).args(&cmd_args).output();
    let comp_ok = matches!(out, Ok(ref o) if o.status.success());
    let ok = comp_ok && verify_prism_sha256(&prism_exe, &out_path);
    if ok {
        for item in &items {
            let _ = dispose_original(Path::new(item), recycle_originals, permanent_delete);
        }
    } else {
        let _ = fs::remove_file(&out_path);
    }
    emit(
        "task_done",
        json!({ "ok": ok, "task": "compress_cold_together", "elapsed": t_all.elapsed().as_secs_f64(),
            "error": if ok { "" } else { "Compression or verification failed" } }),
    );
    if ok {
        json!({ "ok": true, "archive": out_path })
    } else {
        json!({ "ok": false, "error": "Compression or verification failed" })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn test_hard_exclude_windows_os_dirs() {
        assert!(is_hard_excluded_path(Path::new("C:\\Windows\\System32\\kernel32.dll")).is_some());
        assert!(is_hard_excluded_path(Path::new("C:\\ProgramData\\Microsoft\\data.bin")).is_some());
        assert!(is_hard_excluded_path(Path::new("D:\\$Recycle.Bin\\S-1-5\\file.txt")).is_some());
        assert!(is_hard_excluded_path(Path::new("C:\\System Volume Information\\x")).is_some());
    }

    #[test]
    fn test_hard_exclude_system_files() {
        assert!(is_hard_excluded_path(Path::new("C:\\hiberfil.sys")).is_some());
        assert!(is_hard_excluded_path(Path::new("C:\\pagefile.sys")).is_some());
        assert!(is_hard_excluded_path(Path::new("C:\\swapfile.sys")).is_some());
    }

    #[test]
    fn test_hard_exclude_installed_software_and_runtimes() {
        assert!(is_hard_excluded_path(Path::new("C:\\Program Files\\App\\app.exe")).is_some());
        assert!(is_hard_excluded_path(Path::new("C:\\Program Files (x86)\\Tool\\t.dll")).is_some());
        assert!(is_hard_excluded_path(Path::new("C:\\Users\\dani\\AppData\\Local\\Programs\\VSCode\\code.exe")).is_some());
        assert!(is_hard_excluded_path(Path::new("C:\\Users\\dani\\.cargo\\bin\\cargo.exe")).is_some());
        assert!(is_hard_excluded_path(Path::new("C:\\Python314\\python.exe")).is_some());
    }

    #[test]
    fn test_hard_exclude_vcs_dbs_encrypted_prism() {
        assert!(is_hard_excluded_path(Path::new("C:\\code\\repo\\.git\\objects\\aa")).is_some());
        assert!(is_hard_excluded_path(Path::new("C:\\Users\\dani\\data.sqlite")).is_some());
        assert!(is_hard_excluded_path(Path::new("C:\\Users\\dani\\disk.vhdx")).is_some());
        assert!(is_hard_excluded_path(Path::new("C:\\Users\\dani\\vault.kdbx")).is_some());
        assert!(is_hard_excluded_path(Path::new("C:\\Users\\dani\\backup.prism")).is_some());
    }

    #[test]
    fn test_normal_user_file_not_hard_excluded() {
        assert!(is_hard_excluded_path(Path::new("C:\\Users\\dani\\Documents\\report.txt")).is_none());
        assert!(is_hard_excluded_path(Path::new("C:\\Users\\dani\\Pictures\\photo.jpg")).is_none());
    }

    #[test]
    fn test_detect_game_root_names() {
        assert_eq!(
            detect_game_or_app_dir(Path::new("D:\\Steam\\steamapps\\common\\MyGame")),
            Some(GameAppKind::GameRoot)
        );
        assert_eq!(
            detect_game_or_app_dir(Path::new("C:\\Epic Games\\Fortnite")),
            Some(GameAppKind::GameRoot)
        );
        assert_eq!(
            detect_game_or_app_dir(Path::new("D:\\GOG Games\\Witcher3")),
            Some(GameAppKind::GameRoot)
        );
    }

    #[test]
    fn test_detect_game_subtree_structural_heuristic() {
        let tmp = std::env::temp_dir().join("prism_test_game_subtree");
        let _ = fs::remove_dir_all(&tmp);
        fs::create_dir_all(&tmp).unwrap();
        fs::write(tmp.join("game.exe"), b"MZ").unwrap();
        fs::write(tmp.join("data.pak"), b"PAK").unwrap();

        assert_eq!(detect_game_or_app_dir(&tmp), Some(GameAppKind::GameSubtree));
        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_strict_game_rule_blocks_individual_files() {
        let cls = classify_candidate_file(
            Path::new("D:\\MyGame\\textures\\hero.png"),
            "png",
            true,
            true,
            true,
            "native",
            "off",
        );
        assert!(cls.is_none());
    }

    #[test]
    fn test_classify_personal_media_safe_native() {
        let cls = classify_candidate_file(
            Path::new("C:\\Users\\dani\\Pictures\\vacation.jpg"),
            "jpg",
            false,
            true,
            true,
            "native",
            "off",
        )
        .unwrap();
        assert_eq!(cls.action_type, "media_native");
        assert_eq!(cls.safety_tier, "safe");
        assert_eq!(cls.category, "image");
    }

    #[test]
    fn test_classify_archive_repack_safe() {
        let cls = classify_candidate_file(
            Path::new("C:\\Users\\dani\\Downloads\\old_logs.zip"),
            "zip",
            false,
            true,
            true,
            "native",
            "off",
        )
        .unwrap();
        assert_eq!(cls.action_type, "repack_prism");
        assert_eq!(cls.safety_tier, "safe");
        assert_eq!(cls.category, "archive");
    }

    #[test]
    fn test_classify_video_review_tier() {
        let off = classify_candidate_file(
            Path::new("C:\\Users\\dani\\Videos\\clip.mp4"),
            "mp4",
            false,
            true,
            true,
            "native",
            "off",
        );
        assert!(off.is_none());

        let on = classify_candidate_file(
            Path::new("C:\\Users\\dani\\Videos\\clip.mp4"),
            "mp4",
            false,
            true,
            true,
            "native",
            "lossy",
        )
        .unwrap();
        assert_eq!(on.safety_tier, "review");
        assert_eq!(on.category, "video");
    }

    #[test]
    fn test_entropy_and_savings_estimator_low_entropy_text() {
        let sample = vec![b'A'; 4096];
        let entropy = compute_shannon_entropy(&sample);
        assert!(entropy < 0.1);
        let (saved, pct) = estimate_savings_from_sample(&sample, 1_000_000, "txt");
        assert!(pct >= 45.0);
        assert!(saved >= 450_000);
    }

    #[test]
    fn test_savings_estimator_skips_incompressible_7z() {
        let sample: Vec<u8> = (0..=255).cycle().take(4096).collect();
        let (_saved, pct) = estimate_savings_from_sample(&sample, 1_000_000, "7z");
        assert!(pct < MIN_SAVINGS_PCT);
    }

    #[test]
    fn test_savings_estimator_repack_zip() {
        let sample: Vec<u8> = (0..=255).cycle().take(4096).collect();
        let (saved, pct) = estimate_savings_from_sample(&sample, 1_000_000, "zip");
        assert!(pct >= MIN_SAVINGS_PCT);
        assert!(saved > 0);
    }

    #[test]
    fn test_include_flags_respected() {
        assert!(classify_candidate_file(
            Path::new("C:\\Users\\dani\\Downloads\\a.zip"),
            "zip",
            false,
            false,
            true,
            "native",
            "off"
        )
        .is_none());
        assert!(classify_candidate_file(
            Path::new("C:\\Users\\dani\\Pictures\\a.png"),
            "png",
            false,
            true,
            false,
            "native",
            "off"
        )
        .is_none());
    }
}
