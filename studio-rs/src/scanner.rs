use crate::prism_cli::{
    find_prism_exe, is_task_cancelled, new_command_no_window, try_begin_task, EventEmitter,
    TaskState,
};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::{HashMap, HashSet};
use std::fs::{self, File, OpenOptions};
use std::io::{Read, Seek, SeekFrom};
use std::os::windows::ffi::OsStrExt;
use std::os::windows::fs::MetadataExt;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex, OnceLock};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};
use walkdir::WalkDir;
use windows_sys::Win32::Storage::FileSystem::{
    GetDiskFreeSpaceExW, GetLogicalDrives, GetVolumeInformationW,
};
use windows_sys::Win32::UI::Shell::{
    SHFileOperationW, FOF_ALLOWUNDO, FOF_NOCONFIRMATION, FOF_SILENT, FO_DELETE, SHFILEOPSTRUCTW,
};

const SAMPLE_BYTES: usize = 64 * 1024;
const FULL_HASH_CHUNK_BYTES: usize = 128 * 1024;
const FULL_HASH_CANCEL_CHECK_EVERY: usize = 32; // every 4 MiB
const MIN_SAVINGS_PCT: f64 = 8.0;
const MAX_SCAN_DEPTH: usize = 18;
const PROGRESS_INTERVAL_MS: u64 = 180;
pub const SCAN_CACHE_VERSION: u32 = 2;
const CACHE_VERSION: u32 = SCAN_CACHE_VERSION;
const SNAPSHOT_TTL_SECS: u64 = 15 * 60; // 15 minutes
const DIR_CACHE_TTL_SECS: u64 = 6 * 3600; // 6 hours
const FILE_CACHE_TTL_SECS: u64 = 7 * 86400; // 7 days
const MAX_FILE_CACHE_ENTRIES: usize = 50_000;
const MAX_DIR_CACHE_ENTRIES: usize = 10_000;
const MAX_SNAPSHOT_ENTRIES: usize = 8;
const PARALLEL_WORKERS: usize = 6;

const FILE_ATTRIBUTE_REPARSE_POINT: u32 = 0x0400;
const FILE_ATTRIBUTE_OFFLINE: u32 = 0x1000;
const FILE_ATTRIBUTE_RECALL_ON_OPEN: u32 = 0x0004_0000;
const FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS: u32 = 0x0040_0000;

const SYSTEM_DIR_NAMES: &[&str] = &[
    "windows",
    "winsxs",
    "windowsapps",
    "driverstore",
    "system32",
    "syswow64",
    "programdata",
    "recovery",
    "$recycle.bin",
    "system volume information",
    "boot",
    "efi",
    "perflogs",
    "msocache",
    "config.msi",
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

/// AI agent workspaces, conversation brains, artifacts, creations, and personal vaults.
/// Never scanned, recommended, or deleted by Storage Optimizer.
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
const REPACK_ARCHIVE_EXTS: &[&str] = &["zip", "tar", "gz", "tgz"];
const INSTALLER_EXTS: &[&str] = &["exe", "msi", "msix", "iso", "dmg", "zip"];
const PERSONAL_USER_DIRS: &[&str] = &[
    "pictures",
    "videos",
    "downloads",
    "desktop",
    "documents",
    "music",
];

const PROJECT_MARKERS: &[&str] = &[
    "package.json",
    "Cargo.toml",
    "pyproject.toml",
    "CMakeLists.txt",
    "pom.xml",
    "build.gradle",
    "build.gradle.kts",
    "tsconfig.json",
];

fn scan_cancel_flag() -> &'static AtomicBool {
    static FLAG: OnceLock<AtomicBool> = OnceLock::new();
    FLAG.get_or_init(|| AtomicBool::new(false))
}

