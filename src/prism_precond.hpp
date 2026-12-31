#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <vector>
#include <omp.h>
#ifdef __AVX2__
#include <immintrin.h>
#endif
#include "zlib.h"
#include "preflate.h"
#include "prism_buf.hpp"
#include "prism_gpu.hpp"

namespace prism::precond {

struct CdcResult {
    bool applied = false;
    uint64_t orig_size = 0;
    uint32_t num_unique = 0;
    uint32_t num_refs = 0;
    ByteVec unique_payload;
    ByteVec chunk_table;
};

struct LrmResult {
    bool applied = false;
    uint64_t orig_size = 0;
    ByteVec literals;
    ByteVec tokens;
};

struct StrideResult {
    bool applied = false;
    uint8_t stride = 1;
    uint64_t delta_mask = 0;
    uint64_t orig_size = 0;
    ByteVec data;
};

struct ZipPrecompResult {
    bool applied = false;
    uint32_t num_entries = 0;
    uint64_t orig_size = 0;
    ByteVec transformed;
    ByteVec patch_meta;
};

enum TarBucketId : uint8_t {
    BUCKET_TEXT = 0,
    BUCKET_STRIDE = 1,
    BUCKET_EXEC_X86 = 2,
    BUCKET_EXEC_SPARC = 3,
    BUCKET_BINARY = 4,
    BUCKET_TAR_ARCHIVE = 5,
    BUCKET_STORE = 6,
    BUCKET_BINARY_BWT = 7,
    BUCKET_COUNT = 8
};

struct TarDemuxResult {
    bool applied = false;
    bool png_psfp_dominant = false;
    uint64_t orig_size = 0;
    ByteVec meta_stream;
    ByteVec buckets[BUCKET_COUNT];
};

enum ExecType : uint8_t {
    EXEC_NONE = 0,
    EXEC_X86 = 1,
    EXEC_SPARC = 2,
    EXEC_ARM64 = 3
};

// Helper: read/write little/big endian
inline uint16_t read_le16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
}
inline uint16_t read_be16(const uint8_t* p) {
    return (static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]);
}
inline uint32_t read_le32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}
inline uint32_t read_be32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}
inline uint64_t read_le64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; --i) {
        v = (v << 8) | p[i];
    }
    return v;
}
inline void write_le64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>(v & 0xFF);
        v >>= 8;
    }
}

inline size_t count_printable_ascii(const uint8_t* data, size_t len) {
    size_t count = 0;
    size_t i = 0;
#ifdef __AVX2__
    const __m256i v31  = _mm256_set1_epi8(31);
    const __m256i v127 = _mm256_set1_epi8(127);
    const __m256i v9   = _mm256_set1_epi8(9);
    const __m256i v10  = _mm256_set1_epi8(10);
    const __m256i v13  = _mm256_set1_epi8(13);
    for (; i + 32 <= len; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + i));
        __m256i ge32 = _mm256_cmpgt_epi8(v, v31);
        __m256i le126 = _mm256_cmpgt_epi8(v127, v);
        __m256i mask = _mm256_and_si256(ge32, le126);
        mask = _mm256_or_si256(mask, _mm256_cmpeq_epi8(v, v9));
        mask = _mm256_or_si256(mask, _mm256_cmpeq_epi8(v, v10));
        mask = _mm256_or_si256(mask, _mm256_cmpeq_epi8(v, v13));
        count += static_cast<size_t>(__builtin_popcount(static_cast<uint32_t>(_mm256_movemask_epi8(mask))));
    }
#endif
    for (; i < len; ++i) {
        uint8_t c = data[i];
        if ((c >= 32 && c <= 126) || c == 9 || c == 10 || c == 13) {
            count++;
        }
    }
    return count;
}

// Counts printable ASCII bytes plus valid UTF-8 multibyte sequences so UTF-8 text
// (e.g. CJK/Cyrillic/accented JSON/JS/MD) routes to BUCKET_TEXT instead of binary/stride.
inline size_t count_printable_text(const uint8_t* data, size_t len) {
    size_t ascii = count_printable_ascii(data, len);
    if (ascii * 100 >= len * 78 || ascii * 100 < len * 15) return ascii;
    size_t total = 0;
    for (size_t i = 0; i < len; ) {
        uint8_t c = data[i];
        if ((c >= 32 && c <= 126) || c == 9 || c == 10 || c == 13) {
            ++total;
            ++i;
        } else if (c >= 0xC2 && c <= 0xDF && i + 1 < len && (data[i + 1] & 0xC0) == 0x80) {
            total += 2;
            i += 2;
        } else if (c >= 0xE0 && c <= 0xEF && i + 2 < len &&
                   (data[i + 1] & 0xC0) == 0x80 && (data[i + 2] & 0xC0) == 0x80) {
            total += 3;
            i += 3;
        } else if (c >= 0xF0 && c <= 0xF4 && i + 3 < len &&
                   (data[i + 1] & 0xC0) == 0x80 && (data[i + 2] & 0xC0) == 0x80 && (data[i + 3] & 0xC0) == 0x80) {
            total += 4;
            i += 4;
        } else {
            ++i;
        }
    }
    return total;
}

inline ExecType detect_executable(const uint8_t* data, size_t len) {
    if (!data || len < 64) return EXEC_NONE;

    // Check Windows PE
    if (data[0] == 'M' && data[1] == 'Z') {
        if (len >= 64) {
            uint32_t e_lfanew = read_le32(data + 60);
            if (e_lfanew > 0 && e_lfanew + 6 <= len) {
                if (data[e_lfanew] == 'P' && data[e_lfanew + 1] == 'E' &&
                    data[e_lfanew + 2] == 0 && data[e_lfanew + 3] == 0) {
                    if (e_lfanew + 6 <= len) {
                        uint16_t machine = read_le16(data + e_lfanew + 4);
                        if (machine == 0x014c || machine == 0x8664 || machine == 0xAA64) {
                            if (e_lfanew + 22 <= len) {
                                uint16_t opt_sz = read_le16(data + e_lfanew + 20);
                                const size_t opt_off = static_cast<size_t>(e_lfanew) + 24;
                                if (opt_sz >= 8 && opt_off + 8 <= len) {
                                    uint32_t size_of_code = read_le32(data + opt_off + 4);
                                    if (size_of_code < 16384) return EXEC_NONE;
                                    // Skip managed .NET / Mono / Unity IL PEs (CLR Runtime Header DataDirectory[14])
                                    uint16_t magic = read_le16(data + opt_off);
                                    if (magic == 0x010b || magic == 0x020b) {
                                        const size_t rva_cnt_rel = (magic == 0x020b) ? 108 : 92;
                                        const size_t clr_rel = (magic == 0x020b) ? (112 + 14 * 8) : (96 + 14 * 8);
                                        if (opt_sz >= clr_rel + 8 && opt_off + clr_rel + 8 <= len) {
                                            uint32_t num_rva = read_le32(data + opt_off + rva_cnt_rel);
                                            if (num_rva > 14) {
                                                uint32_t clr_va = read_le32(data + opt_off + clr_rel);
                                                uint32_t clr_sz = read_le32(data + opt_off + clr_rel + 4);
                                                if (clr_va != 0 && clr_sz >= 72) return EXEC_NONE;
                                            }
                                        }
                                    }
                                }
                            }
                            return (machine == 0xAA64) ? EXEC_ARM64 : EXEC_X86;
                        }
                    }
                }
            }
        }
    }

    // Check ELF
    if (len >= 52 && data[0] == 0x7F && data[1] == 'E' && data[2] == 'L' && data[3] == 'F') {
        uint8_t ei_data = data[5];  // 1 = LE, 2 = BE
        if (len >= 20) {
            uint16_t e_machine = (ei_data == 2) ? read_be16(data + 18) : read_le16(data + 18);
            if (ei_data == 2) {
                // Big-endian SPARC
                if (e_machine == 2 || e_machine == 43 || e_machine == 18) {
                    return EXEC_SPARC;
                }
            } else if (ei_data == 1) {
                // Little-endian x86 / x64 / ARM64
                if (e_machine == 3 || e_machine == 62) {
                    return EXEC_X86;
                }
                if (e_machine == 183) {
                    return EXEC_ARM64;
                }
            }
        }
    }

    return EXEC_NONE;
}

// SplitMix64 PRNG for deterministic Gear table generation
inline uint64_t splitmix64_next(uint64_t& state) {
    state += 0x9e3779b97f4a7c15ULL;
    uint64_t z = state;
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

inline void generate_gear_table(uint64_t gear[256]) {
    uint64_t seed = 0x12345678abcdef00ULL;
    for (int i = 0; i < 256; ++i) {
        gear[i] = splitmix64_next(seed);
    }
}

// Fast 64-bit ILP hash for CDC chunk deduplication (32 bytes at a time)
inline uint64_t hash_bytes(const uint8_t* p, size_t len) {
    uint64_t h0 = 0x9e3779b97f4a7c15ULL ^ (static_cast<uint64_t>(len) * 0xbf58476d1ce4e5b9ULL);
    uint64_t h1 = 0xbf58476d1ce4e5b9ULL + len;
    uint64_t h2 = 0x94d049bb133111ebULL ^ len;
    uint64_t h3 = 0x517cc1b727220a95ULL - len;
    size_t i = 0;
    for (; i + 32 <= len; i += 32) {
        uint64_t w0, w1, w2, w3;
        std::memcpy(&w0, p + i + 0, 8);
        std::memcpy(&w1, p + i + 8, 8);
        std::memcpy(&w2, p + i + 16, 8);
        std::memcpy(&w3, p + i + 24, 8);
        h0 = (h0 ^ w0) * 0xbf58476d1ce4e5b9ULL;
        h1 = (h1 ^ w1) * 0x94d049bb133111ebULL;
        h2 = (h2 ^ w2) * 0x9e3779b97f4a7c15ULL;
        h3 = (h3 ^ w3) * 0x517cc1b727220a95ULL;
    }
    uint64_t h = (h0 ^ (h0 >> 30)) ^ (h1 ^ (h1 >> 27)) ^ (h2 ^ (h2 >> 31)) ^ (h3 ^ (h3 >> 29));
    for (; i + 8 <= len; i += 8) {
        uint64_t w;
        std::memcpy(&w, p + i, 8);
        h ^= w * 0xbf58476d1ce4e5b9ULL;
        h = (h ^ (h >> 30)) * 0x94d049bb133111ebULL;
    }
    if (i < len) {
        uint64_t tail = 0;
        std::memcpy(&tail, p + i, len - i);
        h ^= tail * 0xbf58476d1ce4e5b9ULL;
        h = (h ^ (h >> 30)) * 0x94d049bb133111ebULL;
    }
    h ^= static_cast<uint64_t>(len);
    h = (h ^ (h >> 30)) * 0xbf58476d1ce4e5b9ULL;
    h = (h ^ (h >> 27)) * 0x94d049bb133111ebULL;
    return h ^ (h >> 31);
}

inline ByteVec sourcemap_unescape_encode(const uint8_t* data, size_t len, bool& applied) {
    applied = false;
    ByteVec out;
    if (!data || len < 65536) return out;
    const char* key = "\"sourcesContent\":[";
    const size_t klen = 18;
    size_t pos = 0;
    size_t transformed_bytes = 0;
    while (pos + klen < len) {
        const uint8_t* found = std::search(data + pos, data + len,
            reinterpret_cast<const uint8_t*>(key), reinterpret_cast<const uint8_t*>(key) + klen);
        if (found == data + len) break;
        size_t foff = static_cast<size_t>(found - data) + klen;
        if (!applied) {
            out.reserve(len);
            applied = true;
        }
        out.insert(out.end(), data + pos, data + foff);
        size_t i = foff;
        // Process JSON array of strings until ']'
        while (i < len) {
            if (data[i] == ']') {
                out.push_back(']');
                ++i;
                break;
            }
            if (data[i] != '"') {
                out.push_back(data[i++]);
                continue;
            }
            out.push_back('"');
            ++i;
            size_t str_start = i;
            while (i < len) {
                uint8_t c = data[i];
                if (c == '"') {
                    out.push_back(0x01);
                    out.push_back(0x02); // end-of-string marker
                    ++i;
                    break;
                } else if (c == '\\' && i + 1 < len) {
                    uint8_t n = data[i + 1];
                    if (n == 'n') { out.push_back('\n'); i += 2; continue; }
                    if (n == 't') { out.push_back('\t'); i += 2; continue; }
                    if (n == '"') { out.push_back('"'); i += 2; continue; }
                    if (n == '\\') { out.push_back('\\'); i += 2; continue; }
                    out.push_back(0x01);
                    out.push_back('\\');
                    ++i;
                } else if (c == 0x01 || c == '\n' || c == '\t' || c == '\\') {
                    out.push_back(0x01);
                    out.push_back(c);
                    ++i;
                } else {
                    out.push_back(c);
                    ++i;
                }
            }
            transformed_bytes += (i - str_start);
        }
        pos = i;
    }
    if (!applied || transformed_bytes < 65536) {
        applied = false;
        ByteVec().swap(out);
        return out;
    }
    if (pos < len) out.insert(out.end(), data + pos, data + len);
    return out;
}

inline bool sourcemap_unescape_decode(const uint8_t* data, size_t len, size_t expected_orig, ByteVec& out) {
    if (!data) return false;
    out.clear();
    out.reserve(expected_orig);
    const char* key = "\"sourcesContent\":[";
    const size_t klen = 18;
    size_t pos = 0;
    while (pos < len) {
        const uint8_t* found = (len - pos >= klen)
            ? std::search(data + pos, data + len,
                reinterpret_cast<const uint8_t*>(key), reinterpret_cast<const uint8_t*>(key) + klen)
            : (data + len);
        if (found == data + len) {
            out.insert(out.end(), data + pos, data + len);
            break;
        }
        size_t foff = static_cast<size_t>(found - data) + klen;
        out.insert(out.end(), data + pos, data + foff);
        size_t i = foff;
        while (i < len) {
            if (data[i] == ']') {
                out.push_back(']');
                ++i;
                break;
            }
            if (data[i] != '"') {
                out.push_back(data[i++]);
                continue;
            }
            out.push_back('"');
            ++i;
            while (i < len) {
                uint8_t c = data[i];
                if (c == 0x01) {
                    if (i + 1 >= len) return false;
                    uint8_t n = data[i + 1];
                    if (n == 0x02) {
                        out.push_back('"');
                        i += 2;
                        break;
                    }
                    out.push_back(n);
                    i += 2;
                } else if (c == '\n') {
                    out.push_back('\\'); out.push_back('n'); ++i;
                } else if (c == '\t') {
                    out.push_back('\\'); out.push_back('t'); ++i;
                } else if (c == '"') {
                    out.push_back('\\'); out.push_back('"'); ++i;
                } else if (c == '\\') {
                    out.push_back('\\'); out.push_back('\\'); ++i;
                } else {
                    out.push_back(c);
                    ++i;
                }
            }
        }
        pos = i;
    }
    return out.size() == expected_orig;
}

inline bool fast_is_incompressible_4k(const uint8_t* p, size_t len) {
    if (!p || len < 65536) return false;
    uint32_t hist[256] = {};
    const size_t n = 4096;
    const size_t step = (len - n) / 4;
    for (size_t s = 0; s < 4; ++s) {
        const uint8_t* q = p + s * step;
        for (size_t i = 0; i < 1024; ++i) hist[q[i]]++;
    }
    int uniq = 0;
    double ent = 0.0;
    const double inv_n = 1.0 / 4096.0;
    for (int i = 0; i < 256; ++i) {
        if (hist[i] > 0) {
            uniq++;
            double pr = hist[i] * inv_n;
            ent -= pr * std::log2(pr);
        }
    }
    return (uniq >= 250 && ent > 7.92);
}

inline CdcResult cdc_encode(const uint8_t* data, size_t len) {
    CdcResult res;
    res.orig_size = len;
    if (!data || len < 2048 || fast_is_incompressible_4k(data, len)) {
        res.applied = false;
        return res;
    }

    static const std::array<uint64_t, 256> gear = []() {
        std::array<uint64_t, 256> t{};
        generate_gear_table(t.data());
        return t;
    }();

    const size_t MIN_CHUNK = 512;
    const size_t MAX_CHUNK = 8192;
    const uint64_t TARGET_MASK = 0x7FF; // 2 KiB avg

    std::vector<uint32_t> chunk_lengths;
    std::vector<const uint8_t*> chunk_ptrs;
    const size_t est_chunks = len / 1536 + 64;
    chunk_lengths.reserve(est_chunks);
    chunk_ptrs.reserve(est_chunks);

    // Parallel / GPU Gear mask scan for >= 8 MiB buffers (100% bit-exact with serial loop).
    std::vector<uint32_t> hit_words;
    bool use_hit_words = false;
    if (len >= (8ULL << 20)) {
        const size_t num_words = (len + 31ULL) / 32ULL;
        hit_words.assign(num_words, 0u);
        use_hit_words = prism::gpu::PrismGpu::instance().gear_mask_scan(
            data, len, gear.data(), TARGET_MASK, hit_words.data());
#ifdef _OPENMP
        if (!use_hit_words && !omp_in_parallel() && len >= (16ULL << 20)) {
            const uint64_t* gtbl = gear.data();
            const int64_t nw_i64 = static_cast<int64_t>(num_words);
            #pragma omp parallel for schedule(static)
            for (int64_t gid = 0; gid < nw_i64; ++gid) {
                const size_t s = static_cast<size_t>(gid) << 5;
                const size_t w0 = (s >= 64) ? (s - 64) : 0;
                uint64_t hw = 0;
                for (size_t p = w0; p < s; ++p) {
                    hw = (hw << 1) + gtbl[data[p]];
                }
                const size_t e = std::min(s + 32, len);
                uint32_t word = 0u;
                const uint32_t n = static_cast<uint32_t>(e - s);
                for (uint32_t k = 0; k < n; ++k) {
                    hw = (hw << 1) + gtbl[data[s + k]];
                    if ((hw & TARGET_MASK) == 0) {
                        word |= (1u << k);
                    }
                }
                hit_words[static_cast<size_t>(gid)] = word;
            }
            use_hit_words = true;
        }
#endif
    }

    size_t start = 0;
    if (use_hit_words) {
        while (start < len) {
            size_t scan_start = std::min(start + MIN_CHUNK, len);
            size_t max_end = std::min(start + MAX_CHUNK, len);
            size_t end = scan_start;
            uint64_t h = 0;
            bool found = false;
            // First 11 bytes after MIN_CHUNK use h reset to 0 (TARGET_MASK = 0x7FF is 11 bits).
            const size_t warm_end = std::min(scan_start + 11, max_end);
            while (end < warm_end) {
                h = (h << 1) + gear[data[end]];
                end++;
                if ((h & TARGET_MASK) == 0) {
                    found = true;
                    break;
                }
            }
            if (!found && end < max_end) {
                // For pos >= scan_start + 11, (h & 0x7FF) matches global Gear hash bit-for-bit.
                size_t p = end;
                while (p < max_end) {
                    const size_t wi = p >> 5;
                    const uint32_t bit = static_cast<uint32_t>(p & 31);
                    uint32_t w = hit_words[wi] & (~0u << bit);
                    if (w != 0) {
                        const size_t hit = (wi << 5) + static_cast<size_t>(__builtin_ctz(w));
                        if (hit < max_end) {
                            end = hit + 1;
                            found = true;
                        } else {
                            end = max_end;
                        }
                        break;
                    }
                    p = (wi + 1) << 5;
                }
                if (!found) end = max_end;
            }
            size_t chunk_len = end - start;
            chunk_lengths.push_back(static_cast<uint32_t>(chunk_len));
            chunk_ptrs.push_back(data + start);
            start = end;
        }
    } else {
        while (start < len) {
            size_t end = std::min(start + MIN_CHUNK, len);
            uint64_t h = 0;
            while (end < len && (end - start < MAX_CHUNK)) {
                h = (h << 1) + gear[data[end]];
                end++;
                if ((h & TARGET_MASK) == 0) {
                    break;
                }
            }
            size_t chunk_len = end - start;
            chunk_lengths.push_back(static_cast<uint32_t>(chunk_len));
            chunk_ptrs.push_back(data + start);
            start = end;
        }
    }

    struct UniqueChunkInfo {
        const uint8_t* ptr;
        uint32_t len;
        uint32_t id;
        uint64_t hash;
        int32_t next;
    };

    const size_t num_chunks = chunk_lengths.size();
    if (num_chunks < 2) return res;
    const size_t min_ht = std::max<size_t>(64, num_chunks * 2);
    size_t ht_size = 64;
    while (ht_size < min_ht) {
        ht_size <<= 1;
    }
    const size_t ht_mask = ht_size - 1;

    std::vector<UniqueChunkInfo> unique_registry;
    unique_registry.reserve(num_chunks);
    std::vector<int32_t> buckets(ht_size, -1);

    res.unique_payload.clear();
    res.chunk_table.resize(num_chunks * 4);
    uint32_t next_unique_id = 0;
    size_t unique_bytes = 0;

    std::vector<uint64_t> chunk_hashes(num_chunks);
    #pragma omp parallel for schedule(static) if(num_chunks >= 2048 && !omp_in_parallel())
    for (size_t i = 0; i < num_chunks; ++i) {
        chunk_hashes[i] = hash_bytes(chunk_ptrs[i], chunk_lengths[i]);
    }

    for (size_t i = 0; i < num_chunks; ++i) {
        uint32_t clen = chunk_lengths[i];
        const uint8_t* cptr = chunk_ptrs[i];
        uint64_t h = chunk_hashes[i];
        size_t b = static_cast<size_t>(h) & ht_mask;

        bool duplicated = false;
        uint32_t dup_id = 0;

        for (int32_t idx = buckets[b]; idx != -1; idx = unique_registry[idx].next) {
            const auto& uinfo = unique_registry[idx];
            if (uinfo.hash == h && uinfo.len == clen &&
                std::memcmp(cptr, uinfo.ptr, clen) == 0) {
                duplicated = true;
                dup_id = uinfo.id;
                break;
            }
        }

        if (duplicated) {
            uint32_t tag = 0x80000000U | dup_id;
            std::memcpy(res.chunk_table.data() + i * 4, &tag, 4);
            res.num_refs++;
        } else {
            uint32_t new_id = next_unique_id++;
            int32_t reg_idx = static_cast<int32_t>(unique_registry.size());
            unique_registry.push_back(UniqueChunkInfo{cptr, clen, new_id, h, buckets[b]});
            unique_bytes += clen;
            buckets[b] = reg_idx;

            uint32_t tag = clen;
            std::memcpy(res.chunk_table.data() + i * 4, &tag, 4);
            res.num_unique++;
        }
    }

    size_t compressed_est = unique_bytes + res.chunk_table.size();
    if (compressed_est >= len * 92 / 100) {
        ByteVec().swap(res.chunk_table);
        res.applied = false;
        return res;
    }
    std::vector<int32_t>().swap(buckets);
    res.unique_payload.resize(unique_bytes);
    size_t up_off = 0;
    for (const auto& uinfo : unique_registry) {
        if (uinfo.len > 0) {
            std::memcpy(res.unique_payload.data() + up_off, uinfo.ptr, uinfo.len);
            up_off += uinfo.len;
        }
    }
    res.applied = true;
    return res;
}

// Fast 16 KiB-avg CDC deduplication for BUCKET_STORE (catches exact duplicate files/blocks across GBs)
inline CdcResult cdc_encode_store(const uint8_t* data, size_t len) {
    CdcResult res;
    res.orig_size = len;
    if (!data || len < 4ULL * 1024 * 1024) {
        res.applied = false;
        return res;
    }

    static const std::array<uint64_t, 256> gear = []() {
        std::array<uint64_t, 256> t{};
        generate_gear_table(t.data());
        return t;
    }();

    const size_t MIN_CHUNK = 8192;
    const size_t MAX_CHUNK = 65536;
    const uint64_t TARGET_MASK = 0x3FFF; // 16 KiB avg

    std::vector<uint32_t> chunk_lengths;
    std::vector<const uint8_t*> chunk_ptrs;
    const size_t est_chunks = len / 12288 + 64;
    chunk_lengths.reserve(est_chunks);
    chunk_ptrs.reserve(est_chunks);

    size_t start = 0;
    while (start < len) {
        size_t end = std::min(start + MIN_CHUNK, len);
        uint64_t h = 0;
        while (end < len && (end - start < MAX_CHUNK)) {
            h = (h << 1) + gear[data[end]];
            end++;
            if ((h & TARGET_MASK) == 0) break;
        }
        chunk_lengths.push_back(static_cast<uint32_t>(end - start));
        chunk_ptrs.push_back(data + start);
        start = end;
    }

    struct UniqueChunkInfo {
        const uint8_t* ptr;
        uint32_t len;
        uint32_t id;
        uint64_t hash;
        int32_t next;
    };

    const size_t num_chunks = chunk_lengths.size();
    if (num_chunks < 2) return res;
    const size_t min_ht = std::max<size_t>(64, num_chunks * 2);
    size_t ht_size = 64;
    while (ht_size < min_ht) ht_size <<= 1;
    const size_t ht_mask = ht_size - 1;

    std::vector<UniqueChunkInfo> unique_registry;
    unique_registry.reserve(num_chunks);
    std::vector<int32_t> buckets(ht_size, -1);

    res.unique_payload.clear();
    res.chunk_table.resize(num_chunks * 4);
    uint32_t next_unique_id = 0;
    size_t unique_bytes = 0;

    std::vector<uint64_t> chunk_hashes(num_chunks);
    #pragma omp parallel for schedule(static) if(num_chunks >= 2048 && !omp_in_parallel())
    for (size_t i = 0; i < num_chunks; ++i) {
        chunk_hashes[i] = hash_bytes(chunk_ptrs[i], chunk_lengths[i]);
    }

    for (size_t i = 0; i < num_chunks; ++i) {
        uint32_t clen = chunk_lengths[i];
        const uint8_t* cptr = chunk_ptrs[i];
        uint64_t h = chunk_hashes[i];
        size_t b = static_cast<size_t>(h) & ht_mask;

        bool duplicated = false;
        uint32_t dup_id = 0;
        for (int32_t idx = buckets[b]; idx != -1; idx = unique_registry[idx].next) {
            const auto& uinfo = unique_registry[idx];
            if (uinfo.hash == h && uinfo.len == clen &&
                std::memcmp(cptr, uinfo.ptr, clen) == 0) {
                duplicated = true;
                dup_id = uinfo.id;
                break;
            }
        }

        if (duplicated) {
            uint32_t tag = 0x80000000U | dup_id;
            std::memcpy(res.chunk_table.data() + i * 4, &tag, 4);
            res.num_refs++;
        } else {
            uint32_t new_id = next_unique_id++;
            int32_t reg_idx = static_cast<int32_t>(unique_registry.size());
            unique_registry.push_back(UniqueChunkInfo{cptr, clen, new_id, h, buckets[b]});
            unique_bytes += clen;
            buckets[b] = reg_idx;
            uint32_t tag = clen;
            std::memcpy(res.chunk_table.data() + i * 4, &tag, 4);
            res.num_unique++;
        }
    }

    size_t compressed_est = unique_bytes + res.chunk_table.size();
    if (compressed_est + 65536 >= len) {
        ByteVec().swap(res.chunk_table);
        res.applied = false;
        return res;
    }
    std::vector<int32_t>().swap(buckets);
    res.unique_payload.resize(unique_bytes);
    size_t up_off = 0;
    for (const auto& uinfo : unique_registry) {
        if (uinfo.len > 0) {
            std::memcpy(res.unique_payload.data() + up_off, uinfo.ptr, uinfo.len);
            up_off += uinfo.len;
        }
    }
    res.applied = true;
    return res;
}

inline bool cdc_decode(const uint8_t* unique_payload, size_t up_len,
                const uint8_t* chunk_table, size_t ct_len,
                uint64_t orig_size, ByteVec& out) {
    const size_t out_size = static_cast<size_t>(orig_size);
    out.resize(out_size);

    std::vector<uint64_t> chunk_offsets;
    std::vector<uint32_t> chunk_lengths;
    chunk_offsets.reserve(ct_len / 4);
    chunk_lengths.reserve(ct_len / 4);

    size_t up_cursor = 0;
    size_t ct_cursor = 0;
    size_t out_cursor = 0;

    struct CopySpan {
        const uint8_t* src;
        size_t dst_off;
        size_t len;
    };
    const bool use_spans = (out_size >= 4ULL * 1024 * 1024 && omp_get_max_threads() > 1);
    std::vector<CopySpan> spans;
    if (use_spans) {
        spans.reserve(ct_len / 4);
    }

    while (ct_cursor + 4 <= ct_len) {
        uint32_t tag = read_le32(chunk_table + ct_cursor);
        ct_cursor += 4;

        if ((tag & 0x80000000U) == 0) {
            uint32_t clen = tag;
            if (clen > up_len - up_cursor || clen > out_size - out_cursor) return false;
            chunk_offsets.push_back(up_cursor);
            chunk_lengths.push_back(clen);

            if (clen > 0) {
                if (use_spans) {
                    spans.push_back(CopySpan{unique_payload + up_cursor, out_cursor, clen});
                } else {
                    std::memcpy(out.data() + out_cursor, unique_payload + up_cursor, clen);
                }
            }
            up_cursor += clen;
            out_cursor += clen;
        } else {
            uint32_t ref_id = tag & 0x7FFFFFFF;
            if (ref_id >= chunk_offsets.size()) return false;
            uint64_t off = chunk_offsets[ref_id];
            uint32_t clen = chunk_lengths[ref_id];
            if (off > up_len || clen > up_len - off || clen > out_size - out_cursor) return false;

            if (clen > 0) {
                if (use_spans) {
                    spans.push_back(CopySpan{unique_payload + off, out_cursor, clen});
                } else {
                    std::memcpy(out.data() + out_cursor, unique_payload + off, clen);
                }
            }
            out_cursor += clen;
        }
    }

    if (out_cursor != out_size) return false;
    if (!spans.empty()) {
        #pragma omp parallel for schedule(dynamic, 32)
        for (int i = 0; i < static_cast<int>(spans.size()); ++i) {
            std::memcpy(out.data() + spans[i].dst_off, spans[i].src, spans[i].len);
        }
    }
    return true;
}

inline void write_leb128(ByteVec& out, uint64_t v) {
    while (v >= 0x80) {
        out.push_back(static_cast<uint8_t>((v & 0x7F) | 0x80));
        v >>= 7;
    }
    out.push_back(static_cast<uint8_t>(v));
}

inline bool read_leb128(const uint8_t* buf, size_t len, size_t& pos, uint64_t& val) {
    if (pos < len) {
        uint8_t b0 = buf[pos];
        if (b0 < 0x80u) {
            val = b0;
            pos += 1;
            return true;
        }
        if (pos + 1 < len) {
            uint8_t b1 = buf[pos + 1];
            if (b1 < 0x80u) {
                val = static_cast<uint64_t>(b0 & 0x7Fu) | (static_cast<uint64_t>(b1) << 7);
                pos += 2;
                return true;
            }
        }
    }
    val = 0;
    unsigned shift = 0;
    while (pos < len) {
        uint8_t b = buf[pos++];
        val |= static_cast<uint64_t>(b & 0x7F) << shift;
        if ((b & 0x80) == 0) return true;
        shift += 7;
        if (shift >= 64) return false;
    }
    return false;
}

inline LrmResult lrm_encode(const uint8_t* data, size_t len, int mode = 0, size_t far_dist = 4ULL * 1024 * 1024, size_t min_match_local = 64) {
    LrmResult res;
    res.orig_size = len;
    if (!data || len < 4ULL * 1024 * 1024 || (mode != 4 && len > 512ULL * 1024 * 1024)) {
        res.applied = false;
        return res;
    }

    static const std::array<uint64_t, 256> gear = []() {
        std::array<uint64_t, 256> t{};
        generate_gear_table(t.data());
        return t;
    }();

    struct LitSpan {
        size_t off;
        size_t len;
    };

    if (mode == 4) {
        const size_t HT_BITS = 20;
        const size_t HT_SIZE = 1ULL << HT_BITS;
        const uint64_t HT_MASK = HT_SIZE - 1;
        const uint64_t SAMPLE_MASK = 0x7FULL;
        const size_t MIN_MATCH_LOCAL = min_match_local;
        const size_t MIN_MATCH_FAR = 64;
        const size_t FAR_DIST = far_dist;
        const size_t MAX_DIST = 4ULL * 1024 * 1024 * 1024;
        const size_t MIN_DIST = 2048;

        struct LrmSlot64 {
            uint64_t p[2] = {~0ULL, ~0ULL};
            uint32_t fp[2] = {0u, 0u};
        };
        std::vector<LrmSlot64> ht(HT_SIZE);
        std::vector<LitSpan> lit_spans;
        lit_spans.reserve(1024);
        size_t total_lit_bytes = 0;
        res.tokens.reserve(len / 128);

        size_t anchor = 0;
        size_t pos = 0;
        uint64_t h = 0;
        for (size_t i = 0; i < 32 && i < len; ++i) {
            h = (h << 1) + gear[data[i]];
        }
        pos = 32;

        const size_t scan_limit = (len >= MIN_MATCH_FAR) ? (len - MIN_MATCH_FAR + 1) : 0;
        std::vector<uint32_t> hit_words;
        bool use_hit_words = false;
        if (len >= (8ULL << 20)) {
            const size_t num_words = (len + 31ULL) / 32ULL;
            hit_words.assign(num_words, 0u);
            use_hit_words = prism::gpu::PrismGpu::instance().gear_mask_scan(
                data, len, gear.data(), SAMPLE_MASK, hit_words.data());
#ifdef _OPENMP
            if (!use_hit_words && !omp_in_parallel() && len >= (16ULL << 20)) {
                const uint64_t* gtbl = gear.data();
                const int64_t nw_i64 = static_cast<int64_t>(num_words);
                #pragma omp parallel for schedule(static)
                for (int64_t gid = 0; gid < nw_i64; ++gid) {
                    const size_t s = static_cast<size_t>(gid) << 5;
                    const size_t w0 = (s >= 64) ? (s - 64) : 0;
                    uint64_t hw = 0;
                    for (size_t p = w0; p < s; ++p) {
                        hw = (hw << 1) + gtbl[data[p]];
                    }
                    const size_t e = std::min(s + 32, len);
                    uint32_t word = 0u;
                    const uint32_t n = static_cast<uint32_t>(e - s);
                    for (uint32_t k = 0; k < n; ++k) {
                        hw = (hw << 1) + gtbl[data[s + k]];
                        if ((hw & SAMPLE_MASK) == 0) {
                            word |= (1u << k);
                        }
                    }
                    hit_words[static_cast<size_t>(gid)] = word;
                }
                use_hit_words = true;
            }
#endif
        }

        auto process_lrm4_hit = [&](size_t hit_pos, uint64_t hit_h) -> size_t {
            if (hit_pos + 8 > len) return 0;
            uint64_t w8;
            std::memcpy(&w8, data + hit_pos, 8);
            uint32_t cur_fp = static_cast<uint32_t>((w8 * 0x9e3779b97f4a7c15ULL) >> 32);

            size_t slot_idx = static_cast<size_t>((hit_h >> 7) & HT_MASK);
            LrmSlot64& sl = ht[slot_idx];
            uint64_t cands[2] = { sl.p[0], sl.p[1] };
            uint32_t cfp[2]   = { sl.fp[0], sl.fp[1] };
            sl.p[1] = sl.p[0];   sl.p[0] = static_cast<uint64_t>(hit_pos);
            sl.fp[1] = sl.fp[0]; sl.fp[0] = cur_fp;

            size_t best_mlen = 0;
            size_t best_m_start = 0, best_p_start = 0, best_m_end = 0;
            for (int ci = 0; ci < 2; ++ci) {
                uint64_t prev_u64 = cands[ci];
                if (prev_u64 == ~0ULL || cfp[ci] != cur_fp) continue;
                size_t prev = static_cast<size_t>(prev_u64);
                size_t dist0 = hit_pos - prev;
                if (prev >= hit_pos || dist0 < MIN_DIST || dist0 > MAX_DIST || prev + 8 > len) {
                    continue;
                }
                uint64_t pw8;
                std::memcpy(&pw8, data + prev, 8);
                if (pw8 != w8) {
                    continue;
                }
                size_t m_start = hit_pos;
                size_t p_start = prev;
                while (m_start > anchor && p_start > 0 && data[m_start - 1] == data[p_start - 1]) {
                    --m_start;
                    --p_start;
                }
                size_t m_end = hit_pos + 8;
                size_t p_end = prev + 8;
#ifdef __AVX2__
                while (m_end + 32 <= len) {
                    __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + p_end));
                    __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + m_end));
                    uint32_t eq = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(va, vb)));
                    if (eq != 0xFFFFFFFFu) {
                        size_t adv = static_cast<size_t>(__builtin_ctz(~eq));
                        m_end += adv;
                        p_end += adv;
                        goto lrm4_match_done;
                    }
                    m_end += 32;
                    p_end += 32;
                }
