#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>
#include <omp.h>
#include "prism_buf.hpp"
#include "prism_codecs.hpp"

namespace prism::tensor {

enum TensorKind : uint8_t {
    KIND_NONE = 0,
    KIND_BF16 = 1, // 2B/elem -> planes 0 (exp), 1 (sign+mant)
    KIND_F16  = 2, // 2B/elem -> planes 2 (hi), 3 (lo)
    KIND_F32  = 3, // 4B/elem -> planes 4 (exp), 5 (sign+mhi), 6 (mmid), 7 (mlo)
    KIND_Q4_K = 4, // 144B/block -> planes 8 (16B meta), 9 (128B qs)
    KIND_Q6_K = 5, // 210B/block -> planes 10 (82B meta+qh), 11 (128B ql)
    KIND_Q5_K = 6, // 176B/block -> planes 12 (48B meta+qh), 13 (128B qs)
    KIND_Q8_0 = 7, // 34B/block -> planes 14 (2B d), 15 (32B qs)
    KIND_Q4_0 = 8  // 18B/block -> planes 16 (2B d), 17 (16B qs)
};

constexpr int NUM_PLANES = 18;

struct TensorRegion {
    uint64_t offset = 0;
    uint64_t length = 0;
    uint8_t kind = KIND_NONE;
};

inline uint16_t rd_le16(const uint8_t* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return v;
}
inline uint32_t rd_le32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}
inline uint64_t rd_le64(const uint8_t* p) {
    uint64_t v;
    std::memcpy(&v, p, 8);
    return v;
}