pub fn cancel_cold_scan() -> Value {
    scan_cancel_flag().store(true, Ordering::SeqCst);
    json!({ "ok": true })
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum GameAppKind {
    GameRoot,
    GameSubtree,
    SourceProject,
    InstalledApp,
}

#[derive(Debug, Default, Clone)]
pub struct ScanStats {
    pub scanned_files: u64,
    pub scanned_folders: u64,
    pub scanned_bytes: u64,
    pub skipped_reparse: u64,
    pub skipped_access_denied: u64,
    pub skipped_system_dirs: u64,
    pub skipped_cloud_placeholders: u64,
    pub cache_hits_dirs: u64,
    pub cache_hits_files: u64,
    pub cache_hits_hashes: u64,
}

impl ScanStats {
    fn to_json(&self) -> Value {
        json!({
            "scanned_files": self.scanned_files,
            "scanned_folders": self.scanned_folders,
            "scanned_bytes": self.scanned_bytes,
            "skipped_reparse": self.skipped_reparse,
            "skipped_access_denied": self.skipped_access_denied,
            "skipped_system_dirs": self.skipped_system_dirs,
            "skipped_cloud_placeholders": self.skipped_cloud_placeholders,
            "cache_hits_dirs": self.cache_hits_dirs,
            "cache_hits_files": self.cache_hits_files,
            "cache_hits_hashes": self.cache_hits_hashes,
        })
    }
}

#[derive(Debug, Clone, Serialize, Deserialize)]
struct CachedFileEntry {
    size: u64,
    mtime: u64,
    #[serde(default)]
    savings: Option<(u64, f64, bool)>,
    #[serde(default)]
    partial_hash: Option<[u8; 32]>,
    #[serde(default)]
    full_hash: Option<[u8; 32]>,
    cached_at: u64,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
struct CachedDirEntry {
    dir_mtime: u64,
    size_bytes: u64,
    file_count: u64,
    newest_mtime: u64,
    oldest_mtime: u64,
    top_children: Vec<Value>,
    #[serde(default)]
    sampled_savings: Option<(f64, bool)>,
    cached_at: u64,
}

static SNAPSHOT_INSERT_SEQ: AtomicU64 = AtomicU64::new(1);

#[derive(Debug, Clone, Serialize, Deserialize)]
struct CachedSnapshot {
    cached_at: u64,
    #[serde(default)]
    seq: u64,
    payload: Value,
}

#[derive(Debug, Clone, Serialize, Deserialize)]
struct ScanCacheData {
    version: u32,
    #[serde(default)]
    files: HashMap<String, CachedFileEntry>,
    #[serde(default)]
    dirs: HashMap<String, CachedDirEntry>,
    #[serde(default)]
    snapshots: HashMap<String, CachedSnapshot>,
}

impl Default for ScanCacheData {
    fn default() -> Self {
        Self {
            version: CACHE_VERSION,
            files: HashMap::new(),
            dirs: HashMap::new(),
            snapshots: HashMap::new(),
        }
    }
}

fn cache_key_norm(path: &Path) -> String {
    strip_verbatim_prefix(path)
        .to_string_lossy()
        .replace('/', "\\")
        .trim_end_matches('\\')
        .to_ascii_lowercase()
}

fn default_scan_cache_path() -> PathBuf {
    let base = std::env::var_os("LOCALAPPDATA")
        .map(PathBuf::from)
        .unwrap_or_else(std::env::temp_dir);
    base.join("PRISM").join("scan_cache_v2.json")
}

fn scan_cache_store() -> &'static Mutex<ScanCacheData> {
    static STORE: OnceLock<Mutex<ScanCacheData>> = OnceLock::new();
    STORE.get_or_init(|| Mutex::new(load_scan_cache_from_path(&default_scan_cache_path())))
}

fn load_scan_cache_from_path(path: &Path) -> ScanCacheData {
    let raw = match fs::read(path) {
        Ok(b) => b,
        Err(_) => return ScanCacheData::default(),
    };
    match serde_json::from_slice::<ScanCacheData>(&raw) {
        Ok(c) if c.version == CACHE_VERSION => c,
        _ => ScanCacheData::default(),
    }
}

fn prune_scan_cache(cache: &mut ScanCacheData, now_secs: u64) {
    cache.files.retain(|_, v| now_secs.saturating_sub(v.cached_at) <= FILE_CACHE_TTL_SECS);
    if cache.files.len() > MAX_FILE_CACHE_ENTRIES {
        let mut keys: Vec<(String, u64)> = cache.files.iter().map(|(k, v)| (k.clone(), v.cached_at)).collect();
        keys.sort_by_key(|(_, t)| *t);
        let drop_n = keys.len() - MAX_FILE_CACHE_ENTRIES;
        for (k, _) in keys.into_iter().take(drop_n) {
            cache.files.remove(&k);
        }
    }
    cache.dirs.retain(|_, v| now_secs.saturating_sub(v.cached_at) <= DIR_CACHE_TTL_SECS);
    if cache.dirs.len() > MAX_DIR_CACHE_ENTRIES {
        let mut keys: Vec<(String, u64)> = cache.dirs.iter().map(|(k, v)| (k.clone(), v.cached_at)).collect();
        keys.sort_by_key(|(_, t)| *t);
        let drop_n = keys.len() - MAX_DIR_CACHE_ENTRIES;
        for (k, _) in keys.into_iter().take(drop_n) {
            cache.dirs.remove(&k);
        }
    }
    cache.snapshots.retain(|_, v| now_secs.saturating_sub(v.cached_at) <= SNAPSHOT_TTL_SECS);
    if cache.snapshots.len() > MAX_SNAPSHOT_ENTRIES {
        let mut keys: Vec<(String, u64, u64)> = cache
            .snapshots
            .iter()
            .map(|(k, v)| (k.clone(), v.cached_at, v.seq))
            .collect();
        keys.sort_by_key(|(_, t, seq)| (*t, *seq));
        let drop_n = keys.len() - MAX_SNAPSHOT_ENTRIES;
        for (k, _, _) in keys.into_iter().take(drop_n) {
            cache.snapshots.remove(&k);
        }
    }
}

fn save_scan_cache_to_path(cache: &mut ScanCacheData, path: &Path, now_secs: u64) {
    prune_scan_cache(cache, now_secs);
    if let Some(parent) = path.parent() {
        let _ = fs::create_dir_all(parent);
    }
    let tmp = path.with_extension("json.tmp");
    if let Ok(bytes) = serde_json::to_vec(cache) {
        if fs::write(&tmp, bytes).is_ok() {
            let _ = fs::rename(&tmp, path);
        }
    }
}

fn invalidate_paths_in_cache(cache: &mut ScanCacheData, paths: &[PathBuf]) {
    if paths.is_empty() {
        return;
    }
    cache.snapshots.clear();
    for p in paths {
        let key = cache_key_norm(p);
        cache.files.remove(&key);
        cache.dirs.remove(&key);
        // Drop any cached descendants under a deleted/modified directory
        let prefix = format!("{}\\", key);
        cache.files.retain(|k, _| !k.starts_with(&prefix));
        cache.dirs.retain(|k, _| !k.starts_with(&prefix));
        // Drop cached stats for every ancestor directory
        let mut cur = p.parent();
        while let Some(anc) = cur {
            let akey = cache_key_norm(anc);
            if akey.is_empty() {
                break;
            }
            cache.dirs.remove(&akey);
            cur = anc.parent();
        }
    }
}

pub(crate) fn invalidate_and_save_paths(paths: &[PathBuf]) {
    let now_secs = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    if let Ok(mut cache) = scan_cache_store().lock() {
        invalidate_paths_in_cache(&mut cache, paths);
        save_scan_cache_to_path(&mut cache, &default_scan_cache_path(), now_secs);
    }
}

pub fn clear_scan_cache() -> Value {
    let path = default_scan_cache_path();
    if let Ok(mut cache) = scan_cache_store().lock() {
        *cache = ScanCacheData::default();
    }
    let _ = fs::remove_file(&path);
    if let Some(parent) = path.parent() {
        let _ = fs::remove_file(parent.join("scan_cache_v1.json"));
    }
    json!({ "ok": true })
}

fn build_snapshot_key(roots: &[String], prefs: &ScanPrefs) -> String {
    let mut norm_roots: Vec<String> = roots.iter().map(|r| cache_key_norm(Path::new(r))).collect();
    norm_roots.sort();
    let mut h = Sha256::new();
    let raw = format!(
        "{:?}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}|{}",
        norm_roots,
        prefs.include_dev_caches,
        prefs.include_temp_caches,
        prefs.include_installers,
        prefs.include_duplicates,
        prefs.include_archives,
        prefs.include_media,
        prefs.include_folders,
        prefs.include_cold_files,
        prefs.high_trust_only,
        prefs.min_age_days,
        prefs.min_bytes,
        prefs.image_mode,
        prefs.video_mode
    );
    h.update(raw.as_bytes());
    let dig = h.finalize();
    dig.iter().take(12).map(|b| format!("{:02x}", b)).collect()
}

#[derive(Debug, Clone)]
pub struct DirStats {
    pub size_bytes: u64,
    pub file_count: u64,
    pub newest_mtime: u64,
    pub oldest_mtime: u64,
    pub top_children: Vec<Value>,
    pub largest_files: Vec<(PathBuf, u64)>,
    pub sampled_savings: Option<(f64, bool)>,
}

fn is_reparse_point(meta: &fs::Metadata) -> bool {
    (meta.file_attributes() & FILE_ATTRIBUTE_REPARSE_POINT) != 0
}

fn is_cloud_placeholder(meta: &fs::Metadata) -> bool {
    (meta.file_attributes()
        & (FILE_ATTRIBUTE_OFFLINE | FILE_ATTRIBUTE_RECALL_ON_OPEN | FILE_ATTRIBUTE_RECALL_ON_DATA_ACCESS))
        != 0
}

fn meta_mtime_secs(meta: &fs::Metadata, fallback: u64) -> u64 {
    meta.modified()
        .ok()
        .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
        .map(|d| d.as_secs())
        .unwrap_or(fallback)
}

fn meta_atime_secs(meta: &fs::Metadata, fallback: u64) -> u64 {
    meta.accessed()
        .ok()
        .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
        .map(|d| d.as_secs())
        .unwrap_or(fallback)
}

pub fn strip_verbatim_prefix(p: &Path) -> PathBuf {
    let s = p.to_string_lossy();
    if let Some(rest) = s.strip_prefix(r"\\?\UNC\") {
        PathBuf::from(format!(r"\\{}", rest))
    } else if let Some(rest) = s.strip_prefix(r"\\?\") {
        PathBuf::from(rest)
    } else {
        p.to_path_buf()
    }
}

fn is_drive_root(p: &Path) -> bool {
    let s = p.to_string_lossy();
    let trimmed = s.trim_end_matches(['\\', '/']);
    if trimmed.is_empty() {
        return true;
    }
    let bytes = trimmed.as_bytes();
    bytes.len() == 2 && bytes[0].is_ascii_alphabetic() && bytes[1] == b':'
}

fn is_prism_vault_path(p: &Path) -> bool {
    let p_low = strip_verbatim_prefix(p).to_string_lossy().to_ascii_lowercase();
    if let Ok(appdata) = std::env::var("APPDATA") {
        let vault_dir = strip_verbatim_prefix(&PathBuf::from(appdata).join("PRISM"));
        let v_low = vault_dir.to_string_lossy().to_ascii_lowercase();
        if !v_low.is_empty() && (p_low == v_low || p_low.starts_with(&format!("{}\\", v_low))) {
            return true;
        }
    }
    if let Ok(local) = std::env::var("LOCALAPPDATA") {
        let stage_dir = strip_verbatim_prefix(&PathBuf::from(local).join("PRISM"));
        let s_low = stage_dir.to_string_lossy().to_ascii_lowercase();
        if !s_low.is_empty() && (p_low == s_low || p_low.starts_with(&format!("{}\\", s_low))) {
            return true;
        }
    }
    false
}

fn system_drive_letter() -> char {
    std::env::var("SystemDrive")
        .ok()
        .and_then(|s| s.chars().next())
        .map(|c| c.to_ascii_uppercase())
        .unwrap_or('C')
}

pub fn list_drives() -> Value {
    let sys_letter = system_drive_letter();
    let mask = unsafe { GetLogicalDrives() };
    let mut drives: Vec<Value> = Vec::new();
    for i in 0..26u32 {
        if (mask & (1 << i)) == 0 {
            continue;
        }
        let letter = (b'A' + i as u8) as char;
        let path_str = format!("{}:\\", letter);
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
        if !ok || total_bytes == 0 {
            continue;
        }
        let mut vol_name = [0u16; 261];
        let label_ok = unsafe {
            GetVolumeInformationW(
                wide.as_ptr(),
                vol_name.as_mut_ptr(),
                vol_name.len() as u32,
                std::ptr::null_mut(),
                std::ptr::null_mut(),
                std::ptr::null_mut(),
                std::ptr::null_mut(),
                0,
            ) != 0
        };
        let label = if label_ok {
            let len = vol_name.iter().position(|&c| c == 0).unwrap_or(0);
            String::from_utf16_lossy(&vol_name[..len])
        } else {
            String::new()
        };
        drives.push(json!({
            "path": path_str,
            "drive": format!("{}:", letter),
            "label": label,
            "total_bytes": total_bytes,
            "free_bytes": free_avail,
            "used_bytes": total_bytes.saturating_sub(free_avail),
            "is_system": letter.to_ascii_uppercase() == sys_letter,
        }));
    }
    Value::Array(drives)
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
    let is_system = path_str
        .chars()
        .next()
        .map(|c| c.to_ascii_uppercase() == system_drive_letter())
        .unwrap_or(false);
    json!({
        "ok": ok,
        "path": path_str,
        "drive": drive,
        "total_bytes": total_bytes,
        "free_bytes": free_avail,
        "used_bytes": total_bytes.saturating_sub(free_avail),
        "is_system": is_system,
    })
}

/// Defense-in-depth hard exclusions: returns `Some(reason)` if the path must NEVER be recommended or deleted.
pub fn is_hard_excluded_path(path: &Path) -> Option<&'static str> {
    let clean = strip_verbatim_prefix(path);
    let comps: Vec<String> = clean
        .components()
        .filter_map(|c| c.as_os_str().to_str().map(|s| s.to_ascii_lowercase()))
        .collect();

    if let Some(fname) = clean.file_name().and_then(|s| s.to_str()) {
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
        if PROTECTED_AI_AND_VAULT_DIRS.contains(&comp.as_str()) {
            return Some("Protected AI agent / Antigravity creations or Obsidian vault");
        }
        if comp == "appdata" {
            let next1 = comps.get(i + 1).map(|s| s.as_str());
            let next2 = comps.get(i + 2).map(|s| s.as_str());
            let next3 = comps.get(i + 3).map(|s| s.as_str());
            if next1 == Some("local") && next2 == Some("programs") {
                return Some("Installed user programs directory");
            }
            if next1 == Some("local") && next2 == Some("packages") {
                return Some("Windows Store / MSIX app state directory");
            }
            if next1 == Some("roaming") && next2 == Some("microsoft") {
                return Some("Windows user profile state directory");
            }
            if next1 == Some("local") && next2 == Some("microsoft") && next3 == Some("windows") {
                return Some("Windows shell user data directory");
            }
        }
        if VCS_DIR_NAMES.contains(&comp.as_str()) {
            return Some("Version control repository metadata");
        }
    }

    if is_prism_vault_path(&clean) {
        return Some("PRISM vault or staging directory");
    }

    if let Some(ext) = clean.extension().and_then(|e| e.to_str()) {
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

fn is_pruned_dir_name(name_lower: &str) -> bool {
    SYSTEM_DIR_NAMES.contains(&name_lower)
        || INSTALLED_SOFTWARE_DIRS.contains(&name_lower)
        || VCS_DIR_NAMES.contains(&name_lower)
        || PROTECTED_AI_AND_VAULT_DIRS.contains(&name_lower)
        || name_lower.starts_with("python")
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

    let mut has_exe_or_dll = false;
    let mut has_game_asset = false;
    if let Ok(entries) = fs::read_dir(dir) {
        for entry in entries.flatten().take(200) {
            let name = entry.file_name().to_string_lossy().to_ascii_lowercase();
            if (name.starts_with("steam_api") && name.ends_with(".dll"))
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

    let mut cur = Some(dir);
    let mut depth = 0;
    while let Some(p) = cur {
        if depth > 4 {
            break;
        }
        // Never treat AppData\Local\Temp or a bare user profile dir as a SourceProject root.
        let p_name = p
            .file_name()
            .and_then(|s| s.to_str())
            .map(|s| s.to_ascii_lowercase());
        if matches!(p_name.as_deref(), Some("appdata") | Some("temp") | Some("users")) {
            break;
        }
        if p.parent()
            .and_then(|pp| pp.file_name())
            .and_then(|s| s.to_str())
            .map(|s| s.eq_ignore_ascii_case("users"))
            .unwrap_or(false)
        {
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

const PERSONAL_NON_DOWNLOADS_DIRS: &[&str] = &[
    "pictures",
    "videos",
    "desktop",
    "documents",
    "music",
];

const INSTALLER_NAME_TOKENS: &[&str] = &[
    "setup",
    "install",
    "installer",
    "redist",
    "vcredist",
    "portable",
    "driver",
    "win64",
    "x64",
];

const PYTHON_MANIFESTS: &[&str] = &[
    "pyproject.toml",
    "requirements.txt",
    "requirements-dev.txt",
    "setup.py",
    "setup.cfg",
    "Pipfile",
    "poetry.lock",
    "uv.lock",
    "environment.yml",
];

fn is_in_personal_user_dir(path: &Path) -> bool {
    path.components().any(|c| {
        c.as_os_str()
            .to_str()
            .map(|s| PERSONAL_USER_DIRS.contains(&s.to_ascii_lowercase().as_str()))
            .unwrap_or(false)
    })
}

fn is_in_personal_non_downloads(path: &Path) -> bool {
    path.components().any(|c| {
        c.as_os_str()
            .to_str()
            .map(|s| PERSONAL_NON_DOWNLOADS_DIRS.contains(&s.to_ascii_lowercase().as_str()))
            .unwrap_or(false)
    })
}

fn is_in_downloads_dir_with_check(full_path: &Path, check_path: &Path) -> bool {
    if let Some(parent) = full_path.parent() {
        if detect_game_or_app_dir(parent) == Some(GameAppKind::SourceProject) {
            return false;
        }
    }
    let comps: Vec<String> = check_path
        .components()
        .filter_map(|c| match c {
            std::path::Component::Normal(s) => s.to_str().map(|x| x.to_ascii_lowercase()),
            _ => None,
        })
        .collect();
    for i in 0..comps.len() {
        if comps[i] == "downloads" {
            // Actual user Downloads (`Users\<user>\Downloads`) or root `Downloads`
            if i == 0 || (i >= 2 && comps[i - 2] == "users") {
                return true;
            }
        }
    }
    false
}

#[allow(dead_code)]
fn is_in_downloads_dir(path: &Path) -> bool {
    is_in_downloads_dir_with_check(path, path)
}

fn is_installer_name_token_match(name_lower: &str) -> bool {
    INSTALLER_NAME_TOKENS.iter().any(|tok| name_lower.contains(tok))
}

fn is_installer_filename_match(name_lower: &str, ext_lower: &str) -> bool {
    matches!(ext_lower, "msi" | "msix" | "dmg") || is_installer_name_token_match(name_lower)
}

fn is_known_temp_or_browser_cache_location(path: &Path) -> bool {
    let comps: Vec<String> = path
        .components()
        .filter_map(|c| c.as_os_str().to_str().map(|s| s.to_ascii_lowercase()))
        .collect();
    for i in (0..comps.len()).rev() {
        if comps[i] == "appdata" {
            let rest = &comps[i + 1..];
            if rest.len() >= 2 && rest[0] == "local" && rest[1] == "temp" {
                return true;
            }
            if rest.iter().any(|s| {
                matches!(
                    s.as_str(),
                    "crashdumps" | "user data" | "ebwebview" | "default" | "profiles"
                )
            }) {
                return true;
            }
            return false;
        }
        if comps[i] == "temp" || comps[i] == "crashdumps" {
            return true;
        }
    }
    false
}

fn find_project_root(path: &Path) -> Option<PathBuf> {
    let mut cur = path.parent();
    let mut depth = 0usize;
    while let Some(p) = cur {
        if depth > 8 {
            break;
        }
        let p_name = p
            .file_name()
            .and_then(|s| s.to_str())
            .map(|s| s.to_ascii_lowercase());
        if matches!(p_name.as_deref(), Some("appdata") | Some("temp") | Some("users")) {
            break;
        }
        if p.parent()
            .and_then(|pp| pp.file_name())
            .and_then(|s| s.to_str())
            .map(|s| s.eq_ignore_ascii_case("users"))
            .unwrap_or(false)
        {
            break;
        }
        if p.join(".git").exists() || has_project_marker(p) {
            return Some(p.to_path_buf());
        }
        cur = p.parent();
        depth += 1;
    }
    None
}

fn has_rebuild_manifest(dir: &Path, dname_lower: &str) -> bool {
    let Some(parent) = dir.parent() else {
        return false;
    };
    match dname_lower {
        ".venv" | "venv" => PYTHON_MANIFESTS.iter().any(|m| parent.join(m).is_file()),
        "node_modules" | ".next" => parent.join("package.json").is_file(),
        "target" => parent.join("Cargo.toml").is_file(),
        ".gradle" => {
            parent.join("build.gradle").is_file()
                || parent.join("build.gradle.kts").is_file()
                || parent.join("settings.gradle").is_file()
                || parent.join("settings.gradle.kts").is_file()
        }
        "dist" | "build" => has_project_marker(parent),
        "__pycache__" | ".pytest_cache" => true,
        _ => has_project_marker(parent),
    }
}

fn is_explicit_games_root(root: &Path) -> bool {
    root.file_name()
        .and_then(|s| s.to_str())
        .map(|s| GAME_ROOT_NAMES.contains(&s.to_ascii_lowercase().as_str()))
        .unwrap_or(false)
}

fn has_project_marker(dir: &Path) -> bool {
    PROJECT_MARKERS.iter().any(|m| dir.join(m).is_file())
}

fn is_in_local_temp_subdir(path: &Path) -> bool {
    let comps: Vec<String> = path
        .components()
        .filter_map(|c| c.as_os_str().to_str().map(|s| s.to_ascii_lowercase()))
        .collect();
    if comps.len() >= 4 {
        for i in (0..comps.len().saturating_sub(3)).rev() {
            if comps[i] == "appdata" && comps[i + 1] == "local" && comps[i + 2] == "temp" {
                return i + 3 == comps.len() - 1;
            }
        }
    }
    false
}

fn is_strictly_inside_local_temp(root: &Path) -> bool {
    let comps: Vec<String> = root
        .components()
        .filter_map(|c| c.as_os_str().to_str().map(|s| s.to_ascii_lowercase()))
        .collect();
    for i in (0..comps.len().saturating_sub(3)).rev() {
        if comps[i] == "appdata" && comps[i + 1] == "local" && comps[i + 2] == "temp" {
            // Strictly nested inside AppData\Local\Temp\<subdir>, e.g. unit-test temp roots.
            return comps.len() > i + 3;
        }
    }
    false
}

fn is_inside_appdata_system_tree(path: &Path) -> bool {
    let comps: Vec<String> = path
        .components()
        .filter_map(|c| c.as_os_str().to_str().map(|s| s.to_ascii_lowercase()))
        .collect();
    for i in (0..comps.len()).rev() {
        if comps[i] == "appdata" {
            let sub = comps.get(i + 1).map(|s| s.as_str());
            if matches!(sub, Some("local") | Some("roaming") | Some("locallow")) {
                let is_temp = comps.get(i + 2).map(|s| s.as_str()) == Some("temp");
                let is_crash = comps.iter().skip(i + 2).any(|s| s == "crashdumps");
                return !is_temp && !is_crash;
            }
        }
    }
    false
}

fn is_in_temp_or_crash_dumps(path: &Path) -> bool {
    let comps: Vec<String> = path
        .components()
        .filter_map(|c| c.as_os_str().to_str().map(|s| s.to_ascii_lowercase()))
        .collect();
    for i in (0..comps.len()).rev() {
        if comps[i] == "appdata" && comps.get(i + 1).map(|s| s.as_str()) == Some("local") {
            if comps.get(i + 2).map(|s| s.as_str()) == Some("temp") {
                return true;
            }
            if comps.iter().skip(i + 2).any(|s| s == "crashdumps") {
                return true;
            }
            return false;
        }
    }
    false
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

/// Fast 4-byte LZ-match probe using an 8 KiB stack hash table (`[u16; 4096]`).
/// Returns fraction of 4-byte positions with a prior identical 4-byte match in the same 64 KiB block.
fn compute_lz_hit_ratio(data: &[u8]) -> f64 {
    if data.len() < 8 {
        return 0.0;
    }
    let mut hits: u64 = 0;
    let mut total: u64 = 0;
    for chunk in data.chunks(65_535) {
        if chunk.len() < 8 {
            continue;
        }
        let mut table = [u16::MAX; 4096];
        let mut i = 0usize;
        while i + 4 <= chunk.len() {
            let v = u32::from_le_bytes([chunk[i], chunk[i + 1], chunk[i + 2], chunk[i + 3]]);
            let h = ((v.wrapping_mul(2654435761)) >> 20) as usize & 4095;
            let prev = table[h];
            table[h] = i as u16;
            total += 1;
            if prev != u16::MAX {
                let p = prev as usize;
                if p < i && chunk[p..p + 4] == chunk[i..i + 4] {
                    hits += 1;
                }
            }
            i += 1;
        }
    }
    if total == 0 {
        0.0
    } else {
        (hits as f64 / total as f64).clamp(0.0, 1.0)
    }
}

fn round_pct_1(pct: f64) -> f64 {
    (pct * 10.0).round() / 10.0
}

fn savings_tuple(total_size: u64, pct: f64, measured: bool) -> (u64, f64, bool) {
    let clamped = pct.clamp(0.0, 95.0);
    let saved = ((total_size as f64) * (clamped / 100.0)).round() as u64;
    (saved, round_pct_1(clamped), measured)
}

fn read_head_mid_tail_sample(f: &mut File, total_size: u64) -> Vec<u8> {
    let mut buf = Vec::new();
    if total_size <= (SAMPLE_BYTES * 3) as u64 {
        let take = (total_size as usize).min(SAMPLE_BYTES * 3);
        buf.resize(take, 0);
        let n = f.read(&mut buf).unwrap_or(0);
        buf.truncate(n);
    } else {
        let mut slice = vec![0u8; SAMPLE_BYTES];
        let n1 = f.read(&mut slice).unwrap_or(0);
        buf.extend_from_slice(&slice[..n1]);

        let mid = (total_size / 2).saturating_sub((SAMPLE_BYTES / 2) as u64);
        if f.seek(SeekFrom::Start(mid)).is_ok() {
            let n2 = f.read(&mut slice).unwrap_or(0);
            buf.extend_from_slice(&slice[..n2]);
        }

        let tail = total_size.saturating_sub(SAMPLE_BYTES as u64);
        if f.seek(SeekFrom::Start(tail)).is_ok() {
            let n3 = f.read(&mut slice).unwrap_or(0);
            buf.extend_from_slice(&slice[..n3]);
        }
    }
    buf
}

fn estimate_zip_cd_savings(f: &mut File, total_size: u64) -> Option<(u64, f64, bool)> {
    if total_size < 22 {
        return None;
    }
    let tail_len = total_size.min(65_557) as usize;
    let tail_start = total_size - tail_len as u64;
    f.seek(SeekFrom::Start(tail_start)).ok()?;
    let mut tail = vec![0u8; tail_len];
    let n = f.read(&mut tail).ok()?;
    tail.truncate(n);
    if tail.len() < 22 {
        return None;
    }

    // Locate EOCD signature 0x06054b50 scanning backwards
    let mut eocd_pos = None;
    for i in (0..=tail.len() - 22).rev() {
        if tail[i] == 0x50 && tail[i + 1] == 0x4b && tail[i + 2] == 0x05 && tail[i + 3] == 0x06 {
            eocd_pos = Some(i);
            break;
        }
    }
    let pos = eocd_pos?;
    let cd_entries = u16::from_le_bytes([tail[pos + 10], tail[pos + 11]]) as usize;
    let cd_size = u32::from_le_bytes([
        tail[pos + 12],
        tail[pos + 13],
        tail[pos + 14],
        tail[pos + 15],
    ]) as u64;
    let cd_offset = u32::from_le_bytes([
        tail[pos + 16],
        tail[pos + 17],
        tail[pos + 18],
        tail[pos + 19],
    ]) as u64;

    if cd_entries == 0 || cd_size == 0 || cd_offset >= total_size {
        return None;
    }

    let to_read = cd_size.min(256 * 512).min(total_size - cd_offset) as usize;
    f.seek(SeekFrom::Start(cd_offset)).ok()?;
    let mut cd = vec![0u8; to_read];
    let cdn = f.read(&mut cd).ok()?;
    cd.truncate(cdn);

    let mut stored_bytes: u64 = 0;
    let mut deflated_bytes: u64 = 0;
    let mut media_bytes: u64 = 0;
    let mut other_bytes: u64 = 0;
    let mut parsed = 0usize;
    let mut off = 0usize;

    while parsed < 256 && off + 46 <= cd.len() {
        if !(cd[off] == 0x50 && cd[off + 1] == 0x4b && cd[off + 2] == 0x01 && cd[off + 3] == 0x02) {
            break;
        }
        let method = u16::from_le_bytes([cd[off + 10], cd[off + 11]]);
        let comp_size = u32::from_le_bytes([cd[off + 20], cd[off + 21], cd[off + 22], cd[off + 23]]) as u64;
        let uncomp_size = u32::from_le_bytes([cd[off + 24], cd[off + 25], cd[off + 26], cd[off + 27]]) as u64;
        let name_len = u16::from_le_bytes([cd[off + 28], cd[off + 29]]) as usize;
        let extra_len = u16::from_le_bytes([cd[off + 30], cd[off + 31]]) as usize;
        let comment_len = u16::from_le_bytes([cd[off + 32], cd[off + 33]]) as usize;

        if off + 46 + name_len > cd.len() {
            break;
        }
        let name_str = String::from_utf8_lossy(&cd[off + 46..off + 46 + name_len]);
        let is_dir_entry = name_str.ends_with('/');
        if !is_dir_entry {
            let inner_ext = name_str
                .rsplit('.')
                .next()
                .map(|s| s.to_ascii_lowercase())
                .unwrap_or_default();
            let is_media = matches!(
                inner_ext.as_str(),
                "jpg" | "jpeg" | "png" | "mp4" | "webm" | "mp3" | "zip" | "7z" | "pak"
                    | "webp" | "mkv" | "mov" | "avi" | "ogg" | "aac" | "rar" | "gz" | "xz" | "zst"
            );
            let w = comp_size.max(uncomp_size).max(1);
            if is_media {
                media_bytes = media_bytes.saturating_add(w);
            } else if method == 0 {
                stored_bytes = stored_bytes.saturating_add(w);
            } else if method == 8 {
                deflated_bytes = deflated_bytes.saturating_add(w);
            } else {
                other_bytes = other_bytes.saturating_add(w);
            }
        }

        parsed += 1;
        let step = 46usize
            .saturating_add(name_len)
            .saturating_add(extra_len)
            .saturating_add(comment_len);
        off = off.saturating_add(step);
    }

    let total_w = stored_bytes
        .saturating_add(deflated_bytes)
        .saturating_add(media_bytes)
        .saturating_add(other_bytes);
    if total_w == 0 {
        return None;
    }

    let pct = (stored_bytes as f64 * 40.0
        + deflated_bytes as f64 * 12.0
        + media_bytes as f64 * 2.0
        + other_bytes as f64 * 6.0)
        / (total_w as f64);
    Some(savings_tuple(total_size, pct, true))
}

fn estimate_gz_savings(f: &mut File, total_size: u64) -> Option<(u64, f64, bool)> {
    if total_size < 18 {
        return None;
    }
    let mut hdr = [0u8; 10];
    f.seek(SeekFrom::Start(0)).ok()?;
    if f.read(&mut hdr).ok()? < 10 || hdr[0] != 0x1f || hdr[1] != 0x8b {
        return None;
    }
    let mut tail = [0u8; 4];
    f.seek(SeekFrom::Start(total_size - 4)).ok()?;
    if f.read(&mut tail).ok()? < 4 {
        return None;
    }
    let isize_val = u32::from_le_bytes(tail) as u64;
    if total_size < 4 * 1024 * 1024 * 1024 && isize_val > total_size {
        let gz_ratio = (total_size as f64) / (isize_val as f64);
        let pct = if gz_ratio > 0.92 {
            2.0
        } else if gz_ratio < 0.40 {
            14.0
        } else {
            8.0
        };
        return Some(savings_tuple(total_size, pct, true));
    }
    if isize_val > 0 && isize_val <= total_size {
        return Some(savings_tuple(total_size, 2.0, true));
    }
    None
}

fn estimate_png_savings(f: &mut File, total_size: u64) -> Option<(u64, f64, bool)> {
    let mut hdr = [0u8; 32];
    f.seek(SeekFrom::Start(0)).ok()?;
    if f.read(&mut hdr).ok()? < 26 {
        return None;
    }
    if &hdr[0..8] != b"\x89PNG\r\n\x1a\n" || &hdr[12..16] != b"IHDR" {
        return None;
    }
    let w = u32::from_be_bytes([hdr[16], hdr[17], hdr[18], hdr[19]]) as f64;
    let h = u32::from_be_bytes([hdr[20], hdr[21], hdr[22], hdr[23]]) as f64;
    let bit_depth = hdr[24].max(1) as f64;
    let channels = match hdr[25] {
        0 => 1.0,
        2 => 3.0,
        3 => 1.0,
        4 => 2.0,
        6 => 4.0,
        _ => 3.0,
    };
    let raw_bytes = w * h * channels * (bit_depth / 8.0);
    if raw_bytes <= 0.0 {
        return None;
    }
    let ratio = (total_size as f64) / raw_bytes;
    let pct = if ratio < 0.25 {
        4.0
    } else if ratio > 0.55 {
        24.0
    } else {
        12.0
    };
    Some(savings_tuple(total_size, pct, true))
}

fn estimate_jpg_savings(f: &mut File, total_size: u64) -> Option<(u64, f64, bool)> {
    let take = (total_size as usize).min(SAMPLE_BYTES);
    let mut buf = vec![0u8; take];
    f.seek(SeekFrom::Start(0)).ok()?;
    let n = f.read(&mut buf).ok()?;
    buf.truncate(n);
    if buf.len() < 4 || buf[0] != 0xFF || buf[1] != 0xD8 {
        return None;
    }
    let mut i = 2usize;
    let mut app_bytes: usize = 0;
    let mut base_pct: Option<f64> = None;
    while i + 1 < buf.len() {
        if buf[i] != 0xFF {
            i += 1;
            continue;
        }
        while i < buf.len() && buf[i] == 0xFF {
            i += 1;
        }
        if i >= buf.len() {
            break;
        }
        let marker = buf[i];
        i += 1;
        if marker == 0xD9 || marker == 0xDA {
            break;
        }
        if matches!(marker, 0x01 | 0xD0..=0xD8) {
            continue;
        }
        if i + 2 > buf.len() {
            break;
        }
        let seg_len = u16::from_be_bytes([buf[i], buf[i + 1]]) as usize;
        if seg_len < 2 {
            break;
        }
        match marker {
            0xC0 => {
                base_pct = Some(16.0); // SOF0 baseline
                break;
            }
            0xC2 => {
                base_pct = Some(10.0); // SOF2 progressive
                break;
            }
            0xE0..=0xEF => {
                app_bytes = app_bytes.saturating_add(seg_len);
            }
            _ => {}
        }
        i = i.saturating_add(seg_len);
    }
    let mut pct = base_pct?;
    if app_bytes > 4096 && total_size > 0 {
        let meta_pct = ((app_bytes as f64) / (total_size as f64) * 100.0).min(8.0);
        pct = (pct + meta_pct).min(30.0);
    }
    Some(savings_tuple(total_size, pct, true))
}

fn estimate_webp_savings(f: &mut File, total_size: u64) -> Option<(u64, f64, bool)> {
    let take = (total_size as usize).min(SAMPLE_BYTES);
    let mut buf = vec![0u8; take];
    f.seek(SeekFrom::Start(0)).ok()?;
    let n = f.read(&mut buf).ok()?;
    buf.truncate(n);
    if buf.len() < 16 || &buf[0..4] != b"RIFF" || &buf[8..12] != b"WEBP" {
        return None;
    }
    match &buf[12..16] {
        b"VP8 " => Some(savings_tuple(total_size, 3.0, true)),
        b"VP8L" => Some(savings_tuple(total_size, 8.0, true)),
        b"VP8X" => {
            if buf.windows(4).any(|w| w == b"VP8L") {
                Some(savings_tuple(total_size, 8.0, true))
            } else if buf.windows(4).any(|w| w == b"VP8 ") {
                Some(savings_tuple(total_size, 3.0, true))
            } else {
                None
            }
        }
        _ => None,
    }
}

fn contains_bytes(haystack: &[u8], needle: &[u8]) -> bool {
    if needle.is_empty() || haystack.len() < needle.len() {
        return false;
    }
    haystack.windows(needle.len()).any(|w| w == needle)
}

fn estimate_video_savings(f: &mut File, total_size: u64, video_mode: &str) -> Option<(u64, f64, bool)> {
    let take = (total_size as usize).min(SAMPLE_BYTES);
    let mut buf = vec![0u8; take];
    f.seek(SeekFrom::Start(0)).ok()?;
    let n1 = f.read(&mut buf).ok()?;
    buf.truncate(n1);

    if total_size > SAMPLE_BYTES as u64 {
        let tail_start = total_size.saturating_sub(SAMPLE_BYTES as u64);
        if f.seek(SeekFrom::Start(tail_start)).is_ok() {
            let mut tail = vec![0u8; SAMPLE_BYTES];
            let n2 = f.read(&mut tail).unwrap_or(0);
            buf.extend_from_slice(&tail[..n2]);
        }
    }

    let is_modern = contains_bytes(&buf, b"av01")
        || contains_bytes(&buf, b"vp09")
        || contains_bytes(&buf, b"hvc1")
        || contains_bytes(&buf, b"hev1")
        || contains_bytes(&buf, b"V_VP9")
        || contains_bytes(&buf, b"V_AV1")
        || contains_bytes(&buf, b"V_MPEGH/ISO/HEVC");
    if is_modern {
        return Some(savings_tuple(total_size, 4.0, true));
    }

    let is_legacy = contains_bytes(&buf, b"avc1")
        || contains_bytes(&buf, b"mp4v")
        || contains_bytes(&buf, b"MJPG")
        || contains_bytes(&buf, b"V_MPEG4/ISO/AVC");
    if is_legacy {
        let pct = if video_mode == "lossless" { 3.0 } else { 26.0 };
        return Some(savings_tuple(total_size, pct, true));
    }

    None
}

/// Content-aware savings estimator: computes Shannon entropy + 4-byte LZ-match probe.
/// Returns `(est_saved_bytes, savings_pct, measured)`.
#[cfg(test)]
pub fn estimate_savings_from_sample(sample: &[u8], total_size: u64, ext: &str) -> (u64, f64, bool) {
    if total_size == 0 {
        return (0, 0.0, false);
    }
    let el = ext.to_ascii_lowercase();
    match el.as_str() {
        "7z" | "rar" | "zst" | "xz" | "br" => {
            return savings_tuple(total_size, 2.0, false);
        }
        "zip" | "gz" => {
            return savings_tuple(total_size, 14.0, false);
        }
        "png" | "jpg" | "jpeg" | "webp" => {
            return savings_tuple(total_size, 12.0, false);
        }
        "mp4" | "mkv" | "avi" | "mov" | "webm" => {
            return savings_tuple(total_size, 28.0, false);
        }
        _ => {}
    }

    if sample.is_empty() {
        return savings_tuple(total_size, 12.0, false);
    }

    let entropy = compute_shannon_entropy(sample);
    let lz_hit_ratio = compute_lz_hit_ratio(sample);
    let pct = ((lz_hit_ratio * 85.0).max((1.0 - entropy / 8.0) * 90.0)).clamp(0.0, 88.0);
    savings_tuple(total_size, pct, true)
}

/// Content-aware file savings estimator with real format header/CD/LZ probing.
/// Returns `(est_saved_bytes, savings_pct, measured)`.
pub fn estimate_file_savings_with_mode(
    path: &Path,
    total_size: u64,
    ext: &str,
    video_mode: &str,
) -> (u64, f64, bool) {
    if total_size == 0 {
        return (0, 0.0, false);
    }
    let el = ext.to_ascii_lowercase();
    match el.as_str() {
        "7z" | "rar" | "zst" | "xz" | "br" => {
            return savings_tuple(total_size, 2.0, false);
        }
        "zip" => {
            if let Ok(mut f) = File::open(path) {
                if let Some(res) = estimate_zip_cd_savings(&mut f, total_size) {
                    return res;
                }
            }
            return savings_tuple(total_size, 14.0, false);
        }
        "gz" => {
            if let Ok(mut f) = File::open(path) {
                if let Some(res) = estimate_gz_savings(&mut f, total_size) {
                    return res;
                }
            }
            return savings_tuple(total_size, 14.0, false);
        }
        "png" => {
            if let Ok(mut f) = File::open(path) {
                if let Some(res) = estimate_png_savings(&mut f, total_size) {
                    return res;
                }
            }
            return savings_tuple(total_size, 12.0, false);
        }
        "jpg" | "jpeg" => {
            if let Ok(mut f) = File::open(path) {
                if let Some(res) = estimate_jpg_savings(&mut f, total_size) {
                    return res;
                }
            }
            return savings_tuple(total_size, 12.0, false);
        }
        "webp" => {
            if let Ok(mut f) = File::open(path) {
                if let Some(res) = estimate_webp_savings(&mut f, total_size) {
                    return res;
                }
            }
            return savings_tuple(total_size, 12.0, false);
        }
        "mp4" | "mkv" | "avi" | "mov" | "webm" => {
            if let Ok(mut f) = File::open(path) {
                if let Some(res) = estimate_video_savings(&mut f, total_size, video_mode) {
                    return res;
                }
            }
            let fallback = if video_mode == "lossless" { 3.0 } else { 28.0 };
            return savings_tuple(total_size, fallback, false);
        }
        _ => {}
    }

    // .tar and all cold/raw/text/binary files: 3x64 KiB head/mid/tail sample + LZ/entropy probe
    if let Ok(mut f) = File::open(path) {
        let buf = read_head_mid_tail_sample(&mut f, total_size);
        if !buf.is_empty() {
            let entropy = compute_shannon_entropy(&buf);
            let lz_hit_ratio = compute_lz_hit_ratio(&buf);
            let pct = ((lz_hit_ratio * 85.0).max((1.0 - entropy / 8.0) * 90.0)).clamp(0.0, 88.0);
            return savings_tuple(total_size, pct, true);
        }
    }
    savings_tuple(total_size, 12.0, false)
}

/// Content-aware file savings estimator (default video_mode = "lossy").
/// Returns `(est_saved_bytes, savings_pct, measured)`.
pub fn estimate_file_savings(path: &Path, total_size: u64, ext: &str) -> (u64, f64, bool) {
    estimate_file_savings_with_mode(path, total_size, ext, "lossy")
}

/// Samples up to 6 largest files in a game folder and computes size-weighted savings.
fn estimate_game_folder_savings(largest_files: &[(PathBuf, u64)]) -> (f64, bool) {
    if largest_files.is_empty() {
        return (20.0, false);
    }
    let mut total_w: u64 = 0;
    let mut weighted_pct: f64 = 0.0;
    let mut any_measured = false;
    for (fp, sz) in largest_files.iter().take(6) {
        if *sz == 0 {
            continue;
        }
        let ext = fp.extension().and_then(|e| e.to_str()).unwrap_or("");
        let (_saved, pct, measured) = estimate_file_savings(fp, *sz, ext);
        total_w = total_w.saturating_add(*sz);
        weighted_pct += (*sz as f64) * pct;
        if measured {
            any_measured = true;
        }
    }
    if total_w == 0 {
        return (20.0, false);
    }
    (round_pct_1(weighted_pct / (total_w as f64)), any_measured)
}

/// Pure-Rust SHA-256 (FIPS 180-4) for zero-false-positive duplicate detection.
struct Sha256 {
    state: [u32; 8],
    buf: [u8; 64],
    buf_len: usize,
    total_len: u64,
}

impl Sha256 {
    const K: [u32; 64] = [
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    ];

    fn new() -> Self {
        Self {
            state: [
                0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
            ],
            buf: [0u8; 64],
            buf_len: 0,
            total_len: 0,
        }
    }

    fn compress_block(state: &mut [u32; 8], block: &[u8; 64]) {
        let mut w = [0u32; 64];
        for i in 0..16 {
            w[i] = u32::from_be_bytes([
                block[i * 4],
                block[i * 4 + 1],
                block[i * 4 + 2],
                block[i * 4 + 3],
            ]);
        }
        for i in 16..64 {
            let s0 = w[i - 15].rotate_right(7) ^ w[i - 15].rotate_right(18) ^ (w[i - 15] >> 3);
            let s1 = w[i - 2].rotate_right(17) ^ w[i - 2].rotate_right(19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16].wrapping_add(s0).wrapping_add(w[i - 7]).wrapping_add(s1);
        }
        let [mut a, mut b, mut c, mut d, mut e, mut f, mut g, mut h] = *state;
        for i in 0..64 {
            let s1 = e.rotate_right(6) ^ e.rotate_right(11) ^ e.rotate_right(25);
            let ch = (e & f) ^ ((!e) & g);
            let temp1 = h.wrapping_add(s1).wrapping_add(ch).wrapping_add(Self::K[i]).wrapping_add(w[i]);
            let s0 = a.rotate_right(2) ^ a.rotate_right(13) ^ a.rotate_right(22);
            let maj = (a & b) ^ (a & c) ^ (b & c);
            let temp2 = s0.wrapping_add(maj);

            h = g;
            g = f;
            f = e;
            e = d.wrapping_add(temp1);
            d = c;
            c = b;
            b = a;
            a = temp1.wrapping_add(temp2);
        }
        state[0] = state[0].wrapping_add(a);
        state[1] = state[1].wrapping_add(b);
        state[2] = state[2].wrapping_add(c);
        state[3] = state[3].wrapping_add(d);
        state[4] = state[4].wrapping_add(e);
        state[5] = state[5].wrapping_add(f);
        state[6] = state[6].wrapping_add(g);
        state[7] = state[7].wrapping_add(h);
    }

    fn update(&mut self, mut data: &[u8]) {
        self.total_len = self.total_len.wrapping_add(data.len() as u64);
        if self.buf_len > 0 {
            let need = 64 - self.buf_len;
            let take = need.min(data.len());
            self.buf[self.buf_len..self.buf_len + take].copy_from_slice(&data[..take]);
            self.buf_len += take;
            data = &data[take..];
            if self.buf_len == 64 {
                Self::compress_block(&mut self.state, &self.buf);
                self.buf_len = 0;
            }
        }
        while data.len() >= 64 {
            let block: &[u8; 64] = data[..64].try_into().unwrap();
            Self::compress_block(&mut self.state, block);
            data = &data[64..];
        }
        if !data.is_empty() {
            self.buf[..data.len()].copy_from_slice(data);
            self.buf_len = data.len();
        }
    }

    fn finalize(mut self) -> [u8; 32] {
        let bit_len = self.total_len.wrapping_mul(8);
        self.buf[self.buf_len] = 0x80;
        self.buf_len += 1;
        if self.buf_len > 56 {
            for b in &mut self.buf[self.buf_len..64] {
                *b = 0;
            }
            Self::compress_block(&mut self.state, &self.buf);
            self.buf_len = 0;
        }
        for b in &mut self.buf[self.buf_len..56] {
            *b = 0;
        }
        self.buf[56..64].copy_from_slice(&bit_len.to_be_bytes());
        Self::compress_block(&mut self.state, &self.buf);
        let mut out = [0u8; 32];
        for (i, word) in self.state.iter().enumerate() {
            out[i * 4..i * 4 + 4].copy_from_slice(&word.to_be_bytes());
        }
        out
    }
}

fn partial_file_hash(path: &Path, size: u64) -> Option<[u8; 32]> {
    let mut f = File::open(path).ok()?;
    let mut h = Sha256::new();
    h.update(&size.to_le_bytes());
    let mut buf = vec![0u8; SAMPLE_BYTES];
    if size <= (SAMPLE_BYTES * 3) as u64 {
        loop {
            let n = f.read(&mut buf).ok()?;
            if n == 0 {
                break;
            }
            h.update(&buf[..n]);
        }
    } else {
        let n1 = f.read(&mut buf).ok()?;
        h.update(&buf[..n1]);
        let mid = (size / 2).saturating_sub((SAMPLE_BYTES / 2) as u64);
        f.seek(SeekFrom::Start(mid)).ok()?;
        let n2 = f.read(&mut buf).ok()?;
        h.update(&buf[..n2]);
        let tail = size.saturating_sub(SAMPLE_BYTES as u64);
        f.seek(SeekFrom::Start(tail)).ok()?;
        let n3 = f.read(&mut buf).ok()?;
        h.update(&buf[..n3]);
    }
    Some(h.finalize())
}

fn full_file_hash(path: &Path, cancelled: &impl Fn() -> bool) -> Option<[u8; 32]> {
    let mut f = File::open(path).ok()?;
    let mut h = Sha256::new();
    let mut buf = vec![0u8; FULL_HASH_CHUNK_BYTES];
    let mut chunk_idx = 0usize;
    loop {
        if chunk_idx % FULL_HASH_CANCEL_CHECK_EVERY == 0 && cancelled() {
            return None;
        }
        chunk_idx += 1;
        let n = f.read(&mut buf).ok()?;
        if n == 0 {
            break;
        }
        h.update(&buf[..n]);
    }
    Some(h.finalize())
}

/// Computes exact recursive directory size without following NTFS reparse points/symlinks.
pub fn dir_size_bytes(path: &Path) -> u64 {
    if path.is_file() {
        return fs::metadata(path).map(|m| m.len()).unwrap_or(0);
    }
    let mut total = 0u64;
    let it = WalkDir::new(path).follow_links(false).into_iter().filter_entry(|e| {
        if e.depth() == 0 {
            return true;
        }
        e.metadata()
            .or_else(|_| fs::symlink_metadata(e.path()))
            .map(|m| !is_reparse_point(&m))
            .unwrap_or(false)
    });
    for entry in it.flatten() {
        if entry.file_type().is_file() {
            if let Ok(m) = entry.metadata() {
                total = total.saturating_add(m.len());
            }
        }
    }
    total
}

/// Accumulates exact non-double-counted folder stats and top 5 largest direct children.
/// Reuses `walkdir`'s cached `WIN32_FIND_DATA` metadata to avoid extra NTFS syscalls per file.
pub fn compute_dir_stats(
    root: &Path,
    now_secs: u64,
    stats: &mut ScanStats,
    cancelled: &impl Fn() -> bool,
) -> DirStats {
    let mut size_bytes: u64 = 0;
    let mut file_count: u64 = 0;
    let mut newest_mtime: u64 = 0;
    let mut oldest_mtime: u64 = u64::MAX;
    let mut child_sizes: HashMap<PathBuf, (String, u64, bool)> = HashMap::new();
    let mut largest_files: Vec<(PathBuf, u64)> = Vec::new();

    let mut it = WalkDir::new(root).follow_links(false).into_iter();
    while let Some(res) = it.next() {
        if cancelled() {
            break;
        }
        let entry = match res {
            Ok(e) => e,
            Err(_) => {
                stats.skipped_access_denied += 1;
                continue;
            }
        };
        if entry.depth() == 0 {
            continue;
        }
        let p = entry.path();
        let sym_meta = match entry.metadata().or_else(|_| fs::symlink_metadata(p)) {
            Ok(m) => m,
            Err(_) => {
                stats.skipped_access_denied += 1;
                continue;
            }
        };
        if is_reparse_point(&sym_meta) {
            stats.skipped_reparse += 1;
            if entry.file_type().is_dir() {
                it.skip_current_dir();
            }
            continue;
        }

        let rel = p.strip_prefix(root).unwrap_or(p);
        let first_comp = rel.components().next().map(|c| c.as_os_str().to_os_string());

        if entry.file_type().is_dir() {
            if entry.depth() == 1 {
                if let Some(ref fc) = first_comp {
                    let child_path = root.join(fc);
                    let child_name = fc.to_string_lossy().to_string();
                    child_sizes.entry(child_path).or_insert((child_name, 0, true));
                }
            }
            continue;
        }

        if entry.file_type().is_file() {
            if is_cloud_placeholder(&sym_meta) {
                stats.skipped_cloud_placeholders += 1;
                continue;
            }
            let sz = sym_meta.len();
            let mt = meta_mtime_secs(&sym_meta, now_secs);
            size_bytes = size_bytes.saturating_add(sz);
            file_count += 1;
            if mt > newest_mtime {
                newest_mtime = mt;
            }
            if mt < oldest_mtime {
                oldest_mtime = mt;
            }
            if let Some(ref fc) = first_comp {
                let child_path = root.join(fc);
                let child_name = fc.to_string_lossy().to_string();
                let is_dir = entry.depth() > 1;
                let slot = child_sizes
                    .entry(child_path)
                    .or_insert((child_name, 0, is_dir));
                slot.1 = slot.1.saturating_add(sz);
            }
            if sz > 0 {
                if largest_files.len() < 6 {
                    largest_files.push((p.to_path_buf(), sz));
                    largest_files.sort_by(|a, b| b.1.cmp(&a.1));
                } else if sz > largest_files[5].1 {
                    largest_files[5] = (p.to_path_buf(), sz);
                    largest_files.sort_by(|a, b| b.1.cmp(&a.1));
                }
            }
        }
    }

    if oldest_mtime == u64::MAX {
        oldest_mtime = now_secs;
    }
    if newest_mtime == 0 {
        newest_mtime = now_secs;
    }

    let mut children: Vec<(PathBuf, String, u64, bool)> = child_sizes
        .into_iter()
        .map(|(p, (n, sz, is_d))| (p, n, sz, is_d))
        .collect();
    children.sort_by(|a, b| b.2.cmp(&a.2));
    children.truncate(5);
    let top_children: Vec<Value> = children
        .into_iter()
        .map(|(p, n, sz, is_d)| {
            json!({
                "name": n,
                "path": p.to_string_lossy(),
                "size_bytes": sz,
                "is_dir": is_d
            })
        })
        .collect();

    DirStats {
        size_bytes,
        file_count,
        newest_mtime,
        oldest_mtime,
        top_children,
        largest_files,
        sampled_savings: None,
    }
}

#[derive(Debug, Clone)]
pub struct Classification {
    pub action_type: &'static str,
    pub safety_tier: &'static str,
    pub safety_reason: String,
    pub category: &'static str,
    pub source_kind: &'static str,
}

/// Classifies a candidate file into `(action_type, safety_tier, safety_reason, category, source_kind)`,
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
            category: "old_archive",
            source_kind: "archive",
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
                category: "large_media",
                source_kind: "video",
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
                category: "large_media",
                source_kind: if is_image { "image" } else { "audio" },
            });
        }
        return Some(Classification {
            action_type: "media_lossless",
            safety_tier: "review",
            safety_reason: "Media outside standard user folders; review before optimizing".to_string(),
            category: "large_media",
            source_kind: if is_image { "image" } else { "audio" },
        });
    }

    Some(Classification {
        action_type: "archive_prism",
        safety_tier: "safe",
        safety_reason: "Cold standalone file; lossless .prism archive with SHA-256 verification + Recycle Bin".to_string(),
        category: "cold_file",
        source_kind: "file",
    })
}

fn classify_atomic_folder(
    path: &Path,
    appdata_check_path: &Path,
    dname_lower: &str,
    explicit_games: bool,
    root_path: &Path,
    depth: usize,
) -> Option<(&'static str, &'static str, &'static str, &'static str, f64, bool)> {
    // Returns (category, source_kind, action_type, safety_tier, savings_pct, requires_age_cutoff)
    if explicit_games && path != root_path && depth == 1 {
        return Some(("game_folder", "folder", "archive_prism", "review", 25.0, false));
    }
    match dname_lower {
        "node_modules" | "__pycache__" | ".pytest_cache" | ".gradle" | ".next" | ".venv" | "venv" => {
            Some(("dev_cache", "folder", "delete_safe", "safe", 100.0, false))
        }
        "target" => {
            if path.parent().map(|pp| pp.join("Cargo.toml").is_file()).unwrap_or(false) {
                Some(("dev_cache", "folder", "delete_safe", "safe", 100.0, false))
            } else {
                None
            }
        }
        "dist" | "build" => {
            if path.parent().map(has_project_marker).unwrap_or(false) {
                Some(("dev_cache", "folder", "delete_safe", "safe", 100.0, true))
            } else {
                None
            }
        }
        "cache" => {
            // Never classify a "cache" dir inside a source project or personal user docs.
            if path
                .parent()
                .and_then(detect_game_or_app_dir)
                == Some(GameAppKind::SourceProject)
            {
                return None;
            }
            if is_in_personal_user_dir(appdata_check_path) {
                return None;
            }
            if is_known_temp_or_browser_cache_location(appdata_check_path) {
                Some(("temp_cache", "folder", "delete_safe", "safe", 100.0, false))
            } else {
                None
            }
        }
        "code cache" | "gpucache" | "shadercache" | "crashdumps" => {
            Some(("temp_cache", "folder", "delete_safe", "safe", 100.0, false))
        }
        _ => {
            if is_in_local_temp_subdir(appdata_check_path) {
                Some(("temp_cache", "folder", "delete_safe", "safe", 100.0, false))
            } else {
                None
            }
        }
    }
}

fn folder_safety_reason(category: &str, dname_lower: &str, file_count: u64, age_days: u64) -> String {
    match category {
        "game_folder" => format!(
            "Cold game folder ({} files, last modified {}d ago); whole-folder reversible .prism archive",
            file_count, age_days
        ),
        "temp_cache" => format!(
            "Temporary/browser cache folder ({} files, last modified {}d ago); safe to recycle",
            file_count, age_days
        ),
        "dev_cache" => match dname_lower {
            "node_modules" => format!("Rebuildable npm dependencies ({} files, last modified {}d ago)", file_count, age_days),
            "target" => format!("Rebuildable Cargo/Rust build artifacts ({} files, last modified {}d ago)", file_count, age_days),
            "__pycache__" | ".pytest_cache" => format!("Rebuildable Python cache ({} files, last modified {}d ago)", file_count, age_days),
            ".venv" | "venv" => format!("Python virtual environment ({} files, last modified {}d ago)", file_count, age_days),
            ".gradle" => format!("Rebuildable Gradle cache ({} files, last modified {}d ago)", file_count, age_days),
            ".next" => format!("Rebuildable Next.js build cache ({} files, last modified {}d ago)", file_count, age_days),
            _ => format!("Rebuildable project build output ({} files, last modified {}d ago)", file_count, age_days),
        },
        _ => format!("Cold folder ({} files, last modified {}d ago)", file_count, age_days),
    }
}

#[derive(Debug, Clone)]
struct ConfidenceSignals<'a> {
    category: &'a str,
    action_type: &'a str,
    name_lower: &'a str,
    path: &'a Path,
    safety_tier: &'a str,
    age_days: u64,
    #[allow(dead_code)]
    size_bytes: u64,
    file_count: u64,
    est_savings_pct: f64,
    savings_measured: bool,
    has_parent_manifest: bool,
    #[allow(dead_code)]
    inside_source_repo: bool,
    dup_cross_project: bool,
    dup_same_dir: bool,
    installer_name_match: bool,
}

#[derive(Debug, Clone, Default)]
struct CandidateSignalExtras {
    savings_measured: bool,
    has_parent_manifest: bool,
    inside_source_repo: bool,
    dup_cross_project: bool,
    dup_same_dir: bool,
    installer_name_match: bool,
    location_check_path: Option<PathBuf>,
}

fn confidence_label_for(score: u64) -> &'static str {
    if score >= 82 {
        "High"
    } else if score >= 60 {
        "Medium"
    } else if score >= 40 {
        "Low"
    } else {
        "Uncertain"
    }
}

fn compute_confidence(sig: &ConfidenceSignals<'_>) -> (u64, &'static str, Vec<String>) {
    let ext = sig
        .path
        .extension()
        .and_then(|e| e.to_str())
        .map(|s| s.to_ascii_lowercase())
        .unwrap_or_default();

    let mut score: i64 = match sig.category {
        "dev_cache" => match sig.name_lower {
            "node_modules" | "target" | "__pycache__" | ".pytest_cache" | ".next" => 78,
            ".gradle" => 74,
            "dist" | "build" => 68,
            ".venv" | "venv" => 62,
            _ => 70,
        },
        "temp_cache" => {
            if is_known_temp_or_browser_cache_location(sig.path) {
                82
            } else {
                48
            }
        }
        "duplicate" => 76,
        "installer" => match ext.as_str() {
            "msi" | "msix" | "dmg" => 74,
            "exe" => 62,
            "iso" => 55,
            "zip" => 42,
            _ => 58,
        },
        "old_archive" => 68,
        "large_media" => {
            if sig.safety_tier == "safe" {
                68
            } else {
                52
            }
        }
        "cold_file" => 56,
        "game_folder" => 48,
        _ => 55,
    };

    let mut factors: Vec<String> = Vec::new();

    // Positive deltas
    if sig.age_days >= 180 {
        score += 10;
        factors.push("+10 Inactive for 180+ days".to_string());
    } else if sig.age_days >= 90 {
        score += 6;
        factors.push("+6 Inactive for 90+ days".to_string());
    } else if sig.age_days >= 30 {
        score += 3;
        factors.push("+3 Inactive for 30+ days".to_string());
    }

    if sig.category == "dev_cache" && sig.has_parent_manifest {
        score += 10;
        factors.push("+10 Rebuild manifest found in parent".to_string());
    }
    if sig.category == "installer" && sig.installer_name_match {
        score += 10;
        factors.push("+10 Installer naming/format match".to_string());
    }
    if sig.category == "duplicate" && sig.dup_same_dir {
        score += 10;
        factors.push("+10 Duplicate in same folder / numbered copy".to_string());
    }
    if sig.action_type != "delete_safe" && sig.savings_measured {
        if sig.est_savings_pct >= 25.0 {
            score += 8;
            factors.push("+8 Verified compressible via content probe".to_string());
        } else if sig.est_savings_pct >= 12.0 {
            score += 4;
            factors.push("+4 Verified compressible via content probe".to_string());
        }
    }
    if (sig.category == "dev_cache" || sig.category == "temp_cache") && sig.file_count >= 50 {
        score += 4;
        factors.push("+4 Large cache tree (50+ files)".to_string());
    }

    // Negative deltas
    if sig.age_days < 1 {
        score -= 25;
        factors.push("-25 Modified <24h ago (active)".to_string());
    } else if sig.age_days < 7 {
        score -= 15;
        factors.push("-15 Modified <7d ago (recently active)".to_string());
    } else if sig.age_days < 14
        && matches!(sig.category, "dev_cache" | "temp_cache" | "installer")
    {
        score -= 6;
        factors.push("-6 Modified <14d ago".to_string());
    }

    if sig.category == "dev_cache" && !sig.has_parent_manifest {
        score -= 22;
        factors.push("-22 No rebuild manifest in parent".to_string());
    }
    if sig.category == "duplicate" && sig.dup_cross_project {
        score -= 22;
        factors.push("-22 Copies span different projects — may break references".to_string());
    }
    if !sig.savings_measured && sig.action_type != "delete_safe" {
        score -= 12;
        factors.push("-12 Extension heuristic only (unmeasured)".to_string());
    }
    if sig.action_type != "delete_safe" && sig.est_savings_pct < 10.0 {
        score -= 14;
        factors.push("-14 Low expected compression gain".to_string());
    }
    if sig.category == "installer" && ext == "zip" && !sig.installer_name_match {
        score -= 18;
        factors.push("-18 Generic .zip without installer naming".to_string());
    }
    if sig.category == "installer" && ext == "exe" && !sig.installer_name_match {
        score -= 14;
        factors.push("-14 No installer naming token (may be portable tool)".to_string());
    }

    // Clamp to calibrated range 15..=98
    let mut final_score = score.clamp(15, 98) as u64;

    // Tier consistency cap: review tier never shows a green 80%+ badge
    if sig.safety_tier == "review" && final_score > 78 {
        final_score = 78;
        factors.push("Capped at 78 (review tier)".to_string());
    }

    let label = confidence_label_for(final_score);
    (final_score, label, factors)
}

fn default_action_for(action_type: &str) -> &'static str {
    match action_type {
        "delete_safe" => "delete_choice",
        _ => "optimize",
    }
}