#endif
                while (m_end + 8 <= len) {
                    uint64_t a, b;
                    std::memcpy(&a, data + p_end, 8);
                    std::memcpy(&b, data + m_end, 8);
                    if (a != b) {
                        size_t adv = static_cast<size_t>(__builtin_ctzll(a ^ b) >> 3);
                        m_end += adv;
                        p_end += adv;
                        break;
                    }
                    m_end += 8;
                    p_end += 8;
                }
                while (m_end < len && data[p_end] == data[m_end]) {
                    ++m_end;
                    ++p_end;
                }
#ifdef __AVX2__
lrm4_match_done:
#endif
                size_t mlen = m_end - m_start;
                size_t req = (dist0 >= FAR_DIST) ? MIN_MATCH_FAR : MIN_MATCH_LOCAL;
                if (mlen >= req && mlen > best_mlen) {
                    best_mlen = mlen;
                    best_m_start = m_start;
                    best_p_start = p_start;
                    best_m_end = m_end;
                }
            }
            if (best_mlen > 0) {
                size_t lit_len = best_m_start - anchor;
                size_t dist = best_m_start - best_p_start;
                write_leb128(res.tokens, static_cast<uint64_t>(lit_len));
                write_leb128(res.tokens, static_cast<uint64_t>(dist));
                write_leb128(res.tokens, static_cast<uint64_t>(best_mlen));
                if (lit_len > 0) {
                    lit_spans.push_back(LitSpan{anchor, lit_len});
                    total_lit_bytes += lit_len;
                }
                anchor = best_m_end;
                return best_m_end;
            }
            return 0;
        };

        if (use_hit_words) {
            const size_t num_words = hit_words.size();
            size_t wi = pos >> 5;
            uint32_t w = (wi < num_words) ? (hit_words[wi] & (~0u << static_cast<uint32_t>(pos & 31))) : 0u;
            while (pos < scan_limit && wi < num_words) {
                if (w == 0u) {
                    ++wi;
                    if (wi >= num_words || (wi << 5) >= scan_limit) break;
                    w = hit_words[wi];
                    continue;
                }
                uint32_t bit = static_cast<uint32_t>(__builtin_ctz(w));
                w &= (w - 1u);
                size_t hit_pos = (wi << 5) + bit;
                if (hit_pos >= scan_limit) break;
                // Recompute low 27 bits of h (bits 0..26 cover SAMPLE_MASK (7) + HT_BITS (20)).
                uint64_t hh = 0;
                const size_t w0 = (hit_pos >= 26) ? (hit_pos - 26) : 0;
                for (size_t p = w0; p <= hit_pos; ++p) {
                    hh = (hh << 1) + gear[data[p]];
                }
                size_t jump_to = process_lrm4_hit(hit_pos, hh);
                if (jump_to > 0) {
                    pos = jump_to;
                    wi = pos >> 5;
                    w = (wi < num_words) ? (hit_words[wi] & (~0u << static_cast<uint32_t>(pos & 31))) : 0u;
                }
            }
        } else {
            while (pos + MIN_MATCH_FAR <= len) {
                h = (h << 1) + gear[data[pos]];
                if ((h & SAMPLE_MASK) == 0) {
                    size_t jump_to = process_lrm4_hit(pos, h);
                    if (jump_to > 0) {
                        pos = jump_to;
                        h = 0;
                        size_t warm_start = (pos >= 32) ? (pos - 32) : 0;
                        for (size_t wi = warm_start; wi < pos; ++wi) {
                            h = (h << 1) + gear[data[wi]];
                        }
                        continue;
                    }
                }
                ++pos;
            }
        }
        if (anchor < len) {
            size_t tail_len = len - anchor;
            lit_spans.push_back(LitSpan{anchor, tail_len});
            total_lit_bytes += tail_len;
        }
        if (total_lit_bytes + res.tokens.size() >= (len * 98) / 100) {
            ByteVec().swap(res.tokens);
            res.applied = false;
            return res;
        }
        std::vector<LrmSlot64>().swap(ht);
        res.literals.resize(total_lit_bytes);
        size_t dst_off = 0;
        for (const auto& sp : lit_spans) {
            std::memcpy(res.literals.data() + dst_off, data + sp.off, sp.len);
            dst_off += sp.len;
        }
        res.applied = true;
        return res;
    }

    size_t HT_BITS = (mode == 3) ? 21 : ((mode == 2) ? 19 : 20);
    if (len < (16ULL << 20) && HT_BITS > 18) HT_BITS = 18;
    else if (len < (64ULL << 20) && HT_BITS > 19) HT_BITS = 19;
    else if (len < (128ULL << 20) && HT_BITS > 20) HT_BITS = 20;
    const size_t HT_SIZE = 1ULL << HT_BITS;
    const uint64_t HT_MASK = HT_SIZE - 1;
    const uint64_t SAMPLE_MASK = (mode == 1 || mode == 3) ? 0x0FULL : ((mode == 2) ? 0x3FULL : 0x1FULL);
    const size_t MIN_MATCH_LOCAL = min_match_local;
    const size_t MIN_MATCH_FAR = 32;
    const size_t MIN_MATCH = MIN_MATCH_FAR;
    const size_t FAR_DIST = far_dist;
    const size_t MAX_DIST = 1024ULL * 1024 * 1024;
    const size_t MIN_DIST = 2048;

    struct alignas(32) LrmSlot {
        uint32_t p[4];  // 0 = empty (pos starts at 32)
        uint32_t fp[4]; // 32-bit fingerprint of 8 bytes at data+pos
    };
    struct FreeDeleter {
        void operator()(void* ptr) const noexcept { std::free(ptr); }
    };
    std::unique_ptr<LrmSlot[], FreeDeleter> ht(
        static_cast<LrmSlot*>(std::calloc(HT_SIZE, sizeof(LrmSlot))));
    if (!ht) throw std::bad_alloc();
    std::vector<LitSpan> lit_spans;
    lit_spans.reserve(1024);
    size_t total_lit_bytes = 0;
    res.tokens.reserve(len / 64);

    size_t anchor = 0;
    size_t pos = 0;
    uint64_t h = 0;

    auto process_lrm_hit = [&](size_t hit_pos, size_t slot_idx, uint32_t cur_fp) -> size_t {
        if (hit_pos + 8 > len) return 0;
        uint64_t w8;
        std::memcpy(&w8, data + hit_pos, 8);
        LrmSlot& sl = ht[slot_idx];
        uint32_t cands[4] = { sl.p[0], sl.p[1], sl.p[2], sl.p[3] };
        uint32_t cfp[4]   = { sl.fp[0], sl.fp[1], sl.fp[2], sl.fp[3] };
        sl.p[3] = sl.p[2]; sl.p[2] = sl.p[1]; sl.p[1] = sl.p[0]; sl.p[0] = static_cast<uint32_t>(hit_pos);
        sl.fp[3] = sl.fp[2]; sl.fp[2] = sl.fp[1]; sl.fp[1] = sl.fp[0]; sl.fp[0] = cur_fp;

        size_t best_mlen = 0;
        size_t best_m_start = 0, best_p_start = 0, best_m_end = 0;

        const int max_ci = (mode >= 3) ? 4 : 2;
        for (int ci = 0; ci < max_ci; ++ci) {
            uint32_t prev_u32 = cands[ci];
            if (prev_u32 == 0 || cfp[ci] != cur_fp) continue;
            size_t prev = static_cast<size_t>(prev_u32);
            size_t dist0 = hit_pos - prev;
            if (prev >= hit_pos || dist0 < MIN_DIST || dist0 > MAX_DIST ||
                prev + 8 > len || hit_pos + 8 > len) {
                continue;
            }
            uint64_t pw8;
            std::memcpy(&pw8, data + prev, 8);
            if (pw8 != w8) {
                continue;
            }
            size_t m_start = hit_pos;
            size_t p_start = prev;
            while (m_start > anchor && p_start > 0 && data[m_start - 1] == data[p_start - 1]) {
                --m_start;
                --p_start;
            }
            size_t m_end = hit_pos + 8;
            size_t p_end = prev + 8;
#ifdef __AVX2__
            while (m_end + 32 <= len) {
                __m256i va = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + p_end));
                __m256i vb = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + m_end));
                uint32_t eq = static_cast<uint32_t>(_mm256_movemask_epi8(_mm256_cmpeq_epi8(va, vb)));
                if (eq != 0xFFFFFFFFu) {
                    size_t adv = static_cast<size_t>(__builtin_ctz(~eq));
                    m_end += adv;
                    p_end += adv;
                    goto match_done;
                }
                m_end += 32;
                p_end += 32;
            }
#endif
            while (m_end + 8 <= len) {
                uint64_t a, b;
                std::memcpy(&a, data + p_end, 8);
                std::memcpy(&b, data + m_end, 8);
                if (a != b) {
                    size_t adv = static_cast<size_t>(__builtin_ctzll(a ^ b) >> 3);
                    m_end += adv;
                    p_end += adv;
                    break;
                }
                m_end += 8;
                p_end += 8;
            }
            while (m_end < len && data[p_end] == data[m_end]) {
                ++m_end;
                ++p_end;
            }
#ifdef __AVX2__
            match_done:;
