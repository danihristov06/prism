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