#[derive(Debug, Clone)]
pub struct ScanPrefs {
    pub include_dev_caches: bool,
    pub include_temp_caches: bool,
    pub include_installers: bool,
    pub include_duplicates: bool,
    pub include_archives: bool,
    pub include_media: bool,
    pub include_folders: bool,
    pub include_cold_files: bool,
    pub high_trust_only: bool,
    pub force_rescan: bool,
    pub min_age_days: u64,
    pub min_bytes: u64,
    pub image_mode: String,
    pub video_mode: String,
}

impl Default for ScanPrefs {
    fn default() -> Self {
        Self {
            include_dev_caches: true,
            include_temp_caches: true,
            include_installers: true,
            include_duplicates: true,
            include_archives: true,
            include_media: true,
            include_folders: true,
            include_cold_files: true,
            high_trust_only: false,
            force_rescan: false,
            min_age_days: 30,
            min_bytes: 5 * 1024 * 1024,
            image_mode: "native".to_string(),
            video_mode: "visual_lossless".to_string(),
        }
    }
}

fn apply_prefs_obj(prefs: &mut ScanPrefs, obj: &serde_json::Map<String, Value>) {
    if let Some(v) = obj.get("include_dev_caches").and_then(|v| v.as_bool()) {
        prefs.include_dev_caches = v;
    }
    if let Some(v) = obj.get("include_temp_caches").and_then(|v| v.as_bool()) {
        prefs.include_temp_caches = v;
    }
    if let Some(v) = obj.get("include_installers").and_then(|v| v.as_bool()) {
        prefs.include_installers = v;
    }
    if let Some(v) = obj.get("include_duplicates").and_then(|v| v.as_bool()) {
        prefs.include_duplicates = v;
    }
    if let Some(v) = obj.get("include_archives").and_then(|v| v.as_bool()) {
        prefs.include_archives = v;
    }
    if let Some(v) = obj.get("include_media").and_then(|v| v.as_bool()) {
        prefs.include_media = v;
    }
    if let Some(v) = obj
        .get("include_folders")
        .or_else(|| obj.get("scan_folders"))
        .and_then(|v| v.as_bool())
    {
        prefs.include_folders = v;
    }
    if let Some(v) = obj.get("include_cold_files").and_then(|v| v.as_bool()) {
        prefs.include_cold_files = v;
    }
    if let Some(v) = obj.get("high_trust_only").and_then(|v| v.as_bool()) {
        prefs.high_trust_only = v;
    }
    if let Some(v) = obj.get("force_rescan").and_then(|v| v.as_bool()) {
        prefs.force_rescan = v;
    }
    if let Some(v) = obj.get("min_age_days").and_then(|v| v.as_u64()) {
        prefs.min_age_days = v;
    }
    if let Some(v) = obj.get("min_bytes").and_then(|v| v.as_u64()) {
        prefs.min_bytes = v;
    } else if let Some(v) = obj.get("min_size_mb").and_then(|v| v.as_f64()) {
        prefs.min_bytes = (v.max(0.0) * 1024.0 * 1024.0) as u64;
    }
    if let Some(v) = obj.get("image_mode").and_then(|v| v.as_str()) {
        prefs.image_mode = v.to_string();
    }
    if let Some(v) = obj.get("video_mode").and_then(|v| v.as_str()) {
        prefs.video_mode = v.to_string();
    }
}

#[allow(clippy::too_many_arguments)]
fn build_candidate_json(
    path: &Path,
    name: &str,
    category: &str,
    source_kind: &str,
    action_type: &str,
    safety_tier: &str,
    safety_reason: String,
    is_dir: bool,
    size_bytes: u64,
    est_saved_bytes: u64,
    est_savings_pct: f64,
    file_count: u64,
    mtime: u64,
    atime: u64,
    age_days: u64,
    top_children: Vec<Value>,
    duplicate_paths: Vec<String>,
    duplicate_keep_path: Option<String>,
    extras: &CandidateSignalExtras,
) -> Value {
    let name_lower = name.to_ascii_lowercase();
    let loc_path = extras.location_check_path.as_deref().unwrap_or(path);
    let sig = ConfidenceSignals {
        category,
        action_type,
        name_lower: &name_lower,
        path: loc_path,
        safety_tier,
        age_days,
        size_bytes,
        file_count,
        est_savings_pct,
        savings_measured: extras.savings_measured,
        has_parent_manifest: extras.has_parent_manifest,
        inside_source_repo: extras.inside_source_repo,
        dup_cross_project: extras.dup_cross_project,
        dup_same_dir: extras.dup_same_dir,
        installer_name_match: extras.installer_name_match,
    };
    let (confidence, confidence_label, confidence_factors) = compute_confidence(&sig);
    let default_action = default_action_for(action_type);
    json!({
        "path": path.to_string_lossy(),
        "name": name,
        "category": category,
        "source_kind": source_kind,
        "action_type": action_type,
        "recommended_action": action_type,
        "default_action": default_action,
        "confidence": confidence,
        "confidence_label": confidence_label,
        "confidence_factors": confidence_factors,
        "safety_tier": safety_tier,
        "safety_reason": safety_reason,
        "is_dir": is_dir,
        "size_bytes": size_bytes,
        "size": size_bytes,
        "est_saved_bytes": est_saved_bytes,
        "est_savings_pct": est_savings_pct,
        "savings_pct": est_savings_pct,
        "file_count": file_count,
        "mtime": mtime,
        "atime": atime,
        "age_days": age_days,
        "top_children": top_children,
        "duplicate_paths": duplicate_paths,
        "duplicate_keep_path": duplicate_keep_path,
    })
}

#[derive(Clone)]
struct DupCandidate {
    path: PathBuf,
    check_path: PathBuf,
    name: String,
    size: u64,
    mtime: u64,
    atime: u64,
}

fn build_scan_done_payload(
    cancelled: bool,
    items: Vec<Value>,
    stats: &ScanStats,
) -> Value {
    let mut by_category: HashMap<String, (u64, u64)> = HashMap::new();
    let mut total_reclaimable_bytes: u64 = 0;
    for it in &items {
        let cat = it["category"].as_str().unwrap_or("cold_file").to_string();
        let saved = it["est_saved_bytes"].as_u64().unwrap_or(0);
        total_reclaimable_bytes = total_reclaimable_bytes.saturating_add(saved);
        let entry = by_category.entry(cat).or_insert((0, 0));
        entry.0 += 1;
        entry.1 = entry.1.saturating_add(saved);
    }
    let by_cat_json: serde_json::Map<String, Value> = by_category
        .into_iter()
        .map(|(k, (count, bytes))| (k, json!({ "count": count, "bytes": bytes })))
        .collect();

    json!({
        "ok": true,
        "cancelled": cancelled,
        "total_candidates": items.len(),
        "total_reclaimable_bytes": total_reclaimable_bytes,
        "by_category": by_cat_json,
        "stats": stats.to_json(),
        "candidates": items,
        "items": items,
    })
}