#endif
            size_t mlen = m_end - m_start;
            size_t req = (dist0 >= FAR_DIST) ? MIN_MATCH_FAR : MIN_MATCH_LOCAL;
            if (mlen >= req && mlen > best_mlen) {
                best_mlen = mlen;
                best_m_start = m_start;
                best_p_start = p_start;
                best_m_end = m_end;
            }
        }

        if (best_mlen > 0) {
            size_t lit_len = best_m_start - anchor;
            size_t dist = best_m_start - best_p_start;
            write_leb128(res.tokens, static_cast<uint64_t>(lit_len));
            write_leb128(res.tokens, static_cast<uint64_t>(dist));
            write_leb128(res.tokens, static_cast<uint64_t>(best_mlen));
            if (lit_len > 0) {
                lit_spans.push_back(LitSpan{anchor, lit_len});
                total_lit_bytes += lit_len;
            }
            anchor = best_m_end;
            return best_m_end;
        }
        return 0;
    };

    std::unique_ptr<uint64_t[]> tile_hits;
    std::unique_ptr<uint8_t[]> tile_counts;
    size_t num_tiles_alloc = 0;
    bool use_tile_hits = false;
    const size_t scan_limit = (len >= MIN_MATCH) ? (len - MIN_MATCH + 1) : 0;
    if (len >= (8ULL << 20)) {
        const bool want_gpu = prism::gpu::PrismGpu::instance().will_offload_lrm_tile_hits(len);
        bool want_omp = false;
#ifdef _OPENMP
        want_omp = !want_gpu && !omp_in_parallel() && len >= (16ULL << 20);
#endif
        if (want_gpu || want_omp) {
            const size_t num_tiles = (len + 255ULL) / 256ULL;
            num_tiles_alloc = num_tiles;
            tile_hits.reset(new uint64_t[num_tiles * 20ULL]);
            tile_counts.reset(new uint8_t[num_tiles]);
            if (want_gpu) {
                use_tile_hits = prism::gpu::PrismGpu::instance().lrm_tile_hits(
                    data, len, gear.data(), SAMPLE_MASK, HT_MASK, tile_hits.get(), tile_counts.get());
            }
#ifdef _OPENMP
            if (!use_tile_hits && !omp_in_parallel() && len >= (16ULL << 20)) {
                const uint64_t* gtbl = gear.data();
                const int64_t nt_i64 = static_cast<int64_t>(num_tiles);
                #pragma omp parallel for schedule(static)
                for (int64_t tid = 0; tid < nt_i64; ++tid) {
                    const size_t s = static_cast<size_t>(tid) << 8;
                    const size_t end = std::min(s + 256ULL, len);
                    if (s >= scan_limit) { tile_counts[static_cast<size_t>(tid)] = 0; continue; }
                    const size_t w0 = (s >= 64) ? (s - 64) : 0;
                    uint64_t hw = 0;
                    for (size_t p = w0; p < s; ++p) hw = (hw << 1) + gtbl[data[p]];
                    const size_t scan_end = std::min(end, scan_limit);
                    uint32_t cnt = 0;
                    const size_t base_out = static_cast<size_t>(tid) * 20ULL;
                    for (size_t p = s; p < scan_end; ++p) {
                        hw = (hw << 1) + gtbl[data[p]];
                        if (p < 32) continue;
                        if ((hw & SAMPLE_MASK) == 0) {
                            if (cnt >= 20u) { cnt = 255u; break; }
                            uint64_t w8;
                            std::memcpy(&w8, data + p, 8);
                            uint32_t fp = static_cast<uint32_t>((w8 * 0x9e3779b97f4a7c15ULL) >> 32);
                            uint32_t slot_idx = static_cast<uint32_t>((hw >> 5) & HT_MASK);
                            tile_hits[base_out + cnt] = (static_cast<uint64_t>(fp) << 32) |
                                                        (static_cast<uint64_t>(slot_idx) << 8) |
                                                        static_cast<uint64_t>(p - s);
                            ++cnt;
                        }
                    }
                    tile_counts[static_cast<size_t>(tid)] = static_cast<uint8_t>(cnt);
                }
                use_tile_hits = true;
            }
#endif
        }
    }

    if (use_tile_hits) {
        const size_t num_tiles = num_tiles_alloc;
        size_t skip_until = 32;
        for (size_t tid = 0; tid < num_tiles; ++tid) {
            const size_t s = tid << 8;
            if (s >= scan_limit) break;
            if (s + 256 <= skip_until) continue;
            const uint8_t cnt = tile_counts[tid];
            if (cnt == 255u) {
                const size_t scan_end = std::min(s + 256, scan_limit);
                size_t p = std::max(s, skip_until);
                uint64_t hw = 0;
                const size_t w0 = (p >= 64) ? (p - 64) : 0;
                for (size_t q = w0; q < p; ++q) hw = (hw << 1) + gear[data[q]];
                while (p < scan_end) {
                    hw = (hw << 1) + gear[data[p]];
                    if ((hw & SAMPLE_MASK) == 0) {
                        uint64_t w8;
                        std::memcpy(&w8, data + p, 8);
                        uint32_t fp = static_cast<uint32_t>((w8 * 0x9e3779b97f4a7c15ULL) >> 32);
                        size_t slot_idx = static_cast<size_t>((hw >> 5) & HT_MASK);
                        size_t jump_to = process_lrm_hit(p, slot_idx, fp);
                        if (jump_to > 0) {
                            skip_until = jump_to;
                            p = jump_to;
                            if (p >= scan_end) break;
                            hw = 0;
                            const size_t ws = (p >= 64) ? (p - 64) : 0;
                            for (size_t q = ws; q < p; ++q) hw = (hw << 1) + gear[data[q]];
                            continue;
                        }
                    }
                    ++p;
                }
            } else {
                const size_t base_out = tid * 20ULL;
                for (uint8_t k = 0; k < cnt; ++k) {
                    const uint64_t packed = tile_hits[base_out + k];
                    const size_t hit_pos = s + static_cast<size_t>(packed & 0xFFULL);
                    if (hit_pos < skip_until) continue;
                    const size_t slot_idx = static_cast<size_t>((packed >> 8) & 0x1FFFFFULL);
                    const uint32_t fp = static_cast<uint32_t>(packed >> 32);
                    const size_t jump_to = process_lrm_hit(hit_pos, slot_idx, fp);
                    if (jump_to > 0) {
                        skip_until = jump_to;
                    }
                }
            }
        }
    } else {
        // Warm up 32-byte rolling hash
        for (size_t i = 0; i < 32 && i < len; ++i) {
            h = (h << 1) + gear[data[i]];
        }
        pos = 32;

        while (pos + MIN_MATCH <= len) {
            h = (h << 1) + gear[data[pos]];
            if ((h & SAMPLE_MASK) == 0) {
                uint64_t w8;
                std::memcpy(&w8, data + pos, 8);
                uint32_t cur_fp = static_cast<uint32_t>((w8 * 0x9e3779b97f4a7c15ULL) >> 32);
                size_t slot_idx = static_cast<size_t>((h >> 5) & HT_MASK);
                size_t jump_to = process_lrm_hit(pos, slot_idx, cur_fp);
                if (jump_to > 0) {
                    pos = jump_to;
                    h = 0;
                    size_t warm_start = (pos >= 32) ? (pos - 32) : 0;
                    for (size_t wi = warm_start; wi < pos; ++wi) {
                        h = (h << 1) + gear[data[wi]];
                    }
                    continue;
                }
            }
            ++pos;
        }
    }

    if (anchor < len) {
        size_t tail_len = len - anchor;
        lit_spans.push_back(LitSpan{anchor, tail_len});
        total_lit_bytes += tail_len;
    }

    if (total_lit_bytes + res.tokens.size() >= (len * 96) / 100) {
        ByteVec().swap(res.tokens);
        res.applied = false;
        return res;
    }

    ht.reset();
    res.literals.resize(total_lit_bytes);
    size_t dst_off = 0;
    for (const auto& sp : lit_spans) {
        std::memcpy(res.literals.data() + dst_off, data + sp.off, sp.len);
        dst_off += sp.len;
    }
    res.applied = true;
    return res;
}

inline bool lrm_decode(const uint8_t* literals, size_t lit_len,
                       const uint8_t* tokens, size_t tok_len,
                       uint64_t orig_size, ByteVec& out) {
    out.resize(static_cast<size_t>(orig_size));
    size_t lit_pos = 0;
    size_t tok_pos = 0;
    size_t out_pos = 0;

    while (tok_pos < tok_len) {
        uint64_t l_len = 0, dist = 0, m_len = 0;
        if (!read_leb128(tokens, tok_len, tok_pos, l_len)) return false;
        if (!read_leb128(tokens, tok_len, tok_pos, dist)) return false;
        if (!read_leb128(tokens, tok_len, tok_pos, m_len)) return false;

        if (l_len > lit_len - lit_pos || l_len > orig_size - out_pos) return false;
        if (l_len > 0) {
            std::memcpy(out.data() + out_pos, literals + lit_pos, static_cast<size_t>(l_len));
            lit_pos += static_cast<size_t>(l_len);
            out_pos += static_cast<size_t>(l_len);
        }

        if (dist == 0 || dist > out_pos || m_len > orig_size - out_pos) return false;
        if (m_len > 0) {
            if (dist >= m_len) {
                std::memcpy(out.data() + out_pos, out.data() + out_pos - static_cast<size_t>(dist), static_cast<size_t>(m_len));
            } else {
                uint8_t* dst = out.data() + out_pos;
                size_t d = static_cast<size_t>(dist);
                size_t ml = static_cast<size_t>(m_len);
                std::memcpy(dst, dst - d, d);
                size_t copied = d;
                while (copied < ml) {
                    size_t step = std::min(copied, ml - copied);
                    std::memcpy(dst + copied, dst, step);
                    copied += step;
                }
            }
            out_pos += static_cast<size_t>(m_len);
        }
    }

    size_t rem = static_cast<size_t>(orig_size) - out_pos;
    if (rem > lit_len - lit_pos) return false;
    if (rem > 0) {
        std::memcpy(out.data() + out_pos, literals + lit_pos, rem);
        lit_pos += rem;
        out_pos += rem;
    }

    return out_pos == orig_size && lit_pos == lit_len;
}

// Stride implementation with Fast 64-Bit Record Primary-Key Delta
inline uint8_t best_record64_stride(const uint8_t* data, size_t len) {
    if (!data || len < 256) return 0;
    static constexpr uint8_t strides[8] = {16, 20, 24, 28, 32, 40, 48, 64};
    uint8_t best_s = 0;
    double max_min_gain = 0.4999; // threshold >= 0.50

    for (uint8_t S : strides) {
        if (len <= (size_t)S * 160) continue;
        size_t records = (len - S) / S;
        if (records < 128) continue;

        size_t win_starts[3] = {
            S + records / 4 * S,
            S + records / 2 * S,
            S + (records * 3) / 4 * S
        };
        for (int w = 0; w < 3; ++w) {
            if (win_starts[w] + 128 * S > len) {
                win_starts[w] = len > 128 * S ? len - 128 * S : S;
            }
        }

        double gains[3];
        bool valid = true;
        for (int w = 0; w < 3; ++w) {
            size_t start_r = win_starts[w] / S;
            if (start_r + 128 > records) start_r = records > 128 ? records - 128 : 0;

            size_t raw_top0_count = 0;
            size_t dif_top0_count = 0;
            size_t total = 0;

            for (size_t r = 1; r < 128 && (start_r + r) < records; ++r) {
                size_t off = S + (start_r + r) * S;
                if (off + 8 > len) break;
                uint64_t val = read_le64(data + off);
                uint64_t prev_val = read_le64(data + off - S);
                uint64_t diff = val - prev_val;

                if ((val >> 48) == 0 || (val >> 48) == 0xFFFF) {
                    raw_top0_count++;
                }
                if (val != prev_val && ((diff >> 48) == 0 || (diff >> 48) == 0xFFFF)) {
                    dif_top0_count++;
                }
                total++;
            }

            if (total == 0) { valid = false; break; }
            double raw_frac = static_cast<double>(raw_top0_count) / total;
            double dif_frac = static_cast<double>(dif_top0_count) / total;
            gains[w] = dif_frac - raw_frac;
        }

        if (!valid) continue;
        double min_gain = std::min({gains[0], gains[1], gains[2]});
        if (min_gain >= 0.50 && min_gain > max_min_gain) {
            max_min_gain = min_gain;
            best_s = S;
        }
    }
    return best_s;
}

inline bool has_beneficial_stride(const uint8_t* data, size_t len) {
    return best_record64_stride(data, len) > 0;
}

inline StrideResult stride_encode(const uint8_t* data, size_t len) {
    StrideResult res;
    res.orig_size = len;
    if (!data || len < 4096) {
        res.applied = false;
        return res;
    }

    uint8_t best_s = best_record64_stride(data, len);
    if (best_s == 0) {
        res.applied = false;
        return res;
    }

    size_t S = best_s;
    size_t records = (len - S) / S;
    if (records < 2) {
        res.applied = false;
        return res;
    }

    uint8_t qword_mask = 1u;
    uint16_t dword_mask = 0u;
    uint64_t byte_mask = 0ULL;

    size_t win_starts[3] = {
        S + records / 4 * S,
        S + records / 2 * S,
        S + (records * 3) / 4 * S
    };
    for (int w = 0; w < 3; ++w) {
        if (win_starts[w] + 128 * S > len) {
            win_starts[w] = len > 128 * S ? len - 128 * S : S;
        }
    }

    // 1. Check additional 8-byte aligned lanes for 64-bit delta
    size_t n_qwords = S / 8;
    for (size_t q = 1; q < n_qwords && q < 8; ++q) {
        size_t off_in_rec = q * 8;
        size_t raw_top = 0, dif_top = 0, total = 0;
        for (int w = 0; w < 3; ++w) {
            size_t start_r = win_starts[w] / S;
            if (start_r + 128 > records) start_r = records > 128 ? records - 128 : 0;
            for (size_t r = 1; r < 128 && (start_r + r) < records; ++r) {
                size_t off = S + (start_r + r) * S + off_in_rec;
                if (off + 8 > len) break;
                uint64_t val = read_le64(data + off);
                uint64_t prev_val = read_le64(data + off - S);
                uint64_t diff = val - prev_val;
                if ((val >> 48) == 0 || (val >> 48) == 0xFFFF) raw_top++;
                if ((diff >> 48) == 0 || (diff >> 48) == 0xFFFF) dif_top++;
                total++;
            }
        }
        if (total > 0 && dif_top > raw_top &&
            static_cast<double>(dif_top - raw_top) / static_cast<double>(total) >= 0.40) {
            qword_mask |= static_cast<uint8_t>(1u << q);
        }
    }

    // 2. Check 4-byte aligned lanes not covered by qword_mask for 32-bit delta
    size_t n_dwords = S / 4;
    for (size_t d = 2; d < n_dwords && d < 16; ++d) {
        if ((qword_mask >> (d / 2)) & 1u) continue;
        size_t off_in_rec = d * 4;
        size_t raw_top = 0, dif_top = 0, total = 0;
        for (int w = 0; w < 3; ++w) {
            size_t start_r = win_starts[w] / S;
            if (start_r + 128 > records) start_r = records > 128 ? records - 128 : 0;
            for (size_t r = 1; r < 128 && (start_r + r) < records; ++r) {
                size_t off = S + (start_r + r) * S + off_in_rec;
                if (off + 4 > len) break;
                uint32_t val = read_le32(data + off);
                uint32_t prev_val = read_le32(data + off - S);
                uint32_t diff = val - prev_val;
                if ((val >> 16) == 0 || (val >> 16) == 0xFFFF) raw_top++;
                if ((diff >> 16) == 0 || (diff >> 16) == 0xFFFF) dif_top++;
                total++;
            }
        }
        if (total > 0 && dif_top > raw_top &&
            static_cast<double>(dif_top - raw_top) / static_cast<double>(total) >= 0.30) {
            dword_mask |= static_cast<uint16_t>(1u << d);
        }
    }

    // 3. Check remaining bytes for 8-bit byte delta
    if (S > 8 && S <= 64) {
        size_t raw_small[64] = {0};
        size_t dif_small[64] = {0};
        size_t total = 0;
        for (int w = 0; w < 3; ++w) {
            size_t start_r = win_starts[w] / S;
            if (start_r + 128 > records) start_r = records > 128 ? records - 128 : 0;
            for (size_t r = 1; r < 128 && (start_r + r) < records; ++r) {
                size_t off = S + (start_r + r) * S;
                if (off + S > len) break;
                const uint8_t* cur = data + off;
                const uint8_t* prev = data + off - S;
                for (size_t b = 8; b < S; ++b) {
                    if (((qword_mask >> (b / 8)) & 1u) || ((dword_mask >> (b / 4)) & 1u)) continue;
                    uint8_t v = cur[b];
                    uint8_t d = static_cast<uint8_t>(v - prev[b]);
                    if (v <= 15 || v >= 241) raw_small[b]++;
                    if (d <= 15 || d >= 241) dif_small[b]++;
                }
                total++;
            }
        }
        if (total > 0) {
            for (size_t b = 8; b < S; ++b) {
                if (dif_small[b] > raw_small[b] &&
                    static_cast<double>(dif_small[b] - raw_small[b]) / static_cast<double>(total) >= 0.15) {
                    byte_mask |= (1ULL << b);
                }
            }
        }
    }

    res.applied = true;
    res.stride = static_cast<uint8_t>(S | 0x80u);
    res.delta_mask = static_cast<uint64_t>(qword_mask) |
                     (static_cast<uint64_t>(dword_mask) << 8) |
                     (1ULL << 24);
    res.data.resize(len + 8);
    write_le64(res.data.data(), byte_mask);

    uint8_t* out_base = res.data.data() + 8;
    size_t head_copy = std::min<size_t>(2 * S, len);
    std::memcpy(out_base, data, head_copy);

    constexpr size_t BLOCK_RECS = 4096;
    if (!prism::gpu::PrismGpu::instance().stride_enc(data, len, out_base, records, static_cast<uint32_t>(S), qword_mask, dword_mask, byte_mask)) {
        std::vector<uint8_t> block_tmp(BLOCK_RECS * S);
        size_t r_start = 1;
        while (r_start < records) {
            size_t r_count = std::min(BLOCK_RECS, records - r_start);
            for (size_t r = 0; r < r_count; ++r) {
                size_t rec_off = S + (r_start + r) * S;
                const uint8_t* src = data + rec_off;
                const uint8_t* prev_src = data + rec_off - S;
                uint8_t* dst = block_tmp.data() + r * S;
                std::memcpy(dst, src, S);
                for (size_t q = 0; q < n_qwords && q < 8; ++q) {
                    if ((qword_mask >> q) & 1u) {
                        write_le64(dst + q * 8, read_le64(src + q * 8) - read_le64(prev_src + q * 8));
                    }
                }
                for (size_t d = 2; d < n_dwords && d < 16; ++d) {
                    if ((dword_mask >> d) & 1u) {
                        uint32_t diff32 = read_le32(src + d * 4) - read_le32(prev_src + d * 4);
                        std::memcpy(dst + d * 4, &diff32, 4);
                    }
                }
                if (byte_mask) {
                    uint64_t m = byte_mask;
                    while (m) {
                        int b = __builtin_ctzll(m);
                        m &= m - 1;
                        dst[b] = static_cast<uint8_t>(src[b] - prev_src[b]);
                    }
                }
            }
            uint8_t* block_out = out_base + S + r_start * S;
            for (size_t col = 0; col < S; ++col) {
                uint8_t* col_dst = block_out + col * r_count;
                const uint8_t* col_src = block_tmp.data() + col;
                for (size_t r = 0; r < r_count; ++r) {
                    col_dst[r] = col_src[r * S];
                }
            }
            r_start += r_count;
        }
    }

    size_t encoded_end = S + records * S;
    if (encoded_end < len) {
        std::memcpy(out_base + encoded_end, data + encoded_end, len - encoded_end);
    }

    return res;
}

inline bool stride_decode(const uint8_t* in, size_t in_len, uint64_t orig_size,
                   uint8_t stride, uint64_t delta_mask, ByteVec& out) {
    if (!in) return false;
    if (stride & 0x80u) {
        size_t S = static_cast<size_t>(stride & 0x7Fu);
        if (S < 16 || in_len != orig_size + 8) return false;
        uint64_t byte_mask = read_le64(in);
        const uint8_t* p_in = in + 8;
        out.resize(orig_size);

        size_t records = (orig_size - S) / S;
        size_t head_copy = std::min<size_t>(2 * S, static_cast<size_t>(orig_size));
        std::memcpy(out.data(), p_in, head_copy);
        if (records < 2) {
            if (orig_size > head_copy) {
                std::memcpy(out.data() + head_copy, p_in + head_copy, orig_size - head_copy);
            }
            return true;
        }

        uint8_t qword_mask = static_cast<uint8_t>(delta_mask & 0xFFu);
        uint16_t dword_mask = static_cast<uint16_t>((delta_mask >> 8) & 0xFFFFu);
        size_t n_qwords = S / 8;
        size_t n_dwords = S / 4;

        constexpr size_t BLOCK_RECS = 4096;
        if (!prism::gpu::PrismGpu::instance().stride_dec(p_in, static_cast<size_t>(orig_size), out.data(), records, static_cast<uint32_t>(S))) {
            size_t num_blocks = (records - 1 + BLOCK_RECS - 1) / BLOCK_RECS;
            #pragma omp parallel for schedule(static) if(num_blocks >= 4)
            for (int bi = 0; bi < static_cast<int>(num_blocks); ++bi) {
                size_t r_start = 1 + static_cast<size_t>(bi) * BLOCK_RECS;
                size_t r_count = std::min(BLOCK_RECS, records - r_start);
                const uint8_t* block_in = p_in + S + r_start * S;
                uint8_t* block_out = out.data() + S + r_start * S;
                constexpr size_t TILE_R = 32;
                uint8_t tile[TILE_R][128];
                for (size_t rt = 0; rt < r_count; rt += TILE_R) {
                    size_t tr = std::min(TILE_R, r_count - rt);
                    for (size_t col = 0; col < S; ++col) {
                        const uint8_t* col_src = block_in + col * r_count + rt;
                        for (size_t r = 0; r < tr; ++r) {
                            tile[r][col] = col_src[r];
                        }
                    }
                    for (size_t r = 0; r < tr; ++r) {
                        std::memcpy(block_out + (rt + r) * S, tile[r], S);
                    }
                }
            }
        }

        for (size_t q = 0; q < n_qwords && q < 8; ++q) {
            if ((qword_mask >> q) & 1u) {
                const size_t off = q * 8;
                uint64_t acc = read_le64(out.data() + S + off);
                for (size_t r = 1; r < records; ++r) {
                    uint8_t* cur = out.data() + (S + r * S) + off;
                    acc += read_le64(cur);
                    write_le64(cur, acc);
                }
            }
        }
        for (size_t d = 2; d < n_dwords && d < 16; ++d) {
            if ((dword_mask >> d) & 1u) {
                const size_t off = d * 4;
                uint32_t acc = read_le32(out.data() + S + off);
                for (size_t r = 1; r < records; ++r) {
                    uint8_t* cur = out.data() + (S + r * S) + off;
                    acc += read_le32(cur);
                    std::memcpy(cur, &acc, 4);
                }
            }
        }
        if (byte_mask) {
            uint64_t m = byte_mask;
            while (m) {
                int b = __builtin_ctzll(m);
                m &= m - 1;
                uint8_t acc = out[S + static_cast<size_t>(b)];
                for (size_t r = 1; r < records; ++r) {
                    uint8_t& cur = out[(S + r * S) + static_cast<size_t>(b)];
                    acc = static_cast<uint8_t>(acc + cur);
                    cur = acc;
                }
            }
        }

        size_t encoded_end = S + records * S;
        if (encoded_end < orig_size) {
            std::memcpy(out.data() + encoded_end, p_in + encoded_end, orig_size - encoded_end);
        }
        return true;
    }

    if (stride < 16 || in_len != orig_size) return false;
    out.resize(orig_size);

    size_t S = stride;
    size_t records = (orig_size - S) / S;

    size_t head_copy = std::min<size_t>(2 * S, static_cast<size_t>(orig_size));
    std::memcpy(out.data(), in, head_copy);

    if (records < 2) {
        if (orig_size > head_copy) {
            std::memcpy(out.data() + head_copy, in + head_copy, orig_size - head_copy);
        }
        return true;
    }

    const uint64_t valid_bits = (S < 64) ? ((1ULL << S) - 1ULL) : ~0ULL;
    const uint64_t extra = (delta_mask & valid_bits) & ~0xFFULL;
    uint64_t prev = read_le64(in + S);

#ifdef __AVX2__
    if (S == 32) {
        alignas(32) uint8_t mask_bytes[32];
        for (size_t b = 0; b < 32; ++b) {
            mask_bytes[b] = (b >= 8 && ((extra >> b) & 1ULL)) ? 0xFF : 0x00;
        }
        const __m256i vmask = _mm256_load_si256(reinterpret_cast<const __m256i*>(mask_bytes));
        __m256i v_prev = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(out.data() + 32));
        uint64_t prev_q = prev;

        for (size_t r = 1; r < records; ++r) {
            size_t rec_off = 32 + r * 32;
            if (rec_off + 32 > orig_size) break;
            const uint8_t* in_rec = in + rec_off;
            uint8_t* out_rec = out.data() + rec_off;

            __m256i v_in = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(in_rec));
            __m256i v_out = _mm256_add_epi8(v_in, _mm256_and_si256(v_prev, vmask));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out_rec), v_out);
            prev_q += read_le64(in_rec);
            write_le64(out_rec, prev_q);
            v_prev = v_out;
        }
    } else if (S == 64) {
        alignas(32) uint8_t mask_bytes[64];
        for (size_t b = 0; b < 64; ++b) {
            mask_bytes[b] = (b >= 8 && ((extra >> b) & 1ULL)) ? 0xFF : 0x00;
        }
        const __m256i vmask0 = _mm256_load_si256(reinterpret_cast<const __m256i*>(mask_bytes));
        const __m256i vmask1 = _mm256_load_si256(reinterpret_cast<const __m256i*>(mask_bytes + 32));
        __m256i v_prev0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(out.data() + 64));
        __m256i v_prev1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(out.data() + 64 + 32));
        uint64_t prev_q = prev;

        for (size_t r = 1; r < records; ++r) {
            size_t rec_off = 64 + r * 64;
            if (rec_off + 64 > orig_size) break;
            const uint8_t* in_rec = in + rec_off;
            uint8_t* out_rec = out.data() + rec_off;

            __m256i v_in0 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(in_rec));
            __m256i v_out0 = _mm256_add_epi8(v_in0, _mm256_and_si256(v_prev0, vmask0));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out_rec), v_out0);

            __m256i v_in1 = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(in_rec + 32));
            __m256i v_out1 = _mm256_add_epi8(v_in1, _mm256_and_si256(v_prev1, vmask1));
            _mm256_storeu_si256(reinterpret_cast<__m256i*>(out_rec + 32), v_out1);

            prev_q += read_le64(in_rec);
            write_le64(out_rec, prev_q);
            v_prev0 = v_out0;
            v_prev1 = v_out1;
        }
    } else
#endif
    for (size_t r = 1; r < records; ++r) {
        size_t rec_off = S + r * S;
        if (rec_off + S > orig_size) break;
        const uint8_t* in_rec = in + rec_off;
        uint8_t* out_rec = out.data() + rec_off;

        uint64_t diff = read_le64(in_rec);
        uint64_t cur = prev + diff;
        write_le64(out_rec, cur);
        prev = cur;

        if (S > 8) {
            std::memcpy(out_rec + 8, in_rec + 8, S - 8);
            if (extra) {
                const uint8_t* prev_out_rec = out.data() + rec_off - S;
                uint64_t m = extra;
                while (m) {
                    int b = __builtin_ctzll(m);
                    m &= m - 1;
                    out_rec[b] = static_cast<uint8_t>(in_rec[b] + prev_out_rec[b]);
                }
            }
        }
    }

    size_t encoded_end = S + records * S;
    if (encoded_end < orig_size) {
        std::memcpy(out.data() + encoded_end, in + encoded_end, orig_size - encoded_end);
    }

    return true;
}

