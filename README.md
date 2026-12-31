# PRISM

[![Release](https://img.shields.io/badge/release-v3.0.0-3fb950?style=flat-square)](https://github.com/danihristov06/prism/releases/tag/v3.0.0)
[![License](https://img.shields.io/badge/license-Apache--2.0-58a6ff?style=flat-square)](LICENSE)
[![C++17](https://img.shields.io/badge/C%2B%2B-17-blue?style=flat-square)](#building-from-source)
[![Rust](https://img.shields.io/badge/Studio-Rust%20%2B%20WebView2-orange?style=flat-square)](#prism-studio--python-api)
[![Platform](https://img.shields.io/badge/platform-Windows%20x64-lightgrey?style=flat-square)](#prebuilt-release)

PRISM is a multi-threaded C++17 solid file and directory archiver with multi-vendor OpenCL GPU acceleration and a native Rust/WebView2 desktop app (**PRISM Studio**). It achieves smaller archives than `lzma2` (7-Zip `-mx=9`) while encoding and decoding significantly faster, backed by Format v2 per-bucket integrity checksums and FIPS 180-4 hardware SHA-NI verification.

> **Format v2 Compatibility (`v2.2.1+` / `v3.0.0`):** PRISM `v3.0.0` stays **100% Format v2 compatible** with `v2.2.1` and `v2.3.0` archives (including bidirectional read/write with `PREFLATE_FILTERED` `extVer=1`). Legacy Format v1 archives are cleanly rejected — extract any older v1 `.prism` archives with `v2.2.0` before re-archiving.

---

## How It Works

- **PRISM `v3.0.0` Speed & Compression Engine**:
  - **Parallel multi-block `preflate` + `PREFLATE_FILTERED` (`Z_FILTERED`, `extVer=1`)**: Unlocks lossless reconstruction on filtered PNG/deflate streams while staying `v2.3.0`-compatible, paired with 65k-bucket `hash6`, fused `hash3+hash6` inserts, packed LUT reencoder (`_lenPack`/`_distPack256`), zero-copy slice decode, lazy `PreflateSeqChain`, and out-of-line `ArithmeticDecoder::_normalize()`.
  - **SIMD-accelerated `zlib-1.4`**: SSSE3 `adler32_z`, SSE4.1/PCLMULQDQ `crc32_z`, and 64-bit `uint64_t hold` `inflate_fast` with wide 8B & `dist==1` copies.
  - **OpenCL `k_lrm_tile_hits` & Solo L9 Parallelism**: GPU/OpenMP LRM tile-hit offload, solo L9 multi-block parallelism (`>= 72 MiB`), and raised iGPU crossover floor (`16 MiB` / `64 MiB`).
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

> File sizes in the `v3.0.0` tables use decimal **MB** (`bytes / 1,000,000`). Historical `lzma2` charts below use binary **MiB** (`bytes / 1,048,576`).

### 1. `v3.0.0` Real-World 11-Corpus Suite vs `7-Zip LZMA2` & `v2.3.0` (`--threads 10`, `--device auto`)

| Archiver / Version | Compressed Size | vs `7-Zip LZMA2` | Encode Time | Decode + Verify |
| :--- | :---: | :---: | :---: | :---: |
| **7-Zip `lzma2` (`-mx=9`)** | `1,004.60 MB` | Baseline | `476.53s` | `35.51s` |
| **PRISM `v2.3.0`** | `930.26 MB` | `-7.40%` (`-74.3 MB`) | `479.03s` | `61.65s` |
| **PRISM `v3.0.0`** | **`926.68 MB`** | **`-7.76%` (`-77.9 MB`, `-3.59 MB` vs `v2.3.0`)** | **`~327.1s` (`-31.4%` vs 7-Zip, `-31.7%` vs `v2.3.0`)** | **`~42.0s` (`-31.9%` vs `v2.3.0`)** |

*Per-corpus `v3.0.0` (`--device auto`) compressed sizes (from `ab_v3_iter15.json`):*
- `codePack` (`L5`): `1.53 MB` · `Spendy` (`L5`): `63.85 MB` · `Awaria` (`L9`): `128.97 MB` · `SteamWorldHeist` (`L9`): `163.73 MB` · `GeometryDash` (`L9`): `218.99 MB`
- `UploadLabs` (`L9`): `80.66 MB` · `Terraformental` (`L9`): `149.62 MB` · `PeerMesh` (`L9`): `11.54 MB` · `elektro` (`L9`): `16.27 MB` · `xflr5_zip` (`L9`): `19.06 MB` · `randomStiff` (`L9`): `72.47 MB`
- **`yt-autostudio.prism` decode:** `v2.2.1` `27.37s` &rarr; `v3.0.0` **`15.95s`–`20.59s`** (`core 15,078.5 ms`)

#### `v3.0.0` Paired 13-Spec A/B vs `v3.0.0-iter9` (warm host clock)

| Suite | Size Delta | Encode Time | Decode Time |
| :--- | :---: | :---: | :---: |
| Core 7-spec | `704.77 MB` (`-0.001%`) | `287.60s` &rarr; `282.41s` (**`-1.8%`**) | `50.27s` &rarr; `45.62s` (**`-9.2%`**) |
| Expanded 6-spec | `349.61 MB` (`-0.001%`) | `158.83s` &rarr; `151.59s` (**`-4.6%`**) | `11.11s` &rarr; `11.17s` (`+0.6%`) |
| **Combined 13-spec** | **`1,054.38 MB` (`-0.001%`)** | **`446.43s` &rarr; `434.00s` (`-2.8%`)** | **`61.37s` &rarr; `56.79s` (`-7.5%`)** |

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

- **Standalone Windows x64**: Download `prism-studio-v3.0.0-windows-x64.zip` from Releases and run `prism-studio.exe` (includes `prism.exe` and `WebView2Loader.dll`; no Python required).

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
python -B tools/release.py --version 3.0.0 --skip-build --skip-tests --message "v3.0.0: Parallel preflate, Z_FILTERED, SIMD zlib-1.4 & OpenCL LRM offload"
```

---

## Prebuilt Release

Windows x64 builds (`prism-studio-v3.0.0-windows-x64.zip`, `prism-cli-v3.0.0-windows-x64.zip`, `prism.exe`, and `SHA256SUMS.txt`) are published on the [GitHub Releases](https://github.com/danihristov06/prism/releases) page.

---

## Changelog

### v3.0.0 (Parallel `preflate`, `Z_FILTERED`, SIMD `zlib-1.4` & OpenCL LRM Offload)

- **Native `PREFLATE_FILTERED` (`Z_FILTERED`, `extVer=1`, `v2.3.0`-compatible)**: Unlocks filtered DEFLATE stream reconstruction (PNG-heavy games/assets) with `< 4.5x` low-expansion gating (`> 2 MiB`), 16-bit `hash6` (`65,536` buckets, `>> 48`), `chainDepth16`, `_skipPrev`, fused `hash3+hash6` insert, and AVX2 32B `PreflateSeqChain::_build`.
- **Faster `preflate` Encode & Decode Pipeline**: Parallel `PreflateBlockReencoder` inside worker threads (`decodeAndRepredict(false)` on sync single-metaBlock path), zero-copy `preflate_reencode_mem()` / `endDecodingSlice()`, pointer+size slice constructors, lazy `PreflateSeqChain`, `decodeBlockPerfectZlib()` fused literal fast path, packed `_lenPack`/`_distPack256`/`_distTab` LUTs + single `ensureBits(48)`, and out-of-line `ArithmeticDecoder::_normalize()` with single-branch `fastFillCheck`.
- **SIMD-Accelerated `zlib-1.4` (`build/libz.a`)**: SSSE3 `adler32_z`, SSE4.1/PCLMULQDQ `crc32_z`, and 64-bit `uint64_t hold` `inflate_fast` (`bits < 15` `REFILL32()`, wide 8B & `dist==1` copy) — all bit-exact unit tested.
- **OpenCL `k_lrm_tile_hits` & Solo L9 Parallelism**: OpenCL 1.2 GPU / OpenMP CPU LRM tile-hit offload, solo L9 multi-block parallelism (`>= 72 MiB`, `min_blk = 36 MiB`), lazy uninitialized `tile_hits`, and raised iGPU crossover floor (`16 MiB` / `64 MiB`).
- **Performance (11 Real-World Corpora, `--device auto`)**: **`926.68 MB`** (`-7.76%` / `-77.9 MB` vs 7-Zip LZMA2, `-3.59 MB` vs `v2.3.0`), **`~327.1s` clock-norm enc** (`-31.4%` vs 7-Zip, `-31.7%` vs `v2.3.0`), **`~42.0s` clock-norm dec** (`-31.9%` vs `v2.3.0`), and `yt-autostudio.prism` decode **`27.37s -> 15.95s–20.59s`**.
- **Build & Compatibility**: 100% bidirectional Format v2 compatibility with `v2.2.1`/`v2.3.0`, `0 __cxa_thread_atexit`, `0` aligned AVX2 `ymm` `rsp` spills, 50/50 `Spendy_L5_auto` stress pass, 34/34 native + 34/34 discrete `full_tests.py`, 111/111 UI E2E, and 94/94 Rust tests.

### v2.3.0

- Parallel multi-block `preflate` reconstruction, **1.7x** faster `yt-autostudio.prism` decode, ZIP central-directory recovery, and `liblzma` prefetch/hoist optimizations.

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
