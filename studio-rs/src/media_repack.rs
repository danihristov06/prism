use crate::prism_cli::{
    is_task_cancelled, run_command_tracked, try_begin_task, EventEmitter, TaskState, TrackedStatus,
};
use base64::Engine as _;
use serde_json::{json, Value};
use std::collections::HashSet;
use std::fs;
use std::io::{BufReader, Read, Seek, SeekFrom};
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::{
    atomic::{AtomicU64, AtomicUsize, Ordering},
    Arc, Mutex, OnceLock,
};
use std::time::{Duration, Instant};
use walkdir::WalkDir;

const CREATE_NO_WINDOW: u32 = 0x0800_0000;
const MANIFEST_NAME: &str = "__prism_media_manifest__.json";
const HYBRID_MIN_BYTES: u64 = 128 * 1024;
const MAX_SPACE_MIN_BYTES: u64 = 16 * 1024;

static CAP_CACHE: OnceLock<Mutex<Option<Value>>> = OnceLock::new();
static HW_VIDEO_CACHE: OnceLock<HwVideoEncoders> = OnceLock::new();

#[derive(Debug, Clone, Default)]
struct HwVideoEncoders {
    hevc: Option<String>,
    h264: Option<String>,
    av1: Option<String>,
}

fn cap_cache() -> &'static Mutex<Option<Value>> {
    CAP_CACHE.get_or_init(|| Mutex::new(None))
}

/// Returns bounded worker count for parallel image/audio re-encoding:
/// `min(4, max(1, cpus / 2))` so the UI stays responsive and memory bounded.
pub fn media_worker_count() -> usize {
    let cpus = std::thread::available_parallelism()
        .map(|n| n.get())
        .unwrap_or(2);
    (cpus / 2).max(1).min(4)
}

fn detect_hw_video_encoders(ffmpeg: &str) -> &'static HwVideoEncoders {
    HW_VIDEO_CACHE.get_or_init(|| {
        let mut res = HwVideoEncoders::default();
        if ffmpeg.is_empty() {
            return res;
        }
        for enc in ["av1_nvenc", "av1_amf", "av1_qsv"] {
            if probe_ffmpeg_encoder(ffmpeg, enc) {
                res.av1 = Some(enc.to_string());
                break;
            }
        }
        for enc in ["hevc_nvenc", "hevc_amf", "hevc_qsv"] {
            if probe_ffmpeg_encoder(ffmpeg, enc) {
                res.hevc = Some(enc.to_string());
                break;
            }
        }
        for enc in ["h264_nvenc", "h264_amf", "h264_qsv"] {
            if probe_ffmpeg_encoder(ffmpeg, enc) {
                res.h264 = Some(enc.to_string());
                break;
            }
        }
        res
    })
}

fn preferred_video_encoder_args(enc: &str) -> Vec<&'static str> {
    if enc.ends_with("_nvenc") {
        vec!["-c:v", "-preset", "p4", "-cq", "24"]
    } else if enc.ends_with("_amf") {
        vec!["-c:v", "-quality", "speed"]
    } else if enc.ends_with("_qsv") {
        vec!["-c:v", "-preset", "faster", "-global_quality", "24"]
    } else if enc == "libx265" {
        vec!["-c:v", "-preset", "faster", "-crf", "24"]
    } else if enc == "libx264" {
        vec!["-c:v", "-preset", "faster", "-crf", "22"]
    } else {
        vec!["-c:v"]
    }
}

/// Runs ffmpeg video encode preferring hardware acceleration, silently falling
/// back to `libx265` / `libx264` (`-preset faster`) if the hardware encoder fails.
fn encode_video_with_hw_fallback(
    ffmpeg: &str,
    src: &Path,
    dst: &Path,
    requested_enc: &str,
    task_state: Option<&Arc<Mutex<TaskState>>>,
) -> (Option<bool>, String) {
    let hw = detect_hw_video_encoders(ffmpeg);
    let mut chain: Vec<String> = Vec::new();
    if !requested_enc.is_empty() && requested_enc != "auto" {
        chain.push(requested_enc.to_string());
    }
    if let Some(ref e) = hw.hevc {
        if !chain.contains(e) {
            chain.push(e.clone());
        }
    }
    if let Some(ref e) = hw.h264 {
        if !chain.contains(e) {
            chain.push(e.clone());
        }
    }
    for sw in ["libx265", "libx264"] {
        if !chain.iter().any(|c| c == sw) {
            chain.push(sw.to_string());
        }
    }

    let src_s = src.to_string_lossy().to_string();
    let dst_s = dst.to_string_lossy().to_string();
    let mut last_enc = chain.first().cloned().unwrap_or_else(|| "libx265".to_string());

    for enc in chain {
        if task_state.map_or(false, is_task_cancelled) {
            return (None, enc);
        }
        last_enc = enc.clone();
        let mut args: Vec<&str> = vec!["-y", "-hide_banner", "-loglevel", "error", "-i", &src_s];
        let spec = preferred_video_encoder_args(&enc);
        args.push("-c:v");
        args.push(&enc);
        for extra in spec.iter().skip(1) {
            args.push(extra);
        }
        args.extend_from_slice(&["-c:a", "copy", "-map_metadata", "0", &dst_s]);
        match run_cmd_quiet_tracked(task_state, ffmpeg, &args) {
            None => return (None, enc),
            Some(true) if dst.is_file() => return (Some(true), enc),
            Some(_) => {
                let _ = fs::remove_file(dst);
            }
        }
    }
    (Some(false), last_enc)
}

fn root_dir() -> PathBuf {
    std::env::current_exe()
        .ok()
        .and_then(|p| p.parent().map(|d| d.to_path_buf()))
        .unwrap_or_else(|| PathBuf::from("."))
}

fn native_opt_dir() -> PathBuf {
    root_dir().join("deps").join("native_opt")
}

fn extra_tool_dirs() -> Vec<PathBuf> {
    let r = root_dir();
    vec![
        native_opt_dir(),
        r.join("tools"),
        r.join("deps").join("libjxl"),
        r.clone(),
    ]
}

fn find_tool(name: &str) -> String {
    let exe_name = if name.ends_with(".exe") {
        name.to_string()
    } else {
        format!("{name}.exe")
    };
    if let Ok(path_var) = std::env::var("PATH") {
        for dir in std::env::split_paths(&path_var) {
            let cand = dir.join(&exe_name);
            if cand.is_file() {
                return cand.to_string_lossy().to_string();
            }
        }
    }
    for d in extra_tool_dirs() {
        let cand = d.join(&exe_name);
        if cand.is_file() {
            return cand.to_string_lossy().to_string();
        }
    }
    String::new()
}

pub(crate) fn find_7z_exe() -> String {
    for cand in ["7z", "7za"] {
        let hit = find_tool(cand);
        if !hit.is_empty() {
            return hit;
        }
    }
    let mut cands = vec![
        r"C:\Program Files\7-Zip\7z.exe".to_string(),
        r"C:\Program Files (x86)\7-Zip\7z.exe".to_string(),
    ];
    if let Ok(local) = std::env::var("LOCALAPPDATA") {
        cands.push(format!(r"{local}\Microsoft\WindowsApps\7z.EXE"));
    }
    for p in cands {
        if Path::new(&p).is_file() {
            return p;
        }
    }
    String::new()
}

fn probe_ffmpeg_encoder(ffmpeg: &str, encoder: &str) -> bool {
    if ffmpeg.is_empty() || encoder.is_empty() {
        return false;
    }
    Command::new(ffmpeg)
        .args([
            "-hide_banner",
            "-loglevel",
            "error",
            "-f",
            "lavfi",
            "-i",
            "color=c=black:s=256x256:d=0.1",
            "-pix_fmt",
            "yuv420p",
            "-frames:v",
            "2",
            "-c:v",
            encoder,
            "-f",
            "null",
            "-",
        ])
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .creation_flags(CREATE_NO_WINDOW)
        .status()
        .map(|s| s.success())
        .unwrap_or(false)
}

pub fn detect_media_capabilities() -> Value {
    detect_media_capabilities_force(false)
}

pub fn detect_media_capabilities_force(force: bool) -> Value {
    let lock = cap_cache();
    if !force {
        if let Ok(guard) = lock.lock() {
            if let Some(v) = guard.as_ref() {
                return v.clone();
            }
        }
    }

    let ffmpeg = find_tool("ffmpeg");
    let mut ffprobe = find_tool("ffprobe");
    if ffprobe.is_empty() && !ffmpeg.is_empty() {
        if let Some(parent) = Path::new(&ffmpeg).parent() {
            let cand = parent.join("ffprobe.exe");
            if cand.is_file() {
                ffprobe = cand.to_string_lossy().to_string();
            }
        }
    }
    let cjxl = find_tool("cjxl");
    let djxl = find_tool("djxl");
    let ect = find_tool("ect");
    let cwebp = find_tool("cwebp");
    let avifenc = find_tool("avifenc");
    let sz_exe = find_7z_exe();

    let mut best_enc = String::new();
    let mut best_codec = String::new();
    let mut hw_accel = false;
    if !ffmpeg.is_empty() {
        let candidates = [
            ("av1_nvenc", "av1", true),
            ("av1_qsv", "av1", true),
            ("av1_amf", "av1", true),
            ("hevc_nvenc", "hevc", true),
            ("hevc_qsv", "hevc", true),
            ("hevc_amf", "hevc", true),
            ("libx265", "hevc", false),
            ("libaom-av1", "av1", false),
        ];
        for (enc, codec, is_hw) in candidates {
            if probe_ffmpeg_encoder(&ffmpeg, enc) {
                best_enc = enc.to_string();
                best_codec = codec.to_string();
                hw_accel = is_hw;
                break;
            }
        }
    }

    let webp_ok = !cwebp.is_empty() || (!ffmpeg.is_empty() && probe_ffmpeg_encoder(&ffmpeg, "libwebp"));
    let mut lossless_vid_enc = String::new();
    if !ffmpeg.is_empty() {
        for lenc in ["libx265", "libx264", "ffv1"] {
            if probe_ffmpeg_encoder(&ffmpeg, lenc) {
                lossless_vid_enc = lenc.to_string();
                break;
            }
        }
    }

    let managed_ect = native_opt_dir().join("ect.exe").is_file();
    let caps = json!({
        "ffmpeg": ffmpeg,
        "ffprobe": ffprobe,
        "cjxl": cjxl,
        "djxl": djxl,
        "ect": ect,
        "cwebp": cwebp,
        "avifenc": avifenc,
        "7z": sz_exe,
        "pillow_available": false,
        "native_available": !ect.is_empty(),
        "lossless_video_encoder": lossless_vid_enc,
        "native_tools": {
            "ect": {
                "installed": !ect.is_empty(),
                "managed": managed_ect,
                "path": ect,
            }
        },
        "jxl_available": !cjxl.is_empty() && !djxl.is_empty(),
        "webp_available": webp_ok,
        "best_video_encoder": best_enc,
        "best_video_codec": best_codec,
        "hw_accel": hw_accel,
    });

    if let Ok(mut guard) = lock.lock() {
        *guard = Some(caps.clone());
    }
    caps
}

fn detect_image_kind(path: &Path) -> &'static str {
    let ext = path
        .extension()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_lowercase();
    if ext == "jpg" || ext == "jpeg" {
        return "jpg";
    }
    if ext == "png" {
        return "png";
    }
    if ext.is_empty() {
        if let Ok(mut f) = fs::File::open(path) {
            let mut hdr = [0u8; 4];
            if f.read(&mut hdr).unwrap_or(0) >= 4 {
                if hdr[0..3] == [0xff, 0xd8, 0xff] {
                    return "jpg";
                }
                if hdr == *b"\x89PNG" {
                    return "png";
                }
            }
        }
    }
    ""
}

fn is_video_ext(ext: &str) -> bool {
    matches!(ext, "mp4" | "mov" | "mkv" | "avi" | "m4v" | "webm")
}

fn is_audio_ext(ext: &str) -> bool {
    matches!(
        ext,
        "wav" | "aiff" | "aif" | "flac" | "mp3" | "m4a" | "ogg" | "opus" | "aac"
    )
}

fn is_already_optimal_media_header(path: &Path) -> bool {
    let Ok(mut f) = fs::File::open(path) else {
        return false;
    };
    let mut hdr = [0u8; 36];
    let n = f.read(&mut hdr).unwrap_or(0);
    if n < 12 {
        return false;
    }
    // WebP: RIFF....WEBP
    if &hdr[0..4] == b"RIFF" && &hdr[8..12] == b"WEBP" {
        return true;
    }
    // AVIF: ....ftypavif / ftypavis
    if &hdr[4..8] == b"ftyp" && (&hdr[8..12] == b"avif" || &hdr[8..12] == b"avis") {
        return true;
    }
    // Opus inside Ogg container
    if n >= 36 && &hdr[0..4] == b"OggS" && hdr[28..n].windows(8).any(|w| w == b"OpusHead") {
        return true;
    }
    false
}

/// Smart App-Safe Hybrid filter shared by `vault.rs` and `media_repack.rs`.
/// Returns `true` only for large (`>= 128 KiB`) standalone non-UI media files,
/// keeping small assets, icons (`.ico`, `icon*`, `favicon*`), and app-critical
/// texture/vector formats native lossless so apps and games keep working cleanly.
pub fn is_hybrid_safe_to_reencode(path: &Path, size: u64) -> bool {
    if size < HYBRID_MIN_BYTES {
        return false;
    }
    let ext = path
        .extension()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    if matches!(
        ext.as_str(),
        "ico" | "icns"
            | "cur"
            | "ani"
            | "svg"
            | "svgz"
            | "bmp"
            | "tga"
            | "dds"
            | "ktx"
            | "ktx2"
            | "astc"
            | "pvr"
            | "hdr"
            | "exr"
            | "psd"
            | "xcf"
            | "webp"
            | "avif"
            | "opus"
            | "jxl"
    ) {
        return false;
    }
    if !(is_image_ext(&ext) || is_video_ext(&ext) || is_audio_ext(&ext)) {
        return false;
    }
    let fname = path
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    if fname.starts_with("icon")
        || fname.starts_with("favicon")
        || fname.starts_with("apple-touch-icon")
        || fname.starts_with("splash")
        || fname.starts_with("cursor")
        || fname.starts_with("tray")
        || fname.contains("_icon")
        || fname.contains("-icon")
        || fname.contains(".icon")
    {
        return false;
    }
    for comp in path.components() {
        let seg = comp.as_os_str().to_string_lossy().to_ascii_lowercase();
        if matches!(
            seg.as_str(),
            "icons" | "favicons" | "cursors" | "emojis" | "glyphs" | "tray"
        ) {
            return false;
        }
    }
    if is_already_optimal_media_header(path) {
        return false;
    }
    true
}