inline size_t choose_preflate_metablock_size(size_t deflate_len) {
    // Streams >= 256 KiB split into 256 KiB metaBlocks (MBThreshold = 384 KiB)
    // so preflate's globalTaskPool parallelizes encode and decode across cores (5x-8x on large PNGs).
    return (deflate_len >= (256u << 10)) ? (1u << 18) : static_cast<size_t>(0x7FFFFFFFu);
}

// Zip precomp implementation with OpenMP parallelization & level 6 focus
struct ZipPatch {
    uint64_t orig_comp_off;
    uint32_t orig_comp_len;
    uint32_t uncomp_len;
    uint8_t level;
};

inline ZipPrecompResult zip_precomp_encode(const uint8_t* data, size_t len, bool all_levels = false) {
    ZipPrecompResult res;
    res.orig_size = len;
    if (!data || len < 64) {
        res.applied = false;
        return res;
    }

    struct Candidate {
        size_t data_off;
        uint32_t csize;
        uint32_t usize;
        uint32_t crc;
        ByteVec pre_inflated;
        bool is_zlib = false;
        std::vector<uint32_t> idat_chunk_lens;
    };

    std::vector<Candidate> candidates;
    constexpr size_t MAX_TOTAL_INFLATED_NORM = 256ULL * 1024 * 1024;
    const size_t MAX_TOTAL_INFLATED = all_levels ? (768ULL * 1024 * 1024) : MAX_TOTAL_INFLATED_NORM;
    const size_t MAX_ENTRY_USIZE = all_levels ? (64ULL * 1024 * 1024) : (16ULL * 1024 * 1024);
    size_t total_inflated_bytes = 0;

    // Parse ZIP Central Directory (PK\x05\x06 -> PK\x01\x02) to recover deflate entries
    // whose local file headers use streaming data descriptors (GP flag bit 3: csize=0).
    std::unordered_map<size_t, size_t> cd_lfh_end;
    if (len >= 22 && data[0] == 'P' && data[1] == 'K' && data[2] == 3 && data[3] == 4) {
        size_t min_eocd = (len > 65557ULL) ? (len - 65557ULL) : 0;
        size_t eocd_off = len;
        for (size_t i = len - 22 + 1; i-- > min_eocd; ) {
            if (data[i] == 'P' && data[i + 1] == 'K' && data[i + 2] == 5 && data[i + 3] == 6) {
                uint16_t cmt_len = read_le16(data + i + 20);
                if (i + 22 + cmt_len == len) {
                    eocd_off = i;
                    break;
                }
            }
        }
        if (eocd_off < len) {
            uint16_t disk_no = read_le16(data + eocd_off + 4);
            uint16_t cd_disk = read_le16(data + eocd_off + 6);
            uint16_t cd_entries = read_le16(data + eocd_off + 10);
            uint32_t cd_size = read_le32(data + eocd_off + 12);
            uint32_t cd_off = read_le32(data + eocd_off + 16);
            if (disk_no == 0 && cd_disk == 0 && cd_entries != 0xFFFFu &&
                cd_size != 0xFFFFFFFFu && cd_off != 0xFFFFFFFFu &&
                static_cast<uint64_t>(cd_off) + static_cast<uint64_t>(cd_size) <= eocd_off) {
                size_t cp = cd_off;
                size_t cd_end = static_cast<size_t>(cd_off) + static_cast<size_t>(cd_size);
                for (uint16_t ei = 0; ei < cd_entries && cp + 46 <= cd_end; ++ei) {
                    if (data[cp] != 'P' || data[cp + 1] != 'K' || data[cp + 2] != 1 || data[cp + 3] != 2) break;
                    uint16_t gflags = read_le16(data + cp + 8);
                    uint16_t method = read_le16(data + cp + 10);
                    uint32_t crc = read_le32(data + cp + 16);
                    uint32_t csize = read_le32(data + cp + 20);
                    uint32_t usize = read_le32(data + cp + 24);
                    uint16_t fnlen = read_le16(data + cp + 28);
                    uint16_t exlen = read_le16(data + cp + 30);
                    uint16_t cmtlen = read_le16(data + cp + 32);
                    uint32_t lfh_off = read_le32(data + cp + 42);
                    cp += 46ULL + fnlen + exlen + cmtlen;
                    if (method == 8 && (gflags & 1u) == 0 && (gflags & 8u) != 0 &&
                        csize >= 16 && usize > csize && usize <= MAX_ENTRY_USIZE &&
                        csize != 0xFFFFFFFFu && usize != 0xFFFFFFFFu && lfh_off != 0xFFFFFFFFu &&
                        static_cast<uint64_t>(lfh_off) + 30ULL <= len &&
                        data[lfh_off] == 'P' && data[lfh_off + 1] == 'K' &&
                        data[lfh_off + 2] == 3 && data[lfh_off + 3] == 4) {
                        uint16_t lfn = read_le16(data + lfh_off + 26);
                        uint16_t lex = read_le16(data + lfh_off + 28);
                        size_t data_off = static_cast<size_t>(lfh_off) + 30ULL + lfn + lex;
                        if (data_off + csize <= cd_off) {
                            if (total_inflated_bytes + usize > MAX_TOTAL_INFLATED) break;
                            total_inflated_bytes += usize;
                            candidates.push_back(Candidate{data_off, csize, usize, crc, {}, false, {}});
                            cd_lfh_end[static_cast<size_t>(lfh_off)] = data_off + csize;
                        }
                    }
                }
            }
        }
    }

    size_t pos = 0;
#ifdef __AVX2__
    const __m256i vP = _mm256_set1_epi8('P');
    const __m256i vGz = _mm256_set1_epi8(0x1F);
#endif
    while (pos + 18 <= len) {
#ifdef __AVX2__
        while (pos + 32 <= len) {
            __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(data + pos));
            __m256i m = _mm256_or_si256(_mm256_cmpeq_epi8(v, vP), _mm256_cmpeq_epi8(v, vGz));
            uint32_t mask = static_cast<uint32_t>(_mm256_movemask_epi8(m));
            if (mask != 0) {
                pos += static_cast<size_t>(__builtin_ctz(mask));
                break;
            }
            pos += 32;
        }
        if (pos + 18 > len) break;
#endif
        if (pos + 30 <= len && data[pos] == 'P' && data[pos + 1] == 'K' && data[pos + 2] == 3 && data[pos + 3] == 4) {
            if (!cd_lfh_end.empty()) {
                auto it = cd_lfh_end.find(pos);
                if (it != cd_lfh_end.end()) {
                    pos = it->second;
                    continue;
                }
            }
            uint16_t flags = read_le16(data + pos + 6);
            uint16_t method = read_le16(data + pos + 8);
            uint32_t crc = read_le32(data + pos + 14);
            uint32_t csize = read_le32(data + pos + 18);
            uint32_t usize = read_le32(data + pos + 22);
            uint16_t fnlen = read_le16(data + pos + 26);
            uint16_t exlen = read_le16(data + pos + 28);

            size_t data_off = pos + 30 + fnlen + exlen;

            if (method == 8 && (flags & 8) == 0 && csize >= 16 && usize > csize &&
                usize <= (all_levels ? (64ULL * 1024 * 1024) : (16ULL * 1024 * 1024)) && data_off + csize <= len) {
                if (total_inflated_bytes + usize > MAX_TOTAL_INFLATED) break;
                total_inflated_bytes += usize;
                candidates.push_back(Candidate{data_off, csize, usize, crc, {}, false, {}});
                pos = data_off + csize; // non-overlapping jump
                continue;
            }
        } else if (pos + 12 <= len && data[pos] == 'I' && data[pos + 1] == 'D' && data[pos + 2] == 'A' && data[pos + 3] == 'T' && pos >= 4) {
            uint32_t clen = (static_cast<uint32_t>(data[pos - 4]) << 24) |
                            (static_cast<uint32_t>(data[pos - 3]) << 16) |
                            (static_cast<uint32_t>(data[pos - 2]) << 8) |
                            static_cast<uint32_t>(data[pos - 1]);
            size_t zoff = pos + 4;
            if (clen >= 64 && clen <= 16 * 1024 * 1024 && zoff + clen + 4 <= len) {
                uint8_t cmf = data[zoff], flg = data[zoff + 1];
                if ((cmf & 0x0F) == 8 && (((static_cast<uint16_t>(cmf) << 8) | flg) % 31 == 0)) {
                    std::vector<uint32_t> chunk_lens;
                    chunk_lens.push_back(clen);
                    size_t scan_end = zoff + clen;
                    size_t total_z = clen;
                    while (scan_end + 12 <= len &&
                           data[scan_end + 8] == 'I' && data[scan_end + 9] == 'D' &&
                           data[scan_end + 10] == 'A' && data[scan_end + 11] == 'T') {
                        uint32_t next_clen = (static_cast<uint32_t>(data[scan_end + 4]) << 24) |
                                             (static_cast<uint32_t>(data[scan_end + 5]) << 16) |
                                             (static_cast<uint32_t>(data[scan_end + 6]) << 8) |
                                             static_cast<uint32_t>(data[scan_end + 7]);
                        size_t next_zoff = scan_end + 12;
                        if (next_clen == 0 || total_z + next_clen > 16ULL * 1024 * 1024 || next_zoff + next_clen + 4 > len) break;
                        chunk_lens.push_back(next_clen);
                        total_z += next_clen;
                        scan_end = next_zoff + next_clen;
                    }

                    ByteVec zconcat;
                    const uint8_t* zin_ptr = data + zoff;
                    size_t zin_len = clen;
                    if (chunk_lens.size() >= 2) {
                        zconcat.reserve(total_z);
                        size_t cur_z = zoff;
                        for (size_t ci = 0; ci < chunk_lens.size(); ++ci) {
                            zconcat.insert(zconcat.end(), data + cur_z, data + cur_z + chunk_lens[ci]);
                            cur_z += chunk_lens[ci] + 12;
                        }
                        zin_ptr = zconcat.data();
                        zin_len = zconcat.size();
                    }

                    z_stream zs;
                    std::memset(&zs, 0, sizeof(zs));
                    if (inflateInit2(&zs, 15) == Z_OK) {
                        ByteVec tmp;
                        zs.next_in = const_cast<Bytef*>(zin_ptr);
                        zs.avail_in = static_cast<uInt>(zin_len);
                        int ret = Z_OK;
                        while (ret == Z_OK && tmp.size() < 16ULL * 1024 * 1024) {
                            size_t old_sz = tmp.size();
                            tmp.resize(old_sz + 65536);
                            zs.next_out = tmp.data() + old_sz;
                            zs.avail_out = 65536;
                            ret = inflate(&zs, Z_NO_FLUSH);
                            tmp.resize(old_sz + (65536 - zs.avail_out));
                        }
                        if (ret == Z_STREAM_END && zs.total_in == zin_len && tmp.size() > zin_len) {
                            uint32_t usz = static_cast<uint32_t>(tmp.size());
                            inflateEnd(&zs);
                            if (total_inflated_bytes + usz > MAX_TOTAL_INFLATED) break;
                            total_inflated_bytes += usz;
                            uint32_t span_len = static_cast<uint32_t>(scan_end - zoff);
                            std::vector<uint32_t> multi_lens = (chunk_lens.size() >= 2) ? std::move(chunk_lens) : std::vector<uint32_t>{};
                            candidates.push_back(Candidate{zoff, span_len, usz, 0, std::move(tmp), true, std::move(multi_lens)});
                            pos = scan_end + 4;
                            continue;
                        }
                        inflateEnd(&zs);
                    }
                }
            }
        } else if (data[pos] == 0x1F && data[pos + 1] == 0x8B && data[pos + 2] == 0x08) {
            uint8_t flg = data[pos + 3];
            uint8_t xfl = data[pos + 8];
            uint8_t os = data[pos + 9];
            if ((flg & 0xE0) == 0 && (xfl == 0 || xfl == 2 || xfl == 4) && (os <= 19 || os == 255)) {
                size_t hpos = pos + 10;
                bool hdr_ok = true;
                if (flg & 4) { // FEXTRA
                    if (hpos + 2 > len) hdr_ok = false;
                    else { uint16_t xlen = read_le16(data + hpos); hpos += 2 + xlen; }
                }
                if (hdr_ok && (flg & 8)) { // FNAME
                    while (hpos < len && data[hpos] != 0) ++hpos;
                    if (hpos >= len) hdr_ok = false; else ++hpos;
                }
                if (hdr_ok && (flg & 16)) { // FCOMMENT
                    while (hpos < len && data[hpos] != 0) ++hpos;
                    if (hpos >= len) hdr_ok = false; else ++hpos;
                }
                if (hdr_ok && (flg & 2)) { // FHCRC
                    hpos += 2;
                }
                if (hdr_ok && hpos + 10 <= len) {
                    z_stream zs;
                    std::memset(&zs, 0, sizeof(zs));
                    if (inflateInit2(&zs, -15) == Z_OK) {
                        uint8_t probe[4096];
                        zs.next_in = const_cast<Bytef*>(data + hpos);
                        zs.avail_in = static_cast<uInt>(std::min<size_t>(len - hpos, 0x7FFFFFFFu));
                        zs.next_out = probe;
                        zs.avail_out = sizeof(probe);
                        int ret = inflate(&zs, Z_NO_FLUSH);
                        if (ret == Z_OK || ret == Z_STREAM_END) {
                            ByteVec tmp;
                            size_t first_out = sizeof(probe) - zs.avail_out;
                            if (first_out > 0) tmp.insert(tmp.end(), probe, probe + first_out);
                            while (ret == Z_OK && tmp.size() < 128ULL * 1024 * 1024) {
                                size_t old_sz = tmp.size();
                                tmp.resize(old_sz + 65536);
                                zs.next_out = tmp.data() + old_sz;
                                zs.avail_out = 65536;
                                ret = inflate(&zs, Z_NO_FLUSH);
                                tmp.resize(old_sz + (65536 - zs.avail_out));
                            }
                            if (ret == Z_STREAM_END && zs.total_in >= 64 && hpos + zs.total_in + 8 <= len) {
                                uint32_t gz_crc = read_le32(data + hpos + zs.total_in);
                                uint32_t gz_isz = read_le32(data + hpos + zs.total_in + 4);
                                if (gz_isz == static_cast<uint32_t>(tmp.size()) &&
                                    crc32(0L, tmp.data(), static_cast<uInt>(tmp.size())) == gz_crc) {
                                    uint32_t csz = static_cast<uint32_t>(zs.total_in);
                                    uint32_t usz = static_cast<uint32_t>(tmp.size());
                                    inflateEnd(&zs);
                                    if (total_inflated_bytes + usz > MAX_TOTAL_INFLATED) break;
                                    total_inflated_bytes += usz;
                                    candidates.push_back(Candidate{hpos, csz, usz, gz_crc, std::move(tmp), false, {}});
                                    pos = hpos + csz + 8;
                                    continue;
                                }
                            }
                        }
                        inflateEnd(&zs);
                    }
                }
            }
        }
        pos++;
    }

    if (candidates.empty()) {
        res.applied = false;
        return res;
    }

    struct VerifiedPatch {
        size_t data_off;
        uint32_t csize;
        uint32_t usize;
        uint8_t level;
        ByteVec raw_buf;
        bool valid;
        std::vector<uint32_t> idat_chunk_lens;
        std::vector<uint8_t> preflate_meta;
    };

    std::vector<VerifiedPatch> verified(candidates.size());

    #pragma omp parallel for schedule(dynamic)
    for (int i = 0; i < static_cast<int>(candidates.size()); ++i) {
        auto& cand = candidates[i];
        verified[i].data_off = cand.data_off;
        verified[i].csize = cand.csize;
        verified[i].usize = cand.usize;
        verified[i].level = 6;
        verified[i].valid = false;
        verified[i].idat_chunk_lens = cand.idat_chunk_lens;

        ByteVec raw_buf;
        bool inflated_ok = false;
        if (!cand.pre_inflated.empty()) {
            raw_buf = std::move(cand.pre_inflated);
            inflated_ok = (raw_buf.size() == cand.usize);
        } else {
            raw_buf.resize(cand.usize);
            z_stream zs;
            std::memset(&zs, 0, sizeof(zs));
            if (inflateInit2(&zs, -15) == Z_OK) {
                zs.next_in = const_cast<Bytef*>(data + cand.data_off);
                zs.avail_in = static_cast<uInt>(cand.csize);
                zs.next_out = raw_buf.data();
                zs.avail_out = static_cast<uInt>(cand.usize);

                int ret = inflate(&zs, Z_FINISH);
                inflateEnd(&zs);
                inflated_ok = (ret == Z_STREAM_END && zs.total_out == cand.usize && zs.total_in == cand.csize &&
                               crc32(0L, raw_buf.data(), static_cast<uInt>(cand.usize)) == cand.crc);
            }
        }

        if (inflated_ok) {
            static constexpr int kLevelsDefault[9] = {6, 9, 8, 5, 1, 7, 4, 3, 2};
            static constexpr int kLevelsF0[9] = {1, 5, 6, 9, 8, 7, 4, 3, 2};
            static constexpr int kLevelsF1[9] = {5, 4, 3, 2, 6, 1, 9, 8, 7};
            static constexpr int kLevelsF3[9] = {9, 8, 7, 6, 5, 1, 4, 3, 2};
            const int* lvl_order = kLevelsDefault;
            if (cand.is_zlib && cand.csize >= 2) {
                uint8_t flevel = (data[cand.data_off + 1] >> 6) & 0x03u;
                if (flevel == 0) lvl_order = kLevelsF0;
                else if (flevel == 1) lvl_order = kLevelsF1;
                else if (flevel == 3) lvl_order = kLevelsF3;
            }
            static constexpr int kStrats[3] = {Z_DEFAULT_STRATEGY, Z_FILTERED, Z_RLE};
            int n_levels = (cand.usize > 4ULL * 1024 * 1024) ? 2 : (all_levels ? 6 : 5);
            int n_strats = cand.is_zlib ? 3 : 1;
            int wbits = cand.is_zlib ? 15 : -15;
            ByteVec expected_idat;
            bool idat_crc_ok = true;
            if (!cand.idat_chunk_lens.empty()) {
                size_t sum_cl = 0;
                for (uint32_t cl : cand.idat_chunk_lens) sum_cl += cl;
                if (sum_cl + 12 * (cand.idat_chunk_lens.size() - 1) != cand.csize) {
                    idat_crc_ok = false;
                } else {
                    expected_idat.reserve(sum_cl);
                    size_t d_off = cand.data_off;
                    for (size_t ci = 0; ci < cand.idat_chunk_lens.size(); ++ci) {
                        uint32_t cl = cand.idat_chunk_lens[ci];
                        expected_idat.insert(expected_idat.end(), data + d_off, data + d_off + cl);
                        d_off += cl;
                        if (ci + 1 < cand.idat_chunk_lens.size()) {
                            uint32_t expected_crc = static_cast<uint32_t>(
                                crc32(crc32(0L, reinterpret_cast<const Bytef*>("IDAT"), 4),
                                      data + d_off - cl, cl));
                            uint32_t got_crc = (static_cast<uint32_t>(data[d_off]) << 24) |
                                               (static_cast<uint32_t>(data[d_off + 1]) << 16) |
                                               (static_cast<uint32_t>(data[d_off + 2]) << 8) |
                                               static_cast<uint32_t>(data[d_off + 3]);
                            if (got_crc != expected_crc) {
                                idat_crc_ok = false;
                                break;
                            }
                            d_off += 12;
                        }
                    }
                }
            }
            const uint8_t* exp_ptr = cand.idat_chunk_lens.empty() ? (data + cand.data_off) : expected_idat.data();
            const size_t exp_len = cand.idat_chunk_lens.empty() ? cand.csize : expected_idat.size();
            uint8_t stream_buf[16384];
            for (int si = 0; si < n_strats && !verified[i].valid && idat_crc_ok; ++si) {
                for (int li = 0; li < n_levels; ++li) {
                    int lvl = lvl_order[li];
                    z_stream ds;
                    std::memset(&ds, 0, sizeof(ds));
                    if (deflateInit2(&ds, lvl, Z_DEFLATED, wbits, 8, kStrats[si]) == Z_OK) {
                        ds.next_in = raw_buf.data();
                        ds.avail_in = static_cast<uInt>(cand.usize);
                        size_t checked_off = 0;
                        bool mismatch = false;
                        int dret = Z_OK;
                        do {
                            ds.next_out = stream_buf;
                            ds.avail_out = static_cast<uInt>(sizeof(stream_buf));
                            dret = deflate(&ds, Z_FINISH);
                            size_t emitted = sizeof(stream_buf) - ds.avail_out;
                            if (checked_off + emitted > exp_len ||
                                (emitted > 0 && std::memcmp(stream_buf, exp_ptr + checked_off, emitted) != 0)) {
                                mismatch = true;
                                break;
                            }
                            checked_off += emitted;
                        } while (dret == Z_OK);
                        deflateEnd(&ds);
                        bool exact_match = (!mismatch && dret == Z_STREAM_END && checked_off == exp_len);
                        if (exact_match) {
                            uint8_t packed_lvl = static_cast<uint8_t>(lvl & 0x0F);
                            if (cand.is_zlib) packed_lvl |= 0x10u;
                            packed_lvl |= static_cast<uint8_t>((si & 0x03) << 5);
                            if (!cand.idat_chunk_lens.empty()) packed_lvl |= 0x80u;
                            verified[i].level = packed_lvl;
                            verified[i].raw_buf = std::move(raw_buf);
                            verified[i].valid = true;
                            break;
                        }
                    }
                }
            }
            if (!verified[i].valid && !cand.is_zlib && cand.idat_chunk_lens.empty() && cand.usize <= (all_levels ? (128ULL * 1024 * 1024) : (8ULL * 1024 * 1024))) {
                std::vector<unsigned char> unpacked, recon_meta;
                if (preflate_decode(unpacked, recon_meta, data + cand.data_off, cand.csize, choose_preflate_metablock_size(cand.csize)) &&
                    unpacked.size() == cand.usize &&
                    recon_meta.size() < cand.csize / 2 &&
                    crc32(0L, unpacked.data(), static_cast<uInt>(unpacked.size())) == cand.crc) {
                    std::vector<unsigned char> re_comp;
                    if (preflate_reencode(re_comp, recon_meta, unpacked) &&
                        re_comp.size() == cand.csize &&
                        std::memcmp(re_comp.data(), data + cand.data_off, cand.csize) == 0) {
                        verified[i].level = 0x40u;
                        verified[i].raw_buf.assign(unpacked.begin(), unpacked.end());
                        verified[i].preflate_meta = std::move(recon_meta);
                        verified[i].valid = true;
                    }
                }
            } else if (!verified[i].valid && cand.is_zlib && cand.idat_chunk_lens.empty() && cand.csize > 6 && cand.usize <= (all_levels ? (64ULL * 1024 * 1024) : (8ULL * 1024 * 1024))) {
                std::vector<unsigned char> unpacked, recon_meta;
                if (preflate_decode(unpacked, recon_meta, data + cand.data_off + 2, cand.csize - 6, choose_preflate_metablock_size(cand.csize - 6)) &&
                    unpacked.size() == cand.usize &&
                    recon_meta.size() + 2 < cand.csize / 2) {
                    uLong adl = adler32(1L, unpacked.data(), static_cast<uInt>(unpacked.size()));
                    const uint8_t* adl_ptr = data + cand.data_off + cand.csize - 4;
                    uint32_t orig_adl = (static_cast<uint32_t>(adl_ptr[0]) << 24) |
                                        (static_cast<uint32_t>(adl_ptr[1]) << 16) |
                                        (static_cast<uint32_t>(adl_ptr[2]) << 8) |
                                        static_cast<uint32_t>(adl_ptr[3]);
                    std::vector<unsigned char> re_comp;
                    if (static_cast<uint32_t>(adl) == orig_adl &&
                        preflate_reencode(re_comp, recon_meta, unpacked) &&
                        re_comp.size() == cand.csize - 6 &&
                        std::memcmp(re_comp.data(), data + cand.data_off + 2, cand.csize - 6) == 0) {
                        std::vector<uint8_t> full_meta;
                        full_meta.reserve(2 + recon_meta.size());
                        full_meta.push_back(data[cand.data_off]);
                        full_meta.push_back(data[cand.data_off + 1]);
                        full_meta.insert(full_meta.end(), recon_meta.begin(), recon_meta.end());
                        verified[i].level = 0x50u;
                        verified[i].raw_buf.assign(unpacked.begin(), unpacked.end());
                        verified[i].preflate_meta = std::move(full_meta);
                        verified[i].valid = true;
                    }
                }
            }
        }
    }

    std::vector<ZipPatch> patches;
    std::vector<std::vector<uint32_t>> multi_idat_lists;
    std::vector<std::vector<uint8_t>> preflate_meta_lists;
    size_t total_tr_len = 0;
    size_t est_cursor = 0;
    for (const auto& v : verified) {
        if (!v.valid) continue;
        total_tr_len += (v.data_off - est_cursor) + v.raw_buf.size();
        est_cursor = v.data_off + v.csize;
    }
    total_tr_len += (len - est_cursor);

    ByteVec transformed;
    transformed.reserve(total_tr_len);
    size_t prev_cursor = 0;

    for (auto& v : verified) {
        if (!v.valid) continue;
        transformed.insert(transformed.end(), data + prev_cursor, data + v.data_off);
        transformed.insert(transformed.end(), v.raw_buf.begin(), v.raw_buf.end());
        ByteVec().swap(v.raw_buf);

        patches.push_back(ZipPatch{static_cast<uint64_t>(v.data_off), v.csize, v.usize, v.level});
        if (v.level & 0x80u) {
            multi_idat_lists.push_back(v.idat_chunk_lens);
        }
        if (v.level & 0x40u) {
            preflate_meta_lists.push_back(std::move(v.preflate_meta));
        }
        prev_cursor = v.data_off + v.csize;
    }

    if (patches.empty()) {
        res.applied = false;
        return res;
    }

    transformed.insert(transformed.end(), data + prev_cursor, data + len);

    res.applied = true;
    res.num_entries = static_cast<uint32_t>(patches.size());
    res.transformed = std::move(transformed);

    uint32_t num_p = static_cast<uint32_t>(patches.size());
    res.patch_meta.resize(4 + patches.size() * sizeof(ZipPatch));
    std::memcpy(res.patch_meta.data(), &num_p, 4);
    std::memcpy(res.patch_meta.data() + 4, patches.data(), patches.size() * sizeof(ZipPatch));
    if (!multi_idat_lists.empty()) {
        res.patch_meta.insert(res.patch_meta.end(), {'P', 'I', 'D', 'T'});
        for (const auto& cl_vec : multi_idat_lists) {
            uint32_t nc = static_cast<uint32_t>(cl_vec.size());
            const uint8_t* pnc = reinterpret_cast<const uint8_t*>(&nc);
            res.patch_meta.insert(res.patch_meta.end(), pnc, pnc + 4);
            const uint8_t* pcl = reinterpret_cast<const uint8_t*>(cl_vec.data());
            res.patch_meta.insert(res.patch_meta.end(), pcl, pcl + nc * sizeof(uint32_t));
        }
    }
    if (!preflate_meta_lists.empty()) {
        res.patch_meta.insert(res.patch_meta.end(), {'P', 'P', 'F', 'L'});
        for (const auto& pm_vec : preflate_meta_lists) {
            uint32_t mlen = static_cast<uint32_t>(pm_vec.size());
            const uint8_t* pml = reinterpret_cast<const uint8_t*>(&mlen);
            res.patch_meta.insert(res.patch_meta.end(), pml, pml + 4);
            res.patch_meta.insert(res.patch_meta.end(), pm_vec.begin(), pm_vec.end());
        }
    }

    return res;
}

