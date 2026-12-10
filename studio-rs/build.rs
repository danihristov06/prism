use std::env;
use std::fs;
use std::path::PathBuf;

fn main() {
    println!("cargo:rerun-if-changed=build.rs");

    let out_dir = match env::var_os("OUT_DIR") {
        Some(v) => PathBuf::from(v),
        None => return,
    };

    // OUT_DIR is typically target/<profile>/build/<pkg>-<hash>/out
    let build_dir = match out_dir.parent().and_then(|p| p.parent()) {
        Some(p) => p.to_path_buf(),
        None => return,
    };
    let target_profile_dir = match build_dir.parent() {
        Some(p) => p.to_path_buf(),
        None => return,
    };

    let entries = match fs::read_dir(&build_dir) {
        Ok(e) => e,
        Err(_) => return,
    };

    for entry in entries.flatten() {
        let name = entry.file_name();
        let name_str = name.to_string_lossy();
        if !name_str.starts_with("webview2-com-sys-") {
            continue;
        }
        let candidate = entry.path().join("out").join("x64").join("WebView2Loader.dll");
        if candidate.is_file() {
            let dst = target_profile_dir.join("WebView2Loader.dll");
            let _ = fs::copy(&candidate, &dst);
            break;
        }
    }
}