pub fn run_cold_scan_sync_with_prefs(
    emit: &EventEmitter,
    roots: Vec<String>,
    prefs: &ScanPrefs,
    cancel_flag: &AtomicBool,
) -> Value {
    let now_secs = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_secs())
        .unwrap_or(0);
    let cutoff_secs = now_secs.saturating_sub(prefs.min_age_days * 86400);
    let min_bytes = prefs.min_bytes;
    let snap_key = build_snapshot_key(&roots, prefs);

    // Snapshot cache hit (unless force_rescan or expired or invalidated by delete/optimize).
    // Always re-verify live existence and duplicate sibling counts so deleted duplicates never reappear.
    if !prefs.force_rescan {
        if let Ok(cache) = scan_cache_store().lock() {
            if let Some(snap) = cache.snapshots.get(&snap_key) {
                let age = now_secs.saturating_sub(snap.cached_at);
                if age <= SNAPSHOT_TTL_SECS {
                    let mut payload = snap.payload.clone();
                    let mut pruned_any = false;
                    if let Some(arr) = payload.get("candidates").and_then(|v| v.as_array()).cloned() {
                        let kept: Vec<Value> = arr
                            .into_iter()
                            .filter_map(|mut it| {
                                let p_str = it["path"].as_str()?;
                                let pp = Path::new(p_str);
                                if !pp.exists() || is_hard_excluded_path(pp).is_some() {
                                    pruned_any = true;
                                    return None;
                                }
                                if it["category"].as_str() == Some("duplicate") {
                                    let existing_dups: Vec<String> = it["duplicate_paths"]
                                        .as_array()
                                        .map(|a| {
                                            a.iter()
                                                .filter_map(|x| x.as_str())
                                                .filter(|s| Path::new(s).exists())
                                                .map(|s| s.to_string())
                                                .collect()
                                        })
                                        .unwrap_or_default();
                                    let keep_ok = it["duplicate_keep_path"]
                                        .as_str()
                                        .map(|kp| Path::new(kp).exists())
                                        .unwrap_or(false);
                                    if !keep_ok || existing_dups.len() < 2 {
                                        pruned_any = true;
                                        return None;
                                    }
                                    if let Some(obj) = it.as_object_mut() {
                                        obj.insert("duplicate_paths".to_string(), json!(existing_dups));
                                    }
                                }
                                Some(it)
                            })
                            .collect();
                        if pruned_any {
                            let mut by_cat: HashMap<String, (u64, u64)> = HashMap::new();
                            let mut total_rec: u64 = 0;
                            for it in &kept {
                                let cat = it["category"].as_str().unwrap_or("cold_file").to_string();
                                let sv = it["est_saved_bytes"].as_u64().unwrap_or(0);
                                total_rec = total_rec.saturating_add(sv);
                                let e = by_cat.entry(cat).or_insert((0, 0));
                                e.0 += 1;
                                e.1 = e.1.saturating_add(sv);
                            }
                            let by_cat_json: serde_json::Map<String, Value> = by_cat
                                .into_iter()
                                .map(|(k, (c, b))| (k, json!({ "count": c, "bytes": b })))
                                .collect();
                            if let Some(obj) = payload.as_object_mut() {
                                obj.insert("total_candidates".to_string(), json!(kept.len()));
                                obj.insert("total_reclaimable_bytes".to_string(), json!(total_rec));
                                obj.insert("by_category".to_string(), Value::Object(by_cat_json));
                                obj.insert("candidates".to_string(), json!(kept));
                                obj.insert("items".to_string(), json!(kept));
                            }
                        }
                    }
                    if let Some(obj) = payload.as_object_mut() {
                        obj.insert("from_cache".to_string(), json!(true));
                        obj.insert("cache_age_secs".to_string(), json!(age));
                        obj.insert("cache_ttl_secs".to_string(), json!(SNAPSHOT_TTL_SECS));
                    }
                    emit("scan_done", payload.clone());
                    return payload;
                }
            }
        }
    }

    // Clone local working cache snapshots so the hot walk runs completely lock-free.
    let (mut dir_cache_disk, mut file_cache_disk) = {
        if let Ok(mut cache) = scan_cache_store().lock() {
            prune_scan_cache(&mut cache, now_secs);
            (cache.dirs.clone(), cache.files.clone())
        } else {
            (HashMap::new(), HashMap::new())
        }
    };

    struct PendingFolder {
        path: PathBuf,
        appdata_check_path: PathBuf,
        name: String,
        dname_lower: String,
        dir_mtime: u64,
        category: &'static str,
        source_kind: &'static str,
        action_type: &'static str,
        safety_tier: &'static str,
        savings_pct: f64,
        requires_age: bool,
    }

    let mut items: Vec<Value> = Vec::new();
    let mut pending_folders: Vec<PendingFolder> = Vec::new();
    let mut stats = ScanStats::default();
    let mut size_groups: HashMap<u64, Vec<DupCandidate>> = HashMap::new();
    let mut dir_cache: HashMap<PathBuf, Option<GameAppKind>> = HashMap::new();
    let t_start = Instant::now();
    let mut last_emit = Instant::now()
        .checked_sub(Duration::from_millis(PROGRESS_INTERVAL_MS))
        .unwrap_or_else(Instant::now);

    let is_cancelled = || cancel_flag.load(Ordering::SeqCst);
    let mut cancelled = false;
    let mut entry_counter: u64 = 0;

    'outer: for root in &roots {
        if is_cancelled() {
            cancelled = true;
            break 'outer;
        }
        let root_path = Path::new(root);
        if !root_path.exists() {
            continue;
        }
        let explicit_games = is_explicit_games_root(root_path);
        let root_strictly_temp = is_strictly_inside_local_temp(root_path);

        let mut it = WalkDir::new(root_path)
            .follow_links(false)
            .max_depth(MAX_SCAN_DEPTH)
            .into_iter();

        while let Some(res) = it.next() {
            entry_counter += 1;
            if entry_counter % 256 == 0 && is_cancelled() {
                cancelled = true;
                break 'outer;
            }

            let entry = match res {
                Ok(e) => e,
                Err(_) => {
                    stats.skipped_access_denied += 1;
                    continue;
                }
            };
            let p = entry.path();
            let depth = entry.depth();

            if depth > 0 {
                let name_lower = entry.file_name().to_string_lossy().to_ascii_lowercase();
                if entry.file_type().is_dir() && is_pruned_dir_name(&name_lower) {
                    stats.skipped_system_dirs += 1;
                    it.skip_current_dir();
                    continue;
                }
                if is_hard_excluded_path(p).is_some() {
                    if entry.file_type().is_dir() {
                        stats.skipped_system_dirs += 1;
                        it.skip_current_dir();
                    }
                    continue;
                }
            }

            // Reuse walkdir's cached WIN32_FIND_DATA metadata (zero extra NTFS syscall on Windows).
            let sym_meta = match entry.metadata().or_else(|_| fs::symlink_metadata(p)) {
                Ok(m) => m,
                Err(_) => {
                    stats.skipped_access_denied += 1;
                    continue;
                }
            };

            if is_reparse_point(&sym_meta) {
                stats.skipped_reparse += 1;
                if entry.file_type().is_dir() {
                    it.skip_current_dir();
                }
                continue;
            }

            if entry.file_type().is_dir() {
                stats.scanned_folders += 1;
                if depth > 0 {
                    let dname_lower = entry.file_name().to_string_lossy().to_ascii_lowercase();
                    let rel_p = p.strip_prefix(root_path).unwrap_or(p);
                    let appdata_check_path = if root_strictly_temp { rel_p } else { p };
                    if let Some((category, source_kind, action_type, safety_tier, savings_pct, requires_age)) =
                        classify_atomic_folder(
                            p,
                            appdata_check_path,
                            &dname_lower,
                            explicit_games,
                            root_path,
                            depth,
                        )
                    {
                        let want_folder = match category {
                            "dev_cache" => prefs.include_dev_caches,
                            "temp_cache" => prefs.include_temp_caches,
                            "game_folder" => prefs.include_folders,
                            _ => prefs.include_folders,
                        };
                        // Atomic folder: skip descending in outer walk to guarantee NO double-counting or child spam.
                        it.skip_current_dir();
                        if !want_folder {
                            continue;
                        }
                        let dir_mtime = meta_mtime_secs(&sym_meta, now_secs);
                        pending_folders.push(PendingFolder {
                            path: p.to_path_buf(),
                            appdata_check_path: appdata_check_path.to_path_buf(),
                            name: entry.file_name().to_string_lossy().to_string(),
                            dname_lower,
                            dir_mtime,
                            category,
                            source_kind,
                            action_type,
                            safety_tier,
                            savings_pct,
                            requires_age,
                        });
                    }
                }
                if last_emit.elapsed().as_millis() as u64 >= PROGRESS_INTERVAL_MS {
                    last_emit = Instant::now();
                    let fps = stats.scanned_files as f64 / t_start.elapsed().as_secs_f64().max(0.01);
                    emit(
                        "scan_progress",
                        json!({
                            "phase": "scan",
                            "scanned": stats.scanned_files,
                            "scanned_files": stats.scanned_files,
                            "scanned_folders": stats.scanned_folders,
                            "scanned_bytes": stats.scanned_bytes,
                            "found": items.len() + pending_folders.len(),
                            "current_dir": p.to_string_lossy(),
                            "files_per_sec": fps,
                            "pct": 0,
                        }),
                    );
                }
                continue;
            }

            if entry.file_type().is_file() {
                if is_cloud_placeholder(&sym_meta) {
                    stats.skipped_cloud_placeholders += 1;
                    continue;
                }
                stats.scanned_files += 1;
                let sz = sym_meta.len();
                stats.scanned_bytes = stats.scanned_bytes.saturating_add(sz);

                if sz >= min_bytes && sz > 0 {
                    let mtime = meta_mtime_secs(&sym_meta, now_secs);
                    let atime = meta_atime_secs(&sym_meta, mtime);
                    let age_days = now_secs.saturating_sub(mtime) / 86400;
                    let name = entry.file_name().to_string_lossy().to_string();

                    let rel_p = p.strip_prefix(root_path).unwrap_or(p);
                    let appdata_check_path = if root_strictly_temp { rel_p } else { p };
                    let in_appdata_sys = is_inside_appdata_system_tree(appdata_check_path);
                    let in_temp_crash = is_in_temp_or_crash_dumps(appdata_check_path);

                    let parent = p.parent().unwrap_or(Path::new(".")).to_path_buf();
                    let kind = *dir_cache
                        .entry(parent.clone())
                        .or_insert_with(|| detect_game_or_app_dir(&parent));
                    let in_game_or_app = kind.is_some();

                    let dup_eligible_kind =
                        kind.is_none() || kind == Some(GameAppKind::SourceProject);
                    if prefs.include_duplicates && dup_eligible_kind && !in_appdata_sys {
                        size_groups.entry(sz).or_default().push(DupCandidate {
                            path: p.to_path_buf(),
                            check_path: appdata_check_path.to_path_buf(),
                            name: name.clone(),
                            size: sz,
                            mtime,
                            atime,
                        });
                    }

                    if mtime <= cutoff_secs {
                        let ext = p.extension().and_then(|e| e.to_str()).unwrap_or("");
                        let el = ext.to_ascii_lowercase();
                        let name_lower = name.to_ascii_lowercase();
                        let is_dl_installer = is_in_downloads_dir_with_check(p, appdata_check_path)
                            && INSTALLER_EXTS.contains(&el.as_str())
                            && (el != "zip" || is_installer_name_token_match(&name_lower));

                        if in_temp_crash {
                            if prefs.include_temp_caches && !is_file_locked(p) {
                                let (tier, reason) = if age_days < 1 {
                                    (
                                        "review",
                                        format!(
                                            "Temporary/crash file ({}d old); modified <24h ago — review before recycling",
                                            age_days
                                        ),
                                    )
                                } else {
                                    (
                                        "safe",
                                        format!(
                                            "Temporary/crash file ({}d old); safe to recycle",
                                            age_days
                                        ),
                                    )
                                };
                                let extras = CandidateSignalExtras {
                                    location_check_path: Some(appdata_check_path.to_path_buf()),
                                    ..Default::default()
                                };
                                items.push(build_candidate_json(
                                    p,
                                    &name,
                                    "temp_cache",
                                    "file",
                                    "delete_safe",
                                    tier,
                                    reason,
                                    false,
                                    sz,
                                    sz,
                                    100.0,
                                    1,
                                    mtime,
                                    atime,
                                    age_days,
                                    Vec::new(),
                                    Vec::new(),
                                    None,
                                    &extras,
                                ));
                            }
                        } else if in_appdata_sys {
                            // Never emit tiny/system AppData files (browser cookies, bookmarks, DBs, extensions)
                        } else if is_dl_installer {
                            if prefs.include_installers && !is_file_locked(p) {
                                let installer_match = is_installer_filename_match(&name_lower, &el);
                                let (tier, reason) = if el == "exe" && !installer_match {
                                    (
                                        "review",
                                        format!(
                                            "Downloaded executable ({}d old in Downloads); verify it is an installer (not a portable tool) before recycling",
                                            age_days
                                        ),
                                    )
                                } else if age_days >= 30 {
                                    (
                                        "safe",
                                        format!(
                                            "Downloaded installer/archive ({}d old in Downloads); safe to recycle once installed",
                                            age_days
                                        ),
                                    )
                                } else {
                                    (
                                        "review",
                                        format!(
                                            "Downloaded installer/archive ({}d old in Downloads); review before recycling",
                                            age_days
                                        ),
                                    )
                                };
                                let extras = CandidateSignalExtras {
                                    installer_name_match: installer_match,
                                    location_check_path: Some(appdata_check_path.to_path_buf()),
                                    ..Default::default()
                                };
                                items.push(build_candidate_json(
                                    p,
                                    &name,
                                    "installer",
                                    "file",
                                    "delete_safe",
                                    tier,
                                    reason,
                                    false,
                                    sz,
                                    sz,
                                    100.0,
                                    1,
                                    mtime,
                                    atime,
                                    age_days,
                                    Vec::new(),
                                    Vec::new(),
                                    None,
                                    &extras,
                                ));
                            }
                        } else if let Some(cls) = classify_candidate_file(
                            p,
                            ext,
                            in_game_or_app,
                            prefs.include_archives,
                            prefs.include_media,
                            &prefs.image_mode,
                            &prefs.video_mode,
                        ) {
                            if cls.category == "cold_file" && !prefs.include_cold_files {
                                continue;
                            }
                            if is_file_locked(p) {
                                continue;
                            }
                            let ckey = cache_key_norm(p);
                            let (est_saved, savings_pct, savings_measured) = match file_cache_disk.get(&ckey) {
                                Some(ce)
                                    if !prefs.force_rescan
                                        && ce.size == sz
                                        && ce.mtime == mtime
                                        && now_secs.saturating_sub(ce.cached_at) <= FILE_CACHE_TTL_SECS
                                        && ce.savings.is_some() =>
                                {
                                    stats.cache_hits_files += 1;
                                    ce.savings.unwrap()
                                }
                                _ => {
                                    let res = estimate_file_savings_with_mode(p, sz, ext, &prefs.video_mode);
                                    let entry = file_cache_disk.entry(ckey).or_insert(CachedFileEntry {
                                        size: sz,
                                        mtime,
                                        savings: None,
                                        partial_hash: None,
                                        full_hash: None,
                                        cached_at: now_secs,
                                    });
                                    if entry.size != sz || entry.mtime != mtime {
                                        entry.size = sz;
                                        entry.mtime = mtime;
                                        entry.partial_hash = None;
                                        entry.full_hash = None;
                                    }
                                    entry.savings = Some(res);
                                    entry.cached_at = now_secs;
                                    res
                                }
                            };
                            if savings_pct >= MIN_SAVINGS_PCT {
                                let extras = CandidateSignalExtras {
                                    savings_measured,
                                    inside_source_repo: kind == Some(GameAppKind::SourceProject),
                                    location_check_path: Some(appdata_check_path.to_path_buf()),
                                    ..Default::default()
                                };
                                items.push(build_candidate_json(
                                    p,
                                    &name,
                                    cls.category,
                                    cls.source_kind,
                                    cls.action_type,
                                    cls.safety_tier,
                                    cls.safety_reason,
                                    false,
                                    sz,
                                    est_saved,
                                    savings_pct,
                                    1,
                                    mtime,
                                    atime,
                                    age_days,
                                    Vec::new(),
                                    Vec::new(),
                                    None,
                                    &extras,
                                ));
                            }
                        }
                    }
                }

                if last_emit.elapsed().as_millis() as u64 >= PROGRESS_INTERVAL_MS {
                    last_emit = Instant::now();
                    let fps = stats.scanned_files as f64 / t_start.elapsed().as_secs_f64().max(0.01);
                    let cur_dir = p
                        .parent()
                        .map(|pp| pp.to_string_lossy().to_string())
                        .unwrap_or_default();
                    emit(
                        "scan_progress",
                        json!({
                            "phase": "scan",
                            "scanned": stats.scanned_files,
                            "scanned_files": stats.scanned_files,
                            "scanned_folders": stats.scanned_folders,
                            "scanned_bytes": stats.scanned_bytes,
                            "found": items.len() + pending_folders.len(),
                            "current_dir": cur_dir,
                            "files_per_sec": fps,
                            "pct": 0,
                        }),
                    );
                }
            }
        }
    }

    // Resolve atomic folder sizes: check mtime+TTL cache first, then compute misses in parallel!
    if !cancelled && !pending_folders.is_empty() {
        let mut to_compute: Vec<usize> = Vec::new();
        let mut resolved_dirs: Vec<Option<DirStats>> = vec![None; pending_folders.len()];

        for (idx, pf) in pending_folders.iter().enumerate() {
            let dkey = cache_key_norm(&pf.path);
            if !prefs.force_rescan {
                if let Some(cd) = dir_cache_disk.get(&dkey) {
                    if cd.dir_mtime == pf.dir_mtime
                        && now_secs.saturating_sub(cd.cached_at) <= DIR_CACHE_TTL_SECS
                    {
                        stats.cache_hits_dirs += 1;
                        resolved_dirs[idx] = Some(DirStats {
                            size_bytes: cd.size_bytes,
                            file_count: cd.file_count,
                            newest_mtime: cd.newest_mtime,
                            oldest_mtime: cd.oldest_mtime,
                            top_children: cd.top_children.clone(),
                            largest_files: Vec::new(),
                            sampled_savings: cd.sampled_savings,
                        });
                        continue;
                    }
                }
            }
            to_compute.push(idx);
        }

        if !to_compute.is_empty() {
            emit(
                "scan_progress",
                json!({
                    "phase": "folders",
                    "scanned": stats.scanned_files,
                    "scanned_files": stats.scanned_files,
                    "scanned_folders": stats.scanned_folders,
                    "scanned_bytes": stats.scanned_bytes,
                    "found": items.len() + pending_folders.len(),
                    "current_dir": "",
                    "files_per_sec": stats.scanned_files as f64 / t_start.elapsed().as_secs_f64().max(0.01),
                    "pct": 70,
                }),
            );
            let n_workers = PARALLEL_WORKERS.min(to_compute.len()).max(1);
            let chunk_size = (to_compute.len() + n_workers - 1) / n_workers;
            let mut results: Vec<(usize, DirStats, ScanStats)> = Vec::with_capacity(to_compute.len());
            std::thread::scope(|s| {
                let mut handles = Vec::new();
                for chunk in to_compute.chunks(chunk_size) {
                    let pf_ref = &pending_folders;
                    handles.push(s.spawn(move || {
                        let mut local = Vec::with_capacity(chunk.len());
                        for &idx in chunk {
                            if is_cancelled() {
                                break;
                            }
                            let mut lst = ScanStats::default();
                            let mut ds = compute_dir_stats(&pf_ref[idx].path, now_secs, &mut lst, &is_cancelled);
                            if pf_ref[idx].category == "game_folder" && !ds.largest_files.is_empty() {
                                ds.sampled_savings = Some(estimate_game_folder_savings(&ds.largest_files));
                            }
                            local.push((idx, ds, lst));
                        }
                        local
                    }));
                }
                for h in handles {
                    if let Ok(part) = h.join() {
                        results.extend(part);
                    }
                }
            });

            if is_cancelled() {
                cancelled = true;
            } else {
                for (idx, ds, lst) in results {
                    stats.skipped_reparse += lst.skipped_reparse;
                    stats.skipped_access_denied += lst.skipped_access_denied;
                    stats.skipped_cloud_placeholders += lst.skipped_cloud_placeholders;
                    let dkey = cache_key_norm(&pending_folders[idx].path);
                    dir_cache_disk.insert(
                        dkey,
                        CachedDirEntry {
                            dir_mtime: pending_folders[idx].dir_mtime,
                            size_bytes: ds.size_bytes,
                            file_count: ds.file_count,
                            newest_mtime: ds.newest_mtime,
                            oldest_mtime: ds.oldest_mtime,
                            top_children: ds.top_children.clone(),
                            sampled_savings: ds.sampled_savings,
                            cached_at: now_secs,
                        },
                    );
                    resolved_dirs[idx] = Some(ds);
                }
            }
        }

        if !cancelled {
            for (pf, ds_opt) in pending_folders.into_iter().zip(resolved_dirs.into_iter()) {
                let Some(ds) = ds_opt else { continue };
                stats.scanned_files += ds.file_count;
                stats.scanned_bytes = stats.scanned_bytes.saturating_add(ds.size_bytes);
                let age_days = now_secs.saturating_sub(ds.newest_mtime) / 86400;
                let age_ok = !pf.requires_age || ds.newest_mtime <= cutoff_secs;
                let size_ok = ds.size_bytes > 0 && ds.size_bytes >= min_bytes;
                if size_ok && age_ok {
                    let (savings_pct, savings_measured) = if pf.category == "game_folder" {
                        ds.sampled_savings.unwrap_or((pf.savings_pct, false))
                    } else {
                        (pf.savings_pct, true)
                    };
                    let est_saved = ((ds.size_bytes as f64) * (savings_pct / 100.0)).round() as u64;
                    let mut safety_tier = pf.safety_tier;
                    let mut reason = folder_safety_reason(pf.category, &pf.dname_lower, ds.file_count, age_days);
                    let has_manifest = if pf.category == "dev_cache" {
                        has_rebuild_manifest(&pf.path, &pf.dname_lower)
                    } else {
                        false
                    };
                    // Manifest verification for .venv/venv and node_modules
                    if pf.category == "dev_cache"
                        && matches!(pf.dname_lower.as_str(), ".venv" | "venv" | "node_modules")
                        && !has_manifest
                    {
                        safety_tier = "review";
                        reason.push_str(
                            " — WARNING: no rebuild manifest found in parent folder; verify before deleting",
                        );
                    }
                    // Recency tier downgrades
                    if matches!(pf.category, "dev_cache" | "temp_cache") && age_days < 1 {
                        safety_tier = "review";
                        reason.push_str("; recently modified (<24h) — review before deleting");
                    } else if pf.category == "dev_cache"
                        && matches!(pf.dname_lower.as_str(), ".venv" | "venv" | "dist" | "build")
                        && age_days < 7
                    {
                        safety_tier = "review";
                        reason.push_str("; recently modified (<7d) — review before deleting");
                    } else if pf.category == "dev_cache"
                        && matches!(pf.dname_lower.as_str(), "dist" | "build")
                        && age_days < 30
                    {
                        safety_tier = "review";
                        reason.push_str("; build/dist modified <30d ago — verify not an active release bundle");
                    }
                    let inside_source_repo = pf
                        .path
                        .parent()
                        .and_then(detect_game_or_app_dir)
                        == Some(GameAppKind::SourceProject);
                    let extras = CandidateSignalExtras {
                        savings_measured,
                        has_parent_manifest: has_manifest,
                        inside_source_repo,
                        location_check_path: Some(pf.appdata_check_path),
                        ..Default::default()
                    };
                    items.push(build_candidate_json(
                        &pf.path,
                        &pf.name,
                        pf.category,
                        pf.source_kind,
                        pf.action_type,
                        safety_tier,
                        reason,
                        true,
                        ds.size_bytes,
                        est_saved,
                        savings_pct,
                        ds.file_count,
                        ds.newest_mtime,
                        ds.oldest_mtime,
                        age_days,
                        ds.top_children,
                        Vec::new(),
                        None,
                        &extras,
                    ));
                }
            }
        }
    }

    // Duplicate detection pass: exact size -> cached/parallel 64 KiB head+mid+tail SHA-256 -> full SHA-256
    // Optimization: files <= 3 * SAMPLE_BYTES (192 KiB) are already fully hashed by partial_file_hash!
    if !cancelled && prefs.include_duplicates {
        emit(
            "scan_progress",
            json!({
                "phase": "duplicates",
                "scanned": stats.scanned_files,
                "scanned_files": stats.scanned_files,
                "scanned_folders": stats.scanned_folders,
                "scanned_bytes": stats.scanned_bytes,
                "found": items.len(),
                "current_dir": "",
                "files_per_sec": stats.scanned_files as f64 / t_start.elapsed().as_secs_f64().max(0.01),
                "pct": 85,
            }),
        );

        let mut dup_override_paths: HashSet<String> = HashSet::new();
        let mut dup_items: Vec<Value> = Vec::new();
        let mut partial_results: HashMap<String, [u8; 32]> = HashMap::new();
        let mut to_partial: Vec<DupCandidate> = Vec::new();

        for (_sz, group) in &size_groups {
            if group.len() < 2 {
                continue;
            }
            for cand in group {
                let ckey = cache_key_norm(&cand.path);
                if !prefs.force_rescan {
                    if let Some(ce) = file_cache_disk.get(&ckey) {
                        if ce.size == cand.size
                            && ce.mtime == cand.mtime
                            && now_secs.saturating_sub(ce.cached_at) <= FILE_CACHE_TTL_SECS
                        {
                            if let Some(ph) = ce.partial_hash {
                                stats.cache_hits_hashes += 1;
                                partial_results.insert(ckey, ph);
                                continue;
                            }
                        }
                    }
                }
                to_partial.push(cand.clone());
            }
        }

        if !to_partial.is_empty() && !is_cancelled() {
            let n_workers = PARALLEL_WORKERS.min(to_partial.len()).max(1);
            let chunk_size = (to_partial.len() + n_workers - 1) / n_workers;
            let mut computed: Vec<(String, DupCandidate, [u8; 32])> = Vec::new();
            std::thread::scope(|s| {
                let mut handles = Vec::new();
                for chunk in to_partial.chunks(chunk_size) {
                    handles.push(s.spawn(move || {
                        let mut local = Vec::new();
                        for cand in chunk {
                            if is_cancelled() {
                                break;
                            }
                            if is_file_locked(&cand.path) {
                                continue;
                            }
                            if let Some(ph) = partial_file_hash(&cand.path, cand.size) {
                                local.push((cache_key_norm(&cand.path), cand.clone(), ph));
                            }
                        }
                        local
                    }));
                }
                for h in handles {
                    if let Ok(part) = h.join() {
                        computed.extend(part);
                    }
                }
            });
            for (ckey, cand, ph) in computed {
                let entry = file_cache_disk.entry(ckey.clone()).or_insert(CachedFileEntry {
                    size: cand.size,
                    mtime: cand.mtime,
                    savings: None,
                    partial_hash: None,
                    full_hash: None,
                    cached_at: now_secs,
                });
                if entry.size != cand.size || entry.mtime != cand.mtime {
                    entry.size = cand.size;
                    entry.mtime = cand.mtime;
                    entry.savings = None;
                    entry.full_hash = None;
                }
                entry.partial_hash = Some(ph);
                if cand.size <= (SAMPLE_BYTES * 3) as u64 {
                    entry.full_hash = Some(ph);
                }
                entry.cached_at = now_secs;
                partial_results.insert(ckey, ph);
            }
        }

        if is_cancelled() {
            cancelled = true;
        } else {
            let mut partial_buckets: HashMap<(u64, [u8; 32]), Vec<DupCandidate>> = HashMap::new();
            for (sz, group) in size_groups {
                if group.len() < 2 {
                    continue;
                }
                for cand in group {
                    let ckey = cache_key_norm(&cand.path);
                    if let Some(&ph) = partial_results.get(&ckey) {
                        partial_buckets.entry((sz, ph)).or_default().push(cand);
                    }
                }
            }

            let mut full_results: HashMap<String, [u8; 32]> = HashMap::new();
            let mut to_full: Vec<DupCandidate> = Vec::new();
            for ((sz, ph), pgroup) in &partial_buckets {
                if pgroup.len() < 2 {
                    continue;
                }
                for cand in pgroup {
                    let ckey = cache_key_norm(&cand.path);
                    // Files <= 192 KiB are already completely hashed by partial_file_hash!
                    if *sz <= (SAMPLE_BYTES * 3) as u64 {
                        full_results.insert(ckey, *ph);
                        continue;
                    }
                    if !prefs.force_rescan {
                        if let Some(ce) = file_cache_disk.get(&ckey) {
                            if ce.size == cand.size
                                && ce.mtime == cand.mtime
                                && now_secs.saturating_sub(ce.cached_at) <= FILE_CACHE_TTL_SECS
                            {
                                if let Some(fh) = ce.full_hash {
                                    stats.cache_hits_hashes += 1;
                                    full_results.insert(ckey, fh);
                                    continue;
                                }
                            }
                        }
                    }
                    to_full.push(cand.clone());
                }
            }

            if !to_full.is_empty() && !is_cancelled() {
                let n_workers = PARALLEL_WORKERS.min(to_full.len()).max(1);
                let chunk_size = (to_full.len() + n_workers - 1) / n_workers;
                let mut computed: Vec<(String, DupCandidate, [u8; 32])> = Vec::new();
                std::thread::scope(|s| {
                    let mut handles = Vec::new();
                    for chunk in to_full.chunks(chunk_size) {
                        handles.push(s.spawn(move || {
                            let mut local = Vec::new();
                            for cand in chunk {
                                if is_cancelled() {
                                    break;
                                }
                                if let Some(fh) = full_file_hash(&cand.path, &is_cancelled) {
                                    local.push((cache_key_norm(&cand.path), cand.clone(), fh));
                                }
                            }
                            local
                        }));
                    }
                    for h in handles {
                        if let Ok(part) = h.join() {
                            computed.extend(part);
                        }
                    }
                });
                for (ckey, cand, fh) in computed {
                    let entry = file_cache_disk.entry(ckey.clone()).or_insert(CachedFileEntry {
                        size: cand.size,
                        mtime: cand.mtime,
                        savings: None,
                        partial_hash: None,
                        full_hash: None,
                        cached_at: now_secs,
                    });
                    entry.full_hash = Some(fh);
                    entry.cached_at = now_secs;
                    full_results.insert(ckey, fh);
                }
            }

            if is_cancelled() {
                cancelled = true;
            } else {
                for ((_sz, _ph), pgroup) in partial_buckets {
                    if pgroup.len() < 2 {
                        continue;
                    }
                    let mut full_map: HashMap<[u8; 32], Vec<DupCandidate>> = HashMap::new();
                    for cand in pgroup {
                        let ckey = cache_key_norm(&cand.path);
                        if let Some(&fh) = full_results.get(&ckey) {
                            full_map.entry(fh).or_default().push(cand);
                        }
                    }
                    for (_fh, mut fgroup) in full_map {
                        if fgroup.len() < 2 {
                            continue;
                        }
                        // Smarter kept_path priority:
                        // 0: source_project or personal non-Downloads (Documents/Pictures/Videos/Desktop/Music)
                        // 1: not in Downloads or Temp
                        // 2: Downloads or Temp
                        // Tie-break: newest mtime -> shallowest path -> lexicographical path.
                        let keep_rank = |c: &DupCandidate| -> u8 {
                            if find_project_root(&c.path).is_some()
                                || is_in_personal_non_downloads(&c.check_path)
                            {
                                0
                            } else if !is_in_downloads_dir_with_check(&c.path, &c.check_path)
                                && !is_in_temp_or_crash_dumps(&c.check_path)
                            {
                                1
                            } else {
                                2
                            }
                        };
                        fgroup.sort_by(|a, b| {
                            keep_rank(a)
                                .cmp(&keep_rank(b))
                                .then_with(|| b.mtime.cmp(&a.mtime))
                                .then_with(|| a.path.components().count().cmp(&b.path.components().count()))
                                .then_with(|| a.path.cmp(&b.path))
                        });
                        let all_paths: Vec<String> = fgroup
                            .iter()
                            .map(|c| c.path.to_string_lossy().to_string())
                            .collect();
                        let kept_cand = fgroup[0].clone();
                        let kept_path = all_paths[0].clone();
                        let kept_proj = find_project_root(&kept_cand.path);
                        for dup in fgroup.into_iter().skip(1) {
                            let p_str = dup.path.to_string_lossy().to_string();
                            dup_override_paths.insert(p_str);
                            let age_days = now_secs.saturating_sub(dup.mtime) / 86400;
                            let dup_proj = find_project_root(&dup.path);
                            let dup_cross_project = match (&kept_proj, &dup_proj) {
                                (Some(kp), Some(dp)) => cache_key_norm(kp) != cache_key_norm(dp),
                                (Some(_), None) | (None, Some(_)) => true,
                                (None, None) => false,
                            };
                            let dup_same_dir = kept_cand.path.parent() == dup.path.parent();
                            let safety_reason = if dup_cross_project {
                                format!(
                                    "Exact SHA-256 copy in another project ({}) — verify references before deleting",
                                    kept_path
                                )
                            } else {
                                format!("Exact SHA-256 copy of {}", kept_path)
                            };
                            let extras = CandidateSignalExtras {
                                dup_cross_project,
                                dup_same_dir,
                                inside_source_repo: dup_proj.is_some(),
                                location_check_path: Some(dup.check_path.clone()),
                                ..Default::default()
                            };
                            dup_items.push(build_candidate_json(
                                &dup.path,
                                &dup.name,
                                "duplicate",
                                "duplicate",
                                "delete_safe",
                                "review",
                                safety_reason,
                                false,
                                dup.size,
                                dup.size,
                                100.0,
                                1,
                                dup.mtime,
                                dup.atime,
                                age_days,
                                Vec::new(),
                                all_paths.clone(),
                                Some(kept_path.clone()),
                                &extras,
                            ));
                        }
                    }
                }
            }
        }

        if !dup_override_paths.is_empty() {
            items.retain(|it| {
                it["path"]
                    .as_str()
                    .map(|p| !dup_override_paths.contains(p))
                    .unwrap_or(true)
            });
            items.extend(dup_items);
        }
    }

    if prefs.high_trust_only {
        items.retain(|it| {
            it["safety_tier"].as_str() == Some("safe")
                && it["confidence"].as_u64().unwrap_or(0) >= 80
        });
    }

    items.sort_by(|a, b| {
        b["est_saved_bytes"]
            .as_u64()
            .unwrap_or(0)
            .cmp(&a["est_saved_bytes"].as_u64().unwrap_or(0))
    });
    items.truncate(500);

    let mut payload = build_scan_done_payload(cancelled, items, &stats);
    if let Some(obj) = payload.as_object_mut() {
        obj.insert("from_cache".to_string(), json!(false));
        obj.insert("cache_age_secs".to_string(), json!(0));
        obj.insert("cache_ttl_secs".to_string(), json!(SNAPSHOT_TTL_SECS));
        obj.insert("scan_ms".to_string(), json!(t_start.elapsed().as_millis() as u64));
    }

    // Persist updated cache atomically when scan completed cleanly.
    if !cancelled {
        if let Ok(mut cache) = scan_cache_store().lock() {
            cache.dirs = dir_cache_disk;
            cache.files = file_cache_disk;
            cache.snapshots.insert(
                snap_key,
                CachedSnapshot {
                    cached_at: now_secs,
                    seq: SNAPSHOT_INSERT_SEQ.fetch_add(1, Ordering::Relaxed),
                    payload: payload.clone(),
                },
            );
            save_scan_cache_to_path(&mut cache, &default_scan_cache_path(), now_secs);
        }
    }

    emit("scan_done", payload.clone());
    payload
}