inline bool zip_precomp_decode(const uint8_t* transformed, size_t tr_len,
                        const uint8_t* patch_meta, size_t pm_len,
                        uint64_t orig_size, ByteVec& out) {
    out.clear();
    out.resize(static_cast<size_t>(orig_size));

    if (!patch_meta || pm_len < 4) return false;

    uint32_t num_patches = read_le32(patch_meta);
    size_t base_meta_len = 4 + static_cast<size_t>(num_patches) * sizeof(ZipPatch);
    if (pm_len < base_meta_len) return false;

    std::vector<ZipPatch> patches(num_patches);
    std::memcpy(patches.data(), patch_meta + 4, num_patches * sizeof(ZipPatch));

    std::vector<std::vector<uint32_t>> patch_idat_lens(num_patches);
    size_t extra_off = base_meta_len;
    if (pm_len >= extra_off + 4 && std::memcmp(patch_meta + extra_off, "PIDT", 4) == 0) {
        extra_off += 4;
        for (uint32_t i = 0; i < num_patches; ++i) {
            if (patches[i].level & 0x80u) {
                if (extra_off + 4 > pm_len) return false;
                uint32_t nc = read_le32(patch_meta + extra_off);
                extra_off += 4;
                if (extra_off + static_cast<size_t>(nc) * 4 > pm_len) return false;
                patch_idat_lens[i].resize(nc);
                std::memcpy(patch_idat_lens[i].data(), patch_meta + extra_off, static_cast<size_t>(nc) * 4);
                extra_off += static_cast<size_t>(nc) * 4;
            }
        }
    }
    std::vector<std::vector<uint8_t>> patch_preflate_meta(num_patches);
    if (pm_len >= extra_off + 4 && std::memcmp(patch_meta + extra_off, "PPFL", 4) == 0) {
        extra_off += 4;
        for (uint32_t i = 0; i < num_patches; ++i) {
            if (patches[i].level & 0x40u) {
                if (extra_off + 4 > pm_len) return false;
                uint32_t mlen = read_le32(patch_meta + extra_off);
                extra_off += 4;
                if (extra_off + mlen > pm_len) return false;
                patch_preflate_meta[i].assign(patch_meta + extra_off, patch_meta + extra_off + mlen);
                extra_off += mlen;
            }
        }
    }

    size_t tr_cursor = 0;
    size_t prev_orig_off = 0;

    struct PatchDecodeInfo {
        size_t tr_raw_src;
        size_t uncomp_len;
        uint64_t orig_comp_off;
        uint32_t orig_comp_len;
        uint8_t level;
        uint32_t patch_idx;
    };

    std::vector<PatchDecodeInfo> dec_infos(num_patches);

    for (uint32_t i = 0; i < num_patches; ++i) {
        const auto& p = patches[i];
        if (p.orig_comp_off < prev_orig_off) return false;

        size_t gap_len = p.orig_comp_off - prev_orig_off;
        if (tr_cursor + gap_len > tr_len) return false;

        if (gap_len > 0) {
            std::memcpy(out.data() + prev_orig_off, transformed + tr_cursor, gap_len);
        }
        tr_cursor += gap_len;

        if (tr_cursor + p.uncomp_len > tr_len) return false;
        dec_infos[i] = PatchDecodeInfo{tr_cursor, p.uncomp_len, p.orig_comp_off, p.orig_comp_len, p.level, i};
        tr_cursor += p.uncomp_len;
        prev_orig_off = p.orig_comp_off + p.orig_comp_len;
    }

    if (tr_cursor < tr_len) {
        size_t tail_len = tr_len - tr_cursor;
        if (prev_orig_off + tail_len > orig_size) return false;
        std::memcpy(out.data() + prev_orig_off, transformed + tr_cursor, tail_len);
    }

    bool decode_ok = true;

    std::vector<int> order(num_patches);
    for (uint32_t i = 0; i < num_patches; ++i) order[i] = static_cast<int>(i);
    std::sort(order.begin(), order.end(), [&](int a, int b) {
        return dec_infos[a].uncomp_len > dec_infos[b].uncomp_len;
    });

    #pragma omp parallel for schedule(dynamic, 1)
    for (int idx = 0; idx < static_cast<int>(num_patches); ++idx) {
        const auto& info = dec_infos[order[idx]];
        int lvl = info.level & 0x0F;
        int wbits = (info.level & 0x10) ? 15 : -15;
        int strat_idx = (info.level >> 5) & 0x03;
        int strat = (strat_idx == 1) ? Z_FILTERED : ((strat_idx == 2) ? Z_RLE : Z_DEFAULT_STRATEGY);
        bool is_multi_idat = (info.level & 0x80u) != 0;
        bool is_preflate = (info.level & 0x40u) != 0;
        const auto& chunk_lens = patch_idat_lens[info.patch_idx];
        if (is_preflate) {
            bool is_zlib_pf = (info.level & 0x10u) != 0;
            const unsigned char* unpacked_ptr = transformed + info.tr_raw_src;
            const size_t unpacked_sz = info.uncomp_len;
            const auto& pm = patch_preflate_meta[info.patch_idx];
            if (!is_zlib_pf) {
                std::vector<unsigned char> re_comp;
                if (!preflate_reencode(re_comp, pm, unpacked_ptr, unpacked_sz) ||
                    re_comp.size() != info.orig_comp_len) {
                    #pragma omp atomic write
                    decode_ok = false;
                } else {
                    std::memcpy(out.data() + info.orig_comp_off, re_comp.data(), info.orig_comp_len);
                }
            } else {
                std::vector<unsigned char> re_comp;
                if (pm.size() < 2 || info.orig_comp_len <= 6 ||
                    !preflate_reencode(re_comp, pm.data() + 2, pm.size() - 2, unpacked_ptr, unpacked_sz) ||
                    re_comp.size() != info.orig_comp_len - 6) {
                    #pragma omp atomic write
                    decode_ok = false;
                } else {
                    uint8_t* dst = out.data() + info.orig_comp_off;
                    dst[0] = pm[0];
                    dst[1] = pm[1];
                    std::memcpy(dst + 2, re_comp.data(), re_comp.size());
                    uLong adl = adler32(1L, unpacked_ptr, static_cast<uInt>(unpacked_sz));
                    uint8_t* adl_dst = dst + info.orig_comp_len - 4;
                    adl_dst[0] = static_cast<uint8_t>((adl >> 24) & 0xFF);
                    adl_dst[1] = static_cast<uint8_t>((adl >> 16) & 0xFF);
                    adl_dst[2] = static_cast<uint8_t>((adl >> 8) & 0xFF);
                    adl_dst[3] = static_cast<uint8_t>(adl & 0xFF);
                }
            }
            continue;
        }
        z_stream ds;
        std::memset(&ds, 0, sizeof(ds));
        if (!is_multi_idat) {
            if (deflateInit2(&ds, lvl, Z_DEFLATED, wbits, 8, strat) == Z_OK) {
                ds.next_in = const_cast<Bytef*>(transformed + info.tr_raw_src);
                ds.avail_in = static_cast<uInt>(info.uncomp_len);
                ds.next_out = out.data() + info.orig_comp_off;
                ds.avail_out = static_cast<uInt>(info.orig_comp_len);

                int dret = deflate(&ds, Z_FINISH);
                uInt redef_len = ds.total_out;
                deflateEnd(&ds);

                if (dret != Z_STREAM_END || redef_len != info.orig_comp_len) {
                    #pragma omp atomic write
                    decode_ok = false;
                }
            } else {
                #pragma omp atomic write
                decode_ok = false;
            }
        } else {
            size_t sum_cl = 0;
            for (uint32_t cl : chunk_lens) sum_cl += cl;
            if (chunk_lens.size() < 2 || sum_cl + 12 * (chunk_lens.size() - 1) != info.orig_comp_len) {
                #pragma omp atomic write
                decode_ok = false;
            } else {
                ByteVec redef_buf(sum_cl + 1024);
                if (deflateInit2(&ds, lvl, Z_DEFLATED, wbits, 8, strat) == Z_OK) {
                    ds.next_in = const_cast<Bytef*>(transformed + info.tr_raw_src);
                    ds.avail_in = static_cast<uInt>(info.uncomp_len);
                    ds.next_out = redef_buf.data();
                    ds.avail_out = static_cast<uInt>(redef_buf.size());
                    int dret = deflate(&ds, Z_FINISH);
                    uInt redef_len = ds.total_out;
                    deflateEnd(&ds);
                    if (dret != Z_STREAM_END || redef_len != sum_cl) {
                        #pragma omp atomic write
                        decode_ok = false;
                    } else {
                        uint8_t* dst = out.data() + info.orig_comp_off;
                        size_t r_off = 0, d_off = 0;
                        for (size_t ci = 0; ci < chunk_lens.size(); ++ci) {
                            uint32_t cl = chunk_lens[ci];
                            std::memcpy(dst + d_off, redef_buf.data() + r_off, cl);
                            r_off += cl;
                            d_off += cl;
                            if (ci + 1 < chunk_lens.size()) {
                                uint32_t c = static_cast<uint32_t>(
                                    crc32(crc32(0L, reinterpret_cast<const Bytef*>("IDAT"), 4),
                                          dst + d_off - cl, cl));
                                dst[d_off + 0] = static_cast<uint8_t>((c >> 24) & 0xFF);
                                dst[d_off + 1] = static_cast<uint8_t>((c >> 16) & 0xFF);
                                dst[d_off + 2] = static_cast<uint8_t>((c >> 8) & 0xFF);
                                dst[d_off + 3] = static_cast<uint8_t>(c & 0xFF);
                                uint32_t next_cl = chunk_lens[ci + 1];
                                dst[d_off + 4] = static_cast<uint8_t>((next_cl >> 24) & 0xFF);
                                dst[d_off + 5] = static_cast<uint8_t>((next_cl >> 16) & 0xFF);
                                dst[d_off + 6] = static_cast<uint8_t>((next_cl >> 8) & 0xFF);
                                dst[d_off + 7] = static_cast<uint8_t>(next_cl & 0xFF);
                                dst[d_off + 8] = 'I'; dst[d_off + 9] = 'D'; dst[d_off + 10] = 'A'; dst[d_off + 11] = 'T';
                                d_off += 12;
                            }
                        }
                    }
                } else {
                    #pragma omp atomic write
                    decode_ok = false;
                }
            }
        }
    }

    return decode_ok && (out.size() == orig_size);
}

// Tar demux implementation
inline uint64_t parse_octal(const uint8_t* p, size_t n) {
    if (n > 0 && (p[0] & 0x80)) {
        uint64_t val = 0;
        for (size_t i = 1; i < n; ++i) {
            val = (val << 8) + p[i];
        }
        return val;
    }
    size_t i = 0;
    while (i < n && (p[i] == ' ' || p[i] == 0)) ++i;
    uint64_t val = 0;
    for (; i < n; ++i) {
        uint8_t c = p[i];
        if (c < '0' || c > '7') break;
        val = val * 8 + (c - '0');
    }
    return val;
}

inline bool tar_check_header(const uint8_t* h) {
    bool has_ustar = (std::memcmp(h + 257, "ustar", 5) == 0 ||
                      std::memcmp(h + 257, "ustar\0", 6) == 0 ||
                      std::memcmp(h + 257, "ustar  ", 7) == 0);
    bool is_v7_zero = true;
    for (int i = 257; i < 263; ++i) {
        if (h[i] != 0) { is_v7_zero = false; break; }
    }

    if (!has_ustar && !is_v7_zero) {
        return false;
    }

#ifdef __AVX2__
    const __m256i vzero = _mm256_setzero_si256();
    __m256i vor = vzero;
    __m256i vsum = vzero;
    for (int i = 0; i < 512; i += 32) {
        __m256i v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(h + i));
        vor = _mm256_or_si256(vor, v);
        vsum = _mm256_add_epi64(vsum, _mm256_sad_epu8(v, vzero));
    }
    if (_mm256_testz_si256(vor, vor)) return false;

    alignas(32) uint64_t lanes[4];
    _mm256_store_si256(reinterpret_cast<__m256i*>(lanes), vsum);
    unsigned int sum = static_cast<unsigned int>(lanes[0] + lanes[1] + lanes[2] + lanes[3]);
    for (int i = 148; i < 156; ++i) {
        sum -= h[i];
    }
    sum += 8u * static_cast<unsigned int>(' ');
#else
    bool all_zero = true;
    for (int i = 0; i < 512; ++i) {
        if (h[i] != 0) { all_zero = false; break; }
    }
    if (all_zero) return false;

    unsigned int sum = 0;
    for (int i = 0; i < 512; ++i) {
        if (i >= 148 && i < 156) {
            sum += ' ';
        } else {
            sum += h[i];
        }
    }
#endif
    unsigned int stored_sum = static_cast<unsigned int>(parse_octal(h + 148, 8));

    return sum == stored_sum;
}

enum TarOpcode : uint8_t {
    OP_RAW_CHUNK = 1,
    OP_BUCKET_ENTRY = 2
};

// Forward declaration for recursion
inline bool demux_tar_span(const uint8_t* buf, size_t span_len,
                           ByteVec& meta_stream,
                           ByteVec buckets[BUCKET_COUNT]);

inline TarDemuxResult tar_demux_encode(const uint8_t* data, size_t len) {
    TarDemuxResult res;
    res.orig_size = len;
    if (!data || len < 512) {
        res.applied = false;
        return res;
    }

    if (len >= 1024 * 1024) {
        res.meta_stream.reserve(len / 32);
        res.buckets[BUCKET_TEXT].reserve(len / 2);
        res.buckets[BUCKET_BINARY].reserve(len / 2);
    }

    bool valid_outer = demux_tar_span(data, len, res.meta_stream, res.buckets);
    if (!valid_outer) {
        res.applied = false;
        return res;
    }

    res.applied = true;
    return res;
}

inline bool has_embedded_zip(const uint8_t* data, size_t len) {
    if (!data || len < 64) return false;
    size_t i = 0;
    while (i + 30 <= len) {
        const void* hit = std::memchr(data + i, 'P', (len - 30) - i + 1);
        if (!hit) break;
        i = static_cast<size_t>(static_cast<const uint8_t*>(hit) - data);
        if (data[i + 1] == 'K' && data[i + 2] == 3 && data[i + 3] == 4) {
            uint16_t method = read_le16(data + i + 8);
            uint32_t csize = read_le32(data + i + 18);
            uint32_t usize = read_le32(data + i + 22);
            if (method == 8 && csize >= 16 && usize > csize && usize <= 16 * 1024 * 1024) {
                return true;
            }
        }
        i++;
    }
    return false;
}

inline bool demux_tar_span(const uint8_t* buf, size_t span_len,
                           ByteVec& meta_stream,
                           ByteVec buckets[BUCKET_COUNT]) {
    size_t pos = 0;
    size_t raw_chunk_start = 0;
    size_t raw_chunk_len = 0;

    auto flush_raw = [&]() {
        if (raw_chunk_len > 0) {
            uint8_t op = OP_RAW_CHUNK;
            uint32_t clen = static_cast<uint32_t>(raw_chunk_len);
            meta_stream.push_back(op);
            meta_stream.insert(meta_stream.end(),
                               reinterpret_cast<const uint8_t*>(&clen),
                               reinterpret_cast<const uint8_t*>(&clen) + 4);
            meta_stream.insert(meta_stream.end(), buf + raw_chunk_start, buf + raw_chunk_start + clen);
            raw_chunk_len = 0;
        }
    };

    while (pos + 512 <= span_len) {
        bool all_zero = true;
        for (size_t i = 0; i < 512; ++i) {
            if (buf[pos + i] != 0) {
                all_zero = false;
                break;
            }
        }
        if (all_zero) {
            flush_raw();
            uint8_t op = OP_RAW_CHUNK;
            uint32_t clen = static_cast<uint32_t>(span_len - pos);
            meta_stream.push_back(op);
            meta_stream.insert(meta_stream.end(),
                               reinterpret_cast<const uint8_t*>(&clen),
                               reinterpret_cast<const uint8_t*>(&clen) + 4);
            meta_stream.insert(meta_stream.end(), buf + pos, buf + span_len);
            return true;
        }

        if (!tar_check_header(buf + pos)) {
            return false;
        }

        uint64_t file_size = parse_octal(buf + pos + 124, 12);
        uint8_t typeflag = buf[pos + 156];

        size_t header_pos = pos;
        size_t padded_size = ((file_size + 511) / 512) * 512;
        size_t entry_total_len = 512 + padded_size;

        if (pos + entry_total_len > span_len) {
            return false;
        }

        if (raw_chunk_len == 0) {
            raw_chunk_start = header_pos;
        }
        raw_chunk_len += 512;

        flush_raw();

        const uint8_t* file_data = buf + header_pos + 512;

        if ((typeflag == 0 || typeflag == '0') && file_size > 0) {
            bool is_nested_tar = (file_size >= 65536 && (file_size % 512) == 0 && tar_check_header(file_data) && has_embedded_zip(file_data, file_size));

            if (is_nested_tar) {
                // Route directly to BUCKET_TAR_ARCHIVE without recursing
                TarBucketId b_id = BUCKET_TAR_ARCHIVE;
                uint32_t b_idx = static_cast<uint32_t>(b_id);
                uint32_t entry_len = static_cast<uint32_t>(file_size);

                uint8_t op = OP_BUCKET_ENTRY;
                meta_stream.push_back(op);
                meta_stream.push_back(b_id);
                meta_stream.insert(meta_stream.end(),
                                   reinterpret_cast<const uint8_t*>(&entry_len),
                                   reinterpret_cast<const uint8_t*>(&entry_len) + 4);

                buckets[b_idx].insert(buckets[b_idx].end(), file_data, file_data + file_size);
            } else {
                TarBucketId b_id = BUCKET_BINARY;
                ExecType ex = detect_executable(file_data, file_size);
                if (ex == EXEC_SPARC) {
                    b_id = BUCKET_EXEC_SPARC;
                } else if (ex == EXEC_X86) {
                    b_id = BUCKET_EXEC_X86;
                } else {
                    size_t sample_sz = std::min<size_t>(file_size, 8192);
                    size_t ascii_c = count_printable_text(file_data, sample_sz);
                    if (static_cast<double>(ascii_c) / sample_sz >= 0.78) {
                        b_id = BUCKET_TEXT;
                    } else if ((file_size >= 4 && file_data[0] == 'P' && file_data[1] == 'K' && file_data[2] == 3 && file_data[3] == 4) ||
                               (file_size >= 18 && file_data[0] == 0x1F && file_data[1] == 0x8B && file_data[2] == 0x08)) {
                        b_id = BUCKET_TAR_ARCHIVE;
                    } else if (has_beneficial_stride(file_data, file_size)) {
                        b_id = BUCKET_STRIDE;
                    }
                }

                uint32_t b_idx = static_cast<uint32_t>(b_id);
                uint32_t entry_len = static_cast<uint32_t>(file_size);

                uint8_t op = OP_BUCKET_ENTRY;
                meta_stream.push_back(op);
                meta_stream.push_back(b_id);
                meta_stream.insert(meta_stream.end(),
                                   reinterpret_cast<const uint8_t*>(&entry_len),
                                   reinterpret_cast<const uint8_t*>(&entry_len) + 4);

                buckets[b_idx].insert(buckets[b_idx].end(), file_data, file_data + file_size);
            }

            if (padded_size > file_size) {
                size_t pad_len = padded_size - file_size;
                if (raw_chunk_len == 0) raw_chunk_start = header_pos + 512 + file_size;
                raw_chunk_len += pad_len;
            }
        } else {
            if (file_size > 0) {
                if (raw_chunk_len == 0) raw_chunk_start = header_pos + 512;
                raw_chunk_len += padded_size;
            }
        }

        pos += entry_total_len;
    }

    if (pos < span_len) {
        if (raw_chunk_len == 0) raw_chunk_start = pos;
        raw_chunk_len += (span_len - pos);
    }
    flush_raw();
    return true;
}

