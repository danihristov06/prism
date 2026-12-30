use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::{HashMap, VecDeque};
use std::fs::{self, File};
use std::io::{Read, Seek, SeekFrom};
use std::os::windows::process::CommandExt;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::{Arc, Condvar, Mutex, OnceLock};
use std::time::{Instant, SystemTime, UNIX_EPOCH};
use windows_sys::Win32::Storage::FileSystem::GetDriveTypeW;

const CREATE_NO_WINDOW: u32 = 0x0800_0000;
const DRIVE_FIXED: u32 = 3;
const CACHE_VERSION: u32 = 1;
const PRISM_HEADER_LEN: u64 = 36;
const PRISM_MAGIC: &[u8; 4] = b"PRIS";
const FLAG_ZSTD: u32 = 1u32 << 15;
const FOOTER_TAIL_READ_BYTES: u64 = 64 * 1024;
const MAX_PMET_LEN: u32 = 1024 * 1024;
const DEFAULT_SEARCH_LIMIT: usize = 500;
const MAX_SEARCH_LIMIT: usize = 5000;

/// Directories always skipped during native PC-wide scans.
const SKIP_DIR_NAMES: &[&str] = &[
    "windows",
    "$recycle.bin",
    "system volume information",
    "node_modules",
    ".git",
    "target",
];

/// Relative path suffixes skipped during native scans.
const SKIP_DIR_SUFFIXES: &[&str] = &["programdata\\microsoft", "programdata/microsoft"];

/// AI agent workspaces, conversation brains, artifacts, creations, and personal vaults.
/// Kept in sync with `scanner.rs::PROTECTED_AI_AND_VAULT_DIRS`.
const PROTECTED_AI_AND_VAULT_DIRS: &[&str] = &[
    ".gemini",
    ".antigravity",
    "antigravity",
    "antigravity-cli",
    ".claude",
    ".codex",
    ".cursor",
    ".agents",
    ".opencode",
    "obsidianvault",
];

const GAME_EXTS: &[&str] = &[
    "pak", "vpk", "bsa", "ba2", "pck", "assets", "unity3d", "uasset", "ucas", "utoc", "rpf",
    "forge", "wad", "exe", "dll", "iso",
];

const GAME_KEYWORDS: &[&str] = &[
    "game",
    "games",
    "steam",
    "steamapps",
    "epic",
    "gog",
    "xbox",
    "ubisoft",
    "riot",
    "battle.net",
    "repack",
];

const CODE_EXTS: &[&str] = &[
    "rs", "py", "js", "mjs", "cjs", "ts", "tsx", "jsx", "cpp", "cc", "cxx", "c", "h", "hpp",
    "go", "java", "kt", "cs", "rb", "php", "swift", "json", "toml", "yaml", "yml", "xml", "md",
    "html", "css", "scss", "sql", "sh", "ps1", "bat", "cmd",
];

const MEDIA_EXTS: &[&str] = &[
    "png", "jpg", "jpeg", "webp", "gif", "bmp", "svg", "ico", "tiff", "tif", "heic", "avif",
    "mp4", "mkv", "avi", "mov", "webm", "wmv", "flv", "m4v", "mp3", "flac", "wav", "ogg", "m4a",
    "aac", "opus",
];

#[derive(Debug, Clone, Serialize, Deserialize, PartialEq, Eq)]
pub struct IndexedEntry {
    pub name: String,
    pub path: String,
    pub size: u64,
    pub is_dir: bool,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
pub struct IndexedArchive {
    pub path: String,
    pub name: String,
    pub dir: String,
    pub compressed_bytes: u64,
    pub orig_bytes: u64,
    pub ratio_pct: f64,
    pub saved_bytes: u64,
    pub entry_count: usize,
    pub algorithm: String,
    pub modified_ts: u64,
    pub has_pmet: bool,
    #[serde(default)]
    pub is_dir: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub source_name: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub created_utc: Option<String>,
    #[serde(default)]
    pub entries: Vec<IndexedEntry>,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
struct ArchiveIndexCache {
    version: u32,
    engine: String,
    last_scan_ts: u64,
    archives: Vec<IndexedArchive>,
}

impl Default for ArchiveIndexCache {
    fn default() -> Self {
        Self {
            version: CACHE_VERSION,
            engine: "none".to_string(),
            last_scan_ts: 0,
            archives: Vec::new(),
        }
    }
}

#[derive(Default)]
struct ArchiveIndexState {
    loaded: bool,
    cache: ArchiveIndexCache,
}

fn index_state() -> &'static Mutex<ArchiveIndexState> {
    static STATE: OnceLock<Mutex<ArchiveIndexState>> = OnceLock::new();
    STATE.get_or_init(|| Mutex::new(ArchiveIndexState::default()))
}

pub fn cache_file_path() -> PathBuf {
    if let Ok(local) = std::env::var("LOCALAPPDATA") {
        if !local.trim().is_empty() {
            return PathBuf::from(local).join("PRISM").join("archive_index_v1.json");
        }
    }
    std::env::temp_dir().join("PRISM").join("archive_index_v1.json")
}

fn load_cache_from_path(path: &Path) -> Option<ArchiveIndexCache> {
    let data = fs::read(path).ok()?;
    let cache: ArchiveIndexCache = serde_json::from_slice(&data).ok()?;
    if cache.version != CACHE_VERSION {
        return None;
    }
    Some(cache)
}

fn save_cache_to_path(path: &Path, cache: &ArchiveIndexCache) -> Result<(), String> {
    if let Some(parent) = path.parent() {
        fs::create_dir_all(parent).map_err(|e| format!("create_dir_all failed: {}", e))?;
    }
    let tmp = path.with_extension("json.tmp");
    let json = serde_json::to_vec(cache).map_err(|e| format!("serialize cache failed: {}", e))?;
    fs::write(&tmp, &json).map_err(|e| format!("write cache tmp failed: {}", e))?;
    fs::rename(&tmp, path).map_err(|e| format!("rename cache tmp failed: {}", e))?;
    Ok(())
}

fn ensure_loaded(state: &mut ArchiveIndexState) {
    if state.loaded {
        return;
    }
    state.loaded = true;
    let p = cache_file_path();
    if let Some(loaded) = load_cache_from_path(&p) {
        state.cache = loaded;
    }
}

fn now_unix_secs() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0)
}

fn modified_ts_of(meta: &fs::Metadata) -> u64 {
    meta.modified()
        .ok()
        .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
        .map(|d| d.as_secs())
        .unwrap_or(0)
}

fn cache_key(path: &str, compressed_bytes: u64, modified_ts: u64) -> (String, u64, u64) {
    (path.to_lowercase(), compressed_bytes, modified_ts)
}

