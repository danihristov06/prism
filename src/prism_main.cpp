#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <filesystem>
#include <chrono>
#include <ctime>
#include <sstream>
#include <iomanip>
#include <cstring>
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <unordered_set>
#include <atomic>
#include <memory>
#include <mutex>
#include <queue>
#include <condition_variable>
#include <thread>
#include <future>
#include <exception>
#include <omp.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <shellapi.h>
#include <io.h>
#include <fcntl.h>
#else
#include <unistd.h>
#endif

#include "prism_buf.hpp"
#include "prism_gpu.hpp"
#include "prism_precond.hpp"
#include "prism_codecs.hpp"
#include "prism_precond_formats.hpp"
#include "prism_repack.hpp"

namespace fs = std::filesystem;

namespace prism {

using codecs::g_fast_mode;

enum class OverwriteMode { AskInteractive, ForceYes, NoClobber };
inline OverwriteMode g_overwrite_mode = OverwriteMode::AskInteractive;
inline bool g_embed_meta = false;
inline bool g_verify_sha256 = false;

inline bool is_stdin_tty() {
#ifdef _WIN32
    return _isatty(_fileno(stdin)) != 0;
#else
    return isatty(fileno(stdin)) != 0;
#endif
}

inline fs::path win_long_path(const fs::path& p, bool force_prefix = false) {
#ifdef _WIN32
    if (p.empty()) return p;
    std::wstring ws = p.wstring();
    if (ws.size() >= 4 && ws[0] == L'\\' && ws[1] == L'\\' && ws[2] == L'?' && ws[3] == L'\\') {
        for (wchar_t& ch : ws) {
            if (ch == L'/') ch = L'\\';
        }
        while (ws.size() > 7 && ws.back() == L'\\') {
            ws.pop_back();
        }
        return fs::path(ws);
    }
    std::error_code ec;
    fs::path abs_p = fs::absolute(p, ec);
    if (ec) abs_p = p;
    abs_p = abs_p.lexically_normal();
    ws = abs_p.wstring();
    for (wchar_t& ch : ws) {
        if (ch == L'/') ch = L'\\';
    }
    while (ws.size() > 3 && ws.back() == L'\\') {
        ws.pop_back();
    }
    if (ws.size() >= 4 && ws[0] == L'\\' && ws[1] == L'\\' && ws[2] == L'?' && ws[3] == L'\\') {
        return fs::path(ws);
    }
    if (force_prefix || ws.size() >= 240) {
        if (ws.size() >= 2 && ws[0] == L'\\' && ws[1] == L'\\') {
            return fs::path(L"\\\\?\\UNC\\" + ws.substr(2));
        }
        if (ws.size() >= 2 && ws[1] == L':') {
            return fs::path(L"\\\\?\\" + ws);
        }
    }
    return fs::path(ws);
#else
    (void)force_prefix;
    return p;
#endif
}

inline FILE* prism_fopen(const fs::path& p, const char* mode) {
#ifdef _WIN32
    fs::path lp = win_long_path(p);
    std::wstring wmode;
    for (const char* m = mode; m && *m; ++m) {
        wmode.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*m)));
    }
    return _wfopen(lp.wstring().c_str(), wmode.c_str());
#else
    return std::fopen(p.string().c_str(), mode);
#endif
}

inline std::string path_to_utf8(const fs::path& p) {
#ifdef _WIN32
    std::wstring ws = p.wstring();
    if (ws.empty()) return {};
    int need = WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), nullptr, 0, nullptr, nullptr);
    if (need <= 0) return {};
    std::string out(static_cast<size_t>(need), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.c_str(), static_cast<int>(ws.size()), out.data(), need, nullptr, nullptr);
    return out;
#else
    return p.string();
#endif
}

inline std::string sanitize_rel_path(std::string_view rel) {
    if (rel.find('\0') != std::string_view::npos) {
        throw std::runtime_error("Invalid path in archive: contains NUL byte");
    }
    std::string out;
    out.reserve(rel.size());
    size_t i = 0;
    while (i < rel.size()) {
        while (i < rel.size() && (rel[i] == '/' || rel[i] == '\\')) ++i;
        if (i >= rel.size()) break;
        size_t j = i;
        while (j < rel.size() && rel[j] != '/' && rel[j] != '\\') ++j;
        std::string_view seg = rel.substr(i, j - i);
        i = j;
        if (seg.empty() || seg == ".") continue;
        if (seg == "..") {
            throw std::runtime_error("Unsafe path traversal in archive: " + std::string(rel));
        }
        if (seg.find(':') != std::string_view::npos) {
            throw std::runtime_error("Unsafe drive/stream prefix in archive: " + std::string(rel));
        }
        if (!out.empty()) out.push_back('/');
        out.append(seg.data(), seg.size());
    }
    if (out.empty()) {
        throw std::runtime_error("Invalid empty path in archive");
    }
    return out;
}

inline bool prism_exists(const fs::path& p) {
#ifdef _WIN32
    DWORD attr = GetFileAttributesW(win_long_path(p).wstring().c_str());
    return attr != INVALID_FILE_ATTRIBUTES;
#else
    std::error_code ec;
    return fs::exists(p, ec);
#endif
}

inline bool prism_is_directory(const fs::path& p) {
#ifdef _WIN32
    DWORD attr = GetFileAttributesW(win_long_path(p).wstring().c_str());
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    std::error_code ec;
    return fs::is_directory(p, ec);
#endif
}

inline uint64_t prism_file_size(const fs::path& p) {
#ifdef _WIN32
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(win_long_path(p).wstring().c_str(), GetFileExInfoStandard, &fad)) {
        throw std::runtime_error("Failed to stat file size: " + path_to_utf8(p));
    }
    return (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | static_cast<uint64_t>(fad.nFileSizeLow);
#else
    return static_cast<uint64_t>(fs::file_size(p));
#endif
}

inline void prism_create_directories(const fs::path& p) {
#ifdef _WIN32
    if (p.empty()) return;
    std::wstring ws = win_long_path(p, true).wstring();
    if (ws.empty()) return;
    DWORD attr = GetFileAttributesW(ws.c_str());
    if (attr != INVALID_FILE_ATTRIBUTES) {
        if (attr & FILE_ATTRIBUTE_DIRECTORY) return;
        throw std::runtime_error("Path exists and is not a directory: " + path_to_utf8(p));
    }
    size_t start = 0;
    if (ws.rfind(L"\\\\?\\UNC\\", 0) == 0) {
        size_t s1 = ws.find(L'\\', 8);
        if (s1 != std::wstring::npos) {
            size_t s2 = ws.find(L'\\', s1 + 1);
            start = (s2 != std::wstring::npos) ? (s2 + 1) : ws.size();
        } else {
            start = ws.size();
        }
    } else if (ws.rfind(L"\\\\?\\", 0) == 0 && ws.size() >= 7 && ws[5] == L':' && ws[6] == L'\\') {
        start = 7;
    } else if (ws.size() >= 3 && ws[1] == L':' && ws[2] == L'\\') {
        start = 3;
    }
    for (size_t pos = start; pos <= ws.size(); ++pos) {
        if (pos == ws.size() || ws[pos] == L'\\') {
            if (pos > start) {
                std::wstring sub = ws.substr(0, pos);
                DWORD sub_attr = GetFileAttributesW(sub.c_str());
                if (sub_attr == INVALID_FILE_ATTRIBUTES) {
                    if (!CreateDirectoryW(sub.c_str(), nullptr)) {
                        DWORD err = GetLastError();
                        if (err != ERROR_ALREADY_EXISTS) {
                            throw std::runtime_error("Failed to create directory: " + path_to_utf8(p));
                        }
                    }
                } else if (!(sub_attr & FILE_ATTRIBUTE_DIRECTORY)) {
                    throw std::runtime_error("Path component is not a directory: " + path_to_utf8(p));
                }
            }
        }
    }
#else
    fs::create_directories(p);
#endif
}

inline bool check_overwrite_path(const fs::path& p) {
    return prism_exists(p);
}

inline void ensure_can_overwrite_list(const std::vector<fs::path>& targets) {
    if (g_overwrite_mode == OverwriteMode::ForceYes) return;

    std::vector<fs::path> existing;
    if (targets.size() >= 32) {
        std::vector<uint8_t> hit(targets.size(), 0);
        int stat_t = std::min(codecs::worker_thread_limit(), 8);
        if (stat_t < 1) stat_t = 1;
        #pragma omp parallel for num_threads(stat_t) schedule(dynamic, 16) if(stat_t > 1)
        for (int i = 0; i < static_cast<int>(targets.size()); ++i) {
            if (check_overwrite_path(targets[static_cast<size_t>(i)])) {
                hit[static_cast<size_t>(i)] = 1;
            }
        }
        for (size_t i = 0; i < targets.size(); ++i) {
            if (hit[i]) existing.push_back(targets[i]);
        }
    } else {
        for (const auto& p : targets) {
            if (check_overwrite_path(p)) {
                existing.push_back(p);
            }
        }
    }
    if (existing.empty()) return;

    if (g_overwrite_mode == OverwriteMode::NoClobber) {
        throw std::runtime_error("Refusing to overwrite existing file(s): " + path_to_utf8(existing.front()));
    }

    if (is_stdin_tty()) {
        std::cerr << "[PRISM] Warning: " << existing.size()
                  << " existing file(s) will be overwritten (e.g. " << path_to_utf8(existing.front())
                  << "). Overwrite? [y/N]: " << std::flush;
        std::string resp;
        if (!std::getline(std::cin, resp) || resp.empty() || (resp[0] != 'y' && resp[0] != 'Y')) {
            throw std::runtime_error("Operation cancelled by user (would overwrite existing files).");
        }
    }
}

const char* PRISM_MAGIC = "PRISM";
const uint32_t PRISM_VERSION = 2;
const char* PRISM_VERSION_STR = "3.0.0";
constexpr size_t PRISM_HEADER_LEN = 36;

struct ArchiveHeader {
    char magic[4];
    uint32_t version;
    uint32_t flags;
    uint64_t orig_size;
    uint64_t comp_size;
    uint32_t payload_crc32;
    uint32_t header_crc32;
};

struct BucketEntryV2 {
    uint64_t b_orig = 0;
    uint64_t b_comp = 0;
    uint32_t b_crc32 = 0;
    uint32_t b_flags = 0;
};
static_assert(sizeof(BucketEntryV2) == 24, "BucketEntryV2 must be 24 bytes");
constexpr size_t TARDEMUX_V2_HDR_LEN = 8 + 24 * precond::BUCKET_COUNT;

inline uint32_t fast_crc32_chunked(const uint8_t* data, size_t len, uint32_t init_crc = 0u) {
    uint32_t crc = init_crc;
    constexpr size_t kStep = 1ULL << 30;
    size_t off = 0;
    while (off < len) {
        size_t take = std::min(kStep, len - off);
        crc = static_cast<uint32_t>(::crc32(crc, data + off, static_cast<uInt>(take)));
        off += take;
    }
    return crc;
}

inline uint32_t fast_crc32_parallel(const uint8_t* data, size_t len) {
    if (len == 0 || !data) return 0u;
    if (len < (4ULL << 20) || omp_in_parallel()) {
        return fast_crc32_chunked(data, len, 0u);
    }
    const int n_thr = std::min<int>(8, std::max<int>(1, codecs::global_thread_limit()));
    if (n_thr <= 1) {
        return fast_crc32_chunked(data, len, 0u);
    }
    const int n_parts = std::min<int>(n_thr, static_cast<int>(len / (2ULL << 20)));
    if (n_parts <= 1) {
        return fast_crc32_chunked(data, len, 0u);
    }
    const size_t chunk_sz = (len + static_cast<size_t>(n_parts) - 1) / static_cast<size_t>(n_parts);
    std::vector<uint32_t> part_crc(static_cast<size_t>(n_parts), 0u);
    std::vector<size_t> part_len(static_cast<size_t>(n_parts), 0);
    #pragma omp parallel for num_threads(n_parts) schedule(static)
    for (int i = 0; i < n_parts; ++i) {
        size_t s_off = static_cast<size_t>(i) * chunk_sz;
        if (s_off >= len) continue;
        size_t take = std::min(chunk_sz, len - s_off);
        part_len[static_cast<size_t>(i)] = take;
        part_crc[static_cast<size_t>(i)] = fast_crc32_chunked(data + s_off, take, 0u);
    }
    uint32_t combined = 0u;
    for (int i = 0; i < n_parts; ++i) {
        if (part_len[static_cast<size_t>(i)] == 0) continue;
        if (combined == 0u && i == 0) {
            combined = part_crc[0];
        } else {
            combined = static_cast<uint32_t>(::crc32_combine(
                combined, part_crc[static_cast<size_t>(i)], static_cast<z_off_t>(part_len[static_cast<size_t>(i)])));
        }
    }
    return combined;
}

inline uint32_t fast_crc32_file(FILE* fp, uint64_t start_off, uint64_t length) {
    if (length == 0) return 0u;
    std::fflush(fp);
    if (_fseeki64(fp, static_cast<long long>(start_off), SEEK_SET) != 0) {
        throw std::runtime_error("Failed to seek for CRC32 verification");
    }
    constexpr size_t kBuf = 4ULL << 20;
    std::vector<uint8_t> buf(std::min<uint64_t>(length, kBuf));
    uint64_t rem = length;
    uint32_t crc = 0u;
    while (rem > 0) {
        size_t want = static_cast<size_t>(std::min<uint64_t>(rem, buf.size()));
        if (std::fread(buf.data(), 1, want, fp) != want) {
            throw std::runtime_error("Truncated archive during CRC32 verification");
        }
        crc = static_cast<uint32_t>(::crc32(crc, buf.data(), static_cast<uInt>(want)));
        rem -= want;
    }
    return crc;
}

inline void write_prism_v2_header(uint8_t hdr[PRISM_HEADER_LEN], uint32_t flags, uint64_t orig_size, uint64_t comp_size, uint32_t payload_crc32) {
    std::memcpy(hdr, PRISM_MAGIC, 4);
    uint32_t ver = PRISM_VERSION;
    std::memcpy(hdr + 4, &ver, 4);
    std::memcpy(hdr + 8, &flags, 4);
    std::memcpy(hdr + 12, &orig_size, 8);
    std::memcpy(hdr + 20, &comp_size, 8);
    std::memcpy(hdr + 28, &payload_crc32, 4);
    uint32_t hcrc = static_cast<uint32_t>(::crc32(0u, hdr, 32));
    std::memcpy(hdr + 32, &hcrc, 4);
}

inline void parse_prism_v2_header(const uint8_t hdr[PRISM_HEADER_LEN], uint32_t& flags, uint64_t& orig_size, uint64_t& comp_size, uint32_t& payload_crc32) {
    if (std::memcmp(hdr, PRISM_MAGIC, 4) != 0) {
        throw std::runtime_error("Invalid PRISM archive magic");
    }
    uint32_t ver = 0;
    std::memcpy(&ver, hdr + 4, 4);
    if (ver == 1) {
        throw std::runtime_error("Unsupported legacy PRISM v1 archive (PRISM v3.0+ requires Format v2)");
    }
    if (ver != PRISM_VERSION) {
        throw std::runtime_error("Unsupported PRISM archive version: " + std::to_string(ver));
    }
    uint32_t stored_hcrc = 0;
    std::memcpy(&stored_hcrc, hdr + 32, 4);
    uint32_t calc_hcrc = static_cast<uint32_t>(::crc32(0u, hdr, 32));
    if (stored_hcrc != calc_hcrc) {
        throw std::runtime_error("Corrupted PRISM v2 archive header (CRC32 mismatch)");
    }
    std::memcpy(&flags, hdr + 8, 4);
    std::memcpy(&orig_size, hdr + 12, 8);
    std::memcpy(&comp_size, hdr + 20, 8);
    std::memcpy(&payload_crc32, hdr + 28, 4);
}

inline void append_uleb128(ByteVec& dst, uint64_t v) {
    do {
        uint8_t b = static_cast<uint8_t>(v & 0x7Fu);
        v >>= 7;
        if (v != 0) b |= 0x80u;
        dst.push_back(b);
    } while (v != 0);
}

inline bool read_uleb128(const uint8_t* p, size_t len, size_t& off, uint64_t& out) {
    uint64_t val = 0;
    unsigned shift = 0;
    while (off < len) {
        uint8_t b = p[off++];
        if (shift >= 64 || (shift == 63 && (b & 0x7Fu) > 1u)) return false;
        val |= static_cast<uint64_t>(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) {
            out = val;
            return true;
        }
        shift += 7;
    }
    return false;
}

struct Pdr2Entry {
    std::string path;
    uint64_t fsize = 0;
    uint64_t stored_size = 0;
    uint8_t b_id = 0;
    bool is_psfp = false;
    size_t bucket_off = 0;
};

inline ByteVec encode_pdr2(const std::vector<Pdr2Entry>& entries) {
    ByteVec out;
    size_t est = 8 + entries.size() * 12;
    for (const auto& e : entries) est += e.path.size();
    out.reserve(est);
    out.push_back('P'); out.push_back('D'); out.push_back('R'); out.push_back('2');
    uint32_t fc = static_cast<uint32_t>(entries.size());
    out.insert(out.end(), reinterpret_cast<const uint8_t*>(&fc), reinterpret_cast<const uint8_t*>(&fc) + 4);

    // Column 1: front-coded paths
    std::string prev;
    for (const auto& e : entries) {
        size_t max_p = std::min(prev.size(), e.path.size());
        size_t p_len = 0;
        while (p_len < max_p && prev[p_len] == e.path[p_len]) ++p_len;
        size_t s_len = e.path.size() - p_len;
        append_uleb128(out, p_len);
        append_uleb128(out, s_len);
        if (s_len > 0) {
            out.insert(out.end(), reinterpret_cast<const uint8_t*>(e.path.data() + p_len),
                       reinterpret_cast<const uint8_t*>(e.path.data() + e.path.size()));
        }
        prev = e.path;
    }
    // Column 2: raw bucket_id + PSFP flag (0x80)
    for (const auto& e : entries) {
        out.push_back(static_cast<uint8_t>((e.b_id & 0x7Fu) | (e.is_psfp ? 0x80u : 0u)));
    }
    // Column 3: original file sizes
    for (const auto& e : entries) {
        append_uleb128(out, e.fsize);
    }
    // Column 4: stored_size for PSFP entries only
    for (const auto& e : entries) {
        if (e.is_psfp) {
            append_uleb128(out, e.stored_size);
        }
    }
    return out;
}

inline bool decode_pdr2(const uint8_t* meta, size_t meta_len, std::vector<Pdr2Entry>& out) {
    out.clear();
    if (meta_len < 8 || std::memcmp(meta, "PDR2", 4) != 0) return false;
    uint32_t fc = 0;
    std::memcpy(&fc, meta + 4, 4);
    size_t off = 8;
    // Sanity bound: each entry needs >= 4 bytes (prefix_len + suffix_len + b_id + fsize)
    if (static_cast<uint64_t>(fc) * 4ULL > static_cast<uint64_t>(meta_len - off)) return false;
    out.resize(fc);

    // Column 1: front-coded paths
    std::string prev;
    for (uint32_t i = 0; i < fc; ++i) {
        uint64_t p_len = 0, s_len = 0;
        if (!read_uleb128(meta, meta_len, off, p_len) || !read_uleb128(meta, meta_len, off, s_len)) return false;
        if (p_len > prev.size() || s_len > static_cast<uint64_t>(meta_len - off)) return false;
        if (p_len + s_len > 65535ULL) return false;
        std::string path;
        path.reserve(static_cast<size_t>(p_len + s_len));
        if (p_len > 0) path.append(prev.data(), static_cast<size_t>(p_len));
        if (s_len > 0) path.append(reinterpret_cast<const char*>(meta + off), static_cast<size_t>(s_len));
        off += static_cast<size_t>(s_len);
        prev = path;
        out[i].path = std::move(path);
    }
    // Column 2: bucket_id + PSFP flag
    if (static_cast<size_t>(fc) > meta_len - off) return false;
    for (uint32_t i = 0; i < fc; ++i) {
        uint8_t raw_b = meta[off++];
        uint8_t b_id = raw_b & 0x7Fu;
        if (b_id >= precond::BUCKET_COUNT) return false;
        out[i].b_id = b_id;
        out[i].is_psfp = (raw_b & 0x80u) != 0;
    }
    // Column 3: original file sizes
    for (uint32_t i = 0; i < fc; ++i) {
        if (!read_uleb128(meta, meta_len, off, out[i].fsize)) return false;
    }
    // Column 4: stored_size for PSFP entries only
    size_t bucket_cursors[precond::BUCKET_COUNT] = {0};
    for (uint32_t i = 0; i < fc; ++i) {
        auto& e = out[i];
        if (e.is_psfp) {
            if (!read_uleb128(meta, meta_len, off, e.stored_size)) return false;
            if (e.stored_size < 2) return false;
        } else {
            e.stored_size = e.fsize;
        }
        e.bucket_off = bucket_cursors[e.b_id];
        if (e.stored_size > static_cast<uint64_t>(std::numeric_limits<size_t>::max() - bucket_cursors[e.b_id])) {
            return false;
        }
        bucket_cursors[e.b_id] += static_cast<size_t>(e.stored_size);
    }
    return off == meta_len;
}

inline bool read_tardemux_v2_header(const uint8_t* data, size_t len, uint32_t& meta_sz, uint32_t& meta_crc, BucketEntryV2 bdesc[precond::BUCKET_COUNT]) {
    if (len < TARDEMUX_V2_HDR_LEN) return false;
    std::memcpy(&meta_sz, data, 4);
    std::memcpy(&meta_crc, data + 4, 4);
    std::memcpy(bdesc, data + 8, 24 * precond::BUCKET_COUNT);
    uint64_t off = TARDEMUX_V2_HDR_LEN;
    if (meta_sz > static_cast<uint64_t>(len) - off) return false;
    off += meta_sz;
    for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
        if (bdesc[b].b_comp > static_cast<uint64_t>(len) - off) return false;
        off += bdesc[b].b_comp;
    }
    return true;
}

struct RawBuf {
    std::unique_ptr<uint8_t[]> ptr;
    size_t size = 0;
    uint8_t* data() { return ptr.get(); }
    const uint8_t* data() const { return ptr.get(); }
};

inline RawBuf read_file_raw(const fs::path& path) {
#ifdef _WIN32
    std::wstring ws = win_long_path(path, true).wstring();
    HANDLE h = CreateFileW(ws.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("Failed to open file for reading: " + path_to_utf8(path));
    }
    LARGE_INTEGER li{};
    if (!GetFileSizeEx(h, &li) || li.QuadPart < 0) {
        CloseHandle(h);
        throw std::runtime_error("Failed to stat file: " + path_to_utf8(path));
    }
    RawBuf buf;
    buf.size = static_cast<size_t>(li.QuadPart);
    if (buf.size > 0) {
        buf.ptr.reset(new uint8_t[buf.size]);
        size_t got_total = 0;
        while (got_total < buf.size) {
            DWORD chunk = static_cast<DWORD>(std::min<size_t>(buf.size - got_total, 64ULL * 1024 * 1024));
            DWORD got = 0;
            if (!ReadFile(h, buf.ptr.get() + got_total, chunk, &got, nullptr) || got == 0) {
                CloseHandle(h);
                throw std::runtime_error("Failed to read file: " + path_to_utf8(path));
            }
            got_total += static_cast<size_t>(got);
        }
    }
    CloseHandle(h);
    return buf;
#else
    std::string pstr = path_to_utf8(path);
    FILE* fp = prism_fopen(path, "rb");
    if (!fp) throw std::runtime_error("Failed to open file for reading: " + pstr);
    fseeko(fp, 0, SEEK_END);
    long long sz = static_cast<long long>(ftello(fp));
    fseeko(fp, 0, SEEK_SET);
    if (sz < 0) { std::fclose(fp); throw std::runtime_error("Failed to stat file: " + pstr); }
    RawBuf buf;
    buf.size = (size_t)sz;
    if (sz > 0) {
        buf.ptr.reset(new uint8_t[buf.size]);
        if (std::fread(buf.ptr.get(), 1, buf.size, fp) != buf.size) {
            std::fclose(fp);
            throw std::runtime_error("Failed to read file: " + pstr);
        }
    }
    std::fclose(fp);
    return buf;
#endif
}

inline ByteVec read_file_bytes(const fs::path& path) {
    std::string pstr = path_to_utf8(path);
    FILE* fp = prism_fopen(path, "rb");
    if (!fp) throw std::runtime_error("Failed to open file for reading: " + pstr);
#ifdef _WIN32
    _fseeki64(fp, 0, SEEK_END);
    long long sz = _ftelli64(fp);
    _fseeki64(fp, 0, SEEK_SET);
#else
    fseeko(fp, 0, SEEK_END);
    long long sz = static_cast<long long>(ftello(fp));
    fseeko(fp, 0, SEEK_SET);
#endif
    if (sz < 0) { std::fclose(fp); throw std::runtime_error("Failed to stat file: " + pstr); }
    ByteVec buffer((size_t)sz);
    if (sz > 0 && std::fread(buffer.data(), 1, (size_t)sz, fp) != (size_t)sz) {
        std::fclose(fp);
        throw std::runtime_error("Failed to read file: " + pstr);
    }
    std::fclose(fp);
    return buffer;
}

#ifdef _WIN32
inline void win_write_file_direct(const fs::path& path, const uint8_t* data, size_t size) {
    std::wstring ws = win_long_path(path, true).wstring();
    HANDLE h = CreateFileW(
        ws.c_str(),
        GENERIC_WRITE,
        FILE_SHARE_READ,
        nullptr,
        CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN,
        nullptr
    );
    if (h == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("Failed to open file for writing: " + path_to_utf8(path));
    }
    struct HandleGuard {
        HANDLE h;
        explicit HandleGuard(HANDLE handle) : h(handle) {}
        ~HandleGuard() {
            if (h != INVALID_HANDLE_VALUE) {
                CloseHandle(h);
            }
        }
    } guard(h);

    constexpr size_t MAX_CHUNK = 64ULL * 1024 * 1024;
    if (size >= 1ULL * 1024 * 1024) {
        FILE_ALLOCATION_INFO fai{};
        fai.AllocationSize.QuadPart = static_cast<LONGLONG>(size);
        SetFileInformationByHandle(h, FileAllocationInfo, &fai, sizeof(fai));
    }
    size_t offset = 0;
    while (offset < size) {
        size_t remain = size - offset;
        DWORD to_write = static_cast<DWORD>(std::min(remain, MAX_CHUNK));
        DWORD written = 0;
        if (!WriteFile(h, data + offset, to_write, &written, nullptr) || written == 0) {
            throw std::runtime_error("Failed to write file: " + path_to_utf8(path));
        }
        offset += static_cast<size_t>(written);
    }

    guard.h = INVALID_HANDLE_VALUE;
    if (!CloseHandle(h)) {
        throw std::runtime_error("Failed to close file after writing: " + path_to_utf8(path));
    }
}
#endif

inline void write_file_bytes(const fs::path& path, const uint8_t* data, size_t size) {
    if (path.has_parent_path()) {
        fs::path parent = path.parent_path();
        if (!parent.empty() && !prism_exists(parent)) {
            prism_create_directories(parent);
        }
    }
#ifdef _WIN32
    win_write_file_direct(path, data, size);
#else
    std::string pstr = path_to_utf8(path);
    FILE* fp = prism_fopen(path, "wb");
    if (!fp) throw std::runtime_error("Failed to open file for writing: " + pstr);
    if (size > 0 && std::fwrite(data, 1, size, fp) != size) {
        std::fclose(fp);
        throw std::runtime_error("Failed to write file: " + pstr);
    }
    std::fclose(fp);
#endif
}

#ifdef _WIN32
inline std::string win_wide_to_utf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    int needed = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (needed <= 1) return {};
    std::string out(static_cast<size_t>(needed - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), needed, nullptr, nullptr);
    return out;
}
#endif

inline std::string lower_ext_of(const std::string& rel) {
    size_t slash = rel.find_last_of("/\\");
    size_t dot = rel.find_last_of('.');
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return "";
    std::string ext = rel.substr(dot);
    for (char& c : ext) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return ext;
}

inline int ext_cluster_rank(const std::string& ext) {
    if (ext == ".c" || ext == ".cc" || ext == ".cpp" || ext == ".cxx" || ext == ".h" || ext == ".hpp" || ext == ".hh") return 1;
    if (ext == ".js" || ext == ".ts" || ext == ".jsx" || ext == ".tsx" || ext == ".css" || ext == ".scss" || ext == ".html" || ext == ".htm" || ext == ".xml" || ext == ".svg" || ext == ".plist" || ext == ".fnt") return 2;
    if (ext == ".py" || ext == ".rs" || ext == ".go" || ext == ".java" || ext == ".cs" || ext == ".sh" || ext == ".ps1" || ext == ".bat") return 3;
    if (ext == ".json" || ext == ".map" || ext == ".csv" || ext == ".tsv" || ext == ".yaml" || ext == ".yml" || ext == ".toml" || ext == ".ini" || ext == ".log") return 4;
    if (ext == ".txt" || ext == ".md" || ext == ".rst") return 5;
    if (ext == ".ttf" || ext == ".ttc" || ext == ".otf" || ext == ".woff" || ext == ".woff2") return 6;
    if (ext == ".png" || ext == ".bmp" || ext == ".tga" || ext == ".dds" || ext == ".raw") return 7;
    if (ext == ".wav" || ext == ".aiff" || ext == ".pcm") return 8;
    if (ext == ".dll" || ext == ".exe" || ext == ".sys" || ext == ".so" || ext == ".dylib" || ext == ".lib" || ext == ".obj") return 9;
    if (ext == ".zip" || ext == ".gz" || ext == ".jar" || ext == ".aab" || ext == ".docx" || ext == ".xlsx" || ext == ".pdf") return 10;
    if (ext == ".pdb" || ext == ".wasm" || ext == ".dex") return 11;
    if (ext == ".sqlite" || ext == ".db") return 12;
    if (ext == ".assets" || ext == ".resource" || ext == ".ress" || ext == ".bank") return 13;
    return 20;
}

inline ByteVec pack_directory(const fs::path& root_dir) {
    struct FileKey {
#ifdef _WIN32
        std::wstring win_path;
#else
        fs::path path;
#endif
        std::string rel_str;
        std::string lower_ext;
        int ext_rank;
        uint64_t fsize;
        size_t hdr_off;
        size_t data_off;
    };
    std::vector<FileKey> files;
#ifdef _WIN32
    std::wstring root_w = win_long_path(root_dir, true).wstring();
    struct DirFrame {
        std::wstring dir_w;
        std::string rel_prefix;
    };
    std::vector<DirFrame> stack;
    stack.push_back(DirFrame{root_w, ""});
    while (!stack.empty()) {
        DirFrame cur = std::move(stack.back());
        stack.pop_back();
        std::wstring pattern = cur.dir_w;
        if (!pattern.empty() && pattern.back() != L'\\') {
            pattern.push_back(L'\\');
        }
        pattern.push_back(L'*');
        WIN32_FIND_DATAW fd;
        HANDLE hFind = FindFirstFileExW(
            pattern.c_str(),
            FindExInfoBasic,
            &fd,
            FindExSearchNameMatch,
            nullptr,
            FIND_FIRST_EX_LARGE_FETCH
        );
        if (hFind == INVALID_HANDLE_VALUE) {
            DWORD err = GetLastError();
            if (err == ERROR_FILE_NOT_FOUND || err == ERROR_NO_MORE_FILES) continue;
            throw std::runtime_error("Failed to iterate directory: " + path_to_utf8(root_dir));
        }
        do {
            const wchar_t* name = fd.cFileName;
            if ((name[0] == L'.' && name[1] == L'\0') ||
                (name[0] == L'.' && name[1] == L'.' && name[2] == L'\0')) {
                continue;
            }
            std::wstring full_w = cur.dir_w;
            if (!full_w.empty() && full_w.back() != L'\\') {
                full_w.push_back(L'\\');
            }
            full_w.append(name);
            std::string name_utf8 = win_wide_to_utf8(name);
            std::string rel = cur.rel_prefix.empty() ? std::move(name_utf8) : (cur.rel_prefix + "/" + name_utf8);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
                    stack.push_back(DirFrame{std::move(full_w), std::move(rel)});
                }
            } else {
                uint64_t fsize = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) |
                                 static_cast<uint64_t>(fd.nFileSizeLow);
                std::string lext = lower_ext_of(rel);
                int erank = ext_cluster_rank(lext);
                files.push_back(FileKey{std::move(full_w), std::move(rel), std::move(lext), erank, fsize, 0, 0});
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
#else
    for (auto& p : fs::recursive_directory_iterator(root_dir)) {
        if (p.is_regular_file()) {
            fs::path fpath = p.path();
            std::string rel_str = fs::relative(fpath, root_dir).generic_string();
            uint64_t fsize = prism_file_size(fpath);
            std::string lext = lower_ext_of(rel_str);
            int erank = ext_cluster_rank(lext);
            files.push_back(FileKey{std::move(fpath), std::move(rel_str), std::move(lext), erank, fsize, 0, 0});
        }
    }
#endif
    std::sort(files.begin(), files.end(), [](const FileKey& a, const FileKey& b) {
        if (a.ext_rank != b.ext_rank) return a.ext_rank < b.ext_rank;
        if (a.lower_ext != b.lower_ext) return a.lower_ext < b.lower_ext;
        return a.rel_str < b.rel_str;
    });

    size_t total_size = 8;
    uint64_t total_data_bytes = 0;
    for (auto& fk : files) {
        if (fk.rel_str.size() > 65535) throw std::runtime_error("File path too long");
        total_data_bytes += fk.fsize;
        fk.hdr_off = total_size;
        fk.data_off = fk.hdr_off + 2 + fk.rel_str.size() + 8;
        total_size = fk.data_off + (size_t)fk.fsize;
    }

    ByteVec packed(total_size);
    uint8_t* base = packed.data();
    std::memcpy(base, "PDIR", 4);
    uint32_t file_count = (uint32_t)files.size();
    std::memcpy(base + 4, &file_count, 4);

    for (const auto& entry : files) {
        uint8_t* dst = base + entry.hdr_off;
        uint16_t path_len = (uint16_t)entry.rel_str.size();
        std::memcpy(dst, &path_len, 2);
        dst += 2;
        if (path_len > 0) {
            std::memcpy(dst, entry.rel_str.data(), path_len);
            dst += path_len;
        }
        std::memcpy(dst, &entry.fsize, 8);
    }

    std::atomic<bool> has_err{false};
    std::string err_msg;
    bool emit_pack_progress = codecs::g_emit_progress.load(std::memory_order_relaxed)
                              && files.size() >= 8
                              && total_data_bytes >= 1024ULL * 1024ULL;
    std::atomic<uint64_t> bytes_read{0};
    std::atomic<int> last_pack_pct{5};

    #pragma omp parallel for schedule(dynamic, 1) if(omp_get_max_threads() > 1 && files.size() > 1)
    for (int i = 0; i < (int)files.size(); ++i) {
        if (has_err.load(std::memory_order_relaxed)) continue;
        const auto& entry = files[i];
        if (entry.fsize == 0) continue;
#ifdef _WIN32
        HANDLE h = CreateFileW(entry.win_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            #pragma omp critical
            {
                if (!has_err.exchange(true)) {
                    err_msg = "Failed to open file for reading: " + entry.rel_str;
                }
            }
            continue;
        }
        uint8_t* dst_ptr = base + entry.data_off;
        size_t want = (size_t)entry.fsize;
        size_t got_total = 0;
        bool read_ok = true;
        while (got_total < want) {
            DWORD chunk = static_cast<DWORD>(std::min<size_t>(want - got_total, 64ULL * 1024 * 1024));
            DWORD got = 0;
            if (!ReadFile(h, dst_ptr + got_total, chunk, &got, nullptr) || got == 0) {
                read_ok = false;
                break;
            }
            got_total += static_cast<size_t>(got);
        }
        CloseHandle(h);
        if (!read_ok) {
            #pragma omp critical
            {
                if (!has_err.exchange(true)) {
                    err_msg = "Failed to read file: " + entry.rel_str;
                }
            }
            continue;
        }
#else
        std::string pstr = path_to_utf8(entry.path);
        FILE* fp = prism_fopen(entry.path, "rb");
        if (!fp) {
            #pragma omp critical
            {
                if (!has_err.exchange(true)) {
                    err_msg = "Failed to open file for reading: " + pstr;
                }
            }
            continue;
        }
        size_t want = (size_t)entry.fsize;
        if (std::fread(base + entry.data_off, 1, want, fp) != want) {
            std::fclose(fp);
            #pragma omp critical
            {
                if (!has_err.exchange(true)) {
                    err_msg = "Failed to read file: " + pstr;
                }
            }
            continue;
        }
        std::fclose(fp);
#endif
        if (emit_pack_progress) {
            uint64_t cur_read = bytes_read.fetch_add(entry.fsize, std::memory_order_relaxed) + entry.fsize;
            int pack_pct = 5 + (int)((cur_read * 10ULL) / total_data_bytes);
            if (pack_pct > 15) pack_pct = 15;
            if (pack_pct > last_pack_pct.load(std::memory_order_relaxed)) {
                #pragma omp critical(prism_progress)
                {
                    int cur_last = last_pack_pct.load(std::memory_order_relaxed);
                    if (pack_pct > cur_last) {
                        last_pack_pct.store(pack_pct, std::memory_order_relaxed);
                        std::cout << "[PROGRESS] " << pack_pct << " Packing\n" << std::flush;
                    }
                }
            }
        }
    }

    if (has_err.load()) {
        throw std::runtime_error(err_msg);
    }

    return packed;
}

struct WriteEntry {
    fs::path target_path;
    const uint8_t* data;
    size_t size;
};

inline void create_unique_parent_dirs_parallel(const fs::path& out_dir, const std::vector<fs::path>& unique_dirs, int max_threads) {
    prism_create_directories(out_dir);
    if (unique_dirs.empty()) return;
    if (unique_dirs.size() < 4 || max_threads <= 1) {
        for (const auto& dir : unique_dirs) {
            prism_create_directories(dir);
        }
        return;
    }
    // Group by path separator depth so parents always exist before children
    size_t max_depth = 0;
    std::vector<size_t> depths(unique_dirs.size(), 0);
    for (size_t i = 0; i < unique_dirs.size(); ++i) {
        size_t d = 0;
        for (auto ch : unique_dirs[i].native()) {
            if (ch == '/' || ch == '\\') ++d;
        }
        depths[i] = d;
        if (d > max_depth) max_depth = d;
    }
    std::vector<std::vector<size_t>> by_depth(max_depth + 1);
    for (size_t i = 0; i < unique_dirs.size(); ++i) {
        by_depth[depths[i]].push_back(i);
    }
    int dir_t = std::min(max_threads, 8);
    for (size_t d = 0; d <= max_depth; ++d) {
        const auto& grp = by_depth[d];
        if (grp.empty()) continue;
        if (grp.size() >= 4 && dir_t > 1) {
            std::atomic<bool> derr{false};
            std::string dmsg;
            #pragma omp parallel for num_threads(dir_t) schedule(dynamic, 4)
            for (int gi = 0; gi < static_cast<int>(grp.size()); ++gi) {
                if (derr.load(std::memory_order_relaxed)) continue;
                try {
                    prism_create_directories(unique_dirs[grp[static_cast<size_t>(gi)]]);
                } catch (const std::exception& e) {
                    #pragma omp critical
                    {
                        if (!derr.exchange(true)) dmsg = e.what();
                    }
                }
            }
            if (derr.load()) throw std::runtime_error(dmsg);
        } else {
            for (size_t idx : grp) {
                prism_create_directories(unique_dirs[idx]);
            }
        }
    }
}

inline void write_entries_parallel(
    const fs::path& out_dir,
    const std::vector<WriteEntry>& items,
    uint64_t global_total_bytes = 0,
    std::atomic<uint64_t>* global_written_bytes = nullptr,
    int max_write_threads = 0,
    bool skip_dir_prep = false)
{
    int write_t = (max_write_threads > 0)
        ? std::min(codecs::global_thread_limit(), max_write_threads)
        : std::min(codecs::worker_thread_limit(), (items.size() >= 1000) ? 12 : 8);
    if (write_t < 1) write_t = 1;

    if (!skip_dir_prep) {
        if (g_overwrite_mode != OverwriteMode::ForceYes && !items.empty()) {
            std::vector<fs::path> targets;
            targets.reserve(items.size());
            for (const auto& item : items) {
                targets.push_back(item.target_path);
            }
            ensure_can_overwrite_list(targets);
        }

        std::unordered_set<fs::path::string_type> seen_dirs;
        seen_dirs.reserve(items.size() + 4);
        seen_dirs.insert(out_dir.native());
        std::vector<fs::path> unique_dirs;
        unique_dirs.reserve(items.size());
        for (const auto& item : items) {
            if (item.target_path.has_parent_path()) {
                fs::path parent = item.target_path.parent_path();
                if (!parent.empty()) {
                    if (seen_dirs.insert(parent.native()).second) {
                        unique_dirs.push_back(parent);
                    }
                }
            }
        }
        create_unique_parent_dirs_parallel(out_dir, unique_dirs, write_t);
    }

    std::vector<size_t> order(items.size());
    for (size_t i = 0; i < items.size(); ++i) order[i] = i;
    if (items.size() > 1) {
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            return items[a].target_path.native() < items[b].target_path.native();
        });
    }

    uint64_t tot_bytes = global_total_bytes;
    if (tot_bytes == 0) {
        for (const auto& item : items) {
            tot_bytes += static_cast<uint64_t>(item.size);
        }
    }
    std::atomic<uint64_t> local_written{0};
    std::atomic<uint64_t>* done_ptr = global_written_bytes ? global_written_bytes : &local_written;
    const bool emit_prog = codecs::g_emit_progress.load(std::memory_order_relaxed) && tot_bytes > 0;
    const uint64_t prog_step = std::max<uint64_t>(8ULL << 20, tot_bytes / 50ULL);
    std::atomic<uint64_t> last_emit{0};

    std::atomic<bool> has_err{false};
    std::string err_msg;

#ifdef _WIN32
    codecs::ThreadBorrow tb(write_t);
    #pragma omp parallel for num_threads(tb.total()) schedule(dynamic, 1) if(tb.total() > 1 && items.size() > 1)
    for (int oi = 0; oi < (int)order.size(); ++oi) {
        if (has_err.load(std::memory_order_relaxed)) continue;
        const auto& item = items[order[static_cast<size_t>(oi)]];
        try {
            win_write_file_direct(item.target_path, item.data, item.size);
            if (emit_prog) {
                uint64_t done = done_ptr->fetch_add(static_cast<uint64_t>(item.size), std::memory_order_relaxed) + static_cast<uint64_t>(item.size);
                uint64_t clamped = std::min(done, tot_bytes);
                uint64_t prev = last_emit.load(std::memory_order_relaxed);
                if ((clamped >= prev + prog_step || clamped == tot_bytes) &&
                    last_emit.compare_exchange_strong(prev, clamped, std::memory_order_relaxed)) {
                    int pct = 10 + static_cast<int>((clamped * 88ULL) / tot_bytes);
                    if (pct > 98) pct = 98;
                    #pragma omp critical(prism_ext_prog)
                    {
                        std::cout << "[PROGRESS] " << pct << " Extracting " << clamped << " " << tot_bytes << "\n" << std::flush;
                    }
                }
            }
        } catch (const std::exception& e) {
            #pragma omp critical
            {
                if (!has_err.exchange(true)) {
                    err_msg = e.what();
                }
            }
        } catch (...) {
            #pragma omp critical
            {
                if (!has_err.exchange(true)) {
                    err_msg = "Failed to write file: " + path_to_utf8(item.target_path);
                }
            }
        }
    }
#else
    codecs::ThreadBorrow tb(write_t);
    #pragma omp parallel for num_threads(tb.total()) schedule(dynamic, 1) if(tb.total() > 1 && items.size() > 1)
    for (int oi = 0; oi < (int)order.size(); ++oi) {
        if (has_err.load(std::memory_order_relaxed)) continue;
        const auto& item = items[order[static_cast<size_t>(oi)]];
        std::string pstr = path_to_utf8(item.target_path);
        FILE* fp = prism_fopen(item.target_path, "wb");
        if (!fp) {
            #pragma omp critical
            {
                if (!has_err.exchange(true)) {
                    err_msg = "Failed to open file for writing: " + pstr;
                }
            }
            continue;
        }
        if (item.size > 0 && std::fwrite(item.data, 1, item.size, fp) != item.size) {
            std::fclose(fp);
            #pragma omp critical
            {
                if (!has_err.exchange(true)) {
                    err_msg = "Failed to write file: " + pstr;
                }
            }
            continue;
        }
        std::fclose(fp);
        if (emit_prog) {
            uint64_t done = done_ptr->fetch_add(static_cast<uint64_t>(item.size), std::memory_order_relaxed) + static_cast<uint64_t>(item.size);
            uint64_t clamped = std::min(done, tot_bytes);
            uint64_t prev = last_emit.load(std::memory_order_relaxed);
            if ((clamped >= prev + prog_step || clamped == tot_bytes) &&
                last_emit.compare_exchange_strong(prev, clamped, std::memory_order_relaxed)) {
                int pct = 10 + static_cast<int>((clamped * 88ULL) / tot_bytes);
                if (pct > 98) pct = 98;
                #pragma omp critical(prism_ext_prog)
                {
                    std::cout << "[PROGRESS] " << pct << " Extracting " << clamped << " " << tot_bytes << "\n" << std::flush;
                }
            }
        }
    }
#endif

    if (has_err.load()) {
        throw std::runtime_error(err_msg);
    }
}

inline void unpack_directory(
    const uint8_t* data,
    size_t size,
    const fs::path& out_dir,
    uint64_t global_total_bytes = 0,
    std::atomic<uint64_t>* global_written_bytes = nullptr,
    int max_write_threads = 0)
{
    if (size < 8) throw std::runtime_error("Invalid PDIR container: too short");
    if (std::memcmp(data, "PDIR", 4) != 0) throw std::runtime_error("Invalid PDIR container magic");

    uint32_t file_count = 0;
    std::memcpy(&file_count, data + 4, 4);
    if (file_count > (size - 8) / 10) throw std::runtime_error("Invalid PDIR file_count");
    size_t offset = 8;

    std::vector<WriteEntry> items;
    items.reserve(file_count);

    for (uint32_t i = 0; i < file_count; ++i) {
        if (offset + 2 > size) throw std::runtime_error("PDIR truncated at path length");
        uint16_t path_len = 0;
        std::memcpy(&path_len, data + offset, 2);
        offset += 2;

        if (offset + path_len + 8 > size) throw std::runtime_error("PDIR truncated at path/size");
        std::string rel_path((const char*)(data + offset), path_len);
        offset += path_len;

        uint64_t fsize = 0;
        std::memcpy(&fsize, data + offset, 8);
        offset += 8;

        if (fsize > size - offset) throw std::runtime_error("PDIR truncated at file payload");
        items.push_back({out_dir / fs::u8path(sanitize_rel_path(rel_path)), data + offset, (size_t)fsize});
        offset += (size_t)fsize;
    }

    write_entries_parallel(out_dir, items, global_total_bytes, global_written_bytes, max_write_threads);
}

// Forward declarations
inline ByteVec decode_sub_codec_payload(uint8_t sub_codec_id, const uint8_t* pdata, size_t plen, uint64_t expected_orig);
inline ByteVec decompress_bucket_payload(const uint8_t* data, size_t len, uint64_t orig_size);
inline ByteVec decompress_stream(const uint8_t* data, size_t len, uint64_t orig_size, uint32_t flags);
inline ByteVec try_compress_tar_zip_demux(const uint8_t* transformed, size_t tr_len, const uint8_t* patch_meta, size_t pm_len);
inline ByteVec decompress_tar_zip_demux(const uint8_t* src, size_t len);

inline bool is_predominantly_text(const uint8_t* data, size_t len) {
    if (!data || len == 0) return false;
    if (len <= 24576) {
        return static_cast<double>(precond::count_printable_ascii(data, len)) / static_cast<double>(len) >= 0.78;
    }
    const size_t slice = 8192;
    const size_t offs[3] = { 0, len / 2 - slice / 2, len - slice };
    size_t printable = 0;
    for (int s = 0; s < 3; ++s) {
        printable += precond::count_printable_ascii(data + offs[s], slice);
    }
    return static_cast<double>(printable) / static_cast<double>(slice * 3) >= 0.78;
}

struct BucketPayload {
    ByteVec prefix;
    ByteVec body;
    ByteVec suffix;
    bool passthrough_store = false;
    size_t total_size() const noexcept {
        return prefix.size() + body.size() + suffix.size();
    }
};

// Unified Segmented Bucket Payload Compression (zero-copy assembly + eager release_src)
inline BucketPayload compress_bucket_payload_seg(const uint8_t* ptr, size_t len, uint8_t bucket_id, bool enable_cdc, ByteVec* release_src = nullptr, bool allow_store_passthrough = false, bool png_psfp_dominant = false) {
    BucketPayload out;
    if (len == 0) return out;

    size_t cdc_min_len = g_fast_mode ? (16ULL * 1024 * 1024) : (4ULL * 1024 * 1024);
    uint64_t cdc_ram_lim = codecs::compute_ram_budget() / 2ULL;
    bool use_cdc = enable_cdc && (bucket_id != precond::BUCKET_STORE) && (len >= cdc_min_len) && (len <= (512ULL << 20)) && (len <= cdc_ram_lim);
    precond::CdcResult cdc_res;
    if (use_cdc) {
        cdc_res = precond::cdc_encode(ptr, len);
        if (cdc_res.applied && release_src) {
            ByteVec().swap(*release_src);
        }
    }

    const bool cdc_applied = (use_cdc && cdc_res.applied);
    const uint8_t* target_ptr = cdc_applied ? cdc_res.unique_payload.data() : ptr;
    size_t target_len = cdc_applied ? cdc_res.unique_payload.size() : len;
    ByteVec* rel_ptr = cdc_applied ? &cdc_res.unique_payload : release_src;

    auto release_now = [&]() {
        if (rel_ptr) ByteVec().swap(*rel_ptr);
    };

    auto append_cdc_header = [&](ByteVec& dst) {
        if (cdc_applied) {
            ByteVec table_comp;
            {
                codecs::SuppressProgress sp;
                table_comp = codecs::bsc_parallel_compress(cdc_res.chunk_table.data(), cdc_res.chunk_table.size(), 3, 15, 72, 0);
            }
            ByteVec().swap(cdc_res.chunk_table);
            uint32_t t_sz = static_cast<uint32_t>(table_comp.size());
            uint64_t up_orig = static_cast<uint64_t>(target_len);
            dst.reserve(1 + 4 + table_comp.size() + 8 + 32);
            dst.push_back(1);
            dst.insert(dst.end(), reinterpret_cast<const uint8_t*>(&t_sz), reinterpret_cast<const uint8_t*>(&t_sz) + 4);
            dst.insert(dst.end(), table_comp.begin(), table_comp.end());
            dst.insert(dst.end(), reinterpret_cast<const uint8_t*>(&up_orig), reinterpret_cast<const uint8_t*>(&up_orig) + 8);
        } else {
            dst.reserve(32);
            dst.push_back(0);
        }
    };

    uint8_t sub_codec_id = 0;

    if (bucket_id == precond::BUCKET_STORE) {
        if (!cdc_applied) {
            if (!g_fast_mode && target_len >= 4ULL * 1024 * 1024) {
                precond::CdcResult s_cdc;
                if (target_len <= (512ULL << 20) && target_len <= cdc_ram_lim) {
                    s_cdc = precond::cdc_encode_store(target_ptr, target_len);
                }
                if (s_cdc.applied) {
                    release_now();
                    ByteVec table_comp;
                    {
                        codecs::SuppressProgress sp;
                        table_comp = codecs::bsc_parallel_compress(s_cdc.chunk_table.data(), s_cdc.chunk_table.size(), 3, 15, 72, 0);
                    }
                    ByteVec().swap(s_cdc.chunk_table);
                    double cscale = s_cdc.unique_payload.empty() ? 1.0 : (static_cast<double>(target_len) / static_cast<double>(s_cdc.unique_payload.size()));
                    ByteVec pay_lz = codecs::lzma2_media_compress(s_cdc.unique_payload.data(), s_cdc.unique_payload.size(), codecs::g_comp_level >= 9, cscale);
                    bool use_lz = (pay_lz.size() < s_cdc.unique_payload.size());
                    if (use_lz) {
                        ByteVec().swap(s_cdc.unique_payload);
                        out.body = std::move(pay_lz);
                    } else {
                        ByteVec().swap(pay_lz);
                        out.body = std::move(s_cdc.unique_payload);
                    }
                    uint32_t t_sz = static_cast<uint32_t>(table_comp.size());
                    uint64_t up_orig = static_cast<uint64_t>(out.body.size());
                    if (!use_lz) {
                        // unique_payload size equals out.body.size() when raw
                    }
                    out.prefix.reserve(1 + 4 + table_comp.size() + 8 + 1);
                    out.prefix.push_back(1);
                    out.prefix.insert(out.prefix.end(), reinterpret_cast<const uint8_t*>(&t_sz), reinterpret_cast<const uint8_t*>(&t_sz) + 4);
                    out.prefix.insert(out.prefix.end(), table_comp.begin(), table_comp.end());
                    out.prefix.insert(out.prefix.end(), reinterpret_cast<const uint8_t*>(&up_orig), reinterpret_cast<const uint8_t*>(&up_orig) + 8);
                    out.prefix.push_back(use_lz ? 5 : 8);
                    return out;
                }
                ByteVec pay_lz = codecs::lzma2_media_compress(target_ptr, target_len, codecs::g_comp_level >= 9);
                if (pay_lz.size() < target_len) {
                    release_now();
                    out.prefix = {0, 5};
                    out.body = std::move(pay_lz);
                    return out;
                }
            }
            if (allow_store_passthrough) {
                out.passthrough_store = true;
                codecs::emit_chunk_progress(target_len, 1.0, target_len + 2);
                return out;
            }
            out.prefix = {0, 8};
            if (rel_ptr && rel_ptr->data() == target_ptr && rel_ptr->size() == target_len) {
                out.body = std::move(*rel_ptr);
            } else {
                out.body.assign(target_ptr, target_ptr + target_len);
            }
            codecs::emit_chunk_progress(target_len, 1.0, target_len + 2);
            return out;
        }
        append_cdc_header(out.prefix);
        out.prefix.push_back(8);
        out.body = std::move(cdc_res.unique_payload);
        codecs::emit_chunk_progress(target_len, 1.0, target_len);
        return out;
    }

    const int bsc_coder = g_fast_mode ? LIBBSC_CODER_QLFC_FAST : 3;
    const int bsc_lzp_hash = g_fast_mode ? 14 : 15;
    const int bsc_lzp_min = g_fast_mode ? 64 : 72;
    const int fast_dict_mb = (codecs::g_comp_level <= 1) ? 2 : 4;
    const int fast_mc = (codecs::g_comp_level <= 1) ? 4 : 8;
    const int fast_lvl = (codecs::g_comp_level <= 1) ? 1 : 3;

    switch (bucket_id) {
        case precond::BUCKET_TEXT: {
            if (!g_fast_mode && target_len >= 1024) {
                auto sfp = precond_fmt::sfp_encode(target_ptr, target_len, codecs::g_comp_level >= 9);
                if (sfp.applied) {
                    release_now();
                    sub_codec_id = 12;
                    uint64_t tr_orig = static_cast<uint64_t>(sfp.data.size());
                    double sscale = sfp.data.empty() ? 1.0 : (static_cast<double>(target_len) / static_cast<double>(sfp.data.size()));
                    bool sfp_use_lz = (sfp.inner_codec != 0) ||
                        (!g_fast_mode && codecs::should_use_lzma2_for_text(sfp.data.data(), sfp.data.size()));
                    if (sfp_use_lz && sfp.inner_codec == 0) {
                        sfp.inner_codec = 1;
                    }
                    out.body = (!sfp_use_lz)
                        ? ((sfp.data.size() >= 4ULL * 1024 * 1024)
                            ? codecs::lrm_bsc_compress(sfp.data.data(), sfp.data.size(), 3, 15, 72, 0, sscale, &sfp.data)
                            : codecs::bsc_parallel_compress(sfp.data.data(), sfp.data.size(), 3, 15, 72, 0, sscale))
                        : codecs::lrm_lzma2_compress(sfp.data.data(), sfp.data.size(), 16, 64, 24,
                            (sfp.fmt_id == precond_fmt::FMT_FLOAT_BP || sfp.fmt_id == precond_fmt::FMT_MESH_3D) ? 0
                                : ((sfp.fmt_id == precond_fmt::FMT_PE_SPLIT) ? 3 : 4),
                            0,
                            (sfp.fmt_id == precond_fmt::FMT_FLOAT_BP || sfp.fmt_id == precond_fmt::FMT_MESH_3D) ? 0
                                : ((sfp.fmt_id == precond_fmt::FMT_PE_SPLIT) ? 2 : 0),
                            6, sscale, &sfp.data);
                    ByteVec().swap(sfp.data);
                    append_cdc_header(out.prefix);
                    out.prefix.push_back(sub_codec_id);
                    out.prefix.push_back(sfp.fmt_id);
                    out.prefix.push_back(sfp.inner_codec);
                    out.prefix.insert(out.prefix.end(), reinterpret_cast<const uint8_t*>(&tr_orig), reinterpret_cast<const uint8_t*>(&tr_orig) + 8);
                    return out;
                }
            }
            if (!g_fast_mode && target_len >= 65536) {
                auto b64_res = precond::b64_precond_encode(target_ptr, target_len);
                const uint8_t* p1 = b64_res.applied ? b64_res.transformed.data() : target_ptr;
                size_t l1 = b64_res.applied ? b64_res.transformed.size() : target_len;
                auto jsn_res = precond::jsn_stream_encode(p1, l1);
                if (b64_res.applied || jsn_res.applied) {
                    sub_codec_id = 10;
                    if (jsn_res.applied && b64_res.applied) {
                        ByteVec().swap(b64_res.transformed);
                    }
                    release_now();
                    ByteVec& final_vec = jsn_res.applied ? jsn_res.transformed : b64_res.transformed;
                    double bscale = final_vec.empty()
                        ? 1.0
                        : (static_cast<double>(target_len) / static_cast<double>(final_vec.size()));
                    out.body = (!g_fast_mode && codecs::should_use_lzma2_for_text(final_vec.data(), final_vec.size()))
                        ? codecs::lrm_lzma2_compress(final_vec.data(), final_vec.size(), 16, 64, 24, 3, 0, 2, 6, bscale, &final_vec)
                        : ((final_vec.size() >= 4ULL * 1024 * 1024)
                            ? codecs::lrm_bsc_compress(final_vec.data(), final_vec.size(), 3, 15, 72, 0, bscale, &final_vec)
                            : codecs::bsc_parallel_compress(final_vec.data(), final_vec.size(), 3, 15, 72, 0, bscale));
                    ByteVec().swap(final_vec);
                    uint8_t pflags = (b64_res.applied ? 1 : 0) | (jsn_res.applied ? 2 : 0);
                    ByteVec b64_comp, jsn_comp;
                    {
                        codecs::SuppressProgress sp;
                        if (b64_res.applied) {
                            b64_comp = codecs::bsc_parallel_compress(b64_res.patch_meta.data(), b64_res.patch_meta.size(), 3, 15, 72, 0);
                            ByteVec().swap(b64_res.patch_meta);
                        }
                        if (jsn_res.applied) {
                            jsn_comp = codecs::bsc_parallel_compress(jsn_res.patch_meta.data(), jsn_res.patch_meta.size(), 3, 15, 72, 0);
                            ByteVec().swap(jsn_res.patch_meta);
                        }
                    }
                    append_cdc_header(out.prefix);
                    out.prefix.push_back(sub_codec_id);
                    uint64_t b_orig = static_cast<uint64_t>(target_len);
                    uint64_t j_orig = static_cast<uint64_t>(l1);
                    uint32_t t_sz = static_cast<uint32_t>(out.body.size());
                    out.prefix.push_back(pflags);
                    out.prefix.insert(out.prefix.end(), reinterpret_cast<const uint8_t*>(&b_orig), reinterpret_cast<const uint8_t*>(&b_orig) + 8);
                    out.prefix.insert(out.prefix.end(), reinterpret_cast<const uint8_t*>(&j_orig), reinterpret_cast<const uint8_t*>(&j_orig) + 8);
                    out.prefix.insert(out.prefix.end(), reinterpret_cast<const uint8_t*>(&t_sz), reinterpret_cast<const uint8_t*>(&t_sz) + 4);
                    out.suffix.reserve((b64_res.applied ? 4 + b64_comp.size() : 0) + (jsn_res.applied ? 4 + jsn_comp.size() : 0));
                    if (b64_res.applied) {
                        uint32_t bsz = static_cast<uint32_t>(b64_comp.size());
                        out.suffix.insert(out.suffix.end(), reinterpret_cast<const uint8_t*>(&bsz), reinterpret_cast<const uint8_t*>(&bsz) + 4);
                        out.suffix.insert(out.suffix.end(), b64_comp.begin(), b64_comp.end());
                    }
                    if (jsn_res.applied) {
                        uint32_t jsz = static_cast<uint32_t>(jsn_comp.size());
                        out.suffix.insert(out.suffix.end(), reinterpret_cast<const uint8_t*>(&jsz), reinterpret_cast<const uint8_t*>(&jsz) + 4);
                        out.suffix.insert(out.suffix.end(), jsn_comp.begin(), jsn_comp.end());
                    }
                    return out;
                }
            }
            if (!g_fast_mode && codecs::should_use_lzma2_for_text(target_ptr, target_len)) {
                sub_codec_id = 5;
                out.body = codecs::lrm_lzma2_compress(target_ptr, target_len, 16, 64, 24, 3, 0, 2, 6, 1.0, rel_ptr);
                release_now();
            } else if (!g_fast_mode && target_len >= 4ULL * 1024 * 1024) {
                out.body = codecs::lrm_bsc_compress(target_ptr, target_len, 3, 15, 72, 0, 1.0, rel_ptr);
                release_now();
                sub_codec_id = (out.body.size() >= 4 && std::memcmp(out.body.data(), "PLRM", 4) == 0) ? 5 : 0;
            } else {
                if (g_fast_mode) {
                    sub_codec_id = 0;
                    out.body = codecs::bsc_parallel_compress(target_ptr, target_len, bsc_coder, bsc_lzp_hash, bsc_lzp_min, 0);
                    release_now();
                } else if (!is_predominantly_text(target_ptr, target_len)) {
                    sub_codec_id = 5;
                    out.body = codecs::lrm_lzma2_compress(target_ptr, target_len, 16, 64, 24, 3, 0, 2, 6, 1.0, rel_ptr);
                    release_now();
                } else {
                    sub_codec_id = 0;
                    out.body = codecs::bsc_parallel_compress(target_ptr, target_len, bsc_coder, bsc_lzp_hash, bsc_lzp_min, 0);
                    release_now();
                }
            }
            break;
        }
        case precond::BUCKET_BINARY_BWT: {
            if (!g_fast_mode && codecs::should_use_lzma2_for_binary(target_ptr, target_len)) {
                sub_codec_id = 5;
                out.body = codecs::lrm_lzma2_compress(target_ptr, target_len, 16, 64, 24, 3, 0, 2, 6, 1.0, rel_ptr);
                release_now();
            } else if (!g_fast_mode && target_len >= 4ULL * 1024 * 1024) {
                out.body = codecs::lrm_bsc_compress(target_ptr, target_len, 3, 15, 72, 0, 1.0, rel_ptr);
                release_now();
                sub_codec_id = (out.body.size() >= 4 && std::memcmp(out.body.data(), "PLRM", 4) == 0) ? 5 : 0;
            } else {
                sub_codec_id = 0;
                out.body = codecs::bsc_parallel_compress(target_ptr, target_len, bsc_coder, bsc_lzp_hash, bsc_lzp_min, 0);
                release_now();
            }
            break;
        }
        case precond::BUCKET_BINARY: {
            if (png_psfp_dominant && !g_fast_mode) {
                sub_codec_id = 5;
                out.body = codecs::lrm_lzma2_compress(target_ptr, target_len, 64, 128, 32, 3, 0, 2, 9, 1.0, rel_ptr, false, true);
                release_now();
                break;
            }
            if (!g_fast_mode && target_len >= 1024) {
                bool sfp_magic =
                    (target_len >= 128 + 256 * 8 && std::memcmp(target_ptr, "DDS ", 4) == 0) ||
                    (target_len >= 32768 && target_ptr[0] == 'M' && target_ptr[1] == 'Z') ||
                    (target_len >= 112 && std::memcmp(target_ptr, "dex\n03", 6) == 0) ||
                    ((target_ptr[0] == 0x00 && target_ptr[1] == 0x01 && target_ptr[2] == 0x00 && target_ptr[3] == 0x00) ||
                     std::memcmp(target_ptr, "OTTO", 4) == 0) ||
                    (target_len >= 84 + 256 * 50 &&
                     84ULL + static_cast<uint64_t>(precond_fmt::rd_le32(target_ptr + 80)) * 50ULL == target_len);
                if (sfp_magic) {
                    auto sfp = precond_fmt::sfp_encode(target_ptr, target_len, codecs::g_comp_level >= 9);
                    if (sfp.applied) {
                        release_now();
                        sub_codec_id = 12;
                        uint64_t tr_orig = static_cast<uint64_t>(sfp.data.size());
                        double sscale = sfp.data.empty() ? 1.0 : (static_cast<double>(target_len) / static_cast<double>(sfp.data.size()));
                        out.body = (sfp.inner_codec == 0)
                            ? ((sfp.data.size() >= 4ULL * 1024 * 1024)
                                ? codecs::lrm_bsc_compress(sfp.data.data(), sfp.data.size(), 3, 15, 72, 0, sscale, &sfp.data)
                                : codecs::bsc_parallel_compress(sfp.data.data(), sfp.data.size(), 3, 15, 72, 0, sscale))
                            : codecs::lrm_lzma2_compress(sfp.data.data(), sfp.data.size(), 16, 64, 24,
                                (sfp.fmt_id == precond_fmt::FMT_FLOAT_BP || sfp.fmt_id == precond_fmt::FMT_MESH_3D) ? 0 : 3, 0,
                                (sfp.fmt_id == precond_fmt::FMT_FLOAT_BP || sfp.fmt_id == precond_fmt::FMT_MESH_3D) ? 0 : 2, 6, sscale, &sfp.data);
                        ByteVec().swap(sfp.data);
                        append_cdc_header(out.prefix);
                        out.prefix.push_back(sub_codec_id);
                        out.prefix.push_back(sfp.fmt_id);
                        out.prefix.push_back(sfp.inner_codec);
                        out.prefix.insert(out.prefix.end(), reinterpret_cast<const uint8_t*>(&tr_orig), reinterpret_cast<const uint8_t*>(&tr_orig) + 8);
                        return out;
                    }
                }
            }
            if (!g_fast_mode && (!is_predominantly_text(target_ptr, target_len) || codecs::should_use_lzma2_for_binary(target_ptr, target_len))) {
                auto pmfd_res = precond::fat_dwarf_pair_encode(target_ptr, target_len);
                if (pmfd_res.applied) {
                    release_now();
                    sub_codec_id = 11;
                    double pscale = pmfd_res.data.empty()
                        ? 1.0
                        : (static_cast<double>(target_len) / static_cast<double>(pmfd_res.data.size()));
                    out.body = codecs::lrm_lzma2_compress(pmfd_res.data.data(), pmfd_res.data.size(), 16, 64, 24, 3, 0, 2, 6, pscale, &pmfd_res.data);
                    ByteVec().swap(pmfd_res.data);
                } else {
                    sub_codec_id = 5;
                    out.body = codecs::lrm_lzma2_compress(target_ptr, target_len, 16, 64, 24, 3, 0, 2, 6, 1.0, rel_ptr);
                    release_now();
                }
            } else {
                sub_codec_id = 0;
                out.body = codecs::bsc_parallel_compress(target_ptr, target_len, bsc_coder, bsc_lzp_hash, bsc_lzp_min, 0);
                release_now();
            }
            break;
        }
        case precond::BUCKET_STRIDE: {
            if (!g_fast_mode && target_len >= 1024) {
                auto sfp = precond_fmt::sfp_encode(target_ptr, target_len, codecs::g_comp_level >= 9);
                if (sfp.applied) {
                    release_now();
                    sub_codec_id = 12;
                    uint64_t tr_orig = static_cast<uint64_t>(sfp.data.size());
                    double sscale = sfp.data.empty() ? 1.0 : (static_cast<double>(target_len) / static_cast<double>(sfp.data.size()));
                    bool sfp_use_lz = (sfp.inner_codec != 0) ||
                        (!g_fast_mode && codecs::should_use_lzma2_for_text(sfp.data.data(), sfp.data.size()));
                    if (sfp_use_lz && sfp.inner_codec == 0) {
                        sfp.inner_codec = 1;
                    }
                    out.body = (!sfp_use_lz)
                        ? ((sfp.data.size() >= 4ULL * 1024 * 1024)
                            ? codecs::lrm_bsc_compress(sfp.data.data(), sfp.data.size(), 3, 15, 72, 0, sscale, &sfp.data)
                            : codecs::bsc_parallel_compress(sfp.data.data(), sfp.data.size(), 3, 15, 72, 0, sscale))
                        : codecs::lrm_lzma2_compress(sfp.data.data(), sfp.data.size(), 16, 64, 24,
                            (sfp.fmt_id == precond_fmt::FMT_FLOAT_BP || sfp.fmt_id == precond_fmt::FMT_MESH_3D) ? 0
                                : ((sfp.fmt_id == precond_fmt::FMT_PE_SPLIT) ? 3 : 4),
                            0,
                            (sfp.fmt_id == precond_fmt::FMT_FLOAT_BP || sfp.fmt_id == precond_fmt::FMT_MESH_3D) ? 0
                                : ((sfp.fmt_id == precond_fmt::FMT_PE_SPLIT) ? 2 : 0),
                            6, sscale, &sfp.data);
                    ByteVec().swap(sfp.data);
                    append_cdc_header(out.prefix);
                    out.prefix.push_back(sub_codec_id);
                    out.prefix.push_back(sfp.fmt_id);
                    out.prefix.push_back(sfp.inner_codec);
                    out.prefix.insert(out.prefix.end(), reinterpret_cast<const uint8_t*>(&tr_orig), reinterpret_cast<const uint8_t*>(&tr_orig) + 8);
                    return out;
                }
            }
            auto stride_res = precond::stride_encode(target_ptr, target_len);
            if (stride_res.applied) {
                release_now();
                sub_codec_id = 1;
                const bool s_al4 = (stride_res.stride > 0 && (stride_res.stride % 4) == 0);
                out.body = g_fast_mode
                    ? codecs::lzma2_parallel_compress(stride_res.data.data(), stride_res.data.size(), fast_dict_mb, 16, fast_mc, 0, s_al4 ? 0 : 3, s_al4 ? 2 : 0, s_al4 ? 2 : 0, fast_lvl)
                    : codecs::lzma2_parallel_compress(stride_res.data.data(), stride_res.data.size(), 16, 64, 24, 0, s_al4 ? 0 : 3, s_al4 ? 2 : 0, s_al4 ? 2 : 0, 6);
                ByteVec().swap(stride_res.data);
                append_cdc_header(out.prefix);
                out.prefix.push_back(sub_codec_id);
                out.prefix.push_back(stride_res.stride);
                const uint8_t* p_mask = reinterpret_cast<const uint8_t*>(&stride_res.delta_mask);
                out.prefix.insert(out.prefix.end(), p_mask, p_mask + 8);
                return out;
            }
            auto med_r = precond::media_multi_encode(target_ptr, target_len);
            if (med_r.applied) {
                if (!g_fast_mode && !codecs::should_use_lzma2_for_binary(med_r.data.data(), med_r.data.size()) &&
                    !codecs::should_use_lzma2_for_binary(target_ptr, target_len)) {
                    ByteVec().swap(med_r.data);
                    out.body = codecs::lrm_bsc_compress(target_ptr, target_len, 3, 15, 72, 0, 1.0, rel_ptr);
                    release_now();
                    sub_codec_id = (out.body.size() >= 4 && std::memcmp(out.body.data(), "PLRM", 4) == 0) ? 5 : 0;
                } else {
                    release_now();
                    sub_codec_id = 9;
                    out.body = codecs::lrm_lzma2_compress(med_r.data.data(), med_r.data.size(), 16, 64, 24, 3, 0, 2, 6, 1.0, &med_r.data);
                    ByteVec().swap(med_r.data);
                }
            } else {
                auto rgb_r = precond::rgba_delta_encode(target_ptr, target_len);
                if (rgb_r.applied) {
                    if (!g_fast_mode && !codecs::should_use_lzma2_for_binary(rgb_r.data.data(), rgb_r.data.size()) &&
                        !codecs::should_use_lzma2_for_binary(target_ptr, target_len)) {
                        ByteVec().swap(rgb_r.data);
                        out.body = codecs::lrm_bsc_compress(target_ptr, target_len, 3, 15, 72, 0, 1.0, rel_ptr);
                        release_now();
                        sub_codec_id = (out.body.size() >= 4 && std::memcmp(out.body.data(), "PLRM", 4) == 0) ? 5 : 0;
                    } else {
                        release_now();
                        sub_codec_id = 9;
                        double rscale = rgb_r.data.empty() ? 1.0 : (static_cast<double>(target_len) / static_cast<double>(rgb_r.data.size()));
                        out.body = codecs::lrm_lzma2_compress(rgb_r.data.data(), rgb_r.data.size(), 16, 64, 24, 0, 0, 2, 6, rscale, &rgb_r.data);
                        ByteVec().swap(rgb_r.data);
                    }
                } else if (!g_fast_mode && !codecs::should_use_lzma2_for_binary(target_ptr, target_len)) {
                    out.body = codecs::lrm_bsc_compress(target_ptr, target_len, 3, 15, 72, 0, 1.0, rel_ptr);
                    release_now();
                    sub_codec_id = (out.body.size() >= 4 && std::memcmp(out.body.data(), "PLRM", 4) == 0) ? 5 : 0;
                } else {
                    sub_codec_id = 5;
                    out.body = codecs::lrm_lzma2_compress(target_ptr, target_len, 16, 64, 24, 3, 0, 2, 6, 1.0, rel_ptr);
                    release_now();
                }
            }
            break;
        }
        case precond::BUCKET_EXEC_X86: {
            sub_codec_id = 2;
            out.body = codecs::exec_x86_compress(target_ptr, target_len, 4, 64, 16, 1.0, rel_ptr);
            release_now();
            break;
        }
        case precond::BUCKET_EXEC_SPARC: {
            sub_codec_id = 3;
            if (precond::detect_executable(target_ptr, target_len) == precond::EXEC_ARM64) {
                out.body = codecs::exec_arm64_compress(target_ptr, target_len);
            } else {
                out.body = codecs::exec_sparc_compress(target_ptr, target_len);
            }
            release_now();
            break;
        }
        case precond::BUCKET_TAR_ARCHIVE: {
            static const bool g_prof_tar = (std::getenv("PRISM_PROFILE") != nullptr);
            auto t_z0 = g_prof_tar ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            precond::ZipPrecompResult zip_res;
            if (!g_fast_mode) {
                try {
                    zip_res = precond::zip_precomp_encode(target_ptr, target_len, codecs::g_comp_level >= 9);
                } catch (const std::bad_alloc&) {
                    zip_res = precond::ZipPrecompResult{};
                }
            }
            auto t_z1 = g_prof_tar ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
            if (zip_res.applied) {
                release_now();
                sub_codec_id = 4;
                double zscale = zip_res.transformed.empty()
                    ? 1.0
                    : (static_cast<double>(target_len) / static_cast<double>(zip_res.transformed.size()));
                out.body = try_compress_tar_zip_demux(
                    zip_res.transformed.data(), zip_res.transformed.size(),
                    zip_res.patch_meta.data(), zip_res.patch_meta.size());
                if (out.body.empty()) {
                    out.body = is_predominantly_text(zip_res.transformed.data(), zip_res.transformed.size())
                        ? codecs::lrm_bsc_compress(zip_res.transformed.data(), zip_res.transformed.size(), 3, 15, 72, 0, zscale, &zip_res.transformed)
                        : codecs::lrm_lzma2_compress(zip_res.transformed.data(), zip_res.transformed.size(), 16, 64, 24, 3, 0, 2, 6, zscale, &zip_res.transformed);
                }
                if (g_prof_tar) {
                    auto t_z2 = std::chrono::steady_clock::now();
                    std::fprintf(stderr, "[PROF-TAR] zip_applied=1 zip=%.1fms comp=%.1fms\n",
                        std::chrono::duration<double, std::milli>(t_z1 - t_z0).count(),
                        std::chrono::duration<double, std::milli>(t_z2 - t_z1).count());
                }
                ByteVec().swap(zip_res.transformed);
                {
                    codecs::SuppressProgress sp;
                    out.suffix = codecs::bsc_parallel_compress(zip_res.patch_meta.data(), zip_res.patch_meta.size(), 3, 15, 72, 0);
                }
                ByteVec().swap(zip_res.patch_meta);
                append_cdc_header(out.prefix);
                out.prefix.push_back(sub_codec_id);
                uint64_t b_orig = static_cast<uint64_t>(target_len);
                uint32_t t_sz = static_cast<uint32_t>(out.body.size());
                out.prefix.insert(out.prefix.end(), reinterpret_cast<const uint8_t*>(&b_orig), reinterpret_cast<const uint8_t*>(&b_orig) + 8);
                out.prefix.insert(out.prefix.end(), reinterpret_cast<const uint8_t*>(&t_sz), reinterpret_cast<const uint8_t*>(&t_sz) + 4);
                return out;
            } else {
                ByteVec().swap(zip_res.transformed);
                ByteVec().swap(zip_res.patch_meta);
                if (g_fast_mode) {
                    sub_codec_id = 5;
                    out.body = codecs::lzma2_parallel_compress(target_ptr, target_len, fast_dict_mb, 16, fast_mc, 0, 3, 0, 2, fast_lvl);
                    release_now();
                } else if (!is_predominantly_text(target_ptr, target_len)) {
                    bool hi_ent_media = false;
                    if (codecs::g_comp_level < 9 && target_len >= (4ULL << 20)) {
                        constexpr size_t ESL = 4096;
                        const size_t eoffs[3] = { target_len * 20 / 100, target_len * 50 / 100, target_len * 80 / 100 };
                        int hi_slices = 0;
                        for (int es = 0; es < 3; ++es) {
                            size_t eo = std::min(eoffs[es], target_len - ESL);
                            uint32_t freq[256] = {0};
                            const uint8_t* ep = target_ptr + eo;
                            for (size_t k = 0; k < ESL; ++k) ++freq[ep[k]];
                            int uniq = 0;
                            double ent = 0.0;
                            for (int b = 0; b < 256; ++b) {
                                if (freq[b]) {
                                    ++uniq;
                                    double p = static_cast<double>(freq[b]) * (1.0 / static_cast<double>(ESL));
                                    ent -= p * std::log2(p);
                                }
                            }
                            if (uniq >= 253 && ent > 7.94) ++hi_slices;
                        }
                        hi_ent_media = (hi_slices == 3);
                    }
                    sub_codec_id = 5;
                    out.body = hi_ent_media
                        ? codecs::lzma2_media_compress(target_ptr, target_len, false)
                        : codecs::lrm_lzma2_compress(target_ptr, target_len, 16, 64, 24, 3, 0, 2, 6, 1.0, rel_ptr);
                    release_now();
                } else {
                    sub_codec_id = 0;
                    out.body = codecs::bsc_parallel_compress(target_ptr, target_len, 3, 15, 72, 0);
                    release_now();
                }
                if (g_prof_tar) {
                    auto t_z2 = std::chrono::steady_clock::now();
                    std::fprintf(stderr, "[PROF-TAR] zip_applied=0 zip=%.1fms comp=%.1fms\n",
                        std::chrono::duration<double, std::milli>(t_z1 - t_z0).count(),
                        std::chrono::duration<double, std::milli>(t_z2 - t_z1).count());
                }
            }
            break;
        }
        default: {
            sub_codec_id = 0;
            out.body = codecs::bsc_parallel_compress(target_ptr, target_len, bsc_coder, bsc_lzp_hash, bsc_lzp_min, 0);
            release_now();
            break;
        }
    }

    append_cdc_header(out.prefix);
    out.prefix.push_back(sub_codec_id);
    return out;
}

inline ByteVec decode_sub_codec_payload(uint8_t sub_codec_id, const uint8_t* pdata, size_t plen, uint64_t expected_orig) {
    if (sub_codec_id == 8) {
        return ByteVec(pdata, pdata + plen);
    } else if (sub_codec_id == 0) {
        return codecs::bsc_parallel_decompress(pdata, plen);
    } else if (sub_codec_id == 5) {
        return codecs::lzma_auto_decompress(pdata, plen);
    } else if (sub_codec_id == 9) {
        ByteVec raw_m = codecs::lzma_auto_decompress(pdata, plen);
        ByteVec out;
        if (raw_m.size() >= 4 && std::memcmp(raw_m.data(), "PPCM", 4) == 0) {
            if (!precond::pcm16_delta_decode(raw_m.data(), raw_m.size(), out)) throw std::runtime_error("pcm16_delta_decode failed");
            return out;
        }
        if (raw_m.size() >= 4 && std::memcmp(raw_m.data(), "PBMP", 4) == 0) {
            if (!precond::bmp_delta_decode(raw_m.data(), raw_m.size(), out)) throw std::runtime_error("bmp_delta_decode failed");
            return out;
        }
        if (raw_m.size() >= 4 && std::memcmp(raw_m.data(), "PRGB", 4) == 0) {
            if (!precond::rgba_delta_decode(raw_m.data(), raw_m.size(), out)) throw std::runtime_error("rgba_delta_decode failed");
            return out;
        }
        if (raw_m.size() >= 4 && std::memcmp(raw_m.data(), "PMED", 4) == 0) {
            if (!precond::media_multi_decode(raw_m.data(), raw_m.size(), out)) throw std::runtime_error("media_multi_decode failed");
            return out;
        }
        throw std::runtime_error("Unknown media precomp magic");
    } else if (sub_codec_id == 1) {
        if (plen < 9) throw std::runtime_error("Invalid stride bucket");
        uint8_t stride_val = pdata[0];
        uint64_t stride_mask = 0;
        std::memcpy(&stride_mask, pdata + 1, 8);
        ByteVec s_raw = codecs::lzma_auto_decompress(pdata + 9, plen - 9);
        ByteVec out;
        if (!precond::stride_decode(s_raw.data(), s_raw.size(), expected_orig, stride_val, stride_mask, out)) {
            throw std::runtime_error("stride_decode failed");
        }
        return out;
    } else if (sub_codec_id == 2) {
        return codecs::exec_x86_decompress(pdata, plen);
    } else if (sub_codec_id == 3) {
        return codecs::exec_sparc_decompress(pdata, plen);
    } else if (sub_codec_id == 4) {
        if (plen < 12) throw std::runtime_error("Invalid zip bucket");
        uint64_t b_orig = 0;
        std::memcpy(&b_orig, pdata, 8);
        uint32_t t_sz2 = 0;
        std::memcpy(&t_sz2, pdata + 8, 4);
        if (12 + (size_t)t_sz2 > plen) throw std::runtime_error("Invalid zip bucket truncated");
        ByteVec t_trans, p_comp;
        if (omp_get_max_threads() > 1 && plen - 12 - t_sz2 >= 65536) {
            std::exception_ptr p_err;
            std::thread p_thr([&]() {
                codecs::g_tl_decode_threads = 1;
                try { p_comp = codecs::bsc_parallel_decompress(pdata + 12 + t_sz2, plen - 12 - t_sz2); }
                catch (...) { p_err = std::current_exception(); }
                codecs::g_tl_decode_threads = 0;
            });
            t_trans = (t_sz2 >= 12 && std::memcmp(pdata + 12, "PTZD", 4) == 0)
                ? decompress_tar_zip_demux(pdata + 12, t_sz2)
                : codecs::lzma_auto_decompress(pdata + 12, t_sz2);
            p_thr.join();
            if (p_err) std::rethrow_exception(p_err);
        } else {
            t_trans = (t_sz2 >= 12 && std::memcmp(pdata + 12, "PTZD", 4) == 0)
                ? decompress_tar_zip_demux(pdata + 12, t_sz2)
                : codecs::lzma_auto_decompress(pdata + 12, t_sz2);
            p_comp = codecs::bsc_parallel_decompress(pdata + 12 + t_sz2, plen - 12 - t_sz2);
        }
        ByteVec out;
        if (!precond::zip_precomp_decode(t_trans.data(), t_trans.size(), p_comp.data(), p_comp.size(), b_orig, out)) {
            throw std::runtime_error("zip_precomp_decode failed");
        }
        return out;
    } else if (sub_codec_id == 10) {
        if (plen < 21) throw std::runtime_error("Invalid PTXT bucket");
        uint8_t pflags = pdata[0];
        uint64_t b_orig = 0, j_orig = 0;
        uint32_t t_sz2 = 0;
        std::memcpy(&b_orig, pdata + 1, 8);
        std::memcpy(&j_orig, pdata + 9, 8);
        std::memcpy(&t_sz2, pdata + 17, 4);
        size_t pos = 21;
        if (pos + t_sz2 > plen) throw std::runtime_error("Invalid PTXT bucket truncated");
        const uint8_t* cur_ptr = pdata + pos;
        pos += t_sz2;
        const uint8_t* b_ptr = nullptr; uint32_t bsz = 0;
        const uint8_t* j_ptr = nullptr; uint32_t jsz = 0;
        if (pflags & 1) {
            if (pos + 4 > plen) throw std::runtime_error("Invalid PTXT b64 meta");
            std::memcpy(&bsz, pdata + pos, 4); pos += 4;
            if (pos + bsz > plen) throw std::runtime_error("Invalid PTXT b64 meta truncated");
            b_ptr = pdata + pos; pos += bsz;
        }
        if (pflags & 2) {
            if (pos + 4 > plen) throw std::runtime_error("Invalid PTXT jsn meta");
            std::memcpy(&jsz, pdata + pos, 4); pos += 4;
            if (pos + jsz > plen) throw std::runtime_error("Invalid PTXT jsn meta truncated");
            j_ptr = pdata + pos; pos += jsz;
        }
        std::future<ByteVec> b_fut, j_fut;
        const bool ovl_meta = (t_sz2 >= 262144 && (static_cast<uint64_t>(bsz) + jsz) >= 16384 && codecs::global_thread_limit() >= 2);
        if (ovl_meta && b_ptr) {
            b_fut = std::async(std::launch::async, [b_ptr, bsz]() { return codecs::bsc_parallel_decompress(b_ptr, bsz); });
        }
        if (ovl_meta && j_ptr) {
            j_fut = std::async(std::launch::async, [j_ptr, jsz]() { return codecs::bsc_parallel_decompress(j_ptr, jsz); });
        }
        ByteVec cur = codecs::lzma_auto_decompress(cur_ptr, t_sz2);
        if (pflags & 2) {
            ByteVec jsn_meta = j_fut.valid() ? j_fut.get() : codecs::bsc_parallel_decompress(j_ptr, jsz);
            ByteVec tmp;
            if (!precond::jsn_stream_decode(cur.data(), cur.size(), jsn_meta.data(), jsn_meta.size(), j_orig, tmp)) {
                throw std::runtime_error("jsn_stream_decode failed");
            }
            cur = std::move(tmp);
        }
        if (pflags & 1) {
            ByteVec b64_meta = b_fut.valid() ? b_fut.get() : codecs::bsc_parallel_decompress(b_ptr, bsz);
            ByteVec out;
            if (!precond::b64_precond_decode(cur.data(), cur.size(), b64_meta.data(), b64_meta.size(), b_orig, out)) {
                throw std::runtime_error("b64_precond_decode failed");
            }
            return out;
        }
        return cur;
    } else if (sub_codec_id == 11) {
        ByteVec raw_p = codecs::lzma_auto_decompress(pdata, plen);
        ByteVec out;
        if (!precond::fat_dwarf_pair_decode(raw_p.data(), raw_p.size(), out)) {
            throw std::runtime_error("fat_dwarf_pair_decode failed");
        }
        return out;
    } else if (sub_codec_id == 12) {
        if (plen < 10) throw std::runtime_error("Invalid PSFP bucket");
        uint8_t fmt_id = pdata[0];
        uint8_t inner_c = pdata[1];
        uint64_t tr_orig = 0;
        std::memcpy(&tr_orig, pdata + 2, 8);
        ByteVec tr = (inner_c == 0)
            ? codecs::bsc_parallel_decompress(pdata + 10, plen - 10)
            : codecs::lzma_auto_decompress(pdata + 10, plen - 10);
        if (tr.size() != tr_orig) throw std::runtime_error("PSFP inner size mismatch");
        ByteVec out;
        if (!precond_fmt::sfp_decode(fmt_id, tr.data(), tr.size(), expected_orig, out)) {
            throw std::runtime_error("sfp_decode failed");
        }
        return out;
    }
    return codecs::bsc_parallel_decompress(pdata, plen);
}

inline ByteVec decompress_bucket_payload(const uint8_t* data, size_t len, uint64_t orig_size) {
    if (len == 0 || orig_size == 0) return ByteVec();
    if (len < 2) throw std::runtime_error("Invalid bucket payload container");
    size_t offset = 0;
    bool cdc_applied = (data[offset++] != 0);

    ByteVec raw_payload;
    if (cdc_applied) {
        if (offset + 4 > len) throw std::runtime_error("Bucket CDC truncated");
        uint32_t t_sz = 0;
        std::memcpy(&t_sz, data + offset, 4);
        offset += 4;
        if (offset + t_sz + 8 > len) throw std::runtime_error("Bucket CDC truncated");
        const uint8_t* ct_ptr = data + offset;
        const size_t ct_sz = t_sz;
        offset += t_sz;
        uint64_t up_orig = 0;
        std::memcpy(&up_orig, data + offset, 8);
        offset += 8;

        if (offset >= len) throw std::runtime_error("Bucket payload missing sub_codec_id");
        uint8_t sub_codec_id = data[offset++];
        ByteVec chunk_table;
        ByteVec unique_payload;
        if (ct_sz >= 65536ULL && codecs::global_thread_limit() > 1) {
            auto ct_fut = std::async(std::launch::async, [ct_ptr, ct_sz]() {
                return codecs::bsc_parallel_decompress(ct_ptr, ct_sz);
            });
            try {
                unique_payload = decode_sub_codec_payload(sub_codec_id, data + offset, len - offset, up_orig);
            } catch (...) {
                try { (void)ct_fut.get(); } catch (...) {}
                throw;
            }
            chunk_table = ct_fut.get();
        } else {
            chunk_table = codecs::bsc_parallel_decompress(ct_ptr, ct_sz);
            unique_payload = decode_sub_codec_payload(sub_codec_id, data + offset, len - offset, up_orig);
        }

        if (!precond::cdc_decode(unique_payload.data(), unique_payload.size(), chunk_table.data(), chunk_table.size(), orig_size, raw_payload)) {
            throw std::runtime_error("Bucket cdc_decode failed");
        }
        return raw_payload;
    } else {
        if (offset >= len) throw std::runtime_error("Bucket payload missing sub_codec_id");
        uint8_t sub_codec_id = data[offset++];
        return decode_sub_codec_payload(sub_codec_id, data + offset, len - offset, orig_size);
    }
}

// Shared bucket-compression core for in-memory and direct-to-file streaming
inline void compress_tar_demux_core(
    precond::TarDemuxResult& tar_res,
    uint32_t& flags,
    bool enable_cdc,
    std::vector<BucketPayload>& comp_buckets,
    ByteVec& meta_comp,
    uint64_t bucket_orig_sizes[precond::BUCKET_COUNT],
    bool allow_store_passthrough,
    bool& store_passthrough_out)
{
    flags |= (1 << 1); // tar_demux applied
    comp_buckets.assign(precond::BUCKET_COUNT, BucketPayload{});
    meta_comp.clear();
    store_passthrough_out = false;
    for (int b = 0; b < precond::BUCKET_COUNT; ++b) bucket_orig_sizes[b] = 0;

    constexpr size_t LARGE_THRESH = 2 * 1024 * 1024;
    std::vector<int> large_items;
    std::vector<int> small_items;

    if (tar_res.meta_stream.size() >= LARGE_THRESH) {
        large_items.push_back(-1);
    } else {
        small_items.push_back(-1);
    }

    for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
        size_t bsz = tar_res.buckets[b].size();
        bucket_orig_sizes[b] = static_cast<uint64_t>(bsz);
        if (bsz == 0) continue;
        if (bsz >= LARGE_THRESH) {
            large_items.push_back(b);
        } else {
            small_items.push_back(b);
        }
    }

    static const bool g_prof = (std::getenv("PRISM_PROFILE") != nullptr);
    struct ScopedBucketWorker {
        bool tracked;
        bool tiny;
        int prev_dt;
        ScopedBucketWorker(bool is_large, bool is_tiny) : tracked(is_large), tiny(is_tiny), prev_dt(codecs::g_tl_decode_threads) {
            if (tracked) codecs::g_active_bucket_workers.fetch_add(1, std::memory_order_acq_rel);
            if (tiny) codecs::g_tl_decode_threads = 1;
        }
        ~ScopedBucketWorker() {
            if (tiny) codecs::g_tl_decode_threads = prev_dt;
            if (tracked) codecs::g_active_bucket_workers.fetch_sub(1, std::memory_order_acq_rel);
        }
    };
    auto run_item = [&](int tag) {
        auto t_item0 = g_prof ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        uint64_t raw_sz = (tag == -1) ? tar_res.meta_stream.size() : bucket_orig_sizes[tag];
        const bool is_tiny = (raw_sz < LARGE_THRESH);
        ScopedBucketWorker sbw(!is_tiny, is_tiny);
        uint64_t out_sz = 0;
        if (tag == -1) {
            codecs::SuppressProgress sp;
            meta_comp = codecs::bsc_parallel_compress(
                tar_res.meta_stream.data(), tar_res.meta_stream.size(),
                g_fast_mode ? LIBBSC_CODER_QLFC_FAST : 3,
                g_fast_mode ? 14 : 15,
                g_fast_mode ? 64 : 72, 0);
            out_sz = meta_comp.size();
            ByteVec().swap(tar_res.meta_stream);
        } else {
            bool want_pt = (tag == precond::BUCKET_STORE && allow_store_passthrough);
            comp_buckets[tag] = compress_bucket_payload_seg(
                tar_res.buckets[tag].data(),
                tar_res.buckets[tag].size(),
                static_cast<uint8_t>(tag),
                enable_cdc,
                &tar_res.buckets[tag],
                want_pt,
                tar_res.png_psfp_dominant);
            out_sz = comp_buckets[tag].prefix.size() + comp_buckets[tag].body.size();
            if (comp_buckets[tag].passthrough_store) {
                store_passthrough_out = true;
            } else {
                ByteVec().swap(tar_res.buckets[tag]);
            }
        }
        if (g_prof) {
            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_item0).count();
            static const char* kNames[9] = {"TEXT", "STRIDE", "EXEC_X86", "EXEC_SPARC", "BINARY", "TAR_ARCHIVE", "STORE", "BINARY_BWT", "UNKNOWN"};
            const char* nm = (tag == -1) ? "META" : ((tag >= 0 && tag < 8) ? kNames[tag] : "OTHER");
            std::fprintf(stderr, "[PROF] %-12s %8.2f MB -> %8.2f MB | %8.1f ms\n",
                         nm, raw_sz / 1048576.0, out_sz / 1048576.0, ms);
        }
    };

    const bool can_conc_enc = (large_items.size() >= 2 ||
                               (large_items.size() == 1 && !small_items.empty()) ||
                               (large_items.empty() && small_items.size() >= 2));
    if (can_conc_enc && codecs::global_thread_limit() > 1 && codecs::g_active_buckets.load(std::memory_order_relaxed) <= 2) {
        int total_t = codecs::global_thread_limit();
        auto item_sz = [&](int tag) -> uint64_t {
            return (tag == -1) ? tar_res.meta_stream.size() : bucket_orig_sizes[tag];
        };
        auto is_bsc_item = [&](int tag) -> bool {
            return (tag == -1 || tag == precond::BUCKET_TEXT || tag == precond::BUCKET_BINARY_BWT);
        };
        auto item_weight = [&](int tag) -> uint64_t {
            uint64_t s = item_sz(tag);
            if (tag == precond::BUCKET_STORE) return std::max<uint64_t>(1ULL, s / 2ULL);
            if (tag == precond::BUCKET_EXEC_SPARC || tag == precond::BUCKET_EXEC_X86) return s * 9ULL;
            if (tag == precond::BUCKET_STRIDE) return s * 5ULL;
            if (tag == precond::BUCKET_BINARY_BWT) return s * 3ULL;
            if (tag == precond::BUCKET_TAR_ARCHIVE) return s * 3ULL;
            return s;
        };
        auto est_ram = [&](int tag) -> uint64_t {
            uint64_t s = item_sz(tag);
            if (tag == precond::BUCKET_STORE) {
                return s + (32ULL << 20);
            }
            if (g_fast_mode) {
                return s + (64ULL << 20);
            }
            if (is_bsc_item(tag)) {
                return std::min<uint64_t>(s, 64ULL << 20) * 5ULL + s;
            }
            uint64_t dict = (codecs::g_comp_level >= 9)
                ? std::min<uint64_t>(64ULL << 20, s)
                : std::min<uint64_t>(32ULL << 20, s);
            return dict * 10ULL + s;
        };

        std::sort(large_items.begin(), large_items.end(), [&](int a, int b) {
            return item_weight(a) > item_weight(b);
        });
        std::sort(small_items.begin(), small_items.end(), [&](int a, int b) {
            return item_weight(a) > item_weight(b);
        });

        int max_limit_conc = std::min<int>(4, std::max(1, total_t / 2));

        uint64_t budget = codecs::compute_ram_budget();
        uint64_t used_ram = 0;
        int max_conc = 0;
        int limit_conc = std::min<int>({static_cast<int>(large_items.size()), max_limit_conc, total_t});
        for (int i = 0; i < limit_conc; ++i) {
            uint64_t r = est_ram(large_items[i]);
            if (max_conc > 0 && used_ram + r > budget) break;
            used_ram += r;
            ++max_conc;
        }
        if (max_conc == 0 && !small_items.empty()) {
            int slimit = std::min<int>({static_cast<int>(small_items.size()), max_limit_conc, total_t});
            for (int i = 0; i < slimit; ++i) {
                uint64_t r = est_ram(small_items[i]);
                if (max_conc > 0 && used_ram + r > budget) break;
                used_ram += r;
                ++max_conc;
            }
        }
        // Allow a 2nd worker to drain small (<2 MiB) buckets alongside a solo dominant bucket
        if (max_conc == 1 && !small_items.empty() && max_limit_conc >= 2 && total_t >= 2) {
            uint64_t small_r = 32ULL << 20;
            if (used_ram + small_r <= budget) {
                max_conc = 2;
            }
        }
        if (max_conc <= 1) {
            for (int tag : large_items) run_item(tag);
            for (int tag : small_items) run_item(tag);
        } else {
            codecs::ThreadBorrow conc_tb(max_conc);
            int actual_conc = conc_tb.total();
            if (actual_conc <= 1) {
                for (int tag : large_items) run_item(tag);
                for (int tag : small_items) run_item(tag);
            } else {
                conc_tb.extra = 0;
                codecs::g_active_buckets.store(actual_conc, std::memory_order_release);

                struct WorkerGuard {
                    bool is_primary;
                    ~WorkerGuard() {
                        if (is_primary) {
                            codecs::g_tl_is_primary_bucket = false;
                        } else {
                            codecs::g_free_threads.fetch_add(1, std::memory_order_release);
                        }
                        codecs::g_active_buckets.fetch_sub(1, std::memory_order_acq_rel);
                    }
                };

                std::vector<int> work_items;
                work_items.reserve(large_items.size() + small_items.size());
                work_items.insert(work_items.end(), large_items.begin(), large_items.end());
                work_items.insert(work_items.end(), small_items.begin(), small_items.end());
                std::atomic<size_t> next_item{0};

                std::mutex err_mtx;
                std::exception_ptr err_ptr;
                std::vector<std::thread> workers;
                workers.reserve(static_cast<size_t>(actual_conc - 1));
                for (int wi = 1; wi < actual_conc; ++wi) {
                    workers.emplace_back([&]() {
                        WorkerGuard wg{false};
                        omp_set_num_threads(total_t);
                        try {
                            while (true) {
                                size_t idx = next_item.fetch_add(1, std::memory_order_relaxed);
                                if (idx >= work_items.size()) break;
                                run_item(work_items[idx]);
                            }
                        } catch (...) {
                            std::lock_guard<std::mutex> lock(err_mtx);
                            if (!err_ptr) err_ptr = std::current_exception();
                        }
                    });
                }
                {
                    WorkerGuard wg0{true};
                    codecs::g_tl_is_primary_bucket = true;
                    try {
                        while (true) {
                            size_t idx = next_item.fetch_add(1, std::memory_order_relaxed);
                            if (idx >= work_items.size()) break;
                            run_item(work_items[idx]);
                        }
                    } catch (...) {
                        std::lock_guard<std::mutex> lock(err_mtx);
                        if (!err_ptr) err_ptr = std::current_exception();
                    }
                }
                for (auto& w : workers) w.join();
                if (err_ptr) std::rethrow_exception(err_ptr);
            }
        }
    } else {
        for (int tag : large_items) {
            run_item(tag);
        }
        for (int tag : small_items) {
            run_item(tag);
        }
    }
}

inline ByteVec compress_tar_demux(precond::TarDemuxResult& tar_res, uint32_t& flags, bool enable_cdc) {
    std::vector<BucketPayload> comp_buckets;
    ByteVec meta_comp;
    uint64_t bucket_orig_sizes[precond::BUCKET_COUNT] = {0};
    bool store_pt = false;
    compress_tar_demux_core(tar_res, flags, enable_cdc, comp_buckets, meta_comp, bucket_orig_sizes, false, store_pt);

    uint32_t meta_sz = static_cast<uint32_t>(meta_comp.size());
    uint32_t meta_crc = fast_crc32_parallel(meta_comp.data(), meta_comp.size());
    BucketEntryV2 btable[precond::BUCKET_COUNT];
    size_t total_container_sz = TARDEMUX_V2_HDR_LEN + meta_comp.size();
    for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
        uint64_t bsz = comp_buckets[b].total_size();
        uint32_t bcrc = 0u;
        bcrc = fast_crc32_chunked(comp_buckets[b].prefix.data(), comp_buckets[b].prefix.size(), bcrc);
        bcrc = fast_crc32_chunked(comp_buckets[b].body.data(), comp_buckets[b].body.size(), bcrc);
        bcrc = fast_crc32_chunked(comp_buckets[b].suffix.data(), comp_buckets[b].suffix.size(), bcrc);
        btable[b] = BucketEntryV2{bucket_orig_sizes[b], bsz, bcrc, 0u};
        total_container_sz += static_cast<size_t>(bsz);
    }

    ByteVec container;
    container.reserve(total_container_sz);
    container.insert(container.end(), reinterpret_cast<const uint8_t*>(&meta_sz), reinterpret_cast<const uint8_t*>(&meta_sz) + 4);
    container.insert(container.end(), reinterpret_cast<const uint8_t*>(&meta_crc), reinterpret_cast<const uint8_t*>(&meta_crc) + 4);
    container.insert(container.end(), reinterpret_cast<const uint8_t*>(btable), reinterpret_cast<const uint8_t*>(btable) + 24 * precond::BUCKET_COUNT);
    container.insert(container.end(), meta_comp.begin(), meta_comp.end());
    ByteVec().swap(meta_comp);
    for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
        container.insert(container.end(), comp_buckets[b].prefix.begin(), comp_buckets[b].prefix.end());
        ByteVec().swap(comp_buckets[b].prefix);
        container.insert(container.end(), comp_buckets[b].body.begin(), comp_buckets[b].body.end());
        ByteVec().swap(comp_buckets[b].body);
        container.insert(container.end(), comp_buckets[b].suffix.begin(), comp_buckets[b].suffix.end());
        ByteVec().swap(comp_buckets[b].suffix);
    }
    return container;
}

inline void compress_tar_demux_to_file(precond::TarDemuxResult& tar_res, uint32_t& flags, bool enable_cdc, FILE* fp, uint64_t& comp_size_out, uint32_t* payload_crc_out = nullptr) {
    std::vector<BucketPayload> comp_buckets;
    ByteVec meta_comp;
    uint64_t bucket_orig_sizes[precond::BUCKET_COUNT] = {0};
    bool store_pt = false;
    compress_tar_demux_core(tar_res, flags, enable_cdc, comp_buckets, meta_comp, bucket_orig_sizes, true, store_pt);

    uint32_t meta_sz = static_cast<uint32_t>(meta_comp.size());
    uint32_t meta_crc = fast_crc32_parallel(meta_comp.data(), meta_comp.size());
    BucketEntryV2 btable[precond::BUCKET_COUNT];
    for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
        const bool is_pt = (b == precond::BUCKET_STORE && comp_buckets[b].passthrough_store);
        if (is_pt) {
            uint8_t pt_hdr[2] = {0, 8};
            uint32_t bcrc = static_cast<uint32_t>(::crc32(0u, pt_hdr, 2));
            uint32_t dcrc = fast_crc32_parallel(tar_res.buckets[b].data(), tar_res.buckets[b].size());
            bcrc = static_cast<uint32_t>(::crc32_combine(bcrc, dcrc, static_cast<z_off_t>(tar_res.buckets[b].size())));
            btable[b] = BucketEntryV2{bucket_orig_sizes[b], 2ULL + tar_res.buckets[b].size(), bcrc, 1u};
        } else {
            uint64_t bsz = static_cast<uint64_t>(comp_buckets[b].total_size());
            uint32_t bcrc = 0u;
            bcrc = fast_crc32_chunked(comp_buckets[b].prefix.data(), comp_buckets[b].prefix.size(), bcrc);
            bcrc = fast_crc32_chunked(comp_buckets[b].body.data(), comp_buckets[b].body.size(), bcrc);
            bcrc = fast_crc32_chunked(comp_buckets[b].suffix.data(), comp_buckets[b].suffix.size(), bcrc);
            btable[b] = BucketEntryV2{bucket_orig_sizes[b], bsz, bcrc, 0u};
        }
    }

    uint8_t hdr_buf[TARDEMUX_V2_HDR_LEN];
    std::memcpy(hdr_buf, &meta_sz, 4);
    std::memcpy(hdr_buf + 4, &meta_crc, 4);
    std::memcpy(hdr_buf + 8, btable, 24 * precond::BUCKET_COUNT);

    auto write_all = [&](const void* buf, size_t sz) {
        if (sz > 0 && std::fwrite(buf, 1, sz, fp) != sz) {
            throw std::runtime_error("Failed writing compressed demux payload to file");
        }
    };

    uint32_t combined_crc = static_cast<uint32_t>(::crc32(0u, hdr_buf, static_cast<uInt>(TARDEMUX_V2_HDR_LEN)));
    combined_crc = static_cast<uint32_t>(::crc32_combine(combined_crc, meta_crc, static_cast<z_off_t>(meta_sz)));
    for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
        if (btable[b].b_comp > 0) {
            combined_crc = static_cast<uint32_t>(::crc32_combine(combined_crc, btable[b].b_crc32, static_cast<z_off_t>(btable[b].b_comp)));
        }
    }

    uint64_t written = 0;
    write_all(hdr_buf, TARDEMUX_V2_HDR_LEN);
    written += TARDEMUX_V2_HDR_LEN;
    write_all(meta_comp.data(), meta_comp.size());
    written += meta_comp.size();
    ByteVec().swap(meta_comp);

    for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
        const bool is_pt = (b == precond::BUCKET_STORE && comp_buckets[b].passthrough_store);
        if (is_pt) {
            uint8_t pt_hdr[2] = {0, 8};
            write_all(pt_hdr, 2);
            write_all(tar_res.buckets[b].data(), tar_res.buckets[b].size());
            ByteVec().swap(tar_res.buckets[b]);
        } else {
            write_all(comp_buckets[b].prefix.data(), comp_buckets[b].prefix.size());
            ByteVec().swap(comp_buckets[b].prefix);
            write_all(comp_buckets[b].body.data(), comp_buckets[b].body.size());
            ByteVec().swap(comp_buckets[b].body);
            write_all(comp_buckets[b].suffix.data(), comp_buckets[b].suffix.size());
            ByteVec().swap(comp_buckets[b].suffix);
        }
        written += btable[b].b_comp;
    }
    comp_size_out = written;
    if (payload_crc_out) *payload_crc_out = combined_crc;
}

enum class UnifiedDecodeKind : uint8_t {
    BucketCrc,
    BucketDecode,
    PsfpDecode,
    WriteRawBatch
};

struct UnifiedDecodeTask {
    uint64_t weight = 0;
    uint64_t ram_bytes = 0;
    UnifiedDecodeKind kind = UnifiedDecodeKind::BucketDecode;
    int bucket = -1;
    size_t idx_begin = 0;
    size_t idx_end = 0;
    uint32_t seq = 0;

    bool operator<(const UnifiedDecodeTask& o) const {
        return (weight != o.weight) ? (weight < o.weight) : (seq > o.seq);
    }
};

struct UnifiedDecodePool {
    std::mutex mtx;
    std::condition_variable cv;
    std::priority_queue<UnifiedDecodeTask> pq;
    uint64_t ram_budget = 0;
    uint64_t ram_used = 0;
    size_t active_tasks = 0;
    uint32_t next_seq = 0;
    bool stop = false;
    std::exception_ptr err_ptr;

    void push_locked(UnifiedDecodeTask t) {
        t.seq = next_seq++;
        pq.push(t);
    }

    void seed(UnifiedDecodeTask t) {
        std::lock_guard<std::mutex> lk(mtx);
        push_locked(t);
    }

    bool pop_next(UnifiedDecodeTask& out) {
        std::unique_lock<std::mutex> lk(mtx);
        for (;;) {
            if (stop || (pq.empty() && active_tasks == 0)) return false;
            if (!pq.empty()) {
                std::vector<UnifiedDecodeTask> deferred;
                bool found = false;
                while (!pq.empty()) {
                    UnifiedDecodeTask cand = pq.top();
                    pq.pop();
                    const bool fits = (cand.ram_bytes == 0) ||
                                      (ram_used + cand.ram_bytes <= ram_budget) ||
                                      (active_tasks == 0);
                    if (fits) {
                        out = cand;
                        ram_used += cand.ram_bytes;
                        ++active_tasks;
                        found = true;
                        break;
                    }
                    deferred.push_back(cand);
                }
                for (auto& d : deferred) pq.push(d);
                if (found) return true;
            }
            cv.wait(lk);
        }
    }

    void record_error(std::exception_ptr ep) {
        std::lock_guard<std::mutex> lk(mtx);
        if (!err_ptr) err_ptr = ep;
        stop = true;
        cv.notify_all();
    }

    void finish_task(uint64_t release_bytes, const std::vector<UnifiedDecodeTask>& children = {}) {
        std::lock_guard<std::mutex> lk(mtx);
        if (release_bytes > 0) {
            ram_used = (ram_used >= release_bytes) ? (ram_used - release_bytes) : 0;
        }
        for (const auto& c : children) push_locked(c);
        --active_tasks;
        cv.notify_all();
    }

    template <typename Fn>
    void run(size_t num_workers, Fn&& fn) {
        if (num_workers < 1) num_workers = 1;
        auto worker_loop = [&]() {
            UnifiedDecodeTask t;
            while (pop_next(t)) {
                try {
                    fn(t);
                } catch (...) {
                    record_error(std::current_exception());
                    finish_task(0);
                }
            }
        };
        std::vector<std::thread> workers;
        workers.reserve(num_workers > 1 ? num_workers - 1 : 0);
        try {
            for (size_t wi = 1; wi < num_workers; ++wi) {
                workers.emplace_back(worker_loop);
            }
        } catch (...) {
            record_error(std::current_exception());
            for (auto& w : workers) if (w.joinable()) w.join();
            if (err_ptr) std::rethrow_exception(err_ptr);
            throw;
        }
        worker_loop();
        for (auto& w : workers) if (w.joinable()) w.join();
        if (err_ptr) std::rethrow_exception(err_ptr);
    }
};

inline void decode_tar_demux_parts(const uint8_t* data, size_t len, ByteVec& meta_stream, ByteVec buckets[precond::BUCKET_COUNT]) {
    uint32_t meta_sz = 0;
    uint32_t meta_crc = 0;
    BucketEntryV2 raw_btable[precond::BUCKET_COUNT];
    if (!read_tardemux_v2_header(data, len, meta_sz, meta_crc, raw_btable)) {
        throw std::runtime_error("TarDemux v2 header truncated or invalid");
    }
    size_t offset = TARDEMUX_V2_HDR_LEN;
    const uint8_t* meta_ptr = data + offset;
    offset += meta_sz;
    if (fast_crc32_parallel(meta_ptr, meta_sz) != meta_crc) {
        throw std::runtime_error("TarDemux v2 metadata CRC32 mismatch");
    }

    struct BucketDesc {
        uint64_t b_orig = 0;
        uint64_t b_sz = 0;
        uint32_t b_crc = 0;
        const uint8_t* b_ptr = nullptr;
    };
    BucketDesc bdesc[precond::BUCKET_COUNT];
    for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
        bdesc[b] = BucketDesc{raw_btable[b].b_orig, raw_btable[b].b_comp, raw_btable[b].b_crc32, data + offset};
        offset += static_cast<size_t>(raw_btable[b].b_comp);
        buckets[b].clear();
    }

    std::vector<int> work_items;
    work_items.reserve(precond::BUCKET_COUNT + 1);
    uint64_t meta_orig_est = static_cast<uint64_t>(meta_sz) * 4ULL;
    work_items.push_back(-1);
    for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
        if (bdesc[b].b_sz == 0 || bdesc[b].b_orig == 0) continue;
        work_items.push_back(b);
    }

    auto est_item_cost = [&](int tag) -> uint64_t {
        if (tag == -1) return meta_orig_est;
        const uint64_t orig = bdesc[tag].b_orig;
        if (tag == precond::BUCKET_STORE) return std::max<uint64_t>(1, orig / 4);
        uint8_t sub = 0;
        if (bdesc[tag].b_sz >= 2 && bdesc[tag].b_ptr[0] == 0) sub = bdesc[tag].b_ptr[1];
        if (sub == 12) return orig * 3ULL;
        if (sub == 11) return (orig * 5ULL) / 2ULL;
        return orig;
    };

    std::sort(work_items.begin(), work_items.end(), [&](int a, int b) {
        return est_item_cost(a) > est_item_cost(b);
    });

    auto run_item = [&](int tag) {
        if (tag == -1) {
            meta_stream = codecs::bsc_parallel_decompress(meta_ptr, meta_sz);
        } else {
            const uint8_t* ptr = bdesc[tag].b_ptr;
            const size_t sz = static_cast<size_t>(bdesc[tag].b_sz);
            const uint32_t exp_crc = bdesc[tag].b_crc;
            if (sz >= (1ULL << 20) && codecs::global_thread_limit() > 1) {
                auto crc_fut = std::async(std::launch::async, [ptr, sz]() {
                    return fast_crc32_parallel(ptr, sz);
                });
                ByteVec dec;
                try {
                    dec = decompress_bucket_payload(ptr, bdesc[tag].b_sz, bdesc[tag].b_orig);
                } catch (...) {
                    try { (void)crc_fut.get(); } catch (...) {}
                    throw;
                }
                if (crc_fut.get() != exp_crc) {
                    throw std::runtime_error("Corrupted bucket payload (CRC32 mismatch)");
                }
                buckets[tag] = std::move(dec);
            } else {
                if (fast_crc32_parallel(ptr, sz) != exp_crc) {
                    throw std::runtime_error("Corrupted bucket payload (CRC32 mismatch)");
                }
                buckets[tag] = decompress_bucket_payload(ptr, bdesc[tag].b_sz, bdesc[tag].b_orig);
            }
        }
    };

    if (work_items.size() >= 2 && codecs::global_thread_limit() > 1) {
        uint64_t dec_budget = codecs::compute_ram_budget();
        size_t cap_conc = std::min<size_t>(work_items.size(), static_cast<size_t>(std::max(1, codecs::global_thread_limit())));
        size_t max_conc = 0;
        uint64_t est_used = 0;
        for (size_t i = 0; i < cap_conc; ++i) {
            int tag = work_items[i];
            uint64_t s = (tag == -1) ? meta_orig_est : bdesc[tag].b_orig;
            uint64_t overhead = (tag == -1 || tag == precond::BUCKET_STORE || s < (4ULL << 20))
                ? (16ULL << 20) : (128ULL << 20);
            uint64_t r = s + overhead;
            if (max_conc > 0 && est_used + r > dec_budget) break;
            est_used += r;
            ++max_conc;
        }
        if (max_conc < 1) max_conc = 1;

        if (max_conc == 1) {
            for (int tag : work_items) run_item(tag);
        } else {
            std::atomic<size_t> next_idx{0};
            std::mutex err_mtx;
            std::exception_ptr err_ptr;
            auto worker_fn = [&]() {
                for (;;) {
                    size_t idx = next_idx.fetch_add(1, std::memory_order_relaxed);
                    if (idx >= work_items.size()) break;
                    try {
                        run_item(work_items[idx]);
                    } catch (...) {
                        std::lock_guard<std::mutex> lock(err_mtx);
                        if (!err_ptr) err_ptr = std::current_exception();
                    }
                }
            };
            std::vector<std::thread> workers;
            workers.reserve(max_conc - 1);
            for (size_t wi = 1; wi < max_conc; ++wi) {
                workers.emplace_back(worker_fn);
            }
            worker_fn();
            for (auto& w : workers) w.join();
            if (err_ptr) std::rethrow_exception(err_ptr);
        }
    } else {
        for (int tag : work_items) {
            run_item(tag);
        }
    }
}

inline ByteVec try_compress_tar_zip_demux(const uint8_t* transformed, size_t tr_len, const uint8_t* patch_meta, size_t pm_len) {
    if (!transformed || tr_len < 2ULL * 1024 * 1024 || !patch_meta || pm_len < 4) return ByteVec();
    uint32_t num_patches = 0;
    std::memcpy(&num_patches, patch_meta, 4);
    if (pm_len < 4 + static_cast<size_t>(num_patches) * sizeof(precond::ZipPatch)) return ByteVec();

    std::vector<precond::ZipPatch> patches(num_patches);
    if (num_patches > 0) {
        std::memcpy(patches.data(), patch_meta + 4, static_cast<size_t>(num_patches) * sizeof(precond::ZipPatch));
    }

    precond::TarDemuxResult sub_res;
    sub_res.applied = true;
    sub_res.orig_size = tr_len;
    sub_res.meta_stream.reserve(tr_len / 64 + 1024);

    auto emit_raw = [&](const uint8_t* ptr, size_t len) {
        if (len == 0) return;
        sub_res.meta_stream.push_back(precond::OP_RAW_CHUNK);
        uint32_t clen = static_cast<uint32_t>(len);
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&clen);
        sub_res.meta_stream.insert(sub_res.meta_stream.end(), p, p + 4);
        sub_res.meta_stream.insert(sub_res.meta_stream.end(), ptr, ptr + len);
    };

    size_t tr_cursor = 0;
    uint64_t prev_orig_off = 0;
    for (uint32_t i = 0; i < num_patches; ++i) {
        const auto& p = patches[i];
        if (p.orig_comp_off < prev_orig_off) return ByteVec();
        size_t gap_len = static_cast<size_t>(p.orig_comp_off - prev_orig_off);
        if (tr_cursor + gap_len > tr_len) return ByteVec();
        emit_raw(transformed + tr_cursor, gap_len);
        tr_cursor += gap_len;

        if (tr_cursor + p.uncomp_len > tr_len) return ByteVec();
        if (p.uncomp_len >= 65536 && precond::tar_check_header(transformed + tr_cursor)) {
            size_t saved_meta_sz = sub_res.meta_stream.size();
            size_t saved_bsz[precond::BUCKET_COUNT];
            for (int b = 0; b < precond::BUCKET_COUNT; ++b) saved_bsz[b] = sub_res.buckets[b].size();

            if (!precond::demux_tar_span(transformed + tr_cursor, p.uncomp_len, sub_res.meta_stream, sub_res.buckets)) {
                sub_res.meta_stream.resize(saved_meta_sz);
                for (int b = 0; b < precond::BUCKET_COUNT; ++b) sub_res.buckets[b].resize(saved_bsz[b]);
                emit_raw(transformed + tr_cursor, p.uncomp_len);
            }
        } else {
            emit_raw(transformed + tr_cursor, p.uncomp_len);
        }
        tr_cursor += p.uncomp_len;
        prev_orig_off = p.orig_comp_off + p.orig_comp_len;
    }
    if (tr_cursor < tr_len) {
        emit_raw(transformed + tr_cursor, tr_len - tr_cursor);
    }

    if (sub_res.buckets[precond::BUCKET_TEXT].size() < 2ULL * 1024 * 1024) {
        return ByteVec();
    }

    uint32_t dummy_flags = 0;
    ByteVec inner = compress_tar_demux(sub_res, dummy_flags, false);
    ByteVec out;
    out.reserve(12 + inner.size());
    out.insert(out.end(), {'P', 'T', 'Z', 'D'});
    uint64_t orig_tr = static_cast<uint64_t>(tr_len);
    const uint8_t* po = reinterpret_cast<const uint8_t*>(&orig_tr);
    out.insert(out.end(), po, po + 8);
    out.insert(out.end(), inner.begin(), inner.end());
    return out;
}

inline ByteVec decompress_tar_zip_demux(const uint8_t* src, size_t len) {
    if (len < 12 || std::memcmp(src, "PTZD", 4) != 0) {
        throw std::runtime_error("Invalid PTZD container");
    }
    uint64_t orig_tr = 0;
    std::memcpy(&orig_tr, src + 4, 8);
    ByteVec meta_stream;
    ByteVec buckets[precond::BUCKET_COUNT];
    decode_tar_demux_parts(src + 12, len - 12, meta_stream, buckets);
    ByteVec out;
    if (!precond::tar_demux_decode(meta_stream.data(), meta_stream.size(), buckets, orig_tr, out)) {
        throw std::runtime_error("PTZD tar_demux_decode failed");
    }
    return out;
}

inline void emit_raw_op(ByteVec& meta, const uint8_t* ptr, size_t len) {
    if (len == 0) return;
    meta.push_back(precond::OP_RAW_CHUNK);
    uint32_t clen = (uint32_t)len;
    const uint8_t* p = (const uint8_t*)&clen;
    meta.insert(meta.end(), p, p + 4);
    meta.insert(meta.end(), ptr, ptr + len);
}

constexpr uint8_t ENTRY_PSFP_BIT = 0x80u;

struct DirectFileKey {
#ifdef _WIN32
    std::wstring win_path;
#else
    fs::path fpath;
#endif
    std::string rel_str;
    std::string lower_ext;
    int ext_rank = 0;
    uint64_t fsize = 0;
    uint64_t pdir_hdr_off = 0;
    precond::TarBucketId b_id = precond::BUCKET_BINARY;
    size_t bucket_off = 0;
    uint64_t src_offset = 0;
    bool is_virtual = false;
    bool is_psfp = false;
    ByteVec psfp_data;
    std::vector<uint8_t> cached_data;
    bool is_zip_entry = false;
    uint16_t zip_method = 0;
    uint64_t zip_data_off = 0;
    uint64_t zip_comp_size = 0;
    uint32_t zip_crc32 = 0;
    uint64_t simhash = 0;
    bool has_simhash = false;
};

inline void sort_direct_file_keys(std::vector<DirectFileKey>& files) {
    auto basename_stem = [](const std::string& rel) -> std::string_view {
        size_t slash = rel.find_last_of("/\\");
        size_t start = (slash == std::string::npos) ? 0 : slash + 1;
        size_t dot = rel.find_last_of('.');
        size_t end = (dot != std::string::npos && dot > start) ? dot : rel.size();
        return std::string_view(rel.data() + start, end - start);
    };
    auto dirname_tail = [](const std::string& rel) -> std::string_view {
        size_t slash = rel.find_last_of("/\\");
        if (slash == std::string::npos || slash == 0) return std::string_view();
        size_t prev = rel.find_last_of("/\\", slash - 1);
        size_t start = (prev == std::string::npos) ? 0 : prev + 1;
        return std::string_view(rel.data() + start, slash - start);
    };
    std::sort(files.begin(), files.end(), [&](const DirectFileKey& a, const DirectFileKey& b) {
        if (a.ext_rank != b.ext_rank) return a.ext_rank < b.ext_rank;
        if (a.lower_ext != b.lower_ext) return a.lower_ext < b.lower_ext;
        std::string_view sa = basename_stem(a.rel_str);
        std::string_view sb = basename_stem(b.rel_str);
        if (sa != sb) return sa < sb;
        if (a.fsize != b.fsize) return a.fsize < b.fsize;
        std::string_view da = dirname_tail(a.rel_str);
        std::string_view db = dirname_tail(b.rel_str);
        if (da != db) return da < db;
        return a.rel_str < b.rel_str;
    });

    for (auto& fk : files) {
        if (fk.rel_str.size() > 65535) throw std::runtime_error("File path too long");
    }
}

inline void walk_and_sort_directory(
    const fs::path& root_dir,
    std::vector<DirectFileKey>& files,
    uint64_t& total_data_bytes)
{
    files.clear();
    total_data_bytes = 0;
#ifdef _WIN32
    std::wstring root_w = win_long_path(root_dir);
    if (root_w.size() >= 2 && root_w[1] == L':' && root_w.rfind(L"\\\\?\\", 0) != 0) {
        root_w = L"\\\\?\\" + root_w;
    }
    if (!root_w.empty() && root_w.back() != L'\\' && root_w.back() != L'/') root_w.push_back(L'\\');
    struct WalkFrame { std::wstring dir_w; std::string rel_pref; };
    std::vector<WalkFrame> stack;
    stack.push_back(WalkFrame{root_w, ""});
    while (!stack.empty()) {
        WalkFrame wf = std::move(stack.back());
        stack.pop_back();
        std::wstring pat = wf.dir_w + L"*";
        WIN32_FIND_DATAW fd;
        HANDLE hFind = FindFirstFileExW(pat.c_str(), FindExInfoBasic, &fd, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
        if (hFind == INVALID_HANDLE_VALUE) continue;
        do {
            const wchar_t* nm = fd.cFileName;
            if (nm[0] == L'.' && (nm[1] == L'\0' || (nm[1] == L'.' && nm[2] == L'\0'))) continue;
            std::string utf8_name = win_wide_to_utf8(nm);
            std::string rel = wf.rel_pref.empty() ? utf8_name : (wf.rel_pref + "/" + utf8_name);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if ((fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) continue;
                stack.push_back(WalkFrame{wf.dir_w + nm + L"\\", std::move(rel)});
            } else {
                uint64_t fsize = (static_cast<uint64_t>(fd.nFileSizeHigh) << 32) | static_cast<uint64_t>(fd.nFileSizeLow);
                std::string lext = lower_ext_of(rel);
                int erank = ext_cluster_rank(lext);
                DirectFileKey dfk;
                dfk.win_path = wf.dir_w + nm;
                dfk.rel_str = std::move(rel);
                dfk.lower_ext = std::move(lext);
                dfk.ext_rank = erank;
                dfk.fsize = fsize;
                files.push_back(std::move(dfk));
                total_data_bytes += fsize;
            }
        } while (FindNextFileW(hFind, &fd));
        FindClose(hFind);
    }
#else
    for (auto& p : fs::recursive_directory_iterator(root_dir)) {
        if (p.is_regular_file()) {
            fs::path fpath = p.path();
            std::string rel_str = fs::relative(fpath, root_dir).generic_string();
            uint64_t fsize = prism_file_size(fpath);
            std::string lext = lower_ext_of(rel_str);
            int erank = ext_cluster_rank(lext);
            DirectFileKey dfk;
            dfk.fpath = std::move(fpath);
            dfk.rel_str = std::move(rel_str);
            dfk.lower_ext = std::move(lext);
            dfk.ext_rank = erank;
            dfk.fsize = fsize;
            files.push_back(std::move(dfk));
            total_data_bytes += fsize;
        }
    }
#endif

    sort_direct_file_keys(files);
}

inline precond::TarDemuxResult pack_files_slice_to_tar_demux(
    std::vector<DirectFileKey>& files,
    size_t s_idx,
    size_t e_idx,
    uint64_t& pdir_size_out,
    bool emit_pack_prog,
    uint64_t global_total_bytes,
    std::atomic<uint64_t>& global_packed_bytes,
    int max_io_threads = 0,
    const uint8_t* zip_mmap_base = nullptr,
    size_t zip_mmap_size = 0)
{
    size_t n_files = e_idx - s_idx;
    size_t total_size = 8;
    uint64_t slice_data_bytes = 0;
    for (size_t i = s_idx; i < e_idx; ++i) {
        auto& fk = files[i];
        slice_data_bytes += fk.fsize;
        fk.pdir_hdr_off = total_size;
        uint64_t data_off = total_size + 2 + fk.rel_str.size() + 8;
        total_size = static_cast<size_t>(data_off + fk.fsize);
    }
    pdir_size_out = static_cast<uint64_t>(total_size);

    int io_limit = (max_io_threads > 0) ? max_io_threads : std::min(codecs::worker_thread_limit(), 8);
    if (io_limit < 1) io_limit = 1;

    // Pass 1: tiered 16 KB -> 256 KB probing + prefix caching (single handle open or single ZIP inflate)
    {
        std::atomic<uint64_t> cached_bytes{0};
        std::atomic<bool> pass1_err{false};
        std::string pass1_err_msg;
        const uint64_t cache_cap = std::min<uint64_t>(768ULL << 20, codecs::compute_ram_budget() / 3ULL);
        const bool is_zip_mode = (zip_mmap_base != nullptr);
        codecs::ThreadBorrow tb(io_limit);
        #pragma omp parallel for num_threads(tb.total()) schedule(dynamic, 4) if(tb.total() > 1 && (is_zip_mode ? n_files >= 2 : n_files >= 16))
        for (int k = 0; k < static_cast<int>(n_files); ++k) {
            if (pass1_err.load(std::memory_order_relaxed)) continue;
            auto& fk = files[s_idx + static_cast<size_t>(k)];
            if (fk.is_virtual && fk.rel_str == "__prism_split_manifest__.tsv") {
                fk.b_id = precond::BUCKET_TEXT;
                continue;
            }
            if (fk.fsize == 0) {
                if (fk.is_zip_entry && zip_mmap_base != nullptr) {
                    size_t zw = 0;
                    std::string zerr;
                    if (fk.zip_data_off > zip_mmap_size || fk.zip_comp_size > zip_mmap_size - fk.zip_data_off ||
                        !repack::zip_inflate_entry(zip_mmap_base + fk.zip_data_off, fk.zip_comp_size, fk.zip_method, nullptr, 0, zw, true, fk.zip_crc32, 0, zerr)) {
                        #pragma omp critical
                        {
                            if (!pass1_err.exchange(true)) pass1_err_msg = zerr.empty() ? ("Corrupt empty ZIP entry: " + fk.rel_str) : zerr;
                        }
                    }
                }
                fk.b_id = precond::BUCKET_BINARY;
                continue;
            }
            const size_t full_probe_cap = static_cast<size_t>(std::min<uint64_t>(fk.fsize, 262144ULL));
            const size_t tier1_cap = (fk.fsize > 262144ULL) ? 16384ULL : full_probe_cap;
            std::vector<uint8_t> probe;
            size_t got_total = 0;
            bool decided = false;
            bool full_zip_cached = false;
            precond::TarBucketId b_id = precond::BUCKET_BINARY;

            auto try_fast_tier1 = [&](const uint8_t* fdata, size_t plen, uint64_t fsize, precond::TarBucketId& out_id) -> bool {
                auto exec_t = precond::detect_executable(fdata, plen);
                if (exec_t == precond::EXEC_X86) { out_id = precond::BUCKET_EXEC_X86; return true; }
                if (exec_t == precond::EXEC_SPARC || exec_t == precond::EXEC_ARM64) { out_id = precond::BUCKET_EXEC_SPARC; return true; }
                if ((plen >= 4 && fdata[0] == 'P' && fdata[1] == 'K' && fdata[2] == 3 && fdata[3] == 4) ||
                    (plen >= 18 && fdata[0] == 0x1F && fdata[1] == 0x8B && fdata[2] == 0x08) ||
                    (plen >= 8 && fdata[0] == 0x89 && fdata[1] == 'P' && fdata[2] == 'N' && fdata[3] == 'G') ||
                    (plen >= 5 && fdata[0] == '%' && fdata[1] == 'P' && fdata[2] == 'D' && fdata[3] == 'F' && fdata[4] == '-')) {
                    out_id = precond::BUCKET_TAR_ARCHIVE;
                    return true;
                }
                if (plen >= 12 &&
                    ((fdata[0] == 'F' && fdata[1] == 'S' && fdata[2] == 'B' && fdata[3] == '5') ||
                     (fdata[0] == 'O' && fdata[1] == 'g' && fdata[2] == 'g' && fdata[3] == 'S') ||
                     (fdata[0] == 'f' && fdata[1] == 'L' && fdata[2] == 'a' && fdata[3] == 'C') ||
                     (fdata[0] == 'I' && fdata[1] == 'D' && fdata[2] == '3') ||
                     (fdata[0] == 0xFF && fdata[1] == 0xD8 && fdata[2] == 0xFF) ||
                     (fdata[0] == '7' && fdata[1] == 'z' && fdata[2] == 0xBC && fdata[3] == 0xAF) ||
                     (fdata[0] == 'R' && fdata[1] == 'a' && fdata[2] == 'r' && fdata[3] == '!') ||
                     (fdata[0] == 0x28 && fdata[1] == 0xB5 && fdata[2] == 0x2F && fdata[3] == 0xFD) ||
                     (fdata[0] == 0xFD && fdata[1] == '7' && fdata[2] == 'z' && fdata[3] == 'X' && fdata[4] == 'Z') ||
                     (fdata[0] == 'w' && fdata[1] == 'O' && fdata[2] == 'F' && fdata[3] == '2') ||
                     (fdata[0] == 'w' && fdata[1] == 'O' && fdata[2] == 'F' && fdata[3] == 'F') ||
                     (fdata[0] == 'B' && fdata[1] == 'Z' && fdata[2] == 'h') ||
                     (fdata[0] == 0x04 && fdata[1] == 0x22 && fdata[2] == 0x4D && fdata[3] == 0x18) ||
                     (std::memcmp(fdata, "\xABKTX 20", 7) == 0) ||
                     (fdata[4] == 'f' && fdata[5] == 't' && fdata[6] == 'y' && fdata[7] == 'p') ||
                     (fdata[0] == 'R' && fdata[1] == 'I' && fdata[2] == 'F' && fdata[3] == 'F' && fdata[8] == 'W' && fdata[9] == 'E' && fdata[10] == 'B' && fdata[11] == 'P'))) {
                    out_id = precond::BUCKET_STORE;
                    return true;
                }
                if ((fsize >= 16384 + 44 && plen >= 12 && std::memcmp(fdata, "RIFF", 4) == 0 && std::memcmp(fdata + 8, "WAVE", 4) == 0) ||
                    (fsize >= 16384 + 54 && plen >= 2 && fdata[0] == 'B' && fdata[1] == 'M')) {
                    out_id = precond::BUCKET_STRIDE;
                    return true;
                }
                return false;
            };

            if (fk.is_virtual) {
                got_total = std::min<size_t>(fk.cached_data.size(), full_probe_cap);
                if (got_total > 0) {
                    probe.assign(fk.cached_data.begin(), fk.cached_data.begin() + static_cast<std::ptrdiff_t>(got_total));
                    if (fk.fsize > 262144ULL) {
                        decided = try_fast_tier1(probe.data(), std::min<size_t>(got_total, tier1_cap), fk.fsize, b_id);
                    }
                }
            } else if (fk.is_zip_entry && zip_mmap_base != nullptr) {
                if (fk.zip_data_off > zip_mmap_size || fk.zip_comp_size > zip_mmap_size - fk.zip_data_off) {
                    #pragma omp critical
                    {
                        if (!pass1_err.exchange(true)) pass1_err_msg = "ZIP entry out of bounds: " + fk.rel_str;
                    }
                    continue;
                }
                const uint8_t* zsrc = zip_mmap_base + fk.zip_data_off;
                constexpr uint64_t FULL_CACHE_ENTRY_CAP = 16ULL << 20;
                bool reserve_full = false;
                if (fk.fsize <= FULL_CACHE_ENTRY_CAP) {
                    uint64_t cur = cached_bytes.load(std::memory_order_relaxed);
                    if (cur + fk.fsize <= cache_cap &&
                        cached_bytes.fetch_add(fk.fsize, std::memory_order_relaxed) + fk.fsize <= cache_cap) {
                        reserve_full = true;
                    }
                }
                if (reserve_full) {
                    // Single-pass inflate + CRC-32 verify directly into cached buffer (1.00x inflate work!)
                    probe.resize(static_cast<size_t>(fk.fsize));
                    std::string zerr;
                    if (!repack::zip_inflate_entry(zsrc, fk.zip_comp_size, fk.zip_method, probe.data(), probe.size(), got_total, true, fk.zip_crc32, fk.fsize, zerr)) {
                        #pragma omp critical
                        {
                            if (!pass1_err.exchange(true)) pass1_err_msg = "Failed to inflate " + fk.rel_str + ": " + zerr;
                        }
                        continue;
                    }
                    full_zip_cached = true;
                    if (fk.fsize > 262144ULL && got_total > 0) {
                        decided = try_fast_tier1(probe.data(), std::min<size_t>(got_total, tier1_cap), fk.fsize, b_id);
                    }
                } else {
                    probe.resize(tier1_cap);
                    std::string zerr;
                    if (!repack::zip_inflate_entry(zsrc, fk.zip_comp_size, fk.zip_method, probe.data(), tier1_cap, got_total, false, fk.zip_crc32, fk.fsize, zerr)) {
                        #pragma omp critical
                        {
                            if (!pass1_err.exchange(true)) pass1_err_msg = "Failed to probe " + fk.rel_str + ": " + zerr;
                        }
                        continue;
                    }
                    if (fk.fsize > 262144ULL && got_total > 0) {
                        decided = try_fast_tier1(probe.data(), got_total, fk.fsize, b_id);
                    }
                    if (!decided && got_total == tier1_cap && full_probe_cap > tier1_cap) {
                        probe.resize(full_probe_cap);
                        if (!repack::zip_inflate_entry(zsrc, fk.zip_comp_size, fk.zip_method, probe.data(), full_probe_cap, got_total, false, fk.zip_crc32, fk.fsize, zerr)) {
                            #pragma omp critical
                            {
                                if (!pass1_err.exchange(true)) pass1_err_msg = "Failed to probe " + fk.rel_str + ": " + zerr;
                            }
                            continue;
                        }
                    }
                }
            } else {
            probe.resize(tier1_cap);
#ifdef _WIN32
            HANDLE h = CreateFileW(fk.win_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
            if (h != INVALID_HANDLE_VALUE) {
                if (fk.src_offset > 0) {
                    LARGE_INTEGER li_off{};
                    li_off.QuadPart = static_cast<LONGLONG>(fk.src_offset);
                    SetFilePointerEx(h, li_off, nullptr, FILE_BEGIN);
                }
                while (got_total < tier1_cap) {
                    DWORD got = 0;
                    if (!ReadFile(h, probe.data() + got_total, static_cast<DWORD>(tier1_cap - got_total), &got, nullptr) || got == 0) break;
                    got_total += static_cast<size_t>(got);
                }
                if (fk.fsize > 262144ULL && got_total > 0) {
                    decided = try_fast_tier1(probe.data(), got_total, fk.fsize, b_id);
                }
                if (!decided && got_total == tier1_cap && full_probe_cap > tier1_cap) {
                    probe.resize(full_probe_cap);
                    while (got_total < full_probe_cap) {
                        DWORD got = 0;
                        if (!ReadFile(h, probe.data() + got_total, static_cast<DWORD>(full_probe_cap - got_total), &got, nullptr) || got == 0) break;
                        got_total += static_cast<size_t>(got);
                    }
                }
                CloseHandle(h);
            }
#else
            FILE* fp = prism_fopen(fk.fpath, "rb");
            if (fp) {
                if (fk.src_offset > 0) {
                    fseeko(fp, static_cast<off_t>(fk.src_offset), SEEK_SET);
                }
                got_total = std::fread(probe.data(), 1, tier1_cap, fp);
                if (fk.fsize > 262144ULL && got_total > 0) {
                    decided = try_fast_tier1(probe.data(), got_total, fk.fsize, b_id);
                }
                if (!decided && got_total == tier1_cap && full_probe_cap > tier1_cap) {
                    probe.resize(full_probe_cap);
                    got_total += std::fread(probe.data() + got_total, 1, full_probe_cap - got_total, fp);
                }
                std::fclose(fp);
            }
#endif
            }
            if (!decided) {
                const uint8_t* fdata = probe.data();
                const size_t plen = std::min(got_total, full_probe_cap);
                const uint64_t fsize = fk.fsize;

                auto exec_t = precond::detect_executable(fdata, plen);
                if (exec_t == precond::EXEC_X86) {
                    b_id = precond::BUCKET_EXEC_X86;
                } else if (exec_t == precond::EXEC_SPARC || exec_t == precond::EXEC_ARM64) {
                    b_id = precond::BUCKET_EXEC_SPARC;
                } else if ((fsize >= 1024 && (fsize % 512) == 0 && precond::tar_check_header(fdata) && precond::has_embedded_zip(fdata, plen)) ||
                           (plen >= 4 && fdata[0] == 'P' && fdata[1] == 'K' && fdata[2] == 3 && fdata[3] == 4) ||
                           (plen >= 18 && fdata[0] == 0x1F && fdata[1] == 0x8B && fdata[2] == 0x08) ||
                           (plen >= 8 && fdata[0] == 0x89 && fdata[1] == 'P' && fdata[2] == 'N' && fdata[3] == 'G') ||
                           (plen >= 5 && fdata[0] == '%' && fdata[1] == 'P' && fdata[2] == 'D' && fdata[3] == 'F' && fdata[4] == '-')) {
                    b_id = precond::BUCKET_TAR_ARCHIVE;
                } else if (precond::is_incompressible_file(fdata, plen)) {
                    b_id = precond::BUCKET_STORE;
                } else if ((fsize >= 16384 + 44 && plen >= 12 && std::memcmp(fdata, "RIFF", 4) == 0 && std::memcmp(fdata + 8, "WAVE", 4) == 0) ||
                           (fsize >= 16384 + 54 && plen >= 2 && fdata[0] == 'B' && fdata[1] == 'M') ||
                           (fsize >= 65536 && precond::detect_rgba_channels(fdata, plen) != 0) ||
                           precond::has_beneficial_stride(fdata, plen)) {
                    b_id = precond::BUCKET_STRIDE;
                } else {
                    size_t check_len = std::min<size_t>(plen, 8192);
                    size_t printable = precond::count_printable_text(fdata, check_len);
                    if (check_len > 0 && (double)printable / check_len >= 0.78) {
                        b_id = precond::BUCKET_TEXT;
                    } else if (!g_fast_mode && fsize >= 262144 &&
                               !(plen >= 4 && ((fdata[0] == 0 && fdata[1] == 1 && fdata[2] == 0 && fdata[3] == 0) ||
                                               std::memcmp(fdata, "OTTO", 4) == 0 ||
                                               std::memcmp(fdata, "ttcf", 4) == 0 ||
                                               std::memcmp(fdata, "DDS ", 4) == 0 ||
                                               std::memcmp(fdata, "dex\n", 4) == 0 ||
                                               std::memcmp(fdata, "PAR1", 4) == 0)) &&
                               !(plen >= 16 && std::memcmp(fdata, "SQLite format 3", 16) == 0) &&
                               !codecs::should_use_lzma2_for_binary(fdata, plen)) {
                        b_id = precond::BUCKET_BINARY_BWT;
                    } else {
                        b_id = precond::BUCKET_BINARY;
                    }
                }
            }
            fk.b_id = b_id;
            if (b_id != precond::BUCKET_STORE && got_total >= 256) {
                int acc[64] = {0};
                const size_t cap = std::min<size_t>(got_total, 65536);
                const uint8_t* pdata = probe.data();
                for (size_t i = 0; i + 4 <= cap; i += 8) {
                    uint32_t v;
                    std::memcpy(&v, pdata + i, 4);
                    uint64_t h = static_cast<uint64_t>(v) * 0x9E3779B97F4A7C15ULL;
                    h ^= h >> 30;
                    h *= 0xBF58476D1CE4E5B9ULL;
                    h ^= h >> 27;
                    for (int b = 0; b < 64; ++b) {
                        acc[b] += ((h >> b) & 1ULL) ? 1 : -1;
                    }
                }
                uint64_t sh = 0;
                for (int b = 0; b < 64; ++b) {
                    if (acc[b] > 0) sh |= (1ULL << b);
                }
                fk.simhash = sh;
                fk.has_simhash = true;
            }
            if (full_zip_cached) {
                fk.cached_data = std::move(probe);
            } else if (!fk.is_virtual && !fk.is_zip_entry && got_total > 0 && got_total <= fk.fsize) {
                uint64_t cur = cached_bytes.load(std::memory_order_relaxed);
                if (cur + got_total <= cache_cap &&
                    cached_bytes.fetch_add(got_total, std::memory_order_relaxed) + got_total <= cache_cap) {
                    probe.resize(got_total);
                    fk.cached_data = std::move(probe);
                }
            }
        }
        if (pass1_err.load(std::memory_order_relaxed)) {
            throw std::runtime_error(pass1_err_msg);
        }
        if (n_files > 1) {
            auto basename_stem = [](const std::string& rel) -> std::string_view {
                size_t slash = rel.find_last_of("/\\");
                size_t start = (slash == std::string::npos) ? 0 : slash + 1;
                size_t dot = rel.find_last_of('.');
                size_t end = (dot != std::string::npos && dot > start) ? dot : rel.size();
                return std::string_view(rel.data() + start, end - start);
            };
            auto dirname_tail = [](const std::string& rel) -> std::string_view {
                size_t slash = rel.find_last_of("/\\");
                if (slash == std::string::npos || slash == 0) return {};
                size_t prev = rel.find_last_of("/\\", slash - 1);
                size_t start = (prev == std::string::npos) ? 0 : prev + 1;
                return std::string_view(rel.data() + start, slash - start);
            };
            std::stable_sort(files.begin() + static_cast<std::ptrdiff_t>(s_idx),
                             files.begin() + static_cast<std::ptrdiff_t>(e_idx),
                             [&](const DirectFileKey& a, const DirectFileKey& b) {
                if (a.ext_rank != b.ext_rank) return a.ext_rank < b.ext_rank;
                if (a.lower_ext != b.lower_ext) return a.lower_ext < b.lower_ext;
                std::string_view sa = basename_stem(a.rel_str);
                std::string_view sb = basename_stem(b.rel_str);
                if (sa != sb) return sa < sb;
                if (a.fsize != b.fsize) return a.fsize < b.fsize;
                if (a.has_simhash != b.has_simhash) return a.has_simhash > b.has_simhash;
                if (a.has_simhash && a.simhash != b.simhash) return a.simhash < b.simhash;
                std::string_view da = dirname_tail(a.rel_str);
                std::string_view db = dirname_tail(b.rel_str);
                if (da != db) return da < db;
                return a.rel_str < b.rel_str;
            });
        }
    }

    // Pass 1b: parallel per-file PSFP preconditioning in directory archives (L5+, non-fast)
    if (!g_fast_mode && codecs::g_comp_level >= 5) {
        std::vector<size_t> psfp_candidates;
        for (size_t i = s_idx; i < e_idx; ++i) {
            const auto& fk = files[i];
            if (fk.is_virtual || fk.fsize == 0) continue;
            const bool is_png = (codecs::g_comp_level >= 7 && fk.lower_ext == ".png" &&
                                 fk.fsize >= 65536 && fk.fsize <= (32ULL << 20));
            const bool is_pe  = ((fk.lower_ext == ".dll" || fk.lower_ext == ".exe" || fk.lower_ext == ".node") &&
                                 fk.fsize >= 32768 && fk.fsize <= (4ULL << 20));
            if (is_png || is_pe) {
                psfp_candidates.push_back(i);
            }
        }
        if (!psfp_candidates.empty()) {
            std::sort(psfp_candidates.begin(), psfp_candidates.end(), [&](size_t a, size_t b) {
                return files[a].fsize > files[b].fsize;
            });
            codecs::ThreadBorrow tb(std::max(1, codecs::worker_thread_limit()));
            #pragma omp parallel for num_threads(tb.total()) schedule(dynamic, 1) if(tb.total() > 1 && psfp_candidates.size() > 1)
            for (int ci = 0; ci < static_cast<int>(psfp_candidates.size()); ++ci) {
                auto& fk = files[psfp_candidates[static_cast<size_t>(ci)]];
                const size_t want = static_cast<size_t>(fk.fsize);
                std::vector<uint8_t> raw_buf;
                const uint8_t* raw_ptr = nullptr;
                if (fk.cached_data.size() == want) {
                    raw_ptr = fk.cached_data.data();
                } else {
                    raw_buf.resize(want);
                    bool read_ok = true;
                    if (fk.is_zip_entry && zip_mmap_base != nullptr) {
                        size_t got_total = 0;
                        std::string zerr;
                        read_ok = (fk.zip_data_off <= zip_mmap_size && fk.zip_comp_size <= zip_mmap_size - fk.zip_data_off) &&
                                  repack::zip_inflate_entry(
                                      zip_mmap_base + fk.zip_data_off, fk.zip_comp_size, fk.zip_method,
                                      raw_buf.data(), want, got_total, true, fk.zip_crc32, fk.fsize, zerr);
                        if (got_total != want) read_ok = false;
                    } else {
#ifdef _WIN32
                        HANDLE h = CreateFileW(fk.win_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                        if (h == INVALID_HANDLE_VALUE) {
                            read_ok = false;
                        } else {
                            if (fk.src_offset > 0) {
                                LARGE_INTEGER li;
                                li.QuadPart = static_cast<LONGLONG>(fk.src_offset);
                                if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) read_ok = false;
                            }
                            size_t got_total = 0;
                            while (read_ok && got_total < want) {
                                DWORD chunk = static_cast<DWORD>(std::min<size_t>(want - got_total, 64ULL * 1024 * 1024));
                                DWORD got = 0;
                                if (!ReadFile(h, raw_buf.data() + got_total, chunk, &got, nullptr) || got == 0) {
                                    read_ok = false;
                                    break;
                                }
                                got_total += static_cast<size_t>(got);
                            }
                            CloseHandle(h);
                        }
#else
                        FILE* fp = prism_fopen(fk.fpath, "rb");
                        if (!fp) {
                            read_ok = false;
                        } else {
                            if (fk.src_offset > 0) fseeko(fp, static_cast<off_t>(fk.src_offset), SEEK_SET);
                            size_t got = std::fread(raw_buf.data(), 1, want, fp);
                            read_ok = (got == want);
                            std::fclose(fp);
                        }
#endif
                    }
                    if (!read_ok) continue;
                    raw_ptr = raw_buf.data();
                }

                precond_fmt::SfpResult sfp;
                precond::TarBucketId target_b = fk.b_id;
                if (fk.lower_ext == ".png") {
                    if (want >= 65536 && std::memcmp(raw_ptr, "\x89PNG\r\n\x1a\n", 8) == 0) {
                        sfp = precond_fmt::encode_png_preflate(raw_ptr, want);
                        target_b = precond::BUCKET_BINARY;
                    }
                } else {
                    if (want >= 32768 && raw_ptr[0] == 'M' && raw_ptr[1] == 'Z') {
                        sfp = precond_fmt::encode_pe_split(raw_ptr, want, false);
                        target_b = precond::BUCKET_BINARY;
                    }
                }

                if (sfp.applied && !sfp.data.empty()) {
                    fk.psfp_data.clear();
                    fk.psfp_data.reserve(1 + sfp.data.size());
                    fk.psfp_data.push_back(sfp.fmt_id);
                    fk.psfp_data.insert(fk.psfp_data.end(), sfp.data.begin(), sfp.data.end());
                    ByteVec().swap(sfp.data);
                    std::vector<uint8_t>().swap(fk.cached_data);
                    fk.is_psfp = true;
                    fk.b_id = target_b;
                }
            }
        }
    }

    precond::TarDemuxResult res;
    res.applied = true;
    res.orig_size = total_size;

    size_t bucket_totals[precond::BUCKET_COUNT] = {0};
    uint64_t png_psfp_bytes = 0;
    for (size_t i = s_idx; i < e_idx; ++i) {
        auto& fk = files[i];
        const uint64_t stored_sz = fk.is_psfp ? static_cast<uint64_t>(fk.psfp_data.size()) : fk.fsize;
        if (fk.is_psfp && fk.b_id == precond::BUCKET_BINARY && !fk.psfp_data.empty() && fk.psfp_data[0] == precond_fmt::FMT_PNG_PREFLATE) {
            png_psfp_bytes += stored_sz;
        }
        fk.bucket_off = bucket_totals[fk.b_id];
        bucket_totals[fk.b_id] += static_cast<size_t>(stored_sz);
    }
    res.png_psfp_dominant = (bucket_totals[precond::BUCKET_BINARY] > 0 && png_psfp_bytes * 100ULL >= bucket_totals[precond::BUCKET_BINARY] * 85ULL);
    for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
        if (bucket_totals[b] > 0) res.buckets[b].resize(bucket_totals[b]);
    }

    std::vector<Pdr2Entry> pdr2_entries;
    pdr2_entries.reserve(n_files);
    for (size_t i = s_idx; i < e_idx; ++i) {
        const auto& fk = files[i];
        const uint64_t stored_sz = fk.is_psfp ? static_cast<uint64_t>(fk.psfp_data.size()) : fk.fsize;
        pdr2_entries.push_back(Pdr2Entry{fk.rel_str, fk.fsize, stored_sz, static_cast<uint8_t>(fk.b_id), fk.is_psfp, fk.bucket_off});
    }
    res.meta_stream = encode_pdr2(pdr2_entries);

    // Pass 2: read remaining bytes directly into destination buckets in parallel
    std::atomic<bool> has_err{false};
    std::string err_msg;
    bool emit_prog = emit_pack_prog && codecs::g_emit_progress.load(std::memory_order_relaxed) && n_files >= 1 && slice_data_bytes > 0;
    std::atomic<int> last_pack_pct{5};
    std::atomic<uint64_t> last_emit_bytes{0};
    uint64_t prog_den = std::max<uint64_t>(1ULL, global_total_bytes > 0 ? global_total_bytes : slice_data_bytes);
    const uint64_t prog_step = std::max<uint64_t>(8ULL << 20, prog_den / 60ULL);

    {
        codecs::ThreadBorrow tb(io_limit);
        #pragma omp parallel for num_threads(tb.total()) schedule(dynamic, 16) if(tb.total() > 1 && n_files > 1)
        for (int k = 0; k < static_cast<int>(n_files); ++k) {
            if (has_err.load(std::memory_order_relaxed)) continue;
            auto& fk = files[s_idx + static_cast<size_t>(k)];
            if (fk.fsize == 0) continue;
            if (fk.is_psfp) {
                uint8_t* dst_ptr = res.buckets[fk.b_id].data() + fk.bucket_off;
                if (!fk.psfp_data.empty()) {
                    std::memcpy(dst_ptr, fk.psfp_data.data(), fk.psfp_data.size());
                    ByteVec().swap(fk.psfp_data);
                }
                if (emit_prog) {
                    uint64_t done = global_packed_bytes.fetch_add(fk.fsize, std::memory_order_relaxed) + fk.fsize;
                    uint64_t clamped = std::min(done, prog_den);
                    int pct = 5 + static_cast<int>((clamped * 14ULL) / prog_den);
                    if (pct > 19) pct = 19;
                    int prev = last_pack_pct.load(std::memory_order_relaxed);
                    uint64_t prev_b = last_emit_bytes.load(std::memory_order_relaxed);
                    bool want_emit = (pct > prev && last_pack_pct.compare_exchange_strong(prev, pct, std::memory_order_relaxed)) ||
                                     (clamped >= prev_b + prog_step && last_emit_bytes.compare_exchange_strong(prev_b, clamped, std::memory_order_relaxed));
                    if (want_emit) {
                        #pragma omp critical(prism_pack_prog)
                        {
                            std::cout << "[PROGRESS] " << pct << " Packing " << clamped << " " << prog_den << "\n" << std::flush;
                        }
                    }
                }
                continue;
            }
            uint8_t* dst_ptr = res.buckets[fk.b_id].data() + fk.bucket_off;
            size_t want = static_cast<size_t>(fk.fsize);
            size_t pre = std::min(fk.cached_data.size(), want);
            if (pre > 0) {
                std::memcpy(dst_ptr, fk.cached_data.data(), pre);
                std::vector<uint8_t>().swap(fk.cached_data);
            }
            if (pre < want) {
                size_t got_total = pre;
                bool read_ok = true;
                if (fk.is_zip_entry && zip_mmap_base != nullptr) {
                    std::string zerr;
                    read_ok = (fk.zip_data_off <= zip_mmap_size && fk.zip_comp_size <= zip_mmap_size - fk.zip_data_off) &&
                              repack::zip_inflate_entry(
                                  zip_mmap_base + fk.zip_data_off, fk.zip_comp_size, fk.zip_method,
                                  dst_ptr, want, got_total, true, fk.zip_crc32, fk.fsize, zerr);
                    if (!read_ok) {
                        #pragma omp critical
                        {
                            if (!has_err.exchange(true)) err_msg = "Failed to inflate " + fk.rel_str + ": " + zerr;
                        }
                        continue;
                    }
                } else {
#ifdef _WIN32
                HANDLE h = CreateFileW(fk.win_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
                if (h == INVALID_HANDLE_VALUE) {
                    #pragma omp critical
                    {
                        if (!has_err.exchange(true)) err_msg = "Failed to open file for reading: " + fk.rel_str;
                    }
                    continue;
                }
                if (fk.src_offset + pre > 0) {
                    LARGE_INTEGER li;
                    li.QuadPart = static_cast<LONGLONG>(fk.src_offset + pre);
                    if (!SetFilePointerEx(h, li, nullptr, FILE_BEGIN)) {
                        read_ok = false;
                    }
                }
                while (read_ok && got_total < want) {
                    DWORD chunk = static_cast<DWORD>(std::min<size_t>(want - got_total, 64ULL * 1024 * 1024));
                    DWORD got = 0;
                    if (!ReadFile(h, dst_ptr + got_total, chunk, &got, nullptr) || got == 0) {
                        read_ok = false;
                        break;
                    }
                    got_total += static_cast<size_t>(got);
                }
                CloseHandle(h);
#else
                FILE* fp = prism_fopen(fk.fpath, "rb");
                if (!fp) {
                    #pragma omp critical
                    {
                        if (!has_err.exchange(true)) err_msg = "Failed to open file for reading: " + fk.rel_str;
                    }
                    continue;
                }
                if (fk.src_offset + pre > 0) fseeko(fp, static_cast<off_t>(fk.src_offset + pre), SEEK_SET);
                got_total += std::fread(dst_ptr + pre, 1, want - pre, fp);
                read_ok = (got_total == want);
                std::fclose(fp);
#endif
                if (!read_ok) {
                    #pragma omp critical
                    {
                        if (!has_err.exchange(true)) err_msg = "Failed to read file: " + fk.rel_str;
                    }
                    continue;
                }
                }
            }
            if (emit_prog) {
                uint64_t done = global_packed_bytes.fetch_add(fk.fsize, std::memory_order_relaxed) + fk.fsize;
                uint64_t clamped = std::min(done, prog_den);
                int pct = 5 + static_cast<int>((clamped * 14ULL) / prog_den);
                if (pct > 19) pct = 19;
                int prev = last_pack_pct.load(std::memory_order_relaxed);
                uint64_t prev_b = last_emit_bytes.load(std::memory_order_relaxed);
                bool want_emit = (pct > prev && last_pack_pct.compare_exchange_strong(prev, pct, std::memory_order_relaxed)) ||
                                 (clamped >= prev_b + prog_step && last_emit_bytes.compare_exchange_strong(prev_b, clamped, std::memory_order_relaxed));
                if (want_emit) {
                    #pragma omp critical(prism_pack_prog)
                    {
                        std::cout << "[PROGRESS] " << pct << " Packing " << clamped << " " << prog_den << "\n" << std::flush;
                    }
                }
            }
        }
    }
    if (has_err.load(std::memory_order_relaxed)) {
        throw std::runtime_error(err_msg);
    }
    return res;
}

inline precond::TarDemuxResult pack_dir_to_tar_demux(const uint8_t* packed_dir, size_t len) {
    if (len < 8) throw std::runtime_error("Invalid PDIR for demux");
    uint32_t file_count = 0;
    std::memcpy(&file_count, packed_dir + 4, 4);
    size_t offset = 8;

    precond::TarDemuxResult res;
    res.applied = true;
    res.orig_size = len;

    struct DirEntrySpan {
        size_t hdr_off;
        size_t hdr_len;
        const uint8_t* fdata;
        uint64_t fsize;
        precond::TarBucketId b_id;
    };

    // Pass 1: scan PDIR entries into spans
    std::vector<DirEntrySpan> entries;
    entries.reserve(std::min<size_t>(file_count, len / 10));

    for (uint32_t i = 0; i < file_count; ++i) {
        size_t hdr_start = offset;
        if (offset + 2 > len) throw std::runtime_error("PDIR truncated");
        uint16_t path_len = 0;
        std::memcpy(&path_len, packed_dir + offset, 2);
        offset += 2;

        if (offset + path_len + 8 > len) throw std::runtime_error("PDIR truncated");
        offset += path_len;

        uint64_t fsize = 0;
        std::memcpy(&fsize, packed_dir + offset, 8);
        offset += 8;

        if (offset + fsize > len) throw std::runtime_error("PDIR truncated");
        size_t hdr_len = offset - hdr_start;
        const uint8_t* fdata = packed_dir + offset;
        offset += (size_t)fsize;

        entries.push_back(DirEntrySpan{hdr_start, hdr_len, fdata, fsize, precond::BUCKET_BINARY});
    }

    // Pass 2: classify all entries in parallel
    #pragma omp parallel for schedule(dynamic, 1) if(omp_get_max_threads() > 1 && entries.size() >= 16)
    for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
        auto& e = entries[i];
        const uint8_t* fdata = e.fdata;
        uint64_t fsize = e.fsize;

        precond::TarBucketId b_id = precond::BUCKET_BINARY;
        auto exec_t = precond::detect_executable(fdata, (size_t)fsize);
        if (exec_t == precond::EXEC_X86) {
            b_id = precond::BUCKET_EXEC_X86;
        } else if (exec_t == precond::EXEC_SPARC || exec_t == precond::EXEC_ARM64) {
            b_id = precond::BUCKET_EXEC_SPARC;
        } else if ((fsize >= 1024 && (fsize % 512) == 0 && precond::tar_check_header(fdata) && precond::has_embedded_zip(fdata, (size_t)fsize)) ||
                   (fsize >= 4 && fdata[0] == 'P' && fdata[1] == 'K' && fdata[2] == 3 && fdata[3] == 4) ||
                   (fsize >= 18 && fdata[0] == 0x1F && fdata[1] == 0x8B && fdata[2] == 0x08) ||
                   (fsize >= 8 && fdata[0] == 0x89 && fdata[1] == 'P' && fdata[2] == 'N' && fdata[3] == 'G') ||
                   (fsize >= 5 && fdata[0] == '%' && fdata[1] == 'P' && fdata[2] == 'D' && fdata[3] == 'F' && fdata[4] == '-')) {
            b_id = precond::BUCKET_TAR_ARCHIVE;
        } else if (precond::is_incompressible_file(fdata, static_cast<size_t>(fsize))) {
            b_id = precond::BUCKET_STORE;
        } else if ((fsize >= 16384 + 44 && std::memcmp(fdata, "RIFF", 4) == 0 && std::memcmp(fdata + 8, "WAVE", 4) == 0) ||
                   (fsize >= 16384 + 54 && fdata[0] == 'B' && fdata[1] == 'M') ||
                   (fsize >= 65536 && precond::detect_rgba_channels(fdata, static_cast<size_t>(fsize)) != 0) ||
                   precond::has_beneficial_stride(fdata, (size_t)fsize)) {
            b_id = precond::BUCKET_STRIDE;
        } else {
            size_t check_len = std::min<size_t>((size_t)fsize, 8192);
            size_t printable = precond::count_printable_text(fdata, check_len);
            if (check_len > 0 && (double)printable / check_len >= 0.78) {
                b_id = precond::BUCKET_TEXT;
            } else if (!g_fast_mode && fsize >= 262144 &&
                       !(fsize >= 4 && ((fdata[0] == 0 && fdata[1] == 1 && fdata[2] == 0 && fdata[3] == 0) ||
                                        std::memcmp(fdata, "OTTO", 4) == 0 ||
                                        std::memcmp(fdata, "ttcf", 4) == 0)) &&
                       !codecs::should_use_lzma2_for_binary(fdata, static_cast<size_t>(fsize))) {
                b_id = precond::BUCKET_BINARY_BWT;
            } else {
                b_id = precond::BUCKET_BINARY;
            }
        }
        e.b_id = b_id;
    }

    // Pass 3: pre-size buckets and emit columnar PDR2 metadata
    size_t bucket_totals[precond::BUCKET_COUNT] = {0};
    for (const auto& e : entries) {
        bucket_totals[e.b_id] += static_cast<size_t>(e.fsize);
    }
    for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
        if (bucket_totals[b] > 0) {
            res.buckets[b].resize(bucket_totals[b]);
        }
    }

    std::vector<size_t> entry_bucket_off(entries.size(), 0);
    size_t bucket_cursors[precond::BUCKET_COUNT] = {0};
    std::vector<Pdr2Entry> pdr2_entries;
    pdr2_entries.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i];
        uint16_t plen = 0;
        std::memcpy(&plen, packed_dir + e.hdr_off, 2);
        std::string rel_path(reinterpret_cast<const char*>(packed_dir + e.hdr_off + 2), plen);
        entry_bucket_off[i] = bucket_cursors[e.b_id];
        bucket_cursors[e.b_id] += static_cast<size_t>(e.fsize);
        pdr2_entries.push_back(Pdr2Entry{std::move(rel_path), e.fsize, e.fsize, static_cast<uint8_t>(e.b_id), false, entry_bucket_off[i]});
    }
    res.meta_stream = encode_pdr2(pdr2_entries);

    #pragma omp parallel for schedule(dynamic, 64) if(omp_get_max_threads() > 1 && entries.size() >= 64)
    for (int i = 0; i < static_cast<int>(entries.size()); ++i) {
        const auto& e = entries[i];
        if (e.fsize > 0) {
            std::memcpy(res.buckets[e.b_id].data() + entry_bucket_off[i], e.fdata, static_cast<size_t>(e.fsize));
        }
    }

    return res;
}

// Core compress dispatcher
inline ByteVec compress_stream(const uint8_t* data, size_t len, uint32_t& flags) {
    flags = 0;

    if (len >= 16 * 1024 * 1024) {
        auto tar_res = precond::tar_demux_encode(data, len);
        if (tar_res.applied) {
            bool accept_tar = (tar_res.buckets[precond::BUCKET_TEXT].size() * 100 >= len * 15) ||
                              !tar_res.buckets[precond::BUCKET_STRIDE].empty() ||
                              !tar_res.buckets[precond::BUCKET_EXEC_X86].empty();
            if (accept_tar) {
                uint64_t total_bucket_bytes = 0;
                for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
                    total_bucket_bytes += static_cast<uint64_t>(tar_res.buckets[b].size());
                }
                codecs::reset_payload_progress(total_bucket_bytes);
                return compress_tar_demux(tar_res, flags, false);
            }
        }
    }

    if (g_fast_mode) {
        if (precond::is_incompressible_file(data, len)) {
            flags |= (1u << 12);
            return ByteVec(data, data + len);
        }
        codecs::reset_payload_progress(static_cast<uint64_t>(len));
        const bool fast_looks_text = (len >= 64) && is_predominantly_text(data, std::min<size_t>(len, 8192));
        if (fast_looks_text) {
            return codecs::bsc_parallel_compress(data, len, LIBBSC_CODER_QLFC_FAST, 14, 64, 0);
        }
        flags |= (1u << 8);
        const int fd = (codecs::g_comp_level <= 1) ? 2 : 4;
        const int fm = (codecs::g_comp_level <= 1) ? 4 : 8;
        const int fl = (codecs::g_comp_level <= 1) ? 1 : 3;
        return codecs::lzma2_parallel_compress(data, len, fd, 16, fm, 0, 3, 0, 2, fl);
    }

    auto exec_type = precond::detect_executable(data, len);
    if (exec_type == precond::EXEC_X86) {
        flags |= (1 << 3);
        codecs::reset_payload_progress(static_cast<uint64_t>(len));
        return codecs::exec_x86_compress(data, len);
    } else if (exec_type == precond::EXEC_SPARC) {
        flags |= (1 << 4);
        codecs::reset_payload_progress(static_cast<uint64_t>(len));
        return codecs::exec_sparc_compress(data, len);
    } else if (exec_type == precond::EXEC_ARM64) {
        flags |= (1 << 4);
        codecs::reset_payload_progress(static_cast<uint64_t>(len));
        return codecs::exec_arm64_compress(data, len);
    }

    if (!g_fast_mode && len >= 1024) {
        auto sfp = precond_fmt::sfp_encode(data, len, codecs::g_comp_level >= 9);
        if (sfp.applied) {
            flags |= (1u << 14);
            codecs::reset_payload_progress(static_cast<uint64_t>(len));
            double sscale = sfp.data.empty() ? 1.0 : (static_cast<double>(len) / static_cast<double>(sfp.data.size()));
            const bool sfp_zero_ctx = (sfp.fmt_id == precond_fmt::FMT_FLOAT_BP || sfp.fmt_id == precond_fmt::FMT_MESH_3D);
            const bool sfp_is_png = (sfp.fmt_id == precond_fmt::FMT_PNG_PREFLATE);
            ByteVec inner = (sfp.inner_codec == 0)
                ? codecs::bsc_parallel_compress(sfp.data.data(), sfp.data.size(), 3, 15, 72, 0, sscale)
                : (sfp_is_png
                    ? codecs::lzma2_parallel_compress(sfp.data.data(), sfp.data.size(), 16, 64, 24, 6, 0, 2, 2, 6, sscale)
                    : codecs::lrm_lzma2_compress(sfp.data.data(), sfp.data.size(), 16, 64, 24,
                        sfp_zero_ctx ? 0 : 3, 0,
                        sfp_zero_ctx ? 0 : 2, 6, sscale, &sfp.data));
            uint64_t tr_orig = static_cast<uint64_t>(sfp.data.size());
            ByteVec().swap(sfp.data);
            ByteVec container;
            container.reserve(14 + inner.size());
            container.insert(container.end(), {'P', 'S', 'F', 'P'});
            container.push_back(sfp.fmt_id);
            container.push_back(sfp.inner_codec);
            const uint8_t* p_to = reinterpret_cast<const uint8_t*>(&tr_orig);
            container.insert(container.end(), p_to, p_to + 8);
            container.insert(container.end(), inner.begin(), inner.end());
            return container;
        }
    }

    const bool looks_text = (len >= 64) && is_predominantly_text(data, std::min<size_t>(len, 8192));
    if (!looks_text) {
        auto stride_res = precond::stride_encode(data, len);
        if (stride_res.applied) {
            flags |= (1 << 2);
            codecs::reset_payload_progress(static_cast<uint64_t>(stride_res.data.size()));
            ByteVec s_comp = g_fast_mode
                        ? codecs::lzma_parallel_compress(stride_res.data.data(), stride_res.data.size(), 8, 64, 16, 6, 3, 0, 0, 5)
                        : codecs::lzma2_parallel_compress(stride_res.data.data(), stride_res.data.size(), 16, 64, 24, 0, 3, 0, 0, 6);
            ByteVec container;
            container.push_back(stride_res.stride);
            const uint8_t* p_mask = (const uint8_t*)&stride_res.delta_mask;
            container.insert(container.end(), p_mask, p_mask + 8);
            container.insert(container.end(), s_comp.begin(), s_comp.end());
            return container;
        }

        const bool has_zip_magic = (len >= 4 && (
            std::memcmp(data, "PK\x03\x04", 4) == 0 ||
            (data[0] == 0x1F && data[1] == 0x8B && data[2] == 0x08) ||
            std::memcmp(data, "\x89PNG", 4) == 0));
        if (!g_fast_mode && (len >= 65536 || has_zip_magic)) {
            auto zip_res = precond::zip_precomp_encode(data, len, codecs::g_comp_level >= 9);
            if (zip_res.applied) {
                codecs::reset_payload_progress(static_cast<uint64_t>(zip_res.transformed.size()));
                ByteVec t_comp = is_predominantly_text(zip_res.transformed.data(), zip_res.transformed.size())
                    ? codecs::lrm_bsc_compress(zip_res.transformed.data(), zip_res.transformed.size(), 3, 15, 72, 0)
                    : codecs::lrm_lzma2_compress(zip_res.transformed.data(), zip_res.transformed.size(), 16, 64, 24, 3, 0, 2, 6);
                ByteVec p_comp;
                {
                    codecs::SuppressProgress sp;
                    p_comp = codecs::bsc_parallel_compress(zip_res.patch_meta.data(), zip_res.patch_meta.size(), 3, 15, 72, 0);
                }
                ByteVec container;
                uint32_t t_sz = (uint32_t)t_comp.size();
                const uint8_t* pt = (const uint8_t*)&t_sz;
                container.insert(container.end(), pt, pt + 4);
                container.insert(container.end(), t_comp.begin(), t_comp.end());
                container.insert(container.end(), p_comp.begin(), p_comp.end());
                if (container.size() < len) {
                    flags |= (1 << 5);
                    return container;
                }
            }
        }

        auto pcm_res = precond::pcm16_delta_encode(data, len);
        if (pcm_res.applied) {
            flags |= (1 << 10);
            codecs::reset_payload_progress(static_cast<uint64_t>(pcm_res.data.size()));
            return codecs::lrm_lzma2_compress(pcm_res.data.data(), pcm_res.data.size(), 16, 64, 24, 3, 0, 2, 6);
        }

        auto rgba_res = precond::rgba_delta_encode(data, len);
        if (rgba_res.applied) {
            flags |= (1 << 11);
            codecs::reset_payload_progress(static_cast<uint64_t>(rgba_res.data.size()));
            return codecs::lrm_lzma2_compress(rgba_res.data.data(), rgba_res.data.size(), 16, 64, 24, 3, 0, 2, 6);
        }

        auto bmp_res = precond::bmp_delta_encode(data, len);
        if (bmp_res.applied) {
            flags |= (1 << 13);
            codecs::reset_payload_progress(static_cast<uint64_t>(bmp_res.data.size()));
            return codecs::lrm_lzma2_compress(bmp_res.data.data(), bmp_res.data.size(), 16, 64, 24, 3, 0, 2, 6);
        }

        if (precond::is_incompressible_file(data, len)) {
            flags |= (1 << 12);
            return ByteVec(data, data + len);
        }

        if (!g_fast_mode && codecs::should_use_lzma2_for_binary(data, len)) {
            flags |= (1 << 8);
            codecs::reset_payload_progress(static_cast<uint64_t>(len));
            return codecs::lrm_lzma2_compress(data, len, 16, 64, 24, 3, 0, 2, 6);
        }
    }

    codecs::reset_payload_progress(static_cast<uint64_t>(len));
    if (g_fast_mode && len >= 4ULL * 1024 * 1024) {
        ByteVec out = codecs::lrm_bsc_compress(data, len, 3, 15, 72, 0);
        if (out.size() >= 4 && std::memcmp(out.data(), "PLRM", 4) == 0) {
            flags |= (1 << 8);
        }
        return out;
    }
    return codecs::bsc_parallel_compress(data, len, 3, 15, 72, 0);
}

inline bool tar_demux_decode_with_psfp(
    const uint8_t* meta, size_t meta_len,
    const ByteVec buckets[precond::BUCKET_COUNT],
    uint64_t orig_size, ByteVec& out);

inline ByteVec decompress_stream(const uint8_t* data, size_t len, uint64_t orig_size, uint32_t flags) {
    if (flags & (1 << 1)) {
        ByteVec meta_stream;
        ByteVec buckets[precond::BUCKET_COUNT];
        decode_tar_demux_parts(data, len, meta_stream, buckets);

        ByteVec out;
        bool ok = tar_demux_decode_with_psfp(meta_stream.data(), meta_stream.size(), buckets, orig_size, out);
        if (!ok) throw std::runtime_error("tar_demux_decode failed");
        return out;
    }

    if (flags & (1u << 14)) {
        if (len < 14 || std::memcmp(data, "PSFP", 4) != 0) throw std::runtime_error("Invalid PSFP stream");
        uint8_t fmt_id = data[4];
        uint8_t inner_c = data[5];
        uint64_t tr_orig = 0;
        std::memcpy(&tr_orig, data + 6, 8);
        ByteVec tr = (inner_c == 0)
            ? codecs::bsc_parallel_decompress(data + 14, len - 14)
            : codecs::lzma_auto_decompress(data + 14, len - 14);
        if (tr.size() != tr_orig) throw std::runtime_error("PSFP stream inner size mismatch");
        ByteVec out;
        if (!precond_fmt::sfp_decode(fmt_id, tr.data(), tr.size(), orig_size, out)) {
            throw std::runtime_error("sfp_decode stream failed");
        }
        return out;
    }

    if (flags & (1 << 10)) {
        ByteVec raw_pcm = codecs::lzma_auto_decompress(data, len);
        ByteVec out;
        if (!precond::pcm16_delta_decode(raw_pcm.data(), raw_pcm.size(), out)) {
            throw std::runtime_error("pcm16_delta_decode failed");
        }
        return out;
    }

    if (flags & (1 << 11)) {
        ByteVec raw_rgba = codecs::lzma_auto_decompress(data, len);
        ByteVec out;
        if (!precond::rgba_delta_decode(raw_rgba.data(), raw_rgba.size(), out)) {
            throw std::runtime_error("rgba_delta_decode failed");
        }
        return out;
    }

    if (flags & (1 << 13)) {
        ByteVec raw_bmp = codecs::lzma_auto_decompress(data, len);
        ByteVec out;
        if (!precond::bmp_delta_decode(raw_bmp.data(), raw_bmp.size(), out)) {
            throw std::runtime_error("bmp_delta_decode failed");
        }
        return out;
    }

    if (flags & (1 << 12)) {
        return ByteVec(data, data + len);
    }

    if (flags & (1 << 8)) {
        return codecs::lzma_auto_decompress(data, len);
    }

    if (flags & (1 << 7)) {
        return codecs::lzma_parallel_decompress(data, len);
    }

    if (flags & (1 << 3)) {
        return codecs::exec_x86_decompress(data, len);
    }
    if (flags & (1 << 4)) {
        return codecs::exec_sparc_decompress(data, len);
    }
    if (flags & (1 << 2)) {
        if (len < 9) throw std::runtime_error("Invalid stride container");
        uint8_t stride_val = data[0];
        uint64_t stride_mask = 0;
        std::memcpy(&stride_mask, data + 1, 8);
        ByteVec s_raw = codecs::lzma_auto_decompress(data + 9, len - 9);
        ByteVec out;
        bool ok = precond::stride_decode(s_raw.data(), s_raw.size(), orig_size, stride_val, stride_mask, out);
        if (!ok) throw std::runtime_error("stride_decode failed");
        return out;
    }
    if (flags & (1 << 5)) {
        if (len < 4) throw std::runtime_error("Invalid zip container");
        uint32_t t_sz = 0;
        std::memcpy(&t_sz, data, 4);
        if (4 + t_sz > len) throw std::runtime_error("Invalid zip container truncated");
        ByteVec t_trans = (t_sz >= 12 && std::memcmp(data + 4, "PTZD", 4) == 0)
            ? decompress_tar_zip_demux(data + 4, t_sz)
            : codecs::lzma_auto_decompress(data + 4, t_sz);
        ByteVec p_meta = codecs::bsc_parallel_decompress(data + 4 + t_sz, len - 4 - t_sz);
        ByteVec out;
        bool ok = precond::zip_precomp_decode(t_trans.data(), t_trans.size(), p_meta.data(), p_meta.size(), orig_size, out);
        if (!ok) throw std::runtime_error("zip_precomp_decode failed");
        return out;
    }

    return codecs::bsc_parallel_decompress(data, len);
}

inline bool tar_demux_decode_with_psfp(
    const uint8_t* meta, size_t meta_len,
    const ByteVec buckets[precond::BUCKET_COUNT],
    uint64_t orig_size, ByteVec& out)
{
    if (meta_len >= 8 && std::memcmp(meta, "PDR2", 4) == 0) {
        std::vector<Pdr2Entry> pdr2;
        if (!decode_pdr2(meta, meta_len, pdr2)) return false;
        out.clear();
        out.resize(static_cast<size_t>(orig_size));
        if (orig_size < 8) return false;
        uint8_t* out_ptr = out.data();
        std::memcpy(out_ptr, "PDIR", 4);
        uint32_t fc = static_cast<uint32_t>(pdr2.size());
        std::memcpy(out_ptr + 4, &fc, 4);
        size_t out_cursor = 8;
        struct DecodeTask {
            bool is_psfp = false;
            const uint8_t* src = nullptr;
            size_t src_len = 0;
            size_t dst_off = 0;
            size_t dst_len = 0;
        };
        std::vector<DecodeTask> tasks;
        tasks.reserve(pdr2.size());
        for (const auto& e : pdr2) {
            if (e.bucket_off > buckets[e.b_id].size() || e.stored_size > buckets[e.b_id].size() - e.bucket_off) return false;
            if (out_cursor + 2 + e.path.size() + 8 + e.fsize > orig_size) return false;
            uint16_t plen = static_cast<uint16_t>(e.path.size());
            std::memcpy(out_ptr + out_cursor, &plen, 2); out_cursor += 2;
            if (plen > 0) { std::memcpy(out_ptr + out_cursor, e.path.data(), plen); out_cursor += plen; }
            std::memcpy(out_ptr + out_cursor, &e.fsize, 8); out_cursor += 8;
            if (e.fsize > 0 || e.is_psfp) {
                tasks.push_back(DecodeTask{e.is_psfp, buckets[e.b_id].data() + e.bucket_off, static_cast<size_t>(e.stored_size), out_cursor, static_cast<size_t>(e.fsize)});
            }
            out_cursor += static_cast<size_t>(e.fsize);
        }
        if (out_cursor != orig_size) return false;
        std::vector<size_t> order(tasks.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
            if (tasks[a].is_psfp != tasks[b].is_psfp) return tasks[a].is_psfp;
            return tasks[a].src_len > tasks[b].src_len;
        });
        std::atomic<bool> ok{true};
        codecs::ThreadBorrow tb(std::max(1, codecs::worker_thread_limit()));
        const int n_thr = std::max(1, tb.total());
        std::vector<ByteVec> per_thread_decoded(static_cast<size_t>(n_thr));
        #pragma omp parallel for num_threads(n_thr) schedule(dynamic, 1) if(n_thr > 1 && tasks.size() > 1)
        for (int i = 0; i < static_cast<int>(order.size()); ++i) {
            if (!ok.load(std::memory_order_relaxed)) continue;
            const auto& t = tasks[order[static_cast<size_t>(i)]];
            if (t.is_psfp) {
                if (t.src_len < 2) { ok.store(false, std::memory_order_relaxed); continue; }
                int tid = omp_get_thread_num();
                ByteVec local_fallback;
                ByteVec& tl_decoded = (tid >= 0 && tid < n_thr) ? per_thread_decoded[static_cast<size_t>(tid)] : local_fallback;
                tl_decoded.clear();
                if (!precond_fmt::sfp_decode(t.src[0], t.src + 1, t.src_len - 1, static_cast<uint64_t>(t.dst_len), tl_decoded) ||
                    tl_decoded.size() != t.dst_len) {
                    ok.store(false, std::memory_order_relaxed);
                    continue;
                }
                if (t.dst_len > 0) std::memcpy(out_ptr + t.dst_off, tl_decoded.data(), t.dst_len);
            } else {
                if (t.dst_len > 0) std::memcpy(out_ptr + t.dst_off, t.src, t.dst_len);
            }
        }
        return ok.load(std::memory_order_relaxed);
    }
    bool has_psfp = false;
    {
        size_t pos = 0;
        while (pos < meta_len) {
            uint8_t op = meta[pos++];
            if (op == precond::OP_RAW_CHUNK) {
                if (pos + 4 > meta_len) return false;
                uint32_t clen = 0;
                std::memcpy(&clen, meta + pos, 4);
                pos += 4;
                if (pos + clen > meta_len) return false;
                pos += clen;
            } else if (op == precond::OP_BUCKET_ENTRY) {
                if (pos + 5 > meta_len) return false;
                if (meta[pos] & ENTRY_PSFP_BIT) { has_psfp = true; break; }
                pos += 5;
            } else {
                return false;
            }
        }
    }
    if (!has_psfp) {
        return precond::tar_demux_decode(meta, meta_len, buckets, orig_size, out);
    }

    struct DecodeTask {
        bool is_psfp = false;
        const uint8_t* src = nullptr;
        size_t src_len = 0;
        size_t dst_off = 0;
        size_t dst_len = 0;
    };
    std::vector<DecodeTask> tasks;
    out.clear();
    out.resize(static_cast<size_t>(orig_size));

    size_t bucket_cursors[precond::BUCKET_COUNT] = {0};
    size_t meta_cursor = 0;
    size_t out_cursor = 0;
    uint64_t last_fsize = 0;
    bool have_last_fsize = false;

    while (meta_cursor < meta_len) {
        uint8_t op = meta[meta_cursor++];
        if (op == precond::OP_RAW_CHUNK) {
            if (meta_cursor + 4 > meta_len) return false;
            uint32_t clen = 0;
            std::memcpy(&clen, meta + meta_cursor, 4);
            meta_cursor += 4;
            if (meta_cursor + clen > meta_len || out_cursor + clen > orig_size) return false;
            if (clen > 0) std::memcpy(out.data() + out_cursor, meta + meta_cursor, clen);
            if (clen >= 10) {
                uint16_t plen = 0;
                std::memcpy(&plen, meta + meta_cursor, 2);
                if (clen == static_cast<uint32_t>(2 + plen + 8)) {
                    std::memcpy(&last_fsize, meta + meta_cursor + 2 + plen, 8);
                    have_last_fsize = true;
                }
            }
            meta_cursor += clen;
            out_cursor += clen;
        } else if (op == precond::OP_BUCKET_ENTRY) {
            if (meta_cursor + 5 > meta_len) return false;
            uint8_t raw_b_id = meta[meta_cursor++];
            uint32_t entry_len = 0;
            std::memcpy(&entry_len, meta + meta_cursor, 4);
            meta_cursor += 4;
            const bool is_psfp = (raw_b_id & ENTRY_PSFP_BIT) != 0;
            const uint8_t b_id = raw_b_id & 0x7Fu;
            if (b_id >= precond::BUCKET_COUNT) return false;
            if (bucket_cursors[b_id] + entry_len > buckets[b_id].size()) return false;
            if (is_psfp) {
                if (!have_last_fsize || out_cursor + last_fsize > orig_size) return false;
                size_t src_off = bucket_cursors[b_id];
                uint64_t total_stored = entry_len;
                bucket_cursors[b_id] += entry_len;
                while (meta_cursor + 6 <= meta_len && meta[meta_cursor] == precond::OP_BUCKET_ENTRY &&
                       meta[meta_cursor + 1] == raw_b_id) {
                    uint32_t next_len = 0;
                    std::memcpy(&next_len, meta + meta_cursor + 2, 4);
                    meta_cursor += 6;
                    if (bucket_cursors[b_id] + next_len > buckets[b_id].size()) return false;
                    bucket_cursors[b_id] += next_len;
                    total_stored += next_len;
                }
                tasks.push_back(DecodeTask{true, buckets[b_id].data() + src_off, static_cast<size_t>(total_stored), out_cursor, static_cast<size_t>(last_fsize)});
                out_cursor += static_cast<size_t>(last_fsize);
                have_last_fsize = false;
            } else {
                if (out_cursor + entry_len > orig_size) return false;
                if (entry_len > 0) {
                    tasks.push_back(DecodeTask{false, buckets[b_id].data() + bucket_cursors[b_id], entry_len, out_cursor, entry_len});
                }
                bucket_cursors[b_id] += entry_len;
                out_cursor += entry_len;
                have_last_fsize = false;
            }
        } else {
            return false;
        }
    }
    if (out_cursor != orig_size) return false;

    std::vector<size_t> order(tasks.size());
    for (size_t i = 0; i < tasks.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) {
        if (tasks[a].is_psfp != tasks[b].is_psfp) return tasks[a].is_psfp > tasks[b].is_psfp;
        if (tasks[a].is_psfp) return tasks[a].src_len > tasks[b].src_len;
        return a < b;
    });

    std::atomic<bool> ok{true};
    uint8_t* out_ptr = out.data();
    codecs::ThreadBorrow tb(std::max(1, codecs::worker_thread_limit()));
    const int n_thr = std::max(1, tb.total());
    std::vector<ByteVec> per_thread_decoded(static_cast<size_t>(n_thr));
    #pragma omp parallel for num_threads(n_thr) schedule(dynamic, 1) if(n_thr > 1 && tasks.size() > 1)
    for (int i = 0; i < static_cast<int>(order.size()); ++i) {
        if (!ok.load(std::memory_order_relaxed)) continue;
        const auto& t = tasks[order[static_cast<size_t>(i)]];
        if (t.is_psfp) {
            if (t.src_len < 2) { ok.store(false, std::memory_order_relaxed); continue; }
            int tid = omp_get_thread_num();
            ByteVec local_fallback;
            ByteVec& tl_decoded = (tid >= 0 && tid < n_thr) ? per_thread_decoded[static_cast<size_t>(tid)] : local_fallback;
            tl_decoded.clear();
            if (!precond_fmt::sfp_decode(t.src[0], t.src + 1, t.src_len - 1, static_cast<uint64_t>(t.dst_len), tl_decoded) ||
                tl_decoded.size() != t.dst_len) {
                ok.store(false, std::memory_order_relaxed);
                continue;
            }
            if (t.dst_len > 0) std::memcpy(out_ptr + t.dst_off, tl_decoded.data(), t.dst_len);
        } else {
            if (t.dst_len > 0) std::memcpy(out_ptr + t.dst_off, t.src, t.dst_len);
        }
    }
    return ok.load(std::memory_order_relaxed);
}

inline void decompress_tar_demux_to_file(const uint8_t* data, size_t len, uint64_t orig_size, const fs::path& output_path) {
    ByteVec meta_stream;
    ByteVec buckets[precond::BUCKET_COUNT];
    decode_tar_demux_parts(data, len, meta_stream, buckets);

    if (output_path.has_parent_path()) {
        fs::path parent = output_path.parent_path();
        if (!parent.empty() && !prism_exists(parent)) {
            prism_create_directories(parent);
        }
    }
    std::string pstr = path_to_utf8(output_path);
    FILE* fp = prism_fopen(output_path, "wb");
    if (!fp) throw std::runtime_error("Failed to open file for writing: " + pstr);
    std::setvbuf(fp, nullptr, _IOFBF, 4 * 1024 * 1024);

    size_t bucket_cursors[precond::BUCKET_COUNT] = {0};
    size_t meta_cursor = 0;
    uint64_t out_cursor = 0;
    const uint8_t* meta = meta_stream.data();
    size_t meta_len = meta_stream.size();

    while (meta_cursor < meta_len) {
        uint8_t op = meta[meta_cursor++];
        if (op == precond::OP_RAW_CHUNK) {
            if (meta_cursor + 4 > meta_len) { std::fclose(fp); throw std::runtime_error("tar_demux_decode failed"); }
            uint32_t clen = 0;
            std::memcpy(&clen, meta + meta_cursor, 4);
            meta_cursor += 4;
            if (meta_cursor + clen > meta_len || out_cursor + clen > orig_size) { std::fclose(fp); throw std::runtime_error("tar_demux_decode failed"); }
            if (clen > 0 && std::fwrite(meta + meta_cursor, 1, clen, fp) != clen) { std::fclose(fp); throw std::runtime_error("fwrite failed"); }
            meta_cursor += clen;
            out_cursor += clen;
        } else if (op == precond::OP_BUCKET_ENTRY) {
            if (meta_cursor + 5 > meta_len) { std::fclose(fp); throw std::runtime_error("tar_demux_decode failed"); }
            uint8_t raw_b_id = meta[meta_cursor++];
            uint32_t entry_len = 0;
            std::memcpy(&entry_len, meta + meta_cursor, 4);
            meta_cursor += 4;
            uint8_t b_id = raw_b_id & 0x7Fu;
            if (b_id >= precond::BUCKET_COUNT || (raw_b_id & ENTRY_PSFP_BIT) != 0 ||
                bucket_cursors[b_id] + entry_len > buckets[b_id].size() || out_cursor + entry_len > orig_size) {
                std::fclose(fp);
                throw std::runtime_error("tar_demux_decode failed");
            }
            if (entry_len > 0 && std::fwrite(buckets[b_id].data() + bucket_cursors[b_id], 1, entry_len, fp) != entry_len) {
                std::fclose(fp);
                throw std::runtime_error("fwrite failed");
            }
            bucket_cursors[b_id] += entry_len;
            out_cursor += entry_len;
        } else {
            std::fclose(fp);
            throw std::runtime_error("tar_demux_decode unknown opcode");
        }
    }
    std::fclose(fp);
    if (out_cursor != orig_size) throw std::runtime_error("tar_demux_decode size mismatch");
}

inline bool prepare_tar_demux_directory_items(
    const uint8_t* data,
    size_t len,
    uint64_t orig_size,
    const fs::path& out_dir,
    ByteVec& meta_stream,
    ByteVec buckets[precond::BUCKET_COUNT],
    std::vector<WriteEntry>& items)
{
    decode_tar_demux_parts(data, len, meta_stream, buckets);

    const uint8_t* meta = meta_stream.data();
    size_t meta_len = meta_stream.size();
    size_t meta_cursor = 0;
    uint64_t out_cursor = 0;
    size_t bucket_cursors[precond::BUCKET_COUNT] = {0};

    bool fast_ok = false;
    items.clear();

    if (meta_len >= 8 && std::memcmp(meta, "PDR2", 4) == 0) {
        std::vector<Pdr2Entry> pdr2;
        if (decode_pdr2(meta, meta_len, pdr2)) {
            bool any_psfp = false;
            for (const auto& e : pdr2) if (e.is_psfp) { any_psfp = true; break; }
            if (!any_psfp) {
                items.reserve(pdr2.size());
                uint64_t calc_orig = 8;
                bool bounds_ok = true;
                for (const auto& e : pdr2) {
                    if (e.bucket_off > buckets[e.b_id].size() || e.fsize > buckets[e.b_id].size() - e.bucket_off) {
                        bounds_ok = false; break;
                    }
                    calc_orig += 2 + e.path.size() + 8 + e.fsize;
                    items.push_back(WriteEntry{
                        out_dir / fs::u8path(sanitize_rel_path(e.path)),
                        (e.fsize > 0) ? (buckets[e.b_id].data() + e.bucket_off) : nullptr,
                        static_cast<size_t>(e.fsize)
                    });
                }
                if (bounds_ok && calc_orig == orig_size) return true;
                items.clear();
            }
        }
        return false;
    }

    // Fast path: verify PDIR header OP_RAW_CHUNK of 8 bytes ("PDIR" + uint32_t file_count)
    if (meta_len >= 13 && meta[0] == precond::OP_RAW_CHUNK) {
        uint32_t hdr_len = 0;
        std::memcpy(&hdr_len, meta + 1, 4);
        if (hdr_len == 8 && std::memcmp(meta + 5, "PDIR", 4) == 0 && orig_size >= 8) {
            uint32_t file_count = 0;
            std::memcpy(&file_count, meta + 9, 4);
            meta_cursor = 13;
            out_cursor = 8;

            // Each entry in fast-path meta_stream takes at least 1+4+2+8+6 = 21 bytes
            if (static_cast<uint64_t>(file_count) * 21 <= meta_len - meta_cursor) {
                items.reserve(file_count);
                fast_ok = true;

                for (uint32_t i = 0; i < file_count; ++i) {
                    if (meta_cursor + 5 > meta_len || meta[meta_cursor] != precond::OP_RAW_CHUNK) {
                        fast_ok = false;
                        break;
                    }
                    uint32_t clen = 0;
                    std::memcpy(&clen, meta + meta_cursor + 1, 4);
                    meta_cursor += 5;

                    if (clen < 10 || meta_cursor + clen > meta_len || out_cursor + clen > orig_size) {
                        fast_ok = false;
                        break;
                    }
                    const uint8_t* chunk = meta + meta_cursor;
                    uint16_t path_len = 0;
                    std::memcpy(&path_len, chunk, 2);
                    if (clen != static_cast<uint32_t>(2 + path_len + 8)) {
                        fast_ok = false;
                        break;
                    }
                    std::string rel_path(reinterpret_cast<const char*>(chunk + 2), path_len);
                    uint64_t fsize = 0;
                    std::memcpy(&fsize, chunk + 2 + path_len, 8);
                    meta_cursor += clen;
                    out_cursor += clen;

                    if (meta_cursor + 6 > meta_len || meta[meta_cursor] != precond::OP_BUCKET_ENTRY) {
                        fast_ok = false;
                        break;
                    }
                    uint8_t raw_b_id = meta[meta_cursor + 1];
                    if ((raw_b_id & ENTRY_PSFP_BIT) != 0) {
                        fast_ok = false;
                        break;
                    }
                    uint8_t b_id = raw_b_id & 0x7Fu;
                    if (b_id >= precond::BUCKET_COUNT) {
                        fast_ok = false;
                        break;
                    }
                    const uint8_t* fptr = (fsize > 0) ? (buckets[b_id].data() + bucket_cursors[b_id]) : nullptr;
                    uint64_t acc = 0;
                    while (meta_cursor + 6 <= meta_len && meta[meta_cursor] == precond::OP_BUCKET_ENTRY) {
                        if (meta[meta_cursor + 1] != b_id) break;
                        uint32_t entry_len = 0;
                        std::memcpy(&entry_len, meta + meta_cursor + 2, 4);
                        meta_cursor += 6;
                        if (bucket_cursors[b_id] + entry_len > buckets[b_id].size() ||
                            out_cursor + entry_len > orig_size ||
                            static_cast<uint64_t>(entry_len) > fsize - acc) {
                            fast_ok = false;
                            break;
                        }
                        bucket_cursors[b_id] += entry_len;
                        out_cursor += entry_len;
                        acc += entry_len;
                        if (acc == fsize) break;
                    }
                    if (!fast_ok || acc != fsize) {
                        fast_ok = false;
                        break;
                    }

                    items.push_back(WriteEntry{out_dir / fs::u8path(sanitize_rel_path(rel_path)), fptr, static_cast<size_t>(fsize)});
                }

                if (fast_ok && (meta_cursor != meta_len || out_cursor != orig_size)) {
                    fast_ok = false;
                }
            }
        }
    }
    return fast_ok;
}

inline void decompress_tar_demux_to_directory(
    const uint8_t* data,
    size_t len,
    uint64_t orig_size,
    const fs::path& out_dir,
    uint64_t global_total_bytes = 0,
    std::atomic<uint64_t>* global_written_bytes = nullptr)
{
    // Pipelined fast path: decode meta_stream (-1) first, parse PDIR entries,
    // prepare directories + overwrite checks once, then decode buckets in parallel
    // and immediately write each bucket's files as soon as it finishes decoding.
    uint32_t meta_sz = 0;
    uint32_t meta_crc = 0;
    BucketEntryV2 raw_btable[precond::BUCKET_COUNT];
    bool hdr_ok = read_tardemux_v2_header(data, len, meta_sz, meta_crc, raw_btable);
    const uint8_t* meta_ptr = hdr_ok ? (data + TARDEMUX_V2_HDR_LEN) : nullptr;
    if (hdr_ok && fast_crc32_parallel(meta_ptr, meta_sz) != meta_crc) {
        throw std::runtime_error("TarDemux v2 metadata CRC32 mismatch");
    }

    struct PipeBucketDesc {
        uint64_t b_orig = 0;
        uint64_t b_sz = 0;
        uint32_t b_crc = 0;
        const uint8_t* b_ptr = nullptr;
    };
    PipeBucketDesc bdesc[precond::BUCKET_COUNT];
    if (hdr_ok) {
        size_t offset = TARDEMUX_V2_HDR_LEN + meta_sz;
        for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
            bdesc[b] = PipeBucketDesc{raw_btable[b].b_orig, raw_btable[b].b_comp, raw_btable[b].b_crc32, data + offset};
            offset += static_cast<size_t>(raw_btable[b].b_comp);
        }
    }

    if (hdr_ok) {
        ByteVec meta_stream = codecs::bsc_parallel_decompress(meta_ptr, meta_sz);
        const uint8_t* meta = meta_stream.data();
        size_t meta_len = meta_stream.size();
        size_t meta_cursor = 0;
        uint64_t out_cursor = 0;
        uint64_t bucket_cursors[precond::BUCKET_COUNT] = {0};

        struct BucketFileSpec {
            fs::path target_path;
            size_t bucket_off;
            size_t fsize;
            size_t stored_size;
            bool is_psfp;
        };
        std::vector<BucketFileSpec> per_bucket[precond::BUCKET_COUNT];
        bool fast_ok = false;
        uint64_t total_file_bytes = 0;

        if (meta_len >= 8 && std::memcmp(meta, "PDR2", 4) == 0) {
            std::vector<Pdr2Entry> pdr2;
            if (decode_pdr2(meta, meta_len, pdr2)) {
                uint64_t calc_orig = 8;
                fast_ok = true;
                for (const auto& e : pdr2) {
                    if (e.bucket_off > bdesc[e.b_id].b_orig || e.stored_size > bdesc[e.b_id].b_orig - e.bucket_off) {
                        fast_ok = false; break;
                    }
                    calc_orig += 2 + e.path.size() + 8 + e.fsize;
                    per_bucket[e.b_id].push_back(BucketFileSpec{
                        out_dir / fs::u8path(sanitize_rel_path(e.path)),
                        e.bucket_off,
                        static_cast<size_t>(e.fsize),
                        static_cast<size_t>(e.stored_size),
                        e.is_psfp
                    });
                    total_file_bytes += e.fsize;
                }
                if (fast_ok && calc_orig != orig_size) fast_ok = false;
            }
        } else if (meta_len >= 13 && meta[0] == precond::OP_RAW_CHUNK) {
            uint32_t hdr_len = 0;
            std::memcpy(&hdr_len, meta + 1, 4);
            if (hdr_len == 8 && std::memcmp(meta + 5, "PDIR", 4) == 0 && orig_size >= 8) {
                uint32_t file_count = 0;
                std::memcpy(&file_count, meta + 9, 4);
                meta_cursor = 13;
                out_cursor = 8;
                if (static_cast<uint64_t>(file_count) * 21 <= meta_len - meta_cursor) {
                    fast_ok = true;
                    for (uint32_t i = 0; i < file_count; ++i) {
                        if (meta_cursor + 5 > meta_len || meta[meta_cursor] != precond::OP_RAW_CHUNK) {
                            fast_ok = false; break;
                        }
                        uint32_t clen = 0;
                        std::memcpy(&clen, meta + meta_cursor + 1, 4);
                        meta_cursor += 5;
                        if (clen < 10 || meta_cursor + clen > meta_len || out_cursor + clen > orig_size) {
                            fast_ok = false; break;
                        }
                        const uint8_t* chunk = meta + meta_cursor;
                        uint16_t path_len = 0;
                        std::memcpy(&path_len, chunk, 2);
                        if (clen != static_cast<uint32_t>(2 + path_len + 8)) {
                            fast_ok = false; break;
                        }
                        std::string rel_path(reinterpret_cast<const char*>(chunk + 2), path_len);
                        uint64_t fsize = 0;
                        std::memcpy(&fsize, chunk + 2 + path_len, 8);
                        meta_cursor += clen;
                        out_cursor += clen;

                        if (meta_cursor + 6 > meta_len || meta[meta_cursor] != precond::OP_BUCKET_ENTRY) {
                            fast_ok = false; break;
                        }
                        uint8_t raw_b_id = meta[meta_cursor + 1];
                        const bool is_psfp = (raw_b_id & ENTRY_PSFP_BIT) != 0;
                        uint8_t b_id = raw_b_id & 0x7Fu;
                        if (b_id >= precond::BUCKET_COUNT) {
                            fast_ok = false; break;
                        }
                        size_t start_off = static_cast<size_t>(bucket_cursors[b_id]);
                        uint64_t acc = 0;
                        while (meta_cursor + 6 <= meta_len && meta[meta_cursor] == precond::OP_BUCKET_ENTRY) {
                            if (meta[meta_cursor + 1] != raw_b_id) break;
                            uint32_t entry_len = 0;
                            std::memcpy(&entry_len, meta + meta_cursor + 2, 4);
                            meta_cursor += 6;
                            if (bucket_cursors[b_id] + entry_len > bdesc[b_id].b_orig ||
                                (!is_psfp && (out_cursor + entry_len > orig_size || static_cast<uint64_t>(entry_len) > fsize - acc))) {
                                fast_ok = false; break;
                            }
                            bucket_cursors[b_id] += entry_len;
                            if (!is_psfp) out_cursor += entry_len;
                            acc += entry_len;
                            if (!is_psfp && acc == fsize) break;
                        }
                        if (is_psfp) {
                            if (!fast_ok || acc < 2 || out_cursor + fsize > orig_size) {
                                fast_ok = false; break;
                            }
                            out_cursor += fsize;
                        } else if (!fast_ok || acc != fsize) {
                            fast_ok = false; break;
                        }
                        per_bucket[b_id].push_back(BucketFileSpec{
                            out_dir / fs::u8path(sanitize_rel_path(rel_path)),
                            start_off,
                            static_cast<size_t>(fsize),
                            static_cast<size_t>(acc),
                            is_psfp
                        });
                        total_file_bytes += fsize;
                    }
                    if (fast_ok && (meta_cursor != meta_len || out_cursor != orig_size)) {
                        fast_ok = false;
                    }
                }
            }
        }

        if (fast_ok) {
            ByteVec().swap(meta_stream);
            if (g_overwrite_mode != OverwriteMode::ForceYes) {
                std::vector<fs::path> all_targets;
                for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
                    for (const auto& s : per_bucket[b]) all_targets.push_back(s.target_path);
                }
                if (!all_targets.empty()) ensure_can_overwrite_list(all_targets);
            }
            std::future<void> dirs_fut = std::async(std::launch::async, [&]() {
                std::unordered_set<fs::path::string_type> seen_dirs;
                seen_dirs.insert(out_dir.native());
                std::vector<fs::path> unique_dirs;
                for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
                    for (const auto& s : per_bucket[b]) {
                        if (s.target_path.has_parent_path()) {
                            fs::path parent = s.target_path.parent_path();
                            if (!parent.empty() && seen_dirs.insert(parent.native()).second) {
                                unique_dirs.push_back(std::move(parent));
                            }
                        }
                    }
                }
                int prep_t = std::min(codecs::worker_thread_limit(), 8);
                create_unique_parent_dirs_parallel(out_dir, unique_dirs, prep_t);
            });
            struct DirsJoinGuard {
                std::future<void>& f;
                std::once_flag once;
                std::exception_ptr err;
                void ensure() {
                    std::call_once(once, [&]() {
                        try {
                            if (f.valid()) f.get();
                        } catch (...) {
                            err = std::current_exception();
                        }
                    });
                    if (err) std::rethrow_exception(err);
                }
                ~DirsJoinGuard() {
                    if (f.valid()) {
                        try { f.get(); } catch (...) {}
                    }
                }
            } dirs_guard{dirs_fut, {}, nullptr};

            uint64_t eff_total = (global_total_bytes > 0) ? global_total_bytes : total_file_bytes;
            std::atomic<uint64_t> local_written{0};
            std::atomic<uint64_t>* written_ptr = global_written_bytes ? global_written_bytes : &local_written;

            // Write any zero-byte files belonging to empty buckets
            for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
                if ((bdesc[b].b_sz == 0 || bdesc[b].b_orig == 0) && !per_bucket[b].empty()) {
                    std::vector<WriteEntry> zitems;
                    zitems.reserve(per_bucket[b].size());
                    for (const auto& s : per_bucket[b]) {
                        zitems.push_back(WriteEntry{s.target_path, nullptr, 0});
                    }
                    dirs_guard.ensure();
                    const int zwt = std::min<int>(8, std::max<int>(4, static_cast<int>(std::thread::hardware_concurrency())));
                    write_entries_parallel(out_dir, zitems, eff_total, written_ptr, zwt, true);
                    per_bucket[b].clear();
                }
            }

            std::vector<int> work_b;
            work_b.reserve(precond::BUCKET_COUNT);
            for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
                if (bdesc[b].b_sz == 0 || bdesc[b].b_orig == 0) continue;
                work_b.push_back(b);
            }
            auto est_bucket_cost = [&](int b) -> uint64_t {
                const uint64_t orig = bdesc[b].b_orig;
                uint64_t base = orig;
                if (b == precond::BUCKET_STORE) {
                    base = std::max<uint64_t>(1, orig / 4);
                } else {
                    uint8_t sub = 0;
                    if (bdesc[b].b_sz >= 2 && bdesc[b].b_ptr[0] == 0) sub = bdesc[b].b_ptr[1];
                    if (sub == 12) base = orig * 3ULL;
                    else if (sub == 11) base = (orig * 5ULL) / 2ULL;
                }
                uint64_t psfp_extra = 0;
                for (const auto& s : per_bucket[b]) {
                    if (s.is_psfp) psfp_extra += static_cast<uint64_t>(s.fsize) * 2ULL;
                }
                return base + psfp_extra;
            };
            std::sort(work_b.begin(), work_b.end(), [&](int a, int b) {
                return est_bucket_cost(a) > est_bucket_cost(b);
            });

            if (!work_b.empty()) {
                UnifiedDecodePool pool;
                pool.ram_budget = codecs::compute_ram_budget();
                const size_t num_workers = static_cast<size_t>(std::max(1, codecs::global_thread_limit()));
                ByteVec bucket_buf[precond::BUCKET_COUNT];
                uint64_t bucket_reserved[precond::BUCKET_COUNT] = {0};
                std::atomic<size_t> bucket_users[precond::BUCKET_COUNT];
                std::atomic<int> bucket_crc_ok[precond::BUCKET_COUNT];
                std::vector<size_t> raw_indices[precond::BUCKET_COUNT];
                for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
                    bucket_users[b].store(0, std::memory_order_relaxed);
                    bucket_crc_ok[b].store(0, std::memory_order_relaxed);
                }

                for (int b : work_b) {
                    const uint64_t b_orig = bdesc[b].b_orig;
                    const uint64_t overhead = (b_orig < (4ULL << 20) || b == precond::BUCKET_STORE)
                        ? (16ULL << 20) : (128ULL << 20);
                    bucket_reserved[b] = b_orig + overhead;
                    const bool async_crc = (bdesc[b].b_sz >= (1ULL << 20) && num_workers > 1);
                    if (async_crc) {
                        pool.seed(UnifiedDecodeTask{
                            (1ULL << 62) + static_cast<uint64_t>(bdesc[b].b_sz),
                            0, UnifiedDecodeKind::BucketCrc, b, 0, 0, 0
                        });
                    }
                    pool.seed(UnifiedDecodeTask{
                        est_bucket_cost(b),
                        bucket_reserved[b], UnifiedDecodeKind::BucketDecode, b, 0, 0, 0
                    });
                }

                auto release_bucket_user = [&](int b) -> uint64_t {
                    if (bucket_users[b].fetch_sub(1, std::memory_order_acq_rel) == 1) {
                        ByteVec().swap(bucket_buf[b]);
                        return bucket_reserved[b];
                    }
                    return 0;
                };

                pool.run(num_workers, [&](const UnifiedDecodeTask& t) {
                    const int b = t.bucket;
                    if (t.kind == UnifiedDecodeKind::BucketCrc) {
                        if (fast_crc32_parallel(bdesc[b].b_ptr, static_cast<size_t>(bdesc[b].b_sz)) != bdesc[b].b_crc) {
                            throw std::runtime_error("Corrupted bucket payload (CRC32 mismatch)");
                        }
                        bucket_crc_ok[b].store(1, std::memory_order_release);
                        pool.finish_task(0);
                        return;
                    }
                    if (t.kind == UnifiedDecodeKind::BucketDecode) {
                        const bool async_crc = (bdesc[b].b_sz >= (1ULL << 20) && num_workers > 1);
                        if (!async_crc) {
                            if (fast_crc32_parallel(bdesc[b].b_ptr, static_cast<size_t>(bdesc[b].b_sz)) != bdesc[b].b_crc) {
                                throw std::runtime_error("Corrupted bucket payload (CRC32 mismatch)");
                            }
                            bucket_crc_ok[b].store(1, std::memory_order_release);
                        }
                        ByteVec buf = decompress_bucket_payload(bdesc[b].b_ptr, bdesc[b].b_sz, bdesc[b].b_orig);
                        if (buf.size() != bdesc[b].b_orig) {
                            throw std::runtime_error("Decoded bucket size mismatch");
                        }
                        bucket_buf[b] = std::move(buf);
                        std::vector<UnifiedDecodeTask> children;
                        const auto& specs = per_bucket[b];
                        raw_indices[b].clear();
                        raw_indices[b].reserve(specs.size());
                        for (size_t si = 0; si < specs.size(); ++si) {
                            const auto& s = specs[si];
                            if (s.is_psfp) {
                                children.push_back(UnifiedDecodeTask{
                                    std::max<uint64_t>(s.stored_size, s.fsize) * 2ULL,
                                    static_cast<uint64_t>(s.fsize),
                                    UnifiedDecodeKind::PsfpDecode, b, si, si + 1, 0
                                });
                            } else {
                                raw_indices[b].push_back(si);
                            }
                        }
                        // Chunk non-PSFP files into batches (up to 64 files or 8 MiB)
                        size_t ri = 0;
                        const size_t rn = raw_indices[b].size();
                        while (ri < rn) {
                            size_t rj = ri;
                            uint64_t bbytes = 0;
                            while (rj < rn && (rj - ri) < 64 && (rj == ri || bbytes < (8ULL << 20))) {
                                bbytes += specs[raw_indices[b][rj]].fsize;
                                ++rj;
                            }
                            children.push_back(UnifiedDecodeTask{
                                std::max<uint64_t>(1, bbytes), 0,
                                UnifiedDecodeKind::WriteRawBatch, b, ri, rj, 0
                            });
                            ri = rj;
                        }
                        if (children.empty()) {
                            ByteVec().swap(bucket_buf[b]);
                            pool.finish_task(bucket_reserved[b]);
                        } else {
                            bucket_users[b].store(children.size(), std::memory_order_release);
                            pool.finish_task(0, children);
                        }
                        return;
                    }
                    // Wait for async CRC before writing any file from this bucket
                    while (bucket_crc_ok[b].load(std::memory_order_acquire) == 0) {
                        {
                            std::lock_guard<std::mutex> lk(pool.mtx);
                            if (pool.stop) {
                                uint64_t extra = release_bucket_user(b);
                                pool.finish_task(t.ram_bytes + extra);
                                return;
                            }
                        }
                        std::this_thread::yield();
                    }
                    const auto& specs = per_bucket[b];
                    if (t.kind == UnifiedDecodeKind::PsfpDecode) {
                        const auto& s = specs[t.idx_begin];
                        const uint8_t* src = bucket_buf[b].data() + s.bucket_off;
                        ByteVec dst;
                        if (s.stored_size < 2 ||
                            !precond_fmt::sfp_decode(src[0], src + 1, s.stored_size - 1, static_cast<uint64_t>(s.fsize), dst) ||
                            dst.size() != s.fsize) {
                            throw std::runtime_error("Per-file PSFP decode failed for " + path_to_utf8(s.target_path));
                        }
                        dirs_guard.ensure();
                        std::vector<WriteEntry> single;
                        single.push_back(WriteEntry{s.target_path, s.fsize == 0 ? nullptr : dst.data(), s.fsize});
                        write_entries_parallel(out_dir, single, eff_total, written_ptr, 1, true);
                        ByteVec().swap(dst);
                        uint64_t extra = release_bucket_user(b);
                        pool.finish_task(t.ram_bytes + extra);
                        return;
                    }
                    if (t.kind == UnifiedDecodeKind::WriteRawBatch) {
                        dirs_guard.ensure();
                        std::vector<WriteEntry> witems;
                        witems.reserve(t.idx_end - t.idx_begin);
                        for (size_t ri = t.idx_begin; ri < t.idx_end; ++ri) {
                            const auto& s = specs[raw_indices[b][ri]];
                            const uint8_t* wptr = (s.fsize == 0) ? nullptr : (bucket_buf[b].data() + s.bucket_off);
                            witems.push_back(WriteEntry{s.target_path, wptr, s.fsize});
                        }
                        write_entries_parallel(out_dir, witems, eff_total, written_ptr, 1, true);
                        uint64_t extra = release_bucket_user(b);
                        pool.finish_task(extra);
                        return;
                    }
                });
            }
            dirs_guard.ensure();
            return;
        }
    }

    ByteVec meta_stream;
    ByteVec buckets[precond::BUCKET_COUNT];
    std::vector<WriteEntry> items;
    if (prepare_tar_demux_directory_items(data, len, orig_size, out_dir, meta_stream, buckets, items)) {
        write_entries_parallel(out_dir, items, global_total_bytes, global_written_bytes);
        return;
    }

    // Clean fallback for legacy or split-op meta_streams
    ByteVec out;
    if (!tar_demux_decode_with_psfp(meta_stream.data(), meta_stream.size(), buckets, orig_size, out)) {
        throw std::runtime_error("tar_demux_decode failed");
    }
    unpack_directory(out.data(), out.size(), out_dir, global_total_bytes, global_written_bytes);
}

inline ByteVec decompress_archive_buffer(const uint8_t* data, size_t size, uint32_t& out_flags, uint64_t& out_orig_size) {
    if (size < PRISM_HEADER_LEN) throw std::runtime_error("Invalid PRISM archive: too short");
    uint32_t flags = 0; uint64_t orig_size = 0; uint64_t comp_size = 0; uint32_t payload_crc = 0;
    parse_prism_v2_header(data, flags, orig_size, comp_size, payload_crc);
    if (comp_size > static_cast<uint64_t>(size - PRISM_HEADER_LEN)) throw std::runtime_error("Invalid PRISM archive truncated");
    const uint8_t* payload = data + PRISM_HEADER_LEN;
    if (fast_crc32_parallel(payload, static_cast<size_t>(comp_size)) != payload_crc) {
        throw std::runtime_error("Corrupted PRISM archive payload (CRC32 mismatch)");
    }

    ByteVec decompressed;
    bool is_cdc = (flags & (1 << 0));
    if (is_cdc) {
        size_t offset = 0;
        if (offset + 4 > comp_size) throw std::runtime_error("CDC header truncated");
        uint32_t t_sz = 0;
        std::memcpy(&t_sz, payload + offset, 4);
        offset += 4;
        if (static_cast<uint64_t>(t_sz) + 8 > comp_size - offset) throw std::runtime_error("CDC chunk_table truncated");
        ByteVec chunk_table = codecs::bsc_parallel_decompress(payload + offset, t_sz);
        offset += t_sz;
        uint64_t up_orig = 0;
        std::memcpy(&up_orig, payload + offset, 8);
        offset += 8;
        uint32_t sub_flags = flags & ~((uint32_t)1 | (1U << 6));
        ByteVec unique_payload = decompress_stream(payload + offset, (size_t)comp_size - offset, up_orig, sub_flags);
        if (!precond::cdc_decode(unique_payload.data(), unique_payload.size(), chunk_table.data(), chunk_table.size(), orig_size, decompressed)) {
            throw std::runtime_error("cdc_decode failed");
        }
    } else {
        decompressed = decompress_stream(payload, (size_t)comp_size, orig_size, flags);
    }
    out_flags = flags;
    out_orig_size = orig_size;
    return decompressed;
}

inline ByteVec decompress_archive_to_memory(const fs::path& input_prism, uint32_t& out_flags, uint64_t& out_orig_size) {
    auto archive = read_file_raw(input_prism);
    return decompress_archive_buffer(archive.data(), archive.size, out_flags, out_orig_size);
}

struct PidxEntry {
    std::string path;
    uint64_t fsize;
    uint8_t kind; // 0 = FILE, 1 = TAR_ENTRY
};

inline std::vector<PidxEntry> extract_pidx_from_pdir(const uint8_t* data, size_t size) {
    std::vector<PidxEntry> entries;
    if (size < 8 || std::memcmp(data, "PDIR", 4) != 0) return entries;
    uint32_t file_count = 0;
    std::memcpy(&file_count, data + 4, 4);
    if (file_count > (size - 8) / 10) return entries;
    entries.reserve(file_count);
    size_t offset = 8;
    for (uint32_t i = 0; i < file_count; ++i) {
        if (offset + 2 > size) break;
        uint16_t path_len = 0;
        std::memcpy(&path_len, data + offset, 2);
        offset += 2;
        if (offset + path_len + 8 > size) break;
        std::string rpath((const char*)(data + offset), path_len);
        offset += path_len;
        uint64_t fsize = 0;
        std::memcpy(&fsize, data + offset, 8);
        offset += 8;
        if (offset + fsize > size) break;
        offset += (size_t)fsize;
        entries.push_back({std::move(rpath), fsize, 0});
    }
    return entries;
}

inline std::vector<PidxEntry> extract_pidx_from_tar(const uint8_t* data, size_t size) {
    std::vector<PidxEntry> entries;
    if (size < 512 || !precond::tar_check_header(data)) return entries;
    size_t t_offset = 0;
    while (t_offset + 512 <= size) {
        const char* header = (const char*)(data + t_offset);
        if (header[0] == '\0') break;
        std::string name(header, 100);
        size_t null_pos = name.find('\0');
        if (null_pos != std::string::npos) name = name.substr(0, null_pos);
        char size_buf[12];
        std::memcpy(size_buf, header + 124, 11);
        size_buf[11] = '\0';
        uint64_t t_fsize = std::strtoull(size_buf, nullptr, 8);
        char typeflag = header[156];
        t_offset += 512;
        if (typeflag == '0' || typeflag == '\0' || typeflag == '5') {
            if (!name.empty()) {
                entries.push_back({std::move(name), t_fsize, 1});
            }
        }
        size_t blocks = (t_fsize + 511) / 512;
        t_offset += blocks * 512;
    }
    return entries;
}

inline std::string describe_algorithm(uint32_t flags) {
    std::vector<std::string> parts;
    if (flags & (1u << 6)) parts.emplace_back("Directory");
    if (flags & (1u << 0)) parts.emplace_back("CDC");
    if (flags & (1u << 1)) parts.emplace_back("TarDemux");
    if (flags & (1u << 2)) parts.emplace_back("Stride");
    if (flags & (1u << 3)) parts.emplace_back("BCJ2+LZMA (x86)");
    if (flags & (1u << 4)) parts.emplace_back("SPARC+LZMA");
    if (flags & (1u << 5)) parts.emplace_back("ZipPrecomp+LZMA");
    if (flags & (1u << 7)) parts.emplace_back("Parallel LZMA");
    if (flags & (1u << 8)) parts.emplace_back("Parallel LZMA2");
    const uint32_t codec_mask = (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 7) | (1u << 8);
    if ((flags & codec_mask) == 0) {
        parts.emplace_back("Parallel BSC (BWT+QLFC)");
    }
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i > 0) out += " + ";
        out += parts[i];
    }
    return out;
}

inline std::string json_escape(const std::string& s) {
    static const char hex_digits[] = "0123456789abcdef";
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (c < 0x20) {
                    out += "\\u00";
                    out.push_back(hex_digits[(c >> 4) & 0x0F]);
                    out.push_back(hex_digits[c & 0x0F]);
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

inline size_t write_pmet_footer(FILE* fp, uint64_t meta_start_offset, const std::string& json_str) {
    if (!json_str.empty() && std::fwrite(json_str.data(), 1, json_str.size(), fp) != json_str.size()) {
        throw std::runtime_error("Failed to write PMET payload");
    }
    uint32_t meta_len = static_cast<uint32_t>(json_str.size());
    uint8_t footer[16];
    std::memcpy(footer, &meta_start_offset, 8);
    std::memcpy(footer + 8, &meta_len, 4);
    std::memcpy(footer + 12, "PMET", 4);
    if (std::fwrite(footer, 1, 16, fp) != 16) {
        throw std::runtime_error("Failed to write PMET footer");
    }
    return json_str.size() + 16;
}

inline bool find_trailer_block(FILE* fp, uint64_t file_sz, uint64_t comp_size, const char target_magic[4], uint64_t& out_off, uint32_t& out_len) {
    if (file_sz < PRISM_HEADER_LEN || comp_size > file_sz || PRISM_HEADER_LEN + comp_size > file_sz) {
        return false;
    }
    const uint64_t payload_end = PRISM_HEADER_LEN + comp_size;
    uint64_t cursor = file_sz;
    while (cursor >= 16 && cursor - 16 >= payload_end) {
        uint8_t tr[16];
        if (_fseeki64(fp, static_cast<long long>(cursor - 16), SEEK_SET) != 0) {
            return false;
        }
        if (std::fread(tr, 1, 16, fp) != 16) {
            return false;
        }
        const bool is_known = (std::memcmp(tr + 12, "PIDX", 4) == 0 ||
                               std::memcmp(tr + 12, "PMET", 4) == 0);
        if (!is_known) {
            return false;
        }
        uint64_t start_off = 0;
        uint32_t blk_len = 0;
        std::memcpy(&start_off, tr, 8);
        std::memcpy(&blk_len, tr + 8, 4);
        if (start_off < payload_end ||
            start_off > cursor - 16 ||
            static_cast<uint64_t>(blk_len) != (cursor - 16 - start_off)) {
            return false;
        }
        if (std::memcmp(tr + 12, target_magic, 4) == 0) {
            out_off = start_off;
            out_len = blk_len;
            return true;
        }
        cursor = start_off;
    }
    return false;
}

inline bool try_read_pmet_json(FILE* fp, uint64_t file_sz, uint64_t comp_size, std::string& out_json) {
    uint64_t meta_off = 0;
    uint32_t meta_len = 0;
    if (!find_trailer_block(fp, file_sz, comp_size, "PMET", meta_off, meta_len)) {
        return false;
    }
    if (meta_len == 0 || meta_len > 1024U * 1024U) {
        return false;
    }
    if (_fseeki64(fp, static_cast<long long>(meta_off), SEEK_SET) != 0) {
        return false;
    }
    std::string buf(meta_len, '\0');
    if (std::fread(buf.data(), 1, meta_len, fp) != meta_len) {
        return false;
    }
    out_json = std::move(buf);
    return true;
}

inline size_t write_pidx_footer(FILE* fp, uint64_t idx_start_offset, const std::vector<PidxEntry>& entries) {
    ByteVec raw;
    raw.reserve(4 + entries.size() * 48);
    uint32_t count = (uint32_t)entries.size();
    raw.insert(raw.end(), (const uint8_t*)&count, (const uint8_t*)&count + 4);
    for (const auto& e : entries) {
        uint16_t path_len = (uint16_t)std::min<size_t>(e.path.size(), 65535);
        raw.insert(raw.end(), (const uint8_t*)&path_len, (const uint8_t*)&path_len + 2);
        raw.insert(raw.end(), e.path.data(), e.path.data() + path_len);
        raw.insert(raw.end(), (const uint8_t*)&e.fsize, (const uint8_t*)&e.fsize + 8);
        raw.push_back(e.kind);
    }

    ByteVec comp_idx;
    {
        codecs::SuppressProgress sp;
        comp_idx = codecs::bsc_parallel_compress(raw.data(), raw.size(), 3, 15, 72, 0);
    }
    uint32_t idx_comp_len = (uint32_t)comp_idx.size();

    if (!comp_idx.empty() && std::fwrite(comp_idx.data(), 1, comp_idx.size(), fp) != comp_idx.size()) {
        throw std::runtime_error("Failed to write PIDX payload");
    }
    uint8_t footer[16];
    std::memcpy(footer, &idx_start_offset, 8);
    std::memcpy(footer + 8, &idx_comp_len, 4);
    std::memcpy(footer + 12, "PIDX", 4);
    if (std::fwrite(footer, 1, 16, fp) != 16) {
        throw std::runtime_error("Failed to write PIDX footer");
    }
    return comp_idx.size() + 16;
}

static ByteVec read_stdin_all() {
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
#endif
    ByteVec out;
    uint8_t buf[1048576];
    while (true) {
        size_t n = std::fread(buf, 1, sizeof(buf), stdin);
        if (n > 0) {
            out.insert(out.end(), buf, buf + n);
        }
        if (n < sizeof(buf)) {
            if (std::ferror(stdin)) {
                throw std::runtime_error("Failed reading from stdin");
            }
            break;
        }
    }
    return out;
}

static void write_stdout_all(const uint8_t* data, size_t len) {
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    if (len > 0 && std::fwrite(data, 1, len, stdout) != len) {
        throw std::runtime_error("Failed writing to stdout");
    }
    std::fflush(stdout);
}

void cmd_compress(const fs::path& input_path, const fs::path& output_path) {
    bool in_stdin = (path_to_utf8(input_path) == "-");
    bool out_stdout = (path_to_utf8(output_path) == "-");
    if (!out_stdout) {
        ensure_can_overwrite_list({output_path});
    }

    struct ProgressGuard {
        explicit ProgressGuard(bool enable) { codecs::g_emit_progress.store(enable, std::memory_order_relaxed); }
        ~ProgressGuard() { codecs::g_emit_progress.store(false, std::memory_order_relaxed); }
    } progress_guard(!out_stdout);
    codecs::reset_payload_progress(0);

    std::ostream& log_os = out_stdout ? std::cerr : std::cout;
    log_os << "[PRISM] Packing & compressing " << input_path << " -> " << output_path
           << (g_fast_mode ? " [--fast]" : (codecs::g_ultra_mode ? " [--ultra]" : "")) << " ...\n";
    if (!out_stdout) {
        std::cout << "[PROGRESS] 5 Scanning/Packing 0 " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " 0\n" << std::flush;
    }
    auto start_time = std::chrono::high_resolution_clock::now();

    ByteVec raw_data;
    precond::TarDemuxResult stream_demux;
    bool stream_dir_demux = false;
    bool is_dir = in_stdin ? false : prism_is_directory(input_path);
    uint32_t flags = 0;
    uint64_t real_orig_size = 0;
    std::vector<PidxEntry> pidx_entries;
    bool build_pidx = false;

    if (is_dir) {
        flags |= (1 << 6);
        if (!g_fast_mode) {
            uint64_t avail_ram = 0, total_ram = 0;
            codecs::available_ram_bytes(avail_ram, total_ram);
            uint64_t budget = codecs::compute_ram_budget();
            const bool low_ram_sys = (total_ram <= (18ULL << 30)) || (avail_ram < (10ULL << 30));
            uint64_t part_limit = low_ram_sys
                ? std::clamp<uint64_t>(budget / 3ULL, 128ULL << 20, 1024ULL << 20)
                : std::clamp<uint64_t>(budget / 2ULL, 256ULL << 20, 2048ULL << 20);
            if (const char* env_pl = std::getenv("PRISM_PART_LIMIT_MB")) {
                long long mb = std::atoll(env_pl);
                if (mb >= 1) part_limit = static_cast<uint64_t>(mb) << 20;
            }

            std::vector<DirectFileKey> mp_files;
            uint64_t total_data_bytes = 0;
            walk_and_sort_directory(input_path, mp_files, total_data_bytes);

            if (!out_stdout && total_data_bytes > part_limit && !mp_files.empty()) {
                bool any_oversize = false;
                for (const auto& fk : mp_files) {
                    if (fk.fsize > part_limit) { any_oversize = true; break; }
                }
                if (any_oversize) {
                    std::vector<DirectFileKey> split_files;
                    split_files.reserve(mp_files.size() + 32);
                    std::string split_manifest;
                    uint64_t next_split_id = 1;
                    for (auto& fk : mp_files) {
                        if (fk.fsize <= part_limit) {
                            split_files.push_back(std::move(fk));
                            continue;
                        }
                        uint64_t sid = next_split_id++;
                        uint64_t n_chunks = (fk.fsize + part_limit - 1) / part_limit;
                        split_manifest += fk.rel_str + "\t" + std::to_string(sid) + "\t" +
                                          std::to_string(n_chunks) + "\t" + std::to_string(fk.fsize) + "\n";
                        for (uint64_t ci = 0; ci < n_chunks; ++ci) {
                            DirectFileKey ch;
#ifdef _WIN32
                            ch.win_path = fk.win_path;
#else
                            ch.fpath = fk.fpath;
#endif
                            char seq_buf[16];
                            std::snprintf(seq_buf, sizeof(seq_buf), "%06llu", static_cast<unsigned long long>(ci));
                            ch.rel_str = "__prism_split__/" + std::to_string(sid) + "/" + seq_buf;
                            ch.lower_ext = fk.lower_ext;
                            ch.ext_rank = fk.ext_rank;
                            ch.src_offset = ci * part_limit;
                            ch.fsize = std::min<uint64_t>(part_limit, fk.fsize - ch.src_offset);
                            split_files.push_back(std::move(ch));
                        }
                    }
                    if (!split_manifest.empty()) {
                        DirectFileKey mf;
                        mf.rel_str = "__prism_split_manifest__.tsv";
                        mf.is_virtual = true;
                        mf.fsize = split_manifest.size();
                        mf.b_id = precond::BUCKET_TEXT;
                        mf.cached_data.assign(split_manifest.begin(), split_manifest.end());
                        total_data_bytes += mf.fsize;
                        split_files.push_back(std::move(mf));
                    }
                    mp_files = std::move(split_files);
                }

                std::vector<std::pair<size_t, size_t>> parts;
                size_t p_start = 0;
                uint64_t p_bytes = 0;
                for (size_t i = 0; i < mp_files.size(); ++i) {
                    if (i > p_start && p_bytes + mp_files[i].fsize > part_limit) {
                        parts.emplace_back(p_start, i);
                        p_start = i;
                        p_bytes = 0;
                    }
                    p_bytes += mp_files[i].fsize;
                }
                if (p_start < mp_files.size()) parts.emplace_back(p_start, mp_files.size());

                if (output_path.has_parent_path()) {
                    fs::path parent = output_path.parent_path();
                    if (!parent.empty() && !prism_exists(parent)) prism_create_directories(parent);
                }
                std::string out_pstr = path_to_utf8(output_path);
                FILE* fp = prism_fopen(output_path, "w+b");
                if (!fp) throw std::runtime_error("Failed to open file for writing: " + out_pstr);
                std::setvbuf(fp, nullptr, _IOFBF, 4 * 1024 * 1024);

                uint8_t hdr[PRISM_HEADER_LEN] = {0};
                if (std::fwrite(hdr, 1, PRISM_HEADER_LEN, fp) != PRISM_HEADER_LEN) {
                    std::fclose(fp);
                    throw std::runtime_error("Failed to write multi-part header: " + out_pstr);
                }
                uint32_t part_count = static_cast<uint32_t>(parts.size());
                if (std::fwrite(&part_count, 1, 4, fp) != 4) {
                    std::fclose(fp);
                    throw std::runtime_error("Failed to write multi-part count: " + out_pstr);
                }
                uint64_t outer_comp_size = 4;
                uint64_t outer_orig_size = 0;
                uint64_t total_mp_bucket_bytes = total_data_bytes;
                std::atomic<uint64_t> global_packed{0};

                const bool do_prefetch = (parts.size() > 1 && avail_ram > part_limit * 4ULL + (2048ULL << 20));
                std::future<std::pair<precond::TarDemuxResult, uint64_t>> next_fut;
                auto launch_pack = [&](size_t pi_idx, bool emit_p, int io_th) -> std::pair<precond::TarDemuxResult, uint64_t> {
                    uint64_t pdir_sz = 0;
                    auto dm = pack_files_slice_to_tar_demux(
                        mp_files, parts[pi_idx].first, parts[pi_idx].second,
                        pdir_sz, emit_p, emit_p ? 0ULL : total_data_bytes, global_packed, io_th);
                    return {std::move(dm), pdir_sz};
                };

                auto part0_pack = launch_pack(0, true, 0);
                std::cout << "[PROGRESS] 20 Preconditioning 0 " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " 0\n" << std::flush;
                std::cout << "[PROGRESS] 20 Compressing 0 " << total_mp_bucket_bytes << " 0\n" << std::flush;
                codecs::reset_payload_progress(total_mp_bucket_bytes);

                try {
                    for (size_t pi = 0; pi < parts.size(); ++pi) {
                        std::pair<precond::TarDemuxResult, uint64_t> cur_pack = (pi == 0)
                            ? std::move(part0_pack)
                            : (next_fut.valid() ? next_fut.get() : launch_pack(pi, false, 0));

                        if (do_prefetch && pi + 1 < parts.size()) {
                            next_fut = std::async(std::launch::async, [&, pi]() {
                                return launch_pack(pi + 1, false, 2);
                            });
                        }

                        uint64_t part_pdir_size = cur_pack.second;
                        outer_orig_size += part_pdir_size;

                        uint16_t pref_len = 0;
                        uint64_t part_len = 0;
                        long long meta_pos = _ftelli64(fp);
                        std::fwrite(&pref_len, 1, 2, fp);
                        std::fwrite(&part_len, 1, 8, fp);
                        uint8_t phdr[PRISM_HEADER_LEN] = {0};
                        std::fwrite(phdr, 1, PRISM_HEADER_LEN, fp);

                        uint32_t p_sub_flags = 0;
                        uint64_t p_comp64 = 0;
                        uint32_t p_crc32 = 0;
                        compress_tar_demux_to_file(cur_pack.first, p_sub_flags, false, fp, p_comp64, &p_crc32);

                        long long end_pos = _ftelli64(fp);
                        part_len = PRISM_HEADER_LEN + p_comp64;
                        uint32_t p_flags = p_sub_flags | (1u << 6);
                        write_prism_v2_header(phdr, p_flags, part_pdir_size, p_comp64, p_crc32);
                        _fseeki64(fp, meta_pos + 2, SEEK_SET);
                        std::fwrite(&part_len, 1, 8, fp);
                        std::fwrite(phdr, 1, PRISM_HEADER_LEN, fp);
                        _fseeki64(fp, end_pos, SEEK_SET);
                        outer_comp_size += 10ULL + part_len;

                        for (size_t i = parts[pi].first; i < parts[pi].second; ++i) {
                            std::string().swap(mp_files[i].rel_str);
                            std::string().swap(mp_files[i].lower_ext);
#ifdef _WIN32
                            std::wstring().swap(mp_files[i].win_path);
#endif
                        }
                    }
                    codecs::reset_payload_progress(0);
                    uint32_t outer_flags = (1u << 6) | (1u << 9);
                    uint32_t outer_crc = fast_crc32_file(fp, PRISM_HEADER_LEN, outer_comp_size);
                    write_prism_v2_header(hdr, outer_flags, outer_orig_size, outer_comp_size, outer_crc);
                    _fseeki64(fp, 0, SEEK_SET);
                    std::fwrite(hdr, 1, PRISM_HEADER_LEN, fp);
                    _fseeki64(fp, 0, SEEK_END);
                } catch (...) {
                    if (next_fut.valid()) {
                        try { next_fut.get(); } catch (...) {}
                    }
                    codecs::reset_payload_progress(0);
                    std::fclose(fp);
                    throw;
                }
                if (std::fclose(fp) != 0) {
                    throw std::runtime_error("Failed to close output archive: " + out_pstr);
                }
                std::cout << "[PROGRESS] 100 Done " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " " << prism::codecs::g_prog_comp_bytes.load(std::memory_order_relaxed) << "\n" << std::flush;
                auto end_time = std::chrono::high_resolution_clock::now();
                std::chrono::duration<double, std::milli> elapsed = end_time - start_time;
                std::cout << "[PRISM] Multi-part (" << parts.size() << " parts) compression complete! ("
                          << outer_orig_size << " -> " << (PRISM_HEADER_LEN + outer_comp_size) << " bytes, " << elapsed.count() << " ms)\n";
                return;
            }

            std::atomic<uint64_t> global_packed{0};
            bool needs_pidx = false;
            if (!out_stdout) {
                for (const auto& fk : mp_files) {
                    if (fk.rel_str == "__prism_dedup_links__.tsv" || fk.rel_str == "__prism_split_manifest__.tsv") {
                        needs_pidx = true;
                        break;
                    }
                }
            }
            if (needs_pidx) {
                pidx_entries.reserve(mp_files.size());
                for (const auto& fk : mp_files) {
                    pidx_entries.push_back(PidxEntry{fk.rel_str, fk.fsize, 0});
                }
                build_pidx = true;
            } else {
                build_pidx = false;
            }
            auto demux_res = pack_files_slice_to_tar_demux(
                mp_files, 0, mp_files.size(), real_orig_size, !out_stdout, total_data_bytes, global_packed, 0);
            std::vector<DirectFileKey>().swap(mp_files);
            if (!out_stdout) {
                std::cout << "[PROGRESS] 20 Preconditioning 0 " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " 0\n" << std::flush;
                std::cout << "[PROGRESS] 20 Compressing 0 " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " 0\n" << std::flush;
            }
            uint64_t total_bucket_bytes = 0;
            for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
                total_bucket_bytes += static_cast<uint64_t>(demux_res.buckets[b].size());
            }
            codecs::reset_payload_progress(total_bucket_bytes);
            if (out_stdout) {
                uint32_t sub_flags = 0;
                raw_data = compress_tar_demux(demux_res, sub_flags, false);
                flags |= sub_flags;
            } else {
                stream_demux = std::move(demux_res);
                stream_dir_demux = true;
            }
        } else {
            auto packed_dir = pack_directory(input_path);
            real_orig_size = (uint64_t)packed_dir.size();
            pidx_entries = extract_pidx_from_pdir(packed_dir.data(), packed_dir.size());
            build_pidx = true;

            std::cout << "[PROGRESS] 20 Preconditioning 0 " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " 0\n" << std::flush;
            precond::CdcResult cdc_res = precond::cdc_encode(packed_dir.data(), packed_dir.size());
            if (cdc_res.applied) {
                flags |= (1 << 0);
                ByteVec table_comp;
                {
                    codecs::SuppressProgress sp;
                    table_comp = codecs::bsc_parallel_compress(cdc_res.chunk_table.data(), cdc_res.chunk_table.size(), 3, 15, 72, 0);
                }
                uint32_t sub_flags = 0;
                std::cout << "[PROGRESS] 20 Compressing 0 " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " 0\n" << std::flush;
                codecs::reset_payload_progress(static_cast<uint64_t>(cdc_res.unique_payload.size()));
                const bool cdc_is_text = (cdc_res.unique_payload.size() >= 64) &&
                    is_predominantly_text(cdc_res.unique_payload.data(), std::min<size_t>(cdc_res.unique_payload.size(), 8192));
                ByteVec payload_comp;
                if (cdc_is_text) {
                    payload_comp = codecs::bsc_parallel_compress(cdc_res.unique_payload.data(), cdc_res.unique_payload.size(), LIBBSC_CODER_QLFC_FAST, 14, 64, 0);
                } else {
                    sub_flags |= (1u << 8);
                    const int fd = (codecs::g_comp_level <= 1) ? 2 : 4;
                    const int fm = (codecs::g_comp_level <= 1) ? 4 : 8;
                    const int fl = (codecs::g_comp_level <= 1) ? 1 : 3;
                    payload_comp = codecs::lzma2_parallel_compress(cdc_res.unique_payload.data(), cdc_res.unique_payload.size(), fd, 16, fm, 0, 3, 0, 2, fl);
                }
                flags |= sub_flags;

                uint64_t up_orig_size = (uint64_t)cdc_res.unique_payload.size();
                ByteVec container;
                uint32_t tbl_sz = (uint32_t)table_comp.size();
                const uint8_t* ptbl = (const uint8_t*)&tbl_sz;
                container.insert(container.end(), ptbl, ptbl + 4);
                container.insert(container.end(), table_comp.begin(), table_comp.end());
                const uint8_t* pup = (const uint8_t*)&up_orig_size;
                container.insert(container.end(), pup, pup + 8);
                container.insert(container.end(), payload_comp.begin(), payload_comp.end());
                raw_data = std::move(container);
            } else {
                auto demux_res = pack_dir_to_tar_demux(packed_dir.data(), packed_dir.size());
                ByteVec().swap(packed_dir);
                std::cout << "[PROGRESS] 20 Compressing 0 " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " 0\n" << std::flush;
                uint64_t total_bucket_bytes = 0;
                for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
                    total_bucket_bytes += static_cast<uint64_t>(demux_res.buckets[b].size());
                }
                codecs::reset_payload_progress(total_bucket_bytes);
                uint32_t sub_flags = 0;
                raw_data = compress_tar_demux(demux_res, sub_flags, false);
                flags |= sub_flags;
                flags |= (1 << 6);
            }
        }
    } else if (in_stdin) {
        ByteVec file_bytes = read_stdin_all();
        real_orig_size = (uint64_t)file_bytes.size();
        uint32_t sub_flags = 0;
        raw_data = compress_stream(file_bytes.data(), file_bytes.size(), sub_flags);
        flags |= sub_flags;
        if (flags & (1 << 1)) {
            pidx_entries = extract_pidx_from_tar(file_bytes.data(), file_bytes.size());
            build_pidx = !pidx_entries.empty();
        }
    } else {
        auto file_bytes = read_file_raw(input_path);
        real_orig_size = (uint64_t)file_bytes.size;
        if (!out_stdout) {
            std::cout << "[PROGRESS] 20 Preconditioning 0 " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " 0\n" << std::flush;
            std::cout << "[PROGRESS] 20 Compressing 0 " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " 0\n" << std::flush;
        }
        uint32_t sub_flags = 0;
        raw_data = compress_stream(file_bytes.data(), file_bytes.size, sub_flags);
        flags |= sub_flags;
        if (flags & (1 << 1)) {
            pidx_entries = extract_pidx_from_tar(file_bytes.data(), file_bytes.size);
            build_pidx = !pidx_entries.empty();
        }
    }

    uint64_t comp_size = stream_dir_demux ? 0ULL : static_cast<uint64_t>(raw_data.size());
    uint32_t payload_crc = stream_dir_demux ? 0u : fast_crc32_parallel(raw_data.data(), raw_data.size());
    uint8_t hdr[PRISM_HEADER_LEN];
    write_prism_v2_header(hdr, flags, real_orig_size, comp_size, payload_crc);

    if (out_stdout) {
        codecs::reset_payload_progress(0);
        write_stdout_all(hdr, PRISM_HEADER_LEN);
        if (!raw_data.empty()) {
            write_stdout_all(raw_data.data(), raw_data.size());
        }
        auto end_time = std::chrono::high_resolution_clock::now();
        std::chrono::duration<double, std::milli> elapsed = end_time - start_time;
        std::cerr << "[PRISM] Streamed archive (" << real_orig_size << " -> " << (PRISM_HEADER_LEN + comp_size) << " bytes, "
                  << elapsed.count() << " ms)\n";
        return;
    }

    if (!stream_dir_demux) {
        codecs::reset_payload_progress(0);
        std::cout << "[PROGRESS] 95 Writing " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " " << prism::codecs::g_prog_comp_bytes.load(std::memory_order_relaxed) << "\n" << std::flush;
    }
    if (output_path.has_parent_path()) {
        fs::path parent = output_path.parent_path();
        if (!parent.empty() && !prism_exists(parent)) {
            prism_create_directories(parent);
        }
    }

    std::string out_pstr = path_to_utf8(output_path);
    FILE* fp = prism_fopen(output_path, "wb");
    if (!fp) {
        codecs::reset_payload_progress(0);
        throw std::runtime_error("Failed to open file for writing: " + out_pstr);
    }
    std::setvbuf(fp, nullptr, _IOFBF, 4 * 1024 * 1024);

    uint64_t total_archive_size = PRISM_HEADER_LEN + comp_size;
    std::chrono::duration<double, std::milli> elapsed{0.0};
    try {
        if (std::fwrite(hdr, 1, PRISM_HEADER_LEN, fp) != PRISM_HEADER_LEN) {
            throw std::runtime_error("Failed to write archive header: " + out_pstr);
        }
        if (stream_dir_demux) {
            uint32_t sub_flags = 0;
            uint32_t dm_crc = 0;
            compress_tar_demux_to_file(stream_demux, sub_flags, false, fp, comp_size, &dm_crc);
            codecs::reset_payload_progress(0);
            std::cout << "[PROGRESS] 95 Writing " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " " << prism::codecs::g_prog_comp_bytes.load(std::memory_order_relaxed) << "\n" << std::flush;
            flags |= sub_flags;
            flags |= (1u << 6);
            write_prism_v2_header(hdr, flags, real_orig_size, comp_size, dm_crc);
            long long end_pos = _ftelli64(fp);
            _fseeki64(fp, 0, SEEK_SET);
            if (std::fwrite(hdr, 1, PRISM_HEADER_LEN, fp) != PRISM_HEADER_LEN) {
                throw std::runtime_error("Failed to update archive header: " + out_pstr);
            }
            _fseeki64(fp, end_pos, SEEK_SET);
            total_archive_size = PRISM_HEADER_LEN + comp_size;
        } else if (!raw_data.empty()) {
            if (std::fwrite(raw_data.data(), 1, raw_data.size(), fp) != raw_data.size()) {
                throw std::runtime_error("Failed to write archive payload: " + out_pstr);
            }
            ByteVec().swap(raw_data);
        }
        if (build_pidx) {
            total_archive_size += (uint64_t)write_pidx_footer(fp, PRISM_HEADER_LEN + comp_size, pidx_entries);
        }
        auto end_time = std::chrono::high_resolution_clock::now();
        elapsed = end_time - start_time;

        if (g_embed_meta) {
            std::string raw_src =
#ifdef _WIN32
                win_wide_to_utf8(input_path.wstring().c_str());
#else
                input_path.string();
#endif
            while (raw_src.size() > 1 && (raw_src.back() == '/' || raw_src.back() == '\\')) {
                if (raw_src.size() == 3 && raw_src[1] == ':') break;
                raw_src.pop_back();
            }
            size_t last_sep = raw_src.find_last_of("/\\");
            std::string source_name = (last_sep == std::string::npos) ? raw_src : raw_src.substr(last_sep + 1);
            if (source_name.empty()) source_name = raw_src;

            std::time_t now_t = std::time(nullptr);
            std::tm utc_tm = {};
#ifdef _WIN32
            gmtime_s(&utc_tm, &now_t);
#else
            gmtime_r(&now_t, &utc_tm);
#endif
            char utc_buf[32] = {0};
            std::strftime(utc_buf, sizeof(utc_buf), "%Y-%m-%dT%H:%M:%SZ", &utc_tm);

            const std::string alg_esc = json_escape(describe_algorithm(flags));
            const std::string src_esc = json_escape(source_name);
            const double enc_ms = elapsed.count();
            const int threads = codecs::global_thread_limit();
            const uint64_t base_archive_size = total_archive_size;

            auto build_pmet_json = [&](uint64_t cand_archive_bytes) -> std::string {
                double cand_ratio = real_orig_size > 0
                    ? (static_cast<double>(cand_archive_bytes) / static_cast<double>(real_orig_size)) * 100.0
                    : 0.0;
                double cand_savings = real_orig_size > 0 ? (100.0 - cand_ratio) : 0.0;
                std::ostringstream oss;
                oss << "{\"prism_version\":" << PRISM_VERSION
                    << ",\"preset\":\"" << (g_fast_mode ? "Fast" : (codecs::g_ultra_mode ? "Ultra" : (codecs::g_comp_level == 5 ? "Normal" : ("Level " + std::to_string(codecs::g_comp_level))))) << "\""
                    << ",\"algorithm\":\"" << alg_esc << "\""
                    << ",\"flags\":" << flags
                    << ",\"orig_bytes\":" << real_orig_size
                    << ",\"payload_bytes\":" << comp_size
                    << ",\"archive_bytes\":" << cand_archive_bytes
                    << ",\"ratio_pct\":" << std::fixed << std::setprecision(4) << cand_ratio
                    << ",\"savings_pct\":" << std::fixed << std::setprecision(4) << cand_savings
                    << ",\"enc_ms\":" << std::fixed << std::setprecision(2) << enc_ms
                    << ",\"threads\":" << threads
                    << ",\"is_dir\":" << (is_dir ? "true" : "false")
                    << ",\"source_name\":\"" << src_esc << "\""
                    << ",\"created_utc\":\"" << utc_buf << "\"}";
                return oss.str();
            };

            uint64_t est_archive_bytes = base_archive_size;
            uint64_t next_archive_bytes = base_archive_size;
            std::string pmet_json;
            for (int iter = 0; iter < 5; ++iter) {
                pmet_json = build_pmet_json(est_archive_bytes);
                next_archive_bytes = base_archive_size + static_cast<uint64_t>(pmet_json.size()) + 16ULL;
                if (next_archive_bytes == est_archive_bytes) {
                    break;
                }
                est_archive_bytes = next_archive_bytes;
            }
            if (next_archive_bytes != est_archive_bytes) {
                uint64_t target_bytes = std::max(est_archive_bytes, next_archive_bytes);
                pmet_json = build_pmet_json(target_bytes);
                uint64_t actual = base_archive_size + static_cast<uint64_t>(pmet_json.size()) + 16ULL;
                if (actual < target_bytes && !pmet_json.empty() && pmet_json.back() == '}') {
                    pmet_json.insert(pmet_json.size() - 1, static_cast<size_t>(target_bytes - actual), ' ');
                }
            }
            total_archive_size += static_cast<uint64_t>(write_pmet_footer(fp, total_archive_size, pmet_json));
        }
    } catch (...) {
        std::fclose(fp);
        codecs::reset_payload_progress(0);
        throw;
    }
    if (std::fclose(fp) != 0) {
        throw std::runtime_error("Failed to close output archive: " + out_pstr);
    }
    std::cout << "[PROGRESS] 100 Done " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " " << prism::codecs::g_prog_comp_bytes.load(std::memory_order_relaxed) << "\n" << std::flush;

    double ratio = real_orig_size > 0 ? (double)total_archive_size / real_orig_size * 100.0 : 0.0;
    std::cout << "[PRISM] Compression successful!\n"
              << "  Original Size : " << real_orig_size << " bytes\n"
              << "  Archive Size  : " << total_archive_size << " bytes (" << ratio << "% of original)\n"
              << "  Time Elapsed  : " << elapsed.count() << " ms\n";
}

void cmd_repack(const fs::path& input_path, const fs::path& output_path) {
    ensure_can_overwrite_list({output_path});

    struct ProgressGuard {
        ProgressGuard() { codecs::g_emit_progress.store(true, std::memory_order_relaxed); }
        ~ProgressGuard() { codecs::g_emit_progress.store(false, std::memory_order_relaxed); }
    } progress_guard;
    codecs::reset_payload_progress(0);

    std::cout << "[PRISM] Streaming repack " << path_to_utf8(input_path) << " -> " << path_to_utf8(output_path)
              << (g_fast_mode ? " [--fast]" : (codecs::g_ultra_mode ? " [--ultra]" : "")) << " ...\n";
    auto start_time = std::chrono::high_resolution_clock::now();

    repack::MappedFile mapped;
    std::string map_err;
    if (!mapped.open(input_path, map_err)) {
        throw std::runtime_error(map_err);
    }
    const uint8_t* mdata = mapped.data();
    const size_t msize = mapped.size();
    if (msize == 0) {
        throw repack::RepackExitCode(3, "Archive is empty");
    }

    std::string input_utf8 =
#ifdef _WIN32
        win_wide_to_utf8(input_path.wstring().c_str());
#else
        input_path.string();
#endif
    std::string lext = lower_ext_of(input_utf8);
    const bool looks_zip = (msize >= 4 && ((mdata[0] == 'P' && mdata[1] == 'K' && mdata[2] == 3 && mdata[3] == 4) ||
                                           (mdata[0] == 'P' && mdata[1] == 'K' && mdata[2] == 5 && mdata[3] == 6))) ||
                           (lext == ".zip" || lext == ".jar" || lext == ".whl" || lext == ".apk" || lext == ".docx" || lext == ".xlsx" || lext == ".pptx");
    const bool looks_gz = (msize >= 18 && mdata[0] == 0x1F && mdata[1] == 0x8B && mdata[2] == 0x08);
    const bool looks_tar = (!looks_zip && !looks_gz && msize >= 512 && repack::tar_header_checksum_ok(mdata));

    uint64_t avail_ram = 0, total_ram = 0;
    codecs::available_ram_bytes(avail_ram, total_ram);
    uint64_t budget = codecs::compute_ram_budget();
    const bool low_ram_sys = (total_ram <= (18ULL << 30)) || (avail_ram < (10ULL << 30));
    uint64_t part_limit = low_ram_sys
        ? std::clamp<uint64_t>(budget / 3ULL, 128ULL << 20, 1024ULL << 20)
        : std::clamp<uint64_t>(budget / 2ULL, 256ULL << 20, 2048ULL << 20);
    if (const char* env_pl = std::getenv("PRISM_PART_LIMIT_MB")) {
        long long mb = std::atoll(env_pl);
        if (mb >= 1) part_limit = static_cast<uint64_t>(mb) << 20;
    }

    std::vector<DirectFileKey> mp_files;
    uint64_t total_data_bytes = 0;
    const uint8_t* zip_base = nullptr;
    size_t zip_size = 0;

    if (looks_zip) {
        auto entries = repack::parse_zip_mapped(mdata, msize);
        if (entries.empty()) {
            throw repack::RepackExitCode(3, "ZIP archive contains no regular files");
        }
        mp_files.reserve(entries.size());
        for (auto& e : entries) {
            if (e.uncomp_size > part_limit) {
                throw repack::RepackExitCode(3, "ZIP entry exceeds streaming multi-part limit: " + e.rel_str);
            }
            DirectFileKey fk;
            fk.rel_str = std::move(e.rel_str);
            fk.lower_ext = lower_ext_of(fk.rel_str);
            fk.ext_rank = ext_cluster_rank(fk.lower_ext);
            fk.fsize = e.uncomp_size;
            fk.is_zip_entry = true;
            fk.zip_method = e.method;
            fk.zip_data_off = e.data_off;
            fk.zip_comp_size = e.comp_size;
            fk.zip_crc32 = e.crc32;
            total_data_bytes += fk.fsize;
            mp_files.push_back(std::move(fk));
        }
        zip_base = mdata;
        zip_size = msize;
    } else if (looks_gz) {
        const size_t gz_ram_cap = static_cast<size_t>(std::min<uint64_t>(512ULL << 20, std::max<uint64_t>(64ULL << 20, budget / 3ULL)));
        std::vector<uint8_t> inflated = repack::inflate_gzip_mapped(mdata, msize, gz_ram_cap);
        bool valid_tar = false;
        auto tar_entries = repack::parse_tar_buffer(inflated.data(), inflated.size(), valid_tar);
        if (valid_tar && !tar_entries.empty()) {
            mp_files.reserve(tar_entries.size());
            for (auto& te : tar_entries) {
                DirectFileKey fk;
                fk.rel_str = std::move(te.rel_str);
                fk.lower_ext = lower_ext_of(fk.rel_str);
                fk.ext_rank = ext_cluster_rank(fk.lower_ext);
                fk.fsize = te.fsize;
                fk.is_virtual = true;
                if (te.fsize > 0) {
                    const uint8_t* p0 = inflated.data() + te.data_off;
                    fk.cached_data.assign(p0, p0 + static_cast<size_t>(te.fsize));
                }
                total_data_bytes += fk.fsize;
                mp_files.push_back(std::move(fk));
            }
            std::vector<uint8_t>().swap(inflated);
        } else {
            std::string inner_name = path_to_utf8(input_path.filename());
            if (lext == ".gz" && inner_name.size() > 3) {
                inner_name.resize(inner_name.size() - 3);
            } else if (lext == ".tgz" && inner_name.size() > 4) {
                inner_name.resize(inner_name.size() - 4);
                inner_name += ".tar";
            }
            if (inner_name.empty()) inner_name = "data";
            DirectFileKey fk;
            fk.rel_str = repack::sanitize_archive_rel_path(std::move(inner_name));
            if (fk.rel_str.empty()) fk.rel_str = "data";
            fk.lower_ext = lower_ext_of(fk.rel_str);
            fk.ext_rank = ext_cluster_rank(fk.lower_ext);
            fk.fsize = inflated.size();
            fk.is_virtual = true;
            fk.cached_data = std::move(inflated);
            total_data_bytes = fk.fsize;
            mp_files.push_back(std::move(fk));
        }
    } else if (looks_tar) {
        bool valid_tar = false;
        auto tar_entries = repack::parse_tar_buffer(mdata, msize, valid_tar);
        if (!valid_tar || tar_entries.empty()) {
            throw repack::RepackExitCode(3, "TAR archive invalid or empty");
        }
        mp_files.reserve(tar_entries.size());
        for (auto& te : tar_entries) {
            DirectFileKey fk;
#ifdef _WIN32
            fk.win_path = win_long_path(input_path);
#else
            fk.fpath = input_path;
#endif
            fk.src_offset = te.data_off;
            fk.rel_str = std::move(te.rel_str);
            fk.lower_ext = lower_ext_of(fk.rel_str);
            fk.ext_rank = ext_cluster_rank(fk.lower_ext);
            fk.fsize = te.fsize;
            total_data_bytes += fk.fsize;
            mp_files.push_back(std::move(fk));
        }
    } else {
        throw repack::RepackExitCode(3, "Archive format requires external extractor fallback");
    }

    sort_direct_file_keys(mp_files);
    std::cout << "[PROGRESS] 5 Scanning/Packing 0 " << total_data_bytes << " 0\n" << std::flush;

    if (output_path.has_parent_path()) {
        fs::path parent = output_path.parent_path();
        if (!parent.empty() && !prism_exists(parent)) {
            prism_create_directories(parent);
        }
    }

    std::string out_pstr = path_to_utf8(output_path);
    FILE* fp = prism_fopen(output_path, "w+b");
    if (!fp) {
        throw std::runtime_error("Failed to open file for writing: " + out_pstr);
    }
    std::setvbuf(fp, nullptr, _IOFBF, 4 * 1024 * 1024);

    uint64_t total_archive_size = 0;
    uint64_t real_orig_size = 0;
    uint64_t comp_size = 0;
    uint32_t flags = (1u << 6);

    try {
        if (total_data_bytes > part_limit && mp_files.size() > 1) {
            std::vector<std::pair<size_t, size_t>> parts;
            size_t p_start = 0;
            uint64_t p_bytes = 0;
            for (size_t i = 0; i < mp_files.size(); ++i) {
                if (i > p_start && p_bytes + mp_files[i].fsize > part_limit) {
                    parts.emplace_back(p_start, i);
                    p_start = i;
                    p_bytes = 0;
                }
                p_bytes += mp_files[i].fsize;
            }
            if (p_start < mp_files.size()) parts.emplace_back(p_start, mp_files.size());

            uint8_t hdr[PRISM_HEADER_LEN] = {0};
            std::fwrite(hdr, 1, PRISM_HEADER_LEN, fp);
            uint32_t part_count = static_cast<uint32_t>(parts.size());
            std::fwrite(&part_count, 1, 4, fp);
            uint64_t outer_comp_size = 4;
            uint64_t outer_orig_size = 0;
            std::atomic<uint64_t> global_packed{0};

            for (size_t pi = 0; pi < parts.size(); ++pi) {
                uint64_t pdir_sz = 0;
                auto dm = pack_files_slice_to_tar_demux(
                    mp_files, parts[pi].first, parts[pi].second,
                    pdir_sz, pi == 0, total_data_bytes, global_packed, 0, zip_base, zip_size);
                outer_orig_size += pdir_sz;
                uint16_t pref_len = 0;
                uint64_t part_len = 0;
                long long meta_pos = _ftelli64(fp);
                std::fwrite(&pref_len, 1, 2, fp);
                std::fwrite(&part_len, 1, 8, fp);
                uint8_t phdr[PRISM_HEADER_LEN] = {0};
                std::fwrite(phdr, 1, PRISM_HEADER_LEN, fp);
                uint32_t p_sub_flags = 0;
                uint64_t p_comp64 = 0;
                uint32_t p_crc32 = 0;
                compress_tar_demux_to_file(dm, p_sub_flags, false, fp, p_comp64, &p_crc32);
                long long end_pos = _ftelli64(fp);
                part_len = PRISM_HEADER_LEN + p_comp64;
                uint32_t p_flags = p_sub_flags | (1u << 6);
                write_prism_v2_header(phdr, p_flags, pdir_sz, p_comp64, p_crc32);
                _fseeki64(fp, meta_pos + 2, SEEK_SET);
                std::fwrite(&part_len, 1, 8, fp);
                std::fwrite(phdr, 1, PRISM_HEADER_LEN, fp);
                _fseeki64(fp, end_pos, SEEK_SET);
                outer_comp_size += 10ULL + part_len;
            }
            uint32_t outer_flags = (1u << 6) | (1u << 9);
            uint32_t outer_crc = fast_crc32_file(fp, PRISM_HEADER_LEN, outer_comp_size);
            write_prism_v2_header(hdr, outer_flags, outer_orig_size, outer_comp_size, outer_crc);
            _fseeki64(fp, 0, SEEK_SET);
            std::fwrite(hdr, 1, PRISM_HEADER_LEN, fp);
            _fseeki64(fp, 0, SEEK_END);
            flags = outer_flags;
            real_orig_size = outer_orig_size;
            comp_size = outer_comp_size;
            total_archive_size = PRISM_HEADER_LEN + outer_comp_size;
        } else {
            std::atomic<uint64_t> global_packed{0};
            auto demux_res = pack_files_slice_to_tar_demux(
                mp_files, 0, mp_files.size(), real_orig_size, true, total_data_bytes, global_packed, 0, zip_base, zip_size);
            std::vector<DirectFileKey>().swap(mp_files);
            uint64_t total_bucket_bytes = 0;
            for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
                total_bucket_bytes += static_cast<uint64_t>(demux_res.buckets[b].size());
            }
            std::cout << "[PROGRESS] 20 Compressing 0 " << total_bucket_bytes << " 0\n" << std::flush;
            codecs::reset_payload_progress(total_bucket_bytes);
            uint8_t hdr[PRISM_HEADER_LEN] = {0};
            std::fwrite(hdr, 1, PRISM_HEADER_LEN, fp);
            uint32_t sub_flags = 0;
            uint32_t dm_crc = 0;
            compress_tar_demux_to_file(demux_res, sub_flags, false, fp, comp_size, &dm_crc);
            flags |= sub_flags;
            write_prism_v2_header(hdr, flags, real_orig_size, comp_size, dm_crc);
            long long end_pos = _ftelli64(fp);
            _fseeki64(fp, 0, SEEK_SET);
            if (std::fwrite(hdr, 1, PRISM_HEADER_LEN, fp) != PRISM_HEADER_LEN) {
                throw std::runtime_error("Failed to update archive header: " + out_pstr);
            }
            _fseeki64(fp, end_pos, SEEK_SET);
            total_archive_size = PRISM_HEADER_LEN + comp_size;
        }
        auto end_time_pmet = std::chrono::high_resolution_clock::now();
        std::chrono::duration<double, std::milli> elapsed_pmet = end_time_pmet - start_time;
        if (g_embed_meta) {
            std::string raw_src = input_utf8;
            while (raw_src.size() > 1 && (raw_src.back() == '/' || raw_src.back() == '\\')) {
                if (raw_src.size() == 3 && raw_src[1] == ':') break;
                raw_src.pop_back();
            }
            size_t last_sep = raw_src.find_last_of("/\\");
            std::string source_name = (last_sep == std::string::npos) ? raw_src : raw_src.substr(last_sep + 1);
            if (source_name.empty()) source_name = raw_src;

            std::time_t now_t = std::time(nullptr);
            std::tm utc_tm = {};
#ifdef _WIN32
            gmtime_s(&utc_tm, &now_t);
#else
            gmtime_r(&now_t, &utc_tm);
#endif
            char utc_buf[32] = {0};
            std::strftime(utc_buf, sizeof(utc_buf), "%Y-%m-%dT%H:%M:%SZ", &utc_tm);

            const std::string alg_esc = json_escape(describe_algorithm(flags));
            const std::string src_esc = json_escape(source_name);
            const double enc_ms = elapsed_pmet.count();
            const int threads = codecs::global_thread_limit();
            const uint64_t base_archive_size = total_archive_size;
            const bool is_dir_flag = (flags & (1u << 6)) != 0;

            auto build_pmet_json = [&](uint64_t cand_archive_bytes) -> std::string {
                double cand_ratio = real_orig_size > 0
                    ? (static_cast<double>(cand_archive_bytes) / static_cast<double>(real_orig_size)) * 100.0
                    : 0.0;
                double cand_savings = real_orig_size > 0 ? (100.0 - cand_ratio) : 0.0;
                std::ostringstream oss;
                oss << "{\"prism_version\":" << PRISM_VERSION
                    << ",\"preset\":\"" << (g_fast_mode ? "Fast" : (codecs::g_ultra_mode ? "Ultra" : (codecs::g_comp_level == 5 ? "Normal" : ("Level " + std::to_string(codecs::g_comp_level))))) << "\""
                    << ",\"algorithm\":\"" << alg_esc << "\""
                    << ",\"flags\":" << flags
                    << ",\"orig_bytes\":" << real_orig_size
                    << ",\"payload_bytes\":" << comp_size
                    << ",\"archive_bytes\":" << cand_archive_bytes
                    << ",\"ratio_pct\":" << std::fixed << std::setprecision(4) << cand_ratio
                    << ",\"savings_pct\":" << std::fixed << std::setprecision(4) << cand_savings
                    << ",\"enc_ms\":" << std::fixed << std::setprecision(2) << enc_ms
                    << ",\"threads\":" << threads
                    << ",\"is_dir\":" << (is_dir_flag ? "true" : "false")
                    << ",\"source_name\":\"" << src_esc << "\""
                    << ",\"created_utc\":\"" << utc_buf << "\"}";
                return oss.str();
            };

            uint64_t est_archive_bytes = base_archive_size;
            uint64_t next_archive_bytes = base_archive_size;
            std::string pmet_json;
            for (int iter = 0; iter < 5; ++iter) {
                pmet_json = build_pmet_json(est_archive_bytes);
                next_archive_bytes = base_archive_size + static_cast<uint64_t>(pmet_json.size()) + 16ULL;
                if (next_archive_bytes == est_archive_bytes) {
                    break;
                }
                est_archive_bytes = next_archive_bytes;
            }
            if (next_archive_bytes != est_archive_bytes) {
                uint64_t target_bytes = std::max(est_archive_bytes, next_archive_bytes);
                pmet_json = build_pmet_json(target_bytes);
                uint64_t actual = base_archive_size + static_cast<uint64_t>(pmet_json.size()) + 16ULL;
                if (actual < target_bytes && !pmet_json.empty() && pmet_json.back() == '}') {
                    pmet_json.insert(pmet_json.size() - 1, static_cast<size_t>(target_bytes - actual), ' ');
                }
            }
            total_archive_size += static_cast<uint64_t>(write_pmet_footer(fp, total_archive_size, pmet_json));
        }
    } catch (...) {
        codecs::reset_payload_progress(0);
        std::fclose(fp);
        std::error_code ec;
        fs::remove(output_path, ec);
        throw;
    }

    if (std::fclose(fp) != 0) {
        throw std::runtime_error("Failed to close output archive: " + out_pstr);
    }
    codecs::reset_payload_progress(0);
    auto end_time = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double, std::milli> elapsed = end_time - start_time;
    double ratio_vs_zip = msize > 0 ? (double)total_archive_size / msize * 100.0 : 0.0;
    std::cout << "[PROGRESS] 100 Done " << total_data_bytes << " " << total_data_bytes << " " << total_archive_size << "\n" << std::flush;
    std::cout << "[PRISM] Repack complete!\n"
              << "  Source Archive: " << msize << " bytes\n"
              << "  Unpacked Size : " << total_data_bytes << " bytes\n"
              << "  PRISM Archive : " << total_archive_size << " bytes (" << ratio_vs_zip << "% of source archive)\n"
              << "  Time Elapsed  : " << elapsed.count() << " ms\n";
}

constexpr uint32_t FLAG_MULTI_PART = (1u << 9);

template <typename Fn>
inline void for_each_multipart_entry(FILE* fp, uint64_t comp_size, Fn&& fn) {
    _fseeki64(fp, PRISM_HEADER_LEN, SEEK_SET);
    uint32_t part_count = 0;
    if (comp_size < 4 || std::fread(&part_count, 1, 4, fp) != 4) {
        throw std::runtime_error("Multi-part PRISM archive truncated at part_count");
    }
    uint64_t consumed = 4;
    for (uint32_t i = 0; i < part_count; ++i) {
        uint16_t prefix_len = 0;
        if (consumed + 2 > comp_size || std::fread(&prefix_len, 1, 2, fp) != 2) {
            throw std::runtime_error("Multi-part PRISM archive truncated at prefix_len");
        }
        consumed += 2;
        std::string prefix(prefix_len, '\0');
        if (prefix_len > 0) {
            if (consumed + prefix_len > comp_size || std::fread(&prefix[0], 1, prefix_len, fp) != prefix_len) {
                throw std::runtime_error("Multi-part PRISM archive truncated at prefix");
            }
            consumed += prefix_len;
        }
        uint64_t part_len = 0;
        if (consumed + 8 > comp_size || std::fread(&part_len, 1, 8, fp) != 8) {
            throw std::runtime_error("Multi-part PRISM archive truncated at part_len");
        }
        consumed += 8;
        if (consumed + part_len > comp_size) {
            throw std::runtime_error("Multi-part PRISM archive truncated at part_len payload");
        }
        long long part_off = _ftelli64(fp);
        fn(i, part_count, prefix, part_off, part_len);
        _fseeki64(fp, part_off + static_cast<long long>(part_len), SEEK_SET);
        consumed += part_len;
    }
}

void cmd_decompress(const fs::path& input_prism, const fs::path& output_path) {
    bool in_stdin = (path_to_utf8(input_prism) == "-");
    bool out_stdout = (path_to_utf8(output_path) == "-");
    struct ExtractProgressGuard {
        explicit ExtractProgressGuard(bool enable) { codecs::g_emit_progress.store(enable, std::memory_order_relaxed); }
        ~ExtractProgressGuard() { codecs::g_emit_progress.store(false, std::memory_order_relaxed); }
    } progress_guard(!out_stdout);
    std::ostream& log_os = out_stdout ? std::cerr : std::cout;
    log_os << "[PRISM] Decompressing " << input_prism << " -> " << output_path << " ...\n";
    if (!out_stdout) {
        std::cout << "[PROGRESS] 5 Extracting 0 " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " 0\n" << std::flush;
    }
    auto start_time = std::chrono::high_resolution_clock::now();

    if (!in_stdin) {
        FILE* fp_chk = prism_fopen(input_prism, "rb");
        if (!fp_chk) throw std::runtime_error("Failed to open archive: " + path_to_utf8(input_prism));
        uint8_t hdr_chk[PRISM_HEADER_LEN];
        bool ok_hdr = (std::fread(hdr_chk, 1, PRISM_HEADER_LEN, fp_chk) == PRISM_HEADER_LEN);
        if (ok_hdr) {
            uint32_t fl_chk = 0; uint64_t orig_chk = 0; uint64_t cs_chk = 0; uint32_t outer_crc = 0;
            parse_prism_v2_header(hdr_chk, fl_chk, orig_chk, cs_chk, outer_crc);
            if (fl_chk & FLAG_MULTI_PART) {
                if (fast_crc32_file(fp_chk, PRISM_HEADER_LEN, cs_chk) != outer_crc) {
                    std::fclose(fp_chk);
                    throw std::runtime_error("Corrupted multi-part PRISM archive (outer CRC32 mismatch)");
                }
                std::atomic<uint64_t> mp_written_bytes{0};
                struct PendingWrite {
                    ByteVec meta_stream;
                    ByteVec buckets[precond::BUCKET_COUNT];
                    std::vector<WriteEntry> items;
                    fs::path out_dir;
                };
                std::future<void> pending_write_fut;
                auto flush_pending = [&]() {
                    if (pending_write_fut.valid()) {
                        pending_write_fut.get();
                    }
                };
                try {
                    for_each_multipart_entry(fp_chk, cs_chk, [&](uint32_t pi, uint32_t part_count, const std::string& prefix, long long part_off, uint64_t part_len) {
                        ByteVec part_buf(static_cast<size_t>(part_len));
                        _fseeki64(fp_chk, part_off, SEEK_SET);
                        if (part_len > 0 && std::fread(part_buf.data(), 1, static_cast<size_t>(part_len), fp_chk) != static_cast<size_t>(part_len)) {
                            throw std::runtime_error("Failed to read multi-part payload");
                        }
                        std::string clean_pref = prefix;
                        while (!clean_pref.empty() && (clean_pref.back() == '/' || clean_pref.back() == '\\')) clean_pref.pop_back();
                        fs::path part_out = clean_pref.empty() ? output_path : (output_path / fs::u8path(clean_pref));
                        uint32_t p_flags = 0;
                        uint64_t p_orig = 0;
                        uint64_t p_comp = 0;
                        bool handled_direct = false;
                        if (part_buf.size() >= PRISM_HEADER_LEN) {
                            uint32_t p_crc = 0;
                            parse_prism_v2_header(part_buf.data(), p_flags, p_orig, p_comp, p_crc);
                            if (PRISM_HEADER_LEN + p_comp > part_buf.size() ||
                                fast_crc32_parallel(part_buf.data() + PRISM_HEADER_LEN, static_cast<size_t>(p_comp)) != p_crc) {
                                throw std::runtime_error("Corrupted multi-part payload (CRC32 mismatch)");
                            }
                            if ((p_flags & (1u << 6)) && (p_flags & (1u << 1)) && !(p_flags & (1u << 0))) {
                                auto pw = std::make_shared<PendingWrite>();
                                pw->out_dir = part_out;
                                bool fast_ok = prepare_tar_demux_directory_items(
                                    part_buf.data() + PRISM_HEADER_LEN, static_cast<size_t>(p_comp), p_orig,
                                    pw->out_dir, pw->meta_stream, pw->buckets, pw->items);
                                ByteVec().swap(part_buf);
                                flush_pending();
                                if (fast_ok) {
                                    uint64_t avail_r = 0, total_r = 0;
                                    codecs::available_ram_bytes(avail_r, total_r);
                                    const bool can_async = (pi + 1 < part_count) && (avail_r > p_orig * 2ULL + (1024ULL << 20));
                                    if (can_async) {
                                        int async_wt = std::min(codecs::worker_thread_limit(), 8);
                                        pending_write_fut = std::async(std::launch::async, [pw, orig_chk, &mp_written_bytes, async_wt]() {
                                            write_entries_parallel(pw->out_dir, pw->items, orig_chk, &mp_written_bytes, async_wt);
                                        });
                                    } else {
                                        write_entries_parallel(pw->out_dir, pw->items, orig_chk, &mp_written_bytes);
                                    }
                                } else {
                                    ByteVec out;
                                    if (!tar_demux_decode_with_psfp(pw->meta_stream.data(), pw->meta_stream.size(), pw->buckets, p_orig, out)) {
                                        throw std::runtime_error("tar_demux_decode failed");
                                    }
                                    unpack_directory(out.data(), out.size(), pw->out_dir, orig_chk, &mp_written_bytes);
                                }
                                handled_direct = true;
                            }
                        }
                        if (!handled_direct) {
                            flush_pending();
                            ByteVec decomp = decompress_archive_buffer(part_buf.data(), part_buf.size(), p_flags, p_orig);
                            ByteVec().swap(part_buf);
                            if (p_flags & (1 << 6)) {
                                unpack_directory(decomp.data(), decomp.size(), part_out, orig_chk, &mp_written_bytes);
                            } else {
                                write_file_bytes(part_out, decomp.data(), decomp.size());
                            }
                        }
                    });
                    flush_pending();
                } catch (...) {
                    if (pending_write_fut.valid()) {
                        try { pending_write_fut.get(); } catch (...) {}
                    }
                    std::fclose(fp_chk);
                    throw;
                }
                std::fclose(fp_chk);
                {
                    fs::path dedup_tsv = output_path / "__prism_dedup_links__.tsv";
                    std::error_code ec_d;
                    if (fs::exists(dedup_tsv, ec_d) && fs::is_regular_file(dedup_tsv, ec_d)) {
                        std::ifstream df(dedup_tsv, std::ios::binary);
                        std::string line;
                        while (std::getline(df, line)) {
                            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
                            if (line.empty()) continue;
                            size_t t1 = line.find('\t');
                            if (t1 == std::string::npos) continue;
                            size_t t2 = line.find('\t', t1 + 1);
                            std::string dst_rel = line.substr(0, t1);
                            std::string src_rel = (t2 == std::string::npos) ? line.substr(t1 + 1) : line.substr(t1 + 1, t2 - t1 - 1);
                            fs::path dst_p = output_path / fs::u8path(dst_rel);
                            fs::path src_p = output_path / fs::u8path(src_rel);
                            if (dst_p.has_parent_path()) fs::create_directories(dst_p.parent_path(), ec_d);
                            if (fs::exists(src_p, ec_d)) {
                                fs::copy_file(src_p, dst_p, fs::copy_options::overwrite_existing, ec_d);
                            }
                        }
                        df.close();
                        fs::remove(dedup_tsv, ec_d);
                    }
                }
                {
                    fs::path split_tsv = output_path / "__prism_split_manifest__.tsv";
                    std::error_code ec_s;
                    if (fs::exists(split_tsv, ec_s) && fs::is_regular_file(split_tsv, ec_s)) {
                        std::ifstream sf(split_tsv, std::ios::binary);
                        std::string line;
                        std::vector<uint8_t> io_buf(4ULL * 1024 * 1024);
                        while (std::getline(sf, line)) {
                            while (!line.empty() && (line.back() == '\r' || line.back() == '\n')) line.pop_back();
                            if (line.empty()) continue;
                            size_t t1 = line.find('\t');
                            size_t t2 = (t1 == std::string::npos) ? std::string::npos : line.find('\t', t1 + 1);
                            size_t t3 = (t2 == std::string::npos) ? std::string::npos : line.find('\t', t2 + 1);
                            if (t1 == std::string::npos || t2 == std::string::npos || t3 == std::string::npos) continue;
                            std::string orig_rel = line.substr(0, t1);
                            std::string sid_str = line.substr(t1 + 1, t2 - t1 - 1);
                            uint64_t n_chunks = std::strtoull(line.substr(t2 + 1, t3 - t2 - 1).c_str(), nullptr, 10);
                            uint64_t orig_fsz = std::strtoull(line.substr(t3 + 1).c_str(), nullptr, 10);
                            fs::path dst_p = output_path / fs::u8path(sanitize_rel_path(orig_rel));
                            if (dst_p.has_parent_path()) prism_create_directories(dst_p.parent_path());
                            FILE* out_fp = prism_fopen(dst_p, "wb");
                            if (!out_fp) throw std::runtime_error("Failed to open reconstructed file: " + orig_rel);
#ifdef _WIN32
                            if (orig_fsz >= (1ULL << 20)) {
                                HANDLE oh = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(out_fp)));
                                if (oh != INVALID_HANDLE_VALUE) {
                                    LARGE_INTEGER li_s{}, li_z{};
                                    li_s.QuadPart = static_cast<LONGLONG>(orig_fsz);
                                    if (SetFilePointerEx(oh, li_s, nullptr, FILE_BEGIN)) {
                                        SetEndOfFile(oh);
                                        SetFilePointerEx(oh, li_z, nullptr, FILE_BEGIN);
                                    }
                                }
                            }
#endif
                            uint64_t written_tot = 0;
                            for (uint64_t ci = 0; ci < n_chunks; ++ci) {
                                char seq_buf[16];
                                std::snprintf(seq_buf, sizeof(seq_buf), "%06llu", static_cast<unsigned long long>(ci));
                                fs::path ch_p = output_path / "__prism_split__" / sid_str / seq_buf;
                                FILE* ch_fp = prism_fopen(ch_p, "rb");
                                if (!ch_fp) {
                                    std::fclose(out_fp);
                                    throw std::runtime_error("Missing split chunk: " + path_to_utf8(ch_p));
                                }
                                size_t nread = 0;
                                while ((nread = std::fread(io_buf.data(), 1, io_buf.size(), ch_fp)) > 0) {
                                    if (std::fwrite(io_buf.data(), 1, nread, out_fp) != nread) {
                                        std::fclose(ch_fp);
                                        std::fclose(out_fp);
                                        throw std::runtime_error("Failed writing reconstructed file: " + orig_rel);
                                    }
                                    written_tot += nread;
                                }
                                std::fclose(ch_fp);
                                fs::remove(ch_p, ec_s);
                            }
                            std::fclose(out_fp);
                            if (written_tot != orig_fsz) {
                                throw std::runtime_error("Reconstructed size mismatch for: " + orig_rel);
                            }
                        }
                        sf.close();
                        fs::remove(split_tsv, ec_s);
                        fs::remove_all(output_path / "__prism_split__", ec_s);
                    }
                }
                if (!out_stdout) {
                    std::cout << "[PROGRESS] 100 Done " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " " << prism::codecs::g_prog_comp_bytes.load(std::memory_order_relaxed) << "\n" << std::flush;
                }
                auto end_time = std::chrono::high_resolution_clock::now();
                std::chrono::duration<double, std::milli> elapsed = end_time - start_time;
                std::cout << "[PRISM] Decompression successful! Time Elapsed: " << elapsed.count() << " ms\n";
                return;
            }
        }
        std::fclose(fp_chk);
    }

    ByteVec stdin_buf;
    decltype(read_file_raw(input_prism)) archive_file;
    const uint8_t* arc_ptr = nullptr;
    size_t arc_sz = 0;
    if (in_stdin) {
        stdin_buf = read_stdin_all();
        arc_ptr = stdin_buf.data();
        arc_sz = stdin_buf.size();
    } else {
        archive_file = read_file_raw(input_prism);
        arc_ptr = archive_file.data();
        arc_sz = archive_file.size;
    }
    if (arc_sz < PRISM_HEADER_LEN) throw std::runtime_error("Invalid PRISM archive: too short");
    uint32_t flags = 0; uint64_t orig_size = 0; uint64_t comp_size = 0; uint32_t payload_crc = 0;
    parse_prism_v2_header(arc_ptr, flags, orig_size, comp_size, payload_crc);
    if (PRISM_HEADER_LEN + comp_size > arc_sz) throw std::runtime_error("Invalid PRISM archive truncated");
    const uint8_t* payload = arc_ptr + PRISM_HEADER_LEN;
    if (fast_crc32_parallel(payload, static_cast<size_t>(comp_size)) != payload_crc) {
        throw std::runtime_error("Corrupted PRISM archive payload (CRC32 mismatch)");
    }

    bool is_dir = (flags & (1 << 6));
    bool is_cdc = (flags & (1 << 0));
    bool is_tar = (flags & (1 << 1));

    if (out_stdout) {
        if (is_dir) {
            throw std::runtime_error("Cannot stream a directory archive to stdout");
        }
        uint32_t dummy_flags = 0;
        uint64_t dummy_orig = 0;
        ByteVec decompressed = decompress_archive_buffer(arc_ptr, arc_sz, dummy_flags, dummy_orig);
        write_stdout_all(decompressed.data(), decompressed.size());
        auto end_time = std::chrono::high_resolution_clock::now();
        std::chrono::duration<double, std::milli> elapsed = end_time - start_time;
        std::cerr << "[PRISM] Streamed decompressed output (" << decompressed.size() << " bytes, "
                  << elapsed.count() << " ms)\n";
        return;
    }

    if (!is_dir) {
        ensure_can_overwrite_list({output_path});
    }

    if (!is_cdc && !is_dir && is_tar) {
        decompress_tar_demux_to_file(payload, (size_t)comp_size, orig_size, output_path);
    } else if (is_dir && !is_cdc && is_tar) {
        decompress_tar_demux_to_directory(payload, (size_t)comp_size, orig_size, output_path);
    } else {
        uint32_t dummy_flags = 0;
        uint64_t dummy_orig = 0;
        ByteVec decompressed = decompress_archive_buffer(arc_ptr, arc_sz, dummy_flags, dummy_orig);

        if (is_dir) {
            unpack_directory(decompressed.data(), decompressed.size(), output_path);
        } else {
            write_file_bytes(output_path, decompressed.data(), decompressed.size());
        }
    }

    if (!out_stdout) {
        std::cout << "[PROGRESS] 100 Done " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " " << prism::codecs::g_prog_total_bytes.load(std::memory_order_relaxed) << " " << prism::codecs::g_prog_comp_bytes.load(std::memory_order_relaxed) << "\n" << std::flush;
    }
    auto end_time = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double, std::milli> elapsed = end_time - start_time;

    std::cout << "[PRISM] Decompression successful! Time Elapsed: " << elapsed.count() << " ms\n";
}

void cmd_update(const fs::path& archive_path, const std::vector<fs::path>& add_paths) {
    if (add_paths.empty()) {
        throw std::runtime_error("No input paths provided for archive update");
    }
    for (const auto& src : add_paths) {
        if (!prism_exists(src)) {
            throw std::runtime_error("Input path does not exist: " + path_to_utf8(src));
        }
    }

    const auto now_ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    fs::path stage_dir = fs::temp_directory_path() / ("prism_update_" + std::to_string(now_ticks));
    struct StageGuard {
        fs::path dir;
        ~StageGuard() {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    } stage_guard{stage_dir};

    std::error_code ec;
    fs::create_directories(stage_dir, ec);
    if (ec) {
        throw std::runtime_error("Failed to create staging directory: " + path_to_utf8(stage_dir));
    }

    const OverwriteMode prev_ow = g_overwrite_mode;
    g_overwrite_mode = OverwriteMode::ForceYes;
    try {
        if (prism_exists(archive_path)) {
            FILE* fp = prism_fopen(archive_path, "rb");
            if (!fp) throw std::runtime_error("Failed to open archive for update: " + path_to_utf8(archive_path));
            uint8_t hdr[PRISM_HEADER_LEN];
            bool ok = false;
            if (std::fread(hdr, 1, PRISM_HEADER_LEN, fp) == PRISM_HEADER_LEN) {
                uint32_t uf = 0, uc = 0; uint64_t uo = 0, ucs = 0;
                parse_prism_v2_header(hdr, uf, uo, ucs, uc);
                ok = true;
            }
            std::fclose(fp);
            if (!ok) throw std::runtime_error("Invalid PRISM archive: " + path_to_utf8(archive_path));
            uint32_t flags = 0;
            std::memcpy(&flags, hdr + 8, 4);
            if ((flags & (1 << 6)) == 0) {
                throw std::runtime_error("Archive update (u) requires a directory archive");
            }
            cmd_decompress(archive_path, stage_dir);
        }

        for (const auto& src : add_paths) {
            fs::path clean_src = src;
            while (clean_src.filename().empty() && clean_src.has_parent_path()) {
                clean_src = clean_src.parent_path();
            }
            fs::path dst = stage_dir / clean_src.filename();
            if (prism_is_directory(src)) {
                fs::create_directories(dst, ec);
                fs::copy(src, dst, fs::copy_options::overwrite_existing | fs::copy_options::recursive, ec);
                if (ec) throw std::runtime_error("Failed copying directory to staging: " + path_to_utf8(src));
            } else {
                fs::copy_file(src, dst, fs::copy_options::overwrite_existing, ec);
                if (ec) throw std::runtime_error("Failed copying file to staging: " + path_to_utf8(src));
            }
        }

        fs::path tmp_out = archive_path;
        tmp_out += ".prism_upd_tmp";
        cmd_compress(stage_dir, tmp_out);

        if (prism_exists(archive_path)) {
            fs::remove(archive_path, ec);
        }
        fs::rename(tmp_out, archive_path, ec);
        if (ec) {
            throw std::runtime_error("Failed replacing updated archive: " + path_to_utf8(archive_path));
        }
    } catch (...) {
        g_overwrite_mode = prev_ow;
        throw;
    }
    g_overwrite_mode = prev_ow;
    std::cout << "[PRISM] Archive updated: " << path_to_utf8(archive_path) << "\n";
}

class Sha256 {
public:
    Sha256() { reset(); }

    void reset() {
        state_[0] = 0x6a09e667u;
        state_[1] = 0xbb67ae85u;
        state_[2] = 0x3c6ef372u;
        state_[3] = 0xa54ff53au;
        state_[4] = 0x510e527fu;
        state_[5] = 0x9b05688cu;
        state_[6] = 0x1f83d9abu;
        state_[7] = 0x5be0cd19u;
        buf_len_ = 0;
        total_bytes_ = 0;
    }

    void update(const uint8_t* data, size_t len) {
        if (len == 0 || data == nullptr) return;
        total_bytes_ += static_cast<uint64_t>(len);
        size_t offset = 0;
        if (buf_len_ > 0) {
            size_t take = std::min(len, static_cast<size_t>(64) - buf_len_);
            std::memcpy(buf_ + buf_len_, data, take);
            buf_len_ += take;
            offset += take;
            if (buf_len_ == 64) {
                compress_block(state_, buf_);
                buf_len_ = 0;
            }
        }
        while (offset + 64 <= len) {
            compress_block(state_, data + offset);
            offset += 64;
        }
        if (offset < len) {
            buf_len_ = len - offset;
            std::memcpy(buf_, data + offset, buf_len_);
        }
    }

    std::string final_hex() const {
        uint32_t st[8];
        std::memcpy(st, state_, sizeof(st));
        uint8_t block[64];
        std::memcpy(block, buf_, buf_len_);
        size_t blen = buf_len_;

        block[blen++] = 0x80u;
        if (blen > 56) {
            if (blen < 64) {
                std::memset(block + blen, 0, 64 - blen);
            }
            compress_block(st, block);
            blen = 0;
        }
        if (blen < 56) {
            std::memset(block + blen, 0, 56 - blen);
        }

        uint64_t bit_len = total_bytes_ << 3;
        for (int i = 0; i < 8; ++i) {
            block[56 + i] = static_cast<uint8_t>((bit_len >> (56 - i * 8)) & 0xffu);
        }
        compress_block(st, block);

        static constexpr char HEX_DIGITS[] = "0123456789abcdef";
        std::string out(64, '0');
        for (int i = 0; i < 8; ++i) {
            uint32_t v = st[i];
            for (int j = 0; j < 8; ++j) {
                out[static_cast<size_t>(i * 8 + j)] = HEX_DIGITS[(v >> (28 - j * 4)) & 0xfu];
            }
        }
        return out;
    }

private:
    uint32_t state_[8]{};
    uint8_t buf_[64]{};
    size_t buf_len_ = 0;
    uint64_t total_bytes_ = 0;

    static inline uint32_t rotr(uint32_t x, uint32_t n) {
        return (x >> n) | (x << (32u - n));
    }

    static void compress_block(uint32_t st[8], const uint8_t block[64]) {
#if defined(__SHA__) && defined(__SSSE3__) && defined(__SSE4_1__)
        const __m128i shuf_mask = _mm_set_epi64x(0x0c0d0e0f08090a0bULL, 0x0405060700010203ULL);
        __m128i state0 = _mm_set_epi32(st[0], st[1], st[4], st[5]); // A, B, E, F (lanes hi->lo)
        __m128i state1 = _mm_set_epi32(st[2], st[3], st[6], st[7]); // C, D, G, H (lanes hi->lo)
        const __m128i abef_save = state0;
        const __m128i cdgh_save = state1;

        __m128i msg0 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 0)), shuf_mask);
        __m128i msg1 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 16)), shuf_mask);
        __m128i msg2 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 32)), shuf_mask);
        __m128i msg3 = _mm_shuffle_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(block + 48)), shuf_mask);

        static constexpr uint32_t K4[16][4] = {
            {0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u},
            {0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u},
            {0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u},
            {0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u},
            {0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu},
            {0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau},
            {0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u},
            {0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u},
            {0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u},
            {0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u},
            {0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u},
            {0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u},
            {0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u},
            {0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u},
            {0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u},
            {0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u}
        };

        auto round4 = [&](int idx, __m128i m) {
            __m128i msg = _mm_add_epi32(m, _mm_loadu_si128(reinterpret_cast<const __m128i*>(K4[idx])));
            state1 = _mm_sha256rnds2_epu32(state1, state0, msg);
            msg = _mm_shuffle_epi32(msg, 0x0E);
            state0 = _mm_sha256rnds2_epu32(state0, state1, msg);
        };

        round4(0, msg0);
        round4(1, msg1); msg0 = _mm_sha256msg1_epu32(msg0, msg1);
        round4(2, msg2); msg1 = _mm_sha256msg1_epu32(msg1, msg2);
        round4(3, msg3);

        for (int r = 4; r < 16; r += 4) {
            msg0 = _mm_sha256msg2_epu32(_mm_add_epi32(msg0, _mm_alignr_epi8(msg3, msg2, 4)), msg3);
            round4(r + 0, msg0);
            msg2 = _mm_sha256msg1_epu32(msg2, msg3);

            msg1 = _mm_sha256msg2_epu32(_mm_add_epi32(msg1, _mm_alignr_epi8(msg0, msg3, 4)), msg0);
            round4(r + 1, msg1);
            msg3 = _mm_sha256msg1_epu32(msg3, msg0);

            msg2 = _mm_sha256msg2_epu32(_mm_add_epi32(msg2, _mm_alignr_epi8(msg1, msg0, 4)), msg1);
            round4(r + 2, msg2);
            msg0 = _mm_sha256msg1_epu32(msg0, msg1);

            msg3 = _mm_sha256msg2_epu32(_mm_add_epi32(msg3, _mm_alignr_epi8(msg2, msg1, 4)), msg2);
            round4(r + 3, msg3);
            if (r + 4 < 16) msg1 = _mm_sha256msg1_epu32(msg1, msg2);
        }

        state0 = _mm_add_epi32(state0, abef_save);
        state1 = _mm_add_epi32(state1, cdgh_save);
        __m128i out_dcba = _mm_unpackhi_epi64(state1, state0);
        __m128i out_hgfe = _mm_unpacklo_epi64(state1, state0);
        _mm_storeu_si128(reinterpret_cast<__m128i*>(st + 0), _mm_shuffle_epi32(out_dcba, 0x1B));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(st + 4), _mm_shuffle_epi32(out_hgfe, 0x1B));
        return;
#else
        static constexpr uint32_t K[64] = {
            0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
            0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
            0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
            0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
            0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
            0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
            0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
            0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
        };

        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            size_t j = static_cast<size_t>(i * 4);
            w[i] = (static_cast<uint32_t>(block[j]) << 24) |
                   (static_cast<uint32_t>(block[j + 1]) << 16) |
                   (static_cast<uint32_t>(block[j + 2]) << 8) |
                   static_cast<uint32_t>(block[j + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }

        uint32_t a = st[0], b = st[1], c = st[2], d = st[3];
        uint32_t e = st[4], f = st[5], g = st[6], h = st[7];

        for (int i = 0; i < 64; ++i) {
            uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            uint32_t ch = (e & f) ^ ((~e) & g);
            uint32_t temp1 = h + S1 + ch + K[i] + w[i];
            uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            uint32_t temp2 = S0 + maj;

            h = g;
            g = f;
            f = e;
            e = d + temp1;
            d = c;
            c = b;
            b = a;
            a = temp1 + temp2;
        }

        st[0] += a; st[1] += b; st[2] += c; st[3] += d;
        st[4] += e; st[5] += f; st[6] += g; st[7] += h;
#endif
    }
};

void cmd_verify(const fs::path& input_prism) {
    auto start = std::chrono::high_resolution_clock::now();
    {
        FILE* fp_chk = prism_fopen(input_prism, "rb");
        if (fp_chk) {
            uint8_t hdr_chk[PRISM_HEADER_LEN];
            if (std::fread(hdr_chk, 1, PRISM_HEADER_LEN, fp_chk) == PRISM_HEADER_LEN) {
                uint32_t fl_chk = 0, outer_crc = 0; uint64_t orig_chk = 0, cs_chk = 0;
                parse_prism_v2_header(hdr_chk, fl_chk, orig_chk, cs_chk, outer_crc);
                if (fl_chk & FLAG_MULTI_PART) {
                    if (fast_crc32_file(fp_chk, PRISM_HEADER_LEN, cs_chk) != outer_crc) {
                        std::fclose(fp_chk);
                        throw std::runtime_error("Corrupted multi-part PRISM archive (outer CRC32 mismatch)");
                    }
                    Sha256 sha;
                    uint64_t sum_orig = 0;
                    uint64_t content_bytes = 0;
                    for_each_multipart_entry(fp_chk, cs_chk, [&](uint32_t, uint32_t, const std::string&, long long part_off, uint64_t part_len) {
                        ByteVec part_buf(static_cast<size_t>(part_len));
                        _fseeki64(fp_chk, part_off, SEEK_SET);
                        if (part_len > 0 && std::fread(part_buf.data(), 1, static_cast<size_t>(part_len), fp_chk) != static_cast<size_t>(part_len)) {
                            throw std::runtime_error("Failed to read multi-part payload");
                        }
                        uint32_t p_flags = 0;
                        uint64_t p_orig = 0;
                        ByteVec decomp = decompress_archive_buffer(part_buf.data(), part_buf.size(), p_flags, p_orig);
                        if (decomp.size() != p_orig) throw std::runtime_error("Multi-part size verification mismatch");
                        sum_orig += p_orig;
                        if (g_verify_sha256 && !decomp.empty()) {
                            sha.update(decomp.data(), decomp.size());
                            content_bytes += decomp.size();
                        }
                    });
                    std::fclose(fp_chk);
                    auto end = std::chrono::high_resolution_clock::now();
                    std::chrono::duration<double, std::milli> ms = end - start;
                    std::cout << "[PRISM] Verify OK! (" << sum_orig << " bytes, " << ms.count() << " ms)\n";
                    if (g_verify_sha256) {
                        std::string hex = sha.final_hex();
                        std::cout << "VERIFY_JSON\t{\"orig_bytes\":" << sum_orig
                                  << ",\"content_bytes\":" << content_bytes
                                  << ",\"dec_ms\":" << ms.count()
                                  << ",\"sha256\":\"" << hex << "\",\"is_dir\":true}\n";
                    }
                    return;
                }
            }
            std::fclose(fp_chk);
        }
    }
    uint32_t flags = 0;
    uint64_t orig_size = 0;
    auto archive = read_file_raw(input_prism);
    if (archive.size < PRISM_HEADER_LEN) throw std::runtime_error("Invalid PRISM archive: too short");
    uint64_t comp_size = 0;
    uint32_t payload_crc = 0;
    parse_prism_v2_header(archive.data(), flags, orig_size, comp_size, payload_crc);
    if (comp_size > static_cast<uint64_t>(archive.size - PRISM_HEADER_LEN)) throw std::runtime_error("Invalid PRISM archive truncated");
    if (fast_crc32_parallel(archive.data() + PRISM_HEADER_LEN, static_cast<size_t>(comp_size)) != payload_crc) {
        throw std::runtime_error("Corrupted PRISM archive payload (CRC32 mismatch)");
    }

    bool is_dir = (flags & (1 << 6)) != 0;
    bool is_cdc = (flags & (1 << 0)) != 0;
    bool is_tar = (flags & (1 << 1)) != 0;
    ByteVec decomp;

    if (is_dir && !is_cdc && is_tar) {
        const uint8_t* raw_td = archive.data() + PRISM_HEADER_LEN;
        const size_t td_len = static_cast<size_t>(comp_size);
        uint32_t meta_sz = 0, meta_crc = 0;
        BucketEntryV2 raw_btable[precond::BUCKET_COUNT];
        if (!read_tardemux_v2_header(raw_td, td_len, meta_sz, meta_crc, raw_btable)) {
            throw std::runtime_error("Corrupted tar_demux container");
        }
        size_t td_off = TARDEMUX_V2_HDR_LEN;
        const uint8_t* meta_ptr = raw_td + td_off;
        td_off += meta_sz;
        if (fast_crc32_parallel(meta_ptr, meta_sz) != meta_crc) {
            throw std::runtime_error("Corrupted meta stream (CRC32 mismatch)");
        }
        struct VBDesc { uint64_t b_orig, b_sz; uint32_t b_crc; const uint8_t* b_ptr; };
        VBDesc vbdesc[precond::BUCKET_COUNT] = {};
        for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
            vbdesc[b].b_orig = raw_btable[b].b_orig;
            vbdesc[b].b_sz = raw_btable[b].b_comp;
            vbdesc[b].b_crc = raw_btable[b].b_crc32;
            vbdesc[b].b_ptr = raw_td + td_off;
            td_off += static_cast<size_t>(vbdesc[b].b_sz);
        }

        ByteVec meta_stream = codecs::bsc_parallel_decompress(meta_ptr, meta_sz);
        ByteVec buckets[precond::BUCKET_COUNT];

        struct VerifyEntry {
            const char* p;
            uint16_t len;
            uint64_t fsize;
            const uint8_t* data;
            size_t stored_size;
            bool is_psfp;
            uint8_t b_id;
            uint64_t bucket_off;
            size_t psfp_slot;
        };
        std::vector<VerifyEntry> entries;
        bool fast_ok = false;
        bool already_sorted = true;
        const uint8_t* meta = meta_stream.data();
        size_t meta_len = meta_stream.size();
        size_t meta_cursor = 0;
        uint64_t out_cursor = 0;
        size_t bucket_cursors[precond::BUCKET_COUNT] = {0};

        std::vector<Pdr2Entry> pdr2_storage;
        if (meta_len >= 8 && std::memcmp(meta, "PDR2", 4) == 0) {
            if (decode_pdr2(meta, meta_len, pdr2_storage)) {
                uint64_t calc_orig = 8;
                entries.reserve(pdr2_storage.size());
                fast_ok = true;
                for (const auto& pe : pdr2_storage) {
                    if (pe.bucket_off > vbdesc[pe.b_id].b_orig || pe.stored_size > vbdesc[pe.b_id].b_orig - pe.bucket_off) {
                        fast_ok = false; break;
                    }
                    const uint16_t plen = static_cast<uint16_t>(pe.path.size());
                    calc_orig += 2 + plen + 8 + pe.fsize;
                    if (already_sorted && !entries.empty()) {
                        const auto& prev = entries.back();
                        const size_t n = std::min<size_t>(prev.len, plen);
                        int cmp = (n > 0) ? std::memcmp(prev.p, pe.path.data(), n) : 0;
                        if (cmp > 0 || (cmp == 0 && prev.len > plen)) already_sorted = false;
                    }
                    entries.push_back(VerifyEntry{pe.path.data(), plen, pe.fsize, nullptr, static_cast<size_t>(pe.stored_size), pe.is_psfp, pe.b_id, pe.bucket_off, static_cast<size_t>(-1)});
                }
                if (fast_ok && calc_orig != orig_size) fast_ok = false;
            }
        } else if (meta_len >= 13 && meta[0] == precond::OP_RAW_CHUNK) {
            uint32_t hdr_len = 0;
            std::memcpy(&hdr_len, meta + 1, 4);
            if (hdr_len == 8 && std::memcmp(meta + 5, "PDIR", 4) == 0 && orig_size >= 8) {
                uint32_t file_count = 0;
                std::memcpy(&file_count, meta + 9, 4);
                meta_cursor = 13;
                out_cursor = 8;
                if (static_cast<uint64_t>(file_count) * 21 <= meta_len - meta_cursor) {
                    entries.reserve(file_count);
                    fast_ok = true;
                    for (uint32_t i = 0; i < file_count; ++i) {
                        if (meta_cursor + 5 > meta_len || meta[meta_cursor] != precond::OP_RAW_CHUNK) {
                            fast_ok = false; break;
                        }
                        uint32_t clen = 0;
                        std::memcpy(&clen, meta + meta_cursor + 1, 4);
                        meta_cursor += 5;
                        if (clen < 10 || meta_cursor + clen > meta_len || out_cursor + clen > orig_size) {
                            fast_ok = false; break;
                        }
                        const uint8_t* chunk = meta + meta_cursor;
                        uint16_t path_len = 0;
                        std::memcpy(&path_len, chunk, 2);
                        if (clen != static_cast<uint32_t>(2 + path_len + 8)) {
                            fast_ok = false; break;
                        }
                        const char* rel_ptr = reinterpret_cast<const char*>(chunk + 2);
                        uint64_t fsize = 0;
                        std::memcpy(&fsize, chunk + 2 + path_len, 8);
                        meta_cursor += clen;
                        out_cursor += clen;

                        if (meta_cursor + 6 > meta_len || meta[meta_cursor] != precond::OP_BUCKET_ENTRY) {
                            fast_ok = false; break;
                        }
                        uint8_t raw_b_id = meta[meta_cursor + 1];
                        const bool is_psfp = (raw_b_id & ENTRY_PSFP_BIT) != 0;
                        uint8_t b_id = raw_b_id & 0x7Fu;
                        if (b_id >= precond::BUCKET_COUNT) {
                            fast_ok = false; break;
                        }
                        const uint64_t boff = bucket_cursors[b_id];
                        uint64_t acc = 0;
                        while (meta_cursor + 6 <= meta_len && meta[meta_cursor] == precond::OP_BUCKET_ENTRY) {
                            if (meta[meta_cursor + 1] != raw_b_id) break;
                            uint32_t entry_len = 0;
                            std::memcpy(&entry_len, meta + meta_cursor + 2, 4);
                            meta_cursor += 6;
                            if (bucket_cursors[b_id] + entry_len > vbdesc[b_id].b_orig ||
                                (!is_psfp && (out_cursor + entry_len > orig_size || static_cast<uint64_t>(entry_len) > fsize - acc))) {
                                fast_ok = false; break;
                            }
                            bucket_cursors[b_id] += entry_len;
                            if (!is_psfp) out_cursor += entry_len;
                            acc += entry_len;
                            if (!is_psfp && acc == fsize) break;
                        }
                        if (is_psfp) {
                            if (!fast_ok || acc < 2 || out_cursor + fsize > orig_size) {
                                fast_ok = false; break;
                            }
                            out_cursor += fsize;
                        } else if (!fast_ok || acc != fsize) {
                            fast_ok = false; break;
                        }
                        if (already_sorted && !entries.empty()) {
                            const auto& prev = entries.back();
                            const size_t n = std::min<size_t>(prev.len, path_len);
                            int cmp = (n > 0) ? std::memcmp(prev.p, rel_ptr, n) : 0;
                            if (cmp > 0 || (cmp == 0 && prev.len > path_len)) {
                                already_sorted = false;
                            }
                        }
                        entries.push_back(VerifyEntry{rel_ptr, path_len, fsize, nullptr, static_cast<size_t>(acc), is_psfp, b_id, boff, static_cast<size_t>(-1)});
                    }
                    if (fast_ok && (meta_cursor != meta_len || out_cursor != orig_size)) {
                        fast_ok = false;
                    }
                }
            }
        }

        if (fast_ok) {
            std::vector<size_t> bucket_psfp[precond::BUCKET_COUNT];
            bool bucket_has_raw[precond::BUCKET_COUNT] = {false};
            size_t total_psfp = 0;
            for (size_t ei = 0; ei < entries.size(); ++ei) {
                auto& e = entries[ei];
                if (e.is_psfp) {
                    e.psfp_slot = total_psfp++;
                    bucket_psfp[e.b_id].push_back(ei);
                } else if (e.stored_size > 0) {
                    bucket_has_raw[e.b_id] = true;
                }
            }
            std::vector<ByteVec> psfp_decoded(total_psfp);
            std::atomic<size_t> bucket_psfp_rem[precond::BUCKET_COUNT];
            std::atomic<int> bucket_crc_ok[precond::BUCKET_COUNT];
            uint64_t bucket_reserved[precond::BUCKET_COUNT] = {0};
            for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
                bucket_psfp_rem[b].store(bucket_psfp[b].size(), std::memory_order_relaxed);
                bucket_crc_ok[b].store(0, std::memory_order_relaxed);
            }

            UnifiedDecodePool pool;
            pool.ram_budget = codecs::compute_ram_budget();
            const size_t num_workers = static_cast<size_t>(std::max(1, codecs::global_thread_limit()));
            for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
                if (vbdesc[b].b_sz == 0 || vbdesc[b].b_orig == 0) continue;
                const uint64_t orig = vbdesc[b].b_orig;
                uint64_t cost = orig;
                if (b == precond::BUCKET_STORE) cost = std::max<uint64_t>(1, orig / 4);
                else {
                    uint8_t sub = (vbdesc[b].b_sz >= 2 && vbdesc[b].b_ptr[0] == 0) ? vbdesc[b].b_ptr[1] : 0;
                    if (sub == 12) cost = orig * 3ULL;
                    else if (sub == 11) cost = (orig * 5ULL) / 2ULL;
                }
                for (size_t ei : bucket_psfp[b]) cost += entries[ei].fsize * 2ULL;
                const uint64_t overhead = (orig < (4ULL << 20) || b == precond::BUCKET_STORE)
                    ? (16ULL << 20) : (128ULL << 20);
                bucket_reserved[b] = orig + overhead;
                const bool async_crc = (vbdesc[b].b_sz >= (1ULL << 20) && num_workers > 1);
                if (async_crc) {
                    pool.seed(UnifiedDecodeTask{
                        (1ULL << 62) + vbdesc[b].b_sz, 0, UnifiedDecodeKind::BucketCrc, b, 0, 0, 0
                    });
                }
                pool.seed(UnifiedDecodeTask{
                    cost, bucket_reserved[b], UnifiedDecodeKind::BucketDecode, b, 0, 0, 0
                });
            }

            pool.run(num_workers, [&](const UnifiedDecodeTask& t) {
                const int b = t.bucket;
                if (t.kind == UnifiedDecodeKind::BucketCrc) {
                    if (fast_crc32_parallel(vbdesc[b].b_ptr, static_cast<size_t>(vbdesc[b].b_sz)) != vbdesc[b].b_crc) {
                        throw std::runtime_error("Corrupted bucket payload (CRC32 mismatch)");
                    }
                    bucket_crc_ok[b].store(1, std::memory_order_release);
                    pool.finish_task(0);
                    return;
                }
                if (t.kind == UnifiedDecodeKind::BucketDecode) {
                    const bool async_crc = (vbdesc[b].b_sz >= (1ULL << 20) && num_workers > 1);
                    if (!async_crc) {
                        if (fast_crc32_parallel(vbdesc[b].b_ptr, static_cast<size_t>(vbdesc[b].b_sz)) != vbdesc[b].b_crc) {
                            throw std::runtime_error("Corrupted bucket payload (CRC32 mismatch)");
                        }
                        bucket_crc_ok[b].store(1, std::memory_order_release);
                    }
                    ByteVec buf = decompress_bucket_payload(vbdesc[b].b_ptr, static_cast<size_t>(vbdesc[b].b_sz), vbdesc[b].b_orig);
                    if (buf.size() != vbdesc[b].b_orig) {
                        throw std::runtime_error("Decoded bucket size mismatch");
                    }
                    buckets[b] = std::move(buf);
                    std::vector<UnifiedDecodeTask> children;
                    children.reserve(bucket_psfp[b].size());
                    for (size_t ei : bucket_psfp[b]) {
                        const auto& e = entries[ei];
                        children.push_back(UnifiedDecodeTask{
                            std::max<uint64_t>(e.stored_size, e.fsize) * 2ULL,
                            e.fsize, UnifiedDecodeKind::PsfpDecode, b, ei, ei + 1, 0
                        });
                    }
                    if (children.empty() && !bucket_has_raw[b]) {
                        ByteVec().swap(buckets[b]);
                        pool.finish_task(bucket_reserved[b]);
                    } else {
                        pool.finish_task(0, children);
                    }
                    return;
                }
                // PsfpDecode
                const size_t ei = t.idx_begin;
                auto& e = entries[ei];
                const uint8_t* src = buckets[b].data() + e.bucket_off;
                if (e.stored_size < 2 ||
                    !precond_fmt::sfp_decode(src[0], src + 1, e.stored_size - 1, e.fsize, psfp_decoded[e.psfp_slot]) ||
                    psfp_decoded[e.psfp_slot].size() != e.fsize) {
                    throw std::runtime_error("Per-file PSFP decode failed during verify");
                }
                e.data = psfp_decoded[e.psfp_slot].data();
                uint64_t extra = 0;
                if (bucket_psfp_rem[b].fetch_sub(1, std::memory_order_acq_rel) == 1 && !bucket_has_raw[b]) {
                    ByteVec().swap(buckets[b]);
                    extra = bucket_reserved[b];
                }
                pool.finish_task(extra);
            });

            // Verify every async CRC completed cleanly before proceeding
            for (int b = 0; b < precond::BUCKET_COUNT; ++b) {
                if (vbdesc[b].b_sz > 0 && vbdesc[b].b_orig > 0 && bucket_crc_ok[b].load(std::memory_order_acquire) == 0) {
                    throw std::runtime_error("Corrupted bucket payload (CRC32 incomplete)");
                }
            }
            for (auto& e : entries) {
                if (!e.is_psfp && e.stored_size > 0) {
                    e.data = buckets[e.b_id].data() + e.bucket_off;
                }
            }
            archive.ptr.reset();
            archive.size = 0;
            auto end = std::chrono::high_resolution_clock::now();
            std::chrono::duration<double, std::milli> ms = end - start;
            std::cout << "[PRISM] Verify OK! (" << orig_size << " bytes, " << ms.count() << " ms)\n";
            if (g_verify_sha256) {
                Sha256 sha;
                uint64_t content_bytes = 0;
                if (!already_sorted) {
                    std::sort(entries.begin(), entries.end(), [](const VerifyEntry& a, const VerifyEntry& b) {
                        const size_t n = std::min<size_t>(a.len, b.len);
                        if (n > 0) {
                            int cmp = std::memcmp(a.p, b.p, n);
                            if (cmp != 0) return cmp < 0;
                        }
                        return a.len < b.len;
                    });
                }
                char sz_buf[32];
                for (size_t ei = 0; ei < entries.size(); ++ei) {
#if defined(__SSE__) || defined(_M_X64) || defined(__x86_64__)
                    if (ei + 4 < entries.size() && entries[ei + 4].fsize > 0 && entries[ei + 4].data) {
                        _mm_prefetch(reinterpret_cast<const char*>(entries[ei + 4].data), _MM_HINT_T0);
                    }
#endif
                    const auto& e = entries[ei];
                    content_bytes += e.fsize;
                    sha.update(reinterpret_cast<const uint8_t*>(e.p), e.len);
                    uint64_t v = e.fsize;
                    int si = 32;
                    do {
                        sz_buf[--si] = static_cast<char>('0' + (v % 10));
                        v /= 10;
                    } while (v > 0);
                    sha.update(reinterpret_cast<const uint8_t*>(sz_buf + si), static_cast<size_t>(32 - si));
                    if (e.fsize > 0) {
                        sha.update(e.data, static_cast<size_t>(e.fsize));
                    }
                }
                std::ostringstream oss;
                oss << "VERIFY_JSON\t{\"orig_bytes\":" << orig_size
                    << ",\"content_bytes\":" << content_bytes
                    << ",\"dec_ms\":" << std::fixed << std::setprecision(3) << ms.count()
                    << ",\"sha256\":\"" << sha.final_hex()
                    << "\",\"is_dir\":true}\n";
                std::cout << oss.str();
            }
            return;
        }

        decode_tar_demux_parts(archive.data() + PRISM_HEADER_LEN, static_cast<size_t>(comp_size), meta_stream, buckets);
        archive.ptr.reset();
        archive.size = 0;
        if (!tar_demux_decode_with_psfp(meta_stream.data(), meta_stream.size(), buckets, orig_size, decomp)) {
            throw std::runtime_error("tar_demux_decode failed");
        }
    } else {
        decomp = decompress_archive_buffer(archive.data(), archive.size, flags, orig_size);
        archive.ptr.reset();
        archive.size = 0;
    }
    if (decomp.size() != orig_size) throw std::runtime_error("Size verification mismatch");
    bool has_pdir = is_dir && decomp.size() >= 8 && std::memcmp(decomp.data(), "PDIR", 4) == 0;
    if (has_pdir) {
        uint32_t file_count = 0;
        std::memcpy(&file_count, decomp.data() + 4, 4);
        size_t offset = 8;
        for (uint32_t i = 0; i < file_count; ++i) {
            if (offset + 2 > decomp.size()) throw std::runtime_error("PDIR verify truncated");
            uint16_t path_len = 0;
            std::memcpy(&path_len, decomp.data() + offset, 2);
            offset += 2;
            if (static_cast<size_t>(path_len) + 8 > decomp.size() - offset) throw std::runtime_error("PDIR verify truncated");
            offset += path_len;
            uint64_t fsize = 0;
            std::memcpy(&fsize, decomp.data() + offset, 8);
            offset += 8;
            if (fsize > static_cast<uint64_t>(decomp.size() - offset)) throw std::runtime_error("PDIR verify truncated");
            offset += static_cast<size_t>(fsize);
        }
    }
    auto end = std::chrono::high_resolution_clock::now();
    std::chrono::duration<double, std::milli> ms = end - start;
    std::cout << "[PRISM] Verify OK! (" << orig_size << " bytes, " << ms.count() << " ms)\n";

    if (g_verify_sha256) {
        Sha256 sha;
        uint64_t content_bytes = 0;
        if (has_pdir) {
            struct VerifyEntry {
                const char* p;
                uint16_t len;
                uint64_t fsize;
                const uint8_t* data;
            };
            uint32_t file_count = 0;
            std::memcpy(&file_count, decomp.data() + 4, 4);
            std::vector<VerifyEntry> entries;
            entries.reserve(file_count);
            size_t offset = 8;
            bool already_sorted = true;
            for (uint32_t i = 0; i < file_count; ++i) {
                uint16_t path_len = 0;
                std::memcpy(&path_len, decomp.data() + offset, 2);
                offset += 2;
                const char* rel_ptr = reinterpret_cast<const char*>(decomp.data() + offset);
                offset += path_len;
                uint64_t fsize = 0;
                std::memcpy(&fsize, decomp.data() + offset, 8);
                offset += 8;
                const uint8_t* fdata = decomp.data() + offset;
                offset += static_cast<size_t>(fsize);
                if (already_sorted && !entries.empty()) {
                    const auto& prev = entries.back();
                    const size_t n = std::min<size_t>(prev.len, path_len);
                    int cmp = (n > 0) ? std::memcmp(prev.p, rel_ptr, n) : 0;
                    if (cmp > 0 || (cmp == 0 && prev.len > path_len)) {
                        already_sorted = false;
                    }
                }
                entries.push_back(VerifyEntry{rel_ptr, path_len, fsize, fdata});
            }
            if (!already_sorted) {
                std::sort(entries.begin(), entries.end(), [](const VerifyEntry& a, const VerifyEntry& b) {
                    const size_t n = std::min<size_t>(a.len, b.len);
                    if (n > 0) {
                        int cmp = std::memcmp(a.p, b.p, n);
                        if (cmp != 0) return cmp < 0;
                    }
                    return a.len < b.len;
                });
            }
            char sz_buf[32];
            for (const auto& e : entries) {
                content_bytes += e.fsize;
                sha.update(reinterpret_cast<const uint8_t*>(e.p), e.len);
                uint64_t v = e.fsize;
                int si = 32;
                do {
                    sz_buf[--si] = static_cast<char>('0' + (v % 10));
                    v /= 10;
                } while (v > 0);
                sha.update(reinterpret_cast<const uint8_t*>(sz_buf + si), static_cast<size_t>(32 - si));
                if (e.fsize > 0) {
                    sha.update(e.data, static_cast<size_t>(e.fsize));
                }
            }
        } else {
            content_bytes = static_cast<uint64_t>(decomp.size());
            sha.update(decomp.data(), decomp.size());
        }
        std::ostringstream oss;
        oss << "VERIFY_JSON\t{\"orig_bytes\":" << orig_size
            << ",\"content_bytes\":" << content_bytes
            << ",\"dec_ms\":" << std::fixed << std::setprecision(3) << ms.count()
            << ",\"sha256\":\"" << sha.final_hex()
            << "\",\"is_dir\":" << (is_dir ? "true" : "false") << "}\n";
        std::cout << oss.str();
    }
}

inline bool try_print_pidx_entries(FILE* fp, uint64_t file_sz, uint64_t comp_size) {
    uint64_t idx_start_offset = 0;
    uint32_t idx_comp_len = 0;
    if (!find_trailer_block(fp, file_sz, comp_size, "PIDX", idx_start_offset, idx_comp_len)) {
        return false;
    }

    ByteVec comp_idx(idx_comp_len);
    if (_fseeki64(fp, (long long)idx_start_offset, SEEK_SET) != 0) return false;
    if (idx_comp_len > 0 && std::fread(comp_idx.data(), 1, idx_comp_len, fp) != idx_comp_len) return false;

    ByteVec idx_raw;
    try {
        idx_raw = codecs::bsc_parallel_decompress(comp_idx.data(), comp_idx.size());
    } catch (...) {
        return false;
    }

    if (idx_raw.size() < 4) return false;
    uint32_t count = 0;
    std::memcpy(&count, idx_raw.data(), 4);
    size_t off = 4;

    std::vector<PidxEntry> parsed;
    parsed.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (off + 2 > idx_raw.size()) return false;
        uint16_t path_len = 0;
        std::memcpy(&path_len, idx_raw.data() + off, 2);
        off += 2;
        if (off + path_len + 9 > idx_raw.size()) return false;
        std::string rpath((const char*)(idx_raw.data() + off), path_len);
        off += path_len;
        uint64_t fsize = 0;
        std::memcpy(&fsize, idx_raw.data() + off, 8);
        off += 8;
        uint8_t kind = idx_raw[off++];
        parsed.push_back({std::move(rpath), fsize, kind});
    }

    for (const auto& e : parsed) {
        std::cout << "ENTRY\t" << e.path << "\t" << e.fsize << "\t" << (e.kind == 1 ? "TAR_ENTRY" : "FILE") << "\n";
    }
    return true;
}

inline bool try_list_demux_meta_only(FILE* fp, long long base_off, uint64_t comp_sz, uint32_t flags, const std::string& prefix) {
    if (!(flags & (1u << 6)) || !(flags & (1u << 1)) || (flags & (1u << 0))) return false;
    if (comp_sz < TARDEMUX_V2_HDR_LEN) return false;
    if (_fseeki64(fp, base_off + static_cast<long long>(PRISM_HEADER_LEN), SEEK_SET) != 0) return false;
    uint8_t thdr[TARDEMUX_V2_HDR_LEN];
    if (std::fread(thdr, 1, TARDEMUX_V2_HDR_LEN, fp) != TARDEMUX_V2_HDR_LEN) return false;
    uint32_t meta_sz = 0, meta_crc = 0;
    std::memcpy(&meta_sz, thdr, 4);
    std::memcpy(&meta_crc, thdr + 4, 4);
    if (meta_sz == 0 || TARDEMUX_V2_HDR_LEN + meta_sz > comp_sz || meta_sz > (128ULL << 20)) return false;
    ByteVec meta_comp(meta_sz);
    if (std::fread(meta_comp.data(), 1, meta_sz, fp) != meta_sz) return false;
    if (fast_crc32_parallel(meta_comp.data(), meta_sz) != meta_crc) return false;
    ByteVec meta_stream = (meta_sz >= 4 && std::memcmp(meta_comp.data(), "PBSC", 4) == 0)
        ? codecs::bsc_parallel_decompress(meta_comp.data(), meta_sz)
        : codecs::lzma_auto_decompress(meta_comp.data(), meta_sz);
    ByteVec().swap(meta_comp);

    if (meta_stream.size() >= 8 && std::memcmp(meta_stream.data(), "PDR2", 4) == 0) {
        std::vector<Pdr2Entry> pdr2;
        if (!decode_pdr2(meta_stream.data(), meta_stream.size(), pdr2)) return false;
        for (const auto& e : pdr2) {
            if ((e.path == "__prism_dedup_links__.tsv" || e.path == "__prism_split_manifest__.tsv") && prefix.empty()) {
                return false;
            }
        }
        for (const auto& e : pdr2) {
            if (e.path.rfind("__prism_split__/", 0) == 0 && prefix.empty()) continue;
            std::string safe_name = e.path;
            for (char& ch : safe_name) {
                if (ch == '\t' || ch == '\r' || ch == '\n') ch = ' ';
            }
            std::cout << "ENTRY\t" << prefix << safe_name << "\t" << e.fsize << "\tFILE\n";
        }
        return true;
    }

    std::vector<std::pair<std::string, uint64_t>> out_entries;
    size_t pos = 0;
    bool first_pdir = true;
    while (pos < meta_stream.size()) {
        uint8_t op = meta_stream[pos++];
        if (op == precond::OP_RAW_CHUNK) {
            if (pos + 4 > meta_stream.size()) return false;
            uint32_t hlen = 0;
            std::memcpy(&hlen, meta_stream.data() + pos, 4);
            pos += 4;
            if (pos + hlen > meta_stream.size()) return false;
            if (first_pdir && hlen == 8 && std::memcmp(meta_stream.data() + pos, "PDIR", 4) == 0) {
                first_pdir = false;
            } else if (hlen >= 10) {
                uint16_t plen = 0;
                std::memcpy(&plen, meta_stream.data() + pos, 2);
                if (static_cast<uint32_t>(2 + plen + 8) == hlen) {
                    std::string rpath(reinterpret_cast<const char*>(meta_stream.data() + pos + 2), plen);
                    uint64_t fsz = 0;
                    std::memcpy(&fsz, meta_stream.data() + pos + 2 + plen, 8);
                    if ((rpath == "__prism_dedup_links__.tsv" || rpath == "__prism_split_manifest__.tsv") && prefix.empty()) {
                        return false;
                    }
                    if (!(rpath.rfind("__prism_split__/", 0) == 0 && prefix.empty())) {
                        out_entries.emplace_back(std::move(rpath), fsz);
                    }
                }
            }
            pos += hlen;
        } else if (op == precond::OP_BUCKET_ENTRY) {
            if (pos + 5 > meta_stream.size()) return false;
            pos += 5;
        } else {
            return false;
        }
    }
    for (const auto& e : out_entries) {
        std::string safe_name = e.first;
        for (char& ch : safe_name) {
            if (ch == '\t' || ch == '\r' || ch == '\n') ch = ' ';
        }
        std::cout << "ENTRY\t" << prefix << safe_name << "\t" << e.second << "\tFILE\n";
    }
    return true;
}

void cmd_list(const fs::path& input_prism) {
    std::string pstr = path_to_utf8(input_prism);
    FILE* fp = prism_fopen(input_prism, "rb");
    if (!fp) throw std::runtime_error("Failed to open archive for listing: " + pstr);

    _fseeki64(fp, 0, SEEK_END);
    long long file_sz_ll = _ftelli64(fp);
    if (file_sz_ll < static_cast<long long>(PRISM_HEADER_LEN)) {
        std::fclose(fp);
        throw std::runtime_error("Invalid PRISM archive: too short");
    }
    uint64_t file_sz = (uint64_t)file_sz_ll;

    uint8_t hdr[PRISM_HEADER_LEN];
    _fseeki64(fp, 0, SEEK_SET);
    if (std::fread(hdr, 1, PRISM_HEADER_LEN, fp) != PRISM_HEADER_LEN) {
        std::fclose(fp);
        throw std::runtime_error("Failed to read PRISM archive header");
    }
    uint32_t flags = 0, payload_crc = 0;
    uint64_t orig_size = 0, comp_size = 0;
    try {
        parse_prism_v2_header(hdr, flags, orig_size, comp_size, payload_crc);
    } catch (...) {
        std::fclose(fp);
        throw;
    }

    bool is_dir = (flags & (1 << 6));
    std::cout << "META\torig_size=" << orig_size << "\tcomp_size=" << comp_size << "\tis_dir=" << (is_dir ? 1 : 0) << "\tflags=" << flags << "\n";

    if (try_print_pidx_entries(fp, file_sz, comp_size)) {
        std::fclose(fp);
        return;
    }

    if (flags & FLAG_MULTI_PART) {
        for_each_multipart_entry(fp, comp_size, [&](uint32_t, uint32_t, const std::string& prefix, long long part_off, uint64_t part_len) {
            if (part_len < PRISM_HEADER_LEN) return;
            uint8_t phdr[PRISM_HEADER_LEN];
            _fseeki64(fp, part_off, SEEK_SET);
            if (std::fread(phdr, 1, PRISM_HEADER_LEN, fp) != PRISM_HEADER_LEN) return;
            uint32_t p_flags = 0, p_crc = 0; uint64_t p_orig = 0, p_comp = 0;
            try { parse_prism_v2_header(phdr, p_flags, p_orig, p_comp, p_crc); } catch (...) { return; }
            if (try_list_demux_meta_only(fp, part_off, p_comp, p_flags, prefix)) return;
            ByteVec part_buf(static_cast<size_t>(part_len));
            _fseeki64(fp, part_off, SEEK_SET);
            if (std::fread(part_buf.data(), 1, static_cast<size_t>(part_len), fp) != static_cast<size_t>(part_len)) return;
            uint32_t df = 0; uint64_t do_sz = 0;
            ByteVec decomp = decompress_archive_buffer(part_buf.data(), part_buf.size(), df, do_sz);
            if ((p_flags & (1 << 6)) && decomp.size() >= 8 && std::memcmp(decomp.data(), "PDIR", 4) == 0) {
                uint32_t fc = 0; std::memcpy(&fc, decomp.data() + 4, 4);
                size_t off = 8;
                for (uint32_t i = 0; i < fc && off + 2 <= decomp.size(); ++i) {
                    uint16_t plen = 0; std::memcpy(&plen, decomp.data() + off, 2); off += 2;
                    if (off + plen + 8 > decomp.size()) break;
                    std::string rpath(reinterpret_cast<const char*>(decomp.data() + off), plen); off += plen;
                    uint64_t fsz = 0; std::memcpy(&fsz, decomp.data() + off, 8); off += 8;
                    const uint8_t* fdata = decomp.data() + off;
                    off += static_cast<size_t>(fsz);
                    if (rpath == "__prism_dedup_links__.tsv" && prefix.empty()) {
                        std::string tsv(reinterpret_cast<const char*>(fdata), static_cast<size_t>(fsz));
                        size_t pos = 0;
                        while (pos < tsv.size()) {
                            size_t nl = tsv.find('\n', pos);
                            std::string ln = (nl == std::string::npos) ? tsv.substr(pos) : tsv.substr(pos, nl - pos);
                            pos = (nl == std::string::npos) ? tsv.size() : (nl + 1);
                            while (!ln.empty() && (ln.back() == '\r' || ln.back() == '\n')) ln.pop_back();
                            if (ln.empty()) continue;
                            size_t t1 = ln.find('\t');
                            size_t t2 = (t1 == std::string::npos) ? std::string::npos : ln.find('\t', t1 + 1);
                            if (t1 != std::string::npos) {
                                std::string dst_rel = ln.substr(0, t1);
                                std::string sz_str = (t2 == std::string::npos) ? "0" : ln.substr(t2 + 1);
                                std::cout << "ENTRY\t" << dst_rel << "\t" << sz_str << "\tFILE\n";
                            }
                        }
                    } else if (rpath == "__prism_split_manifest__.tsv" && prefix.empty()) {
                        std::string tsv(reinterpret_cast<const char*>(fdata), static_cast<size_t>(fsz));
                        size_t pos = 0;
                        while (pos < tsv.size()) {
                            size_t nl = tsv.find('\n', pos);
                            std::string ln = (nl == std::string::npos) ? tsv.substr(pos) : tsv.substr(pos, nl - pos);
                            pos = (nl == std::string::npos) ? tsv.size() : (nl + 1);
                            while (!ln.empty() && (ln.back() == '\r' || ln.back() == '\n')) ln.pop_back();
                            if (ln.empty()) continue;
                            size_t t1 = ln.find('\t');
                            size_t t3 = ln.rfind('\t');
                            if (t1 != std::string::npos && t3 != std::string::npos && t3 > t1) {
                                std::cout << "ENTRY\t" << ln.substr(0, t1) << "\t" << ln.substr(t3 + 1) << "\tFILE\n";
                            }
                        }
                    } else if (rpath.rfind("__prism_split__/", 0) == 0 && prefix.empty()) {
                        continue;
                    } else {
                        std::cout << "ENTRY\t" << prefix << rpath << "\t" << fsz << "\tFILE\n";
                    }
                }
            }
        });
        std::fclose(fp);
        return;
    }

    if (try_list_demux_meta_only(fp, 0, comp_size, flags, "")) {
        std::fclose(fp);
        return;
    }
    std::fclose(fp);

    uint32_t decomp_flags = 0;
    uint64_t decomp_orig = 0;
    auto decomp = decompress_archive_to_memory(input_prism, decomp_flags, decomp_orig);
    if (is_dir) {
        if (decomp.size() >= 8 && std::memcmp(decomp.data(), "PDIR", 4) == 0) {
            uint32_t file_count = 0;
            std::memcpy(&file_count, decomp.data() + 4, 4);
            size_t offset = 8;
            for (uint32_t i = 0; i < file_count; ++i) {
                uint16_t path_len = 0;
                std::memcpy(&path_len, decomp.data() + offset, 2);
                offset += 2;
                std::string rpath((const char*)(decomp.data() + offset), path_len);
                offset += path_len;
                uint64_t fsize = 0;
                std::memcpy(&fsize, decomp.data() + offset, 8);
                offset += 8;
                offset += (size_t)fsize;
                std::cout << "ENTRY\t" << rpath << "\t" << fsize << "\tFILE\n";
            }
        }
    } else if (decomp.size() >= 512 && precond::tar_check_header(decomp.data())) {
        size_t t_offset = 0;
        while (t_offset + 512 <= decomp.size()) {
            const char* header = (const char*)(decomp.data() + t_offset);
            if (header[0] == '\0') break;
            std::string name(header, 100);
            size_t null_pos = name.find('\0');
            if (null_pos != std::string::npos) name = name.substr(0, null_pos);
            char size_buf[12];
            std::memcpy(size_buf, header + 124, 11);
            size_buf[11] = '\0';
            uint64_t t_fsize = std::strtoull(size_buf, nullptr, 8);
            char typeflag = header[156];
            t_offset += 512;
            if (typeflag == '0' || typeflag == '\0' || typeflag == '5') {
                if (!name.empty()) {
                    std::cout << "ENTRY\t" << name << "\t" << t_fsize << "\tTAR_ENTRY\n";
                }
            }
            size_t blocks = (t_fsize + 511) / 512;
            t_offset += blocks * 512;
        }
    } else {
        std::cout << "ENTRY\tarchive\t" << orig_size << "\tSINGLE\n";
    }
}

void cmd_extract_one(const fs::path& input_prism, const std::string& entry_path, const fs::path& output_file) {
    ensure_can_overwrite_list({output_file});

    {
        FILE* fp_chk = prism_fopen(input_prism, "rb");
        if (fp_chk) {
            uint8_t hdr_chk[PRISM_HEADER_LEN];
            if (std::fread(hdr_chk, 1, PRISM_HEADER_LEN, fp_chk) == PRISM_HEADER_LEN) {
                uint32_t fl_chk = 0, crc_chk = 0; uint64_t orig_chk = 0, cs_chk = 0;
                parse_prism_v2_header(hdr_chk, fl_chk, orig_chk, cs_chk, crc_chk);
                // Format v2 seekable single-bucket fast path for TarDemux directory archives
                if ((fl_chk & (1u << 6)) && (fl_chk & (1u << 1)) && !(fl_chk & (1u << 0)) && !(fl_chk & FLAG_MULTI_PART) && cs_chk >= TARDEMUX_V2_HDR_LEN) {
                    uint8_t thdr[TARDEMUX_V2_HDR_LEN];
                    if (std::fread(thdr, 1, TARDEMUX_V2_HDR_LEN, fp_chk) == TARDEMUX_V2_HDR_LEN) {
                        uint32_t meta_sz = 0, meta_crc = 0;
                        BucketEntryV2 btable[precond::BUCKET_COUNT];
                        std::memcpy(&meta_sz, thdr, 4);
                        std::memcpy(&meta_crc, thdr + 4, 4);
                        std::memcpy(btable, thdr + 8, 24 * precond::BUCKET_COUNT);
                        if (meta_sz > 0 && TARDEMUX_V2_HDR_LEN + meta_sz <= cs_chk) {
                            ByteVec meta_comp(meta_sz);
                            if (std::fread(meta_comp.data(), 1, meta_sz, fp_chk) == meta_sz &&
                                fast_crc32_parallel(meta_comp.data(), meta_sz) == meta_crc) {
                                ByteVec meta_stream = codecs::bsc_parallel_decompress(meta_comp.data(), meta_sz);
                                ByteVec().swap(meta_comp);
                                std::vector<Pdr2Entry> pdr2;
                                if (decode_pdr2(meta_stream.data(), meta_stream.size(), pdr2)) {
                                    bool has_special = false;
                                    for (const auto& pe : pdr2) {
                                        if (pe.path == "__prism_dedup_links__.tsv" || pe.path == "__prism_split_manifest__.tsv") {
                                            has_special = true; break;
                                        }
                                    }
                                    if (!has_special) {
                                        std::string want_norm = fs::u8path(entry_path).generic_u8string();
                                        for (const auto& pe : pdr2) {
                                            if (pe.path == entry_path || pe.path == want_norm || fs::u8path(pe.path).generic_u8string() == want_norm) {
                                                uint64_t boff = PRISM_HEADER_LEN + TARDEMUX_V2_HDR_LEN + meta_sz;
                                                for (int bi = 0; bi < pe.b_id; ++bi) boff += btable[bi].b_comp;
                                                const uint64_t bcomp = btable[pe.b_id].b_comp;
                                                const uint64_t borig = btable[pe.b_id].b_orig;
                                                const uint32_t bcrc = btable[pe.b_id].b_crc32;
                                                ByteVec bdec;
                                                if (pe.stored_size > 0) {
                                                    ByteVec bcomp_buf(static_cast<size_t>(bcomp));
                                                    _fseeki64(fp_chk, static_cast<long long>(boff), SEEK_SET);
                                                    if (std::fread(bcomp_buf.data(), 1, static_cast<size_t>(bcomp), fp_chk) != static_cast<size_t>(bcomp)) {
                                                        std::fclose(fp_chk);
                                                        throw std::runtime_error("Truncated bucket during x1");
                                                    }
                                                    if (fast_crc32_parallel(bcomp_buf.data(), static_cast<size_t>(bcomp)) != bcrc) {
                                                        std::fclose(fp_chk);
                                                        throw std::runtime_error("Corrupted bucket payload (CRC32 mismatch)");
                                                    }
                                                    bdec = decompress_bucket_payload(bcomp_buf.data(), bcomp, borig);
                                                    if (pe.bucket_off > bdec.size() || pe.stored_size > bdec.size() - pe.bucket_off) {
                                                        std::fclose(fp_chk);
                                                        throw std::runtime_error("PDR2 bucket offset out of bounds");
                                                    }
                                                }
                                                if (pe.is_psfp) {
                                                    ByteVec sfp_out;
                                                    const uint8_t* sp = bdec.data() + pe.bucket_off;
                                                    if (!precond_fmt::sfp_decode(sp[0], sp + 1, static_cast<size_t>(pe.stored_size) - 1, pe.fsize, sfp_out) ||
                                                        sfp_out.size() != pe.fsize) {
                                                        std::fclose(fp_chk);
                                                        throw std::runtime_error("Per-file PSFP decode failed during x1");
                                                    }
                                                    write_file_bytes(output_file, sfp_out.data(), sfp_out.size());
                                                } else {
                                                    write_file_bytes(output_file, pe.fsize > 0 ? (bdec.data() + pe.bucket_off) : nullptr, static_cast<size_t>(pe.fsize));
                                                }
                                                std::fclose(fp_chk);
                                                std::cout << "[PRISM] Extracted " << entry_path << " -> " << path_to_utf8(output_file) << " (" << pe.fsize << " bytes)\n";
                                                return;
                                            }
                                        }
                                        std::fclose(fp_chk);
                                        throw std::runtime_error("Entry not found in archive: " + entry_path);
                                    }
                                }
                            }
                        }
                    }
                }
                if (fl_chk & FLAG_MULTI_PART) {
                    std::string want_norm = fs::u8path(entry_path).generic_u8string();
                    bool found = false;
                    for_each_multipart_entry(fp_chk, cs_chk, [&](uint32_t, uint32_t, const std::string& prefix, long long part_off, uint64_t part_len) {
                        if (found) return;
                        if (!prefix.empty() && want_norm.rfind(prefix, 0) != 0) return;
                        std::string sub_want = want_norm.substr(prefix.size());
                        ByteVec part_buf(static_cast<size_t>(part_len));
                        _fseeki64(fp_chk, part_off, SEEK_SET);
                        if (part_len > 0 && std::fread(part_buf.data(), 1, static_cast<size_t>(part_len), fp_chk) != static_cast<size_t>(part_len)) return;
                        uint32_t pf = 0; uint64_t po = 0;
                        ByteVec decomp = decompress_archive_buffer(part_buf.data(), part_buf.size(), pf, po);
                        if (decomp.size() >= 8 && std::memcmp(decomp.data(), "PDIR", 4) == 0) {
                            uint32_t fc = 0; std::memcpy(&fc, decomp.data() + 4, 4);
                            size_t off = 8;
                            for (uint32_t i = 0; i < fc && off + 2 <= decomp.size(); ++i) {
                                uint16_t plen = 0; std::memcpy(&plen, decomp.data() + off, 2); off += 2;
                                std::string rpath(reinterpret_cast<const char*>(decomp.data() + off), plen); off += plen;
                                uint64_t fsz = 0; std::memcpy(&fsz, decomp.data() + off, 8); off += 8;
                                const uint8_t* fdata = decomp.data() + off;
                                off += static_cast<size_t>(fsz);
                                if (rpath == sub_want || fs::u8path(rpath).generic_u8string() == sub_want) {
                                    write_file_bytes(output_file, fdata, static_cast<size_t>(fsz));
                                    std::cout << "[PRISM] Extracted " << entry_path << " -> " << path_to_utf8(output_file) << " (" << fsz << " bytes)\n";
                                    found = true;
                                    return;
                                }
                            }
                        }
                    });
                    std::fclose(fp_chk);
                    if (!found) throw std::runtime_error("Entry not found in archive: " + entry_path);
                    return;
                }
            }
            std::fclose(fp_chk);
        }
    }

    uint32_t flags = 0;
    uint64_t orig_size = 0;
    auto decomp = decompress_archive_to_memory(input_prism, flags, orig_size);
    bool is_dir = (flags & (1 << 6));

    if (is_dir) {
        if (decomp.size() >= 8 && std::memcmp(decomp.data(), "PDIR", 4) == 0) {
            uint32_t file_count = 0;
            std::memcpy(&file_count, decomp.data() + 4, 4);
            size_t offset = 8;
            for (uint32_t i = 0; i < file_count; ++i) {
                if (offset + 2 > decomp.size()) throw std::runtime_error("PDIR truncated at path length");
                uint16_t path_len = 0;
                std::memcpy(&path_len, decomp.data() + offset, 2);
                offset += 2;
                if (decomp.size() - offset < static_cast<size_t>(path_len) + 8) throw std::runtime_error("PDIR truncated at path/size");
                std::string rpath((const char*)(decomp.data() + offset), path_len);
                offset += path_len;
                uint64_t fsize = 0;
                std::memcpy(&fsize, decomp.data() + offset, 8);
                offset += 8;
                if (fsize > decomp.size() - offset) throw std::runtime_error("PDIR truncated at file payload");
                const uint8_t* fdata = decomp.data() + offset;
                offset += (size_t)fsize;
                if (rpath == entry_path || fs::u8path(rpath).generic_u8string() == fs::u8path(entry_path).generic_u8string()) {
                    write_file_bytes(output_file, fdata, (size_t)fsize);
                    std::cout << "[PRISM] Extracted " << entry_path << " -> " << path_to_utf8(output_file) << " (" << fsize << " bytes)\n";
                    return;
                }
            }
        }
        throw std::runtime_error("Entry not found in archive: " + entry_path);
    } else if (decomp.size() >= 512 && precond::tar_check_header(decomp.data())) {
        size_t t_offset = 0;
        while (t_offset + 512 <= decomp.size()) {
            const char* header = (const char*)(decomp.data() + t_offset);
            if (header[0] == '\0') break;
            std::string name(header, 100);
            size_t null_pos = name.find('\0');
            if (null_pos != std::string::npos) name = name.substr(0, null_pos);
            char size_buf[12];
            std::memcpy(size_buf, header + 124, 11);
            size_buf[11] = '\0';
            uint64_t t_fsize = std::strtoull(size_buf, nullptr, 8);
            char typeflag = header[156];
            t_offset += 512;
            if (t_fsize > decomp.size() - t_offset) throw std::runtime_error("TAR truncated at file payload");
            const uint8_t* fdata = decomp.data() + t_offset;
            if (typeflag == '0' || typeflag == '\0' || typeflag == '5') {
                if (name == entry_path || fs::u8path(name).generic_u8string() == fs::u8path(entry_path).generic_u8string()) {
                    write_file_bytes(output_file, fdata, (size_t)t_fsize);
                    std::cout << "[PRISM] Extracted " << entry_path << " -> " << path_to_utf8(output_file) << " (" << t_fsize << " bytes)\n";
                    return;
                }
            }
            uint64_t blocks = (t_fsize / 512) + ((t_fsize % 512) ? 1 : 0);
            if (blocks > (decomp.size() - t_offset) / 512) break;
            t_offset += static_cast<size_t>(blocks) * 512;
        }
        throw std::runtime_error("Entry not found in tar: " + entry_path);
    } else {
        write_file_bytes(output_file, decomp.data(), decomp.size());
        std::cout << "[PRISM] Extracted single file -> " << path_to_utf8(output_file) << " (" << decomp.size() << " bytes)\n";
    }
}

void cmd_extract_many(const fs::path& input_prism, const fs::path& out_dir, const std::vector<std::string>& entries) {
    if (entries.empty()) return;

    std::unordered_set<std::string> wanted;
    wanted.reserve(entries.size() * 2);
    for (const auto& e : entries) {
        wanted.insert(e);
        wanted.insert(fs::u8path(e).generic_u8string());
    }

    {
        FILE* fp_chk = prism_fopen(input_prism, "rb");
        if (fp_chk) {
            uint8_t hdr_chk[PRISM_HEADER_LEN];
            if (std::fread(hdr_chk, 1, PRISM_HEADER_LEN, fp_chk) == PRISM_HEADER_LEN) {
                uint32_t fl_chk = 0, crc_chk = 0; uint64_t orig_chk = 0, cs_chk = 0;
                parse_prism_v2_header(hdr_chk, fl_chk, orig_chk, cs_chk, crc_chk);
                // Format v2 seekable selective-bucket fast path for xm
                if ((fl_chk & (1u << 6)) && (fl_chk & (1u << 1)) && !(fl_chk & (1u << 0)) && !(fl_chk & FLAG_MULTI_PART) && cs_chk >= TARDEMUX_V2_HDR_LEN) {
                    uint8_t thdr[TARDEMUX_V2_HDR_LEN];
                    if (std::fread(thdr, 1, TARDEMUX_V2_HDR_LEN, fp_chk) == TARDEMUX_V2_HDR_LEN) {
                        uint32_t meta_sz = 0, meta_crc = 0;
                        BucketEntryV2 btable[precond::BUCKET_COUNT];
                        std::memcpy(&meta_sz, thdr, 4);
                        std::memcpy(&meta_crc, thdr + 4, 4);
                        std::memcpy(btable, thdr + 8, 24 * precond::BUCKET_COUNT);
                        if (meta_sz > 0 && TARDEMUX_V2_HDR_LEN + meta_sz <= cs_chk) {
                            ByteVec meta_comp(meta_sz);
                            if (std::fread(meta_comp.data(), 1, meta_sz, fp_chk) == meta_sz &&
                                fast_crc32_parallel(meta_comp.data(), meta_sz) == meta_crc) {
                                ByteVec meta_stream = codecs::bsc_parallel_decompress(meta_comp.data(), meta_sz);
                                ByteVec().swap(meta_comp);
                                std::vector<Pdr2Entry> pdr2;
                                if (decode_pdr2(meta_stream.data(), meta_stream.size(), pdr2)) {
                                    bool has_special = false;
                                    for (const auto& pe : pdr2) {
                                        if (pe.path == "__prism_dedup_links__.tsv" || pe.path == "__prism_split_manifest__.tsv") {
                                            has_special = true; break;
                                        }
                                    }
                                    if (!has_special) {
                                        std::vector<size_t> hits;
                                        bool need_bucket[precond::BUCKET_COUNT] = {false};
                                        for (size_t i = 0; i < pdr2.size(); ++i) {
                                            if (wanted.count(pdr2[i].path) || wanted.count(fs::u8path(pdr2[i].path).generic_u8string())) {
                                                hits.push_back(i);
                                                if (pdr2[i].stored_size > 0) need_bucket[pdr2[i].b_id] = true;
                                            }
                                        }
                                        ByteVec dec_buckets[precond::BUCKET_COUNT];
                                        uint64_t boff = PRISM_HEADER_LEN + TARDEMUX_V2_HDR_LEN + meta_sz;
                                        for (int bi = 0; bi < precond::BUCKET_COUNT; ++bi) {
                                            if (need_bucket[bi] && btable[bi].b_comp > 0) {
                                                ByteVec bcomp_buf(static_cast<size_t>(btable[bi].b_comp));
                                                _fseeki64(fp_chk, static_cast<long long>(boff), SEEK_SET);
                                                if (std::fread(bcomp_buf.data(), 1, static_cast<size_t>(btable[bi].b_comp), fp_chk) != static_cast<size_t>(btable[bi].b_comp)) {
                                                    std::fclose(fp_chk);
                                                    throw std::runtime_error("Truncated bucket during xm");
                                                }
                                                if (fast_crc32_parallel(bcomp_buf.data(), static_cast<size_t>(btable[bi].b_comp)) != btable[bi].b_crc32) {
                                                    std::fclose(fp_chk);
                                                    throw std::runtime_error("Corrupted bucket payload (CRC32 mismatch)");
                                                }
                                                dec_buckets[bi] = decompress_bucket_payload(bcomp_buf.data(), btable[bi].b_comp, btable[bi].b_orig);
                                            }
                                            boff += btable[bi].b_comp;
                                        }
                                        std::fclose(fp_chk);
                                        for (size_t hi : hits) {
                                            const auto& pe = pdr2[hi];
                                            fs::path dst = out_dir / fs::u8path(sanitize_rel_path(pe.path));
                                            if (pe.bucket_off > dec_buckets[pe.b_id].size() || pe.stored_size > dec_buckets[pe.b_id].size() - pe.bucket_off) {
                                                throw std::runtime_error("PDR2 bucket offset out of bounds");
                                            }
                                            if (pe.is_psfp) {
                                                ByteVec sfp_out;
                                                const uint8_t* sp = dec_buckets[pe.b_id].data() + pe.bucket_off;
                                                if (!precond_fmt::sfp_decode(sp[0], sp + 1, static_cast<size_t>(pe.stored_size) - 1, pe.fsize, sfp_out) ||
                                                    sfp_out.size() != pe.fsize) {
                                                    throw std::runtime_error("Per-file PSFP decode failed during xm");
                                                }
                                                write_file_bytes(dst, sfp_out.data(), sfp_out.size());
                                            } else {
                                                write_file_bytes(dst, pe.fsize > 0 ? (dec_buckets[pe.b_id].data() + pe.bucket_off) : nullptr, static_cast<size_t>(pe.fsize));
                                            }
                                        }
                                        std::cout << "[PRISM] Extracted " << hits.size() << " entries -> " << path_to_utf8(out_dir) << "\n";
                                        return;
                                    }
                                }
                            }
                        }
                    }
                }
                if (fl_chk & FLAG_MULTI_PART) {
                    size_t extracted_cnt = 0;
                    for_each_multipart_entry(fp_chk, cs_chk, [&](uint32_t, uint32_t, const std::string& prefix, long long part_off, uint64_t part_len) {
                        bool any_match = false;
                        for (const auto& w : wanted) {
                            if (prefix.empty() || w.rfind(prefix, 0) == 0) { any_match = true; break; }
                        }
                        if (!any_match) return;
                        ByteVec part_buf(static_cast<size_t>(part_len));
                        _fseeki64(fp_chk, part_off, SEEK_SET);
                        if (part_len > 0 && std::fread(part_buf.data(), 1, static_cast<size_t>(part_len), fp_chk) != static_cast<size_t>(part_len)) return;
                        uint32_t pf = 0; uint64_t po = 0;
                        ByteVec decomp = decompress_archive_buffer(part_buf.data(), part_buf.size(), pf, po);
                        if (decomp.size() >= 8 && std::memcmp(decomp.data(), "PDIR", 4) == 0) {
                            uint32_t fc = 0; std::memcpy(&fc, decomp.data() + 4, 4);
                            size_t off = 8;
                            for (uint32_t i = 0; i < fc && off + 2 <= decomp.size(); ++i) {
                                uint16_t plen = 0; std::memcpy(&plen, decomp.data() + off, 2); off += 2;
                                if (decomp.size() - off < static_cast<size_t>(plen) + 8) throw std::runtime_error("PDIR truncated at path/size");
                                std::string rpath(reinterpret_cast<const char*>(decomp.data() + off), plen); off += plen;
                                uint64_t fsz = 0; std::memcpy(&fsz, decomp.data() + off, 8); off += 8;
                                if (fsz > decomp.size() - off) throw std::runtime_error("PDIR truncated at file payload");
                                const uint8_t* fdata = decomp.data() + off;
                                off += static_cast<size_t>(fsz);
                                std::string full_rel = prefix + rpath;
                                if (wanted.count(full_rel) || wanted.count(fs::u8path(full_rel).generic_u8string())) {
                                    write_file_bytes(out_dir / fs::u8path(sanitize_rel_path(full_rel)), fdata, static_cast<size_t>(fsz));
                                    ++extracted_cnt;
                                }
                            }
                        }
                    });
                    std::fclose(fp_chk);
                    std::cout << "[PRISM] Extracted " << extracted_cnt << " entries -> " << path_to_utf8(out_dir) << "\n";
                    return;
                }
            }
            std::fclose(fp_chk);
        }
    }

    uint32_t flags = 0;
    uint64_t orig_size = 0;
    auto decomp = decompress_archive_to_memory(input_prism, flags, orig_size);
    bool is_dir = (flags & (1 << 6));

    std::vector<WriteEntry> items;
    std::vector<fs::path> empty_dirs;

    if (is_dir) {
        if (decomp.size() >= 8 && std::memcmp(decomp.data(), "PDIR", 4) == 0) {
            uint32_t file_count = 0;
            std::memcpy(&file_count, decomp.data() + 4, 4);
            size_t offset = 8;
            for (uint32_t i = 0; i < file_count; ++i) {
                if (offset + 2 > decomp.size()) throw std::runtime_error("PDIR truncated at path length");
                uint16_t path_len = 0;
                std::memcpy(&path_len, decomp.data() + offset, 2);
                offset += 2;
                if (offset + path_len + 8 > decomp.size()) throw std::runtime_error("PDIR truncated at path/size");
                std::string rpath((const char*)(decomp.data() + offset), path_len);
                offset += path_len;
                uint64_t fsize = 0;
                std::memcpy(&fsize, decomp.data() + offset, 8);
                offset += 8;
                if (offset + fsize > decomp.size()) throw std::runtime_error("PDIR truncated at file payload");
                const uint8_t* fdata = decomp.data() + offset;
                offset += (size_t)fsize;

                if (wanted.count(rpath) || wanted.count(fs::u8path(rpath).generic_u8string())) {
                    items.push_back({out_dir / fs::u8path(sanitize_rel_path(rpath)), fdata, (size_t)fsize});
                }
            }
        }
    } else if (decomp.size() >= 512 && precond::tar_check_header(decomp.data())) {
        size_t t_offset = 0;
        while (t_offset + 512 <= decomp.size()) {
            const char* header = (const char*)(decomp.data() + t_offset);
            if (header[0] == '\0') break;
            std::string name(header, 100);
            size_t null_pos = name.find('\0');
            if (null_pos != std::string::npos) name = name.substr(0, null_pos);
            char size_buf[12];
            std::memcpy(size_buf, header + 124, 11);
            size_buf[11] = '\0';
            uint64_t t_fsize = std::strtoull(size_buf, nullptr, 8);
            char typeflag = header[156];
            t_offset += 512;
            if (t_fsize > decomp.size() - t_offset) throw std::runtime_error("TAR truncated at file payload");
            const uint8_t* fdata = decomp.data() + t_offset;
            if (typeflag == '0' || typeflag == '\0' || typeflag == '5') {
                if (!name.empty() && (wanted.count(name) || wanted.count(fs::u8path(name).generic_u8string()))) {
                    std::string clean_name = sanitize_rel_path(name);
                    if (typeflag == '5' || name.back() == '/') {
                        empty_dirs.push_back(out_dir / fs::u8path(clean_name));
                    } else {
                        items.push_back({out_dir / fs::u8path(clean_name), fdata, (size_t)t_fsize});
                    }
                }
            }
            uint64_t blocks = (t_fsize / 512) + ((t_fsize % 512) ? 1 : 0);
            if (blocks > (decomp.size() - t_offset) / 512) break;
            t_offset += static_cast<size_t>(blocks) * 512;
        }
    } else {
        if (wanted.count("archive")) {
            items.push_back({out_dir / "archive", decomp.data(), decomp.size()});
        }
    }

    if (items.empty() && empty_dirs.empty()) {
        throw std::runtime_error("No matching entries found in archive");
    }

    if (!items.empty()) {
        write_entries_parallel(out_dir, items);
    }
    for (const auto& d : empty_dirs) {
        prism_create_directories(d);
    }
    std::cout << "[PRISM] Extracted " << (items.size() + empty_dirs.size()) << " entries -> " << path_to_utf8(out_dir) << "\n";
}

struct ArchiveHeaderInfo {
    uint32_t version = 0;
    uint32_t flags = 0;
    uint64_t orig_size = 0;
    uint64_t comp_size = 0;
    uint64_t file_size = 0;
    bool has_pmet = false;
    std::string pmet_json;
};

inline ArchiveHeaderInfo read_archive_header_and_pmet(const fs::path& input_prism) {
    std::string pstr = path_to_utf8(input_prism);
    FILE* fp = prism_fopen(input_prism, "rb");
    if (!fp) throw std::runtime_error("Failed to open PRISM archive: " + pstr);

    uint64_t file_sz = 0;
    uint8_t hdr[PRISM_HEADER_LEN];
    std::string pmet_json;
    bool has_pmet = false;
    try {
        if (_fseeki64(fp, 0, SEEK_END) != 0) {
            throw std::runtime_error("Failed to seek PRISM archive: " + pstr);
        }
        long long file_sz_ll = _ftelli64(fp);
        if (file_sz_ll < static_cast<long long>(PRISM_HEADER_LEN)) {
            throw std::runtime_error("Invalid PRISM archive: too short");
        }
        file_sz = static_cast<uint64_t>(file_sz_ll);

        if (_fseeki64(fp, 0, SEEK_SET) != 0 || std::fread(hdr, 1, PRISM_HEADER_LEN, fp) != PRISM_HEADER_LEN) {
            throw std::runtime_error("Failed to read PRISM archive header");
        }
        uint32_t _fl = 0, _pcrc = 0; uint64_t _orig = 0, comp_size = 0;
        parse_prism_v2_header(hdr, _fl, _orig, comp_size, _pcrc);
        if (comp_size > file_sz || PRISM_HEADER_LEN + comp_size > file_sz) {
            throw std::runtime_error("Invalid PRISM archive truncated");
        }
        has_pmet = try_read_pmet_json(fp, file_sz, comp_size, pmet_json);
    } catch (...) {
        std::fclose(fp);
        codecs::reset_payload_progress(0);
        throw;
    }
    std::fclose(fp);

    ArchiveHeaderInfo info;
    std::memcpy(&info.version, hdr + 4, 4);
    std::memcpy(&info.flags, hdr + 8, 4);
    std::memcpy(&info.orig_size, hdr + 12, 8);
    std::memcpy(&info.comp_size, hdr + 20, 8);
    info.file_size = file_sz;
    info.has_pmet = has_pmet;
    info.pmet_json = std::move(pmet_json);
    return info;
}

void cmd_info(const fs::path& input_prism) {
    ArchiveHeaderInfo info = read_archive_header_and_pmet(input_prism);
    double ratio = info.orig_size > 0
        ? (static_cast<double>(info.file_size) / static_cast<double>(info.orig_size)) * 100.0
        : 0.0;
    double savings = info.orig_size > 0 ? (100.0 - ratio) : 0.0;

    std::ios::fmtflags old_flags = std::cout.flags();
    std::streamsize old_prec = std::cout.precision();

    std::cout << "=== PRISM Archive Info ===\n"
              << "File               : " << input_prism << "\n"
              << "Version            : " << info.version << "\n"
              << "Algorithm          : " << describe_algorithm(info.flags) << "\n"
              << "Flags              : " << info.flags << "\n"
              << "Original Size      : " << info.orig_size << " bytes\n"
              << "Compressed Payload : " << info.comp_size << " bytes\n"
              << "Archive Size       : " << info.file_size << " bytes\n"
              << std::fixed << std::setprecision(2)
              << "Ratio              : " << ratio << "%\n"
              << "Savings            : " << savings << "%\n";
    std::cout.flags(old_flags);
    std::cout.precision(old_prec);

    std::cout << "Is Directory       : " << ((info.flags & (1u << 6)) ? "Yes" : "No") << "\n"
              << "Pipelines          :\n"
              << "  - CDC            : " << ((info.flags & (1u << 0)) ? "Yes" : "No") << "\n"
              << "  - TarDemux       : " << ((info.flags & (1u << 1)) ? "Yes" : "No") << "\n"
              << "  - Stride         : " << ((info.flags & (1u << 2)) ? "Yes" : "No") << "\n"
              << "  - Exec X86       : " << ((info.flags & (1u << 3)) ? "Yes" : "No") << "\n"
              << "  - Exec SPARC     : " << ((info.flags & (1u << 4)) ? "Yes" : "No") << "\n"
              << "  - ZipPrecomp     : " << ((info.flags & (1u << 5)) ? "Yes" : "No") << "\n"
              << "  - Parallel LZMA  : " << ((info.flags & (1u << 7)) ? "Yes" : "No") << "\n"
              << "  - Parallel LZMA2 : " << ((info.flags & (1u << 8)) ? "Yes" : "No") << "\n";

    if (info.has_pmet) {
        std::cout << "\n=== Embedded Compression Metadata ===\n"
                  << "JSON: " << info.pmet_json << "\n";
    }
}

void cmd_meta(const fs::path& input_prism) {
    ArchiveHeaderInfo info = read_archive_header_and_pmet(input_prism);
    double ratio = info.orig_size > 0
        ? (static_cast<double>(info.file_size) / static_cast<double>(info.orig_size)) * 100.0
        : 0.0;
    double savings = info.orig_size > 0 ? (100.0 - ratio) : 0.0;
    std::string file_utf8 =
#ifdef _WIN32
        win_wide_to_utf8(input_prism.wstring().c_str());
#else
        input_prism.string();
#endif
    bool valid_pmet = info.has_pmet && !info.pmet_json.empty() &&
                      info.pmet_json.front() == '{' && info.pmet_json.back() == '}';

    std::ostringstream oss;
    oss << "{\"file\":\"" << json_escape(file_utf8) << "\""
        << ",\"version\":" << info.version
        << ",\"flags\":" << info.flags
        << ",\"is_dir\":" << ((info.flags & (1u << 6)) ? "true" : "false")
        << ",\"orig_bytes\":" << info.orig_size
        << ",\"payload_bytes\":" << info.comp_size
        << ",\"archive_bytes\":" << info.file_size
        << ",\"ratio_pct\":" << std::fixed << std::setprecision(4) << ratio
        << ",\"savings_pct\":" << std::fixed << std::setprecision(4) << savings
        << ",\"algorithm\":\"" << json_escape(describe_algorithm(info.flags)) << "\""
        << ",\"has_pmet\":" << (valid_pmet ? "true" : "false")
        << ",\"pmet\":" << (valid_pmet ? info.pmet_json : "null")
        << "}";
    std::cout << oss.str() << "\n" << std::flush;
}

} // namespace prism

void print_usage() {
    std::cout << "PRISM High-Performance Compressor v" << prism::PRISM_VERSION_STR << "\n"
              << "Usage:\n"
              << "  prism c <input_path|-> <output.prism|-> [--fast|-f] [--ultra|-u] [--level|-l N] [--device cpu|gpu|auto] [--meta|-m] [-y|--yes|--force] [-n|--no-overwrite]\n"
              << "  prism r <archive> <output.prism> [--fast|-f] [--ultra|-u] [--level|-l N] [--threads T] [--device cpu|gpu|auto] [--meta|-m] [-y|--yes|--force]\n"
              << "  prism d <input.prism|-> <output_path|-> [--device cpu|gpu|auto] [-y|--yes|--force] [-n|--no-overwrite]\n"
              << "  prism u <archive.prism> <path1> [path2 ...] [--level|-l N] [--meta|-m]\n"
              << "  prism i <input.prism>\n"
              << "  prism meta <input.prism>\n"
              << "  prism gpu-info\n"
              << "  prism t <input.prism> [--sha256]\n"
              << "  prism l <input.prism>\n"
              << "  prism x1 <input.prism> <entry_path> <output_file> [-y|--yes|--force] [-n|--no-overwrite]\n"
              << "  prism xm <input.prism> <out_dir> <entry1> [entry2 ...] [-y|--yes|--force] [-n|--no-overwrite]\n"
              << "Note: Use '-' as input/output in 'c' and 'd' for stdin/stdout streaming.\n";
}

int main(int argc, char* argv[]) {
#ifdef _WIN32
    SetPriorityClass(GetCurrentProcess(), NORMAL_PRIORITY_CLASS);
    {
        struct PrismPowerThrottlingState {
            ULONG Version;
            ULONG ControlMask;
            ULONG StateMask;
        };
        PrismPowerThrottlingState pts{1u, 0x1u | 0x4u, 0u};
        using SetProcessInfoFn = BOOL(WINAPI*)(HANDLE, DWORD, LPVOID, DWORD);
        auto pSetProcessInfo = reinterpret_cast<SetProcessInfoFn>(
            GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation"));
        if (pSetProcessInfo) {
            pSetProcessInfo(GetCurrentProcess(), 4u, &pts, sizeof(pts));
        }
    }
    SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED);
    struct WinExecStateGuard {
        ~WinExecStateGuard() { SetThreadExecutionState(ES_CONTINUOUS); }
    } win_exec_guard;
#endif
    try {
        prism::g_fast_mode = false;
        prism::codecs::g_ultra_mode = false;
        prism::codecs::g_comp_level = 5;
        prism::g_overwrite_mode = prism::OverwriteMode::AskInteractive;
        prism::g_embed_meta = false;
        prism::g_verify_sha256 = false;
        prism::gpu::g_compute_device = prism::gpu::ComputeDevice::Cpu;

        std::vector<std::string> args;
#ifdef _WIN32
        {
            int wargc = 0;
            LPWSTR* wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
            if (wargv && wargc > 0) {
                args.reserve(static_cast<size_t>(wargc));
                for (int i = 0; i < wargc; ++i) {
                    int need = WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, nullptr, 0, nullptr, nullptr);
                    if (need > 1) {
                        std::string s(static_cast<size_t>(need - 1), '\0');
                        WideCharToMultiByte(CP_UTF8, 0, wargv[i], -1, s.data(), need, nullptr, nullptr);
                        args.push_back(std::move(s));
                    } else {
                        args.emplace_back();
                    }
                }
                LocalFree(wargv);
            }
        }
#endif
        if (args.empty()) {
            args.reserve(static_cast<size_t>(argc));
            for (int i = 0; i < argc; ++i) args.emplace_back(argv[i]);
        }

        std::vector<std::string> pos;
        pos.reserve(args.size());
        int requested_threads = 0;
        for (size_t i = 1; i < args.size(); ++i) {
            std::string arg = args[i];
            if (arg == "--help" || arg == "-h") {
                print_usage();
                return 0;
            } else if (arg == "--fast" || arg == "-f") {
                prism::g_fast_mode = true;
                prism::codecs::g_ultra_mode = false;
                prism::codecs::g_comp_level = 1;
            } else if (arg == "--normal") {
                prism::g_fast_mode = false;
                prism::codecs::g_ultra_mode = false;
                prism::codecs::g_comp_level = 5;
            } else if (arg == "--ultra" || arg == "-u") {
                prism::g_fast_mode = false;
                prism::codecs::g_ultra_mode = true;
                prism::codecs::g_comp_level = 9;
            } else if (arg == "--level" || arg == "-l") {
                if (i + 1 >= args.size()) {
                    std::cerr << "[PRISM ERROR] Missing value for " << arg << ". Expected 1..9.\n";
                    return 1;
                }
                int lvl = std::clamp(std::atoi(args[++i].c_str()), 1, 9);
                prism::codecs::g_comp_level = lvl;
                prism::g_fast_mode = (lvl <= 2);
                prism::codecs::g_ultra_mode = (lvl >= 9);
            } else if (arg == "--threads" && i + 1 < args.size()) {
                requested_threads = std::clamp(std::atoi(args[++i].c_str()), 1, 64);
            } else if (arg == "--device") {
                if (i + 1 >= args.size()) {
                    std::cerr << "[PRISM ERROR] Missing value for --device. Expected cpu, gpu, or auto.\n";
                    return 1;
                }
                std::string dv = args[++i];
                for (char& ch : dv) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
                if (dv == "gpu") prism::gpu::g_compute_device = prism::gpu::ComputeDevice::Gpu;
                else if (dv == "auto") prism::gpu::g_compute_device = prism::gpu::ComputeDevice::Auto;
                else if (dv == "cpu") prism::gpu::g_compute_device = prism::gpu::ComputeDevice::Cpu;
                else {
                    std::cerr << "[PRISM ERROR] Invalid --device value '" << dv << "'. Expected cpu, gpu, or auto.\n";
                    return 1;
                }
            } else if (arg == "--gpu-info") {
                pos.emplace_back("gpu-info");
            } else if (arg.size() == 2 && arg[0] == '-' && arg[1] >= '1' && arg[1] <= '9') {
                int lvl = arg[1] - '0';
                prism::codecs::g_comp_level = lvl;
                prism::g_fast_mode = (lvl <= 2);
                prism::codecs::g_ultra_mode = (lvl >= 9);
            } else if (arg == "--meta" || arg == "-m") {
                prism::g_embed_meta = true;
            } else if (arg == "--sha256") {
                prism::g_verify_sha256 = true;
            } else if (arg == "-y" || arg == "--yes" || arg == "--force") {
                prism::g_overwrite_mode = prism::OverwriteMode::ForceYes;
            } else if (arg == "-n" || arg == "--no-overwrite") {
                prism::g_overwrite_mode = prism::OverwriteMode::NoClobber;
            } else {
                pos.push_back(std::move(arg));
            }
        }

        if (requested_threads == 0) {
            const char* env_t = std::getenv("OMP_NUM_THREADS");
            if (env_t && std::atoi(env_t) > 0) {
                requested_threads = std::clamp(std::atoi(env_t), 1, 64);
            } else {
                int procs = std::max(1, omp_get_num_procs());
                requested_threads = (procs >= 4) ? (procs - 2) : std::max(1, procs - 1);
            }
        }
        prism::codecs::g_max_threads.store(requested_threads, std::memory_order_relaxed);
        prism::codecs::g_free_threads.store(std::max(0, requested_threads - 1), std::memory_order_relaxed);
        omp_set_num_threads(requested_threads);
#ifdef _WIN32
        _putenv_s("OMP_NUM_THREADS", std::to_string(requested_threads).c_str());
#else
        setenv("OMP_NUM_THREADS", std::to_string(requested_threads).c_str(), 1);
#endif

        if (!pos.empty() && pos[0] == "gpu-info") {
            std::cout << prism::gpu::gpu_info_json() << "\n" << std::flush;
            return 0;
        }

        if (pos.size() < 2) {
            print_usage();
            return 1;
        }

        std::string cmd = pos[0];
        if (cmd == "c" || cmd == "a") {
            if (pos.size() < 3) throw std::runtime_error("Missing input or output archive path for compression");
            fs::path in = fs::u8path(pos[1]);
            fs::path out = fs::u8path(pos[2]);
            prism::cmd_compress(in, out);
        } else if (cmd == "r" || cmd == "repack") {
            if (pos.size() < 3) throw std::runtime_error("Missing input archive or output path for repack");
            fs::path in = fs::u8path(pos[1]);
            fs::path out = fs::u8path(pos[2]);
            prism::cmd_repack(in, out);
        } else if (cmd == "d" || cmd == "x") {
            if (pos.size() < 3) throw std::runtime_error("Missing output path for decompression");
            fs::path in = fs::u8path(pos[1]);
            fs::path out = fs::u8path(pos[2]);
            prism::cmd_decompress(in, out);
        } else if (cmd == "i") {
            fs::path in = fs::u8path(pos[1]);
            prism::cmd_info(in);
        } else if (cmd == "meta") {
            fs::path in = fs::u8path(pos[1]);
            prism::cmd_meta(in);
        } else if (cmd == "t") {
            fs::path in = fs::u8path(pos[1]);
            prism::cmd_verify(in);
        } else if (cmd == "l") {
            fs::path in = fs::u8path(pos[1]);
            prism::cmd_list(in);
        } else if (cmd == "x1") {
            if (pos.size() < 4) throw std::runtime_error("Missing entry path or output file for x1");
            fs::path in = fs::u8path(pos[1]);
            std::string entry = pos[2];
            fs::path out = fs::u8path(pos[3]);
            prism::cmd_extract_one(in, entry, out);
        } else if (cmd == "xm") {
            if (pos.size() < 4) throw std::runtime_error("Missing out_dir or entries for xm");
            fs::path in = fs::u8path(pos[1]);
            fs::path out_dir = fs::u8path(pos[2]);
            std::vector<std::string> entries;
            entries.reserve(pos.size() - 3);
            for (size_t i = 3; i < pos.size(); ++i) {
                entries.emplace_back(pos[i]);
            }
            prism::cmd_extract_many(in, out_dir, entries);
        } else if (cmd == "u" || cmd == "update") {
            if (pos.size() < 3) throw std::runtime_error("Missing archive or input paths for update");
            fs::path arc = fs::u8path(pos[1]);
            std::vector<fs::path> add_paths;
            add_paths.reserve(pos.size() - 2);
            for (size_t i = 2; i < pos.size(); ++i) {
                add_paths.emplace_back(fs::u8path(pos[i]));
            }
            prism::cmd_update(arc, add_paths);
        } else {
            std::cerr << "Unknown command: " << cmd << "\n";
            return 1;
        }
    } catch (const prism::repack::RepackExitCode& e) {
        std::cerr << (e.code == 4 ? "[PRISM REPACK_ENCRYPTED] " : "[PRISM REPACK_FALLBACK] ") << e.what() << "\n";
        return e.code;
    } catch (const std::exception& e) {
        std::cerr << "[PRISM ERROR] " << e.what() << "\n";
        return 1;
    }
    std::cout.flush();
    std::fflush(stdout);
    if (std::getenv("PRISM_NO_FAST_EXIT")) return 0;
    std::_Exit(0);
}