inline bool tar_demux_decode(const uint8_t* meta, size_t meta_len,
                      const ByteVec buckets[BUCKET_COUNT],
                      uint64_t orig_size, ByteVec& out) {
    out.clear();
    out.resize(static_cast<size_t>(orig_size));

    size_t bucket_cursors[BUCKET_COUNT] = {0};
    size_t meta_cursor = 0;
    size_t out_cursor = 0;

    if (orig_size >= 4ULL * 1024 * 1024 && omp_get_max_threads() > 1) {
        struct CopySpan {
            const uint8_t* src;
            size_t dst_off;
            size_t len;
        };
        std::vector<CopySpan> spans;
        spans.reserve(meta_len / 6 + 64);
        while (meta_cursor < meta_len) {
            uint8_t op = meta[meta_cursor++];
            if (op == OP_RAW_CHUNK) {
                if (meta_cursor + 4 > meta_len) return false;
                uint32_t clen = read_le32(meta + meta_cursor);
                meta_cursor += 4;
                if (meta_cursor + clen > meta_len || out_cursor + clen > orig_size) return false;
                if (clen > 0) spans.push_back(CopySpan{meta + meta_cursor, out_cursor, clen});
                meta_cursor += clen;
                out_cursor += clen;
            } else if (op == OP_BUCKET_ENTRY) {
                if (meta_cursor + 5 > meta_len) return false;
                uint8_t b_id = meta[meta_cursor++];
                uint32_t entry_len = read_le32(meta + meta_cursor);
                meta_cursor += 4;
                if (b_id >= BUCKET_COUNT) return false;
                if (bucket_cursors[b_id] + entry_len > buckets[b_id].size() || out_cursor + entry_len > orig_size) return false;
                if (entry_len > 0) spans.push_back(CopySpan{buckets[b_id].data() + bucket_cursors[b_id], out_cursor, entry_len});
                bucket_cursors[b_id] += entry_len;
                out_cursor += entry_len;
            } else {
                return false;
            }
        }
        if (out_cursor != orig_size) return false;
        uint8_t* out_ptr = out.data();
        #pragma omp parallel for schedule(dynamic, 64)
        for (int i = 0; i < static_cast<int>(spans.size()); ++i) {
            std::memcpy(out_ptr + spans[i].dst_off, spans[i].src, spans[i].len);
        }
        return true;
    }

    while (meta_cursor < meta_len) {
        uint8_t op = meta[meta_cursor++];
        if (op == OP_RAW_CHUNK) {
            if (meta_cursor + 4 > meta_len) return false;
            uint32_t clen = read_le32(meta + meta_cursor);
            meta_cursor += 4;
            if (meta_cursor + clen > meta_len || out_cursor + clen > orig_size) return false;

            std::memcpy(out.data() + out_cursor, meta + meta_cursor, clen);
            meta_cursor += clen;
            out_cursor += clen;
        } else if (op == OP_BUCKET_ENTRY) {
            if (meta_cursor + 5 > meta_len) return false;
            uint8_t b_id = meta[meta_cursor++];
            uint32_t entry_len = read_le32(meta + meta_cursor);
            meta_cursor += 4;

            if (b_id >= BUCKET_COUNT) return false;
            if (bucket_cursors[b_id] + entry_len > buckets[b_id].size() || out_cursor + entry_len > orig_size) return false;

            std::memcpy(out.data() + out_cursor, buckets[b_id].data() + bucket_cursors[b_id], entry_len);
            bucket_cursors[b_id] += entry_len;
            out_cursor += entry_len;
        } else {
            return false;
        }
    }

    return out_cursor == orig_size;
}

inline bool is_incompressible_file(const uint8_t* data, size_t len) {
    if (!data || len < 4096) return false;
    // Fast magic checks for already-compressed media & archives
    if (len >= 12) {
        if ((data[0] == 'F' && data[1] == 'S' && data[2] == 'B' && data[3] == '5') ||
            (data[0] == 'O' && data[1] == 'g' && data[2] == 'g' && data[3] == 'S') ||
            (data[0] == 'f' && data[1] == 'L' && data[2] == 'a' && data[3] == 'C') ||
            (data[0] == 'I' && data[1] == 'D' && data[2] == '3') ||
            (data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF) ||
            (data[0] == '7' && data[1] == 'z' && data[2] == 0xBC && data[3] == 0xAF) ||
            (data[0] == 'R' && data[1] == 'a' && data[2] == 'r' && data[3] == '!') ||
            (data[0] == 0x28 && data[1] == 0xB5 && data[2] == 0x2F && data[3] == 0xFD) ||
            (data[0] == 0xFD && data[1] == '7' && data[2] == 'z' && data[3] == 'X' && data[4] == 'Z') ||
            (data[4] == 'f' && data[5] == 't' && data[6] == 'y' && data[7] == 'p') ||
            (data[0] == 'R' && data[1] == 'I' && data[2] == 'F' && data[3] == 'F' &&
             data[8] == 'W' && data[9] == 'E' && data[10] == 'B' && data[11] == 'P')) {
            return true;
        }
    }
    if (len < 65536) return false;
    // Multi-slice 16 KB zlib level-1 probe: only mark incompressible if ALL slices are >= 99%
    constexpr size_t sample_len = 16384;
    constexpr size_t thresh = (sample_len * 99ULL) / 100ULL;
    uLongf bound = compressBound(static_cast<uLong>(sample_len));
    uint8_t tmp[17000];
    if (bound > sizeof(tmp)) return false;
    if (len >= 256 * 1024) {
        const size_t pos5[5] = { len * 10 / 100, len * 30 / 100, len * 50 / 100, len * 70 / 100, len * 90 / 100 };
        for (int s = 0; s < 5; ++s) {
            size_t off = std::min(pos5[s], len - sample_len);
            uLongf dst_len = bound;
            if (compress2(tmp, &dst_len, data + off, static_cast<uLong>(sample_len), 1) != Z_OK || dst_len < thresh) {
                return false;
            }
        }
        return true;
    }
    const size_t off = (len - sample_len) / 2;
    uLongf dst_len = bound;
    if (compress2(tmp, &dst_len, data + off, static_cast<uLong>(sample_len), 1) == Z_OK) {
        return dst_len >= thresh;
    }
    return false;
}

// Lossless WAV PCM16 (mono/stereo) channel-separated delta + byte-plane split
struct MediaFilterResult {
    bool applied = false;
    ByteVec data; // [4B magic "PPCM"|"PRGB"][8B orig_len][header + payload...]
};

inline MediaFilterResult pcm16_delta_encode(const uint8_t* data, size_t len) {
    MediaFilterResult res;
    if (!data || len < 44 + 16384) return res;
    if (std::memcmp(data, "RIFF", 4) != 0 || std::memcmp(data + 8, "WAVE", 4) != 0) return res;

    size_t pos = 12;
    uint16_t audio_fmt = 0, num_ch = 0, bps = 0;
    bool found_fmt = false;
    size_t data_off = 0, data_sz = 0;
    while (pos + 8 <= len) {
        uint32_t csz = read_le32(data + pos + 4);
        if (std::memcmp(data + pos, "fmt ", 4) == 0 && csz >= 16 && pos + 8 + csz <= len) {
            audio_fmt = read_le16(data + pos + 8);
            num_ch = read_le16(data + pos + 10);
            bps = read_le16(data + pos + 22);
            found_fmt = true;
        } else if (std::memcmp(data + pos, "data", 4) == 0 && pos + 8 + csz <= len) {
            data_off = pos + 8;
            data_sz = csz;
            break;
        }
        pos += 8 + static_cast<size_t>(csz) + (csz & 1u);
    }
    if (!found_fmt || audio_fmt != 1 || bps != 16 || (num_ch != 1 && num_ch != 2) || data_sz < 16384) return res;

    size_t frame_bytes = static_cast<size_t>(num_ch) * 2;
    size_t num_frames = data_sz / frame_bytes;
    size_t pcm_bytes = num_frames * frame_bytes;
    size_t tail_off = data_off + pcm_bytes;
    size_t tail_len = len - tail_off;

    // Container: [4B "PPCM"][8B orig_len][4B data_off][4B pcm_bytes][1B num_ch][data_off hdr][lo_plane][hi_plane][tail]
    res.data.resize(21 + data_off + pcm_bytes + tail_len);
    uint8_t* out = res.data.data();
    std::memcpy(out, "PPCM", 4);
    write_le64(out + 4, static_cast<uint64_t>(len));
    uint32_t doff32 = static_cast<uint32_t>(data_off);
    uint32_t pbytes32 = static_cast<uint32_t>(pcm_bytes);
    std::memcpy(out + 12, &doff32, 4);
    std::memcpy(out + 16, &pbytes32, 4);
    out[20] = static_cast<uint8_t>(num_ch);
    std::memcpy(out + 21, data, data_off);

    uint8_t* lo = out + 21 + data_off;
    uint8_t* hi = lo + (pcm_bytes / 2);
    const uint8_t* src = data + data_off;

    if (!prism::gpu::PrismGpu::instance().pcm16_delta_enc(src, lo, num_frames * num_ch, num_ch)) {
        int16_t prev[2] = {0, 0};
        for (size_t f = 0; f < num_frames; ++f) {
            for (uint16_t ch = 0; ch < num_ch; ++ch) {
                int16_t s = static_cast<int16_t>(read_le16(src + (f * num_ch + ch) * 2));
                uint16_t d = static_cast<uint16_t>(s - prev[ch]);
                prev[ch] = s;
                size_t idx = f * num_ch + ch;
                lo[idx] = static_cast<uint8_t>(d & 0xFF);
                hi[idx] = static_cast<uint8_t>((d >> 8) & 0xFF);
            }
        }
    }
    if (tail_len > 0) {
        std::memcpy(out + 21 + data_off + pcm_bytes, data + tail_off, tail_len);
    }
    res.applied = true;
    return res;
}

inline bool pcm16_delta_decode(const uint8_t* src, size_t len, ByteVec& out_vec) {
    if (!src || len < 21 || std::memcmp(src, "PPCM", 4) != 0) return false;
    uint64_t orig_len = read_le64(src + 4);
    uint32_t data_off = read_le32(src + 12);
    uint32_t pcm_bytes = read_le32(src + 16);
    uint8_t num_ch = src[20];
    if ((num_ch != 1 && num_ch != 2) || static_cast<size_t>(21) + data_off + pcm_bytes > len) return false;
    size_t tail_len = len - (21 + data_off + pcm_bytes);
    if (static_cast<uint64_t>(data_off) + pcm_bytes + tail_len != orig_len) return false;

    out_vec.resize(static_cast<size_t>(orig_len));
    uint8_t* dst = out_vec.data();
    std::memcpy(dst, src + 21, data_off);

    const uint8_t* lo = src + 21 + data_off;
    const uint8_t* hi = lo + (pcm_bytes / 2);
    size_t num_frames = pcm_bytes / (static_cast<size_t>(num_ch) * 2);
    uint8_t* pcm_dst = dst + data_off;

    if (!prism::gpu::PrismGpu::instance().pcm16_delta_dec(lo, pcm_dst, num_frames * num_ch, num_ch)) {
        const size_t n_samples = num_frames * num_ch;
        size_t idx = 0;
        uint16_t prev[2] = {0, 0};
#ifdef __SSE2__
        if (num_ch == 1) {
            __m128i carry = _mm_setzero_si128();
            for (; idx + 8 <= n_samples; idx += 8) {
                __m128i vlo = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(lo + idx));
                __m128i vhi = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(hi + idx));
                __m128i d = _mm_unpacklo_epi8(vlo, vhi);
                d = _mm_add_epi16(d, _mm_slli_si128(d, 2));
                d = _mm_add_epi16(d, _mm_slli_si128(d, 4));
                d = _mm_add_epi16(d, _mm_slli_si128(d, 8));
                d = _mm_add_epi16(d, carry);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(pcm_dst + idx * 2), d);
                uint16_t last = static_cast<uint16_t>(_mm_extract_epi16(d, 7));
                carry = _mm_set1_epi16(static_cast<short>(last));
            }
            if (idx > 0) prev[0] = static_cast<uint16_t>(_mm_extract_epi16(carry, 0));
        } else {
            __m128i carry = _mm_setzero_si128();
            for (; idx + 8 <= n_samples; idx += 8) {
                __m128i vlo = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(lo + idx));
                __m128i vhi = _mm_loadl_epi64(reinterpret_cast<const __m128i*>(hi + idx));
                __m128i d = _mm_unpacklo_epi8(vlo, vhi);
                d = _mm_add_epi16(d, _mm_slli_si128(d, 4));
                d = _mm_add_epi16(d, _mm_slli_si128(d, 8));
                d = _mm_add_epi16(d, carry);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(pcm_dst + idx * 2), d);
                uint16_t lastL = static_cast<uint16_t>(_mm_extract_epi16(d, 6));
                uint16_t lastR = static_cast<uint16_t>(_mm_extract_epi16(d, 7));
                carry = _mm_set_epi16(static_cast<short>(lastR), static_cast<short>(lastL),
                                      static_cast<short>(lastR), static_cast<short>(lastL),
                                      static_cast<short>(lastR), static_cast<short>(lastL),
                                      static_cast<short>(lastR), static_cast<short>(lastL));
            }
            if (idx > 0) {
                prev[0] = static_cast<uint16_t>(_mm_extract_epi16(carry, 0));
                prev[1] = static_cast<uint16_t>(_mm_extract_epi16(carry, 1));
            }
        }
#endif
        for (; idx < n_samples; ++idx) {
            uint16_t ch = (num_ch == 1) ? 0u : static_cast<uint16_t>(idx & 1u);
            uint16_t d = static_cast<uint16_t>(lo[idx]) | (static_cast<uint16_t>(hi[idx]) << 8);
            uint16_t u = static_cast<uint16_t>(prev[ch] + d);
            prev[ch] = u;
            pcm_dst[idx * 2] = static_cast<uint8_t>(u & 0xFF);
            pcm_dst[idx * 2 + 1] = static_cast<uint8_t>((u >> 8) & 0xFF);
        }
    }
    if (tail_len > 0) {
        std::memcpy(dst + data_off + pcm_bytes, src + 21 + data_off + pcm_bytes, tail_len);
    }
    return true;
}

// Probe 3 x 16 KB slices for 4-byte (RGBA32) or 3-byte (RGB24) pixel correlation,
// strictly self-gated with a fast zlib level-1 compressibility check so non-image tables/text
// (e.g. icudt64.dll, TTF fonts, UTF-8 JSON) never trigger false-positive regressions.
inline uint8_t detect_rgba_channels(const uint8_t* data, size_t len) {
    if (!data || len < 65536) return 0;
    const size_t sl = 16384;
    const size_t offs[3] = { len / 6, len / 2, (len * 5) / 6 };
    uint8_t best_ch = 0;
    double best_ratio = 0.70;
    for (uint8_t ch : {4, 3}) {
        uint64_t diff1 = 0, diffc = 0;
        for (int s = 0; s < 3; ++s) {
            size_t o = std::min(offs[s], len - sl);
            const uint8_t* p = data + o;
            for (size_t i = ch; i < sl; ++i) {
                diff1 += static_cast<uint64_t>(std::abs(static_cast<int>(p[i]) - static_cast<int>(p[i - 1])));
                diffc += static_cast<uint64_t>(std::abs(static_cast<int>(p[i]) - static_cast<int>(p[i - ch])));
            }
        }
        if (diff1 > 0) {
            double r = static_cast<double>(diffc) / static_cast<double>(diff1);
            if (r < best_ratio) {
                best_ratio = r;
                best_ch = ch;
            }
        }
    }
    if (best_ch == 0) return 0;

    // Fast 3 x 16 KiB zlib level-1 self-gate: reject if planar delta doesn't beat raw by >= 8%
    const size_t probe_total = sl * 3;
    ByteVec raw_probe(probe_total), xf_probe(probe_total);
    for (int s = 0; s < 3; ++s) {
        size_t o = std::min(offs[s], len - sl);
        o -= (o % best_ch);
        std::memcpy(raw_probe.data() + static_cast<size_t>(s) * sl, data + o, sl);
    }
    size_t pixels = probe_total / best_ch;
    for (uint8_t c = 0; c < best_ch; ++c) {
        uint8_t* dst = xf_probe.data() + static_cast<size_t>(c) * pixels;
        uint8_t prev = 0;
        for (size_t i = 0; i < pixels; ++i) {
            uint8_t v = raw_probe[i * best_ch + c];
            dst[i] = static_cast<uint8_t>(v - prev);
            prev = v;
        }
    }
    if (pixels * best_ch < probe_total) {
        std::memcpy(xf_probe.data() + pixels * best_ch, raw_probe.data() + pixels * best_ch, probe_total - pixels * best_ch);
    }
    uLongf zbound = compressBound(static_cast<uLong>(probe_total));
    ByteVec ztmp(zbound);
    uLongf raw_z = zbound, xf_z = zbound;
    if (compress2(ztmp.data(), &raw_z, raw_probe.data(), static_cast<uLong>(probe_total), 1) != Z_OK ||
        compress2(ztmp.data(), &xf_z, xf_probe.data(), static_cast<uLong>(probe_total), 1) != Z_OK) {
        return 0;
    }
    if (static_cast<uint64_t>(xf_z) * 100ULL >= static_cast<uint64_t>(raw_z) * 92ULL) {
        return 0;
    }
    return best_ch;
}

// Lossless Raw RGB24 / RGBA32 planar channel separation + adaptive SubGreen + horizontal byte delta
inline MediaFilterResult rgba_delta_encode(const uint8_t* data, size_t len) {
    MediaFilterResult res;
    uint8_t best_ch = detect_rgba_channels(data, len);
    if (best_ch == 0) return res;

    bool use_subgreen = false;
    {
        const size_t sl = 16384;
        const size_t offs[3] = { len / 6, len / 2, (len * 5) / 6 };
        uint64_t plain_sum = 0, sg_sum = 0;
        for (int s = 0; s < 3; ++s) {
            size_t o = std::min(offs[s], len - sl);
            const uint8_t* p = data + o;
            for (size_t i = best_ch; i + best_ch <= sl; i += best_ch) {
                int dr = static_cast<int>(p[i]) - static_cast<int>(p[i - best_ch]);
                int db = static_cast<int>(p[i + 2]) - static_cast<int>(p[i + 2 - best_ch]);
                plain_sum += static_cast<uint64_t>(std::abs(dr) + std::abs(db));

                uint8_t sg_r_cur = static_cast<uint8_t>(p[i] - p[i + 1]);
                uint8_t sg_r_prv = static_cast<uint8_t>(p[i - best_ch] - p[i + 1 - best_ch]);
                uint8_t sg_b_cur = static_cast<uint8_t>(p[i + 2] - p[i + 1]);
                uint8_t sg_b_prv = static_cast<uint8_t>(p[i + 2 - best_ch] - p[i + 1 - best_ch]);
                sg_sum += static_cast<uint64_t>(
                    std::abs(static_cast<int>(sg_r_cur) - static_cast<int>(sg_r_prv)) +
                    std::abs(static_cast<int>(sg_b_cur) - static_cast<int>(sg_b_prv)));
            }
        }
        use_subgreen = (sg_sum * 100ULL < plain_sum * 95ULL);
    }

    size_t pixels = len / best_ch;
    size_t aligned = pixels * best_ch;
    size_t tail = len - aligned;
    // Container: [4B "PRGB"][8B orig_len][1B ch|subgreen_flag][planar delta bytes][tail]
    res.data.resize(13 + len);
    uint8_t* out = res.data.data();
    std::memcpy(out, "PRGB", 4);
    write_le64(out + 4, static_cast<uint64_t>(len));
    out[12] = best_ch | (use_subgreen ? 0x80u : 0x00u);
    uint8_t* planes = out + 13;

    if (!prism::gpu::PrismGpu::instance().rgba_delta_enc(data, planes, pixels, best_ch, use_subgreen)) {
        uint8_t* p0 = planes;
        uint8_t* p1 = planes + pixels;
        uint8_t* p2 = planes + 2 * pixels;
        uint8_t* p3 = (best_ch == 4) ? (planes + 3 * pixels) : nullptr;
        uint8_t prev0 = 0, prev1 = 0, prev2 = 0, prev3 = 0;
        const uint8_t* sp = data;
        if (best_ch == 4) {
            if (use_subgreen) {
                for (size_t i = 0; i < pixels; ++i, sp += 4) {
                    uint8_t g = sp[1];
                    uint8_t r = static_cast<uint8_t>(sp[0] - g);
                    uint8_t b = static_cast<uint8_t>(sp[2] - g);
                    uint8_t a = sp[3];
                    p0[i] = static_cast<uint8_t>(r - prev0); prev0 = r;
                    p1[i] = static_cast<uint8_t>(g - prev1); prev1 = g;
                    p2[i] = static_cast<uint8_t>(b - prev2); prev2 = b;
                    p3[i] = static_cast<uint8_t>(a - prev3); prev3 = a;
                }
            } else {
                for (size_t i = 0; i < pixels; ++i, sp += 4) {
                    uint8_t r = sp[0], g = sp[1], b = sp[2], a = sp[3];
                    p0[i] = static_cast<uint8_t>(r - prev0); prev0 = r;
                    p1[i] = static_cast<uint8_t>(g - prev1); prev1 = g;
                    p2[i] = static_cast<uint8_t>(b - prev2); prev2 = b;
                    p3[i] = static_cast<uint8_t>(a - prev3); prev3 = a;
                }
            }
        } else {
            if (use_subgreen) {
                for (size_t i = 0; i < pixels; ++i, sp += 3) {
                    uint8_t g = sp[1];
                    uint8_t r = static_cast<uint8_t>(sp[0] - g);
                    uint8_t b = static_cast<uint8_t>(sp[2] - g);
                    p0[i] = static_cast<uint8_t>(r - prev0); prev0 = r;
                    p1[i] = static_cast<uint8_t>(g - prev1); prev1 = g;
                    p2[i] = static_cast<uint8_t>(b - prev2); prev2 = b;
                }
            } else {
                for (size_t i = 0; i < pixels; ++i, sp += 3) {
                    uint8_t r = sp[0], g = sp[1], b = sp[2];
                    p0[i] = static_cast<uint8_t>(r - prev0); prev0 = r;
                    p1[i] = static_cast<uint8_t>(g - prev1); prev1 = g;
                    p2[i] = static_cast<uint8_t>(b - prev2); prev2 = b;
                }
            }
        }
    }
    if (tail > 0) {
        std::memcpy(planes + aligned, data + aligned, tail);
    }
    res.applied = true;
    return res;
}

inline bool rgba_delta_decode(const uint8_t* src, size_t len, ByteVec& out_vec) {
    if (!src || len < 13 || std::memcmp(src, "PRGB", 4) != 0) return false;
    uint64_t orig_len = read_le64(src + 4);
    uint8_t raw_ch = src[12];
    bool use_subgreen = (raw_ch & 0x80u) != 0;
    uint8_t ch = raw_ch & 0x7Fu;
    if ((ch != 3 && ch != 4) || orig_len + 13 != len) return false;

    size_t pixels = static_cast<size_t>(orig_len) / ch;
    size_t aligned = pixels * ch;
    size_t tail = static_cast<size_t>(orig_len) - aligned;

    out_vec.resize(static_cast<size_t>(orig_len));
    uint8_t* dst = out_vec.data();
    const uint8_t* planes = src + 13;

    if (!prism::gpu::PrismGpu::instance().rgba_delta_dec(planes, dst, pixels, ch, use_subgreen)) {
        const uint8_t* p0 = planes;
        const uint8_t* p1 = planes + pixels;
        const uint8_t* p2 = planes + 2 * pixels;
        const uint8_t* p3 = (ch == 4) ? (planes + 3 * pixels) : nullptr;
        uint8_t prev0 = 0, prev1 = 0, prev2 = 0, prev3 = 0;
        uint8_t* dp = dst;
        if (ch == 4) {
            size_t i = 0;
#ifdef __SSE2__
            auto prefix_sum16 = [](__m128i x, __m128i& carry) -> __m128i {
                x = _mm_add_epi8(x, _mm_slli_si128(x, 1));
                x = _mm_add_epi8(x, _mm_slli_si128(x, 2));
                x = _mm_add_epi8(x, _mm_slli_si128(x, 4));
                x = _mm_add_epi8(x, _mm_slli_si128(x, 8));
                x = _mm_add_epi8(x, carry);
                carry = _mm_shuffle_epi8(x, _mm_set1_epi8(15));
                return x;
            };
            // Fallback SSE2-only carry broadcast without SSSE3 dependency
            auto prefix_sum16_sse2 = [](__m128i x, __m128i& carry) -> __m128i {
                x = _mm_add_epi8(x, _mm_slli_si128(x, 1));
                x = _mm_add_epi8(x, _mm_slli_si128(x, 2));
                x = _mm_add_epi8(x, _mm_slli_si128(x, 4));
                x = _mm_add_epi8(x, _mm_slli_si128(x, 8));
                x = _mm_add_epi8(x, carry);
                uint8_t last = static_cast<uint8_t>(_mm_extract_epi16(x, 7) >> 8);
                carry = _mm_set1_epi8(static_cast<char>(last));
                return x;
            };
            (void)prefix_sum16;
            __m128i c0 = _mm_setzero_si128(), c1 = _mm_setzero_si128(), c2 = _mm_setzero_si128(), c3 = _mm_setzero_si128();
            for (; i + 16 <= pixels; i += 16, dp += 64) {
                __m128i r = prefix_sum16_sse2(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p0 + i)), c0);
                __m128i g = prefix_sum16_sse2(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p1 + i)), c1);
                __m128i b = prefix_sum16_sse2(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p2 + i)), c2);
                __m128i a = prefix_sum16_sse2(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p3 + i)), c3);
                if (use_subgreen) {
                    r = _mm_add_epi8(r, g);
                    b = _mm_add_epi8(b, g);
                }
                __m128i rg_lo = _mm_unpacklo_epi8(r, g);
                __m128i rg_hi = _mm_unpackhi_epi8(r, g);
                __m128i ba_lo = _mm_unpacklo_epi8(b, a);
                __m128i ba_hi = _mm_unpackhi_epi8(b, a);
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + 0),  _mm_unpacklo_epi16(rg_lo, ba_lo));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + 16), _mm_unpackhi_epi16(rg_lo, ba_lo));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + 32), _mm_unpacklo_epi16(rg_hi, ba_hi));
                _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + 48), _mm_unpackhi_epi16(rg_hi, ba_hi));
            }
            if (i > 0) {
                prev0 = static_cast<uint8_t>(_mm_extract_epi16(c0, 0));
                prev1 = static_cast<uint8_t>(_mm_extract_epi16(c1, 0));
                prev2 = static_cast<uint8_t>(_mm_extract_epi16(c2, 0));
                prev3 = static_cast<uint8_t>(_mm_extract_epi16(c3, 0));
            }
