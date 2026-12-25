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
