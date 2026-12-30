# PRISM

[![Release](https://img.shields.io/badge/release-v2.2.1-3fb950?style=flat-square)](https://github.com/danihristov06/prism/releases/tag/v2.2.1)
[![License](https://img.shields.io/badge/license-Apache--2.0-58a6ff?style=flat-square)](LICENSE)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue?style=flat-square)](#building-from-source)
[![Rust](https://img.shields.io/badge/Studio-Rust%20%2B%20WebView2-orange?style=flat-square)](#prism-studio--python-api)
[![Platform](https://img.shields.io/badge/platform-Windows%20x64-lightgrey?style=flat-square)](#prebuilt-release)

PRISM is a multi-threaded C++17 solid file and directory archiver with multi-vendor OpenCL GPU acceleration and a native Rust/WebView2 desktop app (**PRISM Studio**). It achieves smaller archives than `lzma2` (7-Zip `-mx=9`) while encoding and decoding significantly faster, backed by Format v2 per-bucket integrity checksums and FIPS 180-4 hardware SHA-NI verification.

> **Format v2 Breaking Change (`v2.2.1+`, saving `v3.0.0` for the next major speed leap):** PRISM `v2.2.1` introduces **Format v2** and drops legacy Format v1 archive reading (v1 archives are cleanly rejected). Extract any older v1 `.prism` archives with `v2.2.0` before re-archiving them with `v2.2.1`.

---

## How It Works

- **PRISM Format v2 (`v2.2.1+`)**:
  - **36-byte container header** with independent `header_crc32` and `payload_crc32`.
  - **24-byte seekable `BucketEntryV2` table** with per-bucket CRC32 covering both compressed and uncompressed (`BUCKET_STORE`) payloads — closing raw bit-flip gaps.
  - **Columnar front-coded `PDR2` directory index** (`-5.6%` faster `prism l` listing latency vs `v2.2.0`).
  - **Seekable selective extraction (`x1` / `xm`)** that reads and decompresses only the bucket(s) holding requested entries.
  - **FIPS 180-4 SHA-NI hardware verification** (verified single-block `"abc"` and multi-block parity vs `hashlib.sha256`, with scalar fallback for `--portable` builds).
- **Zero-TLS `UnifiedDecodePool` & Overlapped Pipeline**:
  - Single-mutex max-heap work-stealing decode scheduler with anti-head-of-line-blocking RAM admission, eliminating nested OpenMP contention and the bucket-to-PSFP barrier.
  - Overlaps bucket CRC32 verification, bucket decompression, per-file PSFP decode, CDC `chunk_table` decode, and parallel parent directory creation (`-12.6%` faster 33,000+-file `prism x` extraction vs `v2.2.0`).
  - Strict build invariants: **`0 __cxa_thread_atexit`** symbols (immune to MinGW-w64 TLS destructor heap-corruption races) and **`0`** aligned AVX2 `ymm` `rsp` stack spills.
- **Multi-Vendor OpenCL GPU Acceleration (`--device cpu|gpu|auto`)**:
  - Supports discrete NVIDIA/AMD/Intel GPUs and integrated GPUs with adaptive slot scheduling (`1` slot on unified iGPUs, `2` async slots on discrete GPUs), software-adapter filtering, and binary caching.
- **Bucketed solid archiving & codecs**:
  - Files are sorted into solid streams (`TEXT`, `STRIDE`, `EXEC_X86`, `EXEC_SPARC`, `BINARY`, `BINARY_BWT`, `TAR_ARCHIVE`, `STORE`, `META`) so similar data shares a dictionary and encodes/decodes concurrently (including LPT-sorted concurrent encoding for all-small `< 2 MiB` bucket sets).
  - **CDC deduplication**, **512 MB 4-way Long-Range Matcher (LRM)**, **BSC (`BWT + QLFC`)**, **LZMA2 + BCJ2 + `PMCH`** (PE/ELF64/Mach-O filters + PE `SizeOfCode` guard), **Stride preconditioner**, and **TarDemux + `preflate`** lossless DEFLATE reconstruction.
- **PRISM Studio (`prism-studio.exe` — Native Rust + WebView2)**:
  - Replaces the legacy Python/`pywebview` GUI (zero Python runtime required).
  - Includes **Storage Optimizer** (calibrated multi-signal confidence, strict tri-state act/delete separation, protected AI/vault paths, streaming `.zip`/`.tar.gz` repacking), **PRISM Shelf** (pin/evict/sync direct-use vault with media modes), **Archives Library** (instant `.prism` search), **Benchmarks**, and **Smart Media Optimization**.

---

## Benchmarks

> File sizes in the `v2.2.1` table use decimal **MB** (`bytes / 1,000,000`). Historical `lzma2` charts below use binary **MiB** (`bytes / 1,048,576`).

### 1. `v2.2.1` Real-World 7-Spec Suite (`--threads 10`, SHA-256 Verified)

Paired benchmark of promoted **`v2.2.1`** (`prism.exe`, `3,899,406 B`) across CPU, GPU, and Auto hybrid modes on real developer repos and Steam games:

| Case | Preset | Device | Compressed Size | Encode Time | Decode + SHA-256 |
| :--- | :---: | :---: | :---: | :---: | :---: |
| `codePack` | Normal (`L5`) | `auto` | `1.53 MB` (`1,528,788 B`) | `1.52s` | `0.40s` |
| `Spendy` | Normal (`L5`) | `cpu` | `63.85 MB` (`63,854,279 B`) | `11.91s` | `2.59s` |
| `Spendy` | Normal (`L5`) | `gpu` | `63.85 MB` (`63,853,409 B`) | `11.92s` | `2.69s` |
| `Spendy` | Normal (`L5`) | `auto` | `63.86 MB` (`63,855,317 B`) | `11.87s` | `2.68s` |
| `Awaria` | Ultra (`L9`) | `auto` | `128.85 MB` (`128,853,725 B`) | `46.61s` | `2.48s` |
| `SteamWorldHeist` | Ultra (`L9`) | `auto` | `163.91 MB` (`163,910,366 B`) | `68.83s` | `15.71s` |
| `GeometryDash` | Ultra (`L9`) | `auto` | `222.81 MB` (`222,812,250 B`) | `112.32s` | `23.88s` |
| **TOTAL (7-spec)** | **L5–L9** | **all** | **`708.67 MB`** (`708,668,134 B`) | **`264.98s`** | **`50.42s`** |

#### `v2.2.1` vs `v2.2.0` Real-World Operations (`Spendy L5`, 33,000+ entries)

| Operation | `v2.2.0` (Format v1) | `v2.2.1` (Format v2) | Delta |
| :--- | :---: | :---: | :---: |
| `prism l` (median of 5, columnar `PDR2`) | `136.9 ms` | `129.3 ms` | **`-5.6%` faster** |
| `prism x` (median of 3, `UnifiedDecodePool` + overlapped mkdir) | `85.39s` | `74.65s` | **`-12.6%` faster** (`-10.73s`) |

---

### 2. Historical `lzma2` Comparisons (Polyglot & Silesia)

> Recorded with PRISM v1.0.2 vs 7-Zip `lzma2` (`-mx=9`) for reference.

![Real-World Polyglot Project: PRISM v1.0.2 vs 7-Zip LZMA2](docs/charts/realworld_vs_lzma2.png)

| Archiver / Preset | Compressed Size | Size vs `lzma2` | Encode Time | Encode Speedup | Decode / SHA-256 Verify |
| :--- | :---: | :---: | :---: | :---: | :---: |
| **7-Zip `lzma2` (`-mx=9`)** | `104.00 MB` | Baseline | `80.00s` | `1.00x` | — |
| **PRISM Normal (`--level 5`)** | `81.25 MB` | `-21.9%` smaller | `34.09s` | `2.35x` faster | `4.23s` / `4.66s` (`100.4 MiB/s`) |
| **PRISM Ultra (`--level 9`)** | `79.58 MB` | `-23.5%` smaller | `57.38s` | `1.39x` faster | `5.77s` / `5.87s` (`79.7 MiB/s`) |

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

## Compression Presets

| Preset | CLI Flag | Notes |
| :--- | :--- | :--- |
| **Fast** | `--fast` / `--level 1`–`2` | PRISM's unified algorithm with a fast preset (no external Zstd) |
| **Normal** | `--level 5` | Balanced speed & ratio (`32–48 MB` LZMA2, 2-way LRM). CLI default |
| **Ultra** | `--ultra` / `--level 9` | Smallest size (adaptive codec/context probe, 4-way LRM, `64 MB` solid LZMA2). Default in PRISM Studio |

---

## Usage

### CLI (`prism.exe`)

By default, `--threads` uses `logical_cores - 2` on 4+ thread CPUs so the rest of the system stays responsive. Pass `--threads N` to override, and `--device cpu|gpu|auto` to select compute mode.

```bash
# Compress a file or directory (CLI default: --level 5)
prism c <input_path> <output.prism> [-y|-n] [--meta] [--threads N] [--device auto|cpu|gpu]

# Compress with Ultra preset (--level 9) on CPU+GPU hybrid
prism c <input_path> <output.prism> --ultra --device auto -y

# Compress with a specific level (1..9)
prism c <input_path> <output.prism> --level 7 -y

# Stream via stdin / stdout (use '-' for input or output)
type data.bin | prism c - - > data.prism
prism d data.prism - > restored.bin

# Append or update files/directories in an existing directory archive
prism u <archive.prism> <path1> [path2 ...] [--level 5] [--meta]

# Decompress (extract)
prism d <input.prism> <output_path> [-y|-n]
prism x <input.prism> <output_dir> [-y|-n] [--threads N]

# Verify archive integrity (Format v2 CRC32 + lossless + FIPS SHA-256)
prism t <input.prism> --sha256 [--device auto|cpu|gpu]

# Inspect archive metadata / list contents (columnar PDR2)
prism i <input.prism>
prism l <input.prism>

# Seekable single or multiple entry extraction (Format v2 BucketEntryV2)
prism x1 <input.prism> <entry_path> <output_file> [-y|-n]
prism xm <input.prism> <out_dir> <entry1> [entry2 ...] [-y|-n]
```

### PRISM Studio & Python API

**PRISM Studio** (`prism-studio.exe`) is a native **Rust + WebView2** desktop application with Dark/Light themes, Step/Total ETA progress, Archives Library search (`Ctrl+K`), PRISM Shelf (direct-use vault with pin/evict/sync & media modes), Storage Optimizer (calibrated confidence, tri-state act/delete marks, streaming archive repacking), Benchmarks, Smart Media Optimization, Compute Device selector (`CPU` / `GPU` / `Auto`), and `.prism` file association.

- **Standalone Windows x64**: Download `prism-studio-v2.2.1-windows-x64.zip` from Releases and run `prism-studio.exe` (includes `prism.exe` and `WebView2Loader.dll`; no Python required).

```python
import prism

prism.compress("my_folder", "archive.prism", ultra=True)
prism.decompress("archive.prism", "restored_folder")
```

---

## Building from Source

### Prerequisites

- **C++17 compiler** with OpenMP (`gcc` / `g++` / `ar` — e.g. MinGW-w64 / WinLibs GCC on Windows)
- **Rust / Cargo** (for native `studio-rs` PRISM Studio)
- **Node.js** (for `gui/ui/app.js` check and `tools/test_ui_e2e.mjs`)
- **Python 3.9+** (for `tools/release.py` and `tools/full_tests.py`)

### Build CLI (`prism.exe`)

```bash
git clone https://github.com/danihristov06/prism.git
cd prism

# Fresh build from deps/ (fetches libbsc, LZMA SDK, zlib, preflate)
python build.py
```

> **Note:** On MinGW-w64 GCC, keep `-Wa,-muse-unaligned-vector-move` enabled (avoids unaligned AVX2 `ymm` stack spills) and avoid non-trivial `thread_local` destructors (`0 __cxa_thread_atexit`).

### Build Native PRISM Studio & Package Release

```bash
# Build prism-studio.exe
cargo build --release --manifest-path studio-rs/Cargo.toml

# Run tests
node --check gui/ui/app.js
node tools/test_ui_e2e.mjs
python -B tools/full_tests.py
cargo test --release --manifest-path studio-rs/Cargo.toml -- --test-threads=1

# Package/publish release using prebuilt binaries
python -B tools/release.py --version 2.2.1 --skip-build --skip-tests --message "v2.2.1: Format v2 & UnifiedDecodePool"
```

---

## Prebuilt Release

Windows x64 builds (`prism-studio-v2.2.1-windows-x64.zip`, `prism-cli-v2.2.1-windows-x64.zip`, `prism.exe`, and `SHA256SUMS.txt`) are published on the [GitHub Releases](https://github.com/danihristov06/prism/releases) page.

---

## Changelog

### v2.2.1 (Format v2)

- **Breaking — Format v2 Container & Legacy v1 Drop**: 36-byte header with `header_crc32` + `payload_crc32`, 24-byte seekable `BucketEntryV2` table with per-bucket CRC32 covering uncompressed `BUCKET_STORE` payloads, columnar front-coded `PDR2` directory index (`prism l` **-5.6%** faster), and seekable `x1`/`xm`. Legacy Format v1 archives are cleanly rejected.
- **FIPS 180-4 SHA-NI Bug Fix**: Fixed `Sha256::compress_block` message schedule ordering and initial `state0`/`state1` lane packing; verified `"abc"` and `1 MiB` multi-block parity against `hashlib.sha256`.
- **`UnifiedDecodePool` & Overlapped Pipeline**: Zero-TLS single-mutex max-heap work-stealing decode scheduler removing nested OpenMP and the bucket-to-PSFP barrier in `verify_dir_archive` / `extract_dir_buckets`, overlapping CRC32, CDC `chunk_table` decode, and `create_unique_parent_dirs_parallel` (`prism x` on 33k+ files **-12.6%** faster vs `v2.2.0`), plus concurrent LPT-sorted all-small bucket encoding.
- **Verification**: `0 __cxa_thread_atexit` symbols, `0` aligned AVX2 `ymm` `rsp` spills, **50/50** `Spendy_L5_auto` decode stress pass, dual-path `full_tests.py` (native iGPU + `PRISM_GPU_FORCE_DISCRETE=1`), 111/111 UI E2E buttons, and 94/94 Rust tests.

### v2.2.0 (Final Format v1 Release)

- Eliminated Windows MinGW-w64 `0xC0000374 STATUS_HEAP_CORRUPTION` by removing all non-trivial `thread_local` destructors (`0 __cxa_thread_atexit`, 50/50 stress pass).
- Consolidated multi-vendor OpenCL GPU support (`--device cpu|gpu|auto`), native Rust + WebView2 PRISM Studio, Archives Library, PRISM Shelf, and calibrated Storage Optimizer.

<details>
<summary>Older Changelogs (v2.0.2 – v1.0.1)</summary>

### v2.0.2
- **Lower RAM & fewer copies**: Deferred preconditioner allocations, zero-copy segmented bucket writes, BSC single-chunk fast path, and stricter `SharedChunkPool` RAM/slot gating.
- **Single-pass disk reads & slow-disk / low-RAM tuning**: Adaptive multi-part splitting, NTFS file preallocation, directory-sorted parallel extraction, and live 5-field `[PROGRESS]` output.

### v2.0.1
- Strict `--threads` cap & `SharedChunkPool`, live RAM-budget clamping, 64-bit bucket lengths, automatic multi-part streaming for large directories.

### v2.0.0
- Standalone PRISM Studio bundle, `stdin`/`stdout` streaming mode, archive append/update (`prism u`), and `preflate` DEFLATE reconstruction.

### v1.0.2
- Hardware SHA-NI acceleration, zero-alloc `PDIR` SHA-256 verify, OpenMP thread-limit control, LPT chunk scheduling, parallel decode pipelines, and upgraded Ultra 96 KB LZMA probe.

### v1.0.1
- Adaptive per-chunk codec/context selector, 512 MB 4-way associative LRM, universal binary branch filter (ELF64 + Mach-O + PE `BCJ2`), and multi-bucket parallel pipeline.

</details>

---

## Third-Party Libraries & License

PRISM is licensed under the **Apache License 2.0** (see [`LICENSE`](LICENSE)).

- [libbsc](https://github.com/IlyaGrebnov/libbsc) — Apache License 2.0
- [LZMA SDK](https://github.com/ip7z/7zip) — Public Domain
- [preflate](https://github.com/deus-libri/preflate) — Apache License 2.0
- [zlib](https://github.com/madler/zlib) — zlib License