#endif
            if (use_subgreen) {
                for (; i < pixels; ++i, dp += 4) {
                    prev0 = static_cast<uint8_t>(prev0 + p0[i]);
                    prev1 = static_cast<uint8_t>(prev1 + p1[i]);
                    prev2 = static_cast<uint8_t>(prev2 + p2[i]);
                    prev3 = static_cast<uint8_t>(prev3 + p3[i]);
                    dp[0] = static_cast<uint8_t>(prev0 + prev1);
                    dp[1] = prev1;
                    dp[2] = static_cast<uint8_t>(prev2 + prev1);
                    dp[3] = prev3;
                }
            } else {
                for (; i < pixels; ++i, dp += 4) {
                    prev0 = static_cast<uint8_t>(prev0 + p0[i]);
                    prev1 = static_cast<uint8_t>(prev1 + p1[i]);
                    prev2 = static_cast<uint8_t>(prev2 + p2[i]);
                    prev3 = static_cast<uint8_t>(prev3 + p3[i]);
                    dp[0] = prev0;
                    dp[1] = prev1;
                    dp[2] = prev2;
                    dp[3] = prev3;
                }
            }
        } else {
            size_t i = 0;
#ifdef __SSE2__
            auto prefix_sum16_sse2 = [](__m128i x, __m128i& carry) -> __m128i {
                x = _mm_add_epi8(x, _mm_slli_si128(x, 1));
                x = _mm_add_epi8(x, _mm_slli_si128(x, 2));
                x = _mm_add_epi8(x, _mm_slli_si128(x, 4));
                x = _mm_add_epi8(x, _mm_slli_si128(x, 8));
                x = _mm_add_epi8(x, carry);
                uint8_t last = static_cast<uint8_t>(_mm_extract_epi16(x, 7) >> 8);
                carry = _mm_set1_epi8(static_cast<char>(last));
                return x;
            };
            __m128i c0 = _mm_setzero_si128(), c1 = _mm_setzero_si128(), c2 = _mm_setzero_si128();
            alignas(16) uint8_t rb[16], gb[16], bb[16];
            for (; i + 16 <= pixels; i += 16, dp += 48) {
                __m128i r = prefix_sum16_sse2(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p0 + i)), c0);
                __m128i g = prefix_sum16_sse2(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p1 + i)), c1);
                __m128i b = prefix_sum16_sse2(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p2 + i)), c2);
                if (use_subgreen) {
                    r = _mm_add_epi8(r, g);
                    b = _mm_add_epi8(b, g);
                }
                _mm_store_si128(reinterpret_cast<__m128i*>(rb), r);
                _mm_store_si128(reinterpret_cast<__m128i*>(gb), g);
                _mm_store_si128(reinterpret_cast<__m128i*>(bb), b);
                for (int k = 0; k < 16; ++k) {
                    dp[k * 3 + 0] = rb[k];
                    dp[k * 3 + 1] = gb[k];
                    dp[k * 3 + 2] = bb[k];
                }
            }
            if (i > 0) {
                prev0 = static_cast<uint8_t>(_mm_extract_epi16(c0, 0));
                prev1 = static_cast<uint8_t>(_mm_extract_epi16(c1, 0));
                prev2 = static_cast<uint8_t>(_mm_extract_epi16(c2, 0));
            }
#endif
            if (use_subgreen) {
                for (; i < pixels; ++i, dp += 3) {
                    prev0 = static_cast<uint8_t>(prev0 + p0[i]);
                    prev1 = static_cast<uint8_t>(prev1 + p1[i]);
                    prev2 = static_cast<uint8_t>(prev2 + p2[i]);
                    dp[0] = static_cast<uint8_t>(prev0 + prev1);
                    dp[1] = prev1;
                    dp[2] = static_cast<uint8_t>(prev2 + prev1);
                }
            } else {
                for (; i < pixels; ++i, dp += 3) {
                    prev0 = static_cast<uint8_t>(prev0 + p0[i]);
                    prev1 = static_cast<uint8_t>(prev1 + p1[i]);
                    prev2 = static_cast<uint8_t>(prev2 + p2[i]);
                    dp[0] = prev0;
                    dp[1] = prev1;
                    dp[2] = prev2;
                }
            }
        }
    }
    if (tail > 0) {
        std::memcpy(dst + aligned, planes + aligned, tail);
    }
    return true;
}

// Lossless uncompressed BMP 24/32-bit header-preserving planar delta + adaptive SubGreen
inline MediaFilterResult bmp_delta_encode(const uint8_t* data, size_t len) {
    MediaFilterResult res;
    if (!data || len < 54 + 16384 || data[0] != 'B' || data[1] != 'M') return res;
    uint32_t pixel_off = read_le32(data + 10);
    uint32_t dib_sz = read_le32(data + 14);
    if (dib_sz < 40 || pixel_off < 54 || pixel_off >= len) return res;
    uint16_t bpp = read_le16(data + 28);
    uint32_t comp = read_le32(data + 30);
    uint32_t bf_size = read_le32(data + 2);
    if (bf_size != len || comp != 0 || (bpp != 24 && bpp != 32)) return res;
    size_t pixel_bytes = len - pixel_off;
    if (pixel_bytes < 16384) return res;

    uint8_t ch = static_cast<uint8_t>(bpp / 8);
    size_t pixels = pixel_bytes / ch;
    size_t aligned = pixels * ch;
    size_t tail = pixel_bytes - aligned;

    const uint8_t* src = data + pixel_off;
    bool use_subgreen = false;
    {
        size_t probe_px = std::min<size_t>(pixels, 16384);
        uint64_t plain_sum = 0, sg_sum = 0;
        for (size_t i = 1; i < probe_px; ++i) {
            const uint8_t* cur = src + i * ch;
            const uint8_t* prv = cur - ch;
            plain_sum += static_cast<uint64_t>(
                std::abs(static_cast<int>(cur[0]) - static_cast<int>(prv[0])) +
                std::abs(static_cast<int>(cur[2]) - static_cast<int>(prv[2])));
            uint8_t sg0_c = static_cast<uint8_t>(cur[0] - cur[1]);
            uint8_t sg0_p = static_cast<uint8_t>(prv[0] - prv[1]);
            uint8_t sg2_c = static_cast<uint8_t>(cur[2] - cur[1]);
            uint8_t sg2_p = static_cast<uint8_t>(prv[2] - prv[1]);
            sg_sum += static_cast<uint64_t>(
                std::abs(static_cast<int>(sg0_c) - static_cast<int>(sg0_p)) +
                std::abs(static_cast<int>(sg2_c) - static_cast<int>(sg2_p)));
        }
        use_subgreen = (sg_sum * 100ULL < plain_sum * 95ULL);
    }

    // Container: [4B "PBMP"][8B orig_len][4B pixel_off][1B ch|subgreen_flag][header][planar delta][tail]
    res.data.resize(17 + len);
    uint8_t* out = res.data.data();
    std::memcpy(out, "PBMP", 4);
    write_le64(out + 4, static_cast<uint64_t>(len));
    std::memcpy(out + 12, &pixel_off, 4);
    out[16] = ch | (use_subgreen ? 0x80u : 0x00u);
    std::memcpy(out + 17, data, pixel_off);

    uint8_t* planes = out + 17 + pixel_off;
    for (uint8_t c = 0; c < ch; ++c) {
        uint8_t* dst = planes + static_cast<size_t>(c) * pixels;
        uint8_t prev = 0;
        if (use_subgreen && (c == 0 || c == 2)) {
            for (size_t i = 0; i < pixels; ++i) {
                uint8_t v = static_cast<uint8_t>(src[i * ch + c] - src[i * ch + 1]);
                dst[i] = static_cast<uint8_t>(v - prev);
                prev = v;
            }
        } else {
            for (size_t i = 0; i < pixels; ++i) {
                uint8_t v = src[i * ch + c];
                dst[i] = static_cast<uint8_t>(v - prev);
                prev = v;
            }
        }
    }
    if (tail > 0) {
        std::memcpy(planes + aligned, src + aligned, tail);
    }
    res.applied = true;
    return res;
}

inline bool bmp_delta_decode(const uint8_t* src, size_t len, ByteVec& out_vec) {
    if (!src || len < 17 || std::memcmp(src, "PBMP", 4) != 0) return false;
    uint64_t orig_len = read_le64(src + 4);
    uint32_t pixel_off = read_le32(src + 12);
    uint8_t raw_ch = src[16];
    bool use_subgreen = (raw_ch & 0x80u) != 0;
    uint8_t ch = raw_ch & 0x7Fu;
    if ((ch != 3 && ch != 4) || orig_len + 17 != len || pixel_off >= orig_len) return false;

    out_vec.resize(static_cast<size_t>(orig_len));
    uint8_t* dst = out_vec.data();
    std::memcpy(dst, src + 17, pixel_off);

    size_t pixel_bytes = static_cast<size_t>(orig_len) - pixel_off;
    size_t pixels = pixel_bytes / ch;
    size_t aligned = pixels * ch;
    size_t tail = pixel_bytes - aligned;
    const uint8_t* planes = src + 17 + pixel_off;
    uint8_t* pix_dst = dst + pixel_off;

    if (ch == 4) {
        const uint8_t* p0 = planes;
        const uint8_t* p1 = planes + pixels;
        const uint8_t* p2 = planes + 2 * pixels;
        const uint8_t* p3 = planes + 3 * pixels;
        uint8_t prev0 = 0, prev1 = 0, prev2 = 0, prev3 = 0;
        uint8_t* dp = pix_dst;
        size_t i = 0;
#ifdef __SSE2__
        auto prefix_sum16_sse2 = [](__m128i x, __m128i& carry) -> __m128i {
            x = _mm_add_epi8(x, _mm_slli_si128(x, 1));
            x = _mm_add_epi8(x, _mm_slli_si128(x, 2));
            x = _mm_add_epi8(x, _mm_slli_si128(x, 4));
            x = _mm_add_epi8(x, _mm_slli_si128(x, 8));
            x = _mm_add_epi8(x, carry);
            uint8_t last = static_cast<uint8_t>(_mm_extract_epi16(x, 7) >> 8);
            carry = _mm_set1_epi8(static_cast<char>(last));
            return x;
        };
        __m128i c0 = _mm_setzero_si128(), c1 = _mm_setzero_si128(), c2 = _mm_setzero_si128(), c3 = _mm_setzero_si128();
        for (; i + 16 <= pixels; i += 16, dp += 64) {
            __m128i r = prefix_sum16_sse2(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p0 + i)), c0);
            __m128i g = prefix_sum16_sse2(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p1 + i)), c1);
            __m128i b = prefix_sum16_sse2(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p2 + i)), c2);
            __m128i a = prefix_sum16_sse2(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p3 + i)), c3);
            if (use_subgreen) {
                r = _mm_add_epi8(r, g);
                b = _mm_add_epi8(b, g);
            }
            __m128i rg_lo = _mm_unpacklo_epi8(r, g);
            __m128i rg_hi = _mm_unpackhi_epi8(r, g);
            __m128i ba_lo = _mm_unpacklo_epi8(b, a);
            __m128i ba_hi = _mm_unpackhi_epi8(b, a);
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + 0),  _mm_unpacklo_epi16(rg_lo, ba_lo));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + 16), _mm_unpackhi_epi16(rg_lo, ba_lo));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + 32), _mm_unpacklo_epi16(rg_hi, ba_hi));
            _mm_storeu_si128(reinterpret_cast<__m128i*>(dp + 48), _mm_unpackhi_epi16(rg_hi, ba_hi));
        }
        if (i > 0) {
            prev0 = static_cast<uint8_t>(_mm_extract_epi16(c0, 0));
            prev1 = static_cast<uint8_t>(_mm_extract_epi16(c1, 0));
            prev2 = static_cast<uint8_t>(_mm_extract_epi16(c2, 0));
            prev3 = static_cast<uint8_t>(_mm_extract_epi16(c3, 0));
        }
#endif
        for (; i < pixels; ++i, dp += 4) {
            prev0 = static_cast<uint8_t>(prev0 + p0[i]);
            prev1 = static_cast<uint8_t>(prev1 + p1[i]);
            prev2 = static_cast<uint8_t>(prev2 + p2[i]);
            prev3 = static_cast<uint8_t>(prev3 + p3[i]);
            if (use_subgreen) {
                dp[0] = static_cast<uint8_t>(prev0 + prev1);
                dp[1] = prev1;
                dp[2] = static_cast<uint8_t>(prev2 + prev1);
                dp[3] = prev3;
            } else {
                dp[0] = prev0;
                dp[1] = prev1;
                dp[2] = prev2;
                dp[3] = prev3;
            }
        }
    } else {
        const uint8_t* p0 = planes;
        const uint8_t* p1 = planes + pixels;
        const uint8_t* p2 = planes + 2 * pixels;
        uint8_t prev0 = 0, prev1 = 0, prev2 = 0;
        uint8_t* dp = pix_dst;
        size_t i = 0;
#ifdef __SSE2__
        auto prefix_sum16_sse2 = [](__m128i x, __m128i& carry) -> __m128i {
            x = _mm_add_epi8(x, _mm_slli_si128(x, 1));
            x = _mm_add_epi8(x, _mm_slli_si128(x, 2));
            x = _mm_add_epi8(x, _mm_slli_si128(x, 4));
            x = _mm_add_epi8(x, _mm_slli_si128(x, 8));
            x = _mm_add_epi8(x, carry);
            uint8_t last = static_cast<uint8_t>(_mm_extract_epi16(x, 7) >> 8);
            carry = _mm_set1_epi8(static_cast<char>(last));
            return x;
        };
        __m128i c0 = _mm_setzero_si128(), c1 = _mm_setzero_si128(), c2 = _mm_setzero_si128();
        alignas(16) uint8_t rb[16], gb[16], bb[16];
        for (; i + 16 <= pixels; i += 16, dp += 48) {
            __m128i r = prefix_sum16_sse2(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p0 + i)), c0);
            __m128i g = prefix_sum16_sse2(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p1 + i)), c1);
            __m128i b = prefix_sum16_sse2(_mm_loadu_si128(reinterpret_cast<const __m128i*>(p2 + i)), c2);
            if (use_subgreen) {
                r = _mm_add_epi8(r, g);
                b = _mm_add_epi8(b, g);
            }
            _mm_store_si128(reinterpret_cast<__m128i*>(rb), r);
            _mm_store_si128(reinterpret_cast<__m128i*>(gb), g);
            _mm_store_si128(reinterpret_cast<__m128i*>(bb), b);
            for (int k = 0; k < 16; ++k) {
                dp[k * 3 + 0] = rb[k];
                dp[k * 3 + 1] = gb[k];
                dp[k * 3 + 2] = bb[k];
            }
        }
        if (i > 0) {
            prev0 = static_cast<uint8_t>(_mm_extract_epi16(c0, 0));
            prev1 = static_cast<uint8_t>(_mm_extract_epi16(c1, 0));
            prev2 = static_cast<uint8_t>(_mm_extract_epi16(c2, 0));
        }
#endif
        if (use_subgreen) {
            for (; i < pixels; ++i, dp += 3) {
                prev0 = static_cast<uint8_t>(prev0 + p0[i]);
                prev1 = static_cast<uint8_t>(prev1 + p1[i]);
                prev2 = static_cast<uint8_t>(prev2 + p2[i]);
                dp[0] = static_cast<uint8_t>(prev0 + prev1);
                dp[1] = prev1;
                dp[2] = static_cast<uint8_t>(prev2 + prev1);
            }
        } else {
            for (; i < pixels; ++i, dp += 3) {
                prev0 = static_cast<uint8_t>(prev0 + p0[i]);
                prev1 = static_cast<uint8_t>(prev1 + p1[i]);
                prev2 = static_cast<uint8_t>(prev2 + p2[i]);
                dp[0] = prev0;
                dp[1] = prev1;
                dp[2] = prev2;
            }
        }
    }
    if (tail > 0) {
        std::memcpy(pix_dst + aligned, planes + aligned, tail);
    }
    return true;
}

// Multi-entry media precomp ("PMED"): scans concatenated WAV/BMP entries in BUCKET_STRIDE
inline MediaFilterResult media_multi_encode(const uint8_t* data, size_t len) {
    MediaFilterResult res;
    if (!data || len < 16384) return res;

    auto ensure_header = [&]() {
        if (!res.data.empty()) return;
        res.data.reserve(len + 1024);
        res.data.insert(res.data.end(), {'P', 'M', 'E', 'D'});
        uint8_t len_buf[8];
        write_le64(len_buf, static_cast<uint64_t>(len));
        res.data.insert(res.data.end(), len_buf, len_buf + 8);
    };

    auto emit_rec = [&](uint8_t kind, const uint8_t* ptr, size_t rlen) {
        ensure_header();
        res.data.push_back(kind);
        uint32_t rl32 = static_cast<uint32_t>(rlen);
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&rl32);
        res.data.insert(res.data.end(), p, p + 4);
        res.data.insert(res.data.end(), ptr, ptr + rlen);
    };

    size_t pos = 0, raw_start = 0;
    bool any_applied = false;
    while (pos < len) {
        if (pos + 44 + 16384 <= len && std::memcmp(data + pos, "RIFF", 4) == 0 && std::memcmp(data + pos + 8, "WAVE", 4) == 0) {
            uint32_t rsz = read_le32(data + pos + 4);
            size_t total_wav = 8ULL + rsz;
            if (total_wav >= 44 + 16384 && pos + total_wav <= len) {
                auto pcm = pcm16_delta_encode(data + pos, total_wav);
                if (pcm.applied) {
                    if (pos > raw_start) emit_rec(0, data + raw_start, pos - raw_start);
                    emit_rec(1, pcm.data.data(), pcm.data.size());
                    any_applied = true;
                    pos += total_wav;
                    raw_start = pos;
                    continue;
                }
            }
        } else if (pos + 54 + 16384 <= len && data[pos] == 'B' && data[pos + 1] == 'M') {
            uint32_t bsz = read_le32(data + pos + 2);
            if (bsz >= 54 + 16384 && pos + bsz <= len) {
                auto bmp = bmp_delta_encode(data + pos, bsz);
                if (bmp.applied) {
                    if (pos > raw_start) emit_rec(0, data + raw_start, pos - raw_start);
                    emit_rec(2, bmp.data.data(), bmp.data.size());
                    any_applied = true;
                    pos += bsz;
                    raw_start = pos;
                    continue;
                }
            }
        }
        pos++;
    }
    if (!any_applied) {
        res.data.clear();
        return res;
    }
    if (len > raw_start) emit_rec(0, data + raw_start, len - raw_start);
    res.applied = true;
    return res;
}

inline bool media_multi_decode(const uint8_t* src, size_t len, ByteVec& out_vec) {
    if (!src || len < 12 || std::memcmp(src, "PMED", 4) != 0) return false;
    uint64_t orig_len = read_le64(src + 4);
    out_vec.clear();
    out_vec.reserve(static_cast<size_t>(orig_len));
    size_t pos = 12;
    while (pos < len) {
        if (pos + 5 > len) return false;
        uint8_t kind = src[pos++];
        uint32_t rlen = read_le32(src + pos);
        pos += 4;
        if (pos + rlen > len) return false;
        if (kind == 0) {
            out_vec.insert(out_vec.end(), src + pos, src + pos + rlen);
        } else if (kind == 1) {
            ByteVec dec;
            if (!pcm16_delta_decode(src + pos, rlen, dec)) return false;
            out_vec.insert(out_vec.end(), dec.begin(), dec.end());
        } else if (kind == 2) {
            ByteVec dec;
            if (!bmp_delta_decode(src + pos, rlen, dec)) return false;
            out_vec.insert(out_vec.end(), dec.begin(), dec.end());
        } else {
            return false;
        }
        pos += rlen;
    }
    return out_vec.size() == orig_len;
}

// ============================================================================
// Novel Preconditioner 1: Canonical Base64 Stream Preconditioner ("PB64")
// Detects contiguous canonical Base64 runs (>= 512 chars, multiple of 4, non-uniform),
// decodes them inline so BWT/LRM compress embedded sourceMaps/WASM/assets directly,
// and stores a compact LEB128 delta-offset patch table for 100% lossless round-trip.
// ============================================================================
struct B64PrecondResult {
    bool applied = false;
    uint64_t orig_size = 0;
    ByteVec transformed;
    ByteVec patch_meta;
};

inline constexpr std::array<int8_t, 256> make_b64_lut() {
    std::array<int8_t, 256> t{};
    for (int i = 0; i < 256; ++i) t[i] = -1;
    for (int c = 'A'; c <= 'Z'; ++c) t[c] = static_cast<int8_t>(c - 'A');
    for (int c = 'a'; c <= 'z'; ++c) t[c] = static_cast<int8_t>(c - 'a' + 26);
    for (int c = '0'; c <= '9'; ++c) t[c] = static_cast<int8_t>(c - '0' + 52);
    t['+'] = 62;
    t['/'] = 63;
    return t;
}

inline int b64_char_val(uint8_t c) {
    static constexpr std::array<int8_t, 256> kB64LUT = make_b64_lut();
    return kB64LUT[c];
}

inline bool b64_decode_canonical_span(const uint8_t* src, size_t n, ByteVec& out) {
    static constexpr std::array<int8_t, 256> kB64LUT = make_b64_lut();
    if (n < 512 || (n & 3u) != 0) return false;
    size_t pad = 0;
    if (src[n - 1] == '=') {
        ++pad;
        if (src[n - 2] == '=') ++pad;
    }
    size_t out_len = (n / 4) * 3 - pad;
    out.resize(out_len);
    uint8_t* dst = out.data();
    size_t i = 0;
    size_t di = 0;
    const size_t body_end = n - 4;
    for (; i < body_end; i += 4, di += 3) {
        int a = kB64LUT[src[i]];
        int b = kB64LUT[src[i + 1]];
        int c = kB64LUT[src[i + 2]];
        int d = kB64LUT[src[i + 3]];
        if ((a | b | c | d) < 0) return false;
        uint32_t v = (static_cast<uint32_t>(a) << 18) | (static_cast<uint32_t>(b) << 12) |
                     (static_cast<uint32_t>(c) << 6) | static_cast<uint32_t>(d);
        dst[di] = static_cast<uint8_t>((v >> 16) & 0xFF);
        dst[di + 1] = static_cast<uint8_t>((v >> 8) & 0xFF);
        dst[di + 2] = static_cast<uint8_t>(v & 0xFF);
    }
    {
        int a = kB64LUT[src[i]];
        int b = kB64LUT[src[i + 1]];
        if ((a | b) < 0) return false;
        int c = (src[i + 2] == '=') ? 0 : kB64LUT[src[i + 2]];
        int d = (src[i + 3] == '=') ? 0 : kB64LUT[src[i + 3]];
        if ((c | d) < 0) return false;
        if (src[i + 2] == '=' && src[i + 3] != '=') return false;
        uint32_t v = (static_cast<uint32_t>(a) << 18) | (static_cast<uint32_t>(b) << 12) |
                     (static_cast<uint32_t>(c) << 6) | static_cast<uint32_t>(d);
        if (di < out_len) dst[di++] = static_cast<uint8_t>((v >> 16) & 0xFF);
        if (di < out_len) dst[di++] = static_cast<uint8_t>((v >> 8) & 0xFF);
        if (di < out_len) dst[di++] = static_cast<uint8_t>(v & 0xFF);
    }
    if (pad == 1 && (kB64LUT[src[n - 2]] & 0x03) != 0) return false;
    if (pad == 2 && (kB64LUT[src[n - 3]] & 0x0F) != 0) return false;
    return di == out_len;
}

