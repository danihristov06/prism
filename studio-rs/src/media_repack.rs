use crate::prism_cli::EventEmitter;
use base64::Engine as _;
use serde_json::{json, Value};
use std::collections::HashSet;
use std::fs;
use std::io::Read;
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::{Arc, Mutex, OnceLock};
use walkdir::WalkDir;

const CREATE_NO_WINDOW: u32 = 0x0800_0000;
const MANIFEST_NAME: &str = "__prism_media_manifest__.json";

static CAP_CACHE: OnceLock<Mutex<Option<Value>>> = OnceLock::new();

fn cap_cache() -> &'static Mutex<Option<Value>> {
    CAP_CACHE.get_or_init(|| Mutex::new(None))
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

    for (sp, rp) in &files_to_stage {
        let dst = stage_dir.join(rp.replace('/', "\\"));
        if let Some(parent) = dst.parent() {
            let _ = fs::create_dir_all(parent);
        }
        let ext = sp.extension().and_then(|s| s.to_str()).unwrap_or("").to_lowercase();
        let img_k = detect_image_kind(sp);

        if img_mode != "off" && !img_k.is_empty() {
            let orig_sz = fs::metadata(sp).map(|m| m.len()).unwrap_or(0);
            let mut converted = false;
            let mut new_rel = rp.clone();
            let mut codec = "native";

            if (img_mode == "jxl" || img_mode == "hybrid") && !cjxl.is_empty() {
                let jxl_dst = dst.with_extension("jxl");
                if run_cmd_quiet(&cjxl, &[&sp.to_string_lossy(), &jxl_dst.to_string_lossy(), "-d", "0", "-e", "7"])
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
            if !converted && (img_mode == "webp" || img_mode == "hybrid") && (!cwebp.is_empty() || !ffmpeg.is_empty()) {
                let webp_dst = dst.with_extension("webp");
                let ok = if !cwebp.is_empty() {
                    run_cmd_quiet(&cwebp, &["-lossless", "-q", "100", &sp.to_string_lossy(), "-o", &webp_dst.to_string_lossy()])
                } else {
                    run_cmd_quiet(&ffmpeg, &["-y", "-hide_banner", "-loglevel", "error", "-i", &sp.to_string_lossy(), "-lossless", "1", &webp_dst.to_string_lossy()])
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
            } else if !ect.is_empty() {
                let _ = fs::copy(sp, &dst);
                let _ = run_cmd_quiet(&ect, &["-9", "--strict", &dst.to_string_lossy()]);
                converted = true;
            }

            if !converted {
                if fs::hard_link(sp, &dst).is_err() {
                    let _ = fs::copy(sp, &dst);
                }
            } else if let Ok(mut m) = manifest_entries.lock() {
                m.push(json!({
                    "kind": "image",
                    "codec": codec,
                    "orig_rel": rp,
                    "new_rel": new_rel,
                    "orig_ext": ext,
                    "orig_kind": img_k,
                }));
            }
        } else if vid_mode != "off" && is_video_ext(&ext) && !ffmpeg.is_empty() {
            vid_jobs.push((sp.clone(), rp.clone()));
        } else if aud_mode != "off" && is_audio_ext(&ext) && !ffmpeg.is_empty() && ext != "flac" {
            let flac_dst = dst.with_extension("flac");
            if run_cmd_quiet(&ffmpeg, &["-y", "-hide_banner", "-loglevel", "error", "-i", &sp.to_string_lossy(), &flac_dst.to_string_lossy()])
                && flac_dst.is_file()
            {
                let new_rel = Path::new(rp).with_extension("flac").to_string_lossy().replace('\\', "/");
                if let Ok(mut m) = manifest_entries.lock() {
                    m.push(json!({
                        "kind": "audio",
                        "codec": "flac",
                        "orig_rel": rp,
                        "new_rel": new_rel,
                    }));
                }
            } else {
                let _ = fs::copy(sp, &dst);
            }
        } else {
            let _ = fs::copy(sp, &dst);
        }
    }

    // Video transcode: cap AMD _amf workers to 1, otherwise up to 2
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
                let ok = run_cmd_quiet(
                    &ffmpeg_c,
                    &[
                        "-y", "-hide_banner", "-loglevel", "error",
                        "-i", &sp.to_string_lossy(),
                        "-c:v", &enc_c,
                        "-c:a", "copy",
                        "-map_metadata", "0",
                        &mp4_dst.to_string_lossy(),
                    ],
                );
                if ok && mp4_dst.is_file() {
                    let orig_sz = fs::metadata(&sp).map(|m| m.len()).unwrap_or(0);
                    let new_sz = fs::metadata(&mp4_dst).map(|m| m.len()).unwrap_or(orig_sz);
                    if new_sz < orig_sz {
                        let new_rel = Path::new(&rp).with_extension("mp4").to_string_lossy().replace('\\', "/");
                        if let Ok(mut m) = man_c.lock() {
                            m.push(json!({
                                "kind": "video",
                                "codec": enc_c,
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

pub fn restore_extracted_media(
    out_dir: &Path,
    restore_img: &str,
    restore_vid: &str,
    emit: &EventEmitter,
) {
    let mpath = out_dir.join(MANIFEST_NAME);
    if !mpath.is_file() {
        return;
    }
    let Ok(raw) = fs::read_to_string(&mpath) else {
        return;
    };
    let Ok(data) = serde_json::from_str::<Value>(&raw) else {
        return;
    };
    let Some(entries) = data.get("entries").and_then(|e| e.as_array()) else {
        return;
    };

    let caps = detect_media_capabilities();
    let ffmpeg = caps["ffmpeg"].as_str().unwrap_or("");
    let djxl = caps["djxl"].as_str().unwrap_or("");
    let do_img = restore_img != "keep" && restore_img != "off";
    let do_vid = restore_vid != "keep" && restore_vid != "off";

    emit("task_progress", json!({ "pct": 92, "msg": "Restoring media..." }));

    for e in entries {
        let kind = e.get("kind").and_then(|v| v.as_str()).unwrap_or("");
        let codec = e.get("codec").and_then(|v| v.as_str()).unwrap_or("");
        let orig_rel = e.get("orig_rel").and_then(|v| v.as_str()).unwrap_or("");
        let new_rel = e.get("new_rel").and_then(|v| v.as_str()).unwrap_or("");
        let (Some(orig_sub), Some(new_sub)) = (
            crate::prism_cli::safe_rel_subpath(orig_rel),
            crate::prism_cli::safe_rel_subpath(new_rel),
        ) else {
            continue;
        };
        let new_p = out_dir.join(new_sub);
        let orig_p = out_dir.join(orig_sub);
        if !new_p.is_file() {
            continue;
        }
        if kind == "image" && do_img {
            let ok = if codec == "jxl" && !djxl.is_empty() {
                run_cmd_quiet(djxl, &[&new_p.to_string_lossy(), &orig_p.to_string_lossy()])
            } else if codec == "webp" && !ffmpeg.is_empty() {
                run_cmd_quiet(ffmpeg, &["-y", "-hide_banner", "-loglevel", "error", "-i", &new_p.to_string_lossy(), &orig_p.to_string_lossy()])
            } else {
                false
            };
            if ok && orig_p.is_file() && new_p != orig_p {
                let _ = fs::remove_file(&new_p);
            }
        } else if kind == "video" && do_vid && !ffmpeg.is_empty() {
            let tmp_out = orig_p.with_extension("tmp.mp4");
            let ok = run_cmd_quiet(
                ffmpeg,
                &[
                    "-y", "-hide_banner", "-loglevel", "error",
                    "-i", &new_p.to_string_lossy(),
                    "-c:v", "libx264", "-crf", "18", "-preset", "fast",
                    "-c:a", "copy", "-map_metadata", "0",
                    &tmp_out.to_string_lossy(),
                ],
            );
            if ok && tmp_out.is_file() {
                let _ = fs::rename(&tmp_out, &orig_p);
                if new_p != orig_p {
                    let _ = fs::remove_file(&new_p);
                }
            } else {
                let _ = fs::remove_file(&tmp_out);
            }
        } else if kind == "audio" && !ffmpeg.is_empty() && new_p != orig_p {
            let ok = run_cmd_quiet(ffmpeg, &["-y", "-hide_banner", "-loglevel", "error", "-i", &new_p.to_string_lossy(), &orig_p.to_string_lossy()]);
            if ok && orig_p.is_file() {
                let _ = fs::remove_file(&new_p);
            }
        }
    }
    let _ = fs::remove_file(&mpath);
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

/// Re-encodes one media file into a temp file inside `dst_dir` with a strict size-gain gate.
/// Returns `Ok(Some((tmp_path, final_ext, codec_name, orig_bytes, new_bytes)))` when smaller,
/// `Ok(None)` when skipped (unsupported/off mode or output not smaller), or `Err(reason)`.
fn reencode_single_media_file(
    src: &Path,
    dst_dir: &Path,
    img_mode: &str,
    vid_mode: &str,
    aud_mode: &str,
    caps: &Value,
    best_enc: &str,
    seq: u64,
) -> Result<Option<(PathBuf, String, String, u64, u64)>, String> {
    if !src.is_file() {
        return Err("File not found".to_string());
    }
    let ext = src
        .extension()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    let stem = src.file_stem().and_then(|s| s.to_str()).unwrap_or("media");
    let orig_sz = fs::metadata(src).map(|m| m.len()).unwrap_or(0);
    if orig_sz == 0 {
        return Ok(None);
    }

    let ffmpeg = caps["ffmpeg"].as_str().unwrap_or("");
    let cjxl = caps["cjxl"].as_str().unwrap_or("");
    let cwebp = caps["cwebp"].as_str().unwrap_or("");
    let ect = caps["ect"].as_str().unwrap_or("");

    let is_img = is_image_ext(&ext);
    let is_vid = is_video_ext(&ext);
    let is_aud = is_audio_ext(&ext);

    let (tmp_out, final_ext, codec_name, ok) = if is_img && img_mode != "off" {
        if img_mode == "jxl" {
            if cjxl.is_empty() {
                return Err("cjxl is not installed — switch image mode to Hybrid/WebP or install cjxl".to_string());
            }
            let tmp = unique_sibling_temp(dst_dir, stem, "jxl", seq);
            let ok = run_cmd_quiet(cjxl, &["-d", "0", "-e", "7", &src.to_string_lossy(), &tmp.to_string_lossy()]);
            (tmp, "jxl".to_string(), "jxl".to_string(), ok)
        } else if img_mode == "hybrid" && (ext == "jpg" || ext == "jpeg") && !cjxl.is_empty() {
            let tmp = unique_sibling_temp(dst_dir, stem, "jxl", seq);
            let ok = run_cmd_quiet(cjxl, &["-d", "0", "-e", "7", &src.to_string_lossy(), &tmp.to_string_lossy()]);
            (tmp, "jxl".to_string(), "jxl".to_string(), ok)
        } else if img_mode == "webp" || img_mode == "hybrid" {
            if cwebp.is_empty() && ffmpeg.is_empty() {
                return Err("Neither cwebp nor ffmpeg is installed for WebP re-encoding".to_string());
            }
            let tmp = unique_sibling_temp(dst_dir, stem, "webp", seq);
            let ok = if !cwebp.is_empty() {
                run_cmd_quiet(cwebp, &["-lossless", "-q", "100", &src.to_string_lossy(), "-o", &tmp.to_string_lossy()])
            } else {
                run_cmd_quiet(
                    ffmpeg,
                    &["-y", "-hide_banner", "-loglevel", "error", "-i", &src.to_string_lossy(), "-c:v", "libwebp", "-lossless", "1", &tmp.to_string_lossy()],
                )
            };
            (tmp, "webp".to_string(), "webp".to_string(), ok)
        } else if img_mode == "native" {
            if !ect.is_empty() {
                let tmp = unique_sibling_temp(dst_dir, stem, &ext, seq);
                if fs::copy(src, &tmp).is_err() {
                    return Err("Failed to copy file for native optimization".to_string());
                }
                let ok = run_cmd_quiet(ect, &["-9", "--strict", &tmp.to_string_lossy()]);
                (tmp, ext.clone(), "ect".to_string(), ok)
            } else if ext == "png" && !ffmpeg.is_empty() {
                let tmp = unique_sibling_temp(dst_dir, stem, "png", seq);
                let ok = run_cmd_quiet(
                    ffmpeg,
                    &["-y", "-hide_banner", "-loglevel", "error", "-i", &src.to_string_lossy(), "-compression_level", "9", &tmp.to_string_lossy()],
                );
                (tmp, "png".to_string(), "png".to_string(), ok)
            } else {
                return Err("ect is not installed for native image optimization".to_string());
            }
        } else {
            return Ok(None);
        }
    } else if is_vid && vid_mode != "off" {
        if ffmpeg.is_empty() {
            return Err("ffmpeg is not installed for video re-encoding".to_string());
        }
        let enc = if best_enc.is_empty() { "libx265" } else { best_enc };
        let tmp = unique_sibling_temp(dst_dir, stem, "mp4", seq);
        let ok = run_cmd_quiet(
            ffmpeg,
            &[
                "-y", "-hide_banner", "-loglevel", "error",
                "-i", &src.to_string_lossy(),
                "-c:v", enc,
                "-c:a", "copy",
                "-map_metadata", "0",
                &tmp.to_string_lossy(),
            ],
        );
        (tmp, "mp4".to_string(), enc.to_string(), ok)
    } else if is_aud && aud_mode != "off" && ext != "flac" {
        if ffmpeg.is_empty() {
            return Err("ffmpeg is not installed for audio re-encoding".to_string());
        }
        let tmp = unique_sibling_temp(dst_dir, stem, "flac", seq);
        let ok = run_cmd_quiet(
            ffmpeg,
            &["-y", "-hide_banner", "-loglevel", "error", "-i", &src.to_string_lossy(), &tmp.to_string_lossy()],
        );
        (tmp, "flac".to_string(), "flac".to_string(), ok)
    } else {
        return Ok(None);
    };

    if !ok || !tmp_out.is_file() {
        let _ = fs::remove_file(&tmp_out);
        return Err(format!("Encoder failed for {}", src.file_name().and_then(|s| s.to_str()).unwrap_or("file")));
    }

    let new_sz = fs::metadata(&tmp_out).map(|m| m.len()).unwrap_or(0);
    if new_sz == 0 || new_sz >= orig_sz {
        let _ = fs::remove_file(&tmp_out);
        return Ok(None);
    }

    Ok(Some((tmp_out, final_ext, codec_name, orig_sz, new_sz)))
}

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
    if folder_mode {
        let _ = fs::create_dir_all(&out_root);
        for (sp, base) in &all_non_media {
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

    for (idx, (sp, base)) in target_files.iter().enumerate() {
        let pct = ((idx * 95) / total.max(1)) as u64;
        emit(
            "task_progress",
            json!({
                "task": task_name,
                "pct": pct,
                "phase": "Re-encoding",
                "msg": format!("Re-encoding {} ({}/{})", sp.file_name().and_then(|s| s.to_str()).unwrap_or("file"), idx + 1, total),
                "processed_bytes": orig_bytes,
                "orig_bytes": orig_bytes,
                "out_bytes": out_bytes,
                "speed_bps": 0,
                "avg_speed_bps": 0,
                "eta_sec": 0
            }),
        );

        let dst_dir = if folder_mode {
            let rel = sp.strip_prefix(base).unwrap_or(sp.as_path());
            let d = out_root.join(rel).parent().unwrap_or(&out_root).to_path_buf();
            let _ = fs::create_dir_all(&d);
            d
        } else {
            sp.parent().unwrap_or(Path::new(".")).to_path_buf()
        };

        let sp_str = sp.to_string_lossy().to_string();
        let ext = sp.extension().and_then(|s| s.to_str()).unwrap_or("").to_ascii_lowercase();
        let kind = if is_image_ext(&ext) {
            "image"
        } else if is_video_ext(&ext) {
            "video"
        } else {
            "audio"
        };

        match reencode_single_media_file(sp, &dst_dir, img_mode, vid_mode, aud_mode, &caps, &best_enc, idx as u64) {
            Ok(None) => {
                skipped_count += 1;
                if folder_mode && copy_non_media {
                    let rel = sp.strip_prefix(base).unwrap_or(sp.as_path());
                    let dst = out_root.join(rel);
                    if let Some(par) = dst.parent() {
                        let _ = fs::create_dir_all(par);
                    }
                    let _ = fs::copy(sp, &dst);
                }
            }
            Ok(Some((tmp_out, final_ext, codec_name, o_sz, n_sz))) => {
                let desired = dst_dir.join(
                    sp.with_extension(&final_ext)
                        .file_name()
                        .unwrap_or_default(),
                );
                let final_path = if !folder_mode && desired == *sp {
                    desired
                } else {
                    collision_safe_path(&desired)
                };

                let placed = if folder_mode {
                    fs::rename(&tmp_out, &final_path).is_ok()
                } else if perm_delete {
                    if final_path == *sp {
                        let _ = fs::remove_file(sp);
                        fs::rename(&tmp_out, &final_path).is_ok()
                    } else if fs::rename(&tmp_out, &final_path).is_ok() {
                        let _ = fs::remove_file(sp);
                        true
                    } else {
                        false
                    }
                } else {
                    // Safe Recycle Bin policy ("recycle" or legacy "inplace")
                    if final_path == *sp {
                        if crate::scanner::move_to_recycle_bin(sp) {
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
                        if crate::scanner::move_to_recycle_bin(sp) {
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
            Err(e) => {
                failed.push(json!({ "path": sp_str, "error": e }));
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
    let ok = converted_count > 0;
    let err_msg = if ok {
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

pub fn start_media_reencode(emit: EventEmitter, args: Vec<Value>) -> Value {
    std::thread::spawn(move || {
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
        );
        emit("task_done", res);
    });
    json!({ "ok": true })
}

pub fn start_media_restore(emit: EventEmitter, args: Vec<Value>) -> Value {
    std::thread::spawn(move || {
        emit("task_start", json!({ "task": "media_restore", "orig_bytes": 0, "level": 0 }));
        let t_all = std::time::Instant::now();
        let out_dir = args.first().and_then(|v| v.as_str()).unwrap_or("");
        let restore_img = args.get(1).and_then(|v| v.as_str()).unwrap_or("restore");
        let restore_vid = args.get(2).and_then(|v| v.as_str()).unwrap_or("modern");
        if !out_dir.is_empty() {
            restore_extracted_media(Path::new(out_dir), restore_img, restore_vid, &emit);
        }
        emit("task_done", json!({ "ok": true, "task": "media_restore", "pct": 100, "elapsed": t_all.elapsed().as_secs_f64(), "orig_bytes": 0, "out_bytes": 0, "ratio_pct": 0, "savings_pct": 0, "avg_speed_bps": 0, "error": "" }));
    });
    json!({ "ok": true })
}

pub fn reencode_optimizer_items(emit: EventEmitter, args: Vec<Value>) -> Value {
    // JS signature: (paths, imgMode, vidMode, origPolicy, outDir, writeManifest)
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

    if paths.is_empty() {
        return json!({ "ok": false, "error": "No media items selected", "converted_count": 0, "saved_bytes": 0, "done_paths": [] });
    }
    run_media_reencode_batch(
        &emit,
        "reencode_optimizer_items",
        &paths,
        img_mode,
        vid_mode,
        "off",
        orig_policy,
        out_dir,
        false,
        write_manifest,
    )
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

pub fn inspect_repack_archive(args: Vec<Value>) -> Value {
    let path = args.first().and_then(|v| v.as_str()).unwrap_or("");
    let size = fs::metadata(path).map(|m| m.len()).unwrap_or(0);
    let sz_exe = find_7z_exe();
    let mut file_count: u64 = 0;
    let mut groups: HashSet<String> = HashSet::new();

    if !sz_exe.is_empty() && Path::new(path).is_file() {
        if let Ok(out) = Command::new(&sz_exe)
            .args(["l", "-slt", path])
            .creation_flags(CREATE_NO_WINDOW)
            .output()
        {
            let text = String::from_utf8_lossy(&out.stdout);
            for line in text.lines() {
                if let Some(p) = line.strip_prefix("Path = ") {
                    file_count += 1;
                    let clean = p.trim_start_matches('/').replace('\\', "/");
                    let top = clean.split('/').next().unwrap_or("_root_files").to_string();
                    groups.insert(top);
                }
            }
        }
    }

    json!({
        "ok": true,
        "path": path,
        "size": size,
        "file_count": file_count,
        "group_count": groups.len()
    })
}

pub fn start_repack_archive(emit: EventEmitter, args: Vec<Value>) -> Value {
    std::thread::spawn(move || {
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
        let mut err_msg = String::new();
        let mut used_fallback = media_requested;

        // Fast path: native zero-temp-disk parallel streaming repack via `prism.exe r`
        if !media_requested {
            emit("task_progress", json!({ "task": "repack_archive", "pct": 20, "phase": "Repacking", "msg": "Streaming repack to PRISM...", "processed_bytes": 0, "orig_bytes": orig, "out_bytes": 0, "speed_bps": 0, "avg_speed_bps": 0, "eta_sec": 0 }));
            let status = crate::prism_cli::new_command_no_window(&prism_exe)
                .args(["r", &archive_path, &target_out, "--level", &lvl_str, "--threads", &threads_str, "-y"])
                .stdout(Stdio::null())
                .stderr(Stdio::null())
                .status();
            match status.ok().and_then(|s| s.code()) {
                Some(0) => {
                    repack_ok = true;
                }
                Some(4) => {
                    err_msg = "Archive is password-protected".to_string();
                }
                Some(3) => {
                    used_fallback = true;
                }
                _ => {
                    err_msg = "Streaming repack failed".to_string();
                }
            }
        }

        if used_fallback && !repack_ok && err_msg.is_empty() {
            let sz_exe = find_7z_exe();
            let tmp_dir = std::env::temp_dir().join(format!("prism_repack_{}", std::process::id()));
            let _ = fs::remove_dir_all(&tmp_dir);
            let _ = fs::create_dir_all(&tmp_dir);
            emit("task_progress", json!({ "task": "repack_archive", "pct": 15, "phase": "Extracting", "msg": "Extracting archive for repack...", "processed_bytes": 0, "orig_bytes": orig, "out_bytes": 0, "speed_bps": 0, "avg_speed_bps": 0, "eta_sec": 0 }));
            let ext_ok = if !sz_exe.is_empty() {
                run_cmd_quiet(&sz_exe, &["x", &archive_path, &format!("-o{}", tmp_dir.to_string_lossy()), "-y", "-mmt=on"])
            } else {
                run_cmd_quiet("tar.exe", &["-xf", &archive_path, "-C", &tmp_dir.to_string_lossy()])
            };
            if !ext_ok {
                let _ = fs::remove_dir_all(&tmp_dir);
                emit("task_done", json!({ "ok": false, "task": "repack_archive", "error": "Archive extraction failed" }));
                return;
            }
            emit("task_progress", json!({ "task": "repack_archive", "pct": 55, "phase": "Compressing", "msg": "Compressing to PRISM...", "processed_bytes": 0, "orig_bytes": orig, "out_bytes": 0, "speed_bps": 0, "avg_speed_bps": 0, "eta_sec": 0 }));
            repack_ok = crate::prism_cli::new_command_no_window(&prism_exe)
                .args(["c", &tmp_dir.to_string_lossy(), &target_out, "--level", &lvl_str, "--threads", &threads_str, "-y"])
                .stdout(Stdio::null())
                .stderr(Stdio::null())
                .status()
                .map(|s| s.success())
                .unwrap_or(false);
            let _ = fs::remove_dir_all(&tmp_dir);
            if !repack_ok {
                err_msg = "prism compression failed".to_string();
            }
        }

        let outb = crate::prism_cli::archive_total_size(&target_out);
        let (ratio, savings) = crate::prism_cli::ratio_and_savings(orig, outb);
        emit("task_done", json!({ "ok": repack_ok, "task": "repack_archive", "output": target_out, "output_archive": target_out, "pct": if repack_ok { 100 } else { 0 }, "elapsed": t_all.elapsed().as_secs_f64(), "orig_bytes": orig, "out_bytes": outb, "ratio_pct": ratio, "savings_pct": savings, "avg_speed_bps": 0, "error": if repack_ok { "" } else { err_msg.as_str() } }));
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
        let res_folder = reencode_optimizer_items(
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
}