fn describe_algorithm(flags: u32) -> String {
    let mut parts: Vec<&'static str> = Vec::new();
    if (flags & (1u32 << 6)) != 0 {
        parts.push("Directory");
    }
    if (flags & (1u32 << 0)) != 0 {
        parts.push("CDC");
    }
    if (flags & (1u32 << 1)) != 0 {
        parts.push("TarDemux");
    }
    if (flags & (1u32 << 2)) != 0 {
        parts.push("Stride");
    }
    if (flags & (1u32 << 3)) != 0 {
        parts.push("BCJ2+LZMA (x86)");
    }
    if (flags & (1u32 << 4)) != 0 {
        parts.push("SPARC+LZMA");
    }
    if (flags & (1u32 << 5)) != 0 {
        parts.push("ZipPrecomp+LZMA");
    }
    if (flags & (1u32 << 7)) != 0 {
        parts.push("Parallel LZMA");
    }
    if (flags & (1u32 << 8)) != 0 {
        parts.push("Parallel LZMA2");
    }
    if (flags & FLAG_ZSTD) != 0 {
        parts.push("ZSTD");
    }
    let codec_mask = (1u32 << 1)
        | (1u32 << 2)
        | (1u32 << 3)
        | (1u32 << 4)
        | (1u32 << 5)
        | (1u32 << 7)
        | (1u32 << 8)
        | FLAG_ZSTD;
    if (flags & codec_mask) == 0 {
        parts.push("Parallel BSC (BWT+QLFC)");
    }
    parts.join(" + ")
}

#[derive(Debug)]
struct PrismHeader {
    _version: u32,
    flags: u32,
    orig_bytes: u64,
    comp_size: u64,
}

fn parse_prism_header(hdr: &[u8]) -> Option<PrismHeader> {
    if hdr.len() < PRISM_HEADER_LEN as usize {
        return None;
    }
    if &hdr[0..4] != PRISM_MAGIC {
        return None;
    }
    let version = u32::from_le_bytes([hdr[4], hdr[5], hdr[6], hdr[7]]);
    if version != 2 {
        return None;
    }
    let flags = u32::from_le_bytes([hdr[8], hdr[9], hdr[10], hdr[11]]);
    let orig_bytes = u64::from_le_bytes([
        hdr[12], hdr[13], hdr[14], hdr[15], hdr[16], hdr[17], hdr[18], hdr[19],
    ]);
    let comp_size = u64::from_le_bytes([
        hdr[20], hdr[21], hdr[22], hdr[23], hdr[24], hdr[25], hdr[26], hdr[27],
    ]);
    Some(PrismHeader {
        _version: version,
        flags,
        orig_bytes,
        comp_size,
    })
}

/// Fast trailer scanner matching `src/prism_main.cpp::find_trailer_block`.
/// Reads the last `FOOTER_TAIL_READ_BYTES` once when possible for sub-millisecond reads,
/// falling back to targeted seeks if a trailer chain extends past 64 KiB.
fn try_read_pmet_json(file: &mut File, file_sz: u64, comp_size: u64) -> Option<String> {
    if file_sz < PRISM_HEADER_LEN || comp_size > file_sz {
        return None;
    }
    let payload_end = PRISM_HEADER_LEN.checked_add(comp_size)?;
    if payload_end > file_sz || file_sz - payload_end < 16 {
        return None;
    }

    let tail_len = file_sz.min(FOOTER_TAIL_READ_BYTES);
    let tail_start = file_sz - tail_len;
    let mut tail_buf = vec![0u8; tail_len as usize];
    file.seek(SeekFrom::Start(tail_start)).ok()?;
    file.read_exact(&mut tail_buf).ok()?;

    let mut cursor = file_sz;
    while cursor >= 16 && cursor - 16 >= payload_end {
        let tr_off = cursor - 16;
        let tr: [u8; 16] = if tr_off >= tail_start && tr_off + 16 <= file_sz {
            let i = (tr_off - tail_start) as usize;
            tail_buf[i..i + 16].try_into().ok()?
        } else {
            let mut b = [0u8; 16];
            file.seek(SeekFrom::Start(tr_off)).ok()?;
            file.read_exact(&mut b).ok()?;
            b
        };

        let magic = &tr[12..16];
        if magic != b"PMET" && magic != b"PIDX" {
            return None;
        }
        let start_off = u64::from_le_bytes([
            tr[0], tr[1], tr[2], tr[3], tr[4], tr[5], tr[6], tr[7],
        ]);
        let blk_len = u32::from_le_bytes([tr[8], tr[9], tr[10], tr[11]]);

        if start_off < payload_end
            || start_off > tr_off
            || (blk_len as u64) != (tr_off - start_off)
        {
            return None;
        }

        if magic == b"PMET" {
            if blk_len == 0 || blk_len > MAX_PMET_LEN {
                return None;
            }
            let payload = if start_off >= tail_start && tr_off <= file_sz {
                let s = (start_off - tail_start) as usize;
                let e = (tr_off - tail_start) as usize;
                tail_buf[s..e].to_vec()
            } else {
                let mut b = vec![0u8; blk_len as usize];
                file.seek(SeekFrom::Start(start_off)).ok()?;
                file.read_exact(&mut b).ok()?;
                b
            };
            return String::from_utf8(payload).ok();
        }

        cursor = start_off;
    }

    None
}

fn parse_pmet_entries(val: &Value) -> Vec<IndexedEntry> {
    let Some(arr) = val.get("entries").and_then(|v| v.as_array()) else {
        return Vec::new();
    };
    let mut out = Vec::with_capacity(arr.len());
    for item in arr {
        let Some(obj) = item.as_object() else {
            continue;
        };
        let path = obj
            .get("path")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let name = obj
            .get("name")
            .and_then(|v| v.as_str())
            .filter(|s| !s.is_empty())
            .map(|s| s.to_string())
            .unwrap_or_else(|| basename_of(&path));
        if name.is_empty() && path.is_empty() {
            continue;
        }
        let size = obj.get("size").and_then(|v| v.as_u64()).unwrap_or(0);
        let is_dir = obj.get("is_dir").and_then(|v| v.as_bool()).unwrap_or(false);
        out.push(IndexedEntry {
            name,
            path,
            size,
            is_dir,
        });
    }
    out
}

fn basename_of(path: &str) -> String {
    let trimmed = path.trim_end_matches(|c| c == '\\' || c == '/');
    trimmed
        .rsplit(|c| c == '\\' || c == '/')
        .next()
        .unwrap_or(trimmed)
        .to_string()
}

fn compute_ratio_and_saved(orig_bytes: u64, compressed_bytes: u64) -> (f64, u64) {
    let ratio_pct = if orig_bytes > 0 {
        ((compressed_bytes as f64 / orig_bytes as f64) * 100.0 * 100.0).round() / 100.0
    } else {
        0.0
    };
    let saved_bytes = orig_bytes.saturating_sub(compressed_bytes);
    (ratio_pct, saved_bytes)
}