inline void b64_encode_canonical_to_ptr(const uint8_t* src, size_t n, uint8_t* dst) {
    static constexpr char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t i = 0;
    auto pack4 = [&](uint32_t v, uint8_t* p) {
        uint32_t out4 = static_cast<uint32_t>(static_cast<uint8_t>(tbl[(v >> 18) & 63])) |
                        (static_cast<uint32_t>(static_cast<uint8_t>(tbl[(v >> 12) & 63])) << 8) |
                        (static_cast<uint32_t>(static_cast<uint8_t>(tbl[(v >> 6) & 63])) << 16) |
                        (static_cast<uint32_t>(static_cast<uint8_t>(tbl[v & 63])) << 24);
        std::memcpy(p, &out4, 4);
    };
    for (; i + 12 <= n; i += 12, dst += 16) {
        uint32_t v0 = (static_cast<uint32_t>(src[i]) << 16) | (static_cast<uint32_t>(src[i + 1]) << 8) | src[i + 2];
        uint32_t v1 = (static_cast<uint32_t>(src[i + 3]) << 16) | (static_cast<uint32_t>(src[i + 4]) << 8) | src[i + 5];
        uint32_t v2 = (static_cast<uint32_t>(src[i + 6]) << 16) | (static_cast<uint32_t>(src[i + 7]) << 8) | src[i + 8];
        uint32_t v3 = (static_cast<uint32_t>(src[i + 9]) << 16) | (static_cast<uint32_t>(src[i + 10]) << 8) | src[i + 11];
        pack4(v0, dst);
        pack4(v1, dst + 4);
        pack4(v2, dst + 8);
        pack4(v3, dst + 12);
    }
    for (; i + 3 <= n; i += 3, dst += 4) {
        uint32_t v = (static_cast<uint32_t>(src[i]) << 16) |
                     (static_cast<uint32_t>(src[i + 1]) << 8) |
                     static_cast<uint32_t>(src[i + 2]);
        pack4(v, dst);
    }
    size_t rem = n - i;
    if (rem == 1) {
        uint32_t v = static_cast<uint32_t>(src[i]) << 16;
        dst[0] = static_cast<uint8_t>(tbl[(v >> 18) & 63]);
        dst[1] = static_cast<uint8_t>(tbl[(v >> 12) & 63]);
        dst[2] = '=';
        dst[3] = '=';
    } else if (rem == 2) {
        uint32_t v = (static_cast<uint32_t>(src[i]) << 16) | (static_cast<uint32_t>(src[i + 1]) << 8);
        dst[0] = static_cast<uint8_t>(tbl[(v >> 18) & 63]);
        dst[1] = static_cast<uint8_t>(tbl[(v >> 12) & 63]);
        dst[2] = static_cast<uint8_t>(tbl[(v >> 6) & 63]);
        dst[3] = '=';
    }
}

inline void b64_encode_canonical_span(const uint8_t* src, size_t n, ByteVec& out) {
    const size_t enc_len = ((n + 2) / 3) * 4;
    const size_t old_sz = out.size();
    out.resize(old_sz + enc_len);
    b64_encode_canonical_to_ptr(src, n, out.data() + old_sz);
}

inline B64PrecondResult b64_precond_encode(const uint8_t* data, size_t len) {
    B64PrecondResult res;
    res.orig_size = len;
    if (!data || len < 65536) return res;

    struct B64Span {
        size_t src_off;
        size_t src_len;
        ByteVec dec;
    };
    std::vector<B64Span> spans;
    size_t raw_saved = 0;
    ByteVec dec;

    size_t min_pos = 0;
    size_t probe = 255;
    while (probe < len) {
        if (b64_char_val(data[probe]) < 0) {
            if (data[probe] != '=') min_pos = probe + 1;
            probe += 256;
            continue;
        }
        size_t pos = probe;
        while (pos > min_pos && b64_char_val(data[pos - 1]) >= 0) --pos;
        size_t run = probe + 1;
        while (run < len && b64_char_val(data[run]) >= 0) ++run;
        if (run < len && data[run] == '=') {
            ++run;
            if (run < len && data[run] == '=') ++run;
        }
        size_t rlen = run - pos;
        bool left_ok = (pos == 0 || (b64_char_val(data[pos - 1]) < 0 && data[pos - 1] != '='));
        bool right_ok = (run == len || b64_char_val(data[run]) < 0);
        if (left_ok && right_ok && rlen >= 512 && (rlen & 3u) == 0 &&
            b64_decode_canonical_span(data + pos, rlen, dec)) {
            bool varied = false;
            uint8_t first = dec[0];
            for (size_t k = 1; k < std::min<size_t>(dec.size(), 64); ++k) {
                if (dec[k] != first) { varied = true; break; }
            }
            if (varied) {
                raw_saved += (rlen - dec.size());
                spans.push_back(B64Span{pos, rlen, std::move(dec)});
                dec = ByteVec();
            }
        }
        min_pos = run;
        probe = run + 255;
    }

    if (spans.empty() || raw_saved < 65536) {
        return res;
    }

    // Encode patch_meta as [4B num_patches][LEB128 delta_off, LEB128 dec_len]...
    uint32_t np = static_cast<uint32_t>(spans.size());
    res.patch_meta.resize(4);
    std::memcpy(res.patch_meta.data(), &np, 4);
    size_t raw_cursor = 0;
    for (const auto& sp : spans) {
        write_leb128(res.patch_meta, static_cast<uint64_t>(sp.src_off - raw_cursor));
        write_leb128(res.patch_meta, static_cast<uint64_t>(sp.dec.size()));
        raw_cursor = sp.src_off + sp.src_len;
    }
    if (res.patch_meta.size() * 2 >= raw_saved) {
        ByteVec().swap(res.patch_meta);
        return res;
    }

    res.transformed.reserve(len - raw_saved);
    size_t raw_start = 0;
    for (auto& sp : spans) {
        if (sp.src_off > raw_start) {
            res.transformed.insert(res.transformed.end(), data + raw_start, data + sp.src_off);
        }
        res.transformed.insert(res.transformed.end(), sp.dec.begin(), sp.dec.end());
        raw_start = sp.src_off + sp.src_len;
        ByteVec().swap(sp.dec);
    }
    if (len > raw_start) {
        res.transformed.insert(res.transformed.end(), data + raw_start, data + len);
    }
    res.applied = true;
    return res;
}

inline bool b64_precond_decode(const uint8_t* tr, size_t tr_len,
                               const uint8_t* patch_meta, size_t pm_len,
                               uint64_t orig_size, ByteVec& out) {
    if (!patch_meta || pm_len < 4) return false;
    uint32_t np = read_le32(patch_meta);
    size_t pm_pos = 4;
    out.resize(static_cast<size_t>(orig_size));
    uint8_t* dst = out.data();
    const uint8_t* const dst_end = dst + static_cast<size_t>(orig_size);
    size_t cur = 0;
    for (uint32_t i = 0; i < np; ++i) {
        uint64_t delta = 0, dlen = 0;
        if (!read_leb128(patch_meta, pm_len, pm_pos, delta)) return false;
        if (!read_leb128(patch_meta, pm_len, pm_pos, dlen)) return false;
        size_t off = cur + static_cast<size_t>(delta);
        if (off > tr_len || dlen > tr_len - off) return false;
        if (off > cur) {
            size_t gap = off - cur;
            if (static_cast<size_t>(dst_end - dst) < gap) return false;
            std::memcpy(dst, tr + cur, gap);
            dst += gap;
        }
        size_t enc_len = ((static_cast<size_t>(dlen) + 2) / 3) * 4;
        if (static_cast<size_t>(dst_end - dst) < enc_len) return false;
        b64_encode_canonical_to_ptr(tr + off, static_cast<size_t>(dlen), dst);
        dst += enc_len;
        cur = off + static_cast<size_t>(dlen);
    }
    if (pm_pos != pm_len) return false;
    if (cur < tr_len) {
        size_t rem = tr_len - cur;
        if (static_cast<size_t>(dst_end - dst) != rem) return false;
        std::memcpy(dst, tr + cur, rem);
        dst += rem;
    }
    return dst == dst_end;
}

// ============================================================================
// Novel Preconditioner 2: Fat Mach-O __DWARF Section Pairing ("PMFD")
// Scans a binary stream for 0xCAFEBABE Fat Mach-O binaries with >= 2 64-bit LE
// slices and pairs matching __DWARF sections adjacently so LZMA2/LRM exploits
// cross-architecture debug correlation, while keeping __TEXT/__DATA intact for BCJ.
// ============================================================================
struct FatDwarfResult {
    bool applied = false;
    uint64_t orig_size = 0;
    ByteVec data;
};

inline FatDwarfResult fat_dwarf_pair_encode(const uint8_t* data, size_t len) {
    FatDwarfResult res;
    res.orig_size = len;
    if (!data || len < 1024 * 1024) return res;

    struct SecSpan {
        uint64_t group_id; // hash of (file_idx, secname)
        uint64_t abs_off;
        uint64_t sz;
    };
    std::vector<SecSpan> all_paired;

    size_t pos = 0;
    uint32_t file_idx = 0;
    while (pos + 64 <= len) {
        const void* hit = std::memchr(data + pos, 0xCA, (len - 64) - pos + 1);
        if (!hit) break;
        size_t off0 = static_cast<size_t>(static_cast<const uint8_t*>(hit) - data);
        if (data[off0 + 1] == 0xFE && data[off0 + 2] == 0xBA && data[off0 + 3] == 0xBE) {
            uint32_t nfat = read_be32(data + off0 + 4);
            if (nfat >= 2 && nfat <= 8 && off0 + 8 + static_cast<size_t>(nfat) * 20 <= len) {
                struct Slice { uint64_t off, sz; };
                std::vector<Slice> slices;
                bool ok = true;
                uint64_t max_end = off0 + 8 + static_cast<uint64_t>(nfat) * 20;
                for (uint32_t si = 0; si < nfat; ++si) {
                    uint32_t soff = read_be32(data + off0 + 8 + si * 20 + 8);
                    uint32_t ssz = read_be32(data + off0 + 8 + si * 20 + 12);
                    if (ssz < 64 || off0 + static_cast<uint64_t>(soff) + ssz > len) { ok = false; break; }
                    const uint8_t* sp = data + off0 + soff;
                    if (sp[0] != 0xCF || sp[1] != 0xFA || sp[2] != 0xED || sp[3] != 0xFE) { ok = false; break; }
                    slices.push_back(Slice{off0 + soff, ssz});
                    if (off0 + static_cast<uint64_t>(soff) + ssz > max_end) {
                        max_end = off0 + static_cast<uint64_t>(soff) + ssz;
                    }
                }
                if (ok) {
                    struct LocalSec { std::string name; uint64_t abs_off, sz; };
                    std::vector<LocalSec> local_secs;
                    for (const auto& sl : slices) {
                        uint32_t ncmds = read_le32(data + sl.off + 16);
                        uint32_t sizeofcmds = read_le32(data + sl.off + 20);
                        if (ncmds > 4096 || 32ULL + sizeofcmds > sl.sz) continue;
                        uint64_t cmd_off = sl.off + 32;
                        uint64_t cmd_end = cmd_off + sizeofcmds;
                        for (uint32_t ci = 0; ci < ncmds && cmd_off + 8 <= cmd_end; ++ci) {
                            uint32_t cmd = read_le32(data + cmd_off);
                            uint32_t cmdsize = read_le32(data + cmd_off + 4);
                            if (cmdsize < 8 || cmd_off + cmdsize > cmd_end) break;
                            if (cmd == 0x19u && cmdsize >= 72 &&
                                std::memcmp(data + cmd_off + 8, "__DWARF\0", 8) == 0) {
                                uint32_t nsects = read_le32(data + cmd_off + 64);
                                if (72ULL + static_cast<uint64_t>(nsects) * 80ULL <= cmdsize) {
                                    for (uint32_t k = 0; k < nsects; ++k) {
                                        uint64_t sh = cmd_off + 72 + static_cast<uint64_t>(k) * 80;
                                        uint64_t sec_sz = read_le64(data + sh + 40);
                                        uint32_t sec_off = read_le32(data + sh + 48);
                                        if (sec_sz >= 4096 && sec_off >= 32 + sizeofcmds &&
                                            static_cast<uint64_t>(sec_off) + sec_sz <= sl.sz) {
                                            char sn[17] = {0};
                                            std::memcpy(sn, data + sh, 16);
                                            local_secs.push_back(LocalSec{std::string(sn), sl.off + sec_off, sec_sz});
                                        }
                                    }
                                }
                            }
                            cmd_off += cmdsize;
                        }
                    }
                    // Keep only section names that appear >= 2 times in this Fat Mach-O
                    std::unordered_map<std::string, std::vector<LocalSec>> by_name;
                    for (const auto& ls : local_secs) by_name[ls.name].push_back(ls);
                    for (const auto& kv : by_name) {
                        if (kv.second.size() >= 2) {
                            uint64_t gid = (static_cast<uint64_t>(file_idx) << 32) ^
                                           hash_bytes(reinterpret_cast<const uint8_t*>(kv.first.data()), kv.first.size());
                            for (const auto& ls : kv.second) {
                                all_paired.push_back(SecSpan{gid, ls.abs_off, ls.sz});
                            }
                        }
                    }
                    ++file_idx;
                    pos = static_cast<size_t>(max_end);
                    continue;
                }
            }
        }
        pos = off0 + 1;
    }

    if (all_paired.size() < 2) return res;

    // Sort by abs_off to verify strictly non-overlapping
    std::vector<SecSpan> by_off = all_paired;
    std::sort(by_off.begin(), by_off.end(), [](const SecSpan& a, const SecSpan& b) { return a.abs_off < b.abs_off; });
    for (size_t i = 1; i < by_off.size(); ++i) {
        if (by_off[i].abs_off < by_off[i - 1].abs_off + by_off[i - 1].sz) return res;
    }

    // Group paired spans by group_id (keeping deterministic order), and emit gaps first
    std::stable_sort(all_paired.begin(), all_paired.end(), [](const SecSpan& a, const SecSpan& b) {
        return a.group_id < b.group_id;
    });

    struct OutSpan { uint64_t off, sz; };
    std::vector<OutSpan> out_spans;
    uint64_t cur = 0;
    for (const auto& p : by_off) {
        if (p.abs_off > cur) out_spans.push_back(OutSpan{cur, p.abs_off - cur});
        cur = p.abs_off + p.sz;
    }
    if (cur < len) out_spans.push_back(OutSpan{cur, len - cur});
    for (const auto& p : all_paired) out_spans.push_back(OutSpan{p.abs_off, p.sz});

    uint32_t n_spans = static_cast<uint32_t>(out_spans.size());
    res.data.resize(16 + static_cast<size_t>(n_spans) * 16 + len);
    uint8_t* dst = res.data.data();
    std::memcpy(dst, "PMFD", 4);
    write_le64(dst + 4, static_cast<uint64_t>(len));
    std::memcpy(dst + 12, &n_spans, 4);
    size_t hdr_off = 16;
    size_t pay_off = 16 + static_cast<size_t>(n_spans) * 16;
    for (const auto& sp : out_spans) {
        write_le64(dst + hdr_off, sp.off);
        write_le64(dst + hdr_off + 8, sp.sz);
        hdr_off += 16;
        std::memcpy(dst + pay_off, data + sp.off, static_cast<size_t>(sp.sz));
        pay_off += static_cast<size_t>(sp.sz);
    }
    res.applied = true;
    return res;
}

inline bool fat_dwarf_pair_decode(const uint8_t* src, size_t len, ByteVec& out) {
    if (!src || len < 16 || std::memcmp(src, "PMFD", 4) != 0) return false;
    uint64_t orig_u64 = read_le64(src + 4);
    uint32_t n_spans = read_le32(src + 12);
    size_t hdr_sz = 16 + static_cast<size_t>(n_spans) * 16;
    if (hdr_sz > len || hdr_sz + orig_u64 != len) return false;
    out.resize(static_cast<size_t>(orig_u64));
    size_t pos = hdr_sz;
    for (uint32_t i = 0; i < n_spans; ++i) {
        uint64_t off = read_le64(src + 16 + static_cast<size_t>(i) * 16);
        uint64_t sz = read_le64(src + 16 + static_cast<size_t>(i) * 16 + 8);
        if (pos + sz > len || off > orig_u64 || sz > orig_u64 - off) return false;
        std::memcpy(out.data() + off, src + pos, static_cast<size_t>(sz));
        pos += static_cast<size_t>(sz);
    }
    return pos == len;
}

// ============================================================================
// Novel Preconditioner 3: Stream-Level Reversible JSON Unescaper ("PJSN")
// Scans text streams for balanced JSON objects >= 4 KiB containing escaped
// strings (\n, \r, \t, \", \\), unescapes them to raw newlines/tabs/etc. using
// unused control bytes for \" and \\, restoring source-code alignment for LRM/BWT.
// ============================================================================
struct JsnStreamResult {
    bool applied = false;
    uint64_t orig_size = 0;
    ByteVec transformed;
    ByteVec patch_meta;
};

inline JsnStreamResult jsn_stream_encode(const uint8_t* d, size_t n) {
    JsnStreamResult res;
    res.orig_size = n;
    if (!d || n < 20480) return res;

    struct JsnFound {
        size_t src_start;
        size_t src_end;
        uint32_t tr_len;
        uint8_t sym_qt;
        uint8_t sym_bs;
    };
    std::vector<JsnFound> found;
    size_t pos = 0;
    size_t total_saved = 0;

    while (pos + 4096 <= n) {
        const void* hit = std::memchr(d + pos, '{', (n - 4096) - pos + 1);
        if (!hit) break;
        pos = static_cast<size_t>(static_cast<const uint8_t*>(hit) - d);
        if (pos + 2 < n &&
            (d[pos + 1] == '"' || d[pos + 1] == '\n' || d[pos + 1] == '\r' || d[pos + 1] == ' ')) {
            size_t limit = std::min(n, pos + 32ULL * 1024 * 1024);
            int depth = 0;
            bool in_str = false;
            bool valid = true;
            bool used[32] = {false};
            size_t hits = 0;
            size_t end_pos = 0;

            for (size_t i = pos; i < limit; ++i) {
                uint8_t c = d[i];
                if (c < 32) used[c] = true;
                if (!in_str) {
                    if (c == '"') in_str = true;
                    else if (c == '{') ++depth;
                    else if (c == '}') {
                        --depth;
                        if (depth == 0) { end_pos = i + 1; break; }
                    }
                } else {
                    if (c < 32) { valid = false; break; }
                    if (c == '\\') {
                        if (i + 1 >= limit) { valid = false; break; }
                        uint8_t nx = d[i + 1];
                        if (nx == 'n' || nx == 'r' || nx == 't' || nx == '"' || nx == '\\') ++hits;
                        ++i;
                    } else if (c == '"') {
                        in_str = false;
                    }
                }
            }

            if (valid && end_pos > pos && end_pos - pos >= 4096 && hits >= 64) {
                uint8_t sym_qt = 0, sym_bs = 0;
                for (int c = 1; c < 32; ++c) {
                    if (c == 9 || c == 10 || c == 13) continue;
                    if (!used[c]) {
                        if (!sym_qt) sym_qt = static_cast<uint8_t>(c);
                        else if (!sym_bs) { sym_bs = static_cast<uint8_t>(c); break; }
                    }
                }
                if (sym_qt && sym_bs) {
                    uint32_t olen = static_cast<uint32_t>(end_pos - pos);
                    uint32_t tlen = olen - static_cast<uint32_t>(hits);
                    found.push_back(JsnFound{pos, end_pos, tlen, sym_qt, sym_bs});
                    total_saved += (olen - tlen);
                    pos = end_pos;
                    continue;
                }
            }
            if (end_pos > pos) { pos = end_pos; continue; }
        }
        ++pos;
    }

    if (found.empty() || total_saved < 16384) {
        return res;
    }

    uint32_t ns = static_cast<uint32_t>(found.size());
    res.patch_meta.resize(4);
    std::memcpy(res.patch_meta.data(), &ns, 4);
    size_t raw_cursor = 0;
    for (const auto& s : found) {
        uint64_t gap = static_cast<uint64_t>(s.src_start - raw_cursor);
        write_leb128(res.patch_meta, gap);
        write_leb128(res.patch_meta, s.tr_len);
        write_leb128(res.patch_meta, static_cast<uint64_t>(s.src_end - s.src_start));
        res.patch_meta.push_back(s.sym_qt);
        res.patch_meta.push_back(s.sym_bs);
        raw_cursor = s.src_end;
    }
    if (res.patch_meta.size() * 2 >= total_saved) {
        ByteVec().swap(res.patch_meta);
        return res;
    }

    res.transformed.reserve(n - total_saved);
    size_t raw_start = 0;
    for (const auto& s : found) {
        if (s.src_start > raw_start) {
            res.transformed.insert(res.transformed.end(), d + raw_start, d + s.src_start);
        }
        bool instr2 = false;
        for (size_t i = s.src_start; i < s.src_end; ) {
            uint8_t c = d[i];
            if (!instr2) {
                if (c == '"') instr2 = true;
                res.transformed.push_back(c);
                ++i;
            } else {
                if (c == '"') { instr2 = false; res.transformed.push_back(c); ++i; }
                else if (c == '\\' && i + 1 < s.src_end) {
                    uint8_t nx = d[i + 1];
                    if (nx == 'n') { res.transformed.push_back(0x0A); i += 2; }
                    else if (nx == 'r') { res.transformed.push_back(0x0D); i += 2; }
                    else if (nx == 't') { res.transformed.push_back(0x09); i += 2; }
                    else if (nx == '"') { res.transformed.push_back(s.sym_qt); i += 2; }
                    else if (nx == '\\') { res.transformed.push_back(s.sym_bs); i += 2; }
                    else { res.transformed.push_back(c); res.transformed.push_back(nx); i += 2; }
                } else { res.transformed.push_back(c); ++i; }
            }
        }
        raw_start = s.src_end;
    }
    if (n > raw_start) {
        res.transformed.insert(res.transformed.end(), d + raw_start, d + n);
    }

    res.applied = true;
    return res;
}

inline bool jsn_stream_decode(const uint8_t* tr, size_t tr_len,
                              const uint8_t* meta, size_t mlen,
                              uint64_t orig_sz, ByteVec& out) {
    if (!meta || mlen < 4) return false;
    uint32_t ns = read_le32(meta);
    size_t mp = 4;
    out.resize(static_cast<size_t>(orig_sz));
    uint8_t* dst = out.data();
    const uint8_t* const dst_end = dst + static_cast<size_t>(orig_sz);
    size_t cur = 0;
    for (uint32_t i = 0; i < ns; ++i) {
        uint64_t delta = 0, tlen = 0, olen = 0;
        if (!read_leb128(meta, mlen, mp, delta) ||
            !read_leb128(meta, mlen, mp, tlen) ||
            !read_leb128(meta, mlen, mp, olen) || mp + 2 > mlen) return false;
        uint8_t sym_qt = meta[mp++], sym_bs = meta[mp++];
        size_t off = cur + static_cast<size_t>(delta);
        if (off > tr_len || tlen > tr_len - off) return false;
        if (off > cur) {
            size_t gap = off - cur;
            if (static_cast<size_t>(dst_end - dst) < gap) return false;
            std::memcpy(dst, tr + cur, gap);
            dst += gap;
        }
        bool instr = false;
        const uint8_t* tp = tr + off;
        for (size_t j = 0; j < tlen; ++j) {
            uint8_t c = tp[j];
            if (!instr) {
                const uint8_t* q = static_cast<const uint8_t*>(
                    std::memchr(tp + j, '"', tlen - j));
                size_t run = q ? static_cast<size_t>(q - (tp + j) + 1) : (tlen - j);
                if (static_cast<size_t>(dst_end - dst) < run) return false;
                std::memcpy(dst, tp + j, run);
                dst += run;
                j += run - 1;
                if (q) instr = true;
            } else {
                if (c == '"') { if (dst >= dst_end) return false; instr = false; *dst++ = '"'; }
                else if (c == 0x0A) { if (dst_end - dst < 2) return false; *dst++ = '\\'; *dst++ = 'n'; }
                else if (c == 0x0D) { if (dst_end - dst < 2) return false; *dst++ = '\\'; *dst++ = 'r'; }
                else if (c == 0x09) { if (dst_end - dst < 2) return false; *dst++ = '\\'; *dst++ = 't'; }
                else if (c == sym_qt) { if (dst_end - dst < 2) return false; *dst++ = '\\'; *dst++ = '"'; }
                else if (c == sym_bs) { if (dst_end - dst < 2) return false; *dst++ = '\\'; *dst++ = '\\'; }
                else { if (dst >= dst_end) return false; *dst++ = c; }
            }
        }
        cur = off + static_cast<size_t>(tlen);
    }
    if (mp != mlen) return false;
    if (cur < tr_len) {
        size_t rem = tr_len - cur;
        if (static_cast<size_t>(dst_end - dst) != rem) return false;
        std::memcpy(dst, tr + cur, rem);
        dst += rem;
    }
    return dst == dst_end;
}

} // namespace prism::precond