#[allow(dead_code, clippy::too_many_arguments)]
pub fn run_cold_scan_sync(
    emit: &EventEmitter,
    roots: Vec<String>,
    min_age_days: u64,
    min_size_mb: f64,
    include_archives: bool,
    scan_folders: bool,
    include_media: bool,
    image_mode: String,
    video_mode: String,
) -> Value {
    let prefs = ScanPrefs {
        include_archives,
        include_folders: scan_folders,
        include_media,
        min_age_days,
        min_bytes: (min_size_mb.max(0.0) * 1024.0 * 1024.0) as u64,
        image_mode,
        video_mode,
        ..ScanPrefs::default()
    };
    run_cold_scan_sync_with_prefs(emit, roots, &prefs, scan_cancel_flag())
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
    let mut prefs = ScanPrefs::default();
    if let Some(obj) = args.get(1).and_then(|v| v.as_object()) {
        apply_prefs_obj(&mut prefs, obj);
    } else {
        if let Some(v) = args.get(1).and_then(|v| v.as_u64()) {
            prefs.min_age_days = v;
        }
        if let Some(v) = args.get(2).and_then(|v| v.as_f64()) {
            prefs.min_bytes = (v.max(0.0) * 1024.0 * 1024.0) as u64;
        }
        if let Some(v) = args.get(3).and_then(|v| v.as_bool()) {
            prefs.include_archives = v;
        }
        if let Some(v) = args.get(4).and_then(|v| v.as_bool()) {
            prefs.include_folders = v;
        }
        if let Some(v) = args.get(5).and_then(|v| v.as_bool()) {
            prefs.include_media = v;
        }
        if let Some(obj) = args.get(6).and_then(|v| v.as_object()) {
            apply_prefs_obj(&mut prefs, obj);
        } else if let Some(v) = args.get(6).and_then(|v| v.as_str()) {
            prefs.image_mode = v.to_string();
        }
        if let Some(v) = args.get(7).and_then(|v| v.as_str()) {
            prefs.video_mode = v.to_string();
        }
        if let Some(obj) = args.get(8).and_then(|v| v.as_object()) {
            apply_prefs_obj(&mut prefs, obj);
        }
    }

    scan_cancel_flag().store(false, Ordering::SeqCst);

    std::thread::spawn(move || {
        let _ = run_cold_scan_sync_with_prefs(&emit, roots, &prefs, scan_cancel_flag());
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

/// Removes a single file, clearing read-only attribute on permission error once.
/// Returns `Ok(bytes_freed)` on success or `Err(err)` if still locked/inaccessible.
fn fast_remove_file(path: &Path, known_size: u64) -> std::io::Result<u64> {
    match fs::remove_file(path) {
        Ok(()) => Ok(known_size),
        Err(e) if e.kind() == std::io::ErrorKind::PermissionDenied => {
            if let Ok(meta) = fs::metadata(path) {
                let mut perms = meta.permissions();
                if perms.readonly() {
                    perms.set_readonly(false);
                    let _ = fs::set_permissions(path, perms);
                }
            }
            fs::remove_file(path).map(|()| known_size)
        }
        Err(e) => Err(e),
    }
}

/// Single-pass, multi-threaded, locked-file-resilient recursive delete for cache folders.
/// Never calls `dir_size_bytes` beforehand and never follows NTFS reparse points/symlinks.
/// Returns `(freed_bytes, deleted_files, skipped_locked_files, root_removed)`.
fn fast_remove_dir_all(root: &Path) -> (u64, u64, u64, bool) {
    let mut files: Vec<(PathBuf, u64)> = Vec::new();
    let mut dirs: Vec<(usize, PathBuf)> = Vec::new();
    let mut reparse_dirs: Vec<PathBuf> = Vec::new();

    let mut it = WalkDir::new(root).follow_links(false).into_iter();
    while let Some(res) = it.next() {
        let entry = match res {
            Ok(e) => e,
            Err(_) => continue,
        };
        let p = entry.path();
        let depth = entry.depth();
        if depth == 0 {
            continue;
        }
        let meta = match entry.metadata().or_else(|_| fs::symlink_metadata(p)) {
            Ok(m) => m,
            Err(_) => continue,
        };
        let is_dir = entry.file_type().is_dir();
        if is_reparse_point(&meta) {
            if is_dir {
                // Remove junction/symlink itself without recursing into its target!
                it.skip_current_dir();
                reparse_dirs.push(p.to_path_buf());
            } else {
                files.push((p.to_path_buf(), 0));
            }
            continue;
        }
        if is_dir {
            dirs.push((depth, p.to_path_buf()));
        } else {
            files.push((p.to_path_buf(), meta.len()));
        }
    }

    // Parallel file deletion across up to 8 threads (huge win on NTFS for node_modules/Temp/caches).
    let mut freed_bytes: u64 = 0;
    let mut deleted_files: u64 = 0;
    let mut skipped_files: u64 = 0;
    if !files.is_empty() {
        let n_workers = 8usize.min(files.len()).max(1);
        let chunk_sz = (files.len() + n_workers - 1) / n_workers;
        let mut results: Vec<(u64, u64, u64)> = Vec::with_capacity(n_workers);
        std::thread::scope(|s| {
            let mut handles = Vec::new();
            for chunk in files.chunks(chunk_sz) {
                handles.push(s.spawn(move || {
                    let mut fb = 0u64;
                    let mut df = 0u64;
                    let mut sf = 0u64;
                    for (fp, fsz) in chunk {
                        match fast_remove_file(fp, *fsz) {
                            Ok(n) => {
                                fb = fb.saturating_add(n);
                                df += 1;
                            }
                            Err(_) => {
                                sf += 1;
                            }
                        }
                    }
                    (fb, df, sf)
                }));
            }
            for h in handles {
                if let Ok(r) = h.join() {
                    results.push(r);
                }
            }
        });
        for (fb, df, sf) in results {
            freed_bytes = freed_bytes.saturating_add(fb);
            deleted_files += df;
            skipped_files += sf;
        }
    }

    for rp in reparse_dirs {
        let _ = fs::remove_dir(&rp);
    }

    // Remove subdirectories bottom-up (deepest first); locked/non-empty dirs stay harmlessly.
    dirs.sort_by(|a, b| b.0.cmp(&a.0));
    for (_, d) in dirs {
        let _ = fs::remove_dir(&d);
    }
    let root_removed = fs::remove_dir(root).is_ok() || !root.exists();
    (freed_bytes, deleted_files, skipped_files, root_removed)
}

/// Safely deletes optimizer items (Recycle Bin by default, fast parallel single-pass
/// delete when `permanent == true`). Locked/in-use files inside cache folders are
/// skipped cleanly instead of aborting the whole folder deletion.
pub fn delete_optimizer_items(args: Vec<Value>) -> Value {
    let paths: Vec<String> = match args.first() {
        Some(Value::Array(arr)) => arr
            .iter()
            .filter_map(|v| {
                v.as_str()
                    .map(|s| s.to_string())
                    .or_else(|| v["path"].as_str().map(|s| s.to_string()))
            })
            .collect(),
        Some(Value::String(s)) => vec![s.clone()],
        _ => Vec::new(),
    };
    let permanent = args.get(1).and_then(|v| v.as_bool()).unwrap_or(false);

    struct ValidTarget {
        raw: String,
        canon: PathBuf,
    }
    let mut valid_targets: Vec<ValidTarget> = Vec::new();
    let mut failed: Vec<Value> = Vec::new();

    for raw in paths {
        let trimmed = raw.trim();
        if trimmed.is_empty() {
            failed.push(json!({ "path": raw, "error": "Empty path" }));
            continue;
        }
        let raw_path = Path::new(trimmed);
        if is_drive_root(raw_path) {
            failed.push(json!({ "path": raw, "error": "Refusing to delete drive root" }));
            continue;
        }
        if !raw_path.exists() {
            failed.push(json!({ "path": raw, "error": "Path does not exist" }));
            continue;
        }
        let canon = match fs::canonicalize(raw_path) {
            Ok(c) => strip_verbatim_prefix(&c),
            Err(e) => {
                failed.push(json!({ "path": raw, "error": format!("Cannot resolve path: {}", e) }));
                continue;
            }
        };
        if is_drive_root(&canon) {
            failed.push(json!({ "path": raw, "error": "Refusing to delete drive root" }));
            continue;
        }
        if let Some(reason) = is_hard_excluded_path(&canon) {
            failed.push(json!({ "path": raw, "error": format!("Protected path: {}", reason) }));
            continue;
        }
        if is_prism_vault_path(&canon) {
            failed.push(json!({ "path": raw, "error": "Protected path: PRISM vault directory" }));
            continue;
        }
        valid_targets.push(ValidTarget { raw, canon });
    }

    struct DelOutcome {
        raw: String,
        canon: PathBuf,
        ok: bool,
        partial: bool,
        freed: u64,
        skipped_locked: u64,
        err: &'static str,
    }

    let mut outcomes: Vec<DelOutcome> = Vec::with_capacity(valid_targets.len());
    if !valid_targets.is_empty() {
        let n_workers = if permanent {
            PARALLEL_WORKERS.min(valid_targets.len()).max(1)
        } else {
            1 // SHFileOperationW Recycle Bin runs sequentially for shell safety
        };
        let chunk_sz = (valid_targets.len() + n_workers - 1) / n_workers;
        std::thread::scope(|s| {
            let mut handles = Vec::new();
            for chunk in valid_targets.chunks(chunk_sz) {
                handles.push(s.spawn(move || {
                    let mut local = Vec::with_capacity(chunk.len());
                    for t in chunk {
                        if permanent {
                            if t.canon.is_dir() {
                                let (fb, _del_n, skip_n, root_gone) = fast_remove_dir_all(&t.canon);
                                if root_gone {
                                    local.push(DelOutcome {
                                        raw: t.raw.clone(),
                                        canon: t.canon.clone(),
                                        ok: true,
                                        partial: false,
                                        freed: fb,
                                        skipped_locked: skip_n,
                                        err: "",
                                    });
                                } else if fb > 0 {
                                    local.push(DelOutcome {
                                        raw: t.raw.clone(),
                                        canon: t.canon.clone(),
                                        ok: false,
                                        partial: true,
                                        freed: fb,
                                        skipped_locked: skip_n,
                                        err: "Partially deleted (some files are in use)",
                                    });
                                } else {
                                    local.push(DelOutcome {
                                        raw: t.raw.clone(),
                                        canon: t.canon.clone(),
                                        ok: false,
                                        partial: false,
                                        freed: 0,
                                        skipped_locked: skip_n,
                                        err: "Permanent delete failed (files in use)",
                                    });
                                }
                            } else {
                                let fsz = fs::metadata(&t.canon).map(|m| m.len()).unwrap_or(0);
                                match fast_remove_file(&t.canon, fsz) {
                                    Ok(fb) => local.push(DelOutcome {
                                        raw: t.raw.clone(),
                                        canon: t.canon.clone(),
                                        ok: true,
                                        partial: false,
                                        freed: fb,
                                        skipped_locked: 0,
                                        err: "",
                                    }),
                                    Err(_) => local.push(DelOutcome {
                                        raw: t.raw.clone(),
                                        canon: t.canon.clone(),
                                        ok: false,
                                        partial: false,
                                        freed: 0,
                                        skipped_locked: 1,
                                        err: "Permanent delete failed (file in use)",
                                    }),
                                }
                            }
                        } else {
                            let item_bytes = dir_size_bytes(&t.canon);
                            let ok = move_to_recycle_bin(&t.canon);
                            local.push(DelOutcome {
                                raw: t.raw.clone(),
                                canon: t.canon.clone(),
                                ok,
                                partial: false,
                                freed: if ok { item_bytes } else { 0 },
                                skipped_locked: 0,
                                err: if ok { "" } else { "Move to Recycle Bin failed" },
                            });
                        }
                    }
                    local
                }));
            }
            for h in handles {
                if let Ok(part) = h.join() {
                    outcomes.extend(part);
                }
            }
        });
    }

    let mut deleted_paths: Vec<String> = Vec::new();
    let mut deleted_pathbufs: Vec<PathBuf> = Vec::new();
    let mut partial_paths: Vec<String> = Vec::new();
    let mut freed_bytes: u64 = 0;
    let mut skipped_locked_count: u64 = 0;

    for o in outcomes {
        freed_bytes = freed_bytes.saturating_add(o.freed);
        skipped_locked_count += o.skipped_locked;
        if o.ok {
            deleted_paths.push(o.raw);
            deleted_pathbufs.push(o.canon);
        } else {
            if o.partial {
                partial_paths.push(o.raw.clone());
                deleted_pathbufs.push(o.canon); // invalidate cache so rescan shows exact remaining bytes!
            }
            failed.push(json!({
                "path": o.raw,
                "error": o.err,
                "freed_bytes": o.freed,
                "skipped_locked": o.skipped_locked
            }));
        }
    }

    if !deleted_pathbufs.is_empty() {
        invalidate_and_save_paths(&deleted_pathbufs);
    }

    json!({
        "ok": failed.is_empty(),
        "deleted_count": deleted_paths.len(),
        "deleted_paths": deleted_paths,
        "partial_paths": partial_paths,
        "failed_count": failed.len(),
        "skipped_locked_count": skipped_locked_count,
        "freed_bytes": freed_bytes,
        "failed": failed,
        "permanent": permanent,
    })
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

fn run_prism_tracked_code(task_state: &Arc<Mutex<TaskState>>, prism_exe: &Path, args: &[&str]) -> Option<i32> {
    if task_state
        .lock()
        .map(|st| st.cancel_flag.load(Ordering::SeqCst))
        .unwrap_or(false)
    {
        return None;
    }
    let mut cmd = new_command_no_window(prism_exe);
    cmd.args(args);
    crate::settings_win::append_device_arg(&mut cmd);
    let mut child = cmd
        .stdout(std::process::Stdio::null())
        .stderr(std::process::Stdio::null())
        .spawn()
        .ok()?;
    if let Ok(mut st) = task_state.lock() {
        st.child_pid = Some(child.id());
    }
    let code = child.wait().ok().and_then(|s| s.code()).unwrap_or(1);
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
    Some(code)
}

fn run_prism_tracked(task_state: &Arc<Mutex<TaskState>>, prism_exe: &Path, args: &[&str]) -> Option<bool> {
    run_prism_tracked_code(task_state, prism_exe, args).map(|c| c == 0)
}

fn default_prism_threads() -> String {
    let s = crate::settings_win::get_settings();
    if let Some(t) = s.get("default_threads").and_then(|v| v.as_u64()) {
        if t > 0 {
            return t.clamp(1, 64).to_string();
        }
    }
    let logical = std::thread::available_parallelism().map(|n| n.get() as u64).unwrap_or(4);
    logical.saturating_sub(2).clamp(1, 16).to_string()
}

fn is_repackable_archive_path(path: &Path) -> bool {
    if !path.is_file() {
        return false;
    }
    let ext = path
        .extension()
        .and_then(|s| s.to_str())
        .unwrap_or("")
        .to_ascii_lowercase();
    REPACK_ARCHIVE_EXTS.contains(&ext.as_str())
}

fn repack_output_path(src_path: &Path) -> PathBuf {
    let name = src_path.file_name().and_then(|s| s.to_str()).unwrap_or("archive");
    let lower = name.to_ascii_lowercase();
    let stem = if let Some(s) = [".tar.gz", ".tar.bz2", ".tar.xz", ".tar.zst"]
        .iter()
        .find(|ext| lower.ends_with(*ext))
        .map(|ext| &name[..name.len() - ext.len()])
    {
        s
    } else if let Some(s) = [".zip", ".tar", ".gz", ".tgz", ".7z", ".rar"]
        .iter()
        .find(|ext| lower.ends_with(*ext))
        .map(|ext| &name[..name.len() - ext.len()])
    {
        s
    } else {
        name
    };
    let parent = src_path.parent().unwrap_or(Path::new("."));
    let cand = parent.join(format!("{}.prism", stem));
    if !cand.exists() {
        return cand;
    }
    let alt = parent.join(format!("{}_repacked.prism", stem));
    if !alt.exists() {
        return alt;
    }
    for i in 2..100 {
        let p = parent.join(format!("{}_repacked_{}.prism", stem, i));
        if !p.exists() {
            return p;
        }
    }
    parent.join(format!("{}_repacked.prism", stem))
}

fn extract_archive_fallback(task_state: &Arc<Mutex<TaskState>>, archive: &Path, tmp_dir: &Path) -> Option<bool> {
    if task_state
        .lock()
        .map(|st| st.cancel_flag.load(Ordering::SeqCst))
        .unwrap_or(false)
    {
        return None;
    }
    let sz_exe = crate::media_repack::find_7z_exe();
    let arch_s = archive.to_string_lossy().to_string();
    let tmp_s = tmp_dir.to_string_lossy().to_string();
    let mut cmd = if !sz_exe.is_empty() {
        let mut c = new_command_no_window(Path::new(&sz_exe));
        c.args(["x", &arch_s, &format!("-o{}", tmp_s), "-y", "-mmt=on"]);
        c
    } else {
        let mut c = new_command_no_window(Path::new("tar.exe"));
        c.args(["-xf", &arch_s, "-C", &tmp_s]);
        c
    };
    let mut child = cmd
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

enum RepackOutcome {
    Cancelled,
    Failed(String),
}

fn run_repack_archive_tracked(
    task_state: &Arc<Mutex<TaskState>>,
    exe: &Path,
    src_path: &Path,
    out_archive: &Path,
    orig_size: u64,
    lvl_str: &str,
    threads_str: &str,
) -> Result<u64, RepackOutcome> {
    let src_s = src_path.to_string_lossy().to_string();
    let out_s = out_archive.to_string_lossy().to_string();
    let code = run_prism_tracked_code(
        task_state,
        exe,
        &["r", &src_s, &out_s, "--level", lvl_str, "--threads", threads_str, "-y"],
    );
    let comp_ok = match code {
        None => {
            let _ = fs::remove_file(out_archive);
            return Err(RepackOutcome::Cancelled);
        }
        Some(0) => true,
        Some(4) => {
            let _ = fs::remove_file(out_archive);
            return Err(RepackOutcome::Failed("Archive is password-protected".to_string()));
        }
        Some(3) => {
            static REPACK_SEQ: std::sync::atomic::AtomicU64 = std::sync::atomic::AtomicU64::new(0);
            let seq = REPACK_SEQ.fetch_add(1, Ordering::Relaxed);
            let tmp_dir = std::env::temp_dir().join(format!("prism_repack_{}_{}", std::process::id(), seq));
            let _ = fs::remove_dir_all(&tmp_dir);
            let _ = fs::create_dir_all(&tmp_dir);
            let ext_res = extract_archive_fallback(task_state, src_path, &tmp_dir);
            let ext_ok = match ext_res {
                None => {
                    let _ = fs::remove_dir_all(&tmp_dir);
                    let _ = fs::remove_file(out_archive);
                    return Err(RepackOutcome::Cancelled);
                }
                Some(b) => b,
            };
            if !ext_ok {
                let _ = fs::remove_dir_all(&tmp_dir);
                let _ = fs::remove_file(out_archive);
                return Err(RepackOutcome::Failed("Archive extraction failed".to_string()));
            }
            let tmp_s = tmp_dir.to_string_lossy().to_string();
            let c_res = run_prism_tracked(
                task_state,
                exe,
                &["c", &tmp_s, &out_s, "--level", lvl_str, "--threads", threads_str, "-y"],
            );
            let _ = fs::remove_dir_all(&tmp_dir);
            match c_res {
                None => {
                    let _ = fs::remove_file(out_archive);
                    return Err(RepackOutcome::Cancelled);
                }
                Some(b) => b,
            }
        }
        Some(_) => false,
    };

    if !comp_ok {
        let _ = fs::remove_file(out_archive);
        return Err(RepackOutcome::Failed("Repack failed".to_string()));
    }
    let out_size = fs::metadata(out_archive).map(|m| m.len()).unwrap_or(u64::MAX);
    if orig_size > 0 && out_size >= orig_size {
        let _ = fs::remove_file(out_archive);
        return Err(RepackOutcome::Failed(format!(
            "Repacked archive ({} B) was not smaller than original ({} B)",
            out_size, orig_size
        )));
    }
    match run_prism_tracked(task_state, exe, &["t", &out_s, "--sha256", "--threads", threads_str]) {
        None => {
            let _ = fs::remove_file(out_archive);
            Err(RepackOutcome::Cancelled)
        }
        Some(true) => Ok(out_size),
        Some(false) => {
            let _ = fs::remove_file(out_archive);
            Err(RepackOutcome::Failed("SHA-256 verification failed".to_string()))
        }
    }
}

#[allow(clippy::too_many_arguments)]
fn execute_recommended_actions_inner(
    task_state: &Arc<Mutex<TaskState>>,
    emit: &EventEmitter,
    items: &[Value],
    level: u64,
    recycle_originals: bool,
    permanent_delete: bool,
    prism_exe: Option<&Path>,
) -> Value {
    let t_all = Instant::now();
    let total = items.len();
    let lvl_str = level.to_string();
    let mut done_paths: Vec<String> = Vec::new();
    let mut failed: Vec<Value> = Vec::new();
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
            return json!({
                "ok": false,
                "task": "execute_recommended_actions",
                "cancelled": true,
                "completed": done_paths.len(),
                "done_paths": done_paths,
                "failed_count": failed.len(),
                "failed": failed,
                "saved_bytes": saved_bytes,
                "error": "Cancelled",
                "elapsed": t_all.elapsed().as_secs_f64()
            });
        }

        let path_str = item
            .as_str()
            .or_else(|| item["path"].as_str())
            .unwrap_or("");
        if path_str.trim().is_empty() {
            failed.push(json!({ "path": path_str, "error": "Empty path" }));
            continue;
        }
        let action_type = item["action_type"]
            .as_str()
            .or_else(|| item["recommended_action"].as_str())
            .unwrap_or("archive_prism");

        let raw_src = Path::new(path_str);
        if is_drive_root(raw_src) {
            failed.push(json!({ "path": path_str, "error": "Protected path: drive root" }));
            continue;
        }
        if !raw_src.exists() {
            failed.push(json!({ "path": path_str, "error": "Path does not exist" }));
            continue;
        }
        let canon = match fs::canonicalize(raw_src) {
            Ok(c) => strip_verbatim_prefix(&c),
            Err(e) => {
                failed.push(json!({ "path": path_str, "error": format!("Cannot resolve path: {}", e) }));
                continue;
            }
        };
        if is_drive_root(&canon) {
            failed.push(json!({ "path": path_str, "error": "Protected path: drive root" }));
            continue;
        }
        if let Some(reason) = is_hard_excluded_path(&canon) {
            failed.push(json!({ "path": path_str, "error": format!("Protected path: {}", reason) }));
            continue;
        }
        if is_prism_vault_path(&canon) {
            failed.push(json!({ "path": path_str, "error": "Protected path: PRISM vault directory" }));
            continue;
        }
        let src_path = canon.as_path();

        let orig_size = dir_size_bytes(src_path);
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

        match action_type {
            "delete_safe" => {
                // STRICT SEPARATION: execute_recommended_actions NEVER deletes or recycles items.
                failed.push(json!({
                    "path": path_str,
                    "error": "Skipped: deletion requires explicit Delete Marked action"
                }));
            }
            "media_native" | "media_lossless" => {
                // UI (`runOptimizeActions`) splits media_native/media_lossless items to `reencode_optimizer_items`;
                // keep this defensive guard if a caller invokes `execute_recommended_actions` directly.
                failed.push(json!({
                    "path": path_str,
                    "error": "Media optimization requires Re-encode Media action"
                }));
            }
            "repack_prism" => {
                let Some(exe) = prism_exe else {
                    failed.push(json!({ "path": path_str, "error": "prism.exe not found" }));
                    continue;
                };
                let threads_str = default_prism_threads();
                let out_archive = repack_output_path(src_path);
                match run_repack_archive_tracked(task_state, exe, src_path, &out_archive, orig_size, &lvl_str, &threads_str) {
                    Ok(out_size) => {
                        if dispose_original(src_path, recycle_originals, permanent_delete) {
                            done_paths.push(path_str.to_string());
                            saved_bytes = saved_bytes.saturating_add(orig_size.saturating_sub(out_size));
                        } else {
                            failed.push(json!({ "path": path_str, "error": "Failed to recycle original after archive verification" }));
                        }
                    }
                    Err(RepackOutcome::Cancelled) => {
                        return json!({
                            "ok": false,
                            "task": "execute_recommended_actions",
                            "cancelled": true,
                            "completed": done_paths.len(),
                            "done_paths": done_paths,
                            "failed_count": failed.len(),
                            "failed": failed,
                            "saved_bytes": saved_bytes,
                            "error": "Cancelled",
                            "elapsed": t_all.elapsed().as_secs_f64()
                        });
                    }
                    Err(RepackOutcome::Failed(err_msg)) => {
                        failed.push(json!({ "path": path_str, "error": err_msg }));
                    }
                }
            }
            _ => {
                let Some(exe) = prism_exe else {
                    failed.push(json!({ "path": path_str, "error": "prism.exe not found" }));
                    continue;
                };
                let threads_str = default_prism_threads();
                if is_repackable_archive_path(src_path) {
                    let out_archive = repack_output_path(src_path);
                    match run_repack_archive_tracked(task_state, exe, src_path, &out_archive, orig_size, &lvl_str, &threads_str) {
                        Ok(out_size) => {
                            if dispose_original(src_path, recycle_originals, permanent_delete) {
                                done_paths.push(path_str.to_string());
                                saved_bytes = saved_bytes.saturating_add(orig_size.saturating_sub(out_size));
                            } else {
                                failed.push(json!({ "path": path_str, "error": "Failed to recycle original after archive verification" }));
                            }
                        }
                        Err(RepackOutcome::Cancelled) => {
                            return json!({
                                "ok": false,
                                "task": "execute_recommended_actions",
                                "cancelled": true,
                                "completed": done_paths.len(),
                                "done_paths": done_paths,
                                "failed_count": failed.len(),
                                "failed": failed,
                                "saved_bytes": saved_bytes,
                                "error": "Cancelled",
                                "elapsed": t_all.elapsed().as_secs_f64()
                            });
                        }
                        Err(RepackOutcome::Failed(err_msg)) => {
                            failed.push(json!({ "path": path_str, "error": err_msg }));
                        }
                    }
                    continue;
                }
                let out_archive = format!("{}.prism", path_str);
                let comp_res = run_prism_tracked(task_state, exe, &["c", path_str, &out_archive, "--level", &lvl_str, "--threads", &threads_str, "-y"]);
                let Some(comp_ok) = comp_res else {
                    let _ = fs::remove_file(&out_archive);
                    return json!({
                        "ok": false,
                        "task": "execute_recommended_actions",
                        "cancelled": true,
                        "completed": done_paths.len(),
                        "done_paths": done_paths,
                        "failed_count": failed.len(),
                        "failed": failed,
                        "saved_bytes": saved_bytes,
                        "error": "Cancelled",
                        "elapsed": t_all.elapsed().as_secs_f64()
                    });
                };

                let out_size = fs::metadata(&out_archive).map(|m| m.len()).unwrap_or(u64::MAX);
                let smaller = orig_size == 0 || out_size < orig_size;
                let verified = if comp_ok && smaller {
                    match run_prism_tracked(task_state, exe, &["t", &out_archive, "--sha256", "--threads", &threads_str]) {
                        Some(v) => v,
                        None => {
                            let _ = fs::remove_file(&out_archive);
                            return json!({
                                "ok": false,
                                "task": "execute_recommended_actions",
                                "cancelled": true,
                                "completed": done_paths.len(),
                                "done_paths": done_paths,
                                "failed_count": failed.len(),
                                "failed": failed,
                                "saved_bytes": saved_bytes,
                                "error": "Cancelled",
                                "elapsed": t_all.elapsed().as_secs_f64()
                            });
                        }
                    }
                } else {
                    false
                };

                if verified {
                    if dispose_original(src_path, recycle_originals, permanent_delete) {
                        done_paths.push(path_str.to_string());
                        saved_bytes = saved_bytes.saturating_add(orig_size.saturating_sub(out_size));
                    } else {
                        failed.push(json!({ "path": path_str, "error": "Failed to recycle original after archive verification" }));
                    }
                } else {
                    let _ = fs::remove_file(&out_archive);
                    let err_msg = if !comp_ok {
                        "Compression failed"
                    } else if !smaller {
                        "Archive was not smaller than original"
                    } else {
                        "SHA-256 verification failed"
                    };
                    failed.push(json!({ "path": path_str, "error": err_msg }));
                }
            }
        }
    }

    let ok = failed.is_empty();
    if !done_paths.is_empty() {
        let modified: Vec<PathBuf> = done_paths.iter().map(PathBuf::from).collect();
        invalidate_and_save_paths(&modified);
    }
    let error = if ok {
        String::new()
    } else {
        format!("{} item(s) failed", failed.len())
    };
    json!({
        "ok": ok,
        "task": "execute_recommended_actions",
        "completed": done_paths.len(),
        "done_paths": done_paths,
        "failed_count": failed.len(),
        "failed": failed,
        "saved_bytes": saved_bytes,
        "error": error,
        "elapsed": t_all.elapsed().as_secs_f64()
    })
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
        return json!({ "ok": false, "error": "No items selected", "done_paths": [], "saved_bytes": 0, "failed": [] });
    }
    let prism_exe = find_prism_exe();

    {
        let mut st = task_state.lock().unwrap();
        if st.running {
            return json!({ "ok": false, "error": "Another task is already running", "done_paths": [], "saved_bytes": 0, "failed": [] });
        }
        st.running = true;
        st.cancel_flag.store(false, Ordering::SeqCst);
        st.child_pid = None;
    }

    std::thread::spawn(move || {
        let _guard = RunningGuard(task_state.clone());
        let res = execute_recommended_actions_inner(
            &task_state,
            &emit,
            &items,
            level,
            recycle_originals,
            permanent_delete,
            prism_exe.as_deref(),
        );
        emit("task_done", res);
    });

    json!({ "ok": true })
}

pub fn compress_cold_items(
    task_state: Arc<Mutex<TaskState>>,
    emit: EventEmitter,
    args: Vec<Value>,
) -> Value {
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
    let Some(_guard) = try_begin_task(&task_state) else {
        return json!({ "ok": false, "error": "Another task is already running", "results": [] });
    };

    let t_all = Instant::now();
    let total = items.len();
    let lvl_str = level.to_string();
    let threads_str = default_prism_threads();
    let mut results = Vec::new();
    let mut done_paths_for_cache: Vec<PathBuf> = Vec::new();

    emit(
        "task_start",
        json!({ "task": "compress_cold_items", "total": total, "level": level }),
    );

    for (idx, item) in items.iter().enumerate() {
        if is_task_cancelled(&task_state) {
            emit(
                "task_done",
                json!({
                    "ok": false,
                    "cancelled": true,
                    "task": "compress_cold_items",
                    "error": "Cancelled",
                    "elapsed": t_all.elapsed().as_secs_f64()
                }),
            );
            return json!({ "ok": false, "cancelled": true, "error": "Cancelled", "results": results });
        }

        let raw_src = Path::new(item);
        if is_drive_root(raw_src) || is_hard_excluded_path(raw_src).is_some() || is_prism_vault_path(raw_src) {
            results.push(json!({ "ok": false, "path": item, "error": "Protected path" }));
            continue;
        }
        if !raw_src.exists() {
            results.push(json!({ "ok": false, "path": item, "error": "Path does not exist" }));
            continue;
        }
        let canon = match fs::canonicalize(raw_src) {
            Ok(c) => strip_verbatim_prefix(&c),
            Err(e) => {
                results.push(json!({ "ok": false, "path": item, "error": format!("Cannot resolve path: {}", e) }));
                continue;
            }
        };
        if is_drive_root(&canon) || is_hard_excluded_path(&canon).is_some() || is_prism_vault_path(&canon) {
            results.push(json!({ "ok": false, "path": item, "error": "Protected path" }));
            continue;
        }
        let src_path = canon.as_path();

        let pct = ((idx * 100) / total.max(1)) as u64;
        emit(
            "task_progress",
            json!({
                "task": "compress_cold_items",
                "pct": pct,
                "current": idx + 1,
                "total": total,
                "phase": "Compressing",
                "msg": format!("Compressing {}", src_path.file_name().and_then(|s| s.to_str()).unwrap_or(item))
            }),
        );

        let is_repack = is_repackable_archive_path(src_path);
        let out_pb = if is_repack {
            repack_output_path(src_path)
        } else {
            PathBuf::from(format!("{}.prism", item))
        };
        let out = out_pb.to_string_lossy().to_string();
        let orig_size = dir_size_bytes(src_path);

        let comp_res = if is_repack {
            run_prism_tracked(
                &task_state,
                &prism_exe,
                &["r", item, &out, "--level", &lvl_str, "--threads", &threads_str, "-y"],
            )
        } else {
            run_prism_tracked(
                &task_state,
                &prism_exe,
                &["c", item, &out, "--level", &lvl_str, "--threads", &threads_str, "-y"],
            )
        };
        let Some(comp_ok) = comp_res else {
            let _ = fs::remove_file(&out);
            if !done_paths_for_cache.is_empty() {
                invalidate_and_save_paths(&done_paths_for_cache);
            }
            emit(
                "task_done",
                json!({
                    "ok": false,
                    "cancelled": true,
                    "task": "compress_cold_items",
                    "error": "Cancelled",
                    "elapsed": t_all.elapsed().as_secs_f64()
                }),
            );
            return json!({ "ok": false, "cancelled": true, "error": "Cancelled", "results": results });
        };

        let out_size = fs::metadata(&out).map(|m| m.len()).unwrap_or(u64::MAX);
        let smaller = orig_size == 0 || out_size < orig_size;
        let verified = if comp_ok && smaller {
            match run_prism_tracked(
                &task_state,
                &prism_exe,
                &["t", &out, "--sha256", "--threads", &threads_str],
            ) {
                Some(v) => v,
                None => {
                    let _ = fs::remove_file(&out);
                    if !done_paths_for_cache.is_empty() {
                        invalidate_and_save_paths(&done_paths_for_cache);
                    }
                    emit(
                        "task_done",
                        json!({
                            "ok": false,
                            "cancelled": true,
                            "task": "compress_cold_items",
                            "error": "Cancelled",
                            "elapsed": t_all.elapsed().as_secs_f64()
                        }),
                    );
                    return json!({ "ok": false, "cancelled": true, "error": "Cancelled", "results": results });
                }
            }
        } else {
            false
        };

        let ok = comp_ok && smaller && verified;
        let mut recycle_failed = false;
        let mut item_err = String::new();
        if ok {
            if !dispose_original(src_path, recycle_originals, permanent_delete) {
                recycle_failed = true;
            }
            done_paths_for_cache.push(PathBuf::from(item));
        } else {
            let _ = fs::remove_file(&out);
            item_err = if !comp_ok {
                "Compression failed".to_string()
            } else if !smaller {
                "Archive was not smaller than original".to_string()
            } else {
                "SHA-256 verification failed".to_string()
            };
        }
        emit(
            "log",
            json!({ "line": format!("[ColdCompress] {}/{} -> {} (ok={}, recycle_failed={})", idx + 1, total, out, ok, recycle_failed) }),
        );
        let mut row = json!({
            "ok": ok,
            "path": item,
            "archive": out,
            "recycle_failed": recycle_failed
        });
        if !item_err.is_empty() {
            row["error"] = json!(item_err);
        }
        results.push(row);
    }

    if !done_paths_for_cache.is_empty() {
        invalidate_and_save_paths(&done_paths_for_cache);
    }
    let succeeded = results.iter().filter(|r| r["ok"] == json!(true)).count();
    let failed = results.iter().filter(|r| r["ok"] == json!(false)).count();
    let all_failed = !results.is_empty() && succeeded == 0 && failed > 0;
    let summary_error = if succeeded > 0 {
        String::new()
    } else {
        results
            .iter()
            .find_map(|r| r["error"].as_str().map(|s| s.to_string()))
            .unwrap_or_else(|| "No items were compressed".to_string())
    };
    let overall_ok = !all_failed;
    let mut done_payload = json!({
        "ok": overall_ok,
        "task": "compress_cold_items",
        "elapsed": t_all.elapsed().as_secs_f64()
    });
    if !summary_error.is_empty() {
        done_payload["error"] = json!(summary_error);
    }
    emit("task_done", done_payload);
    let mut out_val = json!({ "ok": overall_ok, "results": results });
    if !summary_error.is_empty() {
        out_val["summary_error"] = json!(summary_error);
    }
    out_val
}

pub fn compress_cold_together(
    task_state: Arc<Mutex<TaskState>>,
    emit: EventEmitter,
    args: Vec<Value>,
) -> Value {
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
    for item in &items {
        let p = Path::new(item);
        if is_drive_root(p) || is_hard_excluded_path(p).is_some() || is_prism_vault_path(p) {
            return json!({ "ok": false, "error": format!("Protected path: {}", item) });
        }
        if let Ok(c) = fs::canonicalize(p) {
            let canon = strip_verbatim_prefix(&c);
            if is_drive_root(&canon) || is_hard_excluded_path(&canon).is_some() || is_prism_vault_path(&canon) {
                return json!({ "ok": false, "error": format!("Protected path: {}", item) });
            }
        }
    }
    let Some(prism_exe) = find_prism_exe() else {
        return json!({ "ok": false, "error": "prism.exe not found" });
    };
    let Some(_guard) = try_begin_task(&task_state) else {
        return json!({ "ok": false, "error": "Another task is already running" });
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

    let orig_total: u64 = items
        .iter()
        .map(|s| dir_size_bytes(Path::new(s)))
        .fold(0u64, |acc, v| acc.saturating_add(v));

    let lvl_str = level.to_string();
    let threads_str = default_prism_threads();
    let mut cmd_args = vec!["c".to_string()];
    for item in &items {
        cmd_args.push(item.clone());
    }
    cmd_args.push(out_path.clone());
    cmd_args.push("--level".to_string());
    cmd_args.push(lvl_str);
    cmd_args.push("--threads".to_string());
    cmd_args.push(threads_str.clone());
    cmd_args.push("-y".to_string());

    let t_all = Instant::now();
    emit(
        "task_start",
        json!({ "task": "compress_cold_together", "orig_bytes": orig_total, "level": level }),
    );
    emit(
        "task_progress",
        json!({
            "task": "compress_cold_together",
            "pct": 10,
            "phase": "Compressing",
            "msg": format!("Compressing {} item(s) together...", items.len())
        }),
    );

    let arg_refs: Vec<&str> = cmd_args.iter().map(|s| s.as_str()).collect();
    let Some(comp_ok) = run_prism_tracked(&task_state, &prism_exe, &arg_refs) else {
        let _ = fs::remove_file(&out_path);
        emit(
            "task_done",
            json!({
                "ok": false,
                "cancelled": true,
                "task": "compress_cold_together",
                "elapsed": t_all.elapsed().as_secs_f64(),
                "error": "Cancelled"
            }),
        );
        return json!({ "ok": false, "cancelled": true, "error": "Cancelled" });
    };

    let out_size = fs::metadata(&out_path).map(|m| m.len()).unwrap_or(u64::MAX);
    let smaller = orig_total == 0 || out_size < orig_total;
    let verified = if comp_ok && smaller {
        emit(
            "task_progress",
            json!({
                "task": "compress_cold_together",
                "pct": 75,
                "phase": "Verifying",
                "msg": "Verifying archive SHA-256..."
            }),
        );
        match run_prism_tracked(
            &task_state,
            &prism_exe,
            &["t", &out_path, "--sha256", "--threads", &threads_str],
        ) {
            Some(v) => v,
            None => {
                let _ = fs::remove_file(&out_path);
                emit(
                    "task_done",
                    json!({
                        "ok": false,
                        "cancelled": true,
                        "task": "compress_cold_together",
                        "elapsed": t_all.elapsed().as_secs_f64(),
                        "error": "Cancelled"
                    }),
                );
                return json!({ "ok": false, "cancelled": true, "error": "Cancelled" });
            }
        }
    } else {
        false
    };

    let ok = comp_ok && smaller && verified;
    let mut recycle_failed_count: usize = 0;
    if ok {
        for item in &items {
            if !dispose_original(Path::new(item), recycle_originals, permanent_delete) {
                recycle_failed_count += 1;
            }
        }
        let modified: Vec<PathBuf> = items.iter().map(PathBuf::from).collect();
        invalidate_and_save_paths(&modified);
    } else {
        let _ = fs::remove_file(&out_path);
    }
    let err_msg = if ok {
        ""
    } else if !comp_ok {
        "Compression failed"
    } else if !smaller {
        "Archive was not smaller than originals"
    } else {
        "SHA-256 verification failed"
    };
    emit(
        "task_done",
        json!({ "ok": ok, "task": "compress_cold_together", "elapsed": t_all.elapsed().as_secs_f64(),
            "error": err_msg }),
    );
    if ok {
        json!({
            "ok": true,
            "archive": out_path,
            "recycle_failed": recycle_failed_count > 0,
            "recycle_failed_count": recycle_failed_count
        })
    } else {
        json!({ "ok": false, "error": err_msg })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn noop_emitter() -> EventEmitter {
        Arc::new(|_: &str, _: Value| {})
    }

    fn make_temp_dir(tag: &str) -> PathBuf {
        let d = std::env::temp_dir().join(format!("prism_opt_{}_{}", tag, std::process::id()));
        let _ = fs::remove_dir_all(&d);
        fs::create_dir_all(&d).unwrap();
        d
    }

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
        let tmp = make_temp_dir("game_subtree");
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
        assert_eq!(cls.category, "large_media");
        assert_eq!(cls.source_kind, "image");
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
        assert_eq!(cls.category, "old_archive");
        assert_eq!(cls.source_kind, "archive");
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
        assert_eq!(on.category, "large_media");
        assert_eq!(on.source_kind, "video");
    }

    fn set_file_age_days(path: &Path, days: u64) {
        let target = SystemTime::now()
            .checked_sub(Duration::from_secs(days * 86400))
            .unwrap_or(UNIX_EPOCH);
        if let Ok(f) = OpenOptions::new().write(true).open(path) {
            let _ = f.set_modified(target);
        }
    }

    fn write_test_zip(path: &Path, entries: &[(&str, u16, &[u8])]) {
        let mut out: Vec<u8> = Vec::new();
        let mut cd: Vec<u8> = Vec::new();
        for (name, method, data) in entries {
            let local_off = out.len() as u32;
            let name_bytes = name.as_bytes();
            let sz = data.len() as u32;
            // Local file header (30 bytes + name + data)
            out.extend_from_slice(&0x04034b50u32.to_le_bytes());
            out.extend_from_slice(&20u16.to_le_bytes()); // version
            out.extend_from_slice(&0u16.to_le_bytes()); // flags
            out.extend_from_slice(&method.to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes()); // mod time
            out.extend_from_slice(&0u16.to_le_bytes()); // mod date
            out.extend_from_slice(&0u32.to_le_bytes()); // crc32
            out.extend_from_slice(&sz.to_le_bytes()); // comp size
            out.extend_from_slice(&sz.to_le_bytes()); // uncomp size
            out.extend_from_slice(&(name_bytes.len() as u16).to_le_bytes());
            out.extend_from_slice(&0u16.to_le_bytes()); // extra len
            out.extend_from_slice(name_bytes);
            out.extend_from_slice(data);

            // Central directory header (46 bytes + name)
            cd.extend_from_slice(&0x02014b50u32.to_le_bytes());
            cd.extend_from_slice(&20u16.to_le_bytes()); // version made by
            cd.extend_from_slice(&20u16.to_le_bytes()); // version needed
            cd.extend_from_slice(&0u16.to_le_bytes()); // flags
            cd.extend_from_slice(&method.to_le_bytes());
            cd.extend_from_slice(&0u16.to_le_bytes()); // mod time
            cd.extend_from_slice(&0u16.to_le_bytes()); // mod date
            cd.extend_from_slice(&0u32.to_le_bytes()); // crc32
            cd.extend_from_slice(&sz.to_le_bytes()); // comp size
            cd.extend_from_slice(&sz.to_le_bytes()); // uncomp size
            cd.extend_from_slice(&(name_bytes.len() as u16).to_le_bytes());
            cd.extend_from_slice(&0u16.to_le_bytes()); // extra len
            cd.extend_from_slice(&0u16.to_le_bytes()); // comment len
            cd.extend_from_slice(&0u16.to_le_bytes()); // disk start
            cd.extend_from_slice(&0u16.to_le_bytes()); // int attrs
            cd.extend_from_slice(&0u32.to_le_bytes()); // ext attrs
            cd.extend_from_slice(&local_off.to_le_bytes());
            cd.extend_from_slice(name_bytes);
        }
        let cd_offset = out.len() as u32;
        let cd_size = cd.len() as u32;
        out.extend_from_slice(&cd);

        // EOCD (22 bytes)
        let count = entries.len() as u16;
        out.extend_from_slice(&0x06054b50u32.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        out.extend_from_slice(&count.to_le_bytes());
        out.extend_from_slice(&count.to_le_bytes());
        out.extend_from_slice(&cd_size.to_le_bytes());
        out.extend_from_slice(&cd_offset.to_le_bytes());
        out.extend_from_slice(&0u16.to_le_bytes());
        fs::write(path, out).unwrap();
    }

    #[test]
    fn test_entropy_and_savings_estimator_low_entropy_text() {
        let sample = vec![b'A'; 4096];
        let entropy = compute_shannon_entropy(&sample);
        assert!(entropy < 0.1);
        let (saved, pct, measured) = estimate_savings_from_sample(&sample, 1_000_000, "txt");
        assert!(measured);
        assert!(pct >= 45.0);
        assert!(saved >= 450_000);
    }

    #[test]
    fn test_savings_estimator_skips_incompressible_7z() {
        let sample: Vec<u8> = (0..=255).cycle().take(4096).collect();
        let (_saved, pct, _measured) = estimate_savings_from_sample(&sample, 1_000_000, "7z");
        assert!(pct < MIN_SAVINGS_PCT);
    }

    #[test]
    fn test_savings_estimator_repack_zip() {
        let sample: Vec<u8> = (0..=255).cycle().take(4096).collect();
        let (saved, pct, _measured) = estimate_savings_from_sample(&sample, 1_000_000, "zip");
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

    #[test]
    fn test_folder_rollup_exact_size_and_top_children() {
        let tmp = make_temp_dir("rollup");
        let nm = tmp.join("node_modules");
        let pkg_a = nm.join("pkg_a");
        let pkg_b = nm.join("pkg_b");
        fs::create_dir_all(&pkg_a).unwrap();
        fs::create_dir_all(&pkg_b).unwrap();
        fs::write(tmp.join("package.json"), r#"{"name":"rollup"}"#).unwrap();
        fs::write(pkg_a.join("index.js"), vec![b'x'; 2000]).unwrap();
        fs::write(pkg_b.join("bundle.js"), vec![b'y'; 5000]).unwrap();
        fs::write(nm.join("meta.json"), vec![b'{'; 300]).unwrap();
        set_file_age_days(&pkg_a.join("index.js"), 45);
        set_file_age_days(&pkg_b.join("bundle.js"), 45);
        set_file_age_days(&nm.join("meta.json"), 45);

        let mut stats = ScanStats::default();
        let ds = compute_dir_stats(&nm, 1_700_000_000, &mut stats, &|| false);
        assert_eq!(ds.size_bytes, 7300);
        assert_eq!(ds.file_count, 3);
        assert!(!ds.top_children.is_empty());
        assert_eq!(ds.top_children[0]["name"], json!("pkg_b"));
        assert_eq!(ds.top_children[0]["size_bytes"], json!(5000));
        assert_eq!(ds.top_children[1]["name"], json!("pkg_a"));
        assert_eq!(ds.top_children[1]["size_bytes"], json!(2000));

        // Ensure target folder with sibling Cargo.toml is classified as dev_cache
        let rust_proj = tmp.join("my_crate");
        let target_dir = rust_proj.join("target");
        fs::create_dir_all(target_dir.join("debug")).unwrap();
        fs::write(rust_proj.join("Cargo.toml"), b"[package]\nname = \"x\"").unwrap();
        fs::write(target_dir.join("debug").join("bin.exe"), vec![1u8; 4096]).unwrap();

        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                min_age_days: 0,
                min_bytes: 0,
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        assert_eq!(done["ok"], json!(true));
        let cands = done["candidates"].as_array().unwrap();
        let nm_cand = cands.iter().find(|c| c["name"] == "node_modules").expect("node_modules candidate");
        assert_eq!(nm_cand["size_bytes"], json!(7300));
        assert_eq!(nm_cand["size"], json!(7300));
        assert_eq!(nm_cand["category"], json!("dev_cache"));
        assert_eq!(nm_cand["action_type"], json!("delete_safe"));
        assert_eq!(nm_cand["safety_tier"], json!("safe"));
        assert_eq!(nm_cand["file_count"], json!(3));
        assert!(nm_cand["top_children"].as_array().unwrap().len() >= 2);

        let tgt_cand = cands.iter().find(|c| c["name"] == "target").expect("target candidate");
        assert_eq!(tgt_cand["size_bytes"], json!(4096));
        assert_eq!(tgt_cand["category"], json!("dev_cache"));

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_atomic_node_modules_suppresses_child_files() {
        let tmp = make_temp_dir("atomic_nm");
        let nm = tmp.join("node_modules");
        let nested = nm.join("sub").join("node_modules");
        fs::create_dir_all(&nested).unwrap();
        fs::write(nm.join("huge.js"), vec![b'a'; 10_000]).unwrap();
        fs::write(nested.join("inner.js"), vec![b'b'; 5_000]).unwrap();

        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                min_age_days: 0,
                min_bytes: 0,
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        let cands = done["candidates"].as_array().unwrap();
        assert_eq!(cands.len(), 1, "expected only outer node_modules, got: {:?}", cands);
        assert_eq!(cands[0]["name"], json!("node_modules"));
        assert_eq!(cands[0]["size_bytes"], json!(15_000));
        assert_eq!(cands[0]["file_count"], json!(2));

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_delete_optimizer_items_rejects_protected_paths() {
        let mut protected = vec![
            json!("C:\\"),
            json!("C:\\Windows"),
            json!("C:\\Program Files"),
            json!(""),
        ];
        if let Ok(appdata) = std::env::var("APPDATA") {
            let vault = PathBuf::from(appdata).join("PRISM");
            if vault.exists() {
                protected.push(json!(vault.to_string_lossy()));
            }
        }
        let res = delete_optimizer_items(vec![Value::Array(protected.clone()), json!(false)]);
        assert_eq!(res["ok"], json!(false));
        assert_eq!(res["deleted_count"], json!(0));
        assert_eq!(res["failed_count"], json!(protected.len()));

        // Also test .git dir rejection with a real temp .git directory
        let tmp = make_temp_dir("del_git");
        let git_dir = tmp.join(".git");
        fs::create_dir_all(&git_dir).unwrap();
        let res_git = delete_optimizer_items(vec![json!([git_dir.to_string_lossy()]), json!(true)]);
        assert_eq!(res_git["ok"], json!(false));
        assert_eq!(res_git["deleted_count"], json!(0));
        assert!(git_dir.exists());
        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_delete_optimizer_items_permanent_temp_file_and_dir() {
        let tmp = make_temp_dir("del_perm");
        let f = tmp.join("junk.log");
        let d = tmp.join("cache_dir");
        fs::create_dir_all(&d).unwrap();
        fs::write(&f, vec![b'z'; 1234]).unwrap();
        fs::write(d.join("a.bin"), vec![1u8; 2000]).unwrap();
        fs::write(d.join("b.bin"), vec![2u8; 3000]).unwrap();

        let res = delete_optimizer_items(vec![
            json!([f.to_string_lossy(), d.to_string_lossy()]),
            json!(true),
        ]);
        assert_eq!(res["ok"], json!(true), "{}", res);
        assert_eq!(res["deleted_count"], json!(2));
        assert_eq!(res["failed_count"], json!(0));
        assert_eq!(res["freed_bytes"], json!(6234));
        assert_eq!(res["permanent"], json!(true));
        assert!(!f.exists());
        assert!(!d.exists());

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_duplicate_detection_matches_identical_and_ignores_same_size_diff_content() {
        let tmp = make_temp_dir("dups");
        let a_dir = tmp.join("dir_a");
        let b_dir = tmp.join("dir_b");
        fs::create_dir_all(&a_dir).unwrap();
        fs::create_dir_all(&b_dir).unwrap();

        let content_same = vec![0x42u8; 8192];
        let mut content_diff = vec![0x42u8; 8192];
        content_diff[4000] = 0x99;

        fs::write(a_dir.join("orig.dat"), &content_same).unwrap();
        fs::write(b_dir.join("copy.dat"), &content_same).unwrap();
        fs::write(b_dir.join("unique_same_size.dat"), &content_diff).unwrap();

        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                min_age_days: 0,
                min_bytes: 0,
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        let cands = done["candidates"].as_array().unwrap();
        let dup_cands: Vec<&Value> = cands.iter().filter(|c| c["category"] == "duplicate").collect();
        assert_eq!(dup_cands.len(), 1, "expected exactly 1 duplicate, got: {:?}", dup_cands);
        assert_eq!(dup_cands[0]["size_bytes"], json!(8192));
        assert_eq!(dup_cands[0]["est_savings_pct"], json!(100.0));
        assert_eq!(dup_cands[0]["duplicate_paths"].as_array().unwrap().len(), 2);
        let kept = dup_cands[0]["duplicate_keep_path"].as_str().expect("duplicate_keep_path");
        assert!(dup_cands[0]["safety_reason"].as_str().unwrap().contains(kept));
        assert_ne!(dup_cands[0]["path"].as_str().unwrap(), kept);

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_cancel_cold_scan_stops_cleanly() {
        let tmp = make_temp_dir("cancel");
        fs::write(tmp.join("a.txt"), vec![b'a'; 1024]).unwrap();

        let local_cancel = AtomicBool::new(true);
        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                min_age_days: 0,
                min_bytes: 0,
                ..ScanPrefs::default()
            },
            &local_cancel,
        );
        assert_eq!(done["ok"], json!(true));
        assert_eq!(done["cancelled"], json!(true));
        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_execute_recommended_actions_never_deletes_delete_safe_items() {
        let tmp = make_temp_dir("exec_rec_no_del");
        let cache = tmp.join("node_modules");
        fs::create_dir_all(&cache).unwrap();
        fs::write(cache.join("a.js"), vec![b'1'; 1500]).unwrap();
        fs::write(cache.join("b.js"), vec![b'2'; 2500]).unwrap();

        let ts = Arc::new(Mutex::new(TaskState::default()));
        let items = vec![
            json!({ "path": "C:\\Windows\\System32", "action_type": "delete_safe" }),
            json!({ "path": cache.to_string_lossy(), "action_type": "delete_safe" }),
        ];
        let res = execute_recommended_actions_inner(
            &ts,
            &noop_emitter(),
            &items,
            5,
            false,
            true,
            None,
        );
        assert_eq!(res["ok"], json!(false));
        assert_eq!(res["failed_count"], json!(2));
        assert_eq!(res["completed"], json!(0));
        assert_eq!(res["saved_bytes"], json!(0));
        assert!(cache.exists(), "delete_safe cache MUST NOT be deleted by execute_recommended_actions");
        let msg = res["failed"][1]["error"].as_str().unwrap_or("");
        assert!(
            msg.contains("Skipped: deletion requires explicit Delete Marked action"),
            "unexpected skip message: {}",
            msg
        );

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_whole_drive_synthetic_tree_pruning() {
        let tmp = make_temp_dir("drive_prune");
        let win = tmp.join("Windows").join("System32");
        let pf = tmp.join("Program Files").join("SomeApp");
        let pd = tmp.join("ProgramData").join("Vendor");
        let rb = tmp.join("$Recycle.Bin").join("S-1-5-21");
        let ro_ms = tmp.join("Users").join("me").join("AppData").join("Roaming").join("Microsoft");
        let lo_pkg = tmp.join("Users").join("me").join("AppData").join("Local").join("Packages");
        let lo_tmp = tmp.join("Users").join("me").join("AppData").join("Local").join("Temp").join("stale_tmp");
        let user_nm = tmp.join("Users").join("me").join("node_modules");

        for d in [&win, &pf, &pd, &rb, &ro_ms, &lo_pkg, &lo_tmp, &user_nm] {
            fs::create_dir_all(d).unwrap();
        }
        fs::write(win.join("ntdll.dll"), vec![1u8; 4096]).unwrap();
        fs::write(pf.join("app.exe"), vec![2u8; 4096]).unwrap();
        fs::write(pd.join("data.bin"), vec![3u8; 4096]).unwrap();
        fs::write(rb.join("deleted.bin"), vec![4u8; 4096]).unwrap();
        fs::write(ro_ms.join("prefs.dat"), vec![5u8; 4096]).unwrap();
        fs::write(lo_pkg.join("state.dat"), vec![6u8; 4096]).unwrap();
        fs::write(lo_tmp.join("cache.tmp"), vec![7u8; 4096]).unwrap();
        fs::write(user_nm.join("index.js"), vec![8u8; 4096]).unwrap();

        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                min_age_days: 0,
                min_bytes: 0,
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        let cands = done["candidates"].as_array().unwrap();
        let paths: Vec<String> = cands
            .iter()
            .filter_map(|c| c["path"].as_str().map(|s| s.to_ascii_lowercase()))
            .collect();

        assert!(paths.iter().any(|p| p.ends_with("stale_tmp")), "AppData\\Local\\Temp subdir must be kept: {:?}", paths);
        assert!(paths.iter().any(|p| p.ends_with("node_modules")), "Users\\me\\node_modules must be kept: {:?}", paths);
        for banned in ["windows", "program files", "programdata", "$recycle.bin", "roaming\\microsoft", "local\\packages"] {
            assert!(
                !paths.iter().any(|p| p.contains(banned)),
                "pruned dir '{}' leaked into candidates: {:?}",
                banned,
                paths
            );
        }

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_prescan_preference_toggles_and_high_trust_only() {
        let tmp = make_temp_dir("prefs");
        let nm = tmp.join("node_modules");
        let pics = tmp.join("Pictures");
        let vids = tmp.join("Videos");
        let d_a = tmp.join("a");
        let d_b = tmp.join("b");
        for d in [&nm, &pics, &vids, &d_a, &d_b] {
            fs::create_dir_all(d).unwrap();
        }
        fs::write(tmp.join("package.json"), r#"{"name":"prefs"}"#).unwrap();
        fs::write(nm.join("x.js"), vec![b'x'; 2048]).unwrap();
        set_file_age_days(&nm.join("x.js"), 60);
        fs::write(pics.join("p.jpg"), vec![0xFFu8; 2048]).unwrap();
        fs::write(vids.join("v.mp4"), vec![0x11u8; 2048]).unwrap();
        let dup_data = vec![0x7Au8; 3072];
        fs::write(d_a.join("dup.bin"), &dup_data).unwrap();
        fs::write(d_b.join("dup.bin"), &dup_data).unwrap();

        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                include_dev_caches: false,
                include_media: false,
                include_duplicates: false,
                include_cold_files: true,
                min_age_days: 0,
                min_bytes: 0,
                video_mode: "lossy".to_string(),
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        let cands = done["candidates"].as_array().unwrap();
        assert!(!cands.iter().any(|c| c["category"] == "dev_cache"));
        assert!(!cands.iter().any(|c| c["category"] == "large_media"));
        assert!(!cands.iter().any(|c| c["category"] == "duplicate"));

        let ht = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                high_trust_only: true,
                min_age_days: 0,
                min_bytes: 0,
                video_mode: "lossy".to_string(),
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        let ht_cands = ht["candidates"].as_array().unwrap();
        assert!(!ht_cands.is_empty());
        assert!(ht_cands
            .iter()
            .all(|c| c["safety_tier"] == "safe" && c["confidence"].as_u64().unwrap_or(0) >= 80));

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_duplicate_keep_path_deterministic_and_confidence_sane() {
        let tmp = make_temp_dir("dup_keep_conf");
        let shallow = tmp.join("keep.dat");
        let deep_dir = tmp.join("sub").join("deep");
        fs::create_dir_all(&deep_dir).unwrap();
        let deep = deep_dir.join("copy.dat");
        let nm = tmp.join("node_modules");
        fs::create_dir_all(&nm).unwrap();
        let dl = tmp.join("Downloads");
        fs::create_dir_all(&dl).unwrap();
        let pics = tmp.join("Pictures");
        fs::create_dir_all(&pics).unwrap();

        let payload = vec![0x55u8; 4096];
        fs::write(&shallow, &payload).unwrap();
        fs::write(&deep, &payload).unwrap();
        fs::write(nm.join("dep.js"), vec![b'a'; 4096]).unwrap();
        fs::write(dl.join("setup.exe"), vec![b'M'; 4096]).unwrap();
        fs::write(pics.join("photo.png"), vec![0x89u8; 4096]).unwrap();

        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                min_age_days: 0,
                min_bytes: 0,
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        let cands = done["candidates"].as_array().unwrap();
        assert!(!cands.is_empty());

        for c in cands {
            let conf = c["confidence"].as_u64().expect("confidence integer");
            assert!(conf <= 100 && conf > 0, "bad confidence {} in {}", conf, c);
            let da = c["default_action"].as_str().expect("default_action string");
            if c["action_type"] == "delete_safe" {
                assert_eq!(da, "delete_choice");
            } else {
                assert_eq!(da, "optimize");
            }
        }

        let dup = cands
            .iter()
            .find(|c| c["category"] == "duplicate")
            .unwrap_or_else(|| panic!("duplicate not found in {:?}", cands));
        let keep = dup["duplicate_keep_path"].as_str().expect("duplicate_keep_path");
        assert!(
            dup["duplicate_paths"].as_array().unwrap()[0].as_str() == Some(keep),
            "kept path must be index 0 of duplicate_paths"
        );
        assert!(dup["safety_reason"].as_str().unwrap().starts_with("Exact SHA-256 copy of "));
        assert_eq!(dup["default_action"], json!("delete_choice"));

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_direct_appdata_browser_profile_root_protects_non_cache_files() {
        let tmp = make_temp_dir("appdata_browser");
        let profile = tmp
            .join("AppData")
            .join("Local")
            .join("SomeBrowser")
            .join("User Data")
            .join("Default");
        let code_cache = profile.join("Code Cache");
        fs::create_dir_all(&code_cache).unwrap();
        fs::write(profile.join("Cookies"), vec![b'C'; 4096]).unwrap();
        fs::write(profile.join("Bookmarks"), vec![b'B'; 4096]).unwrap();
        fs::write(profile.join("Preferences"), vec![b'P'; 4096]).unwrap();
        fs::write(code_cache.join("chunk.bin"), vec![b'X'; 4096]).unwrap();

        // Simulate scanning the AppData browser profile directory directly
        // by passing a path that is NOT under `AppData\Local\Temp` check bypass:
        // verify `is_inside_appdata_system_tree` directly on full path AND
        // via `run_cold_scan_sync_with_prefs` on `tmp` root (where relative path has `AppData\Local`).
        assert!(is_inside_appdata_system_tree(&profile.join("Cookies")));
        assert!(is_inside_appdata_system_tree(&profile.join("Bookmarks")));
        assert!(is_inside_appdata_system_tree(&profile.join("Preferences")));
        assert!(!is_strictly_inside_local_temp(Path::new(
            r"C:\Users\dani\AppData\Local\Google\Chrome\User Data\Default"
        )));
        assert!(!is_strictly_inside_local_temp(Path::new(
            r"C:\Users\dani\AppData\Local\Temp"
        )));
        assert!(is_strictly_inside_local_temp(Path::new(
            r"C:\Users\dani\AppData\Local\Temp\prism_opt_test_123"
        )));

        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                min_age_days: 0,
                min_bytes: 0,
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        let cands = done["candidates"].as_array().unwrap();
        let names: Vec<String> = cands
            .iter()
            .filter_map(|c| c["name"].as_str().map(|s| s.to_string()))
            .collect();
        assert!(
            names.iter().any(|n| n.eq_ignore_ascii_case("Code Cache")),
            "explicit Code Cache dir should be surfaced: {:?}",
            names
        );
        for protected in ["Cookies", "Bookmarks", "Preferences"] {
            assert!(
                !names.iter().any(|n| n == protected),
                "browser profile file '{}' must NOT be emitted: {:?}",
                protected,
                names
            );
        }

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_scan_cache_ttl_invalidation_and_force_rescan() {
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_secs();
        let mut cache = ScanCacheData::default();
        let target_dir = PathBuf::from(r"C:\test_cache_proj\node_modules");
        let target_file = target_dir.join("pkg.js");
        cache.files.insert(
            cache_key_norm(&target_file),
            CachedFileEntry {
                size: 1024,
                mtime: now,
                savings: Some((512, 50.0, true)),
                partial_hash: None,
                full_hash: None,
                cached_at: now,
            },
        );
        cache.files.insert(
            cache_key_norm(Path::new(r"C:\expired\old.bin")),
            CachedFileEntry {
                size: 2048,
                mtime: now,
                savings: Some((200, 10.0, false)),
                partial_hash: None,
                full_hash: None,
                cached_at: now.saturating_sub(FILE_CACHE_TTL_SECS + 10),
            },
        );
        cache.dirs.insert(
            cache_key_norm(&target_dir),
            CachedDirEntry {
                dir_mtime: now,
                size_bytes: 1024,
                file_count: 1,
                newest_mtime: now,
                oldest_mtime: now,
                top_children: Vec::new(),
                sampled_savings: None,
                cached_at: now,
            },
        );
        cache.dirs.insert(
            cache_key_norm(Path::new(r"C:\test_cache_proj")),
            CachedDirEntry {
                dir_mtime: now,
                size_bytes: 1024,
                file_count: 1,
                newest_mtime: now,
                oldest_mtime: now,
                top_children: Vec::new(),
                sampled_savings: None,
                cached_at: now,
            },
        );
        cache.snapshots.insert(
            "snap1".to_string(),
            CachedSnapshot {
                cached_at: now,
                seq: 1,
                payload: json!({ "ok": true }),
            },
        );
        cache.snapshots.insert(
            "snap_expired".to_string(),
            CachedSnapshot {
                cached_at: now.saturating_sub(SNAPSHOT_TTL_SECS + 10),
                seq: 0,
                payload: json!({ "ok": true }),
            },
        );

        prune_scan_cache(&mut cache, now);
        assert!(cache.files.contains_key(&cache_key_norm(&target_file)));
        assert!(!cache.files.contains_key(&cache_key_norm(Path::new(r"C:\expired\old.bin"))));
        assert!(cache.snapshots.contains_key("snap1"));
        assert!(!cache.snapshots.contains_key("snap_expired"));

        // Deleting a nested file invalidates the file, its parent dir, ancestor dir, and snapshots.
        invalidate_paths_in_cache(&mut cache, &[target_file.clone()]);
        assert!(!cache.files.contains_key(&cache_key_norm(&target_file)));
        assert!(!cache.dirs.contains_key(&cache_key_norm(&target_dir)));
        assert!(!cache.dirs.contains_key(&cache_key_norm(Path::new(r"C:\test_cache_proj"))));
        assert!(cache.snapshots.is_empty());

        // Unreadable/nonexistent files fall back to unmeasured heuristics.
        let (saved_mp4, pct_mp4, meas_mp4) =
            estimate_file_savings(Path::new(r"C:\nonexistent\video.mp4"), 1000, "mp4");
        assert_eq!(saved_mp4, 280);
        assert_eq!(pct_mp4, 28.0);
        assert!(!meas_mp4);
        let (saved_png, pct_png, meas_png) =
            estimate_file_savings(Path::new(r"C:\nonexistent\img.png"), 1000, "png");
        assert_eq!(saved_png, 120);
        assert_eq!(pct_png, 12.0);
        assert!(!meas_png);
    }

    #[test]
    fn test_scan_snapshot_cache_and_force_rescan() {
        let tmp = std::env::temp_dir().join(format!(
            "prism_opt_snap_cache_{}",
            std::time::SystemTime::now()
                .duration_since(UNIX_EPOCH)
                .unwrap()
                .as_nanos()
        ));
        let _ = fs::remove_dir_all(&tmp);
        fs::create_dir_all(tmp.join("node_modules")).unwrap();
        fs::write(tmp.join("node_modules").join("a.js"), vec![b'x'; 8192]).unwrap();
        fs::write(tmp.join("package.json"), "{}").unwrap();

        let prefs = ScanPrefs {
            min_age_days: 0,
            min_bytes: 1024,
            force_rescan: true,
            ..ScanPrefs::default()
        };
        let r1 = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &prefs,
            &AtomicBool::new(false),
        );
        assert_eq!(r1["from_cache"].as_bool(), Some(false));
        assert_eq!(r1["total_candidates"].as_u64(), Some(1));

        let cached_prefs = ScanPrefs {
            force_rescan: false,
            ..prefs.clone()
        };
        let r2 = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &cached_prefs,
            &AtomicBool::new(false),
        );
        assert_eq!(r2["from_cache"].as_bool(), Some(true));
        assert_eq!(r2["total_candidates"].as_u64(), Some(1));

        let r3 = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &prefs,
            &AtomicBool::new(false),
        );
        assert_eq!(r3["from_cache"].as_bool(), Some(false));
        assert_eq!(r3["stats"]["cache_hits_dirs"].as_u64(), Some(0));

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_protects_antigravity_and_ai_agent_creations() {
        for p in [
            r"C:\Users\dani\.gemini\antigravity-cli\brain\abc\output.bin",
            r"C:\Users\dani\.gemini\config\settings.json",
            r"C:\Users\dani\.claude\projects\foo.jsonl",
            r"C:\Users\dani\ObsidianVault\Projects\PRISM\Overview.md",
            r"C:\Users\dani\.antigravity\cache.bin",
        ] {
            assert!(
                is_hard_excluded_path(Path::new(p)).is_some(),
                "must protect AI/Antigravity/vault path: {}",
                p
            );
        }
        let del = delete_optimizer_items(vec![
            json!([r"C:\Users\dani\.gemini\antigravity-cli"]),
            json!(true),
        ]);
        assert_eq!(del["deleted_count"].as_u64(), Some(0));
    }

    #[test]
    fn test_confidence_calibrated_range_and_review_cap() {
        // High-confidence old dev_cache with manifest
        let high_sig = ConfidenceSignals {
            category: "dev_cache",
            action_type: "delete_safe",
            name_lower: "node_modules",
            path: Path::new(r"C:\code\app\node_modules"),
            safety_tier: "safe",
            age_days: 200,
            size_bytes: 50_000_000,
            file_count: 200,
            est_savings_pct: 100.0,
            savings_measured: true,
            has_parent_manifest: true,
            inside_source_repo: true,
            dup_cross_project: false,
            dup_same_dir: false,
            installer_name_match: false,
        };
        let (high_score, high_label, high_factors) = compute_confidence(&high_sig);
        assert!(high_score >= 85 && high_score <= 98, "expected >=85..=98, got {}", high_score);
        assert_eq!(high_label, "High");
        assert!(!high_factors.is_empty());

        // Low-confidence active unmeasured cold_file with low savings
        let low_sig = ConfidenceSignals {
            category: "cold_file",
            action_type: "archive_prism",
            name_lower: "blob.dat",
            path: Path::new(r"C:\data\blob.dat"),
            safety_tier: "safe",
            age_days: 0,
            size_bytes: 10_000_000,
            file_count: 1,
            est_savings_pct: 5.0,
            savings_measured: false,
            has_parent_manifest: false,
            inside_source_repo: false,
            dup_cross_project: false,
            dup_same_dir: false,
            installer_name_match: false,
        };
        let (low_score, low_label, low_factors) = compute_confidence(&low_sig);
        assert!(low_score >= 15 && low_score < 50, "expected 15..50, got {}", low_score);
        assert!(matches!(low_label, "Low" | "Uncertain"));
        assert!(!low_factors.is_empty());

        // Review tier cap: even with very strong positive signals, review is capped <= 78
        let review_sig = ConfidenceSignals {
            category: "duplicate",
            action_type: "delete_safe",
            name_lower: "copy.pdf",
            path: Path::new(r"C:\Users\dani\Documents\copy.pdf"),
            safety_tier: "review",
            age_days: 250,
            size_bytes: 5_000_000,
            file_count: 1,
            est_savings_pct: 100.0,
            savings_measured: true,
            has_parent_manifest: false,
            inside_source_repo: false,
            dup_cross_project: false,
            dup_same_dir: true,
            installer_name_match: false,
        };
        let (rev_score, rev_label, rev_factors) = compute_confidence(&review_sig);
        assert!(rev_score <= 78, "review tier must cap <= 78, got {}", rev_score);
        assert_eq!(rev_label, "Medium");
        assert!(rev_factors.iter().any(|f| f.contains("78")));
    }

    #[test]
    fn test_recency_penalizes_active_dev_and_temp_caches() {
        let tmp = make_temp_dir("recency_pen");
        let active_proj = tmp.join("active_proj");
        let active_nm = active_proj.join("node_modules");
        fs::create_dir_all(&active_nm).unwrap();
        fs::write(active_proj.join("package.json"), "{}").unwrap();
        fs::write(active_nm.join("a.js"), vec![b'a'; 4096]).unwrap();

        let old_proj = tmp.join("old_proj");
        let old_nm = old_proj.join("node_modules");
        fs::create_dir_all(&old_nm).unwrap();
        fs::write(old_proj.join("package.json"), "{}").unwrap();
        let old_js = old_nm.join("b.js");
        fs::write(&old_js, vec![b'b'; 4096]).unwrap();
        set_file_age_days(&old_js, 100);

        let temp_active = tmp.join("AppData").join("Local").join("Temp").join("fresh_tmp");
        fs::create_dir_all(&temp_active).unwrap();
        fs::write(temp_active.join("t.tmp"), vec![b't'; 4096]).unwrap();

        let temp_old = tmp.join("AppData").join("Local").join("Temp").join("stale_tmp");
        fs::create_dir_all(&temp_old).unwrap();
        let old_tmp_f = temp_old.join("old.tmp");
        fs::write(&old_tmp_f, vec![b'o'; 4096]).unwrap();
        set_file_age_days(&old_tmp_f, 100);

        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                min_age_days: 0,
                min_bytes: 0,
                force_rescan: true,
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        let cands = done["candidates"].as_array().unwrap();

        let act_nm_c = cands
            .iter()
            .find(|c| c["path"].as_str().unwrap_or("").contains("active_proj"))
            .expect("active node_modules");
        assert_eq!(act_nm_c["safety_tier"], json!("review"));
        assert!(act_nm_c["confidence"].as_u64().unwrap() < 75);

        let old_nm_c = cands
            .iter()
            .find(|c| c["path"].as_str().unwrap_or("").contains("old_proj"))
            .expect("old node_modules");
        assert_eq!(old_nm_c["safety_tier"], json!("safe"));
        assert!(old_nm_c["confidence"].as_u64().unwrap() >= 85);

        let act_tmp_c = cands
            .iter()
            .find(|c| c["path"].as_str().unwrap_or("").contains("fresh_tmp"))
            .expect("fresh temp_cache");
        assert_eq!(act_tmp_c["safety_tier"], json!("review"));
        assert!(act_tmp_c["confidence"].as_u64().unwrap() < 75);

        let old_tmp_c = cands
            .iter()
            .find(|c| c["path"].as_str().unwrap_or("").contains("stale_tmp"))
            .expect("stale temp_cache");
        assert_eq!(old_tmp_c["safety_tier"], json!("safe"));
        assert!(old_tmp_c["confidence"].as_u64().unwrap() >= 85);

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_venv_manifest_check_downgrades_orphan_venv() {
        let tmp = make_temp_dir("venv_manifest");
        let with_m = tmp.join("with_manifest");
        let venv1 = with_m.join(".venv");
        fs::create_dir_all(&venv1).unwrap();
        fs::write(with_m.join("requirements.txt"), "requests==2.31.0\n").unwrap();
        let f1 = venv1.join("pkg.py");
        fs::write(&f1, vec![b'p'; 4096]).unwrap();
        set_file_age_days(&f1, 60);

        let orphan = tmp.join("orphan_proj");
        let venv2 = orphan.join(".venv");
        fs::create_dir_all(&venv2).unwrap();
        let f2 = venv2.join("pkg.py");
        fs::write(&f2, vec![b'q'; 4096]).unwrap();
        set_file_age_days(&f2, 60);

        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                min_age_days: 0,
                min_bytes: 0,
                force_rescan: true,
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        let cands = done["candidates"].as_array().unwrap();

        let c_with = cands
            .iter()
            .find(|c| c["path"].as_str().unwrap_or("").contains("with_manifest"))
            .expect("venv with manifest");
        assert_eq!(c_with["safety_tier"], json!("safe"));

        let c_orphan = cands
            .iter()
            .find(|c| c["path"].as_str().unwrap_or("").contains("orphan_proj"))
            .expect("orphan venv");
        assert_eq!(c_orphan["safety_tier"], json!("review"));
        assert!(
            c_orphan["safety_reason"]
                .as_str()
                .unwrap_or("")
                .to_ascii_lowercase()
                .contains("manifest")
        );
        assert!(c_orphan["confidence"].as_u64().unwrap() < c_with["confidence"].as_u64().unwrap());

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_cache_dir_inside_source_repo_is_not_temp_cache() {
        let tmp = make_temp_dir("cache_in_repo");
        let repo = tmp.join("spark-dspark");
        fs::create_dir_all(repo.join(".git")).unwrap();
        let harness_cache = repo.join("harness").join("cache");
        fs::create_dir_all(&harness_cache).unwrap();
        let f = harness_cache.join("data.bin");
        fs::write(&f, vec![b'z'; 8192]).unwrap();
        set_file_age_days(&f, 60);

        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                min_age_days: 0,
                min_bytes: 0,
                force_rescan: true,
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        let cands = done["candidates"].as_array().unwrap();
        assert!(
            !cands.iter().any(|c| c["category"] == "temp_cache"
                && c["path"].as_str().unwrap_or("").contains("harness")),
            "repo/harness/cache must NOT be flagged as temp_cache: {:?}",
            cands
        );

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_zip_cd_savings_stored_text_vs_deflated_media() {
        let tmp = make_temp_dir("zip_cd_savings");
        let stored_zip = tmp.join("stored_text.zip");
        let text_payload = b"hello world repetitive log line\n".repeat(512);
        write_test_zip(&stored_zip, &[("notes.txt", 0, &text_payload)]);
        let stored_sz = fs::metadata(&stored_zip).unwrap().len();
        let (_s1, pct1, meas1) = estimate_file_savings(&stored_zip, stored_sz, "zip");
        assert!(meas1, "stored text zip should be measured");
        assert!(pct1 >= 30.0, "stored text zip expected >=30%, got {}", pct1);

        let media_zip = tmp.join("deflated_media.zip");
        let jpg_payload = vec![0xABu8; 16_384];
        write_test_zip(&media_zip, &[("photo.jpg", 8, &jpg_payload)]);
        let media_sz = fs::metadata(&media_zip).unwrap().len();
        let (_s2, pct2, meas2) = estimate_file_savings(&media_zip, media_sz, "zip");
        assert!(meas2, "deflated media zip should be measured");
        assert!(pct2 < MIN_SAVINGS_PCT, "deflated media zip expected <8%, got {}", pct2);

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_cold_file_lz_probe_repetitive_vs_random() {
        let tmp = make_temp_dir("lz_probe");
        let rep_path = tmp.join("repetitive.dat");
        let rep_data = b"STRUCTURED_RECORD_0001_ALPHA_BETA_GAMMA\n".repeat(2048);
        fs::write(&rep_path, &rep_data).unwrap();
        let (_s1, pct_rep, meas1) = estimate_file_savings(&rep_path, rep_data.len() as u64, "dat");
        assert!(meas1);
        assert!(pct_rep >= 50.0, "expected high savings for repetitive data, got {}", pct_rep);

        // Pseudo-random incompressible bytes (xorshift64)
        let mut x: u64 = 0x9e37_79b9_7f4a_7c15;
        let mut rand_data = Vec::with_capacity(65_536);
        for _ in 0..65_536 {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            rand_data.push((x & 0xFF) as u8);
        }
        let rand_path = tmp.join("random.dat");
        fs::write(&rand_path, &rand_data).unwrap();
        let (_s2, pct_rand, meas2) = estimate_file_savings(&rand_path, rand_data.len() as u64, "dat");
        assert!(meas2);
        assert!(pct_rand < MIN_SAVINGS_PCT, "expected near-0% for random data, got {}", pct_rand);

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_duplicate_cross_project_warning_and_keep_priority() {
        let tmp = make_temp_dir("dup_cross_proj");
        // Case 1: Documents (older) vs Downloads (newer) -> must keep Documents!
        let docs = tmp.join("Documents");
        let dls = tmp.join("Downloads");
        fs::create_dir_all(&docs).unwrap();
        fs::create_dir_all(&dls).unwrap();
        let doc_file = docs.join("report.pdf");
        let dl_file = dls.join("report.pdf");
        let payload1 = vec![0x42u8; 8192];
        fs::write(&doc_file, &payload1).unwrap();
        fs::write(&dl_file, &payload1).unwrap();
        set_file_age_days(&doc_file, 60); // older in Documents
        set_file_age_days(&dl_file, 1); // newer in Downloads

        // Case 2: Cross-project duplicates in proj_a (.git) vs proj_b (.git)
        let proj_a = tmp.join("proj_a");
        let proj_b = tmp.join("proj_b");
        fs::create_dir_all(proj_a.join(".git")).unwrap();
        fs::create_dir_all(proj_b.join(".git")).unwrap();
        let payload2 = vec![0x99u8; 9000];
        let fa = proj_a.join("shared.bin");
        let fb = proj_b.join("shared.bin");
        fs::write(&fa, &payload2).unwrap();
        fs::write(&fb, &payload2).unwrap();
        set_file_age_days(&fa, 10);
        set_file_age_days(&fb, 20);

        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                min_age_days: 0,
                min_bytes: 0,
                force_rescan: true,
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        let cands = done["candidates"].as_array().unwrap();

        let pdf_dup = cands
            .iter()
            .find(|c| c["category"] == "duplicate" && c["name"] == "report.pdf")
            .expect("report.pdf duplicate");
        assert!(
            pdf_dup["duplicate_keep_path"]
                .as_str()
                .unwrap_or("")
                .contains("Documents"),
            "must keep Documents copy over newer Downloads copy: {:?}",
            pdf_dup
        );
        assert!(
            pdf_dup["path"].as_str().unwrap_or("").contains("Downloads"),
            "Downloads copy should be the duplicate candidate: {:?}",
            pdf_dup
        );

        let proj_dup = cands
            .iter()
            .find(|c| c["category"] == "duplicate" && c["name"] == "shared.bin")
            .expect("cross-project duplicate");
        assert_eq!(proj_dup["safety_tier"], json!("review"));
        assert!(
            proj_dup["safety_reason"]
                .as_str()
                .unwrap_or("")
                .contains("another project"),
            "expected cross-project warning: {:?}",
            proj_dup
        );
        assert!(
            proj_dup["confidence_factors"]
                .as_array()
                .unwrap()
                .iter()
                .any(|f| f.as_str().unwrap_or("").contains("-22")),
            "expected -22 cross-project penalty in factors: {:?}",
            proj_dup
        );

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_downloads_non_installer_zip_not_delete_safe() {
        let tmp = make_temp_dir("dl_zip_installer");
        let dls = tmp.join("Downloads");
        fs::create_dir_all(&dls).unwrap();

        // Personal archive .zip in Downloads (no installer token) -> old_archive / repack_prism
        let vac_zip = dls.join("vacation.zip");
        let text_data = b"vacation diary entry repetitive text\n".repeat(400);
        write_test_zip(&vac_zip, &[("diary.txt", 0, &text_data)]);
        set_file_age_days(&vac_zip, 60);

        // Actual installer .exe in Downloads -> installer / delete_safe
        let setup_exe = dls.join("app-setup-x64.exe");
        fs::write(&setup_exe, vec![0x4Du8; 8192]).unwrap();
        set_file_age_days(&setup_exe, 60);

        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                min_age_days: 0,
                min_bytes: 0,
                force_rescan: true,
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        let cands = done["candidates"].as_array().unwrap();

        let vac_c = cands
            .iter()
            .find(|c| c["name"] == "vacation.zip")
            .expect("vacation.zip candidate");
        assert_eq!(vac_c["category"], json!("old_archive"));
        assert_eq!(vac_c["action_type"], json!("repack_prism"));

        let exe_c = cands
            .iter()
            .find(|c| c["name"] == "app-setup-x64.exe")
            .expect("app-setup-x64.exe candidate");
        assert_eq!(exe_c["category"], json!("installer"));
        assert_eq!(exe_c["action_type"], json!("delete_safe"));

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_high_trust_only_enforces_safe_and_confidence_80() {
        let tmp = make_temp_dir("ht_conf80");
        // High-trust old node_modules with manifest -> safe & confidence >= 80
        let nm = tmp.join("node_modules");
        fs::create_dir_all(&nm).unwrap();
        fs::write(tmp.join("package.json"), "{}").unwrap();
        let nm_f = nm.join("lib.js");
        fs::write(&nm_f, vec![b'x'; 8192]).unwrap();
        set_file_age_days(&nm_f, 120);

        // Safe but lower-confidence cold file (freshly created -> age 0, -25 -> confidence < 80)
        let cold = tmp.join("fresh_notes.txt");
        fs::write(&cold, b"hello world\n".repeat(1000)).unwrap();

        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                high_trust_only: true,
                min_age_days: 0,
                min_bytes: 0,
                force_rescan: true,
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        let cands = done["candidates"].as_array().unwrap();
        assert!(!cands.is_empty(), "expected at least node_modules");
        assert!(cands.iter().all(|c| {
            c["safety_tier"].as_str() == Some("safe") && c["confidence"].as_u64().unwrap_or(0) >= 80
        }));
        assert!(
            !cands.iter().any(|c| c["name"] == "fresh_notes.txt"),
            "low-confidence safe item must be filtered by high_trust_only"
        );

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_scan_cache_v2_rejects_v1_and_persists_measured() {
        assert_eq!(SCAN_CACHE_VERSION, 2);
        let tmp = make_temp_dir("cache_v2_test");
        let cache_file = tmp.join("scan_cache_v2.json");

        // Write a v1 cache payload -> loader must reject it and return fresh v2 default
        let v1_json = json!({
            "version": 1,
            "files": {
                "c:\\old.bin": {
                    "size": 1024,
                    "mtime": 1000,
                    "savings": [100, 10.0],
                    "cached_at": 1000
                }
            },
            "dirs": {},
            "snapshots": {}
        });
        fs::write(&cache_file, serde_json::to_vec(&v1_json).unwrap()).unwrap();
        let loaded_v1 = load_scan_cache_from_path(&cache_file);
        assert_eq!(loaded_v1.version, SCAN_CACHE_VERSION);
        assert!(loaded_v1.files.is_empty(), "v1 cache must be rejected");

        // Save a v2 cache with measured=true and reload -> must persist measured flag
        let now = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_secs();
        let mut v2 = ScanCacheData::default();
        v2.files.insert(
            "c:\\measured.dat".to_string(),
            CachedFileEntry {
                size: 4096,
                mtime: now,
                savings: Some((2048, 50.0, true)),
                partial_hash: None,
                full_hash: None,
                cached_at: now,
            },
        );
        save_scan_cache_to_path(&mut v2, &cache_file, now);
        let reloaded = load_scan_cache_from_path(&cache_file);
        assert_eq!(reloaded.version, 2);
        let entry = reloaded.files.get("c:\\measured.dat").expect("reloaded entry");
        assert_eq!(entry.savings, Some((2048, 50.0, true)));

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_downloads_portable_exe_downgraded_to_review() {
        let tmp = make_temp_dir("dl_portable_exe");
        let dl = tmp.join("Downloads");
        fs::create_dir_all(&dl).unwrap();

        let portable = dl.join("rclone.exe");
        fs::write(&portable, vec![0x11u8; 64 * 1024]).unwrap();
        set_file_age_days(&portable, 60);

        let setup = dl.join("app-setup-x64.exe");
        fs::write(&setup, vec![0x22u8; 64 * 1024]).unwrap();
        set_file_age_days(&setup, 60);

        let done = run_cold_scan_sync_with_prefs(
            &noop_emitter(),
            vec![tmp.to_string_lossy().to_string()],
            &ScanPrefs {
                min_age_days: 0,
                min_bytes: 0,
                force_rescan: true,
                ..ScanPrefs::default()
            },
            &AtomicBool::new(false),
        );
        let cands = done["candidates"].as_array().unwrap();
        let port_c = cands
            .iter()
            .find(|c| c["name"] == "rclone.exe")
            .expect("rclone.exe candidate");
        assert_eq!(port_c["safety_tier"], json!("review"));
        assert!(port_c["confidence"].as_u64().unwrap() < 60);
        let factors = port_c["confidence_factors"].as_array().unwrap();
        assert!(
            factors
                .iter()
                .any(|f| f.as_str().unwrap_or("").contains("No installer naming token")),
            "expected portable exe confidence penalty factor, got {:?}",
            factors
        );

        let setup_c = cands
            .iter()
            .find(|c| c["name"] == "app-setup-x64.exe")
            .expect("app-setup-x64.exe candidate");
        assert_eq!(setup_c["safety_tier"], json!("safe"));
        assert!(setup_c["confidence"].as_u64().unwrap() >= 70);

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_execute_recommended_actions_repack_zip_repacks_and_shrinks() {
        let Some(prism_exe) = find_prism_exe() else {
            return;
        };
        let tmp = make_temp_dir("repack_zip_action");
        let zip_path = tmp.join("sample_bundle.zip");
        // Build a valid deflated ZIP with multiple highly compressible files via Python zipfile
        let py_script = format!(
            "import zipfile; z=zipfile.ZipFile(r'{}','w',compression=zipfile.ZIP_DEFLATED,compresslevel=6); z.writestr('docs/a.xml', ('<item id=\"1\" name=\"alpha\"/>\\n'*4000)); z.writestr('docs/b.xml', ('<item id=\"1\" name=\"alpha\"/>\\n'*4000)); z.writestr('src/app.txt', ('PRISM repack test payload line 1234567890\\n'*3000)); z.writestr('raw/stored.txt', ('STORED_CHUNK_REPEAT_'*2000), compress_type=zipfile.ZIP_STORED); z.close()",
            zip_path.to_string_lossy()
        );
        let py_ok = new_command_no_window(Path::new("python"))
            .args(["-c", &py_script])
            .status()
            .map(|s| s.success())
            .unwrap_or(false);
        assert!(py_ok, "failed to create test zip");
        let orig_zip_len = fs::metadata(&zip_path).unwrap().len();
        assert!(orig_zip_len > 0);

        let task_state = Arc::new(Mutex::new(TaskState::default()));
        let items = vec![json!({
            "path": zip_path.to_string_lossy().to_string(),
            "action_type": "repack_prism",
            "name": "sample_bundle.zip"
        })];
        let res = execute_recommended_actions_inner(
            &task_state,
            &noop_emitter(),
            &items,
            5,
            false,
            false,
            Some(&prism_exe),
        );
        assert_eq!(res["ok"], json!(true), "repack failed: {}", res);
        let out_prism = tmp.join("sample_bundle.prism");
        assert!(out_prism.is_file(), "expected sample_bundle.prism");
        let new_len = fs::metadata(&out_prism).unwrap().len();
        assert!(
            new_len < orig_zip_len,
            "expected repacked prism ({}) < orig zip ({})",
            new_len,
            orig_zip_len
        );
        let ext_dir = tmp.join("ext");
        let d_ok = new_command_no_window(&prism_exe)
            .args([
                "d",
                out_prism.to_string_lossy().as_ref(),
                ext_dir.to_string_lossy().as_ref(),
                "-y",
            ])
            .status()
            .map(|s| s.success())
            .unwrap_or(false);
        assert!(d_ok, "failed to extract repacked prism");
        assert!(ext_dir.join("docs").join("a.xml").is_file());
        assert!(ext_dir.join("docs").join("b.xml").is_file());
        assert!(ext_dir.join("src").join("app.txt").is_file());
        assert!(ext_dir.join("raw").join("stored.txt").is_file());

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn test_compress_cold_guards_and_recycle_failed_flag() {
        if find_prism_exe().is_none() {
            let root = Path::new(env!("CARGO_MANIFEST_DIR")).join("..");
            if root.join("prism.exe").is_file() {
                let _ = std::env::set_current_dir(&root);
            }
        }
        let tmp = make_temp_dir("cold_guard");
        let src = tmp.join("big.txt");
        fs::write(&src, "compressible cold text ".repeat(2000)).unwrap();

        let ts = Arc::new(Mutex::new(TaskState::default()));
        ts.lock().unwrap().running = true;

        // Concurrency guard rejects when another task is running
        if find_prism_exe().is_some() {
            let r1 = compress_cold_items(
                ts.clone(),
                noop_emitter(),
                vec![json!([src.to_string_lossy().to_string()])],
            );
            assert_eq!(r1["ok"], json!(false), "{}", r1);
            assert!(r1["error"].as_str().unwrap_or("").contains("already running"));

            let r2 = compress_cold_together(
                ts.clone(),
                noop_emitter(),
                vec![json!([src.to_string_lossy().to_string()])],
            );
            assert_eq!(r2["ok"], json!(false), "{}", r2);
            assert!(r2["error"].as_str().unwrap_or("").contains("already running"));
        }

        // Release guard and test cancel_flag + task_start/task_done events
        ts.lock().unwrap().running = false;
        if find_prism_exe().is_some() {
            let ts_ev = ts.clone();
            let evs: Arc<Mutex<Vec<String>>> = Arc::new(Mutex::new(Vec::new()));
            let evs_c = evs.clone();
            let emit: EventEmitter = Arc::new(move |ev: &str, _| {
                evs_c.lock().unwrap().push(ev.to_string());
                if ev == "task_start" {
                    ts_ev.lock().unwrap().cancel_flag.store(true, Ordering::SeqCst);
                }
            });
            let rc = compress_cold_items(
                ts.clone(),
                emit,
                vec![json!([src.to_string_lossy().to_string()]), json!(1), json!(false), json!(false)],
            );
            assert_eq!(rc["ok"], json!(false), "{}", rc);
            assert_eq!(rc["cancelled"], json!(true), "{}", rc);
            assert!(!ts.lock().unwrap().running);
            let seen = evs.lock().unwrap().clone();
            assert!(seen.contains(&"task_start".to_string()), "{:?}", seen);
            assert!(seen.contains(&"task_done".to_string()), "{:?}", seen);

            // Real compression with keep original emits task_start/task_progress/task_done and sets recycle_failed=false
            let evs2: Arc<Mutex<Vec<String>>> = Arc::new(Mutex::new(Vec::new()));
            let evs2_c = evs2.clone();
            let emit2: EventEmitter = Arc::new(move |ev: &str, _| {
                evs2_c.lock().unwrap().push(ev.to_string());
            });
            let r_ok = compress_cold_items(
                ts.clone(),
                emit2,
                vec![json!([src.to_string_lossy().to_string()]), json!(1), json!(false), json!(false)],
            );
            assert_eq!(r_ok["ok"], json!(true), "{}", r_ok);
            let item0 = &r_ok["results"][0];
            assert_eq!(item0["ok"], json!(true), "{}", r_ok);
            assert_eq!(item0["recycle_failed"], json!(false), "{}", r_ok);
            let seen2 = evs2.lock().unwrap().clone();
            assert!(seen2.contains(&"task_start".to_string()), "{:?}", seen2);
            assert!(seen2.contains(&"task_progress".to_string()), "{:?}", seen2);
            assert!(seen2.contains(&"task_done".to_string()), "{:?}", seen2);

            // Locked file (held open with FILE_SHARE_READ only, no FILE_SHARE_DELETE) forces delete failure -> recycle_failed=true
            let locked_src = tmp.join("locked.txt");
            fs::write(&locked_src, "compressible locked text ".repeat(2000)).unwrap();
            use std::os::windows::fs::OpenOptionsExt;
            let _lock_handle = OpenOptions::new().read(true).share_mode(1).open(&locked_src).unwrap();
            let r_lock = compress_cold_items(
                ts.clone(),
                noop_emitter(),
                vec![json!([locked_src.to_string_lossy().to_string()]), json!(1), json!(false), json!(true)],
            );
            assert_eq!(r_lock["ok"], json!(true), "{}", r_lock);
            let l0 = &r_lock["results"][0];
            assert_eq!(l0["ok"], json!(true), "{}", r_lock);
            assert_eq!(l0["recycle_failed"], json!(true), "locked file must report recycle_failed=true: {}", r_lock);
            drop(_lock_handle);
        }

        let _ = fs::remove_dir_all(&tmp);
    }
}