/// Directly reads a `.prism` archive's 28-byte header and optional `PMET` JSON footer
/// without spawning `prism.exe`. Falls back cleanly for legacy archives without `PMET`.
pub fn read_prism_archive_metadata(path: &Path) -> Option<IndexedArchive> {
    let meta = fs::metadata(path).ok()?;
    if !meta.is_file() {
        return None;
    }
    let compressed_bytes = meta.len();
    let modified_ts = modified_ts_of(&meta);
    if compressed_bytes < PRISM_HEADER_LEN {
        return None;
    }

    let mut file = File::open(path).ok()?;
    let mut hdr_buf = [0u8; PRISM_HEADER_LEN as usize];
    file.read_exact(&mut hdr_buf).ok()?;
    let hdr = parse_prism_header(&hdr_buf)?;

    let path_str = path.to_string_lossy().to_string();
    let name = path
        .file_name()
        .map(|s| s.to_string_lossy().to_string())
        .unwrap_or_else(|| basename_of(&path_str));
    let dir = path
        .parent()
        .map(|s| s.to_string_lossy().to_string())
        .unwrap_or_default();

    let mut orig_bytes = hdr.orig_bytes;
    let mut algorithm = describe_algorithm(hdr.flags);
    let mut is_dir = (hdr.flags & (1u32 << 6)) != 0;
    let mut has_pmet = false;
    let mut source_name = None;
    let mut created_utc = None;
    let mut entries = Vec::new();
    let mut entry_count = 0usize;

    if let Some(pmet_json) = try_read_pmet_json(&mut file, compressed_bytes, hdr.comp_size) {
        if let Ok(val) = serde_json::from_str::<Value>(&pmet_json) {
            has_pmet = true;
            if let Some(v) = val.get("orig_bytes").and_then(|v| v.as_u64()) {
                orig_bytes = v;
            }
            if let Some(v) = val.get("algorithm").and_then(|v| v.as_str()) {
                if !v.trim().is_empty() {
                    algorithm = v.to_string();
                }
            }
            if let Some(v) = val.get("is_dir").and_then(|v| v.as_bool()) {
                is_dir = v;
            }
            if let Some(v) = val.get("source_name").and_then(|v| v.as_str()) {
                if !v.is_empty() {
                    source_name = Some(v.to_string());
                }
            }
            if let Some(v) = val.get("created_utc").and_then(|v| v.as_str()) {
                if !v.is_empty() {
                    created_utc = Some(v.to_string());
                }
            }
            entries = parse_pmet_entries(&val);
            entry_count = val
                .get("entry_count")
                .and_then(|v| v.as_u64())
                .map(|n| n as usize)
                .unwrap_or(entries.len());
        }
    }

    let (ratio_pct, saved_bytes) = compute_ratio_and_saved(orig_bytes, compressed_bytes);

    Some(IndexedArchive {
        path: path_str,
        name,
        dir,
        compressed_bytes,
        orig_bytes,
        ratio_pct,
        saved_bytes,
        entry_count,
        algorithm,
        modified_ts,
        has_pmet,
        is_dir,
        source_name,
        created_utc,
        entries,
    })
}

fn candidate_es_paths() -> Vec<PathBuf> {
    let mut paths = vec![
        PathBuf::from("es.exe"),
        PathBuf::from(r"C:\Program Files\Everything\es.exe"),
        PathBuf::from(r"C:\Program Files (x86)\Everything\es.exe"),
        PathBuf::from(r"C:\ProgramData\chocolatey\bin\es.exe"),
    ];
    if let Ok(local) = std::env::var("LOCALAPPDATA") {
        let base = PathBuf::from(local);
        paths.push(base.join("Programs").join("Everything").join("es.exe"));
        paths.push(
            base.join("Microsoft")
                .join("WinGet")
                .join("Links")
                .join("es.exe"),
        );
    }
    paths
}

fn extract_path_from_es_line(line: &str) -> Option<String> {
    let trimmed = line.trim();
    if trimmed.is_empty() {
        return None;
    }
    // `es.exe -size -dm ext:prism` outputs size + date/time columns followed by the full path.
    // Find the first drive-letter prefix (`X:\` or `X:/`) or UNC prefix (`\\`).
    let bytes = trimmed.as_bytes();
    for i in 0..bytes.len().saturating_sub(2) {
        if bytes[i].is_ascii_alphabetic()
            && bytes[i + 1] == b':'
            && (bytes[i + 2] == b'\\' || bytes[i + 2] == b'/')
        {
            let p = trimmed[i..].trim().trim_matches('"');
            if p.to_ascii_lowercase().ends_with(".prism") {
                return Some(p.to_string());
            }
        }
    }
    if let Some(pos) = trimmed.find(r"\\") {
        let p = trimmed[pos..].trim().trim_matches('"');
        if p.to_ascii_lowercase().ends_with(".prism") {
            return Some(p.to_string());
        }
    }
    if trimmed.to_ascii_lowercase().ends_with(".prism") {
        return Some(trimmed.trim_matches('"').to_string());
    }
    None
}

fn discover_via_everything() -> Option<Vec<PathBuf>> {
    for candidate in candidate_es_paths() {
        if candidate.is_absolute() && !candidate.is_file() {
            continue;
        }
        let output = Command::new(&candidate)
            .args(["-size", "-dm", "ext:prism"])
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .stdin(Stdio::null())
            .creation_flags(CREATE_NO_WINDOW)
            .output();
        let Ok(out) = output else {
            continue;
        };
        if !out.status.success() {
            continue;
        }
        let text = String::from_utf8_lossy(&out.stdout);
        let mut found = Vec::new();
        for line in text.lines() {
            if let Some(p_str) = extract_path_from_es_line(line) {
                let pb = PathBuf::from(p_str);
                if pb.is_file() {
                    found.push(pb);
                }
            }
        }
        return Some(found);
    }
    None
}

fn fixed_local_drives() -> Vec<PathBuf> {
    let mut drives = Vec::new();
    for letter in b'C'..=b'Z' {
        let root_str = format!("{}:\\", letter as char);
        let mut wide: Vec<u16> = root_str.encode_utf16().collect();
        wide.push(0);
        let dtype = unsafe { GetDriveTypeW(wide.as_ptr()) };
        if dtype == DRIVE_FIXED {
            drives.push(PathBuf::from(root_str));
        }
    }
    drives
}

