# PRISM

[![Release](https://img.shields.io/badge/release-v2.0.2-3fb950?style=flat-square)](https://github.com/danihristov06/prism/releases/tag/v2.0.2)
[![License](https://img.shields.io/badge/license-Apache--2.0-58a6ff?style=flat-square)](LICENSE)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue?style=flat-square)](#building-from-source)
[![Platform](https://img.shields.io/badge/platform-Windows%20x64-lightgrey?style=flat-square)](#prebuilt-release)

PRISM is a multi-threaded C++17 solid file and directory archiver. It is built to get smaller archives than `lzma2` (7-Zip `-mx=9`) while still encoding and decoding faster, with built-in SHA-256 verification.

---

## How It Works

- **Bucketed solid archiving**: Files are sorted into separate solid streams (`TEXT`, `EXEC_X86`, `BINARY`, `TAR_ARCHIVE`, `META`) so similar data shares a dictionary and buckets can be processed in parallel.
- **CDC deduplication**: Rolling-hash chunking removes repeated blocks across files and versions before compression.
- **Long-range matching (LRM)**: A 4-way associative matcher with a `512 MB` window catches long-distance repeats ahead of the entropy coders.
- **Backends**:
  - **BSC (`BWT + QLFC`)** for text, JSON, JS/TS, source code, and logs.
  - **LZMA2 + BCJ2 + `PMCH`** with context probing, x86 `BCJ2`, Mach-O (`ARM64` & `x86_64`) and ELF64 (`ARM64` & `x86_64`) branch filters, and a PE `SizeOfCode` check so data-only DLLs (like `icudt64.dll`) are left alone.
- **Stride preconditioner**: Detects 8/32/64-bit record strides, applies column delta coding + byte transposition, and reverses it on decode.
- **TarDemux & preflate**: Unpacks `.tar`, `.tar.gz`, and `.zip` streams into solid buckets and reconstructs DEFLATE streams losslessly.
- **Win32 & GUI**: Uses Win32 `CreateFileW`/`ReadFile` I/O, parallel `BCJ2` decoding, and ships with **PRISM Studio** (`PRISM-Studio.exe` via `pywebview`, no Python install needed).

---

## Benchmarks (PRISM vs `lzma2`)

> File sizes are in binary **MB** (`bytes / 1,048,576`, matching Windows Explorer and PRISM Studio).

### 1. Real-World Polyglot Project (`467.73 MB`, 35,576 files)

Mixed app folder with `153 MB` Mach-O + DWARF binaries, `103 MB` `.js`, `42.58 MB` `.tar.gz`, `39.4 MB` `.map`, `32.8 MB` `.dll`, and `22.7 MB` `.ts`.

![Real-World Polyglot Project: PRISM v1.0.2 vs 7-Zip LZMA2](docs/charts/realworld_vs_lzma2.png)

| Archiver / Preset | Compressed Size | Size vs `lzma2` | Encode Time | Encode Speedup | Decode / SHA-256 Verify |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **7-Zip `lzma2` (`-mx=9`)** | `104.00 MB` | Baseline | `80.00s` | `1.00x` | — |
| **PRISM Normal (`--level 5`)** | `81.25 MB` | `-21.9%` smaller | `34.09s` | `2.35x` faster | `4.23s` / `4.66s` (`100.4 MiB/s`) |
| **PRISM Ultra (`--level 9`)** | `79.58 MB` | `-23.5%` smaller | `57.38s` | `1.39x` faster | `5.77s` / `5.87s` (`79.7 MiB/s`) |

---

### 2. Silesia Corpus & Deduplication Suite (`10/10` Wins vs `lzma2`)

![Silesia Corpus Compression Ratio: PRISM vs 7-Zip LZMA2](docs/charts/silesia_vs_lzma2_ratio.png)

![Silesia Corpus Encode and Decode Speed: PRISM vs 7-Zip LZMA2](docs/charts/silesia_vs_lzma2_speed.png)

<details>
<summary>Full 10-target Silesia &amp; Dedup Suite table (from <code>prism_benchmark_results.json</code>)</summary>

| Target | Original (MB) | `lzma2` Ratio | PRISM Ratio | `lzma2` Enc | PRISM Enc | `lzma2` Dec | PRISM Dec |
| :--- | :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| `silesia.tar` | `202.14` | `22.97%` | `21.28%` | `2.71 MiB/s` | `22.72 MiB/s` | `107.6 MiB/s` | `115.1 MiB/s` |
| `silesia_dir` | `202.12` | `22.97%` | `21.28%` | `1.61 MiB/s` | `19.04 MiB/s` | `40.3 MiB/s` | `116.2 MiB/s` |
| `mozilla` | `48.85` | `26.05%` | `24.55%` | `1.80 MiB/s` | `10.40 MiB/s` | `69.1 MiB/s` | `110.4 MiB/s` |
| `ooffice` | `5.87` | `39.43%` | `35.31%` | `4.37 MiB/s` | `7.78 MiB/s` | `41.9 MiB/s` | `46.5 MiB/s` |
| `osdb` | `9.62` | `28.28%` | `26.75%` | `3.80 MiB/s` | `39.42 MiB/s` | `63.9 MiB/s` | `65.3 MiB/s` |
| `dickens` | `9.72` | `27.78%` | `25.82%` | `1.63 MiB/s` | `45.03 MiB/s` | `63.3 MiB/s` | `72.5 MiB/s` |
| `xml` | `5.10` | `8.51%` | `8.33%` | `3.90 MiB/s` | `59.25 MiB/s` | `41.0 MiB/s` | `71.8 MiB/s` |
| `mr` | `9.51` | `27.56%` | `24.55%` | `1.14 MiB/s` | `50.22 MiB/s` | `17.9 MiB/s` | `48.2 MiB/s` |
| `sao` | `6.92` | `60.87%` | `55.90%` | `1.44 MiB/s` | `9.76 MiB/s` | `12.6 MiB/s` | `68.3 MiB/s` |
| `dedup_suite` | `128.87` | `14.53%` | `14.30%` | `1.20 MiB/s` | `16.32 MiB/s` | `55.9 MiB/s` | `169.7 MiB/s` |

</details>

---

### 3. PRISM v1.0.2 vs v1.0.1

![PRISM v1.0.2 vs v1.0.1 Improvements](docs/charts/prism_v102_vs_v101.png)

---

### 4. PRISM v1.0.2 (PGO) 9-Workload Suite

![PRISM v1.0.2 PGO 9-Workload Suite](docs/charts/prism_v102_suite.png)

---

## Compression Presets

| Preset | CLI Flag | Notes |
| :--- | :--- | :--- |
| **Fast** | `--fast` / `--level 1` | Fastest archiving |
| **Normal** | `--level 5` | Balanced speed & ratio (`32–48 MB` LZMA2, 2-way LRM) |
| **Ultra** | `--ultra` / `--level 9` | Smallest size (adaptive codec/context probe, 4-way LRM, `64 MB` solid LZMA2). Default in PRISM Studio |

---

## Usage

### CLI (`prism.exe`)

By default, `--threads` uses `logical_cores - 2` on 4+ thread CPUs so the rest of the system stays responsive. Pass `--threads N` to override.

```bash
# Compress a file or directory (CLI default: --level 5)
prism c <input_path> <output.prism> [-y|-n] [--meta] [--threads N]

# Compress with Ultra preset (--level 9)
prism c <input_path> <output.prism> --ultra -y

# Compress with a specific level (1..9)
prism c <input_path> <output.prism> --level 7 -y

# Stream via stdin / stdout (use '-' for input or output)
type data.bin | prism c - - > data.prism
prism d data.prism - > restored.bin

# Append or update files/directories in an existing directory archive
prism u <archive.prism> <path1> [path2 ...] [--level 5] [--meta]

# Decompress
prism d <input.prism> <output_path> [-y|-n]

# Verify archive integrity (lossless + SHA-256 check)
prism t <input.prism> --sha256

# Inspect archive metadata / list contents
prism i <input.prism>
prism l <input.prism>

# Extract single or multiple entries
prism x1 <input.prism> <entry_path> <output_file> [-y|-n]
prism xm <input.prism> <out_dir> <entry1> [entry2 ...] [-y|-n]
```

### PRISM Studio & Python API

PRISM Studio is a `pywebview` desktop app with Dark/Light themes, Step/Total ETA progress, archive browsing, direct-open, PC Storage Optimizer, Direct-Use Vault, Smart Media Optimization, and `.prism` file association. It defaults to Ultra (`--level 9`), lossless same-format (`native`) media optimization, and `logical_cores - 2` threads.

- **Standalone Windows x64**: Download `prism-studio-v2.0.2-windows-x64.zip` from Releases and run `PRISM-Studio.exe` (no Python required).
- **From Source**:

```bash
python prism_gui.py
```

```python
import prism

prism.compress("my_folder", "archive.prism", ultra=True)
prism.decompress("archive.prism", "restored_folder")
```

---

## Building from Source

### Prerequisites

- **C++17 compiler** with OpenMP (`gcc` / `g++` / `ar` — e.g. [w64devkit](https://github.com/skeeto/w64devkit) or MinGW-w64 on Windows)
- **Python 3.9+**

### Build CLI (`prism.exe`)

```bash
git clone https://github.com/danihristov06/prism.git
cd prism

# Fetch libbsc, LZMA SDK, zlib, and preflate, then build static libs + prism.exe
python build.py
```

Optional flags:
- `--portable`: compile with `-msse4.2` instead of `-march=native -mavx2 -mbmi2`.
- `--toolchain <dir>`: path to `gcc`, `g++`, and `ar`.
- `--skip-fetch`: reuse archives already in `deps/`.

### Build Standalone PRISM Studio

```bash
pip install pywebview pillow pyinstaller
python build_studio.py
```

Outputs `dist/PRISM-Studio/PRISM-Studio.exe` along with `dist/prism-studio-v2.0.2-windows-x64.zip` and `dist/prism-cli-v2.0.2-windows-x64.zip`.

---

## Prebuilt Release

Windows x64 builds (`prism-studio-v2.0.2-windows-x64.zip`, `prism-cli-v2.0.2-windows-x64.zip`, `prism.exe`, and `SHA256SUMS.txt`) are on the [GitHub Releases](https://github.com/danihristov06/prism/releases) page.

---

## Changelog

### v2.0.2

- **Lower RAM & fewer copies**: Deferred preconditioner allocations, zero-copy segmented bucket writes, BSC single-chunk fast path, and stricter `SharedChunkPool` RAM/slot gating (`-11%` to `-45%` lower peak RAM across real-world test folders, up to `-15%` faster Normal encode).
- **Single-pass disk reads & slow-disk / low-RAM tuning**: Eliminated redundant small-file reads (`1.00x` read bytes across all 10 test cases), added adaptive multi-part splitting for `<= 16 GB` RAM machines, NTFS file preallocation, directory-sorted parallel extraction, and RAM-gated async prefetch/write-out overlap.
- **Fixed live speed, processed bytes, ETA, and ratio**: Restored 5-field `[PROGRESS]` output across single-part, multi-part, GUI Compress/Extract, Benchmark, and Storage Optimizer, plus skipped unnecessary media staging when no media files need conversion.

<details>
<summary>v2.0.1 Changelog</summary>

- **Strict `--threads` cap & `SharedChunkPool`**: Enforced `--threads` across all codecs and added a shared work-stealing chunk pool so idle threads pick up work across concurrent buckets. Default thread count is now `logical_cores - 2` on 4+ thread CPUs.
- **Lower RAM & commit usage**: Added live RAM-budget clamping, streaming LZMA2 output buffers, and early buffer frees (`-15%` to `-48%` peak commit on real-world folders).
- **Large directory & 64-bit bucket support**: Added 64-bit bucket lengths and automatic multi-part streaming for large directories (e.g. 14+ GB games on 16 GB RAM machines).
- **PRISM Studio fixes & defaults**: Fixed UI stalls when the window was unselected/minimized by moving `evaluate_js` updates to a background queue, and set defaults to Ultra (`--level 9`), `native` lossless media modes, and `logical_cores - 2` threads.

</details>

<details>
<summary>v2.0.0 Changelog</summary>

- **Standalone PRISM Studio Bundle (`PRISM-Studio.exe`)**: Self-contained Windows x64 `pywebview` desktop application (`build_studio.py`) — zero Python installation required.
- **Streaming `stdin`/`stdout` Mode**: `prism c - -` and `prism d - -` support binary `stdin`/`stdout` piping.
- **Archive Append / Update (`prism u`)**: `prism u <archive.prism> <path1> [path2 ...]` appends or updates files and directories in existing directory `.prism` archives.
- **Preflate DEFLATE Precompression & v2 Engine**: Integrated `preflate` (`build.py`) for lossless DEFLATE stream reconstruction, alongside `prism_cm.hpp` / `prism_tensor.hpp`, dual Step/Total ETA, and `90–95%` CPU stability.

</details>

<details>
<summary>v1.0.2 Changelog</summary>

- **Hardware SHA-NI Acceleration**: Added x86 SHA-NI (`_mm_sha256rnds2_epu32`, `_mm_sha256msg1_epu32`, `_mm_sha256msg2_epu32`) for `Sha256::compress_block` with automatic scalar fallback for `--portable` builds.
- **Zero-Alloc `PDIR` SHA-256 Verification**: Eliminated 35,576+ heap allocations in `cmd_verify` using zero-copy `const char*` views, stack formatting, and an `O(N)` already-sorted fast path.
- **OpenMP Thread-Limit Control & LPT Chunk Scheduling**: Added `decode_thread_limit()` and Longest-Processing-Time chunk scheduling.
- **Parallel Decode Pipelines**: Parallelized `PMCH` section branch filtering, `lrm_lzma2_decompress`, `exec_x86`, `tar_demux_decode`, `cdc_decode`, and `decode_tar_demux_parts`.
- **Improved Ultra 96 KB LZMA Probe**: Upgraded the Ultra chunk probe and tightened BSC hijack thresholds (`<= 95%` Ultra / `<= 96%` Normal).

</details>

<details>
<summary>v1.0.1 Changelog</summary>

- **Adaptive Per-Chunk Codec & LZMA2 Context Selector**: Probes each >= 2 MB chunk using a 96 KB sample across 4 LZMA `(lc, lp, pb)` configurations and `libbsc`.
- **4-Way Associative Long-Range Matcher (LRM)**: Expanded LRM window to `512 MB` with 4-way slot associativity (`mode >= 3`).
- **Universal Binary Branch Filter (ELF64 + Mach-O + PE)**: Extended `PMCH` to detect 64-bit little-endian ELF binaries alongside Mach-O and PE `BCJ2`.
- **Full Multi-Bucket Parallel Pipeline & Solid Normal Blocks**: Runs `TEXT`, `BINARY`, `EXEC_X86`, and `TAR_ARCHIVE` buckets concurrently.

</details>

---

## Third-Party Libraries & License

PRISM is licensed under the **Apache License 2.0** (see [`LICENSE`](LICENSE)).

- [libbsc](https://github.com/IlyaGrebnov/libbsc) — Apache License 2.0
- [LZMA SDK](https://github.com/ip7z/7zip) — Public Domain
- [zlib](https://github.com/madler/zlib) — zlib License