/// Fast (< 0.1 ms) pre-skip check executed BEFORE spawning external encoders.
fn should_fast_skip_media(path: &Path, ext: &str, size: u64, img_mode: &str, aud_mode: &str) -> bool {
    if size == 0 {
        return true;
    }
    if matches!(ext, "webp" | "avif" | "opus" | "jxl") {
        return true;
    }
    if img_mode == "hybrid" {
        return !is_hybrid_safe_to_reencode(path, size);
    }
    if (is_image_ext(ext) && img_mode != "off") || (is_audio_ext(ext) && aud_mode != "off") {
        if size < MAX_SPACE_MIN_BYTES {
            return true;
        }
    }
    is_already_optimal_media_header(path)
}

pub fn scan_media_in_sources(args: Vec<Value>) -> Value {
    let sources: Vec<String> = args
        .first()
        .and_then(|v| v.as_array())
        .map(|a| {
            a.iter()
                .filter_map(|x| x.as_str().map(|s| s.to_string()))
                .collect()
        })
        .unwrap_or_default();

    let mut jpg_count: u64 = 0;
    let mut jpg_bytes: u64 = 0;
    let mut png_count: u64 = 0;
    let mut png_bytes: u64 = 0;
    let mut video_count: u64 = 0;
    let mut video_bytes: u64 = 0;
    let mut audio_count: u64 = 0;
    let mut audio_bytes: u64 = 0;
    let mut items = Vec::new();

    for src in sources {
        let p = Path::new(&src);
        if p.is_file() {
            tally_media_file(
                p,
                &mut jpg_count,
                &mut jpg_bytes,
                &mut png_count,
                &mut png_bytes,
                &mut video_count,
                &mut video_bytes,
                &mut audio_count,
                &mut audio_bytes,
                &mut items,
            );
        } else if p.is_dir() {
            for e in WalkDir::new(p).into_iter().flatten() {
                if e.file_type().is_file() {
                    tally_media_file(
                        e.path(),
                        &mut jpg_count,
                        &mut jpg_bytes,
                        &mut png_count,
                        &mut png_bytes,
                        &mut video_count,
                        &mut video_bytes,
                        &mut audio_count,
                        &mut audio_bytes,
                        &mut items,
                    );
                }
            }
        }
    }

    let total_bytes = jpg_bytes + png_bytes + video_bytes + audio_bytes;
    json!({
        "ok": true,
        "has_images": (jpg_count + png_count) > 0,
        "has_videos": video_count > 0,
        "has_audio": audio_count > 0,
        "jpg_count": jpg_count,
        "jpg_bytes": jpg_bytes,
        "png_count": png_count,
        "png_bytes": png_bytes,
        "video_count": video_count,
        "video_bytes": video_bytes,
        "audio_count": audio_count,
        "audio_bytes": audio_bytes,
        "total_bytes": total_bytes,
        "items": items
    })
}

#[allow(clippy::too_many_arguments)]
fn tally_media_file(
    path: &Path,
    jpg_count: &mut u64,
    jpg_bytes: &mut u64,
    png_count: &mut u64,
    png_bytes: &mut u64,
    video_count: &mut u64,
    video_bytes: &mut u64,
    audio_count: &mut u64,
    audio_bytes: &mut u64,
    items: &mut Vec<Value>,
) {
    let sz = fs::metadata(path).map(|m| m.len()).unwrap_or(0);
    let ext = path
        .extension()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_lowercase();
    let img_k = detect_image_kind(path);
    if img_k == "jpg" {
        *jpg_count += 1;
        *jpg_bytes += sz;
        items.push(json!({ "path": path.to_string_lossy(), "ext": ext, "kind": "image", "size": sz }));
    } else if img_k == "png" {
        *png_count += 1;
        *png_bytes += sz;
        items.push(json!({ "path": path.to_string_lossy(), "ext": ext, "kind": "image", "size": sz }));
    } else if is_video_ext(&ext) {
        *video_count += 1;
        *video_bytes += sz;
        items.push(json!({ "path": path.to_string_lossy(), "ext": ext, "kind": "video", "size": sz }));
    } else if is_audio_ext(&ext) {
        *audio_count += 1;
        *audio_bytes += sz;
        items.push(json!({ "path": path.to_string_lossy(), "ext": ext, "kind": "audio", "size": sz }));
    }
}

fn run_cmd_quiet(exe: &str, args: &[&str]) -> bool {
    Command::new(exe)
        .args(args)
        .stdout(Stdio::null())
        .stderr(Stdio::null())
        .creation_flags(CREATE_NO_WINDOW)
        .status()
        .map(|s| s.success())
        .unwrap_or(false)
}

/// Runs a quiet subprocess tracked by `TaskState` when provided.
/// Returns `None` if cancelled, `Some(true)` on exit 0, `Some(false)` on failure.
fn run_cmd_quiet_tracked(
    task_state: Option<&Arc<Mutex<TaskState>>>,
    exe: &str,
    args: &[&str],
) -> Option<bool> {
    if let Some(ts) = task_state {
        let mut cmd = Command::new(exe);
        cmd.args(args).creation_flags(CREATE_NO_WINDOW);
        match run_command_tracked(ts, cmd) {
            TrackedStatus::Cancelled => None,
            TrackedStatus::Exited(0) => Some(true),
            TrackedStatus::Exited(_) | TrackedStatus::SpawnError(_) => Some(false),
        }
    } else {
        Some(run_cmd_quiet(exe, args))
    }
}

pub fn prepare_media_stage(
    sources: &[String],
    img_mode: &str,
    vid_mode: &str,
    aud_mode: &str,
    emit: &EventEmitter,
) -> Option<(PathBuf, Vec<String>)> {
    if img_mode == "off" && vid_mode == "off" && aud_mode == "off" {
        return None;
    }

    let caps = detect_media_capabilities();
    let ffmpeg = caps["ffmpeg"].as_str().unwrap_or("").to_string();
    let cjxl = caps["cjxl"].as_str().unwrap_or("").to_string();
    let ect = caps["ect"].as_str().unwrap_or("").to_string();
    let cwebp = caps["cwebp"].as_str().unwrap_or("").to_string();
    let best_enc = caps["best_video_encoder"].as_str().unwrap_or("libx265").to_string();

    let mut files_to_stage: Vec<(PathBuf, String)> = Vec::new();
    let multi = sources.len() > 1;
    for s in sources {
        let sp = Path::new(s);
        let base_name = sp
            .file_name()
            .and_then(|n| n.to_str())
            .unwrap_or("file")
            .to_string();
        if sp.is_file() {
            files_to_stage.push((sp.to_path_buf(), base_name));
        } else if sp.is_dir() {
            let root_prefix = if multi { base_name } else { String::new() };
            for e in WalkDir::new(sp).into_iter().flatten() {
                if e.file_type().is_file() {
                    let rel = e.path().strip_prefix(sp).unwrap_or(e.path());
                    let rel_str = if root_prefix.is_empty() {
                        rel.to_string_lossy().replace('\\', "/")
                    } else {
                        format!("{}/{}", root_prefix, rel.to_string_lossy().replace('\\', "/"))
                    };
                    files_to_stage.push((e.path().to_path_buf(), rel_str));
                }
            }
        }
    }

    let mut has_media = false;
    for (sp, _) in &files_to_stage {
        let ext = sp.extension().and_then(|s| s.to_str()).unwrap_or("").to_lowercase();
        if (img_mode != "off" && !detect_image_kind(sp).is_empty())
            || (vid_mode != "off" && is_video_ext(&ext))
            || (aud_mode != "off" && is_audio_ext(&ext))
        {
            has_media = true;
            break;
        }
    }
    if !has_media {
        return None;
    }

    let stage_dir = std::env::temp_dir().join(format!("prism_media_stage_{}", std::process::id()));
    let _ = fs::remove_dir_all(&stage_dir);
    if fs::create_dir_all(&stage_dir).is_err() {
        return None;
    }

    emit("log", json!({ "line": format!("Optimizing media (images={}, videos={}, audio={})...", img_mode, vid_mode, aud_mode) }));
    emit("task_progress", json!({ "task": "compress", "pct": 5, "phase": "Media", "msg": "Staging and optimizing media...", "processed_bytes": 0, "orig_bytes": 0, "out_bytes": 0, "speed_bps": 0, "avg_speed_bps": 0, "eta_sec": 0 }));

    let manifest_entries: Arc<Mutex<Vec<Value>>> = Arc::new(Mutex::new(Vec::new()));
    let mut vid_jobs: Vec<(PathBuf, String)> = Vec::new();
    let mut media_jobs: Vec<(PathBuf, String)> = Vec::new();

    for (sp, rp) in &files_to_stage {
        let dst = stage_dir.join(rp.replace('/', "\\"));
        if let Some(parent) = dst.parent() {
            let _ = fs::create_dir_all(parent);
        }
        let ext = sp.extension().and_then(|s| s.to_str()).unwrap_or("").to_lowercase();
        let img_k = detect_image_kind(sp);
        let orig_sz = fs::metadata(sp).map(|m| m.len()).unwrap_or(0);

        if img_mode != "off" && !img_k.is_empty() {
            if should_fast_skip_media(sp, &ext, orig_sz, img_mode, aud_mode) {
                if fs::hard_link(sp, &dst).is_err() {
                    let _ = fs::copy(sp, &dst);
                }
            } else {
                media_jobs.push((sp.clone(), rp.clone()));
            }
        } else if vid_mode != "off" && is_video_ext(&ext) && !ffmpeg.is_empty() {
            if img_mode == "hybrid" && !is_hybrid_safe_to_reencode(sp, orig_sz) {
                if fs::hard_link(sp, &dst).is_err() {
                    let _ = fs::copy(sp, &dst);
                }
            } else {
                vid_jobs.push((sp.clone(), rp.clone()));
            }
        } else if aud_mode != "off" && is_audio_ext(&ext) && !ffmpeg.is_empty() && ext != "flac" {
            if should_fast_skip_media(sp, &ext, orig_sz, img_mode, aud_mode) {
                if fs::hard_link(sp, &dst).is_err() {
                    let _ = fs::copy(sp, &dst);
                }
            } else {
                media_jobs.push((sp.clone(), rp.clone()));
            }
        } else {
            if fs::hard_link(sp, &dst).is_err() {
                let _ = fs::copy(sp, &dst);
            }
        }
    }

    // Parallel multi-core image & audio staging across bounded worker pool
    if !media_jobs.is_empty() {
        let workers = media_worker_count().min(media_jobs.len());
        let jobs_arc = Arc::new(media_jobs);
        let next_idx = Arc::new(AtomicUsize::new(0));
        let last_emit = Arc::new(Mutex::new(Instant::now()));
        let total_m = jobs_arc.len();
        let mut handles = Vec::new();
        for _ in 0..workers {
            let jobs_c = Arc::clone(&jobs_arc);
            let idx_c = Arc::clone(&next_idx);
            let stage_c = stage_dir.clone();
            let ffmpeg_c = ffmpeg.clone();
            let cjxl_c = cjxl.clone();
            let ect_c = ect.clone();
            let cwebp_c = cwebp.clone();
            let img_m = img_mode.to_string();
            let aud_m = aud_mode.to_string();
            let man_c = Arc::clone(&manifest_entries);
            let emit_c = emit.clone();
            let last_c = Arc::clone(&last_emit);
            handles.push(std::thread::spawn(move || loop {
                let i = idx_c.fetch_add(1, Ordering::Relaxed);
                if i >= total_m {
                    break;
                }
                let (sp, rp) = &jobs_c[i];
                let dst = stage_c.join(rp.replace('/', "\\"));
                let ext = sp.extension().and_then(|s| s.to_str()).unwrap_or("").to_lowercase();
                let img_k = detect_image_kind(sp);
                let orig_sz = fs::metadata(sp).map(|m| m.len()).unwrap_or(0);

                if img_m != "off" && !img_k.is_empty() {
                    let mut converted = false;
                    let mut new_rel = rp.clone();
                    let mut codec = "native";

                    if (img_m == "jxl" || img_m == "hybrid") && !cjxl_c.is_empty() {
                        let jxl_dst = dst.with_extension("jxl");
                        if run_cmd_quiet(&cjxl_c, &[&sp.to_string_lossy(), &jxl_dst.to_string_lossy(), "-d", "0", "-e", "7"])
                            && jxl_dst.is_file()
                        {
                            let new_sz = fs::metadata(&jxl_dst).map(|m| m.len()).unwrap_or(orig_sz);
                            if new_sz < orig_sz {
                                new_rel = Path::new(rp).with_extension("jxl").to_string_lossy().replace('\\', "/");
                                codec = "jxl";
                                converted = true;
                            } else {
                                let _ = fs::remove_file(&jxl_dst);
                            }
                        }
                    }
                    if !converted && (img_m == "webp" || img_m == "hybrid") && (!cwebp_c.is_empty() || !ffmpeg_c.is_empty()) {
                        let webp_dst = dst.with_extension("webp");
                        let ok = if !cwebp_c.is_empty() {
                            run_cmd_quiet(
                                &cwebp_c,
                                &["-lossless", "-m", "4", "-q", "75", "-mt", &sp.to_string_lossy(), "-o", &webp_dst.to_string_lossy()],
                            )
                        } else {
                            run_cmd_quiet(
                                &ffmpeg_c,
                                &["-y", "-hide_banner", "-loglevel", "error", "-i", &sp.to_string_lossy(), "-c:v", "libwebp", "-lossless", "1", "-compression_level", "4", "-q:v", "75", &webp_dst.to_string_lossy()],
                            )
                        };
                        if ok && webp_dst.is_file() {
                            let new_sz = fs::metadata(&webp_dst).map(|m| m.len()).unwrap_or(orig_sz);
                            if new_sz < orig_sz {
                                new_rel = Path::new(rp).with_extension("webp").to_string_lossy().replace('\\', "/");
                                codec = "webp";
                                converted = true;
                            } else {
                                let _ = fs::remove_file(&webp_dst);
                            }
                        }
                    } else if !converted && !ect_c.is_empty() {
                        let _ = fs::copy(sp, &dst);
                        let _ = run_cmd_quiet(&ect_c, &["-9", "--strict", &dst.to_string_lossy()]);
                        converted = true;
                    }

                    if !converted {
                        if fs::hard_link(sp, &dst).is_err() {
                            let _ = fs::copy(sp, &dst);
                        }
                    } else if let Ok(mut m) = man_c.lock() {
                        m.push(json!({
                            "kind": "image",
                            "codec": codec,
                            "orig_rel": rp,
                            "new_rel": new_rel,
                            "orig_ext": ext,
                            "orig_kind": img_k,
                        }));
                    }
                } else if aud_m != "off" && is_audio_ext(&ext) && !ffmpeg_c.is_empty() && ext != "flac" {
                    let flac_dst = dst.with_extension("flac");
                    if run_cmd_quiet(&ffmpeg_c, &["-y", "-hide_banner", "-loglevel", "error", "-i", &sp.to_string_lossy(), &flac_dst.to_string_lossy()])
                        && flac_dst.is_file()
                    {
                        let new_sz = fs::metadata(&flac_dst).map(|m| m.len()).unwrap_or(orig_sz);
                        if new_sz < orig_sz {
                            let new_rel = Path::new(rp).with_extension("flac").to_string_lossy().replace('\\', "/");
                            if let Ok(mut m) = man_c.lock() {
                                m.push(json!({
                                    "kind": "audio",
                                    "codec": "flac",
                                    "orig_rel": rp,
                                    "new_rel": new_rel,
                                }));
                            }
                        } else {
                            let _ = fs::remove_file(&flac_dst);
                            if fs::hard_link(sp, &dst).is_err() {
                                let _ = fs::copy(sp, &dst);
                            }
                        }
                    } else if fs::hard_link(sp, &dst).is_err() {
                        let _ = fs::copy(sp, &dst);
                    }
                }

                if let Ok(mut last) = last_c.try_lock() {
                    if last.elapsed() >= Duration::from_millis(80) || i + 1 == total_m {
                        *last = Instant::now();
                        let pct = 5 + (((i + 1) * 45) / total_m.max(1)) as u64;
                        emit_c(
                            "task_progress",
                            json!({ "task": "compress", "pct": pct, "phase": "Media", "msg": format!("Optimizing media {}/{}...", i + 1, total_m), "processed_bytes": 0, "orig_bytes": 0, "out_bytes": 0, "speed_bps": 0, "avg_speed_bps": 0, "eta_sec": 0 }),
                        );
                    }
                }
            }));
        }
        for h in handles {
            let _ = h.join();
        }
    }

    // Video transcode: cap AMD _amf workers to 1, otherwise up to 2; hw accel with silent fallback
    if !vid_jobs.is_empty() {
        let vid_workers = if best_enc.ends_with("_amf") { 1 } else { 2 };
        let jobs_arc = Arc::new(Mutex::new(vid_jobs));
        let mut handles = Vec::new();
        for _ in 0..vid_workers {
            let jobs_c = Arc::clone(&jobs_arc);
            let stage_c = stage_dir.clone();
            let ffmpeg_c = ffmpeg.clone();
            let enc_c = best_enc.clone();
            let man_c = Arc::clone(&manifest_entries);
            handles.push(std::thread::spawn(move || loop {
                let job = {
                    let mut g = jobs_c.lock().unwrap();
                    g.pop()
                };
                let Some((sp, rp)) = job else { break };
                let dst = stage_c.join(rp.replace('/', "\\"));
                let mp4_dst = dst.with_extension("mp4");
                let (ok_opt, used_enc) = encode_video_with_hw_fallback(&ffmpeg_c, &sp, &mp4_dst, &enc_c, None);
                if ok_opt == Some(true) && mp4_dst.is_file() {
                    let orig_sz = fs::metadata(&sp).map(|m| m.len()).unwrap_or(0);
                    let new_sz = fs::metadata(&mp4_dst).map(|m| m.len()).unwrap_or(orig_sz);
                    if new_sz < orig_sz {
                        let new_rel = Path::new(&rp).with_extension("mp4").to_string_lossy().replace('\\', "/");
                        if let Ok(mut m) = man_c.lock() {
                            m.push(json!({
                                "kind": "video",
                                "codec": used_enc,
                                "orig_rel": rp,
                                "new_rel": new_rel,
                            }));
                        }
                    } else {
                        let _ = fs::remove_file(&mp4_dst);
                        let _ = fs::copy(&sp, &dst);
                    }
                } else {
                    let _ = fs::copy(&sp, &dst);
                }
            }));
        }
        for h in handles {
            let _ = h.join();
        }
    }

    if let Ok(m) = manifest_entries.lock() {
        if !m.is_empty() {
            let mpath = stage_dir.join(MANIFEST_NAME);
            let _ = fs::write(&mpath, serde_json::to_string_pretty(&json!({ "entries": *m })).unwrap_or_default());
        }
    }

    Some((stage_dir.clone(), vec![stage_dir.to_string_lossy().to_string()]))
}