fn should_skip_dir(path: &Path) -> bool {
    if let Some(name) = path.file_name().and_then(|n| n.to_str()) {
        let lower = name.to_ascii_lowercase();
        if SKIP_DIR_NAMES.contains(&lower.as_str())
            || PROTECTED_AI_AND_VAULT_DIRS.contains(&lower.as_str())
        {
            return true;
        }
    }
    let full_lower = path.to_string_lossy().to_ascii_lowercase();
    for suffix in SKIP_DIR_SUFFIXES {
        if full_lower.ends_with(suffix) {
            return true;
        }
    }
    false
}

fn is_prism_file(path: &Path) -> bool {
    path.extension()
        .and_then(|e| e.to_str())
        .map(|e| e.eq_ignore_ascii_case("prism"))
        .unwrap_or(false)
}

/// Fast multi-threaded directory walker using a shared work queue.
fn discover_via_native(roots: &[PathBuf]) -> Vec<PathBuf> {
    struct QueueState {
        dirs: VecDeque<PathBuf>,
        active: usize,
        done: bool,
    }

    let queue = Arc::new((
        Mutex::new(QueueState {
            dirs: roots.iter().cloned().collect(),
            active: 0,
            done: roots.is_empty(),
        }),
        Condvar::new(),
    ));
    let results: Arc<Mutex<Vec<PathBuf>>> = Arc::new(Mutex::new(Vec::new()));

    let workers = std::thread::available_parallelism()
        .map(|n| n.get().clamp(2, 8))
        .unwrap_or(4);

    std::thread::scope(|scope| {
        for _ in 0..workers {
            let queue = Arc::clone(&queue);
            let results = Arc::clone(&results);
            scope.spawn(move || loop {
                let dir = {
                    let (lock, cv) = &*queue;
                    let mut st = lock.lock().unwrap_or_else(|e| e.into_inner());
                    loop {
                        if let Some(d) = st.dirs.pop_front() {
                            st.active += 1;
                            break Some(d);
                        }
                        if st.active == 0 {
                            st.done = true;
                            cv.notify_all();
                            break None;
                        }
                        if st.done {
                            break None;
                        }
                        st = cv.wait(st).unwrap_or_else(|e| e.into_inner());
                    }
                };

                let Some(dir) = dir else {
                    break;
                };

                let mut subdirs = Vec::new();
                let mut prisms = Vec::new();
                if let Ok(read_dir) = fs::read_dir(&dir) {
                    for entry in read_dir.flatten() {
                        let Ok(ft) = entry.file_type() else {
                            continue;
                        };
                        if ft.is_symlink() {
                            continue;
                        }
                        let path = entry.path();
                        if ft.is_dir() {
                            if !should_skip_dir(&path) {
                                subdirs.push(path);
                            }
                        } else if ft.is_file() && is_prism_file(&path) {
                            prisms.push(path);
                        }
                    }
                }

                if !prisms.is_empty() {
                    if let Ok(mut res) = results.lock() {
                        res.extend(prisms);
                    }
                }

                {
                    let (lock, cv) = &*queue;
                    let mut st = lock.lock().unwrap_or_else(|e| e.into_inner());
                    for sd in subdirs {
                        st.dirs.push_back(sd);
                    }
                    st.active -= 1;
                    if st.dirs.is_empty() && st.active == 0 {
                        st.done = true;
                        cv.notify_all();
                    } else {
                        cv.notify_all();
                    }
                }
            });
        }
    });

    let mut out = results.lock().map(|v| v.clone()).unwrap_or_default();
    out.sort_by(|a, b| {
        a.to_string_lossy()
            .to_ascii_lowercase()
            .cmp(&b.to_string_lossy().to_ascii_lowercase())
    });
    out.dedup_by(|a, b| {
        a.to_string_lossy()
            .eq_ignore_ascii_case(&b.to_string_lossy())
    });
    out
}