inline bool is_tensor_file_header(const uint8_t* data, size_t len) {
    if (!data || len < 64) return false;
    if (std::memcmp(data, "GGUF", 4) == 0) return true;
    if (std::memcmp(data, "\x93NUMPY", 6) == 0) return true;
    uint64_t hdr_len = rd_le64(data);
    if (hdr_len >= 16 && hdr_len <= 16ULL * 1024 * 1024 && 8 + hdr_len < len && data[8] == '{') {
        size_t scan = std::min<size_t>(static_cast<size_t>(hdr_len), 4096);
        std::string_view sv(reinterpret_cast<const char*>(data + 8), scan);
        if (sv.find("\"dtype\"") != std::string_view::npos &&
            sv.find("\"data_offsets\"") != std::string_view::npos) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------------------
// GGUF v2/v3 parser
// ---------------------------------------------------------------------------
inline bool gguf_skip_val(const uint8_t* data, size_t len, size_t& pos, uint32_t vtype, uint64_t* out_u64 = nullptr) {
    auto read_str = [&](std::string* s) -> bool {
        if (pos + 8 > len) return false;
        uint64_t slen = rd_le64(data + pos);
        pos += 8;
        if (slen > len - pos) return false;
        if (s) s->assign(reinterpret_cast<const char*>(data + pos), static_cast<size_t>(slen));
        pos += static_cast<size_t>(slen);
        return true;
    };
    switch (vtype) {
        case 0: case 1: case 7: // u8, i8, bool
            if (pos + 1 > len) return false;
            if (out_u64) *out_u64 = data[pos];
            pos += 1; return true;
        case 2: case 3: // u16, i16
            if (pos + 2 > len) return false;
            if (out_u64) *out_u64 = rd_le16(data + pos);
            pos += 2; return true;
        case 4: case 5: case 6: // u32, i32, f32
            if (pos + 4 > len) return false;
            if (out_u64) *out_u64 = rd_le32(data + pos);
            pos += 4; return true;
        case 10: case 11: case 12: // u64, i64, f64
            if (pos + 8 > len) return false;
            if (out_u64) *out_u64 = rd_le64(data + pos);
            pos += 8; return true;
        case 8: // string
            return read_str(nullptr);
        case 9: { // array
            if (pos + 12 > len) return false;
            uint32_t et = rd_le32(data + pos);
            uint64_t cnt = rd_le64(data + pos + 4);
            pos += 12;
            if (cnt > len) return false;
            for (uint64_t i = 0; i < cnt; ++i) {
                if (!gguf_skip_val(data, len, pos, et, nullptr)) return false;
            }
            return true;
        }
        default:
            return false;
    }
}

inline bool parse_gguf_regions(const uint8_t* data, size_t len, size_t base_off, std::vector<TensorRegion>& out) {
    if (len < 24 || std::memcmp(data, "GGUF", 4) != 0) return false;
    uint32_t ver = rd_le32(data + 4);
    if (ver < 2 || ver > 3) return false;
    uint64_t n_tensors = rd_le64(data + 8);
    uint64_t n_kv = rd_le64(data + 16);
    if (n_tensors > 1000000 || n_kv > 1000000) return false;

    size_t pos = 24;
    uint64_t align = 32;
    for (uint64_t i = 0; i < n_kv; ++i) {
        if (pos + 8 > len) return false;
        uint64_t klen = rd_le64(data + pos);
        pos += 8;
        if (klen > len - pos) return false;
        std::string key(reinterpret_cast<const char*>(data + pos), static_cast<size_t>(klen));
        pos += static_cast<size_t>(klen);
        if (pos + 4 > len) return false;
        uint32_t vt = rd_le32(data + pos);
        pos += 4;
        uint64_t val = 0;
        if (!gguf_skip_val(data, len, pos, vt, &val)) return false;
        if (key == "general.alignment" && (vt == 4 || vt == 10) && val >= 1 && (val & (val - 1)) == 0) {
            align = val;
        }
    }

    struct RawT { uint64_t off; uint64_t sz; uint8_t kind; };
    std::vector<RawT> raws;
    raws.reserve(static_cast<size_t>(n_tensors));
    for (uint64_t i = 0; i < n_tensors; ++i) {
        if (pos + 8 > len) return false;
        uint64_t nlen = rd_le64(data + pos);
        pos += 8;
        if (nlen > len - pos) return false;
        pos += static_cast<size_t>(nlen);
        if (pos + 4 > len) return false;
        uint32_t nd = rd_le32(data + pos);
        pos += 4;
        if (nd > 16 || pos + static_cast<size_t>(nd) * 8 + 12 > len) return false;
        uint64_t nels = 1;
        for (uint32_t d = 0; d < nd; ++d) {
            uint64_t dim = rd_le64(data + pos);
            pos += 8;
            if (dim == 0 || nels > (UINT64_MAX / dim)) return false;
            nels *= dim;
        }
        uint32_t ttype = rd_le32(data + pos);
        uint64_t toff = rd_le64(data + pos + 4);
        pos += 12;

        uint8_t kind = KIND_NONE;
        uint64_t bsz = 0, blen = 1;
        switch (ttype) {
            case 0:  kind = KIND_F32;  bsz = 4;   blen = 1;   break;
            case 1:  kind = KIND_F16;  bsz = 2;   blen = 1;   break;
            case 2:  kind = KIND_Q4_0; bsz = 18;  blen = 32;  break;
            case 8:  kind = KIND_Q8_0; bsz = 34;  blen = 32;  break;
            case 12: kind = KIND_Q4_K; bsz = 144; blen = 256; break;
            case 13: kind = KIND_Q5_K; bsz = 176; blen = 256; break;
            case 14: kind = KIND_Q6_K; bsz = 210; blen = 256; break;
            case 30: kind = KIND_BF16; bsz = 2;   blen = 1;   break;
            default: break;
        }
        if (kind != KIND_NONE && (nels % blen) == 0) {
            uint64_t bytes = (nels / blen) * bsz;
            if (bytes >= 1024) {
                raws.push_back(RawT{toff, bytes, kind});
            }
        }
    }

    uint64_t data_off = ((static_cast<uint64_t>(pos) + align - 1) / align) * align;
    if (data_off >= len) return false;
    std::sort(raws.begin(), raws.end(), [](const RawT& a, const RawT& b) { return a.off < b.off; });

    uint64_t prev_end = data_off;
    for (const auto& r : raws) {
        uint64_t abs_off = data_off + r.off;
        if (abs_off < prev_end || abs_off + r.sz > len) continue;
        out.push_back(TensorRegion{base_off + abs_off, r.sz, r.kind});
        prev_end = abs_off + r.sz;
    }
    return !out.empty();
}

// ---------------------------------------------------------------------------
// NumPy .npy parser
// ---------------------------------------------------------------------------
inline bool parse_npy_regions(const uint8_t* data, size_t len, size_t base_off, std::vector<TensorRegion>& out) {
    if (len < 65536 || std::memcmp(data, "\x93NUMPY", 6) != 0) return false;
    uint8_t maj = data[6];
    size_t hdr_len = 0;
    size_t hdr_off = 0;
    if (maj == 1) {
        if (len < 10) return false;
        hdr_len = rd_le16(data + 8);
        hdr_off = 10;
    } else if (maj == 2 || maj == 3) {
        if (len < 12) return false;
        hdr_len = rd_le32(data + 8);
        hdr_off = 12;
    } else {
        return false;
    }
    if (hdr_off + hdr_len >= len) return false;
    std::string_view hdr(reinterpret_cast<const char*>(data + hdr_off), hdr_len);
    uint8_t kind = KIND_NONE;
    size_t elem_sz = 0;
    if (hdr.find("'<f4'") != std::string_view::npos || hdr.find("\"<f4\"") != std::string_view::npos) {
        kind = KIND_F32; elem_sz = 4;
    } else if (hdr.find("'<f2'") != std::string_view::npos || hdr.find("\"<f2\"") != std::string_view::npos) {
        kind = KIND_F16; elem_sz = 2;
    } else {
        return false;
    }
    size_t data_off = hdr_off + hdr_len;
    size_t rem = ((len - data_off) / elem_sz) * elem_sz;
    if (rem < 32768) return false;
    out.push_back(TensorRegion{base_off + data_off, rem, kind});
    return true;
}

// ---------------------------------------------------------------------------
// Safetensors parser
// ---------------------------------------------------------------------------
inline bool parse_safetensors_regions(const uint8_t* data, size_t len, size_t base_off, std::vector<TensorRegion>& out) {
    if (len < 65536) return false;
    uint64_t hdr_len = rd_le64(data);
    if (hdr_len < 16 || hdr_len > 16ULL * 1024 * 1024 || 8 + hdr_len >= len || data[8] != '{') return false;
    std::string_view hdr(reinterpret_cast<const char*>(data + 8), static_cast<size_t>(hdr_len));
    if (hdr.find("\"dtype\"") == std::string_view::npos || hdr.find("\"data_offsets\"") == std::string_view::npos) {
        return false;
    }

    size_t data_base = 8 + static_cast<size_t>(hdr_len);
    std::vector<TensorRegion> found;
    size_t pos = 0;
    while (pos < hdr.size()) {
        size_t dt_pos = hdr.find("\"dtype\"", pos);
        if (dt_pos == std::string_view::npos) break;
        size_t q1 = hdr.find('"', dt_pos + 7);
        if (q1 == std::string_view::npos) break;
        size_t q2 = hdr.find('"', q1 + 1);
        if (q2 == std::string_view::npos) break;
        std::string_view dtype = hdr.substr(q1 + 1, q2 - q1 - 1);

        size_t do_pos = hdr.find("\"data_offsets\"", q2);
        if (do_pos == std::string_view::npos) break;
        size_t br1 = hdr.find('[', do_pos);
        size_t br2 = (br1 != std::string_view::npos) ? hdr.find(']', br1) : std::string_view::npos;
        if (br1 == std::string_view::npos || br2 == std::string_view::npos) break;
        std::string_view arr = hdr.substr(br1 + 1, br2 - br1 - 1);
        size_t comma = arr.find(',');
        if (comma != std::string_view::npos) {
            uint64_t s = 0, e = 0;
            auto parse_u64 = [](std::string_view sv, uint64_t& v) -> bool {
                v = 0;
                bool any = false;
                for (char c : sv) {
                    if (c >= '0' && c <= '9') { v = v * 10 + static_cast<uint64_t>(c - '0'); any = true; }
                }
                return any;
            };
            if (parse_u64(arr.substr(0, comma), s) && parse_u64(arr.substr(comma + 1), e) && e > s) {
                uint8_t kind = KIND_NONE;
                if (dtype == "BF16") kind = KIND_BF16;
                else if (dtype == "F16") kind = KIND_F16;
                else if (dtype == "F32") kind = KIND_F32;
                if (kind != KIND_NONE && (e - s) >= 1024 && data_base + e <= len) {
                    found.push_back(TensorRegion{base_off + data_base + s, e - s, kind});
                }
            }
        }
        pos = br2 + 1;
    }
    if (found.empty()) return false;
    std::sort(found.begin(), found.end(), [](const TensorRegion& a, const TensorRegion& b) { return a.offset < b.offset; });
    uint64_t prev_end = base_off + data_base;
    for (const auto& r : found) {
        if (r.offset < prev_end) continue;
        out.push_back(r);
        prev_end = r.offset + r.length;
    }
    return !out.empty();
}

// ---------------------------------------------------------------------------
// Raw IEEE-754 F32 Auto-Detector
// ---------------------------------------------------------------------------
inline bool detect_raw_f32(const uint8_t* data, size_t len) {
    if (!data || len < 65536 || (len % 4) != 0) return false;
    if (len >= 4) {
        if ((data[0] == 'M' && data[1] == 'Z') ||
            (data[0] == 0x7F && data[1] == 'E' && data[2] == 'L' && data[3] == 'F') ||
            (data[0] == 'P' && data[1] == 'K') ||
            (data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G')) {
            return false;
        }
    }
    const size_t n_floats = len / 4;
    const size_t slice_f = std::min<size_t>(4096, n_floats / 4);
    if (slice_f < 1024) return false;
    const size_t offs[3] = { n_floats * 15 / 100, n_floats * 50 / 100, n_floats * 85 / 100 };

    uint32_t exp_hist[256] = {0};
    uint32_t byte_hist[256] = {0};
    size_t total_f = 0;
    size_t finite_f = 0;

    for (int s = 0; s < 3; ++s) {
        size_t f0 = std::min(offs[s], n_floats - slice_f);
        for (size_t i = 0; i < slice_f; ++i) {
            uint32_t u = rd_le32(data + (f0 + i) * 4);
            uint8_t ex = static_cast<uint8_t>((u >> 23) & 0xFF);
            exp_hist[ex]++;
            if (ex == 0 || (ex >= 100 && ex <= 150)) finite_f++;
            total_f++;
            for (int b = 0; b < 4; ++b) byte_hist[(u >> (b * 8)) & 0xFF]++;
        }
    }
    if (finite_f * 100 < total_f * 80) return false;

    auto entropy = [](const uint32_t* hist, size_t tot) -> double {
        double h = 0.0;
        double inv = 1.0 / static_cast<double>(tot);
        for (int i = 0; i < 256; ++i) {
            if (hist[i] > 0) {
                double p = hist[i] * inv;
                h -= p * std::log2(p);
            }
        }
        return h;
    };
    double h_exp = entropy(exp_hist, total_f);
    double h_raw = entropy(byte_hist, total_f * 4);
    return (h_exp < 3.2 && h_raw > 5.5);
}

inline bool detect_tensor_regions(const uint8_t* data, size_t len, std::vector<TensorRegion>& regions) {
    regions.clear();
    if (!data || len < 65536) return false;
    if (std::memcmp(data, "GGUF", 4) == 0) {
        size_t pos = 0;
        while (pos + 24 <= len) {
            std::vector<TensorRegion> sub;
            if (!parse_gguf_regions(data + pos, len - pos, pos, sub)) break;
            regions.insert(regions.end(), sub.begin(), sub.end());
            uint64_t next_pos = sub.back().offset + sub.back().length;
            size_t hit = std::string::npos;
            for (size_t s = static_cast<size_t>(next_pos); s + 24 <= len; ++s) {
                if (data[s] == 'G' && data[s + 1] == 'G' && data[s + 2] == 'U' && data[s + 3] == 'F') {
                    hit = s;
                    break;
                }
            }
            if (hit == std::string::npos) break;
            pos = hit;
        }
        return !regions.empty();
    }
    if (parse_npy_regions(data, len, 0, regions)) return true;
    if (parse_safetensors_regions(data, len, 0, regions)) return true;
    if (detect_raw_f32(data, len)) {
        regions.push_back(TensorRegion{0, len, KIND_F32});
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// PTNS Compress / Decompress
// ---------------------------------------------------------------------------
inline ByteVec ptns_compress(const uint8_t* data, size_t len) {
    std::vector<TensorRegion> regions;
    if (!detect_tensor_regions(data, len, regions)) return ByteVec();

    uint64_t region_bytes = 0;
    for (const auto& r : regions) region_bytes += r.length;
    if (region_bytes < 32768) return ByteVec();

    ByteVec gap_buf;
    std::array<ByteVec, NUM_PLANES> planes;

    uint64_t cursor = 0;
    for (const auto& r : regions) {
        if (r.offset > cursor) {
            gap_buf.insert(gap_buf.end(), data + cursor, data + r.offset);
        }
        const uint8_t* rp = data + r.offset;
        const size_t rlen = static_cast<size_t>(r.length);
        switch (r.kind) {
            case KIND_BF16: {
                size_t n = rlen / 2;
                size_t o0 = planes[0].size(), o1 = planes[1].size();
                planes[0].resize(o0 + n); planes[1].resize(o1 + n);
                uint8_t* p0 = planes[0].data() + o0;
                uint8_t* p1 = planes[1].data() + o1;
                #pragma omp parallel for schedule(static) if(n >= 131072)
                for (long long ii = 0; ii < static_cast<long long>(n); ++ii) {
                    size_t i = static_cast<size_t>(ii);
                    uint8_t lo = rp[2 * i], hi = rp[2 * i + 1];
                    p0[i] = static_cast<uint8_t>(((hi & 0x7F) << 1) | (lo >> 7));
                    p1[i] = static_cast<uint8_t>((hi & 0x80) | (lo & 0x7F));
                }
                break;
            }
            case KIND_F16: {
                size_t n = rlen / 2;
                size_t o2 = planes[2].size(), o3 = planes[3].size();
                planes[2].resize(o2 + n); planes[3].resize(o3 + n);
                uint8_t* p2 = planes[2].data() + o2;
                uint8_t* p3 = planes[3].data() + o3;
                for (size_t i = 0; i < n; ++i) {
                    p3[i] = rp[2 * i];
                    p2[i] = rp[2 * i + 1];
                }
                break;
            }
            case KIND_F32: {
                size_t n = rlen / 4;
                size_t o4 = planes[4].size(), o5 = planes[5].size(), o6 = planes[6].size(), o7 = planes[7].size();
                planes[4].resize(o4 + n); planes[5].resize(o5 + n);
                planes[6].resize(o6 + n); planes[7].resize(o7 + n);
                uint8_t* p4 = planes[4].data() + o4; uint8_t* p5 = planes[5].data() + o5;
                uint8_t* p6 = planes[6].data() + o6; uint8_t* p7 = planes[7].data() + o7;
                for (size_t i = 0; i < n; ++i) {
                    uint32_t u = rd_le32(rp + i * 4);
                    p4[i] = static_cast<uint8_t>((u >> 23) & 0xFF);
                    p5[i] = static_cast<uint8_t>(((u >> 24) & 0x80) | ((u >> 16) & 0x7F));
                    p6[i] = static_cast<uint8_t>((u >> 8) & 0xFF);
                    p7[i] = static_cast<uint8_t>(u & 0xFF);
                }
                break;
            }
            case KIND_Q4_K: {
                size_t nb = rlen / 144;
                size_t o8 = planes[8].size(), o9 = planes[9].size();
                planes[8].resize(o8 + nb * 16); planes[9].resize(o9 + nb * 128);
                uint8_t* p8 = planes[8].data() + o8; uint8_t* p9 = planes[9].data() + o9;
                for (size_t b = 0; b < nb; ++b) {
                    std::memcpy(p8 + b * 16, rp + b * 144, 16);
                    std::memcpy(p9 + b * 128, rp + b * 144 + 16, 128);
                }
                break;
            }
            case KIND_Q6_K: {
                size_t nb = rlen / 210;
                size_t o10 = planes[10].size(), o11 = planes[11].size();
                planes[10].resize(o10 + nb * 82); planes[11].resize(o11 + nb * 128);
                uint8_t* p10 = planes[10].data() + o10; uint8_t* p11 = planes[11].data() + o11;
                for (size_t b = 0; b < nb; ++b) {
                    std::memcpy(p11 + b * 128, rp + b * 210, 128);
                    std::memcpy(p10 + b * 82, rp + b * 210 + 128, 82);
                }
                break;
            }
            case KIND_Q5_K: {
                size_t nb = rlen / 176;
                size_t o12 = planes[12].size(), o13 = planes[13].size();
                planes[12].resize(o12 + nb * 48); planes[13].resize(o13 + nb * 128);
                uint8_t* p12 = planes[12].data() + o12; uint8_t* p13 = planes[13].data() + o13;
                for (size_t b = 0; b < nb; ++b) {
                    std::memcpy(p12 + b * 48, rp + b * 176, 48);
                    std::memcpy(p13 + b * 128, rp + b * 176 + 48, 128);
                }
                break;
            }
            case KIND_Q8_0: {
                size_t nb = rlen / 34;
                size_t o14 = planes[14].size(), o15 = planes[15].size();
                planes[14].resize(o14 + nb * 2); planes[15].resize(o15 + nb * 32);
                uint8_t* p14 = planes[14].data() + o14; uint8_t* p15 = planes[15].data() + o15;
                for (size_t b = 0; b < nb; ++b) {
                    std::memcpy(p14 + b * 2, rp + b * 34, 2);
                    std::memcpy(p15 + b * 32, rp + b * 34 + 2, 32);
                }
                break;
            }
            case KIND_Q4_0: {
                size_t nb = rlen / 18;
                size_t o16 = planes[16].size(), o17 = planes[17].size();
                planes[16].resize(o16 + nb * 2); planes[17].resize(o17 + nb * 16);
                uint8_t* p16 = planes[16].data() + o16; uint8_t* p17 = planes[17].data() + o17;
                for (size_t b = 0; b < nb; ++b) {
                    std::memcpy(p16 + b * 2, rp + b * 18, 2);
                    std::memcpy(p17 + b * 16, rp + b * 18 + 2, 16);
                }
                break;
            }
            default: break;
        }
        cursor = r.offset + r.length;
    }
    if (cursor < len) {
        gap_buf.insert(gap_buf.end(), data + cursor, data + len);
    }

    auto compress_or_raw = [](const ByteVec& in, bool probe_first, uint8_t& codec_id) -> ByteVec {
        if (in.empty()) { codec_id = 0; return ByteVec(); }
        if (probe_first && in.size() >= 65536) {
            codecs::bsc_init_once();
            size_t plen = std::min<size_t>(in.size(), 131072);
            std::unique_ptr<uint8_t[]> pout(new uint8_t[plen + LIBBSC_HEADER_SIZE + 64]);
            int r = bsc_compress(in.data(), pout.get(), static_cast<int>(plen), 15, 72, LIBBSC_BLOCKSORTER_BWT, LIBBSC_CODER_QLFC_FAST, LIBBSC_FEATURE_FASTMODE);
            if (r <= 0 || static_cast<size_t>(r) >= plen * 985ULL / 1000ULL) {
                codec_id = 0;
                return in;
            }
        }
        ByteVec comp = codecs::bsc_parallel_compress(in.data(), in.size(), 3, 15, 72, 0);
        if (comp.size() < in.size()) {
            codec_id = 1;
            return comp;
        }
        codec_id = 0;
        return in;
    };

    uint8_t gap_codec = 0;
    ByteVec gap_comp = compress_or_raw(gap_buf, false, gap_codec);

    constexpr bool is_high_ent[NUM_PLANES] = {
        false, true,  // 0:BF16_EXP, 1:BF16_SM
        false, true,  // 2:F16_HI,   3:F16_LO
        false, false, true, true, // 4..7: F32
        false, true,  // 8..9: Q4_K
        false, true,  // 10..11: Q6_K
        false, true,  // 12..13: Q5_K
        false, false, // 14..15: Q8_0
        false, true   // 16..17: Q4_0
    };

    struct PlaneOut {
        uint8_t id = 0;
        uint8_t codec = 0;
        uint64_t orig_sz = 0;
        ByteVec data;
    };
    std::vector<PlaneOut> active_planes;
    for (int p = 0; p < NUM_PLANES; ++p) {
        if (planes[p].empty()) continue;
        PlaneOut po;
        po.id = static_cast<uint8_t>(p);
        po.orig_sz = static_cast<uint64_t>(planes[p].size());
        po.data = compress_or_raw(planes[p], is_high_ent[p], po.codec);
        ByteVec().swap(planes[p]);
        active_planes.push_back(std::move(po));
    }

    size_t total_sz = 4 + 8 + 4 + regions.size() * 17 + 1 + 8 + 8 + gap_comp.size() + 1;
    for (const auto& po : active_planes) total_sz += 1 + 1 + 8 + 8 + po.data.size();
    if (total_sz >= len) return ByteVec();

    ByteVec out;
    out.reserve(total_sz);
    auto push_u32 = [&](uint32_t v) { const uint8_t* p = reinterpret_cast<const uint8_t*>(&v); out.insert(out.end(), p, p + 4); };
    auto push_u64 = [&](uint64_t v) { const uint8_t* p = reinterpret_cast<const uint8_t*>(&v); out.insert(out.end(), p, p + 8); };

    out.insert(out.end(), {'P', 'T', 'N', 'S'});
    push_u64(static_cast<uint64_t>(len));
    push_u32(static_cast<uint32_t>(regions.size()));
    for (const auto& r : regions) {
        push_u64(r.offset);
        push_u64(r.length);
        out.push_back(r.kind);
    }
    out.push_back(gap_codec);
    push_u64(static_cast<uint64_t>(gap_buf.size()));
    push_u64(static_cast<uint64_t>(gap_comp.size()));
    out.insert(out.end(), gap_comp.begin(), gap_comp.end());

    out.push_back(static_cast<uint8_t>(active_planes.size()));
    for (const auto& po : active_planes) {
        out.push_back(po.id);
        out.push_back(po.codec);
        push_u64(po.orig_sz);
        push_u64(static_cast<uint64_t>(po.data.size()));
        out.insert(out.end(), po.data.begin(), po.data.end());
    }
    return out;
}

inline ByteVec ptns_decompress(const uint8_t* src, size_t len) {
    if (len < 16 || std::memcmp(src, "PTNS", 4) != 0) {
        throw std::runtime_error("Invalid PTNS container");
    }
    size_t pos = 4;
    uint64_t orig_size = rd_le64(src + pos); pos += 8;
    uint32_t n_regions = rd_le32(src + pos); pos += 4;
    if (pos + static_cast<size_t>(n_regions) * 17 + 17 > len) {
        throw std::runtime_error("Truncated PTNS region table");
    }
    std::vector<TensorRegion> regions(n_regions);
    for (uint32_t i = 0; i < n_regions; ++i) {
        regions[i].offset = rd_le64(src + pos); pos += 8;
        regions[i].length = rd_le64(src + pos); pos += 8;
        regions[i].kind = src[pos++];
    }

    auto decode_stream = [&](uint8_t codec, uint64_t raw_sz, uint64_t comp_sz) -> ByteVec {
        if (pos + comp_sz > len) throw std::runtime_error("Truncated PTNS stream");
        ByteVec res;
        if (raw_sz == 0) {
            pos += static_cast<size_t>(comp_sz);
            return res;
        }
        if (codec == 0) {
            if (comp_sz != raw_sz) throw std::runtime_error("PTNS raw stream size mismatch");
            res.assign(src + pos, src + pos + static_cast<size_t>(comp_sz));
        } else if (codec == 1) {
            res = codecs::bsc_parallel_decompress(src + pos, static_cast<size_t>(comp_sz));
            if (res.size() != raw_sz) throw std::runtime_error("PTNS BSC stream size mismatch");
        } else {
            throw std::runtime_error("Unknown PTNS stream codec");
        }
        pos += static_cast<size_t>(comp_sz);
        return res;
    };

    uint8_t gap_codec = src[pos++];
    uint64_t gap_orig = rd_le64(src + pos); pos += 8;
    uint64_t gap_comp_sz = rd_le64(src + pos); pos += 8;
    ByteVec gap_buf = decode_stream(gap_codec, gap_orig, gap_comp_sz);

    if (pos >= len) throw std::runtime_error("Missing PTNS plane count");
    uint8_t n_planes = src[pos++];
    std::array<ByteVec, NUM_PLANES> planes;
    for (uint8_t i = 0; i < n_planes; ++i) {
        if (pos + 18 > len) throw std::runtime_error("Truncated PTNS plane header");
        uint8_t pid = src[pos++];
        uint8_t pcodec = src[pos++];
        uint64_t porig = rd_le64(src + pos); pos += 8;
        uint64_t pcomp = rd_le64(src + pos); pos += 8;
        if (pid >= NUM_PLANES) throw std::runtime_error("Invalid PTNS plane id");
        planes[pid] = decode_stream(pcodec, porig, pcomp);
    }

    ByteVec out(static_cast<size_t>(orig_size));
    size_t gap_cur = 0;
    std::array<size_t, NUM_PLANES> pcur{};
    uint64_t out_cur = 0;

    for (const auto& r : regions) {
        if (r.offset > out_cur) {
            size_t glen = static_cast<size_t>(r.offset - out_cur);
            if (gap_cur + glen > gap_buf.size()) throw std::runtime_error("PTNS gap underflow");
            std::memcpy(out.data() + out_cur, gap_buf.data() + gap_cur, glen);
            gap_cur += glen;
        }
        uint8_t* rp = out.data() + r.offset;
        const size_t rlen = static_cast<size_t>(r.length);
        switch (r.kind) {
            case KIND_BF16: {
                size_t n = rlen / 2;
                const uint8_t* p0 = planes[0].data() + pcur[0];
                const uint8_t* p1 = planes[1].data() + pcur[1];
                #pragma omp parallel for schedule(static) if(n >= 131072)
                for (long long ii = 0; ii < static_cast<long long>(n); ++ii) {
                    size_t i = static_cast<size_t>(ii);
                    uint8_t ex = p0[i], sm = p1[i];
                    rp[2 * i] = static_cast<uint8_t>(((ex & 1) << 7) | (sm & 0x7F));
                    rp[2 * i + 1] = static_cast<uint8_t>((sm & 0x80) | (ex >> 1));
                }
                pcur[0] += n; pcur[1] += n;
                break;
            }
            case KIND_F16: {
                size_t n = rlen / 2;
                const uint8_t* p2 = planes[2].data() + pcur[2];
                const uint8_t* p3 = planes[3].data() + pcur[3];
                for (size_t i = 0; i < n; ++i) {
                    rp[2 * i] = p3[i];
                    rp[2 * i + 1] = p2[i];
                }
                pcur[2] += n; pcur[3] += n;
                break;
            }
            case KIND_F32: {
                size_t n = rlen / 4;
                const uint8_t* p4 = planes[4].data() + pcur[4];
                const uint8_t* p5 = planes[5].data() + pcur[5];
                const uint8_t* p6 = planes[6].data() + pcur[6];
                const uint8_t* p7 = planes[7].data() + pcur[7];
                for (size_t i = 0; i < n; ++i) {
                    uint32_t u = (static_cast<uint32_t>(p5[i] & 0x80) << 24) |
                                 (static_cast<uint32_t>(p4[i]) << 23) |
                                 (static_cast<uint32_t>(p5[i] & 0x7F) << 16) |
                                 (static_cast<uint32_t>(p6[i]) << 8) |
                                 static_cast<uint32_t>(p7[i]);
                    std::memcpy(rp + i * 4, &u, 4);
                }
                pcur[4] += n; pcur[5] += n; pcur[6] += n; pcur[7] += n;
                break;
            }
            case KIND_Q4_K: {
                size_t nb = rlen / 144;
                const uint8_t* p8 = planes[8].data() + pcur[8];
                const uint8_t* p9 = planes[9].data() + pcur[9];
                for (size_t b = 0; b < nb; ++b) {
                    std::memcpy(rp + b * 144, p8 + b * 16, 16);
                    std::memcpy(rp + b * 144 + 16, p9 + b * 128, 128);
                }
                pcur[8] += nb * 16; pcur[9] += nb * 128;
                break;
            }
            case KIND_Q6_K: {
                size_t nb = rlen / 210;
                const uint8_t* p10 = planes[10].data() + pcur[10];
                const uint8_t* p11 = planes[11].data() + pcur[11];
                for (size_t b = 0; b < nb; ++b) {
                    std::memcpy(rp + b * 210, p11 + b * 128, 128);
                    std::memcpy(rp + b * 210 + 128, p10 + b * 82, 82);
                }
                pcur[10] += nb * 82; pcur[11] += nb * 128;
                break;
            }
            case KIND_Q5_K: {
                size_t nb = rlen / 176;
                const uint8_t* p12 = planes[12].data() + pcur[12];
                const uint8_t* p13 = planes[13].data() + pcur[13];
                for (size_t b = 0; b < nb; ++b) {
                    std::memcpy(rp + b * 176, p12 + b * 48, 48);
                    std::memcpy(rp + b * 176 + 48, p13 + b * 128, 128);
                }
                pcur[12] += nb * 48; pcur[13] += nb * 128;
                break;
            }
            case KIND_Q8_0: {
                size_t nb = rlen / 34;
                const uint8_t* p14 = planes[14].data() + pcur[14];
                const uint8_t* p15 = planes[15].data() + pcur[15];
                for (size_t b = 0; b < nb; ++b) {
                    std::memcpy(rp + b * 34, p14 + b * 2, 2);
                    std::memcpy(rp + b * 34 + 2, p15 + b * 32, 32);
                }
                pcur[14] += nb * 2; pcur[15] += nb * 32;
                break;
            }
            case KIND_Q4_0: {
                size_t nb = rlen / 18;
                const uint8_t* p16 = planes[16].data() + pcur[16];
                const uint8_t* p17 = planes[17].data() + pcur[17];
                for (size_t b = 0; b < nb; ++b) {
                    std::memcpy(rp + b * 18, p16 + b * 2, 2);
                    std::memcpy(rp + b * 18 + 2, p17 + b * 16, 16);
                }
                pcur[16] += nb * 2; pcur[17] += nb * 16;
                break;
            }
            default: break;
        }
        out_cur = r.offset + r.length;
    }
    if (out_cur < orig_size) {
        size_t glen = static_cast<size_t>(orig_size - out_cur);
        if (gap_cur + glen > gap_buf.size()) throw std::runtime_error("PTNS trailing gap underflow");
        std::memcpy(out.data() + out_cur, gap_buf.data() + gap_cur, glen);
    }
    return out;
}

} // namespace prism::tensor