#[derive(Default, Debug)]
struct RestoreReport {
    restored_count: u64,
    failed_count: u64,
    skipped_count: u64,
    cancelled: bool,
    errors: Vec<String>,
}

fn restore_extracted_media_detailed(
    out_dir: &Path,
    restore_img: &str,
    restore_vid: &str,
    restore_aud: bool,
    emit: &EventEmitter,
    task_state: Option<&Arc<Mutex<TaskState>>>,
) -> RestoreReport {
    let mut report = RestoreReport::default();
    if !out_dir.is_dir() {
        report
            .errors
            .push(format!("Restore directory does not exist: {}", out_dir.display()));
        return report;
    }
    let mpath = out_dir.join(MANIFEST_NAME);
    if !mpath.is_file() {
        report.errors.push(format!(
            "No media manifest ({}) found in {}",
            MANIFEST_NAME,
            out_dir.display()
        ));
        return report;
    }
    let raw = match fs::read_to_string(&mpath) {
        Ok(r) => r,
        Err(e) => {
            report
                .errors
                .push(format!("Failed to read media manifest: {}", e));
            return report;
        }
    };
    let data = match serde_json::from_str::<Value>(&raw) {
        Ok(v) => v,
        Err(e) => {
            report
                .errors
                .push(format!("Invalid media manifest JSON: {}", e));
            return report;
        }
    };
    let Some(entries) = data.get("entries").and_then(|e| e.as_array()) else {
        report
            .errors
            .push("Media manifest is missing 'entries' array".to_string());
        return report;
    };

    let caps = detect_media_capabilities();
    let ffmpeg = caps["ffmpeg"].as_str().unwrap_or("");
    let djxl = caps["djxl"].as_str().unwrap_or("");
    let do_img = restore_img != "keep" && restore_img != "off";
    let do_vid = restore_vid != "keep" && restore_vid != "off";

    emit("task_progress", json!({ "pct": 92, "msg": "Restoring media..." }));

    for e in entries {
        if task_state.map_or(false, is_task_cancelled) {
            report.cancelled = true;
            break;
        }
        let kind = e.get("kind").and_then(|v| v.as_str()).unwrap_or("");
        let codec = e.get("codec").and_then(|v| v.as_str()).unwrap_or("");
        let orig_rel = e.get("orig_rel").and_then(|v| v.as_str()).unwrap_or("");
        let new_rel = e.get("new_rel").and_then(|v| v.as_str()).unwrap_or("");
        let (Some(orig_sub), Some(new_sub)) = (
            crate::prism_cli::safe_rel_subpath(orig_rel),
            crate::prism_cli::safe_rel_subpath(new_rel),
        ) else {
            report.skipped_count += 1;
            continue;
        };
        let new_p = out_dir.join(new_sub);
        let orig_p = out_dir.join(orig_sub);
        if !new_p.is_file() {
            report.skipped_count += 1;
            continue;
        }
        if kind == "image" && do_img {
            let cmd_res = if codec == "jxl" {
                if djxl.is_empty() {
                    report.failed_count += 1;
                    report
                        .errors
                        .push(format!("djxl not installed to restore {}", new_rel));
                    continue;
                }
                run_cmd_quiet_tracked(
                    task_state,
                    djxl,
                    &[&new_p.to_string_lossy(), &orig_p.to_string_lossy()],
                )
            } else if codec == "webp" {
                if ffmpeg.is_empty() {
                    report.failed_count += 1;
                    report
                        .errors
                        .push(format!("ffmpeg not installed to restore {}", new_rel));
                    continue;
                }
                run_cmd_quiet_tracked(
                    task_state,
                    ffmpeg,
                    &[
                        "-y",
                        "-hide_banner",
                        "-loglevel",
                        "error",
                        "-i",
                        &new_p.to_string_lossy(),
                        &orig_p.to_string_lossy(),
                    ],
                )
            } else {
                report.skipped_count += 1;
                continue;
            };
            match cmd_res {
                None => {
                    report.cancelled = true;
                    break;
                }
                Some(true) if orig_p.is_file() => {
                    report.restored_count += 1;
                    if new_p != orig_p {
                        let _ = fs::remove_file(&new_p);
                    }
                }
                Some(_) => {
                    report.failed_count += 1;
                    report
                        .errors
                        .push(format!("Failed to restore image: {}", new_rel));
                }
            }
        } else if kind == "video" && do_vid {
            if ffmpeg.is_empty() {
                report.failed_count += 1;
                report
                    .errors
                    .push(format!("ffmpeg not installed to restore {}", new_rel));
                continue;
            }
            let tmp_out = orig_p.with_extension("tmp.mp4");
            let cmd_res = run_cmd_quiet_tracked(
                task_state,
                ffmpeg,
                &[
                    "-y",
                    "-hide_banner",
                    "-loglevel",
                    "error",
                    "-i",
                    &new_p.to_string_lossy(),
                    "-c:v",
                    "libx264",
                    "-crf",
                    "18",
                    "-preset",
                    "fast",
                    "-c:a",
                    "copy",
                    "-map_metadata",
                    "0",
                    &tmp_out.to_string_lossy(),
                ],
            );
            match cmd_res {
                None => {
                    let _ = fs::remove_file(&tmp_out);
                    report.cancelled = true;
                    break;
                }
                Some(true) if tmp_out.is_file() => {
                    if let Err(err) = fs::rename(&tmp_out, &orig_p) {
                        let _ = fs::remove_file(&tmp_out);
                        report.failed_count += 1;
                        report.errors.push(format!(
                            "Failed to finalize restored video {}: {}",
                            orig_rel, err
                        ));
                    } else {
                        report.restored_count += 1;
                        if new_p != orig_p {
                            let _ = fs::remove_file(&new_p);
                        }
                    }
                }
                Some(_) => {
                    let _ = fs::remove_file(&tmp_out);
                    report.failed_count += 1;
                    report
                        .errors
                        .push(format!("Failed to restore video: {}", new_rel));
                }
            }
        } else if kind == "audio" && restore_aud && new_p != orig_p {
            if ffmpeg.is_empty() {
                report.failed_count += 1;
                report
                    .errors
                    .push(format!("ffmpeg not installed to restore {}", new_rel));
                continue;
            }
            let cmd_res = run_cmd_quiet_tracked(
                task_state,
                ffmpeg,
                &[
                    "-y",
                    "-hide_banner",
                    "-loglevel",
                    "error",
                    "-i",
                    &new_p.to_string_lossy(),
                    &orig_p.to_string_lossy(),
                ],
            );
            match cmd_res {
                None => {
                    report.cancelled = true;
                    break;
                }
                Some(true) if orig_p.is_file() => {
                    report.restored_count += 1;
                    let _ = fs::remove_file(&new_p);
                }
                Some(_) => {
                    report.failed_count += 1;
                    report
                        .errors
                        .push(format!("Failed to restore audio: {}", new_rel));
                }
            }
        }
    }
    if !report.cancelled && report.failed_count == 0 && report.errors.is_empty() {
        let _ = fs::remove_file(&mpath);
    }
    report
}

pub fn restore_extracted_media(
    out_dir: &Path,
    restore_img: &str,
    restore_vid: &str,
    emit: &EventEmitter,
) {
    let _ = restore_extracted_media_detailed(out_dir, restore_img, restore_vid, true, emit, None);
}

pub fn inspect_archive_media(args: Vec<Value>) -> Value {
    let path = args.first().and_then(|v| v.as_str()).unwrap_or("");
    if path.is_empty() || !Path::new(path).is_file() {
        return json!({ "ok": false, "error": "Archive not found", "items": [] });
    }
    let mut items = Vec::new();
    let sz_exe = find_7z_exe();
    if !sz_exe.is_empty() {
        if let Ok(out) = Command::new(&sz_exe)
            .args(["l", "-slt", path])
            .creation_flags(CREATE_NO_WINDOW)
            .output()
        {
            let text = String::from_utf8_lossy(&out.stdout);
            for line in text.lines() {
                if let Some(p) = line.strip_prefix("Path = ") {
                    let ext = Path::new(p)
                        .extension()
                        .and_then(|s| s.to_str())
                        .unwrap_or("")
                        .to_lowercase();
                    if matches!(ext.as_str(), "jpg" | "jpeg" | "png" | "jxl" | "webp" | "mp4" | "mkv" | "mov" | "wav" | "flac") {
                        items.push(json!({ "path": p, "ext": ext }));
                    }
                }
            }
        }
    }
    json!({ "ok": true, "items": items })
}

pub fn get_media_preview(args: Vec<Value>) -> Value {
    let path = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let p = Path::new(path);
    if !p.is_file() {
        return json!({ "ok": false, "error": "File not found" });
    }
    let Ok(bytes) = fs::read(p) else {
        return json!({ "ok": false, "error": "Failed to read file" });
    };
    if bytes.len() > 20 * 1024 * 1024 {
        return json!({ "ok": false, "error": "File too large for preview" });
    }
    let ext = p.extension().and_then(|s| s.to_str()).unwrap_or("").to_lowercase();
    let mime = match ext.as_str() {
        "png" => "image/png",
        "jpg" | "jpeg" => "image/jpeg",
        "webp" => "image/webp",
        "gif" => "image/gif",
        "bmp" => "image/bmp",
        _ => "application/octet-stream",
    };
    let b64 = base64::engine::general_purpose::STANDARD.encode(&bytes);
    json!({ "ok": true, "data_uri": format!("data:{mime};base64,{b64}") })
}

fn is_image_ext(ext: &str) -> bool {
    matches!(ext, "jpg" | "jpeg" | "png" | "bmp" | "tif" | "tiff" | "webp")
}

fn unique_sibling_temp(dir: &Path, stem: &str, ext: &str, seq: u64) -> PathBuf {
    dir.join(format!(".prism_reenc_{}_{}_{}.{}", stem, std::process::id(), seq, ext))
}

fn collision_safe_path(desired: &Path) -> PathBuf {
    if !desired.exists() {
        return desired.to_path_buf();
    }
    let parent = desired.parent().unwrap_or(Path::new("."));
    let stem = desired.file_stem().and_then(|s| s.to_str()).unwrap_or("file");
    let ext = desired.extension().and_then(|s| s.to_str()).unwrap_or("");
    for i in 1..1000 {
        let cand = if ext.is_empty() {
            parent.join(format!("{}_opt_{}", stem, i))
        } else {
            parent.join(format!("{}_opt_{}.{}", stem, i, ext))
        };
        if !cand.exists() {
            return cand;
        }
    }
    desired.to_path_buf()
}