/// Core PC-wide discovery & incremental indexing function.
/// Uses `es.exe` when available and no custom `roots` override is passed,
/// falling back to the multi-threaded native scanner across fixed drives.
pub fn scan_all_prism_archives(
    force_rescan: bool,
    roots_override: Option<&[PathBuf]>,
    cache_path_override: Option<&Path>,
) -> (ArchiveIndexCache, usize, usize, u64) {
    let t0 = Instant::now();
    let cache_path = cache_path_override
        .map(|p| p.to_path_buf())
        .unwrap_or_else(cache_file_path);

    let prev_cache = if !force_rescan {
        load_cache_from_path(&cache_path).unwrap_or_default()
    } else {
        ArchiveIndexCache::default()
    };

    let mut prev_map: HashMap<(String, u64, u64), IndexedArchive> =
        HashMap::with_capacity(prev_cache.archives.len());
    if !force_rescan {
        for arc in prev_cache.archives {
            prev_map.insert(cache_key(&arc.path, arc.compressed_bytes, arc.modified_ts), arc);
        }
    }

    let (discovered, engine) = if let Some(roots) = roots_override {
        (discover_via_native(roots), "native".to_string())
    } else if let Some(es_files) = discover_via_everything() {
        (es_files, "everything".to_string())
    } else {
        let drives = fixed_local_drives();
        (discover_via_native(&drives), "native".to_string())
    };

    let mut archives = Vec::with_capacity(discovered.len());
    let mut cache_hits = 0usize;
    let mut parsed_count = 0usize;

    for pb in discovered {
        let Ok(meta) = fs::metadata(&pb) else {
            continue;
        };
        if !meta.is_file() {
            continue;
        }
        let path_str = pb.to_string_lossy().to_string();
        let size = meta.len();
        let mtime = modified_ts_of(&meta);
        let key = cache_key(&path_str, size, mtime);
        if let Some(cached) = prev_map.remove(&key) {
            cache_hits += 1;
            archives.push(cached);
        } else if let Some(parsed) = read_prism_archive_metadata(&pb) {
            parsed_count += 1;
            archives.push(parsed);
        }
    }

    archives.sort_by(|a, b| a.name.to_ascii_lowercase().cmp(&b.name.to_ascii_lowercase()));

    let cache = ArchiveIndexCache {
        version: CACHE_VERSION,
        engine,
        last_scan_ts: now_unix_secs(),
        archives,
    };

    let _ = save_cache_to_path(&cache_path, &cache);
    let elapsed_ms = t0.elapsed().as_millis() as u64;
    (cache, cache_hits, parsed_count, elapsed_ms)
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum EntryTypeFilter {
    Archive,
    File,
    Folder,
}

#[derive(Debug, Default, Clone)]
struct SearchQuery {
    terms: Vec<String>,
    exts: Vec<String>,
    min_size: Option<u64>,
    max_size: Option<u64>,
    arc_filters: Vec<String>,
    type_filter: Option<EntryTypeFilter>,
    category: String,
}

fn parse_size_bytes(raw: &str) -> Option<u64> {
    let s = raw.trim().to_ascii_lowercase();
    if s.is_empty() {
        return None;
    }
    let split = s
        .find(|c: char| !c.is_ascii_digit() && c != '.')
        .unwrap_or(s.len());
    let num: f64 = s[..split].parse().ok()?;
    let unit = s[split..].trim();
    let mult: f64 = match unit {
        "" | "b" => 1.0,
        "k" | "kb" | "kib" => 1024.0,
        "m" | "mb" | "mib" => 1024.0 * 1024.0,
        "g" | "gb" | "gib" => 1024.0 * 1024.0 * 1024.0,
        "t" | "tb" | "tib" => 1024.0 * 1024.0 * 1024.0 * 1024.0,
        _ => return None,
    };
    if num < 0.0 || !num.is_finite() {
        return None;
    }
    Some((num * mult) as u64)
}

fn parse_query(raw: &str, category: &str) -> SearchQuery {
    let mut q = SearchQuery {
        category: category.trim().to_ascii_lowercase(),
        ..Default::default()
    };
    if q.category.is_empty() {
        q.category = "all".to_string();
    }

    for token in raw.split_whitespace() {
        let lower = token.to_ascii_lowercase();
        if let Some(rest) = lower.strip_prefix("ext:") {
            for ext in rest.split(',') {
                let clean = ext.trim().trim_start_matches('.');
                if !clean.is_empty() {
                    q.exts.push(clean.to_string());
                }
            }
        } else if let Some(rest) = lower.strip_prefix("size:") {
            if let Some(v) = rest.strip_prefix(">=") {
                if let Some(b) = parse_size_bytes(v) {
                    q.min_size = Some(b);
                }
            } else if let Some(v) = rest.strip_prefix("<=") {
                if let Some(b) = parse_size_bytes(v) {
                    q.max_size = Some(b);
                }
            } else if let Some(v) = rest.strip_prefix('>') {
                if let Some(b) = parse_size_bytes(v) {
                    q.min_size = Some(b.saturating_add(1));
                }
            } else if let Some(v) = rest.strip_prefix('<') {
                if let Some(b) = parse_size_bytes(v) {
                    q.max_size = Some(b.saturating_sub(1));
                }
            } else if let Some(b) = parse_size_bytes(rest) {
                q.min_size = Some(b);
                q.max_size = Some(b);
            }
        } else if let Some(rest) = lower.strip_prefix("arc:") {
            if !rest.is_empty() {
                q.arc_filters.push(rest.to_string());
            }
        } else if let Some(rest) = lower.strip_prefix("type:") {
            match rest {
                "archive" | "archives" | "arc" => q.type_filter = Some(EntryTypeFilter::Archive),
                "file" | "files" => q.type_filter = Some(EntryTypeFilter::File),
                "folder" | "folders" | "dir" | "directory" => {
                    q.type_filter = Some(EntryTypeFilter::Folder)
                }
                _ => {}
            }
        } else if !lower.is_empty() {
            q.terms.push(lower);
        }
    }

    q
}

/// Case-insensitive wildcard matcher where `*` matches any sequence of characters.
/// When `pattern` has no `*`, performs fast substring matching.
fn wildcard_match_lower(text_lower: &str, pat_lower: &str) -> bool {
    if !pat_lower.contains('*') {
        return text_lower.contains(pat_lower);
    }
    let parts: Vec<&str> = pat_lower.split('*').collect();
    let anchored_start = !pat_lower.starts_with('*');
    let anchored_end = !pat_lower.ends_with('*');

    let mut pos = 0usize;
    for (idx, part) in parts.iter().enumerate() {
        if part.is_empty() {
            continue;
        }
        if idx == 0 && anchored_start {
            if !text_lower.starts_with(part) {
                return false;
            }
            pos = part.len();
        } else if idx == parts.len() - 1 && anchored_end {
            return text_lower[pos..].ends_with(part);
        } else if let Some(found) = text_lower[pos..].find(part) {
            pos += found + part.len();
        } else {
            return false;
        }
    }
    true
}

fn ext_of_lower(name_or_path_lower: &str) -> &str {
    let file = name_or_path_lower
        .rsplit(|c| c == '\\' || c == '/')
        .next()
        .unwrap_or(name_or_path_lower);
    match file.rsplit_once('.') {
        Some((_, ext)) => ext,
        None => "",
    }
}

fn size_matches(size: u64, min_size: Option<u64>, max_size: Option<u64>) -> bool {
    if let Some(lo) = min_size {
        if size < lo {
            return false;
        }
    }
    if let Some(hi) = max_size {
        if size > hi {
            return false;
        }
    }
    true
}

fn category_matches_archive(cat: &str, arc_name_lower: &str, arc_path_lower: &str) -> bool {
    match cat {
        "" | "all" | "archives" => true,
        "files" => false,
        "games" => GAME_KEYWORDS
            .iter()
            .any(|kw| arc_name_lower.contains(kw) || arc_path_lower.contains(kw)),
        "code" => {
            arc_name_lower.contains("code")
                || arc_name_lower.contains("src")
                || arc_name_lower.contains("repo")
                || arc_name_lower.contains("project")
        }
        "media" => {
            arc_name_lower.contains("media")
                || arc_name_lower.contains("photo")
                || arc_name_lower.contains("video")
                || arc_name_lower.contains("music")
                || arc_name_lower.contains("audio")
                || arc_name_lower.contains("image")
        }
        _ => true,
    }
}

fn category_matches_entry(cat: &str, ext_lower: &str, path_lower: &str, arc_name_lower: &str) -> bool {
    match cat {
        "" | "all" | "files" => true,
        "archives" => false,
        "games" => {
            GAME_EXTS.contains(&ext_lower)
                || GAME_KEYWORDS
                    .iter()
                    .any(|kw| path_lower.contains(kw) || arc_name_lower.contains(kw))
        }
        "code" => CODE_EXTS.contains(&ext_lower),
        "media" => MEDIA_EXTS.contains(&ext_lower),
        _ => true,
    }
}

fn stats_json(cache: &ArchiveIndexCache) -> Value {
    let total_archives = cache.archives.len();
    let mut total_compressed_bytes = 0u64;
    let mut total_orig_bytes = 0u64;
    let mut total_saved_bytes = 0u64;
    let mut total_indexed_entries = 0usize;
    for a in &cache.archives {
        total_compressed_bytes = total_compressed_bytes.saturating_add(a.compressed_bytes);
        total_orig_bytes = total_orig_bytes.saturating_add(a.orig_bytes);
        total_saved_bytes = total_saved_bytes.saturating_add(a.saved_bytes);
        total_indexed_entries = total_indexed_entries.saturating_add(a.entries.len());
    }
    json!({
        "total_archives": total_archives,
        "total_compressed_bytes": total_compressed_bytes,
        "total_orig_bytes": total_orig_bytes,
        "total_saved_bytes": total_saved_bytes,
        "total_indexed_entries": total_indexed_entries,
        "engine": cache.engine,
        "last_scan_ts": cache.last_scan_ts,
        "cache_path": cache_file_path().to_string_lossy().to_string(),
    })
}

fn score_match(name_lower: &str, path_lower: &str, terms: &[String], is_archive: bool) -> i32 {
    let mut score = if is_archive { 200 } else { 100 };
    if terms.is_empty() {
        return score;
    }
    for term in terms {
        if !term.contains('*') {
            if name_lower == term {
                score += 120;
            } else if name_lower.starts_with(term) {
                score += 70;
            } else if name_lower.contains(term) {
                score += 40;
            } else if path_lower.contains(term) {
                score += 15;
            }
        } else if wildcard_match_lower(name_lower, term) {
            score += 50;
        }
    }
    score
}

fn execute_search(cache: &ArchiveIndexCache, raw_query: &str, category: &str, limit: usize) -> Value {
    let t0 = Instant::now();
    let q = parse_query(raw_query, category);
    let capped_limit = limit.clamp(1, MAX_SEARCH_LIMIT);

    let mut matches: Vec<(i32, u64, Value)> = Vec::new();

    for arc in &cache.archives {
        let arc_name_lower = arc.name.to_ascii_lowercase();
        let arc_path_lower = arc.path.to_ascii_lowercase();

        // Filter by arc: prefix up front
        if !q.arc_filters.iter().all(|af| {
            wildcard_match_lower(&arc_name_lower, af) || wildcard_match_lower(&arc_path_lower, af)
        }) {
            continue;
        }

        // 1. Match archive itself
        let allow_archive = matches!(q.type_filter, None | Some(EntryTypeFilter::Archive))
            && category_matches_archive(&q.category, &arc_name_lower, &arc_path_lower);

        if allow_archive && size_matches(arc.compressed_bytes, q.min_size, q.max_size) {
            let ext_ok = q.exts.is_empty()
                || q.exts.iter().any(|e| {
                    e == "prism"
                        || arc
                            .source_name
                            .as_deref()
                            .map(|s| ext_of_lower(&s.to_ascii_lowercase()) == e)
                            .unwrap_or(false)
                });
            let src_lower = arc
                .source_name
                .as_deref()
                .map(|s| s.to_ascii_lowercase())
                .unwrap_or_default();
            let terms_ok = q.terms.iter().all(|t| {
                wildcard_match_lower(&arc_name_lower, t)
                    || wildcard_match_lower(&arc_path_lower, t)
                    || (!src_lower.is_empty() && wildcard_match_lower(&src_lower, t))
            });
            if ext_ok && terms_ok {
                let score = score_match(&arc_name_lower, &arc_path_lower, &q.terms, true);
                matches.push((
                    score,
                    arc.compressed_bytes,
                    json!({
                        "kind": "archive",
                        "name": arc.name,
                        "path": arc.path,
                        "dir": arc.dir,
                        "archive_path": arc.path,
                        "archive_name": arc.name,
                        "size": arc.compressed_bytes,
                        "compressed_bytes": arc.compressed_bytes,
                        "orig_bytes": arc.orig_bytes,
                        "ratio_pct": arc.ratio_pct,
                        "saved_bytes": arc.saved_bytes,
                        "entry_count": arc.entry_count,
                        "algorithm": arc.algorithm,
                        "modified_ts": arc.modified_ts,
                        "has_pmet": arc.has_pmet,
                        "is_dir": arc.is_dir,
                        "source_name": arc.source_name,
                        "created_utc": arc.created_utc,
                        "ext": "prism",
                        "score": score,
                    }),
                ));
            }
        }

        // 2. Match inner indexed entries
        for entry in &arc.entries {
            match q.type_filter {
                Some(EntryTypeFilter::Archive) => continue,
                Some(EntryTypeFilter::File) if entry.is_dir => continue,
                Some(EntryTypeFilter::Folder) if !entry.is_dir => continue,
                _ => {}
            }
            if !size_matches(entry.size, q.min_size, q.max_size) {
                continue;
            }
            let e_name_lower = entry.name.to_ascii_lowercase();
            let e_path_lower = entry.path.to_ascii_lowercase();
            let ext_lower = ext_of_lower(&e_name_lower);

            if !category_matches_entry(&q.category, ext_lower, &e_path_lower, &arc_name_lower) {
                continue;
            }
            if !q.exts.is_empty() && !q.exts.iter().any(|e| e == ext_lower) {
                continue;
            }
            let terms_ok = q.terms.iter().all(|t| {
                wildcard_match_lower(&e_name_lower, t) || wildcard_match_lower(&e_path_lower, t)
            });
            if !terms_ok {
                continue;
            }

            let score = score_match(&e_name_lower, &e_path_lower, &q.terms, false);
            matches.push((
                score,
                entry.size,
                json!({
                    "kind": if entry.is_dir { "folder" } else { "file" },
                    "name": entry.name,
                    "path": entry.path,
                    "archive_path": arc.path,
                    "archive_name": arc.name,
                    "size": entry.size,
                    "compressed_bytes": arc.compressed_bytes,
                    "orig_bytes": arc.orig_bytes,
                    "algorithm": arc.algorithm,
                    "modified_ts": arc.modified_ts,
                    "is_dir": entry.is_dir,
                    "ext": ext_lower,
                    "score": score,
                }),
            ));
        }
    }

    matches.sort_by(|a, b| b.0.cmp(&a.0).then_with(|| b.1.cmp(&a.1)));
    let total_matches = matches.len();
    let results: Vec<Value> = matches
        .into_iter()
        .take(capped_limit)
        .map(|(_, _, v)| v)
        .collect();
    let elapsed_ms = t0.elapsed().as_secs_f64() * 1000.0;

    json!({
        "query": raw_query,
        "category": q.category,
        "total_matches": total_matches,
        "elapsed_ms": (elapsed_ms * 100.0).round() / 100.0,
        "results": results,
        "stats": stats_json(cache),
    })
}

/// RPC: scan all `.prism` archives across the PC (or optional `roots` for testing).
/// Accepts optional `{ force_rescan?: bool, roots?: string[] }` in `args[0]`.
pub fn scan_prism_archives(args: Vec<Value>) -> Value {
    let mut force_rescan = false;
    let mut roots_override: Option<Vec<PathBuf>> = None;

    if let Some(first) = args.first() {
        if let Some(b) = first.as_bool() {
            force_rescan = b;
        } else if let Some(obj) = first.as_object() {
            force_rescan = obj
                .get("force_rescan")
                .and_then(|v| v.as_bool())
                .unwrap_or(false);
            if let Some(arr) = obj.get("roots").and_then(|v| v.as_array()) {
                let parsed: Vec<PathBuf> = arr
                    .iter()
                    .filter_map(|v| v.as_str())
                    .filter(|s| !s.trim().is_empty())
                    .map(PathBuf::from)
                    .collect();
                if !parsed.is_empty() {
                    roots_override = Some(parsed);
                }
            }
        }
    }

    let (cache, cache_hits, parsed_count, elapsed_ms) =
        scan_all_prism_archives(force_rescan, roots_override.as_deref(), None);

    let stats = stats_json(&cache);
    let archives_summary: Vec<Value> = cache
        .archives
        .iter()
        .map(|a| {
            json!({
                "path": a.path,
                "name": a.name,
                "dir": a.dir,
                "compressed_bytes": a.compressed_bytes,
                "orig_bytes": a.orig_bytes,
                "ratio_pct": a.ratio_pct,
                "saved_bytes": a.saved_bytes,
                "entry_count": a.entry_count,
                "algorithm": a.algorithm,
                "modified_ts": a.modified_ts,
                "has_pmet": a.has_pmet,
                "is_dir": a.is_dir,
            })
        })
        .collect();

    if let Ok(mut st) = index_state().lock() {
        st.loaded = true;
        st.cache = cache;
    }

    json!({
        "ok": true,
        "engine": stats["engine"],
        "cache_hits": cache_hits,
        "parsed_count": parsed_count,
        "elapsed_ms": elapsed_ms,
        "stats": stats,
        "archives": archives_summary,
    })
}

/// RPC: instant Everything-style search across indexed `.prism` archives and inner entries.
/// Accepts `{ query?: string, category?: string, limit?: number }` or `(query, category?, limit?)`.
pub fn search_prism_archives(args: Vec<Value>) -> Value {
    let mut query = String::new();
    let mut category = "all".to_string();
    let mut limit = DEFAULT_SEARCH_LIMIT;

    if let Some(first) = args.first() {
        if let Some(obj) = first.as_object() {
            if let Some(q) = obj.get("query").and_then(|v| v.as_str()) {
                query = q.to_string();
            }
            if let Some(c) = obj.get("category").and_then(|v| v.as_str()) {
                category = c.to_string();
            }
            if let Some(l) = obj.get("limit").and_then(|v| v.as_u64()) {
                limit = l as usize;
            }
        } else if let Some(s) = first.as_str() {
            query = s.to_string();
            if let Some(c) = args.get(1).and_then(|v| v.as_str()) {
                category = c.to_string();
            }
            if let Some(l) = args.get(2).and_then(|v| v.as_u64()) {
                limit = l as usize;
            }
        }
    }

    let mut st = index_state().lock().unwrap_or_else(|e| e.into_inner());
    ensure_loaded(&mut st);
    execute_search(&st.cache, &query, &category, limit)
}

/// RPC: returns summary stats for the currently loaded `.prism` archive index.
pub fn get_archive_index_stats(_args: Vec<Value>) -> Value {
    let mut st = index_state().lock().unwrap_or_else(|e| e.into_inner());
    ensure_loaded(&mut st);
    stats_json(&st.cache)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::Write;
    use std::sync::atomic::{AtomicU64, Ordering};

    fn make_temp_dir(label: &str) -> PathBuf {
        static COUNTER: AtomicU64 = AtomicU64::new(0);
        let id = COUNTER.fetch_add(1, Ordering::SeqCst);
        let dir = std::env::temp_dir().join(format!(
            "prism_archive_index_test_{}_{}_{}",
            label,
            std::process::id(),
            id
        ));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    fn write_test_prism(
        path: &Path,
        flags: u32,
        orig_bytes: u64,
        payload: &[u8],
        pidx_bytes: Option<&[u8]>,
        pmet_json: Option<&str>,
    ) {
        if let Some(parent) = path.parent() {
            fs::create_dir_all(parent).unwrap();
        }
        let mut f = File::create(path).unwrap();
        let mut hdr = [0u8; 36];
        hdr[0..4].copy_from_slice(PRISM_MAGIC);
        hdr[4..8].copy_from_slice(&2u32.to_le_bytes());
        hdr[8..12].copy_from_slice(&flags.to_le_bytes());
        hdr[12..20].copy_from_slice(&orig_bytes.to_le_bytes());
        hdr[20..28].copy_from_slice(&(payload.len() as u64).to_le_bytes());
        f.write_all(&hdr).unwrap();
        f.write_all(payload).unwrap();

        let mut offset = 36u64 + payload.len() as u64;
        if let Some(pidx) = pidx_bytes {
            f.write_all(pidx).unwrap();
            let mut tr = [0u8; 16];
            tr[0..8].copy_from_slice(&offset.to_le_bytes());
            tr[8..12].copy_from_slice(&(pidx.len() as u32).to_le_bytes());
            tr[12..16].copy_from_slice(b"PIDX");
            f.write_all(&tr).unwrap();
            offset += pidx.len() as u64 + 16;
        }
        if let Some(meta) = pmet_json {
            let bytes = meta.as_bytes();
            f.write_all(bytes).unwrap();
            let mut tr = [0u8; 16];
            tr[0..8].copy_from_slice(&offset.to_le_bytes());
            tr[8..12].copy_from_slice(&(bytes.len() as u32).to_le_bytes());
            tr[12..16].copy_from_slice(b"PMET");
            f.write_all(&tr).unwrap();
        }
    }

    #[test]
    fn parses_pmet_footer_with_entries_and_pidx_chain() {
        let dir = make_temp_dir("pmet");
        let arc_path = dir.join("games_pack.prism");
        let pmet = json!({
            "prism_version": 2,
            "algorithm": "Parallel LZMA2",
            "flags": 1u32 << 8,
            "orig_bytes": 10000u64,
            "is_dir": true,
            "source_name": "GamesPack",
            "created_utc": "2026-01-01T00:00:00Z",
            "entries": [
                {"name": "texture.png", "path": "assets/texture.png", "size": 20480u64, "is_dir": false},
                {"name": "scripts", "path": "scripts", "size": 0u64, "is_dir": true}
            ]
        })
        .to_string();

        write_test_prism(
            &arc_path,
            1u32 << 8,
            10000,
            b"PAYLOAD12345",
            Some(b"MOCKPIDX"),
            Some(&pmet),
        );

        let parsed = read_prism_archive_metadata(&arc_path).expect("should parse archive");
        assert!(parsed.has_pmet);
        assert!(parsed.is_dir);
        assert_eq!(parsed.orig_bytes, 10000);
        assert_eq!(parsed.algorithm, "Parallel LZMA2");
        assert_eq!(parsed.source_name.as_deref(), Some("GamesPack"));
        assert_eq!(parsed.entry_count, 2);
        assert_eq!(parsed.entries.len(), 2);
        assert_eq!(parsed.entries[0].name, "texture.png");
        assert!(parsed.entries[1].is_dir);

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn falls_back_gracefully_for_legacy_header_without_pmet() {
        let dir = make_temp_dir("legacy");
        let arc_path = dir.join("old_backup.prism");
        write_test_prism(&arc_path, FLAG_ZSTD | (1u32 << 6), 5000, b"RAWDATA", None, None);

        let parsed = read_prism_archive_metadata(&arc_path).expect("should parse legacy header");
        assert!(!parsed.has_pmet);
        assert!(parsed.is_dir);
        assert_eq!(parsed.orig_bytes, 5000);
        assert_eq!(parsed.algorithm, "Directory + ZSTD");
        assert_eq!(parsed.entry_count, 0);
        assert!(parsed.entries.is_empty());

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn cache_hits_and_invalidates_on_change() {
        let dir = make_temp_dir("cache");
        let cache_path = dir.join("archive_index_v1.json");
        let arc_path = dir.join("repo.prism");
        write_test_prism(&arc_path, 1u32 << 7, 2000, b"AAA", None, None);

        let (c1, hits1, parsed1, _) =
            scan_all_prism_archives(false, Some(&[dir.clone()]), Some(&cache_path));
        assert_eq!(c1.engine, "native");
        assert_eq!(c1.archives.len(), 1);
        assert_eq!(hits1, 0);
        assert_eq!(parsed1, 1);

        let (_, hits2, parsed2, _) =
            scan_all_prism_archives(false, Some(&[dir.clone()]), Some(&cache_path));
        assert_eq!(hits2, 1);
        assert_eq!(parsed2, 0);

        // Modify file size -> cache miss and re-parse
        write_test_prism(&arc_path, 1u32 << 7, 4096, b"AAABBBCCC", None, None);
        let (c3, hits3, parsed3, _) =
            scan_all_prism_archives(false, Some(&[dir.clone()]), Some(&cache_path));
        assert_eq!(hits3, 0);
        assert_eq!(parsed3, 1);
        assert_eq!(c3.archives[0].orig_bytes, 4096);

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn everything_style_query_filters_and_wildcards() {
        let cache = ArchiveIndexCache {
            version: CACHE_VERSION,
            engine: "everything".to_string(),
            last_scan_ts: 1,
            archives: vec![
                IndexedArchive {
                    path: r"D:\Games\cyber_assets.prism".to_string(),
                    name: "cyber_assets.prism".to_string(),
                    dir: r"D:\Games".to_string(),
                    compressed_bytes: 5 * 1024 * 1024,
                    orig_bytes: 20 * 1024 * 1024,
                    ratio_pct: 25.0,
                    saved_bytes: 15 * 1024 * 1024,
                    entry_count: 3,
                    algorithm: "Parallel LZMA2".to_string(),
                    modified_ts: 100,
                    has_pmet: true,
                    is_dir: true,
                    source_name: Some("CyberAssets".to_string()),
                    created_utc: None,
                    entries: vec![
                        IndexedEntry {
                            name: "hero_banner.png".to_string(),
                            path: "textures/hero_banner.png".to_string(),
                            size: 12 * 1024 * 1024,
                            is_dir: false,
                        },
                        IndexedEntry {
                            name: "main.js".to_string(),
                            path: "ui/main.js".to_string(),
                            size: 512,
                            is_dir: false,
                        },
                        IndexedEntry {
                            name: "textures".to_string(),
                            path: "textures".to_string(),
                            size: 0,
                            is_dir: true,
                        },
                    ],
                },
                IndexedArchive {
                    path: r"C:\Work\webapp.prism".to_string(),
                    name: "webapp.prism".to_string(),
                    dir: r"C:\Work".to_string(),
                    compressed_bytes: 100 * 1024,
                    orig_bytes: 400 * 1024,
                    ratio_pct: 25.0,
                    saved_bytes: 300 * 1024,
                    entry_count: 1,
                    algorithm: "ZSTD".to_string(),
                    modified_ts: 200,
                    has_pmet: true,
                    is_dir: true,
                    source_name: Some("webapp".to_string()),
                    created_utc: None,
                    entries: vec![IndexedEntry {
                        name: "app.ts".to_string(),
                        path: "src/app.ts".to_string(),
                        size: 2048,
                        is_dir: false,
                    }],
                },
            ],
        };

        // ext: + size:>
        let r1 = execute_search(&cache, "ext:png size:>10mb", "all", 50);
        assert_eq!(r1["total_matches"].as_u64(), Some(1));
        assert_eq!(r1["results"][0]["name"].as_str(), Some("hero_banner.png"));

        // ext: comma-separated OR + code category
        let r2 = execute_search(&cache, "ext:js,ts", "code", 50);
        assert_eq!(r2["total_matches"].as_u64(), Some(2));

        // arc: + type:folder
        let r3 = execute_search(&cache, "arc:cyber type:folder", "all", 50);
        assert_eq!(r3["total_matches"].as_u64(), Some(1));
        assert_eq!(r3["results"][0]["name"].as_str(), Some("textures"));

        // Wildcard + AND terms
        let r4 = execute_search(&cache, "hero*.png textures", "media", 50);
        assert_eq!(r4["total_matches"].as_u64(), Some(1));

        // size:<1kb
        let r5 = execute_search(&cache, "type:file size:<1kb", "all", 50);
        assert_eq!(r5["total_matches"].as_u64(), Some(1));
        assert_eq!(r5["results"][0]["name"].as_str(), Some("main.js"));
    }

    #[test]
    fn native_scan_skips_protected_and_system_dirs() {
        let dir = make_temp_dir("native_skip");
        let cache_path = dir.join("cache.json");
        write_test_prism(&dir.join("keep.prism"), 1u32 << 7, 100, b"1234", None, None);
        write_test_prism(
            &dir.join("node_modules").join("skip1.prism"),
            1u32 << 7,
            100,
            b"1234",
            None,
            None,
        );
        write_test_prism(
            &dir.join(".gemini").join("skip2.prism"),
            1u32 << 7,
            100,
            b"1234",
            None,
            None,
        );

        let (cache, _, _, _) =
            scan_all_prism_archives(true, Some(&[dir.clone()]), Some(&cache_path));
        assert_eq!(cache.archives.len(), 1);
        assert_eq!(cache.archives[0].name, "keep.prism");

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn extracts_paths_from_es_output_lines() {
        assert_eq!(
            extract_path_from_es_line(r"12345 2026-12-26 10:00:00 D:\Backups\My Pack.prism")
                .as_deref(),
            Some(r"D:\Backups\My Pack.prism")
        );
        assert_eq!(
            extract_path_from_es_line(r"C:\Solo\test.prism").as_deref(),
            Some(r"C:\Solo\test.prism")
        );
        assert_eq!(extract_path_from_es_line("   "), None);
    }
}
