#pragma once
// prism_repack.hpp — Native zero-temp-disk streaming archive reader & parallel inflater
// Supports ZIP/ZIP64 (Store + Deflate), TAR (USTAR / GNU LongName / PAX), and GZIP (.gz / .tar.gz / .tgz).

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

#include "zlib.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace prism {
namespace repack {

namespace fs = std::filesystem;

struct RepackExitCode : public std::runtime_error {
    int code;
    RepackExitCode(int c, const std::string& m) : std::runtime_error(m), code(c) {}
};

class MappedFile {
public:
    MappedFile() = default;
    ~MappedFile() { close(); }

    MappedFile(const MappedFile&) = delete;
    MappedFile& operator=(const MappedFile&) = delete;

    bool open(const fs::path& path, std::string& err) {
        close();
#ifdef _WIN32
        std::wstring wp = path.wstring();
        if (wp.size() >= 2 && wp[1] == L':' && wp.rfind(L"\\\\?\\", 0) != 0) {
            wp = L"\\\\?\\" + wp;
        }
        hFile_ = CreateFileW(
            wp.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
            OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (hFile_ == INVALID_HANDLE_VALUE) {
            err = "Failed to open archive for reading: " + path.string();
            return false;
        }
        LARGE_INTEGER li{};
        if (!GetFileSizeEx(hFile_, &li) || li.QuadPart < 0) {
            err = "Failed to get archive size: " + path.string();
            close();
            return false;
        }
        size_ = static_cast<size_t>(li.QuadPart);
        if (size_ == 0) {
            return true;
        }
        hMap_ = CreateFileMappingW(hFile_, nullptr, PAGE_READONLY, 0, 0, nullptr);
        if (!hMap_) {
            err = "Failed to create file mapping for archive: " + path.string();
            close();
            return false;
        }
        data_ = static_cast<const uint8_t*>(MapViewOfFile(hMap_, FILE_MAP_READ, 0, 0, 0));
        if (!data_) {
            err = "Failed to map archive into memory: " + path.string();
            close();
            return false;
        }
        return true;
#else
        fd_ = ::open(path.c_str(), O_RDONLY);
        if (fd_ < 0) {
            err = "Failed to open archive for reading: " + path.string();
            return false;
        }
        struct stat st{};
        if (fstat(fd_, &st) != 0 || st.st_size < 0) {
            err = "Failed to stat archive: " + path.string();
            close();
            return false;
        }
        size_ = static_cast<size_t>(st.st_size);
        if (size_ == 0) {
            return true;
        }
        void* p = mmap(nullptr, size_, PROT_READ, MAP_PRIVATE, fd_, 0);
        if (p == MAP_FAILED) {
            err = "Failed to mmap archive: " + path.string();
            close();
            return false;
        }
        data_ = static_cast<const uint8_t*>(p);
        return true;
#endif
    }

    void close() {
#ifdef _WIN32
        if (data_) {
            UnmapViewOfFile(data_);
            data_ = nullptr;
        }
        if (hMap_) {
            CloseHandle(hMap_);
            hMap_ = nullptr;
        }
        if (hFile_ != INVALID_HANDLE_VALUE) {
            CloseHandle(hFile_);
            hFile_ = INVALID_HANDLE_VALUE;
        }
#else
        if (data_ && size_ > 0) {
            munmap(const_cast<uint8_t*>(data_), size_);
            data_ = nullptr;
        }
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
#endif
        size_ = 0;
    }

    const uint8_t* data() const { return data_; }
    size_t size() const { return size_; }

private:
#ifdef _WIN32
    HANDLE hFile_ = INVALID_HANDLE_VALUE;
    HANDLE hMap_ = nullptr;
#else
    int fd_ = -1;
#endif
    const uint8_t* data_ = nullptr;
    size_t size_ = 0;
};

inline uint16_t rd_le16(const uint8_t* p) {
    uint16_t v = 0;
    std::memcpy(&v, p, 2);
    return v;
}
inline uint32_t rd_le32(const uint8_t* p) {
    uint32_t v = 0;
    std::memcpy(&v, p, 4);
    return v;
}
inline uint64_t rd_le64(const uint8_t* p) {
    uint64_t v = 0;
    std::memcpy(&v, p, 8);
    return v;
}

inline std::string oem_to_utf8_if_needed(const std::string& raw, bool is_utf8_flag) {
#ifdef _WIN32
    if (is_utf8_flag || raw.empty()) return raw;
    bool has_high = false;
    for (unsigned char c : raw) {
        if (c >= 0x80) { has_high = true; break; }
    }
    if (!has_high) return raw;
    int wlen = MultiByteToWideChar(CP_OEMCP, 0, raw.data(), static_cast<int>(raw.size()), nullptr, 0);
    if (wlen <= 0) return raw;
    std::wstring ws(static_cast<size_t>(wlen), L'\0');
    MultiByteToWideChar(CP_OEMCP, 0, raw.data(), static_cast<int>(raw.size()), ws.data(), wlen);
    int ulen = WideCharToMultiByte(CP_UTF8, 0, ws.data(), wlen, nullptr, 0, nullptr, nullptr);
    if (ulen <= 0) return raw;
    std::string out(static_cast<size_t>(ulen), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws.data(), wlen, out.data(), ulen, nullptr, nullptr);
    return out;
#else
    (void)is_utf8_flag;
    return raw;
#endif
}

inline std::string sanitize_archive_rel_path(std::string raw) {
    if (raw.empty()) return "";
    for (char& c : raw) {
        if (c == '\0') return "";
        if (c == '\\') c = '/';
    }
    // Strip Windows drive letter prefixes like "C:/" or "C:"
    while (raw.size() >= 2 &&
           ((raw[0] >= 'A' && raw[0] <= 'Z') || (raw[0] >= 'a' && raw[0] <= 'z')) &&
           raw[1] == ':') {
        raw.erase(0, 2);
    }
    while (!raw.empty() && raw[0] == '/') {
        raw.erase(0, 1);
    }
    if (raw.empty()) return "";

    std::string out;
    out.reserve(raw.size());
    size_t i = 0;
    while (i < raw.size()) {
        size_t j = raw.find('/', i);
        if (j == std::string::npos) j = raw.size();
        std::string_view seg(raw.data() + i, j - i);
        i = (j < raw.size()) ? j + 1 : raw.size();
        if (seg.empty() || seg == ".") continue;
        if (seg == "..") return "";
        if (!out.empty()) out.push_back('/');
        out.append(seg.data(), seg.size());
    }
    if (out.size() > 65535) return "";
    return out;
}

struct ZipParsedEntry {
    std::string rel_str;
    uint16_t method = 0;
    uint64_t data_off = 0;
    uint64_t comp_size = 0;
    uint64_t uncomp_size = 0;
    uint32_t crc32 = 0;
};

inline std::vector<ZipParsedEntry> parse_zip_mapped(const uint8_t* data, size_t size) {
    if (size < 22) {
        throw RepackExitCode(3, "ZIP archive too small for EOCD");
    }

    // Locate EOCD (0x06054b50) scanning backward up to 65557 bytes
    const size_t max_scan = std::min<size_t>(size, 65557ULL);
    const size_t scan_start = size - max_scan;
    size_t eocd_off = SIZE_MAX;
    for (size_t pos = size - 22; ; --pos) {
        if (rd_le32(data + pos) == 0x06054b50u) {
            uint16_t comment_len = rd_le16(data + pos + 20);
            if (pos + 22 + comment_len == size) {
                eocd_off = pos;
                break;
            }
        }
        if (pos == scan_start) break;
    }
    if (eocd_off == SIZE_MAX) {
        throw RepackExitCode(3, "ZIP End-of-Central-Directory not found");
    }

    uint16_t disk_num = rd_le16(data + eocd_off + 4);
    uint16_t cd_disk = rd_le16(data + eocd_off + 6);
    if (disk_num != 0 && disk_num != 0xFFFFu) {
        throw RepackExitCode(3, "Multi-disk ZIP archive not supported by streaming repack");
    }
    if (cd_disk != 0 && cd_disk != 0xFFFFu) {
        throw RepackExitCode(3, "Multi-disk ZIP archive not supported by streaming repack");
    }

    uint64_t cd_entries = rd_le16(data + eocd_off + 10);
    uint64_t cd_size = rd_le32(data + eocd_off + 12);
    uint64_t cd_offset = rd_le32(data + eocd_off + 16);

    bool is_zip64 = (cd_entries == 0xFFFFu || cd_size == 0xFFFFFFFFu || cd_offset == 0xFFFFFFFFu);
    uint64_t anchor_off = eocd_off;
    if (is_zip64) {
        if (eocd_off < 20) {
            throw RepackExitCode(3, "ZIP64 locator missing");
        }
        size_t loc_off = eocd_off - 20;
        if (rd_le32(data + loc_off) != 0x07064b50u) {
            throw RepackExitCode(3, "ZIP64 locator signature mismatch");
        }
        uint64_t z64_off = rd_le64(data + loc_off + 8);
        if (z64_off + 56 > size || rd_le32(data + z64_off) != 0x06064b50u) {
            throw RepackExitCode(3, "ZIP64 EOCD invalid");
        }
        uint32_t z64_disk = rd_le32(data + z64_off + 16);
        uint32_t z64_cd_disk = rd_le32(data + z64_off + 20);
        if (z64_disk != 0 || z64_cd_disk != 0) {
            throw RepackExitCode(3, "Multi-disk ZIP64 archive not supported by streaming repack");
        }
        cd_entries = rd_le64(data + z64_off + 32);
        cd_size = rd_le64(data + z64_off + 40);
        cd_offset = rd_le64(data + z64_off + 48);
        anchor_off = z64_off;
    }

    if (cd_size > anchor_off) {
        throw RepackExitCode(3, "ZIP central directory exceeds file bounds");
    }
    uint64_t base_shift = 0;
    if (cd_offset + cd_size <= anchor_off) {
        base_shift = anchor_off - (cd_offset + cd_size);
    }
    uint64_t cd_pos = cd_offset + base_shift;
    if (cd_pos + cd_size > size) {
        throw RepackExitCode(3, "ZIP central directory out of bounds");
    }

    std::vector<ZipParsedEntry> raw_entries;
    raw_entries.reserve(static_cast<size_t>(std::min<uint64_t>(cd_entries, 1000000ULL)));
    std::unordered_map<std::string, size_t> dedup_map;
    dedup_map.reserve(raw_entries.capacity());

    uint64_t cur = cd_pos;
    uint64_t cd_end = cd_pos + cd_size;
    for (uint64_t i = 0; i < cd_entries; ++i) {
        if (cur + 46 > cd_end) {
            throw RepackExitCode(3, "ZIP central directory entry truncated");
        }
        if (rd_le32(data + cur) != 0x02014b50u) {
            throw RepackExitCode(3, "ZIP central directory header signature mismatch");
        }
        uint16_t gp_flag = rd_le16(data + cur + 8);
        uint16_t method = rd_le16(data + cur + 10);
        uint32_t crc = rd_le32(data + cur + 16);
        uint64_t comp_size = rd_le32(data + cur + 20);
        uint64_t uncomp_size = rd_le32(data + cur + 24);
        uint16_t name_len = rd_le16(data + cur + 28);
        uint16_t extra_len = rd_le16(data + cur + 30);
        uint16_t comment_len = rd_le16(data + cur + 32);
        uint32_t ext_attr = rd_le32(data + cur + 38);
        uint64_t lh_offset = rd_le32(data + cur + 42);

        uint64_t next = cur + 46 + name_len + extra_len + comment_len;
        if (next > cd_end) {
            throw RepackExitCode(3, "ZIP central directory variable fields truncated");
        }

        if ((gp_flag & 1u) != 0) {
            throw RepackExitCode(4, "ZIP archive is password-protected");
        }

        // Parse ZIP64 extra field (0x0001)
        const uint8_t* extra = data + cur + 46 + name_len;
        size_t ep = 0;
        while (ep + 4 <= extra_len) {
            uint16_t hid = rd_le16(extra + ep);
            uint16_t hsz = rd_le16(extra + ep + 2);
            ep += 4;
            if (ep + hsz > extra_len) break;
            if (hid == 0x0001u) {
                size_t zp = ep;
                if (uncomp_size == 0xFFFFFFFFu && zp + 8 <= ep + hsz) {
                    uncomp_size = rd_le64(extra + zp);
                    zp += 8;
                }
                if (comp_size == 0xFFFFFFFFu && zp + 8 <= ep + hsz) {
                    comp_size = rd_le64(extra + zp);
                    zp += 8;
                }
                if (lh_offset == 0xFFFFFFFFu && zp + 8 <= ep + hsz) {
                    lh_offset = rd_le64(extra + zp);
                    zp += 8;
                }
            }
            ep += hsz;
        }

        std::string raw_name(reinterpret_cast<const char*>(data + cur + 46), name_len);
        cur = next;

        // Skip directory entries and Unix symlinks
        bool is_dir = (!raw_name.empty() && (raw_name.back() == '/' || raw_name.back() == '\\')) ||
                      ((ext_attr & 0x10u) != 0 && uncomp_size == 0);
        uint32_t unix_type = (ext_attr >> 16) & 0xF000u;
        bool is_symlink = (unix_type == 0xA000u);
        if (is_dir || is_symlink) continue;

        if (method != 0 && method != 8) {
            throw RepackExitCode(3, "Unsupported ZIP compression method: " + std::to_string(method));
        }

        raw_name = oem_to_utf8_if_needed(raw_name, (gp_flag & 0x0800u) != 0);
        std::string rel = sanitize_archive_rel_path(std::move(raw_name));
        if (rel.empty()) continue;

        uint64_t lh_pos = lh_offset + base_shift;
        if (lh_pos + 30 > size || rd_le32(data + lh_pos) != 0x04034b50u) {
            throw RepackExitCode(3, "ZIP local file header invalid for: " + rel);
        }
        uint16_t lfh_name_len = rd_le16(data + lh_pos + 26);
        uint16_t lfh_extra_len = rd_le16(data + lh_pos + 28);
        uint64_t data_off = lh_pos + 30 + lfh_name_len + lfh_extra_len;
        if (data_off > size || comp_size > size - data_off) {
            throw RepackExitCode(3, "ZIP entry payload out of bounds: " + rel);
        }

        ZipParsedEntry ent;
        ent.rel_str = std::move(rel);
        ent.method = method;
        ent.data_off = data_off;
        ent.comp_size = comp_size;
        ent.uncomp_size = uncomp_size;
        ent.crc32 = crc;

        auto it = dedup_map.find(ent.rel_str);
        if (it != dedup_map.end()) {
            raw_entries[it->second] = std::move(ent);
        } else {
            dedup_map.emplace(ent.rel_str, raw_entries.size());
            raw_entries.push_back(std::move(ent));
        }
    }
    return raw_entries;
}

inline uint32_t crc32_chunked(const uint8_t* ptr, size_t len, uint32_t seed = 0u) {
    uLong c = seed;
    size_t off = 0;
    constexpr size_t CHUNK = 64ULL << 20;
    while (off < len) {
        uInt n = static_cast<uInt>(std::min<size_t>(CHUNK, len - off));
        c = ::crc32(c, ptr + off, n);
        off += n;
    }
    return static_cast<uint32_t>(c);
}

inline bool zip_inflate_entry(
    const uint8_t* src,
    uint64_t comp_size,
    uint16_t method,
    uint8_t* dst,
    size_t max_out,
    size_t& out_written,
    bool full_verify,
    uint32_t expected_crc,
    uint64_t expected_uncomp,
    std::string& err)
{
    out_written = 0;
    if (method == 0) {
        if (full_verify && comp_size != expected_uncomp) {
            err = "ZIP stored entry size mismatch";
            return false;
        }
        size_t n = std::min<size_t>(max_out, static_cast<size_t>(comp_size));
        if (n > 0) std::memcpy(dst, src, n);
        out_written = n;
        if (full_verify) {
            if (out_written != static_cast<size_t>(expected_uncomp)) {
                err = "ZIP stored entry buffer too small";
                return false;
            }
            uint32_t got_crc = crc32_chunked(dst, out_written);
            if (got_crc != expected_crc) {
                err = "ZIP stored entry CRC-32 mismatch";
                return false;
            }
        }
        return true;
    }

    if (method != 8) {
        err = "Unsupported ZIP method: " + std::to_string(method);
        return false;
    }

    z_stream zs{};
    if (inflateInit2(&zs, -MAX_WBITS) != Z_OK) {
        err = "zlib inflateInit2 failed";
        return false;
    }

    uint64_t in_off = 0;
    size_t out_off = 0;
    constexpr size_t MAX_ZCHUNK = 256ULL << 20;
    int ret = Z_OK;

    while (true) {
        if (zs.avail_in == 0 && in_off < comp_size) {
            uInt take = static_cast<uInt>(std::min<uint64_t>(MAX_ZCHUNK, comp_size - in_off));
            zs.next_in = const_cast<Bytef*>(src + in_off);
            zs.avail_in = take;
            in_off += take;
        }
        if (zs.avail_out == 0 && out_off < max_out) {
            uInt put = static_cast<uInt>(std::min<size_t>(MAX_ZCHUNK, max_out - out_off));
            zs.next_out = dst + out_off;
            zs.avail_out = put;
            out_off += put;
        }
        ret = inflate(&zs, Z_NO_FLUSH);
        if (ret == Z_STREAM_END) {
            break;
        }
        if (ret != Z_OK) {
            if (ret == Z_BUF_ERROR && !full_verify && out_off >= max_out && zs.avail_out == 0) {
                break;
            }
            inflateEnd(&zs);
            err = "zlib inflate error (" + std::to_string(ret) + ")";
            return false;
        }
        if (!full_verify && zs.avail_out == 0 && out_off >= max_out) {
            break;
        }
    }

    out_written = static_cast<size_t>(zs.total_out);
    inflateEnd(&zs);

    if (full_verify) {
        if (ret != Z_STREAM_END) {
            err = "ZIP deflate stream did not reach end";
            return false;
        }
        if (out_written != static_cast<size_t>(expected_uncomp)) {
            err = "ZIP deflate entry size mismatch (expected " +
                  std::to_string(expected_uncomp) + ", got " + std::to_string(out_written) + ")";
            return false;
        }
        uint32_t got_crc = crc32_chunked(dst, out_written);
        if (got_crc != expected_crc) {
            err = "ZIP deflate entry CRC-32 mismatch";
            return false;
        }
    }
    return true;
}

struct TarParsedEntry {
    std::string rel_str;
    uint64_t data_off = 0;
    uint64_t fsize = 0;
};

inline bool tar_header_checksum_ok(const uint8_t* hdr) {
    bool all_zero = true;
    for (int i = 0; i < 512; ++i) {
        if (hdr[i] != 0) { all_zero = false; break; }
    }
    if (all_zero) return false;
    uint64_t stored = 0;
    bool any_digit = false;
    for (int i = 148; i < 156; ++i) {
        uint8_t c = hdr[i];
        if (c == 0 || c == ' ') continue;
        if (c < '0' || c > '7') return false;
        any_digit = true;
        stored = (stored << 3) | static_cast<uint64_t>(c - '0');
    }
    if (!any_digit) return false;
    uint64_t sum_u = 0;
    int64_t sum_s = 0;
    for (int i = 0; i < 512; ++i) {
        uint8_t b = (i >= 148 && i < 156) ? static_cast<uint8_t>(' ') : hdr[i];
        sum_u += b;
        sum_s += static_cast<int8_t>(b);
    }
    return (sum_u == stored) || (sum_s >= 0 && static_cast<uint64_t>(sum_s) == stored);
}

inline bool tar_parse_size(const uint8_t* p, uint64_t& out) {
    if (p[0] & 0x80u) {
        // GNU base-256 big-endian
        out = 0;
        for (int i = 1; i < 12; ++i) {
            out = (out << 8) | p[i];
        }
        return true;
    }
    out = 0;
    for (int i = 0; i < 12; ++i) {
        uint8_t c = p[i];
        if (c == 0 || c == ' ') continue;
        if (c < '0' || c > '7') return false;
        out = (out << 3) | static_cast<uint64_t>(c - '0');
    }
    return true;
}

inline std::vector<TarParsedEntry> parse_tar_buffer(const uint8_t* data, size_t size, bool& valid_tar) {
    valid_tar = false;
    std::vector<TarParsedEntry> out;
    if (size < 512 || !tar_header_checksum_ok(data)) return out;
    valid_tar = true;

    std::unordered_map<std::string, size_t> dedup_map;
    std::string gnu_long_name;
    std::string pax_path;
    size_t pos = 0;

    while (pos + 512 <= size) {
        const uint8_t* hdr = data + pos;
        bool all_zero = true;
        for (int i = 0; i < 512; ++i) {
            if (hdr[i] != 0) { all_zero = false; break; }
        }
        if (all_zero) break;
        if (!tar_header_checksum_ok(hdr)) {
            valid_tar = !out.empty();
            break;
        }
        uint64_t fsz = 0;
        if (!tar_parse_size(hdr + 124, fsz)) {
            valid_tar = false;
            out.clear();
            return out;
        }
        char tflag = static_cast<char>(hdr[156]);
        size_t data_off = pos + 512;
        uint64_t padded = ((fsz + 511ULL) / 512ULL) * 512ULL;
        if (data_off > size || fsz > size - data_off) {
            valid_tar = false;
            out.clear();
            return out;
        }
        size_t next_pos = (padded <= size - data_off) ? (data_off + static_cast<size_t>(padded)) : size;

        if (tflag == 'L') {
            std::string s(reinterpret_cast<const char*>(data + data_off), static_cast<size_t>(fsz));
            while (!s.empty() && s.back() == '\0') s.pop_back();
            gnu_long_name = std::move(s);
        } else if (tflag == 'x') {
            std::string pax(reinterpret_cast<const char*>(data + data_off), static_cast<size_t>(fsz));
            size_t pp = 0;
            while (pp < pax.size()) {
                size_t sp = pax.find(' ', pp);
                if (sp == std::string::npos) break;
                size_t rlen = static_cast<size_t>(std::strtoull(pax.substr(pp, sp - pp).c_str(), nullptr, 10));
                if (rlen == 0 || pp + rlen > pax.size()) break;
                std::string rec = pax.substr(sp + 1, rlen - (sp + 1 - pp));
                if (!rec.empty() && rec.back() == '\n') rec.pop_back();
                if (rec.rfind("path=", 0) == 0) {
                    pax_path = rec.substr(5);
                }
                pp += rlen;
            }
        } else if (tflag == '0' || tflag == '\0') {
            std::string name;
            if (!pax_path.empty()) {
                name = std::move(pax_path);
                pax_path.clear();
            } else if (!gnu_long_name.empty()) {
                name = std::move(gnu_long_name);
                gnu_long_name.clear();
            } else {
                size_t nlen = strnlen(reinterpret_cast<const char*>(hdr), 100);
                std::string nm(reinterpret_cast<const char*>(hdr), nlen);
                if (std::memcmp(hdr + 257, "ustar", 5) == 0) {
                    size_t plen = strnlen(reinterpret_cast<const char*>(hdr + 345), 155);
                    if (plen > 0) {
                        std::string pref(reinterpret_cast<const char*>(hdr + 345), plen);
                        name = pref + "/" + nm;
                    } else {
                        name = std::move(nm);
                    }
                } else {
                    name = std::move(nm);
                }
            }
            gnu_long_name.clear();
            pax_path.clear();

            std::string rel = sanitize_archive_rel_path(std::move(name));
            if (!rel.empty()) {
                TarParsedEntry te{std::move(rel), static_cast<uint64_t>(data_off), fsz};
                auto it = dedup_map.find(te.rel_str);
                if (it != dedup_map.end()) {
                    out[it->second] = std::move(te);
                } else {
                    dedup_map.emplace(te.rel_str, out.size());
                    out.push_back(std::move(te));
                }
            }
        } else {
            // Skip directories, symlinks, FIFOs, global PAX headers, etc.
            gnu_long_name.clear();
            pax_path.clear();
        }
        pos = next_pos;
    }
    return out;
}

inline std::vector<uint8_t> inflate_gzip_mapped(const uint8_t* data, size_t size, size_t max_ram_bytes) {
    if (size < 18 || data[0] != 0x1F || data[1] != 0x8B || data[2] != 0x08) {
        throw RepackExitCode(3, "Invalid GZIP header");
    }
    z_stream zs{};
    if (inflateInit2(&zs, 16 + MAX_WBITS) != Z_OK) {
        throw RepackExitCode(3, "zlib inflateInit2 (gzip) failed");
    }
    std::vector<uint8_t> out;
    out.reserve(std::min<size_t>(max_ram_bytes, std::max<size_t>(size * 3, 65536)));
    uint8_t buf[262144];
    size_t in_off = 0;

    while (true) {
        if (zs.avail_in == 0 && in_off < size) {
            uInt take = static_cast<uInt>(std::min<size_t>(256ULL << 20, size - in_off));
            zs.next_in = const_cast<Bytef*>(data + in_off);
            zs.avail_in = take;
            in_off += take;
        }
        zs.next_out = buf;
        zs.avail_out = sizeof(buf);
        int ret = inflate(&zs, Z_NO_FLUSH);
        size_t produced = sizeof(buf) - zs.avail_out;
        if (produced > 0) {
            if (out.size() + produced > max_ram_bytes) {
                inflateEnd(&zs);
                throw RepackExitCode(3, "GZIP stream exceeds in-memory repack budget");
            }
            out.insert(out.end(), buf, buf + produced);
        }
        if (ret == Z_STREAM_END) {
            if (zs.avail_in > 0 || in_off < size) {
                // Multi-member gzip stream
                if (inflateReset(&zs) != Z_OK) {
                    inflateEnd(&zs);
                    throw RepackExitCode(3, "zlib inflateReset (gzip) failed");
                }
                continue;
            }
            break;
        }
        if (ret != Z_OK) {
            inflateEnd(&zs);
            throw RepackExitCode(3, "GZIP inflate error (" + std::to_string(ret) + ")");
        }
    }
    inflateEnd(&zs);
    return out;
}

} // namespace repack
} // namespace prism