fn append_media_manifest(dest_dir: &Path, new_entries: &[Value]) {
    if new_entries.is_empty() {
        return;
    }
    let mpath = dest_dir.join(MANIFEST_NAME);
    let mut entries: Vec<Value> = fs::read_to_string(&mpath)
        .ok()
        .and_then(|raw| serde_json::from_str::<Value>(&raw).ok())
        .and_then(|v| v.get("entries").and_then(|e| e.as_array()).cloned())
        .unwrap_or_default();
    entries.extend(new_entries.iter().cloned());
    let _ = fs::create_dir_all(dest_dir);
    let _ = fs::write(
        &mpath,
        serde_json::to_string_pretty(&json!({ "entries": entries })).unwrap_or_default(),
    );
}

enum SingleReencode {
    Converted(PathBuf, String, String, u64, u64),
    Skipped,
    Cancelled,
    Failed(String),
}

/// Re-encodes one media file into a temp file inside `dst_dir` with a strict size-gain gate.
#[allow(clippy::too_many_arguments)]
fn reencode_single_media_file(
    src: &Path,
    dst_dir: &Path,
    img_mode: &str,
    vid_mode: &str,
    aud_mode: &str,
    caps: &Value,
    best_enc: &str,
    seq: u64,
    task_state: Option<&Arc<Mutex<TaskState>>>,
) -> SingleReencode {
    if task_state.map_or(false, is_task_cancelled) {
        return SingleReencode::Cancelled;
    }
    if !src.is_file() {
        return SingleReencode::Failed("File not found".to_string());
    }
    let ext = src
        .extension()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    let stem = src.file_stem().and_then(|s| s.to_str()).unwrap_or("media");
    let orig_sz = fs::metadata(src).map(|m| m.len()).unwrap_or(0);
    if should_fast_skip_media(src, &ext, orig_sz, img_mode, aud_mode) {
        return SingleReencode::Skipped;
    }

    let ffmpeg = caps["ffmpeg"].as_str().unwrap_or("");
    let cjxl = caps["cjxl"].as_str().unwrap_or("");
    let cwebp = caps["cwebp"].as_str().unwrap_or("");
    let ect = caps["ect"].as_str().unwrap_or("");

    let is_img = is_image_ext(&ext);
    let is_vid = is_video_ext(&ext);
    let is_aud = is_audio_ext(&ext);

    let (tmp_out, final_ext, codec_name, cmd_res) = if is_img && img_mode != "off" {
        if img_mode == "jxl" {
            if cjxl.is_empty() {
                return SingleReencode::Failed("cjxl is not installed — switch image mode to Hybrid/WebP or install cjxl".to_string());
            }
            let tmp = unique_sibling_temp(dst_dir, stem, "jxl", seq);
            let ok = run_cmd_quiet_tracked(task_state, cjxl, &["-d", "0", "-e", "7", &src.to_string_lossy(), &tmp.to_string_lossy()]);
            (tmp, "jxl".to_string(), "jxl".to_string(), ok)
        } else if img_mode == "hybrid" && (ext == "jpg" || ext == "jpeg") && !cjxl.is_empty() {
            let tmp = unique_sibling_temp(dst_dir, stem, "jxl", seq);
            let ok = run_cmd_quiet_tracked(task_state, cjxl, &["-d", "0", "-e", "7", &src.to_string_lossy(), &tmp.to_string_lossy()]);
            (tmp, "jxl".to_string(), "jxl".to_string(), ok)
        } else if img_mode == "webp" || img_mode == "hybrid" {
            if cwebp.is_empty() && ffmpeg.is_empty() {
                return SingleReencode::Failed("Neither cwebp nor ffmpeg is installed for WebP re-encoding".to_string());
            }
            let tmp = unique_sibling_temp(dst_dir, stem, "webp", seq);
            let ok = if !cwebp.is_empty() {
                run_cmd_quiet_tracked(task_state, cwebp, &["-lossless", "-m", "4", "-q", "75", "-mt", &src.to_string_lossy(), "-o", &tmp.to_string_lossy()])
            } else {
                run_cmd_quiet_tracked(
                    task_state,
                    ffmpeg,
                    &["-y", "-hide_banner", "-loglevel", "error", "-i", &src.to_string_lossy(), "-c:v", "libwebp", "-lossless", "1", "-compression_level", "4", "-q:v", "75", &tmp.to_string_lossy()],
                )
            };
            (tmp, "webp".to_string(), "webp".to_string(), ok)
        } else if img_mode == "native" {
            if !ect.is_empty() {
                let tmp = unique_sibling_temp(dst_dir, stem, &ext, seq);
                if fs::copy(src, &tmp).is_err() {
                    return SingleReencode::Failed("Failed to copy file for native optimization".to_string());
                }
                let ok = run_cmd_quiet_tracked(task_state, ect, &["-9", "--strict", &tmp.to_string_lossy()]);
                (tmp, ext.clone(), "ect".to_string(), ok)
            } else if ext == "png" && !ffmpeg.is_empty() {
                let tmp = unique_sibling_temp(dst_dir, stem, "png", seq);
                let ok = run_cmd_quiet_tracked(
                    task_state,
                    ffmpeg,
                    &["-y", "-hide_banner", "-loglevel", "error", "-i", &src.to_string_lossy(), "-compression_level", "9", &tmp.to_string_lossy()],
                );
                (tmp, "png".to_string(), "png".to_string(), ok)
            } else {
                return SingleReencode::Failed("ect is not installed for native image optimization".to_string());
            }
        } else {
            return SingleReencode::Skipped;
        }
    } else if is_vid && vid_mode != "off" {
        if ffmpeg.is_empty() {
            return SingleReencode::Failed("ffmpeg is not installed for video re-encoding".to_string());
        }
        let tmp = unique_sibling_temp(dst_dir, stem, "mp4", seq);
        let (ok, used_enc) = encode_video_with_hw_fallback(ffmpeg, src, &tmp, best_enc, task_state);
        (tmp, "mp4".to_string(), used_enc, ok)
    } else if is_aud && aud_mode != "off" && ext != "flac" {
        if ffmpeg.is_empty() {
            return SingleReencode::Failed("ffmpeg is not installed for audio re-encoding".to_string());
        }
        let tmp = unique_sibling_temp(dst_dir, stem, "flac", seq);
        let ok = run_cmd_quiet_tracked(
            task_state,
            ffmpeg,
            &["-y", "-hide_banner", "-loglevel", "error", "-i", &src.to_string_lossy(), &tmp.to_string_lossy()],
        );
        (tmp, "flac".to_string(), "flac".to_string(), ok)
    } else {
        return SingleReencode::Skipped;
    };

    let Some(ok) = cmd_res else {
        let _ = fs::remove_file(&tmp_out);
        return SingleReencode::Cancelled;
    };

    if !ok || !tmp_out.is_file() {
        let _ = fs::remove_file(&tmp_out);
        return SingleReencode::Failed(format!("Encoder failed for {}", src.file_name().and_then(|s| s.to_str()).unwrap_or("file")));
    }

    let new_sz = fs::metadata(&tmp_out).map(|m| m.len()).unwrap_or(0);
    if new_sz == 0 || new_sz >= orig_sz {
        let _ = fs::remove_file(&tmp_out);
        return SingleReencode::Skipped;
    }

    SingleReencode::Converted(tmp_out, final_ext, codec_name, orig_sz, new_sz)
}

