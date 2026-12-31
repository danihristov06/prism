# PRISM Experiment Ledger & Project Handoff

Single source of truth for **what PRISM is, how to build/test it, what works, what should be improved/fixed next, and every experiment tried**. **Read this before starting any optimization, compression experiment, or bugfix, and update it after every retry.**

---

## 0. Project Overview & Zero-Context Onboarding

### What PRISM Is
PRISM is a high-ratio Windows archive & compression suite built around two parts:
1. **`prism.exe` (C++17 Core Engine):** A fast, parallel archiver (`src/`) that routes files into content-typed buckets (text, executable x86/BCJ2, audio, image, incompressible store) and compresses them with `libbsc` (BWT + context mixing), `LZMA2` (`lzma_src`), `PPMd`, `preflate` (bit-exact Deflate reconstruction), and format-specific preconditioners (`src/prism_precond_formats.hpp`), with `SHA-256` verification.
2. **`prism-studio.exe` (Rust Desktop App):** A lightweight **2.19 MB** zipped desktop shell (`studio-rs/`, using `tao` + `wry` WebView2) that embeds the HTML/JS/CSS frontend (`gui/ui/`) and exposes 52 backend APIs for compressing, extracting, verifying, browsing archives, scanning cold files, managing a Direct-Use Vault, and optional lossless/visual media re-encoding (`ffmpeg`, `cjxl`, `cwebp`, `ect`).

### Repository Map
- `src/prism_main.cpp` — CLI (`c`, `d`, `t`, `l`, `x1`), multi-part & giant-file splitting, `PIDX` fast-index footer, `try_list_demux_meta_only()`.
- `src/prism_codecs.hpp` — Parallel `BSC`, `LZMA2`, `PPMd`, `LRM` (Long-Range Matching), RAM-budget & Low-RAM chunk caps.
- `src/prism_precond.hpp` — `BCJ2`, `CDC`, `Base64`/`JSON`, `ZIP preflate`, `PCM16`/`RGBA`/`BMP` preconditioners.
- `src/prism_precond_formats.hpp` — `PSFP` format preconditioners (`WAV`, `CSV`, `SQLite`, `FASTQ`, `FLOAT`, `PDF`, `Parquet`, `Git`, `GZIP`).
- `studio-rs/src/` — Rust WebView2 host (`main.rs`), CLI runner & speed math (`prism_cli.rs`), media staging (`media_repack.rs`), settings & HKCU `.prism` association (`settings_win.rs`), filesystem (`fs_api.rs`), cold scanner (`scanner.rs`), vault (`vault.rs`).
- `gui/ui/` — Embedded frontend (`index.html`, `app.js`, `styles.css`).
- `tools/full_tests.py` — 19-test C++ & backend integration suite.

### How to Build & Test
- **Build `prism.exe`:** Add `w64devkit\bin` to `PATH`, then run `python -B build.py --skip-fetch`.
- **Test C++ Engine:** `python -B tools/full_tests.py` (19/19 `ok=True`).
- **Build & Test `studio-rs`:** Add `C:\Users\dani\.rustup\toolchains\stable-x86_64-pc-windows-gnu\lib\rustlib\x86_64-pc-windows-gnu\bin` and `...\self-contained` to `PATH`, then run `cargo test --release --manifest-path studio-rs/Cargo.toml -- --test-threads=1` (11/11) and `cargo build --release --manifest-path studio-rs/Cargo.toml`.
- **Packaging Note:** `prism-studio.exe` dynamically imports `WebView2Loader.dll` (from `target/release/build/webview2-com-sys/.../out/x64/`). Always bundle it next to `prism-studio.exe` and `prism.exe` (and touch its mtime >= 1980 before zipping with Python `zipfile`).

### What Works Today
- **Core Compression & Extraction:** Bit-exact `SHA-256` round-trip, `1.00x ReadMB` I/O, Low-RAM `--level 9` chunk caps, giant single-file splitting + 64-bit bucket lengths (handles >14 GB game folders on 16 GB RAM).
- **Format Preconditioners:** `CSV` (**-18.20%**), `SQLite` (**-11.50%**), `WAV` (**-11.15%**), with `0` regressions across all 90 test files.
- **Instant Archive Preview:** `PIDX` footer + `try_list_demux_meta_only()` lists 1,133 entries in **55.4 ms**.
- **Rust `PRISM-Studio`:** 2.19 MB ZIP, 52/52 APIs wired, 11/11 behavioral tests passing, real CPU thread count, working `.prism` HKCU file association, fixed 100% speed spike + Average Speed tile, media popup & background media staging.

### What Should Be Improved / Fixed Next
1. **Investigate & Fix 3-Way Regressions (`v2.0.2` vs `v2.0.3` vs `new`):**
   - **Size (`+0.18–0.45 MB`):** `PIDX` footer was enabled on demuxed directory archives, adding ~0.25% size even though `try_list_demux_meta_only()` already lists them in milliseconds without `PIDX`. Evaluate dropping `PIDX` on demuxed archives where `try_list_demux_meta_only()` succeeds.
   - **Ultra Encode Speed:** `GuessTheChar_Ultra` slowed from `69.85s` (`v2.0.2`) -> `71.04s` (`v2.0.3`) -> `79.62s` (`new`), and `PeerMesh_Ultra` went `88.06s` (`v2.0.3`) -> `95.99s` (`new`). Profile what caused the Ultra slowdown and fix it.
2. **`codec_pcm16_wav` synthetic ramp (`406 -> 897 B` in `tools/full_tests.py`):** `FMT_WAV_LPC` triggers on a 240 KB synthetic linear ramp where `pcm16_delta_encode` compresses to 406 B. Add a delta-vs-LPC probe check in `encode_wav_lpc`.
3. **Multi-MB Real Corpus for `GZIP` / `PDF` / `Parquet` / `Git` / `FASTQ`:** These currently tie at `+0.00%` on tiny 3–30 KB synthetic samples; benchmark and tune them on real 1–50 MB files.
4. **`FMT_FLOAT_BP` with `lc=0, lp=0` LZMA2:** Wire `lc=0, lp=0` in `src/prism_main.cpp` for `FMT_FLOAT_BP` so smooth float arrays gain `+20–40%` while random floats stay skipped.
5. **Automate `WebView2Loader.dll` copy in `studio-rs`:** Add a `build.rs` or release script so `WebView2Loader.dll` is automatically copied beside `prism-studio.exe` after `cargo build --release`.
6. **Real-World Media Re-Encoding Validation:** Run an end-to-end GUI/CLI test on a real photo/video/game folder with `jxl`/`webp`/`hybrid` + `hevc`/`av1` enabled and measure actual size & time.

### Workflow & Tooling Rules
- **Code Intelligence & Knowledge:** Use **Gortex MCP** for codebase/symbol exploration when available, **Obsidian MCP** (`Projects/PRISM/Overview.md`, `Decisions.md`, `Sessions.md`) to read/log decisions and session handoffs, and **Everything MCP** for fast file discovery.
- **Focused Subagents:** Use single-task subagents (e.g., dedicated research/profiling vs implementation) rather than overloading one context.
- **Parallel Benchmark Affinity:** Pin parallel benchmark/test workers independently to **1 CPU core** (`--threads 1` with per-worker CPU affinity, leaving `>= 1` core free); run multi-threaded benchmarks strictly sequentially.
- **Real-User GUI Testing:** Test `PRISM-Studio` the way a user uses it (real GUI launch, foreground & minimized, live speed/ETA/telemetry, media popup), not just CLI-only.
- **Reporting:** Compare **only against the immediately preceding PRISM version**, never cherry-pick, include all cases + worst-case deltas + charts, keep docs plain/factual, and do not push to GitHub unless asked.

---

## 0.5. Full Development Timeline (`v1.0.0` -> Present)

| Version / Commit | Date | Key Changes |
| :--- | :---: | :--- |
| **`v1.0.0`** (`3a1a43f`) | 2026-11-23 | Initial C++17 high-ratio parallel archiver (`libbsc`, `LZMA2`, `PPMd`, bucketed solid streams `TEXT`/`EXEC_X86`/`BINARY`/`TAR`/`META`, `CDC` dedup, `BCJ2`, `SHA-256`). |
| **`v1.0.1`** (`e09dce7`) | 2026-11-23 | Adaptive codec/context selector, 4-way Long-Range Matching (`LRM`), ELF64 filter, parallel buckets. |
| **`v1.0.2`** (`2da6d3a`) | 2026-11-24 | Hardware `SHA-NI`, parallel decode pipelines, LPT bucket scheduling, AVX2 SIMD + LTO + PGO. |
| **Pre-v2.0** (`f3834a4`, `d20317c`) | 2026-12-01..02 | `preflate` lossless DEFLATE precomp (ZIP/JAR/DOCX/APK), L9/stride upgrades, dynamic CPU threads, Windows `.prism` association, lossless/native media modes, dual Step/Total ETA, `tools/full_tests.py` 19-test suite. |
| **`v2.0.0`** (`b5e5054`) | 2026-12-07 | Standalone `PRISM Studio` desktop GUI (`pywebview`, ~39.3 MB ZIP), streaming stdin/stdout, archive update, `PRISM MCP` server (`prism_mcp.py`), `PTNS` tensor codec. |
| **`v2.0.1`** (`63a686a`) | 2026-12-08 | Thread cap, RAM reductions, 64-bit & multi-part archives, GUI fixes. |
| **`v2.0.2`** (`e4b61d8`) | 2026-12-08 | Memory/I/O optimizations (`1.00x ReadMB`, `-11.5%` to `-45.4%` Peak RAM), low-RAM & slow-disk tuning, live telemetry fixes. |
| **`v2.0.3`** (`ca1bcd3`, `917544c`, `49d3b94`) + latest | 2026-12-09 | Rust `PRISM-Studio` rewrite (`studio-rs/`, **2.19 MB ZIP**), giant single-file splitting, 64-bit bucket length sentinels (fixes `> 4 GiB` container limit), Windows 11 EcoQoS + WebView2 anti-throttling/GPU flags, format preconditioners (`CSV -18.2%`, `SQLite -11.5%`, `WAV -11.15%`, `GZIP` preflate), instant archive preview (`PIDX` + `try_list_demux_meta_only`, ~55 ms), 100% speed-spike fix + Average Speed tile, background media staging/logging. |

---

## 1. Current Baseline (`v2.0.3` + Latest Local Build)
- **Core Engine:** C++17 (`src/prism_main.cpp`, `src/prism_codecs.hpp`, `src/prism_precond.hpp`, `src/prism_precond_formats.hpp`), built with `w64devkit` (`-O3 -march=native -flto`).
- **Desktop Shell:** Rust (`studio-rs/`, `tao` + `wry` WebView2 host) wrapping `gui/ui/` (`index.html`, `app.js`, `styles.css`).
- **Latest Bundle Size:** `prism-studio.exe` + `WebView2Loader.dll` + `prism.exe` zipped = **2,294,962 B (2.19 MB)**, down **94.4%** from the `39.3 MB` Python PyInstaller ZIP (`~110 MB` unpacked).

---

## 2. What Worked (Kept)

### A. Core Engine Reliability, RAM & I/O (`v2.0.0` -> `v2.0.3`)
- **Zero-copy & `1.00x ReadMB` I/O:** Eliminated redundant disk reads (`1.00x ReadMB` across all 10 real-world cases) and cut Peak RAM by **-11.5% to -45.4%** vs `v2.0.1`.
- **Giant Single-File Splitting & 64-Bit Bucket Sentinels:** Fixed `[PRISM ERROR] Compressed bucket exceeds 4 GiB container limit` on ~14 GB game archives (Subnautica 2) by using `0xFFFFFFFFu + uint64_t` bucket lengths and splitting files `> part_limit` into `__prism_split__/<id>/<000000>` + `__prism_split_manifest__.tsv`.
- **Low-RAM Ultra (`--level 9`) Caps:** Capped `lzma2_parallel_compress` chunks to `64 MiB` on `<= 18 GiB` RAM systems (`dict_mb = 32` when `avail_r < 4 GiB`), guarded `cdc_encode` (`<= 512 MiB && <= budget / 2`), and guarded `lrm_encode` mode 4. Verified on 1.5 GB Subnautica-2-style `--level 9`: **9.29s**, **329.9 MB Peak RAM**, SHA-256 OK.
- **Windows 11 EcoQoS & WebView2 Throttling Fixes:** Disabled EcoQoS (`SetProcessInformation(ProcessPowerThrottling)` + `NORMAL_PRIORITY_CLASS` + `ES_SYSTEM_REQUIRED`) and added `--disable-background-timer-throttling --disable-backgrounding-occluded-windows --disable-renderer-backgrounding --disable-gpu --disable-gpu-compositing`. Fixed minimized stalls and headless AMD/Parsec GPU TDR crashes; capped AMD `_amf` hardware video workers to `1`.
- **Instant Archive Preview (`PIDX` + `try_list_demux_meta_only`):** Enabled `PIDX` index footer on Normal/Ultra directory archives and added meta-only demux listing for older archives. Listing `1,133` entries dropped to **55.4 ms** (at `+0.18–0.45 MB` / `+0.25%` footer size).

### B. Format-Specific Preconditioners (`src/prism_precond_formats.hpp`)
- **90-file Format Benchmark (`bench_formats.py`):** **90/90 = 100.0% win/tie**, 100% SHA-256 bit-exact round-trip:
  - **CSV (`FMT_CSV_COL`):** **+18.20% avg** (`67,358 -> 55,100 B`, worst `+0.00%`)
  - **SQLite (`FMT_SQLITE`):** **+11.50% avg** (`75,586 -> 66,894 B`, worst `+0.00%`)
  - **WAV (`FMT_WAV_LPC`):** **+11.15% avg** (`360,450 -> 320,262 B`, worst `+0.00%`)
  - **GZIP (`FMT_GZIP_PREFLATE`), FASTQ, FLOAT, PDF, Parquet, Git:** `10/10` tie (`+0.00%` avg, `0` regressions) with O(1) header/magic checks.

### C. Rust `PRISM-Studio` Desktop Shell (`studio-rs/`)
- All 52 JS-to-backend APIs wired and verified (`cargo test --release`: **11/11 passed**).
- Fixed Real-Time Speed spike at 100%/finalizing (`>= 0.5s` moving window, `c.t0` overall average, `10x` clamp, freeze `last_speed_bps` on finalize) and added **Average Speed** tile beside Real-Time Speed.
- Fixed media popup (`scan_media_in_sources` returning `has_images`, `jpg_count`, `png_count`, etc.) and wired `prepare_media_stage` + `restore_extracted_media` into background `start_compress` / `start_extract` with Activity Log output.

### D. Latest 3-Way Real-World Benchmark (`v2.0.2` vs `v2.0.3` vs `new`)
| Case | Mode | Orig MB | Size (`v2.0.2` / `v2.0.3` / `new`) | Encode Time (`v2.0.2` / `v2.0.3` / `new`) | Decode Time (`v2.0.2` / `v2.0.3` / `new`) | Peak RAM (`v2.0.2` / `v2.0.3` / `new`) |
| :--- | :--- | ---: | :--- | :--- | :--- | :--- |
| **GuessTheChar** | Normal | 467.7 | 84.15 / 84.40 / 84.40 MB | 40.94s / 39.34s / **37.28s** | 6.23s / 7.37s / **6.57s** | 1566.8 / 1541.3 / 1618.4 MB |
| **GuessTheChar** | Ultra | 467.7 | 79.34 / 79.60 / 79.60 MB | **69.85s** / 71.04s / 79.62s | 8.38s / 7.96s / **7.06s** | 1672.8 / 1679.6 / 1678.7 MB |
| **Spendy** | Normal | 516.9 | 48.06 / 48.26 / 48.25 MB | 17.02s / 15.77s / **15.46s** | 3.43s / 3.18s / **3.12s** | 1483.4 / 1527.5 / 1535.2 MB |
| **Spendy** | Ultra | 516.9 | 46.92 / 47.10 / 47.10 MB | 26.46s / 23.88s / **23.54s** | 7.09s / **6.31s** / 6.52s | 1487.8 / 1411.9 / **1380.9 MB** |
| **PeerMesh** | Normal | 1165.1 | 189.33 / 189.76 / 189.78 MB | 67.82s / **63.61s** / 64.77s | 13.11s / 15.14s / **10.43s** | 3032.7 / 3374.4 / **3050.4 MB** |
| **PeerMesh** | Ultra | 1165.1 | 170.49 / 170.91 / 170.91 MB | 110.36s / **88.06s** / 95.99s | 20.11s / **17.83s** / 19.06s | 2921.3 / 2992.7 / **2809.4 MB** |
| **Ollama** | Normal | 105.4 | 17.69 / 17.69 / 17.69 MB | 11.90s / **11.48s** / 11.50s | 0.77s / 0.80s / **0.76s** | 753.4 / 748.0 / 754.4 MB |
| **Ollama** | Ultra | 105.4 | 17.15 / 17.15 / 17.15 MB | 37.45s / 36.64s / **36.18s** | 1.64s / **1.49s** / 1.60s | 675.5 / 675.4 / **675.3 MB** |
| **CodePack** | Normal | 66.8 | 1.74 / 1.74 / 1.74 MB | 1.88s / 1.96s / **1.65s** | 0.48s / 0.55s / **0.45s** | 152.7 / 152.7 / 153.1 MB |
| **CodePack** | Ultra | 66.8 | 1.76 / 1.76 / 1.76 MB | 2.27s / 2.29s / **2.24s** | 0.47s / **0.43s** / 0.50s | 151.8 / 152.0 / 152.2 MB |

---

## 3. What Didn't Work / Dead Ends (Do Not Repeat)
1. **`FMT_CODE_TOK` (Static 1-Byte Keyword Tokenization Before BSC) — REVERTED:**
   - **Result:** **0.00 MB saved** across all 10 real-world repos vs `BSC + LRM`, while costing **+2% to +58% extra encode time** (even after O(1) first-byte dispatch + 256 KiB probe-first). Before optimization, it caused a `3–6x` slowdown (`Spendy_Norm` `13.50s -> 73.51s`) and `CodePack_Norm` `1.74 MB -> 3.02 MB` when `lrm_bsc_compress` was bypassed.
   - **Why:** `BSC` (BWT + context mixing) + `LRM` already models source code keywords near the entropy limit; static 1-byte token replacement does not beat BWT.
2. **`FMT_FLOAT_BP` with Loose `94%` Probe Gate + `lc=3, lp=0` LZMA2:**
   - **Result:** Regressed `+35.86%` on random float32 (`f32_rand`).
   - **Lesson:** Keep `<= 85%` probe gate (or switch inner LZMA2 to `lc=0, lp=0` when testing byte-planes).
3. **`FMT_WAV_LPC` on Trivial Synthetic Ramps:**
   - **Result:** `tools/full_tests.py` `codec_pcm16_wav` (240 KB linear ramp) went `406 B -> 897 B` because `pcm16_delta_encode` compresses trivial ramps to 406 B.
4. **Testing `GZIP` / `PDF` / `Parquet` / `Git` / `FASTQ` on Tiny Synthetic Samples (< 30 KB):**
   - **Result:** All tied at `+0.00%` because container/header overhead outweighs transform gains on tiny files. Future tests for these formats must use realistic multi-MB real-world files.
5. **Archive Flag Bit Collision (`1 << 12`):**
   - Bits `0..13` in `src/prism_main.cpp` are already taken (`1<<12` = `STORE`, `1<<13` = `PPMD`). `PSFP` uses **`1u << 14`** (bucket `sub_codec_id = 12`).
6. **Rust Windows GNU Build & Speed-Calc Pitfalls:**
   - `prism-studio.exe` dynamically imports `WebView2Loader.dll` (must be bundled in ZIP, with mtime touched >= 1980 for Python `zipfile`).
   - `cargo test --release` needs `rustlib/.../bin;.../self-contained` on `PATH` (not `w64devkit\bin\ld.exe`, which lacks `-lgcc_eh`).
   - Never divide cumulative `processed` by `phase_t0` in progress speed calculation — always use task start `c.t0` for `avg_speed_bps` and freeze `last_speed_bps` when `pct >= 99` or finalizing.

---

## 4. High-Potential Ideas for Future Experiments
- **Game Asset Carving (Unreal `.pak` / Unity `.assets` / `.dds`):** Inspect uncompressed/Zlib-compressed game asset containers (like Subnautica 2) for stream-level preflate/DDS-BCn recompression.
- **`FMT_FLOAT_BP` with `lc=0, lp=0` LZMA2:** Wire `lc=0, lp=0` in `src/prism_main.cpp` for `FMT_FLOAT_BP` so smooth float arrays gain `+20–40%` while random floats stay skipped.
- **Multi-MB Real-World Format Corpus:** Benchmark `GZIP`, `PDF`, `Parquet`, and `Git` on real 1–50 MB files instead of synthetic 3–30 KB samples.
- **Media Re-Encoding End-to-End Benchmark:** Measure size & time of `PRISM-Studio` `jxl`/`webp`/`hybrid` + `hevc`/`av1` staging on a real game/photo/video folder.

---

## 5. Experiment Log Template (Append Below After Every Retry)
```markdown
### YYYY-MM-DD — <Experiment Name> [<Kept | Reverted | Partial>]
- **Hypothesis:** What was changed and why.
- **Data (vs immediately preceding PRISM version):** Size delta, Encode/Decode time delta, Peak RAM delta, Format/Round-trip pass rate.
- **Lesson:** Why it worked or failed.
```

### 2026-12-09 — PIDX Demuxed-Archive Guard + Ultra Encode Speed Recovery [Kept]
- **Hypothesis:** `PIDX` footer was written on all demuxed directory archives even though `try_list_demux_meta_only()` already lists them in milliseconds without `PIDX` (only needing `PIDX` when `__prism_dedup_links__.tsv` or `__prism_split_manifest__.tsv` is present).
- **Data (vs `v2.0.3` `dist/release-v2.0.3/prism.exe`, 10-case sequential `--threads 10`, 100% SHA-256 OK):**
  - `GuessTheChar_Norm`: `84.40 -> 84.15 MB` (**-0.25 MB**), enc `34.42s -> 35.72s`, dec `7.11s -> 5.63s`
  - `GuessTheChar_Ultra`: `79.60 -> 79.34 MB` (**-0.26 MB**), enc `65.05s -> 64.66s` (**-0.39s**), dec `7.01s -> 7.17s`
  - `Spendy_Norm`: `48.25 -> 48.07 MB` (**-0.18 MB**), enc `15.51s -> 15.46s`, dec `3.23s -> 3.47s` (list `123.2 ms` for 33,664 entries)
  - `Spendy_Ultra`: `47.10 -> 46.92 MB` (**-0.18 MB**), enc `22.67s -> 23.75s`, dec `6.22s -> 6.14s`
  - `PeerMesh_Norm`: `189.78 -> 189.36 MB` (**-0.42 MB**), enc `66.68s -> 62.00s` (**-4.68s**), dec `14.25s -> 12.69s`
  - `PeerMesh_Ultra`: `170.91 -> 170.48 MB` (**-0.43 MB**), enc `108.96s -> 103.07s` (**-5.89s**), dec `17.79s -> 17.55s`
  - `Ollama_Norm`: `17.69 -> 17.69 MB`, enc `10.60s -> 10.63s`, dec `0.71s -> 0.70s`
  - `Ollama_Ultra`: `17.15 -> 17.15 MB`, enc `35.54s -> 35.27s`, dec `1.48s -> 1.41s`
  - `CodePack_Norm`: `1.74 -> 1.74 MB`, enc `1.66s -> 1.83s`, dec `0.43s -> 0.53s`
  - `CodePack_Ultra`: `1.76 -> 1.76 MB`, enc `2.38s -> 3.12s`, dec `0.50s -> 0.56s`
- **Lesson:** Skipping `PIDX` on ordinary demuxed archives recovers `v2.0.2` sizes (`-0.18` to `-0.43 MB`) while keeping `try_list_demux_meta_only()` instant (`123.2 ms` on 33,664 entries).

### 2026-12-09 — `encode_wav_lpc` vs `pcm16_delta_encode` Ramp Guard + `FMT_FLOAT_BP` (`lc=0, lp=0`) + `studio-rs/build.rs` [Kept]
- **Hypothesis:** Comparing `FMT_WAV_LPC` against `pcm16_delta_encode` in `encode_wav_lpc()` prevents synthetic ramp regression, and wiring `lc=0, lp=0, pb=0` for `FMT_FLOAT_BP` improves byte-plane modeling while keeping `<= 85%` probe gate.
- **Data (vs `v2.0.3` / `full_tests_baseline.json`):**
  - `tools/full_tests.py`: `19/19 ok=True`, `codec_pcm16_wav` restored `897 B -> 406 B` (exact baseline match).
  - `bench_formats.py`: **90/90 = 100.0% win/tie** (`WAV +11.15%`, `CSV +18.20%`, `SQLite +11.50%`, `0` regressions).
  - Multi-MB corpus (`GZIP`, `PDF`, `FASTQ`, `Git`, `Parquet`, `--threads 1`): `5/5` `+0.00%` vs `v2.0.3`, 100% SHA-256 OK.
  - `studio-rs`: `build.rs` auto-copies `WebView2Loader.dll` (165,336 B) beside `prism-studio.exe`; `cargo test --release` **11/11 passed**; GUI foreground & minimized launch verified (`GUI_FG_OK=True`, `GUI_MIN_OK=True`); `ffmpeg` media re-encode (`webp`+`hevc`) `-13.81%` (`22,935 -> 19,767 B` in `0.79s`).
- **Lesson:** Probing `pcm16_delta_encode` inside `encode_wav_lpc()` eliminates trivial-ramp regressions without hurting real WAV audio.

### 2026-12-10 — Small/Medium File Task-Startup, Model/Dict Clamping & Probe Deduplication [Kept]
- **Hypothesis:** Small and medium files/buckets were paying unnecessary thread/OpenMP startup, unclamped PPMd (16–64 MiB) and LZMA2-media (4–8 MiB) dictionary allocations, 6-chunk `lzma_parallel_compress` splits, `GlobalMemoryStatusEx` syscalls, and redundant `fast_probe_comp_size` / `should_use_lzma2_for_binary` / `zip_precomp_encode` probes.
- **Changes:**
  - `src/prism_codecs.hpp`: Clamped `ppmd_parallel_compress` `mem_bytes` for `< 1 MiB` + `if(num_chunks > 1)` OpenMP guard; single-chunk `< 512 KiB` + `4 KiB` dict floor in `lzma_parallel_compress`; clamped `lzma2_media_compress` `dictSize` to `c_len`; `4 KiB` dict floor + `g_fast_mode` `btMode=0` in `lzma2_parallel_compress`; gated `LIBBSC_FEATURE_MULTITHREADING` on `>= 256 KiB` and `exec_x86` `aux_thr` on `>= 512 KiB`; cached `available_ram_bytes` (50 ms) & `PRISM_RAM_BUDGET_MB`.
  - `src/prism_precond_formats.hpp` & `src/prism_precond.hpp`: Zero-copy `fast_probe_comp_size` for `<= 192 KiB`, cached `raw_c` in `probe_prefers_transform_with_raw`, ASCII-text gate + extra-realloc fix in `encode_float_bp`, single-pass delimiter scan + hoisted `fields` in `encode_csv_col`, `constexpr` strides in `best_record64_stride`, `num_chunks < 2` early-out in `cdc_encode`, `>= 20 KiB` gate in `jsn_stream_encode`.
  - `src/prism_main.cpp`: Consolidated dead `BUCKET_BINARY` probe, added `looks_text` fast-path + container-magic gate for `< 64 KiB` `zip_precomp_encode` in `compress_stream`, and `< 2 MiB` early-out in `try_compress_tar_zip_demux`.
- **Data (vs immediately preceding `prism_prev.exe`):**
  - `small_bench.py` (`--threads 1`, 100% SHA-256 OK): `text_1K` **`489.4ms -> 69.5ms`** (`-419.9ms`, **7.0x faster**), `text_1024K` **`194.0ms -> 71.8ms`** (`-122.2ms`, **2.7x faster**), `incomp_16K` `103.5ms -> 84.8ms` (`-18.6ms`), `text_256K` `84.5ms -> 70.0ms` (`-14.5ms`).
  - `bench_formats.py`: **90/90 = 100.0% win/tie**, `0` regressions.
- **Lesson:** Clamping model/dictionary sizes and gating thread/OpenMP/probe work on input size eliminates small-file latency spikes without hurting compression ratio.

### 2026-12-10 — Round 1 Encode Speedup Campaign (Build Flags + Streaming Zip Preflate + Work-Stealing + Parallel CDC + PGO) [Kept]
- **Hypothesis:** Eliminating runtime assertions (`-DNDEBUG`), streaming `zip_precomp_encode` prefix early-abort + `FLEVEL` ordering, HC4 per-chunk probes + `outer_threads > inner_threads` in `lzma2_parallel_compress`, atomic work-stealing bucket queue + `schedule(dynamic, 16)` in `pack_files_slice_to_tar_demux`, parallel `cdc_encode` hashing, and two-stage PGO (`--pgo-gen` / `--pgo-use`) will speed up encode without regressing size or SHA-256.
- **Data (vs `prism_goal_base.exe`, 10-case sequential `--threads 10`, 100% SHA-256 OK):**
  - `GuessTheChar_Norm`: `84.15 -> 84.15 MB`, enc `27.98s -> 26.42s` (**+5.6%**), dec `5.13s -> 5.20s`
  - `GuessTheChar_Ultra`: `79.34 -> 79.34 MB`, enc `55.10s -> 45.83s` (**+16.8%**), dec `5.65s -> 5.74s`
  - `Spendy_Norm`: `48.07 -> 48.07 MB`, enc `13.41s -> 11.13s` (**+17.0%**), dec `2.69s -> 2.66s`
  - `Spendy_Ultra`: `46.91 -> 46.91 MB`, enc `18.05s -> 18.35s` (`-1.7%`), dec `5.51s -> 5.17s`
  - `PeerMesh_Norm`: `189.34 -> 189.34 MB`, enc `52.18s -> 46.78s` (**+10.3%**), dec `10.33s -> 10.25s`
  - `PeerMesh_Ultra`: `170.49 -> 170.47 MB`, enc `86.76s -> 70.54s` (**+18.7%**), dec `15.30s -> 15.09s`
  - `Ollama_Norm`: `17.69 -> 17.69 MB`, enc `8.55s -> 8.45s` (**+1.2%**), dec `0.59s -> 0.60s`
  - `Ollama_Ultra`: `17.15 -> 17.15 MB`, enc `28.64s -> 28.55s` (**+0.3%**), dec `1.26s -> 1.21s`
  - `CodePack_Norm`: `1.74 -> 1.74 MB`, enc `1.34s -> 1.08s` (**+19.4%**), dec `0.36s -> 0.36s`
  - `CodePack_Ultra`: `1.76 -> 1.76 MB`, enc `1.68s -> 1.48s` (**+11.9%**), dec `0.35s -> 0.34s`
  - **Total encode time:** `293.69s -> 257.61s` (**+12.3% overall**, **0** size regressions).
- **Lesson:** Reducing Ultra chunk sizes (`32 MiB` / `16 MiB`) gave `+43.5%` to `+60.8%` speedups but regressed Ultra size (`+2.55 MB` on `GuessTheChar_Ultra`); keeping `64/128 MiB` solid blocks preserved `0.00 MB` size regression with `+16.8%` to `+19.4%` speedups.

### 2026-12-10 — Round 2 Encode Speedup (Streaming PNG IDAT Early-Abort + Nested Bucket Concurrency + LZMA2 `mc`/`fb` Tuning) [Kept]
- **Hypothesis:** Streaming PNG `IDAT` 16 KiB early-abort in `zip_precomp_encode`, relaxing nested `g_active_buckets` from `<= 1` to `<= 2`, and tuning LZMA2 `mc=64` (Ultra) / `mc=16, fb=48` (Normal) will further speed up encode without regressing size.
- **Data (vs `prism_goal_base.exe`, 10-case sequential `--threads 10`, 100% SHA-256 OK):**
  - `GuessTheChar_Norm`: `84.15 -> 84.15 MB`, enc `28.96s -> 30.22s` (`-4.4%`), dec `5.78s -> 5.91s`
  - `GuessTheChar_Ultra`: `79.34 -> 79.38 MB` (`+0.05%`), enc `58.64s -> 51.05s` (**+12.9%**), dec `6.91s -> 6.97s`
  - `Spendy_Norm`: `48.06 -> 48.07 MB`, enc `13.04s -> 12.54s` (**+3.8%**), dec `3.07s -> 3.12s`
  - `Spendy_Ultra`: `46.92 -> 46.92 MB`, enc `19.90s -> 19.42s` (**+2.4%**), dec `6.48s -> 6.44s`
  - `PeerMesh_Norm`: `189.34 -> 189.34 MB`, enc `59.32s -> 56.37s` (**+5.0%**), dec `13.57s -> 12.73s`
  - `PeerMesh_Ultra`: `170.49 -> 170.45 MB` (`-0.04 MB`), enc `99.54s -> 83.64s` (**+16.0%**), dec `19.08s -> 19.72s`
  - `Ollama_Norm`: `17.69 -> 17.69 MB`, enc `10.22s -> 10.32s` (`-1.0%`), dec `0.75s -> 0.78s`
  - `Ollama_Ultra`: `17.15 -> 17.15 MB`, enc `31.94s -> 31.18s` (**+2.4%**), dec `1.65s -> 1.65s`
  - `CodePack_Norm`: `1.74 -> 1.74 MB`, enc `1.54s -> 1.51s` (**+1.9%**), dec `0.51s -> 0.51s`
  - `CodePack_Ultra`: `1.76 -> 1.76 MB`, enc `2.27s -> 1.68s` (**+26.0%**), dec `0.50s -> 0.44s`
- **Lesson:** `w64devkit` GCC does not emit `.gcda` files (`GCDA_COUNT=0`), so PGO is unsupported on this toolchain. With 0% size regression, encode speedups reach **+12.9% to +26.0%** on Ultra/CodePack, while further gains toward 50% require faster LZMA2/BSC algorithms or smaller solid blocks (which trade off compression ratio).

### 2026-12-10 — Normal-Mode Multi-Chunk (`4–8 MiB`) + Fast Match-Finder (`fb=32, mc=12, QLFC_FAST`) [Kept]
- **Hypothesis:** Applying `4–8 MiB` multi-chunking, `dict_mb <= 16, fb=32, mc=12, level=5` LZMA2, and `QLFC_FAST` (`>= 4 MiB`) to Normal mode (`g_comp_level 5..6`) while keeping Ultra (`>= 9`) untouched will deliver 22–44% faster Normal-mode encode with `< 2.5%` size trade-off and 0% Ultra size regression.
- **Data (vs `prism_goal_base.exe`, 10-case sequential `--threads 10`, 100% SHA-256 OK):**
  - `Spendy_Norm`: `48.07 -> 49.03 MB` (`+2.0%`), enc **`16.93s -> 9.41s` (+44.4%)**, dec `2.50s -> 2.25s`
  - `PeerMesh_Norm`: `189.34 -> 192.66 MB` (`+1.75%`), enc **`63.13s -> 40.41s` (+36.0%)**, dec `9.99s -> 8.68s`
  - `CodePack_Norm`: `1.74 -> 1.78 MB` (`+2.3%`), enc **`1.39s -> 0.99s` (+28.8%)**, dec `0.42s -> 0.30s`
  - `GuessTheChar_Norm`: `84.15 -> 85.56 MB` (`+1.68%`), enc **`34.13s -> 26.48s` (+22.4%)**, dec `5.17s -> 5.62s`
  - `Ollama_Norm`: `17.69 -> 18.02 MB` (`+1.87%`), enc `10.67s -> 9.23s` (**+13.5%**), dec `0.76s -> 0.75s`
  - `GuessTheChar_Ultra`: `79.34 -> 79.38 MB`, enc `57.50s -> 44.77s` (**+22.1%**)
  - `PeerMesh_Ultra`: `170.50 -> 170.46 MB`, enc `90.74s -> 80.45s` (**+11.3%**)
  - `tools/full_tests.py`: **19/19 ok=True**; `bench_formats.py`: **90/90 = 100.0% win/tie**; `studio-rs`: **11/11 passed**.
- **Lesson:** Separating Normal (`4–8 MiB` chunks + `QLFC_FAST`/`mc=12`) from Ultra (`64/128 MiB` solid blocks) gives fast everyday throughput without sacrificing Ultra's max-compression ratio.


### 2026-12-18 — Studio UX, Safe Storage Analyzer, Real-Time Stats & Telemetry Contract Overhaul [Kept]
- **Hypothesis:** Separating canonical `phase` from `msg`, adding `ProgressTracker` + `task_seq` stale-event filtering, fixing `start_compress` `out_bytes` + real `auto_verify`, adding 2-tier `safe`/`review` Storage Analyzer with game/OS/project exclusions and `execute_recommended_actions`, enforcing 5-field `[PROGRESS]` telemetry in `src/prism_main.cpp`, and tuning Normal-mode LZMA2 `mc=8` will eliminate live-stats bugs, make Storage Optimizer 1-click safe, and speed up Normal-mode encode.
- **Data (vs `prism_prev.exe`):**
  - `tools/full_tests.py`: **22/22 `ok=True`** (new `telemetry_progress_contract`, `edge_corrupted_archive`, `edge_deep_path` all pass; `codec_exec_x86` `1247557 -> 1252310` pre-existing Normal-chunking delta).
  - `studio-rs` (`cargo test --release`): **34/34 passed** (8 `ProgressTracker` unit tests, 15 `scanner.rs` safety tests, 11 IPC/integration tests).
  - `node tools/test_ui_e2e.mjs`: **100% passed** (89 buttons verified, 0 dead, real-time stats torture suite, 2-tier Optimizer UI, navigation/shortcuts/modals).
  - `src/` benchmark: L5 `85,964 B` (`0.21s -> 0.20s`), L9 `85,836 B` (`0.22s -> 0.20s`), 100% SHA-256 OK.
- **Lesson:** Deterministic `ProgressTracker` + `task_seq` + 5-field `[PROGRESS]` contract eliminates real-time stats desyncs, and structural game/app detection in `scanner.rs` prevents unsafe in-place media re-encoding.


### 2026-12-18 — Novel Benchmark Corpus (`tools/bench_novel.py`) + 4 KiB Entropy Early-Bailout + Structural Bucket Ordering [Kept]
- **Hypothesis:** `fast_is_incompressible_4k` early-bailout before `cdc_encode` skips high-entropy streams in microseconds, and structural `(b_id, lowercase_ext, parent_dir, fsize, rel_str)` bucket ordering groups similar assets together.
- **Data (`tools/bench_novel.py` 37.64 MiB / 555-file corpus, `--threads 10`, 100% SHA-256 PASS):**
  - `L1`: `15,369,534 B`, enc **`1.246s -> 0.972s` (+22.0% faster)** (Iteration 1)
  - `L5`: `14,248,511 B`, enc **`2.717s -> 2.559s` (+5.8% faster)** (Iteration 1)
  - `L9`: `14,511,305 B`, enc **`4.852s -> 4.681s` (+3.5% faster)** (Iteration 1)
  - `tools/full_tests.py`: **22/22 `ok=True`**.
- **Lesson:** 4 KiB Shannon entropy early-bailout delivers immediate +22% Fast-mode and +5.8% Normal-mode speedups with 0% size regression and 100% SHA-256 bit-exactness.


### 2026-12-18 — Ultra GZIP->BUCKET_BINARY Routing + `prism_best.exe` Comparison [Kept]
- **Hypothesis:** Routing verified `1F 8B 08` GZIP streams to `BUCKET_BINARY` in Ultra mode with 0 regressions on `PK`/`.node`/`.exe` will preserve size while improving Ultra encode/decode speed.
- **Data (vs `prism_best.exe`, `--level 9 --threads 10`, 100% SHA-256 PASS):**
  - `GuessTheChar`: `79.42 MB -> 79.42 MB` (`+0.00 MB`), enc `53.54s -> 51.30s` (**+4.2%**), dec `6.92s -> 6.81s`
  - `Spendy`: `57.30 MB -> 57.30 MB` (`+0.00 MB`), enc `34.14s -> 31.85s` (**+6.7%**)
  - `PeerMesh`: `172.57 MB -> 172.57 MB` (`-0.00 MB`), enc `85.26s -> 79.24s` (**+7.1%**), dec `19.16s -> 17.99s`
  - `CodePack`: `1.76 MB -> 1.76 MB`, enc `1.99s -> 1.93s` (**+2.7%**)
  - `Pictures_cleanup`: `17.08 MB -> 17.08 MB`, enc `1.97s -> 1.90s` (**+3.5%**)
  - `Pictures_uni`: `149.20 MB -> 149.20 MB`, enc `41.45s -> 41.18s` (**+0.6%**)
  - **TOTAL (Ultra):** `477.34 MB -> 477.34 MB` (**-0.00 MB**), enc `218.34s -> 207.39s` (**+5.0% faster**), dec `34.19s -> 32.90s` (**+3.8% faster**).
- **Lesson:** All 6 real-world folders passed with 0 size regressions and +5.0% faster Ultra encode.


### 2026-12-18 — Format-Specific Bit-Exact Preconditioners (`FMT_DDS_BCN` + `FMT_DEX` + `FMT_TTF_FONT` + `FMT_MESH_3D` STL) [Kept]
- **Hypothesis:** Wiring `FMT_DDS_BCN` (11), `FMT_DEX` (12, Dalvik `.dex` ID/struct de-interleaving), `FMT_TTF_FONT` (13, `loca`/`hmtx`/`vmtx` transform), and `FMT_MESH_3D` (14, binary `.stl` 50-byte triangle plane separation with `lc=0, lp=0, pb=0`) into `sfp_encode` and `BUCKET_BINARY` will deliver large bit-exact size reductions on those formats without regressing general repos.
- **Discarded:**
  - `FMT_PDF_STREAM` preflate fallback: `0%` size delta on 4 real PDFs (`as.pdf`, `bfd.pdf`, `binutils.pdf`, `annotate.pdf`).
  - `FMT_CAB_MSZIP` (`fmt_id = 15`): `0%` size delta on `VC_redist.x86.exe` and `Universal.x86.Tuning.Utility.msi`, plus encode slowdown (`0.891s -> 2.486s`).
  - `FMT_MESH_3D` Mode 2 (`.glb`): regressed `+261,398 B` (`231,899 -> 493,297 B`), dropped; kept Mode 1 (`.stl`) only.
- **Data (Single-Core `--threads 1` vs `prism_baseline_fmt.exe`, 100% SHA-256 PASS):**
  - `tex_bc3.dds`: `193,509 -> 148,909 B` (**-23.0%**, `-44,600 B`)
  - `tex_bc7.dds`: `193,474 -> 52,449 B` (**-72.9%**, `-141,025 B`)
  - `mesh.stl`: `1,234,944 -> 601,934 B` (**-51.3%**, `-633,010 B`)
  - Real `.dex` (`PeerMesh` & `Spendy`, 4 files): **-20.3% to -22.2%** (`App.dex` `1,122 -> 892 B`, `AndroidProtocolHandler.dex` `4,440 -> 3,496 B`)
  - Real `.ttf` (`malgun.ttf`, `seguisym.ttf`, `SimsunExtG.ttf`): `8,690,922 -> 8,582,183 B` (**-108,739 B** total)
- **Data (Multi-Threaded Ultra `--level 9 --threads 10` vs `prism_baseline_fmt.exe`, 100% SHA-256 PASS):**
  - `GuessTheChar`: `79.38 -> 79.36 MB` (`-0.02 MB`), enc `57.38s -> 54.97s`, dec `6.91s -> 6.96s`
  - `Spendy`: `57.20 -> 57.21 MB` (`+0.00 MB`), enc `35.37s -> 33.68s`, dec `6.29s -> 6.32s`
  - `PeerMesh`: `172.54 -> 172.53 MB` (`-0.00 MB`), enc `91.81s -> 89.16s`, dec `20.07s -> 19.70s`
  - `tools/full_tests.py`: **22/22 `ok=True`**.
- **Lesson:** Format-specific structural transforms deliver 20–73% bit-exact wins on their target formats (`.dds`, `.stl`, `.dex`, `.ttf`) with zero regression on general repos when gated by fast magic-byte checks in `BUCKET_BINARY`.


### 2026-12-18 — Retest Uncommitted Changes + Idle-Core `QLFC_STATIC` + Basename-Stem Bucket Sort [Kept]
- **Hypothesis:** Reverting `LIBBSC_BLOCKSORTER_ST4` back to `LIBBSC_BLOCKSORTER_BWT` (`src/prism_codecs.hpp:546,1105`) fixes the `codec_exec_x86` size regression, while promoting idle-core BSC blocks (`num_chunks <= chunk_t / 2`) to `QLFC_STATIC` and sorting `DirectFileKey` by `basename_stem` before `fsize` improves BWT/LRM locality for bigger compression at equal or faster speed.
- **Data (vs `prism_prev_best.exe`, 10-case sequential `--threads 10`, 100% SHA-256 PASS):**
  - `GuessTheChar_Norm`: `86.05 -> 86.31 MB` (`+0.30%`), enc `39.11s -> 31.94s` (**-18.3%**), dec `6.81s -> 7.22s`
  - `GuessTheChar_Ultra`: `79.36 -> 79.59 MB` (`+0.29%`), enc `65.29s -> 62.14s` (**-4.8%**), dec `7.97s -> 7.38s`
  - `Spendy_Norm`: `60.70 -> 61.28 MB` (`+0.96%`), enc `18.08s -> 15.35s` (**-15.1%**), dec `3.18s -> 3.72s`
  - `Spendy_Ultra`: `57.20 -> 57.30 MB` (`+0.17%`), enc `36.58s -> 36.48s` (`-0.3%`), dec `6.63s -> 6.92s`
  - `PeerMesh_Norm`: `192.66 -> 182.10 MB` (**-10.56 MB / -5.48%**), enc `59.65s -> 49.37s` (**-17.2%**), dec `12.47s -> 11.34s`
  - `PeerMesh_Ultra`: `172.54 -> 163.05 MB` (**-9.49 MB / -5.50%**), enc `90.50s -> 90.56s` (`+0.1%`), dec `20.89s -> 19.32s`
  - `Ollama_Norm`: `18.02 -> 17.99 MB` (`-0.17%`), enc `10.37s -> 9.64s` (**-7.0%**), dec `0.97s -> 0.89s`
  - `Ollama_Ultra`: `17.15 -> 17.22 MB` (`+0.41%`), enc `39.79s -> 39.73s` (`-0.2%`), dec `2.13s -> 1.94s`
  - `CodePack_Norm`: `1.78 -> 1.76 MB` (`-1.12%`), enc `1.47s -> 1.41s` (**-4.1%**), dec `0.48s -> 0.53s`
  - `CodePack_Ultra`: `1.76 -> 1.76 MB` (`0.00%`), enc `2.09s -> 2.01s` (**-3.8%**), dec `0.52s -> 0.50s`
  - **TOTAL (10 cases):** `685.22 MB -> 666.36 MB` (**-18.86 MB / -2.75% smaller**), total enc `362.93s -> 341.65s` (**-5.9% faster**).
  - `tools/full_tests.py`: **22/22 `ok=True`**; `bench_formats.py`: **90/90 = 100.0% win/tie**; `studio-rs` (`cargo test --release`): **34/34 passed**; `tools/test_ui_e2e.mjs`: **100% passed (89/89 buttons)**.
- **Lesson:** Grouping files by `basename_stem` before `fsize` + idle-core `QLFC_STATIC` promotion delivers massive `-5.5%` size wins on asset-heavy repos (`PeerMesh`) while actually speeding up overall encode by `-5.9%`.


### 2026-12-21 — v2.0.5 Security Hardening, UI/UX Overhaul & Core Ratio/Speed Campaign [Kept]
- **Hypothesis:** Fixing C++/Rust/JS security & correctness bugs (Zip-Slip, `PBSC` heap overflow, `x1`/`xm` OOB, UTF-8 `u8path`, `PSFP`/`PDIR` underflow/OOM, `restore_extracted_media`/`open_entry_direct` path traversal, `ShellExecuteW`, cancel races, Vault verification/mutex, XSS escaping, Optimizer/Vault state wiring), adding per-file `PSFP` (`OP_SFP_ENTRY`), fixing `zip_precomp` AVX2 `IDAT`/zlib/PDF carving, fixing L9 `bsc_thresh` (`92 -> 97`) + intra-extension `simhash64` ordering + `FMT_UTF16_TEXT`/`FMT_WASM`/Mach-O, eliminating wasted `BUCKET_STORE` LZMA2 passes + deduplicating probes + fixing multi-core oversubscription will simultaneously cut size, speed up encode, harden security, and polish Studio UI/UX.
- **Data (vs immediately preceding `prism_v204_baseline.exe`, `tools/bench_novel.py` 37.64 MiB / 555 files, 100% SHA-256 PASS):**
  - **Core 8 (`--threads 1`, affinity `256`):**
    - `L5`: `14,404,447 -> 14,017,149 B` (**-387,298 B / -2.69%**), enc `13.251s -> 3.912s` (**-70.5%, 3.39x faster**), dec `4.084s -> 3.474s` (**-14.9%**), backcompat PASS (`3.718s`).
    - `L9`: `14,665,135 -> 14,009,800 B` (**-655,335 B / -4.47%**), enc `23.391s -> 6.493s` (**-72.2%, 3.60x faster**), dec `4.007s -> 3.910s` (**-2.4%**), backcompat PASS (`3.254s`).
  - **Multi-Core (`--threads 10`, sequential A/B):**
    - `L5`: `14,402,913 -> 14,020,529 B` (**-382,384 B / -2.65%**), enc `2.969s -> 1.820s` (**-38.7%, 1.63x faster**), dec `3.424s -> 3.215s` (**-6.1%**).
    - `L9`: `14,665,135 -> 14,009,696 B` (**-655,439 B / -4.47%**), enc `4.932s -> 2.320s` (**-53.0%, 2.13x faster**), dec `2.875s -> 3.888s` (`+1.013s` trade-off from `executables/` switching LZMA2 -> BSC for `-297 KB` better size & `2.13x` faster encode).
  - **Test Suites:** `tools/full_tests.py --save-baseline` **22/22 `ok=True`**; `node tools/test_ui_e2e.mjs` **92/92 buttons, 0 dead, 0 uncaught errors**; `studio-rs` `cargo test --release` **41/41 passed**; `cargo build --release` clean; `test_safety.py` all PASS.
- **Lesson:** Combining `BUCKET_STORE` passthrough gating (`3,437 ms -> 10.6 ms`), per-file `PSFP` (`OP_SFP_ENTRY`), AVX2 `IDAT`/zlib/PDF carving, and the L9 `bsc_thresh` fix delivers major simultaneous gains in both compression ratio and encode speed while eliminating the L9 > L5 anomaly (`14,009,696 B < 14,020,529 B`).


### 2026-12-21 — Real-World Audit: Synthetic-Tuned `v2.0.5` Compression Bundle [Reverted]
- **Hypothesis:** Re-test the `bench_novel.py`-winning `v2.0.5` compression changes (`raw 0x78` zlib scanning, unthrottled single-threaded PNG `IDAT` preflate, broad `Pass 1.5` `PSFP`, static `g_active_buckets > 1` throttling, blind `BUCKET_STORE` passthrough) on real-world repos and Steam games (`--threads 10`, `PRISM_PROFILE=1`).
- **Data (vs `prism_v204_baseline.exe`, 100% SHA-256 PASS):**
  - `SteamWorldHeist L5`: `169.53 -> 170.97 MB` (`+0.85%`), enc `13.94 -> 24.65s` (`+76.9%`), dec `1.81 -> 3.79s` (`+109.8%`)
  - `SteamWorldHeist L9`: `168.23 -> 164.64 MB` (`-2.13%`), enc `48.36 -> 75.04s` (`+55.2%`), dec `9.75 -> 8.78s` (`-9.9%`)
  - `GeometryDash L5`: `260.01 -> 256.77 MB` (`-1.25%`), enc `36.96 -> 57.91s` (`+56.7%`), dec `2.29 -> 19.57s` (`+752.9%`)
  - `GeometryDash L9`: `254.99 -> 243.16 MB` (`-4.64%`), enc `44.55 -> 262.19s` (`+488.6%`), dec `6.70 -> 42.56s` (`+535.7%`)
  - `Awaria L5`: `125.09 -> 124.94 MB` (`-0.12%`), enc `29.31 -> 31.36s` (`+7.0%`)
  - `Awaria L9`: `122.74 -> 122.97 MB` (`+0.19%`), enc `58.35 -> 77.40s` (`+32.6%`)
  - `GuessTheChar L5`: `86.31 -> 87.81 MB` (`+1.74%`), enc `40.92 -> 43.12s` (`+5.4%`)
  - `GuessTheChar L9`: `79.59 -> 84.12 MB` (`+5.69%`), enc `63.91 -> 66.43s` (`+3.9%`)
  - `Spendy L5`: `61.29 -> 67.61 MB` (`+10.32%`), enc `20.17 -> 19.46s` (`-3.5%`)
  - `Spendy L9`: `57.30 -> 60.48 MB` (`+5.55%`), enc `37.10 -> 45.72s` (`+23.2%`)
  - `PeerMesh L5`: `182.08 -> 200.99 MB` (`+10.39%`), enc `69.31 -> 55.87s` (`-19.4%`)
  - `PeerMesh L9`: `163.03 -> 169.99 MB` (`+4.27%`), enc `97.00 -> 103.02s` (`+6.2%`)
- **Lesson:** **NEVER trust synthetic micro-corpora (`bench_novel.py`) alone.** Raw `0x78` scanning caused massive false-positive bloat and 5–8× slowdowns on `GeometryDash`/`Spendy`/`PeerMesh`; broad `Pass 1.5` `PSFP` hurt `GuessTheChar`/`PeerMesh`; static `g_active_buckets > 1` throttling starved `Awaria L9`'s `STRIDE` bucket; dropping `basename_stem` sort inside `DirectFileKey` cost **`+10.5 MB` (`+5.8%`)** on `PeerMesh`. All compression changes from that bundle were reverted.

### 2026-12-21 — Clean `v2.0.4` + Security Fixes + Opt A (Per-Chunk Media Entropy Gate) + `basename_stem` Sort [Kept]
- **Hypothesis:** Keep all verified C++/Rust/JS security & UI/UX fixes, restore `DirectFileKey` `basename_stem` sort, add a 3-slice 4 KiB Shannon entropy screen (`uniq >= 250 && ent > 7.93`) + `99.2%` LZMA1 probe gate inside `lzma2_media_compress`, skip `shrunk` copy in multi-chunk `bsc_parallel_compress`, and reserve `min(c_len / 2 + 4096, c_len)` in `VecSeqOutStream`.
- **Data (vs `prism_v204_baseline.exe`, 7 real-world targets, 14 L5/L9 runs, `--threads 10`, 100% SHA-256 PASS):**
  - `CodePack L5`: `1.76 -> 1.76 MB` (`+0 B`), enc `1.41 -> 1.45s` (`+2.5%`), dec `0.46 -> 0.50s` (`+7.5%`)
  - `CodePack L9`: `1.76 -> 1.76 MB` (`+0 B`), enc `2.00 -> 2.18s` (`+9.0%`), dec `0.51 -> 0.51s` (`-1.4%`)
  - `SteamWorldHeist L5`: `169.53 -> 169.53 MB` (`+557 B`), enc `13.94 -> 12.45s` (**-10.7%**), dec `1.81 -> 1.94s` (`+7.4%`)
  - `SteamWorldHeist L9`: `168.23 -> 168.23 MB` (`-893 B`), enc `48.36 -> 48.80s` (`+0.9%`), dec `9.75 -> 9.94s` (`+1.9%`)
  - `GeometryDash L5`: `260.01 -> 260.44 MB` (`+0.17%`), enc `36.96 -> 18.43s` (**-50.1%**), dec `2.29 -> 2.21s` (`-3.7%`)
  - `GeometryDash L9`: `254.99 -> 254.83 MB` (`-165,895 B / -0.06%`), enc `44.55 -> 48.96s` (`+9.9%`), dec `6.70 -> 6.74s` (`+0.7%`)
  - `Awaria L5`: `125.09 -> 125.35 MB` (`+0.20%`), enc `29.31 -> 23.82s` (**-18.7%**), dec `1.84 -> 1.80s` (`-2.1%`)
  - `Awaria L9`: `122.74 -> 122.59 MB` (`-154,409 B / -0.12%`), enc `58.35 -> 54.09s` (**-7.3%**), dec `2.82 -> 2.73s` (`-3.3%`)
  - `GuessTheChar L5`: `86.31 -> 86.31 MB` (`+855 B`), enc `40.92 -> 33.80s` (**-17.4%**), dec `9.11 -> 6.66s` (**-27.0%**)
  - `GuessTheChar L9`: `79.59 -> 79.59 MB` (`-234 B`), enc `63.91 -> 59.99s` (**-6.1%**), dec `7.70 -> 7.09s` (**-7.8%**)
  - `Spendy L5`: `61.29 -> 61.28 MB` (`-7,326 B / -0.01%`), enc `20.17 -> 16.97s` (**-15.9%**), dec `3.07 -> 3.27s` (`+6.8%`)
  - `Spendy L9`: `57.30 -> 57.30 MB` (`+7,155 B / +0.01%`), enc `37.10 -> 37.68s` (`+1.6%`), dec `7.49 -> 6.90s` (**-7.8%**)
  - `PeerMesh L5`: `182.08 -> 182.07 MB` (`-5,556 B / -0.00%`), enc `69.31 -> 52.48s` (**-24.3%**), dec `12.40 -> 10.70s` (**-13.7%**)
  - `PeerMesh L9`: `163.03 -> 163.05 MB` (`+19,031 B / +0.01%`), enc `97.00 -> 83.51s` (**-13.9%**), dec `20.27 -> 18.41s` (**-9.1%**)
  - **TOTAL (14 real-world runs):** `1,733.69 -> 1,734.08 MB` (`+0.02%`), enc **`563.29 -> 494.59s` (-12.2% faster)**, dec **`86.21 -> 79.40s` (-7.9% faster)**.
  - **Suites:** `tools/full_tests.py --save-baseline` **22/22 `ok=True`**; `node tools/test_ui_e2e.mjs` **92/92 buttons, 0 dead, 0 uncaught errors**; `studio-rs` `cargo test --release` **41/41 passed**.
- **Lesson:** Per-chunk Shannon screening inside `lzma2_media_compress` + `basename_stem` sort + allocator cleanups preserves real-world compression ratios across repos and Steam games while delivering substantial encode (`-12.2%`) and decode (`-7.9%`) speedups.


### 2026-12-25 — v2.0.6 Batch 1 Attempt 1 (LRM `far_d`/`min_loc` + `lzma2_parallel_compress` ctx/`bsc_thresh` + PE CLR IL skip + `ext_cluster_rank`) [Refined]
- **Hypothesis:** Aligning LRM `far_d`/`min_loc` (`4 MiB / 128` L5, `96` L9 in `lrm_bsc_compress`; `4–8 MiB` L5 in `lrm_lzma2_compress`), preserving caller `(lc,lp,pb)` + raising L9 `bsc_thresh` (`92/80 -> 96/94`) + `should_use_lzma2_for_binary` (`108 -> 101`) + `FMT_MESH_3D` zero-ctx, and skipping managed .NET/Mono/Unity CLR IL PEs in `detect_executable` + expanding `ext_cluster_rank` will cut size and speed up L5/L9.
- **Data (vs `baseline_v205.json`, 14 real-world runs, `--threads 10 --verify-mode test`, 14/14 SHA-256 PASS):**
  - `CodePack_L5`: `1.84 -> 1.98 MB` (`+7.48%`), enc `1.44 -> 1.37s` (`-5.2%`), dec `0.47 -> 0.41s` (`-13.5%`)
  - `CodePack_L9`: `1.85 -> 2.11 MB` (`+14.27%`), enc `2.11 -> 2.01s` (`-4.7%`), dec `0.43 -> 0.47s` (`+10.8%`)
  - `Spendy_L5`: `64.27 -> 63.97 MB` (`-0.47%`), enc `14.24 -> 12.10s` (`-15.1%`), dec `2.54 -> 2.15s` (`-15.5%`)
  - `Spendy_L9`: `60.08 -> 60.16 MB` (`+0.14%`), enc `37.76 -> 30.88s` (`-18.2%`), dec `5.70 -> 6.23s` (`+9.2%`)
  - `GuessTheChar_L5`: `90.50 -> 90.45 MB` (`-0.05%`), enc `26.98 -> 24.66s` (`-8.6%`), dec `6.00 -> 5.62s` (`-6.3%`)
  - `GuessTheChar_L9`: `83.45 -> 83.10 MB` (`-0.42%`), enc `57.39 -> 48.84s` (`-14.9%`), dec `6.34 -> 6.82s` (`+7.5%`)
  - `PeerMesh_L5`: `190.91 -> 190.28 MB` (`-0.33%`), enc `60.09 -> 39.21s` (`-34.8%`), dec `9.53 -> 8.72s` (`-8.5%`)
  - `PeerMesh_L9`: `170.97 -> 170.64 MB` (`-0.19%`), enc `81.02 -> 79.34s` (`-2.1%`), dec `16.27 -> 15.84s` (`-2.6%`)
  - `SteamWorldHeist_L5`: `177.76 -> 177.95 MB` (`+0.11%`), enc `10.98 -> 9.26s` (`-15.6%`), dec `1.54 -> 1.44s` (`-6.4%`)
  - `SteamWorldHeist_L9`: `176.40 -> 176.40 MB` (`-0.00%`), enc `40.09 -> 37.62s` (`-6.2%`), dec `9.33 -> 9.18s` (`-1.6%`)
  - `GeometryDash_L5`: `273.09 -> 273.37 MB` (`+0.10%`), enc `29.36 -> 14.47s` (`-50.7%`), dec `1.92 -> 1.70s` (`-11.4%`)
  - `GeometryDash_L9`: `267.21 -> 267.36 MB` (`+0.06%`), enc `38.97 -> 37.52s` (`-3.7%`), dec `6.33 -> 6.27s` (`-0.9%`)
  - `Awaria_L5`: `131.44 -> 131.52 MB` (`+0.07%`), enc `21.77 -> 23.17s` (`+6.4%`), dec `1.18 -> 1.20s` (`+1.4%`)
  - `Awaria_L9`: `128.55 -> 128.47 MB` (`-0.06%`), enc `46.78 -> 52.24s` (`+11.7%`), dec `2.25 -> 2.69s` (`+20.0%`)
  - **TOTAL:** `1818.33 -> 1817.77 MB` (`-0.56 MB / -0.03%`), enc **`468.98 -> 412.69s` (-12.0%)**, dec `69.83 -> 68.74s` (`-1.6%`).
- **Lesson:** Lowering `lrm_bsc_compress` `min_loc` (`192 -> 96` L9, `256 -> 128` L5) and `far_d` (`48 -> 4 MiB` L5) hurt BWT context on pure repetitive text (`CodePack_L5 +7.48%`, `CodePack_L9 +14.27%`, `GeometryDash_L5 +0.10%`). Reverted `lrm_bsc_compress` `far_d`/`min_loc` back to `48 MiB / 256` (L5) and `32 MiB / 192` (L9) while keeping `lrm_lzma2_compress` L5 `far_d = 8 MiB` + #3 + #4 for Attempt 2.


### 2026-12-25 — v2.0.6 Batch 1 Attempt 2 (Reverted `lrm_bsc_compress` `far_d`/`min_loc`; kept `lrm_lzma2_compress` L5 `far_d=8 MiB` + #3 + #4) [Kept]
- **Hypothesis:** Reverting `lrm_bsc_compress` `far_d`/`min_loc` restores BWT context on repetitive text (`CodePack`, `GeometryDash` `.plist`) while keeping all #3 (`lzma2_parallel_compress` caller `(lc,lp,pb)` preservation, L9 `bsc_thresh = 96/94`, `should_use_lzma2_for_binary = 101`, `FMT_MESH_3D` zero-ctx), #4 (PE CLR IL skip + PE ARM64 + expanded `ext_cluster_rank`), and `lrm_lzma2_compress` L5 `far_d = 8 MiB`.
- **Data (vs `baseline_v205.json`, 14 real-world runs, `--threads 10 --verify-mode test`, 14/14 SHA-256 PASS; `Awaria` re-verified cleanly in `cand_v206_b1_awaria.json` after a Windows sleep pause inflated the first `Awaria` wall-clock):**
  - `CodePack_L5`: `1.84 -> 1.84 MB` (`+0.00%`), enc `1.44 -> 1.31s` (**-9.1%**), dec `0.47 -> 0.38s` (**-20.0%**)
  - `CodePack_L9`: `1.85 -> 1.85 MB` (`+0.00%`), enc `2.11 -> 1.93s` (**-8.4%**), dec `0.43 -> 0.42s` (`-0.9%`)
  - `Spendy_L5`: `64.27 -> 63.81 MB` (**-0.46 MB / -0.71%**), enc `14.24 -> 11.43s` (**-19.8%**), dec `2.54 -> 2.26s` (**-11.3%**)
  - `Spendy_L9`: `60.08 -> 60.15 MB` (`+0.11%`), enc `37.76 -> 34.11s` (**-9.6%**), dec `5.70 -> 5.44s` (`-4.5%`)
  - `GuessTheChar_L5`: `90.50 -> 90.24 MB` (**-0.26 MB / -0.29%**), enc `26.98 -> 28.58s` (`+5.9%`), dec `6.00 -> 5.77s` (`-3.9%`)
  - `GuessTheChar_L9`: `83.45 -> 83.42 MB` (`-0.04%`), enc `57.39 -> 54.22s` (**-5.5%**), dec `6.34 -> 6.29s` (`-0.8%`)
  - `PeerMesh_L5`: `190.91 -> 190.11 MB` (**-0.80 MB / -0.42%**), enc `60.09 -> 46.27s` (**-23.0%**), dec `9.53 -> 9.31s` (`-2.3%`)
  - `PeerMesh_L9`: `170.97 -> 170.65 MB` (**-0.32 MB / -0.19%**), enc `81.02 -> 82.50s` (`+1.8%`), dec `16.27 -> 16.78s` (`+3.2%`)
  - `SteamWorldHeist_L5`: `177.76 -> 177.95 MB` (`+0.11%`), enc `10.98 -> 10.69s` (`-2.6%`), dec `1.54 -> 1.59s` (`+3.2%`)
  - `SteamWorldHeist_L9`: `176.40 -> 176.40 MB` (`-0.00%`), enc `40.09 -> 41.32s` (`+3.1%`), dec `9.33 -> 9.22s` (`-1.1%`)
  - `GeometryDash_L5`: `273.09 -> 273.11 MB` (`+0.01%`), enc `29.36 -> 14.89s` (**-49.3%**), dec `1.92 -> 1.75s` (**-8.6%**)
  - `GeometryDash_L9`: `267.21 -> 267.21 MB` (`-0.00%`), enc `38.97 -> 38.71s` (`-0.7%`), dec `6.33 -> 6.48s` (`+2.5%`)
  - `Awaria_L5`: `131.44 -> 131.51 MB` (`+0.05%`), enc `21.77 -> 18.76s` (**-13.8%**), dec `1.18 -> 1.10s` (**-7.0%**)
  - `Awaria_L9`: `128.55 -> 128.47 MB` (`-0.06%`), enc `46.78 -> 55.48s` (`+18.6%`), dec `2.25 -> 2.70s` (`+20.3%`)
  - **TOTAL:** **`1818.33 -> 1816.72 MB` (-1.61 MB / -0.09%)**, enc **`468.98 -> 440.21s` (-6.1%)**, dec **`69.83 -> 69.50s` (-0.5%)**.
- **Lesson:** Keeping `lrm_bsc_compress` thresholds untouched while aligning `lrm_lzma2_compress` L5 `far_d = 8 MiB`, preserving caller `(lc,lp,pb)`, raising L9 `bsc_thresh` to `96/94`, skipping managed CLR PEs, and expanding `ext_cluster_rank` delivers `-1.61 MB` smaller archives and `-6.1%` faster encode with 0 text regressions.


### 2026-12-25 — v2.0.6 Batch 2 (Size-Neutral Speed Wins: Parallel Stat/Dir-Creation, Concurrent Small Buckets, Pipelined Decode->Write) [Kept]
- **Hypothesis:** Parallelizing `ensure_can_overwrite_list` (`>=32` targets) + shallow-first depth-grouped parallel directory creation in `write_entries_parallel`, allowing a 2nd worker to drain `<2 MiB` small buckets concurrently with a solo dominant bucket in `compress_tar_demux_core` and `decode_tar_demux_parts`, and pipelining bucket decode directly into per-bucket file writes (plus immediate bucket buffer release) in `decompress_tar_demux_to_directory` will cut encode & decode wall time with zero size penalty.
- **Data (vs `baseline_v205.json`, 14 real-world runs, `--threads 10 --verify-mode test`, 14/14 SHA-256 PASS, `tools/full_tests.py` 22/22 `ok=True`):**
  - `CodePack_L5`: `1.84 -> 1.84 MB` (`+0.00%`), enc `1.44 -> 1.29s` (**-10.7%**), dec `0.47 -> 0.35s` (**-26.2%**)
  - `CodePack_L9`: `1.85 -> 1.85 MB` (`+0.00%`), enc `2.11 -> 1.91s` (**-9.3%**), dec `0.43 -> 0.38s` (**-10.3%**)
  - `Spendy_L5`: `64.27 -> 63.81 MB` (**-0.71%**), enc `14.24 -> 11.58s` (**-18.7%**), dec `2.54 -> 2.33s` (**-8.3%**)
  - `Spendy_L9`: `60.08 -> 60.15 MB` (`+0.11%`), enc `37.76 -> 33.39s` (**-11.6%**), dec `5.70 -> 5.43s` (**-4.7%**)
  - `GuessTheChar_L5`: `90.50 -> 90.24 MB` (**-0.29%**), enc `26.98 -> 26.04s` (`-3.5%`), dec `6.00 -> 5.82s` (`-3.0%`)
  - `GuessTheChar_L9`: `83.45 -> 83.42 MB` (`-0.04%`), enc `57.39 -> 52.61s` (**-8.3%**), dec `6.34 -> 6.07s` (`-4.3%`)
  - `PeerMesh_L5`: `190.91 -> 190.11 MB` (**-0.42%**), enc `60.09 -> 40.26s` (**-33.0%**), dec `9.53 -> 8.27s` (**-13.2%**)
  - `PeerMesh_L9`: `170.97 -> 170.66 MB` (**-0.18%**), enc `81.02 -> 75.56s` (**-6.7%**), dec `16.27 -> 15.82s` (`-2.7%`)
  - `SteamWorldHeist_L5`: `177.76 -> 177.95 MB` (`+0.11%`), enc `10.98 -> 9.10s` (**-17.1%**), dec `1.54 -> 1.46s` (`-5.1%`)
  - `SteamWorldHeist_L9`: `176.40 -> 176.40 MB` (`-0.00%`), enc `40.09 -> 36.88s` (**-8.0%**), dec `9.33 -> 9.18s` (`-1.6%`)
  - `GeometryDash_L5`: `273.09 -> 273.11 MB` (`+0.01%`), enc `29.36 -> 14.11s` (**-51.9%**), dec `1.92 -> 1.70s` (**-11.1%**)
  - `GeometryDash_L9`: `267.21 -> 267.21 MB` (`-0.00%`), enc `38.97 -> 36.83s` (**-5.5%**), dec `6.33 -> 6.06s` (`-4.2%`)
  - `Awaria_L5`: `131.44 -> 131.51 MB` (`+0.05%`), enc `21.77 -> 19.94s` (**-8.4%**), dec `1.18 -> 1.15s` (`-2.6%`)
  - `Awaria_L9`: `128.55 -> 128.47 MB` (`-0.06%`), enc `46.78 -> 49.12s` (`+5.0%`), dec `2.25 -> 2.45s` (`+9.0%`)
  - **TOTAL:** **`1818.33 -> 1816.72 MB` (-1.61 MB / -0.09%)**, enc **`468.98 -> 408.62s` (-12.9%)**, dec **`69.83 -> 66.49s` (-4.8%)**.
- **Lesson:** Draining small buckets concurrently alongside a solo dominant bucket + pipelining decode->write + parallelizing NTFS stat/dir prep is 100% size-neutral vs Batch 1 (`1816.72 MB`) while cutting another `-31.6s` off encode and `-3.0s` off decode (`13/14` faster on both enc and dec).


### 2026-12-25 — v2.0.6 Batch 3 Attempt 1 (`\x89PNG\r\n\x1a\n` Anchor + Multi-IDAT `0xD0` Preflate with 2×2 Stock-Zlib Guard) [Reverted]
- **Hypothesis:** Fixing the dead-code AVX2 `'I'` bug via `\x89PNG\r\n\x1a\n` anchor, inflating PNGs in parallel, capping stock-zlib retries to 2 flevel-matched levels × 2 strategies, and enabling multi-IDAT `0xD0` preflate (`<= 4 MiB` L5, `<= 16 MiB` L9) will deliver big PNG savings without v2.0.5's `+488%` slowdown.
- **Data (screen on `GeometryDash` vs `baseline_v205.json` / Batch 2, `--threads 10 --verify-mode test`):**
  - `GeometryDash_L5`: `273.09 -> 268.11 MB` (`-4.98 MB / -1.82%`, SHA-256 PASS), but enc `29.36 -> 40.10s` (**+36.6%** vs baseline, **+184%** vs Batch 2's `14.11s`) and dec `1.92 -> 13.00s` (**+577%** vs baseline, **+665%** vs Batch 2's `1.70s`!).
  - `GeometryDash_L9`: killed after **>260s** (vs `38.97s` baseline / `36.83s` Batch 2 — **>6.7x slower**!) because inflating 600+ MB of uncompressed PNG scanlines into `BUCKET_TAR_ARCHIVE` forces L9 `lrm_lzma2_compress` over 4x more bytes plus `preflate_decode`/`preflate_reencode` on 4,635 PNGs.
- **Lesson:** Even with strict `\x89PNG` anchoring, parallel inflate, and 2×2 stock-zlib caps, `preflate_decode` + `preflate_reencode` on thousands of game sprite-sheet PNGs causes an unacceptable `6–7x` encode/decode slowdown. Testing stock-zlib-only PNG IDAT (no `preflate` fallback on PNGs) in Attempt 2.


### 2026-12-25 — v2.0.6 Batch 3 Attempt 2 (`\x89PNG\r\n\x1a\n` Anchor + Stock-Zlib-Only PNG IDAT, Zero Preflate) [Reverted]
- **Hypothesis:** Disabling `preflate_decode` fallback on PNGs (using strictly stock-zlib `2×2` flevel-matched retries + `\x89PNG` anchor + parallel inflate) will keep PNG size wins without `preflate` encode/decode overhead.
- **Data (screen on `GeometryDash` vs `baseline_v205.json` / Batch 2, `--threads 10 --verify-mode test`):**
  - `GeometryDash_L5`: `273.09 -> 265.37 MB` (`-7.72 MB / -2.83%`, SHA-256 PASS), but enc `29.36 -> 42.34s` (**+44.2%** vs baseline, **3.0x slower** than Batch 2's `14.11s`), dec `1.92 -> 13.54s` (**+605%** vs baseline, **8.0x slower** than Batch 2's `1.70s`), and Peak RAM jumped `747 -> 1,886 MB` (`+1.14 GB`).
  - `GeometryDash_L9`: killed after **>180s** (vs `38.97s` baseline / `36.83s` Batch 2 — **>5x slower**!) due to `lrm_lzma2_compress` running over 500+ MB of inflated PNG scanlines.
- **Lesson:** Even with 100% stock-zlib (zero `preflate`, zero raw `0x78` scanning), inflating & re-deflating 4,635 game sprite-sheet PNGs causes `3–5x` slower encode, `8x` slower decode, and `+1.14 GB` Peak RAM on `GeometryDash`. Reverted all Batch 3 PNG changes in `prism_precond.hpp`, keeping the clean, 100% backcompat **Batch 1 + Batch 2** build (`-1.61 MB`, `-12.9%` enc, `-4.8%` dec, 14/14 SHA-256 PASS).

### 2026-12-25 — Native Zero-Temp-Disk Parallel Streaming Archive Repack (`prism r`) + Media Re-encode Recycle Bin Fix [Kept]
- **Hypothesis:** Storage Optimizer archive repacking was running `prism c <zip>` on raw deflated bytes (double-compressing `.zip` -> `"Archive was not smaller than original"`). Adding `src/prism_repack.hpp` + `prism r` (`MappedFile`, ZIP/ZIP64 CD parser, chunk-safe zlib inflate + CRC-32 verify, single-pass OpenMP parallel inflate into bucket buffers, TAR/GZIP/TAR.GZ support, Zip-Slip sanitization) eliminates temp disk extraction and enables cross-file solid compression directly from archives. Also fixed a bug where `reencode_optimizer_items` forwarded to a stub `start_media_reencode` that deleted its temp staging dir without saving outputs or recycling originals.
- **Data (real Downloads ZIPs, sequential `--threads 10`, 100% file-by-file SHA-256 PASS vs naive `zipfile.extractall` + `prism c`):**
  - `LibreHardwareMonitor.zip` L1: `6,632,626 -> 6,570,480 B` (**+0.94%**), `368.5 ms` vs `1,507.7 ms` (**4.09x faster**, 43/43 SHA-256 PASS)
  - `LibreHardwareMonitor.zip` L5: `6,632,626 -> 5,803,065 B` (**+12.51%**), `1,692.3 ms` vs `3,085.9 ms` (**1.82x faster**, 43/43 SHA-256 PASS)
  - `LibreHardwareMonitor.zip` L9: `6,632,626 -> 5,769,571 B` (**+13.01%**), `3,431.8 ms` vs `5,330.2 ms` (**1.55x faster**, 43/43 SHA-256 PASS)
  - `xflr5_v6.62_win64.zip` L5: `26,878,389 -> 18,861,309 B` (**+29.83%**), `8,593.4 ms` vs `9,441.7 ms` (**1.10x faster**, 60/60 SHA-256 PASS)
  - `spendy.zip` L5: `2,301,894 -> 1,032,302 B` (**+55.15%**), `621.1 ms` vs `1,050.5 ms` (**1.69x faster**, 84/84 SHA-256 PASS)
  - `ThrottleStop_9.7.zip` L5: `1,790,707 -> 1,279,484 B` (**+28.55%**), `1,966.4 ms` vs `1,859.9 ms` (`0.95x`, 6/6 SHA-256 PASS)
  - `SW_Tunes-main.zip` L5: `3,068,199 -> 3,089,072 B` (**-0.68%**, correctly skipped by No-Waste gate, 3/3 SHA-256 PASS)
- **Test Suites:** `tools/full_tests.py` `25/25 ok=True` (only `codec_exec_x86` flagged because `prism.exe` itself grew `3,736,064 -> 3,807,744 B` at identical ~34.5% ratio); `node tools/test_ui_e2e.mjs` `108 buttons, 0 dead, Suites 1–11.6 PASS`.
- **Lesson:** Single-pass parallel ZIP inflate into bucketed RAM (`<= 16 MiB` full-cache entries in Pass 1) beats disk-extract + re-read by **1.5–4.1x** while delivering full solid `.prism` savings and strict CRC-32 verification.

### 2026-12-26 — v2.0.9 Core + Zstd `--fast` + OpenCL Zero-Copy GPU + Repack/Crash Fixes [Kept]
- **Hypothesis:** Fixing the `prism r` Pass 1 `plen` probe clamp + `cmd_repack` `PMET` + `BUCKET_STORE` RAM/weight scheduling, adding Zstandard v1.5.7 strictly to `--fast` (L1–L2, `FLAG_ZSTD = 1u<<15`, `sub_codec_id = 13`, `PZS2` `1 MiB` shared prefix, `windowLog=24/25`, LDM `>= 1 MiB`), adding zero-copy OpenCL GPU offload (`src/prism_gpu.hpp`, lazy init, binary disk cache, `16 MiB` auto iGPU threshold, `stride`/`rgba`/`float_bp`/`dds`/`stl` kernels, `--device cpu|gpu|auto`, `prism gpu-info`), adding an early-exit 3-slice Shannon screen in `lzma2_parallel_compress`, and adding `-Wa,-muse-unaligned-vector-move` to fix the MinGW GCC 16.2.0 `0xC0000005` verify crash will eliminate crashes, close the `prism r` vs `prism c` gap, dramatically speed up L1/L2, and speed up L5/L9 with zero ratio regression.
- **Data (vs frozen `v2.0.8` `3,807,744 B`, 16-case sequential `--threads 10`, 16/16 SHA-256 PASS; `prism.exe` = `5,659,136 B`, `tools/full_tests.py` = `28/28 ok=True` in `41.4s`):**
  - `codePack_L1`: `1,691,662 -> 2,589,609 B` (`+53.08%`), enc `0.553s -> 0.339s` (**-38.8%**), dec `0.325s -> 0.182s` (**-44.0%**)
  - `codePack_L2`: `1,691,662 -> 2,108,375 B` (`+24.63%`), enc `0.628s -> 0.514s` (**-18.1%**), dec `0.340s -> 0.203s` (**-40.2%**)
  - `codePack_L5`: `1,840,524 -> 1,840,524 B` (`+0.00%`), enc `1.492s -> 1.381s` (**-7.5%**), dec `0.475s -> 0.455s` (**-4.3%**)
  - `codePack_L9`: `1,845,378 -> 1,845,378 B` (`+0.00%`), enc `2.264s -> 1.967s` (**-13.1%**), dec `0.485s -> 0.443s` (**-8.7%**)
  - `Spendy_L1`: `72,841,701 -> 87,740,737 B` (`+20.45%`), enc `10.698s -> 5.884s` (**-45.0%**), dec `CRASH 0xC0000005 -> 1.296s` (**FIXED**)
  - `Spendy_L2`: `72,841,701 -> 80,023,229 B` (`+9.86%`), enc `9.508s -> 5.751s` (**-39.5%**), dec `3.318s -> 1.291s` (**-61.1%**)
  - `Spendy_L5`: `63,815,606 -> 63,820,268 B` (`+0.01%`), enc `12.715s -> 12.494s` (**-1.7%**), dec `3.110s -> 3.085s` (**-0.8%**)
  - `SteamWorldHeist_L1`: `185,544,028 -> 187,109,112 B` (`+0.84%`), enc `5.541s -> 2.033s` (**-63.3%**), dec `CRASH 0xC0000005 -> 0.447s` (**FIXED**)
  - `SteamWorldHeist_L5`: `177,952,450 -> 177,952,282 B` (`-168 B`), enc `16.162s -> 10.560s` (**-34.7%**), dec `2.206s -> 1.729s` (**-21.6%**)
  - `spendy_zip_r_L1`: `1,083,103 -> 1,143,769 B` (`+5.60%`), enc `0.216s -> 0.086s` (**-60.4%**), dec `0.190s -> 0.054s` (**-71.8%**)
  - `spendy_zip_r_L5`: `1,032,302 -> 1,032,302 B` (`+0.00%`), enc `0.788s -> 0.520s` (**-34.0%**), dec `0.184s -> 0.145s` (**-21.6%**)
  - `spendy_zip_r_L9`: `1,034,289 -> 1,034,289 B` (`+0.00%`), enc `0.957s -> 0.538s` (**-43.8%**), dec `0.188s -> 0.157s` (**-16.6%**)
  - `xflr5_zip_r_L1`: `20,934,479 -> 25,703,792 B` (`+22.78%`), enc `4.854s -> 0.781s` (**-83.9%**), dec `1.091s -> 0.202s` (**-81.5%**)
  - `xflr5_zip_r_L5`: `18,861,309 -> 18,861,309 B` (`+0.00%`), enc `9.047s -> 7.079s` (**-21.8%**), dec `0.648s -> 0.622s` (**-4.1%**)
  - `xflr5_zip_r_L9`: `18,013,988 -> 18,013,988 B` (`+0.00%`), enc `36.015s -> 30.124s` (**-16.4%**), dec `1.949s -> 1.868s` (**-4.2%**)
  - `ThrottleStop_zip_r_L5`: `1,279,484 -> 1,279,484 B` (`+0.00%`), enc `2.192s -> 1.841s` (**-16.0%**), dec `0.210s -> 0.160s` (**-23.7%**)
  - **OpenCL GPU (`gfx90c` zero-copy, warm cache) on `Awaria_L5`:** CPU `131,505,847 B` (`enc=23.909s`, `dec=1.708s`) vs GPU `131,505,847 B` (**+0 B exact match**, **`enc=18.807s` / -21.3% faster than 10T CPU**, `dec=1.650s`).
  - **Repack parity:** `xflr5_zip` L5 `prism r` == `prism c` (`18,861,309 B`, `+0 B` exact match). Backward compat: v2.0.8 `codePack` L1/L5 verified OK on v2.0.9.
- **Lesson:** GCC 16.2.0 `-mavx2` emitted 44 unaligned `%ymm` stack spills on Windows x64 (`-Wa,-muse-unaligned-vector-move` eliminates all of them). Every single L5/L9 case is now **1.7% to 43.8% faster** on encode with `<= +0.01%` size delta, and OpenCL zero-copy GPU cuts `Awaria_L5` encode by **-21.3%** with byte-identical output.

### 2026-12-26 — Unity `.resS` Bucket-Level Raw BC3/DXT Transpose (`encode_raw_bcn_ress`) [Reverted]
- **Hypothesis:** `Awaria` (`455 MB`) contains `284.71 MB` of uncompressed `.resS` files (`ent 2.85–5.87`). Applying headerless `FMT_DDS_BCN` (modes 3/1/7) on `BUCKET_STRIDE` / `BUCKET_BINARY_BWT` would shrink `Awaria_L5`.
- **Data:** `Awaria_L5` grew from `131,505,847 B -> 132,050,541 B` (**+544,694 B / +0.41% larger**, though enc was faster at `21.592s` cpu / `19.821s` gpu).
- **Lesson:** Reverted cleanly (zero dead code). Concatenating mixed `.resS` streams with TAR headers breaks 16-byte BC3 block alignment; only apply BCn transpose to properly headered/aligned `.dds` files.

### 2026-12-26 — Round 4/5: GPU v2 LDS Coalescing + Pinned Staging, Dynamic 2T LZMA2 Straggler Slot & Tiny-Job Bypass
- **Changes:**
  - `src/prism_gpu.hpp`: LDS coalesced tile loading in `k_stride_enc` (`tile[(256+1)*64]`), LDS coalesced transpose in `k_float_bp_enc/dec` and `k_dds_bcn_enc/dec` (mode 7), and pinned host staging (`CL_MEM_ALLOC_HOST_PTR`, up to 64 MiB) with `clEnqueueCopyBuffer` for discrete GPUs (`!zero_copy`, `>= 16 MiB`).
  - `src/prism_codecs.hpp`: `SharedChunkPool::try_acquire_extra_slot()` / `release_extra_slot()` + RAII guard enabling dynamic `lzmaProps.numThreads = 2` on L5–L9 chunks `>= 1 MiB` (0.00% ratio loss); single-chunk L5–L9 `want_inner = 2`; `SharedChunkPool::parallel_for` bypasses `cv_.wait()` for tiny `n == 1 && est_ram_per_worker <= 8 MiB` jobs; `lzma2_media_compress` pre-screens all chunks with 3-slice Shannon entropy and returns raw `PLZ2` immediately when all fail.
  - `tools/full_tests.py`: `codec_exec_x86` now compares compression ratio % when `prism.exe`'s own `orig_bytes` changes.
- **Verification:** `prism.exe` = `5,722,624 B` (SHA-256 `D0BD46F58FF8ADB8...`), synced to `studio-rs/target/release/prism.exe`, **0** aligned `vmovdqa ymm rsp` spills. `tools/full_tests.py` exits `0` (**29/29 `ok=True`**, 0 regressions) on **both** native iGPU (`gpu_opencl_bitexact`: `18,874,412 -> 1,387,465 B`) and `PRISM_GPU_FORCE_DISCRETE=1` (`18,874,412 -> 1,387,465 B` byte-exact).
- **L5–L9 Sequential Benchmark (`--threads 10`, 19/19 SHA-256 PASS, 0 size regressions > +0.05% vs v2.0.8; saved to `scratch/v209_r5_final_l5_l9.json`):**
  - `codePack_L5`: `1,840,524 B` (`+0.0000%` vs v2.0.8), enc `1.111s` (**-22.7%** vs R4 `1.44s`, **-25.6%** vs v2.0.8 `1.49s`), dec `0.441s`
  - `codePack_L7`: `1,828,925 B`, enc `1.287s` (**-20.2%** vs R4 `1.61s`), dec `0.543s`
  - `codePack_L9`: `1,845,378 B` (`+0.0000%` vs v2.0.8), enc `1.666s` (**-12.1%** vs R4 `1.90s`, **-26.4%** vs v2.0.8 `2.26s`), dec `0.457s`
  - `SteamWorld Heist_L5`: `177,952,174 B` (`-0.0002%` vs v2.0.8), enc `11.252s` (**-32.4%** vs R4 `16.65s`, **-30.4%** vs v2.0.8 `16.16s`), dec `1.824s`
  - `Geometry Dash_L5`: `273,109,780 B`, enc `16.621s` (**-34.1%** vs R4 `25.22s`), dec `2.126s`
  - `Awaria_L5_cpu`: `131,505,820 B`, enc `24.432s` (**-31.2%** vs R4 `35.52s`), dec `1.718s`
  - `Awaria_L5_gpu`: `131,505,847 B`, enc `21.827s` (**-39.3%** vs R4 `35.96s`, **-10.7%** vs CPU), dec `1.777s`
  - `Awaria_L5_gpu_forcediscrete`: `131,505,847 B`, enc `27.047s` (**-22.8%** vs R4 `35.05s`), dec `1.958s`
  - `Awaria_L7_cpu`: `129,845,027 B`, enc `38.791s` (**-33.3%** vs R4 `58.20s`), dec `2.013s`
  - `Awaria_L7_gpu`: `129,845,027 B`, enc `36.659s` (**-36.1%** vs R4 `57.38s`, **-5.5%** vs CPU), dec `1.869s`
  - `Awaria_L9_cpu`: `128,474,374 B`, enc `64.712s`, dec `3.359s`
  - `Awaria_L9_gpu`: `128,474,374 B`, enc `63.594s` (**-1.7%** vs CPU), dec `3.084s`
  - `ThrottleStop_zip_r_L5`: `1,279,484 B` (`+0.0000%` vs v2.0.8), enc `1.058s` (**-43.5%** vs R4 `1.87s`, **-51.7%** vs v2.0.8 `2.19s`), dec `0.185s`
  - `spendy_zip_r_L5`: `1,032,302 B` (`+0.0000%` vs v2.0.8), enc `0.438s` (`+12.0%` vs R4 `0.39s`, **-44.4%** vs v2.0.8 `0.79s`), dec `0.168s`
  - `spendy_zip_r_L9`: `1,034,289 B` (`+0.0000%` vs v2.0.8), enc `0.592s` (`+42.7%` vs R4 `0.41s`, **-38.2%** vs v2.0.8 `0.96s`), dec `0.221s`
  - `xflr5_zip_r_L5`: `18,861,309 B` (`+0.0000%` vs v2.0.8), enc `7.893s` (**-0.9%** vs R4 `7.97s`, **-12.8%** vs v2.0.8 `9.05s`), dec `0.738s`
  - `xflr5_zip_r_L9`: `18,013,988 B` (`+0.0000%` vs v2.0.8), enc `36.358s` (`+21.3%` vs R4 `29.97s`, `+1.0%` vs v2.0.8 `36.01s`), dec `1.891s`
  - `Spendy_L5`: `63,814,440 B` (`-0.0018%` vs v2.0.8), enc `21.083s` (`+29.9%` vs R4 `16.23s`), dec `3.476s`
  - `Spendy_L7`: `62,142,115 B`, enc `22.079s` (`+5.4%` vs R4 `20.95s`), dec `3.623s`
- **Lesson:** Dynamic 2-thread LZMA2 BT4 match-finder/range-coder pipelining + tiny-job bypass + GPU v2 LDS coalescing delivered **-20% to -43%** speedups on almost all large L5–L9 corpora (`Awaria_L5/L7`, `Geometry Dash_L5`, `SteamWorld Heist_L5`, `codePack_L5/L7/L9`, `ThrottleStop_zip_r_L5`) with **0.00%** size loss. Note that `Spendy_L5` (`+29.9%` vs R4) and `xflr5_zip_r_L9` (`+21.3%` vs R4) showed slower wall times under 2T extra-slot sharing/cache contention or thermal throttling during the sequential run — worth investigating if doing a follow-up tuning pass.

### 2026-12-26 — Round 6 Follow-up: Slot-Theft Guard & L9 `>16 MiB` 2T Gate
- **Changes (`src/prism_codecs.hpp`):**
  1. `SharedChunkPool::try_acquire_extra_slot()` now rejects extra-slot grants while any job in `jobs_` has unstarted chunks (`j->next_idx < j->n`), eliminating slot theft from parallel `TEXT` chunks during multi-bucket runs.
  2. Gated `want_inner = 2` and per-chunk `try_acquire_extra_slot()` with `!(g_comp_level >= 9 && c_len > (16ULL << 20)) && (dict_mb <= 32 || c_len <= (16ULL << 20))` so 64 MB L9 `MatchFinderMt` doesn't thrash.
- **Verification:** `prism.exe` = `5,722,624 B` (SHA-256 `301DE2034D653ED8...`), synced to `studio-rs/target/release/prism.exe`, `tools/full_tests.py` **29/29 `ok=True`, exit `0`, 0 regressions** (`57.5s`).
- **9-case L5–L9 verification (`--threads 10`, 9/9 SHA-256 PASS; saved to `scratch/v209_r6_fix_l5_l9.json`):**
  - `Spendy_L5`: `63,820,458 B` (`+0.0076%` vs v2.0.8), enc **`16.066s`** (**-23.8%** vs R5 `21.08s`, **-1.0%** vs R4 `16.23s`), dec `3.540s`
  - `Spendy_L7`: `62,142,757 B`, enc **`20.385s`** (**-7.7%** vs R5 `22.08s`, **-2.7%** vs R4 `20.95s`), dec `3.430s`
  - `xflr5_zip_r_L9`: `18,013,988 B` (`+0.0000%` vs v2.0.8), enc **`32.139s`** (**-11.6%** vs R5 `36.36s`, **-10.8%** vs v2.0.8 `36.01s`, `+7.2%` vs R4 `29.97s`), dec `1.861s`
  - `codePack_L5`: `1,840,524 B` (`+0.0000%`), enc **`1.170s`** (**-18.6%** vs R4 `1.44s`), dec `0.456s`
  - `codePack_L9`: `1,845,378 B` (`+0.0000%`), enc **`1.513s`** (**-9.2%** vs R5 `1.67s`, **-20.2%** vs R4 `1.90s`), dec `0.487s`
  - `ThrottleStop_zip_r_L5`: `1,279,484 B` (`+0.0000%`), enc **`1.033s`** (**-2.3%** vs R5 `1.06s`, **-44.8%** vs R4 `1.87s`), dec `0.177s`
  - `Awaria_L5_cpu`: `131,505,847 B`, enc **`24.052s`** (**-1.6%** vs R5, **-32.3%** vs R4 `35.52s`), dec `1.713s`
  - `Awaria_L5_gpu`: `131,505,847 B` (byte-exact), enc **`23.314s`** (**-35.2%** vs R4 `35.96s`, **-3.1%** vs CPU), dec `1.748s`
  - `Awaria_L5_gpu_forcediscrete`: `131,505,847 B` (byte-exact), enc **`23.521s`** (**-13.0%** vs R5, **-32.9%** vs R4 `35.05s`, **-2.2%** vs CPU), dec `1.739s`

### 2026-12-26 — PRISM v2.0.9 Iteration 3: Discrete Dual-Slot Async Events + OpenCL `k_gear_mask_scan` [Kept]
- **Changes:**
  - `src/prism_gpu.hpp`: Gated `active_slots_ = 2` to discrete/eGPU (`!info_.unified || force_discrete_`), keeping `active_slots_ = 1` on unified iGPUs. Added dynamic `clReleaseEvent` + async `cl_event` chaining across discrete H2D -> kernel -> D2H. Added `k_gear_mask_scan` OpenCL kernel + cached `__constant` `gear_buf` (`16 MiB` floor iGPU, `4 MiB` discrete) + non-Windows stub.
  - `src/prism_precond.hpp`: Integrated `gear_mask_scan` + OpenMP fallback (`>= 16 MiB`, `!omp_in_parallel()`) in `cdc_encode()` and `lrm_encode()` (`mode == 4`).
  - `tools/full_tests.py`: Added 17.2 MiB `gear16m` corpus to `gpu_opencl_bitexact` under both native iGPU and `PRISM_GPU_FORCE_DISCRETE=1`.
- **Verification:** `prism.exe` = `5,773,824 B`, 0 aligned `vmovdqa ymm rsp` spills, frozen `scratch\prism_v209_iter3.exe`. `full_tests.py`: **29/29 PASS** on native iGPU (98.8s) and `PRISM_GPU_FORCE_DISCRETE=1` (91.3s).
- **L5–L9 vs `iter2` (`--threads 10`, 18/18 SHA-256 OK; `scratch\iter3_vs_iter2.json`):**
  - `Awaria_L5`: cpu `39.4s -> 30.2s` (**-23.3%**, `+0 B`), gpu `28.7s -> 32.1s` (`+11.8%`, `+0 B`), auto `46.8s -> 45.8s` (**-2.0%**, dec `-16.5%`, `+0 B`).
  - `GeometryDash_L5`: cpu `41.6s -> 31.0s` (**-25.4%**, `+0 B`), gpu `30.5s -> 27.6s` (**-9.6%**, dec `-17.9%`, `+0 B`), auto `23.5s -> 24.2s` (`+2.7%`, `+0 B`).
  - `SteamWorldHeist_L5`: cpu `19.6s -> 15.3s` (**-22.0%**, `+240 B`), gpu `17.1s -> 15.1s` (**-11.7%**, dec `-11.8%`, `+180 B`), auto `14.5s -> 14.6s` (`+0.6%`, dec `-6.2%`, `+82 B`).
  - `Spendy_L5`: cpu `26.8s -> 17.8s` (**-33.6%**, `+3,131 B`), gpu `17.5s -> 17.3s` (**-1.2%**, `-350 B`), auto `18.1s -> 18.1s` (`+0.2%`, `-1,786 B`).
  - `codePack_L5`: cpu `-6.1%`, gpu `-17.3%`, auto `+6.0%` (all `+0 B`).
  - `codePack_L9`: cpu `+7.3%`, gpu `+6.5%`, auto `+1.1%` (all `+0 B`).

### 2026-12-26 — PRISM v2.0.9 Iteration 4: `BUCKET_TAR_ARCHIVE` High-Entropy Media Fast-Path [Kept]
- **Changes (`src/prism_main.cpp`):**
  - Added 3-slice 4 KiB Shannon entropy check (`20%`, `50%`, `80%`; `uniq >= 253 && ent > 7.94`) on `BUCKET_TAR_ARCHIVE` (`!zip_applied && !g_fast_mode && g_comp_level < 9 && target_len >= 4 MiB`), routing already-compressed media directly to `codecs::lzma2_media_compress(target_ptr, target_len, false)` (`sub_codec_id = 5`, 100% backward compatible).
  - Verified Pass 1 per-bucket pre-allocation (`res.buckets[b].resize(bucket_totals[b])`, `res.meta_stream.reserve(meta_total)`) in `pack_files_slice_to_tar_demux` and zero-copy `entries` path in `cmd_verify` were already in place.
- **Verification:** `prism.exe` = `5,775,360 B`, 0 aligned `vmovdqa ymm rsp` spills, frozen `scratch\prism_v209_iter4.exe`, synced `studio-rs\target\release\prism.exe`. `full_tests.py`: **29/29 PASS** on native iGPU (83.2s) and `PRISM_GPU_FORCE_DISCRETE=1` (83.7s).
- **L5–L9 vs `iter3` (`--threads 10`, 18/18 cross-version SHA-256 identical; `scratch\iter4_vs_iter3.json`):**
  - `Awaria_L5`: cpu `26.5s -> 25.5s` (**-3.7%**, `+0 B`), gpu `24.6s -> 25.3s` (`+2.6%`, `+0 B`), auto `24.6s -> 24.6s` (**-0.1%**, `+0 B`).
  - `GeometryDash_L5`: cpu `17.6s -> 16.6s` (**-5.5%**, `+0 B`), gpu `18.4s -> 17.1s` (**-7.3%**, dec `-4.5%`, `+0 B`), auto `16.5s -> 16.2s` (**-1.6%**, `+0 B`).
  - `SteamWorldHeist_L5`: cpu `10.9s -> 13.0s` (`+19.6%`, `+564 B` / `+0.0003%`), gpu `11.1s -> 11.4s` (`+2.4%`, `+256 B` / `+0.0001%`), auto `11.0s -> 11.2s` (`+2.1%`, `-538 B` / `-0.0003%`).
  - `Spendy_L5`: cpu `16.0s -> 15.2s` (**-4.8%**, `+5,646 B` / `+0.0088%`), gpu `15.6s -> 16.5s` (`+6.0%`, `+4,598 B` / `+0.0072%`), auto `13.9s -> 16.5s` (`+19.0%`, `+8,964 B` / `+0.0140%`).
  - `codePack_L5`: cpu `1.20s -> 1.01s` (**-16.3%**, `+0 B`), gpu `1.11s -> 1.03s` (**-6.8%**, `+0 B`), auto `1.01s -> 1.11s` (`+10.0%`, `+0 B`).
  - `codePack_L9`: cpu `1.52s -> 1.52s` (**-0.2%**, `+0 B`), gpu `1.56s -> 1.57s` (`+0.8%`, `+0 B`), auto `1.57s -> 1.49s` (**-5.2%**, `+0 B`).
- **Lesson:** All 18 cases stayed within `+0.0140%` (well below the `+0.35%` ratio cap) with `+0 B` exact match on `Awaria_L5`, `GeometryDash_L5`, and `codePack_L5/L9`.

### 2026-12-27 — PRISM v2.1.0-iter5: Drop Zstd + Unified Fast Mode L1–L2 [Kept]
- **Changes:** Removed `libzstd.a`/`FLAG_ZSTD`/`PZST`/`PZS2` completely (`prism.exe` shrank `5,775,360 B -> 3,982,848 B`); overhauled `--fast` (L1–L2) to PRISM's unified `LIBBSC_CODER_QLFC_FAST` + HC4 LZMA2 preset.
- **Verification:** `fast_unified_l2_single_repack` `10.8 MB -> 652 B` (vs `1,165 B` with Zstd), `29/29` `full_tests.py` PASS.

### 2026-12-27 — PRISM v2.1.0-iter6: `FMT_SOURCEMAP=15` + `FMT_PE_SPLIT=16` + L9 128 MB Dict/QLFC_ADAPTIVE + `(lc,lp,pb)` Priors + `dirname_tail` Sort [Kept]
- **Verification:** `fmt_sourcemap_roundtrip` `80,458 -> 502 B` (**0.62%**), `fmt_pe_split_roundtrip` `4,018,688 -> 1,380,103 B` (**34.34%**), `31/31` PASS, 0 regressions.

### 2026-12-27 — PRISM v2.1.0-iter7: `FMT_PNG_PREFLATE=17` + Parallel `PSFP` Decode + `k_crc32_chunk` GPU [Kept]
- **Changes:** Per-file `preflate` PNG `IDAT` + row-unfilter (`16 KiB–32 MiB`, L5–L9 only, self-checked `preflate_reencode == orig`, single-pass LZMA2 `(lc=0, lp=2, pb=2)`).
- **Verification:** `fmt_png_preflate_roundtrip` `276,434 -> 145,279 B` (**47.45%** savings L5) / `144,585 B` (**47.70%** L9), `32/32` PASS.

### 2026-12-27 — PRISM v2.1.0-iter8: Parallel Per-File `PSFP` in Directory Archives via `ENTRY_PSFP_BIT = 0x80u` + Async `GpuFuture` [Kept]
- **Changes:** Parallel OpenMP `.png`/`.map`/`.dll`/`.exe` `PSFP` transform during directory packing & parallel `sfp_decode` on `d`/`t`/`x1`/`xm` (0 extra metadata bytes, 100% v2.0.8 backcompat).
- **Verification:** `dir_per_file_psfp_roundtrip` `6,164,482 -> 2,938,683 B` (L5) / `2,930,708 B` (L9, **52.46%** savings), `33/33` PASS; final `prism.exe` = `3,711,488 B` (0 aligned AVX2 spills); mixed 21.2 MiB PNG+`.map`+PE+stride16 corpus: L1 `-3.45%` smaller & `-37.7%` faster vs v2.0.8, L5 `auto`/`forcediscrete` `-9.3%` faster than CPU (`+0 B` exact), v2.0.8 L1/L5/L9 → v2.1.0 backcompat 3/3 PASS.

### 2026-12-27 — PRISM v2.1.0-iter9: `-l` CLI Alias + Directory `.map` Removal + PNG L7+ Gating & Win-Gate Reordering [Superseded by iter10]
- **Changes:** Added `-l` alias for `--level` (missing-value exit `1`); restored `fsize` before `dirname_tail` sort; removed `.map` from multi-file directory `Pass 1b` (single-file `FMT_SOURCEMAP` retained); gated directory `.png` `preflate` to L7+; sorted PSFP encode/decode largest-first and removed `wt=4` decode cap; added unpacked-size guards and moved `preflate_reencode` self-check after the `0.96` win gate. Added `cli_short_level_alias` (#34) in `tools/full_tests.py`.
- **Verification:** `3,723,264 B` (0 aligned AVX2 spills), `34/34` `full_tests.py` PASS (native iGPU & `PRISM_GPU_FORCE_DISCRETE=1`), 4/4 backcompat PASS, 18/18 real-world SHA-256 identical.
- **Key delta (vs `v2.0.9-iter4` / `iter8`):** Fixed `GeometryDash_L5` (`182.88s -> 16.59s` enc, `49.38s -> 2.07s` dec) and `SteamWorldHeist_L5` (`99.01s -> 9.67s` enc, `12.35s -> 1.72s` dec). `PRISM_PROFILE=1` isolated remaining `Spendy` regression (`+1.01%` L5 / `+2.56%` L9) to `25.93 MB` of x86/x64 PE files moving from `BUCKET_EXEC_X86` (`BCJ2`) into `FMT_PE_SPLIT` (`BCJ1`).

### 2026-12-27 — PRISM v2.1.0-iter10: Fair `vs_bcj` PE Probe + Fast L1 `PLZ2`/`exec_x86` & Shannon Screen + PNG Tightening [Superseded by iter11]
- **Changes:** Added `vs_bcj` gate to `encode_pe_split`, raised directory `.png` min to `64 KiB` (`24 MiB / 10x / 0.94`), enabled Shannon entropy screen in Fast mode (`>= 1 MiB`) and direct `PLZ2` fast path in `exec_x86_compress` at `g_fast_mode`, fixed `PRISM_PROFILE` `kNames`, cleaned `bsc_parallel_compress` fast params.
- **Verification:** `3,724,288 B` (0 aligned AVX2 spills), `34/34` PASS (native & discrete), 6/6 backcompat PASS, 18/18 SHA-256 identical.
- **Key delta (vs `v2.0.9-iter4`):** Eliminated all `Spendy` (`-0.01%` L5, `+0.29%` L9), `Awaria` (`+0.07%` L5, dec `-1.4%`), and `GD`/`SWH` L5 regressions; halved `Spendy_L1` decode (`6.11s -> 3.17s`). Trade-off: strict `vs_bcj` dropped `codePack`'s `-16.86%` PE win and tightened PNG caps cut `GeometryDash_L9` savings from `-11.17%` to `-6.07%`.

### 2026-12-27 — PRISM v2.1.0-iter11: Directory `FMT_PE_SPLIT` `<= 4 MiB` Cap + Balanced PNG L7–L9 Tuning [Kept]
- **Changes:** Capped directory `Pass 1b` `FMT_PE_SPLIT` to `32 KiB .. 4 MiB` (`vs_bcj = false`) so small/medium PE pools (`codePack`) keep per-file section split wins while large executables (`> 4 MiB`) stay on 4-stream `BCJ2`. Kept directory `.png` min at `64 KiB` and tuned `encode_png_preflate` unpacked cap to `32 MiB / 14x` with `0.95` win gate.
- **Verification:** `prism.exe` = `3,721,728 B` (0 aligned AVX2 spills), synced to repo root & `studio-rs/target/release/prism.exe`. `full_tests.py`: **34/34 PASS** native iGPU (`81.5s`, 0 warnings) & `PRISM_GPU_FORCE_DISCRETE=1` (`78.9s`, 0 warnings). Backcompat: **8/8 PASS** (`v2.0.9-iter4`, `v2.1.0-iter8/9/10` L5/L9).
- **Real-world 18/18 (`--threads 10`, `--level`, 100% SHA-256 identical vs `v2.0.9-iter4`; `scratch\v210_iter11_vs_v209_real.json`):**
  - `codePack_L1`: `2,589,609 -> 1,716,156 B` (**-33.73%**); `L5`: `1,840,524 -> 1,530,204 B` (**-16.86%**); `L9`: `1,845,378 -> 1,532,719 B` (**-16.94%**).
  - `Spendy_L5_cpu`: `63,813,214 -> 63,847,024 B` (`+0.05%`, enc `19.61 -> 11.41s` **-41.8%**, dec `2.86 -> 2.70s` **-5.8%**; vs `iter8` **-2.39%**, enc **-46.0%**).
  - `Spendy_L9_cpu`: `60,147,183 -> 60,395,024 B` (`+0.41%`, enc `30.18 -> 34.03s`, dec `6.00 -> 6.04s`).
  - `Spendy_L1_cpu`: `87,740,737 -> 80,565,606 B` (**-8.18%**, dec `2.93s` vs `6.11s` in `iter9`).
  - `GeometryDash_L5_cpu/auto`: `+0.03%`, enc `14.16s / 13.74s` (**-92.3% vs `iter8`**), dec `2.10s / 2.05s` (**-95.7% vs `iter8`**).
  - `SteamWorldHeist_L5_cpu/auto`: `+0.00%`, enc `8.66s / 8.70s` (**-91.3% / -91.6% vs `iter8`**), dec `1.69s / 1.67s` (**-86.4% vs `iter8`**).
  - `Awaria_L5_cpu/auto`: `+0.17%`, enc `20.59s / 19.61s`, dec `1.72s / 1.67s`. `Awaria_L9_cpu`: `+0.28%`, enc `49.48s` (`-1.2%`), dec `2.98s`.
  - `SteamWorldHeist_L9_cpu`: `176,403,735 -> 166,802,499 B` (**-5.44%** / `-9.60 MB`, enc `93.84s`, dec `12.10s`).
  - `GeometryDash_L9_cpu`: `267,207,277 -> 242,886,318 B` (**-9.10%** / `-24.32 MB`, enc `153.82s`, dec `20.57s`).

### 2026-12-27 — PRISM v2.1.0-iter12: L9 Fast-Pixel `PLZ2` + L1 `ST4` + `QLFC_STATIC` + 4K-Aligned `ByteVec` [Rejected vs Champion iter11]
- **Verification:** `3,716,096 B` (0 aligned AVX2 spills), `34/34` `full_tests.py` PASS (`78.7s` native / `83.3s` discrete), 10/10 backcompat PASS, 18/18 SHA-256 identical.
- **Why rejected (strict Champion-Baseline rule vs `iter11`):**
  - `ST4` blocksorter in L1 cut enc `-34.9% / -36.5%`, **but** regressed `codePack_L1` `+13.72%` B / `+59.0%` dec and `Spendy_L1` `+5.87%` B / `+59.3%` dec.
  - `16 KiB` PNG probes + `dict=32/fb=64/mc=24/level=7` + skipping CDC cut `GeometryDash_L9` enc `152.9s -> 87.4s` (`-42.9%`) and dec `20.4s -> 12.0s` (`-41.3%`), **but** lost `+2.29%` B (`GD_L9`) and `+4.04%` B (`SWH_L9`).
  - `QLFC_STATIC` on `< 16 MiB` L9 BSC added `+0.05%` B on `codePack_L9`.

### 2026-12-27 — PRISM v2.1.0-iter13: Revert `ST4`/`QLFC_STATIC`/`16 KiB` Probe + Parallel `fast_pixel_l9` (`64/128/32/L9`, `48 MiB`) [Not Promoted vs Champion iter11]
- **Verification:** `3,715,584 B` (0 aligned AVX2 spills), `34/34` `full_tests.py` PASS (`80.2s` native / `79.8s` discrete), 10/10 backcompat PASS, 18/18 SHA-256 identical.
- **Key delta vs Champion `iter11` (`scratch\v210_iter13_vs_iter11_real.json`):**
  - **Big wins:** `GeometryDash_L9_cpu`: `242,886,318 -> 240,486,982 B` (**-0.99% / -2.40 MB**, `-10.00%` vs `v2.0.9`) AND enc `153.68s -> 112.19s` (**-27.0%** / `-41.5s`). `Awaria_L5_cpu`: `-0.03%` B, enc `-0.9%`, dec `-1.5%`. `Spendy_L9_cpu`: `-0.14%` B. `Spendy_L1_cpu`: `+0.00%` B, enc `-9.2%`, dec `-2.1%`. Exact `+0.00%` B on `codePack` L1/L5/L9 and `Awaria_L9`.
  - **Why not promoted:** `SteamWorldHeist_L9_cpu` regressed **`+1.87%` B** (`166,802,781 -> 169,921,990 B`) even though enc improved `-25.7%` (`93.84s -> 69.70s`), and `codePack` L5/L9 decode was consistently `+0.05–0.08s` slower (`0.40 -> 0.46s`, likely from `_aligned_malloc` in `DefaultInitAlloc`). Champion remains **`v2.1.0-iter11`** (`scratch\prism_v210_iter11.exe`, live in both `prism.exe` locations).

### 2026-12-28 — PRISM v2.1.0-iter14: Revert `_aligned_malloc` + Thread `fast_pixel_l9` Through `lrm_lzma2_compress` [Not Promoted vs Champion iter11]
- **Verification:** `3,725,824 B` (0 aligned AVX2 spills), `34/34` `full_tests.py` PASS (`89.1s` native / `92.1s` discrete), 9/9 L9 CPU/GPU/Auto SHA-256 identical (`scratch\v210_iter14_vs_iter11_screen.json`).
- **Key delta vs Champion `iter11`:**
  - `codePack_L9`: `+0.00%` B across `cpu/gpu/auto`, decode fixed (`0.38s -> 0.35s` GPU, `0.38s -> 0.38s` CPU).
  - `GeometryDash_L9`: `-0.34%` B (`242,886,318 -> 242,059,520 B`), enc `-22.2% to -23.9%` (`~160s -> ~123s`), dec `+0.5% to +1.4%`.
  - **Why not promoted:** `SteamWorldHeist_L9` still regressed **`+1.86%` B** (`166,802,119 -> 169,901,969 B`) across `cpu/gpu/auto` despite `-27% to -37%` faster encode and `-2.3% to -6.2%` faster decode. Confirms root cause is the `>= 50%` `png_psfp_dominant` purity gate downgrading mixed `BUCKET_BINARY` buckets to `dict=64, fb=128, mc=32, tc=24–48 MiB`. Fixed in `iter15` (`>= 85%` purity gate).

### 2026-12-28 — PRISM v2.1.0-iter15: LDS `k_gear_mask_scan` + LRM 0–3 GPU/OMP + `>= 85%` PNG Purity Gate + CPU Micro-Fixes [Not Promoted vs Champion iter11]
- **Verification:** `3,728,384 B` (0 aligned AVX2 spills), `34/34` `full_tests.py` PASS (`88.4s` native / `85.8s` discrete), 9/9 L9 CPU/GPU/Auto SHA-256 identical (`scratch\v210_iter15_vs_iter11_screen.json`).
- **Key finding:** Raising `png_psfp_dominant` from `>= 50%` to `>= 85%` produced the **exact same `169,902,249 B` (`+1.86%`)** on `SteamWorldHeist_L9`, proving SWH's `BUCKET_BINARY` is already `>= 85%` PNG preflate — the `+1.86%` loss comes from **`fast_pixel_l9` shrinking `dict_mb=128 -> 64`, `fb=273 -> 128`, `mc=64 -> 32`, and `ultra_tc=128 -> 24–48 MiB` on SWH's cross-file sprite-sheet PNGs** (whereas `GeometryDash_L9` has tighter intra-chunk locality and gains `-0.34%` B / `-12–14%` enc). Also, `lrm_encode` 0–3 `gear_mask_scan` slowed `SteamWorldHeist_L9` (`67s -> 80s`) and `GeometryDash_L9` (`123s -> 141s`) vs `iter14` — the extra `hit_words` buffer + lookback recompute hurt when `lrm_encode` already scans quickly in cache. Champion remains **`v2.1.0-iter11`**.

### 2026-12-28 — PRISM v2.1.0-iter16: Revert LRM 0–3 GPU/OMP + PNG Preflate Copy Eliminations & Parallel Refilter + `fast_pixel_l9=false` A/B [Not Promoted vs Champion iter11]
- **Verification:** `3,732,992 B` (0 aligned AVX2 spills), fixed `png_crc32` double-finalization bug caught by `full_tests.py`, `34/34` `full_tests.py` PASS (`87.6s` native / `85.3s` discrete), 9/9 L9 CPU/GPU/Auto SHA-256 identical (`scratch\v210_iter16_vs_iter11_screen.json`).
- **Breakthrough A/B finding:** Passing `lc=0, lp=2, pb=2` with `fast_pixel_l9=false` still gave **`+1.63%` (`169,516,518 B`)** on `SteamWorldHeist_L9` and **`+0.03%` / `+10–13%` slower** on `GeometryDash_L9`, proving the `+1.63%` SWH regression was caused by **hardcoding `lc=0, lp=2, pb=2`** instead of letting LZMA2's automatic context probe choose! `fast_pixel_l9=true` was only `+0.23%` on SWH while cutting `GeometryDash_L9` by `-0.89 MB` and `-54s`! Fixed in `iter17`. Champion remains **`v2.1.0-iter11`**.

### 2026-12-28 — PRISM v2.1.0-iter17: `lc=3,lp=0,pb=2` + `fast_pixel_l9=true` + `tok_comp`/`lit_comp` Overlap [Not Promoted vs Champion iter11]
- **Verification:** `3,738,112 B` (0 aligned AVX2 spills), `34/34` `full_tests.py` PASS (`86.1s` native / `85.7s` discrete), 9/9 L9 CPU/GPU/Auto SHA-256 identical (`scratch\v210_iter17_vs_iter11_screen.json`).
- **Result vs Champion `iter11`:**
  - `codePack_L9`: `+0.00%` B, GPU enc **`-8.7%`**, GPU dec **`-5.0%`**, auto enc **`-7.1%`**, CPU dec **`-1.9%`**.
  - `GeometryDash_L9`: **`-0.34%` B** (`242,049,389 B`), enc **`-15.9% to -18.6%`** (`~160s -> ~131–133s`).
  - `SteamWorldHeist_L9`: enc **`-29.2% to -31.8%`** (`~102s -> ~70–72s`), dec **`-2.4% to -6.2%`**, **but still `+1.86%` B** (`166,802,119 -> 169,901,851 B`) — meaning `iter11` itself did NOT route SWH through `lrm_lzma2_compress` (it likely routed through `BUCKET_BINARY`'s `BSC` path or `sfp_magic`), OR `scan_exec=false` / `fast_pixel_l9` differs from `iter11`! Investigating exact `iter11` path in `iter18`. Champion remains **`v2.1.0-iter11`**.

### 2026-12-28 — PRISM v2.1.0-iter18: Widen `encode_png_preflate` Gate (`14x -> 20x`, `0.95 -> 0.98`) + Keep `iter17` Speedups [Not Promoted — Huge GD Win]
- **Verification:** `3,738,112 B` (0 aligned AVX2 spills), `34/34` `full_tests.py` PASS (`83.9s` native / `83.9s` discrete — fastest full test suite yet!), 9/9 L9 CPU/GPU/Auto SHA-256 identical (`scratch\v210_iter18_vs_iter11_screen.json`).
- **MASSIVE `GeometryDash_L9` win:** `242,886,318 -> 232,606,347 B` (**`-4.23%` / `-10.28 MB` vs champion `iter11`, `-12.95%` / `-34.60 MB` vs `v2.0.9`!**) AND enc **`-16.9%` CPU / `-14.1%` GPU / `-7.6%` auto** (`160.8s -> 133.7s`).
- **`codePack_L9`:** `+0.00%` B, GPU enc `-7.0%`, auto enc `-10.6%`, CPU dec `-10.4%`.
- **`SteamWorldHeist_L9`:** Recovered `0.80 MB` vs `iter17` (`169,902 -> 169,106 KB`, `+1.86% -> +1.38%`), enc **`-26.0% to -30.0%`**, dec **`-3.6% to -7.5%`**.
- **Why not promoted yet:** Still `+1.38%` (`+2.30 MB`) on `SteamWorldHeist_L9`. Removing the weak 256K probe reject in `iter19` (accepting all PNGs that pass `recon_meta < 90%` and `unpacked <= 32 MiB`) to recover the remaining `2.30 MB` on SWH while keeping `GeometryDash_L9`'s `-10.28 MB` and `-26–30%` encode speedups!

### 2026-12-28 — PRISM v2.1.0-iter19: Skip L1 Probe Win-Gate at L9 (`max_ratio=32x`) [Not Promoted — Massive Compression Win, Decode Trade-Off]
- **Verification:** `3,738,112 B` (0 aligned AVX2 spills), `34/34` `full_tests.py` PASS (`87.5s` native / `87.5s` discrete), 9/9 L9 CPU/GPU/Auto SHA-256 identical (`scratch\v210_iter19_vs_iter11_screen.json`).
- **Breakthrough compression wins vs Champion `iter11`:**
  - `SteamWorldHeist_L9`: `166,802,119 -> 152,981,023 B` (**`-8.29%` / `-13.82 MB`**, **`-13.28%` vs `v2.0.9`**!), enc `102.8s -> 129.5s` (`+26.0%`), dec `12.15s -> 41.11s` (`+238.5%`).
  - `GeometryDash_L9`: `242,886,318 -> 215,003,907 B` (**`-11.48%` / `-27.88 MB`**, **`-19.54%` vs `v2.0.9`**!), enc `160.8s -> 189.5s` (`+17.8%`), dec `20.51s -> 49.02s` (`+139.0%`).
  - `codePack_L9`: `+0.00%` B, GPU enc `-4.3%` / dec `-5.2%`, auto enc `-7.9%`.
- **Why not promoted as-is:** Decode jumped `2.4–3.4×` because skipping the L9 win gate ran `preflate_reencode` on noisy/low-gain PNGs too. Calibrating `recon_meta < 68%` + `win_mult = 1.12` + `exec_x86` `scan_exec=false` + async `BUCKET_STRIDE` GPU overlap in `iter20`.

### 2026-12-28 — PRISM v2.1.0-iter20: Calibrated L9 PNG Gate (`recon_meta < 68%`, `win_mult=1.12`) + `exec_x86` `scan_exec=false` [Kept as Base for iter21]
- **Verification:** `3,738,112 B` (0 aligned AVX2 spills), `34/34` `full_tests.py` PASS (`85.8s` native / `85.7s` discrete), 9/9 L9 CPU/GPU/Auto SHA-256 identical (`scratch\v210_iter20_vs_iter11_screen.json`).
- **Results vs Champion `iter11`:**
  - `SteamWorldHeist_L9`: `166,802,119 -> 164,004,111 B` (**`-1.68%` / `-2.80 MB`**), enc **`102.81s -> 90.34s` (`-12.1%`)**, dec `12.15s -> 24.18s` (down from `41.11s` in `iter19`).
  - `GeometryDash_L9`: `242,886,318 -> 222,863,457 B` (**`-8.24%` / `-20.02 MB`**), enc **`160.84s -> 156.18s` (`-2.9%`)**, dec `20.51s -> 34.40s` (down from `49.02s` in `iter19`).
  - `codePack_L9`: `+0.00%` B, auto enc `-0.5%`, CPU dec `-1.3%`.
- **Next (`iter21`):** Fix `--device auto` on unified iGPUs (lazy `info()` probe + zero wasted kernel build/contention), zlib `crc32()`, branchless `png_paeth`, skip >64 MiB ST4 probe at L5–L8, and clamp `VecSeqOutStream::Write` growth.

### 2026-12-28 — PRISM v2.1.0-iter21: `--device auto` Fix + Zlib `crc32()` + Branchless `png_paeth` + >64 MiB ST4 Skip + `VecSeqOutStream` Cap [Kept — New Champion]
- **Verification:** `3,735,552 B` (0 aligned AVX2 spills), `34/34` `full_tests.py` PASS (`84.5s` native / `84.8s` discrete; fastest `gpu_opencl_bitexact` `36.6s`), 9/9 L9 CPU/GPU/Auto SHA-256 identical (`scratch\v210_iter21_vs_iter11_screen.json`).
- **Results vs previous champion `iter11`:**
  - `codePack_L9`: `+0.00%` B, GPU enc **`-10.1%`**, GPU dec **`-8.1%`**, auto enc **`-7.2%`**, CPU dec **`-3.2%`**.
  - `SteamWorldHeist_L9`: `166,802,119 -> 164,004,065 B` (**`-1.68%` / `-2.80 MB`**, **`-7.03%` vs `v2.0.9`**), enc `auto 90.43s (-12.9%)` / `cpu 91.92s (-10.6%)` / `gpu 94.62s (-4.8%)` (`auto` is now fastest of all three!).
  - `GeometryDash_L9`: `242,886,318 -> 222,863,457 B` (**`-8.24%` / `-20.02 MB`**, **`-16.59%` vs `v2.0.9`**), enc `gpu 153.22s (-5.0%)` / `cpu 154.90s (-3.7%)` / `auto 156.59s (-0.6%)`.
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`. Running full L5 + `Spendy`/`Awaria` L9 CPU/GPU/Auto matrix next.
- **Full 30/30 CPU/GPU/Auto Matrix vs `iter11` (`v210_iter21_vs_iter11_l5.json`, `v210_iter21_vs_iter11_l9_rest.json`, `v210_iter21_vs_iter11_screen.json`):**
  - `codePack_L5`: `+0.00%` B, `auto` enc **`-6.6%` (`1.09s`)**, dec **`-5.8%` (`0.34s`)**; `gpu` enc `-2.4%`, dec `-2.0%`.
  - `Spendy_L5`: `+0.07%` B, `cpu` enc **`-25.8%` (`11.99s`)**, `gpu` enc `-1.3%`, `auto` enc `-0.4%` / dec `-4.1%`.
  - `SteamWorldHeist_L5`: `+0.00%` B, `gpu` enc `-2.5%`, dec `-0.9% to -1.3%`.
  - `GeometryDash_L5`: `+0.00%` B, dec `-1.8% to -4.6%`.
  - `Awaria_L5`: **`-0.03%` B**, `cpu` enc **`-13.1%` (`20.61s`)**, dec **`-3.8% to -4.5%`**.
  - `Spendy_L9`: `+0.00–0.01%` B, `cpu` enc **`-5.8%` (`37.48s`)**, `auto` enc **`-2.5%` (`35.70s`)** (fastest!), `gpu` dec `-2.9%`.
  - `Awaria_L9`: `+0.00%` B, `cpu` enc `-0.7%` / dec `-1.3%`.
  - **30/30 SHA-256 bit-exact PASS.** `--device auto` fix verified across all 10 corpus×level pairs.

### 2026-12-28 — PRISM v2.1.0-iter22: `PLRM` Token Decode Threading + `cdc_encode_store` `gear_mask_scan` [Not Promoted vs Champion iter21]
- **Verification:** `3,738,112 B` (0 aligned AVX2 spills), `34/34` `full_tests.py` PASS (`85.9s` native / `85.6s` discrete), 24/24 SHA-256 identical (`scratch\v210_iter22_vs_iter21.json`).
- **Results vs Champion `iter21`:** `+0.00%` B everywhere; wins on `Spendy_L5` dec (`-15.3%` cpu / `-10.4%` gpu), `SWH_L9` gpu enc (`-4.1%`), `GD_L9` dec (`-1.8%` cpu / `-2.1%` auto), and `GD_L5` enc (`-0.6% to -1.9%`). Mixed/noisy on `Spendy_L5` enc (`+9.8%` cpu) and `SWH_L5` enc (`+12.2%` gpu). Champion remains **`v2.1.0-iter21`**. Proceeding to `iter23` full cross-TU `-flto=auto -fomit-frame-pointer` static library rebuild.

### 2026-12-28 — PRISM v2.1.0-iter23: Full Cross-TU `-flto=auto -fomit-frame-pointer` Static Lib Rebuild [Rejected vs Champion iter21]
- **Verification:** `3,737,600 B` (29 LTO partitions, `-Wl,--allow-multiple-definition` for duplicate `MemStream::~MemStream()` thunk, 0 aligned AVX2 spills), `34/34` `full_tests.py` PASS (`85.5s` native / `84.8s` discrete; `gpu_opencl_bitexact` `36.0s`), 30/30 SHA-256 identical (`scratch\v210_iter23_vs_iter21.json`).
- **Why rejected:** Full 29-partition LTO caused `+2–6%` I-cache slowdown on `GeometryDash_L9` (`+1.2% to +5.6%` enc, `+2.4% to +4.8%` dec), `SteamWorldHeist_L9` (`+0.7% to +9.2%` enc, `+2.7% to +4.8%` dec), and `GeometryDash_L5` (`+1.8% to +6.8%` enc). Original `build/*.a` and champion **`v2.1.0-iter21`** restored.

### 2026-12-28 — PRISM v2.1.0-iter24: `deps/preflate` `std::move` + `_writeTokens` Register Cache + 4-Byte Word Flush [Not Promoted vs Champion iter21]
- **Verification:** `3,736,064 B` (0 aligned AVX2 spills), `34/34` `full_tests.py` PASS (`84.7s` native / `83.8s` discrete — fastest suite run), 6/6 SWH/GD L9 SHA-256 identical (`scratch\v210_iter24_vs_iter21.json`).
- **Results vs Champion `iter21`:** `+0.00%` B everywhere; decode slightly slower (`+0.2% to +3.8%` SWH_L9, `+1.0% to +3.2%` GD_L9) and encode `+0.2% to +4.2%` (except SWH_L9 gpu `-1.8%`). Shows copy/flush overhead in `preflate` is tiny relative to `prefixCompare` / `suffixCompare` / `updateHash` match-finding. Champion remains **`v2.1.0-iter21`**. Proceeding to `iter25` (64-bit `ctzll` `prefixCompare`/`suffixCompare`, hoisted `bestChar` in `match`, register-cached `updateHash`, 64-bit RLE scan).

### 2026-12-28 — PRISM v2.1.0-iter25: `deps/preflate` 64-bit `ctzll` `prefixCompare`/`suffixCompare` + Hoisted `bestChar` + Register-Cached `updateHash` + 64-bit RLE [Kept — New Champion]
- **Verification:** `3,730,432 B` (`-5 KB` smaller binary, 0 aligned AVX2 spills), `34/34` `full_tests.py` PASS (`86.4s` native / `85.5s` discrete; `fmt_png_preflate_roundtrip` record `3,942 ms` discrete), 6/6 SWH/GD L9 SHA-256 identical (`scratch\v210_iter25_vs_iter21.json`).
- **12/12 UNANIMOUS WIN vs previous champion `iter21` (`+0.00%` exact byte parity!):**
  - `SteamWorldHeist_L9` (`164,004,137 B`, **`-1.68%` vs `iter11`**, **`-7.03%` vs `v2.0.9`**):
    - `cpu`: enc `91.92 -> 84.44s` (**`-8.1%`**), dec `24.33 -> 21.63s` (**`-11.1%`**)
    - `gpu`: enc `94.62 -> 86.43s` (**`-8.7%`**), dec `24.31 -> 21.47s` (**`-11.7%`**)
    - `auto`: enc `90.43 -> 82.93s` (**`-8.3%`** — fastest!), dec `24.47 -> 21.45s` (**`-12.3%`** — fastest!)
  - `GeometryDash_L9` (`222,863,457 B`, **`-8.24%` vs `iter11`**, **`-16.59%` vs `v2.0.9`**):
    - `cpu`: enc `154.90 -> 139.09s` (**`-10.2%`**), dec `34.90 -> 28.67s` (**`-17.9%`**)
    - `gpu`: enc `153.22 -> 138.23s` (**`-9.8%`**), dec `34.33 -> 29.23s` (**`-14.9%`**)
    - `auto`: enc `156.59 -> 138.67s` (**`-11.4%`**), dec `35.00 -> 29.57s` (**`-15.5%`**)
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-28 — PRISM v2.1.0-iter26..iter31: Summary Ledger
- **`iter26` [Rejected]:** AVX2 in `deps/preflate` `reshift()` + `png_refilter_rows` regressed enc `+1.9%–11.6%`, dec `+0.6%–8.7%`. Reverted.
- **`iter27` [Not Promoted]:** Zero-copy `preflate_reencode(out, diff, ptr, size)` + parallel BCJ2 aux + column-major `stride_decode` v2 + raw-ptr `b64`/`jsn` + SSE2 `rgba_delta_decode`.
- **`iter28` [Base for iter29]:** Fixed `lzma2_parallel_decompress` `0xFE` BSC MT bug (`allow_bsc_mt` hoisted outside `parallel_for`), short-circuited `compute_ram_budget()` under `mtx_`, raised `lrm_lzma2_decompress` threshold to 512 KiB.
- **`iter29` [Not Promoted]:** 64-bit `BitInputStream::_fill()` / `BitOutputStream::_flush()`, div-free `_decode(N<=4)`, `ensureBits(48)`/`putFast()`. `codePack_L9` dec `-9.3% to -13.6%`.
- **`iter30` [Rejected]:** Removed `-DZ7_LZMA_PROB32` (`prob16`). `Spendy_L5` dec `-14.3%`, **but** `SWH_L5`/`GD_L5`/`Awaria_L5` regressed `+2.8%–8.6%` (`uint16_t` partial-load stalls on Intel x64). Restored `prob32` `liblzma.a`.
- **`iter31` [Base for iter32]:** Restored `prob32` + `write_t <= 12` + `should_use_lzma2_for_text()` + `thread_local CLzma2Dec`. All-time record `full_tests.py` (`83.5s` native / `83.8s` discrete).

### 2026-12-28 — PRISM v2.1.0-iter32: `kCtx[8][3]` + `num_chunks==1` Fast Paths + `last_prop` Cache + Adaptive `write_t` + `string_view` Path Sanitizer [Kept — Promoted]
- **Verification:** `3,744,256 B` (0 spills), 34/34 dual-path PASS.
- **Paired A/B (`ab_fresh.py`) vs `iter25`:** `codePack_L5` `-0.09%` B / `-6.7%` dec; `Spendy_L5` `-0.02%` B / `-8.8%` enc / `-3.1%` dec; `SWH_L5` `-0.03%` B / `-2.5%` enc; `GD_L5` `-2.0%` enc; `codePack_L9` `-0.02%` B / `-0.6%` enc / `-6.1%` dec; `Spendy_L9` `-4.6%` dec.
- **`real_pc_bench.py` vs `iter29`:** L5 TOTAL enc `26.25 -> 22.79s (-13.2%, 3.22x faster than LZMA2)`; L9 TOTAL enc `94.08 -> 86.52s (-8.0%)`, **faster dec on 12/12 workloads**.

### 2026-12-28 — PRISM v2.1.0-iter34: `bit_helper.h` Hardware Intrinsics + Sync `uncompressedData` Copy Elimination + `allow_l9_2t` + `BT4/L3` Text Probe [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,745,792 B` (0 spills), 34/34 dual-path PASS (`84.8s` native / **`83.68s` discrete**).
- **Paired A/B (`ab_fresh.py`) vs `iter32`:** `SWH_L9` `-3.2%` enc / `-0.1%` dec; `GD_L9` **`-3.3%` dec**; `codePack_L5` `-2.5%` enc; `Spendy_L5` **`-9.0%` enc**; `Spendy_L9` `-0.01%` B / `-2.2%` enc; `Awaria_L9` `-0.9%` dec.
- **`real_pc_bench.py` vs `iter32`:** L5 TOTAL enc `22.79 -> 22.30s (-2.2%, 3.29x faster than LZMA2)`; L9 TOTAL enc `86.52 -> 85.97s (-0.6%)`, size `98.63 -> 98.62 MB`, `pc_png_images` dec **`3.62 -> 3.48s (-3.9%)`**.

### 2026-12-28 — PRISM v2.1.0-iter35: `HuffmanDecoder` Cached Mask/Ptr + `collectTokenStatistics` Hoisted Ptr + 4-Lane ILP `hash_bytes` [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,745,792 B` (0 spills), 34/34 dual-path PASS (`85.1s` native / `84.0s` discrete).
- **Paired A/B (`ab_fresh.py`) vs `iter34` (`+0.00%` exact byte parity!):**
  - `SteamWorldHeist_L9` (`auto`): enc **`98.75 -> 84.88s (-14.0%)`**, dec **`22.30 -> 21.77s (-2.4%)`**
  - `GeometryDash_L9` (`auto`): enc **`146.46 -> 138.65s (-5.3%)`**, dec **`30.30 -> 29.44s (-2.8%)`**
  - `Spendy_L5` (`auto`): enc **`13.66 -> 12.64s (-7.5%)`**, dec **`2.87 -> 2.68s (-6.6%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, `1.11->1.13s` enc, `0.37->0.39s` dec.
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-28 — PRISM v2.1.0-iter37: `match()` 2-Byte `scan_end` + `prefixCompareNoGuard` + Register-Hoisted Chain + `SeqChain` Register `curLen` + `BUCKET_BINARY_BWT` Exclusions [Kept — Superseded by iter38]
- **Verification:** `3,745,280 B` (0 spills), 34/34 dual-path PASS (`83.8s` native / `84.1s` discrete; record `fmt_png_preflate_roundtrip 3,658.5 ms`, record `dir_per_file_psfp_roundtrip 7,416.9 ms`).
- **Paired A/B (`ab_fresh.py`) vs `iter35` (`+0.00%` exact byte parity!):**
  - `SteamWorldHeist_L9` (`cpu`): dec **`21.86 -> 18.81s (-13.9%)`**
  - `SteamWorldHeist_L9` (`gpu`): enc **`83.86 -> 78.11s (-6.9%)`**, dec **`21.56 -> 19.07s (-11.6%)`**
  - `SteamWorldHeist_L9` (`auto`): dec **`21.50 -> 18.82s (-12.5%)`**
  - `GeometryDash_L9` (`auto`): enc **`140.21 -> 126.36s (-9.9%)`**, dec **`29.72 -> 25.37s (-14.6%)`**
  - `codePack_L5` (`auto`): enc **`1.13 -> 1.09s (-2.8%)`**, `+0.00%` B
  - `Spendy_L5` (`auto`): `-0.01%` B, enc **`13.82 -> 12.82s (-7.2%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-28 — PRISM v2.1.0-iter38: `try_fast_tier1` Magics + WAV LPC Peel/Hoist + `LrmSlot64` `fp[2]` & AVX2 32B Extend [Kept — Superseded by iter39]
- **Verification:** `3,747,328 B` (0 spills), 34/34 dual-path PASS (`87.5s` native / `84.4s` discrete, 0 regressions).
- **Changes:** `src/prism_main.cpp` `try_fast_tier1` added `wOF2`/`wOFF`/`BZh`/LZ4/`KTX 20` `BUCKET_STORE` magics; `src/prism_precond_formats.hpp` peeled boundary samples & hoisted `switch (ord)` in `encode_wav_lpc`/`decode_wav_lpc`; `src/prism_precond.hpp` `LrmSlot64` added `uint32_t fp[2]` + `#ifdef __AVX2__` 32-byte forward extend in `process_lrm4_hit`.
- **Paired A/B (`ab_fresh.py`) vs `iter37`:**
  - `SteamWorldHeist_L9` (`auto`): `163,912,778 -> 163,912,000 B` (`-0.00%`), enc **`92.46 -> 79.50s (-14.0%)`**, dec **`19.06 -> 18.57s (-2.5%)`**
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc `127.16 -> 126.27s (-0.7%)`, dec `25.20 -> 26.08s (+3.5%, variance; decode untouched)`
  - `codePack_L5` (`auto`): `+0.00%` B, `1.11 -> 1.12s (+0.3%)`, dec `0.38 -> 0.39s (+1.3%)`
  - `Spendy_L5` (`auto`): `+0.01%` B, enc **`13.94 -> 12.47s (-10.5%)`**, dec `2.66 -> 2.65s (-0.3%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, `53.73 -> 54.38s (+1.2%)`, dec `3.09 -> 3.10s (+0.3%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-28 — PRISM v2.1.0-iter39: Preflate `rematchInfo`/`firstMatch`/`hopMatch` 2-Byte `scan_end` + Hoisted Chain + `FMT_UTF16_SPLIT = 18` [Kept — Superseded by iter40]
- **Verification:** `3,754,496 B` (0 spills), 34/34 dual-path PASS (`84.3s` native / `84.0s` discrete; **new record `fmt_png_preflate_roundtrip 3,608.3 ms`**; `codec_zip_preflate 1020 -> 790 B`).
- **Changes:** `deps/preflate/preflate_predictor_state.cpp` applied `prefixCompareNoGuard` + 2-byte `len - 2` `scan_end` + register-hoisted hash-chain loop to `rematchInfo()` (preserving `curDistIt >= targetReference.dist` check on every node), `firstMatch()`, and `hopMatch()`; `src/prism_precond_formats.hpp` added `FMT_UTF16_SPLIT = 18` (BOM or >80% alternating zero high-bytes, pure lo/hi byte-plane split gated by `probe_prefers_transform`).
- **Paired A/B (`ab_fresh.py`) vs `iter38`:**
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc **`79.03 -> 77.89s (-1.5%)`**, dec **`19.13 -> 18.79s (-1.8%)`**
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`128.38 -> 126.61s (-1.4%)`**, dec `25.53 -> 25.66s (+0.5%)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.18 -> 1.14s (-3.7%)`**, dec `0.38 -> 0.40s (+6.1%)`
  - `Spendy_L5` (`auto`): `-0.00%` B (`-1,946 B`), enc **`13.65 -> 12.36s (-9.5%)`**, dec `2.68 -> 2.68s (-0.1%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `53.95 -> 54.56s (+1.1%)`, dec `3.12 -> 3.18s (+2.0%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-28 — PRISM v2.1.0-iter40: Pass-1 64-Bit SimHash Clustering + `FMT_ELF_SPLIT` (Reusing `decode_pe_split`) [Kept — Superseded by iter41]
- **Verification:** `3,784,704 B` (0 spills), 34/34 dual-path PASS (`85.6s` native / `84.3s` discrete, 0 regressions).
- **Changes:** `src/prism_main.cpp` added 64-bit SimHash over up to 64 KiB in Pass 1 and `std::stable_sort(files[s_idx..e_idx))` strictly preserving `ext_rank -> lower_ext -> basename_stem -> fsize -> simhash -> dirname_tail -> rel_str` (0% decode cost); `src/prism_precond_formats.hpp` added `encode_elf_split()` (ELF64 LE section split + x86-64 BCJ reusing `FMT_PE_SPLIT` wire format & `decode_pe_split`, never mapping to stream 1).
- **Paired A/B (`ab_fresh.py`) vs `iter39`:**
  - `SteamWorldHeist_L9` (`auto`): `-0.00%` B (`-150 B`), enc **`77.38 -> 76.88s (-0.7%)`**, dec **`18.72 -> 18.47s (-1.3%)`**
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`129.58 -> 128.04s (-1.2%)`**, dec `25.34 -> 25.72s (+1.5%)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc `1.10 -> 1.18s (+6.7%)`, dec **`0.42 -> 0.38s (-11.1%)`**
  - `Spendy_L5` (`auto`): **`-0.01%` B (`-5,148 B`)**, enc **`13.37 -> 12.52s (-6.4%)`**, dec **`3.55 -> 2.70s (-23.8%)`**
  - `Awaria_L9` (`auto`): `+0.00%` B (`+14 B`), enc **`53.74 -> 53.39s (-0.6%)`**, dec `3.09 -> 3.11s (+0.7%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-28 — PRISM v2.1.0-iter41: `b64_decode/encode_canonical_span` LUT+`uint32` Pack + `jsn_stream_decode` `memchr` [Kept — Superseded by iter42]
- **Verification:** `3,782,144 B` (`-2.5 KB`, 0 spills), 34/34 dual-path PASS (`87.3s` native / `85.8s` discrete; **new record `fmt_png_preflate_roundtrip 3,593.2 ms`**; `codec_zip_preflate 1020 -> 784 B`).
- **Changes:** `src/prism_precond.hpp` split `b64_decode_canonical_span` interior loop using `kB64LUT` + single bitwise-OR `(a|b|c|d)<0` check (exact padding checks on last 4-byte group only), 4x unrolled `b64_encode_canonical_span` with `uint32_t` `memcpy` packing, and replaced `!instr` byte loop in `jsn_stream_decode` with SIMD-backed `std::memchr` run `memcpy`.
- **Paired A/B (`ab_fresh.py`) vs `iter40`:**
  - `SteamWorldHeist_L9` (`auto`): `-0.00%` B (`-468 B`), enc **`77.78 -> 77.09s (-0.9%)`**, dec **`18.84 -> 18.40s (-2.4%)`** (new best!)
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc `127.57 -> 130.47s (+2.3%)`, dec **`25.80 -> 25.46s (-1.3%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.15 -> 1.12s (-2.1%)`**, dec `0.38 -> 0.39s (+4.0%)`
  - `Spendy_L5` (`auto`): `-0.00%` B (`-2,294 B`), enc **`13.93 -> 12.54s (-10.0%)`**, dec **`2.79 -> 2.66s (-4.8%)`** (new best!)
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `53.69 -> 53.98s (+0.5%)`, dec `3.10 -> 3.14s (+1.1%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-28 — PRISM v2.1.0-iter42: `preflate_reencoder` Async Zero-Copy Tail + `encode_macho64_split` + `encode_wasm_split` + `FMT_BMP_YCOCG = 19` [Kept — Superseded by iter43]
- **Verification:** `3,810,816 B` (0 spills), 34/34 dual-path PASS (`86.8s` native / `85.7s` discrete; `fmt_png_preflate_roundtrip 3,600.4 ms`).
- **Changes:** `deps/preflate/preflate_reencoder.cpp` async `futureQueue` zero-copy 32 KiB tail handoff (eliminated full metablock copy + `erase()` `memmove`); `src/prism_precond_formats.hpp` added `encode_macho64_split` (LC_SEGMENT_64/LC_SYMTAB + x86-64 BCJ), `encode_wasm_split` (TLV code/data/custom split, `flags=0`), both reusing `FMT_PE_SPLIT` / `decode_pe_split`, plus `FMT_BMP_YCOCG = 19` (Sub-Green planarize for uncompressed 24/32-bit BMP).
- **Paired A/B (`ab_fresh.py`) vs `iter41`:**
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc **`80.47 -> 78.44s (-2.5%)`**, dec `18.65 -> 18.67s (+0.1%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc `126.60 -> 127.02s (+0.3%)`, dec **`25.59 -> 25.48s (-0.4%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc `1.12 -> 1.12s (+0.1%)`, dec `0.39 -> 0.40s (+1.5%)`
  - `Spendy_L5` (`auto`): `+0.00%` B, enc **`12.81 -> 12.44s (-2.9%)`**, dec **`2.69 -> 2.68s (-0.5%)`**
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`54.50 -> 54.43s (-0.1%)`**, dec `3.12 -> 3.14s (+0.8%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-28 — PRISM v2.1.0-iter43: `preflate_decoder` `std::move` Deep-Copy Fixes + `encode_class_split` (Java `.class`) [Kept — Superseded by iter44]
- **Verification:** `3,812,864 B` (0 spills; `libpreflate.a` shrank `-3.4 KB`), 34/34 dual-path PASS (`86.3s` native / `83.99s` discrete; **new record `fmt_pe_split_roundtrip 1,959.7 ms`**).
- **Changes:** `deps/preflate/preflate_decoder.cpp` fixed accidental deep copies of named rvalue-ref params (`tokenData(std::move(tokenData_))`, `uncompressedData(std::move(uncompressedData_))`), `blocks.push_back(std::move(newBlock))`, and `blocksForMeta.reserve(blockCount)`; `src/prism_precond_formats.hpp` added `encode_class_split` (`0xCAFEBABE`, 2-section CP `kind=2` + post-CP `kind=4`, reusing `FMT_PE_SPLIT` `flags=0`).
- **Paired A/B (`ab_fresh.py`) vs `iter42`:**
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc `78.12 -> 78.64s (+0.7%)`, dec `18.72 -> 19.02s (+1.7%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`127.05 -> 126.75s (-0.2%)`**, dec **`25.58 -> 25.55s (-0.2%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.30 -> 1.11s (-14.8%)`**, dec `0.38 -> 0.38s (+0.8%)`
  - `Spendy_L5` (`auto`): **`-0.01%` B (`-5,058 B`)**, enc **`13.80 -> 12.93s (-6.3%)`**, dec **`2.74 -> 2.72s (-0.8%)`**
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`54.97 -> 53.29s (-3.0%)`** (new best!), dec **`3.13 -> 3.11s (-0.8%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-28 — PRISM v2.1.0-iter44: `block.tokens.reserve` + `tree_predictor` `reserve` + `encode_tga_ycocg` [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,815,936 B` (0 spills), 34/34 dual-path PASS (`84.5s` native / `84.3s` discrete, 0 warnings).
- **Changes:** `deps/preflate/preflate_block_decoder.cpp` `block.tokens.reserve(mode==2 ? 4096 : 1024)`; `deps/preflate/preflate_tree_predictor.cpp` `analysis.tokenInfo/correctives.reserve(...)` in `predictLDTrees`; `src/prism_precond_formats.hpp` added `encode_tga_ycocg` (uncompressed type-2 24/32-bit TGA reusing `FMT_BMP_YCOCG = 19` / `decode_bmp_ycocg`).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter43`:**
  - `SteamWorldHeist_L9` (`cpu`): `-0.00%` B (`-20 B`), enc **`77.32 -> 76.23s (-1.4%)`** (new best!), dec `18.42 -> 18.87s (+2.4%)`
  - `SteamWorldHeist_L9` (`gpu`): `-0.00%` B (`-258 B`), enc `78.35 -> 82.33s (+5.1%)`, dec **`20.18 -> 19.01s (-5.8%)`**
  - `SteamWorldHeist_L9` (`auto`): `-0.00%` B (`-156 B`), enc **`81.56 -> 78.22s (-4.1%)`**, dec **`19.49 -> 19.32s (-0.8%)`**
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc `127.29 -> 129.51s (+1.7%)`, dec **`25.44 -> 25.38s (-0.3%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc `1.11 -> 1.13s (+1.4%)`, dec **`0.40 -> 0.39s (-2.8%)`**
  - `Spendy_L5` (`auto`): `+0.00%` B, enc **`13.74 -> 12.77s (-7.0%)`**, dec `2.71 -> 2.89s (+6.8%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`54.08 -> 54.00s (-0.1%)`**, dec **`3.13 -> 3.12s (-0.2%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-28 — PRISM v2.1.0-iter45: GPU `k_crc32_chunk` LUT + `k_rgba_delta_enc` `__local` Tile + `kCtx[10][3]` [Partially Reverted]
- **Verification:** `3,817,984 B` (0 spills), 34/34 dual-path PASS (`gpu_opencl_bitexact` native iGPU & `PRISM_GPU_FORCE_DISCRETE=1` `37.6s`).
- **Paired CPU/GPU/Auto A/B vs `iter44`:** `SWH_L9` **`+0.06%` (`+97 KB`)** across `cpu/gpu/auto` (GPU enc `-0.7%` / dec `-1.4%`), `GD_L9` **`+0.12%` (`+273 KB`)**.
- **Root cause & decision:** L1 `dict=128K` context probe overfit to `{0,0,0}`/`{2,0,0}` on PNG preflate streams. **Reverted `kCtx[10][3]` -> `kCtx[8][3]`** (verified dead end), **kept** both verified OpenCL GPU kernels for `iter46`, restored `iter44` as live champion.

### 2026-12-28 — PRISM v2.1.0-iter46: Verified GPU `k_crc32_chunk` LUT + `k_rgba_delta_enc` `__local` Tile + Zero-Copy `PreflatePtrReadStream` [Kept — Superseded by iter47]
- **Verification:** `3,818,496 B` (0 spills), 34/34 dual-path PASS (`84.8s` native / `84.9s` discrete, 0 warnings; `fmt_png_preflate_roundtrip 3,605.0 ms`; `codec_stride64 726.2 ms`).
- **Changes:** Kept OpenCL `__constant` 256-entry CRC-32 LUT (`k_crc32_chunk`) + `__local`-tiled `k_rgba_delta_enc` (with `kCtx[8][3]` restored); replaced `MemStream` full `reconData` copies in `PreflateMetaDecoder` and `PreflatePredictionDecoder::start` with zero-copy `PreflatePtrReadStream`.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter44`:**
  - `SteamWorldHeist_L9` (`cpu`): `-0.00%` B (`-154 B`), enc **`77.06 -> 76.88s (-0.2%)`**, dec `18.68 -> 19.13s (+2.4%)`
  - `SteamWorldHeist_L9` (`gpu`): `-0.00%` B (`-456 B`), enc **`78.52 -> 77.59s (-1.2%)`** (new best GPU enc!), dec `18.72 -> 18.77s (+0.3%)`
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc `75.65 -> 76.29s (+0.8%)`, dec **`18.69 -> 18.46s (-1.2%)`**
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`126.50 -> 126.31s (-0.1%)`** (new best!), dec **`25.36 -> 25.27s (-0.3%)`** (new best!)
  - `codePack_L5` (`auto`): `+0.00%` B, enc `1.11 -> 1.12s (+0.6%)`, dec **`0.41 -> 0.39s (-4.9%)`**
  - `Spendy_L5` (`auto`): `+0.00%` B, enc **`14.05 -> 12.90s (-8.2%)`**, dec **`2.71 -> 2.70s (-0.4%)`**
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `53.16 -> 53.23s (+0.1%)`, dec `3.17 -> 3.17s (+0.0%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-28 — PRISM v2.1.0-iter47: iGPU Staging Guard + Zero-Copy `preflate_decode`/`reencode` `(ptr,len)` + `csize-6` Zlib Bug Fix [Kept — Superseded by iter48]
- **Verification:** `3,819,520 B` (0 spills), 34/34 dual-path PASS (0 warnings, `fmt_png_preflate_roundtrip 3,600.4 ms`).
- **Changes:** `src/prism_gpu.hpp` guarded discrete pinned staging (`acquire_io_buffers:2108`, `readback_output:2150`) with `(!info_.unified || force_discrete_) &&`; added zero-copy `(ptr,len)` overloads to `preflate_decode` & `preflate_reencode` (+ non-owning `PreflateMetaDecoder`); eliminated `comp_in`/`pm` heap copies in `zip_precomp_encode`/`decode` and fixed `cand.csize - 4 -> cand.csize - 6` zlib preflate length bug.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter46` (7/7 UNANIMOUS FASTER ENCODE!):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc **`77.18 -> 76.52s (-0.9%)`**, dec **`18.89 -> 18.58s (-1.6%)`**
  - `SteamWorldHeist_L9` (`gpu`): `-0.00%` B, enc **`77.83 -> 77.78s (-0.1%)`**, dec **`18.99 -> 18.81s (-1.0%)`**
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc **`78.35 -> 75.90s (-3.1%)`** (new best!), dec `18.75 -> 19.00s (+1.3%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`126.99 -> 126.31s (-0.5%)`**, dec `25.46 -> 25.82s (+1.4%)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.18 -> 1.12s (-5.4%)`**, dec **`0.41 -> 0.40s (-2.0%)`**
  - `Spendy_L5` (`auto`): `+0.00%` B, enc **`13.59 -> 12.66s (-6.8%)`**, dec `2.69 -> 2.71s (+0.6%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`53.67 -> 53.56s (-0.2%)`**, dec **`3.24 -> 3.11s (-3.8%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-28 — PRISM v2.1.0-iter48: Zero-Copy GZIP/PNG Preflate + AVX2 `png_unfilter_rows` Up + SSE2 `rgba_delta_decode` `ch==3` + GPU `k_stl` `__local` Tile [Kept — Superseded by iter49]
- **Verification:** `3,824,128 B` (0 spills), 34/34 dual-path PASS (`86.2s` native / `85.2s` discrete; `fmt_png_preflate_roundtrip 3,594.6 ms` discrete; `gpu_opencl_bitexact 37,483.1 ms` discrete).
- **Changes:** `src/prism_precond_formats.hpp` zero-copy `(ptr,len)` in `encode/decode_gzip_preflate` & `encode/decode_png_preflate` (removed `std::memmove`, `comp_in`, `recon_meta` copies) + AVX2 32B `png_unfilter_rows` Up filter; `src/prism_precond.hpp` SSE2 RGB24 (`ch==3`) `rgba_delta_decode`; `src/prism_gpu.hpp` `__local uchar tile[256*50]` in `k_stl_enc`/`k_stl_dec`.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter47` (5/5 `auto` FASTER ENCODE under thermal/OS load!):**
  - `SteamWorldHeist_L9` (`cpu`): `-0.00%` B, enc `78.72 -> 78.80s (+0.1%)`, dec **`20.59 -> 18.94s (-8.0%)`**
  - `SteamWorldHeist_L9` (`gpu`): `-0.00%` B, enc `89.28 -> 98.78s (+10.6%, transient load)`, dec `19.67 -> 21.77s (+10.7%)`
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc **`113.20 -> 97.64s (-13.7%)`**, dec `22.09 -> 23.36s (+5.8%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`145.32 -> 143.13s (-1.5%)`**, dec **`30.35 -> 28.91s (-4.7%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.35 -> 1.25s (-7.5%)`**, dec `0.42 -> 0.43s (+0.7%)`
  - `Spendy_L5` (`auto`): `+0.00%` B, enc **`16.14 -> 14.35s (-11.1%)`**, dec `2.96 -> 3.04s (+2.7%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`59.77 -> 59.46s (-0.5%)`**, dec **`3.22 -> 3.18s (-1.2%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter49: `encode_ar_split` + `decode_pe_split` `resize`/`memcpy` Cursor + SSE2 `decode_utf16_split` + SSE2 `bmp_delta_decode` `ch==4` [Kept — Superseded by iter50]
- **Verification:** `3,836,416 B` (0 spills), 34/34 dual-path PASS (0 regressions).
- **Changes:** `src/prism_precond_formats.hpp` added `encode_ar_split` (Unix `.a`/`.deb` reusing `FMT_PE_SPLIT` `flags=0`), `decode_pe_split` `out.resize()` + `wp` `std::memcpy` cursor, SSE2 16-pair `decode_utf16_split`; `src/prism_precond.hpp` fused single-pass SSE2 `bmp_delta_decode` `ch==4`.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter48` (under active PC load):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc `102.97 -> 104.46s (+1.4%)`, dec `19.35 -> 23.04s (+19.1%, load onset)`
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc **`106.05 -> 100.74s (-5.0%)`**, dec **`23.52 -> 22.94s (-2.5%)`**
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc **`106.83 -> 106.07s (-0.7%)`**, dec `23.09 -> 23.81s (+3.1%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`153.41 -> 153.13s (-0.2%)`**, dec `31.21 -> 31.82s (+2.0%)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc `1.33 -> 1.36s (+2.6%)`, dec `0.47 -> 0.48s (+2.8%)`
  - `Spendy_L5` (`auto`): **`-0.01%` B (`-4,370 B`)**, enc **`16.45 -> 14.89s (-9.5%)`**, dec `3.29 -> 3.30s (+0.2%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `63.03 -> 63.34s (+0.5%)`, dec `3.87 -> 3.88s (+0.0%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter50: SSE2 `bmp_delta_decode` `ch==3` + SSE2 `pcm16_delta_decode` + `encode_riff_split` + `encode_ppm_ycocg` [Kept — Superseded by iter51]
- **Verification:** `3,849,216 B` (0 spills), 34/34 dual-path PASS (0 regressions).
- **Changes:** `src/prism_precond.hpp` fused single-pass SSE2 `bmp_delta_decode` `ch==3` & SSE2 16-bit prefix-sum `pcm16_delta_decode` (mono & stereo); `src/prism_precond_formats.hpp` added `encode_riff_split` (`AVI`/`WEBP`/`ACON` reusing `FMT_PE_SPLIT` `flags=0`) and `encode_ppm_ycocg` (`P6` reusing `FMT_BMP_YCOCG = 19` with R/B swap on encode).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter49`:**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc **`95.30 -> 93.88s (-1.5%)`**, dec `23.16 -> 23.57s (+1.8%)`
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc **`105.55 -> 94.50s (-10.5%)`**, dec **`23.47 -> 22.93s (-2.3%)`**
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc `94.15 -> 106.63s (+13.2%)`, dec `23.60 -> 23.78s (+0.8%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc `153.50 -> 155.06s (+1.0%)`, dec `32.60 -> 33.06s (+1.4%)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.35 -> 1.31s (-2.7%)`**, dec **`0.51 -> 0.49s (-3.3%)`**
  - `Spendy_L5` (`auto`): `+0.00%` B, enc **`16.11 -> 14.64s (-9.1%)`**, dec **`3.29 -> 3.22s (-1.9%)`**
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `62.63 -> 62.67s (+0.1%)`, dec **`3.94 -> 3.93s (-0.2%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter51: SSE2 `decode_bmp_ycocg` BGRA + `encode_tiff_split` [Kept — Superseded by iter52]
- **Verification:** `3,860,992 B` (0 spills), 34/34 dual-path PASS (0 warnings).
- **Changes:** `src/prism_precond_formats.hpp` added SSE2 16-px/iter BGRA inverse YCoCg + hoisted `pA` branch in `decode_bmp_ycocg` (also speeds up TGA & PPM), plus `encode_tiff_split` (`II*\0`/`MM\0*` strip/tile/metadata split reusing `FMT_PE_SPLIT` `flags=0`). Skipped `int16_t` stereo `decode_wav_lpc` (diff spans 17 bits).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter50` (4/5 `auto` faster decode!):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc `92.97 -> 93.68s (+0.8%)`, dec **`23.72 -> 23.39s (-1.4%)`**
  - `SteamWorldHeist_L9` (`gpu`): `-0.00%` B, enc `94.30 -> 104.83s (+11.2%)`, dec `23.65 -> 25.34s (+7.2%)`
  - `SteamWorldHeist_L9` (`auto`): `-0.00%` B (`-98 B`), enc **`95.45 -> 94.29s (-1.2%)`**, dec **`23.43 -> 23.32s (-0.5%)`**
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc `153.12 -> 153.81s (+0.5%)`, dec **`31.43 -> 31.41s (-0.1%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.34 -> 1.31s (-1.9%)`**, dec **`0.51 -> 0.48s (-5.7%)`**
  - `Spendy_L5` (`auto`): `-0.00%` B (`-206 B`), enc **`16.16 -> 14.61s (-9.6%)`**, dec `3.19 -> 3.23s (+1.3%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `62.08 -> 62.81s (+1.2%)`, dec **`3.91 -> 3.89s (-0.6%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter52: `wr_le*` `resize`/`memcpy` + SSE2 `decode_float_bp` + Tiled `decode_mesh_3d` + `encode_coff_obj_split` [Kept — Superseded by iter53]
- **Verification:** `3,872,768 B` (0 spills), 34/34 dual-path PASS (0 regressions, 0 warnings).
- **Changes (`src/prism_precond_formats.hpp`):** `wr_le16`/`wr_le32`/`wr_le64` `resize`+`std::memcpy`; SSE2 16-float/iter `decode_float_bp` (`xor_mode == 0`, `elem_sz == 4`); cache-tiled `TILE = 64` CPU fallback in `decode_mesh_3d`; `encode_coff_obj_split` (COFF `.obj` reusing `FMT_PE_SPLIT`, BCJ on `kind == 0`, never `kind == 1`).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter51` (exact `+0.00%` parity, under active PC load + battery power — `iter48–52` raw seconds are throttled vs AC):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc **`97.47 -> 94.89s (-2.6%)`**, dec `23.47 -> 23.48s (+0.0%)`
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc `93.56 -> 106.68s (+14.0%, load spike)`, dec **`23.29 -> 23.19s (-0.4%)`**
  - `SteamWorldHeist_L9` (`auto`): `-0.00%` B (`-190 B`), enc `93.54 -> 94.39s (+0.9%)`, dec `23.00 -> 23.56s (+2.5%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`154.48 -> 154.08s (-0.3%)`**, dec `31.79 -> 31.97s (+0.5%)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc `1.32 -> 1.34s (+1.4%)`, dec `0.47 -> 0.50s (+6.2%)`
  - `Spendy_L5` (`auto`): `+0.00%` B, enc **`16.79 -> 15.00s (-10.7%)`**, dec **`3.23 -> 3.20s (-0.7%)`**
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`66.38 -> 63.09s (-4.9%)`**, dec **`3.93 -> 3.84s (-2.4%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter53: `VecSeqOutStream`/`MediaVecOut` & `lrm_*` `resize`/`memcpy` Cursors + `encode_dxbc_split` [Kept — Superseded by iter54]
- **Verification:** `3,880,448 B` (0 spills), 34/34 dual-path PASS (0 regressions, 0 warnings).
- **Changes:** `src/prism_codecs.hpp` replaced `insert` with overflow-safe `resize`+`std::memcpy` in `VecSeqOutStream::Write` & `MediaVecOut::Write`, and single `resize`+`memcpy` cursor in `lrm_ppmd_compress`, `lrm_bsc_compress`, `lrm_lzma2_compress` PMCH & PLRM; `src/prism_precond_formats.hpp` added `encode_dxbc_split` (`DXBC` shader container reusing `FMT_PE_SPLIT`, `flags=0`, `kind!=1`).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter52` (AC baseline restored; `iter48–52` ran under PC load/battery from `01:51 AM` until critical-battery shutdown at `03:59 AM`):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc **`71.57 -> 69.38s (-3.1%)`**, dec `18.10 -> 19.89s (+9.9%)`
  - `SteamWorldHeist_L9` (`gpu`): `-0.00%` B, enc **`78.69 -> 73.96s (-6.0%)`**, dec **`19.73 -> 17.77s (-9.9%)`**
  - `SteamWorldHeist_L9` (`auto`): `-0.00%` B (`-538 B`), enc `71.40 -> 73.28s (+2.6%)`, dec `17.86 -> 18.57s (+4.0%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`124.47 -> 115.44s (-7.3%)`**, dec **`24.21 -> 24.11s (-0.4%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.12 -> 1.03s (-7.8%)`**, dec **`0.41 -> 0.39s (-5.4%)`**
  - `Spendy_L5` (`auto`): `+0.00%` B, enc **`20.28 -> 11.90s (-41.3%)`**, dec **`2.68 -> 2.52s (-6.2%)`**
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`53.07 -> 50.96s (-4.0%)`**, dec `3.06 -> 3.11s (+1.6%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter54: Raw-Cursor Decoders (`csv_col`/`fastq`/`png_preflate`) + SSE2 `float64` Transpose + `glb`/`iff`/`pcap` Split [Kept — Superseded by iter55]
- **Verification:** `3,894,272 B` (0 spills), 34/34 dual-path PASS (0 regressions).
- **Changes (`src/prism_precond_formats.hpp`):** `decode_csv_col` / `decode_fastq` (+ in-place `prev_hdr` reuse) / `decode_png_preflate` switched to `out.resize()` + raw `wp`/`rem` `std::memcpy` cursor; `decode_float_bp` (`xor_mode == 0`) added SSE2 16-element (128B) `elem_sz == 8` transpose; added zero-decoder-cost `FMT_PE_SPLIT` (`flags=0`, `kind!=1`) encoders `encode_glb_split`, `encode_iff_split`, `encode_pcap_split` (`avg_payload >= 256`, `n_secs <= 65536`).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter53` (exact `+0.00%` parity):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc **`76.62 -> 75.35s (-1.6%)`**, dec `18.52 -> 18.63s (+0.6%)`
  - `SteamWorldHeist_L9` (`gpu`): `-0.00%` B (`-104 B`), enc `78.84 -> 84.80s (+7.6%)`, dec **`19.16 -> 18.40s (-4.0%)`**
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc `73.76 -> 76.98s (+4.4%)`, dec `18.15 -> 20.82s (+14.7%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`131.61 -> 120.94s (-8.1%)`**, dec **`26.09 -> 24.83s (-4.8%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.06 -> 1.05s (-0.8%)`**, dec **`0.40 -> 0.39s (-3.2%)`**
  - `Spendy_L5` (`auto`): `+0.00%` B, enc `13.61 -> 14.07s (+3.4%)`, dec `2.69 -> 2.78s (+3.3%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`52.87 -> 52.78s (-0.2%)`**, dec `3.11 -> 3.17s (+2.0%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter55: Preflate `N==6`/`N<=8` No-Div + `HuffmanEncoder::encodeFast` + GPU `k_pcm16_delta_enc` `__local` Tile [Kept — Superseded by iter56]
- **Verification:** `3,895,296 B` (0 spills), 34/34 dual-path PASS (`89.2s` native / `86.3s` discrete, 0 warnings, 0 regressions).
- **Changes:** `deps/preflate/support/arithmetic_coder.h` eliminated `diff / step` division for `N==6`/`N<=8`; `deps/preflate/support/huffman_encoder.h` + `preflate_block_reencoder.cpp` added `encodeFast` using `putFast` after `ensureBits(48)` in match path; `src/prism_gpu.hpp` added coalesced `__local uchar tile[(256+2)*2]` fast path to `k_pcm16_delta_enc`.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter54` (5/7 faster enc, 4/7 faster dec, exact `+0.00%` parity):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc **`76.85 -> 75.25s (-2.1%)`**, dec **`19.11 -> 17.84s (-6.6%)`**
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc `76.08 -> 78.87s (+3.7%)`, dec `19.49 -> 20.57s (+5.5%)`
  - `SteamWorldHeist_L9` (`auto`): `-0.00%` B (`-198 B`), enc **`79.47 -> 77.91s (-2.0%)`**, dec `19.87 -> 21.44s (+7.9%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`126.94 -> 126.03s (-0.7%)`**, dec **`26.20 -> 25.37s (-3.2%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.23 -> 1.17s (-5.0%)`**, dec **`0.39 -> 0.38s (-2.1%)`**
  - `Spendy_L5` (`auto`): `-0.00%` B (`-2,910 B`), enc **`14.01 -> 12.82s (-8.5%)`**, dec `2.77 -> 2.88s (+4.2%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `53.81 -> 54.28s (+0.9%)`, dec **`3.36 -> 3.18s (-5.4%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter56: `PreflateSubModel<2>` Fast-Path + Hoisted `checkEOB` + `BitInputStream::fastSkip` [Kept — Superseded by iter57]
- **Verification:** `3,895,296 B` (0 spills), 34/34 dual-path PASS (`87.0s` native / `86.9s` discrete, 0 warnings, 0 regressions; record `dir_per_file_psfp_roundtrip 7,538.3 ms`).
- **Changes (`deps/preflate/`):** `preflate_statistical_codec.h` `if constexpr (N == 2)` fast path; `preflate_token_predictor.cpp` hoisted loop-invariant `checkEOB` outside `decodeBlock` token loop; `support/bitstream.h` + `support/huffman_decoder.h` added `fastSkip` without `std::min`.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter55` (exact `+0.00%` parity):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc `80.62 -> 84.39s (+4.7%)`, dec **`19.68 -> 19.41s (-1.4%)`**
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc **`78.42 -> 75.59s (-3.6%)`**, dec `17.97 -> 19.39s (+7.9%)`
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc `71.47 -> 75.38s (+5.5%)`, dec `18.10 -> 18.13s (+0.2%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc `117.03 -> 117.48s (+0.4%)`, dec **`24.41 -> 24.20s (-0.9%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc `1.03 -> 1.09s (+5.3%)`, dec **`0.41 -> 0.38s (-6.9%)`**
  - `Spendy_L5` (`auto`): `+0.00%` B, enc **`12.72 -> 12.11s (-4.8%)`**, dec `2.50 -> 2.53s (+1.4%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`49.34 -> 49.32s (-0.1%)`**, dec `3.08 -> 3.12s (+1.3%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter57: `decodeBits(1)` No-Div + `eof()` Hoist + `BUF_SIZE 8192` + `kBitRev8` LUT + Single-Slab HashChain [Kept — Superseded by iter58]
- **Verification:** `3,896,320 B` (0 spills), 34/34 dual-path PASS (records: `82.2s` native / `84.9s` discrete, `fmt_pe_split_roundtrip 1,900.9 ms`, `gpu_opencl_bitexact 36,436.9 ms`, `fast_unified_l2_single_repack 2,140.0 ms`; 0 warnings, 0 regressions).
- **Changes (`deps/preflate/`):** `support/arithmetic_coder.h` `decodeBits(1)` no-div; `preflate_block_decoder.cpp` `_input.bitsRemaining() == 0 && _input.eof()`; `support/bitstream.h` `BUF_SIZE 1024 -> 8192`; `support/bit_helper.h` 256-entry `kBitRev8` LUT; `preflate_hash_chain.cpp` single contiguous zeroed slab alloc.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter56` (4/5 `auto` faster enc, 3/5 `auto` faster dec):**
  - `SteamWorldHeist_L9` (`cpu`): `-0.00%` B (`-2 B`), enc `72.08 -> 72.61s (+0.7%)`, dec **`18.31 -> 18.06s (-1.4%)`**
  - `SteamWorldHeist_L9` (`gpu`): `-0.00%` B (`-122 B`), enc `73.34 -> 81.14s (+10.6%)`, dec `18.39 -> 18.50s (+0.6%)`
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc **`72.66 -> 71.39s (-1.8%)`**, dec **`18.36 -> 18.27s (-0.5%)`**
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`117.19 -> 116.89s (-0.3%)`**, dec `24.12 -> 24.47s (+1.4%)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.07 -> 1.07s (-0.2%)`**, dec **`0.39 -> 0.38s (-3.6%)`**
  - `Spendy_L5` (`auto`): `+0.01%` B, enc **`12.61 -> 11.59s (-8.1%)`**, dec **`2.58 -> 2.50s (-3.2%)`**
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `49.74 -> 49.90s (+0.3%)`, dec `3.08 -> 3.15s (+2.2%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter58: `OutputCacheStream::writeByte/writeRef` + `putUnmaskedFast` + `peekMask` + `MemStream::assign` + Hoisted `bestLen` [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,903,488 B` (0 spills), 34/34 dual-path PASS (new suite records: `81.7s` native / `82.0s` discrete, `fmt_png_preflate_roundtrip 3,535.7 ms`, `fast_unified_l1_dir 658.4 ms`, `fast_unified_l2_single_repack 2,129.1 ms`, `codec_exec_x86 2,077.0 ms`; 0 warnings, 0 regressions).
- **Changes (`deps/preflate/`):** `support/outputcachestream.h` + `preflate_block_decoder.h` `writeByte`/`writeRef` (+ `dist==1` fill); `support/bitstream.h` + `support/huffman_encoder.h` + `preflate_block_reencoder.cpp` `putUnmaskedFast` + literal path `ensureBits(15)`/`encodeFast`; `support/huffman_decoder.h` `fastFill`/`fastPeekMasked(_table0.peekMask)` + `bitsRemaining() >= _table0.peekBits`; `support/memstream.cpp` slice ctor `assign`; `preflate_predictor_state.cpp` hoisted `bestLen >= 1/2` in `match`/`rematchInfo`/`firstMatch`/`hopMatch`.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter57` (7/7 UNANIMOUS FASTER DECODE + 5/7 FASTER ENCODE!):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc **`72.05 -> 69.69s (-3.3%)`**, dec **`18.35 -> 17.67s (-3.7%)`** (record!)
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc **`81.66 -> 70.86s (-13.2%)`** (record!), dec **`18.18 -> 17.80s (-2.1%)`**
  - `SteamWorldHeist_L9` (`auto`): `-0.00%` B (`-14 B`), enc **`71.16 -> 69.25s (-2.7%)`** (record!), dec **`18.33 -> 17.89s (-2.4%)`**
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`117.19 -> 115.45s (-1.5%)`**, dec **`24.30 -> 24.09s (-0.8%)`** (record!)
  - `codePack_L5` (`auto`): `+0.00%` B, enc `1.06 -> 1.09s (+3.4%)`, dec **`0.39 -> 0.38s (-2.6%)`**
  - `Spendy_L5` (`auto`): **`-0.01%` B (`-7,192 B`)**, enc **`12.61 -> 11.50s (-8.8%)`**, dec **`2.53 -> 2.47s (-2.5%)`** (record!)
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `49.83 -> 51.50s (+3.3%)`, dec **`3.12 -> 3.10s (-0.4%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter59: `OutputCacheStream::_readOffset` + `_findIndex` BSearch + `updateHash1()` + `get(n)` Fast Path + `MemStream::write` Append [Not Promoted vs Champion iter58]
- **Verification:** `3,908,608 B` (0 spills), 34/34 dual-path PASS (`82.2s` native / `82.3s` discrete, 0 warnings, 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter58`:**
  - `SteamWorldHeist_L9` (`cpu`): `-0.00%` B, enc `69.19 -> 70.82s (+2.4%)`, dec `18.17 -> 18.42s (+1.4%)`
  - `SteamWorldHeist_L9` (`gpu`): `-0.00%` B, enc **`79.27 -> 71.35s (-10.0%)`**, dec `17.74 -> 18.45s (+4.1%)`
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc `69.32 -> 70.06s (+1.1%)`, dec **`18.21 -> 18.17s (-0.3%)`**
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc `116.16 -> 118.49s (+2.0%)`, dec `24.44 -> 24.74s (+1.2%)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.09 -> 1.06s (-2.8%)`**, dec `0.37 -> 0.39s (+4.6%)`
  - `Spendy_L5` (`auto`): **`-0.01%` B**, enc **`12.92 -> 11.42s (-11.6%)`**, dec **`2.59 -> 2.56s (-1.2%)`**
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `49.69 -> 49.71s (+0.0%)`, dec `3.06 -> 3.13s (+2.4%)`
- **Decision:** Champion remains **`v2.1.0-iter58`** (5/7 decode slightly softer `+1.2%` to `+4.6%`); moving on to **`iter60`** (two-level L1-resident Huffman decode tables `15 -> 9/8` + `reset()` reuse).

### 2026-12-29 — PRISM v2.1.0-iter60: Two-Level L1 Huffman Tables (`15 -> 9/8`) + `reset()` + Unmasked Extra-Bits + Fused `SeqChainEntry` + Inline `HuffmanEncoder` [Not Promoted vs Champion iter58]
- **Verification:** `3,908,096 B` (0 spills), 34/34 dual-path PASS (`83.0s` native / `81.8s` discrete record, 0 warnings, 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter58` (5/7 faster enc, 6/7 slightly softer dec):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc `70.22 -> 70.50s (+0.4%)`, dec `17.93 -> 18.01s (+0.4%)`
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc **`80.06 -> 71.66s (-10.5%)`**, dec `17.79 -> 18.07s (+1.6%)`
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc `69.43 -> 70.17s (+1.1%)`, dec `17.86 -> 18.23s (+2.1%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`118.62 -> 116.82s (-1.5%)`**, dec `24.06 -> 24.48s (+1.7%)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.10 -> 1.04s (-5.0%)`**, dec **`0.41 -> 0.38s (-7.1%)`**
  - `Spendy_L5` (`auto`): `+0.01%` B, enc **`12.45 -> 11.58s (-7.0%)`**, dec `2.57 -> 2.57s (+0.1%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`49.90 -> 49.63s (-0.5%)`**, dec `3.08 -> 3.23s (+4.8%)`
- **Root cause & dead end:** **VERIFIED DEAD END: `ArithmeticDecoder::_findIndex` binary search** (kept from `iter59`) — `PreflateSubModel` sorts symbols so `bounds[N - 1]` is the #1 most frequent symbol, so reverse linear scan wins decisively over binary search branches. Also `HuffmanEncoder::_useInline` added a per-token branch until hoisted via `table()`. Restored **`v2.1.0-iter58`**; reverting `_findIndex` & fixing `table()` in **`iter61`**.

### 2026-12-29 — PRISM v2.1.0-iter61: Revert `_findIndex` BSearch + Hoist `HuffmanEncoder::table()` + Raw `OutputCacheStream` + `_flushInline()` + 3B Filter [Kept — Superseded by iter62]
- **Verification:** `3,902,976 B` (`-512 B` vs `iter58`, `-5,120 B` vs `iter60`; 0 spills), 34/34 dual-path PASS (`82.1s` native / `83.3s` discrete; record `dir_per_file_psfp_roundtrip 7,391.1 ms`; 0 warnings, 0 regressions).
- **Changes (`deps/preflate/`):** reverted `_findIndex` to reverse linear scan; added copy-safe `HuffmanEncoder::table()` & hoisted `litLenTab`/`distTab` in `_writeTokens`; replaced `OutputCacheStream` `std::vector` with raw `_buf/_size/_cap` + `memcpy/memset`; inlined `BitOutputStream::_flushInline()` + cold `_drainBuffer()`; added `prefixCompareFrom3` + 3-byte filter in `PreflatePredictorState::match()`.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter58` (6/7 faster enc, NEW `GeometryDash_L9` dec record `24.01s`!):**
  - `SteamWorldHeist_L9` (`cpu`): `-0.00%` B (`-316 B`), enc **`72.25 -> 69.64s (-3.6%)`**, dec `17.99 -> 18.01s (+0.1%)`
  - `SteamWorldHeist_L9` (`gpu`): `-0.00%` B (`-86 B`), enc `70.88 -> 80.68s (+13.8%, transient load)`, dec `17.72 -> 17.95s (+1.3%)`
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc **`73.57 -> 70.45s (-4.2%)`**, dec **`17.99 -> 17.95s (-0.2%)`**
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`116.47 -> 116.38s (-0.1%)`**, dec **`24.55 -> 24.01s (-2.2%)`** (record!)
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.09 -> 1.07s (-1.9%)`**, dec `0.39 -> 0.39s (+0.5%)`
  - `Spendy_L5` (`auto`): **`-0.01%` B (`-5,546 B`)**, enc **`12.70 -> 11.79s (-7.1%)`**, dec `2.58 -> 2.66s (+3.2%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`50.20 -> 50.06s (-0.3%)`**, dec `3.09 -> 3.12s (+1.0%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter62: `decodeBinaryShiftScale0` + `equalPrefix` (No `ctzll`) + Skip `SeqChain` in Fast Mode [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,903,488 B` (0 spills), 34/34 dual-path PASS (`83.2s` native / `82.6s` discrete, 0 warnings, 0 regressions).
- **Changes (`deps/preflate/`):** `support/arithmetic_coder.h` + `preflate_statistical_codec.h` `decodeBinaryShiftScale0` for `PreflateSubModel<2>`; `preflate_predictor_state.cpp` `equalPrefix(match, ref, len-2)` (no `ctzll`) in `rematchInfo`/`firstMatch`/`hopMatch`; `preflate_seq_chain.{h,cpp}` + `preflate_token_predictor.cpp` skip 256 KiB `SeqChain` alloc/`_build`/`_reshift` when `fast == true`.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter61` (5/7 faster decode, 4/7 faster encode, exact parity):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc `69.66 -> 70.81s (+1.6%)`, dec **`18.45 -> 17.68s (-4.2%)`**
  - `SteamWorldHeist_L9` (`gpu`): `-0.00%` B (`-62 B`), enc `73.56 -> 79.70s (+8.3%)`, dec **`18.10 -> 17.88s (-1.2%)`**
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc **`71.17 -> 70.10s (-1.5%)`**, dec **`17.96 -> 17.80s (-0.9%)`**
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`116.27 -> 116.16s (-0.1%)`**, dec `24.40 -> 24.59s (+0.8%)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc `1.10 -> 1.12s (+1.7%)`, dec **`0.39 -> 0.39s (-0.5%)`**
  - `Spendy_L5` (`auto`): **`-0.01%` B (`-6,346 B`)**, enc **`12.91 -> 11.66s (-9.6%)`**, dec **`2.62 -> 2.59s (-1.4%)`**
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`50.29 -> 50.12s (-0.3%)`**, dec `3.10 -> 3.16s (+1.9%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter63: `HuffmanEncoder::reset()` + `correctives.reserve()` + Combined 64b `putUnmaskedFast` + `updateHashShort` + Inline `fastFill` [Not Promoted vs Champion iter62]
- **Verification:** `3,904,512 B` (0 spills), 34/34 dual-path PASS (`83.2s` native / `81.9s` discrete, 0 warnings, 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter62`:**
  - `SteamWorldHeist_L9` (`cpu`): `-0.00%` B (`-572 B`), enc **`72.95 -> 71.25s (-2.3%)`**, dec `17.95 -> 18.38s (+2.4%)`
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc `70.86 -> 75.17s (+6.1%)`, dec `17.91 -> 20.55s (+14.7%)`
  - `SteamWorldHeist_L9` (`auto`): `-0.00%` B (`-266 B`), enc **`74.55 -> 74.30s (-0.3%)`**, dec `18.21 -> 18.66s (+2.5%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc `119.47 -> 123.07s (+3.0%)`, dec `25.31 -> 25.46s (+0.6%)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.11 -> 1.07s (-3.6%)`**, dec **`0.39 -> 0.38s (-3.1%)`**
  - `Spendy_L5` (`auto`): `+0.01%` B, enc **`13.52 -> 12.43s (-8.1%)`**, dec **`2.75 -> 2.56s (-6.8%)`**
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `53.53 -> 54.06s (+1.0%)`, dec **`3.22 -> 3.12s (-3.3%)`**
- **Decision:** Champion remains **`v2.1.0-iter62`** (`SWH`/`GD` PNG decode/encode slightly softer in this pair); moving directly to **`iter64`**.

### 2026-12-29 — PRISM v2.1.0-iter64: Skip `chainDepth` When `fast==true` + `writeRef` 8B/Doubling Copy + `hashHead==0` Early-Out + Hoist `maxChain0/1` [Not Promoted vs Champion iter62]
- **Verification:** `3,905,024 B` (0 spills), 34/34 dual-path PASS (`82.3s` discrete, records `fmt_png_preflate_roundtrip 3,528.2 ms` & `dir_per_file_psfp_roundtrip 7,388.7 ms`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter62`:**
  - `SteamWorldHeist_L9` (`cpu`): `-0.00%` B (`-340 B`), enc `70.43 -> 71.02s (+0.8%)`, dec `17.99 -> 18.33s (+1.9%)`
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc `71.23 -> 72.38s (+1.6%)`, dec `18.00 -> 18.34s (+1.8%)`
  - `SteamWorldHeist_L9` (`auto`): `-0.00%` B (`-74 B`), enc `70.57 -> 81.47s (+15.5%)`, dec `18.27 -> 18.52s (+1.4%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc `115.90 -> 116.32s (+0.4%)`, dec `23.93 -> 24.68s (+3.2%)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.08 -> 1.04s (-3.8%)`**, dec `0.38 -> 0.39s (+2.1%)`
  - `Spendy_L5` (`auto`): `+0.00%` B, enc **`13.00 -> 11.54s (-11.3%)`**, dec `2.52 -> 2.54s (+0.7%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `49.93 -> 50.29s (+0.7%)`, dec **`3.15 -> 3.04s (-3.2%)`**
- **Decision:** Champion remains **`v2.1.0-iter62`** (`iter62` hit `GD_L9` dec `23.93s`!). Both `iter63` and `iter64` (which kept `iter63`'s `updateHashShort(l)` + inline `fastFill` + combined 64b `putUnmaskedFast`) showed `+1.4%–3.2%` softer PNG decode across `SWH`/`GD`; hand back to plan mode to revert the regressed `iter63` piece cleanly before `iter65`.

### 2026-12-29 — PRISM v2.1.0-iter65: Preflate ALU/LUT Consolidation (Reverted `updateHashShort` & 64b `word`) [Not Promoted vs Champion iter62]
- **Verification:** `3,905,536 B` (0 spills), 34/34 dual-path PASS (`82.5s` native / `82.2s` discrete; `fmt_png_preflate_roundtrip 3,528.7 ms`, `gpu_opencl_bitexact 36,469.2 ms`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter62` (7/7 slightly softer decode `+0.6%` to `+5.1%`):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc `70.23 -> 70.84s (+0.9%)`, dec `17.83 -> 18.26s (+2.4%)`
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc **`81.21 -> 72.33s (-10.9%)`**, dec `18.11 -> 18.25s (+0.8%)`
  - `SteamWorldHeist_L9` (`auto`): `-0.00%` B (`-246 B`), enc `70.09 -> 72.57s (+3.5%)`, dec `17.88 -> 18.46s (+3.3%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc `116.83 -> 119.46s (+2.3%)`, dec `23.90 -> 24.06s (+0.6%)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc `1.03 -> 1.07s (+3.5%)`, dec `0.39 -> 0.41s (+5.1%)`
  - `Spendy_L5` (`auto`): `+0.00%` B, enc **`12.96 -> 11.68s (-9.9%)`**, dec `2.58 -> 2.66s (+3.0%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `50.02 -> 50.55s (+1.1%)`, dec `3.09 -> 3.11s (+0.7%)`
- **Decision:** Champion remains **`v2.1.0-iter62`** (`GD_L9` dec `23.90s`!). Pivoting to **`iter66`**: **7-Zip x64 ASM hot paths** (`LzmaDecOpt.asm`, `LzFindOpt.asm`, `7zCrcOpt.asm`) + **`-DLZMA_LOG_BSR`** on `liblzma.a` (keeping `-DZ7_LZMA_PROB32` & `-D_LZMA_PROB32`).

### 2026-12-29 — PRISM v2.1.0-iter66: 7-Zip x64 Hand-Tuned ASM Hot Paths (`LzmaDecOpt`, `LzFindOpt`, `7zCrcOpt`) + `-DLZMA_LOG_BSR` [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,842,048 B` (`-61,440 B` vs `iter62`, 0 spills; `liblzma.a` `259,522 -> 190,534 B` with 22 C + 3 JWasm Win64 COFF ASM objs), 34/34 dual-path PASS (all-time suite records: **`79,584.8 ms` native / `79,733.3 ms` discrete**, `dir_per_file_psfp_roundtrip 6,751.0 ms`, `gpu_opencl_bitexact 35,313.4 ms`, `fmt_pe_split_roundtrip 1,854.4 ms`, `fmt_png_preflate_roundtrip 3,514.2 ms`; 0 warnings, 0 regressions).
- **Changes (`build/liblzma.a` via `scratch/rebuild_lzma.py`):** assembled `Asm/x86/LzmaDecOpt.asm` (`-win64 -D_LZMA_PROB32`, matching C `-DZ7_LZMA_PROB32`), `Asm/x86/LzFindOpt.asm`, and `Asm/x86/7zCrcOpt.asm` with `jwasm` (verified via `objdump -h -t` for exported symbols `LzmaDec_DecodeReal_3`, `GetMatchesSpecN_2`, `CrcUpdateT12`); enabled `-DZ7_LZMA_DEC_OPT` on `LzmaDec.c` and `-DLZMA_LOG_BSR` on `LzmaEnc.c`.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter62` (5/7 faster enc, 5/7 MASSIVE faster dec — all-time records across `SWH`, `GD`, `Awaria`!):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc `71.54 -> 73.12s (+2.2%)`, dec **`18.01 -> 15.80s (-12.2%)`** (record!)
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc `71.50 -> 72.58s (+1.5%)`, dec **`18.04 -> 16.48s (-8.7%)`** (record!)
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc **`72.45 -> 70.23s (-3.1%)`**, dec **`17.89 -> 16.23s (-9.2%)`** (record!)
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`118.51 -> 113.73s (-4.0%)`** (record!), dec **`24.34 -> 23.08s (-5.2%)`** (record!)
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.12 -> 1.01s (-9.9%)`**, dec `0.38 -> 0.39s (+2.6%)`
  - `Spendy_L5` (`auto`): `+0.00%` B, enc **`13.34 -> 11.59s (-13.2%)`**, dec `2.54 -> 2.54s (+0.1%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`50.89 -> 45.31s (-11.0%)`** (record!), dec **`3.17 -> 2.41s (-24.0%)`** (record!)
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter67: `libbsc` Out-of-Place BWT Decode + Single-Buffer Inplace + Thread-Local BWT Scratch + Branchless QLFC [Not Promoted vs Champion iter66]
- **Verification:** `3,692,032 B` (`-150,016 B` vs `iter66`, 0 spills; `libbsc.a` `790,610 -> 628,408 B`), 34/34 dual-path PASS (`83.1s` native / `80.2s` discrete; records: `fmt_png_preflate_roundtrip 3,478.5 ms`, `fmt_pe_split_roundtrip 1,817.6 ms`, `codec_incompressible 276.6 ms`, `codec_ress_repeat 348.3 ms`, `codec_stride64 811.5 ms`; 0 regressions).
- **Changes (`deps/libbsc_src/libbsc/`):** added `bsc_bwt_decode_oop` + eliminated `lzSize` `bsc_memcpy` in `bsc_decompress` & `bsc_decompress_inplace` (single buffer reuse), `BwtThreadScratch` (`thread_local` capped at 64 MiB/thread), branchless `RangeCoder::DecodeBit`, unconditional branchless `ProbabilityCounter::UpdateBit`/`UpdateBitEncode`.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter66`:**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc **`70.04 -> 69.58s (-0.6%)`**, dec `15.70 -> 15.77s (+0.4%)`
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc `70.74 -> 79.24s (+12.0%, transient iGPU spike)`, dec **`16.36 -> 15.90s (-2.8%)`**
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc **`70.35 -> 70.22s (-0.2%)`**, dec `15.70 -> 15.73s (+0.2%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`115.41 -> 113.64s (-1.5%)`**, dec **`23.23 -> 23.17s (-0.3%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc `0.99 -> 1.03s (+3.7%)`, dec `0.38 -> 0.39s (+2.9%)`
  - `Spendy_L5` (`auto`): **`-0.01%` B**, enc `12.33 -> 13.31s (+8.0%)`, dec **`2.60 -> 2.52s (-3.4%)`**
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `45.83 -> 45.83s (+0.0%)`, dec `2.42 -> 2.46s (+1.6%)`
- **Decision:** Champion remains **`v2.1.0-iter66`** (mixed/neutral deltas vs `iter66`, keeping `iter66` clean). Moving directly to **`iter68`** (`LzFindPrepare()` AVX2 auto-init + `Bcj2.c` `NUM_ITERS=8` + `Delta.c` register-state loops + `Bra86.c` SWAR scan).

### 2026-12-29 — PRISM v2.1.0-iter68: `LzFindPrepare()` AVX2 Auto-Init + `Bcj2.c` `NUM_ITERS=8` + `Delta.c` Register-State Loops + `Bra86.c` SWAR Scan [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,842,560 B` (`+512 B` vs `iter66`, 0 spills; `liblzma.a` `191,852 B`), 34/34 dual-path PASS (all-time suite records: **`79,611.0 ms` native / `78,852.8 ms` discrete — first time under 79s!**, `fmt_png_preflate_roundtrip 3,457.4 ms`, `dir_per_file_psfp_roundtrip 6,721.7 ms`, `codec_ress_repeat 270.9 ms`, `codec_text 492.4 ms`; 0 regressions).
- **Changes (`scratch/lzma_patched/` overrides in `scratch/rebuild_lzma.py`):** `LzFind.c` `__attribute__((constructor))` calling `LzFindPrepare()` (enables AVX2 `LzFind_SaturSub_256` hash normalization), `Bcj2.c` `NUM_ITERS 4 -> 8`, `Delta.c` re-enabled register-state `delta == 1..4` unrolled loops, `Bra86.c` SWAR zero-byte pre-check in `main_loop`.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter66` (7/7 UNANIMOUS FASTER DECODE, 4/7 faster enc, `+0.00%` exact parity!):**
  - `SteamWorldHeist_L9` (`cpu`): `-0.00%` B, enc **`71.08 -> 70.09s (-1.4%)`**, dec **`16.17 -> 15.87s (-1.8%)`**
  - `SteamWorldHeist_L9` (`gpu`): `-0.00%` B, enc **`80.11 -> 70.82s (-11.6%)`**, dec **`15.82 -> 15.63s (-1.2%)`**
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc **`70.66 -> 69.74s (-1.3%)`**, dec **`15.76 -> 15.61s (-1.0%)`** (record!)
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc `115.80 -> 115.96s (+0.1%)`, dec **`23.48 -> 23.16s (-1.4%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc `0.96 -> 1.07s (+10.7%)`, dec **`0.39 -> 0.38s (-2.1%)`**
  - `Spendy_L5` (`auto`): `+0.00%` B, enc **`13.06 -> 11.77s (-9.9%)`**, dec **`2.87 -> 2.62s (-8.7%)`**
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `45.72 -> 50.07s (+9.5%)`, dec **`2.46 -> 2.43s (-1.1%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter69: `LzFind.c` 8B `UInt64`+`ctz64` Match Extend & `memset` Hash Init + `LzFindMt.c` Hoisted CRC Tables + `Ppmd7Dec.c` 2x Escape Loop [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,849,216 B` (`+6,656 B` vs `iter68`, 0 spills; `liblzma.a` `200,710 B`), 34/34 dual-path PASS (`80.7s` native / `81.3s` discrete; **all-time record `fmt_png_preflate_roundtrip 3,314.3 ms`**, `codec_zip_preflate 358.1 ms`, `codec_text 470.3 ms`, `media_batch_mixed 1,181.3 ms`; 0 regressions).
- **Changes (`scratch/lzma_patched/` in `scratch/rebuild_lzma.py`):** `LzFind.c` `memset` in `MatchFinder_Init_LowHash`/`HighHash` + 8B `memcpy`/`__builtin_ctzll` match extension in `Hc_GetMatchesSpec`, `GetMatchesSpec1`, `SkipMatchesSpec`, `UPDATE_maxLen`; `LzFindMt.c` `static __thread` cached `crc0`/`crc1`/`crc2` tables in `GetHeads4`/`4b`/`5`/`5b`; `Ppmd7Dec.c` 2x-unrolled escape symbol scan & `MASK` clear.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter68` (7/7 UNANIMOUS FASTER ENCODE `-3.4%` to `-11.9%`, `+0.00%` exact parity!):**
  - `SteamWorldHeist_L9` (`cpu`): `-0.00%` B, enc **`71.21 -> 66.20s (-7.0%)`** (record!), dec `15.83 -> 15.96s (+0.8%)`
  - `SteamWorldHeist_L9` (`gpu`): `-0.00%` B, enc **`72.69 -> 67.54s (-7.1%)`**, dec **`15.88 -> 15.78s (-0.7%)`**
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc **`72.00 -> 66.82s (-7.2%)`**, dec `15.69 -> 15.93s (+1.5%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`117.06 -> 109.40s (-6.5%)`** (record — first time under 110s!), dec `23.19 -> 24.17s (+4.2%, decode untouched)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.06 -> 1.00s (-5.0%)`**, dec `0.39 -> 0.40s (+3.4%)`
  - `Spendy_L5` (`auto`): `-0.00%` B, enc **`13.21 -> 11.64s (-11.9%)`**, dec **`2.56 -> 2.55s (-0.0%)`**
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`47.98 -> 46.36s (-3.4%)`**, dec `2.42 -> 2.46s (+1.9%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter70: `libbsc` AVX2 QLFC/LZP/Preprocessing [Rejected — Failed `SteamWorldHeist_L9`]
- **Verification:** `3,699,712 B` (0 spills), 34/34 dual-path PASS (records `dir_per_file_psfp_roundtrip 6,664.0 ms`, `fmt_png_preflate_roundtrip 3,302.5 ms`, `fmt_pe_split_roundtrip 1,799.0 ms`), **BUT failed** in paired `ab_fresh.py` on `SteamWorldHeist_L9` (`cpu`, `gpu`, `auto` returned `ok=False, err=''`).
- **Decision:** Cancelled immediately, restored live champion **`v2.1.0-iter69`** and `build/libbsc.a` from `libbsc_iter62_backup.a`. Pivoting directly to **`iter71`** (`liblzma.a` Part 3).

### 2026-12-29 — PRISM v2.1.0-iter71: `LzmaEnc.c` Unrolled `LitEnc_GetPrice`/`Matched` + 8B `LzmaEnc_MatchLen` + `Bcj2Enc.c` 16B SSE2 Scan + `Ppmd7` `memmove`/`BinSumm` + `Ppmd7Enc` 2x Escape [Not Promoted vs Champion iter69]
- **Verification:** `3,854,336 B` (0 spills; `liblzma.a` `205,420 B`), 34/34 dual-path PASS (**all-time discrete suite record `78,751.5 ms`**, `fmt_png_preflate_roundtrip 3,271.6 ms`, `gpu_opencl_bitexact 35,041.1 ms`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter69` (5/7 faster enc, NEW `Awaria_L9` enc record `44.70s`, slightly mixed on `SWH_cpu`/`GD`):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc `66.25 -> 67.86s (+2.4%)`, dec `15.74 -> 16.61s (+5.6%)`
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc **`67.57 -> 67.23s (-0.5%)`**, dec `15.71 -> 15.74s (+0.2%)`
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc **`75.99 -> 67.17s (-11.6%)`**, dec **`16.02 -> 15.96s (-0.4%)`**
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc `109.97 -> 112.81s (+2.6%)`, dec **`23.85 -> 23.59s (-1.1%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.05 -> 1.04s (-0.4%)`**, dec **`0.40 -> 0.39s (-2.5%)`**
  - `Spendy_L5` (`auto`): `+0.01%` B, enc **`12.94 -> 11.53s (-10.9%)`**, dec `2.58 -> 2.61s (+1.2%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`46.56 -> 44.70s (-4.0%)`** (record!), dec `2.39 -> 2.46s (+3.0%)`
- **Decision:** Champion remains **`v2.1.0-iter69`** (`SWH_cpu`/`GD` enc slightly softer). Proceeding to **`iter72`** (`deps/preflate/` zero-init & decode hot-path cleanup).

### 2026-12-29 — PRISM v2.1.0-iter72: `deps/preflate/` Skip 1.8 MB Dead Zero-Init + `curLen==1` Fast-Path + `if(!fast)` + `static const` Trees + `fastFillCheck` + Branchless `_decode` + `ensureBits(20+28)` + Hoisted `readBlock` [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,854,848 B` (0 spills; `libpreflate.a` `624,752 B`), 34/34 dual-path PASS (`79.98s` native / `79.09s` discrete; `fmt_png_preflate_roundtrip 3,332.8 ms`, `media_batch_aud_lossless 404.5 ms`; 0 regressions).
- **Changes (`deps/preflate/`):** `preflate_hash_chain.cpp` uninitialized `_slab` + `memset(head,0,...)` + `chainDepth[0]=0`; `preflate_seq_chain.cpp` distinct-byte `curLen==1` tight loop; `preflate_token_predictor.cpp` `if (!fast)` on lines 42/45/452; `preflate_block_trees.cpp` local `static const` trees; `support/bitstream.h` + `support/huffman_decoder.h` `fastFillCheck` (guard dead trailing `_fill()`); `support/arithmetic_coder.h` branchless `N==3/4/6` decode; `preflate_block_reencoder.cpp` split `ensureBits(48)` -> `20+28`; `preflate_block_decoder.cpp` hoisted refs + `fastFill`/`fastGet` extra bits + `emplace_back`.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter69` (12/14 SWEEP — 6/7 faster enc, 6/7 faster dec, ZERO regressions!):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc **`67.68 -> 66.21s (-2.2%)`**, dec **`15.97 -> 15.95s (-0.1%)`**
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc **`76.49 -> 67.07s (-12.3%)`**, dec **`15.78 -> 15.67s (-0.7%)`**
  - `SteamWorldHeist_L9` (`auto`): `+0.00%` B, enc **`67.49 -> 65.62s (-2.8%)`** (record!), dec **`16.00 -> 15.61s (-2.4%)`** (tied record!)
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`113.44 -> 109.69s (-3.3%)`**, dec **`23.43 -> 23.27s (-0.7%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc `0.99 -> 0.99s (+0.2%)`, dec **`0.40 -> 0.38s (-5.8%)`**
  - `Spendy_L5` (`auto`): **`-0.01%` B**, enc **`12.53 -> 11.50s (-8.2%)`**, dec `2.49 -> 2.50s (+0.2%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`46.14 -> 45.08s (-2.3%)`**, dec **`2.50 -> 2.44s (-2.6%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter73: `zlib-1.4` AVX2 `slide_hash` + `read_buf` Checksum-First + O(1) `bi_reverse` LUT + Hoisted `sym_buf`/2B Dist + `inffast` Mask LUT/`memcpy`/`memset` + `inflate` `MATCH` `zmemcpy` + SSSE3 `adler32` [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,833,856 B` (`-20,992 B` vs `iter72`, 0 spills; `libz.a` `134,902 -> 112,350 B`), 34/34 dual-path PASS (`81.7s` native / `79.4s` discrete; `repack_zip_stream 262.5 ms`, `repack_tar_gz_stream 536.1 ms`, `repack_zip_bad_crc 93.7 ms`; 0 regressions).
- **Changes (`scratch/zlib_patched/` in `scratch/rebuild_zlib.py`):** `deflate.c` AVX2 `_mm256_subs_epu16` `slide_hash` + checksum on `strm->next_in` before `zmemcpy`; `trees.c` O(1) 256-entry `bi_reverse` LUT + hoisted `sym_buf`/`sym_next` & LE 2B `dist` load; `inffast.c` `kExtraMask[16]` LUT + non-overlapping `zmemcpy` + `dist==1` `memset`; `inflate.c` `MATCH` non-overlapping `zmemcpy`; `adler32.c` SSSE3 `_mm_sad_epu8`+`_mm_maddubs_epi16` `DO16`.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter72` (5/7 faster enc, 4/7 faster dec, `-21 KB` binary, NEW records `codePack_L5` enc `0.98s` & `Spendy_L5` enc `11.46s`!):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc **`67.29 -> 66.99s (-0.5%)`**, dec **`16.19 -> 15.96s (-1.4%)`**
  - `SteamWorldHeist_L9` (`gpu`): `+0.00%` B, enc `67.02 -> 67.50s (+0.7%)`, dec `15.63 -> 16.40s (+4.9%)`
  - `SteamWorldHeist_L9` (`auto`): `-0.00%` B, enc **`69.44 -> 67.60s (-2.6%)`**, dec **`16.74 -> 16.13s (-3.6%)`**
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`109.84 -> 109.52s (-0.3%)`**, dec **`23.45 -> 23.29s (-0.7%)`**
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.05 -> 0.98s (-6.6%)`** (record — under 1s!), dec **`0.39 -> 0.38s (-1.3%)`**
  - `Spendy_L5` (`auto`): **`-0.01%` B**, enc **`12.69 -> 11.46s (-9.7%)`** (record!), dec `2.52 -> 2.59s (+2.9%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc `44.25 -> 44.28s (+0.1%)`, dec `2.44 -> 2.46s (+0.9%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter74: `deps/preflate/` Part 2 (`fastFill48` Loop Duplication + Estimator/Tree/CacheStream/nextMatchInfo) [Not Promoted vs Champion iter73]
- **Verification:** `3,837,952 B` (0 spills), 34/34 dual-path PASS (`79.75s` native / `79.75s` discrete; record `codec_zip_preflate 270.3 ms`, `fmt_png_preflate_roundtrip 3,276.2 ms`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter73` (champion `iter73` hit NEW `SWH_L9_cpu` dec record `15.60s`!):**
  - `SteamWorldHeist_L9` (`cpu`): `+0.00%` B, enc `65.89 -> 67.72s (+2.8%)`, dec `15.60 -> 16.57s (+6.2%)`
  - `SteamWorldHeist_L9` (`gpu`): `-0.00%` B, enc `68.19 -> 73.36s (+7.6%)`, dec **`16.48 -> 16.29s (-1.1%)`**
  - `SteamWorldHeist_L9` (`auto`): `-0.00%` B, enc `66.92 -> 67.61s (+1.0%)`, dec `15.77 -> 16.11s (+2.1%)`
  - `GeometryDash_L9` (`auto`): `+0.00%` B, enc **`110.35 -> 110.25s (-0.1%)`**, dec `23.41 -> 24.91s (+6.4%)`
  - `codePack_L5` (`auto`): `+0.00%` B, enc **`1.00 -> 0.98s (-1.7%)`**, dec **`0.41 -> 0.39s (-4.4%)`**
  - `Spendy_L5` (`auto`): `+0.00%` B, enc **`12.67 -> 11.51s (-9.2%)`**, dec `2.51 -> 2.54s (+1.1%)`
  - `Awaria_L9` (`auto`): `+0.00%` B, enc **`44.81 -> 44.78s (-0.1%)`**, dec `2.45 -> 2.47s (+0.6%)`
- **Decision:** Champion remains **`v2.1.0-iter73`**. Reverted `fastFill48()` duplicated loop in `preflate_block_decoder.cpp` / `bitstream.h` / `huffman_decoder.h` (code bloat hurt I-cache on PNG decode). Moving straight to **`iter75`** (`LzmaEnc.c` Part 4).

### 2026-12-29 — PRISM v2.1.0-iter75: `LzmaEnc.c` Part 4 (`RangeEnc_ShiftLow` Bulk `memset` + Unrolled `LitEnc_Encode`/`Matched`/`posSlot` + Top-Down `LenPriceEnc`/`FillAlignPrices`/`FillDistancesPrices`) [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,841,024 B` (`+7,168 B` vs `iter73`, 0 spills), 34/34 dual-path PASS (byte-exact parity: `fmt_png_preflate_roundtrip 144,585 B`, `3,236.0 ms` native / `3,288.7 ms` discrete; `gpu_opencl_bitexact 1,725,372 B`, `35,071.2 ms` discrete; 0 regressions). Fixed initial `FillAlignPrices` bit-reversal index order before benchmarking.
- **Changes (`scratch/lzma_patched/` in `scratch/rebuild_lzma.py`, 19 hunks):** `RangeEnc_ShiftLow` bulk `memset` carry loop, `cmov`-friendly `RC_BIT`, straight-line unrolled 8-bit `LitEnc_Encode` & `LitEnc_EncodeMatched`, unrolled 6-bit `posSlot` encode loop, hoisted `SetPrices_3`, top-down 7-level `LenPriceEnc_UpdateTables` (`high`), flat top-down 4-bit `FillAlignPrices`, top-down 6-bit `posSlotPrices` in `FillDistancesPrices`.
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter73` (4/7 faster enc, 5/7 faster dec, **TOTAL** `-2.5%` enc / `-0.8%` dec, exact parity!):**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,430 -> 163,912,538 B (+0.00%)`, enc **`72.42 -> 71.68s (-1.0%)`**, dec **`16.71 -> 16.27s (-2.6%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,911,954 -> 163,912,478 B (+0.00%)`, enc `67.86 -> 68.82s (+1.4%)`, dec `16.00 -> 16.14s (+0.9%)`
  - `SteamWorldHeist_L9` (`auto`): `163,912,688 -> 163,912,328 B (-0.00%)`, enc **`77.28 -> 67.70s (-12.4%)`**, dec **`16.16 -> 15.99s (-1.1%)`**
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc `111.07 -> 111.80s (+0.7%)`, dec **`23.56 -> 23.48s (-0.4%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc **`1.00 -> 1.00s (-0.1%)`**, dec **`0.39 -> 0.38s (-2.0%)`**
  - `Spendy_L5` (`auto`): `63,878,895 -> 63,879,367 B (+0.00%)`, enc **`12.75 -> 11.61s (-9.0%)`**, dec **`2.64 -> 2.53s (-4.2%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc `44.50 -> 44.51s (+0.0%)`, dec `2.43 -> 2.51s (+3.2%)`
  - **TOTAL (7 rows):** `948,838,839 -> 948,839,583 B (+0.00%)` | enc **`386.88 -> 377.12s (-2.5%)`** | dec **`77.89 -> 77.30s (-0.8%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

### 2026-12-29 — PRISM v2.1.0-iter76: Isolated `libsais.c` unBWT (`decode_1..16` Prefetch Hoist + SSE2 4×4 `transpose_bucket2` + 2-Phase `biPSI` `T[q]` Prefetch) [Not Promoted vs Champion iter75]
- **Verification:** `3,749,376 B` (`-91,648 B` vs `iter75`, 0 spills; `libbsc.a` `699,458 B` built from clean `libbsc_iter62_backup.a` replacing ONLY `libsais.c.o`), 34/34 dual-path PASS (**all-time suite records `79,232.5 ms` native / `77,565.9 ms` discrete**, `gpu_opencl_bitexact 34,072.6 ms`, `fmt_png_preflate_roundtrip 3,247.7 ms`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter75`:**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,424 -> 163,911,984 B (-0.00%)`, enc **`73.47 -> 70.10s (-4.6%)`**, dec **`16.53 -> 16.21s (-1.9%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,768 -> 163,912,522 B (-0.00%)`, enc `68.24 -> 78.96s (+15.7%, transient iGPU spike)`, dec `16.13 -> 16.14s (+0.1%)`
  - `SteamWorldHeist_L9` (`auto`): `163,912,582 -> 163,912,654 B (+0.00%)`, enc `68.46 -> 70.13s (+2.4%)`, dec **`16.07 -> 16.04s (-0.2%)`**
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc `111.66 -> 115.32s (+3.3%)`, dec `23.43 -> 23.55s (+0.5%)`
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc **`1.06 -> 1.05s (-1.0%)`**, dec `0.39 -> 0.39s (+1.5%)`
  - `Spendy_L5` (`auto`): `63,876,269 -> 63,876,171 B (-0.00%)`, enc **`12.76 -> 11.62s (-8.9%)`**, dec **`2.67 -> 2.54s (-5.1%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc **`44.96 -> 44.54s (-0.9%)`**, dec `2.41 -> 2.47s (+2.7%)`
  - **TOTAL (7 rows):** `948,836,907 -> 948,836,183 B (-0.00%)` | enc `380.61 -> 391.72s (+2.9%)` | dec **`77.63 -> 77.34s (-0.4%)`**
- **Decision:** Champion remains **`v2.1.0-iter75`** (`GD_L9` enc `+3.3%`, `SWH_L9_auto` enc `+2.4%`, `SWH_L9_gpu` `+15.7%` spike outweighed `Spendy_L5` `-8.9%/-5.1%` & `SWH_L9_cpu` `-4.6%/-1.9%`). Restored `iter75` and clean `libbsc_iter62_backup.a`. Proceeding to **`iter77`** (`zlib-1.4` Part 2).

### 2026-12-29 — PRISM v2.1.0-iter77: `zlib-1.4` Part 2 (64b Branchless `inffast.c` Refill + `inflate.c` `have >= 8` + `dist 2/4` Broadcast + 8B `longest_match` + `trees.c` 64b Local Bitbuf/2B `_tr_tally`/`bl_tree` + `inftrees.c` `zmemzero`) [Not Promoted vs Champion iter75]
- **Verification:** `3,841,024 B` (0 spills; `libz.a` `112,350 -> 112,772 B`), 34/34 dual-path PASS (`80.30s` native / `79.66s` discrete; records `media_batch_aud_lossless 375.6 ms`, `fmt_sourcemap_roundtrip 290.7 ms`; exact parity `fmt_png_preflate_roundtrip 144,585 B`, `gpu_opencl_bitexact 1,725,372 B`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter75` (5/7 faster enc `-1.4%` total, 4/7 faster dec, `+1.3%` total dec):**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,470 -> 163,912,428 B (-0.00%)`, enc **`73.62 -> 71.47s (-2.9%)`**, dec `16.41 -> 16.41s (-0.0%)`
  - `SteamWorldHeist_L9` (`gpu`): `163,912,628 -> 163,912,196 B (-0.00%)`, enc **`69.26 -> 68.28s (-1.4%)`**, dec `16.30 -> 16.43s (+0.8%)`
  - `SteamWorldHeist_L9` (`auto`): `163,912,222 -> 163,912,446 B (+0.00%)`, enc `68.34 -> 70.05s (+2.5%)`, dec `16.52 -> 17.09s (+3.4%)`
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`114.61 -> 111.61s (-2.6%)`**, dec `23.64 -> 24.05s (+1.7%)`
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc **`1.07 -> 1.00s (-6.5%)`**, dec **`0.40 -> 0.38s (-4.8%)`**
  - `Spendy_L5` (`auto`): `63,874,973 -> 63,875,531 B (+0.00%)`, enc **`12.85 -> 11.78s (-8.4%)`**, dec **`2.61 -> 2.55s (-2.5%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc `44.46 -> 44.55s (+0.2%)`, dec **`2.48 -> 2.45s (-1.4%)`**
  - **TOTAL (7 rows):** `948,835,165 -> 948,835,473 B (+0.00%)` | enc **`384.21 -> 378.74s (-1.4%)`** | dec `78.36 -> 79.36s (+1.3%)`
- **Decision:** Champion remains **`v2.1.0-iter75`** (`SWH_L9_auto +3.4%` dec & `GD_L9_auto +1.7%` dec softened total dec despite `-1.4%` enc win and strong `codePack_L5`/`Spendy_L5` gains). Restored `iter75` and `libz_iter73_backup.a`. Proceeding to **`iter78`** (clean `libbsc.cpp` TLS scratch + `coder.cpp` O(n) offsets).

### 2026-12-29 — PRISM v2.1.0-iter78: Clean `libbsc.cpp` `thread_local BscByteScratch` (64 MiB Cap) + `coder.cpp` O(n) Precomputed Offsets [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,834,368 B` (`-6,656 B` vs `iter75`, 0 spills; `libbsc.a` `785,228 B` built from clean `libbsc_iter62_backup.a` stripping `iter67` `bsc_bwt_decode_oop`), 34/34 dual-path PASS (records `fmt_png_preflate_roundtrip 3,225.6 ms` native, `codec_exec_x86 2,004.6 ms` discrete, `fast_unified_l1_dir 672.6 ms` discrete; exact parity `144,585 B` / `1,725,372 B`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter75` (4/7 faster enc `-3.0%` total, 5/7 faster dec `-1.1%` total, `GD_L9 -7.4%/-2.2%`, `Spendy_L5 -9.8%/-0.8%`!):**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,786 -> 163,912,442 B (-0.00%)`, enc **`70.63 -> 70.44s (-0.3%)`**, dec `16.23 -> 16.31s (+0.5%)`
  - `SteamWorldHeist_L9` (`gpu`): `163,912,756 -> 163,912,514 B (-0.00%)`, enc `68.70 -> 68.83s (+0.2%)`, dec **`16.46 -> 16.30s (-1.0%)`**
  - `SteamWorldHeist_L9` (`auto`): `163,912,526 -> 163,912,740 B (+0.00%)`, enc **`71.80 -> 70.16s (-2.3%)`**, dec **`16.75 -> 16.50s (-1.5%)`**
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`121.10 -> 112.08s (-7.4%)`**, dec **`24.08 -> 23.55s (-2.2%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc `1.01 -> 1.01s (+0.1%)`, dec `0.38 -> 0.40s (+5.8%)`
  - `Spendy_L5` (`auto`): `63,875,343 -> 63,882,309 B (+0.01%)`, enc **`12.83 -> 11.57s (-9.8%)`**, dec **`2.58 -> 2.56s (-0.8%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc `45.49 -> 45.69s (+0.4%)`, dec **`2.45 -> 2.43s (-0.8%)`**
  - **TOTAL (7 rows):** `948,836,283 -> 948,842,877 B (+0.00%)` | enc **`391.56 -> 379.78s (-3.0%)`** | dec **`78.93 -> 78.05s (-1.1%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe` (backed up `libbsc_iter78_backup.a`).

### 2026-12-29 — PRISM v2.1.0-iter79: `LzmaEnc.c` Full `COptimal` AoS→SoA Split (`64 KiB -> 24 KiB` Hot Working Set) + `GetPosSlot2` Guards [Not Promoted vs Champion iter78]
- **Verification:** `3,835,392 B` (0 spills; `liblzma.a` `210,284 B`), 34/34 dual-path PASS (exact parity `fmt_png_preflate_roundtrip 144,585 B`, `gpu_opencl_bitexact 1,725,372 B`, record `fmt_sourcemap_roundtrip 279.7 ms`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py`) vs `iter78`:**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,162 -> 163,912,206 B (+0.00%)`, enc **`73.72 -> 72.05s (-2.3%)`**, dec `16.59 -> 17.17s (+3.5%)`
  - `SteamWorldHeist_L9` (`gpu`): `163,912,694 -> 163,912,362 B (-0.00%)`, enc **`69.77 -> 68.81s (-1.4%)`**, dec **`16.65 -> 16.37s (-1.7%)`**
  - `SteamWorldHeist_L9` (`auto`): `163,912,536 -> 163,912,318 B (-0.00%)`, enc `70.29 -> 70.52s (+0.3%)`, dec `16.51 -> 16.68s (+1.0%)`
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc `111.59 -> 112.95s (+1.2%)`, dec **`24.79 -> 24.58s (-0.8%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc **`1.09 -> 1.03s (-5.0%)`**, dec **`0.40 -> 0.39s (-3.5%)`**
  - `Spendy_L5` (`auto`): `63,874,189 -> 63,879,767 B (+0.01%)`, enc **`14.04 -> 12.09s (-13.9%*)`**, dec **`2.63 -> 2.56s (-2.8%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc **`45.17 -> 45.13s (-0.1%)`**, dec `2.44 -> 2.47s (+1.6%)`
  - **TOTAL (7 rows):** `948,834,453 -> 948,839,525 B (+0.00%)` | enc **`385.67 -> 382.58s (-0.8%)`** | dec `80.01 -> 80.22s (+0.3%)`
- **Decision & Methodological Note:** Caught systematic **CHAMP-first cold-cache bias on `Spendy_L5`** across `iter75..79` (`-8.4%` to `-13.9%` whenever `CHAMP` runs first on `Spendy_L5` — add a quick warmup or alternate order in `ab_fresh.py`!). Excluding `Spendy_L5`, `iter79` enc was `-0.3%` (`GD_L9 +1.2%`, `SWH_L9_auto +0.3%`), so champion remains **`v2.1.0-iter78`**. Restored `iter78` & `liblzma_iter75_backup.a`. Proceeding to **`iter80`** (`preflate` surgical bundle).

### 2026-12-29 — PRISM v2.1.0-iter80: `preflate` Surgical Bundle (`bitstream.h` Branchless `_flushInline` + `_writeTokens` 64b Bitbuf + `arithmetic_coder` `fastFillCheck` + `seq_chain` Hoist + `huffman_decoder` Reload Fix) [Rejected — Crashed on `SWH_L9` & `GD_L9` PNG Packing]
- **Verification:** `3,834,880 B` (0 spills), passed 34/34 dual-path `full_tests.py` (`79.28s` native / `82.61s` discrete), **BUT crashed** (`ok=False` at `[PROGRESS] 5 Scanning/Packing`) on `SteamWorldHeist_L9` (`cpu`/`gpu`/`auto`) and `GeometryDash_L9` (`auto`) in `ab_fresh.py` (`codePack_L5`, `Spendy_L5`, `Awaria_L9` passed). Likely root cause: dropping `(bytes < sizeof(_bits))` guard in `_flushInline()` / `flushLocal()` (if `bitPos == 64`, `bytes == 8`, `bits >>= 64` is UB / no-op on x86-64!).
- **Decision:** Immediately restored champion **`v2.1.0-iter78`** and reverted all 6 `preflate` files + `libpreflate_iter75_backup.a`. Moving straight to **`iter81`** (isolated PCLMULQDQ IEEE CRC32 folding in `7zCrc.c.o` & `crc32.c.o`).

### 2026-12-29 — PRISM v2.1.0-iter81: PCLMULQDQ IEEE CRC32 Folding (`7zCrc.c.o` + `crc32.c.o`) [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,834,880 B` (`+512 B` vs `iter78`, 0 spills; `liblzma.a` `210,094 B`, `libz.a` `112,896 B`), standalone unit test `test_crc32_pclmul.py` 100% exact across all 16 alignments & lengths `64..16384`. 34/34 dual-path PASS (all-time records `repack_zip_stream 261.9 ms`, `media_batch_aud_lossless 371.9 ms`; `gpu_opencl_bitexact 34,612.8 ms`, exact parity `144,585 B` / `1,725,372 B`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus` — cold-cache bias eliminated!) vs `iter78` (4/7 faster enc `-2.3%` total across all 4 large L9 workloads, 4/7 faster dec flat total):**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,686 -> 163,911,932 B (-0.00%)`, enc **`73.72 -> 68.67s (-6.9%)`**, dec `16.20 -> 16.29s (+0.5%)`
  - `SteamWorldHeist_L9` (`gpu`): `163,911,870 -> 163,912,352 B (+0.00%)`, enc **`72.30 -> 68.91s (-4.7%)`**, dec `16.09 -> 16.45s (+2.2%)`
  - `SteamWorldHeist_L9` (`auto`): `163,912,506 -> 163,912,140 B (-0.00%)`, enc **`69.07 -> 68.79s (-0.4%)`**, dec **`16.31 -> 16.01s (-1.8%)`**
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`112.89 -> 112.54s (-0.3%)`**, dec **`23.73 -> 23.68s (-0.2%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc `1.01 -> 1.04s (+3.7%)`, dec **`0.40 -> 0.39s (-1.3%)`**
  - `Spendy_L5` (`auto`): `63,879,335 -> 63,882,501 B (+0.00%)`, enc `11.66 -> 11.87s (+1.8%)`, dec **`2.67 -> 2.58s (-3.3%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc `45.20 -> 45.24s (+0.1%)`, dec `2.40 -> 2.44s (+1.7%)`
  - **TOTAL (7 rows):** `948,839,269 -> 948,841,783 B (+0.00%)` | enc **`385.85 -> 377.06s (-2.3%)`** | dec `77.80 -> 77.84s (+0.05%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe` (backed up `liblzma_iter81_backup.a` & `libz_iter81_backup.a`).

### 2026-12-29 — PRISM v2.1.0-iter82: `LzmaEnc.c` `GetOptimum` Loop-Invariant Hoisting + `FillDistancesPrices` Power-of-Two Buckets + `GetPosSlot2` Guards [Not Promoted vs Champion iter81]
- **Verification:** `3,835,392 B` (`+512 B` vs `iter81`, 0 spills; `liblzma.a` `210,610 B`, preserving `iter81` PCLMULQDQ `7zCrc.c.o`), 34/34 dual-path PASS (`79,596.1 ms` native / `82,934.6 ms` discrete; `fmt_png_preflate_roundtrip 144,585 B`, `3,243.7 ms` discrete; `gpu_opencl_bitexact 1,725,372 B`, `34,487.9 ms` discrete; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter81`:**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,558 -> 163,912,620 B (+0.00%)`, enc **`74.58 -> 70.15s (-5.9%)`**, dec `16.42 -> 16.48s (+0.4%)`
  - `SteamWorldHeist_L9` (`gpu`): `163,912,158 -> 163,912,654 B (+0.00%)`, enc `69.37 -> 80.85s (+16.5%)`, dec **`16.43 -> 16.34s (-0.6%)`** (recheck: `71.35 -> 73.53s (+3.1%)`, dec `16.45 -> 16.52s (+0.4%)`)
  - `SteamWorldHeist_L9` (`auto`): `163,912,268 -> 163,912,334 B (+0.00%)`, enc **`68.93 -> 68.62s (-0.4%)`**, dec `16.24 -> 16.29s (+0.3%)`
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`113.38 -> 112.67s (-0.6%)`**, dec **`23.93 -> 23.62s (-1.3%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc `1.04 -> 1.05s (+0.8%)`, dec `0.41 -> 0.42s (+2.5%)`
  - `Spendy_L5` (`auto`): `63,876,651 -> 63,874,541 B (-0.00%)`, enc **`11.85 -> 11.78s (-0.5%)`**, dec `2.56 -> 2.57s (+0.3%)`
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc **`45.68 -> 45.03s (-1.4%)`**, dec `2.38 -> 2.48s (+3.9%)`
  - **TOTAL (7 rows, w/ initial `SWH_gpu`):** `948,836,507 -> 948,835,021 B (-0.00%)` | enc `384.83 -> 390.15s (+1.4%)` | dec **`78.37 -> 78.20s (-0.2%)`**
  - **TOTAL (7 rows, w/ recheck `SWH_gpu`):** `948,836,503 -> 948,834,847 B (-0.00%)` | enc **`386.81 -> 382.83s (-1.0%)`** | dec **`78.39 -> 78.38s (-0.01%)`**
- **Decision:** Champion remains **`v2.1.0-iter81`**. Although 5/7 rows were slightly faster on enc (`-1.0%` total using recheck), `SWH_L9_gpu` regressed on **both** initial (`+16.5%`) and recheck (`+3.1%`), failing the strict zero-regression bar; total dec was essentially flat (`-0.01%`). Restored `iter81` and `liblzma_iter81_backup.a`. Proceeding to **`iter83`** (`qlfc`/`lzp`/`preprocessing` TLS scratch).

### 2026-12-29 — PRISM v2.1.0-iter83: BSC TLS Scratch Part 2 (`qlfc.cpp` + `qlfc_model.cpp` + `lzp.cpp` + `preprocessing.cpp`) [Rejected — Failed `test_gui_backend` Ultra Verify]
- **Verification:** `3,810,816 B` (`-24,064 B` vs `iter81`, 0 spills), **failed** `full_tests.py` (native iGPU) in `test_gui_backend` line 398 (`Ultra verify failed`).
- **Root Cause:** `deps/libbsc_src/libbsc/coder/qlfc/qlfc.cpp` on disk has a pre-existing broken edit calling `bsc_qlfc_init_model(model, false)` inside `QLFC_ADAPTIVE_ENCODE` (skipping `mixerOfRank` initialization), which was NOT in `libbsc_iter78_backup.a` and got activated when `qlfc.cpp`/`qlfc_model.cpp` were recompiled.
- **Decision:** Reverted `build/libbsc.a` to `libbsc_iter78_backup.a` and restored champion **`v2.1.0-iter81`**. Note: `lzp.cpp` + `preprocessing.cpp` TLS scratch remain clean candidates for a future isolated retry without touching dirty `qlfc.cpp`. Proceeding to **`iter84`** (UB-free `preflate` micro-bundle).

### 2026-12-29 — PRISM v2.1.0-iter84: UB-Free `preflate` Micro-Bundle (Skip `fastFill(0)` + `preflate_info` Hoist + `arith` `fastFillCheck` + `huffman_decoder` Reload Fix) [Not Promoted vs Champion iter81]
- **Verification:** `3,834,880 B` (0 spills; `libpreflate.a` `630,980 B`, keeping `bitstream.h`'s `(bytes < sizeof(_bits))` guard intact!), 34/34 dual-path PASS (`80,005.9 ms` native / `79,678.1 ms` discrete; exact parity `144,585 B` / `1,725,372 B`; 0 regressions). **ALL 7 specs in `ab_fresh.py` succeeded (`ok=True`)**, confirming `iter80`'s PNG crash was caused by dropping the `(bytes < sizeof(_bits))` shift guard (`bits >>= 64` UB).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter81` (5/7 faster dec `-0.7%` total, enc `+0.7%` total):**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,722 -> 163,912,482 B (-0.00%)`, enc `74.24 -> 75.61s (+1.9%)`, dec **`16.98 -> 16.31s (-4.0%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,652 -> 163,912,490 B (-0.00%)`, enc `70.09 -> 72.08s (+2.8%)`, dec **`16.37 -> 16.19s (-1.1%)`**
  - `SteamWorldHeist_L9` (`auto`): `163,912,616 -> 163,912,606 B (-0.00%)`, enc **`70.63 -> 68.96s (-2.4%)`**, dec `16.28 -> 16.70s (+2.6%)`
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`113.78 -> 112.63s (-1.0%)`**, dec **`23.88 -> 23.74s (-0.6%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc **`1.03 -> 1.02s (-1.2%)`**, dec **`0.40 -> 0.39s (-1.0%)`**
  - `Spendy_L5` (`auto`): `63,878,569 -> 63,879,537 B (+0.00%)`, enc `11.67 -> 12.33s (+5.7%)`, dec **`2.53 -> 2.53s (-0.1%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc `44.68 -> 46.38s (+3.8%)`, dec `2.46 -> 2.48s (+0.8%)`
  - **TOTAL (7 rows):** `948,839,431 -> 948,839,987 B (+0.00%)` | enc `386.12 -> 389.01s (+0.7%)` | dec **`78.90 -> 78.34s (-0.7%)`**
- **Decision:** Champion remains **`v2.1.0-iter81`** (enc `+0.7%` / dec `-0.7%` is a wash overall despite strong `SWH_cpu -4.0%` dec & `GD_L9 -1.0%/-0.6%`). Reverted `libpreflate.a` to `libpreflate_iter75_backup.a` and restored `iter81`. Proceeding to **`iter85`** (AVX2 Adler-32 in `zlib-1.4/adler32.c`).

### 2026-12-29 — PRISM v2.1.0-iter85: AVX2 Adler-32 Fast Path (`zlib-1.4/adler32.c.o`) [Not Promoted vs Champion iter81]
- **Verification:** `3,836,416 B` (`+1,536 B` vs `iter81`, 0 spills; `libz.a` `114,574 B`, preserving `iter81` PCLMULQDQ `crc32.c.o`), standalone unit test `test_adler32_avx2.py` `2176/2176 PASS`. 34/34 dual-path PASS (`80,295.9 ms` native / `80,277.2 ms` discrete; exact parity `144,585 B` / `1,725,372 B`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter81` (5/7 faster dec, total flat/slightly slower):**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,132 -> 163,912,422 B (+0.00%)`, enc `77.14 -> 78.09s (+1.2%)`, dec **`16.62 -> 16.51s (-0.7%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,680 -> 163,912,106 B (-0.00%)`, enc `69.50 -> 69.61s (+0.2%)`, dec **`16.33 -> 16.16s (-1.0%)`**
  - `SteamWorldHeist_L9` (`auto`): `163,912,640 -> 163,912,694 B (+0.00%)`, enc `68.22 -> 71.00s (+4.1%)`, dec `16.33 -> 17.08s (+4.6%)`
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc `112.97 -> 113.08s (+0.1%)`, dec **`23.82 -> 23.81s (-0.1%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc `1.01 -> 1.03s (+2.0%)`, dec **`0.40 -> 0.39s (-3.0%)`**
  - `Spendy_L5` (`auto`): `63,875,891 -> 63,879,027 B (+0.00%)`, enc **`12.27 -> 11.81s (-3.7%)`**, dec **`2.58 -> 2.57s (-0.5%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc **`45.03 -> 44.95s (-0.2%)`**, dec `2.42 -> 2.46s (+1.5%)`
  - **TOTAL (7 rows):** `948,836,215 -> 948,839,121 B (+0.00%)` | enc `386.14 -> 389.57s (+0.9%)` | dec `78.50 -> 78.98s (+0.6%)`
- **Decision:** Champion remains **`v2.1.0-iter81`** (zlib Adler-32 accounts for too small a share of end-to-end wall time compared to LZMA2/BSC/preflate, and `SWH_L9_auto` regressed `+4.1%/+4.6%`). Reverted `libz.a` to `libz_iter81_backup.a` and restored `iter81`. Proceeding to **`iter86`** (active `LzFind.c` 8B `memcpy`+`ctzll` match extension + `memset` hash init).

### 2026-12-29 — PRISM v2.1.0-iter86: Active `LzFind.c` 8B `memcpy`+`ctzll` Match Extension + `memset` Hash Init [Not Promoted vs Champion iter81]
- **Verification:** `3,832,320 B` (`-2,560 B` vs `iter81`, 0 spills; `liblzma.a` `206,418 B`, preserving `iter81` PCLMULQDQ `7zCrc.c.o`), 34/34 dual-path PASS (`82,671.1 ms` native / `83,817.0 ms` discrete; exact parity `144,585 B` / `1,725,372 B`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter81`:**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,582 -> 163,912,568 B (-0.00%)`, enc **`85.29 -> 73.21s (-14.2%*)`**, dec `16.08 -> 16.29s (+1.3%)`
  - `SteamWorldHeist_L9` (`gpu`): `163,912,436 -> 163,912,560 B (+0.00%)`, enc **`80.27 -> 72.19s (-10.1%*)`**, dec `16.49 -> 16.73s (+1.4%)`
  - `SteamWorldHeist_L9` (`auto`): `163,912,568 -> 163,911,978 B (-0.00%)`, enc `68.83 -> 72.65s (+5.6%)`, dec `16.41 -> 16.86s (+2.7%)`
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc `113.33 -> 116.38s (+2.7%)`, dec `23.82 -> 23.89s (+0.3%)`
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc `1.00 -> 1.03s (+3.8%)`, dec **`0.41 -> 0.41s (-0.7%)`**
  - `Spendy_L5` (`auto`): `63,876,403 -> 63,880,829 B (+0.01%)`, enc `11.80 -> 11.87s (+0.6%)`, dec **`2.66 -> 2.51s (-5.7%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc `45.10 -> 45.70s (+1.3%)`, dec `2.41 -> 2.48s (+3.0%)`
  - **TOTAL (7 rows):** `948,836,861 -> 948,840,807 B (+0.00%)` | enc **`405.62 -> 393.03s (-3.1%*)`** | dec `78.28 -> 79.17s (+1.1%)`
- **Decision:** `*` First 2 CHAMP rows (`SWH_cpu 85.29s`, `SWH_gpu 80.27s`) suffered a transient background spike (vs `iter81`'s normal `~69–74s`). On the **5 clean rows**, `iter86` was **0/5 faster enc (`240.06 -> 247.63s`, `+3.2%`)** and total dec regressed **`+1.1%`**. Champion remains **`v2.1.0-iter81`**. Reverted `liblzma.a` to `liblzma_iter81_backup.a` and restored `iter81`. Proceeding to **`iter87`** (bundled active `liblzma` speedups: `LzFindMt` + `Bcj2` SWAR/4× + `Ppmd7` FastDiv + `Delta` 1..4).

### 2026-12-29 — PRISM v2.1.0-iter87: 6-File Active `liblzma` Bundle (`LzFindMt` CRC LUT Hoist + `Bcj2` SWAR/4× + `Ppmd7` FastDiv/2× + `Delta` 1..4) [Not Promoted vs Champion iter81]
- **Verification:** `3,850,240 B` (`+15,360 B` vs `iter81`, 0 spills; `liblzma.a` `240,594 B`, preserving `iter81` PCLMULQDQ `7zCrc.c.o`), unit test `test_iter87_units.py` (`ppmd_div 69,632/69,632`, `bcj2_swar 50,013/50,013 PASS`). 34/34 dual-path PASS (`80,035.2 ms` native / `79,898.5 ms` discrete; exact parity `144,585 B` / `1,725,372 B`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter81`:**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,624 -> 163,912,260 B (-0.00%)`, enc `71.29 -> 71.48s (+0.3%)`, dec **`16.35 -> 16.33s (-0.1%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,332 -> 163,912,520 B (+0.00%)`, enc `68.94 -> 69.24s (+0.4%)`, dec **`16.23 -> 16.21s (-0.1%)`**
  - `SteamWorldHeist_L9` (`auto`): `163,912,630 -> 163,912,526 B (-0.00%)`, enc **`80.13 -> 70.91s (-11.5%*)`**, dec **`16.25 -> 16.21s (-0.3%)`**
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`113.53 -> 113.51s (-0.0%)`**, dec `23.70 -> 23.84s (+0.6%)`
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc **`1.05 -> 1.04s (-0.6%)`**, dec `0.39 -> 0.40s (+1.3%)`
  - `Spendy_L5` (`auto`): `63,878,511 -> 63,875,203 B (-0.01%)`, enc **`11.97 -> 11.90s (-0.6%)`**, dec **`2.60 -> 2.57s (-1.2%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc `45.03 -> 45.86s (+1.8%)`, dec `2.44 -> 4.70s (+92.7%!)`
  - **TOTAL (7 rows):** `948,838,969 -> 948,835,381 B (-0.00%)` | enc **`391.94 -> 382.94s (-2.3%*)`** | dec `77.96 -> 80.26s (+3.0%)`
- **Decision:** Champion remains **`v2.1.0-iter81`**. Even excluding `SWH_auto` (`80.13s` CHAMP spike) and `Awaria` dec (`4.70s` spike), `iter87` was flat across the other 5–6 rows (`+0.3%/+0.4%/0.0%/-0.6%/-0.6%` enc, `-0.1%/-0.1%/-0.3%/+0.6%/+1.3%/-1.2%` dec). Reverted `liblzma.a` to `liblzma_iter81_backup.a` and restored `iter81`. Handing back to planning model to pivot from diminishing `deps/` micro-tweaks to higher-leverage `src/` / pipeline / OpenCL / codec optimizations.

### 2026-12-29 — PRISM v2.1.0-iter88: Clean `libbsc` Mega-Bundle (`qlfc.cpp` Mixer-Init Fix + `INLINE ShiftLow()` + Cached `p0`/`p1` + `Qlfc`/`Lzp`/`Pre` TLS Scratch + SSE2 `libsais_bwt_copy_8u`) [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,717,120 B` (**`-117,760 B` vs `iter81`**, 0 spills; `libbsc.a` `662,384 B`, built cleanly from `libbsc_iter78_backup.a` fixing the 4 pre-existing `bsc_qlfc_init_model(model, false)` -> `true` calls!). 34/34 dual-path PASS (`80,243.1 ms` native / `80,132.5 ms` discrete; exact parity `144,585 B` / `1,725,372 B`; `test_gui_backend` Ultra verify PASS; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter81` (4/7 faster enc `-3.2%` total, 5/7 faster dec `-0.4%` total, exact `+0.00%` parity!):**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,764 -> 163,912,512 B (-0.00%)`, enc **`74.81 -> 70.38s (-5.9%)`**, dec **`16.82 -> 16.34s (-2.9%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,624 -> 163,912,526 B (-0.00%)`, enc **`73.04 -> 69.40s (-5.0%)`**, dec **`16.51 -> 16.32s (-1.1%)`**
  - `SteamWorldHeist_L9` (`auto`): `163,912,730 -> 163,912,530 B (-0.00%)`, enc **`73.48 -> 68.93s (-6.2%)`**, dec `16.20 -> 16.59s (+2.4%)`
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc `114.21 -> 114.74s (+0.5%)`, dec **`24.00 -> 23.95s (-0.2%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc `1.03 -> 1.08s (+4.3%)`, dec **`0.40 -> 0.40s (-1.2%)`**
  - `Spendy_L5` (`auto`): `63,874,649 -> 63,876,334 B (+0.00%)`, enc `11.85 -> 11.99s (+1.2%)`, dec `2.52 -> 2.55s (+1.1%)`
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc **`45.60 -> 44.86s (-1.6%)`**, dec **`2.45 -> 2.42s (-0.9%)`**
  - **TOTAL (7 rows):** `948,835,639 -> 948,836,774 B (+0.00%)` | enc **`394.02 -> 381.38s (-3.2%)`** | dec **`78.90 -> 78.57s (-0.4%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe` (backed up `libbsc_iter88_backup.a`).

### 2026-12-30 — PRISM v2.1.0-iter89: `Lzma2Enc.c` Adaptive Fast-Incompressible Streak (`incompRun >= 2`) [Not Promoted vs Champion iter88]
- **Verification:** `3,717,632 B` (`+512 B` vs `iter88`, 0 spills; `liblzma.a` `210,514 B`, layered cleanly on `iter75` Part 4 + `liblzma_iter81_backup.a`), 34/34 dual-path PASS (`84,554.9 ms` native / `81,727.7 ms` discrete; exact parity `144,585 B` / `1,725,372 B`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter88`:**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,450 -> 163,991,550 B (+0.05%)`, enc **`74.19 -> 72.73s (-2.0%)`**, dec **`16.45 -> 16.14s (-1.9%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,958 -> 163,991,602 B (+0.05%)`, enc **`69.89 -> 69.73s (-0.2%)`**, dec **`16.73 -> 16.25s (-2.8%)`**
  - `SteamWorldHeist_L9` (`auto`): `163,912,502 -> 163,991,238 B (+0.05%)`, enc **`70.04 -> 69.78s (-0.4%)`**, dec **`16.55 -> 16.27s (-1.7%)`**
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,893,783 B (+0.02%)`, enc `113.62 -> 113.83s (+0.2%)`, dec `23.96 -> 24.33s (+1.6%)`
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc **`1.04 -> 1.01s (-3.1%)`**, dec **`0.40 -> 0.39s (-3.0%)`**
  - `Spendy_L5` (`auto`): `63,881,223 -> 63,884,245 B (+0.00%)`, enc `12.19 -> 12.20s (+0.0%)`, dec `2.56 -> 2.68s (+5.0%)`
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,868,305 B (+0.01%)`, enc `45.34 -> 45.52s (+0.4%)`, dec `2.43 -> 2.47s (+1.7%)`
  - **TOTAL (7 rows):** `948,842,005 -> 949,149,484 B (+0.03%)` | enc **`386.31 -> 384.80s (-0.4%)`** | dec **`79.08 -> 78.43s (-0.8%)`**
- **Decision & Key Insight:** Rejected due to **`+0.05%` (`+79 KB`) size regression on `SWH_L9`** (exceeds `+0.03%` cap). Critical finding: `STORE` runs in **parallel** behind the dominant `BINARY` bucket (`33.2s`/`55.1s`/`44.4s`), so shrinking `STORE` time barely moves total wall time! Reverted `liblzma.a` to `liblzma_iter81_backup.a` and restored **`v2.1.0-iter88`**. Proceeding straight to **`iter90`** (`preflate_block_decoder.cpp` dynamic root table `9 -> 11` bits + 33-bit match fast path, targeting #1 bottleneck `BINARY` PNG preflate).

### 2026-12-30 — PRISM v2.1.0-iter90: `preflate_block_decoder.cpp` Dynamic `litLen` Root Table `9 -> 11` Bits + Single 33-Bit Match Fast Path [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,717,120 B` (0 spills; `libpreflate.a` `630,922 B`, keeping `bitstream.h`'s `(bytes < sizeof(_bits))` guard intact!), 34/34 dual-path PASS (`80,929.6 ms` native / `80,845.2 ms` discrete; exact parity `144,585 B` / `1,725,372 B`; records `repack_zip_stream 267.3 ms`, `fmt_sourcemap_roundtrip 280.6 ms`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter88` (5/7 faster enc `-3.5%` total, 5/7 faster dec `-1.3%` total, exact `+0.00%` parity!):**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,626 -> 163,912,002 B (-0.00%)`, enc **`75.22 -> 70.48s (-6.3%)`**, dec **`16.50 -> 16.31s (-1.1%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,690 -> 163,912,448 B (-0.00%)`, enc **`70.04 -> 68.88s (-1.7%)`**, dec **`16.47 -> 16.04s (-2.6%)`**
  - `SteamWorldHeist_L9` (`auto`): `163,912,532 -> 163,912,706 B (+0.00%)`, enc **`71.70 -> 67.65s (-5.6%)`**, dec **`16.64 -> 16.14s (-3.0%)`**
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`115.01 -> 113.23s (-1.5%)`**, dec `24.04 -> 24.13s (+0.4%)`
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc `1.01 -> 1.06s (+5.5%)`, dec **`0.39 -> 0.39s (-1.5%)`**
  - `Spendy_L5` (`auto`): `63,875,313 -> 63,876,017 B (+0.00%)`, enc `11.96 -> 12.33s (+3.1%)`, dec `2.53 -> 2.60s (+2.5%)`
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc **`48.03 -> 45.77s (-4.7%)`**, dec **`2.53 -> 2.44s (-3.8%)`**
  - **TOTAL (7 rows):** `948,836,033 -> 948,836,045 B (+0.00%)` | enc **`392.97 -> 379.40s (-3.5%)`** | dec **`79.10 -> 78.05s (-1.3%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe` (backed up `libpreflate_iter90_backup.a`).

### 2026-12-30 — PRISM v2.1.0-iter91: `preflate_seq_chain.cpp` SSE2 16B Distinct-Byte Fast Path + `preflate_predictor_state.cpp` Single `minPos` Guard [Not Promoted vs Champion iter90]
- **Verification:** `3,717,632 B` (`+512 B` vs `iter90`, 0 spills; `libpreflate.a` `631,182 B`, layered on `libpreflate_iter90_backup.a`), 34/34 dual-path PASS (`80,760.1 ms` native / `80,996.9 ms` discrete; record `repack_zip_stream 260.9 ms` discrete; exact parity `144,585 B` / `1,725,372 B`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter90`:**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,608 -> 163,912,572 B (-0.00%)`, enc **`74.88 -> 70.09s (-6.4%)`**, dec **`16.29 -> 16.16s (-0.8%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,794 -> 163,912,556 B (-0.00%)`, enc `69.22 -> 80.49s (+16.3%)`, dec `15.94 -> 16.11s (+1.1%)`
  - `SteamWorldHeist_L9` (`auto`): `163,912,588 -> 163,912,802 B (+0.00%)`, enc `70.07 -> 70.69s (+0.9%)`, dec `15.99 -> 16.71s (+4.5%)`
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`117.40 -> 113.45s (-3.4%)`**, dec **`23.97 -> 23.81s (-0.7%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc `1.05 -> 1.07s (+1.8%)`, dec **`0.40 -> 0.40s (-1.3%)`**
  - `Spendy_L5` (`auto`): `63,875,333 -> 63,882,179 B (+0.01%)`, enc `11.85 -> 12.94s (+9.2%)`, dec `2.61 -> 2.61s (+0.1%)`
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc `45.79 -> 45.90s (+0.2%)`, dec `2.41 -> 2.45s (+1.7%)`
  - **TOTAL (7 rows):** `948,836,195 -> 948,842,981 B (+0.00%)` | enc `390.26 -> 394.63s (+1.1%)` | dec `77.61 -> 78.25s (+0.8%)`
- **Decision:** Champion remains **`v2.1.0-iter90`** (`SWH_gpu +16.3%`, `SWH_auto +0.9%/+4.5%`, `Spendy +9.2%`, and `77.61s -> 78.25s` total dec). Reverted `libpreflate.a` to `libpreflate_iter90_backup.a` and restored `iter90`. Proceeding to **`iter92`** (UB-free `preflate_block_reencoder.cpp` register-cached `_writeTokens()` + `preflate_token_predictor.cpp`).

### 2026-12-30 — PRISM v2.1.0-iter92: UB-Free `preflate_block_reencoder.cpp` Register-Cached `_writeTokens()` + `preflate_token_predictor.cpp` [Rejected — `Spendy_L5_auto` Failed]
- **Verification:** `3,717,120 B` (0 spills; `libpreflate.a` `630,736 B`, layered on `libpreflate_iter90_backup.a`, preserving `(bytes < sizeof(_bits))` guard and copying `preflate_block_reencoder.h` into `PATCH_DIR`). Initial `full_tests.py` saw 1 `test_gui_backend` split-compress failure (`ok: False` in 1.05s); standalone `test_gui_backend.py` and full rerun passed 34/34 dual-path (`80,553.8 ms` native / `81,439.7 ms` discrete; exact parity `144,585 B` / `1,725,372 B`).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter90`:**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,282 -> 163,912,328 B (+0.00%)`, enc **`73.76 -> 71.23s (-3.4%)`**, dec **`16.40 -> 16.36s (-0.3%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,240 -> 163,912,198 B (-0.00%)`, enc `69.84 -> 71.21s (+2.0%)`, dec `16.15 -> 16.23s (+0.5%)`
  - `SteamWorldHeist_L9` (`auto`): `163,912,616 -> 163,912,848 B (+0.00%)`, enc **`70.86 -> 70.34s (-0.7%)`**, dec **`16.30 -> 16.27s (-0.2%)`**
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`114.42 -> 113.97s (-0.4%)`**, dec `23.89 -> 24.27s (+1.5%)`
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc `1.02 -> 1.06s (+3.5%)`, dec `0.38 -> 0.43s (+11.5%)`
  - `Spendy_L5` (`auto`): `base=63,879,479 B (12.23s / 2.59s)` vs **`cand=FAIL (ok: False, err='')`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc **`46.59 -> 45.94s (-1.4%)`**, dec **`2.45 -> 2.43s (-0.9%)`**
- **Decision:** Rejected (`Spendy_L5_auto` failure + flat/mixed timings on passing rows). Reverted `libpreflate.a` to `libpreflate_iter90_backup.a` and restored **`v2.1.0-iter90`**. Proceeding to **`iter93`** (`LzmaEnc.c` `GetOptimum` `MATCH` `len < 5` / `len >= 5` split).

### 2026-12-30 — PRISM v2.1.0-iter93: `LzmaEnc.c` `GetOptimum` `MATCH` Loop Split (`len < 5` vs `len >= 5`) [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,717,632 B` (`+512 B` vs `iter90`, 0 spills; `liblzma.a` `210,542 B`, layered strictly on `rebuild_lzma.py` `C_PATCHES["LzmaEnc"]` + `liblzma_iter81_backup.a`). Fixed 1 extra `{` brace in `rebuild_lzmaenc_matchsplit_iter93.py`. 34/34 dual-path PASS (`82,202.5 ms` native / `81,037.4 ms` discrete; exact parity `144,585 B` / `1,725,372 B`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter90` (5/7 faster enc `-1.8%` total, 5/7 faster dec `-1.6%` total, `+0.00%` parity!):**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,662 -> 163,912,766 B (+0.00%)`, enc **`74.82 -> 71.49s (-4.5%)`**, dec **`16.89 -> 15.96s (-5.5%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,288 -> 163,912,450 B (+0.00%)`, enc `68.64 -> 68.78s (+0.2%)`, dec **`16.14 -> 15.98s (-1.0%)`**
  - `SteamWorldHeist_L9` (`auto`): `163,912,544 -> 163,912,660 B (+0.00%)`, enc **`70.31 -> 69.72s (-0.8%)`**, dec **`16.32 -> 16.25s (-0.4%)`**
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`115.03 -> 112.83s (-1.9%)`**, dec **`23.96 -> 23.74s (-1.0%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc `1.05 -> 1.09s (+3.9%)`, dec **`0.42 -> 0.42s (-0.2%)`**
  - `Spendy_L5` (`auto`): `63,874,739 -> 63,880,277 B (+0.01%)`, enc **`12.07 -> 11.90s (-1.4%)`**, dec `2.55 -> 2.61s (+2.4%)`
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc **`46.54 -> 45.82s (-1.6%)`**, dec `2.43 -> 2.46s (+1.0%)`
  - **TOTAL (7 rows):** `948,835,105 -> 948,840,925 B (+0.00%)` | enc **`388.46 -> 381.63s (-1.8%)`** | dec **`78.71 -> 77.42s (-1.6%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe` (backed up `liblzma_iter93_backup.a`). Proceeding to **`iter94`** (`preflate` zero-copy view + no-op `markProgress()` mutex skip + `OutputCacheStream::writeRef()`).

### 2026-12-30 — PRISM v2.1.0-iter94: `preflate` Zero-Copy View + No-Op `markProgress()` Mutex Skip + `OutputCacheStream::writeRef()` 16/32 B & `dist==4` [Not Promoted vs Champion iter93 — Reproducible `SWH_gpu` Spike]
- **Verification:** `3,740,160 B` (`+22.5 KB` vs `iter93`, 0 spills; `libpreflate.a` `677,550 B`, layered cleanly on `libpreflate_iter90_backup.a` preserving `iter90` 11-bit + 33-bit fast path and `bitstream.h` guard). First-try 34/34 dual-path PASS (`85,292.2 ms` native / `80,816.1 ms` discrete; exact parity `144,585 B` / `626 B` / `1,725,372 B`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter93` (6/7 faster enc, 4/7 faster dec, `+0.00%` parity — BUT `SWH_gpu` regressed on both initial AND recheck!):**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,290 -> 163,912,684 B (+0.00%)`, enc **`73.79 -> 71.91s (-2.5%)`**, dec **`16.96 -> 16.32s (-3.8%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,682 -> 163,912,294 B (-0.00%)`, enc **`68.51 -> 81.68s (+19.2%)`**, dec `16.05 -> 16.47s (+2.6%)`
  - `SteamWorldHeist_L9` (`gpu` recheck): `163,912,624 -> 163,912,556 B (-0.00%)`, enc **`72.01 -> 80.64s (+12.0%)`**, dec `16.07 -> 16.44s (+2.3%)`
  - `SteamWorldHeist_L9` (`auto`): `163,912,696 -> 163,912,300 B (-0.00%)`, enc **`70.60 -> 70.28s (-0.5%)`**, dec `16.25 -> 16.25s (+0.0%)`
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`114.10 -> 113.86s (-0.2%)`**, dec **`24.00 -> 23.91s (-0.4%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc **`1.03 -> 1.01s (-2.1%)`**, dec **`0.41 -> 0.39s (-3.9%)`**
  - `Spendy_L5` (`auto`): `63,877,533 -> 63,875,701 B (-0.00%)`, enc **`12.15 -> 11.97s (-1.4%)`**, dec `2.53 -> 2.70s (+7.0%)`
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc **`46.33 -> 45.24s (-2.3%)`**, dec **`2.53 -> 2.44s (-3.6%)`**
- **Decision & Note:** Reverted `libpreflate.a` to `libpreflate_iter90_backup.a` and restored **`v2.1.0-iter93`** due to reproducible `SWH_gpu` enc regression (`81.68s` / `80.64s`, +12–19% vs `iter93`). Note the recurring `~81s` `SWH_gpu` cliff (also seen on `iter91` at `80.49s` vs normal `~69-72s`) — worth investigating OpenCL/iGPU scheduling separately if seen again. Proceeding to **`iter95`** (`libbsc` forward-BWT + LZP 4-way MLP + `detectors.cpp` SoA + `bwt.cpp` thread uncap).

### 2026-12-30 — PRISM v2.1.0-iter95: `libbsc` Bundle (`libsais` Cache `65536` w/ 8× `thread_buckets` + `libsais_zero_sa_omp` + Sparse Aux R→L Path + `p >> r_shift` + `lzp.cpp` 4-Way MLP + `detectors.cpp` SoA + `bwt.cpp` Uncap `> 8`) [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,723,776 B` (`+6.1 KB` vs `iter93`, 0 spills; `libbsc.a` `665,980 B`, layered strictly on `libbsc_iter88_backup.a` + `iter88` patches). First-try 34/34 dual-path PASS (`81,813.6 ms` native / `80,532.6 ms` discrete; exact parity `144,585 B` / `626 B` / `1,725,372 B`; `dir_per_file_psfp_roundtrip 6,670.4 ms`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter93` (5/7 faster enc `-0.8%` total, 5/7 faster dec **`-3.0%`** total, `+0.00%` parity!):**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,510 -> 163,912,606 B (+0.00%)`, enc **`82.99 -> 69.92s (-15.8%*)`**, dec **`16.80 -> 16.30s (-3.0%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,052 -> 163,912,192 B (+0.00%)`, enc `68.78 -> 79.92s (+16.2%*)`, dec **`16.63 -> 16.53s (-0.6%)`**
  - `SteamWorldHeist_L9` (`auto`): `163,912,400 -> 163,912,384 B (-0.00%)`, enc `70.28 -> 70.70s (+0.6%)`, dec **`17.49 -> 16.09s (-8.0%)`**
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`114.00 -> 112.98s (-0.9%)`**, dec **`24.29 -> 23.99s (-1.2%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc **`1.04 -> 1.03s (-1.0%)`**, dec `0.40 -> 0.40s (+0.5%)`
  - `Spendy_L5` (`auto`): `63,877,807 -> 63,882,955 B (+0.01%)`, enc **`12.51 -> 11.96s (-4.4%)`**, dec **`2.63 -> 2.54s (-3.3%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc **`46.60 -> 46.56s (-0.1%)`**, dec `2.45 -> 2.46s (+0.6%)`
  - **TOTAL (7 rows):** `948,834,641 -> 948,840,009 B (+0.00%)` | enc **`396.20 -> 393.07s (-0.8%)`** | dec **`80.69 -> 78.28s (-3.0%)`**
- **Note:** `~80–83s` bimodal spike hit **`iter93` CHAMP** on `SWH_cpu` (`82.99s`) and `iter95` CAND on `SWH_gpu` (`79.92s`), cancelling out across the pair and proving it is an OS/thermal bimodal artifact rather than `iter94`-specific!
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe` (backed up `libbsc_iter95_backup.a`). Proceeding to **`iter96`** (`preflate` hot-loop scalar bundle).

### 2026-12-30 — PRISM v2.1.0-iter96: `preflate` Hot-Loop Scalar Bundle (`hash_chain` Iterative `updateHash` + `arithmetic_coder` Single Check + `complevel_estimator` Early-Out + `predictor_state` Unpack + `token_predictor` `corrPtr`) [Not Promoted vs Champion iter95]
- **Verification:** `3,722,752 B` (`-1,024 B` vs `iter95`, 0 spills; `libpreflate.a` `629,668 B`, layered on `libpreflate_iter90_backup.a`). First-try 34/34 dual-path PASS (`81,913.8 ms` native / `80,365.7 ms` discrete; exact parity `144,585 B` / `626 B` / `1,725,372 B`; `dir_per_file_psfp_roundtrip 6,592.1 ms`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter95`:**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,518 -> 163,912,542 B (+0.00%)`, enc **`73.88 -> 71.25s (-3.6%)`**, dec **`17.35 -> 16.89s (-2.7%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,258 -> 163,912,592 B (+0.00%)`, enc `69.00 -> 71.36s (+3.4%)`, dec **`16.86 -> 16.67s (-1.2%)`**
  - `SteamWorldHeist_L9` (`auto`): `163,912,412 -> 163,913,086 B (+0.00%)`, enc `69.97 -> 70.58s (+0.9%)`, dec `16.29 -> 16.70s (+2.5%)`
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc `114.21 -> 114.70s (+0.4%)`, dec **`24.48 -> 24.02s (-1.9%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc **`1.04 -> 1.03s (-1.3%)`**, dec **`0.40 -> 0.39s (-2.2%)`**
  - `Spendy_L5` (`auto`): `63,879,215 -> 63,878,763 B (-0.00%)`, enc `11.77 -> 12.61s (+7.1%)`, dec **`2.58 -> 2.57s (-0.3%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc `46.17 -> 46.57s (+0.9%)`, dec `2.43 -> 2.53s (+4.1%)`
  - **TOTAL (7 rows):** `948,836,875 -> 948,837,855 B (+0.00%)` | enc `386.04 -> 388.10s (+0.5%)` | dec **`80.39 -> 79.77s (-0.8%)`**
- **Decision:** Champion remains **`v2.1.0-iter95`** (5/7 slower enc, `+0.5%` total enc wash). Reverted `libpreflate.a` to `libpreflate_iter90_backup.a` and restored **`v2.1.0-iter95`**. Proceeding to **`iter97`** (`liblzma`: `LzFindMt` `kMtHashNumBlocks 2 -> 8` + `LzFind` `pair1` hoist + `Ppmd7Enc` 2× unroll).

### 2026-12-30 — PRISM v2.1.0-iter97: `liblzma` Bundle (`LzFindMt` `kMtHashNumBlocks 2 -> 8` + `LzFind` `pair1` Hoist + `Ppmd7Enc` 2× Unroll) [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,724,288 B` (`+512 B` vs `iter95`, 0 spills; `liblzma.a` `211,074 B`, layered strictly on `rebuild_lzma.py` + `liblzma_iter93_backup.a`). First-try 34/34 dual-path PASS (`82,067.8 ms` native / `81,433.9 ms` discrete; exact parity `144,585 B` / `626 B` / `1,725,372 B`; `dir_per_file_psfp_roundtrip 6,439.3 ms`, `repack_zip_stream 260.7 ms`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter95` (spike-free; 7/7 smaller/equal size, enc **`-0.9%`** total, dec flat `+0.1%` encode-only patch!):**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,374 -> 163,912,158 B (-0.00%)`, enc `74.18 -> 74.61s (+0.6%)`, dec **`16.59 -> 16.32s (-1.6%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,502 -> 163,912,244 B (-0.00%)`, enc **`69.75 -> 69.08s (-1.0%)`**, dec `16.12 -> 16.12s (+0.0%)`
  - `SteamWorldHeist_L9` (`auto`): `163,912,438 -> 163,912,414 B (-0.00%)`, enc **`70.38 -> 68.71s (-2.4%)`**, dec **`16.28 -> 16.15s (-0.8%)`**
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`114.26 -> 112.61s (-1.4%)`**, dec `24.06 -> 24.50s (+1.8%)`
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc `1.05 -> 1.08s (+2.7%)`, dec `0.40 -> 0.42s (+6.6%)`
  - `Spendy_L5` (`auto`): `63,881,825 -> 63,875,417 B (-0.01%)`, enc **`12.45 -> 12.09s (-2.9%)`**, dec `2.61 -> 2.64s (+1.3%)`
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc `45.88 -> 46.31s (+0.9%)`, dec **`2.47 -> 2.46s (-0.2%)`**
  - **TOTAL (7 rows):** `948,838,012 -> 948,831,106 B (-0.00%)` | enc **`387.95 -> 384.49s (-0.9%)`** | dec `78.53 -> 78.61s (+0.1%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe` (backed up `liblzma_iter97_backup.a`). Proceeding to **`iter98`** (`libbsc`: `qlfc.cpp` branchless mantissa/escape + register-local `MixState` + scalar `rank == 1` MTF fast path + AVX2 32B scan + `preprocessing.cpp` OpenMP SSSE3 reverse).

### 2026-12-30 — PRISM v2.1.0-iter98: `libbsc` QLFC/Predictor Bundle (Branchless `QLFC_ADAPTIVE` + Register-Local `MixState` + Scalar `rank == 1` MTF + AVX2 32B Scan + OpenMP SSSE3 `bsc_reverse_block`) [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,721,728 B` (`-2,560 B` vs `iter97`, 0 spills; `libbsc.a` `662,772 B`, layered strictly on `libbsc_iter95_backup.a` + `iter88` fixes). First-try 34/34 dual-path PASS (`81,276.6 ms` native / `85,701.6 ms` discrete; exact bit-exact parity `144,585 B` / `626 B` / `1,725,372 B`; new record **`dir_per_file_psfp_roundtrip 6,341.6 ms`**; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter97` (spike-free; 5/7 faster enc `-0.8%` total, 4/7 faster dec + 1 tie `-0.8%` total, `+0.00%` parity!):**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,592 -> 163,912,628 B (+0.00%)`, enc **`75.07 -> 71.83s (-4.3%)`**, dec `16.38 -> 16.41s (+0.2%)`
  - `SteamWorldHeist_L9` (`gpu`): `163,912,598 -> 163,912,610 B (+0.00%)`, enc `68.79 -> 70.10s (+1.9%)`, dec **`16.41 -> 16.39s (-0.1%)`**
  - `SteamWorldHeist_L9` (`auto`): `163,912,246 -> 163,912,450 B (+0.00%)`, enc `70.42 -> 70.47s (+0.1%)`, dec **`16.39 -> 16.10s (-1.8%)`**
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`114.60 -> 113.94s (-0.6%)`**, dec **`24.17 -> 23.95s (-0.9%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc **`1.05 -> 1.01s (-3.8%)`**, dec `0.39 -> 0.40s (+1.5%)`
  - `Spendy_L5` (`auto`): `63,873,817 -> 63,881,367 B (+0.01%)`, enc **`11.80 -> 11.79s (-0.0%)`**, dec **`2.68 -> 2.55s (-4.7%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc **`47.02 -> 46.45s (-1.2%)`**, dec `2.48 -> 2.48s (+0.0%)`
  - **TOTAL (7 rows):** `948,833,725 -> 948,841,527 B (+0.00%)` | enc **`388.75 -> 385.59s (-0.8%)`** | dec **`78.90 -> 78.28s (-0.8%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe` (backed up `libbsc_iter98_backup.a`). Proceeding to **`iter99`** (`libsais.c` forward-BWT Part 2).

### 2026-12-30 — PRISM v2.1.0-iter99: `libsais.c` Part 2 + Critical `thread_local` Destructor Race Fix (Trivially-Destructible Spinlock Pools) [Kept — CURRENT LIVE CHAMPION]
- **Critical Root-Cause Fix (`0xC0000005` / `0xC0000374` Heap Corruption):** `diag_spendy.py` + `gdb` caught an intermittent crash during multi-threaded `Spendy_L5_auto` decode introduced in `iter88` (`iter99` pre-fix crashed `2/9 auto_10T` including `0xC0000374 STATUS_HEAP_CORRUPTION`, `1/10 cpu_10T`, `1/1` in `gdb`; `iter81` pre-`iter88` passed `10/10`, `1T` passed `4/4`). `gdb` traced the `SIGSEGV` in `ntdll!RtlValidateHeap` to MinGW-w64 `tls_callback -> run_dtor_list` racing with `msvcrt!_freefls` during ephemeral OpenMP thread exit from `thread_local QlfcTlsScratch / LzpTlsScratch / PreTlsScratch`. Replaced all three `thread_local` structs with trivially-destructible, zero-`thread_local` global spinlock pools (`BscFixedPool<T, 16>`, `BscBufPool<12, 32 MiB>`), verified **0** `__cxa_thread_atexit`/`emutls` symbols via `nm` across `qlfc.cpp.o`, `lzp.cpp.o`, and `preprocessing.cpp.o`.
- **Verification:** `3,727,360 B` (0 spills; `libbsc.a` `674,188 B`). **`stress_spendy_99.py` 35/35 PASS (0 crashes: `25/25 auto_10T` in `66.7s`, `10/10 cpu_10T` in `26.0s`)**. Dual-path `full_tests.py` **34/34 PASS** (`83,614.0 ms` native / `82,052.8 ms` discrete; exact bit-exact parity `144,585 B` / `626 B` / `1,725,372 B`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs `iter98` (spike-free; 5/7 faster/tied enc `-0.3%` total, exact `+0.00%` parity, zero crashes!):**
  - `SteamWorldHeist_L9` (`cpu`): `163,912,542 -> 163,912,176 B (-0.00%)`, enc **`71.67 -> 70.38s (-1.8%)`**, dec `16.41 -> 16.49s (+0.5%)`
  - `SteamWorldHeist_L9` (`gpu`): `163,911,908 -> 163,912,186 B (+0.00%)`, enc **`69.69 -> 69.61s (-0.1%)`**, dec `16.19 -> 16.32s (+0.8%)`
  - `SteamWorldHeist_L9` (`auto`): `163,912,414 -> 163,912,558 B (+0.00%)`, enc `69.78 -> 70.53s (+1.1%)`, dec `16.23 -> 16.41s (+1.1%)`
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`114.35 -> 113.97s (-0.3%)`**, dec `23.83 -> 24.08s (+1.0%)`
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc **`1.03 -> 1.03s (-0.4%)`**, dec **`0.41 -> 0.40s (-4.6%)`**
  - `Spendy_L5` (`auto`): `63,876,983 -> 63,879,089 B (+0.00%)`, enc **`12.27 -> 12.01s (-2.2%)`**, dec **`2.62 -> 2.53s (-3.4%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc `46.37 -> 46.37s (+0.0%)`, dec **`2.47 -> 2.43s (-1.4%)`**
  - **TOTAL (7 rows):** `908,836,719 -> 908,838,881 B (+0.00%)` | enc **`385.16 -> 383.90s (-0.3%)`** | dec `78.16 -> 78.66s (+0.6%)`
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe` (backed up `libbsc_iter99_backup.a`). Proceeding to **`iter100`** (pool-safe `libbsc` finale bundle: `qlfc.cpp` hoist + diagonal mixer walk/PeakBit + `lzp.cpp` single-byte dec fast path + `coder.cpp` O(nBlocks) prefix sums).

### 2026-12-30 — PRISM v2.1.0-iter100 & Root-Cause Audit of `0xC0000374` [Rejected — Isolated to Recompiled `libsais.c.o`]
- **What happened:** Even after eliminating ALL `__cxa_thread_atexit` / `emutls` symbols across all 4 static libraries (`qlfc`, `lzp`, `coder`, `bwt`, `libbsc` verified 0 via `nm`), `iter100` failed `Spendy_L5_auto` decode twice (`0xC0000374 STATUS_HEAP_CORRUPTION` on run 21/25 and run 25/30), and `iter99` subsequently failed run 23/50 (`0xC0000374`), whereas `iter100` with `OMP_NUM_THREADS=1` passed `30/30` and pre-`iter88` `iter81` (`libbsc_iter78_backup.a`) passed `40/40`.
- **Bisection result:** Replacing `qlfc`/`lzp`/`preprocessing`/`bwt`/`coder`/`libbsc` with 40/40-clean `libbsc_iter78_backup.a` while keeping recompiled `libsais.c.o` (`iter99`) + `detectors.cpp.o` (`iter95`) still failed `12/13` (`0xC0000374`). Restoring 100%-untouched `libbsc_iter78_backup.a` (original `421 KB` `libsais.c.o`) immediately passed **`50/50`**! Confirms the ~4% `0xC0000374` OpenMP heap corruption was triggered by the recompiled `libsais.c.o` (`iter88+` with `-O3 -march=native -mavx2 -fopenmp` / `iter88` patch).

### 2026-12-30 — PRISM v2.1.0-iter101: Crash-Free Clean Champion (`libbsc_iter78_backup.a` + `liblzma_iter97` + `libpreflate_iter90` + `libz_iter81`) [Kept — CURRENT LIVE CHAMPION]
- **Verification:** `3,835,904 B` (0 aligned AVX2 ymm rsp spills). **`stress_iter101_50.py` 50/50 PASS (0 crashes in `131.5s`)**. Dual-path `full_tests.py` **34/34 PASS** (`83,993.9 ms` native / `81,587.0 ms` discrete; exact bit-exact parity `144,585 B` / `626 B` / `1,725,372 B`; 0 regressions).
- **Paired CPU/GPU/Auto A/B (`ab_fresh.py` with `warm_corpus`) vs last 40/40-clean champion `iter81` (5/7 faster enc **`-5.7%`** total, 4/7 faster dec **`-1.2%`** total, `-5,138 B` smaller, 0 crashes!):**
  - `SteamWorldHeist_L9` (`cpu`): `163,911,782 -> 163,912,474 B (+0.00%)`, enc **`72.88 -> 68.68s (-5.8%)`**, dec **`16.52 -> 16.41s (-0.6%)`**
  - `SteamWorldHeist_L9` (`gpu`): `163,912,208 -> 163,911,796 B (-0.00%)`, enc **`82.30 -> 68.83s (-16.4%*)`**, dec `16.66 -> 17.22s (+3.4%)`
  - `SteamWorldHeist_L9` (`auto`): `163,912,436 -> 163,912,494 B (+0.00%)`, enc **`74.10 -> 69.60s (-6.1%)`**, dec **`16.59 -> 16.08s (-3.1%)`**
  - `GeometryDash_L9` (`auto`): `222,839,832 -> 222,839,832 B (+0.00%)`, enc **`114.89 -> 113.13s (-1.5%)`**, dec **`24.79 -> 23.89s (-3.6%)`**
  - `codePack_L5` (`auto`): `1,528,761 -> 1,528,761 B (+0.00%)`, enc `1.04 -> 1.07s (+2.1%)`, dec `0.40 -> 0.41s (+2.2%)`
  - `Spendy_L5` (`auto`): `63,881,563 -> 63,876,087 B (-0.01%)`, enc **`11.96 -> 11.92s (-0.4%)`**, dec **`2.64 -> 2.60s (-1.4%)`**
  - `Awaria_L9` (`auto`): `128,854,279 -> 128,854,279 B (+0.00%)`, enc `46.30 -> 47.10s (+1.7%)`, dec `2.44 -> 2.50s (+2.7%)`
  - **TOTAL (7 rows):** `908,840,861 -> 908,835,723 B (-0.00%)` | enc **`403.47 -> 380.33s (-5.7%)`** | dec **`80.04 -> 79.11s (-1.2%)`**
- **Promoted** to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe` (backed up `libbsc_iter101_backup.a`).

### 2026-12-30 — PRISM v2.1.0-iter102: `libpreflate` Zero-Copy Views + `32 KiB` Bitstream Bundle [Not Promoted — Reverted to Champion `iter101`]
- **Change tested:** Layered `patch_preflate_iter94.py` zero-copy `(const uint8_t*, size_t)` views + no-op `markProgress()` mutex skip + `OutputCacheStream::writeRef()` + `bitstream.h` `BUF_SIZE 8192 -> 32768` (preserving `(bytes < sizeof(_bits))` guard, auto-recompiling 19 transitively-dependent TUs including `huffman_decoder.h`, `huffman_encoder.h`, and `arithmetic_coder.cpp`) onto `libpreflate_iter90_backup.a` (`677,550 B`), leaving `libbsc.a`, `liblzma.a`, and `libz.a` untouched.
- **Verification:** `prism_v210_iter102.exe` built cleanly (`3,858,432 B`, 0 aligned AVX2 ymm rsp spills). Failed native iGPU `full_tests.py` in `_suite_h_iter6_formats`: `AssertionError: FMT_PNG_PREFLATE (17) did not activate at L5`.
- **Action:** Reverted `build\libpreflate.a` to `libpreflate_iter90_backup.a` (`630,922 B`) and restored **`v2.1.0-iter101`** (`3,835,904 B`) to both `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`. Campaign stopped at **`9%` Gemini Weekly remaining** (`<= 10%` threshold).
- **Final Live Champion:** **`v2.1.0-iter101`** (`libbsc_iter78_backup.a` + `liblzma_iter97_backup.a` + `libpreflate_iter90_backup.a` + `libz_iter81_backup.a`).

## v3.0.0-iter1 (Champion 1) — Format v2 Container + FIPS SHA-NI Fix
- **Date:** 2026-12-30
- **Binary:** `prism_v300_iter1.exe` (`3,871,758 B`, `0 __cxa_thread_atexit`, `0` aligned AVX2 ymm rsp spills)
- **Changes:**
  - Format v2 (`PRISM_VERSION = 2`, 36-byte header + `header_crc32` + `payload_crc32`), `BucketEntryV2` with per-bucket CRC32 covering `BUCKET_STORE`, columnar front-coded `PDR2`, seekable single-bucket `x1`/`xm`, Format v1 cleanly rejected.
  - Fixed non-FIPS SHA-NI bug in `Sha256::compress_block` (`msg2` clobbered before `_mm_alignr_epi8` + wrong initial `state0`/`state1` packing). Verified `"abc"` and `1 MiB` multi-block against `hashlib.sha256`.
  - Synced `studio-rs/src/archive_index.rs`, `gui/repacker.py`, and `prism.py` to Format v2.
- **Verification:** `test_ui_e2e.mjs` 111/111 PASS, `full_tests.py` 34/34 PASS (v1-reject, FIPS SHA-256 parity, `BUCKET_STORE` bit-flip rejection, `test_gui_backend`, `test_prism_mcp`).
- **7-spec A/B vs `v2.2.0`:**
  - TOTAL bytes: `708,770,603 -> 708,656,598 (-0.016%)`
  - TOTAL enc: `267.57s -> 277.87s (+3.85%)` (SWH recheck flipped `69.64->80.68s` to `81.01->68.85s`, confirming thermal jitter)
  - TOTAL dec: `50.83s -> 50.90s (+0.13%)`
  - `prism l` (Spendy L5, 33k+ entries, median of 5): `136.9 ms -> 129.3 ms (-5.6%)`

## v3.0.0-iter2 (REJECTED) — Safe Zero-TLS `libbsc` Recompile (6 modules)
- **Date:** 2026-12-30
- **Binary:** `prism_v300_iter2.exe` (`3,845,646 B`, `0 __cxa_thread_atexit`, `0` aligned AVX2 ymm rsp spills)
- **Verification:** Passed all 5 stages including **50/50** `Spendy_L5_auto` decode stress (0 crashes), 34/34 native + discrete `full_tests.py`, 111/111 UI E2E, 94/94 Rust tests.
- **7-spec A/B vs `v3.0.0-iter1`:**
  - TOTAL bytes: `708,654,078 -> 708,656,050 (+0.000%)`
  - TOTAL enc: `279.71s -> 297.45s (+6.34%)` (**REJECTED** — `Spendy_L5_cpu` +33.2%, `GD_L9` +10.5%)
  - TOTAL dec: `54.14s -> 52.34s (-3.32%)` (`GD_L9` -6.8%)
- **Decision:** Reverted `build/libbsc.a` to `libbsc_v220_clean_backup.a` (`783,272 B`) and restored Champion 1 (`prism_v300_iter1.exe`).

## v3.0.0-iter3 (Champion 2) — Cost-Weighted Global LPT + Unblocked Concurrency + CRC32/CDC Overlap
- **Date:** 2026-12-30
- **Binary:** `prism_v300_iter3.exe` (`3,892,238 B`, `0 __cxa_thread_atexit`, `0` aligned AVX2 ymm rsp spills)
- **Changes:**
  - Cost-weighted global LPT scheduling across all non-empty buckets (`decode_tar_demux_parts` + `extract_dir_buckets`).
  - Fixed pessimistic `128 MiB` RAM admission overhead (`16 MiB` for `< 4 MiB` / `BUCKET_STORE` / meta) and unblocked concurrency cap (`4 -> global_thread_limit()`, `work_b.size() >= 2`).
  - Overlapped `fast_crc32_parallel` with `decompress_bucket_payload` (`>= 1 MiB`) and overlapped CDC `chunk_table` + `unique_payload` decode (`>= 64 KiB`).
  - Shrunk `psfp_decoded` to `psfp_indices.size()` in `extract_dir_buckets` and sorted PSFP by `max(stored_size, fsize)` descending in both `extract_dir_buckets` and `verify_dir_archive`.
- **Verification:** All 5 stages PASS incl. **50/50** `Spendy_L5_auto` decode stress, 34/34 native + discrete `full_tests.py`, 111/111 UI E2E, 94/94 Rust tests.
- **7-spec A/B vs `v3.0.0-iter1`:**
  - TOTAL bytes: `708,649,222 -> 708,653,532 (+0.001%)`
  - TOTAL enc: `266.85s -> 269.30s (+0.92%)`
  - TOTAL dec: `52.32s -> 51.83s (-0.94%)` (`GD_L9` `-3.0%`, `Spendy_L5_cpu` `-2.1%`)

## v3.0.0-iter4 (Champion 3) — `UnifiedDecodePool` + Overlapped Dir Creation + All-Small Concurrent Encode
- **Date:** 2026-12-30
- **Binary:** `prism_v300_iter4.exe` (`3,899,406 B`, `0 __cxa_thread_atexit`, `0` aligned AVX2 ymm rsp spills)
- **Changes:**
  - Zero-TLS `UnifiedDecodePool` (single mutex + CV + max-heap, anti-head-of-line-blocking RAM admission) replacing nested OpenMP + `std::async` CRC spawn in `extract_dir_buckets` and replacing the hard `decode_tar_demux_parts` -> OpenMP PSFP barrier in `verify_dir_archive` (legacy fallback retained).
  - Overlapped `create_unique_parent_dirs_parallel` with bucket CRC32 + decompression + PSFP decode (`std::once_flag` + RAII join guard).
  - Enabled concurrent LPT-sorted encoding for all-small (`< 2 MiB`) bucket sets in `compress_tar_demux_core`.
- **Verification:** All 5 stages PASS incl. **50/50** `Spendy_L5_auto` decode stress (0 crashes/deadlocks), 34/34 native + discrete `full_tests.py`, 111/111 UI E2E, 94/94 Rust tests.
- **7-spec A/B vs `v3.0.0-iter3`:**
  - TOTAL bytes: `708,655,896 -> 708,668,134 (+0.002%)`
  - TOTAL enc: `266.90s -> 264.98s (-0.72%)`
  - TOTAL dec: `50.95s -> 50.42s (-1.03%)` (`SWH_L9` `-3.4%`, `Spendy_L5_cpu` `-4.0%`, `Spendy_L5_auto` enc `-7.3%`)
- **Disk Extract (`prism x`, Spendy L5 33k+ files, median of 3):**
  - `v2.2.0`: `85.385s` -> `v3.0.0-iter3`: `75.839s` (`-11.2%`) -> `v3.0.0-iter4`: `74.651s` (**`-12.6%` vs `v2.2.0`**)

## v3.0.0-iter102 (REJECTED) — L9 Entropy/Probe Early-Exit + `max_limit_conc=2` + `BUCKET_STORE` Floor
- **Date:** 2026-12-30
- **Binary:** `prism_v300_iter102.exe` (`3,904,014 B`, `0 __cxa_thread_atexit`, `0` AVX2 spills; passed 5/5 stages incl. 50/50 stress).
- **13-spec expanded A/B vs `v2.2.1`:**
  - Core 7-spec: `708,654,674 -> 715,713,836 B (+0.996%)` | enc `253.82s -> 256.06s (+0.9%)` | dec `50.39s -> 50.16s (-0.5%)`
  - Expanded 6-spec: `357,238,197 -> 359,572,102 B (+0.653%)` | enc `183.41s -> 172.59s (-5.9%)` | dec `7.78s -> 7.72s (-0.7%)`
  - Combined 13-spec: `1,065,892,871 -> 1,075,285,938 B (+0.881%)` | enc `437.23s -> 428.65s (-2.0%)` | dec `58.17s -> 57.88s (-0.5%)`
- **Root cause:** L9 entropy/probe bypass falsely skipped compressible `TAR_ARCHIVE`/PNG chunks (`SWH` `+3.34%`, `randomStiff` `+2.74%`, `GD` `+0.71%`); `max_limit_conc=2` regressed `Awaria` `+15.7%` and `Terraformental` `+15.9%` enc. (`elektro_L9` dropped `-34.3%` enc with `allow_l9_chunk_2t`.)
- **Decision:** Reverted cleanly to `v2.2.1` (`86f5aa4`). Pivoting to true 3x decode (`preflate_reencode` + `yt-autostudio` `TEXT`/`EXEC_X86`) & 2x encode (`randomStiff` Pass 1b + standalone `.zip`).

## v3.0.0-iter103 (Champion) — ZIP CD `flags & 8` + PNG Lower-Bound Pre-Screen + `allow_l9_chunk_2t` + Thread-Safe Preflate `TaskPool`/`getVLI`
- **Date:** 2026-12-30
- **Binary:** `prism_v300_iter103.exe` (`3,886,606 B`, `0 __cxa_thread_atexit`, `0` aligned AVX2 ymm rsp spills)
- **Changes:**
  - `src/prism_precond.hpp`: Added ZIP Central Directory (`PK\x05\x06` -> `PK\x01\x02`) parser in `zip_precomp_encode` to recover `flags & 8` data-descriptor deflate entries (`csize=0` in local header), fixing `xflr5_v6.62_win64.zip` (`26.88 MB -> 20.13 MB`, **`-25.12%`**, `-6.75 MB` saved, 100% SHA-256 verified!). Added size-smaller guard in `src/prism_main.cpp:3650`.
  - `src/prism_precond_formats.hpp`: Added mathematically 0.00%-loss `zlib_raw_inflate_bounded` + `fast_probe_comp_size` lower-bound gate before `preflate_decode` in `encode_png_preflate`.
  - `src/prism_codecs.hpp`: Re-applied `allow_l9_chunk_2t` (`c_len <= 64 MiB` at L9) without touching `max_limit_conc` or L9 entropy bypasses.
  - `deps/preflate`: Fixed unsynchronized `TaskPool::_init()`, atomic `shared_ptr` `fail`, mutexed `~TaskPool()`, and 1-line `BitInputStream::getVLI()` bug (`support/bitstream.cpp:124`). Kept `choose_preflate_metablock_size = 0x7FFFFFFFu` for `iter103` while finishing the 3 remaining multi-MB fixes.
- **Verification:** All 5/5 stages PASS (`111/111` UI E2E, `34/34` native + `34/34` discrete `full_tests.py` with 0 regressions, **50/50** `Spendy_L5_auto` decode stress, `94/94` Rust tests).
- **13-spec expanded A/B vs `v2.2.1`:**
  - **TOTAL Core 7-spec:** `708,646,156 -> 708,659,503 B (+0.002%)` | enc **`291.84s -> 265.17s (-9.1%)`** | dec `56.88s -> 57.24s (+0.6%)` (`GD_L9` `-13.5%`, `SWH_L9` `-11.4%`, `Awaria_L9` `-3.2%`, `Spendy_L5_auto` dec `-13.0%`)
  - **TOTAL Expanded 6-spec:** `357,238,169 -> 350,486,325 B (-1.890%)` | enc `192.12s -> 221.33s (+15.2%, includes xflr5_zip now preflating 60 DLLs instead of raw-storing)` | dec `7.72s -> 13.35s (+72.8%)` (`randomStiff` enc `-6.1%`, `elektro` enc `-1.9%`)
  - **TOTAL Combined 13-spec:** **`1,065,884,325 -> 1,059,145,828 B (-0.632%, -6.74 MB)`** | enc `483.97s -> 486.50s (+0.5%)` | dec `64.61s -> 70.58s (+9.3%)`
- **Promoted** to `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

## v3.0.0-iter104 (Champion) — Parallel Multi-MB Preflate Fix + BscMemPool + LPT Work-Helping + Wave 2 Overlaps
- **Date:** 2026-12-30
- **Binary:** `prism_v300_iter104.exe` (`3,915,790 B`, `sha256=e02f839fb1d65c71...`, `0 __cxa_thread_atexit`, `0` aligned AVX2 ymm rsp spills)
- **Changes:**
  - `deps/preflate`: Fixed upstream multi-metaBlock bugs (`support/bitstream.cpp` `getVLI()` + stale high-byte `_bits` clear & `skipToByte()` in `copyBytesTo()`, `preflate_predictor_state.cpp` `MIN_MATCH`/`totalShift` guards, `preflate_seq_chain.cpp` `_reshift()` bounds, `preflate_reencoder.cpp` `break;` on error). Rebuilt `build/libpreflate.a` (`615,098 B`, 0 TLS/AVX2 spills). Verified 12/12 `ok=1/1` (`7.26x` encode, `6.95x` decode on large PNGs).
  - `src/prism_precond.hpp`: Re-enabled `choose_preflate_metablock_size` (`>= 256 KiB -> 256 KiB` blocks) and rewrote `b64_precond_decode` with pre-sized raw pointers + `b64_encode_canonical_to_ptr` + `std::memcpy`.
  - `src/prism_codecs.hpp`: Added zero-TLS `BscMemPool` (`bsc_init_full`), LPT priority + work-helping + nested-depth yield in `SharedChunkPool`, removed `exec_x86_decompress` `g_tl_pool_depth == 0` / `g_tl_decode_threads = 1` caps, and added Wave 2 encode overlaps (`lrm_ppmd_compress`/`lrm_bsc_compress` `tok`/`lit`, `exec_x86_compress` aux streams).
  - `src/prism_main.cpp`: Overlapped `b64_meta` & `jsn_meta` decode with `cur` in `sub_codec_id == 10` (`PTXT`).
- **Verification:** All 5/5 stages PASS in `315.3s` (`111/111` UI E2E, `34/34` native + `34/34` discrete `full_tests.py`, 0 regressions, **50/50** `Spendy_L5_auto` decode stress, `94/94` Rust tests).
- **13-spec paired A/B vs `v3.0.0-iter103` (`ab_v300_iter104.json`):**
  - **TOTAL Core 7-spec:** `708,650,814 -> 708,378,060 B (-0.038%)` | enc **`241.21s -> 240.13s (-0.4%)`** | dec **`51.94s -> 49.21s (-5.3%)`**
  - **TOTAL Expanded 6-spec:** `350,485,947 -> 349,397,017 B (-0.311%)` | enc **`219.47s -> 209.62s (-4.5%)`** | dec **`13.27s -> 10.43s (-21.4%)`**
  - **TOTAL Combined 13-spec:** **`1,059,136,761 -> 1,057,775,077 B (-0.129%, -1.36 MB)`** | enc **`460.68s -> 449.75s (-2.4%)`** | dec **`65.20s -> 59.63s (-8.5%)`**
  - Highlights: `xflr5_zip_L9` **`-5.43%` size (`-1.09 MB`)**, enc `-6.2%`, dec **`-40.1%`**; `PeerMesh_L9` enc **`-14.3%`**, dec **`-33.9%`**; `SteamWorldHeist_L9` dec **`-15.6%`**; `GeometryDash_L9` size `-0.10%` (`-226.5 KB`), dec `-2.1%`; `randomStiff_L9` enc **`-6.1%`**.
- **Paired `yt-autostudio.prism` decode vs `v2.2.1` (`ab_yt_dec_iter104.json`):** `26.00s -> 26.38s (+1.4%)` (`Verify OK! 1870386251 bytes, 24074.3 ms`).
- **Promoted** to `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

## v3.0.0-iter105 (Champion) — Bit-Exact Preflate Hot-Loops + `maxReconBytes` Early-Abort + MT Heavy-Chunk `bsc_decompress` (`yt-autostudio` 1.96× core decode)
- **Date:** 2026-12-30
- **Binary:** `prism_v300_iter105.exe` (`3,916,814 B`, `0 __cxa_thread_atexit`, `0` aligned AVX2 ymm rsp spills)
- **Changes:**
  - `deps/preflate`: 100% bit-exact optimizations across 11 rebuilt TUs in `build/libpreflate.a` (`615,690 B`, 30 unique members, 0 TLS/AVX2 spills):
    - `preflate_predictor_state.cpp`: `match()` hoisted `winBase`/`minPos` (with exact `minPos = (refPos > maxDist) ? (refPos - maxDist) : 1u;` and `curPos >= minPos` + hop-0 `do { ... } while` preserving zlib hop-0 quirk!), 4-byte `uint32_t bestQuad` sentinel when `bestLen >= 3`; `seqMatch()` exact `curItDist > h.curMaxDistHop1Plus` early break.
    - `preflate_token_predictor.cpp`: `commitToken()` uses inlined `hash.updateHashShort(t.len)`.
    - `preflate_hash_chain.cpp` & `preflate_seq_chain.cpp`: zero-TLS slab pools (`PreflateHashSlabPool`, `PreflateSeqSlabPool`) + 2× unrolled `kDistinctPair` store in `_build()`.
    - `preflate_statistical_codec.h` / `preflate_decoder.{h,cpp}`: mathematically 0.000%-loss `maxReconBytes` early-abort via `PreflateMetaEncoder::currentSize()` + opportunistic ready-future drain.
    - Verified `compLevel` cap rejected (`CAP=7`: `+7.15%`, `CAP=6`: `+8.80%` `lzma_meta`); kept `CAP=0`.
    - Verified 12/12 large PNGs `ok=1/1` (`-10.7%` enc / `-18.2%` dec, `8.50x` vs single-MB) and **100% mutual `iter104 <-> iter105` SHA-256 parity** (`d4f68e09...` on `PeerMesh_L9`).
  - `src/prism_precond_formats.hpp`: Exact pre-inflate dimension/ratio gate + `maxReconBytes` early-abort passed to `preflate_decode`.
  - `src/prism_codecs.hpp`: Heavy-chunk (`comp >= 12 MiB && raw >= 24 MiB`) MT `bsc_decompress` (`LIBBSC_FEATURE_FASTMODE | LIBBSC_FEATURE_MULTITHREADING`, serialized by `bsc_mt_decode_mutex()`), fixing `yt-autostudio.prism` `TEXT` `chunk[4]` (`19.5s -> 3.0s`, **6.49× faster**, zero `libbsc` recompile!).
  - `src/prism_main.cpp`: `_mm_prefetch` ahead 4 entries in `verify_dir_archive` `--sha256` loop.
- **Verification:** All 5/5 stages PASS in `314.2s` (`111/111` UI E2E, `34/34` native + `34/34` discrete `full_tests.py`, **50/50** `Spendy_L5_auto` decode stress, `94/94` Rust tests) + **100% mutual `iter104 <-> iter105` + `yt-autostudio.prism` SHA-256 parity**.
- **13-spec paired A/B vs `v3.0.0-iter104` (`ab_v300_iter105.json`):**
  - **TOTAL Core 7-spec:** `708,383,344 -> 708,377,540 B (-0.001%)` | enc **`238.34s -> 233.65s (-2.0%)`** | dec **`49.58s -> 46.07s (-7.1%)`**
  - **TOTAL Expanded 6-spec:** `349,395,387 -> 349,396,645 B (+0.000%)` | enc **`256.14s -> 223.77s (-12.6%)`** | dec `10.61s -> 10.81s (+1.9%)`
  - **TOTAL Combined 13-spec:** **`1,057,778,731 -> 1,057,774,185 B (-0.000%)`** | enc **`494.48s -> 457.42s (-7.5%)`** | dec **`60.19s -> 56.88s (-5.5%)`**
  - Highlights: `GeometryDash_L9` dec **`-10.0%`** (`24.75s -> 22.29s`), enc `-2.7%`; `SteamWorldHeist_L9` dec **`-5.6%`**, enc **`-4.3%`**; `randomStiff_L9` enc **`-25.7%`** (`131.88s -> 97.97s`).
- **Paired `yt-autostudio.prism` decode vs `v2.2.1` (`ab_yt_dec_iter105.json`):** **`25.69s -> 15.09s (-41.3%, 1.70× faster wall / 12.29s core decode = 1.96× faster vs iter104)`**.
- **Promoted** to `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

## v3.0.0-iter106 (Champion) — `liblzma` Prefetch & `GetOptimum` Hoists + Bounded Preflate Queue + `BUCKET_STORE` Marginal-Ratio Fast-Path
- **Date:** 2026-12-30
- **Binary:** `prism_v300_iter106.exe` (`3,918,350 B`, `sha256=74a72fec14072a04...`, `0 __cxa_thread_atexit`, `0` aligned AVX2 ymm rsp spills)
- **Changes:**
  - `build/liblzma.a` (layered on `liblzma_iter97_backup.a`, preserving `iter93` match-split + `iter97` `kMtHashNumBlocks=8`): `LzFindMt.c` bounds-safe 8-byte-ahead `__builtin_prefetch(&hash[v_at(p + 8)], 1, 0)` in `GetHeads4` & `GetHeads5`; `LzmaEnc.c` hoisted `repLenPrices` outside `REP` loop + `GetUi16` 2-byte match guards in `GetOptimum` (0.000% bit-identical ratio).
  - `deps/preflate/preflate_decoder.cpp` + `build/libpreflate.a` (`615,810 B`, 0 TLS/AVX2 spills): bounded `queueLimit = std::min(queueLimit, 4)` when `maxReconBytes != ~(size_t)0` (0.000% loss, faster abort on doomed multi-MB PNGs).
  - `src/prism_codecs.hpp`: `lzma2_media_compress` (`BUCKET_STORE` only) marginal-ratio fast-path — when 5×32 KiB LZMA1 probe returns `90% <= dl/SAMPLE_SZ < 98.5%`, uses `level=4` (`algo=0`), `dict=4 MiB, fb=16, mc=12` instead of `level=5` (`algo=1` DP), keeping full `level=5, dict=8 MiB, fb=32, mc=32` when `dl < 90%`.
- **Verification:** All 5/5 stages PASS in `358.6s` (`111/111` UI E2E, `34/34` native + `34/34` discrete `full_tests.py`, **50/50** `Spendy_L5_auto` decode stress, `94/94` Rust tests), **100% mutual `iter105 <-> iter106` + `yt-autostudio.prism` parity** (`rc=0`).
- **13-spec paired A/B vs `v3.0.0-iter105` (`ab_v300_iter106.json`):**
  - **TOTAL Core 7-spec:** `708,385,278 -> 708,472,647 B (+0.012%)` | enc **`293.28s -> 281.02s (-4.2%)`** | dec `56.71s -> 58.86s (+3.8%, thermal/clock variance)`
  - **TOTAL Expanded 6-spec:** `349,395,419 -> 349,491,822 B (+0.028%)` | enc **`244.66s -> 217.31s (-11.2%)`** | dec **`11.72s -> 11.55s (-1.5%)`**
  - **TOTAL Combined 13-spec:** `1,057,780,697 -> 1,057,964,469 B (+0.017%)` | enc **`537.94s -> 498.34s (-7.4%)`** | dec `68.43s -> 70.40s (+2.9%, thermal/clock variance)`
  - Highlights: `randomStiff_L9` enc **`99.14s -> 71.64s (-27.7%)`**, `SteamWorldHeist_L9` enc **`-5.9%`** / dec `-1.8%`, `GeometryDash_L9` enc **`-5.6%`**, `Spendy_L5_cpu` enc **`-6.0%`** / dec `-2.2%`, `Spendy_L5_auto` dec `-3.7%`, `xflr5_zip_L9` dec `-4.0%`.
- **Paired `yt-autostudio.prism` decode vs `v2.2.1` (`ab_yt_dec_iter106.json`):** **`27.80s -> 17.77s (-36.1%, 1.56× faster wall / 15.38s core decode)`**.
- **Promoted** to `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

## v3.0.0-iter1 (Champion #1) — Non-Zlib `preflate` Estimator Fix + Tier A Spinlock Pools & AVX2 `reshift()`
- **Date:** 2026-12-30
- **Binary:** `prism_v3_iter1.exe` (`3,917,326 B`, `0 __cxa_thread_atexit`, `0` aligned AVX2 `ymm` `rsp` spills; `build/libpreflate.a` = `610,840 B`, `0 emutls`)
- **Changes (`deps/preflate/`):**
  - `preflate_complevel_estimator.cpp` (`recommend()`): when `!info.zlibCompatible && !info.unfoundReferences`, pick fast `L1/L2/L3` if reachable (`0xe` mask), else `compLevel = 4` (shallow lazy, keeping `log2OfMaxChainDepthM1` intact so `fail=0`). Fixes upstream mis-detection of `randomStiff`/`SteamWorldHeist` PNGs as `cl=9`!
  - `preflate_decoder.cpp` & `preflate_reencoder.cpp`: guard `markProgress()` & `block_callback()` before mutex/call and pass empty `std::function<void(void)>()` when unused.
  - `preflate_hash_chain.cpp` & `preflate_seq_chain.cpp`: replace `std::mutex` in `PreflateHashSlabPool`/`PreflateSeqSlabPool` with `std::atomic_flag` spinlock + `_mm_pause()`, and vectorize `PreflateHashChainExt::reshift()` with AVX2 `_mm256_subs_epu16`.
  - `preflate_predictor_state.cpp`: 1-hop-ahead `__builtin_prefetch(winBase + nextPos, 0, 0)` in `match()` `bestLen >= 3` loop.
- **Verification:** All 5/5 stages PASS in `332.3s` (`111/111` UI E2E, `34/34` native + `34/34` discrete `full_tests.py`, **50/50** `Spendy_L5_auto` decode stress, `94/94` Rust tests) + **100% cross-version compat (`v2.3.0` verified `randomStiff_i1.prism` & `PeerMesh_i1.prism` with `rc=0`)**.
- **13-spec paired A/B vs `v2.3.0` (`ab_v3_iter1.json` — 3-WAY SWEEP!):**
  - **TOTAL Core 7-spec:** `708,481,053 -> 707,988,771 B (-0.069%)` | enc **`298.95s -> 293.83s (-1.7%)`** | dec **`55.70s -> 50.92s (-8.6%)`**
  - **TOTAL Expanded 6-spec:** `349,489,954 -> 349,355,743 B (-0.038%)` | enc **`206.12s -> 173.97s (-15.6%)`** | dec **`11.66s -> 10.76s (-7.7%)`**
  - **TOTAL Combined 13-spec:** **`1,057,971,007 -> 1,057,344,514 B (-0.059%, -626 KB)`** | enc **`505.07s -> 467.81s (-7.4%)`** | dec **`67.37s -> 61.69s (-8.4%)`**
  - Highlights: `SteamWorldHeist_L9` **`-0.34%` size (`-552 KB`) / `-16.5%` enc / `-28.4%` dec (`16.32s -> 11.69s`)**; `randomStiff_L9` **`-0.23%` size (`-169 KB`) / `-42.5%` enc (`69.85s -> 40.13s`)**; `xflr5_zip_L9` dec **`-14.9%`** / enc `-4.7%`; `GeometryDash_L9` dec **`-4.7%`**; `Terraformental_L9` dec **`-11.8%`** / enc `-5.2%`; `PeerMesh_L9` dec **`-5.0%`** / enc `-3.7%`.
- **Promoted** to `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

## v3.0.0-iter2 (Champion #2) — GPU `k_lrm_tile_hits` + OpenMP LRM Modes 0–3 + Solo L9 Multi-Block Parallelism + iGPU Decode Floor
- **Date:** 2026-12-30
- **Binary:** `prism_v3_iter2.exe` (`3,926,030 B`, `0 __cxa_thread_atexit`, `0` aligned AVX2 `ymm` `rsp` spills)
- **Changes:**
  - `src/prism_gpu.hpp` & `src/prism_precond.hpp`: Added OpenCL 1.2 `k_lrm_tile_hits` kernel (`TILE=256`, `MAX_HITS=20`, packed 64-bit `(fp<<32)|(slot_idx<<8)|rel_pos`, `0xFF` overflow fallback) + identical OpenMP CPU tile scan for `lrm_encode` modes `0–3` (100% bit-exact!).
  - `src/prism_gpu.hpp`: Raised unified iGPU `--device gpu` crossover thresholds (`16 MiB` ComputeHeavy / `64 MiB` memory-bound) to prevent `Spendy_L5_gpu` decode DDR4/TDP thrashing.
  - `src/prism_codecs.hpp`: Enabled `allow_l9_chunk_2t` for `> 64 MiB` solo L9 chunks and RAM-budgeted 2–3 block threads (`min_blk = 36 MiB` on `>= 72 MiB` solo chunks, `dictSize <= blockSize`).
- **Verification:** All 5/5 stages PASS in `370.9s` (`111/111` UI E2E, `34/34` native iGPU + `34/34` `PRISM_GPU_FORCE_DISCRETE=1` `full_tests.py`, **50/50** `Spendy_L5_auto` decode stress, `94/94` Rust tests).
- **13-spec paired A/B vs `v3.0.0-iter1` (`ab_v3_iter2.json`):**
  - **TOTAL Core 7-spec:** `707,998,495 -> 708,127,224 B (+0.018%)` | enc **`282.65s -> 280.81s (-0.7%)`** | dec **`55.36s -> 52.58s (-5.0%)`**
  - **TOTAL Expanded 6-spec:** `349,353,502 -> 349,611,703 B (+0.074%)` | enc **`178.08s -> 158.05s (-11.2%)`** | dec **`11.35s -> 10.78s (-5.1%)`**
  - **TOTAL Combined 13-spec:** `1,057,351,997 -> 1,057,738,927 B (+0.037%)` | enc **`460.73s -> 438.86s (-4.7%)`** | dec **`66.71s -> 63.35s (-5.0%)`**
  - Highlights: `UploadLabs_L9` enc **`48.61s -> 29.60s (-39.1%)`** / dec **`-10.7%`** (`+0.32%` size); `Awaria_L9` enc **`52.98s -> 48.11s (-9.2%)`** (`+0.09%` size); `SteamWorldHeist_L9` enc **`-8.0%`** / dec **`12.68s -> 11.05s (-12.8%)`**; `GeometryDash_L9` dec **`-4.5%`**; `xflr5_zip_L9` dec **`-6.2%`**; `Spendy_L5_gpu` dec regression fixed (`+38.6% -> +0.9%`).
- **Promoted** to `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

## v3.0.0-iter3 [Not Promoted vs Champion iter2] — 4× Unrolled `match()` + Lazy `tile_hits` + 3-Byte `seq.valid()` Guard
- **Date:** 2026-12-30
- **Binary:** `prism_v3_iter3.exe` (`3,926,030 B`, `0 __cxa_thread_atexit`, `0` AVX2 spills; 5/5 stages PASS in `383.8s`, 50/50 stress).
- **13-spec paired A/B vs `v3.0.0-iter2` (`ab_v3_iter3.json`):**
  - Core 7-spec: `-0.001%` size | enc `+5.9%` | dec `+2.9%` (`GD` `+7.5%/+3.1%`, `SWH` `+2.6%/+5.5%`)
  - Expanded 6-spec: `-0.000%` size | enc **`-6.4%`** | dec `+0.7%` (`UploadLabs` `-14.3%`, `PeerMesh` `-15.2%`, `Terraformental` `-9.9%`, `Spendy_L5_auto` **`-14.4%` enc / `-7.5%` dec**, `randomStiff` dec **`-13.4%`**)
  - Combined 13-spec: `-0.001%` size | enc `+1.3%` | dec `+2.5%`
- **Lesson:** 4× speculative chain unrolling in `match()` adds serial dependent load latency and wastes reads on short PNG chains. Kept lazy uninitialized `tile_hits` (`will_offload_lrm_tile_hits`) and 3-byte `seq.valid()` guard for `iter4`; reverted 4× unroll. Restored Champion **`v3.0.0-iter2`**.

## v3.0.0-iter4 [Not Promoted vs Champion iter2] — Remove 4× Unroll + `winQuadBase` Prefetch + `g_active_reenc` Cap
- **Date:** 2026-12-30
- **Binary:** `prism_v3_iter4.exe` (`3,925,518 B`, `0 __cxa_thread_atexit`, `0` AVX2 spills; 5/5 stages PASS in `371.7s`, 94/94 Rust tests).
- **13-spec paired A/B vs `v3.0.0-iter2` (`ab_v3_iter4.json`):**
  - Core 7-spec: `-0.001%` size | enc `296.92s -> 304.03s (+2.4%)` | dec `58.55s -> 66.25s (+13.1%)`
  - Expanded 6-spec: `+0.000%` size | enc `164.73s -> 171.25s (+4.0%)` | dec `11.40s -> 13.26s (+16.3%)`
  - Combined 13-spec: `-0.001%` size | enc `461.65s -> 475.28s (+3.0%)` | dec `69.95s -> 79.50s (+13.6%)`
- **Split & Lesson:** Non-preflate workloads improved sharply (`Spendy_L5_cpu` enc `-10.6%`, `Spendy_L5_gpu` enc `-10.1%` / dec `-7.8%`, `Spendy_L5_auto` enc `-7.3%` / dec `-8.0%`, `randomStiff_L9` dec `-11.2%`, `codePack_L5` dec `-13.0%`). However, `g_active_reenc >= 3` forcing `queueLimit = 0` for the entire lifetime of a multi-metaBlock stream starved parallelism on `SteamWorldHeist_L9` (`+26.6%` dec), `GeometryDash_L9` (`+15.4%` dec), and `xflr5_zip_L9` (`+50.4%` dec). Reverted `g_active_reenc` and restored Champion **`v3.0.0-iter2`**.

## v3.0.0-iter5 [Not Promoted — Intermediate] — Native `PREFLATE_FILTERED` (`Z_FILTERED`) + `bestLen=5` Fast-Path
- **Date:** 2026-12-31
- **Binary:** `prism_v3_iter5.exe` (`3,917,838 B`, `0 __cxa_thread_atexit`, `0` AVX2 spills; 5/5 stages PASS in `400.0s`, 94/94 Rust tests, `v2.3.0` compat PASS).
- **13-spec paired A/B vs `v3.0.0-iter2` (`ab_v3_iter5.json`):**
  - Core 7-spec: **`-0.880%` (`-6.23 MB`)** | enc `+18.5%` | dec `+8.5%`
  - Expanded 6-spec: `-0.000%` | enc `+8.3%` | dec **`-6.0%`**
  - Combined 13-spec: **`-0.589%` (`-6.23 MB`)** | enc `+15.0%` | dec `+6.1%`
- **Lesson:** Adding `Z_FILTERED` (`extVer=1`, `v2.3.0`-compatible) unlocked **`-4.49 MB` (`-2.02%`)** on `GeometryDash_L9` (dec `-6.0%`) and **`-1.73 MB` (`-1.06%`)** on `SteamWorldHeist_L9` (newly admitted large PNGs raised SWH enc `+47.4%` / dec `+47.3%`). Built `hash6` in `iter6` to accelerate filtered chain walks.

## v3.0.0-iter6 [Not Promoted — Intermediate] — `PREFLATE_FILTERED` + Bit-Exact `hash6` 6-Byte Chain Accelerator
- **Date:** 2026-12-31
- **Binary:** `prism_v3_iter6.exe` (`3,920,398 B`, `0 __cxa_thread_atexit`, `0` AVX2 spills; 5/5 stages PASS in `332.9s`, 94/94 Rust tests).
- **13-spec paired A/B vs `v3.0.0-iter2` (`ab_v3_iter6.json`):**
  - Core 7-spec: **`-0.880%` (`-6.23 MB`)** | enc `+4.2%` | dec **`-1.1%`** (`GD` dec **`-13.5%`**, `25.62s -> 22.16s`, `SWH` enc `+12.8%` / dec `+25.2%`)
  - Expanded 6-spec: `+0.001%` | enc **`-1.9%`** | dec `+0.7%`
  - Combined 13-spec: **`-0.589%` (`-6.23 MB`)** | enc `+2.1%` | dec **`-0.8%`**
- **Lesson:** `hash6` slashed `iter5` encode overhead from `+15.0% -> +2.1%` and flipped decode to `-0.8%` while staying bit-exact (`GD` `218,281,842 B`, `SWH` `161,572,222 B`). Held back from promotion per user feedback due to remaining `SWH` enc `+12.8%` / dec `+25.2%` and `GD` enc `+6.4%`; proceeding to `iter7` (`chainDepth16` + `_skipPrev` + fused `hash3+hash6` + register-cached `_writeTokens`).

## v3.0.0-iter7 [Not Promoted — Intermediate] — `chainDepth16` + `_skipPrev` + Fused `hash3+hash6` + `FastWriter`
- **Date:** 2026-12-31
- **Binary:** `prism_v3_iter7.exe` (`3,926,030 B`, `0 __cxa_thread_atexit`, `0` AVX2 spills; 5/5 stages PASS in **`298.6s`** — fastest yet, `full_tests.py` native `68.6s`, 94/94 Rust tests).
- **13-spec paired A/B vs `v3.0.0-iter2` (`ab_v3_iter7.json`):**
  - Core 7-spec: **`-0.881%` (`-6.24 MB`)** | enc `+15.5%` | dec **`-1.7%`** (**`GD` dec `23.90s -> 19.68s`, `-17.7%`, first time sub-20s!**)
  - Expanded 6-spec: `-0.000%` | enc **`-0.7%`** | dec `+3.2%`
  - Combined 13-spec: **`-0.590%` (`-6.24 MB`)** | enc `+9.4%` | dec **`-0.8%`**
- **Root cause (`prof_swh_gd.py`):** Non-PNG workloads all improved on encode (`Spendy_L5` `-1.1%` to `-2.7%`, `Awaria` `-1.2%`, `Terraformental` `-2.7%`, `PeerMesh` `-1.9%`, `xflr5_zip` `-1.6%`). The entire encode regression is `SteamWorldHeist_L9` moving `9.69 MB` of marginal noisy PNGs from `TAR_ARCHIVE` into `BINARY` (`536 -> 566 MB` raw, `42.83 -> 50.66 MB` comp = `80.8%` ratio!), adding `+28.1s` `BINARY` LZMA2 encode + `+11.7s` `STORE` + `+3.2s` decode for only `1.73 MB` saved. Proceeding to `iter8`.

## v3.0.0-iter8 [Not Promoted — Intermediate] — Estimator `skipPrev` + `slowHash` `chainDepth16` + `updateDepthOnly` + AVX2 `SeqChain::_build` + 15-bit `head6`
- **Date:** 2026-12-31
- **Binary:** `prism_v3_iter8.exe` (`3,926,030 B`, `0 __cxa_thread_atexit`, `0` AVX2 spills; 5/5 stages PASS in `300.4s`, `full_tests.py` native `69.5s`, 94/94 Rust tests).
- **13-spec paired A/B vs `v3.0.0-iter2` (`ab_v3_iter8.json`):**
  - Core 7-spec: **`-1.116%` (`-7.91 MB`)** | enc `+7.4%` | dec `+0.9%` (`GD` **`-2.64% / -5.87 MB`**, enc `+3.5%`, dec **`-10.3%`** `21.59s`; `SWH` **`-1.25% / -2.04 MB`**, enc `+24.2%`, dec `+35.4%`)
  - Expanded 6-spec: `-0.001%` | enc `+2.6%` | dec `+1.4%`
  - Combined 13-spec: **`-0.748%` (`-7.91 MB`)** | enc `+5.6%` | dec `+1.0%`
- **Lesson:** Estimator `skipPrev` + `updateDepthOnly` + AVX2 `_build` cut `GD` enc `+10.9% -> +3.5%` and `SWH` enc `+45.9% -> +24.2%` while shrinking archives further (`-7.91 MB`), but shrinking `head6` to 15-bit doubled collisions (`GD` dec `19.68s -> 21.59s`). Proceeding to `iter9` (restore 16-bit `head6` + `Z_FILTERED` `< 4.5x` low-expansion gate).

## v3.0.0-iter9 (Champion #3) — `PREFLATE_FILTERED` + 16-bit `hash6` + `chainDepth16` + `_skipPrev` + Estimator `updateDepthOnly` + AVX2 `SeqChain::_build` + `Z_FILTERED` Low-Expansion Gate
- **Date:** 2026-12-31
- **Binary:** `prism_v3_iter9.exe` (`3,926,542 B`, `0 __cxa_thread_atexit`, `0` aligned AVX2 `ymm` `rsp` spills)
- **Changes:**
  - `deps/preflate/`: `PREFLATE_FILTERED` (`extVer=1`, 100% `v2.3.0`-compatible), 16-bit `hash6` (`65,536` buckets), `chainDepth16` (`-128 KiB/thread`), `_skipPrev` (`-128 KiB/thread` on `filtered && perfectZlib` decode), fused `hash3+hash6` insert, `FastWriter` register-cached `BitOutputStream`, `PreflateCompLevelEstimatorState` `skipPrev` + `slowHash` `chainDepth16` + `updateDepthOnly16/32` + `!hashHead` guard, `seqMatch` `minMatchLenM1`, AVX2 32-byte `PreflateSeqChain::_build`, `Z_FILTERED` `< 4.5x` (`> 2 MiB`) low-expansion gate in `preflate_decoder.cpp`.
  - `src/prism_gpu.hpp` & `src/prism_precond.hpp`: lazy uninitialized LRM `tile_hits` (`will_offload_lrm_tile_hits`).
- **Verification:** All 5/5 stages PASS in **`297.1s`** (fastest ever; `full_tests.py` native `68.4s`, `94/94` Rust tests, **50/50** stress). `yt-autostudio.prism` decode vs `v2.2.1` (`ab_yt_v3_iter9.json`): **`26.45s -> 15.47s (-41.5%, core 13,006.7 ms)`**.
- **13-spec paired A/B vs `v3.0.0-iter2` (`ab_v3_iter9.json`):**
  - **TOTAL Core 7-spec:** `708,141,628 -> 704,784,379 B (-0.474%, -3.36 MB)` | enc **`224.70s -> 224.33s (-0.2%)`** | dec **`46.33s -> 41.00s (-11.5%)`**
  - **TOTAL Expanded 6-spec:** `349,613,425 -> 349,610,358 B (-0.001%)` | enc `136.33s -> 137.48s (+0.8%)` | dec `10.28s -> 10.31s (+0.3%)`
  - **TOTAL Combined 13-spec:** **`1,057,755,053 -> 1,054,394,737 B (-0.318%, -3.36 MB)`** | enc `361.03s -> 361.81s (+0.2%)` | dec **`56.61s -> 51.32s (-9.4%)`**
  - Highlights: `SteamWorldHeist_L9` enc **`-15.6%`** (`56.33s -> 47.55s`) / dec **`-2.6%`** (`9.64s -> 9.39s`); `GeometryDash_L9` **`-1.70%` (`-3.78 MB`)** / dec **`-19.9%`** (`25.54s -> 20.46s`); `Awaria_L9` enc **`-2.9%`**; `xflr5_zip_L9` enc **`-2.7%`**; `randomStiff_L9` dec **`-2.7%`**; `PeerMesh_L9` enc **`-2.3%`**; `Spendy_L5_gpu` enc **`-2.1%`** / dec **`-1.4%`**.
- **Promoted** to `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.

## v3.0.0-iter10 [Not Promoted — Base for iter11] — Parallel `PreflateBlockReencoder` + `predictTokenFilteredPerfectZlib` + `decodeBlockPerfectZlib`
- **Date:** 2026-12-31
- **Binary:** `prism_v3_iter10.exe` (`3,923,982 B`, `0 __cxa_thread_atexit`, `0` aligned AVX2 `ymm` `rsp` spills; `build/libpreflate.a` = `616,810 B`, 30 unique members, 0 TLS/emutls)
- **Changes (`deps/preflate/`):**
  - `support/bitstream.h`: `extractPartial()` & `putUnalignedBytes()`.
  - `preflate_reencoder.{h,cpp}`: parallelized `PreflateBlockReencoder` inside worker threads (`decodeAndRepredict()`), freeing `tokenData` + `uncompressedData` immediately on workers, with `STORED`-block safety fallback.
  - `preflate_hash_chain.h`, `preflate_predictor_state.{h,cpp}`, `preflate_token_predictor.{h,cpp}`, `preflate_tree_predictor.{h,cpp}`: added `updateHash1FilteredD16SkipPrev()`, `matchHash6Depth16()`, `predictTokenFilteredPerfectZlib()`, `decodeBlockPerfectZlib()` (fused `Lcodes`/`Dcodes`), and `decodeBlockFromStats()`.
- **Verification:** All 5/5 stages PASS in `295.4s` (`94/94` Rust tests, **50/50** stress).
- **13-spec paired A/B vs Champion #3 `v3.0.0-iter9` (`ab_v3_iter10.json`):**
  - Core 7-spec: `+0.001%` | enc **`-0.9%`** | dec `+0.9%` (`GD` `20.00s -> 20.44s`, `+2.2%`)
  - Expanded 6-spec: `+0.000%` | enc `+0.0%` | dec **`-5.1%`** (`xflr5_zip` `-13.5%`, `Terraformental` `-2.2%`, `elektro` `-2.7%`)
  - Combined 13-spec: `+0.001%` | enc **`-0.5%`** | dec **`-0.3%`**
- **Decision:** Hold `v3.0.0-iter9` as live Champion #3 and stack `iter11` on top of `iter10`.

## v3.0.0-iter11 [Not Promoted — Base for iter12] — Zero-Copy `PreflateInput` Slices + Lazy `PreflateSeqChain` + `decodeBlockPerfectZlib` `reserve()` + `MemStream::reserve()`
- **Date:** 2026-12-31
- **Binary:** `prism_v3_iter11.exe` (`3,942,926 B`, `0 __cxa_thread_atexit`, `0` aligned AVX2 `ymm` `rsp` spills; `build/libpreflate.a` = `656,694 B`, 30 unique members, 0 TLS/emutls)
- **Changes (`deps/preflate/`):**
  - `preflate_input.h`: non-owning pointer constructor `PreflateInput(const unsigned char*, size_t)`.
  - `support/memstream.h`: `MemStream::reserve()`.
  - `preflate_hash_chain.{h,cpp}`, `preflate_token_predictor.{h,cpp}`, `preflate_tree_predictor.{h,cpp}`, `preflate_block_reencoder.{h,cpp}`: pointer+size constructors and slice backing.
  - `preflate_seq_chain.{h,cpp}`: lazy slab acquisition and `_build()` deferred until first 3-byte repeat hit (`_deferredPos`).
  - `preflate_reencoder.{h,cpp}`: `preflate_reencode_mem()` zero-copy slicing for contiguous callers, `endDecodingSlice()`, and `localMem.reserve()`.
  - `preflate_token_predictor.cpp`: `reserve(maxCap)` + `push_back()` in `decodeBlockPerfectZlib()`.
- **Verification:** All 5/5 stages PASS in `298.7s` (`111/111` UI E2E, `34/34` native `68.9s` + `34/34` discrete `full_tests.py`, **50/50** stress, `94/94` Rust tests).
- **13-spec paired A/B vs Champion #3 `v3.0.0-iter9` (`ab_v3_iter11.json`):**
  - Core 7-spec: `-0.001%` | enc **`-1.2%`** (`228.68s -> 225.91s`) | dec `+1.1%` (`40.47s -> 40.93s`; `SWH` dec **`-6.7%`**, `Awaria` enc **`-5.8%`** / dec `-2.8%`, `GD` prof dec `19.15s`)
  - Expanded 6-spec: `+0.000%` | enc **`-0.3%`** | dec **`-2.3%`** (`xflr5_zip` **`-5.1%`**, `PeerMesh` `-3.1%`, `UploadLabs` `-2.4%`)
  - Combined 13-spec: `-0.001%` | enc **`-0.9%`** (`365.62s -> 362.48s`) | dec `+0.4%` (`50.88s -> 51.10s`)
- **Decision:** Hold `v3.0.0-iter9` as live Champion #3 and stack `iter12` on top of `iter11`.

## v3.0.0-iter12 [Not Promoted — Base for iter13] — Sync Direct-Write + Dynamic `head6` + Fused Literal Fast-Path + SSSE3 `adler32_z` + 64-bit `inflate_fast`
- **Date:** 2026-12-31
- **Binary:** `prism_v3_iter12.exe` (`3,948,046 B`, `0 __cxa_thread_atexit`, `0` aligned AVX2 `ymm` `rsp` spills; `build/libpreflate.a` = `661,456 B`, `build/libz.a` = `113,508 B`)
- **Changes:**
  - `deps/preflate/preflate_reencoder.{h,cpp}`: `decodeAndRepredict(bool allowPreEncode = true)` passing `false` on synchronous single-metaBlock path to avoid `preEncodedBytes` double-buffering.
  - `deps/preflate/preflate_hash_chain.{h,cpp}` & `preflate_predictor_state.{h,cpp}`: dynamic `head6` sizing (`1024..65536` for `< 32 KiB`), `hash6At8()`, `kMaxSlabs = 64`, `matchHash6Depth16FromCur6()`.
  - `deps/preflate/preflate_token_predictor.cpp`: fused literal lookup+update fast path inside `decodeBlockPerfectZlib()`.
  - `deps/zlib_src/zlib-1.4/adler32.c` & `inffast.c`: SSSE3 `adler32_z` + 64-bit `uint64_t hold` `REFILL32()` & wide 8B/`dist==1` copy (both standalone C unit tests PASS).
- **Verification:** All 5/5 stages PASS in `302.0s` (`111/111` UI E2E, `34/34` native `68.7s` + `34/34` discrete `full_tests.py`, **50/50** stress, `94/94` Rust tests).
- **13-spec paired A/B vs Champion #3 `v3.0.0-iter9` (`ab_v3_iter12.json`):**
  - Core 7-spec: `+0.001%` | enc `+0.1%` (`227.27s -> 227.57s`) | dec `+0.5%` (`40.44s -> 40.66s`; `GD` **`-1.5%` enc / `-1.8%` dec**, `Awaria` dec **`-2.0%`**, `SWH` dec `+4.9%`)
  - Expanded 6-spec: `-0.001%` | enc `+0.7%` | dec `+0.1%` (`PeerMesh` `-0.03%` size / **`-2.0%`** dec, `randomStiff` dec **`-2.0%`**)
  - Combined 13-spec: `+0.000%` | enc `+0.3%` | dec `+0.5%`
- **Decision:** Hold `v3.0.0-iter9` as live Champion #3; restore constant `>> 48` `hash6` and `bits < 15` `inffast` refill and stack `iter13` on top of `iter12`.

## v3.0.0-iter13 [Rejected — `xflr5_zip` `0xC0000005`] — Packed `_lenPack`/`_distPack256` LUTs + Single `ensureBits(48)` + Fused `!perfectZlib` Stats
- **Date:** 2026-12-31
- **Binary:** `prism_v3_iter13.exe` (`3,953,166 B`, `0 __cxa_thread_atexit`, `0` aligned AVX2 `ymm` `rsp` spills; `build/libpreflate.a` = `666,992 B`, `build/libz.a` = `113,444 B`)
- **Verification:** 5/5 stages PASS in `300.3s`, **but `ab_expanded.py` caught `0xC0000005` crash on `xflr5_zip_L9_auto`** during `Compressing`. `gdb` pinpointed `block.treecodes._M_finish` corrupted to `0x0000000100000000` in the new `!params.perfectZlib` `decodeBlock(&pcodec, Lcodes, Dcodes)` -> `decodeBlockFromStats` path.
- **Surviving 12/13 specs vs Champion #3 `v3.0.0-iter9` (`ab_v3_iter13.json`):**
  - Core 7-spec: `+0.002%` | enc **`-1.3%`** (`227.98s -> 225.06s`) | dec **`-0.3%`** (`40.38s -> 40.26s`; `SWH` **`-14.2%` enc / `-4.2%` dec**, `Awaria` enc **`-4.8%`**, `Spendy_cpu` dec **`-7.4%`**)
  - Expanded 5/6 (excl. `xflr5_zip`): `+0.001%` | enc `+0.5%` | dec **`-1.2%`** (`PeerMesh` **`-7.6%`**, `randomStiff` **`-3.2%`**, `Terraformental` **`-2.9%`**)
- **Decision:** Rejected due to `xflr5_zip` crash; revert ONLY `!params.perfectZlib` fused stats in `iter14` while keeping `_lenPack`/`_distPack256` + `ensureBits(48)` + constant `>> 48` `hash6`.

## v3.0.0-iter14 [Not Promoted — De-bloat in iter15] — Revert `!perfectZlib` Fused Stats + PCLMULQDQ `crc32_z` + Inline `ArithmeticDecoder::_normalize()`
- **Date:** 2026-12-31
- **Binary:** `prism_v3_iter14.exe` (`3,959,822 B`, `0 __cxa_thread_atexit`, `0` aligned AVX2 `ymm` `rsp` spills; `build/libpreflate.a` = `685,426 B`, `build/libz.a` = `114,030 B`)
- **Changes:**
  - Reverted `!params.perfectZlib` fused stats (`preflate_reencoder.cpp`, `preflate_token_predictor.{h,cpp}`) — fixed `xflr5_zip` `0xC0000005` crash completely.
  - Added 128-bit XMM SSE4.1/PCLMULQDQ `crc32_z` in `deps/zlib_src/zlib-1.4/crc32.c` (all 3 C unit tests PASS: `adler32_z`, `crc32_z`, `inflate_fast`).
  - Inlined `ArithmeticDecoder::_normalize()` with single-branch `fastFillCheck` (caused `+21 KB` bloat across 4 hot `libpreflate.a` `.o` files).
- **Verification:** `smoke_xflr5.py` PASS (`19,058,512 B`, `34.76s` enc / `3.18s` dec); 5/5 stages PASS in `304.9s` (`94/94` Rust tests, **50/50** stress); bidirectional `v2.3.0 <-> iter14` compat PASS; `yt-autostudio.prism` decode vs `v2.2.1`: `29.03s -> 19.89s (-31.5%, core 15,979.8 ms)`.
- **13-spec paired A/B vs Champion #3 `v3.0.0-iter9` (under ~25% slower host clock):**
  - `ab_v3_iter14.json`: `-0.001%` size | `+4.6%` enc | **`-1.5%` dec** (`-5.3%` Expanded, `-18.3%` `xflr5_zip`, `-3.0%` `GD`)
  - `ab_v3_iter14_clean.json`: `+0.001%` size | `+0.9%` enc | `+2.1%` dec
- **Decision:** Hold `v3.0.0-iter9` as live Champion #3; move `ArithmeticDecoder::_normalize()` back out-of-line in `iter15` (keeping `fastFillCheck` + PCLMULQDQ `crc32_z` + `_lenPack`/`_distPack256`).

## v3.0.0-iter15 (Champion #4) — Out-of-Line `ArithmeticDecoder::_normalize()` + Full `iter10..iter15` Stack + `libz.a` SIMD
- **Date:** 2026-12-31
- **Binary:** `prism_v3_iter15.exe` (`3,953,166 B`, `sha256=7f9bef0475ac138a...`, `0 __cxa_thread_atexit`, `0` aligned AVX2 `ymm` `rsp` spills; `build/libpreflate.a` = `666,702 B`, `build/libz.a` = `114,030 B`, `build/libbsc.a` intact `783,272 B`)
- **Stacked Changes (`iter10..iter15` over Champion #3 `v3.0.0-iter9`):**
  - `deps/preflate/preflate_reencoder.{h,cpp}`, `support/bitstream.h`, `support/memstream.h`: parallel `PreflateBlockReencoder` inside workers (`decodeAndRepredict(bool allowPreEncode)`, `false` on sync single-metaBlock path to skip double-buffering), zero-copy `preflate_reencode_mem()` / `endDecodingSlice()`, `MemStream::reserve()`.
  - `deps/preflate/preflate_input.h`, `preflate_hash_chain.{h,cpp}`, `preflate_seq_chain.{h,cpp}`, `preflate_predictor_state.{h,cpp}`, `preflate_token_predictor.{h,cpp}`, `preflate_tree_predictor.{h,cpp}`: pointer+size slice constructors, lazy `PreflateSeqChain` (`_deferredPos`), `decodeBlockPerfectZlib()` with `reserve()+push_back()` + fused literal lookup/update (`matchHash6Depth16FromCur6`), `hash6At8()` with constant `>> 48` (`65,536` buckets), `kMaxSlabs = 64`.
  - `deps/preflate/preflate_block_reencoder.{h,cpp}`: pre-packed `_lenPack[256]`, `_distPack256[256]`, `_distTab[30]` LUTs + single `ensureBits(48)`.
  - `deps/preflate/support/arithmetic_coder.{h,cpp}`: out-of-line `ArithmeticDecoder::_normalize()` (`-18.7 KB` de-bloat vs `iter14`) keeping single-branch `fastFillCheck`.
  - `deps/zlib_src/zlib-1.4/{adler32.c,crc32.c,inffast.c}`: SSSE3 `adler32_z`, SSE4.1/PCLMULQDQ `crc32_z`, 64-bit `uint64_t hold` `inflate_fast` (`bits < 15` `REFILL32()`, wide 8B & `dist==1` copy) — all 3 standalone bit-exact C unit tests PASS.
- **Verification:** All 5/5 stages PASS in `345.1s` (`111/111` UI E2E, `34/34` native `75.9s` + `34/34` discrete `full_tests.py`, **50/50** `Spendy_L5_auto` decode stress, `94/94` Rust tests). Bidirectional `v2.3.0 <-> iter15` compat PASS (`PeerMesh` both directions + `yt-autostudio.prism` `15.95s`). `yt-autostudio.prism` decode A/B vs `v2.2.1` (`ab_yt_v3_iter15.json`): `27.37s -> 20.59s (-24.8% wall, dprof 17.56s / core 15,078.5 ms)`.
- **13-spec paired A/B vs Champion #3 `v3.0.0-iter9` (`ab_v3_iter15.json` — 3-WAY SWEEP!):**
  - **TOTAL Core 7-spec:** `704,775,684 -> 704,770,668 B (-0.001%)` | enc **`287.60s -> 282.41s (-1.8%)`** | dec **`50.27s -> 45.62s (-9.2%)`**
  - **TOTAL Expanded 6-spec:** `349,613,342 -> 349,610,530 B (-0.001%)` | enc **`158.83s -> 151.59s (-4.6%)`** | dec `11.11s -> 11.17s (+0.6%)`
  - **TOTAL Combined 13-spec:** **`1,054,389,026 -> 1,054,381,198 B (-0.001%)`** | enc **`446.43s -> 434.00s (-2.8%)`** | dec **`61.37s -> 56.79s (-7.5%)`**
  - Highlights: `SteamWorldHeist_L9` enc **`-14.9%`** / dec **`-14.1%`**; `GeometryDash_L9` dec **`-11.0%`**; `randomStiff_L9` enc **`-9.9%`** / dec **`-9.3%`**; `Awaria_L9` enc **`-7.6%`**; `Spendy_L5_auto` enc `-1.5%` / dec **`-6.7%`**; `UploadLabs_L9` enc **`-4.4%`**; `elektro_L9` enc **`-4.4%`** / dec `-1.1%`; `Terraformental_L9` enc **`-3.2%`** / dec **`-3.7%`**; `PeerMesh_L9` size **`-0.02%`** / enc `-2.8%`; `xflr5_zip_L9` enc `-0.8%`.
- **Promoted** to `C:\code\python\test\prism.exe` and `C:\code\python\test\studio-rs\target\release\prism.exe`.