#[allow(clippy::too_many_arguments)]
fn run_media_reencode_batch(
    emit: &EventEmitter,
    task_name: &str,
    sources: &[String],
    img_mode: &str,
    vid_mode: &str,
    aud_mode: &str,
    orig_policy: &str,
    out_dir_arg: &str,
    copy_non_media: bool,
    write_manifest: bool,
    task_state: Option<&Arc<Mutex<TaskState>>>,
) -> Value {
    let t_all = std::time::Instant::now();
    let caps = detect_media_capabilities();
    let best_enc = caps["best_video_encoder"].as_str().unwrap_or("libx265").to_string();

    let policy = orig_policy.to_ascii_lowercase();
    let folder_mode = policy == "folder" || policy == "keep";
    let perm_delete = policy == "delete";

    let mut target_files: Vec<(PathBuf, PathBuf)> = Vec::new();
    let mut all_non_media: Vec<(PathBuf, PathBuf)> = Vec::new();

    for raw in sources {
        if raw.trim().is_empty() {
            continue;
        }
        let p = PathBuf::from(raw);
        if crate::scanner::is_hard_excluded_path(&p).is_some() {
            continue;
        }
        if p.is_file() {
            let root = p.parent().unwrap_or(Path::new(".")).to_path_buf();
            let ext = p.extension().and_then(|s| s.to_str()).unwrap_or("").to_ascii_lowercase();
            if is_image_ext(&ext) || is_video_ext(&ext) || is_audio_ext(&ext) {
                target_files.push((p, root));
            } else if folder_mode && copy_non_media {
                all_non_media.push((p, root));
            }
        } else if p.is_dir() {
            for ent in WalkDir::new(&p).into_iter().filter_map(|e| e.ok()) {
                if !ent.file_type().is_file() {
                    continue;
                }
                let ep = ent.path().to_path_buf();
                if crate::scanner::is_hard_excluded_path(&ep).is_some() {
                    continue;
                }
                let ext = ep.extension().and_then(|s| s.to_str()).unwrap_or("").to_ascii_lowercase();
                if is_image_ext(&ext) || is_video_ext(&ext) || is_audio_ext(&ext) {
                    target_files.push((ep, p.clone()));
                } else if folder_mode && copy_non_media {
                    all_non_media.push((ep, p.clone()));
                }
            }
        }
    }

    let fallback_out_dir = sources
        .first()
        .map(|s| PathBuf::from(format!("{}_optimized", s.trim_end_matches(['\\', '/']))))
        .unwrap_or_else(|| std::env::temp_dir().join("prism_media_optimized"));
    let out_root = if folder_mode {
        if out_dir_arg.trim().is_empty() {
            fallback_out_dir
        } else {
            PathBuf::from(out_dir_arg.trim())
        }
    } else {
        PathBuf::new()
    };
    let mut cancelled = task_state.map_or(false, is_task_cancelled);
    if folder_mode && !cancelled {
        let _ = fs::create_dir_all(&out_root);
        for (sp, base) in &all_non_media {
            if task_state.map_or(false, is_task_cancelled) {
                break;
            }
            if let Ok(rel) = sp.strip_prefix(base) {
                let dst = out_root.join(rel);
                if let Some(par) = dst.parent() {
                    let _ = fs::create_dir_all(par);
                }
                let _ = fs::copy(sp, &dst);
            }
        }
    }

    let total = target_files.len();
    let mut converted_count: u64 = 0;
    let mut skipped_count: u64 = 0;
    let mut recycled_count: u64 = 0;
    let mut orig_bytes: u64 = 0;
    let mut out_bytes: u64 = 0;
    let mut done_paths: Vec<String> = Vec::new();
    let mut failed: Vec<Value> = Vec::new();
    let mut manifests_by_dir: std::collections::HashMap<PathBuf, Vec<Value>> = std::collections::HashMap::new();

    let mut cancelled = task_state.map_or(false, is_task_cancelled);
    let results_arc: Arc<Mutex<Vec<(PathBuf, PathBuf, PathBuf, &'static str, SingleReencode)>>> =
        Arc::new(Mutex::new(Vec::with_capacity(total)));

    if !cancelled && total > 0 {
        let mut media_jobs: Vec<(usize, PathBuf, PathBuf)> = Vec::new();
        let mut vid_jobs: Vec<(usize, PathBuf, PathBuf)> = Vec::new();
        for (idx, (sp, base)) in target_files.iter().enumerate() {
            let ext = sp.extension().and_then(|s| s.to_str()).unwrap_or("").to_ascii_lowercase();
            if is_video_ext(&ext) {
                vid_jobs.push((idx, sp.clone(), base.clone()));
            } else {
                media_jobs.push((idx, sp.clone(), base.clone()));
            }
        }

        let completed = Arc::new(AtomicUsize::new(0));
        let last_emit = Arc::new(Mutex::new(Instant::now()));

        // Run independent image & audio files across bounded multi-core thread pool
        if !media_jobs.is_empty() {
            let workers = media_worker_count().min(media_jobs.len());
            let jobs_arc = Arc::new(media_jobs);
            let next_idx = Arc::new(AtomicUsize::new(0));
            let mut handles = Vec::new();
            for _ in 0..workers {
                let jobs_c = Arc::clone(&jobs_arc);
                let next_c = Arc::clone(&next_idx);
                let done_c = Arc::clone(&completed);
                let last_c = Arc::clone(&last_emit);
                let res_c = Arc::clone(&results_arc);
                let emit_c = emit.clone();
                let task_name_c = task_name.to_string();
                let out_root_c = out_root.clone();
                let caps_c = caps.clone();
                let best_enc_c = best_enc.clone();
                let img_m = img_mode.to_string();
                let vid_m = vid_mode.to_string();
                let aud_m = aud_mode.to_string();
                let ts_c = task_state.cloned();
                handles.push(std::thread::spawn(move || loop {
                    if ts_c.as_ref().map_or(false, is_task_cancelled) {
                        break;
                    }
                    let pos = next_c.fetch_add(1, Ordering::Relaxed);
                    if pos >= jobs_c.len() {
                        break;
                    }
                    let (idx, sp, base) = &jobs_c[pos];
                    let dst_dir = if folder_mode {
                        let rel = sp.strip_prefix(base).unwrap_or(sp.as_path());
                        let d = out_root_c.join(rel).parent().unwrap_or(&out_root_c).to_path_buf();
                        let _ = fs::create_dir_all(&d);
                        d
                    } else {
                        sp.parent().unwrap_or(Path::new(".")).to_path_buf()
                    };
                    let ext = sp.extension().and_then(|s| s.to_str()).unwrap_or("").to_ascii_lowercase();
                    let kind = if is_image_ext(&ext) { "image" } else { "audio" };
                    let sr = reencode_single_media_file(
                        sp,
                        &dst_dir,
                        &img_m,
                        &vid_m,
                        &aud_m,
                        &caps_c,
                        &best_enc_c,
                        *idx as u64,
                        ts_c.as_ref(),
                    );
                    if let Ok(mut g) = res_c.lock() {
                        g.push((sp.clone(), base.clone(), dst_dir, kind, sr));
                    }
                    let c = done_c.fetch_add(1, Ordering::Relaxed) + 1;
                    if let Ok(mut last) = last_c.try_lock() {
                        if last.elapsed() >= Duration::from_millis(80) || c == total {
                            *last = Instant::now();
                            let pct = ((c * 95) / total.max(1)) as u64;
                            emit_c(
                                "task_progress",
                                json!({
                                    "task": task_name_c,
                                    "pct": pct,
                                    "phase": "Re-encoding",
                                    "msg": format!("Re-encoding {} ({}/{})", sp.file_name().and_then(|s| s.to_str()).unwrap_or("file"), c, total),
                                    "processed_bytes": 0,
                                    "orig_bytes": 0,
                                    "out_bytes": 0,
                                    "speed_bps": 0,
                                    "avg_speed_bps": 0,
                                    "eta_sec": 0
                                }),
                            );
                        }
                    }
                }));
            }
            for h in handles {
                let _ = h.join();
            }
        }

        // Run video files on bounded pool (1 for _amf, 2 otherwise)
        if !vid_jobs.is_empty() && !task_state.map_or(false, is_task_cancelled) {
            let vid_workers = if best_enc.ends_with("_amf") { 1 } else { 2 }.min(vid_jobs.len());
            let jobs_arc = Arc::new(vid_jobs);
            let next_idx = Arc::new(AtomicUsize::new(0));
            let mut handles = Vec::new();
            for _ in 0..vid_workers {
                let jobs_c = Arc::clone(&jobs_arc);
                let next_c = Arc::clone(&next_idx);
                let done_c = Arc::clone(&completed);
                let last_c = Arc::clone(&last_emit);
                let res_c = Arc::clone(&results_arc);
                let emit_c = emit.clone();
                let task_name_c = task_name.to_string();
                let out_root_c = out_root.clone();
                let caps_c = caps.clone();
                let best_enc_c = best_enc.clone();
                let img_m = img_mode.to_string();
                let vid_m = vid_mode.to_string();
                let aud_m = aud_mode.to_string();
                let ts_c = task_state.cloned();
                handles.push(std::thread::spawn(move || loop {
                    if ts_c.as_ref().map_or(false, is_task_cancelled) {
                        break;
                    }
                    let pos = next_c.fetch_add(1, Ordering::Relaxed);
                    if pos >= jobs_c.len() {
                        break;
                    }
                    let (idx, sp, base) = &jobs_c[pos];
                    let dst_dir = if folder_mode {
                        let rel = sp.strip_prefix(base).unwrap_or(sp.as_path());
                        let d = out_root_c.join(rel).parent().unwrap_or(&out_root_c).to_path_buf();
                        let _ = fs::create_dir_all(&d);
                        d
                    } else {
                        sp.parent().unwrap_or(Path::new(".")).to_path_buf()
                    };
                    let sr = reencode_single_media_file(
                        sp,
                        &dst_dir,
                        &img_m,
                        &vid_m,
                        &aud_m,
                        &caps_c,
                        &best_enc_c,
                        *idx as u64,
                        ts_c.as_ref(),
                    );
                    if let Ok(mut g) = res_c.lock() {
                        g.push((sp.clone(), base.clone(), dst_dir, "video", sr));
                    }
                    let c = done_c.fetch_add(1, Ordering::Relaxed) + 1;
                    if let Ok(mut last) = last_c.try_lock() {
                        if last.elapsed() >= Duration::from_millis(80) || c == total {
                            *last = Instant::now();
                            let pct = ((c * 95) / total.max(1)) as u64;
                            emit_c(
                                "task_progress",
                                json!({
                                    "task": task_name_c,
                                    "pct": pct,
                                    "phase": "Re-encoding",
                                    "msg": format!("Re-encoding {} ({}/{})", sp.file_name().and_then(|s| s.to_str()).unwrap_or("file"), c, total),
                                    "processed_bytes": 0,
                                    "orig_bytes": 0,
                                    "out_bytes": 0,
                                    "speed_bps": 0,
                                    "avg_speed_bps": 0,
                                    "eta_sec": 0
                                }),
                            );
                        }
                    }
                }));
            }
            for h in handles {
                let _ = h.join();
            }
        }

        if task_state.map_or(false, is_task_cancelled) {
            cancelled = true;
        }

        let results = results_arc
            .lock()
            .map(|mut v| std::mem::take(&mut *v))
            .unwrap_or_default();

        for (sp, base, dst_dir, kind, outcome) in results {
            let sp_str = sp.to_string_lossy().to_string();
            let ext = sp.extension().and_then(|s| s.to_str()).unwrap_or("").to_ascii_lowercase();
            match outcome {
                SingleReencode::Cancelled => {
                    cancelled = true;
                }
                SingleReencode::Skipped => {
                    skipped_count += 1;
                    if folder_mode && copy_non_media && !cancelled {
                        let rel = sp.strip_prefix(&base).unwrap_or(sp.as_path());
                        let dst = out_root.join(rel);
                        if let Some(par) = dst.parent() {
                            let _ = fs::create_dir_all(par);
                        }
                        let _ = fs::copy(&sp, &dst);
                    }
                }
                SingleReencode::Converted(tmp_out, final_ext, codec_name, o_sz, n_sz) => {
                    if cancelled {
                        let _ = fs::remove_file(&tmp_out);
                        continue;
                    }
                    let desired = dst_dir.join(
                        sp.with_extension(&final_ext)
                            .file_name()
                            .unwrap_or_default(),
                    );
                    let final_path = if !folder_mode && desired == sp {
                        desired
                    } else {
                        collision_safe_path(&desired)
                    };

                    let placed = if folder_mode {
                        fs::rename(&tmp_out, &final_path).is_ok()
                    } else if perm_delete {
                        if final_path == sp {
                            let _ = fs::remove_file(&sp);
                            fs::rename(&tmp_out, &final_path).is_ok()
                        } else if fs::rename(&tmp_out, &final_path).is_ok() {
                            let _ = fs::remove_file(&sp);
                            true
                        } else {
                            false
                        }
                    } else {
                        // Safe Recycle Bin policy ("recycle" or legacy "inplace")
                        if final_path == sp {
                            if crate::scanner::move_to_recycle_bin(&sp) {
                                if fs::rename(&tmp_out, &final_path).is_ok() {
                                    recycled_count += 1;
                                    true
                                } else {
                                    false
                                }
                            } else {
                                let _ = fs::remove_file(&tmp_out);
                                failed.push(json!({ "path": sp_str, "error": "Failed to move original to Recycle Bin" }));
                                continue;
                            }
                        } else if fs::rename(&tmp_out, &final_path).is_ok() {
                            if crate::scanner::move_to_recycle_bin(&sp) {
                                recycled_count += 1;
                                true
                            } else {
                                let _ = fs::remove_file(&final_path);
                                failed.push(json!({ "path": sp_str, "error": "Failed to move original to Recycle Bin" }));
                                continue;
                            }
                        } else {
                            false
                        }
                    };

                    if !placed {
                        let _ = fs::remove_file(&tmp_out);
                        failed.push(json!({ "path": sp_str, "error": "Failed to save re-encoded file" }));
                        continue;
                    }

                    converted_count += 1;
                    orig_bytes = orig_bytes.saturating_add(o_sz);
                    out_bytes = out_bytes.saturating_add(n_sz);
                    done_paths.push(sp_str.clone());

                    if write_manifest {
                        let orig_rel = sp.file_name().and_then(|s| s.to_str()).unwrap_or("").to_string();
                        let new_rel = final_path.file_name().and_then(|s| s.to_str()).unwrap_or("").to_string();
                        manifests_by_dir.entry(dst_dir.clone()).or_default().push(json!({
                            "kind": kind,
                            "codec": codec_name,
                            "orig_rel": orig_rel,
                            "new_rel": new_rel,
                            "orig_ext": ext,
                        }));
                    }
                }
                SingleReencode::Failed(e) => {
                    failed.push(json!({ "path": sp_str, "error": e }));
                }
            }
        }
    }

    if write_manifest && converted_count > 0 {
        for (dir, entries) in &manifests_by_dir {
            append_media_manifest(dir, entries);
        }
    }
    if !done_paths.is_empty() {
        let modified: Vec<PathBuf> = done_paths.iter().map(PathBuf::from).collect();
        crate::scanner::invalidate_and_save_paths(&modified);
    }

    let saved_bytes = orig_bytes.saturating_sub(out_bytes);
    let (ratio, savings) = crate::prism_cli::ratio_and_savings(orig_bytes, out_bytes);
    let ok = !cancelled && converted_count > 0;
    let err_msg = if cancelled {
        "Cancelled".to_string()
    } else if ok {
        String::new()
    } else if let Some(first) = failed.first().and_then(|f| f["error"].as_str()) {
        first.to_string()
    } else if skipped_count > 0 {
        "Re-encoded output was not smaller than original (original kept untouched)".to_string()
    } else {
        "No supported media files found to re-encode".to_string()
    };

    json!({
        "ok": ok,
        "cancelled": cancelled,
        "task": task_name,
        "pct": if ok { 100 } else { 0 },
        "elapsed": t_all.elapsed().as_secs_f64(),
        "converted_count": converted_count,
        "skipped_count": skipped_count,
        "recycled_count": recycled_count,
        "orig_bytes": orig_bytes,
        "out_bytes": out_bytes,
        "saved_bytes": saved_bytes,
        "ratio_pct": ratio,
        "savings_pct": savings,
        "avg_speed_bps": 0,
        "output_dir": if folder_mode { out_root.to_string_lossy().to_string() } else { String::new() },
        "done_paths": done_paths,
        "failed": failed,
        "error": err_msg
    })
}

pub fn start_media_reencode(
    task_state: Arc<Mutex<TaskState>>,
    emit: EventEmitter,
    args: Vec<Value>,
) -> Value {
    let Some(guard) = try_begin_task(&task_state) else {
        return json!({ "ok": false, "error": "Another task is already running" });
    };
    std::thread::spawn(move || {
        let _guard = guard;
        // JS signature: (sources, outDir, imgMode, vidMode, outMode, copyNonMedia, writeManifest, audMode)
        let sources: Vec<String> = args
            .first()
            .and_then(|v| v.as_array())
            .map(|a| a.iter().filter_map(|x| x.as_str().map(|s| s.to_string())).collect())
            .unwrap_or_default();
        let out_dir = args.get(1).and_then(|v| v.as_str()).unwrap_or("").to_string();
        let img_mode = args.get(2).and_then(|v| v.as_str()).unwrap_or("hybrid").to_string();
        let vid_mode = args.get(3).and_then(|v| v.as_str()).unwrap_or("off").to_string();
        let out_mode = args.get(4).and_then(|v| v.as_str()).unwrap_or("folder").to_string();
        let copy_non_media = args.get(5).and_then(|v| v.as_bool()).unwrap_or(true);
        let write_manifest = args.get(6).and_then(|v| v.as_bool()).unwrap_or(true);
        let aud_mode = args.get(7).and_then(|v| v.as_str()).unwrap_or("off").to_string();

        emit("task_start", json!({ "task": "media_reencode", "orig_bytes": 0, "level": 0 }));
        let policy = if out_mode.eq_ignore_ascii_case("inplace") { "recycle" } else { "folder" };
        let res = run_media_reencode_batch(
            &emit,
            "media_reencode",
            &sources,
            &img_mode,
            &vid_mode,
            &aud_mode,
            policy,
            &out_dir,
            copy_non_media,
            write_manifest,
            Some(&task_state),
        );
        emit("task_done", res);
    });
    json!({ "ok": true })
}

fn parse_restore_mode(v: Option<&Value>, default_mode: &str) -> String {
    match v {
        Some(Value::String(s)) => s.clone(),
        Some(Value::Bool(b)) => if *b { "restore" } else { "keep" }.to_string(),
        _ => default_mode.to_string(),
    }
}

pub fn start_media_restore(
    task_state: Arc<Mutex<TaskState>>,
    emit: EventEmitter,
    args: Vec<Value>,
) -> Value {
    let Some(guard) = try_begin_task(&task_state) else {
        return json!({ "ok": false, "error": "Another task is already running" });
    };
    std::thread::spawn(move || {
        let _guard = guard;
        emit("task_start", json!({ "task": "media_restore", "orig_bytes": 0, "level": 0 }));
        let t_all = std::time::Instant::now();

        let (target_dirs, restore_img, restore_vid, restore_aud) = match args.first() {
            Some(Value::Array(arr)) => {
                // JS signature: (sources, outDir, restoreImgBool, restoreVidBool, outMode, restoreAudBool)
                let mut dirs: Vec<PathBuf> = Vec::new();
                for item in arr {
                    if let Some(s) = item.as_str() {
                        let trimmed = s.trim();
                        if trimmed.is_empty() {
                            continue;
                        }
                        let p = PathBuf::from(trimmed);
                        let d = if p.is_file() {
                            p.parent().unwrap_or(Path::new(".")).to_path_buf()
                        } else {
                            p
                        };
                        if !dirs.contains(&d) {
                            dirs.push(d);
                        }
                    }
                }
                let out_dir = args.get(1).and_then(|v| v.as_str()).unwrap_or("").trim();
                if dirs.is_empty() && !out_dir.is_empty() {
                    dirs.push(PathBuf::from(out_dir));
                }
                let r_img = parse_restore_mode(args.get(2), "restore");
                let r_vid = parse_restore_mode(args.get(3), "restore");
                let r_aud = args.get(5).and_then(|v| v.as_bool()).unwrap_or(true);
                (dirs, r_img, r_vid, r_aud)
            }
            _ => {
                // Direct signature: (outDir, restoreImg, restoreVid)
                let out_dir = args.first().and_then(|v| v.as_str()).unwrap_or("").trim();
                let dirs = if out_dir.is_empty() {
                    Vec::new()
                } else {
                    vec![PathBuf::from(out_dir)]
                };
                let r_img = parse_restore_mode(args.get(1), "restore");
                let r_vid = parse_restore_mode(args.get(2), "modern");
                (dirs, r_img, r_vid, true)
            }
        };

        if target_dirs.is_empty() {
            emit(
                "task_done",
                json!({
                    "ok": false,
                    "task": "media_restore",
                    "pct": 0,
                    "elapsed": t_all.elapsed().as_secs_f64(),
                    "restored_count": 0,
                    "failed_count": 0,
                    "orig_bytes": 0,
                    "out_bytes": 0,
                    "ratio_pct": 0,
                    "savings_pct": 0,
                    "avg_speed_bps": 0,
                    "error": "Output directory is empty"
                }),
            );
            return;
        }

        let mut restored_count: u64 = 0;
        let mut failed_count: u64 = 0;
        let mut cancelled = false;
        let mut errors: Vec<String> = Vec::new();

        for dir in &target_dirs {
            if is_task_cancelled(&task_state) {
                cancelled = true;
                break;
            }
            let rep = restore_extracted_media_detailed(
                dir,
                &restore_img,
                &restore_vid,
                restore_aud,
                &emit,
                Some(&task_state),
            );
            restored_count += rep.restored_count;
            failed_count += rep.failed_count;
            errors.extend(rep.errors);
            if rep.cancelled {
                cancelled = true;
                break;
            }
        }

        let ok = !cancelled && failed_count == 0 && errors.is_empty();
        let err_msg = if cancelled {
            "Cancelled".to_string()
        } else if !errors.is_empty() {
            errors.join("; ")
        } else if failed_count > 0 {
            format!("{} media item(s) failed to restore", failed_count)
        } else {
            String::new()
        };

        emit(
            "task_done",
            json!({
                "ok": ok,
                "cancelled": cancelled,
                "task": "media_restore",
                "pct": if ok { 100 } else { 0 },
                "elapsed": t_all.elapsed().as_secs_f64(),
                "restored_count": restored_count,
                "failed_count": failed_count,
                "orig_bytes": 0,
                "out_bytes": 0,
                "ratio_pct": 0,
                "savings_pct": 0,
                "avg_speed_bps": 0,
                "error": err_msg
            }),
        );
    });
    json!({ "ok": true })
}

pub fn reencode_optimizer_items(
    task_state: Arc<Mutex<TaskState>>,
    emit: EventEmitter,
    args: Vec<Value>,
) -> Value {
    // JS signature: (paths, imgMode, vidMode, origPolicy, outDir, writeManifest, [audMode])
    let paths: Vec<String> = args
        .first()
        .and_then(|v| v.as_array())
        .map(|a| a.iter().filter_map(|x| x.as_str().map(|s| s.to_string())).collect())
        .unwrap_or_default();
    let img_mode = args.get(1).and_then(|v| v.as_str()).unwrap_or("hybrid");
    let vid_mode = args.get(2).and_then(|v| v.as_str()).unwrap_or("visual_lossless");
    let orig_policy = args.get(3).and_then(|v| v.as_str()).unwrap_or("recycle");
    let out_dir = args.get(4).and_then(|v| v.as_str()).unwrap_or("");
    let write_manifest = args.get(5).and_then(|v| v.as_bool()).unwrap_or(true);
    let aud_mode = args.get(6).and_then(|v| v.as_str()).unwrap_or("off");

    if paths.is_empty() {
        return json!({ "ok": false, "error": "No media items selected", "converted_count": 0, "saved_bytes": 0, "done_paths": [] });
    }
    let Some(_guard) = try_begin_task(&task_state) else {
        return json!({ "ok": false, "error": "Another task is already running", "converted_count": 0, "saved_bytes": 0, "done_paths": [] });
    };
    emit("task_start", json!({ "task": "reencode_optimizer_items", "orig_bytes": 0, "level": 0 }));
    let res = run_media_reencode_batch(
        &emit,
        "reencode_optimizer_items",
        &paths,
        img_mode,
        vid_mode,
        aud_mode,
        orig_policy,
        out_dir,
        false,
        write_manifest,
        Some(&task_state),
    );
    emit("task_done", res.clone());
    res
}

pub fn install_native_media_tool(args: Vec<Value>) -> Value {
    let tid = args.first().and_then(|v| v.as_str()).unwrap_or("ect").to_lowercase();
    if tid != "ect" && tid != "all" {
        return json!({ "ok": false, "error": format!("Unknown native tool: {tid}") });
    }
    let dir = native_opt_dir();
    let _ = fs::create_dir_all(&dir);
    let ps_script = format!(
        "$rel = Invoke-RestMethod -Uri 'https://api.github.com/repos/fhanau/Efficient-Compression-Tool/releases/latest' -Headers @{{'User-Agent'='PRISM-Studio/2.0'}}; \
         $asset = $rel.assets | Where-Object {{ $_.name -match 'win64|windows' -and $_.name -like '*.zip' }} | Select-Object -First 1; \
         if (-not $asset) {{ throw 'No Windows release asset found' }}; \
         $zip = Join-Path $env:TEMP 'ect_dl.zip'; \
         Invoke-WebRequest -Uri $asset.browser_download_url -OutFile $zip; \
         $tmp = Join-Path $env:TEMP 'ect_ext'; \
         Expand-Archive -Path $zip -DestinationPath $tmp -Force; \
         $exe = Get-ChildItem -Path $tmp -Filter 'ect.exe' -Recurse | Select-Object -First 1; \
         if ($exe) {{ Copy-Item $exe.FullName -Destination '{}' -Force }}; \
         Remove-Item $zip, $tmp -Recurse -Force -ErrorAction SilentlyContinue",
        dir.join("ect.exe").to_string_lossy()
    );
    let ok = Command::new("powershell")
        .args(["-NoProfile", "-ExecutionPolicy", "Bypass", "-Command", &ps_script])
        .creation_flags(CREATE_NO_WINDOW)
        .status()
        .map(|s| s.success())
        .unwrap_or(false);
    let caps = detect_media_capabilities_force(true);
    json!({ "ok": ok, "capabilities": caps })
}

pub fn uninstall_native_media_tool(args: Vec<Value>) -> Value {
    let tid = args.first().and_then(|v| v.as_str()).unwrap_or("ect").to_lowercase();
    if tid != "ect" && tid != "all" {
        return json!({ "ok": false, "error": format!("Unknown native tool: {tid}") });
    }
    let exe = native_opt_dir().join("ect.exe");
    if exe.is_file() {
        let _ = fs::remove_file(&exe);
    }
    let caps = detect_media_capabilities_force(true);
    json!({ "ok": true, "capabilities": caps })
}

fn top_level_group(entry_path: &str) -> String {
    let clean = entry_path.replace('\\', "/");
    let clean = clean.trim_start_matches('/');
    if let Some((top, _)) = clean.split_once('/') {
        if !top.is_empty() {
            return top.to_string();
        }
    }
    "_root_files".to_string()
}

/// Parses `7z l -slt` stdout, skipping the archive's own header block before `----------`
/// and ignoring directory entries (`Folder = +` or trailing separator).
/// Returns `(file_count, top_level_groups, total_uncompressed_bytes, max_item_bytes)`.
fn parse_7z_slt_output(text: &str) -> (u64, HashSet<String>, u64, u64) {
    let mut in_entries = false;
    let mut file_count: u64 = 0;
    let mut groups: HashSet<String> = HashSet::new();
    let mut total_uncomp: u64 = 0;
    let mut max_item: u64 = 0;

    let mut cur_path: Option<String> = None;
    let mut cur_is_folder = false;
    let mut cur_size: u64 = 0;

    let flush = |cur_path: &mut Option<String>,
                 cur_is_folder: &mut bool,
                 cur_size: &mut u64,
                 file_count: &mut u64,
                 groups: &mut HashSet<String>,
                 total_uncomp: &mut u64,
                 max_item: &mut u64| {
        if let Some(p) = cur_path.take() {
            let trimmed = p.trim();
            if !*cur_is_folder && !trimmed.is_empty() && !trimmed.ends_with('/') && !trimmed.ends_with('\\') {
                *file_count += 1;
                *total_uncomp = total_uncomp.saturating_add(*cur_size);
                if *cur_size > *max_item {
                    *max_item = *cur_size;
                }
                groups.insert(top_level_group(trimmed));
            }
        }
        *cur_is_folder = false;
        *cur_size = 0;
    };

    for line in text.lines() {
        let trimmed = line.trim();
        if !in_entries {
            if trimmed.len() >= 10 && trimmed.bytes().all(|b| b == b'-') {
                in_entries = true;
            }
            continue;
        }
        if trimmed.is_empty() {
            flush(
                &mut cur_path,
                &mut cur_is_folder,
                &mut cur_size,
                &mut file_count,
                &mut groups,
                &mut total_uncomp,
                &mut max_item,
            );
            continue;
        }
        if let Some(p) = line.strip_prefix("Path = ") {
            flush(
                &mut cur_path,
                &mut cur_is_folder,
                &mut cur_size,
                &mut file_count,
                &mut groups,
                &mut total_uncomp,
                &mut max_item,
            );
            cur_path = Some(p.to_string());
        } else if let Some(f) = line.strip_prefix("Folder = ") {
            if f.trim() == "+" {
                cur_is_folder = true;
            }
        } else if let Some(s) = line.strip_prefix("Size = ") {
            if let Ok(n) = s.trim().parse::<u64>() {
                cur_size = n;
            }
        }
    }
    flush(
        &mut cur_path,
        &mut cur_is_folder,
        &mut cur_size,
        &mut file_count,
        &mut groups,
        &mut total_uncomp,
        &mut max_item,
    );

    (file_count, groups, total_uncomp, max_item)
}

/// Pure-Rust ZIP / ZIP64 Central Directory inspector used when 7z is unavailable.
fn inspect_zip_central_directory(path: &Path) -> Result<(u64, HashSet<String>, u64, u64), String> {
    let file = fs::File::open(path).map_err(|e| format!("Failed to open ZIP archive: {}", e))?;
    let file_len = file
        .metadata()
        .map_err(|e| format!("Failed to stat ZIP archive: {}", e))?
        .len();
    if file_len < 22 {
        return Err("File is too small to be a valid ZIP archive".to_string());
    }

    let mut reader = BufReader::new(file);
    let tail_len = file_len.min(65_557) as usize;
    let tail_start = file_len - tail_len as u64;
    reader
        .seek(SeekFrom::Start(tail_start))
        .map_err(|e| format!("Failed to seek ZIP EOCD: {}", e))?;
    let mut tail = vec![0u8; tail_len];
    reader
        .read_exact(&mut tail)
        .map_err(|e| format!("Failed to read ZIP EOCD: {}", e))?;

    let mut eocd_rel: Option<usize> = None;
    for i in (0..=tail.len() - 22).rev() {
        if tail[i..i + 4] == [0x50, 0x4b, 0x05, 0x06] {
            let comment_len = u16::from_le_bytes([tail[i + 20], tail[i + 21]]) as usize;
            if i + 22 + comment_len == tail.len() {
                eocd_rel = Some(i);
                break;
            }
        }
    }
    let eocd_idx = eocd_rel.ok_or_else(|| "Invalid ZIP archive: End of Central Directory not found".to_string())?;
    let eocd_abs = tail_start + eocd_idx as u64;

    let mut total_entries = u16::from_le_bytes([tail[eocd_idx + 10], tail[eocd_idx + 11]]) as u64;
    let mut cd_size = u32::from_le_bytes([
        tail[eocd_idx + 12],
        tail[eocd_idx + 13],
        tail[eocd_idx + 14],
        tail[eocd_idx + 15],
    ]) as u64;
    let mut cd_offset = u32::from_le_bytes([
        tail[eocd_idx + 16],
        tail[eocd_idx + 17],
        tail[eocd_idx + 18],
        tail[eocd_idx + 19],
    ]) as u64;

    if (total_entries == 0xFFFF || cd_size == 0xFFFF_FFFF || cd_offset == 0xFFFF_FFFF) && eocd_abs >= 20 {
        let mut loc = [0u8; 20];
        if reader.seek(SeekFrom::Start(eocd_abs - 20)).is_ok()
            && reader.read_exact(&mut loc).is_ok()
            && loc[0..4] == [0x50, 0x4b, 0x06, 0x07]
        {
            let z64_off = u64::from_le_bytes(loc[8..16].try_into().unwrap());
            let mut z64 = [0u8; 56];
            if reader.seek(SeekFrom::Start(z64_off)).is_ok()
                && reader.read_exact(&mut z64).is_ok()
                && z64[0..4] == [0x50, 0x4b, 0x06, 0x06]
            {
                total_entries = u64::from_le_bytes(z64[32..40].try_into().unwrap());
                cd_size = u64::from_le_bytes(z64[40..48].try_into().unwrap());
                cd_offset = u64::from_le_bytes(z64[48..56].try_into().unwrap());
            }
        }
    }

    if cd_offset > file_len || cd_offset.saturating_add(cd_size) > file_len {
        return Err("Invalid ZIP archive: Central Directory out of bounds".to_string());
    }

    reader
        .seek(SeekFrom::Start(cd_offset))
        .map_err(|e| format!("Failed to seek ZIP Central Directory: {}", e))?;

    let mut file_count: u64 = 0;
    let mut groups: HashSet<String> = HashSet::new();
    let mut total_uncomp: u64 = 0;
    let mut max_item: u64 = 0;
    let mut consumed: u64 = 0;
    let mut seen_entries: u64 = 0;
    let mut hdr = [0u8; 46];

    while consumed < cd_size && (total_entries == 0 || seen_entries < total_entries) {
        if cd_size - consumed < 46 {
            break;
        }
        reader
            .read_exact(&mut hdr)
            .map_err(|e| format!("Truncated ZIP Central Directory entry: {}", e))?;
        if hdr[0..4] != [0x50, 0x4b, 0x01, 0x02] {
            return Err("Invalid ZIP Central Directory header signature".to_string());
        }
        seen_entries += 1;
        let uncomp32 = u32::from_le_bytes([hdr[24], hdr[25], hdr[26], hdr[27]]);
        let name_len = u16::from_le_bytes([hdr[28], hdr[29]]) as usize;
        let extra_len = u16::from_le_bytes([hdr[30], hdr[31]]) as usize;
        let comment_len = u16::from_le_bytes([hdr[32], hdr[33]]) as usize;

        let mut name_buf = vec![0u8; name_len];
        reader
            .read_exact(&mut name_buf)
            .map_err(|e| format!("Truncated ZIP entry name: {}", e))?;
        let mut extra_buf = vec![0u8; extra_len];
        if extra_len > 0 {
            reader
                .read_exact(&mut extra_buf)
                .map_err(|e| format!("Truncated ZIP extra field: {}", e))?;
        }
        if comment_len > 0 {
            reader
                .seek(SeekFrom::Current(comment_len as i64))
                .map_err(|e| format!("Truncated ZIP entry comment: {}", e))?;
        }
        consumed = consumed.saturating_add(46 + name_len as u64 + extra_len as u64 + comment_len as u64);

        let mut uncomp = uncomp32 as u64;
        if uncomp32 == 0xFFFF_FFFF {
            let mut pos = 0;
            while pos + 4 <= extra_buf.len() {
                let id = u16::from_le_bytes([extra_buf[pos], extra_buf[pos + 1]]);
                let sz = u16::from_le_bytes([extra_buf[pos + 2], extra_buf[pos + 3]]) as usize;
                pos += 4;
                if id == 0x0001 && sz >= 8 && pos + 8 <= extra_buf.len() {
                    uncomp = u64::from_le_bytes(extra_buf[pos..pos + 8].try_into().unwrap());
                    break;
                }
                pos = pos.saturating_add(sz);
            }
        }

        let name = String::from_utf8_lossy(&name_buf);
        if !name.is_empty() && !name.ends_with('/') && !name.ends_with('\\') {
            file_count += 1;
            total_uncomp = total_uncomp.saturating_add(uncomp);
            if uncomp > max_item {
                max_item = uncomp;
            }
            groups.insert(top_level_group(&name));
        }
    }

    Ok((file_count, groups, total_uncomp, max_item))
}

fn inspect_repack_archive_with_7z(path: &str, sz_exe: &str) -> Value {
    let sz_available = !sz_exe.is_empty();
    let p = Path::new(path);
    if path.trim().is_empty() || !p.is_file() {
        return json!({
            "ok": false,
            "path": path,
            "size": 0,
            "orig_archive_bytes": 0,
            "file_count": 0,
            "group_count": 0,
            "folder_count": 0,
            "total_uncompressed_bytes": 0,
            "max_item_bytes": 0,
            "sz_available": sz_available,
            "error": "Archive file not found"
        });
    }
    let size = fs::metadata(p).map(|m| m.len()).unwrap_or(0);
    let is_zip = p
        .extension()
        .and_then(|s| s.to_str())
        .map(|s| s.eq_ignore_ascii_case("zip"))
        .unwrap_or(false);

    if sz_available {
        match Command::new(sz_exe)
            .args(["l", "-slt", path])
            .creation_flags(CREATE_NO_WINDOW)
            .output()
        {
            Ok(out) if out.status.success() => {
                let text = String::from_utf8_lossy(&out.stdout);
                let (file_count, groups, total_uncomp, max_item) = parse_7z_slt_output(&text);
                return json!({
                    "ok": true,
                    "path": path,
                    "size": size,
                    "orig_archive_bytes": size,
                    "file_count": file_count,
                    "group_count": groups.len(),
                    "folder_count": groups.len(),
                    "total_uncompressed_bytes": total_uncomp,
                    "max_item_bytes": max_item,
                    "sz_available": true
                });
            }
            Ok(out) => {
                let stderr = String::from_utf8_lossy(&out.stderr).trim().to_string();
                let err = if !stderr.is_empty() {
                    stderr
                } else {
                    format!("7z failed to inspect archive (exit {:?})", out.status.code())
                };
                return json!({
                    "ok": false,
                    "path": path,
                    "size": size,
                    "orig_archive_bytes": size,
                    "file_count": 0,
                    "group_count": 0,
                    "folder_count": 0,
                    "total_uncompressed_bytes": 0,
                    "max_item_bytes": 0,
                    "sz_available": true,
                    "error": err
                });
            }
            Err(e) => {
                if !is_zip {
                    return json!({
                        "ok": false,
                        "path": path,
                        "size": size,
                        "orig_archive_bytes": size,
                        "file_count": 0,
                        "group_count": 0,
                        "folder_count": 0,
                        "total_uncompressed_bytes": 0,
                        "max_item_bytes": 0,
                        "sz_available": false,
                        "error": format!("Failed to run 7z: {}", e)
                    });
                }
            }
        }
    }

    if is_zip {
        match inspect_zip_central_directory(p) {
            Ok((file_count, groups, total_uncomp, max_item)) => json!({
                "ok": true,
                "path": path,
                "size": size,
                "orig_archive_bytes": size,
                "file_count": file_count,
                "group_count": groups.len(),
                "folder_count": groups.len(),
                "total_uncompressed_bytes": total_uncomp,
                "max_item_bytes": max_item,
                "sz_available": sz_available
            }),
            Err(e) => json!({
                "ok": false,
                "path": path,
                "size": size,
                "orig_archive_bytes": size,
                "file_count": 0,
                "group_count": 0,
                "folder_count": 0,
                "total_uncompressed_bytes": 0,
                "max_item_bytes": 0,
                "sz_available": sz_available,
                "error": e
            }),
        }
    } else {
        json!({
            "ok": false,
            "path": path,
            "size": size,
            "orig_archive_bytes": size,
            "file_count": 0,
            "group_count": 0,
            "folder_count": 0,
            "total_uncompressed_bytes": 0,
            "max_item_bytes": 0,
            "sz_available": false,
            "error": "7-Zip (7z.exe) is not installed; cannot inspect this archive format"
        })
    }
}

pub fn inspect_repack_archive(args: Vec<Value>) -> Value {
    let path = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let sz_exe = find_7z_exe();
    inspect_repack_archive_with_7z(path, &sz_exe)
}

static REPACK_TMP_SEQ: AtomicU64 = AtomicU64::new(0);

fn unique_repack_temp_dir() -> PathBuf {
    let seq = REPACK_TMP_SEQ.fetch_add(1, Ordering::Relaxed);
    std::env::temp_dir().join(format!("prism_repack_{}_{}", std::process::id(), seq))
}

pub fn start_repack_archive(
    task_state: Arc<Mutex<TaskState>>,
    emit: EventEmitter,
    args: Vec<Value>,
) -> Value {
    let Some(guard) = try_begin_task(&task_state) else {
        return json!({ "ok": false, "error": "Another task is already running" });
    };
    std::thread::spawn(move || {
        let _guard = guard;
        let t_all = std::time::Instant::now();
        let archive_path = args.first().and_then(|v| v.as_str()).unwrap_or("").to_string();
        let out_path = args.get(1).and_then(|v| v.as_str()).unwrap_or("").to_string();
        let level = args.get(3).and_then(|v| v.as_u64()).unwrap_or(5).clamp(1, 9);
        let img_mode = args.get(4).and_then(|v| v.as_str()).unwrap_or("off").to_ascii_lowercase();
        let vid_mode = args.get(5).and_then(|v| v.as_str()).unwrap_or("off").to_ascii_lowercase();
        let req_threads = args.get(7).and_then(|v| v.as_u64()).unwrap_or(0);
        let aud_mode = args.get(8).and_then(|v| v.as_str()).unwrap_or("off").to_ascii_lowercase();

        let threads = if req_threads > 0 {
            req_threads.clamp(1, 64)
        } else {
            let logical = std::thread::available_parallelism().map(|n| n.get() as u64).unwrap_or(4);
            logical.saturating_sub(2).clamp(1, 16)
        };
        let lvl_str = level.to_string();
        let threads_str = threads.to_string();
        let media_requested = (!img_mode.is_empty() && img_mode != "off")
            || (!vid_mode.is_empty() && vid_mode != "off")
            || (!aud_mode.is_empty() && aud_mode != "off");

        let orig = fs::metadata(&archive_path).map(|m| m.len()).unwrap_or(0);
        emit("task_start", json!({ "task": "repack_archive", "orig_bytes": orig, "level": level }));

        if archive_path.is_empty() || !Path::new(&archive_path).exists() {
            emit("task_done", json!({ "ok": false, "task": "repack_archive", "error": "Archive path does not exist" }));
            return;
        }
        let Some(prism_exe) = crate::prism_cli::find_prism_exe() else {
            emit("task_done", json!({ "ok": false, "task": "repack_archive", "error": "prism.exe not found" }));
            return;
        };

        let target_out = if out_path.is_empty() {
            Path::new(&archive_path).with_extension("prism").to_string_lossy().to_string()
        } else {
            out_path
        };

        let mut repack_ok = false;
        let mut cancelled = false;
        let mut err_msg = String::new();
        let mut used_fallback = media_requested;

        // Fast path: native zero-temp-disk parallel streaming repack via `prism.exe r`
        if !media_requested {
            emit("task_progress", json!({ "task": "repack_archive", "pct": 20, "phase": "Repacking", "msg": "Streaming repack to PRISM...", "processed_bytes": 0, "orig_bytes": orig, "out_bytes": 0, "speed_bps": 0, "avg_speed_bps": 0, "eta_sec": 0 }));
            let mut cmd = crate::prism_cli::new_command_no_window(&prism_exe);
            cmd.args(["r", &archive_path, &target_out, "--level", &lvl_str, "--threads", &threads_str, "-y"]);
            crate::settings_win::append_device_arg(&mut cmd);
            match run_command_tracked(&task_state, cmd) {
                TrackedStatus::Cancelled => {
                    cancelled = true;
                    err_msg = "Cancelled".to_string();
                    let _ = fs::remove_file(&target_out);
                }
                TrackedStatus::Exited(0) => {
                    repack_ok = true;
                }
                TrackedStatus::Exited(4) => {
                    err_msg = "Archive is password-protected".to_string();
                }
                TrackedStatus::Exited(3) => {
                    used_fallback = true;
                }
                TrackedStatus::Exited(_) | TrackedStatus::SpawnError(_) => {
                    err_msg = "Streaming repack failed".to_string();
                }
            }
        }

        if used_fallback && !repack_ok && !cancelled && err_msg.is_empty() {
            let sz_exe = find_7z_exe();
            let tmp_dir = unique_repack_temp_dir();
            let _ = fs::remove_dir_all(&tmp_dir);
            let _ = fs::create_dir_all(&tmp_dir);
            emit("task_progress", json!({ "task": "repack_archive", "pct": 15, "phase": "Extracting", "msg": "Extracting archive for repack...", "processed_bytes": 0, "orig_bytes": orig, "out_bytes": 0, "speed_bps": 0, "avg_speed_bps": 0, "eta_sec": 0 }));
            let ext_res = if !sz_exe.is_empty() {
                run_cmd_quiet_tracked(Some(&task_state), &sz_exe, &["x", &archive_path, &format!("-o{}", tmp_dir.to_string_lossy()), "-y", "-mmt=on"])
            } else {
                run_cmd_quiet_tracked(Some(&task_state), "tar.exe", &["-xf", &archive_path, "-C", &tmp_dir.to_string_lossy()])
            };
            match ext_res {
                None => {
                    let _ = fs::remove_dir_all(&tmp_dir);
                    let _ = fs::remove_file(&target_out);
                    emit("task_done", json!({ "ok": false, "cancelled": true, "task": "repack_archive", "elapsed": t_all.elapsed().as_secs_f64(), "error": "Cancelled" }));
                    return;
                }
                Some(false) => {
                    let _ = fs::remove_dir_all(&tmp_dir);
                    emit("task_done", json!({ "ok": false, "task": "repack_archive", "elapsed": t_all.elapsed().as_secs_f64(), "error": "Archive extraction failed" }));
                    return;
                }
                Some(true) => {}
            }
            emit("task_progress", json!({ "task": "repack_archive", "pct": 55, "phase": "Compressing", "msg": "Compressing to PRISM...", "processed_bytes": 0, "orig_bytes": orig, "out_bytes": 0, "speed_bps": 0, "avg_speed_bps": 0, "eta_sec": 0 }));
            let mut c_cmd = crate::prism_cli::new_command_no_window(&prism_exe);
            c_cmd.args(["c", &tmp_dir.to_string_lossy(), &target_out, "--level", &lvl_str, "--threads", &threads_str, "-y"]);
            crate::settings_win::append_device_arg(&mut c_cmd);
            match run_command_tracked(&task_state, c_cmd) {
                TrackedStatus::Cancelled => {
                    cancelled = true;
                    err_msg = "Cancelled".to_string();
                    let _ = fs::remove_file(&target_out);
                }
                TrackedStatus::Exited(0) => {
                    repack_ok = true;
                }
                TrackedStatus::Exited(_) | TrackedStatus::SpawnError(_) => {
                    err_msg = "prism compression failed".to_string();
                }
            }
            let _ = fs::remove_dir_all(&tmp_dir);
        }

        let outb = crate::prism_cli::archive_total_size(&target_out);
        let (ratio, savings) = crate::prism_cli::ratio_and_savings(orig, outb);
        emit("task_done", json!({ "ok": repack_ok, "cancelled": cancelled, "task": "repack_archive", "output": target_out, "output_archive": target_out, "pct": if repack_ok { 100 } else { 0 }, "elapsed": t_all.elapsed().as_secs_f64(), "orig_bytes": orig, "out_bytes": outb, "ratio_pct": ratio, "savings_pct": savings, "avg_speed_bps": 0, "error": if repack_ok { "" } else { err_msg.as_str() } }));
    });
    json!({ "ok": true })
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::{Arc, Mutex};

    #[test]
    fn restore_extracted_media_ignores_traversal_and_emits_task_progress() {
        let base = std::env::temp_dir().join(format!("prism_repack_sec_{}", std::process::id()));
        let _ = fs::remove_dir_all(&base);
        let out_dir = base.join("out");
        fs::create_dir_all(&out_dir).unwrap();
        let outside = base.join("outside.txt");
        fs::write(&outside, b"keep-me").unwrap();

        let manifest = json!({
            "entries": [
                {
                    "kind": "image",
                    "codec": "jxl",
                    "orig_rel": "../outside.txt",
                    "new_rel": "../outside.jxl"
                },
                {
                    "kind": "video",
                    "codec": "av1",
                    "orig_rel": "C:\\Windows\\System32\\evil.mp4",
                    "new_rel": "foo.mp4"
                }
            ]
        });
        fs::write(out_dir.join(MANIFEST_NAME), manifest.to_string()).unwrap();

        let events: Arc<Mutex<Vec<String>>> = Arc::new(Mutex::new(Vec::new()));
        let ev_clone = events.clone();
        let emit: EventEmitter = Arc::new(move |ev: &str, _| {
            ev_clone.lock().unwrap().push(ev.to_string());
        });
        restore_extracted_media(&out_dir, "restore", "restore", &emit);

        assert!(outside.is_file());
        assert_eq!(fs::read(&outside).unwrap(), b"keep-me");
        let seen = events.lock().unwrap().clone();
        assert!(seen.contains(&"task_progress".to_string()), "events: {:?}", seen);
        assert!(!seen.contains(&"progress".to_string()), "events: {:?}", seen);
        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn reencode_optimizer_items_converts_png_to_webp_and_saves_bytes() {
        let caps = detect_media_capabilities();
        if caps["ffmpeg"].as_str().unwrap_or("").is_empty() && caps["cwebp"].as_str().unwrap_or("").is_empty() {
            return;
        }
        let base = std::env::temp_dir().join(format!("prism_reenc_ut_{}", std::process::id()));
        let _ = fs::remove_dir_all(&base);
        fs::create_dir_all(&base).unwrap();
        let src_png = base.join("test_big.png");
        let ffmpeg = caps["ffmpeg"].as_str().unwrap_or("");
        if ffmpeg.is_empty() {
            return;
        }
        // Generate a large 512x512 RGB test image PNG via ffmpeg (compressible by lossless WebP)
        let gen_ok = run_cmd_quiet(
            ffmpeg,
            &[
                "-y", "-hide_banner", "-loglevel", "error",
                "-f", "lavfi", "-i", "testsrc=size=512x512:rate=1",
                "-frames:v", "1", "-compression_level", "0",
                &src_png.to_string_lossy(),
            ],
        );
        assert!(gen_ok && src_png.is_file(), "failed to generate test PNG");
        let orig_sz = fs::metadata(&src_png).unwrap().len();

        let emit: EventEmitter = Arc::new(|_, _| {});
        let out_dir = base.join("out_folder");
        let ts = Arc::new(Mutex::new(TaskState::default()));
        let res_folder = reencode_optimizer_items(
            ts.clone(),
            emit.clone(),
            vec![
                json!([src_png.to_string_lossy().to_string()]),
                json!("webp"),
                json!("off"),
                json!("folder"),
                json!(out_dir.to_string_lossy().to_string()),
                json!(true),
            ],
        );
        assert_eq!(res_folder["ok"], json!(true), "folder reencode failed: {}", res_folder);
        assert_eq!(res_folder["converted_count"], json!(1));
        assert!(src_png.is_file(), "folder mode must keep original");
        let out_webp = out_dir.join("test_big.webp");
        assert!(out_webp.is_file(), "expected test_big.webp in folder mode");
        assert!(fs::metadata(&out_webp).unwrap().len() < orig_sz);

        let res_del = reencode_optimizer_items(
            ts,
            emit,
            vec![
                json!([src_png.to_string_lossy().to_string()]),
                json!("webp"),
                json!("off"),
                json!("delete"),
                json!(""),
                json!(true),
            ],
        );
        assert_eq!(res_del["ok"], json!(true), "delete-mode reencode failed: {}", res_del);
        assert!(!src_png.exists(), "delete mode must remove original after saving webp");
        assert!(base.join("test_big.webp").is_file(), "expected test_big.webp in place");

        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn unique_repack_temp_dir_produces_distinct_paths() {
        let a = unique_repack_temp_dir();
        let b = unique_repack_temp_dir();
        assert_ne!(a, b);
        let pid = std::process::id().to_string();
        assert!(a.to_string_lossy().contains(&format!("prism_repack_{}_", pid)));
        assert!(b.to_string_lossy().contains(&format!("prism_repack_{}_", pid)));
    }

    #[test]
    fn parse_7z_slt_skips_archive_header_and_folders() {
        let sample = "\
7-Zip 24.09 (x64)

Listing archive: C:\\tmp\\bundle.zip

--
Path = C:\\tmp\\bundle.zip
Type = zip
Physical Size = 1024

----------
Path = docs
Folder = +
Size = 0

Path = docs\\readme.txt
Folder = -
Size = 512

Path = docs\\guide.txt
Folder = -
Size = 1024

Path = topfile.bin
Folder = -
Size = 256
";
        let (files, groups, total_uncomp, max_item) = parse_7z_slt_output(sample);
        assert_eq!(files, 3, "must not count archive header Path or Folder=+");
        assert_eq!(groups.len(), 2, "expected docs and _root_files, got {:?}", groups);
        assert!(groups.contains("docs"));
        assert!(groups.contains("_root_files"));
        assert_eq!(total_uncomp, 512 + 1024 + 256);
        assert_eq!(max_item, 1024);
    }

    fn build_minimal_stored_zip(entries: &[(&str, &[u8])]) -> Vec<u8> {
        let mut out = Vec::new();
        let mut central = Vec::new();
        for (name, data) in entries {
            let local_off = out.len() as u32;
            let name_b = name.as_bytes();
            let sz = data.len() as u32;
            // Local file header
            out.extend_from_slice(&[0x50, 0x4b, 0x03, 0x04]);
            out.extend_from_slice(&20u16.to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(&0u32.to_le_bytes());
            out.extend_from_slice(&sz.to_le_bytes());
            out.extend_from_slice(&sz.to_le_bytes());
            out.extend_from_slice(&(name_b.len() as u16).to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes());
            out.extend_from_slice(name_b);
            out.extend_from_slice(data);
            // Central directory header
            central.extend_from_slice(&[0x50, 0x4b, 0x01, 0x02]);
            central.extend_from_slice(&20u16.to_le_bytes());
            central.extend_from_slice(&20u16.to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&0u32.to_le_bytes());
            central.extend_from_slice(&sz.to_le_bytes());
            central.extend_from_slice(&sz.to_le_bytes());
            central.extend_from_slice(&(name_b.len() as u16).to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&0u16.to_le_bytes());
            central.extend_from_slice(&0u32.to_le_bytes());
            central.extend_from_slice(&local_off.to_le_bytes());
            central.extend_from_slice(name_b);
        }
        let cd_off = out.len() as u32;
        let cd_sz = central.len() as u32;
        out.extend_from_slice(&central);
        let n = entries.len() as u16;
        // EOCD
        out.extend_from_slice(&[0x50, 0x4b, 0x05, 0x06]);
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&n.to_le_bytes());
        out.extend_from_slice(&n.to_le_bytes());
        out.extend_from_slice(&cd_sz.to_le_bytes());
        out.extend_from_slice(&cd_off.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out
    }

    #[test]
    fn inspect_repack_archive_zip_fallback_without_7z_and_non_zip_error() {
        let base = std::env::temp_dir().join(format!("prism_inspect_ut_{}", std::process::id()));
        let _ = fs::remove_dir_all(&base);
        fs::create_dir_all(&base).unwrap();

        let zip_path = base.join("sample.zip");
        let zip_bytes = build_minimal_stored_zip(&[
            ("alpha/", b""),
            ("alpha/a.txt", b"hello world"),
            ("beta/b.bin", b"0123456789abcdef"),
            ("root.md", b"hi"),
        ]);
        fs::write(&zip_path, &zip_bytes).unwrap();

        let res_zip = inspect_repack_archive_with_7z(&zip_path.to_string_lossy(), "");
        assert_eq!(res_zip["ok"], json!(true), "{}", res_zip);
        assert_eq!(res_zip["sz_available"], json!(false));
        assert_eq!(res_zip["file_count"], json!(3));
        assert_eq!(res_zip["group_count"], json!(3));
        assert_eq!(res_zip["total_uncompressed_bytes"], json!(11 + 16 + 2));
        assert_eq!(res_zip["max_item_bytes"], json!(16));

        let non_zip = base.join("sample.7z");
        fs::write(&non_zip, b"not a zip").unwrap();
        let res_7z = inspect_repack_archive_with_7z(&non_zip.to_string_lossy(), "");
        assert_eq!(res_7z["ok"], json!(false), "must fail instead of silent file_count=0: {}", res_7z);
        assert_eq!(res_7z["sz_available"], json!(false));
        assert!(!res_7z["error"].as_str().unwrap_or("").is_empty());

        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn start_media_restore_reports_errors_on_empty_or_missing_manifest() {
        let wait_done = |args: Vec<Value>| -> Value {
            let done: Arc<Mutex<Option<Value>>> = Arc::new(Mutex::new(None));
            let done_c = done.clone();
            let emit: EventEmitter = Arc::new(move |ev: &str, data: Value| {
                if ev == "task_done" {
                    *done_c.lock().unwrap() = Some(data);
                }
            });
            let ts = Arc::new(Mutex::new(TaskState::default()));
            let r = start_media_restore(ts, emit, args);
            assert_eq!(r["ok"], json!(true));
            for _ in 0..200 {
                if let Some(v) = done.lock().unwrap().clone() {
                    return v;
                }
                std::thread::sleep(std::time::Duration::from_millis(10));
            }
            panic!("timed out waiting for start_media_restore task_done");
        };

        let empty_res = wait_done(vec![json!("")]);
        assert_eq!(empty_res["ok"], json!(false), "empty out_dir must fail: {}", empty_res);
        assert!(!empty_res["error"].as_str().unwrap_or("").is_empty());

        let base = std::env::temp_dir().join(format!("prism_restore_err_{}", std::process::id()));
        let _ = fs::remove_dir_all(&base);
        fs::create_dir_all(&base).unwrap();
        let no_man_res = wait_done(vec![json!(base.to_string_lossy().to_string())]);
        assert_eq!(no_man_res["ok"], json!(false), "missing manifest must fail: {}", no_man_res);
        assert!(no_man_res["error"].as_str().unwrap_or("").contains("manifest"), "{}", no_man_res);
        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn task_state_guards_reject_concurrent_media_and_repack_tasks() {
        let ts = Arc::new(Mutex::new(TaskState::default()));
        let emit: EventEmitter = Arc::new(|_, _| {});
        ts.lock().unwrap().running = true;

        let r1 = start_media_reencode(ts.clone(), emit.clone(), vec![]);
        assert_eq!(r1["ok"], json!(false));
        assert!(r1["error"].as_str().unwrap_or("").contains("already running"));

        let r2 = start_media_restore(ts.clone(), emit.clone(), vec![json!("C:\\tmp")]);
        assert_eq!(r2["ok"], json!(false));
        assert!(r2["error"].as_str().unwrap_or("").contains("already running"));

        let r3 = start_repack_archive(ts.clone(), emit.clone(), vec![json!("C:\\tmp\\a.zip")]);
        assert_eq!(r3["ok"], json!(false));
        assert!(r3["error"].as_str().unwrap_or("").contains("already running"));

        let r4 = reencode_optimizer_items(ts.clone(), emit, vec![json!(["C:\\tmp\\a.png"])]);
        assert_eq!(r4["ok"], json!(false));
        assert!(r4["error"].as_str().unwrap_or("").contains("already running"));
    }

    #[test]
    fn reencode_optimizer_items_emits_task_events_and_honors_cancel() {
        let base = std::env::temp_dir().join(format!("prism_reenc_ev_{}", std::process::id()));
        let _ = fs::remove_dir_all(&base);
        fs::create_dir_all(&base).unwrap();
        let dummy = base.join("a.png");
        fs::write(&dummy, b"\x89PNG\r\n\x1a\n0000").unwrap();

        let ts = Arc::new(Mutex::new(TaskState::default()));
        let ts_for_emit = ts.clone();
        let events: Arc<Mutex<Vec<String>>> = Arc::new(Mutex::new(Vec::new()));
        let ev_c = events.clone();
        let emit: EventEmitter = Arc::new(move |ev: &str, _| {
            ev_c.lock().unwrap().push(ev.to_string());
            if ev == "task_start" {
                ts_for_emit.lock().unwrap().cancel_flag.store(true, Ordering::SeqCst);
            }
        });

        let res = reencode_optimizer_items(
            ts.clone(),
            emit,
            vec![
                json!([dummy.to_string_lossy().to_string()]),
                json!("webp"),
                json!("off"),
                json!("folder"),
                json!(base.join("out").to_string_lossy().to_string()),
                json!(true),
            ],
        );
        assert_eq!(res["ok"], json!(false), "{}", res);
        assert_eq!(res["cancelled"], json!(true), "{}", res);
        assert!(!ts.lock().unwrap().running, "TaskState.running must be released");
        let seen = events.lock().unwrap().clone();
        assert!(seen.contains(&"task_start".to_string()), "{:?}", seen);
        assert!(seen.contains(&"task_done".to_string()), "{:?}", seen);

        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn hybrid_safe_filter_protects_small_icons_and_app_formats() {
        let base = std::env::temp_dir().join(format!("prism_hyb_ut_{}", std::process::id()));
        let _ = fs::remove_dir_all(&base);
        fs::create_dir_all(base.join("icons")).unwrap();
        fs::create_dir_all(base.join("photos")).unwrap();

        let big_photo = base.join("photos").join("vacation.png");
        fs::write(&big_photo, vec![0x89u8; 200 * 1024]).unwrap();
        assert!(is_hybrid_safe_to_reencode(&big_photo, 200 * 1024));

        // Too small (< 128 KiB)
        let small_png = base.join("photos").join("tiny.png");
        fs::write(&small_png, vec![0x89u8; 32 * 1024]).unwrap();
        assert!(!is_hybrid_safe_to_reencode(&small_png, 32 * 1024));

        // Icon / favicon / UI folder protected even if large
        let icon_name = base.join("photos").join("icon_app.png");
        fs::write(&icon_name, vec![0x89u8; 200 * 1024]).unwrap();
        assert!(!is_hybrid_safe_to_reencode(&icon_name, 200 * 1024));

        let fav_name = base.join("photos").join("favicon-512.png");
        fs::write(&fav_name, vec![0x89u8; 200 * 1024]).unwrap();
        assert!(!is_hybrid_safe_to_reencode(&fav_name, 200 * 1024));

        let in_icons_dir = base.join("icons").join("shield.png");
        fs::write(&in_icons_dir, vec![0x89u8; 200 * 1024]).unwrap();
        assert!(!is_hybrid_safe_to_reencode(&in_icons_dir, 200 * 1024));

        // App-critical formats protected
        assert!(!is_hybrid_safe_to_reencode(&base.join("app.ico"), 300 * 1024));
        assert!(!is_hybrid_safe_to_reencode(&base.join("tex.dds"), 300 * 1024));
        assert!(!is_hybrid_safe_to_reencode(&base.join("vec.svg"), 300 * 1024));
        assert!(!is_hybrid_safe_to_reencode(&base.join("already.webp"), 300 * 1024));
        assert!(!is_hybrid_safe_to_reencode(&base.join("already.opus"), 300 * 1024));

        // Header magic pre-skip catches disguised WebP / AVIF / Opus
        let disguised_webp = base.join("photos").join("fake.png");
        let mut webp_bytes = b"RIFF\x00\x00\x00\x00WEBP".to_vec();
        webp_bytes.resize(200 * 1024, 0);
        fs::write(&disguised_webp, &webp_bytes).unwrap();
        assert!(!is_hybrid_safe_to_reencode(&disguised_webp, 200 * 1024));
        assert!(should_fast_skip_media(&disguised_webp, "png", 200 * 1024, "webp", "off"));

        // Max-space skips < 16 KiB
        assert!(should_fast_skip_media(&small_png, "png", 8 * 1024, "webp", "off"));
        assert!(!should_fast_skip_media(&big_photo, "png", 200 * 1024, "webp", "off"));

        let _ = fs::remove_dir_all(&base);
    }

    #[test]
    fn media_worker_count_is_bounded() {
        let w = media_worker_count();
        assert!((1..=4).contains(&w), "expected 1..=4 workers, got {}", w);
    }

    #[test]
    fn parallel_media_batch_fast_skips_and_handles_multiple_files() {
        let base = std::env::temp_dir().join(format!("prism_par_ut_{}", std::process::id()));
        let _ = fs::remove_dir_all(&base);
        fs::create_dir_all(&base).unwrap();
        for i in 0..6 {
            // Small files (< 16 KiB) are fast-skipped without spawning external encoders
            let p = base.join(format!("small_{}.png", i));
            fs::write(&p, vec![0x89u8; 1024]).unwrap();
        }
        let ts = Arc::new(Mutex::new(TaskState::default()));
        let emit: EventEmitter = Arc::new(|_, _| {});
        let res = reencode_optimizer_items(
            ts,
            emit,
            vec![
                json!([base.to_string_lossy().to_string()]),
                json!("hybrid"),
                json!("off"),
                json!("folder"),
                json!(base.join("out").to_string_lossy().to_string()),
                json!(false),
            ],
        );
        assert_eq!(res["cancelled"], json!(false));
        assert_eq!(res["skipped_count"], json!(6));
        assert_eq!(res["converted_count"], json!(0));
        let _ = fs::remove_dir_all(&base);
    }
}
